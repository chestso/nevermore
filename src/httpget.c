/* httpget.c - the worker-facing bounded HTTP GET (see httpget.h): a
 * thin policy wrapper over the shared one-shot exchange engine
 * (request.h). Total deadline, truncating body cap, no pool. */

#include "httpget.h"

#include <stdio.h>
#include <string.h>

#include "drive.h"   /* nm_drive_run: the bounded synchronous pump */
#include "request.h" /* NmExchange: the shared exchange engine */
#include "url.h"     /* nm_url_split: bad-URL validation */

typedef struct
{
    NmExchange *x;
    NmFetchStatus status;
} HttpGetDrive;

static int hg_step(void *vp)
{
    HttpGetDrive *d = vp;
    d->status = nm_exchange_step(d->x);
    return d->status == NM_FETCH_PENDING;
}

static size_t hg_fill(const void *vp, NmSource *out, size_t cap)
{
    const HttpGetDrive *d = vp;
    if (!cap)
        return 0;
    NmSource src = nm_exchange_source(d->x);
    if (src.handle < 0 || !src.flags)
        return 0;
    out[0] = src;
    return 1;
}

static int hg_wait_ms(const void *vp)
{
    const HttpGetDrive *d = vp;
    return nm_exchange_wait_ms(d->x);
}

NmHttpGetStatus nm_httpget_run(const char *url, const NmHttpGetOpts *opts,
                               NmHttpGetResult *res)
{
    if (!res)
        return NM_HTTPGET_FAILED;
    res->status = 0;
    res->body_truncated = 0;
    res->content_type[0] = '\0';
    res->location[0] = '\0';
    res->detail[0] = '\0';
    nm_strbuf_reset(&res->body);
    nm_strbuf_reset(&res->final_url);
    if (!url || !opts || opts->timeout_ms <= 0) {
        snprintf(res->detail, sizeof(res->detail), "invalid request");
        return NM_HTTPGET_FAILED;
    }

    /* Validate the URL before opening the engine so a malformed URL has
     * its own status (the engine would report it as an immediate
     * failure detail). */
    char host[256];
    int port = 0;
    NmTransportMode mode = NM_TRANSPORT_PLAIN;
    const char *path = NULL;
    if (nm_url_split(url, host, sizeof(host), &port, &mode, &path) != 0) {
        snprintf(res->detail, sizeof(res->detail), "invalid URL");
        return NM_HTTPGET_BAD_URL;
    }

    NmExchangeOpts xo = {
        .method = "GET",
        .base_url = url,
        .path = NULL, /* the split's own path, "/" when empty */
        .headers = opts->headers,
        .n_headers = opts->n_headers,
        .body = NULL,
        .body_len = 0,
        .body_max = opts->body_max,
        .cap_mode = NM_BODY_CAP_TRUNCATE,
        .timeout_mode = NM_TIMEOUT_TOTAL,
        .timeout_ms = opts->timeout_ms,
        .connect_policy = opts->connect_policy,
        .pooled = 0,
        .body_out = &res->body,
        .tap_response = 0,
        .max_redirects = opts->max_redirects,
    };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    if (!x) {
        snprintf(res->detail, sizeof(res->detail), "%s",
                 err[0] ? err : "request failed");
        if (strcmp(err, "invalid URL") == 0)
            return NM_HTTPGET_BAD_URL;
        return NM_HTTPGET_FAILED;
    }

    HttpGetDrive d = { x, NM_FETCH_PENDING };
    NmDrive drive = { &d, hg_step, hg_fill, hg_wait_ms, NULL };
    nm_drive_run(&drive);

    int oom = 0;
    if (d.status == NM_FETCH_OK) {
        res->status = nm_exchange_status(x);
        res->body_truncated = nm_exchange_body_truncated(x);
        const char *ct = nm_exchange_header(x, "content-type");
        if (ct)
            snprintf(res->content_type, sizeof(res->content_type), "%s", ct);
        const char *loc = nm_exchange_header(x, "location");
        if (loc)
            snprintf(res->location, sizeof(res->location), "%s", loc);
        const char *fu = nm_exchange_final_url(x);
        if (fu && *fu)
            nm_strbuf_puts(&res->final_url, fu);
        if (!nm_strbuf_ok(&res->final_url)) {
            res->detail[0] = '\0';
            snprintf(res->detail, sizeof(res->detail), "out of memory");
            oom = 1;
        }
    } else {
        snprintf(res->detail, sizeof(res->detail), "%s",
                 nm_exchange_error_detail(x));
        if (!res->detail[0])
            snprintf(res->detail, sizeof(res->detail), "request failed");
    }
    NmExchangeError xe = nm_exchange_error(x);
    nm_exchange_end(x);

    if (oom)
        return NM_HTTPGET_OOM;
    if (d.status == NM_FETCH_OK)
        return NM_HTTPGET_OK;
    switch (xe) {
    case NM_XERR_TIMEOUT:
        return NM_HTTPGET_TIMEOUT;
    case NM_XERR_OOM:
        return NM_HTTPGET_OOM;
    case NM_XERR_BAD_URL:
        return NM_HTTPGET_BAD_URL;
    default:
        return NM_HTTPGET_FAILED;
    }
}

void nm_httpget_result_free(NmHttpGetResult *res)
{
    if (!res)
        return;
    nm_strbuf_free(&res->body);
    nm_strbuf_free(&res->final_url);
    res->status = 0;
    res->body_truncated = 0;
    res->content_type[0] = '\0';
    res->location[0] = '\0';
    res->detail[0] = '\0';
}
