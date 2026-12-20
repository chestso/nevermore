/* markdown_render.c - nevermore's markdown renderers.
 *
 * Structure and styling in one pass. Character-level scans only (no
 * regex, no allocation on the render path): runs are emitted straight
 * to the sink.
 *
 * Row-sink contract notes (nacre/stream.h):
 *   - Prose and fence lines are emitted with one tui_row_text call and
 *     one tui_row_end per logical line; nacre owns every framing byte.
 *     Committed rows carry no width break (the terminal soft-wraps and
 *     portty reflows them); only the live frame wraps at the width.
 *   - A block-mode table is emitted by the same geometry code from
 *     both render_block (final) and render_live (provisional,
 *     clipped to the tail rows_cap). Both call sites share one
 *     implementation, so the final and the live table cannot drift.
 *
 * Styling rules:
 *   - The reasoning stream (blk->stream == NM_STREAM_ID_REASONING)
 *     renders dim: every row is wrapped in the dim attr, and a span's
 *     reset restores the row's BASE attr (heading color, quote tint)
 *     rather than plain, so a dimmed heading keeps both.
 *   - Inline spans are line-scoped: a span never crosses a line, an
 *     unterminated opener renders literally, and there is no inline
 *     state in the classifier.
 *   - A styled row resets BEFORE tui_row_end (D8): an attr emitted
 *     after row_end is only legal for nacre's own live_attr reset.
 */

#include "markdown_render.h"

#include <stdio.h>
#include <string.h>

#include <nacre/text.h>
#include <nacre/unicode.h>

#include "colors.h"
#include "image.h"
#include "markdown.h"
#include "size.h"

#define MAX_COLS      16
#define MIN_COL_WIDTH 1

/* ---------------------------------------------------------------- */
/* Attr composition                                                 */
/* ---------------------------------------------------------------- */

/* OR a span's fields onto the row's base attr (D4: spans compose by
 * OR-ing, never by nesting SGR). A color composes when the span HAS one
 * (TUI_COLOR_NONE is "inherit"), which is what the old has_fg flag
 * meant — and it copies the TuiColor whole, so the tier the span was
 * built with rides along. */
static TuiAttr attr_or(TuiAttr base, TuiAttr span)
{
    if (span.bold)
        base.bold = 1;
    if (span.dim)
        base.dim = 1;
    if (span.italic)
        base.italic = 1;
    if (span.underline)
        base.underline = 1;
    if (span.strikethrough)
        base.strikethrough = 1;
    if (span.fg.type != TUI_COLOR_NONE)
        base.fg = span.fg;
    if (span.bg.type != TUI_COLOR_NONE)
        base.bg = span.bg;
    return base;
}

/* The dim every row of a reasoning-stream block carries. */
static TuiAttr stream_base_attr(const TuiBlock *blk)
{
    if (blk && blk->stream == NM_STREAM_ID_REASONING)
        return nm_attr_dim();
    return nm_attr_plain(); /* no attrs */
}

/* The color tier every role in this render resolves in: the state's,
 * or the 16-COLOR FLOOR when there is no state. The floor is the safe
 * default on purpose — a standalone renderer (no app to ask) must never
 * claim 24-bit it cannot know, and the app always sets the real one. */
static NmColorDepth render_depth(void *user_data)
{
    const NmMarkdownRenderState *rs = user_data;
    return rs ? rs->depth : NM_COLOR_16;
}

/* One color's identity. Type first — an ANSI slot and an RGB triple are
 * never equal, even when the terminal's palette makes them the same
 * pixel — then the payload of whichever type it is. */
static int color_eq(TuiColor a, TuiColor b)
{
    if (a.type != b.type)
        return 0;
    if (a.type == TUI_COLOR_NONE)
        return 1;
    if (a.type == TUI_COLOR_RGB)
        return a.v.rgb.r == b.v.rgb.r && a.v.rgb.g == b.v.rgb.g &&
               a.v.rgb.b == b.v.rgb.b;
    return a.v.ansi == b.v.ansi;
}

static int attr_is_plain(TuiAttr a)
{
    return !a.bold && !a.dim && !a.italic && !a.underline &&
           !a.strikethrough && a.fg.type == TUI_COLOR_NONE &&
           a.bg.type == TUI_COLOR_NONE;
}

static int attr_eq(TuiAttr a, TuiAttr b)
{
    return a.bold == b.bold && a.dim == b.dim && a.italic == b.italic &&
           a.underline == b.underline &&
           a.strikethrough == b.strikethrough && color_eq(a.fg, b.fg) &&
           color_eq(a.bg, b.bg);
}

/* ------------------------------------------------------------------ */
/* The output: nacre's sink, or the row log, or both                   */
/* ------------------------------------------------------------------ */

/* Everything this renderer emits goes through these four calls, so it
 * talks to `NmRowOut` rather than to nacre's sink directly. Two
 * destinations, one code path:
 *
 *   - `sink`  nacre's row sink, which paints (NULL when a caller wants
 *             only the log);
 *   - `log`   nevermore's record of what was ASKED for (NULL in normal
 *             operation, so a render costs one pointer test).
 *
 * The record is a flat sequence of the calls made, in order: an attr
 * with no text, or a run of text under the attr in force. That is the
 * DECLARATION — "this text, in this attribute, on this row" — and it is
 * nevermore's. What nacre makes of it (which SGR, which framing byte) is
 * nacre's guarantee and nacre's tests; nothing here reads it back. */
typedef struct NmRowOut
{
    TuiRowSink *sink;
    NmRowLog *log;
    TuiAttr cur; /* the attr in force for the next byte */
    int open;    /* the log's current row is open */
} NmRowOut;

/* The log row for the current output row, opened on first use and closed
 * by row_end, so a recorded row boundary is exactly a painted one. */
static NmRowLogRow *log_row(NmRowOut *out)
{
    if (!out || !out->log)
        return NULL;
    if (out->open && out->log->n_rows > 0)
        return &out->log->row[out->log->n_rows - 1];
    out->open = 1;
    if (out->log->n_rows >= NM_ROW_LOG_ROWS) {
        out->log->overflow = 1;
        out->open = 0;
        return NULL;
    }
    NmRowLogRow *row = &out->log->row[out->log->n_rows++];
    memset(row, 0, sizeof(*row));
    return row;
}

