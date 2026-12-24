/* test_tools.c - tool registry, schema serialization, and the file
 * tools against real temp files. No network. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h> /* _mkdir */
#include <process.h>
#include <windows.h> /* HANDLE + WaitForSingleObject (the job wait source) */
#define getpid      _getpid
#define mkdir(d, m) _mkdir(d)
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "json.h"
#include "conf.h" /* the store the run_command budget resolves from */
#include "image_bytes.h"
#include "proc.h"
#include "skills.h"
#include "tool_protocol.h"
#include "tool_runner.h"
#include "tools.h"
#include "transport.h" /* NM_INTEREST_* (the exec tools' wait sets) */

#include "fake_clock.h" /* nm_test_clock_advance_ms (virtual deadlines) */
#include "tools_internal.h"
/* A failed assert returns before its cleanup and can leave a spawned job
 * registered. Name the leaker and sweep it after every case so one flake
 * does not cascade into the next (the leaked `sleep 30` that reddened
 * test_exec_job_lifecycle's nm_proc_count assertion downstream). */
static void tools_after_each(void);
#define TEST_AFTER_EACH() tools_after_each()
#include "test_helpers.h"
#include "test_keepalive_pin.h"

/* The run_command inactivity budget lives in the config STORE now (the
 * `run_command_timeout` key); the tests install a scratch store (no
 * file I/O) and drive it on the runtime layer, the same way /config and
 * the machinery do. */
static NmConfig *g_cfg;

/* Set (or clear, with NULL/empty) the budget key. */
static void rc_set_budget(const char *value)
{
    if (value && *value)
        nm_config_runtime_set(g_cfg, NM_CFG_KEY_RUN_COMMAND_TIMEOUT, value);
    else
        nm_config_runtime_clear(g_cfg, NM_CFG_KEY_RUN_COMMAND_TIMEOUT);
}

/* Scratch dir per test run. */
static const char *scratch_dir(void)
{
    static char dir[128];
    static int made = 0;
    if (!made) {
#ifdef _WIN32
        snprintf(dir, sizeof(dir), "C:\\Users\\Public\\nm-test-tools-%d",
                 (int)getpid());
#else
        snprintf(dir, sizeof(dir), "/tmp/nm-test-tools-%d", (int)getpid());
#endif
        mkdir(dir, 0755);
        made = 1;
    }
    return dir;
}

static char *scratch_path(const char *name)
{
    char *p = malloc(512);
    if (p)
#ifdef _WIN32
        snprintf(p, 512, "%s\\%s", scratch_dir(), name);
#else
        snprintf(p, 512, "%s/%s", scratch_dir(), name);
#endif
    return p;
}

/* A subdirectory of the scratch dir, created on demand. A test that
 * searches a directory owns one, so the shared scratch dir's other
 * fixtures — and a pid that Wine keeps stable across runs — cannot
 * decide what the walk finds (the bug this guards: a second run's
 * leftover hits spent the budget before the fixture's line). */
static char *scratch_sub_dir(const char *sub)
{
    char *dir = scratch_path(sub);
    if (dir)
        mkdir(dir, 0755);
    return dir;
}

/* A file path inside a directory the caller owns. */
static char *scratch_in(const char *dir, const char *name)
{
    char *p = malloc(512);
    if (p)
#ifdef _WIN32
        snprintf(p, 512, "%s\\%s", dir, name);
#else
        snprintf(p, 512, "%s/%s", dir, name);
#endif
    return p;
}

/* The shell tests below prove a child's cwd by the marker file it
 * writes there. Both helpers remove the file so no fixture outlives the
 * case. */
static int marker_says(const char *path, const char *want)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    char buf[128];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int ok = strstr(buf, want) != NULL;
    remove(path);
    return ok;
}

static int file_was_there(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    remove(path);
    return 1;
}

/* The worker-backed tools spawn the helper built next to this binary;
 * test_set_prog_path (main) captured the binary's own directory, so
 * the launch cwd does not matter. */
static void set_worker_env(void)
{
    char path[4096];
    if (test_worker_path(path, sizeof(path)) == 0) {
#ifdef _WIN32
        _putenv_s("NEVERMORE_TOOL_WORKER", path);
#else
        setenv("NEVERMORE_TOOL_WORKER", path, 1);
#endif
    }
}

/* ---------------------------------------------------------------- */
/* Event-driven waits (POSIX: the header's fd_set/select/usleep)     */
/* ---------------------------------------------------------------- */

#ifndef _WIN32
static long long elapsed_us(const struct timeval *a, const struct timeval *b);

/* Wait on a readable fd until `fn(user)` holds or the budget runs out.
 * The event-driven alternative to "sleep long enough that it is
 * probably true": the caller names the condition, this polls the fd the
 * way the loop would. `fd` < 0 means "nothing to watch — just poll".
 * Returns 1 on success, 0 on budget exhaustion. */
static int wait_for_fd(int fd, int (*fn)(void *), void *user, int budget_ms)
{
    struct timeval t0, now;
    gettimeofday(&t0, NULL);
    for (;;) {
        if (fn(user))
            return 1;
        gettimeofday(&now, NULL);
        if (elapsed_us(&t0, &now) > (long long)budget_ms * 1000)
            return 0;
        if (fd >= 0) {
            fd_set rfds;
            struct timeval tv = { 0, 5 * 1000 };
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            select(fd + 1, &rfds, NULL, NULL, &tv);
        } else {
            usleep(1000);
        }
    }
}

/* Does the path exist? For the marker-file probes below. */
static int path_exists(void *u)
{
    FILE *f = fopen((const char *)u, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* Block until `fd` is readable (a PTY master / pipe), or the budget
 * runs out. Returns 0 when readable, -1 on timeout. */
static int wait_readable(int fd, int budget_ms)
{
    struct timeval t0, now;
    gettimeofday(&t0, NULL);
    for (;;) {
        fd_set rfds;
        struct timeval tv = { 0, 5 * 1000 };
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0)
            return 0;
        gettimeofday(&now, NULL);
        if (elapsed_us(&t0, &now) > (long long)budget_ms * 1000)
            return -1;
    }
}
#endif /* !_WIN32 */

/* Milliseconds from a portable wall clock: a test's own bound, never
 * the clock under test (that one is tests/fake_clock.c). */
static long long wall_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
#endif
}

/* Sleep a millisecond on either platform. A drive that has no wait
 * target (the job retired its handle at EOF, the exit not yet reaped)
 * must not step in a tight loop — the cap it would blow is not a bound
 * (see drive_until_done and test_run_command_async's drives). */
static void idle_ms(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    usleep(1000);
#endif
}

/* Has the step's live source something to read? Waits up to `ms` of REAL
 * time. The kind is the tool's to declare — a POSIX child's pipe is a
 * descriptor, a Windows job's readiness object is a waitable HANDLE — so
 * both are mapped here. */
static int source_ready(const NmSource *s, int ms)
{
    if (!s || s->handle < 0 || !(s->flags & NM_INTEREST_READ))
        return 0;
#ifdef _WIN32
    if (s->kind == NM_SRC_HANDLE)
        return WaitForSingleObject((HANDLE)s->handle, (DWORD)ms) ==
               WAIT_OBJECT_0;
    fd_set r;
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_SET((SOCKET)s->handle, &r);
    return select(0, &r, NULL, NULL, &tv) > 0;
#else
    fd_set r;
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_SET((int)s->handle, &r);
    return select((int)s->handle + 1, &r, NULL, NULL, &tv) > 0;
#endif
}

/* Drive one async call with VIRTUAL time — the exec/write_stdin pair,
 * whose yield window is the only thing that would otherwise burn wall
 * clock.
 *
 * Real readiness is still honoured: the child's own I/O (its bytes, its
 * exit) is what the loop waits on, and it is never raced. What the loop
 * refuses to do is SLEEP OUT a deadline: when the source is quiet, the
 * fake clock moves instead (tests/fake_clock.c), so the window closes at
 * once. The wall clock only bounds the whole drive.
 *
 * `want_output` says whether the result must CARRY the child's bytes: if
 * so, the loop waits (real time, generously) for the child to speak
 * before closing the window; a silent child (`cat` before its input, a
 * `sleep 30`) closes the window on the first quiet pass. */
/* The job registry's observation hook for the drive: how many bytes
 * every registered job has produced in total. A step DRAINS the job's
 * output, so a child's line can arrive between the readiness wait's
 * timeout and the next step: the bytes are then gone from the fd and the
 * drive must still know the child spoke. The monotonic total_out keeps
 * that fact visible after the drain. */
static size_t jobs_total_output(void)
{
    size_t total = 0;
    for (int i = 0; i < nm_proc_count(); i++) {
        NmProc *p = nm_proc_at(i);
        if (p)
            total += nm_proc_total_output(p);
    }
    return total;
}

static void tools_dump_jobs(const char *tag);

static int drive_virtual(const NmTool *t, NmToolExec *e, NmToolResult *out,
                         int budget_ms, int want_output)
{
    long long t0 = wall_ms();
    int spoken = 0; /* the child has produced bytes at least once */
    size_t seen_out = jobs_total_output();
    int iters = 0;
    for (;;) {
        iters++;
        if (t->step(e, out) != NM_TOOL_RUNNING)
            return 0;
        if (want_output && !spoken) {
            size_t now = jobs_total_output();
            if (now > seen_out) {
                spoken = 1; /* the step just drained the child's line */
                seen_out = now;
            }
        }
        NmSource src = { -1, NM_INTEREST_READ, NM_SRC_FD };
        if (t->source)
            t->source(e, &src);
        int quiet = 1;
        if (src.handle >= 0 && (src.flags & NM_INTEREST_READ)) {
            /* A real readiness window: short when the child is expected
             * to be silent, longer when its bytes are the point. A PTY
             * echoes our own input first, so "readable" is not yet "the
             * child answered" — the loop takes every window until one
             * comes up empty. A case whose answer follows an echo turns
             * echo OFF in its child so the first bytes are the answer
             * (a loaded runner can lag the answer past this window). */
            int grace = want_output ? 50 : 2;
            if (source_ready(&src, grace)) {
                spoken = 1;
                quiet = 0;
            }
        }
        if (quiet && (!want_output || spoken)) {
            /* The child has said all it is going to say (or had nothing
             * to say): close the window on virtual time. */
            int dl = t->wait_ms ? t->wait_ms(e) : -1;
            nm_test_clock_advance_ms(dl > 0 ? dl : 1);
        }
        if (wall_ms() - t0 > (long long)budget_ms) {
            /* Failure evidence: the call never reached a terminal status
             * within the wall budget. The facts that tell a silent-child
             * stall from a clock that never moved: whether the child has
             * spoken, what the tool declares as its wait target and
             * deadline, and the job's own output counters. */
            NmSource ds = { -1, 0, NM_SRC_FD };
            if (t->source)
                t->source(e, &ds);
            fprintf(stderr,
                    "  [drive_virtual] budget %d ms elapsed with the call "
                    "still RUNNING:\n"
                    "      iters=%d spoken=%d want_output=%d "
                    "source_handle=%lld source_flags=%u wait_ms=%d\n",
                    budget_ms, iters, spoken, want_output, (long long)ds.handle,
                    ds.flags, t->wait_ms ? t->wait_ms(e) : -9999);
            tools_dump_jobs("drive_virtual");
            return -1;
        }
    }
}

/* Drive to DONE on REAL readiness alone, with the clock frozen: the call
 * ends when the child speaks or exits, never because a window closed.
 * This is the shape for a result that IS the child's exit — closing its
 * stdin and reading the flush (Windows job round-trip), or a poll that
 * must catch the exit (`test_write_stdin_reads_progress`) — nothing may
 * cut it short. The wall-clock budget is the only bound, so a child that
 * never exits fails the test loudly instead of hanging it. */
static int drive_until_done(const NmTool *t, NmToolExec *e, NmToolResult *out,
                            int budget_ms)
{
    long long t0 = wall_ms();
    for (;;) {
        if (t->step(e, out) != NM_TOOL_RUNNING)
            return 0;
        NmSource src = { -1, NM_INTEREST_READ, NM_SRC_FD };
        if (t->source)
            t->source(e, &src);
        if (src.handle >= 0)
            source_ready(&src, 50);
        else
            idle_ms(); /* retired handle: no wait target, do not spin */
        if (wall_ms() - t0 > (long long)budget_ms)
            return -1;
    }
}

/* nm_toolset_execute's synchronous pump (the `execute` vtable entry)
 * waits a yield window out on the REAL clock, so a live child would hang
 * a fake-clock test. Drive the async seam instead — same result, virtual
 * time. `want_output` as in drive_virtual. */
static NmToolResult exec_virtual(const char *name, const char *args_json,
                                 int want_output)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, name);
    NmToolResult r = { 0 };
    if (t && t->begin) {
        NmToolExec *e = t->begin(t, args_json, NULL);
        if (e) {
            drive_virtual(t, e, &r, 15000, want_output);
            t->end(e);
        } else {
            /* begin declined (bad args): the synchronous path reports
             * it, exactly as the agent's fallback does. */
            r = nm_toolset_execute(ts, name, args_json, NULL);
        }
    } else {
        r = nm_toolset_execute(ts, name, args_json, NULL);
    }
    nm_toolset_free(ts);
    return r;
}

/* exec_virtual's sibling for a call whose result is the child's EXIT
 * (nothing may close its window first) — see drive_until_done. */
static NmToolResult exec_virtual_done(const char *name, const char *args_json)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, name);
    NmToolResult r = { 0 };
    if (t && t->begin) {
        NmToolExec *e = t->begin(t, args_json, NULL);
        if (e) {
            drive_until_done(t, e, &r, 15000);
            t->end(e);
        } else {
            r = nm_toolset_execute(ts, name, args_json, NULL);
        }
    } else {
        r = nm_toolset_execute(ts, name, args_json, NULL);
    }
    nm_toolset_free(ts);
    return r;
}

/* ---------------------------------------------------------------- */
/* Job-registry failure evidence                                     */
/* ---------------------------------------------------------------- */

/* One line per registered job: the facts that say WHY a count is not what
 * a case expected (a leaked job from an earlier failed assert, a child
 * that exited early, a handle already retired). nm_proc_live/exit reap a
 * child the OS reports as done — an observation, not a perturbation of a
 * running one. */
static void tools_dump_jobs(const char *tag)
{
    int n = nm_proc_count();
    fprintf(stderr, "  [%s] %d registered job(s):\n", tag, n);
    for (int i = 0; i < n; i++) {
        NmProc *p = nm_proc_at(i);
        if (!p)
            continue;
        intptr_t h = nm_proc_handle(p);
        fprintf(stderr,
                "      job=%d live=%d exit=%d handle=%lld buffered=%zu "
                "total_out=%zu cmd=\"%s\"\n",
                nm_proc_id(p), nm_proc_live(p), nm_proc_exit(p),
                (long long)h, nm_proc_buffered(p), nm_proc_total_output(p),
                nm_proc_command(p) ? nm_proc_command(p) : "");
    }
}

/* TEST_AFTER_EACH: a failed assert returns before its cleanup, so a job it
 * spawned stays registered and reddens a LATER case's count assertion with
 * no clue. Name the leaker here, at the point of leaking, then sweep so the
 * next case starts clean. */
static void tools_after_each(void)
{
    if (nm_proc_count() == 0)
        return;
    tools_dump_jobs("job_leak");
    fprintf(stderr,
            "      sweeping so the next case starts clean (a failed "
            "assert returns before its cleanup).\n");
    nm_proc_close_all();
}

/* ---------------------------------------------------------------- */
/* Registry                                                          */
/* ---------------------------------------------------------------- */

/* UTF-8 well-formedness scan, the property every tool output must
 * hold: a cut through a multi-byte character fails here. */
static int utf8_text_ok(const char *s)
{
    const unsigned char *b = (const unsigned char *)s;
    size_t n = strlen(s);
    for (size_t i = 0; i < n;) {
        unsigned char c = b[i];
        size_t need;
        if (c < 0x80)
            need = 1;
        else if (c >= 0xC2 && c <= 0xDF)
            need = 2;
        else if (c >= 0xE0 && c <= 0xEF)
            need = 3;
        else if (c >= 0xF0 && c <= 0xF4)
            need = 4;
        else
            return 0;
        if (i + need > n)
            return 0;
        for (size_t k = 1; k < need; k++)
            if ((b[i + k] & 0xC0) != 0x80)
                return 0;
        i += need;
    }
    return 1;
}

static void test_registry_defaults(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    ASSERT_NOT_NULL(ts);
    ASSERT_EQ(nm_toolset_len(ts), 11);
    ASSERT_NOT_NULL(nm_toolset_find(ts, "read_file"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "write_file"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "edit_file"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "list_dir"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "search_dir"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "run_command"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "exec_command"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "write_stdin"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "kill_job"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "web_search"));
    ASSERT_NOT_NULL(nm_toolset_find(ts, "web_fetch"));
    ASSERT_NULL(nm_toolset_find(ts, "nope"));
    nm_toolset_free(ts);
}

static void test_unknown_tool_error(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "bogus_tool", "{}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "bogus_tool") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_schema_json(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const char *json = nm_toolset_to_json(ts);
    ASSERT_NOT_NULL(json);
    /* Parses as an array of OpenAI function entries. */
    const char *err = NULL;
    NmJson *arr = nm_json_parse(json, strlen(json), &err);
    ASSERT_NOT_NULL(arr);
    ASSERT_EQ(nm_json_type(arr), NM_JSON_ARRAY);
    ASSERT_EQ(nm_json_len(arr), 11);
    NmJson *first = nm_json_at(arr, 0);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(first, "type")), "function");
    NmJson *fn = nm_json_get(first, "function");
    ASSERT_NOT_NULL(fn);
    ASSERT_NOT_NULL(nm_json_str(nm_json_get(fn, "name")));
    ASSERT_NOT_NULL(nm_json_get(fn, "parameters"));
    /* Cached: second call returns the same pointer. */
    ASSERT_TRUE(json == nm_toolset_to_json(ts));
    nm_json_free(arr);
    nm_toolset_free(ts);
}

/* The wire description of tool `name` in a serialized toolset, heap
 * copy ("" when absent) — the model's view, parsed back. */
static char *wire_field(const char *json, const char *name, const char *field)
{
    const char *err = NULL;
    NmJson *arr = nm_json_parse(json, strlen(json), &err);
    char *out = NULL;
    for (int i = 0; arr && i < (int)nm_json_len(arr); i++) {
        NmJson *fn = nm_json_get(nm_json_at(arr, i), "function");
        if (strcmp(nm_json_str(nm_json_get(fn, "name")), name) != 0)
            continue;
        if (strcmp(field, "parameters") == 0) {
            out = nm_json_dump(nm_json_get(fn, "parameters"));
        } else {
            out = strdup(nm_json_str(nm_json_get(fn, field)));
        }
    }
    nm_json_free(arr);
    return out ? out : strdup("");
}

/* A tool whose text quotes a timeout tells the model the value the tool
 * enforces NOW: the description is rendered from the config store, a
 * /config edit reaches the next serialization, and an unchanged config
 * returns the same bytes (a stable prefix). */
static void test_schema_json_renders_timeouts(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const char *j0 = nm_toolset_to_json(ts);
    char *base = strdup(j0);

    char *rc = wire_field(j0, "run_command", "description");
    char *ws = wire_field(j0, "web_search", "description");
    char *wf = wire_field(j0, "web_fetch", "description");
    char *wsd = wire_field(j0, "write_stdin", "description");
    char *wss = wire_field(j0, "write_stdin", "parameters");
    char *ex = wire_field(j0, "exec_command", "description");
    ASSERT_NOT_NULL(strstr(rc, "Inactivity timeout: 300000 ms (300 s)"));
    ASSERT_NOT_NULL(strstr(rc, "cannot be set per call"));
    ASSERT_NOT_NULL(strstr(ws, "Per-request timeout: 10000 ms (10 s)"));
    ASSERT_NOT_NULL(strstr(wf, "Per-request timeout: 30000 ms (30 s)"));
    ASSERT_NOT_NULL(strstr(wf, "cannot be set per call"));
    ASSERT_NOT_NULL(strstr(wsd, "up to 300000 ms (300 s)"));
    ASSERT_NOT_NULL(strstr(wss, "caps at 300000 ms"));
    ASSERT_NOT_NULL(strstr(ex, "default 10000 ms"));
    ASSERT_NOT_NULL(strstr(ex, "set per call"));
    free(rc);
    free(ws);
    free(wf);
    free(wsd);
    free(wss);
    free(ex);

    /* Unchanged config: same pointer, same bytes. */
    ASSERT_TRUE(j0 == nm_toolset_to_json(ts));

    /* Edit all three keys: the next serialization quotes them, and
     * nothing keeps the old numbers. */
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_RUN_COMMAND_TIMEOUT,
                                    "45000"),
              0);
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_POLL_TIMEOUT, "60000"),
              0);
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_SEARXNG_TIMEOUT, "2500"),
              0);
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_WEB_FETCH_TIMEOUT,
                                    "45000"),
              0);
    const char *j1 = nm_toolset_to_json(ts);
    ASSERT_TRUE(strcmp(j1, base) != 0);
    ASSERT_NULL(strstr(j1, "300000"));
    rc = wire_field(j1, "run_command", "description");
    ws = wire_field(j1, "web_search", "description");
    wf = wire_field(j1, "web_fetch", "description");
    wsd = wire_field(j1, "write_stdin", "description");
    wss = wire_field(j1, "write_stdin", "parameters");
    ASSERT_NOT_NULL(strstr(rc, "Inactivity timeout: 45000 ms (45 s)"));
    ASSERT_NOT_NULL(strstr(ws, "Per-request timeout: 2500 ms,"));
    ASSERT_NOT_NULL(strstr(wf, "Per-request timeout: 45000 ms (45 s),"));
    ASSERT_NOT_NULL(strstr(wsd, "up to 60000 ms (60 s)"));
    ASSERT_NOT_NULL(strstr(wss, "caps at 60000 ms"));
    free(rc);
    free(ws);
    free(wf);
    free(wsd);
    free(wss);
    ASSERT_TRUE(j1 == nm_toolset_to_json(ts));

    /* `off` says so plainly instead of quoting a number. */
    rc_set_budget("off");
    rc = wire_field(nm_toolset_to_json(ts), "run_command", "description");
    ASSERT_NOT_NULL(strstr(rc, "No timeout is configured"));
    ASSERT_NULL(strstr(rc, "Inactivity timeout"));
    free(rc);

    /* Back to defaults: byte-identical to the first serialization. */
    rc_set_budget(NULL);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_POLL_TIMEOUT);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_SEARXNG_TIMEOUT);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_WEB_FETCH_TIMEOUT);
    ASSERT_STR_EQ(nm_toolset_to_json(ts), base);

    free(base);
    nm_toolset_free(ts);
}

/* Every default tool defines a presentation emoji, and that emoji is
 * NOT part of the wire definition: the serialized "tools" array must
 * never carry it (the model sees name/description/parameters only). */
static void test_tool_emoji_presentation_only(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    ASSERT_NOT_NULL(ts);
    for (size_t i = 0; i < nm_toolset_len(ts); i++) {
        const NmTool *t = nm_toolset_get(ts, i);
        ASSERT_NOT_NULL(t);
        ASSERT_NOT_NULL(t->emoji);
        ASSERT_TRUE(t->emoji[0] != '\0');
    }

    const char *read_emoji = nm_toolset_find(ts, "read_file")->emoji;
    ASSERT_NOT_NULL(read_emoji);

    const char *json = nm_toolset_to_json(ts);
    ASSERT_NOT_NULL(json);
    /* No "emoji" key was invented, and no tool's glyph leaked. */
    ASSERT_NULL(strstr(json, "emoji"));
    for (size_t i = 0; i < nm_toolset_len(ts); i++) {
        const NmTool *t = nm_toolset_get(ts, i);
        ASSERT_NULL(strstr(json, t->emoji));
    }
    ASSERT_NULL(strstr(json, read_emoji));
    nm_toolset_free(ts);
}

/* ---------------------------------------------------------------- */
/* read_file                                                         */
/* ---------------------------------------------------------------- */

