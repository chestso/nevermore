/* request.c - the shared HTTP request header set and the one-shot
 * HTTP exchange engine (see request.h). */

#include "request.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"              /* deadlines: nm_monotonic_seconds, nm_until_ms */
#include "identity.h"           /* NM_USER_AGENT: the one identity string */
#include "transport_internal.h" /* nm_response_headers_copy */
#include "url.h"                /* nm_url_split: the ONE URL parser */

/* The composed length of a format whose only substitution is %s (the
 * auth value is the only format in play). */
static size_t fmt_sub_len(const char *fmt, const char *s)
{
    size_t n = 0;
    for (const char *p = fmt; *p; p++) {
        if (p[0] == '%' && p[1] == 's') {
            n += strlen(s);
            p++;
        } else {
            n++;
        }
    }
    return n;
}

/* Append provider extra headers to the array, in order. Skips name ==
 * NULL and value == NULL/empty (the contract: empty is not sent).
 * Clamps n_extra at NM_EXTRA_HEADERS_MAX (a programming error, not a
 * runtime condition: no allocation). */
static void append_extra_headers(NmRequestHeader *hdrs, size_t *nh,
                                 const NmRequestHeader *extra, size_t n_extra)
{
    if (!extra)
        return;
    if (n_extra > NM_EXTRA_HEADERS_MAX)
        n_extra = NM_EXTRA_HEADERS_MAX;
    for (size_t i = 0; i < n_extra; i++) {
        if (!extra[i].name || !extra[i].value || !*extra[i].value)
            continue;
        hdrs[*nh].name = extra[i].name;
        hdrs[*nh].value = extra[i].value;
        hdrs[*nh].secret = extra[i].secret;
        (*nh)++;
    }
}

int nm_request_headers_build(NmRequestHeaders *hs,
                             const NmRequestHeaderOpts *opts)
{
    if (!hs || !opts)
        return -1;
    hs->n = 0;
    hs->auth = NULL;
    if (opts->json_content_type) {
        hs->hdrs[hs->n].name = "Content-Type";
        hs->hdrs[hs->n].value = "application/json";
        hs->hdrs[hs->n].secret = 0;
        hs->n++;
    }
    if (opts->auth_header && opts->api_key && *opts->api_key) {
        size_t need = fmt_sub_len(opts->auth_header, opts->api_key);
        char *auth = malloc(need + 1);
        if (!auth)
            return -1;
        /* Exact size: the format cannot truncate. */
        snprintf(auth, need + 1, opts->auth_header, opts->api_key);
        hs->auth = auth;
        hs->hdrs[hs->n].name = "Authorization";
        hs->hdrs[hs->n].value = auth;
        hs->hdrs[hs->n].secret = 1;
        hs->n++;
    }
    append_extra_headers(hs->hdrs, &hs->n, opts->extra, opts->n_extra);
    hs->hdrs[hs->n].name = "User-Agent";
    hs->hdrs[hs->n].value =
        opts->user_agent ? opts->user_agent : NM_USER_AGENT;
    hs->hdrs[hs->n].secret = 0;
    hs->n++;
    return 0;
}

void nm_request_headers_free(NmRequestHeaders *hs)
{
    if (!hs)
        return;
    free(hs->auth);
    memset(hs, 0, sizeof(*hs));
}

/* ---------------------------------------------------------------- */
/* One-shot HTTP exchange engine                                     */
/* ---------------------------------------------------------------- */

/* A catalog is a document, not a stream: one bounded body buffer. */
#define NM_FETCH_BODY_MAX (4u * 1024u * 1024u)
/* Per-request INACTIVITY bound (the old recv timeout's role): a peer
 * that answers the connection and then goes SILENT fails this request
 * instead of stalling its caller. Per request, not per fetch — ollama's
 * catalog is one GET plus one POST per model, and each of those is
 * entitled to its own budget.
 *
 * It bounds the exchange, not the connection: the clock starts when the
 * request goes on the wire and also covers a send phase that makes no
 * progress (a peer whose window is closed). The connect walk and the TLS
 * handshake that precede it have their own budgets (the per-address
 * `connect_timeout`, the `handshake_timeout`).
 *
 * It is an INACTIVITY budget, not a total one — the same rule the chat
 * stream's `timeout` follows ("a stream that keeps producing deltas is
 * never cut"). The window is the silence budget, sized for the slowest
 * observed peer (the ollama cloud answers /api/show with ~1.1 s of think
 * time before its first byte). */