/* Append one call. Text runs and bare attrs share one list: an attr is a
 * run with no text, which is what makes "the reasoning row carries dim"
 * a question about the row's attrs and not about its content. */
static void log_push(NmRowOut *out, const char *text, size_t len, TuiAttr a)
{
    NmRowLogRow *row = log_row(out);
    if (!row)
        return;
    if (row->n_runs >= NM_ROW_LOG_RUNS) {
        row->overflow = 1;
        return;
    }
    NmRowRun *run = &row->run[row->n_runs++];
    run->attr = a;
    run->len = len;
    size_t n = len < NM_ROW_LOG_TEXT ? len : NM_ROW_LOG_TEXT;
    if (n > 0)
        memcpy(run->text, text, n);
    run->text[n] = '\0';
}

static void row_attr(NmRowOut *out, TuiAttr a)
{
    if (!out)
        return;
    out->cur = a;
    log_push(out, NULL, 0, a);
    if (out->sink)
        tui_row_attr(out->sink, a);
}

static void row_attr_reset(NmRowOut *out)
{
    if (!out)
        return;
    out->cur = nm_attr_plain();
    log_push(out, NULL, 0, out->cur);
    if (out->sink)
        tui_row_attr_reset(out->sink);
}

static void row_text(NmRowOut *out, const char *text, size_t len)
{
    if (!out)
        return;
    log_push(out, text, len, out->cur);
    if (out->sink)
        tui_row_text(out->sink, text, len);
}

static void row_end(NmRowOut *out)
{
    if (!out)
        return;
    /* An empty row is still a row. A blank line emits no text and, on a
     * plain base, no attr either — so without this the record would be
     * missing every blank row, and "a\n\nb" would read as two rows.
     * nacre paints a row here regardless; so does the log. */
    (void)log_row(out);
    out->cur = nm_attr_plain();
    out->open = 0;
    if (out->sink)
        tui_row_end(out->sink);
}

/* Emit text under `attr`, then restore `base`. The base is considered
 * already active (begin_row applied it), so an attr equal to the base
 * needs no SGR at all. */
static void emit_styled(NmRowOut *out, const char *text, size_t len,
                        TuiAttr attr, TuiAttr base)
{
    if (len == 0)
        return;
    if (attr_is_plain(attr) || attr_eq(attr, base)) {
        row_text(out, text, len);
        return;
    }
    row_attr(out, attr);
    row_text(out, text, len);
    if (attr_is_plain(base))
        row_attr_reset(out);
    else
        row_attr(out, base);
}

/* Start a row: apply the base attr once (a plain base emits nothing).
 * Every run in the row may then assume the base is current. */
static void begin_row(NmRowOut *out, TuiAttr base)
{
    if (!attr_is_plain(base))
        row_attr(out, base);
}

/* End a row: a non-plain base attr resets before the terminator (D8) so
 * the frame's SGR state cannot bleed into the next row or the input. */
static void end_row(NmRowOut *out, TuiAttr base)
{
    if (!attr_is_plain(base))
        row_attr_reset(out);
    row_end(out);
}

/* ---------------------------------------------------------------- */
/* Small scans                                                      */
/* ---------------------------------------------------------------- */

static int is_space(char c) { return c == ' ' || c == '\t'; }

/* A blank line: empty, or spaces/tabs only (the classifier's own
 * test, repeated here because the renderer reads block BYTES). */