static void test_read_file_byte_exact(void)
{
    char *path = scratch_path("read1.txt");
    FILE *f = fopen(path, "wb");
    fputs("alpha\nbeta\r\ngamma", f); /* mixed endings, no trailing LF */
    fclose(f);

    /* Build the args as a JSON tree — raw snprintf of a Windows path
     * leaves the backslashes unescaped and the parser rejects the
     * whole object ("bad escape"). */
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* Byte-exact: CRLF survives, no trailing newline added. */
    ASSERT_TRUE(strstr(r.output, "alpha\nbeta\r\ngamma") != NULL);
    ASSERT_TRUE(strstr(r.output, "Output:") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_read_file_line_numbers_and_window(void)
{
    char *path = scratch_path("read2.txt");
    FILE *f = fopen(path, "wb");
    fputs("one\ntwo\nthree\nfour\nfive\n", f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "line_numbers", nm_json_new_bool(1));
    nm_json_set(jargs, "offset", nm_json_new_number(2));
    nm_json_set(jargs, "limit", nm_json_new_number(2));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    /* Lines 2-3 numbered; true file numbers (offset-relative). */
    ASSERT_TRUE(strstr(r.output, "     2\ttwo") != NULL);
    ASSERT_TRUE(strstr(r.output, "     3\tthree") != NULL);
    ASSERT_FALSE(strstr(r.output, "one") != NULL);
    ASSERT_FALSE(strstr(r.output, "five") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_read_file_missing(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r =
        nm_toolset_execute(ts, "read_file", "{\"path\":\"/no/such/file\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "cannot read") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The session's file ledger (file_ledger.h) through the tool: a read
 * whose bytes this conversation already holds answers with a POINTER
 * instead of a second copy, a file that is not what the session read
 * says so, and the model's own write is never reported as somebody
 * else's change. */
static void test_read_file_ledger_skips_a_repeat(void)
{
    char *path = scratch_path("ledger.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("alpha\nbeta\n", f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmFileLedger *l = nm_file_ledger_new();
    ASSERT_NOT_NULL(l);
    NmToolCtx ctx = { NULL, l, NULL };
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    /* The first read returns the content and is recorded. */
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, &ctx);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_TRUE(strstr(r.output, "alpha") != NULL);
    nm_tool_result_free(&r);

    /* The identical read again: the bytes are already in the
     * conversation, so the body points at them. */
    NmToolResult r2 = nm_toolset_execute(ts, "read_file", args, &ctx);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_TRUE(strstr(r2.output, "alpha") == NULL);
    ASSERT_TRUE(strstr(r2.output, "unchanged") != NULL);
    ASSERT_TRUE(strstr(r2.output, "not repeated here") != NULL);
    nm_tool_result_free(&r2);

    /* A different window is a different read: the content comes back. */
    NmJson *jw = nm_json_new_object();
    nm_json_set(jw, "path", nm_json_new_string(path));
    nm_json_set(jw, "limit", nm_json_new_number(1));
    char *wargs = nm_json_dump(jw);
    nm_json_free(jw);
    NmToolResult r3 = nm_toolset_execute(ts, "read_file", wargs, &ctx);
    ASSERT_EQ(r3.status, NM_TOOL_OK);
    ASSERT_TRUE(strstr(r3.output, "alpha") != NULL);
    nm_tool_result_free(&r3);
    free(wargs);

    /* The file changes on disk: the read returns the current content. */
    f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("alpha\nbeta\ngamma\n", f);
    fclose(f);
    NmToolResult r4 = nm_toolset_execute(ts, "read_file", args, &ctx);
    ASSERT_TRUE(strstr(r4.output, "gamma") != NULL);
    nm_tool_result_free(&r4);

    /* The model's own edit: the write is noted, so the read that
     * follows is NOT a change note (and the new content is returned). */
    NmJson *jedit = nm_json_new_object();
    nm_json_set(jedit, "path", nm_json_new_string(path));
    nm_json_set(jedit, "old_string", nm_json_new_string("gamma"));
    nm_json_set(jedit, "new_string", nm_json_new_string("delta"));
    char *eargs = nm_json_dump(jedit);
    nm_json_free(jedit);
    NmToolResult re = nm_toolset_execute(ts, "edit_file", eargs, &ctx);
    ASSERT_EQ(re.status, NM_TOOL_OK);
    nm_tool_result_free(&re);
    free(eargs);
    NmToolResult r5 = nm_toolset_execute(ts, "read_file", args, &ctx);
    ASSERT_TRUE(strstr(r5.output, "delta") != NULL);
    nm_tool_result_free(&r5);

    /* write_file tells the ledger too. */
    NmJson *jwrite = nm_json_new_object();
    nm_json_set(jwrite, "path", nm_json_new_string(path));
    nm_json_set(jwrite, "content", nm_json_new_string("epsilon\n"));
    char *wargs2 = nm_json_dump(jwrite);
    nm_json_free(jwrite);
    NmToolResult rw = nm_toolset_execute(ts, "write_file", wargs2, &ctx);
    ASSERT_EQ(rw.status, NM_TOOL_OK);
    nm_tool_result_free(&rw);
    free(wargs2);
    NmToolResult r6 = nm_toolset_execute(ts, "read_file", args, &ctx);
    ASSERT_TRUE(strstr(r6.output, "epsilon") != NULL);
    nm_tool_result_free(&r6);

    /* A read that returned NO content is not remembered, so repeating it
     * cannot be answered with "the content is already above": an offset
     * past the last line fails again, and an empty file still reports
     * itself as empty. */
    NmJson *jbad = nm_json_new_object();
    nm_json_set(jbad, "path", nm_json_new_string(path));
    nm_json_set(jbad, "offset", nm_json_new_number(999));
    char *badargs = nm_json_dump(jbad);
    nm_json_free(jbad);
    for (int i = 0; i < 2; i++) {
        NmToolResult rb = nm_toolset_execute(ts, "read_file", badargs, &ctx);
        ASSERT_EQ(rb.status, NM_TOOL_ERR);
        ASSERT_TRUE(strstr(rb.output, "past the last line") != NULL);
        nm_tool_result_free(&rb);
    }
    free(badargs);

    char *empty = scratch_path("ledger-empty.txt");
    FILE *ef = fopen(empty, "wb");
    ASSERT_NOT_NULL(ef);
    fclose(ef);
    NmJson *jempty = nm_json_new_object();
    nm_json_set(jempty, "path", nm_json_new_string(empty));
    char *eargs2 = nm_json_dump(jempty);
    nm_json_free(jempty);
    for (int i = 0; i < 2; i++) {
        NmToolResult re2 = nm_toolset_execute(ts, "read_file", eargs2, &ctx);
        ASSERT_EQ(re2.status, NM_TOOL_OK);
        nm_tool_result_free(&re2);
    }
    free(eargs2);
    free(empty);

    /* Without a ledger (a direct caller, a test) every read is a fresh
     * read: the zero verdict, the content, no skip. */
    NmToolResult r7 = nm_toolset_execute(ts, "read_file", args, NULL);
    ASSERT_TRUE(strstr(r7.output, "epsilon") != NULL);
    nm_tool_result_free(&r7);

    free(args);
    free(path);
    nm_file_ledger_free(l);
    nm_toolset_free(ts);
}

/* A 64x32 PNG header (the sniffer reads headers only, no decoder). */
static const unsigned char T_IMG_PNG[] = {
    0x89,
    'P',
    'N',
    'G',
    0x0d,
    0x0a,
    0x1a,
    0x0a, /* signature */
    0x00,
    0x00,
    0x00,
    0x0d,
    'I',
    'H',
    'D',
    'R', /* IHDR      */
    0x00,
    0x00,
    0x00,
    0x40, /* width 64  */
    0x00,
    0x00,
    0x00,
    0x20, /* height 32 */
};

/* A 64x32 WebP header (VP8X canvas): a container nevermore RECOGNISES
 * but the wire does not take. */
static const unsigned char T_IMG_WEBP[] = {
    'R', 'I', 'F', 'F', 22, 0, 0, 0, 'W', 'E', 'B', 'P',
    'V', 'P', '8', 'X',
    10, 0, 0, 0,      /* chunk size */
    0x00,             /* flags */
    0x00, 0x00, 0x00, /* reserved */
    0x3f, 0x00, 0x00, /* width  - 1 = 63 */
    0x1f, 0x00, 0x00  /* height - 1 = 31 */
};

/* SOI + a COM segment and NO SOF anywhere: recognised, unsizable. */
static const unsigned char T_IMG_JPEG_NOSOF[] = {
    0xff, 0xd8, 0xff, 0xfe, 0x00, 0x06, 'c', 'c', 'c', 'c'
};

/* Build a 64x32 JPEG whose SOF sits PAST a 64-byte head probe (78
 * bytes of COM segment in front of it) — the shape of every real camera
 * JPEG, since EXIF/APP segments precede SOF. Recognition must come from
 * the SOI; only a deeper read can size it. (Same builder as
 * test_image.c's.) */
static size_t make_jpeg_far(unsigned char *buf, size_t cap)
{
    if (cap < 93)
        return 0;
    size_t o = 0;
    buf[o++] = 0xff;
    buf[o++] = 0xd8; /* SOI */
    buf[o++] = 0xff;
    buf[o++] = 0xfe; /* COM */
    buf[o++] = 0x00;
    buf[o++] = 0x50; /* segment length 80 */
    memset(buf + o, 'c', 78);
    o += 78;
    buf[o++] = 0xff;
    buf[o++] = 0xc0; /* SOF0 */
    buf[o++] = 0x00;
    buf[o++] = 0x11; /* length 17 */
    buf[o++] = 0x08; /* precision */
    buf[o++] = 0x00;
    buf[o++] = 0x20; /* height 32 */
    buf[o++] = 0x00;
    buf[o++] = 0x40; /* width 64 */
    return o;
}

/* One read_file call on a path, with the JSON built for us. */
static NmToolResult read_file_at(const char *path)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    nm_toolset_free(ts);
    return r;
}

/* read_file on a supported image captures the bytes: the result
 * carries the file's bytes byte-equal and a one-line summary (name ·
 * format · dims · size), so the agent can fan
 * the image out and the model reads what happened. */
static void test_read_file_image_branch(void)
{
    char *path = scratch_path("shot.png");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(T_IMG_PNG, 1, sizeof(T_IMG_PNG), f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* the one-line summary names the file, format, dims and size */
    ASSERT_TRUE(strstr(r.output, "shot.png") != NULL);
    ASSERT_TRUE(strstr(r.output, "PNG") != NULL);
    ASSERT_TRUE(strstr(r.output, "64x32") != NULL);
    ASSERT_TRUE(strstr(r.output, "24 B") != NULL);
    /* the captured bytes are byte-equal to the file, and the alt is the
     * base name */
    ASSERT_NOT_NULL(r.image);
    ASSERT_EQ(r.image_len, sizeof(T_IMG_PNG));
    ASSERT_TRUE(memcmp(r.image, T_IMG_PNG, sizeof(T_IMG_PNG)) == 0);
    ASSERT_STR_EQ(r.image_alt, "shot.png");
    /* The result carries the one shape like every other read: the
     * status line, then the summary as the body (it used to be a bare
     * body with no status line, the one read_file path that skipped the
     * convention). */
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 0\nOutput:\n",
                        35) == 0);

    nm_tool_result_free(&r);
    ASSERT_NULL(r.image); /* freed with the result */
    remove(path);
    free(path);
    nm_toolset_free(ts);
}

/* The image branch wins over the window args (D3): offset/limit/
 * line_numbers are text concepts, and on a 24-byte image an offset=2
 * window would error "past the last line" — the image is the answer. */
static void test_read_file_image_branch_beats_window_args(void)
{
    char *path = scratch_path("shot2.png");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(T_IMG_PNG, 1, sizeof(T_IMG_PNG), f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "offset", nm_json_new_number(2));
    nm_json_set(jargs, "limit", nm_json_new_number(1));
    nm_json_set(jargs, "line_numbers", nm_json_new_bool(1));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.image);
    ASSERT_TRUE(strstr(r.output, "past the last line") == NULL);
    ASSERT_TRUE(strstr(r.output, "PNG 64x32") != NULL);

    nm_tool_result_free(&r);
    remove(path);
    free(path);
    nm_toolset_free(ts);
}

/* An image over the wire cap is refused with both sizes named: the
 * probe stats the file (a SPARSE file here — the probe never reads it
 * whole), so the refusal is cheap and honest. */
static void test_read_file_image_too_large(void)
{
    char *path = scratch_path("big.png");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(T_IMG_PNG, 1, sizeof(T_IMG_PNG), f);
    ASSERT_EQ(fseek(f, (long)NM_IMAGE_MAX_WIRE_BYTES, SEEK_SET), 0);
    fputc('x', f); /* file_bytes == cap + 1 */
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "too large to attach") != NULL);
    ASSERT_TRUE(strstr(r.output, "big.png") != NULL);
    /* both sizes: the file's (8.0 MiB) and the cap's (8.0 MiB) */
    ASSERT_TRUE(strstr(r.output, "8.0 MiB") != NULL);
    ASSERT_NULL(r.image);
    ASSERT_EQ(r.image_len, 0u);

    nm_tool_result_free(&r);
    remove(path);
    free(path);
    nm_toolset_free(ts);
}

/* A binary file with no known container falls through to the text path,
 * which refuses it — and NAMES what it can: a common container by magic,
 * plain "binary file" for a NUL/control head, and the precise UTF-8
 * wording only for a file that is otherwise text with a stray bad byte.
 * No image is carried (the image branch must not claim an unrecognised
 * file). */
static void test_read_file_binary_names_what_it_is(void)
{
    static const struct
    {
        const char *name;
        const char *bytes;
        size_t len;
        const char *want;
    } cases[] = {
        /* sizeof, not strlen: a magic can carry NULs (MP4's box size).
         * Each case carries a stray high byte too, the way the real file
         * does — the text path only classifies what is not valid UTF-8,
         * and a short head of ASCII magic can be perfectly valid. */
        { "doc.pdf", "%PDF-1.7\n%\xe2\xe3\xcf\xd3\n",
          sizeof("%PDF-1.7\n%\xe2\xe3\xcf\xd3\n") - 1, "PDF document" },
        { "arch.zip", "PK\x03\x04\x14\x00\x00\x00\xff",
          sizeof("PK\x03\x04\x14\x00\x00\x00\xff") - 1, "ZIP archive" },
        { "prog.bin", "\x7f"
                      "ELF\x02\x01\x01\x00\xff",
          sizeof("\x7f"
                 "ELF\x02\x01\x01\x00\xff") -
              1,
          "ELF binary" },
        { "clip.mp4", "\x00\x00\x00\x18"
                      "ftypmp42\xff",
          sizeof("\x00\x00\x00\x18"
                 "ftypmp42\xff") -
              1,
          "ISO media (MP4/MOV)" },
        /* no magic, but a NUL in the head: still not text */
        { "blob.bin", "\xff\xfe\x00\x01\x80",
          sizeof("\xff\xfe\x00\x01\x80") - 1, "binary file" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *path = scratch_path(cases[i].name);
        FILE *f = fopen(path, "wb");
        ASSERT_NOT_NULL(f);
        fwrite(cases[i].bytes, 1, cases[i].len, f);
        fclose(f);

        NmToolResult r = read_file_at(path);

        ASSERT_EQ(r.status, NM_TOOL_ERR);
        ASSERT_NOT_NULL(r.output);
        ASSERT_TRUE(strstr(r.output, cases[i].want) != NULL);
        ASSERT_TRUE(strstr(r.output, path) != NULL);
        /* the text path's line is not what a reader gets for these */
        ASSERT_TRUE(strstr(r.output, "not valid UTF-8") == NULL);
        ASSERT_NULL(r.image);

        nm_tool_result_free(&r);
        remove(path);
        free(path);
    }

    /* ...and a file that IS text with one stray bad byte keeps the
     * precise wording: the message must not overclaim */
    char *path = scratch_path("latin1.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("hello w\xffrld\n", f);
    fclose(f);

    NmToolResult r = read_file_at(path);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "not valid UTF-8") != NULL);
    ASSERT_TRUE(strstr(r.output, "binary file") == NULL);

    nm_tool_result_free(&r);
    remove(path);
    free(path);
}

/* A container we RECOGNISE but the wire does not take gets the tool's
 * THIRD answer: named (container, dims, size) with what would work, and
 * never the text path — where a binary reports "not valid UTF-8" and
 * the model is left to guess its way out (observed live: it shelled out
 * to ImageMagick). Nothing is attached, and the text path is not
 * reached. */
static void test_read_file_unsupported_container(void)
{
    char *path = scratch_path("shot.webp");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(T_IMG_WEBP, 1, sizeof(T_IMG_WEBP), f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    /* what it is: base name, container, dims, size */
    ASSERT_TRUE(strstr(r.output, "shot.webp") != NULL);
    ASSERT_TRUE(strstr(r.output, "WebP 64x32") != NULL);
    ASSERT_TRUE(strstr(r.output, "30 B") != NULL);
    /* what would work, and the text path's line is NOT it */
    ASSERT_TRUE(strstr(r.output, "not an attachable container") != NULL);
    ASSERT_TRUE(strstr(r.output, "convert it first") != NULL);
    ASSERT_TRUE(strstr(r.output, "not valid UTF-8") == NULL);
    /* nothing was captured */
    ASSERT_NULL(r.image);
    ASSERT_EQ(r.image_len, 0u);

    nm_tool_result_free(&r);
    remove(path);
    free(path);
    nm_toolset_free(ts);
}

/* A JPEG whose SOF sits PAST the 64-byte head probe still ATTACHES: the
 * head answers the container, the full probe answers the dimensions.
 * Every real camera JPEG is shaped like this (EXIF/APP segments precede
 * SOF), so before this the image branch never saw one — the file fell
 * into the text path and came back "file is not valid UTF-8". */
static void test_read_file_jpeg_metadata_before_sof(void)
{
    unsigned char buf[128];
    size_t len = make_jpeg_far(buf, sizeof(buf));
    ASSERT_TRUE(len > 64);

    char *path = scratch_path("far.jpg");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(buf, 1, len, f);
    fclose(f);

    NmToolResult r = read_file_at(path);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "JPEG 64x32") != NULL);
    ASSERT_TRUE(strstr(r.output, "not valid UTF-8") == NULL);
    ASSERT_NOT_NULL(r.image);
    ASSERT_EQ(r.image_len, len);
    ASSERT_TRUE(memcmp(r.image, buf, len) == 0);
    ASSERT_STR_EQ(r.image_alt, "far.jpg");

    nm_tool_result_free(&r);
    remove(path);
    free(path);
}

/* A recognised container with no dimensions to be had (a truncated
 * image): named, not handed to the text path, and nothing attached. */
static void test_read_file_image_without_dimensions(void)
{
    char *path = scratch_path("cut.jpg");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(T_IMG_JPEG_NOSOF, 1, sizeof(T_IMG_JPEG_NOSOF), f);
    fclose(f);

    NmToolResult r = read_file_at(path);

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "cut.jpg") != NULL);
    ASSERT_TRUE(strstr(r.output, "JPEG") != NULL);
    ASSERT_TRUE(strstr(r.output, "dimensions could not be read") != NULL);
    ASSERT_TRUE(strstr(r.output, "not valid UTF-8") == NULL);
    ASSERT_NULL(r.image);

    nm_tool_result_free(&r);
    remove(path);
    free(path);
}

/* read_file's description names the attachable set in prose. It is a
 * const literal, so it cannot interpolate the runtime list — pin it to
 * the set the code actually has, so adding a container cannot leave the
 * model reading a stale list (the refusal line builds its own from the
 * same source and cannot drift). */
static void test_read_file_description_names_the_attachable_set(void)
{
    char list[NM_IMAGE_DESC_MAX];
    nm_image_attachable_list(list, sizeof(list));
    ASSERT_STR_EQ(list, "PNG/JPEG/GIF");
    ASSERT_NOT_NULL(nm_tool_read_file.description);
    ASSERT_NOT_NULL(strstr(nm_tool_read_file.description, list));
}

/* The description leads with the image case. The model reads its tool
 * list to find out how to LOOK at something, and a "Read a UTF-8 text
 * file" opening reads as a text tool — the 2026-10-11 wire spent 116
 * requests on `magick ... txt:` pixel dumps and ASCII art with
 * read_file-on-a-PNG never once tried. The pin is the PROPERTY, not the
 * prose: the image case is stated before the text case.
 *
 * The capability is stated as the model's own act ("you see it"), which
 * is the second half of the same property: the 2026-10-28 wire had
 * gemini-3.8-flash read a PNG here and answer "I cannot see images"
 * with the picture in the next request, so a description that only says
 * the image is "attached to the conversation" is not enough — the
 * attachment has to be said to reach the model. */
static void test_read_file_description_leads_with_the_image_case(void)
{
    const char *desc = nm_tool_read_file.description;
    ASSERT_NOT_NULL(desc);
    const char *img = strstr(desc, "image");
    const char *text = strstr(desc, "UTF-8");
    ASSERT_NOT_NULL(img);
    ASSERT_NOT_NULL(text);
    ASSERT_TRUE(img < text);
    ASSERT_TRUE(strstr(desc, "shown to you") != NULL);
}

/* A text file carries no image (the common case: every textual tool). */
static void test_read_file_text_has_no_image(void)
{
    char *path = scratch_path("plain.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("just text\n", f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NULL(r.image);
    ASSERT_EQ(r.image_len, 0u);
    ASSERT_STR_EQ(r.image_alt, "");

    nm_tool_result_free(&r);
    remove(path);
    free(path);
    nm_toolset_free(ts);
}

/* A file past the output budget: read_file keeps the head, drops the
 * tail, and names the resume offset. The tail must NOT reappear — the
 * old 70/30 head/tail split re-included it. */
static void test_read_file_truncates_with_resume_marker(void)
{
    char *path = scratch_path("read_big.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    for (int i = 1; i <= 4000; i++)
        fprintf(f, "line %04d\n", i);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* Head kept... */
    ASSERT_TRUE(strstr(r.output, "line 0001") != NULL);
    /* ...tail dropped (no head/tail re-inclusion)... */
    ASSERT_TRUE(strstr(r.output, "line 4000") == NULL);
    /* ...and the resumable marker names the dropped range + offset. */
    ASSERT_TRUE(strstr(r.output, "lines ") != NULL);
    ASSERT_TRUE(strstr(r.output, "Use offset=") != NULL);
    /* Whole result — window plus marker — stays inside the budget
     * (the prefix/status line is the only slack). */
    ASSERT_TRUE(strlen(r.output) < (size_t)NM_TOOL_MAX_OUTPUT + 64);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The marker's count is the number of lines actually omitted, and a
 * window that reaches the last line omits nothing: no marker. Two
 * bugs lived here — a final LF counted a phantom trailing line, so a
 * COMPLETE read of a well-formed file claimed "lines N-N omitted (1
 * line)"; and a limit-truncated window forced the count to 0, printing
 * the self-contradictory "lines 4-5 omitted (0 lines)". */
static void test_read_file_resume_marker_counts_omitted_lines(void)
{
    char *path = scratch_path("read3.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("one\ntwo\nthree\nfour\nfive\n", f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs;
    char *args;
    NmToolResult r;

    /* Window lines 2-3 of 5: lines 4-5 are omitted, and the marker
     * says so ("Use offset=4" resumes at the first dropped line). */
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "offset", nm_json_new_number(2));
    nm_json_set(jargs, "limit", nm_json_new_number(2));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "two") != NULL);
    ASSERT_TRUE(strstr(r.output,
                       "... lines 4-5 omitted (2 lines). "
                       "Use offset=4 to resume ...") != NULL);
    nm_tool_result_free(&r);

    /* The same window ending AT the last line omits nothing. */
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "offset", nm_json_new_number(4));
    nm_json_set(jargs, "limit", nm_json_new_number(2));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "four") != NULL);
    ASSERT_TRUE(strstr(r.output, "five") != NULL);
    ASSERT_TRUE(strstr(r.output, "omitted") == NULL);
    nm_tool_result_free(&r);

    /* A whole small file: every line, no marker. */
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_TRUE(strstr(r.output, "one") != NULL);
    ASSERT_TRUE(strstr(r.output, "five") != NULL);
    ASSERT_TRUE(strstr(r.output, "omitted") == NULL);
    nm_tool_result_free(&r);

    /* An offset past the last line is an error naming the real line
     * count (5, not the phantom 6). */
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "offset", nm_json_new_number(6));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "offset 6 is past the last line (5)") !=
                NULL);
    /* The finding behind the message: the file is SHORTER than the
     * offset, and it is not a truncation — nothing of the file was
     * withheld. */
    nm_tool_result_free(&r);

    free(path);
    nm_toolset_free(ts);
}

