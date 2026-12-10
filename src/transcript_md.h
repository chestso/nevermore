/* transcript_md.h - the transcript's markdown serializer.
 *
 * The vision's point 2: the owned transcript (transcript.h) must
 * SERIALIZE, and markdown is the format. This is the on-demand writer
 * behind `/transcript save` — never a background journal — and there is
 * no reader: the session restores (`/session load`), and a restored
 * chat starts a NEW transcript that records the load itself.
 *
 * The record is DECLARATIONS (kind, role, source text), so the file's
 * conventions are per kind and role, never a replay of SGR:
 *
 *   SUBMIT    a blockquote line, `> **❯** <first line>` — the user's own
 *             words, never re-interpreted as markdown
 *   RUN       the model's text VERBATIM (it is markdown already)
 *   SYS       a line as written; an error or a reminder gets a bold
 *             label, a role-less line is plain, tool plumbing is plain
 *   TOOL_ROW  a blockquote row: the elbow on the FIRST row, its width as
 *             the indent after, `error:` on a failed call's lead
 *   SHELL     a fenced block, VERBATIM — SGR included, because the
 *             terminal's own bytes ARE the record
 *   IMAGE     a declaration, never the payload: alt, format, dims, size,
 *             the chat-scoped id and the `/image save <id>` that writes
 *             the bytes
 *
 * A blank row is a blank line: the record's separators survive.
 */

#ifndef NM_TRANSCRIPT_MD_H
#define NM_TRANSCRIPT_MD_H

#include <stddef.h>

#include "transcript.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Write `t` to `path` as markdown. Returns 0 on success; -1 with a
 * human-readable reason in `err` (the caller's notice). A failed write
 * removes the file rather than leaving half a transcript behind. */
int nm_transcript_write_markdown(const NmTranscript *t, const char *path,
                                 char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* NM_TRANSCRIPT_MD_H */