static int line_is_blank_line(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (!is_space(s[i]))
            return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* Inline spans (D4)                                                */
/* ---------------------------------------------------------------- */

/* A word char for the underscore flanking rule (GFM's cheap half). */
static int is_word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Length of the run of `c` starting at `s+i`. */
static size_t run_len(const char *s, size_t len, size_t i, char c)
{
    size_t n = 0;
    while (i + n < len && s[i + n] == c)
        n++;
    return n;
}

/* Find the closer for a delimiter run: the same character in a run of
 * exactly the opener's length (`min`), with the underscore
 * word-boundary rule on the CLOSING side. Returns the byte offset of
 * the closer's first char, or 0 (not found).
 *
 * The exact-length rule is what lets an outer single `*` span an inner
 * strong run (`*foo **bar** baz*`): the `**` run is not a run of one,
 * so it is not a closer for the single-star opener, and the opener
 * reaches the final `*`. The inner `**…**` then pairs up under the
 * recursion. */
static size_t find_closer(const char *s, size_t len, size_t from, char c,
                          size_t min)
{
    size_t i = from;
    while (i < len) {
        if (s[i] == '\\' && c != '`') {
            i += 2; /* the dialect has no escapes, but do not open
                     * a closer inside a would-be escape pair */
            continue;
        }
        if (s[i] == c) {
            size_t r = run_len(s, len, i, c);
            if (r == min) {
                if (c == '_') {
                    /* closing outer side must be a word boundary */
                    char after = (i + r < len) ? s[i + r] : 0;
                    if (after != 0 && is_word_char(after))
                        return 0;
                }
                return i;
            }
            i += r;
            continue;
        }
        i++;
    }
    return 0;
}

/* One inline span the walker found: its whole source range (delimiters
 * included), the content range inside it, the span's OWN attr (the
 * emitter composes it onto the row base), and — for a link — the url
 * tail that renders after the text. `verbatim` marks a code span, whose
 * content is never re-scanned. Pure description: no emission here, so
 * prose and cell prep walk the same grammar. */
typedef struct
{
    size_t start, len; /* whole span, delimiters included */
    size_t content_at, content_len;
    TuiAttr attr; /* uncomposed; the emitter ORs it onto the base */
    int verbatim;
    size_t url_at, url_len; /* link `(url)` tail, parens included; 0 else */
    TuiAttr url_attr;
} InlineSpan;

/* The run WALKER: find the next inline span at or after `from`. Returns
 * 1 and fills `sp` (sp.start >= from), or 0 when none remains. Scanning
 * only — the delimiter grammar, the exact-length closer rule, the
 * underscore flanking rule and the link shape live here, shared by the
 * prose emitter and (later) cell prep. An intraword underscore run is
 * skipped literally, exactly as the prose scanner always did. */
static int next_span(const char *s, size_t len, size_t from,
                     NmColorDepth depth, InlineSpan *sp)
{
    size_t i = from;
    while (i < len) {
        char c = s[i];
        size_t span_start = 0, span_len = 0, content_at = 0;
        size_t content_len = 0;
        int verbatim = 0;
        TuiAttr span = nm_attr_plain();

        if (c == '`' && run_len(s, len, i, '`') == 1) {
            /* single-backtick code span only (D4) */
            size_t close = find_closer(s, len, i + 1, '`', 1);
            if (close) {
                span_start = i;
                span_len = close + 1 - i;
                content_at = i + 1;
                content_len = close - (i + 1);
                span = nm_attr_code(depth);
                verbatim = 1;
            }
        } else if (c == '~') {
            size_t r = run_len(s, len, i, '~');
            if (r >= 2) {
                size_t close = find_closer(s, len, i + r, '~', r);
                if (close) {
                    span_start = i;
                    span_len = close + r - i;
                    content_at = i + r;
                    content_len = close - (i + r);
                    span.strikethrough = 1;
                }
            }
        } else if (c == '*' || c == '_') {
            size_t r = run_len(s, len, i, c);
            if (r >= 1 && r <= 3) {
                if (c == '_') {
                    /* intraword underscores stay literal: the outer
                     * side of the run must be a word boundary */
                    char before = i > 0 ? s[i - 1] : 0;
                    if (before != 0 && is_word_char(before)) {
                        i += r;
                        continue;
                    }
                }
                size_t close = find_closer(s, len, i + r, c, r);
                if (close) {
                    span_start = i;
                    span_len = close + r - i;
                    content_at = i + r;
                    content_len = close - (i + r);
                    if (r == 1)
                        span.italic = 1;
                    else if (r == 2)
                        span.bold = 1;
                    else {
                        span.bold = 1;
                        span.italic = 1;
                    }
                }
            }
        } else if (c == '[') {
            /* [text](url): underline + green for text, dim (url) */
            size_t close = 0;
            for (size_t k = i + 1; k < len; k++) {
                if (s[k] == ']' && k + 1 < len && s[k + 1] == '(') {
                    close = k;
                    break;
                }
            }
            if (close) {
                size_t paren = close + 1;
                size_t paren_end = 0;
                for (size_t k = paren + 1; k < len; k++) {
                    if (s[k] == ')') {
                        paren_end = k;
                        break;
                    }
                }
                if (paren_end) {
                    sp->start = i;
                    sp->len = paren_end + 1 - i;
                    sp->content_at = i + 1;
                    sp->content_len = close - (i + 1);
                    sp->attr = nm_attr_code(depth);
                    sp->attr.underline = 1;
                    sp->verbatim = 0;
                    /* the `(url)` tail, closing paren included */
                    sp->url_at = close + 1;
                    sp->url_len = paren_end - close;
                    sp->url_attr = nm_attr_link_url();
                    return 1;
                }
            }
        }

        if (span_len) {
            sp->start = span_start;
            sp->len = span_len;
            sp->content_at = content_at;
            sp->content_len = content_len;
            sp->attr = span;
            sp->verbatim = verbatim;
            sp->url_at = 0;
            sp->url_len = 0;
            sp->url_attr = nm_attr_plain();
            return 1;
        }
        i++;
    }
    return 0;
}

static void emit_inline_runs(NmRowOut *out, const char *s, size_t len,
                             TuiAttr base, NmColorDepth depth);

/* Emit a span's content under `composed`. Non-verbatim spans recurse
 * (nested spans compose onto one SGR run — never nested SGR); a code
 * span is verbatim (CommonMark: its content is never re-scanned, so
 * `*foo*` inside backticks stays literal).
 *
 * The recursion assumes its base is already the active attr (the
 * emit_styled contract), so `composed` is applied before the call and
 * `base` restored after. */
static void emit_span_content(NmRowOut *out, const char *s, size_t len,
                              TuiAttr composed, TuiAttr base, int verbatim,
                              NmColorDepth depth)
{
    if (len == 0)
        return;
    if (verbatim) {
        emit_styled(out, s, len, composed, base);
        return;
    }
    int pushed = !attr_is_plain(composed) && !attr_eq(composed, base);
    if (pushed)
        row_attr(out, composed);
    emit_inline_runs(out, s, len, composed, depth);
    if (pushed) {
        if (attr_is_plain(base))
            row_attr_reset(out);
        else
            row_attr(out, base);
    }
}

/* Emit one line's text with inline spans styled. `base` is the row's
 * base attr (heading/list/quote); a span reset restores it. The EMITTER:
 * it drives the walker (next_span) and paints each span's content under
 * the composed attr, restoring the base after — the same call sequence
 * the fused scanner always produced. */
static void emit_inline_runs(NmRowOut *out, const char *s, size_t len,
                             TuiAttr base, NmColorDepth depth)
{
    size_t i = 0;
    size_t plain = 0; /* start of the current unstyled run */
    InlineSpan sp;

    while (next_span(s, len, i, depth, &sp)) {
        if (plain < sp.start)
            emit_styled(out, s + plain, sp.start - plain, base, base);
        TuiAttr composed = attr_or(base, sp.attr);
        emit_span_content(out, s + sp.content_at, sp.content_len, composed,
                          base, sp.verbatim, depth);
        if (sp.url_len)
            emit_styled(out, s + sp.url_at, sp.url_len,
                        attr_or(base, sp.url_attr), base);
        i = sp.start + sp.len;
        plain = i;
    }
    if (plain < len)
        emit_styled(out, s + plain, len - plain, base, base);
}

/* ---------------------------------------------------------------- */
/* Line kinds                                                       */
/* ---------------------------------------------------------------- */

/* Heading level from an ATX line (`#` run); 0 = not a heading. */
static int heading_level(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len && i < 4 && s[i] == ' ')
        i++;
    size_t h = i;
    while (h < len && s[h] == '#')
        h++;
    if (h == i || h - i > 6)
        return 0;
    if (h < len && !is_space(s[h]))
        return 0;
    return (int)(h - i);
}

