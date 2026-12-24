/* request.h - the shared HTTP request header set and the one-shot
 * exchange engine.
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

#include "json.h"
#include "strbuf.h"
#include "transport.h" /* NmRequestHeader, NmSource */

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

/* ---------------------------------------------------------------- */
/* One-shot HTTP exchange engine                                     */
/* ---------------------------------------------------------------- */

typedef enum
{
    NM_TIMEOUT_NONE = 0, /* transport connect/handshake budgets only */
    NM_TIMEOUT_TOTAL,    /* one deadline from the end of begin through
                          * the last body byte (connect included) */
    NM_TIMEOUT_IDLE      /* silence budget; armed on the wire, reset on
                          * every progress event */
} NmTimeoutMode;

typedef enum
{
    NM_BODY_CAP_FAIL = 0, /* more bytes than body_max -> error */
    NM_BODY_CAP_TRUNCATE  /* keep body_max bytes, set truncated */
} NmBodyCapMode;

typedef enum
{
    NM_XERR_NONE = 0,
    NM_XERR_BAD_URL,
    NM_XERR_TIMEOUT,
    NM_XERR_OOM,
    NM_XERR_BODY_LIMIT,
    NM_XERR_TOO_MANY_REDIRECTS,
    NM_XERR_BAD_REDIRECT,
    NM_XERR_OTHER
} NmExchangeError;

typedef struct NmExchangeOpts
{
    const char *method;   /* "GET", "POST", ... */
    const char *base_url; /* split for host/port/TLS; its path ignored */
    const char *path;     /* request target; NULL = the split's own path,
                           * empty -> "/" */
    const NmRequestHeader *headers;
    size_t n_headers;
    const char *body; /* serialized at begin; may be freed after */
    size_t body_len;
    size_t body_max; /* 0 = uncapped */
    NmBodyCapMode cap_mode;
    NmTimeoutMode timeout_mode;
    int timeout_ms; /* > 0 when timeout_mode != NONE */
    unsigned connect_policy;
    int pooled;         /* 1 = acquire/release; 0 = dial/close */
    NmStrBuf *body_out; /* optional caller-owned sink (reset at begin) */
    int tap_response;   /* 1 = record the completed body via the wire tap */
    /* Follow 301/302/303/307/308 responses carrying Location, up to this
     * many hops (0 = never follow: a 3xx is an ordinary response). Only
     * GET/HEAD with an empty body are supported; a non-GET request with
     * redirects enabled is refused at begin. Cross-origin hops drop
     * headers marked secret. */
    int max_redirects;
} NmExchangeOpts;

typedef struct NmExchange NmExchange;

/* Open the connection (non-blocking) and queue the request. NULL on an
 * immediate failure with a reason in `err` (invalid URL, connect or
 * queue refusal, OOM). The caller drives step / source / wait_ms. */
NmExchange *nm_exchange_begin(const NmExchangeOpts *opts, char *err,
                              size_t err_cap);

/* One non-blocking step. PENDING = wait on the source / deadline; OK =
 * a complete response (status/headers/body available); ERR = the
 * failure reason is on the exchange (nm_exchange_error/_detail). */
NmFetchStatus nm_exchange_step(NmExchange *x);

/* What to wait on, or {-1} when there is nothing to wait for. */
NmSource nm_exchange_source(const NmExchange *x);

/* Milliseconds until a step is due with no source ready, or -1. */
int nm_exchange_wait_ms(const NmExchange *x);

/* Response facts, valid from the terminal step until end: status (0
 * when none arrived), body (borrowed; see body_out/owning buffer),
 * truncation flag and the snapshotted headers. */
int nm_exchange_status(const NmExchange *x);
const NmStrBuf *nm_exchange_body(const NmExchange *x);
int nm_exchange_body_truncated(const NmExchange *x);
const char *nm_exchange_header(const NmExchange *x, const char *name);
/* The current absolute URL: the caller's base_url when `path` was NULL,
 * otherwise origin + target path; updated on every followed redirect. */
const char *nm_exchange_final_url(const NmExchange *x);

/* The terminal failure's code and human-readable reason. */
NmExchangeError nm_exchange_error(const NmExchange *x);
const char *nm_exchange_error_detail(const NmExchange *x);

/* Release the connection (if still open) and free the exchange. The
 * body_out buffer belongs to the caller; an internal body is freed. */
void nm_exchange_end(NmExchange *x);

/* ---------------------------------------------------------------- */
/* Async one-shot JSON fetch (the catalog seam's engine)             */
/* ---------------------------------------------------------------- */

/* The fetch reports the SAME three states the provider catalog seam
 * does (NmFetchStatus): the fetch is that seam's engine, and one
 * vocabulary keeps step loops uniform. PENDING is not an error: step
 * again when nm_fetch_source says the socket/deadline is ready. */

typedef struct NmFetchStream NmFetchStream;

/* Open the connection (non-blocking) and queue the request; NULL when
 * the base URL is unusable, the connect could not start, or on OOM.
 * `auth_header` is a printf format with one %s, or NULL. */
NmFetchStream *nm_fetch_begin(const char *base_url, const char *method,
                              const char *path, const char *auth_header,
                              const char *api_key,
                              const NmRequestHeader *extra, size_t n_extra,
                              const char *body);

/* The catalog DOCUMENT fetch: a big JSON document of which only a few
 * top-level members are wanted (the model catalog document: 5.9 MB,
 * 230 providers, two of them ours).
 *
 *  - `keep` names the members worth BUILDING; the rest of the document
 *    is scanned and dropped, so the tree is the wanted members and not
 *    the whole document. The names are copied: the caller's array need
 *    not outlive the fetch.
 *  - `max_body` is the response body cap in bytes (0 = the 4 MiB
 *    default). The document is bigger than the default and grows with
 *    every provider it lists, so the cap is the caller's — a backstop
 *    against a runaway peer, not a budget.
 *
 * The request is tokenless and carries no provider headers: the
 * document is public and belongs to another vendor. */
NmFetchStream *nm_fetch_begin_document(const char *base_url, const char *path,
                                       const char *const *keep,
                                       size_t n_keep, size_t max_body);

/* One non-blocking pump: connect -> send -> read head+body -> parse. */
NmFetchStatus nm_fetch_step(NmFetchStream *f);

/* What to wait on (handle + interest), or {-1} when nothing is open. */
NmSource nm_fetch_source(NmFetchStream *f);

/* The fetch's deadline seam: milliseconds until it wants a step with no
 * fd ready — the transport's connect/handshake budget while those
 * phases run, then the response's own inactivity budget — or -1 when
 * it is purely interest-driven (or finished). 0 means a deadline is
 * spent: the next step fails the fetch. */
int nm_fetch_wait_ms(const NmFetchStream *f);

/* Transfer the parsed document out (NM_FETCH_OK only; NULL otherwise).
 * The caller owns it: nm_json_free when done. */
NmJson *nm_fetch_take(NmFetchStream *f);

/* Close the connection and free everything (cancel any time). */
void nm_fetch_end(NmFetchStream *f);

/* HTTP status code of the response (0 if not yet received or error). */
int nm_fetch_http_status(const NmFetchStream *f);

/* Header value from the response (NULL if absent or not yet received). */
const char *nm_fetch_header(const NmFetchStream *f, const char *name);

#ifdef __cplusplus
}
#endif

#endif /* NM_REQUEST_H */
