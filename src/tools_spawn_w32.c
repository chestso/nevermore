/* tools_spawn_w32.c - portable process spawn (Windows)
 *
 * CreateProcessW + anonymous pipe; captures the child's combined
 * output (stdout+stderr to one pipe) and reports the exit status.
 * run_command runs its cmd through cmd.exe /c so the model gets
 * shell semantics.
 *
 * run_command runs in the hidden tool worker: its body drives one
 * capture with a blocking pump over the process layer (src/proc.c),
 * because on Windows a one-shot command and a long-lived job are the
 * *same* mechanism — a child on anonymous pipes, read by a per-job
 * thread whose auto-reset event is the wait handle (see proc_w32.c).
 * The parent only polls the worker's response pipe; the generic runner
 * owns the parent-side process lifecycle.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "json.h"
#include "proc.h"
#include "tools.h"

#include "tool_runner.h"
#include "tools_internal.h"

#include "clock.h" /* nm_monotonic_seconds (the inactivity deadline) */
#include "drive.h" /* nm_drive_run (the worker body's pump) */

#define SPAWN_CAPTURE_MAX (256 * 1024) /* hard cap; clamped result body */

/* UTF-8 -> UTF-16 (heap-owned; caller LocalFrees). */
static wchar_t *utf8_to_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = LocalAlloc(LMEM_FIXED, (size_t)n * sizeof(wchar_t));
    if (!w)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* The child's stdin is NUL, never the console: a command that reads
 * stdin must not steal the parent's keystrokes, and STARTF_USESTDHANDLES
 * hands the child whatever handle we name. Inheritable, since a child
 * receives the STARTUPINFO handles by inheritance — the POSIX twin
 * wires /dev/null (see spawn_wire_stdio there). NULL on failure; the
 * caller then falls back to the inherited console handle. */
static HANDLE open_null_stdin(void)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    return CreateFileW(L"NUL", GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                       0, NULL);
}

int nm_spawn_capture_os(const char *const *argv, char **output, int *exit_code)
{
    *output = NULL;
    *exit_code = -1;

    /* Join argv into a command line. CreateProcessW parses the first
     * token as the application: quote it (paths can contain spaces),
     * pass the rest through verbatim — cmd.exe's quoting rules differ
     * from MSVCRT's and double-quoting every element breaks
     * redirections and argument batching. */
    size_t total = 4;
    for (const char *const *a = argv; *a; a++)
        total += strlen(*a) + 4;
    char *cmdline = malloc(total);
    if (!cmdline)
        return -1;
    char *p = cmdline;
    for (const char *const *a = argv; *a; a++) {
        if (a == argv) {
            /* First element: quote only if it contains a space. */
            if (strchr(*a, ' '))
                p += sprintf(p, "\"%s\"", *a);
            else
                p += sprintf(p, "%s", *a);
        } else {
            p += sprintf(p, " %s", *a);
        }
    }

    /* Pipe: child's stdout+stderr both write to the write end. */
    HANDLE rpipe = NULL, wpipe = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (!CreatePipe(&rpipe, &wpipe, &sa, 0)) {
        free(cmdline);
        return -1;
    }
    SetHandleInformation(rpipe, HANDLE_FLAG_INHERIT, 0);

    wchar_t *wcmd = utf8_to_wide(cmdline);
    free(cmdline);
    if (!wcmd) {
        CloseHandle(rpipe);
        CloseHandle(wpipe);
        return -1;
    }

    STARTUPINFOW si = { 0 };
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wpipe;
    si.hStdError = wpipe;
    HANDLE nullin = open_null_stdin();
    si.hStdInput = nullin ? nullin : GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi = { 0 };
    if (!CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si,
                        &pi)) {
        if (nullin)
            CloseHandle(nullin);
        LocalFree(wcmd);
        CloseHandle(rpipe);
        CloseHandle(wpipe);
        return -1;
    }
    if (nullin)
        CloseHandle(nullin); /* our copy; the child owns its inherit */
    LocalFree(wcmd);
    CloseHandle(wpipe); /* our copy; the child owns its inherit */

    /* Read the child's output into one growable buffer. */
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) {
        CloseHandle(rpipe);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return -1;
    }
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb)
                break;
            buf = nb;
        }
        DWORD got = 0;
        if (!ReadFile(rpipe, buf + len, (DWORD)(cap - len), &got, NULL) || got == 0)
            break;
        len += got;
        if (len >= SPAWN_CAPTURE_MAX)
            break;
    }
    CloseHandle(rpipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD st = 0;
    GetExitCodeProcess(pi.hProcess, &st);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    *exit_code = (int)st;

    buf[len] = '\0';
    *output = buf;
    return 0;
}

