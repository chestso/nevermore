/* markdown_render.h - nevermore's markdown renderers for nacre's
 * streaming transcript.
 *
 * Pure functions over (text, width, TuiRowSink*): no I/O, no regex,
 * no terminals. The app installs these as TuiTranscriptConfig's
 * render_block / render_live callbacks.
 *
 * Emission granularity is nacre's, keyed by block kind: paragraphs,
 * headings, list items, quotes and labeled-fence lines arrive one line
 * per render_block call; tables arrive as the whole block (block mode;
 * render_live gets the provisional table, windowed to the last rows_cap
 * frame rows).
 * Byte-granular kinds (system stream, unlabeled fences) never reach
 * these functions — nacre streams them verbatim.
 *
 * Styling is stream-driven: the reasoning stream (stream id
 * NM_STREAM_ID_REASONING) renders dim, content plain. The stream ids
 * live here because they are the renderer pair's public vocabulary —
 * chat_app.c consumes them from this header (the renderer cannot
 * include chat_app.h), and nacre only knows the positions.
 */

#ifndef NM_MARKDOWN_RENDER_H
#define NM_MARKDOWN_RENDER_H

#include <stddef.h>

#include <nacre/stream.h>

#include "colors.h" /* NmColorDepth — the tier the roles resolve in */
#include "highlight.h"
#include "image.h"
#include "transcript.h" /* NmTranscript — the record the measure seam
                          * completes image entries on (see its header
                          * for the append rule: the renderers NEVER
                          * append to it) */

/* nevermore's stream vocabulary, addressed positionally by nacre's
 * transcript (-1 is nacre's system stream). These are the ids the
 * renderers see in TuiBlock.stream and the ones chat_app posts to. */
#define NM_STREAM_ID_CONTENT   0
#define NM_STREAM_ID_REASONING 1
#define NM_STREAM_COUNT        2

/* Renderer-side per-stream state, reached through
 * TuiTranscriptConfig.user_data. Two tenants:
 *
 *  - the fence token highlighter's cross-line state (an open block
 *    comment), per stream: a fence on content must not share it with
 *    one on reasoning;
 *  - the image tier's one-slot cache (see image.h) and the layout
 *    width the display math needs (measure_image's seam carries no
 *    width, so the app maintains it here — set at construction and on
 *    every resize; it is layout input, not stream state, so a clear
 *    keeps it).
 *
 * The app owns one and keeps it alive for the transcript's lifetime;
 * a NULL user_data is fine (the renderers then leave fence bodies
 * plain-tinted and IMAGE blocks degrade to their marker's no-slot
 * form), so the pair stays usable standalone. */
/* --- The row log: what the renderer ASKED for -----------------------
 *
 * The renderer's output is calls, not bytes: "this text, in this
 * attribute, on this row". nacre turns those calls into a terminal, and
 * that conversion is nacre's to guarantee — its own tests pin it, and
 * this project takes it as given rather than re-reading the escape
 * bytes it produced.
 *
 * What belongs to nevermore is the call. A run of the renderer can
 * therefore be recorded as (row, run) pairs of (text, attr) and
 * asserted as such: "the reasoning row carries the dim attribute" is
 * our decision; what dim looks like in SGR is not.
 *
 * Fixed storage, no allocation, nothing to free: a recorder is switched
 * on by pointing NmMarkdownRenderState.log at one. Overflow saturates
 * and says so, so a test fails loudly instead of silently losing rows.
 */
#define NM_ROW_LOG_ROWS 128
/* 64 runs, not 16: the table renderer emits one run per border glyph, so
 * a 20-column box plus its cells runs past 16 and the row saturates
 * silently — which turned "the box's corner" into a spurious absence.
 * A saturated row is visible (NmRowLogRow.overflow) and a test that
 * trusts a "not found" must check it (row_log_ok in the test harness). */
#define NM_ROW_LOG_RUNS 64
#define NM_ROW_LOG_TEXT 128

typedef struct NmRowRun
{
    char text[NM_ROW_LOG_TEXT]; /* truncated copy of the run's bytes */
    size_t len;                 /* the run's real length */
    TuiAttr attr;               /* the attribute it was asked for */
} NmRowRun;

typedef struct NmRowLogRow
{
    NmRowRun run[NM_ROW_LOG_RUNS];
    size_t n_runs;
    TuiAttr base; /* the row's base attr (the reasoning stream's dim) */
    int overflow; /* more runs than storage: truncated */
} NmRowLogRow;

typedef struct NmRowLog
{
    NmRowLogRow row[NM_ROW_LOG_ROWS];
    size_t n_rows;
    int overflow; /* more rows than storage: truncated */
} NmRowLog;

/* Forget every recorded row (a test resets before the write it asserts). */
void nm_row_log_reset(NmRowLog *log);

/* Index of the first row whose text (the row's runs, concatenated)
 * contains `needle`, or -1. */
int nm_row_log_find(const NmRowLog *log, const char *needle);

/* Copy row `row`'s concatenated text into `out`. Returns its length
 * (truncated to cap - 1), or 0 for an absent row. */
size_t nm_row_log_row_text(const NmRowLog *log, size_t row, char *out,
                           size_t cap);

/* Does any run on `row` carry `attr`? */
int nm_row_log_has_attr(const NmRowLog *log, size_t row, TuiAttr attr);

/* The row index for a text match (-1 when absent) — nm_row_log_find's
 * return, named for what a caller does with it. */
int nm_row_log_row_index(const NmRowLog *log, const char *needle);

typedef struct NmMarkdownRenderState
{
    NmHighlight hl[NM_STREAM_COUNT];
    NmImageSlot img;
    int width; /* terminal width for the image display math */

    /* The terminal's color tier: which of the spec's two published
     * tables every role this renderer names resolves in (nm_attr_*).
     * The APP sets it (from its own tier resolution) alongside `width`;
     * a state nobody configured keeps the 16-color floor, because a
     * renderer must never claim 24-bit it cannot know. */
    NmColorDepth depth;

    /* The recorder (see NmRowLog): NULL in normal operation, so a
     * render costs one pointer test. Tests point it at a log to assert
     * what the renderer ASKED for. */
    NmRowLog *log;

    /* The app's owned transcript record (transcript.h). NULL in
     * standalone use; the app points it at its record so the IMAGE
     * measure seam — the one place the display verdict is decided —
     * can complete the record's pending IMAGE entries with the
     * transport and cells (or the degradation reason). The renderers
     * themselves never touch it: they run inside nacre's commit pass,
     * and the record's append rule is post-time (transcript.h). */
    NmTranscript *rec;
} NmMarkdownRenderState;

/* Zero-initialize `rs` (every stream idle; the image slot reset keeps
 * nothing). Preserves `width` on RE-init (transcript clear): layout
 * survives a new chat. */
void nm_markdown_render_state_init(NmMarkdownRenderState *rs);

/* Release the state's allocations (app teardown; the image slot's
 * buffer is the only heap this state owns). */
void nm_markdown_render_state_free(NmMarkdownRenderState *rs);

/* Finalized emission unit -> rows. */
void nm_markdown_render_block(const TuiBlock *blk, const char *text,
                              size_t len, int width, TuiRowSink *sink,
                              void *user_data);

/* Provisional block-granular content (tables), emitted as the last
 * `rows_cap` frame rows. Table measurement and layout still cover the
 * whole block, including rows above that window. Must be idempotent. */
void nm_markdown_render_live(const TuiBlock *live, const char *text,
                             size_t len, int width, int rows_cap,
                             TuiRowSink *sink, void *user_data);

#endif /* NM_MARKDOWN_RENDER_H */