/* The heading's base attr from its level. */
static TuiAttr heading_attr(int level, NmColorDepth depth)
{
    return level <= 2 ? nm_attr_heading_major(depth)
                      : nm_attr_heading_minor(depth);
}

/* Emit `text` as one row per embedded line, each under `attr`. */
static void emit_lines(const char *text, size_t len, NmRowOut *out,
                       TuiAttr attr, int inline_spans, NmColorDepth depth)
{
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n') {
            begin_row(out, attr);
            if (i > start) {
                if (inline_spans)
                    emit_inline_runs(out, text + start, i - start, attr,
                                     depth);
                else
                    emit_styled(out, text + start, i - start, attr, attr);
            }
            end_row(out, attr);
            start = i + 1;
        }
    }
}

/* One heading line: the whole line under the heading attr, inline
 * spans allowed (their resets restore the heading attr). The marker
 * text stays — the source line is what the user typed, and the
 * transcript should read as written. */
static void emit_heading_line(const char *s, size_t len, NmRowOut *out,
                              TuiAttr base, NmColorDepth depth)
{
    begin_row(out, base);
    if (len)
        emit_inline_runs(out, s, len, base, depth);
    end_row(out, base);
}

/* List item: the marker (`-`, `*`, `+`, `1.`) is Pink, the content
 * plain (or the row's base) with inline spans. */
static void emit_list_line(const char *s, size_t len, NmRowOut *out,
                           TuiAttr base, TuiAttr marker_attr,
                           NmColorDepth depth)
{
    size_t i = 0;
    while (i < len && i < 4 && s[i] == ' ')
        i++;
    size_t mark_len = 0;
    if (i < len) {
        char c = s[i];
        if ((c == '-' || c == '*' || c == '+') && i + 1 < len &&
            is_space(s[i + 1]))
            mark_len = 1;
        else if (c >= '0' && c <= '9') {
            size_t d = i;
            while (d < len && s[d] >= '0' && s[d] <= '9')
                d++;
            if (d < len && (s[d] == '.' || s[d] == ')') && d + 1 < len &&
                is_space(s[d + 1]))
                mark_len = d + 1 - i;
        }
    }
    begin_row(out, base);
    if (mark_len) {
        if (i > 0)
            emit_styled(out, s, i, base, base);
        /* The marker run carries the marker AND its single separating
         * space: the source's whitespace run collapses to one (the
         * CommonMark list-item shape), and the space rides the marker
         * attr so the content run starts exactly at the item text. */
        size_t mark_end = i + mark_len;
        if (mark_end < len && is_space(s[mark_end]))
            mark_end++;
        emit_styled(out, s + i, mark_end - i, attr_or(base, marker_attr),
                    base);
        size_t rest = mark_end;
        while (rest < len && is_space(s[rest]))
            rest++;
        if (rest < len)
            emit_inline_runs(out, s + rest, len - rest, base, depth);
    } else if (len) {
        emit_inline_runs(out, s, len, base, depth);
    }
    end_row(out, base);
}

/* Start of a quote line's body: the marker (`>` after the block
 * indent) and its one separating space are the GUTTER's bytes now, so
 * the renderer must not draw them twice — `> quoted` renders as
 * `│ quoted`, not `│ > quoted`. Only the one marker level the
 * classifier matched comes off; a nesting marker after it (`> > x`)
 * stays visible as text, and a lazy continuation line (no marker at
 * all) is returned whole. */
static size_t quote_body_start(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len && i < 4 && s[i] == ' ')
        i++;
    if (i >= len || s[i] != '>')
        return 0;
    i++;
    if (i < len && is_space(s[i]))
        i++;
    return i;
}

/* Quote body lines get a `│ ` gutter (Comment) and Foreground text.
 * The source's own marker is dropped per line (quote_body_start): the
 * gutter replaces it. */
static void emit_quote_lines(const char *text, size_t len, NmRowOut *out,
                             TuiAttr base, NmColorDepth depth)
{
    TuiAttr gutter = attr_or(base, nm_attr_quote_gutter(depth));
    TuiAttr body = attr_or(base, nm_attr_quote_text(depth));
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n') {
            size_t b = start + quote_body_start(text + start, i - start);
            begin_row(out, body);
            emit_styled(out, "\xe2\x94\x82 ", 4, gutter, body);
            if (i > b)
                emit_inline_runs(out, text + b, i - b, body, depth);
            end_row(out, base);
            start = i + 1;
        }
    }
}

/* ---------------------------------------------------------------- */
/* Fences (D6a + step 4b highlighting)                              */
/* ---------------------------------------------------------------- */

/* Length of a leading fence run (` or ~), 0 when the line is not a
 * delimiter. */
static size_t fence_run_len(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len && i < 4 && s[i] == ' ')
        i++;
    while (i < len && is_space(s[i]))
        i++;
    if (i >= len || (s[i] != '`' && s[i] != '~'))
        return 0;
    char c = s[i];
    size_t n = 0;
    while (i + n < len && s[i + n] == c)
        n++;
    return n >= 3 ? n : 0;
}

/* Fence body highlighting: report one line's token runs to the out.
 * Runs are contiguous (nm_highlight_line guarantees coverage), so each
 * is emitted under the fence body tint composed with the token's
 * role. `body` is the plain-code tint; a token attr replaces its
 * foreground. */
typedef struct
{
    NmRowOut *out;
    const char *line;
    TuiAttr base;       /* the row's base attr (dim on reasoning) */
    TuiAttr body;       /* the fence body tint, composed onto base */
    NmColorDepth depth; /* the tier the token roles resolve in */
} HlCtx;

static TuiAttr hl_attr_for(NmHighlightKind kind, NmColorDepth depth)
{
    switch (kind) {
    case NM_HL_KEYWORD:
        return nm_attr_hl_keyword(depth);
    case NM_HL_STRING:
        return nm_attr_hl_string(depth);
    case NM_HL_COMMENT:
        return nm_attr_hl_comment(depth);
    case NM_HL_NUMBER:
        return nm_attr_hl_number(depth);
    case NM_HL_PLAIN:
    default:
        return nm_attr_plain();
    }
}

