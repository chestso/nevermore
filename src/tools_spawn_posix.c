/* tools_spawn_posix.c - portable process spawn (POSIX)
 *
 * posix_spawn + a pipe pair; captures the child's combined output
 * (stdout+stderr to one pipe) and reports the wait status. The
 * run_command tool runs its cmd through /bin/sh -c so the model
 * gets shell semantics; nm_spawn_capture itself takes an argv.
 *
 * The tool's WORKER drives the capture: a blocking read loop with the
 * inactivity budget, no parent-side state machine. The parent only polls
 * the worker's response pipe; a SIGTERM handler in the worker kills the
 * command's process group so a cancel does not orphan a pipeline.
 */

#define _POSIX_C_SOURCE  200809L /* posix_spawn */
#define _DEFAULT_SOURCE  1       /* posix_spawn_file_actions_addchdir_np */
#define _DARWIN_C_SOURCE 1       /* the same extension on macOS */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "json.h"
#include "proc.h" /* NM_PROC_IDLE_POLL_MS */
#include "tools.h"

#include "tools_internal.h"

#include "clock.h" /* nm_monotonic_seconds (the inactivity deadline) */
#include "drive.h" /* nm_drive_run (the worker body's pump) */
#include "tool_runner.h"

#define SPAWN_CAPTURE_MAX (256 * 1024) /* hard cap; clamped result body */

/* How long the tool waits for the child's OWN exit after the child's
 * output ended, before it stops the child. The child's exit path is
 * microseconds, so this is only slop for a loaded machine — and the
 * bound for a child that closed its output and kept working (`exec
 * 1>&- 2>&-; sleep 300`). */
#define EXIT_GRACE_MS 100

/* The worker-side run_command child's process group. The parent kills the
 * WORKER's group on cancel; this handler (installed by
 * nm_tool_run_command_run) kills the command's own group first, so a
 * pipeline's grandchildren die with it. Async-signal-safe only. */
static volatile sig_atomic_t g_command_pgid;

/* A cancel that arrived while the spawn had not published its group
 * yet: the handler cannot kill what it does not know, so it records the
 * request and the spawn path finishes it. Exiting in the handler would
 * orphan the command — the leak the group kill exists to prevent. */
static volatile sig_atomic_t g_term_pending;

static void run_command_term(int sig)
{
    (void)sig;
    pid_t pg = (pid_t)g_command_pgid;
    if (pg > 0) {
        kill(-pg, SIGKILL);
        _exit(128 + SIGTERM);
    }
    g_term_pending = 1;
}

/* Resolve a bare argv[0] through PATH (posix_spawn's own search is not
 * reliable across platforms: some glibc/SELinux combinations execve the
 * bare name and yield ENOENT). Returns the program to exec — buf when
 * resolution was needed, prog when it already carries a slash — or NULL
 * when a bare name was not found. buf is per-call scratch; spawn tools
 * are not steady-state hot paths. */
static const char *resolve_prog(const char *prog, char *buf, size_t bufsz)
{
    if (!prog || strchr(prog, '/'))
        return prog;
    const char *path = getenv("PATH");
    if (path) {
        const char *p = path;
        while (*p) {
            const char *e = strchr(p, ':');
            size_t plen = e ? (size_t)(e - p) : strlen(p);
            if (plen && plen + strlen(prog) + 2 < bufsz) {
                if (plen == 1 && *p == '.') {
                    snprintf(buf, bufsz, "./%s", prog); /* "." means cwd */
                } else {
                    memcpy(buf, p, plen);
                    buf[plen] = '/';
                    strcpy(buf + plen + 1, prog);
                }
                if (access(buf, X_OK) == 0)
                    return buf;
            }
            if (!e)
                break;
            p = e + 1;
        }
    }
    return NULL;
}

