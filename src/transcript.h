/* transcript.h - nevermore's owned transcript: the RECORD of
 * everything that happens interactively.
 *
 * Three stores, one owner each (see ARCHITECTURE.md, "The chat
 * transcript protocol"): the terminal owns committed bytes, nacre owns
 * streaming state, and nevermore owns TWO records - the session (the
 * wire conversation, session.h) and this, the transcript. The transcript
 * is the recording of every interactive event: what the user submitted,
 * what the model said, the tool panels, the notices, the images, the
 * `!` shell output. It serializes to markdown (the serializer is a
 * later step); it is NEVER restored (a restored chat starts a new
 * transcript that records the load itself).
 *
 * THE APPEND RULE. An entry is appended when its unit is POSTED to
 * nacre, never when nacre commits it. Nacre freezes units in post
 * order, so post-time appends reproduce the on-screen order exactly -
 * while a commit-time append would invert it (a tool round's plan
 * posts in the same drain whose flush renders content that froze
 * EARLIER, so a render-time record would read plan-then-answer where
 * the terminal reads answer-then-plan). Each funnel therefore appends
 * on its own side of its own send_msg: the system-line writers
 * (sys_decl and friends, chat_app.c), the delta post (stream_text's
 * forwarded bytes), the image post (post_image_line), the shell post
 * (shell_post), the submit echo (echo_and_clear). The markdown
 * RENDERERS never touch this record: they run inside nacre's commit
 * pass and belong to the unit-level row log (NmRowLog,
 * markdown_render.h).
 *
 * DECLARATIONS, NOT COMPOSED BYTES. An entry is (kind, role, source
 * text): the role is an NmSgrRole (colors.h) carried BY VALUE (this
 * header stays dependency-free; callers that name roles include
 * colors.h themselves), -1 = no role asked. Composed SGR bytes cannot
 * serialize to markdown; a role can. The one exception is the `!`
 * shell output, which is recorded VERBATIM, SGR included - a
 * terminal's own bytes are the record (the serializer fences them
 * as-is).
 *
 * SESSION AND TRANSCRIPT ARE SIBLINGS. Both are written from the same
 * events at the same funnels; the transcript may REFERENCE the
 * session's owned bytes (the image store's ids), never re-derive them.
 * A local-only event (a slash reply, a notice, shell output) writes
 * this record and NEVER the session - the next request stays
 * byte-identical to one made without it.
 *
 * Memory model: one geometrically grown entry array; entry text is
 * heap-owned and copied once at append (the workload is a whole
 * chat, so there are no fixed caps to maintain - an allocation
 * failure increments `dropped`, which a test can see, instead of
 * silently lying with a truncated copy). A transcript clear RESETS the
 * record (the array survives as reuse): a fresh chat's transcript is
 * fresh by design.
 */

#ifndef NM_TRANSCRIPT_H
#define NM_TRANSCRIPT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An entry's kind - which funnel said it. */
typedef enum
{
    NM_TR_SUBMIT,   /* the user's line (echoed; `!` lines included)   */
    NM_TR_RUN,      /* agent speech, coalesced per stream             */
    NM_TR_SYS,      /* a system line or body (role, text)            */
    NM_TR_TOOL_ROW, /* one tool-panel row (the declared shape)        */
    NM_TR_IMAGE,    /* an explicit image unit (never the payload)    */
    NM_TR_SHELL     /* `!` shell output, verbatim, SGR included       */
} NmTrKind;

/* NM_TR_TOOL_ROW flags. */
#define NM_TRF_FIRST  0x01 /* the panel's first row (the `╰─` elbow)  */
#define NM_TRF_FAILED 0x02 /* the call failed ("error: " lead)       */

/* One recorded event. Fixed shape: the image facts ride every entry
 * rather than a union, because entries are small and one shape keeps
 * the readers (tests, the serializer) branch-free. */
