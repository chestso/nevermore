/* tool_proc_w32.c - tool-worker process seam (Windows)
 *
 * The request is a delete-on-close temp file handed to the child as
 * stdin; the response is an anonymous pipe. A pipe HANDLE has no
 * data-ready primitive, so the existing proc_w32 pattern applies: one
 * reader thread fills a bounded buffer and signals an auto-reset event,
 * and that event is the loop's wait handle. The worker is assigned to a
 * Job Object so a cancel kills its whole tree.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 /* CancelSynchronousIo */
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "tool_proc.h"
#include "transport.h"

struct NmToolProc
{
    HANDLE process;
    HANDLE job;
    HANDLE out_read;
    HANDLE ready;
    HANDLE thread;
    CRITICAL_SECTION lock;
    char *buf;
    size_t len;
    size_t off;
    size_t cap;
    int eof;
    int exited;
    int code;
};

static wchar_t *utf8_to_wide(const char *s)
{
    if (!s)
        return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = malloc((size_t)n * sizeof(*w));
    if (!w)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static DWORD WINAPI reader_thread(LPVOID param)
{
    NmToolProc *p = param;
    char chunk[8192];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(p->out_read, chunk, (DWORD)sizeof(chunk), &got, NULL) ||
            got == 0)
            break;
        EnterCriticalSection(&p->lock);
        if (p->len + got > p->cap) {
            size_t ncap = p->cap ? p->cap : 8192;
            while (ncap < p->len + got)
                ncap *= 2;
            char *nb = realloc(p->buf, ncap);
            if (!nb) {
                p->eof = 1;
                LeaveCriticalSection(&p->lock);
                break;
            }
            p->buf = nb;
            p->cap = ncap;
        }
        memcpy(p->buf + p->len, chunk, got);
        p->len += got;
        LeaveCriticalSection(&p->lock);
        SetEvent(p->ready);
    }
    EnterCriticalSection(&p->lock);
    p->eof = 1;
    LeaveCriticalSection(&p->lock);
    SetEvent(p->ready);
    return 0;
}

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

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    wchar_t *wexe = utf8_to_wide(exe);
    if (!wexe) {
        if (err && errsz)
            snprintf(err, errsz, "invalid worker path");
        return NULL;
    }

    wchar_t tmpdir[MAX_PATH + 2];
    wchar_t tmppath[MAX_PATH + 2];
    if (GetTempPathW(MAX_PATH + 1, tmpdir) == 0 ||
        GetTempFileNameW(tmpdir, L"nmt", 0, tmppath) == 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create request file");
        free(wexe);
        return NULL;
    }
    HANDLE req = CreateFileW(tmppath, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_DELETE, &sa,
                             CREATE_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY |
                                 FILE_FLAG_DELETE_ON_CLOSE,
                             NULL);
    DeleteFileW(tmppath);
    if (req == INVALID_HANDLE_VALUE) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create request file: %lu",
                     (unsigned long)GetLastError());
        free(wexe);
        return NULL;
    }
    DWORD wrote = 0;
    if ((request_len && (!WriteFile(req, request, (DWORD)request_len, &wrote,
                                    NULL) ||
                         wrote != request_len)) ||
        SetFilePointer(req, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
        if (err && errsz)
            snprintf(err, errsz, "cannot stage request: %lu",
                     (unsigned long)GetLastError());
        CloseHandle(req);
        free(wexe);
        return NULL;
    }

    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create response pipe: %lu",
                     (unsigned long)GetLastError());
        CloseHandle(req);
        free(wexe);
        return NULL;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, NULL);
    if (nul == INVALID_HANDLE_VALUE) {
        if (err && errsz)
            snprintf(err, errsz, "cannot open NUL: %lu",
                     (unsigned long)GetLastError());
        CloseHandle(req);
        CloseHandle(rd);
        CloseHandle(wr);
        free(wexe);
        return NULL;
    }

    size_t cmd_cap = wcslen(wexe) + 32;
    wchar_t *cmd = malloc(cmd_cap * sizeof(*cmd));
    if (!cmd) {
        if (err && errsz)
            snprintf(err, errsz, "out of memory");
        CloseHandle(req);
        CloseHandle(rd);
        CloseHandle(wr);
        CloseHandle(nul);
        free(wexe);
        return NULL;
    }
    _snwprintf(cmd, cmd_cap, L"\"%s\" __tool", wexe);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = req;
    si.hStdOutput = wr;
    si.hStdError = nul;

    BOOL ok = CreateProcessW(wexe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si,
                             &pi);
    DWORD spawned_err = ok ? 0 : GetLastError();
    CloseHandle(req);
    CloseHandle(wr);
    CloseHandle(nul);
    free(cmd);
    free(wexe);
    if (!ok) {
        if (err && errsz)
            snprintf(err, errsz, "cannot start tool worker: %lu",
                     (unsigned long)spawned_err);
        CloseHandle(rd);
        return NULL;
    }
    CloseHandle(pi.hThread);

    NmToolProc *p = calloc(1, sizeof(*p));
    if (!p) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(rd);
        if (err && errsz)
            snprintf(err, errsz, "out of memory");
        return NULL;
    }
    InitializeCriticalSection(&p->lock);
    p->process = pi.hProcess;
    p->out_read = rd;
    p->code = -1;
    p->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!p->ready)
        goto fail;

    p->job = CreateJobObjectW(NULL, NULL);
    if (p->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;
        memset(&jl, 0, sizeof(jl));
        jl.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p->job, JobObjectExtendedLimitInformation,
                                &jl, sizeof(jl));
        AssignProcessToJobObject(p->job, p->process);
    }

    p->thread = CreateThread(NULL, 0, reader_thread, p, 0, NULL);
    if (!p->thread)
        goto fail;
    return p;