#define NM_FETCH_IDLE_TIMEOUT_MS 5000

struct NmExchange
{
    NmConnection *conn;
    NmStrBuf own_body;
    NmStrBuf *body;  /* own_body, or the caller's body_out sink */
    size_t body_max; /* 0 = uncapped */
    NmBodyCapMode cap_mode;
    NmTimeoutMode timeout_mode;
    int timeout_ms;
    int pooled;
    unsigned connect_policy;
    int tap_response;
    double deadline; /* monotonic seconds; 0 = none armed yet */
    int sent;        /* the request reached the wire (the send phase
                      * completed at least once) */
    int terminal;
    int ok;
    int body_truncated;
    int http_status;
    NmResponseHeader hdrs[NM_RESPONSE_HEADERS_MAX];
    size_t n_hdrs;
    NmExchangeError err;
    char err_detail[NM_ERR_DETAIL_MAX];

    /* Redirect state (max_redirects > 0 only): owned copies of the
     * method/request headers/path so hops can re-queue them; the current
     * absolute URL and target are updated per hop. */
    char method[16];
    char *path;
    NmRequestHeader *req_hdrs;
    char **req_hdr_names;
    char **req_hdr_values;
    size_t n_req_hdrs;
    NmStrBuf cur_url;
    char host[256];
    int port;
    NmTransportMode mode;
    int max_redirects;
    int redirects;
    int head_done;
};

/* Case-insensitive header-name match over the response snapshot. */
static int hdr_name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return *a == *b;
}

/* Snapshot the response facts then hand the connection back: the pool
 * shelves it when the exchange was reusable and the accessors keep
 * serving from the snapshot once it is gone. */
static void x_release(NmExchange *x)
{
    if (!x || !x->conn)
        return;
    const NmResponse *resp = nm_response(x->conn);
    x->http_status = resp ? resp->status : 0;
    x->n_hdrs = nm_response_headers_copy(x->conn, x->hdrs,
                                         NM_RESPONSE_HEADERS_MAX);
    if (x->pooled)
        nm_connection_release(x->conn);
    else
        nm_connection_close(x->conn);
    x->conn = NULL;
}

static void x_fail(NmExchange *x, NmExchangeError code, const char *detail)
{
    x->terminal = 1;
    x->ok = 0;
    x->err = code;
    snprintf(x->err_detail, sizeof(x->err_detail), "%s",
             detail && *detail ? detail : "request failed");
    x_release(x);
}

static void x_fail_timeout(NmExchange *x)
{
    char msg[64];
    snprintf(msg, sizeof(msg), "request timed out after %d ms",
             x->timeout_ms);
    x_fail(x, NM_XERR_TIMEOUT, msg);
}

static void x_fail_conn(NmExchange *x, const char *fallback)
{
    const char *err = nm_connection_last_error(x->conn);
    x_fail(x, NM_XERR_OTHER, err && *err ? err : fallback);
}

/* Owned copies of the request headers: the engine may re-queue them on
 * a redirect after the caller has freed its set. */
static int x_copy_headers(NmExchange *x, const NmRequestHeader *src,
                          size_t n)
{
    if (!src || n == 0)
        return 0;
    x->req_hdrs = calloc(n, sizeof(*x->req_hdrs));
    x->req_hdr_names = calloc(n, sizeof(char *));
    x->req_hdr_values = calloc(n, sizeof(char *));
    if (!x->req_hdrs || !x->req_hdr_names || !x->req_hdr_values)
        return -1;
    x->n_req_hdrs = n;
    for (size_t i = 0; i < n; i++) {
        x->req_hdr_names[i] = strdup(src[i].name ? src[i].name : "");
        x->req_hdr_values[i] = strdup(src[i].value ? src[i].value : "");
        if (!x->req_hdr_names[i] || !x->req_hdr_values[i])
            return -1;
        x->req_hdrs[i].name = x->req_hdr_names[i];
        x->req_hdrs[i].value = x->req_hdr_values[i];
        x->req_hdrs[i].secret = src[i].secret;
    }
    return 0;
}