/* ---------------------------------------------------------------- */
/* run_command: the worker-side command capture                     */
/* ---------------------------------------------------------------- */

/* One call's state. It holds the job **id**, never an NmProc * — the
 * job is a live child the teardown path can free under us, so every
 * step re-resolves it (the job-pair invariant: an exec handle holds the
 * job id, never an `NmProc *`). */
struct NmToolExec
{
    int job_id; /* -1 once the job was reported and closed */
    int done;
    NmToolResult result; /* terminal result, handed out once */
    /* Inactivity deadline (see tools.h): the monotonic instant after
     * which a child that has produced nothing is stopped (0 = none). */
    double deadline;
    int budget_ms;
    size_t last_total; /* nm_proc_total_output at the previous step */
};

/* Hand the terminal result to the caller exactly once. The step is
 * finished, so its return value IS the result's outcome (a terminal
 * result is never NM_TOOL_RUNNING). */
static NmToolStatus take(NmToolExec *e, NmToolResult *out)
{
    *out = e->result;
    e->result = (NmToolResult){ 0 };
    return out->status;
}

/* The call's workdir must be enterable before the spawn: a directory
 * that cannot be entered would otherwise leave the command in the
 * worker's own cwd — an argument the spawn ignores is worse than an
 * omitted one (the POSIX twin checks stat/access for the same reason). */
int nm_tool_workdir_ok(const char *cwd, char *err, size_t errsz)
{
    if (!cwd || !*cwd)
        return 1;
    wchar_t *w = utf8_to_wide(cwd);
    if (!w) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': invalid path",
                     cwd);
        return 0;
    }
    DWORD attr = GetFileAttributesW(w);
    LocalFree(w);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': no such directory",
                     cwd);
        return 0;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': not a directory",
                     cwd);
        return 0;
    }
    return 1;
}

static NmToolExec *run_command_begin(const NmTool *tool, const char *args_json,
                                     const NmToolCtx *ctx, char *err,
                                     size_t errsz)
{
    (void)tool;
    NmJson *args = nm_json_parse(args_json, strlen(args_json), NULL);
    if (!args) {
        if (err && errsz)
            snprintf(err, errsz, "arguments are not a JSON object");
        return NULL; /* the worker body refuses with the exact sentence */
    }
    const char *cmd = nm_tool_command_arg(args);
    if (!cmd || !*cmd) {
        if (err && errsz)
            snprintf(err, errsz, "missing or empty command");
        nm_json_free(args);
        return NULL;
    }
    const char *cwd = nm_tool_workdir_arg(args, ctx);
    if (!nm_tool_workdir_ok(cwd, err, errsz)) {
        nm_json_free(args);
        return NULL;
    }

    char perr[256] = "";
    int id = -1;
    NmProc *p = nm_proc_start(cmd, cwd, NULL, &id, perr, sizeof(perr));
    nm_json_free(args); /* nm_proc_start consumed cmd and cwd already */
    if (!p) {
        if (err && errsz)
            snprintf(err, errsz, "%s",
                     perr[0] ? perr : "failed to start command");
        return NULL; /* spawn failed; the worker body reports it */
    }
    /* Hidden: this job lives in the WORKER's own registry (the parent
     * sees only the worker); marking it hidden keeps /ps clean if a
     * worker ever renders one. A run_command is the tool's machinery,
     * never a job the model polls. */
    nm_proc_set_hidden(p, 1);
    /* No stdin, exactly like the synchronous path's NUL handle: the
     * job's stdin is a live pipe, so it must be closed for the child to
     * see EOF instead of blocking on a read forever. */
    nm_proc_write_eof(p);

    NmToolExec *e = calloc(1, sizeof(*e));
    if (!e) {
        nm_proc_close(p);
        return NULL;
    }
    e->job_id = id;
    /* Arm the inactivity deadline (a no-op when disabled). */
    e->budget_ms = nm_tool_run_command_timeout_ms();
    if (e->budget_ms > 0)
        e->deadline = nm_monotonic_seconds() +
                      (double)e->budget_ms / 1000.0;
    return e;
}

