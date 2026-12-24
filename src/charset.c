/* charset.c - HTTP text charset resolution and UTF-8 normalization. */

#include "charset.h"

#include <stdio.h>
#include <string.h>

#include "charset_tables.h" /* the generated charset maps */

#define LABEL_MAX 32
#define SNIFF_MAX 1024

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
}

static int eq_ci(const char *s, size_t n, const char *lit)
{
    size_t m = strlen(lit);
    if (n != m)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (lower(s[i]) != lit[i])
            return 0;
    return 1;
}

/* Copy a label trimmed and lowercased into out; 0 when empty or too
 * long for the caller's buffer. */
static int set_label(char *out, size_t cap, const char *s, size_t n)
{
    if (!out || cap == 0)
        return 0;
    while (n > 0 && is_space(*s)) {
        s++;
        n--;
    }
    while (n > 0 && is_space(s[n - 1]))
        n--;
    if (n == 0 || n >= cap)
        return 0;
    for (size_t i = 0; i < n; i++)
        out[i] = lower(s[i]);
    out[n] = '\0';
    return 1;
}

/* Find a `charset=` parameter in a bounded Content-Type-like value. */
static int charset_param(const char *ct, size_t n, char *out, size_t cap)
{
    size_t i = 0;
    while (i < n) {
        /* Skip the media type or the previous parameter to its ';'. */
        while (i < n && ct[i] != ';')
            i++;
        if (i >= n)
            return 0;
        i++;
        while (i < n && is_space(ct[i]))
            i++;
        size_t ns = i;
        while (i < n && ct[i] != '=' && ct[i] != ';' && !is_space(ct[i]))
            i++;
        size_t nl = i - ns;
        while (i < n && is_space(ct[i]))
            i++;
        if (i >= n || ct[i] != '=') {
            /* No value: the next loop pass skips to the next ';'. */
            continue;
        }
        i++;
        while (i < n && is_space(ct[i]))
            i++;
        if (i >= n)
            return 0;
        const char *vs;
        size_t vl;
        if (ct[i] == '"') {
            i++;
            vs = ct + i;
            while (i < n && ct[i] != '"')
                i++;
            vl = (size_t)(ct + i - vs);
            if (i < n)
                i++;
        } else {
            vs = ct + i;
            while (i < n && ct[i] != ';' && !is_space(ct[i]))
                i++;
            vl = (size_t)(ct + i - vs);
        }
        if (eq_ci(ct + ns, nl, "charset") && vl > 0)
            return set_label(out, cap, vs, vl);
    }
    return 0;
}

int nm_charset_bom(const char *body, size_t len, char *out, size_t cap)
{
    if (!body || len < 2)
        return 0;
    const unsigned char *u = (const unsigned char *)body;
    if (len >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF)
        return set_label(out, cap, "utf-8", 5);
    if (u[0] == 0xFF && u[1] == 0xFE)
        return set_label(out, cap, "utf-16le", 8);
    if (u[0] == 0xFE && u[1] == 0xFF)
        return set_label(out, cap, "utf-16be", 8);
    return 0;
}

int nm_charset_from_content_type(const char *ct, char *out, size_t cap)
{
    if (!ct)
        return 0;
    return charset_param(ct, strlen(ct), out, cap);
}

/* Parse one attribute from a <meta ...> tag slice; returns the new pos
 * and sets the value bounds (unquoted or quoted). */
static size_t meta_attr(const char *s, size_t n, size_t p, char *name,
                        size_t name_cap, const char **val, size_t *vlen)
{
    *val = NULL;
    *vlen = 0;
    while (p < n && is_space(s[p]))
        p++;
    size_t ns = p;
    while (p < n && s[p] != '=' && s[p] != '>' && !is_space(s[p]))
        p++;
    size_t nl = p - ns;
    size_t k = 0;
    while (k < nl && k + 1 < name_cap) {
        name[k] = lower(s[ns + k]);
        k++;
    }
    name[k] = '\0';
    while (p < n && is_space(s[p]))
        p++;
    if (p < n && s[p] == '=') {
        p++;
        while (p < n && is_space(s[p]))
            p++;
        if (p < n && (s[p] == '"' || s[p] == '\'')) {
            char q = s[p++];
            *val = s + p;
            while (p < n && s[p] != q)
                p++;
            *vlen = (size_t)(s + p - *val);
            if (p < n)
                p++;
        } else {
            *val = s + p;
            while (p < n && s[p] != '>' && !is_space(s[p]))
                p++;
            *vlen = (size_t)(s + p - *val);
        }
    }
    return p;
}