/* An empty file is COMPLETE (distinct from any truncation), and a path
 * that is not a readable file must FAIL the read. The directory case is
 * the reason the read is checked for its error flag: a directory opens
 * fine and yields zero bytes with EISDIR on glibc, so it used to read as
 * an empty file. */
static void test_read_file_empty_and_directory(void)
{
    char *path = scratch_path("read_empty.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fclose(f); /* zero bytes */

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "(empty)") != NULL);
    nm_tool_result_free(&r);

    /* A directory is not an empty file: it is named as one, so the
     * model reaches for list_dir instead of re-reading. */
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(scratch_dir()));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "it is a directory") != NULL);
    ASSERT_TRUE(strstr(r.output, "list_dir") != NULL);
    ASSERT_TRUE(strstr(r.output, "(empty)") == NULL);
    nm_tool_result_free(&r);

    nm_toolset_free(ts);
}

/* ---------------------------------------------------------------- */
/* edit_file                                                         */
/* ---------------------------------------------------------------- */

static void test_edit_file_unique_replace(void)
{
    char *path = scratch_path("edit1.txt");
    FILE *f = fopen(path, "wb");
    fputs("int x = 1;\nint y = 2;\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("int x = 1;"));
    nm_json_set(jargs, "new_string", nm_json_new_string("int x = 42;"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    /* Verify the file on disk. */
    char *back = scratch_path("edit1.txt");
    FILE *g = fopen(back, "rb");
    ASSERT_NOT_NULL(g);
    char buf[256];
    size_t n = fread(buf, 1, sizeof(buf) - 1, g);
    buf[n] = '\0';
    fclose(g);
    free(back);
    ASSERT_STR_EQ(buf, "int x = 42;\nint y = 2;\n");
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The wire form of a non-BMP character in tool args is a surrogate
 * pair. It must reach the file as the 4-byte UTF-8 form: encoded
 * half-by-half the escapes landed as CESU-8 (ED A0 BD ED B8 80),
 * invalid UTF-8 that read_file then refused — the 2026-09-18 report. */
static void test_edit_file_writes_astral_escaping(void)
{
    char *path = scratch_path("astral.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("hello world\n", f);
    fclose(f);

    /* Raw wire args: nm_json_parse is part of the path under test, so
     * building them with nm_json_set would hide the bug. The path
     * rides through nm_json_dump, keeping Windows backslashes escaped
     * (the fixture lesson). */
    NmJson *jp = nm_json_new_string(path);
    char *path_json = nm_json_dump(jp);
    nm_json_free(jp);
    ASSERT_NOT_NULL(path_json);
    size_t args_cap = strlen(path_json) + 128;
    char *args = malloc(args_cap);
    ASSERT_NOT_NULL(args);
    snprintf(args, args_cap,
             "{\"path\":%s,\"old_string\":\"hello\","
             "\"new_string\":\"hi \\ud83d\\ude00\"}",
             path_json);
    free(path_json);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);

    FILE *g = fopen(path, "rb");
    ASSERT_NOT_NULL(g);
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, g);
    buf[n] = '\0';
    fclose(g);
    ASSERT_STR_EQ(buf, "hi \xf0\x9f\x98\x80 world\n");

    /* The file the edit wrote is readable again. */
    NmJson *ja = nm_json_new_object();
    nm_json_set(ja, "path", nm_json_new_string(path));
    char *rargs = nm_json_dump(ja);
    nm_json_free(ja);
    r = nm_toolset_execute(ts, "read_file", rargs, NULL);
    free(rargs);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_edit_file_ambiguous_fails_loudly(void)
{
    char *path = scratch_path("edit2.txt");
    FILE *f = fopen(path, "wb");
    fputs("tok\ntok\ntok\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("tok"));
    nm_json_set(jargs, "new_string", nm_json_new_string("zap"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    /* Names the match lines; the file is untouched. */
    ASSERT_TRUE(strstr(r.output, "3 times") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);

    char *back = scratch_path("edit2.txt");
    FILE *g = fopen(back, "rb");
    ASSERT_NOT_NULL(g);
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, g);
    buf[n] = '\0';
    fclose(g);
    free(back);
    ASSERT_STR_EQ(buf, "tok\ntok\ntok\n");
}

static void test_edit_file_replace_all(void)
{
    char *path = scratch_path("edit3.txt");
    FILE *f = fopen(path, "wb");
    fputs("tok\ntok\ntok\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("tok"));
    nm_json_set(jargs, "new_string", nm_json_new_string("zap"));
    nm_json_set(jargs, "replace_all", nm_json_new_bool(1));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);

    char *back = scratch_path("edit3.txt");
    FILE *g = fopen(back, "rb");
    ASSERT_NOT_NULL(g);
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, g);
    buf[n] = '\0';
    fclose(g);
    free(back);
    ASSERT_STR_EQ(buf, "zap\nzap\nzap\n");
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_edit_file_no_match(void)
{
    char *path = scratch_path("edit4.txt");
    FILE *f = fopen(path, "wb");
    fputs("content\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("not there"));
    nm_json_set(jargs, "new_string", nm_json_new_string("x"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_TRUE(strstr(r.output, "no match") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_edit_file_multiline_literal(void)
{
    char *path = scratch_path("edit5.txt");
    FILE *f = fopen(path, "wb");
    fputs("a\nb\nc\n", f);
    fclose(f);

    /* Multiline old_string with an embedded newline is one literal. */
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("a\nb"));
    nm_json_set(jargs, "new_string", nm_json_new_string("z"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);

    char *back = scratch_path("edit5.txt");
    FILE *g = fopen(back, "rb");
    ASSERT_NOT_NULL(g);
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, g);
    buf[n] = '\0';
    fclose(g);
    free(back);
    ASSERT_STR_EQ(buf, "z\nc\n");
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* Regression: the mini-diff of the replaced span used to be sized as
 * olen + nlen + 16, but a multi-line new_string needs a marker and a
 * terminator per fragment (2n + 1 bytes); the body buffer overran and
 * the free() after it aborted with "free(): corrupted unsorted chunks"
 * (caught by the 4b session, 2026-09-17). Heap-corruption bugs only
 * show under a sanitizer — keep this multi-line and run test_tools
 * under ASan. */
static void test_edit_file_multiline_diff_fits(void)
{
    char *path = scratch_path("edit6.txt");
    FILE *f = fopen(path, "wb");
    fputs("MARK\n", f);
    for (int i = 0; i < 39; i++)
        fputs("line\n", f);
    fclose(f);

    /* 300 LF-separated fragments: 599 content bytes but 299 newlines,
     * so the rendering needs ~2x the span. */
    char repl[700];
    size_t n = 0;
    for (int i = 0; i < 300; i++) {
        if (i)
            repl[n++] = '\n';
        repl[n++] = 'x';
    }
    repl[n] = '\0';

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("MARK"));
    nm_json_set(jargs, "new_string", nm_json_new_string(repl));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    free(path);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* The diff is present and complete: 300 '+' lines. */
    size_t plus = 0;
    for (const char *p = r.output; (p = strchr(p, '+')); p++)
        plus++;
    ASSERT_TRUE(plus >= 300);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* ---------------------------------------------------------------- */
/* write_file                                                        */
/* ---------------------------------------------------------------- */

/* Slurp a whole file into `buf` (NUL-terminated); byte count or -1. */
static long slurp_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    return (long)n;
}

/* Does `dir` hold one of write_atomic's stranded tmp files? Rides the
 * shipped list_dir (no second directory walker in the test), so the
 * check is the same on POSIX and Windows. */
static int dir_has_stray_tmp(const char *dir)
{
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(dir));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "list_dir", args, NULL);
    free(args);
    int found = r.output && strstr(r.output, ".tmp-") != NULL;
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    return found;
}

static void test_write_file_creates_byte_exact(void)
{
    char *path = scratch_path("write1.txt");
    remove(path); /* created, not overwritten */

    /* UTF-8, a CRLF pair, and NO trailing newline: all of it must
     * survive verbatim (byte-exact means no newline translation). */
    const char *content = "alpha\nbeta\r\ngamma \xf0\x9f\x98\x80";
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string(content));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Wrote ") != NULL);
    ASSERT_TRUE(strstr(r.output, "(created") != NULL);
    /* The content is NOT echoed back — the result is a summary. */
    ASSERT_TRUE(strstr(r.output, "gamma") == NULL);
    nm_tool_result_free(&r);

    char buf[128];
    long n = slurp_file(path, buf, sizeof(buf));
    ASSERT_EQ(n, (long)strlen(content));
    ASSERT_STR_EQ(buf, content);
    /* created, 3 lines, and the missing final newline is reported. */
    ASSERT_TRUE(!dir_has_stray_tmp(scratch_dir()));
    free(path);
    nm_toolset_free(ts);
}

static void test_write_file_overwrites_and_reports(void)
{
    char *path = scratch_path("write2.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("old content here\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("new\nlines\n"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "(overwrote 17 bytes)") != NULL);
    ASSERT_TRUE(strstr(r.output, "10 bytes, 2 lines") != NULL);
    nm_tool_result_free(&r);

    char buf[64];
    slurp_file(path, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "new\nlines\n");
    free(path);
    nm_toolset_free(ts);
}

/* An empty content is legal and distinct from the absent key: it
 * truncates (or creates) a zero-byte file. */
static void test_write_file_empty_content_truncates(void)
{
    char *path = scratch_path("write3.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("delete me\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string(""));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "0 bytes, 0 lines") != NULL);
    ASSERT_TRUE(strstr(r.output, "overwrote 10 bytes") != NULL);
    nm_tool_result_free(&r);

    char buf[64];
    long n = slurp_file(path, buf, sizeof(buf));
    ASSERT_EQ(n, 0);
    free(path);
    nm_toolset_free(ts);
}

/* A one-line file with no final LF: "1 line" (singular) and the
 * omission is called out. */
static void test_write_file_reports_singular_line(void)
{
    char *path = scratch_path("write4.txt");
    remove(path);
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("abc"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "3 bytes, 1 line ") != NULL);
    ASSERT_TRUE(strstr(r.output, "; no trailing newline") != NULL);
    nm_tool_result_free(&r);
    free(path);
    nm_toolset_free(ts);
}

/* A relative path resolves against the `workdir' arg (the family's
 * plumbing), not the process CWD. */
static void test_write_file_workdir_relative_path(void)
{
    char *dir = scratch_sub_dir("write_dir");
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string("rel.txt"));
    nm_json_set(jargs, "workdir", nm_json_new_string(dir));
    nm_json_set(jargs, "content", nm_json_new_string("rel\n"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);

    char *path = scratch_in(dir, "rel.txt");
    char buf[32];
    long n = slurp_file(path, buf, sizeof(buf));
    ASSERT_EQ(n, 4);
    ASSERT_STR_EQ(buf, "rel\n");
    free(path);
    free(dir);
    nm_toolset_free(ts);
}

/* A missing parent directory REFUSES (and names the fix) instead of
 * materializing a tree of typos. */
static void test_write_file_missing_parent_refuses(void)
{
    char *path = scratch_path("no_such_dir_here/file.txt");
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("x"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "no such directory") != NULL);
    ASSERT_TRUE(strstr(r.output, "no_such_dir_here") != NULL);
    ASSERT_TRUE(strstr(r.output, "mkdir -p") != NULL);
    nm_tool_result_free(&r);

    /* Nothing was created. */
    FILE *f = fopen(path, "rb");
    ASSERT_NULL(f);
    free(path);
    nm_toolset_free(ts);
}

/* The absent `content' key is a validation error, distinct from "" —
 * and the path arg is validated too. */
static void test_write_file_missing_args(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *path = scratch_path("write5.txt");
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "missing content") != NULL);
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "write_file", "{\"content\":\"x\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "missing or empty path") != NULL);
    nm_tool_result_free(&r);
    free(path);
    nm_toolset_free(ts);
}

#ifndef _WIN32
/* The seam's reason for existing: a write that cannot complete must
 * leave the ORIGINAL file intact — the in-place `fopen "wb"` would have
 * truncated it before failing. A read-only DIRECTORY makes the tmp
 * create fail; the target is untouched and no `.tmp-*` is stranded.
 * Root bypasses directory permissions, so skip there (the behavior is
 * covered on every non-root CI runner). */
static void test_write_file_failed_write_keeps_original(void)
{
    if (geteuid() == 0)
        return; /* permission bits are not enforced for root */
    char *dir = scratch_sub_dir("write_ro_dir");
    char *path = scratch_in(dir, "keep.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("PRECIOUS\n", f);
    fclose(f);

    ASSERT_EQ(chmod(dir, 0500), 0);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("CLOBBERED\n"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);

    chmod(dir, 0755); /* restore before asserting so cleanup works */

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "cannot write") != NULL);
    nm_tool_result_free(&r);
    ASSERT_TRUE(!dir_has_stray_tmp(dir));

    char buf[64];
    long n = slurp_file(path, buf, sizeof(buf));
    ASSERT_EQ(n, 9);
    ASSERT_STR_EQ(buf, "PRECIOUS\n");
    free(path);
    free(dir);
    nm_toolset_free(ts);
}
#endif /* !_WIN32 */

/* The seam's OTHER half (2026-10-09): a rename replaces the inode, so
 * the target's metadata has to be carried onto the replacement or it is
 * silently gone. The bug this pins: a 0755 script edited to 0644, and a
 * 0600 file made world-readable. */

#ifndef _WIN32
/* edit_file and write_file both, over the three modes that matter: the
 * exec bit (the reported bug), a private file, and 0664 — the last under
 * umask 077, which is what proves fchmod does the work (open's mode
 * argument is masked, so it alone would give 0600). */
static void test_write_seam_preserves_mode(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    static const struct
    {
        const char *name;
        mode_t mode;
    } cases[] = {
        { "mode_exec.sh", 0755 },
        { "mode_private.txt", 0600 },
        { "mode_group.txt", 0664 },
    };
    mode_t um = umask(077); /* process-global: restored before returning */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *path = scratch_path(cases[i].name);
        FILE *f = fopen(path, "wb");
        ASSERT_NOT_NULL(f);
        fputs("old\n", f);
        fclose(f);
        ASSERT_EQ(chmod(path, cases[i].mode), 0);

        NmJson *jargs = nm_json_new_object();
        nm_json_set(jargs, "path", nm_json_new_string(path));
        nm_json_set(jargs, "old_string", nm_json_new_string("old"));
        nm_json_set(jargs, "new_string", nm_json_new_string("new"));
        char *args = nm_json_dump(jargs);
        nm_json_free(jargs);
        NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
        free(args);
        ASSERT_EQ(r.status, NM_TOOL_OK);
        nm_tool_result_free(&r);

        struct stat st;
        ASSERT_EQ(stat(path, &st), 0);
        ASSERT_EQ(st.st_mode & 07777, cases[i].mode);
        /* the content really changed: a preserved mode on an untouched
         * file would pass the line above for the wrong reason */
        char buf[32];
        ASSERT_EQ(slurp_file(path, buf, sizeof(buf)), 4);
        ASSERT_STR_EQ(buf, "new\n");
        free(path);
    }
    umask(um);

    /* write_file's overwrite rides the same seam. */
    char *path = scratch_path("mode_write.sh");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("#!/bin/sh\necho one\n", f);
    fclose(f);
    ASSERT_EQ(chmod(path, 0755), 0);
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("#!/bin/sh\necho two\n"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);
    struct stat st;
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_EQ(st.st_mode & 07777, (mode_t)0755);
    free(path);

    /* A NEW file is the usual create mode: umask still applies to it
     * (0666 & ~077 = 0600), so the seam is not "copy a mode" everywhere. */
    char *fresh = scratch_path("mode_fresh.txt");
    remove(fresh);
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(fresh));
    nm_json_set(jargs, "content", nm_json_new_string("new\n"));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    mode_t um2 = umask(077);
    r = nm_toolset_execute(ts, "write_file", args, NULL);
    umask(um2);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);
    ASSERT_EQ(stat(fresh, &st), 0);
    ASSERT_EQ(st.st_mode & 07777, (mode_t)0600);
    free(fresh);

    ASSERT_TRUE(!dir_has_stray_tmp(scratch_dir()));
    nm_toolset_free(ts);
}

/* read_file follows a symlink (fopen does), so the write must too: a
 * rename onto the link replaces the link and reports an edit that never
 * touched the file. The tmp belongs beside the TARGET as well (both
 * directories are checked for strays). */
static void test_write_follows_symlink(void)
{
    char *dir_a = scratch_sub_dir("link_dir");
    char *dir_b = scratch_sub_dir("link_target_dir");
    char *target = scratch_in(dir_b, "target.txt");
    char *link = scratch_in(dir_a, "link.txt");
    FILE *f = fopen(target, "wb");
    ASSERT_NOT_NULL(f);
    fputs("value = old\n", f);
    fclose(f);
    remove(link);
    ASSERT_EQ(symlink(target, link), 0);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(link));
    nm_json_set(jargs, "old_string", nm_json_new_string("old"));
    nm_json_set(jargs, "new_string", nm_json_new_string("new"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);

    struct stat lst;
    ASSERT_EQ(lstat(link, &lst), 0);
    ASSERT_TRUE(S_ISLNK(lst.st_mode)); /* the link is still a link */
    char buf[64];
    ASSERT_EQ(slurp_file(target, buf, sizeof(buf)), 12);
    ASSERT_STR_EQ(buf, "value = new\n");
    ASSERT_TRUE(!dir_has_stray_tmp(dir_a));
    ASSERT_TRUE(!dir_has_stray_tmp(dir_b));

    /* A DANGLING link: fopen creates the TARGET (the link's own
     * directory is the base for a relative target), so the write must
     * land there — realpath alone cannot, and renaming over the link
     * would destroy it. */
    char *missing = scratch_in(dir_a, "created.txt");
    char *dangling = scratch_in(dir_a, "dangling.txt");
    remove(missing);
    remove(dangling);
    ASSERT_EQ(symlink("created.txt", dangling), 0);
    NmJson *j2 = nm_json_new_object();
    nm_json_set(j2, "path", nm_json_new_string(dangling));
    nm_json_set(j2, "content", nm_json_new_string("made\n"));
    char *a2 = nm_json_dump(j2);
    nm_json_free(j2);
    r = nm_toolset_execute(ts, "write_file", a2, NULL);
    free(a2);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);
    ASSERT_EQ(lstat(dangling, &lst), 0);
    ASSERT_TRUE(S_ISLNK(lst.st_mode));
    ASSERT_EQ(slurp_file(missing, buf, sizeof(buf)), 5);
    ASSERT_STR_EQ(buf, "made\n");

    /* A cycle is refused like the kernel's ELOOP — never renamed over. */
    char *c1 = scratch_in(dir_a, "cycle1");
    char *c2 = scratch_in(dir_a, "cycle2");
    remove(c1);
    remove(c2);
    ASSERT_EQ(symlink("cycle2", c1), 0);
    ASSERT_EQ(symlink("cycle1", c2), 0);
    NmJson *j3 = nm_json_new_object();
    nm_json_set(j3, "path", nm_json_new_string(c1));
    nm_json_set(j3, "content", nm_json_new_string("nope\n"));
    char *a3 = nm_json_dump(j3);
    nm_json_free(j3);
    r = nm_toolset_execute(ts, "write_file", a3, NULL);
    free(a3);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "symbolic links") != NULL);
    nm_tool_result_free(&r);
    ASSERT_EQ(lstat(c1, &lst), 0);
    ASSERT_TRUE(S_ISLNK(lst.st_mode));

    remove(c1);
    remove(c2);
    remove(dangling);
    remove(missing);
    remove(link);
    free(missing);
    free(dangling);
    free(c1);
    free(c2);
    free(target);
    free(link);
    free(dir_a);
    free(dir_b);
    nm_toolset_free(ts);
}
#endif /* !_WIN32 */

/* A target that must not be replaced is refused BY NAME, not by
 * whatever the rename would say: the pre-seam in-place write could not
 * have written a read-only file either, and a rename happily would. */
static void test_write_refuses_readonly_target(void)
{
    char *path = scratch_path("readonly.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("locked\n", f);
    fclose(f);
#ifdef _WIN32
    ASSERT_TRUE(SetFileAttributesA(path, FILE_ATTRIBUTE_READONLY) != 0);
#else
    ASSERT_EQ(chmod(path, 0444), 0);
#endif

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "content", nm_json_new_string("CLOBBERED\n"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "read-only") != NULL);
    ASSERT_TRUE(strstr(r.output, "0444") != NULL); /* the mode is named */
    nm_tool_result_free(&r);

    /* edit_file refuses the same target through the same seam. */
    NmJson *jedit = nm_json_new_object();
    nm_json_set(jedit, "path", nm_json_new_string(path));
    nm_json_set(jedit, "old_string", nm_json_new_string("locked"));
    nm_json_set(jedit, "new_string", nm_json_new_string("open"));
    char *eargs = nm_json_dump(jedit);
    nm_json_free(jedit);
    r = nm_toolset_execute(ts, "edit_file", eargs, NULL);
    free(eargs);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "read-only") != NULL);
    nm_tool_result_free(&r);

    char buf[64];
    ASSERT_EQ(slurp_file(path, buf, sizeof(buf)), 7);
    ASSERT_STR_EQ(buf, "locked\n");
#ifdef _WIN32
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL); /* so cleanup can */
#else
    ASSERT_EQ(chmod(path, 0644), 0);
#endif
    free(path);
    nm_toolset_free(ts);
}

/* A rename would replace a special file (or a directory) with a regular
 * file, silently destroying it — the seam refuses instead, naming what
 * the path is. */
static void test_write_refuses_non_file_target(void)
{
    NmToolset *ts = nm_toolset_new_defaults();

    /* a directory target: refused by name (rename's own EISDIR /
     * ERROR_ACCESS_DENIED is not a message a model can act on) */
    char *dir = scratch_sub_dir("dir_target");
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(dir));
    nm_json_set(jargs, "content", nm_json_new_string("x"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "a directory") != NULL);
    ASSERT_TRUE(strstr(r.output, "not a file") != NULL);
    nm_tool_result_free(&r);
    struct stat st;
    ASSERT_EQ(stat(dir, &st), 0);
    ASSERT_TRUE(S_ISDIR(st.st_mode)); /* still a directory */
    ASSERT_TRUE(!dir_has_stray_tmp(scratch_dir()));

#ifndef _WIN32
    /* a fifo: a rename would replace it with a regular file */
    char *fifo = scratch_in(dir, "pipe");
    remove(fifo);
    ASSERT_EQ(mkfifo(fifo, 0644), 0);
    jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(fifo));
    nm_json_set(jargs, "content", nm_json_new_string("nope\n"));
    args = nm_json_dump(jargs);
    nm_json_free(jargs);
    r = nm_toolset_execute(ts, "write_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "a fifo") != NULL);
    nm_tool_result_free(&r);
    ASSERT_EQ(lstat(fifo, &st), 0);
    ASSERT_TRUE(S_ISFIFO(st.st_mode)); /* still a fifo */

    /* And the READ side names it too: opening a fifo for reading BLOCKS
     * until a writer arrives, so a read_file on one used to hang the
     * tool (the write_file probe did as well — both stat now). */
    NmJson *jread = nm_json_new_object();
    nm_json_set(jread, "path", nm_json_new_string(fifo));
    char *rargs = nm_json_dump(jread);
    nm_json_free(jread);
    r = nm_toolset_execute(ts, "read_file", rargs, NULL);
    free(rargs);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "a fifo") != NULL);
    nm_tool_result_free(&r);

    remove(fifo);
    free(fifo);
#endif
    free(dir);
    nm_toolset_free(ts);
}

#ifdef _WIN32
/* The Windows analogue of the mode: MoveFileEx takes the SOURCE's
 * attributes, so the target's must be carried onto the tmp or a hidden
 * file comes back visible. */
