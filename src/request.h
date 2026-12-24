/* request.h - the shared HTTP request header set (and, in later growth,
 * the one-shot exchange engine).
 *
 * One builder shapes every request header set in nevermore: chat
 * requests, catalog/credit fetches and the web tools all come through
 * nm_request_headers_build, so the wire spelling cannot drift between
 * them. Header order is fixed:
 *
 *   Content-Type (only for JSON bodies)
 *   Authorization (only when a format + non-empty key are supplied)
 *   provider/caller extras, in array order
 *   User-Agent LAST (NM_USER_AGENT unless the caller names one)
 *
 * Accept-Encoding is transport-owned (nm_socket_request_queue adds it
 * unconditionally, beside Host) and never belongs in this set. The
 * Authorization value is sized exactly from the format and the key (a
 * long key is never truncated) and marked secret here, at the
 * construction site, so the wire recorder redacts it. Extras keep their
 * own secret marker; empty values are skipped, never sent empty.
 */

#ifndef NM_REQUEST_H
#define NM_REQUEST_H

#include <stddef.h>

#include "transport.h" /* NmRequestHeader */

#ifdef __cplusplus
extern "C" {
#endif

/* Provider-supplied extra request headers on top of the fixed set.
 * A pair with name == NULL, or value == NULL/empty, is SKIPPED, never
 * sent empty. `n_extra` above the cap is a programming error and is
 * clamped defensively (no allocation). */
#define NM_EXTRA_HEADERS_MAX 4u

/* Content-Type + Authorization + extras + User-Agent. */
#define NM_REQUEST_HEADERS_MAX (3u + NM_EXTRA_HEADERS_MAX)

/* The three-state async result vocabulary shared by the one-shot
 * fetch/exchange engine and the provider catalog seam. PENDING is not
 * an error: step again when the source/deadline says to. */
typedef enum
{
    NM_FETCH_PENDING = 0,
    NM_FETCH_OK,
    NM_FETCH_ERR
} NmFetchStatus;

/* One built request-header set. The auth value is heap-owned (freed by
 * nm_request_headers_free); every other value is borrowed from the
 * caller's options. */
typedef struct NmRequestHeaders
{
    NmRequestHeader hdrs[NM_REQUEST_HEADERS_MAX];
    size_t n;
    char *auth; /* owned formatted value; NULL when keyless */
} NmRequestHeaders;

typedef struct NmRequestHeaderOpts
{
    int json_content_type;        /* send Content-Type: application/json */
    const char *auth_header;      /* printf format with one %s, or NULL */
    const char *api_key;          /* NULL/empty = no Authorization header */
    const NmRequestHeader *extra; /* borrowed; may be NULL */
    size_t n_extra;
    const char *user_agent; /* NULL = NM_USER_AGENT */
} NmRequestHeaderOpts;

/* Build the set in `hs` (overwritten). 0 on success, -1 on OOM. */
int nm_request_headers_build(NmRequestHeaders *hs,
                             const NmRequestHeaderOpts *opts);

/* Release the owned auth value; the struct is left zeroed. */
void nm_request_headers_free(NmRequestHeaders *hs);

#ifdef __cplusplus
}
#endif

#endif /* NM_REQUEST_H */
