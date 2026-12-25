/* html_text.c - one-pass HTML to readable markdown-ish text. */

#include "html_text.h"

#include <stdio.h>
#include <string.h>

#include "url.h"

#include "html_entities.h"

#define TAG_NAME_MAX  16
#define ATTR_NAME_MAX 24
#define ATTR_HREF_MAX 1024
#define ATTR_ALT_MAX  256
#define MAX_SKIP_TAG  16

/* Link-farm heuristic: a candidate container is dropped when it has no
 * heading or <pre>, at least LINKFARM_RATIO percent of its visible text
 * is link text, and it holds less than LINKFARM_PROSE_MAX bytes of
 * non-link text. It also needs LINKFARM_MIN bytes of visible text, EXCEPT
 * a <header> with two or more links (a site masthead's link text is
 * short — logo alts, "Search", a language link — and the 80-byte floor is
 * there to spare small prose containers), and a candidate with two or
 * more links and no non-link text at all (c->total == c->link: a pure
 * link strip or list, whatever its size — no prose is ever dropped by
 * this arm). Only document text counts: markdown punctuation, collapsed
 * whitespace and the resolved URLs are neither link text nor prose. */
#define LINKFARM_MIN       80
#define LINKFARM_RATIO     85
#define LINKFARM_PROSE_MAX 400
#define HEADER_MIN_LINKS   2
#define LINKFARM_MIN_LINKS 2
/* Row-duplicate table rule: a table is boilerplate chrome when a large
 * share of its links are the same resolved href opened twice inside one
 * row (a repo file listing's icon link + name link). Real link-heavy
 * content tables (a software list, a comparison timeline) have distinct
 * links in a row. */
#define TABLE_DUP_MIN_LINKS 8
#define TABLE_DUP_RATIO     40
#define TABLE_ROW_HASH_MAX  16
/* Nested candidate stack limit; a container opened past it is content. */
#define CAND_MAX_DEPTH 8
/* Table nesting levels whose state is tracked; deeper tables share the
 * last slot (no real page nests sixteen). */
#define TABLE_LEVELS 16
/* A table's first row is a data row when it has two or more cells and a
 * layout wrapper when it has one (HN's whole page is one <table> whose
 * rows wrap the header, story and footer tables; Wikipedia's infobox
 * opens with a title cell). Decided by a bounded lookahead at <table>:
 * a first row not found within the window (truncated, malformed, no
 * row) keeps the markdown table shape. */
#define TABLE_KIND_DATA   0
#define TABLE_KIND_LAYOUT 1
#define TABLE_SCAN_MAX    8192

/* One link-farm candidate frame: the buffered output of an open
 * container plus the emission state to restore if it is discarded. */
typedef struct
{
    char tag[MAX_SKIP_TAG];
    int depth;
    size_t total;
    size_t link;
    size_t links;     /* links opened inside the frame (the header rule) */
    size_t dup_links; /* table frame: in-row duplicate hrefs */
    unsigned long long row_hash[TABLE_ROW_HASH_MAX];
    int row_hash_n;
    int veto; /* a heading or <pre> was seen: content, keep it */
    int sv_started;
    int sv_pending_break;
    int sv_pending_space;
    int sv_line_start;
    int sv_in_link;
    int sv_in_bold;
    int sv_in_italic;
    int sv_in_code;
    int sv_table_depth;
    int sv_table_kind[TABLE_LEVELS];
    int sv_table_first_row[TABLE_LEVELS];
    int sv_table_row_cells[TABLE_LEVELS];
    int sv_table_cell[TABLE_LEVELS];
    NmStrBuf buf;
} Cand;

typedef struct
{
    char name[TAG_NAME_MAX];
    int closing;
    int self_closing;
    int hidden;
    int has_href;
    char href[ATTR_HREF_MAX];
    int has_src;
    char src[ATTR_HREF_MAX];
    int has_alt;
    char alt[ATTR_ALT_MAX];
    char role[24];
} Tag;

typedef struct
{
    const char *in;
    size_t len;
    size_t pos;
    NmStrBuf *out;
    const NmHtmlTextOpts *opts;
    int truncated;
    int stop;
    int started;       /* any visible text or marker emitted */
    int pending_break; /* 0/1/2 newlines owed before the next text */
    int pending_space; /* a collapsed space owed */
    int line_start;    /* the current line has no text yet */
    int in_pre;
    int in_link;
    int in_bold;
    int in_italic;
    int in_code;
    int table_depth;                   /* open <table> frames, index into the arrays below */
    int table_kind[TABLE_LEVELS];      /* TABLE_KIND_DATA / _LAYOUT */
    int table_first_row[TABLE_LEVELS]; /* separator not emitted yet */
    int table_row_cells[TABLE_LEVELS];
    int table_cell[TABLE_LEVELS]; /* a data table's td/th is open here */
    NmStrBuf link_url;            /* resolved href of the open link (reused) */
    /* The open link's rollback point: an empty label drops the whole
     * link, so the emission state before '[' is kept. */
    size_t link_pos;
    size_t link_label;
    int link_cand;
    int link_started;
    int link_line_start;
    int link_pending_break;
    int link_pending_space;
    char skip_tag[MAX_SKIP_TAG];
    int skip_head; /* head: also ends at a <body> start tag */
    /* Skip depth: container skips count same-name open/close tags so a
     * nested <div>/<nav> inside a skipped one does not end the skip. */
    int skip_nested;
    int skip_depth;
    /* Link-farm candidates (stacked): emitted output is captured in the
     * top frame's buffer until its container closes; the emission state
     * is snapshotted per frame so a discard leaves no trace. */
    Cand cand[CAND_MAX_DEPTH];
    int ncand;
} Html;

static Cand *cand_top(Html *h)
{
    return h->ncand > 0 ? &h->cand[h->ncand - 1] : NULL;
}

/* The innermost open table candidate frame, or NULL. */
static Cand *cand_table(Html *h)
{
    for (int i = h->ncand - 1; i >= 0; i--)
        if (strcmp(h->cand[i].tag, "table") == 0)
            return &h->cand[i];
    return NULL;
}

/* FNV-1a-64 over a resolved href: equal hash = equal link target. */
static unsigned long long hash_href(const char *s, size_t n)
{
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
           c == '\v';
}