static void test_write_preserves_attributes(void)
{
    char *path = scratch_path("hidden.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("old\n", f);
    fclose(f);
    ASSERT_TRUE(SetFileAttributesA(path, FILE_ATTRIBUTE_HIDDEN) != 0);

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "old_string", nm_json_new_string("old"));
    nm_json_set(jargs, "new_string", nm_json_new_string("new"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);

    DWORD attrs = GetFileAttributesA(path);
    ASSERT_TRUE(attrs != INVALID_FILE_ATTRIBUTES);
    ASSERT_TRUE((attrs & FILE_ATTRIBUTE_HIDDEN) != 0);
    char buf[32];
    ASSERT_EQ(slurp_file(path, buf, sizeof(buf)), 4);
    ASSERT_STR_EQ(buf, "new\n");
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    free(path);
    nm_toolset_free(ts);
}

/* A symlink: the rename must land on the TARGET, the same read/write
 * agreement the POSIX half keeps. Wine can neither create nor open a
 * host symlink, so this passes through there (the MSYS2 CI runs it for
 * real, as an admin). */
static void test_write_follows_symlink(void)
{
    char *dir_a = scratch_sub_dir("winlink_dir");
    char *dir_b = scratch_sub_dir("winlink_target");
    char *target = scratch_in(dir_b, "target.txt");
    char *link = scratch_in(dir_a, "link.txt");
    FILE *f = fopen(target, "wb");
    ASSERT_NOT_NULL(f);
    fputs("value = old\n", f);
    fclose(f);
    remove(link);
    if (!CreateSymbolicLinkA(link, target, 0)) {
        /* no privilege on this host (Wine, a locked-down runner): the
         * behavior is untestable here, never a failure */
        free(target);
        free(link);
        free(dir_a);
        free(dir_b);
        return;
    }

    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(link));
    nm_json_set(jargs, "old_string", nm_json_new_string("old"));
    nm_json_set(jargs, "new_string", nm_json_new_string("new"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "edit_file", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);

    DWORD attrs = GetFileAttributesA(link);
    ASSERT_TRUE(attrs != INVALID_FILE_ATTRIBUTES);
    ASSERT_TRUE((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0); /* still a link */
    char buf[64];
    ASSERT_EQ(slurp_file(target, buf, sizeof(buf)), 12);
    ASSERT_STR_EQ(buf, "value = new\n");
    ASSERT_TRUE(!dir_has_stray_tmp(dir_a));
    ASSERT_TRUE(!dir_has_stray_tmp(dir_b));

    remove(link);
    free(target);
    free(link);
    free(dir_a);
    free(dir_b);
    nm_toolset_free(ts);
}
#endif /* _WIN32 */

/* ---------------------------------------------------------------- */
/* list_dir / search_dir                                             */
/* ---------------------------------------------------------------- */

static void test_list_dir(void)
{
    /* The scratch dir exists with at least one file in it by now. */
    char *dir = strdup(scratch_dir());
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(dir));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "list_dir", args, NULL);
    free(args);
    free(dir);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "edit1.txt") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_search_dir_literal(void)
{
    /* Plant a needle; search finds it, path:line:content shape. The
     * test owns its directory (see scratch_sub_dir). */
    char *dir = scratch_sub_dir("literal_dir");
    char *path = scratch_in(dir, "haystack.txt");
    FILE *f = fopen(path, "wb");
    fputs("nothing here\nthe NEEDLE line\nlast\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(dir));
    nm_json_set(jargs, "needle", nm_json_new_string("NEEDLE"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    free(path);
    free(dir);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "haystack.txt:2:the NEEDLE line") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The root may be a DIRECTORY (recursive walk) or a single FILE (just
 * that file): the model often knows the file it wants, so a file path
 * is a legal target, not a misuse. A path that is NEITHER is a hard
 * error, not "no hits": the walk used to return an ok result with a
 * bare "(empty)" Output section for a path it never opened, so an
 * agent read the silence as a miss and re-ran the same search. */
static void test_search_dir_file_or_directory_root(void)
{
    char *dir = scratch_sub_dir("file_root_dir");
    char *file = scratch_in(dir, "haystack.txt");
    FILE *f = fopen(file, "wb");
    ASSERT_NOT_NULL(f);
    fputs("nothing here\nthe NEEDLE line\n", f);
    fclose(f);

    NmToolset *ts = nm_toolset_new_defaults();

    /* The file path: searched directly, same path:line:content shape. */
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(file));
    nm_json_set(jargs, "needle", nm_json_new_string("NEEDLE"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "haystack.txt:2:the NEEDLE line") != NULL);
    nm_tool_result_free(&r);

    /* A needle the file does not contain: searched, zero hits — an OK
     * empty answer, never the not-a-target error. */
    NmJson *jmiss = nm_json_new_object();
    nm_json_set(jmiss, "path", nm_json_new_string(file));
    nm_json_set(jmiss, "needle", nm_json_new_string("absent-needle"));
    char *amiss = nm_json_dump(jmiss);
    nm_json_free(jmiss);
    NmToolResult rm = nm_toolset_execute(ts, "search_dir", amiss, NULL);
    free(amiss);
    ASSERT_EQ(rm.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(rm.output);
    ASSERT_TRUE(strstr(rm.output, "NEEDLE") == NULL);
    nm_tool_result_free(&rm);

    /* A path that exists nowhere: an error, not a silent miss. */
    NmToolResult r2 =
        nm_toolset_execute(ts, "search_dir",
                           "{\"path\":\"/no/such/dir\",\"needle\":\"NEEDLE\"}",
                           NULL);
    ASSERT_EQ(r2.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r2.output);
    ASSERT_TRUE(strstr(r2.output, "cannot search") != NULL);
    nm_tool_result_free(&r2);

    /* The directory itself: the same hit, through the walk. */
    NmJson *jargs2 = nm_json_new_object();
    nm_json_set(jargs2, "path", nm_json_new_string(dir));
    nm_json_set(jargs2, "needle", nm_json_new_string("NEEDLE"));
    char *args2 = nm_json_dump(jargs2);
    nm_json_free(jargs2);
    NmToolResult r3 = nm_toolset_execute(ts, "search_dir", args2, NULL);
    free(args2);
    ASSERT_EQ(r3.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r3.output);
    ASSERT_TRUE(strstr(r3.output, "haystack.txt:2:the NEEDLE line") != NULL);
    nm_tool_result_free(&r3);

    nm_toolset_free(ts);
    free(file);
    free(dir);
}

/* A single-file root that is not UTF-8 text: the file WAS read, so the
 * refusal names that (never the "not a readable file or directory" of
 * a path that does not exist). A search that never ran must never read
 * as a miss. */
static void test_search_dir_file_root_not_text(void)
{
    char *dir = scratch_sub_dir("file_root_bin");
    char *file = scratch_in(dir, "blob.bin");
    FILE *f = fopen(file, "wb");
    ASSERT_NOT_NULL(f);
    fwrite("\x00\x01NEEDLE\xff\xfe", 1, 10, f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(file));
    nm_json_set(jargs, "needle", nm_json_new_string("NEEDLE"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "not a UTF-8 text file") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    free(file);
    free(dir);
}

/* A hit line longer than the per-hit clamp is cut on a character
 * boundary: the fixed 200-byte clamp split a 2-byte letter, and the
 * hit reached the transcript as a lone 0xC3. */
static void test_search_dir_hit_clamp_is_char_safe(void)
{
    char *dir = scratch_sub_dir("wide_hit_dir");
    char *path = scratch_in(dir, "wide_hit.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("needle ", f);
    for (int i = 0; i < 300; i++)
        fputs("\xc3\xa9", f); /* é, two bytes */
    fputs("\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(dir));
    nm_json_set(jargs, "needle", nm_json_new_string("needle"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    free(path);
    free(dir);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "wide_hit.txt:1:needle ") != NULL);
    ASSERT_TRUE(utf8_text_ok(r.output));
    /* The clamp still bites: the hit is not the whole 600-byte line. */
    ASSERT_TRUE(strlen(r.output) < 300);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A search past the output budget: hits stay, a budget notice is added
 * (search output is not resumable from an offset), and the whole
 * result stays inside the budget. */
static void test_search_dir_truncates_with_budget_notice(void)
{
    char *dir = scratch_sub_dir("search_big_dir");
    char *path = scratch_in(dir, "search_big.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    for (int i = 1; i <= 5000; i++)
        fputs("needle here\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(dir));
    nm_json_set(jargs, "needle", nm_json_new_string("needle"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    free(path);
    free(dir);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "needle") != NULL);
    ASSERT_TRUE(strstr(r.output, "output truncated at the") != NULL);
    ASSERT_TRUE(strlen(r.output) < (size_t)NM_TOOL_MAX_OUTPUT + 64);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The search now runs its whole recursive walk in the worker; a file
 * bigger than the old cooperative slice still yields the hit and the
 * parent only sees frames. */
static void test_search_dir_worker_large_file(void)
{
    char *dir = scratch_sub_dir("search_worker_large");
    char *path = scratch_in(dir, "big.txt");
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    for (int i = 0; i < 100000; i++)
        fputs("filler line\n", f);
    fputs("the NEEDLE here\n", f);
    fclose(f);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string(path));
    nm_json_set(jargs, "needle", nm_json_new_string("NEEDLE"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "search_dir", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "big.txt:100001:the NEEDLE here") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    free(path);
    free(dir);
}

/* ---------------------------------------------------------------- */
/* Process-backed tool runner (the generic process seam)             */
/* ---------------------------------------------------------------- */

static const NmTool runner_tool_stream = { .name = "__test_stream" };
static const NmTool runner_tool_crash = { .name = "__test_crash" };
static const NmTool runner_tool_hang = { .name = "__test_hang" };
static const NmTool runner_tool_big = { .name = "__test_big" };
static const NmTool runner_tool_bad = { .name = "__test_badproto" };

static void runner_timeout_set(const char *value)
{
    if (value)
        nm_config_runtime_set(g_cfg, NM_CFG_KEY_TOOL_TIMEOUT, value);
    else
        nm_config_runtime_clear(g_cfg, NM_CFG_KEY_TOOL_TIMEOUT);
}

/* Drive a runner to its terminal status. A short idle between reads is
 * the blocking pump's wait; the test binary's fake clock does not move
 * here (the worker is a real process). */
static NmToolStatus runner_drive(NmToolExec *e, NmToolResult *r, int max)
{
    for (int i = 0; i < max; i++) {
        NmToolStatus st = nm_tool_process_step(e, r);
        if (st != NM_TOOL_RUNNING)
            return st;
        idle_ms();
    }
    return NM_TOOL_RUNNING;
}

static void test_tool_runner_protocol(void)
{
    unsigned char *req = NULL;
    size_t len = 0;
    ASSERT_EQ(nm_tool_request_build("list_dir", "{\"path\":\".\"}", "{}",
                                    &req, &len),
              0);
    NmToolRequest parsed;
    ASSERT_EQ(nm_tool_request_parse(req, len, &parsed), 0);
    ASSERT_STR_EQ(parsed.name, "list_dir");
    ASSERT_STR_EQ(parsed.args, "{\"path\":\".\"}");
    ASSERT_STR_EQ(parsed.ctx, "{}");
    nm_tool_request_free(&parsed);

    /* A truncated request and a wrong magic are refused. */
    ASSERT_EQ(nm_tool_request_parse(req, len - 1, &parsed), -1);
    req[0] = 'X';
    ASSERT_EQ(nm_tool_request_parse(req, len, &parsed), -1);
    free(req);

    /* Frames may arrive one byte at a time. */
    unsigned char frame[8] = { NM_TOOL_FRAME_OUT, 3, 0, 0, 0, 'a', 'b', 'c' };
    NmToolFrameParser p;
    nm_tool_frame_parser_init(&p);
    char seen[8] = "";
    for (size_t i = 0; i < sizeof(frame); i++) {
        ASSERT_EQ(nm_tool_frame_parser_feed(
                      &p, frame + i, 1,
                      (NmToolFrameSink)NULL, NULL),
                  0);
    }
    nm_tool_frame_parser_free(&p);
    (void)seen;
}

static void test_tool_runner_streams_and_assembles(void)
{
    runner_timeout_set(NULL);
    NmToolExec *e = nm_tool_process_begin(&runner_tool_stream, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(runner_drive(e, &r, 2000), NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_STR_EQ(r.output, "onetwo");
    nm_tool_process_end(e);
    nm_tool_result_free(&r);
}

static void test_tool_runner_crash_without_meta(void)
{
    runner_timeout_set(NULL);
    NmToolExec *e = nm_tool_process_begin(&runner_tool_crash, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(runner_drive(e, &r, 2000), NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "ended without a result") != NULL);
    nm_tool_process_end(e);
    nm_tool_result_free(&r);
}

static void test_tool_runner_timeout_kills_and_reports(void)
{
    runner_timeout_set("100");
    NmToolExec *e = nm_tool_process_begin(&runner_tool_hang, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_EQ(nm_tool_process_source(e, &src), 1);
    ASSERT_TRUE(src.handle >= 0);
    ASSERT_EQ(nm_tool_process_wait_ms(e), 100);

    NmToolResult r = { 0 };
    ASSERT_EQ(nm_tool_process_step(e, &r), NM_TOOL_RUNNING);
    nm_test_clock_advance_ms(100);
    ASSERT_EQ(nm_tool_process_step(e, &r), NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "timed out") != NULL);
    ASSERT_TRUE(strstr(r.output, "tool_timeout") != NULL);
    nm_tool_process_end(e);
    nm_tool_result_free(&r);
    runner_timeout_set(NULL);
}

static void test_tool_runner_cancel_is_prompt(void)
{
    runner_timeout_set("off");
    NmToolExec *e = nm_tool_process_begin(&runner_tool_hang, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(nm_tool_process_step(e, &r), NM_TOOL_RUNNING);
    long long t0 = wall_ms();
    nm_tool_process_end(e);
    ASSERT_TRUE(wall_ms() - t0 < 2000);
    runner_timeout_set(NULL);
}

static void test_tool_runner_oversized_output_is_refused(void)
{
    runner_timeout_set(NULL);
    NmToolExec *e = nm_tool_process_begin(&runner_tool_big, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(runner_drive(e, &r, 5000), NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "protocol error") != NULL);
    nm_tool_process_end(e);
    nm_tool_result_free(&r);
}

static void test_tool_runner_bad_frame_is_refused(void)
{
    runner_timeout_set(NULL);
    NmToolExec *e = nm_tool_process_begin(&runner_tool_bad, "{}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(runner_drive(e, &r, 2000), NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "protocol error") != NULL);
    nm_tool_process_end(e);
    nm_tool_result_free(&r);
}

static void test_tool_runner_list_dir_round_trip(void)
{
    runner_timeout_set(NULL);
    NmToolset *ts = nm_toolset_new();
    ASSERT_NOT_NULL(ts);
    nm_toolset_add(ts, &nm_tool_list_dir);
    NmToolResult r =
        nm_toolset_execute(ts, "list_dir", "{\"path\":\".\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Output:") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* ---------------------------------------------------------------- */
/* Truncation (shared seam)                                          */
/* ---------------------------------------------------------------- */

static void test_truncate_tail_fits_and_caps(void)
{
    /* Fits under the cap: body kept whole, marker appended. */
    char *a = nm_truncate_tail("abc", 100, "<cut>");
    ASSERT_NOT_NULL(a);
    ASSERT_STR_EQ(a, "abc<cut>");
    free(a);

    /* Over the cap: keep the head (max - marker) and the marker. */
    char *b = nm_truncate_tail("abcdef", 4, "..");
    ASSERT_NOT_NULL(b);
    ASSERT_STR_EQ(b, "ab..");
    free(b);

    /* Marker longer than the cap: head collapses, marker still lands. */
    char *c = nm_truncate_tail("abcdef", 2, "....");
    ASSERT_NOT_NULL(c);
    ASSERT_STR_EQ(c, "....");
    free(c);
}

/* The cut is a byte offset into text: it must back off to a character
 * boundary, or the kept head ends in a lone lead byte. */
static void test_truncate_tail_keeps_utf8_boundary(void)
{
    /* 5 bytes ("A" + two 2-byte é); max 4 lands inside the second é. */
    char *d = nm_truncate_tail("A\xc3\xa9\xc3\xa9", 4, "");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "A\xc3\xa9");
    free(d);

    /* Same cut with a marker: the kept head backs off, the marker
     * still lands. */
    char *e = nm_truncate_tail("A\xc3\xa9\xc3\xa9", 4, ">");
    ASSERT_NOT_NULL(e);
    ASSERT_STR_EQ(e, "A\xc3\xa9>");
    free(e);

    /* A cut that already sits on a boundary is untouched. */
    char *f2 = nm_truncate_tail("A\xc3\xa9\xc3\xa9", 5, "");
    ASSERT_NOT_NULL(f2);
    ASSERT_STR_EQ(f2, "A\xc3\xa9\xc3\xa9");
    free(f2);
}

static void test_clamp_output_head_only(void)
{
    /* A body past the budget: head kept, distinctive tail dropped, a
     * byte-count notice appended. */
    size_t n = (size_t)NM_TOOL_MAX_OUTPUT + 5000;
    char *big = malloc(n + 1);
    ASSERT_NOT_NULL(big);
    memset(big, 'A', n);
    memcpy(big + n - 8, "ENDMARK!", 8);
    big[n] = '\0';

    char *out = nm_clamp_output(big);
    free(big);
    ASSERT_NOT_NULL(out);
    ASSERT_EQ(out[0], 'A');
    ASSERT_TRUE(strstr(out, "bytes omitted") != NULL);
    /* The tail is gone — the old 70/30 split kept the last 30%. */
    ASSERT_TRUE(strstr(out, "ENDMARK") == NULL);
    ASSERT_TRUE(strlen(out) <= (size_t)NM_TOOL_MAX_OUTPUT);
    free(out);

    /* Under budget: a plain copy. */
    char *small = nm_clamp_output("hello");
    ASSERT_NOT_NULL(small);
    ASSERT_STR_EQ(small, "hello");
    free(small);
}

/* ---------------------------------------------------------------- */
/* run_command (spawn)                                                */
/* ---------------------------------------------------------------- */

static void test_run_command_exit_zero(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    /* cmd.exe: "echo hi" prints "hi"; no `>&2` on the stderr case. */
    NmToolResult r =
        nm_toolset_execute(ts, "run_command", "{\"command\":\"echo hi\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* The one shape: the exit status IS the first line, then the body
     * under "Output:" — the same report exec_command prints. */
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 0\n", 27) == 0);
    ASSERT_TRUE(strstr(r.output, "Output:\nhi") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

static void test_run_command_exit_nonzero(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
#ifdef _WIN32
    /* cmd.exe: "exit 3" after echo; stderr redirect syntax differs. */
    NmToolResult r = nm_toolset_execute(
        ts, "run_command", "{\"command\":\"echo err 1>&2 & exit 3\"}", NULL);
#else
    NmToolResult r = nm_toolset_execute(
        ts, "run_command", "{\"command\":\"echo err >&2; exit 3\"}", NULL);
#endif
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    /* The failure is visible without a parser: the exit code is the
     * status line (the tool's own description promises it), and the
     * combined capture follows — stderr text rides the same output. */
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 3\n", 27) == 0);
    ASSERT_TRUE(strstr(r.output, "Output:\nerr") != NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The same command-tool alias forgiveness on run_command, shared by
 * both spawn backends through the suite. */
static void test_run_command_accepts_command_aliases(void)
{
    NmToolset *ts = nm_toolset_new_defaults();

    NmToolResult r = nm_toolset_execute(
        ts, "run_command", "{\"cmd\":\"echo alias-cmd\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Output:\n"));
    ASSERT_NOT_NULL(strstr(r.output, "alias-cmd"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "run_command",
                           "{\"cmdline\":\"echo alias-cmdline\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "alias-cmdline"));
    nm_tool_result_free(&r);

    /* Presence decides: a present "command" wins over an alias, even
     * when it is empty (the empty-command refusal stands). */
    r = nm_toolset_execute(
        ts, "run_command",
        "{\"command\":\"echo picked-command\",\"cmd\":\"echo picked-alias\"}",
        NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "picked-command"));
    ASSERT_NULL(strstr(r.output, "picked-alias"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(
        ts, "run_command",
        "{\"command\":\"\",\"cmd\":\"echo should-not-run\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "missing or empty command"));
    ASSERT_NULL(strstr(r.output, "should-not-run"));
    nm_tool_result_free(&r);

    nm_toolset_free(ts);
}

/* A call with no command key names the expected argument and the keys
 * it actually received. */
static void test_run_command_refusal_names_expected_key(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(
        ts, "run_command", "{\"shell_command\":\"echo hi\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "missing or empty command"));
    ASSERT_NOT_NULL(strstr(r.output, "\"command\""));
    ASSERT_NOT_NULL(strstr(r.output, "shell_command"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The workdir argument decides where run_command's child runs, exactly
 * as it does for exec_command; an ignored argument would leave the
 * marker in the worker's inherited cwd instead. */
static void test_run_command_workdir(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *dir = strdup(scratch_dir());
    ASSERT_NOT_NULL(dir);
    char *marker = scratch_in(dir, "run-workdir-marker.txt");
    ASSERT_NOT_NULL(marker);
    remove(marker);

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command",
                nm_json_new_string("echo mark>run-workdir-marker.txt"));
    nm_json_set(j, "workdir", nm_json_new_string(dir));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolResult r = nm_toolset_execute(ts, "run_command", args, NULL);
    free(args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(marker_says(marker, "mark"));
    nm_tool_result_free(&r);
    free(marker);
    free(dir);
    nm_toolset_free(ts);
}

/* The call context's workdir is the fallback when the call names none
 * (NmToolCtx.workdir crosses the worker request), and an explicit call
 * argument wins over it — exec_command's resolution order. */
static void test_run_command_workdir_from_context(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *ctx_dir = scratch_sub_dir("run-ctx-workdir");
    char *arg_dir = scratch_sub_dir("run-arg-workdir");
    ASSERT_NOT_NULL(ctx_dir);
    ASSERT_NOT_NULL(arg_dir);
    char *ctx_marker = scratch_in(ctx_dir, "marker.txt");
    char *arg_marker = scratch_in(arg_dir, "marker.txt");
    ASSERT_NOT_NULL(ctx_marker);
    ASSERT_NOT_NULL(arg_marker);
    remove(ctx_marker);
    remove(arg_marker);

    NmToolCtx ctx = { 0 };
    ctx.workdir = ctx_dir;

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("echo ctx>marker.txt"));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolResult r = nm_toolset_execute(ts, "run_command", args, &ctx);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(marker_says(ctx_marker, "ctx"));
    nm_tool_result_free(&r);

    j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("echo arg>marker.txt"));
    nm_json_set(j, "workdir", nm_json_new_string(arg_dir));
    args = nm_json_dump(j);
    nm_json_free(j);
    r = nm_toolset_execute(ts, "run_command", args, &ctx);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(marker_says(arg_marker, "arg"));
    ASSERT_EQ(file_was_there(ctx_marker), 0);
    nm_tool_result_free(&r);

    free(ctx_marker);
    free(arg_marker);
    free(ctx_dir);
    free(arg_dir);
    nm_toolset_free(ts);
}

/* A workdir that cannot be entered is refused by name before any child
 * runs — never silently replaced by the agent's own cwd. */
static void test_run_command_invalid_workdir_refused(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *dir = strdup(scratch_dir());
    char *missing = scratch_in(dir, "run-no-such-workdir");
    char *file = scratch_path("run-workdir-file.txt");
    char *marker = scratch_path("run-workdir-ran.txt");
    ASSERT_NOT_NULL(dir);
    ASSERT_NOT_NULL(missing);
    ASSERT_NOT_NULL(file);
    ASSERT_NOT_NULL(marker);
    remove(missing);
    remove(marker);
    FILE *f = fopen(file, "wb");
    if (f) {
        fputs("not a dir\n", f);
        fclose(f);
    }
    char cmd[640];
    snprintf(cmd, sizeof(cmd), "echo ran>%s", marker);

    /* A missing directory. */
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string(cmd));
    nm_json_set(j, "workdir", nm_json_new_string(missing));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolResult r = nm_toolset_execute(ts, "run_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "cannot enter workdir"));
    ASSERT_NOT_NULL(strstr(r.output, missing));
    ASSERT_EQ(file_was_there(marker), 0);
    nm_tool_result_free(&r);

    /* A regular file is not a directory. */
    j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string(cmd));
    nm_json_set(j, "workdir", nm_json_new_string(file));
    args = nm_json_dump(j);
    nm_json_free(j);
    r = nm_toolset_execute(ts, "run_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "not a directory"));
    ASSERT_EQ(file_was_there(marker), 0);
    nm_tool_result_free(&r);

    remove(file);
    free(marker);
    free(file);
    free(missing);
    free(dir);
    nm_toolset_free(ts);
}

/* exec_command refuses the same unenterable workdir by name, before any
 * job is registered (its POSIX proc layer used to chdir best-effort). */
static void test_exec_command_invalid_workdir_refused(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *dir = strdup(scratch_dir());
    char *missing = scratch_in(dir, "exec-no-such-workdir");
    ASSERT_NOT_NULL(dir);
    ASSERT_NOT_NULL(missing);
    remove(missing);
    int before = nm_proc_count();

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("echo hi"));
    nm_json_set(j, "workdir", nm_json_new_string(missing));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(5000));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "exec_command:"));
    ASSERT_NOT_NULL(strstr(r.output, "cannot enter workdir"));
    ASSERT_NOT_NULL(strstr(r.output, missing));
    ASSERT_EQ(nm_proc_count(), before);
    nm_tool_result_free(&r);

    free(missing);
    free(dir);
    nm_toolset_free(ts);
}

static void test_spawn_capture_api(void)
{
    /* The raw seam: argv, capture, exit code. On Windows the helper
     * joins argv into a command line with the first token as the
     * application, so pass cmd.exe and its flags as separate tokens
     * (a single "cmd.exe /c ..." element would get quoted whole and
     * fail to start). POSIX keeps the classic argv shape. */
#ifdef _WIN32
    const char *argv[] = { "cmd.exe", "/d", "/c", "exit", "/b", "5", NULL };
#else
    const char *argv[] = { "sh", "-c", "exit 5", NULL };
#endif
    char *output = NULL;
    int code = -1;
    ASSERT_EQ(nm_spawn_capture(argv, &output, &code), 0);
    ASSERT_NOT_NULL(output); /* empty capture is valid output */
    ASSERT_EQ(code, 5);
    free(output);
}

#ifndef _WIN32
/* A launcher's ignored SIGPIPE must not reach the command. SIG_IGN
 * survives execve, and the ignore can arrive through a shell that looks
 * clean: bash catches SIGPIPE for itself but restores the inherited
 * ignore in every child it execs. The spawn resets it
 * (POSIX_SPAWN_SETSIGDEF), so the command dies on a closed pipe the
 * way a terminal's child does — `grep | head` stays quiet instead of
 * reporting "write error: Broken pipe". The probe is deterministic:
 * the shell signals ITSELF — at SIG_DFL a signal death (128 + SIGPIPE),
 * at SIG_IGN a no-op and exit 0. The test process plays the launcher:
 * ignore, spawn, restore BEFORE asserting (a failed assert must not
 * leak the disposition into later tests). */
static void test_spawn_capture_sigpipe_is_default(void)
{
    void (*saved)(int) = signal(SIGPIPE, SIG_IGN);
    const char *argv[] = { "sh", "-c", "kill -s PIPE $$", NULL };
    char *output = NULL;
    int code = -1;
    int rc = nm_spawn_capture(argv, &output, &code);
    signal(SIGPIPE, saved);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(code, 128 + SIGPIPE);
    free(output);
}

/* The same proof through the real stack: run_command's worker is a
 * process of its own, so the ignore travels test -> worker -> command
 * unless the command's spawn resets it — the exact shape a
 * portty/bash-launched nevermore gave `grep | head`. */
static void test_run_command_sigpipe_is_default(void)
{
    void (*saved)(int) = signal(SIGPIPE, SIG_IGN);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "run_command",
                                        "{\"command\":\"kill -s PIPE $$\"}",
                                        NULL);
    signal(SIGPIPE, saved);
    nm_toolset_free(ts);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    char expect[64];
    snprintf(expect, sizeof(expect), "Process exited with code %d",
             128 + SIGPIPE);
    ASSERT_TRUE(strstr(r.output, expect) != NULL);
    nm_tool_result_free(&r);
}
#endif

/* ---------------------------------------------------------------- */
/* Tool-call plan rendering (nm_tool_plan)                           */
/* ---------------------------------------------------------------- */

static void test_tool_plan_lists_args_in_order(void)
{
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "path", nm_json_new_string("src/x.c"));
    nm_json_set(jargs, "offset", nm_json_new_number(3));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    char *plan = nm_tool_plan("read_file", args);
    free(args);
    ASSERT_NOT_NULL(plan);
    /* Name line, then one indented key: value line per argument, in
     * the order the model emitted them; strings unquoted, numbers as
     * compact JSON. */
    ASSERT_STR_EQ(plan, "read_file\n  path: src/x.c\n  offset: 3");
    free(plan);
}

static void test_tool_plan_escapes_newlines(void)
{
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command", nm_json_new_string("make -j4\n./run"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    char *plan = nm_tool_plan("run_command", args);
    free(args);
    /* A multi-line value stays on one plan line (JSON escapes it). */
    ASSERT_STR_EQ(plan, "run_command\n  command: make -j4\\n./run");
    free(plan);
}

static void test_tool_plan_clamps_long_values(void)
{
    char big[NM_TOOL_PLAN_VALUE_MAX + 100];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command", nm_json_new_string(big));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    char *plan = nm_tool_plan("run_command", args);
    free(args);
    ASSERT_NOT_NULL(plan);
    /* prefix + NM_TOOL_PLAN_VALUE_MAX value bytes + a 3-byte ellipsis */
    size_t prefix = strlen("run_command\n  command: ");
    ASSERT_EQ(strlen(plan), prefix + NM_TOOL_PLAN_VALUE_MAX + 3);
    ASSERT_TRUE(strncmp(plan + prefix, big, NM_TOOL_PLAN_VALUE_MAX) == 0);
    ASSERT_TRUE(strcmp(plan + prefix + NM_TOOL_PLAN_VALUE_MAX, "…") == 0);
    free(plan);
}

static void test_tool_plan_degenerate_args(void)
{
    char *p;
    p = nm_tool_plan("read_file", NULL);
    ASSERT_STR_EQ(p, "read_file");
    free(p);
    p = nm_tool_plan("read_file", "");
    ASSERT_STR_EQ(p, "read_file");
    free(p);
    p = nm_tool_plan("read_file", "{ not json");
    ASSERT_STR_EQ(p, "read_file");
    free(p);
    /* Non-object args (an array) yield the name alone. */
    p = nm_tool_plan("read_file", "[]");
    ASSERT_STR_EQ(p, "read_file");
    free(p);
    p = nm_tool_plan(NULL, NULL);
    ASSERT_STR_EQ(p, "?");
    free(p);
}

#ifndef _WIN32
/* The async run_command path (tools_spawn_posix.c): begin spawns the
 * child with a non-blocking output pipe; step drains and reports DONE
 * at EOF. A command that has not produced output yet must yield
 * NM_TOOL_RUNNING with a live fd — that is the whole point (no blocking
 * read in the event loop). */
static void test_run_command_async(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(t->begin);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command",
                nm_json_new_string("sleep 0.3; printf 'hello async\\n'; "
                                   "exit 3"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE(src.handle >= 0);

    /* First step: the child is still sleeping, so RUNNING (not a
     * blocking wait). */
    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE(src.handle >= 0);

    /* Drain until DONE, waiting on the source like the event loop does —
     * and pacing it like exec_pump: a retired handle is no wait target,
     * so sleep instead of stepping in a tight loop. The bound is the
     * real clock (at EOF a POSIX pipe stays readable, so a step count is
     * not a bound — its Windows twin below was the one CI caught). */
    long long drive_t0 = wall_ms();
    while (t->step(e, &r) == NM_TOOL_RUNNING) {
        NmSource s = { -1, 0, NM_SRC_FD };
        if (t->source(e, &s) && s.handle >= 0) {
            fd_set fds;
            struct timeval tv = { 0, 200 * 1000 };
            int fd = (int)s.handle;
            FD_ZERO(&fds);
            FD_SET(fd, &fds);
            select(fd + 1, &fds, NULL, NULL, &tv);
        } else {
            idle_ms(); /* retired handle: no wait target, do not spin */
        }
        ASSERT_TRUE(wall_ms() - drive_t0 < 10000);
    }
    t->end(e);

    ASSERT_EQ(r.status, NM_TOOL_ERR); /* exit 3 is a failure */
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "hello async") != NULL);
    /* The async path reports the same shape as the synchronous one:
     * the exit status is the status line. */
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 3\n", 27) == 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A command that produces NO output reports the structural "(empty)"
 * marker — never the bytes the allocator handed back. The async capture
 * buffer is malloc'ed and only written when the child speaks, so a
 * silent child left it unterminated and the report carried stale heap
 * as the command's output (the sync path terminates its buffer; the
 * async one did not). The heap is dirtied first, so the failure is a
 * fact and not luck. */
static void test_run_command_async_silent_reports_empty(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(t->begin);

    /* Dirty the capture buffer's size class with a known pattern, then
     * hand the chunks back: a buffer the tool never writes comes back
     * holding exactly this. */
    enum
    {
        DIRT_CHUNKS = 64
    };
    char *dirt[DIRT_CHUNKS];
    for (int i = 0; i < DIRT_CHUNKS; i++) {
        dirt[i] = malloc(4096);
        ASSERT_NOT_NULL(dirt[i]);
        memset(dirt[i], 'X', 4096);
    }
    for (int i = 0; i < DIRT_CHUNKS; i++)
        free(dirt[i]);

    NmToolExec *e = t->begin(t, "{\"command\":\"exit 0\"}", NULL);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(drive_until_done(t, e, &r, 10000), 0);
    t->end(e);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* The report says what happened: the exit code, and an empty body. */
    ASSERT_STR_EQ(r.output, "Process exited with code 0\nOutput: (empty)\n");
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* Bad/empty args are the worker's refusal now: the parent spawns it and
 * the worker returns the same status-only result the old synchronous
 * execute did. */
static void test_run_command_bad_args(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r =
        nm_toolset_execute(ts, "run_command", "{not json", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "arguments are not a JSON object") != NULL);
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "run_command", "{}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* Captured output past the budget: run_command rides the same shared
 * clamp as every other tool result. */
static void test_run_command_output_is_clamped(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "run_command",
                                        "{\"command\":\"seq 1 20000\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "bytes omitted") != NULL);
    ASSERT_TRUE(strstr(r.output, "1\n2\n3\n") != NULL); /* head kept */
    ASSERT_TRUE(strlen(r.output) < (size_t)NM_TOOL_MAX_OUTPUT + 64);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}
/* Cancelling a running command (user interrupt, agent teardown) must
 * stop it promptly: `end` used to waitpid() a child that had not
 * exited, so Ctrl+C during `sleep 300` froze the UI for five minutes.
 * It now SIGKILLs the child's process group and reaps what it killed. */
static void test_run_command_cancel_is_prompt(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command",
                nm_json_new_string("sleep 30; printf 'never\\n'"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE(src.handle >= 0);

    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING); /* the child is asleep */

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    t->end(e);
    gettimeofday(&t1, NULL);
    long long us = (long long)(t1.tv_sec - t0.tv_sec) * 1000000LL +
                   (t1.tv_usec - t0.tv_usec);
    /* Killing a `sleep 30` and reaping it takes milliseconds; the
     * blocking wait this guards would take the full 30 s. */
    ASSERT_TRUE(us < 2 * 1000 * 1000);

    nm_toolset_free(ts);
}

/* ...and the cancel must really KILL the child, not just stop waiting
 * for it: a survivor is a leaked process (and, with the async seam, a
 * child nobody will ever reap). */
static void test_run_command_cancel_kills_the_child(void)
{
    char *up = scratch_path("child-up.txt");
    char *gate = scratch_path("leak-child.go");
    char *leak = scratch_path("leaked.txt");
    remove(up); /* scratch_dir is per-pid, but be explicit */
    remove(gate);
    remove(leak);

    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);

    NmJson *jargs = nm_json_new_object();
    /* The shell announces itself, then polls the test's gate before it
     * writes the marker. The gate is what makes the verdict sound: the
     * write point is the TEST's decision, so no wall clock the cancel
     * can lose a race to (the old fixed `sleep 0.5` expired before the
     * cancel on a stalled ASan runner), and no liveness probe of a
     * process the kernel has already killed — a killed child whose
     * parent has not reaped it is a ZOMBIE, which keeps `kill(-pg, 0)`
     * answering "alive" and made an absence check read the reaper's
     * schedule instead of the leak (ubuntu-26.04 runner, 2026-12-11).
     * A zombie cannot write; the marker can. nm_json_set + nm_json_dump
     * keep the path escaped whatever it holds. */
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "printf 'up\\n' > %s; while [ ! -e %s ]; do sleep 0.01; done; "
             "printf 'leaked\\n' > %s",
             up, gate, leak);
    nm_json_set(jargs, "command", nm_json_new_string(cmd));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    ASSERT_TRUE(wait_for_fd(-1, path_exists, up, 3000));

    t->end(e); /* cancel kills the group: shell + descendants */

    /* Release the gate: a survivor (the bug) is polling it (one 10 ms
     * sleep per look) and writes the marker at once, so the absence
     * window is a few dozen of its polls, not a second of wall clock. */
    FILE *g = fopen(gate, "wb");
    ASSERT_NOT_NULL(g);
    fclose(g);
    ASSERT_FALSE(wait_for_fd(-1, path_exists, leak, 300));

    remove(up);
    remove(gate);
    remove(leak);
    free(up);
    free(gate);
    free(leak);
    nm_toolset_free(ts);
}

/* The kill covers the child's whole process group, not just the shell:
 * a `sh -c '... &'` grandchild survives a shell-only kill and would
 * leak (nobody would ever reap it either). The grandchild writes the
 * marker, so a shell-only cancel is detected. */
static void test_run_command_cancel_kills_the_process_group(void)
{
    char *up = scratch_path("grand-up.txt");
    char *gate = scratch_path("grand.go");
    char *leak = scratch_path("leaked-grand.txt");
    remove(up);
    remove(gate);
    remove(leak);

    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);

    /* The background grandchild (in the shell's group) announces
     * itself, then waits for the test's gate and writes the leak
     * marker. The announce is what makes the launch deterministic:
     * cancelling before the shell forks would leave no grandchild to
     * detect. The gate makes the WRITE POINT deterministic the same
     * way it does for the child alone, and a killed grandchild left as
     * a zombie cannot write, so the marker — not a process probe that
     * waits on the reaper — is the verdict. */
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "sh -c \"printf 'up\\n' > %s; while [ ! -e %s ]; do sleep "
             "0.01; done; printf 'grand\\n' > %s\" & wait",
             up, gate, leak);
    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command", nm_json_new_string(cmd));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    ASSERT_TRUE(wait_for_fd(-1, path_exists, up, 3000));

    t->end(e); /* cancel kills the group: shell + grandchild */

    /* Release the gate: a survivor (a kill that only reached the
     * shell) is polling it (one 10 ms sleep per look) and writes the
     * marker at once, so the absence window is a few dozen of its
     * polls, not a second of wall clock. */
    FILE *g = fopen(gate, "wb");
    ASSERT_NOT_NULL(g);
    fclose(g);
    ASSERT_FALSE(wait_for_fd(-1, path_exists, leak, 300));

    remove(up);
    remove(gate);
    remove(leak);
    free(up);
    free(gate);
    free(leak);
    nm_toolset_free(ts);
}

/* run_command children must NOT inherit the terminal's stdin. They run
 * in their own background process group (POSIX_SPAWN_SETPGROUP), so a
 * read of the tty gets SIGTTIN and stops the child mid-command, and a
 * read of any open pipe (the harness's, on CI) blocks until that
 * writer closes. The spawn wires /dev/null in instead, so a read sees
 * EOF at once.
 *
 * A bounded hold makes that observable in bounded time rather than as
 * a hang: the pin turns the harness's stdin into a pipe whose write
 * end a forked helper holds open for STDIN_HOLD_SECS, so a child that
 * inherits it sits there that long — pre-fix these tests FAIL on the
 * elapsed-time assert instead of wedging the suite; post-fix the child
 * reads /dev/null and never touches the pipe. The parent must close
 * its own copy of the write end (it would otherwise stay open — and
 * the read end stay ready — until stdin_pin_end, past both the bound
 * and the helper's exit, turning the negative into the hang this test
 * exists to catch). The write end is FD_CLOEXEC so the spawned child
 * cannot inherit it (it would never see EOF otherwise); the read end
 * is dup2'd onto fd 0, which clears CLOEXEC there. */
#define STDIN_HOLD_SECS 3

struct StdinPin
{
    int saved;    /* the harness's real stdin */
    int fds[2];   /* the pipe the child would block on */
    pid_t writer; /* holds fds[1] open, then exits */
};

static void stdin_pin_begin(struct StdinPin *pin)
{
    pin->saved = -1;
    pin->writer = -1;
    pin->fds[0] = pin->fds[1] = -1;
    if (pipe(pin->fds) != 0)
        return;
    fcntl(pin->fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(pin->fds[1], F_SETFD, FD_CLOEXEC);
    pin->saved = dup(STDIN_FILENO);
    dup2(pin->fds[0], STDIN_FILENO);
    pin->writer = fork();
    if (pin->writer == 0) {
        sleep(STDIN_HOLD_SECS); /* hold the write end, then EOF by exit */
        _exit(0);
    }
    /* Only the helper keeps the write end: the parent's copy would
     * hold the pipe ready past the helper's exit (and past these
     * tests' elapsed-time bound), so a child that inherited the read
     * end could never reach EOF. */
    close(pin->fds[1]);
    pin->fds[1] = -1;
}

static void stdin_pin_end(struct StdinPin *pin)
{
    if (pin->writer > 0) {
        kill(pin->writer, SIGKILL); /* no reason to wait out the hold */
        waitpid(pin->writer, NULL, 0);
    }
    if (pin->saved >= 0) {
        dup2(pin->saved, STDIN_FILENO);
        close(pin->saved);
    }
    if (pin->fds[0] >= 0)
        close(pin->fds[0]);
    if (pin->fds[1] >= 0)
        close(pin->fds[1]);
}

static long long elapsed_us(const struct timeval *a, const struct timeval *b)
{
    return (long long)(b->tv_sec - a->tv_sec) * 1000000LL +
           (long long)(b->tv_usec - a->tv_usec);
}

/* The synchronous capture path (nm_spawn_capture_os). */
static void test_run_command_stdin_is_dev_null(void)
{
    struct StdinPin pin;
    stdin_pin_begin(&pin);

    NmToolset *ts = nm_toolset_new_defaults();
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    NmToolResult r = nm_toolset_execute(ts, "run_command",
                                        "{\"command\":\"if read x; then echo "
                                        "got:$x; else echo eof; fi\"}",
                                        NULL);
    gettimeofday(&t1, NULL);
    long long us = elapsed_us(&t0, &t1);

    stdin_pin_end(&pin);
    nm_toolset_free(ts);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    /* /dev/null: `read` fails at once, so the shell takes the else. */
    ASSERT_TRUE(strstr(r.output, "eof") != NULL);
    /* ...and it never waited on the held-open pipe. */
    ASSERT_TRUE(us < 1500 * 1000);
    nm_tool_result_free(&r);
}

/* The async path (spawn_begin), whose wiring is a second caller of the
 * same stdio seam. */
static void test_run_command_async_stdin_is_dev_null(void)
{
    struct StdinPin pin;
    stdin_pin_begin(&pin);

    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);

    NmJson *jargs = nm_json_new_object();
    nm_json_set(jargs, "command", nm_json_new_string("if read x; then echo "
                                                     "got:$x; else echo eof; fi"));
    char *args = nm_json_dump(jargs);
    nm_json_free(jargs);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    NmToolResult r = { 0 };
    NmToolStatus status = NM_TOOL_RUNNING;
    while ((status = t->step(e, &r)) == NM_TOOL_RUNNING) {
        NmSource src = { -1, 0, NM_SRC_FD };
        int fd = t->source(e, &src) ? (int)src.handle : -1;
        if (fd >= 0) {
            fd_set fds;
            struct timeval tv = { 0, 20 * 1000 };
            FD_ZERO(&fds);
            FD_SET(fd, &fds);
            select(fd + 1, &fds, NULL, NULL, &tv);
        }
        gettimeofday(&t1, NULL);
        if (elapsed_us(&t0, &t1) > 1500 * 1000)
            break; /* pre-fix: the child is sitting on the held pipe */
    }
    gettimeofday(&t1, NULL);
    long long us = elapsed_us(&t0, &t1);

    t->end(e);
    stdin_pin_end(&pin);
    nm_toolset_free(ts);

    ASSERT_EQ(status, NM_TOOL_OK);
    ASSERT_TRUE(us < 1500 * 1000);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "eof") != NULL);
    nm_tool_result_free(&r);
}

/* ---------------------------------------------------------------- */
/* exec_command / write_stdin / kill_job (process jobs)      */
/* ---------------------------------------------------------------- */

/* Build an args object and dump it (never raw snprintf: a value with a
 * backslash or a control byte would reach the parser unescaped). */
static char *args_dump(NmJson *j)
{
    char *s = nm_json_dump(j);
    nm_json_free(j);
    return s;
}

static char *exec_args(const char *cmd, int yield_ms)
{
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string(cmd));
    if (yield_ms > 0)
        nm_json_set(j, "yield_time_ms", nm_json_new_number(yield_ms));
    return args_dump(j);
}

static char *stdin_args(int job_id, const char *input)
{
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job_id));
    if (input)
        nm_json_set(j, "input", nm_json_new_string(input));
    return args_dump(j);
}

/* Drive one async call the way the event loop does: step, then wait on
 * the source the tool declares (for min(deadline, 5 ms)); repeat until
 * DONE or the wall-clock budget runs out. This is the contract the
 * agent and nacre's fill/ready callbacks rely on, so the tests exercise it
 * directly rather than only through the blocking pump. Returns 0 on DONE,
 * -1 on budget exhaustion. */
static int drive_async(const NmTool *t, NmToolExec *e, NmToolResult *out,
                       int budget_ms)
{
    struct timeval t0, now;
    gettimeofday(&t0, NULL);
    for (;;) {
        if (t->step(e, out) != NM_TOOL_RUNNING)
            return 0;
        NmSource src = { -1, NM_INTEREST_READ, NM_SRC_FD };
        if (t->source)
            t->source(e, &src);
        int dl = t->wait_ms ? t->wait_ms(e) : -1;
        int slice = 5;
        if (dl >= 0 && dl < slice)
            slice = dl;
        if (src.handle >= 0 && src.flags) {
            fd_set r, w;
            FD_ZERO(&r);
            FD_ZERO(&w);
            struct timeval tv = { 0, slice * 1000 };
            int fd = (int)src.handle;
            if (src.flags & NM_INTEREST_READ)
                FD_SET(fd, &r);
            if (src.flags & NM_INTEREST_WRITE)
                FD_SET(fd, &w);
            select(fd + 1, &r, &w, NULL, &tv);
        } else {
            usleep((useconds_t)(slice * 1000));
        }
        gettimeofday(&now, NULL);
        if (elapsed_us(&t0, &now) > (long long)budget_ms * 1000)
            return -1;
    }
}

/* The job id out of a "Process running with job ID N" report. */
static int reported_job_id(const char *output)
{
    static const char key[] = "job ID ";
    const char *p = output ? strstr(output, key) : NULL;
    if (!p)
        return -1;
    return atoi(p + sizeof(key) - 1);
}

/* ---------------------------------------------------------------- */
/* run_command inactivity deadline (tools.h)                         */
/* ---------------------------------------------------------------- */

/* One run_command call, driven by the async seam, with `budget_ms` as
 * the store's `run_command_timeout` key. The knob is restored to its
 * default afterwards so a later test is never left with a short one.
 *
 * `virtual_deadline`: the child is silent by construction, so nothing
 * needs to interleave with the clock — drive it with virtual time and
 * the budget is crossed at once. A child whose PRINTS are the subject
 * (the deadline-reset case) passes 0: there the child's real cadence
 * against the real budget is the property under test. */
static NmToolResult run_command_driven(const char *cmd, int budget_ms,
                                       int *declared_dl, int virtual_deadline)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    if (declared_dl)
        *declared_dl = -2;
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string(cmd));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    char budget[32];
    snprintf(budget, sizeof(budget), "%d", budget_ms);
    rc_set_budget(budget_ms > 0 ? budget : NULL);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    NmToolResult r = { 0 };
    if (e) {
        if (declared_dl && t->wait_ms)
            *declared_dl = t->wait_ms(e);
        if (virtual_deadline)
            drive_virtual(t, e, &r, 15000, 0);
        else
            drive_async(t, e, &r, 15000);
        t->end(e);
    }
    rc_set_budget(NULL); /* restore the default */
    nm_toolset_free(ts);
    return r;
}

/* A child that produces nothing is stopped by the WORKER's own
 * inactivity budget (the parent declares no total deadline for
 * run_command). The worker needs the real clock here, so this one pays
 * the 250 ms the budget names; the step logic is the same code the old
 * in-process drive exercised. */
static void test_run_command_silent_child_is_stopped(void)
{
    NmToolResult r = run_command_driven("sleep 30; printf 'never\n'", 250,
                                        NULL, 1);

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "timed out"));
    ASSERT_TRUE(strstr(r.output, "never") == NULL); /* the child never got there */
    /* The stop's note IS the status line: the kill is the TOOL's doing,
     * so a `Process exited with code 137` line would report the tool's
     * SIGKILL as the command's own exit status. */
    ASSERT_TRUE(strncmp(r.output, "Command timed out after ", 24) == 0);
    ASSERT_TRUE(strstr(r.output, "Process exited with code") == NULL);
    nm_tool_result_free(&r);
}

/* A child that closed its output and kept working is stopped — and the
 * stop is the TOOL's doing, so it rides the note, never a code: a
 * `Process exited with code 137` line would report the tool's SIGKILL
 * as the command's own exit status (the same rule the inactivity
 * timeout follows).
 *
 * The pipe's EOF and the child's exit are two facts, and they do not
 * arrive together: the EOF says the OUTPUT is over, and the child may
 * still be running (`exec 1>&- 2>&-; sleep 30`) or still in its exit
 * path. So the tool waits the child's own exit out before it stops
 * it, and what it reports is the child's status. */
static void test_run_command_lingering_child_is_stopped(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);

    /* The silence budget OFF: this child is not silent (it spoke, then
     * closed its output), and the window under test is the EXIT grace,
     * not the inactivity budget. */
    rc_set_budget("off");

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command",
                nm_json_new_string("printf 'x\\n'; exec 1>&- 2>&-; sleep 30"));
    char *args = nm_json_dump(j);
    nm_json_free(j);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    NmToolResult r = { 0 };
    /* Drive it: the pipe is closed, so the only thing that can close
     * the exit grace is the clock — the test's own (fake) one, moved
     * the way the tool declares the window. */
    long long t0 = wall_ms();
    while (t->step(e, &r) == NM_TOOL_RUNNING) {
        int dl = t->wait_ms ? t->wait_ms(e) : -1;
        nm_test_clock_advance_ms(dl > 0 ? dl : 1);
        ASSERT_TRUE(wall_ms() - t0 < 10000);
    }
    t->end(e);
    rc_set_budget(NULL); /* restore the default */

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "closed its output but kept running") !=
                NULL);
    /* The stop is the tool's doing: it rides the note, never a code. */
    ASSERT_TRUE(strstr(r.output, "Process exited with code") == NULL);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* ...and a child that keeps printing is NOT cut off: every read pushes
 * the deadline out, so a slow-but-noisy command runs to completion. */
static void test_run_command_output_resets_the_deadline(void)
{
    /* Prints every ~60 ms for ~0.3 s: each line resets the 300 ms
     * budget, so this must finish with its own exit status (were the
     * deadline absolute it would be stopped around 300 ms). Real time:
     * the child's own cadence against the budget IS the property. */
    NmToolResult r = run_command_driven(
        "i=0; while [ $i -lt 5 ]; do printf 'tick\\n'; i=$((i+1)); "
        "sleep 0.06; done; exit 0",
        300, NULL, 0);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "tick") != NULL);
    ASSERT_TRUE(strstr(r.output, "timed out") == NULL);
    /* Its own exit status, in the status line. */
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 0\n", 27) == 0);
    nm_tool_result_free(&r);
}

