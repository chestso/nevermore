/* tool_proc.h - the OS seam for a tool-worker process
 *
 * The generic runner does not know whether a worker's response arrives on
 * a descriptor or a waitable handle; this seam owns spawn, the nonblocking
 * response read, the process group kill and the reap. One implementation
 * per OS, the same shape as proc_* / tools_spawn_*.
 */

#ifndef NM_TOOL_PROC_H
#define NM_TOOL_PROC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmToolProc NmToolProc;

/* Spawn `exe __tool` with the request bytes as its stdin, stdout as a
 * pipe, stderr to the null sink. Returns NULL and fills `err` on failure. */
NmToolProc *nm_tool_proc_spawn(const char *exe, const unsigned char *request,
                               size_t request_len, char *err, size_t errsz);

/* Nonblocking response read: >0 bytes, 0 would-block, -1 EOF/error. */
int nm_tool_proc_read(NmToolProc *p, void *buf, size_t cap);

/* Reap without blocking: 1 when the process has exited (nm_tool_proc_exit
 * is then valid), 0 while it runs. */
int nm_tool_proc_wait(NmToolProc *p);

/* Exit status (128+signal for a signal); -1 until exited. */
int nm_tool_proc_exit(const NmToolProc *p);

/* The loop handle for the response pipe, and its NmSource kind. */
intptr_t nm_tool_proc_handle(NmToolProc *p);
int nm_tool_proc_source_kind(void);

/* Kill the worker's process group/Job Object (idempotent). */
void nm_tool_proc_kill(NmToolProc *p);

/* Release: kill a live worker, reap it, close the pipe, free. */
void nm_tool_proc_end(NmToolProc *p);

#ifdef __cplusplus
}
#endif

#endif /* NM_TOOL_PROC_H */