static void check_stop(Html *h)
{
    if (h->stop)
        return;
    if (!nm_strbuf_ok(h->out)) {
        h->stop = 1;
        return;
    }
    if (h->opts && h->opts->max_out && h->out->len >= h->opts->max_out) {
        h->truncated = 1;
        h->stop = 1;
    }
}

/* The one emission funnel. `text` is 1 for bytes that came from the
 * document's own text (the link-farm ratio's subject) and 0 for markdown
 * punctuation, collapsed whitespace and URLs. */
static void emit_bytes(Html *h, const char *s, size_t n, int text)
{
    if (h->stop || n == 0)
        return;
    if (h->ncand > 0) {
        size_t cap = h->opts && h->opts->max_out ? h->opts->max_out : 0;
        size_t buffered = 0;
        for (int i = 0; i < h->ncand; i++)
            buffered += h->cand[i].buf.len;
        if (cap && h->out->len + buffered + n > cap) {
            /* The candidate stack reached the budget: flush every frame
             * in order (outermost first), then let the rest stream
             * through the normal path. */
            h->truncated = 1;
            for (int i = 0; i < h->ncand && !h->stop; i++) {
                Cand *c = &h->cand[i];
                size_t blen = c->buf.len;
                size_t room = cap > h->out->len ? cap - h->out->len : 0;
                size_t keep = blen < room ? blen : room;
                if (keep > 0)
                    nm_strbuf_add(h->out, c->buf.p ? c->buf.p : "", keep);
                if (!nm_strbuf_ok(h->out) || keep < blen ||
                    h->out->len >= cap)
                    h->stop = 1;
                nm_strbuf_reset(&c->buf);
            }
            h->ncand = 0;
            /* fall through to the normal emission path */
        } else {
            Cand *c = cand_top(h);
            if (!nm_strbuf_ok(&c->buf)) {
                h->stop = 1;
                return;
            }
            nm_strbuf_add(&c->buf, s, n);
            if (!nm_strbuf_ok(&c->buf)) {
                h->stop = 1;
                return;
            }
            if (text) {
                c->total += n;
                if (h->in_link)
                    c->link += n;
            }
            return;
        }
    }
    check_stop(h);
    if (h->stop)
        return;
    nm_strbuf_add(h->out, s, n);
}

static void flush_prefix(Html *h)
{
    if (h->pending_break > 0 && h->started) {
        int n = h->pending_break > 2 ? 2 : h->pending_break;
        for (int i = 0; i < n; i++)
            emit_bytes(h, "\n", 1, 0);
        h->line_start = 1;
        h->pending_space = 0;
    }
    h->pending_break = 0;
    if (h->pending_space && h->started && !h->line_start)
        emit_bytes(h, " ", 1, 0);
    h->pending_space = 0;
}

/* Markup: delimiters, bullets, fences, and resolved URLs. Not text, so
 * the link-farm ratio never sees it. */
static void emit_inline(Html *h, const char *s, size_t n)
{
    if (h->stop || n == 0)
        return;
    flush_prefix(h);
    emit_bytes(h, s, n, 0);
    h->started = 1;
    h->line_start = 0;
}

/* The document's own text, when it does not arrive one character at a
 * time (an image's alt attribute). Same emission as emit_inline, but it
 * counts as text. */
static void emit_visible(Html *h, const char *s, size_t n)
{
    if (h->stop || n == 0)
        return;
    flush_prefix(h);
    emit_bytes(h, s, n, 1);
    h->started = 1;
    h->line_start = 0;
}

static void text_char(Html *h, char c)
{
    if (h->stop)
        return;
    if (h->in_pre) {
        emit_bytes(h, &c, 1, 1);
        h->started = 1;
        h->line_start = c == '\n';
        return;
    }
    if (is_space(c)) {
        if (h->started && !h->line_start)
            h->pending_space = 1;
        return;
    }
    flush_prefix(h);
    emit_bytes(h, &c, 1, 1);
    h->started = 1;
    h->line_start = 0;
}

/* The buffer the next emission lands in: the top candidate frame while
 * one is open (emit_bytes), the caller's output otherwise. */
static NmStrBuf *active_buf(Html *h)
{
    return h->ncand > 0 ? &cand_top(h)->buf : h->out;
}

/* The last byte emitted anywhere, walking the candidate stack from the
 * top down and falling back to the output. '\0' when nothing was emitted. */
static char last_emitted(const Html *h)
{
    for (int i = h->ncand - 1; i >= 0; i--)
        if (h->cand[i].buf.len > 0)
            return h->cand[i].buf.p[h->cand[i].buf.len - 1];
    if (h->out && h->out->len > 0)
        return h->out->p[h->out->len - 1];
    return '\0';
}

/* Level index of the innermost open <table>, or -1. */
static int table_lvl(const Html *h)
{
    if (h->table_depth <= 0)
        return -1;
    return h->table_depth <= TABLE_LEVELS ? h->table_depth - 1
                                          : TABLE_LEVELS - 1;
}

/* The bounded lookahead that classifies a table at its open tag: the
 * first row that has a cell decides — two or more cells is a data
 * table, one is a layout wrapper. Cells of nested tables are not
 * counted, so a first cell that wraps a table still counts one, and
 * empty rows before it are skipped. No such row inside the window
 * (truncated, malformed, no row): data, the markdown table shape. */