int nm_charset_sniff_html(const char *body, size_t len, char *out,
                          size_t cap)
{
    if (!body || len == 0)
        return 0;
    size_t lim = len < SNIFF_MAX ? len : SNIFF_MAX;
    for (size_t i = 0; i + 5 < lim; i++) {
        if (body[i] != '<')
            continue;
        if (!eq_ci(body + i + 1, 4, "meta"))
            continue;
        char after = i + 5 < lim ? body[i + 5] : '\0';
        if (!(is_space(after) || after == '/' || after == '>' || after == '\0'))
            continue;
        size_t p = i + 5;
        char cs[LABEL_MAX] = { 0 };
        int has_cs = 0;
        int http_equiv = 0;
        const char *content = NULL;
        size_t content_len = 0;
        while (p < lim && body[p] != '>') {
            while (p < lim && (is_space(body[p]) || body[p] == '/'))
                p++;
            if (p >= lim || body[p] == '>')
                break;
            char name[24];
            const char *val;
            size_t vlen;
            p = meta_attr(body, lim, p, name, sizeof(name), &val, &vlen);
            if (val && strcmp(name, "charset") == 0 && vlen > 0) {
                set_label(cs, sizeof(cs), val, vlen);
                has_cs = cs[0] != '\0';
            } else if (val && strcmp(name, "http-equiv") == 0 &&
                       eq_ci(val, vlen, "content-type")) {
                http_equiv = 1;
            } else if (val && strcmp(name, "content") == 0) {
                content = val;
                content_len = vlen;
            }
        }
        if (has_cs)
            return set_label(out, cap, cs, strlen(cs));
        if (http_equiv && content &&
            charset_param(content, content_len, out, cap))
            return 1;
        i = p < lim ? p : lim - 1;
    }
    return 0;
}

int nm_charset_sniff_xml(const char *body, size_t len, char *out,
                         size_t cap)
{
    if (!body || len < 6 || !out || cap == 0)
        return 0;
    size_t lim = len < SNIFF_MAX ? len : SNIFF_MAX;
    size_t i = 0;
    while (i + 5 < lim && is_space(body[i]))
        i++;
    if (!(body[i] == '<' && body[i + 1] == '?' &&
          eq_ci(body + i + 2, 3, "xml") &&
          (i + 5 >= lim || is_space(body[i + 5]) || body[i + 5] == '?')))
        return 0;
    size_t p = i + 5;
    const char *enc = NULL;
    size_t enc_len = 0;
    while (p + 1 < lim && !(body[p] == '?' && body[p + 1] == '>')) {
        while (p < lim && is_space(body[p]))
            p++;
        if (p + 1 >= lim || (body[p] == '?' && body[p + 1] == '>'))
            break;
        char name[24];
        const char *val;
        size_t vlen;
        p = meta_attr(body, lim, p, name, sizeof(name), &val, &vlen);
        if (val && strcmp(name, "encoding") == 0 && vlen > 0) {
            enc = val;
            enc_len = vlen;
        }
    }
    if (!enc)
        return 0;
    return set_label(out, cap, enc, enc_len);
}

void nm_charset_for_body(const char *ct, int is_html, int is_xml,
                         const char *body, size_t len, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (nm_charset_bom(body, len, out, cap))
        return;
    if (nm_charset_from_content_type(ct, out, cap))
        return;
    /* RFC 7303: the HTTP charset wins over the XML declaration; the
     * declaration is the markup's own word, like an HTML <meta>. */
    if (is_xml && nm_charset_sniff_xml(body, len, out, cap))
        return;
    if (is_html && nm_charset_sniff_html(body, len, out, cap))
        return;
    set_label(out, cap, "utf-8", 5);
}