typedef struct NmTrEntry
{
    NmTrKind kind;
    int role;       /* SYS / TOOL_ROW: an NmSgrRole by value, -1 = plain  */
    unsigned flags; /* TOOL_ROW: NM_TRF_*                            */
    int stream;     /* RUN: NM_STREAM_ID_* by value; -1 otherwise        */

    char *text; /* heap copy; NULL = a blank row                   */
    size_t text_len;
    size_t text_cap; /* RUN/SHELL coalescing reuse                     */

    /* NM_TR_IMAGE: the declaration, never the payload. `image_id` is
     * the CHAT-scoped number /image save takes (the session store's
     * index + 1), -1 for a raw post the store did not take. The source
     * is referenced by hash + length (the commit pass completes the
     * display spec by matching them - see nm_transcript_image_spec),
     * never by a copied data URL: payload bytes belong to the session.
     * `image_transport` is -1 until that completion. */
    long image_id;
    uint64_t image_hash; /* FNV-1a of the full source URL             */
    size_t image_url_len;
    char alt[64];
    int image_format; /* NmImageFormat by value                       */
    int image_w, image_h;
    size_t image_bytes;         /* decoded source bytes (what the marker says) */
    int image_transport;        /* TuiImageTransport by value, -1 unknown */
    int image_cols, image_rows; /* the reserved display cells        */
    char image_reason[48];      /* degradation reason; "" = rendered       */
    int image_spec_done;        /* the commit pass completed the spec      */
} NmTrEntry;

typedef struct NmTranscript NmTranscript;

NmTranscript *nm_transcript_new(void);
void nm_transcript_free(NmTranscript *t);

/* A new chat's record (tui_msg_transcript_clear): every entry goes,
 * the arrays stay as reuse. */
void nm_transcript_reset(NmTranscript *t);

/* Entries, in append (== on-screen) order. Borrowed, valid until the
 * next mutation. */
size_t nm_transcript_len(const NmTranscript *t);
const NmTrEntry *nm_transcript_get(const NmTranscript *t, size_t i);

/* Allocation failures this record swallowed (a record must never
 * block the app; it must also never fail silently). */
unsigned nm_transcript_dropped(const NmTranscript *t);

/* FNV-1a over the image source's bytes - the spec-match key, shared
 * by the post funnel and the commit pass's completion. */
uint64_t nm_transcript_url_hash(const char *url, size_t len);

/* The feeds. Every one appends and posts in the same breath; order is
 * the contract (see the append rule above). */

/* The user's line. Closes the open run. */
void nm_transcript_submit(NmTranscript *t, const char *text);

/* Agent speech: appends into the open RUN of `stream`, opening one
 * when the last entry is not that run (a stream end, or any other
 * feed, closed it). */
void nm_transcript_run(NmTranscript *t, int stream, const char *bytes,
                       size_t len);

/* The stream ended: the next delta opens a NEW run, even on the same
 * stream (a tool round splits the turn's speech in two). */
void nm_transcript_run_close(NmTranscript *t);

/* One system line or body. len 0 is the blank separator row. */
void nm_transcript_sys(NmTranscript *t, int role, const char *bytes,
                       size_t len);

/* One tool-panel row, declared: the text is the row's own (the elbow
 * and the "error: " lead are flags, not text). */
void nm_transcript_tool_row(NmTranscript *t, int role, unsigned flags,
                            const char *bytes, size_t len);

/* One `!` shell chunk, verbatim. Chunks coalesce into the open SHELL
 * entry like runs do. */
void nm_transcript_shell(NmTranscript *t, const char *bytes, size_t len);

/* One explicit image unit: the post funnel's declaration. The display
 * spec is completed later, at the commit pass's measure seam. */
void nm_transcript_image(NmTranscript *t, long image_id, const char *alt,
                         const char *data_url, size_t url_len, int format,
                         int w, int h, size_t bytes);

/* Complete the oldest IMAGE entry whose source matches (hash +
 * length, FIFO among the not-yet-completed) with what the terminal
 * will actually do: the transport and cells it rendered, or the
 * reason it degraded (transport -1). A source that matches no entry
 * (a model-authored `![...](...)` line - that is RUN text, not an
 * event) completes nothing. */
void nm_transcript_image_spec(NmTranscript *t, uint64_t url_hash,
                              size_t url_len, int transport, int disp_cols,
                              int disp_rows, const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* NM_TRANSCRIPT_H */