static void hl_emit(void *ud, size_t off, size_t len, NmHighlightKind kind)
{
    HlCtx *c = ud;
    TuiAttr a = attr_or(c->body, hl_attr_for(kind, c->depth));
    emit_styled(c->out, c->line + off, len, a, c->base);
}

/* Emit a labeled-fence line: a delimiter (Comment, with a Yellow info
 * string), or a body line (Foreground tint, tokens highlighted when `hl`
 * knows the language). Open/close detection is content-based (D6's
 * accepted caveat); a delimiter line (re)starts the highlighter from
 * its info string, so a close (empty info) leaves it idle. */
static void emit_fence_line(const char *s, size_t len, NmRowOut *out,
                            TuiAttr base, NmHighlight *hl,
                            NmColorDepth depth)
{
    size_t run = fence_run_len(s, len);
    if (run) {
        TuiAttr delim = attr_or(base, nm_attr_fence_delim(depth));
        size_t i = 0;
        while (i < len && i < 4 && s[i] == ' ')
            i++;
        while (i < len && is_space(s[i]))
            i++;
        /* info string after the run, up to the line end */
        size_t rest = i + run;
        while (rest < len && is_space(s[rest]))
            rest++;
        if (hl)
            nm_highlight_begin(hl, s + rest, len - rest);
        begin_row(out, base);
        emit_styled(out, s, i + run, delim, base);
        if (rest < len) {
            TuiAttr info = attr_or(base, nm_attr_fence_info(depth));
            emit_styled(out, s + rest, len - rest, info, base);
        }
        end_row(out, base);
        return;
    }
    TuiAttr body = attr_or(base, nm_attr_fence_body(depth));
    begin_row(out, base);
    if (nm_highlight_active(hl)) {
        HlCtx ctx = { out, s, base, body, depth };
        nm_highlight_line(hl, s, len, hl_emit, &ctx);
    } else {
        emit_styled(out, s, len, body, base);
    }
    end_row(out, base);
}

/* ---------------------------------------------------------------- */
/* Table geometry                                                   */
/* ---------------------------------------------------------------- */

typedef struct
{
    const char *cells[MAX_COLS];
    size_t clens[MAX_COLS];
    int ncols;
} TableRow;

typedef struct
{
    TableRow rows[256];
    int nrows;
    int ncols;
    int align[MAX_COLS]; /* 0 left, 1 center, 2 right */
    int trailing_blank;  /* the block carries the blank line that ended
                          * it: render one empty row after the box */
} Table;

/* Split a `|`-separated table row into trimmed cells. Returns the cell
 * count; `out_pipe` reports whether a separator was present. Mirrors
 * the classifier's split (an escaped `\|` is not a separator). */
static int split_row(const char *s, size_t len, const char **cells,
                     size_t *clens, int *out_pipe)
{
    int n = 0, pipe = 0;
    size_t i = 0;
    while (i < len && is_space(s[i]))
        i++;
    if (i < len && s[i] == '|') {
        pipe = 1;
        i++;
    }
    size_t start = i;
    for (; i <= len; i++) {
        int sep = 0;
        if (i < len) {
            if (s[i] == '\\' && i + 1 < len) {
                i++;
                continue;
            }
            if (s[i] == '|')
                sep = 1;
        }
        if (i == len || sep) {
            const char *cs = s + start;
            size_t cl = i - start;
            while (cl && is_space(cs[0])) {
                cs++;
                cl--;
            }
            while (cl && is_space(cs[cl - 1]))
                cl--;
            if (i == len && cl == 0 && n > 0)
                break;
            if (n < MAX_COLS) {
                cells[n] = cs;
                clens[n] = cl;
            }
            n++;
            start = i + 1;
            if (i == len)
                break;
        }
    }
    if (out_pipe)
        *out_pipe = pipe;
    return n;
}

/* True when every cell is `:?-+:?` (a delimiter row). */
static int is_delim_row(const char *s, size_t len)
{
    const char *cells[MAX_COLS];
    size_t clens[MAX_COLS];
    int pipe = 0;
    int n = split_row(s, len, cells, clens, &pipe);
    if (n <= 0)
        return 0;
    for (int i = 0; i < n && i < MAX_COLS; i++) {
        const char *c = cells[i];
        size_t cn = clens[i];
        size_t k = 0;
        if (k < cn && c[k] == ':')
            k++;
        size_t dash = 0;
        while (k < cn && c[k] == '-') {
            k++;
            dash++;
        }
        if (k < cn && c[k] == ':')
            k++;
        if (dash < 1 || k != cn)
            return 0;
    }
    return 1;
}

/* Parse the block's text into rows; the delimiter row sets alignment.
 * A blank line (empty or spaces only) never becomes a row: at the end
 * of the text it is the separator the block carries, and a renderer
 * that skipped it would swallow the blank the model wrote. */
static int table_parse(const char *text, size_t len, Table *t)
{
    memset(t, 0, sizeof(*t));
    t->trailing_blank = nm_markdown_trailing_blank(text, len);
    int header_seen = 0;
    int delim_seen = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i != len && text[i] != '\n')
            continue;
        const char *line = text + start;
        size_t llen = i - start;
        start = i + 1;
        if (llen == 0 || line_is_blank_line(line, llen))
            continue;
        TableRow *r = &t->rows[t->nrows];
        int pipe = 0;
        int nc = split_row(line, llen, r->cells, r->clens, &pipe);
        if (nc <= 0)
            continue;
        if (nc > MAX_COLS)
            nc = MAX_COLS;
        r->ncols = nc;
        if (!header_seen) {
            header_seen = 1;
        } else if (!delim_seen && is_delim_row(line, llen)) {
            delim_seen = 1;
            for (int c = 0; c < nc; c++) {
                const char *cell = r->cells[c];
                size_t cn = r->clens[c];
                int left = cn && cell[0] == ':';
                int right = cn && cell[cn - 1] == ':';
                t->align[c] = left && right ? 1 : right ? 2
                                                        : 0;
            }
            continue; /* delimiter row is not rendered */
        }
        if (t->nrows < (int)(sizeof(t->rows) / sizeof(t->rows[0])))
            t->nrows++;
        if (t->nrows >= (int)(sizeof(t->rows) / sizeof(t->rows[0])))
            break;
    }
    for (int r = 0; r < t->nrows; r++) {
        if (t->rows[r].ncols > t->ncols)
            t->ncols = t->rows[r].ncols;
    }
    return t->nrows > 0 && t->ncols > 0;
}