/* ---------------------------------------------------------------- */
/* UTF-8 validation (json.c's maximal-subpart rule)                  */
/* ---------------------------------------------------------------- */

static size_t utf8_scan(const char *s, size_t len, size_t *subpart)
{
    const unsigned char *u = (const unsigned char *)s;
    unsigned char c = u[0];
    size_t expected;
    unsigned char lo = 0x80, hi = 0xBF;

    if (c < 0x80) {
        if (subpart)
            *subpart = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        expected = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
        expected = 3;
        if (c == 0xE0)
            lo = 0xA0;
        else if (c == 0xED)
            hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        expected = 4;
        if (c == 0xF0)
            lo = 0x90;
        else if (c == 0xF4)
            hi = 0x8F;
    } else {
        if (subpart)
            *subpart = 1;
        return 0;
    }
    size_t k = 1;
    for (; k < expected; k++) {
        unsigned l = (k == 1) ? lo : 0x80;
        unsigned h = (k == 1) ? hi : 0xBF;
        if (k >= len || u[k] < l || u[k] > h)
            break;
    }
    if (k == expected) {
        if (subpart)
            *subpart = expected;
        return expected;
    }
    if (subpart)
        *subpart = k;
    return 0;
}

static void put_byte(NmStrBuf *out, char c)
{
    nm_strbuf_add(out, &c, 1);
}

static void put_utf8(NmStrBuf *out, unsigned long cp)
{
    char b[4];
    size_t n;
    if (cp < 0x80) {
        b[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        b[0] = (char)(0xC0 | (cp >> 6));
        b[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        b[0] = (char)(0xE0 | (cp >> 12));
        b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        b[0] = (char)(0xF0 | (cp >> 18));
        b[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    nm_strbuf_add(out, b, n);
}

static void put_replacement(NmStrBuf *out)
{
    nm_strbuf_add(out, "\xEF\xBF\xBD", 3);
}

static void decode_utf8(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    if (len >= 3 && (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF)
        i = 3;
    while (i < len) {
        size_t sub = 1;
        size_t n = utf8_scan(src + i, len - i, &sub);
        if (n > 0) {
            nm_strbuf_add(out, src + i, n);
            i += n;
        } else {
            put_replacement(out);
            i += sub ? sub : 1;
        }
    }
}

static void decode_ascii(const char *src, size_t len, NmStrBuf *out)
{
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)src[i] < 0x80)
            put_byte(out, src[i]);
        else
            put_replacement(out);
    }
}

/* The single-byte table a canonical label decodes through, or NULL when
 * it is not a table charset. `iso-8859-1` is the windows-1252 table: the
 * HTML standard decodes that label as windows-1252 (the C1 mapping). */
static const unsigned short *singlebyte_map(const char *lab)
{
    const char *want = strcmp(lab, "iso-8859-1") == 0 ? "windows-1252" : lab;
    for (size_t i = 0;
         i < sizeof(nm_singlebyte_tables) / sizeof(nm_singlebyte_tables[0]);
         i++) {
        if (strcmp(nm_singlebyte_tables[i].name, want) == 0)
            return nm_singlebyte_tables[i].map;
    }
    return NULL;
}

/* Bytes 0x00..0x7F are ASCII as themselves; 0x80..0xFF come from the
 * table (generated from the Unicode mapping data — an undefined slot is
 * its C1 codepoint, the HTML decoding's direct-index behavior). */
static void decode_singlebyte(const unsigned short map[128], const char *src,
                              size_t len, NmStrBuf *out)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80)
            put_byte(out, (char)c);
        else
            put_utf8(out, map[c - 0x80]);
    }
}

/* Shift_JIS (the WHATWG single algorithm, with the Windows-932 pair
 * table): ASCII and 0x80 are themselves, 0xA1..0xDF are half-width
 * katakana, a lead byte (0x81..0x9F, 0xE0..0xFC) plus a trail
 * (0x40..0x7E, 0x80..0xFC) indexes the pair table, and a byte that
 * starts nothing (0xA0, 0xFD..0xFF, a trail-less lead, an unmapped pair)
 * is U+FFFD. A trail that is not a trail byte is handed back to the
 * loop as the next character's lead, never swallowed. */
