/* tool_proc_posix.c - tool-worker process seam (POSIX)
 *
 * The request is a regular file (tmpfile, already unlinked) handed to the
 * child as stdin, so a large args body never depends on a pipe buffer.
 * The response is a nonblocking pipe; the child runs in its own process
 * group so cancel kills the worker and anything it spawned.
 */

#define _POSIX_C_SOURCE 200809L

#include "tool_proc.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "transport.h"

struct NmToolProc
{
    pid_t pid;
    int fd;
    int exited;
    int code;
};

NmToolProc *nm_tool_proc_spawn(const char *exe, const unsigned char *request,
                               size_t request_len, char *err, size_t errsz)
{
    if (err && errsz)
        err[0] = '\0';
    if (!exe || (!request && request_len)) {
        if (err && errsz)
            snprintf(err, errsz, "invalid worker request");
        return NULL;
    }

    FILE *req = tmpfile();
    if (!req) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create request file: %s",
                     strerror(errno));
        return NULL;
    }
    if ((request_len && fwrite(request, 1, request_len, req) != request_len) ||
        fflush(req) != 0 || fseek(req, 0, SEEK_SET) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot stage request: %s", strerror(errno));
        fclose(req);
        return NULL;
    }
    int reqfd = fileno(req);

    int fds[2];
    if (pipe(fds) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create response pipe: %s",
                     strerror(errno));
        fclose(req);
        return NULL;
    }

    NmToolProc *p = calloc(1, sizeof(*p));
    if (!p) {
        if (err && errsz)
            snprintf(err, errsz, "out of memory");
        close(fds[0]);
        close(fds[1]);
        fclose(req);
        return NULL;
    }
    p->fd = -1;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_adddup2(&fa, reqfd, STDIN_FILENO);
    if (reqfd != STDIN_FILENO)
        posix_spawn_file_actions_addclose(&fa, reqfd);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    if (fds[1] != STDOUT_FILENO)
        posix_spawn_file_actions_addclose(&fa, fds[1]);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null",
                                     O_WRONLY, 0);

    posix_spawnattr_t attr;
    int attr_ok = posix_spawnattr_init(&attr) == 0;
#ifdef POSIX_SPAWN_SETPGROUP
    if (attr_ok && posix_spawnattr_setpgroup(&attr, 0) == 0)
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
#endif

    const char *argv[] = { exe, "__tool", NULL };
    extern char **environ;
    pid_t pid = -1;
    int rc = posix_spawn(&pid, exe, &fa, attr_ok ? &attr : NULL,
                         (char *const *)argv, environ);
    if (attr_ok)
        posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    fclose(req);
    close(fds[1]);
    if (rc != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot start tool worker: %s",
                     strerror(rc));
        close(fds[0]);
        free(p);
        return NULL;
    }

    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0)
        fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
    p->pid = pid;
    p->fd = fds[0];
    p->code = -1;
    return p;
}

int nm_tool_proc_read(NmToolProc *p, void *buf, size_t cap)
{
    if (!p || p->fd < 0 || !buf)
        return -1;
    for (;;) {
        ssize_t n = read(p->fd, buf, cap);
        if (n > 0)
            return (int)n;
        if (n == 0)
            return -1; /* EOF */
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        return -1;
    }
}

int nm_tool_proc_wait(NmToolProc *p)
{
    if (!p)
        return 1;
    if (p->exited)
        return 1;
    int st = 0;
    pid_t r = waitpid(p->pid, &st, WNOHANG);
    if (r == p->pid) {
        p->exited = 1;
        if (WIFEXITED(st))
            p->code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st))
            p->code = 128 + WTERMSIG(st);
        else
            p->code = -1;
        return 1;
    }
    return 0;
}

int nm_tool_proc_exit(const NmToolProc *p)
{
    return (p && p->exited) ? p->code : -1;
}

intptr_t nm_tool_proc_handle(NmToolProc *p)
{
    return p ? (intptr_t)p->fd : -1;
}

int nm_tool_proc_source_kind(void)
{
    return NM_SRC_FD;
}

/* A polite stop first: a run_command worker's SIGTERM handler kills the
 * child's process group (which is the worker's, not the parent's), then
 * exits. A tool worker with no handler dies on the default disposition.
 * The escalation lives in nm_tool_proc_end. */
void nm_tool_proc_kill(NmToolProc *p)
{
    if (!p || p->exited)
        return;
    if (kill(-p->pid, SIGTERM) != 0)
        kill(p->pid, SIGTERM);
}

void nm_tool_proc_end(NmToolProc *p)
{
    if (!p)
        return;
    if (!p->exited) {
        nm_tool_proc_kill(p);
        int st = 0;
        /* Give a worker with a SIGTERM handler (run_command's child
         * group) a moment to clean up; then kill. This is the cancel
         * path, not the event loop. */
        int reaped = 0;
        for (int i = 0; i < 200; i++) {
            pid_t r = waitpid(p->pid, &st, WNOHANG);
            if (r == p->pid) {
                reaped = 1;
                break;
            }
            if (r < 0 && errno != EINTR)
                break;
            struct timespec ts = { 0, 1000000 }; /* 1 ms */
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            if (kill(-p->pid, SIGKILL) != 0)
                kill(p->pid, SIGKILL);
            while (waitpid(p->pid, &st, 0) < 0 && errno == EINTR)
                ;
        }
        p->exited = 1;
    }
    if (p->fd >= 0)
        close(p->fd);
    free(p);
}