/* Wire the child's stdio through the spawn file actions: stdout+stderr
 * both land on the pipe's write end (combined capture), stdin is
 * /dev/null.
 *
 * stdin must NOT be inherited. The spawn puts the child in its
 * own background process group (POSIX_SPAWN_SETPGROUP): a read of the
 * terminal's stdin there gets SIGTTIN and stops the child mid-command,
 * and a command whose stdin is any open pipe (the TUI's, or a test
 * harness's) would block until that writer closed — nevermore never
 * closes it, so the read never returns. A tool caller has no console
 * to hand down, so /dev/null is the honest semantic: a read sees EOF
 * at once. addopen names STDIN_FILENO directly, so the open cannot
 * land on some incidental free fd and leak. Order matters — the close
 * of the pipe's read end (which can BE fd 0 when stdin was closed)
 * precedes the /dev/null open, or a subsequent open could reuse the
 * still-live read fd. */
static void spawn_wire_stdio(posix_spawn_file_actions_t *fa,
                             const int fds[2])
{
    posix_spawn_file_actions_addclose(fa, fds[0]);
    posix_spawn_file_actions_addopen(fa, STDIN_FILENO, "/dev/null", O_RDONLY,
                                     0);
    posix_spawn_file_actions_adddup2(fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(fa, fds[1], STDERR_FILENO);
    if (fds[1] != STDOUT_FILENO && fds[1] != STDERR_FILENO)
        posix_spawn_file_actions_addclose(fa, fds[1]);
}

/* A tool command starts with a terminal child's signal dispositions,
 * not the launcher's. SIG_IGN survives execve, and an ignore inherited
 * from the launcher chain reaches every tool child unless the spawn
 * resets it: `grep | head` prints "write error: Broken pipe" where
 * dying quietly is the convention, because the writer gets EPIPE
 * instead of the signal, and a producer like `yes` spins on EPIPE
 * instead of dying. The chain is measured, not hypothetical: portty
 * ignores SIGPIPE and SIGXFSZ, and bash — which CATCHES those signals
 * for itself, so its own mask looks clean — restores the inherited
 * ignore in every child it execs (reset_terminating_signals), so a
 * nevermore started from portty/bash runs with both ignored. The `!`
 * shell resets the same pair by hand after fork (proc_posix.c);
 * POSIX_SPAWN_SETSIGDEF is posix_spawn's atomic equivalent. SIGINT rides
 * along for the trap proc_posix.c names: a background job of a
 * non-interactive shell inherits it ignored. Best-effort: on any failure
 * the flag is not set and the spawn behaves as it did before. */
static void spawn_attr_sigdefault(posix_spawnattr_t *attr, int *flags)
{
#ifdef POSIX_SPAWN_SETSIGDEF
    sigset_t defs;
    if (sigemptyset(&defs) != 0 || sigaddset(&defs, SIGPIPE) != 0 ||
        sigaddset(&defs, SIGINT) != 0)
        return;
    if (posix_spawnattr_setsigdefault(attr, &defs) == 0)
        *flags |= POSIX_SPAWN_SETSIGDEF;
#else
    (void)attr;
    (void)flags;
#endif
}

int nm_spawn_capture_os(const char *const *argv, char **output, int *exit_code)
{
    *output = NULL;
    *exit_code = -1;

    int fds[2];
    if (pipe(fds) != 0)
        return -1;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    spawn_wire_stdio(&fa, fds);

    /* posix_spawn's PATH search is not reliable across platforms
     * (some glibc/SELinux combinations execve the bare name, which
     * yields ENOENT). Resolve a bare argv[0] through PATH ourselves. */
    char pathbuf[4096];
    const char *prog = resolve_prog(argv[0], pathbuf, sizeof(pathbuf));
    if (!prog) {
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        close(fds[1]);
        errno = ENOENT;
        return -1;
    }

    /* The child's signal dispositions are the terminal child's, not
     * the launcher's (see spawn_attr_sigdefault). */
    posix_spawnattr_t attr;
    int attr_ok = posix_spawnattr_init(&attr) == 0;
    int flags = 0;
    if (attr_ok) {
        spawn_attr_sigdefault(&attr, &flags);
        attr_ok = posix_spawnattr_setflags(&attr, flags) == 0;
    }

    /* argv is caller-terminated (NULL); posix_spawn wants the same
     * shape, cast only for the const contract. */
    extern char **environ;
    pid_t pid;
    int rc = posix_spawn(&pid, prog, &fa, attr_ok ? &attr : NULL,
                         (char *const *)argv, environ);
    if (attr_ok)
        posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        close(fds[0]);
        close(fds[1]);
        errno = rc;
        return -1;
    }
    close(fds[1]);

    /* Read the child's output into one growable buffer. */
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fds[0]);
        waitpid(pid, exit_code, 0);
        return -1;
    }
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                close(fds[0]);
                free(buf);
                waitpid(pid, exit_code, 0);
                return -1;
            }
            buf = nb;
        }
        long n = read(fds[0], buf + len, cap - len);
        if (n <= 0)
            break;
        len += (size_t)n;
        if (len >= SPAWN_CAPTURE_MAX)
            break; /* hard cap; the model sees clamped output */
    }
    close(fds[0]);

    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFEXITED(st))
        *exit_code = WEXITSTATUS(st);
    else if (WIFSIGNALED(st))
        *exit_code = 128 + WTERMSIG(st);

    buf[len] = '\0';
    *output = buf;
    return 0;
}