static NmToolStatus run_command_step(NmToolExec *e, NmToolResult *out)
{
    if (!e) {
        *out = nm_tool_result_error("internal: null run_command state");
        return NM_TOOL_ERR;
    }
    if (e->done)
        return take(e, out);

    NmProc *p = e->job_id > 0 ? nm_proc_find(e->job_id) : NULL;
    if (!p) {
        e->result = nm_tool_result_error("run_command: the child is gone");
        e->done = 1;
        return take(e, out);
    }

    nm_proc_drain(p); /* reaps + retires the readiness handle on exit */

    /* Progress: any byte the child has produced since the last step
     * pushes the inactivity deadline out (see tools.h). */
    size_t total = nm_proc_total_output(p);
    int timed_out = 0;
    if (nm_proc_live(p)) {
        if (total != e->last_total) {
            e->last_total = total;
            if (e->budget_ms > 0)
                e->deadline = nm_monotonic_seconds() +
                              (double)e->budget_ms / 1000.0;
            return NM_TOOL_RUNNING;
        }
        if (e->budget_ms > 0 &&
            nm_monotonic_seconds() >= e->deadline) {
            timed_out = 1; /* fall through: close below kills the group */
        } else {
            return NM_TOOL_RUNNING;
        }
    }

    /* Terminal: either the child exited, or the inactivity deadline
     * stopped it. The report is the shared one-shot shape
     * (nm_tool_result_run): the exit status as the status line — or the
     * timeout note as the status line, since a stopped child has no exit
     * status of its own to print (Windows has only a synthetic -1, which
     * is a fact the model cannot use). The job closes here: nothing is
     * left to poll, and the model never saw an id. */
    char note[128];
    const char *timeout_note = NULL;
    if (timed_out) {
        snprintf(note, sizeof(note),
                 "Command timed out after %d ms of no output (use "
                 "exec_command for long-lived or interactive commands)",
                 e->budget_ms);
        timeout_note = note;
    }
    const char *body = nm_proc_take_output(p);
    /* The note supersedes the code when there is one. */
    int code = timed_out ? 0 : nm_proc_exit(p);
    e->result = nm_tool_result_run(code, timeout_note, body);
    nm_proc_close(p);
    e->job_id = -1;
    e->done = 1;
    return take(e, out);
}

static int run_command_source(NmToolExec *e, NmSource *out)
{
    if (!e || e->done || e->job_id <= 0)
        return 0;
    NmProc *p = nm_proc_find(e->job_id);
    if (!p)
        return 0;
    intptr_t h = nm_proc_handle(p);
    if (h < 0)
        return 0;
    out->handle = h;
    out->flags = NM_INTEREST_READ;
    out->kind = nm_proc_source_kind();
    return 1;
}

/* The worker-side drive's deadline seam: the inactivity budget while the
 * child runs, and a short poll once its job handle retired while the
 * process lives (its exit announces on nothing). */
static int run_command_wait_ms(const NmToolExec *e)
{
    if (!e || e->done || e->job_id <= 0)
        return -1;
    NmProc *p = nm_proc_find(e->job_id);
    if (!p)
        return 0; /* gone: the step reports it */
    int best = -1;
    if (e->budget_ms > 0) {
        int left = nm_until_ms(e->deadline);
        if (nm_proc_live(p))
            best = left;
        else
            return 0; /* exited: hand out the result now */
    }
    if (nm_proc_live(p) && nm_proc_handle(p) < 0) {
        if (best < 0 || best > NM_PROC_IDLE_POLL_MS)
            best = NM_PROC_IDLE_POLL_MS;
    }
    return best;
}

/* Cancel / teardown: the job is a live child, so closing it kills the
 * group (the same discipline as the synchronous path's child stop). */