/* A cell's width and the prefix that fits its column are nacre's walks
 * (unicode.h's tui_utf8_display_width_n, text.h's tui_text_fit), so the
 * table's columns are the columns the rest of the app measures. Cells
 * are bytes, never styled spans (D5), so a cell carries no escape
 * sequence for the fit walk to step over.
 *
 * Natural column widths, then shrink the widest columns until the
 * bordered table fits `width` (never below MIN_COL_WIDTH). */
static void table_widths(const Table *t, int *w, int width)
{
    for (int c = 0; c < t->ncols; c++)
        w[c] = MIN_COL_WIDTH;
    for (int r = 0; r < t->nrows; r++) {
        for (int c = 0; c < t->rows[r].ncols; c++) {
            int cw = tui_utf8_display_width_n(t->rows[r].cells[c],
                                              t->rows[r].clens[c]);
            if (cw > w[c])
                w[c] = cw;
        }
    }
    /* total = (ncols + 1) borders + sum(w + 2) */
    int total = t->ncols + 1;
    for (int c = 0; c < t->ncols; c++)
        total += w[c] + 2;
    while (total > width && t->ncols > 0) {
        int widest = 0;
        for (int c = 1; c < t->ncols; c++) {
            if (w[c] > w[widest])
                widest = c;
        }
        if (w[widest] <= MIN_COL_WIDTH)
            break;
        w[widest]--;
        total--;
    }
}

/* Emit a run of spaces (padding) under `cell`. */
static void emit_spaces(NmRowOut *out, int n, TuiAttr cell, TuiAttr base)
{
    static const char spaces[] =
        "                                                                ";
    while (n > 0) {
        int chunk = n > 64 ? 64 : n;
        emit_styled(out, spaces, (size_t)chunk, cell, base);
        n -= chunk;
    }
}

/* A border row: left corner/tee, then `─`*(w+2) and a joint. Comment
 * (composed with the row's base attr, i.e. dim on reasoning). */
static void emit_border(NmRowOut *out, const Table *t, const int *w,
                        const char *left, const char *mid, const char *right,
                        TuiAttr base, NmColorDepth depth)
{
    TuiAttr border = attr_or(base, nm_attr_table_border(depth));
    begin_row(out, base);
    emit_styled(out, left, strlen(left), border, base);
    for (int c = 0; c < t->ncols; c++) {
        for (int k = 0; k < w[c] + 2; k++)
            emit_styled(out, "\xe2\x94\x80", 3, border, base); /* U+2500 */
        emit_styled(out, c == t->ncols - 1 ? right : mid,
                    strlen(c == t->ncols - 1 ? right : mid), border, base);
    }
    end_row(out, base);
}

/* A content row: `│` + (space + aligned field + space) per column,
 * with `│` between columns. Borders Comment; header cells bold; body
 * cells plain (no spans inside cells — D5: tui_utf8_display_width_n does
 * not skip escape sequences, so SGR bytes would count as glyphs). */
static void emit_table_row(NmRowOut *out, const Table *t, const int *w,
                           const TableRow *r, int is_header, TuiAttr base,
                           NmColorDepth depth)
{
    TuiAttr border = attr_or(base, nm_attr_table_border(depth));
    TuiAttr cell = is_header ? attr_or(base, nm_attr_table_header()) : base;
    begin_row(out, base);
    for (int c = 0; c < t->ncols; c++) {
        emit_styled(out, "\xe2\x94\x82", 3, border, base);
        emit_styled(out, " ", 1, cell, base);
        /* The fit IS the field: the bytes to emit and the columns they
         * occupy come from one walk (tui_text_fit), so a cell clipped to
         * an odd budget — the next glyph is wide and a wide glyph is
         * never split — leaves the leftover column as PADDING instead of
         * ending the row one column short of its own border. */
        size_t keep = 0;
        int cw = 0;
        if (c < r->ncols) {
            TuiTextFit fit = tui_text_fit(r->cells[c], r->clens[c], w[c], 0);
            keep = fit.bytes;
            cw = fit.cols;
        }
        int pad = w[c] - cw;
        int lp = t->align[c] == 2 ? pad : t->align[c] == 1 ? pad / 2
                                                           : 0;
        emit_spaces(out, lp, cell, base);
        if (keep)
            emit_styled(out, r->cells[c], keep, cell, base);
        emit_spaces(out, pad - lp, cell, base);
        emit_styled(out, " ", 1, cell, base);
    }
    emit_styled(out, "\xe2\x94\x82", 3, border, base);
    end_row(out, base);
}

/* Total rendered row count: top + header + separator + body + bottom
 * (+ the trailing blank line's own row). */
static int table_total_rows(const Table *t)
{
    return 1 + 1 + (t->nrows > 0 ? 1 : 0) + (t->nrows > 0 ? t->nrows - 1 : 0) +
           1 + (t->trailing_blank ? 1 : 0);
}

/* One empty row under `base` — the separator a block carried. */
static void emit_empty_row(NmRowOut *out, TuiAttr base)
{
    begin_row(out, base);
    end_row(out, base);
}

/* Render the table, optionally emitting only the last `rows_cap` rows
 * (render_live). `rows_cap <= 0` means all rows. A block that carries
 * the blank line that ended it renders that blank as its own row, so
 * the separator the model wrote survives into the transcript. */