static void decode_shift_jis(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i++];
        if (c < 0x80) {
            put_byte(out, (char)c);
            continue;
        }
        if (c == 0x80) {
            put_utf8(out, 0x80);
            continue;
        }
        if (c >= 0xA1 && c <= 0xDF) {
            put_utf8(out, 0xFF61u + (unsigned long)(c - 0xA1));
            continue;
        }
        if (!((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC))) {
            put_replacement(out);
            continue;
        }
        if (i >= len) {
            put_replacement(out); /* lead with no trail at EOF */
            break;
        }
        unsigned char t = (unsigned char)src[i];
        if (!((t >= 0x40 && t <= 0x7E) || (t >= 0x80 && t <= 0xFC))) {
            put_replacement(out);
            continue; /* the byte was not a trail: it leads the next one */
        }
        i++;
        int row = (c < 0xA0) ? (c - 0x81) : (c - 0xC1);
        int ptr = row * 188 + (t - (t < 0x7F ? 0x40 : 0x41));
        unsigned long cp =
            (ptr >= 0 && ptr < NM_SHIFTJIS_POINTERS) ? nm_shiftjis_table[ptr]
                                                     : 0;
        if (cp)
            put_utf8(out, cp);
        else
            put_replacement(out);
    }
}

/* EUC-JP (the WHATWG algorithm): ASCII as itself, 0x8E + 0xA1..0xDF is
 * half-width katakana, 0x8F + two bytes is JIS X 0212, and an
 * 0xA1..0xFE lead + 0xA1..0xFE trail indexes the JIS X 0208 table. A
 * malformed sequence is U+FFFD; an ASCII byte after a broken lead is
 * handed back to the loop as the next character, never swallowed. */
static void decode_euc_jp(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            put_byte(out, (char)c);
            i++;
            continue;
        }
        if (c == 0x8E) {
            i++;
            if (i < len && (unsigned char)src[i] >= 0xA1 &&
                (unsigned char)src[i] <= 0xDF) {
                put_utf8(out, 0xFF61u +
                                  (unsigned long)((unsigned char)src[i] - 0xA1));
                i++;
            } else {
                put_replacement(out);
                if (i < len && (unsigned char)src[i] >= 0x80)
                    i++;
            }
            continue;
        }
        if (c == 0x8F) {
            i++;
            if (i >= len) {
                put_replacement(out);
                continue;
            }
            unsigned char b2 = (unsigned char)src[i];
            if (b2 < 0xA1 || b2 > 0xFE) {
                put_replacement(out);
                if (b2 >= 0x80)
                    i++;
                continue;
            }
            i++;
            if (i >= len) {
                put_replacement(out);
                continue;
            }
            unsigned char b3 = (unsigned char)src[i];
            if (b3 < 0xA1 || b3 > 0xFE) {
                put_replacement(out);
                if (b3 >= 0x80)
                    i++;
                continue;
            }
            i++;
            size_t ptr = (size_t)(b2 - 0xA1) * 94 + (b3 - 0xA1);
            unsigned long cp =
                ptr < NM_EUCJP_POINTERS ? nm_jis0212_table[ptr] : 0;
            if (cp)
                put_utf8(out, cp);
            else
                put_replacement(out);
            continue;
        }
        if (c >= 0xA1 && c <= 0xFE) {
            i++;
            if (i < len) {
                unsigned char t = (unsigned char)src[i];
                if (t >= 0xA1 && t <= 0xFE) {
                    size_t ptr = (size_t)(c - 0xA1) * 94 + (t - 0xA1);
                    unsigned long cp =
                        ptr < NM_EUCJP_POINTERS ? nm_eucjp_table[ptr] : 0;
                    if (cp)
                        put_utf8(out, cp);
                    else
                        put_replacement(out);
                    i++;
                } else {
                    put_replacement(out);
                    if (t >= 0x80)
                        i++;
                }
            } else {
                put_replacement(out);
            }
            continue;
        }
        put_replacement(out);
        i++;
    }
}