/* A negative budget disables the deadline entirely (no drive declared),
 * for a caller that supplies its own bound. */
/* A budget of `off` disables the deadline entirely (no drive declared),
 * for a caller that supplies its own bound. */
static void test_run_command_deadline_can_be_disabled(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("sleep 30"));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    rc_set_budget("off");
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    ASSERT_NOT_NULL(t->wait_ms);
    ASSERT_EQ(t->wait_ms(e), -1); /* no deadline: readiness-driven */
    t->end(e);                    /* cancel kills the `sleep 30` */
    rc_set_budget(NULL);
    nm_toolset_free(ts);
}

/* A command that finishes inside the yield window reports its exit code
 * and its output, and retires the job (nothing left to poll). */
static void test_exec_command_exits_within_window(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("printf 'hello exec\\n'; exit 0", 5000);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Process exited with code 0") != NULL);
    ASSERT_TRUE(strstr(r.output, "hello exec") != NULL);
    ASSERT_EQ(nm_proc_count(), 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A nonzero exit is a failed result — the model must be able to see it
 * without parsing prose. */
static void test_exec_command_nonzero_exit(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("printf 'boom\\n'; exit 3", 5000);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 3"));
    ASSERT_NOT_NULL(strstr(r.output, "boom"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The child runs on a PTY with merged stdout+stderr — that is what makes
 * a REPL or a colouring tool work at all (and why the renderer, not the
 * spawn, deals with the escape bytes). */
static void test_exec_command_is_a_pty_with_merged_streams(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args(
        "if [ -t 0 ] && [ -t 1 ]; then echo TTY; fi; echo diagnostics 1>&2",
        5000);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "TTY"));
    /* stderr lands in the same stream (the PTY merges them). */
    ASSERT_NOT_NULL(strstr(r.output, "diagnostics"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A command still running when the window closes reports a job id,
 * and the async seam declares both a wait fd and a yield deadline so the
 * event loop re-steps a silent child. */
static void test_exec_command_yields_job_id(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "exec_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(t->begin);
    ASSERT_NOT_NULL(t->step);
    ASSERT_NOT_NULL(t->source);
    ASSERT_NOT_NULL(t->wait_ms);

    char *args = exec_args("printf 'starting\\n'; sleep 30", 400);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    /* The PTY master is the subscribed source... */
    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE(src.handle >= 0);
    /* ...and the yield window is the declared step deadline. */
    int dl = t->wait_ms(e);
    ASSERT_TRUE(dl >= 0 && dl <= 400);
    ASSERT_EQ(src.flags, NM_INTEREST_READ);

    NmToolResult r = { 0 };
    ASSERT_EQ(drive_virtual(t, e, &r, 5000, 1), 0);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process running with job ID"));
    ASSERT_NOT_NULL(strstr(r.output, "starting"));
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    ASSERT_EQ(nm_proc_count(), 1);

    /* The job outlives the call that made it: `end` must not kill it. */
    t->end(e);
    ASSERT_NOT_NULL(nm_proc_find(sid));

    nm_proc_close_all();
    ASSERT_EQ(nm_proc_count(), 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

#ifndef _WIN32
/* A live job whose output stream closed (all std fds closed, the child
 * still running) has no readiness handle left: nothing can announce its
 * exit. The declared wait becomes a short poll cadence — not 0 (a tick
 * spin) and not the whole yield window (an exit reported seconds
 * late). The drive then still sees the real exit.
 *
 * Neither platform half can build that state everywhere: on Darwin the
 * PTY master does not read EOF when the last slave fd closes while the
 * session leader lives (measured 2026-12-21: the handle stayed open and
 * the step reported the child's exit instead), so the case runs where
 * the OS retires the handle (Linux). Windows covers its retired reader
 * separately. */
#ifndef __APPLE__
static void test_exec_retired_handle_polls_for_exit(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "exec_command");
    /* `exec` replaces the shell with sleep in one builtin: the redirections
     * close every slave fd AND the shell that might hold one of its own is
     * gone, so the master reads EOF while the child still runs. */
    char *args = exec_args("exec 0<&- 1>&- 2>&- sleep 0.4", 2000);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    NmToolResult r = { 0 };
    long long t0 = wall_ms();
    int polled = 0;
    int iters = 0;
    NmToolStatus step_st = NM_TOOL_RUNNING;
    int last_have = -1;
    intptr_t last_h = -1;
    int last_wait = -9999;
    for (int i = 0; i < 400 && wall_ms() - t0 < 2000; i++) {
        iters++;
        step_st = t->step(e, &r);
        if (step_st != NM_TOOL_RUNNING)
            break;
        NmSource src = nm_source_none();
        int have = t->source(e, &src) && src.handle >= 0;
        last_have = have;
        last_h = src.handle;
        if (!have) {
            int w = t->wait_ms(e);
            last_wait = w;
            if (w >= 0 && w <= NM_PROC_IDLE_POLL_MS) {
                polled = 1;
                break;
            }
            usleep(1000);
            continue;
        }
        source_ready(&src, 5);
    }
    if (!polled) {
        /* Failure evidence: why the retired-handle poll was never seen —
         * the child ended before its stream closed, the master stayed a
         * declared wait target while the child lived, or the wait
         * cadence came back outside NM_PROC_IDLE_POLL_MS. */
        fprintf(stderr,
                "  [retired_handle] the retired-handle poll was never "
                "observed:\n"
                "      iters=%d elapsed_ms=%lld step_status=%d result=%d "
                "have=%d handle=%lld wait_ms=%d\n",
                iters, wall_ms() - t0, (int)step_st, r.status, last_have,
                (long long)last_h, last_wait);
        tools_dump_jobs("retired_handle");
        fprintf(stderr,
                "      verdict: %s\n",
                step_st != NM_TOOL_RUNNING
                    ? "the call finished (child exited) before the handle "
                      "was seen retired"
                    : (last_have
                           ? "the master stayed a wait target while the "
                             "child lived (no EOF arrived from the closed "
                             "slave fds)"
                           : "wait_ms came back outside the poll cadence"));
    }
    ASSERT_TRUE(polled);

    /* The exit still lands — the poll observes the child's exit and the
     * step hands out its code. */
    for (int i = 0; i < 400 && wall_ms() - t0 < 3000 && r.status == 0; i++) {
        if (t->step(e, &r) != NM_TOOL_RUNNING)
            break;
        int w = t->wait_ms(e);
        usleep(w > 0 && w < 20 ? (unsigned)w * 1000 : 5000);
    }
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Process exited with code 0") != NULL);
    nm_tool_result_free(&r);
    t->end(e);
    nm_proc_close_all();
    nm_toolset_free(ts);
}
#endif /* !__APPLE__ */
#endif /* !_WIN32 */

/* yield_time_ms arrives as a decimal STRING too (models emit both forms
 * for numeric args, the same reason arg_int reads job_id either way), and
 * the string form must open the same window — not be silently dropped to
 * the tool's default (which reads as "the parameter has no effect").
 * Under the 10 s default `sleep 2` would exit inside the window; a
 * string "1" (clamped to 250 ms) must close it first. */
static void test_exec_command_yield_string_form(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("sleep 2"));
    nm_json_set(j, "yield_time_ms", nm_json_new_string("1"));
    char *args = args_dump(j);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    nm_proc_close_all(); /* the job outlives the call: retire it here */
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process running with job ID"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A malformed yield_time_ms falls back to the default window (the arg is
 * ignored, never reinterpreted as a zero/instant yield). */
static void test_exec_command_yield_garbage_string_uses_default(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("sleep 0.3; echo ok"));
    nm_json_set(j, "yield_time_ms", nm_json_new_string("soon"));
    char *args = args_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 0"));
    ASSERT_NOT_NULL(strstr(r.output, "ok"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The window a call declares, read straight off the tool's wait_ms
 * seam — the yield window the agent folds into its tick — without
 * waiting it out (this binary's clock is virtual, see fake_clock.c). The
 * job a write_stdin call needs must already exist; the call's own state
 * is ended, the job is left to the caller. -2 when begin declined. */
static int declared_window_ms(const char *name, const char *args_json)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, name);
    NmToolExec *e = t->begin(t, args_json, NULL);
    int dl = e && t->wait_ms ? t->wait_ms(e) : -2;
    if (e)
        t->end(e);
    nm_toolset_free(ts);
    return dl;
}

/* exec_command's window is Codex's 250-30000 (a Windows floor of 10 s):
 * a request above the ceiling is clamped DOWN to it, never honored. This
 * is the window the models trip over — they ask for minutes and are
 * bounced at 30 s. */
static void test_exec_command_yield_window_clamped(void)
{
    /* Minutes asked for, 30 s declared. */
    char *args = exec_args("sleep 30", 600000);
    int dl = declared_window_ms("exec_command", args);
    free(args);
    nm_proc_close_all();
    ASSERT_TRUE(dl > 29000 && dl <= 30000);

    /* An instant ask is raised to the floor. */
    args = exec_args("sleep 30", 10);
    dl = declared_window_ms("exec_command", args);
    free(args);
    nm_proc_close_all();
    ASSERT_TRUE(dl >= 200 && dl <= 250);
}

/* A clamped window is REPORTED in the result, not silently swallowed: a
 * model that asked for minutes learns the real window instead of reading
 * the early yield as the tool ignoring it (the Codex #22541 papercut).
 * The clock is virtual, so the window closes without being waited out. */
static void test_exec_command_yield_clamp_is_reported(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "exec_command");
    char *args = exec_args("sleep 30", 600000);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    nm_test_clock_advance_ms(30000); /* close the declared 30 s window */
    ASSERT_EQ(t->step(e, &r), NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process running with job ID"));
    ASSERT_NOT_NULL(strstr(r.output,
                           "yield window clamped from 600000 to 30000 ms"));
    nm_tool_result_free(&r);
    t->end(e);
    nm_proc_close_all();
    nm_toolset_free(ts);
}

/* A window that was honored says nothing extra: the note is a
 * correction, not decoration. */
static void test_exec_command_yield_in_range_not_annotated(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "exec_command");
    char *args = exec_args("sleep 30", 1000);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    nm_test_clock_advance_ms(1000);
    ASSERT_EQ(t->step(e, &r), NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process running with job ID"));
    ASSERT_NULL(strstr(r.output, "clamped"));
    nm_tool_result_free(&r);
    t->end(e);
    nm_proc_close_all();
    nm_toolset_free(ts);
}

/* write_stdin's window is PER MODE (Codex's split): an empty poll is a
 * background wait — 5 s up to the `poll_timeout` ceiling (300 s by
 * default) — while a non-empty write keeps the 30 s cap the initial exec
 * uses. Polling a long build is the case the old flat 30 s ceiling made
 * miserable (a bounce every half-minute, forever). */
static void test_write_stdin_yield_window_by_mode(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("sleep 30", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    /* An empty poll takes the background ceiling, not 30 s. */
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(600000));
    args = args_dump(j);
    int dl = declared_window_ms("write_stdin", args);
    free(args);
    ASSERT_TRUE(dl > 290000 && dl <= 300000);

    /* Its floor: a sub-5 s ask is raised to 5 s. */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(10));
    args = args_dump(j);
    dl = declared_window_ms("write_stdin", args);
    free(args);
    ASSERT_TRUE(dl > 4000 && dl <= 5000);

    /* A non-empty write keeps the 30 s cap. */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "input", nm_json_new_string("x"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(600000));
    args = args_dump(j);
    dl = declared_window_ms("write_stdin", args);
    free(args);
    ASSERT_TRUE(dl > 29000 && dl <= 30000);

    nm_proc_close_all();
    nm_toolset_free(ts);
}

/* The empty-poll ceiling is the store's `poll_timeout` key, resolved at
 * the point of use. */
static void test_write_stdin_poll_ceiling_is_configurable(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("sleep 30", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_POLL_TIMEOUT, "60000"),
              0);
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(600000));
    args = args_dump(j);
    int dl = declared_window_ms("write_stdin", args);
    free(args);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_POLL_TIMEOUT);
    ASSERT_TRUE(dl > 59000 && dl <= 60000);

    /* A ceiling below the 5 s floor is raised to it (Codex's
     * `max(MIN_EMPTY_YIELD_TIME_MS)`), never honored as-is — and never
     * silently swapped for the 300 s default. */
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_POLL_TIMEOUT, "1000"),
              0);
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(600000));
    args = args_dump(j);
    dl = declared_window_ms("write_stdin", args);
    free(args);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_POLL_TIMEOUT);
    ASSERT_TRUE(dl > 4000 && dl <= 5000);

    nm_proc_close_all();
    nm_toolset_free(ts);
}