static void x_free(NmExchange *x)
{
    if (!x)
        return;
    if (x->conn) {
        if (x->pooled)
            nm_connection_release(x->conn);
        else
            nm_connection_close(x->conn);
        x->conn = NULL;
    }
    for (size_t i = 0; i < x->n_req_hdrs; i++) {
        free(x->req_hdr_names[i]);
        free(x->req_hdr_values[i]);
    }
    free(x->req_hdrs);
    free(x->req_hdr_names);
    free(x->req_hdr_values);
    free(x->path);
    nm_strbuf_free(&x->cur_url);
    nm_strbuf_free(&x->own_body);
    free(x);
}

static void x_set_err(char *err, size_t cap, const char *msg)
{
    if (err && cap)
        snprintf(err, cap, "%s", msg);
}

/* The initial absolute URL: the caller's base_url when `path` was NULL
 * (a full-URL caller like httpget), otherwise origin + target path. */
static int x_build_initial_url(NmExchange *x, const NmExchangeOpts *opts,
                               const char *path)
{
    if (!opts->path) {
        nm_strbuf_puts(&x->cur_url, opts->base_url);
        return nm_strbuf_ok(&x->cur_url) ? 0 : -1;
    }
    nm_strbuf_puts(&x->cur_url,
                   x->mode == NM_TRANSPORT_TLS ? "https://" : "http://");
    if (strchr(x->host, ':')) {
        nm_strbuf_putc(&x->cur_url, '[');
        nm_strbuf_puts(&x->cur_url, x->host);
        nm_strbuf_putc(&x->cur_url, ']');
    } else {
        nm_strbuf_puts(&x->cur_url, x->host);
    }
    if ((x->mode == NM_TRANSPORT_PLAIN && x->port != 80) ||
        (x->mode == NM_TRANSPORT_TLS && x->port != 443)) {
        char pb[16];
        snprintf(pb, sizeof(pb), ":%d", x->port);
        nm_strbuf_puts(&x->cur_url, pb);
    }
    nm_strbuf_puts(&x->cur_url, path);
    return nm_strbuf_ok(&x->cur_url) ? 0 : -1;
}