/* Big5 (the WHATWG algorithm): ASCII as itself, a lead 0x81..0xFE plus
 * a trail (0x40..0x7E, 0xA1..0xFE) indexes the Big5 table, and the four
 * pointers the standard carries as two-codepoint sequences (1133, 1135,
 * 1164, 1166) are expanded here because a one-codepoint table cannot
 * hold them. Anything malformed is U+FFFD; an ASCII trail after a broken
 * lead is handed back to the loop, never swallowed. */
static void decode_big5(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            put_byte(out, (char)c);
            i++;
            continue;
        }
        if (c < 0x81 || c > 0xFE) {
            put_replacement(out);
            i++;
            continue;
        }
        i++;
        if (i >= len) {
            put_replacement(out);
            break;
        }
        unsigned char t = (unsigned char)src[i];
        if (!((t >= 0x40 && t <= 0x7E) || (t >= 0xA1 && t <= 0xFE))) {
            put_replacement(out);
            if (t >= 0x80)
                i++;
            continue;
        }
        i++;
        size_t off = t < 0x7F ? 0x40 : 0x62;
        size_t ptr = (size_t)(c - 0x81) * 157 + (t - off);
        if (ptr == 1133) {
            put_utf8(out, 0xCA);
            put_utf8(out, 0x304);
        } else if (ptr == 1135) {
            put_utf8(out, 0xCA);
            put_utf8(out, 0x30C);
        } else if (ptr == 1164) {
            put_utf8(out, 0xEA);
            put_utf8(out, 0x304);
        } else if (ptr == 1166) {
            put_utf8(out, 0xEA);
            put_utf8(out, 0x30C);
        } else {
            unsigned long cp =
                ptr < NM_BIG5_POINTERS ? nm_big5_table[ptr] : 0;
            if (cp)
                put_utf8(out, cp);
            else
                put_replacement(out);
        }
    }
}

/* EUC-KR (the WHATWG algorithm, the Unified Hangul Code superset): ASCII
 * as itself, a lead 0x81..0xFE plus a trail 0x41..0xFE indexes the EUC-KR
 * table, and anything malformed is U+FFFD (an ASCII byte after a broken
 * lead is handed back to the loop). */
static void decode_euc_kr(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            put_byte(out, (char)c);
            i++;
            continue;
        }
        if (c < 0x81 || c > 0xFE) {
            put_replacement(out);
            i++;
            continue;
        }
        i++;
        if (i >= len) {
            put_replacement(out);
            break;
        }
        unsigned char t = (unsigned char)src[i];
        if (t < 0x41 || t > 0xFE) {
            put_replacement(out);
            if (t >= 0x80)
                i++;
            continue;
        }
        i++;
        size_t ptr = (size_t)(c - 0x81) * 190 + (t - 0x41);
        unsigned long cp =
            ptr < NM_EUCKR_POINTERS ? nm_euckr_table[ptr] : 0;
        if (cp)
            put_utf8(out, cp);
        else
            put_replacement(out);
    }
}

/* The gb18030 four-byte ranges code point for a pointer: 0 when the
 * pointer is in the gap or past the astral ceiling, otherwise the range
 * run's code point plus the pointer delta. Pointer 7457 carries WHATWG's
 * legacy override (U+E7C7) rather than the codec's U+1E3F. */
static unsigned long gb18030_range_cp(size_t ptr)
{
    if ((ptr > 39419 && ptr < 189000) || ptr > 1237575)
        return 0;
    if (ptr == 7457)
        return 0xE7C7;
    size_t lo = 0, hi = NM_GB18030_RANGE_COUNT;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (nm_gb18030_ranges[mid].pointer <= ptr)
            lo = mid;
        else
            hi = mid;
    }
    return nm_gb18030_ranges[lo].cp +
           (unsigned long)(ptr - nm_gb18030_ranges[lo].pointer);
}

/* gb18030 (the WHATWG algorithm): ASCII as itself, 0x80 is the euro
 * sign, a lead 0x81..0xFE plus a trail indexes the two-byte table, and
 * a digit second byte starts the four-byte form whose pointer indexes
 * the ranges table (the astral plane included). Malformed bytes become
 * U+FFFD; an ASCII byte a broken sequence restored to the queue is
 * handed back to the loop, never swallowed. */
