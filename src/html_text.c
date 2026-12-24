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
    int table_depth;
    int table_first_row;
    int table_row_cells;
    NmStrBuf link_url; /* resolved href of the open link (reused) */
    NmStrBuf scratch;  /* resolved img src (reused) */
    char skip_tag[MAX_SKIP_TAG];
    int skip_head; /* head: also ends at a <body> start tag */
} Html;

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

static void emit_bytes(Html *h, const char *s, size_t n)
{
    if (h->stop || n == 0)
        return;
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
            emit_bytes(h, "\n", 1);
        h->line_start = 1;
        h->pending_space = 0;
    }
    h->pending_break = 0;
    if (h->pending_space && h->started && !h->line_start)
        emit_bytes(h, " ", 1);
    h->pending_space = 0;
}

static void emit_inline(Html *h, const char *s, size_t n)
{
    if (h->stop || n == 0)
        return;
    flush_prefix(h);
    emit_bytes(h, s, n);
    h->started = 1;
    h->line_start = 0;
}

static void text_char(Html *h, char c)
{
    if (h->stop)
        return;
    if (h->in_pre) {
        emit_bytes(h, &c, 1);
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
    emit_bytes(h, &c, 1);
    h->started = 1;
    h->line_start = 0;
}

static void block_break(Html *h, int n)
{
    if (!h->started || h->in_pre)
        return;
    if (n > h->pending_break)
        h->pending_break = n;
    h->pending_space = 0;
}

static void hard_break(Html *h)
{
    if (h->stop)
        return;
    if (h->in_pre) {
        emit_bytes(h, "\n", 1);
        h->started = 1;
        h->line_start = 1;
        return;
    }
    if (!h->started)
        return;
    flush_prefix(h);
    emit_bytes(h, "\n", 1);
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

static void enter_skip(Html *h, const char *name)
{
    snprintf(h->skip_tag, sizeof(h->skip_tag), "%s", name);
    h->skip_head = strcmp(name, "head") == 0;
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
                h->skip_tag[0] = '\0';
                h->skip_head = 0;
                return; /* let the body tag parse normally */
            }
            if (h->pos + 1 < h->len && h->in[h->pos + 1] == '/' &&
                ci_starts(h->in + h->pos + 2, avail - 2, "head") &&
                (avail < 7 || tag_boundary(h->in[h->pos + 6]))) {
                size_t end = h->pos;
                while (end < h->len && h->in[end] != '>')
                    end++;
                h->pos = end < h->len ? end + 1 : h->len;
                h->skip_tag[0] = '\0';
                h->skip_head = 0;
                return;
            }
            h->pos++;
            continue;
        }
        if (avail >= 3 && h->in[h->pos + 1] == '/') {
            size_t tn = strlen(h->skip_tag);
            if (avail > 2 + tn &&
                ci_starts(h->in + h->pos + 2, avail - 2, h->skip_tag) &&
                tag_boundary(h->in[h->pos + 2 + tn])) {
                size_t end = h->pos;
                while (end < h->len && h->in[end] != '>')
                    end++;
                h->pos = end < h->len ? end + 1 : h->len;
                h->skip_tag[0] = '\0';
                return;
            }
        }
        h->pos++;
    }
    h->skip_tag[0] = '\0';
    h->skip_head = 0;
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
    if (is_skip_tag(n) && !is_void_tag(n)) {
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
            block_break(h, 2);
            emit_inline(h, "---", 3);
            block_break(h, 2);
        } else if (strcmp(n, "img") == 0) {
            const char *alt = t->has_alt ? t->alt : "";
            if (t->has_src && t->src[0] &&
                nm_url_resolve(h->opts ? h->opts->base_url : NULL, t->src,
                               &h->scratch) == 0) {
                emit_inline(h, "![", 2);
                emit_inline(h, alt, strlen(alt));
                emit_inline(h, "](", 2);
                emit_inline(h, h->scratch.p ? h->scratch.p : "",
                            h->scratch.len);
                emit_inline(h, ")", 1);
            } else if (alt[0]) {
                emit_inline(h, alt, strlen(alt));
            }
        }
        return;
    }
    int hl = heading_level(n);
    if (hl > 0) {
        block_break(h, 2);
        emit_inline(h, "######", (size_t)hl);
        emit_inline(h, " ", 1);
        return;
    }
    if (strcmp(n, "li") == 0) {
        block_break(h, 2);
        emit_inline(h, "- ", 2);
        return;
    }
    if (strcmp(n, "tr") == 0) {
        hard_break(h);
        if (h->table_depth > 0)
            h->table_row_cells = 0;
        return;
    }
    if (strcmp(n, "td") == 0 || strcmp(n, "th") == 0) {
        emit_inline(h, "| ", 2);
        if (h->table_depth > 0)
            h->table_row_cells++;
        return;
    }
    if (strcmp(n, "table") == 0) {
        if (h->table_depth++ == 0)
            h->table_first_row = 1;
    }
    if (strcmp(n, "pre") == 0) {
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
            emit_inline(h, "[", 1);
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
                emit_bytes(h, "\n", 1);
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
        if (h->table_depth > 0 && h->table_row_cells > 0) {
            emit_inline(h, "|", 1);
            if (h->table_first_row) {
                hard_break(h);
                for (int i = 0; i < h->table_row_cells; i++)
                    emit_inline(h, "| --- ", 6);
                emit_inline(h, "|", 1);
                h->table_first_row = 0;
            }
            h->table_row_cells = 0;
        }
        return;
    }
    if (strcmp(n, "td") == 0 || strcmp(n, "th") == 0) {
        emit_inline(h, " ", 1);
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
            emit_inline(h, "](", 2);
            emit_inline(h, h->link_url.p ? h->link_url.p : "",
                        h->link_url.len);
            emit_inline(h, ")", 1);
            h->in_link = 0;
            nm_strbuf_reset(&h->link_url);
        }
        return;
    }
    if (strcmp(n, "table") == 0 && h->table_depth > 0)
        h->table_depth--;
    if (is_block_tag(n))
        block_break(h, 2);
}

int nm_html_text(const char *html, size_t len, const NmHtmlTextOpts *opts,
                 NmStrBuf *out)
{
    if (!out)
        return 0;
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
    int truncated = h.truncated;
    nm_strbuf_free(&h.link_url);
    nm_strbuf_free(&h.scratch);
    return truncated;
}
