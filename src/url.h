/* url.h - the pure http(s) reference resolver.
 *
 * One job: turn a reference (a redirect `Location`, an HTML `href`/`src`,
 * or the model's initial URL) into one absolute http(s) URL in a caller
 * buffer. Absolute http(s), scheme-relative ("//host/..."), root-relative
 * ("/path"), query-only ("?q=1"), path-relative and fragment-only
 * references are all resolved against the base; dot segments are removed,
 * the fragment is dropped, and an empty path becomes "/". An IRI resolves
 * to an ASCII URI: a non-ASCII host becomes its A-labels (idna.h) and a
 * non-ASCII path or query byte is percent-encoded, so every URL returned
 * here can ride a request line as it stands. Credentials ("user@host"),
 * non-http(s) schemes, bytes that cannot ride an HTTP request line
 * (controls, space) and a host that cannot be encoded are refused.
 *
 * Pure C, no regex: the authority/port/TLS split stays nm_openai_split_url's
 * (the ONE authority parser); this module only resolves references and
 * normalizes the request target.
 */

#ifndef NM_URL_H
#define NM_URL_H

#include "strbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Resolve `ref` against `base` (NULL = ref must itself be absolute),
 * resetting `out` and appending the absolute http(s) URL (NUL-terminated).
 * 0 on success; -1 when the reference is not a representable http(s) URL
 * (the output is reset and empty on failure). */
int nm_url_resolve(const char *base, const char *ref, NmStrBuf *out);

#ifdef __cplusplus
}
#endif

#endif /* NM_URL_H */