static void decode_gb18030(const char *src, size_t len, NmStrBuf *out)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            put_byte(out, (char)c);
            i++;
            continue;
        }
        if (c == 0x80) {
            put_utf8(out, 0x20AC); /* € */
            i++;
            continue;
        }
        if (c < 0x81 || c > 0xFE) {
            put_replacement(out);
            i++;
            continue;
        }
        if (i + 1 >= len) {
            put_replacement(out); /* lead at EOF */
            break;
        }
        unsigned char b2 = (unsigned char)src[i + 1];
        if (b2 >= 0x30 && b2 <= 0x39) {
            if (i + 2 >= len) {
                put_replacement(out); /* EOF before the third byte */
                break;
            }
            unsigned char b3 = (unsigned char)src[i + 2];
            if (b3 < 0x81 || b3 > 0xFE) {
                /* The second byte is a digit but the third is not a lead:
                 * the second byte and this one go back to the queue. */
                put_replacement(out);
                i += 1;
                continue;
            }
            if (i + 3 >= len) {
                put_replacement(out); /* EOF before the fourth byte */
                break;
            }
            unsigned char b4 = (unsigned char)src[i + 3];
            if (b4 < 0x30 || b4 > 0x39) {
                /* The third byte is valid but the fourth is not a digit:
                 * the second, third and this byte go back to the queue. */
                put_replacement(out);
                i += 1;
                continue;
            }
            size_t ptr =
                ((size_t)(c - 0x81) * 10 + (b2 - 0x30)) * 1260 +
                ((size_t)(b3 - 0x81) * 10 + (b4 - 0x30));
            unsigned long cp = gb18030_range_cp(ptr);
            if (cp)
                put_utf8(out, cp);
            else
                put_replacement(out);
            i += 4;
            continue;
        }
        if ((b2 >= 0x40 && b2 <= 0x7E) || (b2 >= 0x80 && b2 <= 0xFE)) {
            size_t off = b2 < 0x7F ? 0x40 : 0x41;
            size_t ptr = (size_t)(c - 0x81) * 190 + (b2 - off);
            unsigned long cp =
                ptr < NM_GB18030_POINTERS ? nm_gb18030_table[ptr] : 0;
            if (cp)
                put_utf8(out, cp);
            else
                put_replacement(out);
            i += 2;
            continue;
        }
        put_replacement(out);
        if (b2 < 0x80)
            i += 1; /* ASCII second byte restored */
        else
            i += 2;
    }
}

static void decode_utf16(const char *src, size_t len, int be, NmStrBuf *out)
{
    size_t i = 0;
    if (len >= 2) {
        const unsigned char *u = (const unsigned char *)src;
        if (!be && u[0] == 0xFF && u[1] == 0xFE)
            i = 2;
        else if (be && u[0] == 0xFE && u[1] == 0xFF)
            i = 2;
    }
    while (i < len) {
        if (i + 1 >= len) {
            put_replacement(out);
            break;
        }
        const unsigned char *u = (const unsigned char *)(src + i);
        unsigned long w = be ? ((unsigned long)u[0] << 8) | u[1]
                             : (unsigned long)u[0] | ((unsigned long)u[1] << 8);
        if (w >= 0xD800 && w <= 0xDBFF) {
            if (i + 3 < len) {
                const unsigned char *u2 =
                    (const unsigned char *)(src + i + 2);
                unsigned long w2 =
                    be ? ((unsigned long)u2[0] << 8) | u2[1]
                       : (unsigned long)u2[0] | ((unsigned long)u2[1] << 8);
                if (w2 >= 0xDC00 && w2 <= 0xDFFF) {
                    unsigned long cp =
                        0x10000 + ((w - 0xD800) << 10) + (w2 - 0xDC00);
                    put_utf8(out, cp);
                    i += 4;
                    continue;
                }
            }
            put_replacement(out);
            i += 2;
        } else if (w >= 0xDC00 && w <= 0xDFFF) {
            put_replacement(out);
            i += 2;
        } else {
            put_utf8(out, w);
            i += 2;
        }
    }
}