NmExchange *nm_exchange_begin(const NmExchangeOpts *opts, char *err,
                              size_t err_cap)
{
    if (err && err_cap)
        err[0] = '\0';
    if (!opts || !opts->method || !*opts->method || !opts->base_url ||
        !*opts->base_url) {
        x_set_err(err, err_cap, "invalid request");
        return NULL;
    }
    if (opts->max_redirects > 0) {
        if ((strcmp(opts->method, "GET") != 0 &&
             strcmp(opts->method, "HEAD") != 0) ||
            (opts->body && opts->body_len > 0)) {
            x_set_err(err, err_cap, "redirects require GET or HEAD");
            return NULL;
        }
    }
    if (opts->timeout_mode != NM_TIMEOUT_NONE && opts->timeout_ms <= 0) {
        x_set_err(err, err_cap, "invalid timeout");
        return NULL;
    }
    char host[256];
    int port;
    NmTransportMode mode;
    const char *path = NULL;
    if (nm_url_split(opts->base_url, host, sizeof(host), &port, &mode,
                     &path) != 0) {
        x_set_err(err, err_cap, "invalid URL");
        return NULL;
    }
    if (opts->path)
        path = opts->path;
    if (!path || !*path)
        path = "/";

    NmConnectInfo ci;
    NmConnection *conn =
        opts->pooled
            ? nm_connection_acquire(host, port, mode, opts->connect_policy,
                                    &ci)
            : nm_connect_async_policy(host, port, mode,
                                      opts->connect_policy, &ci);
    if (!conn) {
        x_set_err(err, err_cap,
                  ci.detail[0] ? ci.detail : "connect failed");
        return NULL;
    }

    NmExchange *x = calloc(1, sizeof(*x));
    if (!x) {
        if (opts->pooled)
            nm_connection_release(conn);
        else
            nm_connection_close(conn);
        x_set_err(err, err_cap, "out of memory");
        return NULL;
    }
    x->conn = conn;
    x->pooled = opts->pooled;
    x->connect_policy = opts->connect_policy;
    x->body_max = opts->body_max;
    x->cap_mode = opts->cap_mode;
    x->timeout_mode = opts->timeout_mode;
    x->timeout_ms = opts->timeout_ms;
    x->tap_response = opts->tap_response;
    x->max_redirects = opts->max_redirects;
    x->body = opts->body_out ? opts->body_out : &x->own_body;
    nm_strbuf_reset(x->body);

    if (strlen(opts->method) >= sizeof(x->method)) {
        x_set_err(err, err_cap, "invalid method");
        x_free(x);
        return NULL;
    }
    memcpy(x->method, opts->method, strlen(opts->method) + 1);
    snprintf(x->host, sizeof(x->host), "%s", host);
    x->port = port;
    x->mode = mode;
    x->path = strdup(path);
    if (!x->path || x_copy_headers(x, opts->headers, opts->n_headers) != 0 ||
        x_build_initial_url(x, opts, path) != 0) {
        x_set_err(err, err_cap, "out of memory");
        x_free(x);
        return NULL;
    }

    NmTransportStatus rs =
        nm_request_queue(conn, x->method, x->path, x->req_hdrs,
                         x->n_req_hdrs, opts->body, opts->body_len);
    if (rs != NM_TRANSPORT_OK && rs != NM_TRANSPORT_PENDING) {
        const char *detail = nm_connection_last_error(conn);
        x_set_err(err, err_cap,
                  detail && *detail ? detail : "request failed");
        x_free(x);
        return NULL;
    }
    /* The total deadline starts after connect initiation and queue —
     * the same point the tool GET armed it — so it bounds the connect
     * walk, handshake, send, head and body (and every redirect hop). */
    if (x->timeout_mode == NM_TIMEOUT_TOTAL)
        x->deadline =
            nm_monotonic_seconds() + (double)x->timeout_ms / 1000.0;
    return x;
}