/* write_stdin reads the same either-form value: a long string window
 * waits for the child to finish instead of falling back to its 1 s
 * default (the child stays asleep well past that default). */
static void test_write_stdin_yield_string_form(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    /* Blocks on stdin, then takes 1 s to finish — longer than the 1 s
     * write_stdin default, shorter than the requested window. */
    char *args = exec_args("read x; sleep 1; echo done", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    nm_json_set(j, "input", nm_json_new_string("go\n"));
    nm_json_set(j, "yield_time_ms", nm_json_new_string("30000"));
    /* The child's own 1 s (it must outlive the 1 s default window) — the
     * point of the test, and the sync pump's own wait: the exit is what
     * ends the call, so this one stays on the real path. */
    args = args_dump(j);
    r = nm_toolset_execute(ts, "write_stdin", args, NULL);
    free(args);
    int live = (int)nm_proc_count();
    nm_proc_close_all(); /* never leak a live job into the next test */
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 0"));
    ASSERT_NOT_NULL(strstr(r.output, "done"));
    ASSERT_EQ(live, 0); /* the reported exit retired the job itself */
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* Missing/empty command is an error result, not a spawn. */
static void test_exec_command_missing_command(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "exec_command", "{}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "missing command"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "exec_command", "{not json", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "JSON object"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "exec_command",
                           "{\"command\":\"\",\"yield_time_ms\":250}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

/* The model's prior says `cmd`: the parser accepts the alias set
 * ("cmd", "cmdline") wherever it accepts "command", silently — same
 * result shape, no note. The schema still advertises only "command". */
static void test_exec_command_accepts_command_aliases(void)
{
    NmToolset *ts = nm_toolset_new_defaults();

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "cmd", nm_json_new_string("echo alias-cmd"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(5000));
    char *args = args_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Output:\n"));
    ASSERT_NOT_NULL(strstr(r.output, "alias-cmd"));
    nm_tool_result_free(&r);

    j = nm_json_new_object();
    nm_json_set(j, "cmdline", nm_json_new_string("echo alias-cmdline"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(5000));
    args = args_dump(j);
    r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "alias-cmdline"));
    nm_tool_result_free(&r);

    /* Presence decides: a present "command" wins over an alias. */
    j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("echo picked-command"));
    nm_json_set(j, "cmd", nm_json_new_string("echo picked-alias"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(5000));
    args = args_dump(j);
    r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "picked-command"));
    ASSERT_NULL(strstr(r.output, "picked-alias"));
    nm_tool_result_free(&r);

    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

/* A call that still omits the command names the expected argument and
 * the keys it actually received, so the next call can be corrected. */
static void test_exec_command_refusal_names_expected_key(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(
        ts, "exec_command", "{\"shell_command\":\"echo hi\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "missing command"));
    ASSERT_NOT_NULL(strstr(r.output, "\"command\""));
    ASSERT_NOT_NULL(strstr(r.output, "shell_command"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* A workdir arg decides where the command runs (the agent's cwd is the
 * default, exercised by every other test here). */
static void test_exec_command_workdir(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("pwd"));
    nm_json_set(j, "workdir", nm_json_new_string("/"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(5000));
    char *args = args_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    /* Trailing whitespace is trimmed by the job clamp, so the output
     * ends at the path itself. */
    size_t n = strlen(r.output);
    ASSERT_TRUE(n > 0 && r.output[n - 1] == '/');
    ASSERT_NOT_NULL(strstr(r.output, "Output:\n/"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The schema is where the model learns the two arguments exist — and
 * the only place it can learn that `login` is gated (it reads the
 * schema, not the user's config). */
static void test_exec_command_schema_names_shell_and_login(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "exec_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(strstr(t->params_schema, "\"shell\""));
    ASSERT_NOT_NULL(strstr(t->params_schema, "\"login\""));
    ASSERT_NOT_NULL(strstr(t->params_schema, "login_shell"));
    nm_toolset_free(ts);
}

/* A requested login with the gate off is a NAMED refusal, and no child
 * is spawned: an argument the spawn would ignore is worse than an
 * omitted one. */
static void test_exec_command_login_refused_when_gated_off(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    int before = nm_proc_count();
    NmToolResult r = nm_toolset_execute(
        ts, "exec_command",
        "{\"command\":\"echo hi\",\"login\":true,\"yield_time_ms\":5000}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "login shells are disabled by config"));
    ASSERT_NOT_NULL(strstr(r.output, "login_shell = on"));
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), before); /* nothing was spawned */
    nm_toolset_free(ts);
}

/* A login REQUESTED on a shell that has no login mode is its own refusal
 * (cmd.exe has none, whatever the gate says) — and the gate's own
 * default stays inert for such a shell: nothing was asked for, so
 * nothing is silently ignored. */
static void test_exec_command_login_on_a_loginless_shell(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_LOGIN_SHELL, "on"), 0);

    int before = nm_proc_count();
    NmToolResult r = nm_toolset_execute(
        ts, "exec_command",
        "{\"command\":\"echo hi\",\"shell\":\"cmd.exe\",\"login\":true,"
        "\"yield_time_ms\":5000}",
        NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "no login-shell mode"));
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), before);

    /* The same shell with NO login arg runs: the default is inert, not
     * a refusal. */
    char *args = exec_args("echo inert-default", 5000);
    r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
#ifndef _WIN32
    /* POSIX: cmd.exe does not exist, so the spawn fails — but it failed
     * at the SPAWN (a real reason), not at a validation refusal. */
    ASSERT_TRUE(strstr(r.output, "login-shell mode") == NULL);
#else
    ASSERT_TRUE(strstr(r.output, "inert-default") != NULL);
#endif
    nm_tool_result_free(&r);

    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_LOGIN_SHELL);
    nm_toolset_free(ts);
}

/* A `shell` that cannot be what it claims is refused by name, before
 * any spawn: the value reaches execve / CreateProcessW. */
static void test_exec_command_shell_validation_refusals(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    int before = nm_proc_count();
    static const struct
    {
        const char *json;
        const char *want;
    } cases[] = {
        { "{\"command\":\"echo hi\",\"shell\":\"\"}", "shell must name" },
        { "{\"command\":\"echo hi\",\"shell\":\"-c\"}", "must not start with" },
        /* A control character (\u0001 here; a \u0000 cannot reach the
         * spawn at all — the C string ends there). */
        { "{\"command\":\"echo hi\",\"shell\":\"sh\\u0001\"}",
          "control characters" },
        { "{\"command\":\"echo hi\",\"shell\":\"sh\\\"x\"}",
          "double quote" },
        { NULL, NULL },
    };
    char long_shell[320];
    memset(long_shell, 'a', sizeof(long_shell));
    long_shell[sizeof(long_shell) - 1] = '\0';

    for (int i = 0; cases[i].json; i++) {
        NmToolResult r = nm_toolset_execute(ts, "exec_command", cases[i].json,
                                            NULL);
        ASSERT_EQ(r.status, NM_TOOL_ERR);
        ASSERT_NOT_NULL(r.output);
        ASSERT_TRUE(strstr(r.output, cases[i].want) != NULL);
        ASSERT_TRUE(strstr(r.output, "exec_command:") != NULL);
        nm_tool_result_free(&r);
    }
    /* A 300-character shell name is refused too (the validation is a
     * bound, not a suggestion). */
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("echo hi"));
    nm_json_set(j, "shell", nm_json_new_string(long_shell));
    char *args = args_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "too long"));
    nm_tool_result_free(&r);

    ASSERT_EQ(nm_proc_count(), before); /* no child for any refusal */
    nm_toolset_free(ts);
}