static int table_kind_lookahead(const Html *h, size_t from)
{
    size_t lim = h->len - from < TABLE_SCAN_MAX ? h->len
                                                : from + TABLE_SCAN_MAX;
    int nested = 0, in_row = 0, cells = 0;
    size_t p = from;
    while (p < lim) {
        if (h->in[p] != '<') {
            p++;
            continue;
        }
        if (p + 4 <= lim && memcmp(h->in + p, "<!--", 4) == 0) {
            size_t q = p + 4;
            while (q + 2 < lim && !(h->in[q] == '-' && h->in[q + 1] == '-' &&
                                    h->in[q + 2] == '>'))
                q++;
            p = q + 3 < lim ? q + 3 : lim;
            continue;
        }
        size_t q = p + 1;
        int closing = 0;
        if (q < lim && h->in[q] == '/') {
            closing = 1;
            q++;
        }
        char name[8];
        size_t nl = 0;
        while (q < lim && is_alpha(h->in[q]) && nl + 1 < sizeof(name))
            name[nl++] = lower(h->in[q++]);
        name[nl] = '\0';
        while (q < lim && h->in[q] != '>')
            q++;
        p = q < lim ? q + 1 : lim;
        if (nl == 0)
            continue;
        if (strcmp(name, "table") == 0) {
            if (closing) {
                if (nested > 0)
                    nested--;
            } else {
                nested++;
            }
            continue;
        }
        if (nested > 0)
            continue;
        if (strcmp(name, "tr") == 0) {
            if (!closing) {
                in_row = 1;
                cells = 0;
            } else if (in_row && cells > 0) {
                return cells >= 2 ? TABLE_KIND_DATA : TABLE_KIND_LAYOUT;
            }
            continue;
        }
        if (in_row && !closing &&
            (strcmp(name, "td") == 0 || strcmp(name, "th") == 0))
            cells++;
    }
    return TABLE_KIND_DATA;
}

/* A row cell or a link label is one output line: markdown has no way to
 * continue a table row or a link label across a newline. Inside one, a
 * break is a collapsed space and the line-level markup (the heading
 * prefix, the list bullet, the pre fence, the row and separator pipes)
 * is suppressed. A data table's open cell is what puts its content in
 * scope; a layout table has no cells in that sense, and a table nested
 * inside a data cell inherits the scope (it flattens into the row). */
static int in_inline_scope(const Html *h)
{
    if (h->in_link)
        return 1;
    int top = table_lvl(h);
    for (int i = 0; i <= top; i++)
        if (h->table_cell[i])
            return 1;
    return 0;
}

/* An inline-scope break: a space after content, nothing next to a space
 * already emitted or right after a link's '[' (a block element at the
 * start of a label leaves no leading space). */
static void inline_break(Html *h)
{
    if (!h->started || h->line_start)
        return;
    char c = last_emitted(h);
    if (c == ' ' || c == '[')
        return;
    h->pending_space = 1;
}

static void block_break(Html *h, int n)
{
    if (!h->started || h->in_pre)
        return;
    if (in_inline_scope(h)) {
        inline_break(h);
        return;
    }
    if (n > h->pending_break)
        h->pending_break = n;
    h->pending_space = 0;
}

static void hard_break(Html *h)
{
    if (h->stop)
        return;
    if (h->in_pre) {
        emit_bytes(h, "\n", 1, 0);
        h->started = 1;
        h->line_start = 1;
        return;
    }
    if (!h->started)
        return;
    if (in_inline_scope(h)) {
        inline_break(h);
        return;
    }
    flush_prefix(h);
    emit_bytes(h, "\n", 1, 0);
    h->line_start = 1;
    h->pending_break = 0;
    h->pending_space = 0;
}

/* ---------------------------------------------------------------- */
/* Entities                                                          */
/* ---------------------------------------------------------------- */

static int utf8_encode(unsigned long cp, char *out)
{
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void emit_decoded(Html *h, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        /* &nbsp; (U+00A0) reads as a space in the collapsed text. */
        if ((unsigned char)s[i] == 0xC2 && i + 1 < n &&
            (unsigned char)s[i + 1] == 0xA0) {
            text_char(h, ' ');
            i++;
            continue;
        }
        text_char(h, s[i]);
    }
}

/* Decode one semicolon-terminated HTML entity reference starting at
 * s[0] ('&') within s[0..avail). On success writes the UTF-8 expansion
 * to out (at least HTML_ENTITY_UTF8_MAX bytes) and sets *out_len, then
 * returns the consumed bytes (including '&' and ';'). Returns 0 when the
 * reference is malformed or unknown — the caller keeps the literal '&'. */
static size_t decode_entity_ref(const char *s, size_t avail, char *out,
                                size_t out_cap, size_t *out_len)
{
    if (avail < 3 || s[0] != '&')
        return 0;
    size_t lim = HTML_ENTITY_NAME_MAX + 2; /* '&' + name + ';' */
    if (lim > avail)
        lim = avail;
    size_t end = 1;
    while (end < lim && s[end] != ';' && s[end] != '&' && s[end] != '<')
        end++;
    if (end >= avail || s[end] != ';' || end == 1)
        return 0;
    const char *name = s + 1;
    size_t nlen = end - 1;
    if (name[0] == '#') {
        unsigned long cp = 0;
        int ok = nlen > 1;
        if (nlen > 2 && (name[1] == 'x' || name[1] == 'X')) {
            for (size_t i = 2; i < nlen && ok; i++) {
                char c = name[i];
                unsigned d;
                if (c >= '0' && c <= '9')
                    d = (unsigned)(c - '0');
                else if (c >= 'a' && c <= 'f')
                    d = (unsigned)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F')
                    d = (unsigned)(c - 'A' + 10);
                else {
                    ok = 0;
                    break;
                }
                if (cp > 0x10FFFF / 16)
                    ok = 0;
                else
                    cp = cp * 16 + d;
            }
        } else {
            for (size_t i = 1; i < nlen && ok; i++) {
                char c = name[i];
                if (c < '0' || c > '9') {
                    ok = 0;
                    break;
                }
                if (cp > 0x10FFFF / 10)
                    ok = 0;
                else
                    cp = cp * 10 + (unsigned)(c - '0');
            }
        }
        char enc[4];
        int elen = ok ? utf8_encode(cp, enc) : 0;
        if (elen <= 0 || (size_t)elen > out_cap)
            return 0;
        memcpy(out, enc, (size_t)elen);
        *out_len = (size_t)elen;
        return end + 1;
    }
    int lo = 0, hi = HTML_ENTITY_COUNT - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const char *tn = HTML_ENTITIES[mid].name;
        size_t tl = strlen(tn);
        size_t m = tl < nlen ? tl : nlen;
        int cmp = memcmp(tn, name, m);
        if (cmp == 0 && tl != nlen)
            cmp = tl < nlen ? -1 : 1;
        if (cmp == 0) {
            size_t vlen = strlen(HTML_ENTITIES[mid].utf8);
            if (vlen > out_cap)
                return 0;
            memcpy(out, HTML_ENTITIES[mid].utf8, vlen);
            *out_len = vlen;
            return end + 1;
        }
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return 0;
}