NmFetchStatus nm_exchange_step(NmExchange *x)
{
    if (!x)
        return NM_FETCH_ERR;
    if (x->terminal)
        return x->ok ? NM_FETCH_OK : NM_FETCH_ERR;

    if (x->timeout_mode == NM_TIMEOUT_TOTAL &&
        nm_monotonic_seconds() >= x->deadline) {
        x_fail_timeout(x);
        return NM_FETCH_ERR;
    }

    /* One connection step every step: CONNECTING/HANDSHAKE/SENDING
     * progress, and a redial started by a failed body read resumes
     * here; in READING the step is a no-op. */
    NmTransportStatus ts = nm_connection_step(x->conn);
    if (ts == NM_TRANSPORT_PENDING) {
        if (x->timeout_mode == NM_TIMEOUT_IDLE &&
            nm_connection_phase(x->conn) == NM_CONN_SENDING) {
            double now = nm_monotonic_seconds();
            if (x->deadline > 0 && now >= x->deadline) {
                nm_wire_tap_error(x->conn, "fetch",
                                  "the send window expired (no progress "
                                  "for the whole window)");
                x_fail_timeout(x);
                return NM_FETCH_ERR;
            }
            x->deadline = now + (double)x->timeout_ms / 1000.0;
        }
        return NM_FETCH_PENDING;
    }
    if (ts != NM_TRANSPORT_OK) {
        x_fail_conn(x, "request failed");
        return NM_FETCH_ERR;
    }
    if (!x->sent) {
        x->sent = 1;
        if (x->timeout_mode == NM_TIMEOUT_IDLE)
            x->deadline =
                nm_monotonic_seconds() + (double)x->timeout_ms / 1000.0;
    }

    /* Redirect hops need the response head before the body: check the
     * status/Location, and skip the hop's body entirely when following. */
    if (x->max_redirects > 0 && !x->head_done) {
        NmTransportStatus hs = nm_connection_read_head(x->conn);
        if (hs == NM_TRANSPORT_PENDING)
            return NM_FETCH_PENDING;
        if (hs != NM_TRANSPORT_OK) {
            x_fail_conn(x, "request failed");
            return NM_FETCH_ERR;
        }
        x->head_done = 1;
        const NmResponse *resp = nm_response(x->conn);
        int st = resp ? resp->status : 0;
        int is_redirect = st == 301 || st == 302 || st == 303 ||
                          st == 307 || st == 308;
        const char *loc = nm_response_header(x->conn, "location");
        if (is_redirect && loc && *loc) {
            if (x->redirects >= x->max_redirects) {
                char msg[96];
                snprintf(msg, sizeof(msg), "too many redirects (limit %d)",
                         x->max_redirects);
                x_fail(x, NM_XERR_TOO_MANY_REDIRECTS, msg);
                return NM_FETCH_ERR;
            }
            NmStrBuf next = { 0 };
            if (nm_url_resolve(x->cur_url.p, loc, &next) != 0) {
                char msg[NM_ERR_DETAIL_MAX];
                snprintf(msg, sizeof(msg),
                         "invalid redirect location: %.160s", loc);
                nm_strbuf_free(&next);
                x_fail(x, NM_XERR_BAD_REDIRECT, msg);
                return NM_FETCH_ERR;
            }
            char nh[256];
            int np = 0;
            NmTransportMode nm = NM_TRANSPORT_PLAIN;
            const char *npath = NULL;
            if (nm_url_split(next.p, nh, sizeof(nh), &np, &nm, &npath) !=
                0) {
                char msg[NM_ERR_DETAIL_MAX];
                snprintf(msg, sizeof(msg),
                         "invalid redirect location: %.160s", loc);
                nm_strbuf_free(&next);
                x_fail(x, NM_XERR_BAD_REDIRECT, msg);
                return NM_FETCH_ERR;
            }
            if (!npath || !*npath)
                npath = "/";
            char *newpath = strdup(npath);
            if (!newpath) {
                nm_strbuf_free(&next);
                x_fail(x, NM_XERR_OOM, "out of memory");
                return NM_FETCH_ERR;
            }
            int cross =
                nm != x->mode || np != x->port ||
                strcmp(nh, x->host) != 0;
            x_release(x); /* the unread hop body is not reusable: closes */
            nm_strbuf_free(&x->cur_url);
            x->cur_url = next;
            snprintf(x->host, sizeof(x->host), "%s", nh);
            x->port = np;
            x->mode = nm;
            free(x->path);
            x->path = newpath;
            nm_strbuf_reset(x->body);
            x->body_truncated = 0;
            x->sent = 0;
            x->head_done = 0;
            if (x->timeout_mode == NM_TIMEOUT_IDLE)
                x->deadline = 0;

            NmConnectInfo ci;
            NmConnection *conn =
                x->pooled
                    ? nm_connection_acquire(x->host, x->port, x->mode,
                                            x->connect_policy, &ci)
                    : nm_connect_async_policy(x->host, x->port, x->mode,
                                              x->connect_policy, &ci);
            if (!conn) {
                x_fail(x, NM_XERR_OTHER,
                       ci.detail[0] ? ci.detail : "connect failed");
                return NM_FETCH_ERR;
            }
            x->conn = conn;
            const NmRequestHeader *sh = x->req_hdrs;
            size_t sn = x->n_req_hdrs;
            NmRequestHeader *tmp = NULL;
            if (cross && x->n_req_hdrs > 0) {
                tmp = calloc(x->n_req_hdrs, sizeof(*tmp));
                if (!tmp) {
                    x_fail(x, NM_XERR_OOM, "out of memory");
                    return NM_FETCH_ERR;
                }
                sn = 0;
                for (size_t i = 0; i < x->n_req_hdrs; i++)
                    if (!x->req_hdrs[i].secret)
                        tmp[sn++] = x->req_hdrs[i];
                sh = tmp;
            }
            NmTransportStatus rs =
                nm_request_queue(conn, x->method, x->path, sh, sn, NULL, 0);
            free(tmp);
            if (rs != NM_TRANSPORT_OK && rs != NM_TRANSPORT_PENDING) {
                x_fail_conn(x, "request failed");
                return NM_FETCH_ERR;
            }
            x->redirects++;
            return NM_FETCH_PENDING;
        }
    }

    for (;;) {
        if (x->timeout_mode == NM_TIMEOUT_TOTAL &&
            nm_monotonic_seconds() >= x->deadline) {
            x_fail_timeout(x);
            return NM_FETCH_ERR;
        }
        if (x->body_max && x->body->len > x->body_max) {
            /* Unreachable: the over-cap case is handled right after the
             * read that crosses it. */
            x->body->len = x->body_max;
            x->body->p[x->body->len] = '\0';
            if (x->cap_mode == NM_BODY_CAP_TRUNCATE) {
                x->body_truncated = 1;
                x->terminal = 1;
                x->ok = 1;
                x_release(x);
                return NM_FETCH_OK;
            }
            x_fail(x, NM_XERR_BODY_LIMIT, "response body exceeds the cap");
            return NM_FETCH_ERR;
        }
        size_t want = 4096;
        if (x->body_max) {
            size_t room = x->body_max + 1 - x->body->len;
            if (want > room)
                want = room;
        }
        if (nm_strbuf_grow(x->body, want) != 0) {
            x_fail(x, NM_XERR_OOM, "out of memory");
            return NM_FETCH_ERR;
        }
        long n = nm_read_body(x->conn, x->body->p + x->body->len, want);
        if (n == NM_READ_WOULD_BLOCK) {
            double now = nm_monotonic_seconds();
            if (x->timeout_mode == NM_TIMEOUT_IDLE && x->deadline > 0 &&
                now >= x->deadline) {
                nm_wire_tap_error(x->conn, "fetch",
                                  "the response budget expired (no bytes "
                                  "for the whole window)");
                x_fail_timeout(x);
                return NM_FETCH_ERR;
            }
            if (x->timeout_mode == NM_TIMEOUT_TOTAL &&
                now >= x->deadline) {
                x_fail_timeout(x);
                return NM_FETCH_ERR;
            }
            return NM_FETCH_PENDING;
        }
        if (n < 0) {
            x_fail_conn(x, "read failed");
            return NM_FETCH_ERR;
        }
        if (n == 0) {
            if (x->tap_response && x->body->len > 0)
                nm_wire_tap_response(x->conn, x->body->p, x->body->len);
            x->terminal = 1;
            x->ok = 1;
            x_release(x);
            return NM_FETCH_OK;
        }
        x->body->len += (size_t)n;
        x->body->p[x->body->len] = '\0';
        if (x->timeout_mode == NM_TIMEOUT_IDLE)
            x->deadline =
                nm_monotonic_seconds() + (double)x->timeout_ms / 1000.0;
        if (x->body_max && x->body->len > x->body_max) {
            x->body->len = x->body_max;
            x->body->p[x->body->len] = '\0';
            if (x->cap_mode == NM_BODY_CAP_TRUNCATE) {
                x->body_truncated = 1;
                x->terminal = 1;
                x->ok = 1;
                x_release(x);
                return NM_FETCH_OK;
            }
            x_fail(x, NM_XERR_BODY_LIMIT, "response body exceeds the cap");
            return NM_FETCH_ERR;
        }
    }
}