/* A malformed `login` is refused by name rather than read as false. */
static void test_exec_command_login_garbage_refused(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(
        ts, "exec_command",
        "{\"command\":\"echo hi\",\"login\":\"maybe\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "login must be true or false"));
    nm_tool_result_free(&r);

    /* The string spellings ARE accepted (models emit both). */
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_LOGIN_SHELL, "on"), 0);
    r = nm_toolset_execute(ts, "exec_command",
                           "{\"command\":\"echo hi\",\"login\":\"true\","
                           "\"yield_time_ms\":5000}",
                           NULL);
    ASSERT_TRUE(strstr(r.output, "login must be") == NULL);
    nm_tool_result_free(&r);
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_LOGIN_SHELL);
    nm_toolset_free(ts);
}

#ifndef _WIN32
/* The gate ON is what makes `login: true` run a REAL login shell:
 * bash's own `shopt -q login_shell` is the identity check (no profile
 * needed, so the test is hermetic — the profile path is pinned in
 * test_proc). */
static void test_exec_command_login_gate_on_runs_a_login_shell(void)
{
    if (access("/bin/bash", X_OK) != 0)
        return; /* no bash: nothing to assert */
    NmToolset *ts = nm_toolset_new_defaults();
    const char *cfg = "{\"command\":\"shopt -q login_shell && echo IS-LOGIN || "
                      "echo NOT-LOGIN\",\"shell\":\"/bin/bash\","
                      "\"login\":%s,\"yield_time_ms\":5000}";
    char args[256];

    /* Gate ON: the login path runs. */
    ASSERT_EQ(nm_config_runtime_set(g_cfg, NM_CFG_KEY_LOGIN_SHELL, "on"), 0);
    snprintf(args, sizeof(args), cfg, "true");
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "IS-LOGIN"));
    nm_tool_result_free(&r);

    /* Gate ON + an explicit false: the call wins (the gate is a default,
     * not a floor). */
    snprintf(args, sizeof(args), cfg, "false");
    r = nm_toolset_execute(ts, "exec_command", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "NOT-LOGIN"));
    nm_tool_result_free(&r);

    /* Gate ON + login ABSENT: the gate's own default applies. */
    r = nm_toolset_execute(
        ts, "exec_command",
        "{\"command\":\"shopt -q login_shell && echo IS-LOGIN || echo NOT-LOGIN\","
        "\"shell\":\"/bin/bash\",\"yield_time_ms\":5000}",
        NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "IS-LOGIN"));
    nm_tool_result_free(&r);

    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_LOGIN_SHELL);
    nm_toolset_free(ts);
}

/* A named shell that cannot be executed is not a validation refusal: the
 * child says why, and the exit code is the conventional 127. */
static void test_exec_command_missing_shell_reports_why(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(
        ts, "exec_command",
        "{\"command\":\"echo hi\",\"shell\":\"/nonexistent/nevermore-shell\","
        "\"yield_time_ms\":5000}",
        NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 127"));
    ASSERT_NOT_NULL(strstr(r.output, "cannot exec"));
    ASSERT_NOT_NULL(strstr(r.output, "no such file or directory"));
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}
#endif /* !_WIN32 */

/* exec output rides the 70/30 head/tail job clamp: the head names
 * what happened, the tail (where a build's errors live) survives, and
 * the middle is named as omitted. */
static void test_exec_command_output_clamped_head_and_tail(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("printf 'HEAD\\n'; seq 1 20000; printf 'TAIL\\n'",
                           10000);
    NmToolResult r = nm_toolset_execute(ts, "exec_command", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "HEAD"));
    ASSERT_NOT_NULL(strstr(r.output, "TAIL")); /* the tail is kept */
    ASSERT_NOT_NULL(strstr(r.output, "bytes omitted"));
    /* The 70/30 split bounds the body at the budget; the status line is
     * the only slack on top of it. */
    ASSERT_TRUE(strlen(r.output) <= (size_t)NM_TOOL_MAX_OUTPUT + 64);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The job clamp names trailing whitespace away rather than passing a
 * blank body through as real output. */
static void test_clamp_job_output_trims_and_marks_empty(void)
{
    char *s = nm_clamp_job_output("line\n\n\n   \n");
    ASSERT_NOT_NULL(s);
    ASSERT_STR_EQ(s, "line");
    free(s);

    s = nm_clamp_job_output("   \n\t\n");
    ASSERT_NULL(s);

    s = nm_clamp_job_output(NULL);
    ASSERT_NULL(s);

    /* Leading whitespace (indented output: trees, diffs) is preserved. */
    s = nm_clamp_job_output("    indented\n");
    ASSERT_NOT_NULL(s);
    ASSERT_STR_EQ(s, "    indented");
    free(s);
}

/* write_stdin: start `cat`, feed it a line, close stdin with the marker,
 * and read back the exit. */
static void test_write_stdin_round_trip(void)
{
    char *args = exec_args("cat", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    /* Feed a line: still running. A short yield window (the default is
     * 1 s) keeps the round-trip quick — the window is not what this
     * test is about. */
    NmJson *j1 = nm_json_new_object();
    nm_json_set(j1, "job_id", nm_json_new_number(sid));
    nm_json_set(j1, "input", nm_json_new_string("hello there\n"));
    nm_json_set(j1, "yield_time_ms", nm_json_new_number(300));
    args = args_dump(j1);
    r = exec_virtual("write_stdin", args, 1); /* the echo must be in it */
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Process running with job ID"));
    ASSERT_NOT_NULL(strstr(r.output, "hello there"));
    nm_tool_result_free(&r);
    ASSERT_TRUE(nm_proc_find(sid) != NULL);

    /* Close stdin: cat sees EOF, exits 0, and the job retires. Driven
     * on the async seam to its exit (the result IS the exit): the
     * direct pump has no wait target once the job retires its handle
     * at EOF and so sleeps to its next deadline check — a second for
     * the bare close marker's poll window — which is a second of wall
     * clock this round trip does not need to spend. */
    NmJson *j2 = nm_json_new_object();
    nm_json_set(j2, "job_id", nm_json_new_number(sid));
    nm_json_set(j2, "input", nm_json_new_string("\\x04"));
    nm_json_set(j2, "yield_time_ms", nm_json_new_number(300));
    args = args_dump(j2);
    r = exec_virtual_done("write_stdin", args);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 0"));
    nm_tool_result_free(&r);
    ASSERT_NULL(nm_proc_find(sid));
    ASSERT_EQ(nm_proc_count(), 0);
}

/* A body that does not end in a newline is still delivered byte-exactly:
 * the line discipline's flush marker must not become an added newline. */
static void test_write_stdin_partial_line_and_eof(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("cat; printf 'after:\\n'", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    /* "partial" with no trailing newline, then the close marker: the
     * flush C-d delivers the partial line, the EOF C-d closes it, cat
     * exits, and the shell moves on to its own printf. */
    args = stdin_args(sid, "partial\\x04");
    r = nm_toolset_execute(ts, "write_stdin", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "partial") != NULL);
    ASSERT_NOT_NULL(strstr(r.output, "after:")); /* the shell survived cat */
    ASSERT_NOT_NULL(strstr(r.output, "Process exited with code 0"));
    nm_tool_result_free(&r);

    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

/* An interior close marker is rejected instead of delivering a truncated
 * write (the marker would otherwise be literal text after the EOF). */
static void test_write_stdin_interior_marker_rejected(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args("sleep 30", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    args = stdin_args(sid, "before\\x04after");
    r = nm_toolset_execute(ts, "write_stdin", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "end of input"));
    nm_tool_result_free(&r);

    nm_proc_close_all();
    nm_toolset_free(ts);
}

static void test_write_stdin_unknown_job(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = stdin_args(99999, "hi\n");
    NmToolResult r = nm_toolset_execute(ts, "write_stdin", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "unknown job id"));
    nm_tool_result_free(&r);

    /* No job_id at all is its own error. */
    r = nm_toolset_execute(ts, "write_stdin", "{}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "missing job_id"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* write_stdin reports a background job's output since the last report —
 * the "read the output" half of the pair. The child prints "first", then
 * BLOCKS on stdin; the poll feeds the line it waits on, and it prints
 * "second" and exits. Blocking is what makes the first report
 * deterministic: the exec's yield window must close on a LIVE job, and a
 * child that exits on its own timer raced that window on a cold runner —
 * `sleep 0.4` finished before the window closed, the exec step saw the
 * exit first and reported "Process exited with code 0" with no job id
 * (the macOS `sid > 0` flake). A stdin-blocked child cannot exit before
 * the input arrives, so the window always closes on a running job. */
static void test_write_stdin_reads_progress(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args =
        exec_args("printf 'first\\n'; read x; printf 'second\\n'", 300);
    NmToolResult r = exec_virtual("exec_command", args, 1);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    ASSERT_NOT_NULL(strstr(r.output, "first"));
    nm_tool_result_free(&r);

    /* The poll carries the line the child waits on; it prints "second"
     * and exits. The assertion IS the exit, so the drive is the
     * frozen-clock one (exec_virtual_done, real readiness only): this
     * binary's clock is the fake one, so a virtual-time drive closes the
     * poll's window on the first quiet pass after the child speaks — and
     * a loaded box can lose the exit to that window (the 2026-10-13
     * flake). Nothing may cut this call short but the child itself. */
    NmJson *jp = nm_json_new_object();
    nm_json_set(jp, "job_id", nm_json_new_number(sid));
    nm_json_set(jp, "input", nm_json_new_string("go\n"));
    nm_json_set(jp, "yield_time_ms", nm_json_new_number(300));
    args = args_dump(jp);
    r = exec_virtual_done("write_stdin", args);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Process exited with code 0") != NULL);
    ASSERT_NOT_NULL(strstr(r.output, "second"));
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

/* write_stdin declares WRITE interest while stdin bytes are still unsent
 * (a would-block write must never stall the loop). */
static void test_write_stdin_interest_includes_write(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "write_stdin");
    ASSERT_NOT_NULL(t);
    char *args = exec_args("sleep 30", 300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    nm_tool_result_free(&r);

    /* Input that cannot be sunk at once (a PTY's input queue is small
     * relative to this) must leave WRITE declared rather than block. */
    size_t big = 200000;
    char *payload = malloc(big + 1);
    ASSERT_NOT_NULL(payload);
    memset(payload, 'x', big);
    payload[big] = '\0';
    args = stdin_args(sid, payload);
    free(payload);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE((src.flags & NM_INTEREST_WRITE) != 0);
    ASSERT_TRUE((src.flags & NM_INTEREST_READ) != 0);
    ASSERT_TRUE(src.handle >= 0);

    t->end(e);
    nm_proc_close_all();
    nm_toolset_free(ts);
}

/* Is the master readable right now (a zero-timeout select, no bytes
 * consumed)? The wait-timeout dump reads it to say whether bytes are
 * sitting in the queue at the moment the budget ran out. */
static int tools_fd_readable(intptr_t h)
{
    if (h < 0)
        return -1;
    fd_set r;
    FD_ZERO(&r);
    FD_SET((int)h, &r);
    struct timeval tv = { 0, 0 };
    int rc = select((int)h + 1, &r, NULL, NULL, &tv);
    if (rc < 0)
        return -1;
    return rc > 0 ? 1 : 0;
}

/* The failure dump for the kill-job wait. The flake this answers: the
 * master never went readable within the budget. Two causes, told apart by
 * the exec's own report and the child's lifetime bytes:
 *   - the exec drive already consumed 'after' (its yield window stayed
 *     open past the child's 0.1 s pause on a loaded runner), so nothing
 *     was left for wait_readable; the report contains 'after'.
 *   - the child is alive but has not printed 'after' yet (a slow spawn or
 *     schedule); the report lacks 'after' and total_out is still 'before'.
 * A third, rarer shape: the child exited early. */
static void kill_job_wait_dump(NmProc *p, intptr_t h, const char *report,
                               long long waited_ms)
{
    fprintf(stderr,
            "  [kill_job_wait] the job's master never went readable in "
            "%lld ms (budget 3000):\n",
            waited_ms);
    fprintf(stderr, "      handle=%lld readable_now=%d\n", (long long)h,
            tools_fd_readable(h));
    fprintf(stderr, "      exec report: \"%s\"\n", report);
    /* Gather whatever is pending and reveal it: separates a child that
     * has not spoken yet from bytes the exec drive already consumed. The
     * case is already failing, so consuming the delta here is harmless. */
    nm_proc_drain(p);
    size_t buffered = nm_proc_buffered(p);
    size_t total = nm_proc_total_output(p);
    int live = nm_proc_live(p);
    int exitc = nm_proc_exit(p);
    const char *pending = nm_proc_take_output(p);
    fprintf(stderr, "      live=%d exit=%d total_out=%zu buffered=%zu\n",
            live, exitc, total, buffered);
    fprintf(stderr, "      pending since the exec report: \"%s\"\n",
            pending ? pending : "");
    if (strstr(report, "after"))
        fprintf(stderr,
                "      verdict: the exec drive ALREADY consumed 'after' "
                "(its yield window stayed open past the child's 0.1 s "
                "pause); nothing was left for wait_readable.\n");
    else if (live)
        fprintf(stderr,
                "      verdict: the child is alive but has not printed "
                "'after' within the budget (slow spawn/schedule on a "
                "loaded runner).\n");
    else
        fprintf(stderr,
                "      verdict: the child exited early (exit=%d).\n", exitc);
}

/* kill_job stops the job (its whole group) and reports what it
 * printed since the last report — a kill is exactly when the tail of a
 * wedged process matters, and the delta is never re-echoed. */
static void test_kill_job_stops_and_reports(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *args = exec_args(
        "printf 'before\\n'; sleep 0.1; printf 'after\\n'; sleep 30", 300);
    NmToolResult r = exec_virtual("exec_command", args, 1);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    ASSERT_NOT_NULL(strstr(r.output, "before"));
    /* Keep the exec's take as failure evidence (a stack copy: no malloc
     * to leak on an early assert return). */
    char report[2048];
    snprintf(report, sizeof(report), "%s", r.output ? r.output : "");
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 1);

    /* Let it print again, and drain the way the event loop will (P3): the
     * kill report carries the bytes taken since the last report. Wait
     * for the job's master to go readable (its next line; the child's
     * own 0.1 s pause is its only delay) — and do NOT take the output
     * here: the take is kill_job's, and a delta consumed now would be
     * gone. */
    NmProc *p = nm_proc_find(sid);
    ASSERT_NOT_NULL(p);
    intptr_t h = nm_proc_handle(p);
    ASSERT_TRUE(h >= 0);
    long long wt0 = wall_ms();
    int wr = wait_readable((int)h, 3000);
    if (wr != 0)
        kill_job_wait_dump(p, h, report, wall_ms() - wt0);
    ASSERT_EQ(wr, 0);
    nm_proc_drain(p);

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    args = args_dump(j);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    r = nm_toolset_execute(ts, "kill_job", args, NULL);
    gettimeofday(&t1, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "killed"));
    ASSERT_NOT_NULL(strstr(r.output, "after"));
    /* A SIGKILLed group is reaped at once, never waited out. */
    ASSERT_TRUE(elapsed_us(&t0, &t1) < 2 * 1000 * 1000);
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

static void test_kill_job_unknown(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = nm_toolset_execute(ts, "kill_job",
                                        "{\"job_id\":42}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "unknown job id"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* The three tools cooperate end to end through the async seam exactly as
 * the agent drives them: start (job id), poll, kill. */
static void test_exec_job_lifecycle(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    /* Echo off, and a READY line after it: the PTY's echo of our input
     * would otherwise be the drive's first "spoken" byte, and the loaded
     * runner can lag the shell's own `got ...` line past the quiet window.
     * READY proves the echo is off BEFORE the input goes in — either the
     * exec's own report already carried it, or one poll reads it out. */
    char *args = exec_args(
        "stty -echo; printf 'READY\\n'; "
        "while read line; do echo \"got $line\"; done",
        300);
    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    int sid = reported_job_id(r.output);
    ASSERT_TRUE(sid > 0);
    int ready_seen = r.output && strstr(r.output, "READY");
    nm_tool_result_free(&r);
    if (!ready_seen) {
        NmJson *jr = nm_json_new_object();
        nm_json_set(jr, "job_id", nm_json_new_number(sid));
        nm_json_set(jr, "yield_time_ms", nm_json_new_number(300));
        args = args_dump(jr);
        r = exec_virtual("write_stdin", args, 1);
        free(args);
        ASSERT_EQ(r.status, NM_TOOL_OK);
        if (!r.output || !strstr(r.output, "READY")) {
            fprintf(stderr,
                    "  [write_stdin_ready] the poll lacks the READY line:\n"
                    "      report: \"%s\"\n",
                    r.output ? r.output : "(null)");
            tools_dump_jobs("write_stdin_ready");
        }
        ASSERT_NOT_NULL(strstr(r.output, "READY"));
        nm_tool_result_free(&r);
    }

    args = stdin_args(sid, "one\n");
    r = exec_virtual("write_stdin", args, 1); /* the shell's answer */
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    if (!r.output || !strstr(r.output, "got one")) {
        fprintf(stderr,
                "  [write_stdin_echo] the report lacks the child's line:\n"
                "      report: \"%s\"\n",
                r.output ? r.output : "(null)");
        tools_dump_jobs("write_stdin_echo");
    }
    ASSERT_NOT_NULL(strstr(r.output, "got one"));
    nm_tool_result_free(&r);

    /* One poll with no input: the reading half of the pair (short
     * window, so two window-lengths do not dominate the test). */
    NmJson *jp = nm_json_new_object();
    nm_json_set(jp, "job_id", nm_json_new_number(sid));
    nm_json_set(jp, "yield_time_ms", nm_json_new_number(300));
    args = args_dump(jp);
    r = exec_virtual("write_stdin", args, 0); /* silent: the window closes */
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_TRUE(strstr(r.output, "Process running with job ID") != NULL);
    nm_tool_result_free(&r);

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(sid));
    args = args_dump(j);
    r = nm_toolset_execute(ts, "kill_job", args, NULL);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    nm_tool_result_free(&r);
    /* A nonzero count here is a leftover job: name it (id, command, live)
     * instead of a bare (1 != 0). TEST_AFTER_EACH sweeps a prior case's
     * leak, so this now points only at something THIS case left. */
    if (nm_proc_count() != 0)
        tools_dump_jobs("exec_job_lifecycle");
    ASSERT_EQ(nm_proc_count(), 0);
    nm_toolset_free(ts);
}

#endif /* !_WIN32 */

#ifdef _WIN32
/* The job tools on Windows ride the same async seam as POSIX — the
 * job's readiness object is a waitable event (NM_SRC_HANDLE) fed by a
 * pipe reader, so exec_command yields a job id, write_stdin feeds it,
 * and the trailing close marker ends the child's stdin.  findstr is
 * used as the reader because MSYS's find.exe shadows the Windows one
 * on the PATH a job inherits.
 *
 * Journal args are built with nm_json_set/dump (never raw snprintf):
 * the command carries double quotes, which a hand-built JSON string
 * would deliver unescaped. */
static void test_exec_job_roundtrip_on_windows(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    nm_proc_reset();

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string("findstr /r \".*\""));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(300));
    char *args = nm_json_dump(j);
    nm_json_free(j);

    NmToolResult r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    const char *p = strstr(r.output, "job ID ");
    ASSERT_NOT_NULL(p);
    int job = atoi(p + 7);
    ASSERT_TRUE(job > 0);
    ASSERT_EQ(nm_proc_count(), 1);
    nm_tool_result_free(&r);

    /* Feed a line: findstr reads it and the job stays live.  (Its echo
     * is block-buffered on a pipe, so it only surfaces when the child
     * flushes — at exit, below.) */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
    nm_json_set(j, "input", nm_json_new_string("hello there\r\n"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(300));
    args = nm_json_dump(j);
    nm_json_free(j);
    r = exec_virtual("write_stdin", args, 0); /* still live: the window closes */
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Process running with job ID") != NULL);
    nm_tool_result_free(&r);
    ASSERT_TRUE(nm_proc_find(job) != NULL);

    /* The close marker ends stdin: closing the pipe IS the pipe's EOF,
     * so the reader exits and flushes the line it echoed. */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
    nm_json_set(j, "input", nm_json_new_string("\\x04"));
    nm_json_set(j, "yield_time_ms", nm_json_new_number(1000));
    args = nm_json_dump(j);
    nm_json_free(j);
    r = exec_virtual_done("write_stdin", args); /* the flush at exit */
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Process exited with code 0") != NULL);
    ASSERT_TRUE(strstr(r.output, "hello there") != NULL);
    nm_tool_result_free(&r);
    ASSERT_NULL(nm_proc_find(job));
    ASSERT_EQ(nm_proc_count(), 0);

    /* kill_job reports an unknown id instead of inventing one. */
    r = nm_toolset_execute(ts, "kill_job", "{\"job_id\":4242}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
}

/* run_command's worker drive on Windows. The POSIX siblings above cannot
 * cover it (their commands are sh), yet the contract is the same: begin
 * spawns the worker and declares its response pipe, a step returns RUNNING
 * while the command works, the turn ends with the command's output and
 * exit status, and cancelling a live child is prompt. On Windows the
 * worker's response pipe is read by the existing pipe-reader thread whose
 * event is the loop handle (NM_SRC_HANDLE). */
static void test_run_command_worker_on_windows(void)
{
    nm_proc_reset();
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(t->begin);
    ASSERT_NOT_NULL(t->step);
    ASSERT_NOT_NULL(t->source);
    ASSERT_NOT_NULL(t->end);

    NmJson *j = nm_json_new_object();
    /* ~1 s of silence, then output and a nonzero exit. */
    nm_json_set(j, "command",
                nm_json_new_string("ping -n 2 127.0.0.1 >nul & echo hello "
                                   "async & exit /b 3"));
    char *args = nm_json_dump(j);
    nm_json_free(j);

    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    NmSource src = { -1, 0, NM_SRC_FD };
    ASSERT_TRUE(t->source(e, &src));
    ASSERT_TRUE(src.handle >= 0);
    ASSERT_EQ(src.kind, NM_SRC_HANDLE);
    ASSERT_EQ(src.flags, NM_INTEREST_READ);

    /* The command is spawned by the tool WORKER now, in the worker's
     * own process/Job Object; the parent registry sees no run_command
     * job on either platform. */
    ASSERT_EQ(nm_proc_count(), 0);

    /* First step: the child is asleep, so RUNNING — never a blocking
     * read of the whole command. */
    NmToolResult r = { 0 };
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);

    /* Drive it the way the loop does — and the way exec_pump paces it:
     * wait the source while the job has one, and SLEEP when it has
     * retired it (nm_proc_os_handle answers -1 once the reader saw EOF,
     * while the exit is still unreaped) instead of stepping in a tight
     * loop. The bound is the real clock, not a step count: `steps <
     * 20000` was exhausted before this ~1 s child exited on the MSYS2
     * runner (2026-10-13), which a step count cannot express. 10 s is
     * generous for the child and sits inside the tool's own 10 s Windows
     * yield floor. */
    long long drive_t0 = wall_ms();
    while (t->step(e, &r) == NM_TOOL_RUNNING) {
        NmSource s = { -1, 0, NM_SRC_FD };
        if (t->source(e, &s) && s.handle >= 0)
            WaitForSingleObject((HANDLE)s.handle, 50);
        else
            idle_ms(); /* retired handle: no wait target, do not spin */
        ASSERT_TRUE(wall_ms() - drive_t0 < 10000);
    }
    t->end(e);

    ASSERT_EQ(r.status, NM_TOOL_ERR); /* exit 3 is a failure */
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "hello async") != NULL);
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0); /* the call closed its own job */

    /* Cancelling a live long child must not wait it out. */
    j = nm_json_new_object();
    nm_json_set(j, "command",
                nm_json_new_string("ping -n 31 127.0.0.1 >nul"));
    args = nm_json_dump(j);
    nm_json_free(j);
    e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);
    ASSERT_EQ(t->step(e, &r), NM_TOOL_RUNNING);
    long t0 = (long)GetTickCount64();
    t->end(e);
    ASSERT_TRUE((long)GetTickCount64() - t0 < 3000);
    ASSERT_EQ(nm_proc_count(), 0);

    nm_toolset_free(ts);
}

/* The inactivity deadline on Windows: a silent job's readiness event
 * never fires, so wait_ms is what re-steps the tool and stops the
 * child (the POSIX twin is test_run_command_silent_child_is_stopped). */