/* The call's workdir must be enterable before the spawn: a directory
 * the child cannot enter would leave the command in the worker's own
 * cwd — an argument the spawn ignores is worse than an omitted one
 * (the same rule resolve_shell keeps in tools_exec.c). */
int nm_tool_workdir_ok(const char *cwd, char *err, size_t errsz)
{
    if (!cwd || !*cwd)
        return 1;
    struct stat st;
    if (stat(cwd, &st) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': %s", cwd,
                     strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': not a directory",
                     cwd);
        return 0;
    }
    if (access(cwd, X_OK) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot enter workdir '%s': %s", cwd,
                     strerror(errno));
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* run_command: the worker-side command capture                     */
/* ---------------------------------------------------------------- */

struct NmToolExec
{
    pid_t pid;
    int fd;    /* child's combined stdout+stderr (non-blocking); -1 done */
    char *buf; /* captured output (growable; NUL-terminated) */
    size_t len, cap;
    int eof;  /* the read side saw EOF (or the cap closed it) */
    int code; /* exit status once reaped */
    int reaped;
    /* Inactivity deadline: the monotonic instant after which a child
     * that has produced nothing is stopped (0 = no deadline). Reset on
     * every read, so a slow-but-printing command is never cut off. */
    double deadline;
    int budget_ms; /* the budget the deadline was armed with (report text) */
    /* The grace after the OUTPUT ended: the child's own exit is a
     * separate fact from the pipe's EOF, and the two do not arrive
     * together (the pipe closes while the child is still in its exit
     * path). The tool waits this long for the child's own exit before
     * it stops it — a stopped child has no status of its own, so that
     * is reported as a note, never as a code. 0 = not armed. */
    double exit_grace;
};

static int exec_reserve(NmToolExec *e, size_t extra)
{
    if (e->len + extra + 1 <= e->cap)
        return 0;
    size_t ncap = e->cap ? e->cap : 4096;
    while (ncap < e->len + extra + 1)
        ncap *= 2;
    char *nb = realloc(e->buf, ncap);
    if (!nb)
        return -1;
    e->buf = nb;
    e->cap = ncap;
    /* Terminate the buffer HERE, not only after a read: a child that
     * produces NOTHING leaves len at 0, and the buffer is then a
     * malloc'ed block nobody ever wrote — the report would carry
     * whatever the allocator handed back (stale heap) as the command's
     * output. The empty case must read as empty. */
    e->buf[e->len] = '\0';
    return 0;
}

/* posix_spawn + pipe (NULL on failure); the read end is non-blocking so
 * the worker's pump drains only what has arrived. `cwd` (NULL =
 * inherit) rides the spawn's own chdir file action, so no process-global
 * chdir is needed and the worker's cwd is never touched. */
