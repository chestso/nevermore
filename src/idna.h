/* idna.h - a DNS host name to its ASCII (A-label) form.
 *
 * Pure C, no tables: a label that carries a byte >= 0x80 has its ASCII
 * letters lowercased and is punycoded (RFC 3492) behind "xn--"; every
 * other label is copied as given, so an all-ASCII host keeps its case
 * (DNS is case-insensitive and the resolver has always echoed the case
 * the caller wrote). A bracketed IPv6 literal is the caller's to skip,
 * never this module's.
 *
 * What it does NOT do: UTS#46 mapping, Unicode normalization (NFC), or
 * any case folding of non-ASCII letters, bidi or contextual rules. A host
 * written in a form a browser would normalize (decomposed, or with a
 * capital non-ASCII letter) is encoded as written and may not name the
 * same site. That is deliberate: the mapping tables are megabytes of
 * Unicode data this client does not ship.
 */

#ifndef NM_IDNA_H
#define NM_IDNA_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Encode `host[0..len)` into `out` (NUL-terminated within `cap`): each
 * dot-separated label is validated (non-empty, at most 63 bytes after
 * encoding) and the whole name is at most 253 bytes, a single trailing
 * dot excluded and preserved; a label carrying a byte >= 0x80 is
 * punycoded. 0 on success; -1 when the host is not representable —
 * invalid UTF-8, NUL, an empty label, an over-long label or host, or an
 * `out` that cannot hold the result. */
int nm_idna_host(const char *host, size_t len, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* NM_IDNA_H */