static void entity(Html *h)
{
    char enc[HTML_ENTITY_UTF8_MAX];
    size_t enc_len = 0;
    size_t consumed = decode_entity_ref(h->in + h->pos, h->len - h->pos, enc,
                                        sizeof(enc), &enc_len);
    if (consumed > 0) {
        emit_decoded(h, enc, enc_len);
        h->pos += consumed;
        return;
    }
    text_char(h, '&');
    h->pos++;
}

/* ---------------------------------------------------------------- */
/* Tags and attributes                                               */
/* ---------------------------------------------------------------- */

static const char *const VOID_TAGS[] = {
    "area",
    "base",
    "br",
    "col",
    "embed",
    "hr",
    "img",
    "input",
    "link",
    "meta",
    "param",
    "source",
    "track",
    "wbr",
};

static const char *const SKIP_TAGS[] = {
    "script",
    "style",
    "noscript",
    "template",
    "iframe",
    "object",
    "embed",
    "svg",
    "head",
    "nav",
    "aside",
    "footer",
};

static int is_void_tag(const char *name)
{
    for (size_t i = 0; i < sizeof(VOID_TAGS) / sizeof(VOID_TAGS[0]); i++)
        if (strcmp(name, VOID_TAGS[i]) == 0)
            return 1;
    return 0;
}

static int is_skip_tag(const char *name)
{
    for (size_t i = 0; i < sizeof(SKIP_TAGS) / sizeof(SKIP_TAGS[0]); i++)
        if (strcmp(name, SKIP_TAGS[i]) == 0)
            return 1;
    return 0;
}

/* The raw-text elements: their content is text/code, so a same-name
 * open tag inside is not real nesting and must not raise skip depth. */
static int is_raw_skip_tag(const char *name)
{
    return strcmp(name, "script") == 0 || strcmp(name, "style") == 0 ||
           strcmp(name, "noscript") == 0;
}

/* ARIA landmark roles dropped with their subtree. `main` is kept: it is
 * content by definition. */
static int is_landmark_role(const char *role)
{
    return strcmp(role, "navigation") == 0 || strcmp(role, "banner") == 0 ||
           strcmp(role, "contentinfo") == 0 ||
           strcmp(role, "complementary") == 0;
}

/* The landmark TAGS: the boilerplate half of SKIP_TAGS, the half
 * opts->keep_landmarks turns off (the rest — script, style, head — is
 * never content). */
static int is_landmark_tag(const char *name)
{
    return strcmp(name, "nav") == 0 || strcmp(name, "aside") == 0 ||
           strcmp(name, "footer") == 0;
}

/* Should opening `name` (with ARIA role `role`) start a skip? Landmarks
 * are skipped unless the caller asked to keep them; the raw-text and
 * invisible-element tags always are. */
static int open_is_skipped(const Html *h, const char *name, const char *role)
{
    int keep = h->opts && h->opts->keep_landmarks;
    if (is_landmark_tag(name) || is_landmark_role(role))
        return !keep;
    return is_skip_tag(name);
}

/* Container candidates for the link-farm heuristic: `table` is left out
 * (data tables are linky); `header` is a candidate too — a masthead that
 * is nothing but links is boilerplate (and judged without the 80-byte
 * floor when it has two or more links, see cand_end), while a header
 * carrying a heading (the veto) or real prose (the floor) stays content. */
static int is_candidate_tag(const char *name)
{
    return strcmp(name, "div") == 0 || strcmp(name, "section") == 0 ||
           strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0 ||
           strcmp(name, "header") == 0;
}

static void enter_skip(Html *h, const char *name)
{
    snprintf(h->skip_tag, sizeof(h->skip_tag), "%s", name);
    h->skip_head = strcmp(name, "head") == 0;
    h->skip_nested = !h->skip_head && !is_raw_skip_tag(name);
    h->skip_depth = 1;
}

static void skip_end(Html *h)
{
    h->skip_tag[0] = '\0';
    h->skip_head = 0;
    h->skip_nested = 0;
    h->skip_depth = 0;
}

static void cand_begin(Html *h, const char *tag)
{
    if (h->ncand >= CAND_MAX_DEPTH)
        return;
    Cand *c = &h->cand[h->ncand++];
    snprintf(c->tag, sizeof(c->tag), "%s", tag);
    c->depth = 1;
    c->total = 0;
    c->link = 0;
    c->links = 0;
    c->dup_links = 0;
    c->row_hash_n = 0;
    c->veto = 0;
    c->sv_started = h->started;
    c->sv_pending_break = h->pending_break;
    c->sv_pending_space = h->pending_space;
    c->sv_line_start = h->line_start;
    c->sv_in_link = h->in_link;
    c->sv_in_bold = h->in_bold;
    c->sv_in_italic = h->in_italic;
    c->sv_in_code = h->in_code;
    c->sv_table_depth = h->table_depth;
    memcpy(c->sv_table_kind, h->table_kind, sizeof(c->sv_table_kind));
    memcpy(c->sv_table_first_row, h->table_first_row,
           sizeof(c->sv_table_first_row));
    memcpy(c->sv_table_row_cells, h->table_row_cells,
           sizeof(c->sv_table_row_cells));
    memcpy(c->sv_table_cell, h->table_cell, sizeof(c->sv_table_cell));
    nm_strbuf_reset(&c->buf);
}

static void cand_restore(Html *h, const Cand *c)
{
    h->started = c->sv_started;
    h->pending_break = c->sv_pending_break;
    h->pending_space = c->sv_pending_space;
    h->line_start = c->sv_line_start;
    h->in_link = c->sv_in_link;
    h->in_bold = c->sv_in_bold;
    h->in_italic = c->sv_in_italic;
    h->in_code = c->sv_in_code;
    h->table_depth = c->sv_table_depth;
    memcpy(h->table_kind, c->sv_table_kind, sizeof(h->table_kind));
    memcpy(h->table_first_row, c->sv_table_first_row,
           sizeof(h->table_first_row));
    memcpy(h->table_row_cells, c->sv_table_row_cells,
           sizeof(h->table_row_cells));
    memcpy(h->table_cell, c->sv_table_cell, sizeof(h->table_cell));
}

/* Finish the top candidate frame: drop a link farm, commit anything
 * else to the parent frame (or, for the outermost, to the output). */