static void table_render(const Table *t, int width, int rows_cap,
                         NmRowOut *out, TuiAttr base,
                         NmColorDepth depth)
{
    if (t->nrows <= 0 || t->ncols <= 0)
        return;
    int w[MAX_COLS];
    table_widths(t, w, width);

    /* row index: 0 top, 1 header, 2 sep, 3.. body, last bottom */
    int total = table_total_rows(t);
    int skip = (rows_cap > 0 && rows_cap < total) ? total - rows_cap : 0;
    int idx = 0;

    if (idx++ >= skip)
        emit_border(out, t, w, "\xe2\x94\x8c", "\xe2\x94\xac",
                    "\xe2\x94\x90", base, depth); /* ┌ ┬ ┐ */
    if (idx++ >= skip)
        emit_table_row(out, t, w, &t->rows[0], 1, base, depth); /* header */
    if (idx++ >= skip)
        emit_border(out, t, w, "\xe2\x94\x9c", "\xe2\x94\xbc",
                    "\xe2\x94\xa4", base, depth); /* ├ ┼ ┤ */
    for (int r = 1; r < t->nrows; r++, idx++) {
        if (idx >= skip)
            emit_table_row(out, t, w, &t->rows[r], 0, base, depth);
    }
    if (idx++ >= skip)
        emit_border(out, t, w, "\xe2\x94\x94", "\xe2\x94\xb4",
                    "\xe2\x94\x98", base, depth); /* └ ┴ ┘ */
    if (t->trailing_blank && idx >= skip)
        emit_empty_row(out, base);
}

/* ---------------------------------------------------------------- */
/* Callbacks                                                        */
/* ---------------------------------------------------------------- */

/* Renderer-side per-stream state. `user_data` is a borrowed
 * NmMarkdownRenderState (or NULL — fences then stay plain-tinted, so
 * the renderer pair is usable standalone). Cross-line highlighter
 * state is per stream: a fence on content must not share a block
 * comment with one on reasoning. */
void nm_markdown_render_state_init(NmMarkdownRenderState *rs)
{
    if (!rs)
        return;
    for (int i = 0; i < NM_STREAM_COUNT; i++)
        nm_highlight_init(&rs->hl[i]);
    /* the slot's buffer is kept (it is the reuse); the unit is
     * dropped, and `width` and `depth` are INPUTS, not stream state —
     * a transcript clear must not reset either (the caller re-asserts
     * them, and a re-init that zeroed `depth` would silently drop the
     * renderer to the 16-color floor) */
    nm_image_slot_reset(&rs->img);
}

void nm_markdown_render_state_free(NmMarkdownRenderState *rs)
{
    if (!rs)
        return;
    nm_image_slot_free(&rs->img);
}

/* The highlighter for `blk`'s stream, or NULL when there is no state or
 * the stream is out of range (nacre's system stream -1, a future id). */
static NmHighlight *hl_for(const TuiBlock *blk, void *user_data)
{
    NmMarkdownRenderState *rs = user_data;
    if (!rs || blk->stream < 0 || blk->stream >= NM_STREAM_COUNT)
        return NULL;
    return &rs->hl[blk->stream];
}

/* ---------------------------------------------------------------- */
/* IMAGE blocks: degradation marker + live placeholder               */
/* ---------------------------------------------------------------- */

/* The IMAGE block's committed fallback: one row, Comment-styled,
 * carrying what the app knows (alt, format, dims, size) and why it
 * did not render. The payload itself is NEVER the fallback text —
 * that is the point of the marker. */
static void render_image_marker(const TuiBlock *blk, const char *text,
                                size_t len, int width, NmRowOut *out,
                                void *user_data)
{
    (void)width;
    NmMarkdownRenderState *rs = user_data;
    NmColorDepth depth = render_depth(user_data);
    const NmImageSlot *slot =
        (rs && rs->img.image_id == blk->image_id) ? &rs->img : NULL;

    NmImageRef ref;
    int have_ref = nm_markdown_image_ref(text, len, &ref);

    char alt[64];
    size_t alt_len = 0;
    if (have_ref && ref.alt_len > 0) {
        alt_len = ref.alt_len < sizeof(alt) ? ref.alt_len : sizeof(alt) - 1;
        memcpy(alt, text + ref.alt_off, alt_len);
    }
    alt[alt_len] = '\0';

    /* The size text is the image tier's one spelling (the same one the
     * attach lines use) — the marker's own layout is the separators. */
    char size[24] = "";
    if (slot && slot->src_bytes > 0)
        nm_size_text(slot->src_bytes, size, sizeof(size));

    char dims[40] = "";
    if (slot && slot->w > 0 && slot->h > 0)
        snprintf(dims, sizeof(dims), "%s %dx%d",
                 nm_image_format_name(slot->format), slot->w, slot->h);
    else if (slot && slot->src_bytes > 0)
        snprintf(dims, sizeof(dims), "%s", nm_image_format_name(slot->format));

    const char *reason = slot && slot->reason[0] ? slot->reason
                                                 : "not rendered";

    /* Sized for the worst the parts can produce, not for the values
     * seen in practice: the glyph run (5), alt (63), and three
     * separators + dims (39) + size (23) + reason (47), plus a NUL —
     * 190 bytes, and 200 was close enough to look fine until a long
     * alt met a long reason. A marker that truncates silently is the
     * one row a terminal without graphics shows instead of the image,
     * so it is worth the four bytes of slack. */
    char line[224];
    int n = snprintf(line, sizeof(line), "\xe2\x96\x92 %s", alt);
    if (n < 0)
        return;
    /* Each append needs its separator plus that part's own worst case:
     * " · " (5) + dims (39), " · " (5) + size (23), " — " (6) +
     * reason (47). The guards say so exactly, which is also what lets
     * the compiler see that `line` (224) always has the room — the
     * parts are bounded by construction, but a `%s` hides that from
     * range analysis. What still does not fit is dropped: the marker is
     * ONE row, never a wrapped one. */
    if (n <= (int)sizeof(line) - (5 + 39 + 1)) {
        int m = snprintf(line + n, sizeof(line) - (size_t)n, " \xc2\xb7 %s",
                         dims);
        if (m > 0)
            n += m;
    }
    if (n <= (int)sizeof(line) - (5 + 23 + 1)) {
        int m = snprintf(line + n, sizeof(line) - (size_t)n, " \xc2\xb7 %s",
                         size);
        if (m > 0)
            n += m;
    }
    if (n <= (int)sizeof(line) - (6 + 47 + 1))
        snprintf(line + n, sizeof(line) - (size_t)n, " \xe2\x80\x94 %s",
                 reason);
    emit_lines(line, strlen(line), out, nm_attr_image_marker(depth), 0,
               depth);
    /* the block carries the blank line that ended it: draw that row
     * too, or the next block glues to the marker */
    if (nm_markdown_trailing_blank(text, len))
        emit_empty_row(out, stream_base_attr(blk));
}