NmSource nm_exchange_source(const NmExchange *x)
{
    NmSource none = nm_source_none();
    if (!x || x->terminal || !x->conn)
        return none;
    return nm_connection_source(x->conn);
}

int nm_exchange_wait_ms(const NmExchange *x)
{
    if (!x || x->terminal || !x->conn)
        return -1;
    int ms = nm_connection_wait_ms(x->conn);
    if (x->deadline > 0) {
        int left = nm_until_ms(x->deadline);
        if (ms < 0 || left < ms)
            ms = left;
    }
    return ms;
}

int nm_exchange_status(const NmExchange *x)
{
    return x ? x->http_status : 0;
}

const NmStrBuf *nm_exchange_body(const NmExchange *x)
{
    return x ? x->body : NULL;
}

int nm_exchange_body_truncated(const NmExchange *x)
{
    return x ? x->body_truncated : 0;
}

const char *nm_exchange_header(const NmExchange *x, const char *name)
{
    if (!x || !name)
        return NULL;
    for (size_t i = 0; i < x->n_hdrs; i++)
        if (hdr_name_eq(x->hdrs[i].name, name))
            return x->hdrs[i].value;
    return NULL;
}

const char *nm_exchange_final_url(const NmExchange *x)
{
    return x && x->cur_url.p ? x->cur_url.p : "";
}