static void cand_end(Html *h)
{
    if (h->ncand <= 0)
        return;
    Cand *c = &h->cand[h->ncand - 1];
    int discard;
    if (strcmp(c->tag, "table") == 0) {
        int keep_tables = h->opts && h->opts->keep_tables;
        discard = !keep_tables && !c->veto && c->total >= LINKFARM_MIN &&
                  c->links >= TABLE_DUP_MIN_LINKS &&
                  c->dup_links * 100 >= c->links * TABLE_DUP_RATIO &&
                  c->total - c->link < LINKFARM_PROSE_MAX;
    } else {
        int keep_farms = h->opts && h->opts->keep_linkfarms;
        int min_ok =
            c->total >= LINKFARM_MIN ||
            (c->links >= LINKFARM_MIN_LINKS &&
             (c->total == c->link ||
              (strcmp(c->tag, "header") == 0 &&
               c->links >= HEADER_MIN_LINKS)));
        discard = !keep_farms && !c->veto && min_ok &&
                  c->link * 100 >= c->total * LINKFARM_RATIO &&
                  c->total - c->link < LINKFARM_PROSE_MAX;
    }
    if (discard) {
        if (strcmp(c->tag, "table") == 0 && h->opts && h->opts->stats)
            h->opts->stats->tables_dropped++;
        cand_restore(h, c);
        nm_strbuf_reset(&c->buf);
        h->ncand--;
        return;
    }
    if (h->ncand > 1) {
        Cand *p = &h->cand[h->ncand - 2];
        size_t n = c->buf.len;
        if (n > 0)
            nm_strbuf_add(&p->buf, c->buf.p ? c->buf.p : "", n);
        if (!nm_strbuf_ok(&p->buf))
            h->stop = 1;
        p->total += c->total;
        p->link += c->link;
        p->links += c->links;
        p->veto |= c->veto;
        nm_strbuf_reset(&c->buf);
        h->ncand--;
        return;
    }
    if (!h->stop && c->buf.len > 0) {
        size_t cap = h->opts && h->opts->max_out ? h->opts->max_out : 0;
        size_t n = c->buf.len;
        if (cap && h->out->len + n > cap) {
            n = cap > h->out->len ? cap - h->out->len : 0;
            h->truncated = 1;
            h->stop = 1;
        }
        if (n > 0)
            nm_strbuf_add(h->out, c->buf.p ? c->buf.p : "", n);
        if (!nm_strbuf_ok(h->out))
            h->stop = 1;
    }
    nm_strbuf_reset(&c->buf);
    h->ncand--;
}

/* Copy an attribute value with HTML entity references decoded once
 * (href/src/alt): the same decoder as text, bounded by cap. An entity
 * expansion is copied whole or not at all, so the value never ends at a
 * split UTF-8 sequence. */
static void decode_attr(char *dst, size_t cap, const char *src, size_t n)
{
    if (cap == 0)
        return;
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        char enc[HTML_ENTITY_UTF8_MAX];
        size_t enc_len = 0;
        size_t consumed = 0;
        if (src[i] == '&')
            consumed = decode_entity_ref(src + i, n - i, enc, sizeof(enc),
                                         &enc_len);
        if (consumed > 0) {
            if (o + enc_len > cap - 1)
                break;
            memcpy(dst + o, enc, enc_len);
            o += enc_len;
            i += consumed;
        } else {
            if (o + 1 > cap - 1)
                break;
            dst[o++] = src[i++];
        }
    }
    dst[o] = '\0';
}

static void parse_tag(Html *h, Tag *t)
{
    memset(t, 0, sizeof(*t));
    size_t p = h->pos + 1; /* past '<' */
    if (p < h->len && h->in[p] == '/') {
        t->closing = 1;
        p++;
    }
    size_t ni = 0;
    while (p < h->len &&
           (is_alpha(h->in[p]) || (h->in[p] >= '0' && h->in[p] <= '9') ||
            h->in[p] == '-' || h->in[p] == ':' || h->in[p] == '_') &&
           ni + 1 < sizeof(t->name)) {
        t->name[ni++] = lower(h->in[p]);
        p++;
    }
    t->name[ni] = '\0';
    while (p < h->len && h->in[p] != '>') {
        while (p < h->len && is_space(h->in[p]))
            p++;
        if (p >= h->len)
            break;
        if (h->in[p] == '>')
            break;
        if (h->in[p] == '/') {
            t->self_closing = 1;
            p++;
            continue;
        }
        char aname[ATTR_NAME_MAX];
        size_t ai = 0;
        while (p < h->len && !is_space(h->in[p]) && h->in[p] != '=' &&
               h->in[p] != '>' && h->in[p] != '/' && ai + 1 < sizeof(aname)) {
            aname[ai++] = lower(h->in[p]);
            p++;
        }
        aname[ai] = '\0';
        if (ai == 0) { /* stray character before the tag end */
            p++;
            continue;
        }
        while (ai > 0 && (aname[ai - 1] == '/' || aname[ai - 1] == '>'))
            aname[--ai] = '\0';
        while (p < h->len && is_space(h->in[p]))
            p++;
        const char *value = "";
        size_t vlen = 0;
        if (p < h->len && h->in[p] == '=') {
            p++;
            while (p < h->len && is_space(h->in[p]))
                p++;
            if (p < h->len && (h->in[p] == '"' || h->in[p] == '\'')) {
                char q = h->in[p++];
                size_t vs = p;
                while (p < h->len && h->in[p] != q)
                    p++;
                value = h->in + vs;
                vlen = p - vs;
                if (p < h->len)
                    p++;
            } else {
                size_t vs = p;
                while (p < h->len && !is_space(h->in[p]) && h->in[p] != '>')
                    p++;
                value = h->in + vs;
                vlen = p - vs;
            }
        }
        if (strcmp(aname, "href") == 0) {
            decode_attr(t->href, sizeof(t->href), value, vlen);
            t->has_href = 1;
        } else if (strcmp(aname, "src") == 0) {
            decode_attr(t->src, sizeof(t->src), value, vlen);
            t->has_src = 1;
        } else if (strcmp(aname, "alt") == 0) {
            decode_attr(t->alt, sizeof(t->alt), value, vlen);
            t->has_alt = 1;
        } else if (strcmp(aname, "hidden") == 0) {
            t->hidden = 1;
        } else if (strcmp(aname, "aria-hidden") == 0 && vlen == 4 &&
                   lower(value[0]) == 't' && lower(value[1]) == 'r' &&
                   lower(value[2]) == 'u' && lower(value[3]) == 'e') {
            t->hidden = 1;
        } else if (strcmp(aname, "role") == 0) {
            decode_attr(t->role, sizeof(t->role), value, vlen);
            for (char *r = t->role; *r; r++)
                *r = lower(*r);
            char *r = t->role;
            while (*r == ' ' || *r == '\t')
                r++;
            if (r != t->role)
                memmove(t->role, r, strlen(r) + 1);
            size_t rl = strlen(t->role);
            while (rl > 0 && (t->role[rl - 1] == ' ' ||
                              t->role[rl - 1] == '\t'))
                t->role[--rl] = '\0';
        }
    }
    if (p < h->len && h->in[p] == '>')
        p++;
    h->pos = p;
}