fail:
    if (err && errsz)
        snprintf(err, errsz, "cannot start worker reader: %lu",
                 (unsigned long)GetLastError());
    if (p->job)
        TerminateJobObject(p->job, 1);
    TerminateProcess(p->process, 1);
    WaitForSingleObject(p->process, INFINITE);
    if (p->thread)
        CloseHandle(p->thread);
    if (p->job)
        CloseHandle(p->job);
    if (p->ready)
        CloseHandle(p->ready);
    CloseHandle(p->process);
    CloseHandle(p->out_read);
    DeleteCriticalSection(&p->lock);
    free(p);
    return NULL;
}

int nm_tool_proc_read(NmToolProc *p, void *buf, size_t cap)
{
    if (!p || !buf)
        return -1;
    int rc = 0;
    EnterCriticalSection(&p->lock);
    size_t avail = p->len - p->off;
    if (avail > 0) {
        size_t take = avail < cap ? avail : cap;
        memcpy(buf, p->buf + p->off, take);
        p->off += take;
        if (p->off == p->len)
            p->off = p->len = 0;
        rc = (int)take;
    } else if (p->eof) {
        rc = -1;
    }
    LeaveCriticalSection(&p->lock);
    return rc;
}

int nm_tool_proc_wait(NmToolProc *p)
{
    if (!p)
        return 1;
    if (p->exited)
        return 1;
    DWORD w = WaitForSingleObject(p->process, 0);
    if (w == WAIT_OBJECT_0) {
        DWORD code = 1;
        GetExitCodeProcess(p->process, &code);
        p->code = (int)code;
        p->exited = 1;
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
    return p ? (intptr_t)p->ready : -1;
}

int nm_tool_proc_source_kind(void)
{
    return NM_SRC_HANDLE;
}

void nm_tool_proc_kill(NmToolProc *p)
{
    if (!p || p->exited)
        return;
    if (p->job)
        TerminateJobObject(p->job, 1);
    /* The process handle is the fallback for a denied job assignment
     * (nested-job sandboxes): the job call above is then a no-op. */
    TerminateProcess(p->process, 1);
}

void nm_tool_proc_end(NmToolProc *p)
{
    if (!p)
        return;
    if (!p->exited) {
        nm_tool_proc_kill(p);
        WaitForSingleObject(p->process, INFINITE);
    }
    if (p->thread) {
        /* The job kill closes the pipe's write ends, so the blocking read
         * returns; the cancel covers the one nested-job case that denies
         * assignment. */
        CancelSynchronousIo(p->thread);
        WaitForSingleObject(p->thread, 5000);
        CloseHandle(p->thread);
    }
    if (p->job)
        CloseHandle(p->job);
    if (p->ready)
        CloseHandle(p->ready);
    CloseHandle(p->out_read);
    CloseHandle(p->process);
    DeleteCriticalSection(&p->lock);
    free(p->buf);
    free(p);
}
