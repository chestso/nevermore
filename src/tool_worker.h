/* tool_worker.h - the hidden `nevermore __tool` filter process */

#ifndef NM_TOOL_WORKER_H
#define NM_TOOL_WORKER_H

#ifdef __cplusplus
extern "C" {
#endif

/* Returns -1 when argv is not the hidden worker invocation; otherwise
 * runs one request and returns the process exit code (0 = the request
 * produced a tool result, even an ERR result; 1 = protocol/context
 * failure). Call before any TUI/config initialization. */
int nm_tool_worker_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* NM_TOOL_WORKER_H */