/* The names pages actually send, mapped to the one spelling the decoder
 * and its support predicate compare. Both the WHATWG/IANA aliases and the
 * common abbreviations (Latin-1's `latin1`, Shift_JIS's `sjis`/`cp932`,
 * UTF-8's `utf8`) land here; an unknown label passes through unchanged so
 * the "unsupported" note can quote what the page said. */
static const struct
{
    const char *alias;
    const char *canonical;
} LABEL_ALIASES[] = {
    { "utf8", "utf-8" },
    { "utf-16", "utf-16" },
    { "utf16", "utf-16" },
    { "ucs-2", "utf-16" },
    { "unicode", "utf-16" },
    { "utf-16le", "utf-16le" },
    { "utf16le", "utf-16le" },
    { "ucs-2le", "utf-16le" },
    { "utf-16be", "utf-16be" },
    { "utf16be", "utf-16be" },
    { "windows-1252", "windows-1252" },
    { "windows1252", "windows-1252" },
    { "cp1252", "windows-1252" },
    { "iso-8859-1", "iso-8859-1" },
    { "iso8859-1", "iso-8859-1" },
    { "iso_8859-1", "iso-8859-1" },
    { "iso88591", "iso-8859-1" },
    { "latin1", "iso-8859-1" },
    { "latin-1", "iso-8859-1" },
    { "l1", "iso-8859-1" },
    { "cp819", "iso-8859-1" },
    { "iso-ir-100", "iso-8859-1" },
    { "us-ascii", "us-ascii" },
    { "ascii", "us-ascii" },
    { "ansi_x3.4-1968", "us-ascii" },
    { "shift_jis", "shift_jis" },
    { "shift-jis", "shift_jis" },
    { "sjis", "shift_jis" },
    { "x-sjis", "shift_jis" },
    { "ms932", "shift_jis" },
    { "cp932", "shift_jis" },
    { "windows-31j", "shift_jis" },
    { "csshiftjis", "shift_jis" },
    { "euc-jp", "euc-jp" },
    { "eucjp", "euc-jp" },
    { "x-euc-jp", "euc-jp" },
    { "ujis", "euc-jp" },
    { "cseucpkdfmtjapanese", "euc-jp" },
    { "gb2312", "gb18030" },
    { "gb_2312-80", "gb18030" },
    { "csgb2312", "gb18030" },
    { "chinese", "gb18030" },
    { "gbk", "gb18030" },
    { "x-gbk", "gb18030" },
    { "gb18030", "gb18030" },
    { "big5", "big5" },
    { "big5-hkscs", "big5" },
    { "big5hkscs", "big5" },
    { "cn-big5", "big5" },
    { "csbig5", "big5" },
    { "x-x-big5", "big5" },
    { "euc-kr", "euc-kr" },
    { "euckr", "euc-kr" },
    { "ks_c_5601-1987", "euc-kr" },
    { "ks_c_5601-1989", "euc-kr" },
    { "ksc5601", "euc-kr" },
    { "ksc_5601", "euc-kr" },
    { "korean", "euc-kr" },
    { "csksc56011987", "euc-kr" },
    { "cp949", "euc-kr" },
    { "windows-949", "euc-kr" },
    { "iso-8859-2", "iso-8859-2" },
    { "iso_8859-2", "iso-8859-2" },
    { "iso8859-2", "iso-8859-2" },
    { "latin2", "iso-8859-2" },
    { "latin-2", "iso-8859-2" },
    { "l2", "iso-8859-2" },
    { "iso-8859-5", "iso-8859-5" },
    { "iso_8859-5", "iso-8859-5" },
    { "cyrillic", "iso-8859-5" },
    { "iso-8859-7", "iso-8859-7" },
    { "iso_8859-7", "iso-8859-7" },
    { "greek", "iso-8859-7" },
    { "greek8", "iso-8859-7" },
    { "iso-8859-15", "iso-8859-15" },
    { "iso_8859-15", "iso-8859-15" },
    { "latin9", "iso-8859-15" },
    { "latin-9", "iso-8859-15" },
    { "l9", "iso-8859-15" },
    { "windows-1250", "windows-1250" },
    { "windows1250", "windows-1250" },
    { "cp1250", "windows-1250" },
    { "windows-1251", "windows-1251" },
    { "windows1251", "windows-1251" },
    { "cp1251", "windows-1251" },
    { "windows-1254", "windows-1254" },
    { "windows1254", "windows-1254" },
    { "cp1254", "windows-1254" },
    { "koi8-r", "koi8-r" },
    { "koi8r", "koi8-r" },
    { "koi8", "koi8-r" },
    { "koi8-u", "koi8-u" },
    { "koi8u", "koi8-u" },
};