static NmToolExec *spawn_begin(const char *const *argv, const char *cwd)
{
    NmToolExec *e = calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    e->fd = -1;

    int fds[2];
    if (pipe(fds) != 0) {
        free(e);
        return NULL;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    spawn_wire_stdio(&fa, fds);
    if (cwd) {
        int crc = posix_spawn_file_actions_addchdir_np(&fa, cwd);
        if (crc != 0) {
            posix_spawn_file_actions_destroy(&fa);
            close(fds[0]);
            close(fds[1]);
            free(e);
            errno = crc;
            return NULL;
        }
    }

    char pathbuf[4096];
    const char *prog = resolve_prog(argv[0], pathbuf, sizeof(pathbuf));
    if (!prog) {
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        close(fds[1]);
        free(e);
        errno = ENOENT;
        return NULL;
    }

    posix_spawnattr_t attr;
    int attr_ok = posix_spawnattr_init(&attr) == 0;
    int flags = 0;
#ifdef POSIX_SPAWN_SETPGROUP
    /* Own process group (pgid = the child's pid): a cancel can then
     * stop the child AND its descendants with one kill(-pid) — a
     * `sh -c 'cmd1; cmd2'` pipeline leaves grandchildren behind — and
     * a terminal SIGINT aimed at nevermore's foreground group cannot
     * kill a running tool behind its back. */
    if (attr_ok && posix_spawnattr_setpgroup(&attr, 0) == 0)
        flags |= POSIX_SPAWN_SETPGROUP;
#endif
    /* The terminal child's signal dispositions, not the launcher's
     * (see spawn_attr_sigdefault). */
    if (attr_ok) {
        spawn_attr_sigdefault(&attr, &flags);
        attr_ok = posix_spawnattr_setflags(&attr, flags) == 0;
    }

    extern char **environ;
    pid_t pid;
    int rc = posix_spawn(&pid, prog, &fa, attr_ok ? &attr : NULL,
                         (char *const *)argv, environ);
    if (attr_ok)
        posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        close(fds[0]);
        close(fds[1]);
        free(e);
        errno = rc;
        return NULL;
    }
    close(fds[1]);
    /* Non-blocking read end: the worker's pump must not block on a read. */
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0)
        fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
    e->pid = pid;
    g_command_pgid = (sig_atomic_t)pid;
    if (g_term_pending) {
        /* The cancel landed between posix_spawn's return and the
         * publication above. Kill the group here and die the way the
         * handler would have, so the command cannot outlive us. */
        kill(-pid, SIGKILL);
        _exit(128 + SIGTERM);
    }
    e->fd = fds[0];
    return e;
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
    const char *argv[] = { "/bin/sh", "-c", cmd, NULL };
    NmToolExec *e = spawn_begin(argv, cwd);
    int spawn_errno = errno;
    nm_json_free(args); /* posix_spawn consumed argv and cwd already */
    if (!e) {
        if (err && errsz)
            snprintf(err, errsz, "failed to start command: %s",
                     strerror(spawn_errno));
        return NULL;
    }
    /* Arm the inactivity deadline (a no-op when disabled). */
    e->budget_ms = nm_tool_run_command_timeout_ms();
    if (e->budget_ms > 0)
        e->deadline = nm_monotonic_seconds() +
                      (double)e->budget_ms / 1000.0;
    return e;
}

/* Stop the child — and, when it leads its own group (the spawn sets
 * POSIX_SPAWN_SETPGROUP), its descendants with it. SIGKILL, not
 * SIGTERM: the callers are the cancel and teardown paths (and the
 * EOF-with-nothing-left-to-read path), the pipe is already closed, and
 * a prompt must not sit waiting on a child that ignores SIGTERM or
 * EPIPE. Killing an already-exited child is a no-op. */
static void kill_child(NmToolExec *e)
{
    if (e->pid <= 0)
        return;
    if (kill(-(pid_t)e->pid, SIGKILL) != 0 && errno == ESRCH) {
        /* No group of its own (platform without SETPGROUP, or the
         * group is already gone): stop the shell itself. */
        kill((pid_t)e->pid, SIGKILL);
    }
}