static void run_command_end(NmToolExec *e)
{
    if (!e)
        return;
    if (e->job_id > 0) {
        NmProc *p = nm_proc_find(e->job_id);
        if (p)
            nm_proc_close(p);
        e->job_id = -1;
    }
    nm_tool_result_free(&e->result);
    free(e);
}

/* The D5 refusal for a call with no command key: keep the existing
 * sentence and name the expected argument and the keys the call sent. */
static NmToolResult run_command_missing_command(const NmJson *args)
{
    char *keys = nm_tool_arg_keys(args);
    if (keys) {
        static const char prefix[] = "missing or empty command "
                                     "(expected argument \"command\"; got ";
        size_t need = strlen(prefix) + strlen(keys) + 2;
        char *msg = malloc(need);
        if (msg) {
            snprintf(msg, need, "%s%s)", prefix, keys);
            NmToolResult r = nm_tool_result_error(msg);
            free(msg);
            free(keys);
            return r;
        }
        free(keys);
    }
    return nm_tool_result_error(
        "missing or empty command (expected argument \"command\")");
}

/* The worker body's blocking drive (nm_drive_run over this capture). */
typedef struct
{
    NmToolExec *exec;
    NmToolResult *result;
} RunCommandDrive;

static int run_drive_step(void *vp)
{
    RunCommandDrive *d = vp;
    return run_command_step(d->exec, d->result) == NM_TOOL_RUNNING;
}

static size_t run_drive_fill(const void *vp, NmSource *out, size_t cap)
{
    const RunCommandDrive *d = vp;
    if (!cap)
        return 0;
    NmSource src = nm_source_none();
    if (!run_command_source(d->exec, &src) || src.handle < 0 || !src.flags)
        return 0;
    out[0] = src;
    return 1;
}

static int run_drive_wait_ms(const void *vp)
{
    const RunCommandDrive *d = vp;
    return run_command_wait_ms(d->exec);
}

/* Worker body: drive the job's readiness synchronously. A cancel kills
 * the worker's Job Object, which owns this child too. */
NmToolResult nm_tool_run_command_run(const char *args_json, NmToolCtx *ctx)
{
    const char *jerr = NULL;
    NmJson *args = nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");
    const char *cmd = nm_tool_command_arg(args);
    if (!cmd || !*cmd) {
        NmToolResult r =
            cmd ? nm_tool_result_error("missing or empty command")
                : run_command_missing_command(args);
        nm_json_free(args);
        return r;
    }
    nm_json_free(args);

    char err[320] = "";
    NmToolExec *e = run_command_begin(NULL, args_json, ctx, err, sizeof(err));
    if (!e) {
        char msg[384];
        snprintf(msg, sizeof(msg), "run_command: %s",
                 err[0] ? err : "failed to start command");
        return nm_tool_result_error(msg);
    }
    NmToolResult r = { 0 };
    RunCommandDrive rd = { e, &r };
    NmDrive drive = { &rd, run_drive_step, run_drive_fill, run_drive_wait_ms,
                      NULL };
    nm_drive_run(&drive);
    run_command_end(e);
    return r;
}

/* run_command owns its child's inactivity budget inside the worker; the
 * generic total budget would cut a chatty long command on wall time, so
 * the parent declares no deadline and leaves the worker's own clock in
 * charge (ESC still kills the worker). */
static int run_command_parent_no_timeout(void)
{
    return 0;
}

static const char run_command_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\",\"description\":\"Short, non-"
    "interactive shell command to execute (runs under cmd.exe /c, with no "
    "console and no stdin).\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Working directory "
    "(defaults to the agent's working directory).\"}},"
    "\"required\":[\"command\"]}";

/* The worker body drives the capture; the parent points the vtable at the
 * one generic process runner, which polls the worker's response pipe. */
const NmTool nm_tool_run_command = {
    .name = "run_command",
    .description = "Run a short, non-interactive shell command and capture "
                   "its combined output and exit status (no terminal, no "
                   "stdin); use exec_command for anything long-lived or "
                   "interactive",
    .render = nm_tool_render_run_command,
    .emoji = "🚀",
    .params_schema = run_command_schema,
    .run = nm_tool_run_command_run,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .wait_ms = nm_tool_process_wait_ms,
    .end = nm_tool_process_end,
    .timeout_ms = run_command_parent_no_timeout,
};
