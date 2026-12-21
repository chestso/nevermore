/* tool_runner.h - the one parent-side worker-tool executor
 *
 * Every worker-backed tool points its async drive at these functions:
 * begin spawns the hidden `__tool` worker and stages the request, step
 * drains its response frames, source names the response pipe, wait_ms
 * is the tool budget's deadline seam, end reaps. The runner is the only
 * code that spawns a tool worker, parses its frames, enforces its
 * budget, and applies the result. Tools never see the event loop; the
 * agent and nm_toolset_execute drive the same seam.
 */

#ifndef NM_TOOL_RUNNER_H
#define NM_TOOL_RUNNER_H

#include "tools.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The NmTool vtable shape, one implementation for every worker tool. */
NmToolExec *nm_tool_process_begin(const NmTool *tool, const char *args_json,
                                  const NmToolCtx *ctx);
NmToolStatus nm_tool_process_step(NmToolExec *e, NmToolResult *out);
int nm_tool_process_source(NmToolExec *e, NmSource *out);
int nm_tool_process_wait_ms(const NmToolExec *e);
void nm_tool_process_end(NmToolExec *e);

#ifdef __cplusplus
}
#endif

#endif /* NM_TOOL_RUNNER_H */