/* waitpid the child (EINTR-safe) and record its exit status. Blocking
 * is fine here: either the child has already exited (a zombie) or
 * kill_child just SIGKILLed it. */
static void reap_child(NmToolExec *e)
{
    if (e->reaped)
        return;
    int st = 0;
    pid_t r;
    do {
        r = waitpid((pid_t)e->pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r >= 0) {
        if (WIFEXITED(st))
            e->code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st))
            e->code = 128 + WTERMSIG(st);
    }
    e->reaped = 1;
}

/* The child's OWN exit, if it has happened: waitpid(WNOHANG) never
 * blocks and never waits for a child that is still running. Returns 1
 * when the child was reaped (its status is in e->code), 0 when it is
 * still there. */
static int try_reap(NmToolExec *e)
{
    if (e->reaped)
        return 1;
    int st = 0;
    pid_t r;
    do {
        r = waitpid((pid_t)e->pid, &st, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == (pid_t)e->pid) {
        if (WIFEXITED(st))
            e->code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st))
            e->code = 128 + WTERMSIG(st);
        else
            e->code = -1;
        e->reaped = 1;
        return 1;
    }
    if (r < 0 && errno == ECHILD) {
        /* Gone, and nobody left to report it: the status is unknown
         * (the same -1 the blocking reap leaves behind). */
        e->code = -1;
        e->reaped = 1;
        return 1;
    }
    return 0; /* still running */
}

