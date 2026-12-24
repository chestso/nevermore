/* charset.h - HTTP text charset resolution and UTF-8 normalization.
 *
 * Pure C, no platform includes: web_fetch's decoder uses this to turn a
 * response body into valid UTF-8 before the HTML converter or the
 * pass-through text copy sees it. The HTML converter stays UTF-8-only.
 *
 * Precedence for a body: a UTF-8/UTF-16 BOM beats the Content-Type
 * charset, which beats the markup's own declaration (first 1024 bytes) —
 * an XML `<?xml encoding=…?>` for an XML type, an HTML <meta> for HTML —
 * which beats the UTF-8 default. Labels are
 * lowercased, trimmed and alias-resolved (utf8, latin1/cp1252, sjis/
 * cp932, ucs-2, …) before anything reads them. Supported labels:
 * utf-8, utf-16 (LE/BE), us-ascii, shift_jis (Windows-932 pair table),
 * euc-jp (JIS X 0208/0212 pair tables), big5 (HKSCS included),
 * euc-kr (the Unified Hangul Code superset), gb18030 (two-byte table and
 * four-byte ranges, astral plane included),
 * and the single-byte tables (charset_tables.h): windows-1252,
 * windows-1250/1251/1254, the iso-8859-2/5/7/15 family and
 * koi8-r/koi8-u — iso-8859-1 decodes as windows-1252 (the HTML C1
 * mapping). Unknown labels fall
 * back to UTF-8 sanitization (nm_charset_supported tells a caller when
 * that happened so it can say so); output is always valid UTF-8,
 * malformed input becoming U+FFFD (the json.c maximal-subpart rule).
 */

#ifndef NM_CHARSET_H
#define NM_CHARSET_H

#include <stddef.h>

#include "strbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 + lowercased label if the HTML body starts with a BOM whose charset
 * is recognized (utf-8, utf-16le, utf-16be); 0 otherwise. */
int nm_charset_bom(const char *body, size_t len, char *out, size_t cap);

/* 1 + lowercased label when Content-Type carries a charset parameter
 * (case-insensitive name, optional whitespace, quoted or bare value);
 * 0 when absent or empty. */
int nm_charset_from_content_type(const char *ct, char *out, size_t cap);

/* 1 + lowercased label from <meta charset=...> or
 * <meta http-equiv="content-type" content="...; charset=..."> within
 * the first 1024 bytes; 0 when none. */
int nm_charset_sniff_html(const char *body, size_t len, char *out,
                          size_t cap);

/* 1 + lowercased label from an XML declaration's encoding pseudo-
 * attribute (`<?xml version="1.0" encoding="Shift_JIS"?>`) within the
 * first 1024 bytes; 0 when there is no declaration or it names no
 * encoding. */
int nm_charset_sniff_xml(const char *body, size_t len, char *out,
                         size_t cap);

/* Resolve the body's label by the precedence above and write it to out
 * (always non-empty; "utf-8" when nothing declares another). is_html
 * enables the <meta> sniff; is_xml the XML declaration — the caller knows
 * its media type, so a text/html page is never decoded by a stray
 * declaration and an XML body never by a stray <meta>. */
void nm_charset_for_body(const char *ct, int is_html, int is_xml,
                         const char *body, size_t len, char *out, size_t cap);

/* Decode src[0..len) to UTF-8 in out (reset; NUL-terminated). utf-8
 * strips a UTF-8 BOM and validates; utf-16/le/be decode UTF-16 (strip a
 * matching BOM, unpaired surrogates -> U+FFFD); windows-1252 and
 * iso-8859-1 expand single bytes; us-ascii replaces high bytes; unknown
 * labels are UTF-8-sanitized. Returns 0, or -1 on strbuf OOM. */
int nm_charset_decode(const char *src, size_t len, const char *label,
                      NmStrBuf *out);

/* 1 when nm_charset_decode speaks the label's charset (after the same
 * lowercase/trim normalization, and 1 for a NULL/empty label — the
 * utf-8 default), 0 when the decoder would fall back to UTF-8
 * sanitization. The caller that wants to tell a reader "this page
 * declared something I cannot read" asks this, so the two answer
 * together. */
int nm_charset_supported(const char *label);

#ifdef __cplusplus
}
#endif

#endif /* NM_CHARSET_H */