NmExchangeError nm_exchange_error(const NmExchange *x)
{
    return x ? x->err : NM_XERR_OTHER;
}

const char *nm_exchange_error_detail(const NmExchange *x)
{
    return x && x->err_detail[0] ? x->err_detail : "";
}

void nm_exchange_end(NmExchange *x)
{
    x_free(x);
}

/* ---------------------------------------------------------------- */
/* Async one-shot JSON fetch (the catalog seam's engine)             */
/* ---------------------------------------------------------------- */

struct NmFetchStream
{
    NmExchange *x;
    char **keep; /* the members to build (owned copies) */
    size_t n_keep;
    NmJson *doc; /* parsed; owned until taken or freed by end */
    int terminal;
    int ok;
};

static void fetch_stream_free(NmFetchStream *f)
{
    if (!f)
        return;
    if (f->doc)
        nm_json_free(f->doc);
    for (size_t i = 0; i < f->n_keep; i++)
        free(f->keep[i]);
    free(f->keep);
    nm_exchange_end(f->x);
    free(f);
}

static NmFetchStream *fetch_begin_common(const char *base_url,
                                         const char *method,
                                         const char *path,
                                         const char *auth_header,
                                         const char *api_key,
                                         const NmRequestHeader *extra,
                                         size_t n_extra, const char *body,
                                         size_t max_body,
                                         const char *const *keep,
                                         size_t n_keep)
{
    if (!base_url || !*base_url)
        return NULL;
    NmRequestHeaders hs;
    NmRequestHeaderOpts hopt = { .json_content_type = body != NULL,
                                 .auth_header = auth_header,
                                 .api_key = api_key,
                                 .extra = extra,
                                 .n_extra = n_extra,
                                 .user_agent = NULL };
    if (nm_request_headers_build(&hs, &hopt) != 0)
        return NULL;

    NmFetchStream *f = calloc(1, sizeof(*f));
    if (!f) {
        nm_request_headers_free(&hs);
        return NULL;
    }
    if (keep && n_keep) {
        f->keep = calloc(n_keep, sizeof(char *));
        if (!f->keep) {
            nm_request_headers_free(&hs);
            free(f);
            return NULL;
        }
        for (size_t i = 0; i < n_keep; i++) {
            f->keep[i] = strdup(keep[i] ? keep[i] : "");
            if (!f->keep[i]) {
                nm_request_headers_free(&hs);
                fetch_stream_free(f);
                return NULL;
            }
        }
        f->n_keep = n_keep;
    }

    size_t body_len = body ? strlen(body) : 0;
    NmExchangeOpts xo = {
        .method = method,
        .base_url = base_url,
        .path = path,
        .headers = hs.hdrs,
        .n_headers = hs.n,
        .body = body,
        .body_len = body_len,
        .body_max = max_body ? max_body : NM_FETCH_BODY_MAX,
        .cap_mode = NM_BODY_CAP_FAIL,
        .timeout_mode = NM_TIMEOUT_IDLE,
        .timeout_ms = NM_FETCH_IDLE_TIMEOUT_MS,
        .connect_policy = 0,
        .pooled = 1,
        .body_out = NULL,
        .tap_response = 1,
    };
    char err[NM_ERR_DETAIL_MAX];
    f->x = nm_exchange_begin(&xo, err, sizeof(err));
    nm_request_headers_free(&hs);
    if (!f->x) {
        fetch_stream_free(f);
        return NULL;
    }
    return f;
}