/* The IMAGE block's live representation: exactly one dim row (the
 * payload streams for seconds; the live region must never carry it).
 * Parses the partial line's alt when it is already closed. */
static void render_image_placeholder(const TuiBlock *live, const char *text,
                                     size_t len, NmRowOut *out)
{
    (void)live;
    NmImageRef ref;
    char alt[64];
    size_t alt_len = 0;
    if (nm_markdown_image_ref(text, len, &ref) && ref.alt_len > 0) {
        alt_len = ref.alt_len < sizeof(alt) ? ref.alt_len : sizeof(alt) - 1;
        memcpy(alt, text + ref.alt_off, alt_len);
    }
    alt[alt_len] = '\0';

    char size[24] = "";
    nm_size_text(len, size, sizeof(size));

    char line[128];
    snprintf(line, sizeof(line), "\xe2\x96\x92 %s \xe2\x80\x94 %s so far",
             alt_len ? alt : "image", size);
    emit_lines(line, strlen(line), out, nm_attr_dim(), 0, NM_COLOR_16);
}

/* ------------------------------------------------------------------ */
/* The row log                                                         */
/* ------------------------------------------------------------------ */

void nm_row_log_reset(NmRowLog *log)
{
    if (!log)
        return;
    log->n_rows = 0;
    log->overflow = 0;
}

size_t nm_row_log_row_text(const NmRowLog *log, size_t row, char *out,
                           size_t cap)
{
    if (!log || row >= log->n_rows || !out || cap == 0)
        return 0;
    const NmRowLogRow *r = &log->row[row];
    size_t o = 0;
    for (size_t i = 0; i < r->n_runs; i++) {
        const NmRowRun *run = &r->run[i];
        if (run->len == 0)
            continue; /* a bare attr: no text of its own */
        size_t n = run->len < NM_ROW_LOG_TEXT ? run->len : NM_ROW_LOG_TEXT;
        for (size_t k = 0; k < n && o + 1 < cap; k++)
            out[o++] = run->text[k];
    }
    out[o] = '\0';
    return o;
}

int nm_row_log_find(const NmRowLog *log, const char *needle)
{
    if (!log || !needle)
        return -1;
    char row[4096];
    for (size_t i = 0; i < log->n_rows; i++) {
        nm_row_log_row_text(log, i, row, sizeof(row));
        if (strstr(row, needle))
            return (int)i;
    }
    return -1;
}

int nm_row_log_row_index(const NmRowLog *log, const char *needle)
{
    return nm_row_log_find(log, needle);
}

int nm_row_log_has_attr(const NmRowLog *log, size_t row, TuiAttr attr)
{
    if (!log || row >= log->n_rows)
        return 0;
    const NmRowLogRow *r = &log->row[row];
    for (size_t i = 0; i < r->n_runs; i++)
        if (nm_attr_equal(r->run[i].attr, attr))
            return 1;
    return 0;
}

void nm_markdown_render_block(const TuiBlock *blk, const char *text,
                              size_t len, int width, TuiRowSink *sink,
                              void *user_data)
{
    if (!blk || !sink)
        return;
    const NmMarkdownRenderState *rs = user_data;
    NmRowOut o = { sink, rs ? rs->log : NULL, nm_attr_plain(), 0 };
    NmRowOut *out = &o;
    TuiAttr base = stream_base_attr(blk);
    NmColorDepth depth = render_depth(user_data);
    switch (blk->kind) {
    case TUI_BLOCK_TABLE:
    {
        Table t;
        if (table_parse(text, len, &t))
            table_render(&t, width, 0, out, base, depth);
        else
            emit_lines(text, len, out, base, 1, depth);
        break;
    }
    case TUI_BLOCK_QUOTE:
        emit_quote_lines(text, len, out, base, depth);
        break;
    case TUI_BLOCK_HEADING:
    {
        /* one line per unit in line mode; still handle a multi-line
         * unit defensively */
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || text[i] == '\n') {
                if (i > start) {
                    TuiAttr ha = attr_or(
                        base, heading_attr(heading_level(text + start,
                                                         i - start),
                                           depth));
                    emit_heading_line(text + start, i - start, out, ha, depth);
                } else {
                    end_row(out, base);
                }
                start = i + 1;
            }
        }
        break;
    }
    case TUI_BLOCK_LIST:
    {
        TuiAttr marker = nm_attr_list_bullet(depth);
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || text[i] == '\n') {
                if (i > start)
                    emit_list_line(text + start, i - start, out, base,
                                   marker, depth);
                else
                    end_row(out, base);
                start = i + 1;
            }
        }
        break;
    }
    case TUI_BLOCK_FENCE:
    {
        NmHighlight *hl = hl_for(blk, user_data);
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || text[i] == '\n') {
                if (i > start)
                    emit_fence_line(text + start, i - start, out, base, hl,
                                    depth);
                else
                    end_row(out, base);
                start = i + 1;
            }
        }
        break;
    }
    case TUI_BLOCK_PARAGRAPH:
    case TUI_BLOCK_FENCE_PLAIN:
    case TUI_BLOCK_RAW:
    default:
        emit_lines(text, len, out, base, 1, depth);
        break;
    case TUI_BLOCK_IMAGE:
        render_image_marker(blk, text, len, width, out, user_data);
        break;
    }
}

void nm_markdown_render_live(const TuiBlock *live, const char *text,
                             size_t len, int width, int rows_cap,
                             TuiRowSink *sink, void *user_data)
{
    if (!live || !sink)
        return;
    const NmMarkdownRenderState *rs = user_data;
    NmRowOut o = { sink, rs ? rs->log : NULL, nm_attr_plain(), 0 };
    NmRowOut *out = &o;
    /* Only block-granular kinds have a LIVE block; line/byte kinds are
     * painted by nacre itself. Table and IMAGE are the two. */
    if (live->kind == TUI_BLOCK_IMAGE) {
        render_image_placeholder(live, text, len, out);
        return;
    }
    if (live->kind != TUI_BLOCK_TABLE)
        return;
    Table t;
    if (table_parse(text, len, &t))
        table_render(&t, width, rows_cap, out, stream_base_attr(live),
                     render_depth(user_data));
}
