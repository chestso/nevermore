/* url.h - the pure http(s) URL module: authority split + reference resolver.
 *
 * One authority parser for every caller (chat/fetch endpoints, the web
 * tools, the pool key), one path-prefix helper, one reference resolver:
 *
 *  - nm_url_split splits "http(s)://host[:port][/path]" into host, port,
 *    transport mode and the borrowed request target. Bracketed IPv6
 *    literals are accepted, the port is strict, and a non-ASCII host is
 *    returned as its A-labels.
 *  - nm_url_resolve turns a reference (a redirect `Location`, an HTML
 *    `href`/`src`, or the model's initial URL) into one absolute http(s)
 *    URL in a caller buffer. Absolute http(s), scheme-relative
 *    ("//host/..."), root-relative ("/path"), query-only ("?q=1"),
 *    path-relative and fragment-only references are all resolved against
 *    the base; dot segments are removed, the fragment is dropped, and an
 *    empty path becomes "/". An IRI resolves to an ASCII URI: a non-ASCII
 *    host becomes its A-labels (idna.h) and a non-ASCII path or query
 *    byte is percent-encoded, so every URL returned here can ride a
 *    request line as it stands. Credentials ("user@host"), non-http(s)
 *    schemes, bytes that cannot ride an HTTP request line (controls,
 *    space) and a host that cannot be encoded are refused.
 *
 * Pure C, no regex.
 */

#ifndef NM_URL_H
#define NM_URL_H

#include <stddef.h>

#include "strbuf.h"
#include "transport.h" /* NmTransportMode (enum only: no transport symbols) */

#ifdef __cplusplus
extern "C" {
#endif

/* Split "http(s)://host[:port][/path]" into host/port/mode, and — when
 * `path` is non-NULL — the path as a BORROWED pointer into `url` (the
 * part after the authority; "" when the URL carries none; the caller
 * keeps `url` alive as long as it reads the path). The port is strict
 * (digits only, <= 65535, ending at '/' or the string end); bracketed
 * IPv6 literals are accepted; a non-ASCII host is written as its
 * A-labels. 0 on success, -1 malformed. This is the ONE authority parser:
 * every caller (chat, fetch, web tools) splits here so the pool key
 * cannot learn a second opinion. */
int nm_url_split(const char *url, char *host, size_t host_cap, int *port,
                 NmTransportMode *mode, const char **path);

/* Borrowed pointer to the path/query part of `url` (the first '/' after
 * the authority, or "" when none). For a base URL this is the prefix the
 * endpoint path appends to ("" or "/v1"). The caller keeps `url` alive. */
const char *nm_url_path_prefix(const char *url);

/* 1 when `url` carries an http:// or https:// scheme (case-insensitive). */
int nm_url_http_scheme(const char *url);

/* Resolve `ref` against `base` (NULL = ref must itself be absolute),
 * resetting `out` and appending the absolute http(s) URL (NUL-terminated).
 * 0 on success; -1 when the reference is not a representable http(s) URL
 * (the output is reset and empty on failure). */
int nm_url_resolve(const char *base, const char *ref, NmStrBuf *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_URL_H */