static int ci_starts(const char *s, size_t avail, const char *lit)
{
    size_t n = strlen(lit);
    if (avail < n)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (lower(s[i]) != lit[i])
            return 0;
    return 1;
}

static int tag_boundary(char c)
{
    return c == '>' || c == '/' || is_space(c);
}

static void skip_scan(Html *h)
{
    while (h->pos < h->len) {
        if (h->in[h->pos] != '<') {
            h->pos++;
            continue;
        }
        size_t avail = h->len - h->pos;
        if (h->skip_head) {
            if (ci_starts(h->in + h->pos + 1, avail - 1, "body") &&
                (avail < 6 || tag_boundary(h->in[h->pos + 5]))) {
                skip_end(h);
                return; /* let the body tag parse normally */
            }
            if (h->pos + 1 < h->len && h->in[h->pos + 1] == '/' &&
                ci_starts(h->in + h->pos + 2, avail - 2, "head") &&
                (avail < 7 || tag_boundary(h->in[h->pos + 6]))) {
                size_t end = h->pos;
                while (end < h->len && h->in[end] != '>')
                    end++;
                h->pos = end < h->len ? end + 1 : h->len;
                skip_end(h);
                return;
            }
            h->pos++;
            continue;
        }
        size_t tn = strlen(h->skip_tag);
        if (avail >= 3 && h->in[h->pos + 1] == '/') {
            if (avail > 2 + tn &&
                ci_starts(h->in + h->pos + 2, avail - 2, h->skip_tag) &&
                tag_boundary(h->in[h->pos + 2 + tn])) {
                size_t end = h->pos;
                while (end < h->len && h->in[end] != '>')
                    end++;
                h->pos = end < h->len ? end + 1 : h->len;
                if (!h->skip_nested || --h->skip_depth <= 0) {
                    skip_end(h);
                    return;
                }
                continue;
            }
        } else if (h->skip_nested && avail > 1 + tn &&
                   ci_starts(h->in + h->pos + 1, avail - 1, h->skip_tag) &&
                   tag_boundary(h->in[h->pos + 1 + tn])) {
            /* A same-name open tag inside a container skip: count it
             * unless it is self-closing. */
            size_t end = h->pos + 1 + tn;
            while (end < h->len && h->in[end] != '>')
                end++;
            if (end < h->len) {
                if (h->in[end - 1] != '/')
                    h->skip_depth++;
                h->pos = end + 1;
                continue;
            }
        }
        h->pos++;
    }
    skip_end(h);
}

/* ---------------------------------------------------------------- */
/* Tag actions                                                       */
/* ---------------------------------------------------------------- */

static int is_block_tag(const char *n)
{
    static const char *const T[] = {
        "p",
        "div",
        "section",
        "article",
        "main",
        "header",
        "footer",
        "aside",
        "nav",
        "ul",
        "ol",
        "dl",
        "dt",
        "dd",
        "table",
        "thead",
        "tbody",
        "tfoot",
        "figure",
        "figcaption",
        "form",
        "fieldset",
        "details",
        "summary",
        "blockquote",
        "address",
        "center",
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++)
        if (strcmp(n, T[i]) == 0)
            return 1;
    return 0;
}

