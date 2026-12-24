/* httpget.h - one bounded HTTP GET from a tool worker.
 *
 * The worker-facing policy wrapper over the shared one-shot exchange
 * engine (request.h): web_search and web_fetch both need a plain GET
 * driven synchronously (nm_drive_run) with ONE total deadline covering
 * connect, TLS handshake, send, response head and body, and a cap on how
 * many body bytes are kept. The worker process may block in
 * nm_drive_run; no single wait inside it is unbounded.
 *
 * Memory: the body lives in the caller's NmStrBuf and is reset — capacity
 * kept — at entry, so a redirect chain reuses one allocation. Only one
 * connection is open at a time and it is closed on every path.
 *
 * This is not the provider wire client: no keep-alive pool, no auth
 * headers, no SSE, GET only. A future tool that needs another method can
 * widen this seam (one opts field), never fork it.
 */

#ifndef NM_HTTPGET_H
#define NM_HTTPGET_H

#include <stddef.h>

#include "strbuf.h"
#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    NM_HTTPGET_OK = 0,  /* the server answered; status/body/content_type
                         * /location are filled */
    NM_HTTPGET_TIMEOUT, /* the total deadline ran out */
    NM_HTTPGET_FAILED,  /* connect, TLS, queue, send or read failed */
    NM_HTTPGET_BAD_URL, /* the URL did not split into host/port/TLS */
    NM_HTTPGET_OOM      /* the body buffer could not grow */
} NmHttpGetStatus;

typedef struct NmHttpGetOpts
{
    const NmRequestHeader *headers; /* extra request headers (UA, Accept) */
    size_t n_headers;
    /* Response-body byte cap: the kept prefix never exceeds it; a body
     * with more bytes sets body_truncated (the read stops at cap + one
     * byte, so a body of exactly cap is not falsely marked). 0 = no cap. */
    size_t body_max;
    /* Total deadline for this exchange, in ms (> 0). */
    int timeout_ms;
    /* Transport connect policy bits (NM_CONNECT_POLICY_* in transport.h);
     * 0 = unrestricted. Applied on every redirect hop because the
     * exchange engine re-applies it when it re-dials. */
    unsigned connect_policy;
    /* Follow 301/302/303/307/308 responses carrying Location, up to this
     * many hops (0 = none: a 3xx is returned as the response). GET only;
     * cross-origin hops drop secret-marked headers. */
    int max_redirects;
} NmHttpGetOpts;

typedef struct NmHttpGetResult
{
    int status;                                  /* HTTP status code (0 when none arrived) */
    NmStrBuf body;                               /* NUL-terminated body bytes, heap-owned */
    int body_truncated;                          /* 1 = bytes past body_max were discarded */
    char content_type[128];                      /* raw Content-Type, copied before close */
    char location[NM_RESPONSE_HEADER_VALUE_MAX]; /* Location header, "" if
                                                  * absent */
    NmStrBuf final_url;                          /* absolute URL after
                                                  * redirects (empty on
                                                  * failure), heap-owned */
    char detail[NM_ERR_DETAIL_MAX];              /* failure reason (always set when
                                                  * nm_httpget_run returns != OK) */
} NmHttpGetResult;

/* Blocking (nm_drive_run): connect, send GET, read the body. The result's
 * body is reset at entry (capacity retained); the other fields are
 * overwritten. Call nm_httpget_result_free once when done with it.
 * `url` must be an absolute http(s) URL whose authority/port/TLS split
 * nm_url_split accepts; an empty path is sent as "/". */
NmHttpGetStatus nm_httpget_run(const char *url, const NmHttpGetOpts *opts,
                               NmHttpGetResult *res);

/* Release the result's body; the struct is left zeroed for re-init. */
void nm_httpget_result_free(NmHttpGetResult *res);

#ifdef __cplusplus
}
#endif

#endif /* NM_HTTPGET_H */
