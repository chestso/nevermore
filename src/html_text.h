/* html_text.h - HTML to readable markdown-ish text, one pass.
 *
 * The web_fetch tool's decoder for text/html bodies: a flat, character-
 * level state machine (no regex, no DOM, no recursion, no per-node
 * allocation) that appends readable text — paragraph breaks, headings,
 * list bullets, links, an image's alt text (never its URL), fenced pre
 * blocks, table rows with a Markdown header separator, decoded HTML5
 * named and numeric entities
 * (in text and in href/src/alt attributes) — to a caller-owned growable
 * buffer. Input must be valid UTF-8 (web_fetch normalizes the charset
 * before calling; charset.c owns that). Script/style/head, hidden
 * elements, landmark markup (nav/aside/footer and the ARIA
 * navigation/banner/contentinfo/complementary roles) and link-farm
 * containers (a div/section/ul/ol with no heading or <pre>, at least 80
 * bytes of visible text, at least 85% of it link text, and less than 400
 * bytes of non-link prose; markdown punctuation and URLs are not text)
 * are dropped; a <header> is content unless it is a link farm (no heading,
 * no prose — a site masthead; one with two or more links is judged without
 * the 80-byte floor, since a masthead's link text is short), and so is a
 * candidate whose visible text is two or more links and nothing else
 * (every visible byte link text, whatever its size); and
 * opts->keep_landmarks turns the landmark drop off for a caller that
 * wants a second look at a page whose visible text lived in there.
 * A table row and a link label stay on one line: inside a data cell or a
 * link a block break is a collapsed space, and the line-level markup —
 * the heading prefix, the list bullet (a "· " separator instead), the pre
 * fence, an <hr>, the row and separator pipes of a nested table — is
 * suppressed, because markdown cannot continue a row or a label across a
 * newline. A table whose first non-empty row has one cell is a layout
 * wrapper, not a data table (a bounded lookahead at <table>): its rows
 * are plain lines, no pipes or separator, cells space-separated, and its
 * content keeps its block markup — a nested data table inside it keeps its
 * own markdown rows (a page laid out as one big <table> reads as lines).
 * A link whose label produced no bytes (an icon, an image with
 * no alt, a stray <div>) is dropped whole — no empty "[](url)" shell, and
 * it does not count as a link for the header rule.
 * A data table can be dropped by its own rule: no heading or <pre> inside,
 * at least 8 links, at least 40% of those links repeating the same resolved
 * href within one row (the icon+name duplicate of a repo file listing), at
 * least 80 bytes of visible text, and under 400 bytes of non-link prose.
 * Link-heavy tables without that duplicate signature (a list of software, a
 * comparison timeline) stay content; opts->keep_tables turns the drop off.
 * Whitespace outside <pre> collapses; relative links are
 * resolved against opts->base_url through url.h.
 *
 * Not a browser: malformed markup degrades to literal text, unclosed
 * skip elements run to EOF, and the conversion stops early once the
 * output reaches opts->max_out (the tool's result clamp is the real
 * budget; this only keeps a huge page from converting past it).
 */

#ifndef NM_HTML_TEXT_H
#define NM_HTML_TEXT_H

#include <stddef.h>

#include "strbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmHtmlTextStats
{
    size_t tables_dropped; /* row-duplicate link tables dropped */
} NmHtmlTextStats;

typedef struct NmHtmlTextOpts
{
    const char *base_url;   /* borrowed; resolves relative links; NULL = only
                             * absolute http(s) links resolve */
    size_t max_out;         /* stop once out->len reaches this; 0 = no cap */
    int keep_landmarks;     /* 0 = drop nav/aside/footer + the ARIA landmark
                             * roles (boilerplate); 1 = keep them. The caller
                             * retries with 1 when the first pass came back
                             * nearly empty: some pages keep their content
                             * inside a landmark. */
    int keep_linkfarms;     /* 0 = drop link-only containers (the link-farm
                             * rule); 1 = keep them. Independent of
                             * keep_landmarks: a caller's last-resort pass
                             * sets both, for a page that is nothing but
                             * links. The raw-text tags (script/style/head,
                             * hidden elements) are dropped either way. */
    int keep_tables;        /* 0 = drop row-duplicate link tables (the table
                             * rule above); 1 = keep them. Independent of
                             * keep_linkfarms: a caller retries with 1 when
                             * the dropped table was the page's only content. */
    NmHtmlTextStats *stats; /* optional: zeroed at entry and filled with the
                             * conversion's counters (tables_dropped). */
} NmHtmlTextOpts;

/* Convert html[0..len) and append the text to `out` (existing content is
 * kept: the caller may put a header/notice first). Returns 1 when the
 * conversion stopped at opts->max_out (truncated), 0 otherwise. `out`
 * carries the OOM latch when an append could not be held. */
int nm_html_text(const char *html, size_t len, const NmHtmlTextOpts *opts,
                 NmStrBuf *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_HTML_TEXT_H */