static NmToolStatus run_command_step(NmToolExec *e, NmToolResult *out)
{
    while (!e->eof && e->fd >= 0) {
        if (exec_reserve(e, 4096) != 0) {
            e->eof = 1; /* OOM: stop reading, let the child see EPIPE */
            close(e->fd);
            e->fd = -1;
            break;
        }
        long n = read(e->fd, e->buf + e->len, e->cap - e->len - 1);
        if (n > 0) {
            e->len += (size_t)n;
            e->buf[e->len] = '\0';
            /* Progress: push the inactivity deadline out from here. */
            if (e->budget_ms > 0)
                e->deadline = nm_monotonic_seconds() +
                              (double)e->budget_ms / 1000.0;
            if (e->len >= SPAWN_CAPTURE_MAX) {
                /* Cap: stop reading and let the child die on EPIPE
                 * (matches the synchronous capture; a runaway producer
                 * must not grow the buffer without bound). */
                e->eof = 1;
                close(e->fd);
                e->fd = -1;
            }
            continue;
        }
        if (n == 0) { /* EOF: all writers closed */
            e->eof = 1;
            close(e->fd);
            e->fd = -1;
            break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break; /* nothing more right now; the fd stays subscribed */
        if (errno == EINTR)
            continue;
        e->eof = 1;
        close(e->fd);
        e->fd = -1;
        break;
    }

    /* Inactivity deadline: the child has produced nothing for the whole
     * budget. Stop it (the eof path below kills + reaps) and report
     * what we have with an explanatory note — a wedged command must not
     * hold the turn, and ask mode has no Ctrl+C to escape it. */
    char note[128];
    const char *timeout_note = NULL;
    if (!e->eof && e->budget_ms > 0 &&
        nm_monotonic_seconds() >= e->deadline) {
        e->eof = 1;
        if (e->fd >= 0) {
            close(e->fd);
            e->fd = -1;
        }
        snprintf(note, sizeof(note),
                 "Command timed out after %d ms of no output (use "
                 "exec_command for long-lived or interactive commands)",
                 e->budget_ms);
        timeout_note = note;
    }

    if (!e->eof)
        return NM_TOOL_RUNNING;

    if (!e->reaped) {
        if (timeout_note) {
            /* The inactivity stop: the tool's own kill, and the note
             * above IS the status line (the child's own status would
             * read as the command's). */
            kill_child(e);
            reap_child(e);
        } else if (!try_reap(e)) {
            /* The pipe's EOF says the OUTPUT is done — the child's own
             * exit is a separate fact, and the two do not arrive
             * together: the pipe closes while the child is still in its
             * exit path. A SIGKILL delivered there turns a normal exit
             * into a signal death, and the command's own code (0) would
             * read as 137. So wait the child's exit out (it is
             * microseconds away) and report ITS status; stop a child
             * that is still there after the grace — a stopped child has
             * no status of its own, so that is a note, never a code. */
            if (e->exit_grace == 0.0) {
                e->exit_grace = nm_monotonic_seconds() +
                                (double)EXIT_GRACE_MS / 1000.0;
                return NM_TOOL_RUNNING; /* the deadline seam re-steps us */
            }
            if (nm_monotonic_seconds() < e->exit_grace)
                return NM_TOOL_RUNNING;
            kill_child(e);
            reap_child(e);
            snprintf(note, sizeof(note),
                     "Command closed its output but kept running; stopped it "
                     "after %d ms (use exec_command for long-lived commands)",
                     EXIT_GRACE_MS);
            timeout_note = note;
        }
    }
    *out = nm_tool_result_run(e->code, timeout_note, e->buf);
    return out->status;
}

/* The worker-side drive's deadline seam: the inactivity budget while
 * output is flowing, and a short poll once the pipe closed (a live
 * child whose exit announces on nothing must be reaped, and the exit
 * grace must close). */
static int run_command_wait_ms(const NmToolExec *e)
{
    if (!e)
        return -1;
    int best = -1;
    if (!e->eof && e->fd >= 0 && e->budget_ms > 0)
        best = nm_until_ms(e->deadline);
    if (e->fd < 0 && !e->reaped) {
        int grace = e->exit_grace > 0.0 ? nm_until_ms(e->exit_grace)
                                        : NM_PROC_IDLE_POLL_MS;
        if (grace <= 0 || grace > NM_PROC_IDLE_POLL_MS)
            grace = NM_PROC_IDLE_POLL_MS;
        if (best < 0 || grace < best)
            best = grace;
    }
    return best;
}

/* The child's output pipe, readable (a descriptor on every POSIX
 * host, so the kind is the platform's own). */
static int run_command_source(NmToolExec *e, NmSource *out)
{
    if (!e || e->fd < 0)
        return 0;
    out->handle = (intptr_t)e->fd;
    out->flags = NM_INTEREST_READ;
    out->kind = NM_SRC_FD;
    return 1;
}

static void run_command_end(NmToolExec *e)
{
    if (!e)
        return;
    if (e->fd >= 0)
        close(e->fd);
    if (!e->reaped) {
        /* Cancelled mid-run (user interrupt, agent teardown): stop the
         * child instead of blocking on waitpid until it finishes on its
         * own — `sleep 300` would otherwise freeze the UI for five
         * minutes with no way out. */
        kill_child(e);
        reap_child(e);
    }
    g_command_pgid = 0;
    g_term_pending = 0;
    free(e->buf);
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

/* Worker body: drive the child's I/O synchronously, with the tool's own
 * inactivity budget. The worker may block; the parent's generic budget is
 * only the backstop. SIGTERM from a cancel kills the child's group and
 * exits (see run_command_term). */
NmToolResult nm_tool_run_command_run(const char *args_json, NmToolCtx *ctx)
{
    /* Refuse bad arguments with the synchronous path's exact sentences;
     * begin() itself only ever sees a valid command now. */
    NmJson *args = nm_json_parse(args_json, strlen(args_json), NULL);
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

    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = run_command_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, &old);

    char err[320] = "";
    NmToolExec *e = run_command_begin(NULL, args_json, ctx, err, sizeof(err));
    if (!e) {
        sigaction(SIGTERM, &old, NULL);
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
    sigaction(SIGTERM, &old, NULL);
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
    "interactive shell command to execute (runs under /bin/sh -c, with no "
    "terminal and no stdin).\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Working directory "
    "(defaults to the agent's working directory).\"}},"
    "\"required\":[\"command\"]}";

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