/* The label's canonical spelling: trimmed, lowercased, aliases resolved,
 * or "utf-8" when it is empty or too long for the buffer (the default).
 * Both the decoder and the support predicate go through here so they
 * cannot disagree about what a label means. */
static void canonical_label(const char *label, char *out, size_t cap)
{
    const char *s = label ? label : "utf-8";
    if (!set_label(out, cap, s, strlen(s)))
        snprintf(out, cap, "utf-8");
    for (size_t i = 0;
         i < sizeof(LABEL_ALIASES) / sizeof(LABEL_ALIASES[0]); i++) {
        if (strcmp(out, LABEL_ALIASES[i].alias) == 0) {
            snprintf(out, cap, "%s", LABEL_ALIASES[i].canonical);
            break;
        }
    }
}

/* The labels nm_charset_decode actually decodes (as opposed to
 * UTF-8-sanitizing the bytes). Takes a canonical label, so the aliases
 * above never reach here. */
static int canonical_supported(const char *lab)
{
    return strcmp(lab, "utf-8") == 0 || strcmp(lab, "utf-16") == 0 ||
           strcmp(lab, "utf-16le") == 0 || strcmp(lab, "utf-16be") == 0 ||
           strcmp(lab, "us-ascii") == 0 || strcmp(lab, "shift_jis") == 0 ||
           strcmp(lab, "euc-jp") == 0 || strcmp(lab, "big5") == 0 ||
           strcmp(lab, "euc-kr") == 0 || strcmp(lab, "gb18030") == 0 ||
           singlebyte_map(lab) != NULL;
}

int nm_charset_supported(const char *label)
{
    char lab[LABEL_MAX];
    canonical_label(label, lab, sizeof(lab));
    return canonical_supported(lab);
}

int nm_charset_decode(const char *src, size_t len, const char *label,
                      NmStrBuf *out)
{
    if (!out)
        return -1;
    nm_strbuf_reset(out);
    if (!src)
        len = 0;
    char lab[LABEL_MAX];
    canonical_label(label, lab, sizeof(lab));

    if (strcmp(lab, "utf-16") == 0) {
        int be = 0;
        if (len >= 2) {
            const unsigned char *u = (const unsigned char *)src;
            if (u[0] == 0xFE && u[1] == 0xFF)
                be = 1;
        }
        decode_utf16(src, len, be, out);
    } else if (strcmp(lab, "utf-16le") == 0) {
        decode_utf16(src, len, 0, out);
    } else if (strcmp(lab, "utf-16be") == 0) {
        decode_utf16(src, len, 1, out);
    } else if (strcmp(lab, "us-ascii") == 0) {
        decode_ascii(src, len, out);
    } else if (strcmp(lab, "shift_jis") == 0) {
        decode_shift_jis(src, len, out);
    } else if (strcmp(lab, "euc-jp") == 0) {
        decode_euc_jp(src, len, out);
    } else if (strcmp(lab, "big5") == 0) {
        decode_big5(src, len, out);
    } else if (strcmp(lab, "euc-kr") == 0) {
        decode_euc_kr(src, len, out);
    } else if (strcmp(lab, "gb18030") == 0) {
        decode_gb18030(src, len, out);
    } else if (singlebyte_map(lab)) {
        decode_singlebyte(singlebyte_map(lab), src, len, out);
    } else {
        /* utf-8 and unknown labels (canonical_supported is the predicate
         * that names them): validate and repair as UTF-8. */
        decode_utf8(src, len, out);
    }
    return nm_strbuf_ok(out) ? 0 : -1;
}