static void test_run_command_silent_child_times_out_on_windows(void)
{
    nm_proc_reset();
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "run_command");
    ASSERT_NOT_NULL(t);
    ASSERT_NOT_NULL(t->wait_ms);

    rc_set_budget("500");
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command",
                nm_json_new_string("ping -n 31 127.0.0.1 >nul"));
    char *args = nm_json_dump(j);
    nm_json_free(j);
    NmToolExec *e = t->begin(t, args, NULL);
    free(args);
    ASSERT_NOT_NULL(e);

    /* The worker owns the child's inactivity budget; the parent has no
     * total deadline. The worker's real clock ends the 500 ms silent
     * child, so this test pays that slice. */
    NmToolResult r = { 0 };
    ASSERT_EQ(drive_virtual(t, e, &r, 15000, 0), 0);
    t->end(e);
    rc_set_budget(NULL); /* restore the default */

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r.output);
    ASSERT_NOT_NULL(strstr(r.output, "timed out"));
    ASSERT_TRUE(strncmp(r.output, "Command timed out after ", 24) == 0);
    nm_tool_result_free(&r);
    ASSERT_EQ(nm_proc_count(), 0); /* the timeout closed the job itself */
    nm_toolset_free(ts);
}
#endif /* _WIN32 */

/* ---------------------------------------------------------------- */
/* The one result shape, across the toolset                          */
/* ---------------------------------------------------------------- */

/* Every tool's result is a one-line status, then its body under
 * "Output:" (tools_internal.h) — never a bare body with no status line,
 * which is how run_command used to hand back an exit code nobody could
 * read (the transcript's `error:` prefix was the only signal that a
 * command had failed). A refusal is its status line ALONE: the call
 * produced no output, so there is no section to mistake for one. */
static void shape_assert_status_then_body(const NmToolResult *r)
{
    ASSERT_NOT_NULL(r->output);
    const char *nl = strchr(r->output, '\n');
    ASSERT_NOT_NULL(nl); /* the status line, and the section after it */
    ASSERT_TRUE(strncmp(nl + 1, "Output:", 7) == 0);
}

static void shape_assert_refusal(const NmToolResult *r)
{
    ASSERT_EQ(r->status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(r->output);
    ASSERT_TRUE(strchr(r->output, '\n') == NULL); /* status line only */
}

/* This test runs on BOTH platforms, while the shared arg builders above
 * (args_dump / exec_args / reported_job_id / stdin_args) live in the
 * POSIX-only block: these three are its own. */
static char *shape_dump(NmJson *j)
{
    char *s = nm_json_dump(j);
    nm_json_free(j);
    return s;
}

static char *shape_cmd_args(const char *cmd, long yield_ms)
{
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "command", nm_json_new_string(cmd));
    if (yield_ms > 0)
        nm_json_set(j, "yield_time_ms", nm_json_new_number(yield_ms));
    return shape_dump(j);
}

/* The job id out of a "... job ID N ..." status line. */
static int shape_job_id(const char *output)
{
    const char *p = output ? strstr(output, "job ID ") : NULL;
    return p ? atoi(p + 7) : -1;
}

static void test_every_tool_result_has_one_shape(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    char *file = scratch_path("shape.txt");
    char *missing = scratch_path("shape-missing.txt");
    char *dir = strdup(scratch_dir());
    FILE *f = file ? fopen(file, "wb") : NULL;
    if (f) {
        fputs("shape\n", f);
        fclose(f);
    }
    ASSERT_NOT_NULL(file);
    ASSERT_NOT_NULL(missing);
    ASSERT_NOT_NULL(dir);
    remove(missing); /* the refusal case below must not find it */

    NmJson *j;
    char *args;
    NmToolResult r;

    /* The file tools: a path in, a body under the status line out. */
    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(file));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(file));
    nm_json_set(j, "content", nm_json_new_string("shape\n"));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "write_file", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(file));
    nm_json_set(j, "old_string", nm_json_new_string("shape"));
    nm_json_set(j, "new_string", nm_json_new_string("shaped"));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "edit_file", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(dir));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "list_dir", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(dir));
    nm_json_set(j, "needle", nm_json_new_string("shaped"));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "search_dir", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    /* run_command: the exit status IS the status line. */
    args = shape_cmd_args("echo shape", 5000);
    r = nm_toolset_execute(ts, "run_command", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 0\n", 27) == 0);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    /* exec_command, its exit path... */
#ifdef _WIN32
    args = shape_cmd_args("echo shape", 10000);
#else
    args = shape_cmd_args("printf 'shape\\n'; exit 0", 5000);
#endif
    r = nm_toolset_execute(ts, "exec_command", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_TRUE(strncmp(r.output, "Process exited with code 0\n", 27) == 0);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    /* ...its still-running path: a job id, and nothing captured yet.
     * Driven on the async seam the way the exec tests drive a live
     * child: the synchronous pump would pay the yield window on the real
     * clock. (`cat` on POSIX; on Windows the MSYS `cat` — and the
     * `printf` above — are not what a job inherits, so findstr reads its
     * own stdin, exactly as the Windows exec test does.) */
#ifdef _WIN32
    args = shape_cmd_args("findstr /r \".*\"", 10000);
#else
    args = shape_cmd_args("cat", 300);
#endif
    r = exec_virtual("exec_command", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    int job = shape_job_id(r.output);
    ASSERT_TRUE(job > 0);
    nm_tool_result_free(&r);

    /* ...write_stdin feeding that job: a real write, so the 5 s
     * empty-poll floor is not paid, and the window closes on a job that
     * is still running... */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
#ifdef _WIN32
    nm_json_set(j, "input", nm_json_new_string("\r\n"));
#else
    nm_json_set(j, "input", nm_json_new_string("shape\n"));
#endif
    nm_json_set(j, "yield_time_ms", nm_json_new_number(300));
    args = shape_dump(j);
    r = exec_virtual("write_stdin", args, 0);
    free(args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    ASSERT_TRUE(strstr(r.output, "Process running with job ID") != NULL);
    nm_tool_result_free(&r);

    /* ...and kill_job on it. */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "kill_job", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    shape_assert_status_then_body(&r);
    nm_tool_result_free(&r);
    free(args);

    /* The refusals: one status line, no section (the call produced no
     * output because it never ran). */
    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(missing));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "read_file", args, NULL);
    shape_assert_refusal(&r);
    ASSERT_TRUE(strstr(r.output, "cannot read") != NULL);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "path", nm_json_new_string(missing));
    nm_json_set(j, "content", nm_json_new_string("x\n"));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "edit_file", args, NULL);
    shape_assert_refusal(&r);
    nm_tool_result_free(&r);
    free(args);

    args = shape_cmd_args("", 5000);
    r = nm_toolset_execute(ts, "run_command", args, NULL);
    shape_assert_refusal(&r);
    ASSERT_TRUE(strstr(r.output, "missing or empty command") != NULL);
    nm_tool_result_free(&r);
    free(args);

    r = nm_toolset_execute(ts, "exec_command", "{}", NULL);
    shape_assert_refusal(&r);
    nm_tool_result_free(&r);

    /* The job above is gone: both job tools refuse it by name. */
    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
    nm_json_set(j, "input", nm_json_new_string("x\n"));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "write_stdin", args, NULL);
    shape_assert_refusal(&r);
    nm_tool_result_free(&r);
    free(args);

    j = nm_json_new_object();
    nm_json_set(j, "job_id", nm_json_new_number(job));
    args = shape_dump(j);
    r = nm_toolset_execute(ts, "kill_job", args, NULL);
    shape_assert_refusal(&r);
    nm_tool_result_free(&r);
    free(args);

    /* An unknown tool: the same refusal shape, from the toolset itself. */
    r = nm_toolset_execute(ts, "bogus_tool", "{}", NULL);
    shape_assert_refusal(&r);
    nm_tool_result_free(&r);

    free(file);
    free(missing);
    free(dir);
    nm_toolset_free(ts);
}

/* ---------------------------------------------------------------- */
/* load_skill (Agent Skills activation)                              */
/* ---------------------------------------------------------------- */

/* mkdir -p for the fixture tree (forward slashes; Windows accepts). */
static void skills_mkdir_p(const char *path)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
    mkdir(buf, 0755);
}

/* The user tier pinned to a directory this run never creates: a dev
 * box's real ~/.agents/skills must not leak into these assertions, the
 * same isolation the agent-building tests apply. */
static void skills_pin_user_tier(void)
{
    char none[128];
#ifdef _WIN32
    snprintf(none, sizeof(none), "C:/Users/Public/nm-skills-none-%d",
             (int)getpid());
#else
    snprintf(none, sizeof(none), "/tmp/nm-skills-none-%d", (int)getpid());
#endif
    nm_skills_set_global_dir(none);
}

/* A scratch registry holding ONE skill. */
static NmSkills *skill_fixture(const char *sub)
{
    skills_pin_user_tier();
    char proj[512], dir[600], md[700];
    snprintf(proj, sizeof(proj), "%s/skill-fixture-%s", scratch_dir(), sub);
    snprintf(dir, sizeof(dir), "%s/.agents/skills/pdf", proj);
    skills_mkdir_p(dir);
    snprintf(md, sizeof(md), "%s/SKILL.md", dir);
    FILE *f = fopen(md, "wb");
    if (f) {
        fputs("---\nname: pdf\ndescription: Extract PDF text.\n---\n\n"
              "# PDF\n\nUse pypdf.\n",
              f);
        fclose(f);
    }
    return nm_skills_new(proj);
}

/* Found: the one result shape, the body with its frontmatter stripped,
 * and the directory line the model resolves relative paths from. */
static void test_load_skill_reads_body(void)
{
    NmSkills *reg = skill_fixture("body");
    ASSERT_NOT_NULL(reg);
    NmToolCtx ctx = { .workdir = NULL, .ledger = NULL, .skills = reg };

    NmToolset *ts = nm_toolset_new_defaults();
    nm_toolset_add_skills(ts, reg);
    ASSERT_NOT_NULL(nm_toolset_find(ts, "load_skill"));

    NmJson *j = nm_json_new_object();
    nm_json_set(j, "name", nm_json_new_string("pdf"));
    char *args = nm_json_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "load_skill", args, &ctx);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    ASSERT_TRUE(strstr(r.output, "Loaded skill 'pdf'") == r.output);
    ASSERT_NOT_NULL(strstr(r.output, "Output:"));
    ASSERT_NOT_NULL(strstr(r.output, "Skill directory:"));
    ASSERT_NOT_NULL(strstr(r.output, "Use pypdf."));
    ASSERT_NULL(strstr(r.output, "name: pdf")); /* frontmatter stripped */
    nm_tool_result_free(&r);
    free(args);
    nm_json_free(j);
    nm_toolset_free(ts);
    nm_skills_free(reg);
}

/* A wrong name is refused BY name — never a fuzzy match (the model read
 * the menu, so a guess is its own fact). */
static void test_load_skill_unknown_name(void)
{
    NmSkills *reg = skill_fixture("unknown");
    ASSERT_NOT_NULL(reg);
    NmToolCtx ctx = { .workdir = NULL, .ledger = NULL, .skills = reg };

    NmToolset *ts = nm_toolset_new_defaults();
    nm_toolset_add_skills(ts, reg);
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "name", nm_json_new_string("nope"));
    char *args = nm_json_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "load_skill", args, &ctx);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "no skill named 'nope'"));
    nm_tool_result_free(&r);
    free(args);
    nm_json_free(j);
    nm_toolset_free(ts);
    nm_skills_free(reg);
}

/* No registry in the call context (a bare embedder, a direct caller): a
 * refusal naming the absence, never a reach for a cwd of its own. */
static void test_load_skill_without_registry(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    /* The tool is registered by hand here: the case is the tool's own
     * answer when the CALL CONTEXT carries no registry, which the
     * discovery gate would otherwise never let it be asked. */
    nm_toolset_add(ts, &nm_tool_load_skill);
    NmJson *j = nm_json_new_object();
    nm_json_set(j, "name", nm_json_new_string("pdf"));
    char *args = nm_json_dump(j);
    NmToolResult r = nm_toolset_execute(ts, "load_skill", args, NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "no skills"));
    nm_tool_result_free(&r);
    free(args);
    nm_json_free(j);
    nm_toolset_free(ts);
}

/* The gate: no skills, no tool; skills, the tool; and a second call
 * does not duplicate it (a /provider switch rebuilds the agent while
 * this toolset lives). */
static void test_toolset_skills_gate(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    size_t base = nm_toolset_len(ts);

    skills_pin_user_tier();
    NmSkills *empty = nm_skills_new(scratch_dir()); /* no .agents/skills */
    nm_toolset_add_skills(ts, empty);
    ASSERT_EQ(nm_toolset_len(ts), base); /* nothing found: nothing added */
    nm_skills_free(empty);

    NmSkills *reg = skill_fixture("gate");
    nm_toolset_add_skills(ts, reg);
    ASSERT_EQ(nm_toolset_len(ts), base + 1);
    ASSERT_NOT_NULL(nm_toolset_find(ts, "load_skill"));
    nm_toolset_add_skills(ts, reg); /* the idempotent second call */
    ASSERT_EQ(nm_toolset_len(ts), base + 1);
    nm_skills_free(reg);
    nm_toolset_free(ts);
}

/* The serialized order is a stable partition: tools without a render
 * hook first, hooked tools last — whatever order they were registered
 * in, load_skill (added after the defaults) included. */
static void test_schema_json_hooked_tools_last(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    skills_pin_user_tier();
    NmSkills *reg = skill_fixture("order");
    nm_toolset_add_skills(ts, reg);
    ASSERT_NOT_NULL(nm_toolset_find(ts, "load_skill"));

    const char *err = NULL;
    const char *json = nm_toolset_to_json(ts);
    NmJson *arr = nm_json_parse(json, strlen(json), &err);
    ASSERT_NOT_NULL(arr);
    ASSERT_EQ(nm_json_len(arr), nm_toolset_len(ts));

    /* Expected: registration order within each group, statics first. */
    int pos = 0;
    int hooked = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < nm_toolset_len(ts); i++) {
            const NmTool *t = nm_toolset_get(ts, i);
            if ((t->render != NULL) != (pass == 1))
                continue;
            hooked += pass;
            NmJson *fn = nm_json_get(nm_json_at(arr, pos), "function");
            ASSERT_STR_EQ(nm_json_str(nm_json_get(fn, "name")), t->name);
            pos++;
        }
    }
    ASSERT_EQ(pos, (int)nm_json_len(arr));
    ASSERT_TRUE(hooked >= 4); /* run_command, write_stdin, web_search,
                               * web_fetch */

    /* load_skill is static, so it precedes run_command despite being
     * registered after it. */
    int skill_at = -1, run_at = -1;
    for (int i = 0; i < pos; i++) {
        NmJson *fn = nm_json_get(nm_json_at(arr, i), "function");
        const char *nm = nm_json_str(nm_json_get(fn, "name"));
        if (strcmp(nm, "load_skill") == 0)
            skill_at = i;
        if (strcmp(nm, "run_command") == 0)
            run_at = i;
    }
    ASSERT_TRUE(skill_at >= 0 && run_at >= 0 && skill_at < run_at);

    nm_json_free(arr);
    nm_skills_free(reg);
    nm_toolset_free(ts);
}

/* The pin's tripwire: file scope (a static function, not a nested one). */
TEST_KEEPALIVE_PIN_CHECK();

int main(int argc, char **argv)
{
    (void)argc;
    /* Where THIS binary lives: the worker helper is beside it (see
     * test_set_prog_path). */
    test_set_prog_path(argc > 0 ? argv[0] : NULL);
    printf("test_tools:\n");
    set_worker_env();
    g_cfg = nm_config_new();
    if (!g_cfg) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    nm_config_set_store(g_cfg);
    test_net_pin_keepalive_off(g_cfg);
    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_registry_defaults);
    RUN_TEST(test_load_skill_reads_body);
    RUN_TEST(test_load_skill_unknown_name);
    RUN_TEST(test_load_skill_without_registry);
    RUN_TEST(test_toolset_skills_gate);
    RUN_TEST(test_unknown_tool_error);
    RUN_TEST(test_schema_json);
    RUN_TEST(test_schema_json_renders_timeouts);
    RUN_TEST(test_schema_json_hooked_tools_last);
    RUN_TEST(test_tool_emoji_presentation_only);
    RUN_TEST(test_read_file_byte_exact);
    RUN_TEST(test_read_file_line_numbers_and_window);
    RUN_TEST(test_read_file_missing);
    RUN_TEST(test_read_file_ledger_skips_a_repeat);
    RUN_TEST(test_read_file_image_branch);
    RUN_TEST(test_read_file_image_branch_beats_window_args);
    RUN_TEST(test_read_file_image_too_large);
    RUN_TEST(test_read_file_binary_names_what_it_is);
    RUN_TEST(test_read_file_unsupported_container);
    RUN_TEST(test_read_file_jpeg_metadata_before_sof);
    RUN_TEST(test_read_file_image_without_dimensions);
    RUN_TEST(test_read_file_description_names_the_attachable_set);
    RUN_TEST(test_read_file_description_leads_with_the_image_case);
    RUN_TEST(test_read_file_text_has_no_image);
    RUN_TEST(test_read_file_truncates_with_resume_marker);
    RUN_TEST(test_read_file_resume_marker_counts_omitted_lines);
    RUN_TEST(test_read_file_empty_and_directory);
    RUN_TEST(test_edit_file_unique_replace);
    RUN_TEST(test_edit_file_writes_astral_escaping);
    RUN_TEST(test_edit_file_ambiguous_fails_loudly);
    RUN_TEST(test_edit_file_replace_all);
    RUN_TEST(test_edit_file_no_match);
    RUN_TEST(test_edit_file_multiline_literal);
    RUN_TEST(test_edit_file_multiline_diff_fits);
    RUN_TEST(test_write_file_creates_byte_exact);
    RUN_TEST(test_write_file_overwrites_and_reports);
    RUN_TEST(test_write_file_empty_content_truncates);
    RUN_TEST(test_write_file_reports_singular_line);
    RUN_TEST(test_write_file_workdir_relative_path);
    RUN_TEST(test_write_file_missing_parent_refuses);
    RUN_TEST(test_write_file_missing_args);
#ifndef _WIN32
    RUN_TEST(test_write_file_failed_write_keeps_original);
#endif
#ifndef _WIN32
    RUN_TEST(test_write_seam_preserves_mode);
#endif
    RUN_TEST(test_write_refuses_readonly_target);
    RUN_TEST(test_write_refuses_non_file_target);
    RUN_TEST(test_write_follows_symlink);
#ifdef _WIN32
    RUN_TEST(test_write_preserves_attributes);
#endif
    RUN_TEST(test_list_dir);
    RUN_TEST(test_search_dir_literal);
    RUN_TEST(test_search_dir_file_or_directory_root);
    RUN_TEST(test_search_dir_file_root_not_text);
    RUN_TEST(test_search_dir_hit_clamp_is_char_safe);
    RUN_TEST(test_search_dir_truncates_with_budget_notice);
    RUN_TEST(test_search_dir_worker_large_file);
    RUN_TEST(test_tool_runner_protocol);
    RUN_TEST(test_tool_runner_streams_and_assembles);
    RUN_TEST(test_tool_runner_crash_without_meta);
    RUN_TEST(test_tool_runner_timeout_kills_and_reports);
    RUN_TEST(test_tool_runner_cancel_is_prompt);
    RUN_TEST(test_tool_runner_oversized_output_is_refused);
    RUN_TEST(test_tool_runner_bad_frame_is_refused);
    RUN_TEST(test_tool_runner_list_dir_round_trip);
    RUN_TEST(test_truncate_tail_fits_and_caps);
    RUN_TEST(test_truncate_tail_keeps_utf8_boundary);
    RUN_TEST(test_clamp_output_head_only);
    RUN_TEST(test_run_command_exit_zero);
    RUN_TEST(test_run_command_exit_nonzero);
    RUN_TEST(test_run_command_accepts_command_aliases);
    RUN_TEST(test_run_command_refusal_names_expected_key);
    RUN_TEST(test_run_command_workdir);
    RUN_TEST(test_run_command_workdir_from_context);
    RUN_TEST(test_run_command_invalid_workdir_refused);
    RUN_TEST(test_exec_command_invalid_workdir_refused);
    RUN_TEST(test_every_tool_result_has_one_shape);
    RUN_TEST(test_spawn_capture_api);
#ifndef _WIN32
    RUN_TEST(test_spawn_capture_sigpipe_is_default);
    RUN_TEST(test_run_command_sigpipe_is_default);
#endif
    RUN_TEST(test_tool_plan_lists_args_in_order);
    RUN_TEST(test_tool_plan_escapes_newlines);
    RUN_TEST(test_tool_plan_clamps_long_values);
    RUN_TEST(test_tool_plan_degenerate_args);
#ifndef _WIN32
    RUN_TEST(test_run_command_async);
    RUN_TEST(test_run_command_async_silent_reports_empty);
    RUN_TEST(test_run_command_bad_args);
    RUN_TEST(test_run_command_output_is_clamped);
    RUN_TEST(test_run_command_cancel_is_prompt);
    RUN_TEST(test_run_command_cancel_kills_the_child);
    RUN_TEST(test_run_command_cancel_kills_the_process_group);
    RUN_TEST(test_run_command_stdin_is_dev_null);
    RUN_TEST(test_run_command_async_stdin_is_dev_null);
    RUN_TEST(test_run_command_silent_child_is_stopped);
    RUN_TEST(test_run_command_lingering_child_is_stopped);
    RUN_TEST(test_run_command_output_resets_the_deadline);
    RUN_TEST(test_run_command_deadline_can_be_disabled);
    RUN_TEST(test_exec_command_exits_within_window);
    RUN_TEST(test_exec_command_nonzero_exit);
    RUN_TEST(test_exec_command_is_a_pty_with_merged_streams);
    RUN_TEST(test_exec_command_yields_job_id);
#ifndef _WIN32
#ifndef __APPLE__
    RUN_TEST(test_exec_retired_handle_polls_for_exit);
#endif
#endif
    RUN_TEST(test_exec_command_yield_string_form);
    RUN_TEST(test_exec_command_yield_garbage_string_uses_default);
    RUN_TEST(test_exec_command_yield_window_clamped);
    RUN_TEST(test_exec_command_yield_clamp_is_reported);
    RUN_TEST(test_exec_command_yield_in_range_not_annotated);
    RUN_TEST(test_exec_command_missing_command);
    RUN_TEST(test_exec_command_accepts_command_aliases);
    RUN_TEST(test_exec_command_refusal_names_expected_key);
    RUN_TEST(test_exec_command_workdir);
    RUN_TEST(test_exec_command_schema_names_shell_and_login);
    RUN_TEST(test_exec_command_login_refused_when_gated_off);
    RUN_TEST(test_exec_command_login_on_a_loginless_shell);
    RUN_TEST(test_exec_command_shell_validation_refusals);
    RUN_TEST(test_exec_command_login_garbage_refused);
#ifndef _WIN32
    RUN_TEST(test_exec_command_login_gate_on_runs_a_login_shell);
    RUN_TEST(test_exec_command_missing_shell_reports_why);
#endif
    RUN_TEST(test_exec_command_output_clamped_head_and_tail);
    RUN_TEST(test_clamp_job_output_trims_and_marks_empty);
    RUN_TEST(test_write_stdin_round_trip);
    RUN_TEST(test_write_stdin_yield_string_form);
    RUN_TEST(test_write_stdin_yield_window_by_mode);
    RUN_TEST(test_write_stdin_poll_ceiling_is_configurable);
    RUN_TEST(test_write_stdin_partial_line_and_eof);
    RUN_TEST(test_write_stdin_interior_marker_rejected);
    RUN_TEST(test_write_stdin_unknown_job);
    RUN_TEST(test_write_stdin_reads_progress);
    RUN_TEST(test_write_stdin_interest_includes_write);
    RUN_TEST(test_kill_job_stops_and_reports);
    RUN_TEST(test_kill_job_unknown);
    RUN_TEST(test_exec_job_lifecycle);
#endif
#ifdef _WIN32
    RUN_TEST(test_exec_job_roundtrip_on_windows);
    RUN_TEST(test_run_command_worker_on_windows);
    RUN_TEST(test_run_command_silent_child_times_out_on_windows);
#endif
    TEST_SUMMARY();
}
