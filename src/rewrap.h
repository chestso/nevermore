/* rewrap.h - reasoning-stream display rewrapper.
 *
 * Some OpenAI-compatible routes inject newline characters between
 * reasoning token fragments (OpenCode Go's hy4 and older DeepSeek
 * routes did — the wire trace arrives as "The\n thom\nasc1971\n
 * Codeberg" where the model wrote one sentence). The raw trace is
 * kept verbatim in the session (it is replayed to the model), so this
 * layer only shapes the DISPLAY stream: a stateful pass over the
 * delta bytes, safe to feed any chunking of the text.
 *
 * A clean stream passes through with its Markdown intact. The repair
 * pass latches on a token-boundary artifact signature — a 3+ newline
 * run, a newline before bare punctuation, or a newline followed by a
 * single indentation space before text (a normal wrapped line never
 * does any of those) — and from that point on a newline run is kept
 * only when it is a real Markdown break:
 *   - inside an open fence (and on the fence lines themselves): every
 *     newline is kept verbatim;
 *   - at column 0 before a block marker (list item, heading, quote,
 *     table row, fence opener): a line break (a blank run collapses to
 *     one blank line);
 *   - a blank-line run (2+) before an uppercase letter, or after
 *     sentence punctuation before a letter: a paragraph break ("\n\n");
 *   - otherwise it is a token-boundary artifact and is dropped.
 * Dropping keeps the surrounding bytes untouched (token fragments
 * already carry the spaces they need), so the joined sentence reads
 * exactly as the model wrote it.
 *
 * NmRewrap owns a reused output buffer; the caller frees it with
 * nm_rewrap_free. */
#ifndef NM_REWRAP_H
#define NM_REWRAP_H

#include <stddef.h>

/* Emit one normalized run of display text. Called at most once per
 * feed/finish (zero-length runs are never emitted). */
typedef void (*NmRewrapEmit)(void *userdata, const char *text, size_t len);

/* Enough to hold one unbroken word while a clean-line ambiguity
 * resolves, plus the longest Markdown block-marker prefix. */
#define NM_REWRAP_LOOK 32

typedef struct NmRewrap
{
    int prev;      /* last emitted byte, or -1 at stream start */
    int prev_word; /* trailing ASCII-letter run length in the output */

    int in_fence;
    int fence_char;
    int line_pending; /* still reading the first 3 bytes of a line */
    int line_char;    /* fence-char candidate of the line prefix */
    int line_run;     /* consecutive equal bytes at line start */
    int line_fence;   /* this line opened/closed a fence */

    int corrupt; /* artifact signature seen: repair newlines */

    size_t nl;                 /* pending newline run (0 = none) */
    int skip_lf;               /* previous byte was CR: swallow the CRLF's LF */
    char look[NM_REWRAP_LOOK]; /* bytes held while a decision waits */
    size_t look_len;

    /* Reused output buffer (per-feed coalescing). */
    char *out;
    size_t out_len;
    size_t out_cap;
} NmRewrap;

void nm_rewrap_init(NmRewrap *r);
void nm_rewrap_reset(NmRewrap *r);
void nm_rewrap_free(NmRewrap *r);

/* Feed display text. A pending newline run is held until the next
 * non-newline byte decides it (or nm_rewrap_finish). */
void nm_rewrap_feed(NmRewrap *r, const char *s, size_t n, NmRewrapEmit emit,
                    void *userdata);

/* End of the reasoning display stream (or a round boundary): emit any
 * held lookahead bytes (and a trailing line break if a newline run was
 * pending), then reset the rewrap state so a later phase starts fresh.
 * The output buffer is kept for reuse. Idempotent. */
void nm_rewrap_finish(NmRewrap *r, NmRewrapEmit emit, void *userdata);

#endif /* NM_REWRAP_H */
