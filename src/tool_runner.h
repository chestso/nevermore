/* tool_runner.h - the one parent-side tool executor
 *
 * Every worker-backed tool points its vtable at these five functions
 * during the migration; phase 4 replaces the vtable with a spec and the
 * agent calls them directly. The runner is the only code that spawns a
 * tool worker, parses its frames, enforces its budget, and applies the
 * result. Tools never see the event loop.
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
int nm_tool_process_deadline_ms(const NmToolExec *e);
void nm_tool_process_end(NmToolExec *e);

/* The blocking wrapper the vtable's `.execute` points at. */
NmToolResult nm_tool_process_exec(const NmTool *tool, const char *args_json,
                                  const NmToolCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* NM_TOOL_RUNNER_H */