static int heading_level(const char *n)
{
    if (strlen(n) == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6')
        return n[1] - '0';
    return 0;
}

static void open_tag(Html *h, const Tag *t)
{
    const char *n = t->name;
    if (h->in_pre) {
        if (strcmp(n, "br") == 0)
            hard_break(h);
        return;
    }
    if (open_is_skipped(h, n, t->role) && !is_void_tag(n)) {
        enter_skip(h, n);
        return;
    }
    if (t->hidden) {
        if (!is_void_tag(n))
            enter_skip(h, n);
        return;
    }
    if (is_void_tag(n)) {
        if (strcmp(n, "br") == 0) {
            hard_break(h);
        } else if (strcmp(n, "hr") == 0) {
            if (in_inline_scope(h))
                return;
            block_break(h, 2);
            emit_inline(h, "---", 3);
            block_break(h, 2);
        } else if (strcmp(n, "img") == 0) {
            /* An image contributes its alt text only: the model never
             * sees pixels, so the URL is noise and an empty ![…](…) is
             * worse than nothing. */
            const char *alt = t->has_alt ? t->alt : "";
            if (alt[0])
                emit_visible(h, alt, strlen(alt));
        }
        return;
    }
    /* Link-farm bookkeeping: a heading or <pre> marks content (veto),
     * and same-name opens extend the current candidate's depth. */
    int hl = heading_level(n);
    if ((hl > 0 || strcmp(n, "pre") == 0) && h->ncand > 0)
        cand_top(h)->veto = 1;
    if (!t->self_closing) {
        Cand *top = cand_top(h);
        if (top && strcmp(n, top->tag) == 0)
            top->depth++;
        else if (hl == 0 &&
                 (is_candidate_tag(n) ||
                  (strcmp(n, "table") == 0 && h->table_depth == 0 &&
                   !(h->opts && h->opts->keep_tables))))
            cand_begin(h, n);
    }
    if (hl > 0) {
        block_break(h, 2);
        if (in_inline_scope(h))
            return;
        emit_inline(h, "######", (size_t)hl);
        emit_inline(h, " ", 1);
        return;
    }
    if (strcmp(n, "li") == 0) {
        block_break(h, 2);
        if (in_inline_scope(h)) {
            emit_inline(h, "\xc2\xb7 ", 3); /* · */
            return;
        }
        emit_inline(h, "- ", 2);
        return;
    }
    if (strcmp(n, "tr") == 0) {
        Cand *tc = cand_table(h);
        if (tc)
            tc->row_hash_n = 0;
        int l = table_lvl(h);
        if (l >= 0 && h->table_kind[l] == TABLE_KIND_LAYOUT) {
            /* A layout row is a line of its own, no pipes. */
            block_break(h, 1);
            h->table_row_cells[l] = 0;
            return;
        }
        if (!in_inline_scope(h)) {
            hard_break(h);
            if (l >= 0)
                h->table_row_cells[l] = 0;
        }
        return;
    }
    if (strcmp(n, "td") == 0 || strcmp(n, "th") == 0) {
        int l = table_lvl(h);
        if (l >= 0 && h->table_kind[l] == TABLE_KIND_DATA &&
            !in_inline_scope(h)) {
            emit_inline(h, "| ", 2);
            h->table_row_cells[l]++;
            h->table_cell[l] = 1;
        }
        return;
    }
    if (strcmp(n, "table") == 0) {
        int l = h->table_depth < TABLE_LEVELS ? h->table_depth
                                              : TABLE_LEVELS - 1;
        h->table_kind[l] = table_kind_lookahead(h, h->pos);
        h->table_first_row[l] = 1;
        h->table_row_cells[l] = 0;
        h->table_cell[l] = 0;
        h->table_depth++;
    }
    if (strcmp(n, "pre") == 0) {
        if (in_inline_scope(h))
            return;
        block_break(h, 2);
        emit_inline(h, "```\n", 4);
        h->in_pre = 1;
        return;
    }
    if (strcmp(n, "code") == 0) {
        if (!h->in_code) {
            emit_inline(h, "`", 1);
            h->in_code = 1;
        }
        return;
    }
    if (strcmp(n, "strong") == 0 || strcmp(n, "b") == 0) {
        if (!h->in_bold) {
            emit_inline(h, "**", 2);
            h->in_bold = 1;
        }
        return;
    }
    if (strcmp(n, "em") == 0 || strcmp(n, "i") == 0) {
        if (!h->in_italic) {
            emit_inline(h, "*", 1);
            h->in_italic = 1;
        }
        return;
    }
    if (strcmp(n, "a") == 0) {
        if (!h->in_link && t->has_href && t->href[0] &&
            nm_url_resolve(h->opts ? h->opts->base_url : NULL, t->href,
                           &h->link_url) == 0) {
            h->in_link = 1;
            h->link_pos = active_buf(h)->len;
            h->link_cand = h->ncand;
            h->link_started = h->started;
            h->link_line_start = h->line_start;
            h->link_pending_break = h->pending_break;
            h->link_pending_space = h->pending_space;
            if (h->ncand > 0)
                cand_top(h)->links++;
            emit_inline(h, "[", 1);
            h->link_label = active_buf(h)->len;
        }
        return;
    }
    if (is_block_tag(n))
        block_break(h, 2);
}

static void close_tag(Html *h, const Tag *t)
{
    const char *n = t->name;
    if (h->in_pre) {
        if (strcmp(n, "pre") == 0) {
            if (!h->line_start)
                emit_bytes(h, "\n", 1, 0);
            h->in_pre = 0;
            emit_inline(h, "```", 3);
            block_break(h, 2);
        }
        return;
    }
    if (heading_level(n) > 0) {
        block_break(h, 2);
        return;
    }
    if (strcmp(n, "li") == 0) {
        block_break(h, 1);
        return;
    }
    if (strcmp(n, "tr") == 0) {
        /* Close the row, then emit the Markdown header separator after
         * the table's first non-empty row. The next row's open_tag
         * emits the line break. */
        int l = table_lvl(h);
        if (l >= 0 && h->table_kind[l] == TABLE_KIND_DATA &&
            !in_inline_scope(h) && h->table_row_cells[l] > 0) {
            emit_inline(h, "|", 1);
            if (h->table_first_row[l]) {
                hard_break(h);
                for (int i = 0; i < h->table_row_cells[l]; i++)
                    emit_inline(h, "| --- ", 6);
                emit_inline(h, "|", 1);
                h->table_first_row[l] = 0;
            }
            h->table_row_cells[l] = 0;
        }
        return;
    }
    if (strcmp(n, "td") == 0 || strcmp(n, "th") == 0) {
        int l = table_lvl(h);
        if (l >= 0 && h->table_cell[l]) {
            /* A piped data cell: close it with its own trailing space. */
            h->table_cell[l] = 0;
            h->pending_space = 0;
            emit_inline(h, " ", 1);
        } else if (l >= 0) {
            /* A layout cell, or a flattened cell inside a data cell:
             * separate it from its sibling by a space. */
            inline_break(h);
        }
        return;
    }
    if (strcmp(n, "code") == 0) {
        if (h->in_code) {
            emit_inline(h, "`", 1);
            h->in_code = 0;
        }
        return;
    }
    if (strcmp(n, "strong") == 0 || strcmp(n, "b") == 0) {
        if (h->in_bold) {
            emit_inline(h, "**", 2);
            h->in_bold = 0;
        }
        return;
    }
    if (strcmp(n, "em") == 0 || strcmp(n, "i") == 0) {
        if (h->in_italic) {
            emit_inline(h, "*", 1);
            h->in_italic = 0;
        }
        return;
    }
    if (strcmp(n, "a") == 0) {
        if (h->in_link) {
            NmStrBuf *b = active_buf(h);
            if (h->ncand == h->link_cand && b->len == h->link_label) {
                /* No label bytes: an icon, an image with no alt, a
                 * stray <div> — drop the whole link, restoring the
                 * buffer and the emission state the open changed. */
                b->len = h->link_pos;
                if (b->p)
                    b->p[b->len] = '\0';
                h->started = h->link_started;
                h->line_start = h->link_line_start;
                h->pending_break = h->link_pending_break;
                h->pending_space = h->link_pending_space;
                if (h->ncand == h->link_cand && h->ncand > 0 &&
                    cand_top(h)->links > 0)
                    cand_top(h)->links--;
            } else {
                h->pending_space = 0; /* a break inside the label leaves no
                                       * trailing space before ']' */
                Cand *tc = cand_table(h);
                if (tc && h->link_url.len > 0) {
                    unsigned long long hv =
                        hash_href(h->link_url.p ? h->link_url.p : "",
                                  h->link_url.len);
                    int dup = 0;
                    for (int k = 0; k < tc->row_hash_n; k++)
                        if (tc->row_hash[k] == hv) {
                            dup = 1;
                            break;
                        }
                    if (dup)
                        tc->dup_links++;
                    else if (tc->row_hash_n < TABLE_ROW_HASH_MAX)
                        tc->row_hash[tc->row_hash_n++] = hv;
                }
                emit_inline(h, "](", 2);
                emit_inline(h, h->link_url.p ? h->link_url.p : "",
                            h->link_url.len);
                emit_inline(h, ")", 1);
            }
            h->in_link = 0;
            nm_strbuf_reset(&h->link_url);
        }
        return;
    }
    if (strcmp(n, "table") == 0 && h->table_depth > 0)
        h->table_depth--;
    if (is_block_tag(n))
        block_break(h, 2);
    Cand *top = cand_top(h);
    if (top && strcmp(n, top->tag) == 0) {
        if (top->depth > 0)
            top->depth--;
        if (top->depth == 0)
            cand_end(h);
    }
}

/* Drop a heading line that is byte-identical to the previous non-blank
 * line when that one was a heading too: templates that ship a desktop and
 * a mobile banner emit the same page title twice, and both land at the
 * top of the text. Blank lines between them do not reset the comparison;
 * any other content line does, and a fenced pre block is never touched.
 * Compacts in place and returns the new length. */
static size_t collapse_repeated_headings(char *p, size_t len)
{
    size_t r = 0, w = 0;
    int in_fence = 0;
    size_t prev_off = 0, prev_len = 0;
    while (r < len) {
        size_t ls = r;
        while (r < len && p[r] != '\n')
            r++;
        size_t le = r;
        int had_nl = r < len;
        if (had_nl)
            r++;
        size_t ll = le - ls;
        int blank = 1;
        for (size_t i = ls; i < le; i++)
            if (p[i] != ' ' && p[i] != '\t') {
                blank = 0;
                break;
            }
        int fence = ll >= 3 && p[ls] == '`' && p[ls + 1] == '`' &&
                    p[ls + 2] == '`';
        int heading = !blank && !in_fence && !fence && p[ls] == '#';
        if (heading && prev_len == ll &&
            memcmp(p + prev_off, p + ls, ll) == 0) {
            /* Drop the repeated heading, and one of the blank lines that
             * separated it from the first copy. */
            if (w >= 2 && p[w - 1] == '\n' && p[w - 2] == '\n')
                w--;
            continue;
        }
        if (fence)
            in_fence = !in_fence;
        if (!blank) {
            if (heading) {
                prev_off = w;
                prev_len = ll;
            } else {
                prev_len = 0;
            }
        }
        memmove(p + w, p + ls, ll);
        w += ll;
        if (had_nl)
            p[w++] = '\n';
    }
    /* The converter never leaves a trailing newline (block breaks flush
     * before content); one left here is the separator of a dropped
     * heading's line. */
    while (w > 0 && p[w - 1] == '\n')
        w--;
    return w;
}

int nm_html_text(const char *html, size_t len, const NmHtmlTextOpts *opts,
                 NmStrBuf *out)
{
    if (!out)
        return 0;
    size_t out_start = out->len;
    if (opts && opts->stats)
        opts->stats->tables_dropped = 0;
    Html h;
    memset(&h, 0, sizeof(h));
    h.in = html;
    h.len = html ? len : 0;
    h.out = out;
    h.opts = opts;
    while (h.pos < h.len && !h.stop) {
        check_stop(&h);
        if (h.stop)
            break;
        if (h.skip_tag[0]) {
            skip_scan(&h);
            continue;
        }
        char c = h.in[h.pos];
        if (c == '\r') {
            h.pos++;
            continue;
        }
        if (c == '<') {
            if (h.pos + 4 <= h.len &&
                memcmp(h.in + h.pos, "<!--", 4) == 0) {
                const char *end = NULL;
                for (size_t i = h.pos + 4; i + 2 < h.len; i++) {
                    if (h.in[i] == '-' && h.in[i + 1] == '-' &&
                        h.in[i + 2] == '>') {
                        end = h.in + i + 3;
                        break;
                    }
                }
                h.pos = end ? (size_t)(end - h.in) : h.len;
                continue;
            }
            if (h.pos + 1 < h.len &&
                (h.in[h.pos + 1] == '!' || h.in[h.pos + 1] == '?')) {
                size_t p = h.pos + 2;
                while (p < h.len && h.in[p] != '>')
                    p++;
                h.pos = p < h.len ? p + 1 : h.len;
                continue;
            }
            if (h.pos + 1 < h.len &&
                (is_alpha(h.in[h.pos + 1]) ||
                 (h.in[h.pos + 1] == '/' && h.pos + 2 < h.len &&
                  is_alpha(h.in[h.pos + 2])))) {
                Tag t;
                parse_tag(&h, &t);
                if (!t.name[0])
                    continue;
                if (t.closing)
                    close_tag(&h, &t);
                else
                    open_tag(&h, &t);
                continue;
            }
            text_char(&h, '<');
            h.pos++;
            continue;
        }
        if (c == '&') {
            entity(&h);
            continue;
        }
        text_char(&h, c);
        h.pos++;
    }
    /* An unclosed candidate at EOF (truncated input) still delivers its
     * buffered output; an open link farm is still dropped. */
    while (h.ncand > 0)
        cand_end(&h);
    if (out->p && !out->failed && out->len > out_start) {
        size_t kept = collapse_repeated_headings(out->p + out_start,
                                                 out->len - out_start);
        out->len = out_start + kept;
        out->p[out->len] = '\0';
    }
    int truncated = h.truncated;
    nm_strbuf_free(&h.link_url);
    for (int i = 0; i < CAND_MAX_DEPTH; i++)
        nm_strbuf_free(&h.cand[i].buf);
    return truncated;
}