NmFetchStream *nm_fetch_begin(const char *base_url, const char *method,
                              const char *path, const char *auth_header,
                              const char *api_key,
                              const NmRequestHeader *extra, size_t n_extra,
                              const char *body)
{
    return fetch_begin_common(base_url, method, path, auth_header, api_key,
                              extra, n_extra, body, 0, NULL, 0);
}

/* The catalog DOCUMENT fetch: a big JSON document of which only a few
 * top-level members are wanted (the model catalog document: 5.9 MB,
 * 230 providers, two of them ours).
 *
 *  - the KEEP SET: the body is parsed with only the named members
 *    built, so the tree is the two members and not 230 — the whole
 *    document is ~50 MB of tree (measured), the kept two are ~1 MB;
 *  - the BODY CAP: the document is bigger than the 4 MiB default, and
 *    it grows with every provider it lists, so the cap is the
 *    caller's (a backstop against a runaway peer, not a budget).
 *
 * The request is tokenless (the document is public) and carries no
 * provider headers: it is another vendor's document, not this
 * provider's API. */
NmFetchStream *nm_fetch_begin_document(const char *base_url, const char *path,
                                       const char *const *keep,
                                       size_t n_keep, size_t max_body)
{
    return fetch_begin_common(base_url, "GET", path, NULL, NULL, NULL, 0,
                              NULL, max_body, keep, n_keep);
}

NmFetchStatus nm_fetch_step(NmFetchStream *f)
{
    if (!f)
        return NM_FETCH_ERR;
    if (f->terminal)
        return f->ok ? NM_FETCH_OK : NM_FETCH_ERR;

    NmFetchStatus s = nm_exchange_step(f->x);
    if (s == NM_FETCH_PENDING)
        return NM_FETCH_PENDING;
    f->terminal = 1;
    if (s != NM_FETCH_OK) {
        f->ok = 0;
        return NM_FETCH_ERR;
    }

    int status = nm_exchange_status(f->x);
    if (status < 200 || status >= 300) {
        nm_wire_tap_error(NULL, "protocol", "http error");
        f->ok = 0;
        return NM_FETCH_ERR;
    }
    const NmStrBuf *body = nm_exchange_body(f->x);
    if (!body || body->len == 0) {
        nm_wire_tap_error(NULL, "fetch", "the response body is empty");
        f->ok = 0;
        return NM_FETCH_ERR;
    }
    const char *jerr = NULL;
    f->doc = f->n_keep ? nm_json_parse_kept(body->p, body->len,
                                            (const char *const *)f->keep,
                                            f->n_keep, &jerr)
                       : nm_json_parse(body->p, body->len, &jerr);
    if (!f->doc) {
        nm_wire_tap_error(NULL, "fetch",
                          jerr ? jerr : "the response body is not JSON");
        f->ok = 0;
        return NM_FETCH_ERR;
    }
    f->ok = 1;
    return NM_FETCH_OK;
}

NmSource nm_fetch_source(NmFetchStream *f)
{
    NmSource none = nm_source_none();
    if (!f || f->terminal || !f->x)
        return none;
    return nm_exchange_source(f->x);
}

int nm_fetch_wait_ms(const NmFetchStream *f)
{
    if (!f || f->terminal || !f->x)
        return -1;
    return nm_exchange_wait_ms(f->x);
}

NmJson *nm_fetch_take(NmFetchStream *f)
{
    if (!f || !f->terminal || !f->ok)
        return NULL;
    NmJson *doc = f->doc;
    f->doc = NULL; /* ownership moves to the caller */
    return doc;
}

void nm_fetch_end(NmFetchStream *f)
{
    fetch_stream_free(f);
}

int nm_fetch_http_status(const NmFetchStream *f)
{
    return f && f->x ? nm_exchange_status(f->x) : 0;
}

const char *nm_fetch_header(const NmFetchStream *f, const char *name)
{
    return f && f->x ? nm_exchange_header(f->x, name) : NULL;
}
