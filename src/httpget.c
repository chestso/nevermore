/* httpget.c - the shared worker-side bounded HTTP GET (see httpget.h). */

#include "httpget.h"

#include <stdio.h>
#include <string.h>

#include "clock.h"         /* the total deadline */
#include "drive.h"         /* nm_drive_run: the bounded synchronous pump */
#include "openai_client.h" /* nm_openai_split_url: the ONE URL parser */

typedef struct
{
    NmConnection *conn;
    NmHttpGetResult *res;
    const NmHttpGetOpts *opts;
    double deadline;
    int sent;   /* request on the wire (phase READING) */
    int failed; /* terminal failure: `detail` and `status` say which */
    NmHttpGetStatus status;
} HttpGetDrive;

static void hg_fail(HttpGetDrive *d, NmHttpGetStatus st, const char *detail)
{
    d->status = st;
    d->failed = 1;
    snprintf(d->res->detail, sizeof(d->res->detail), "%s",
             detail && *detail ? detail : "request failed");
}

static int hg_step(void *vp)
{
    HttpGetDrive *d = vp;
    NmHttpGetResult *res = d->res;
    for (;;) {
        if (nm_monotonic_seconds() >= d->deadline) {
            char msg[64];
            snprintf(msg, sizeof(msg), "request timed out after %d ms",
                     d->opts->timeout_ms);
            hg_fail(d, NM_HTTPGET_TIMEOUT, msg);
            return 0;
        }
        if (!d->sent) {
            NmTransportStatus ts = nm_connection_step(d->conn);
            if (ts == NM_TRANSPORT_PENDING)
                return 1;
            if (ts != NM_TRANSPORT_OK) {
                const char *err = nm_connection_last_error(d->conn);
                hg_fail(d, NM_HTTPGET_FAILED,
                        err && *err ? err : "request failed");
                return 0;
            }
            d->sent = 1;
        }
        /* One byte past the cap is read so an exact-cap body is not
         * falsely marked truncated; the trim happens right here. */
        if (d->opts->body_max && res->body.len > d->opts->body_max) {
            res->body.len = d->opts->body_max;
            res->body.p[res->body.len] = '\0';
            res->body_truncated = 1;
            return 0;
        }
        size_t want = 4096;
        if (d->opts->body_max) {
            size_t room = d->opts->body_max + 1 - res->body.len;
            if (want > room)
                want = room;
        }
        if (nm_strbuf_grow(&res->body, want) != 0) {
            hg_fail(d, NM_HTTPGET_OOM, "out of memory");
            return 0;
        }
        long n = nm_read_body(d->conn, res->body.p + res->body.len, want);
        if (n == NM_READ_WOULD_BLOCK)
            return 1;
        if (n < 0) {
            const char *err = nm_connection_last_error(d->conn);
            hg_fail(d, NM_HTTPGET_FAILED,
                    err && *err ? err : "read failed");
            return 0;
        }
        if (n == 0)
            return 0; /* body complete */
        res->body.len += (size_t)n;
        res->body.p[res->body.len] = '\0';
    }
}

static size_t hg_fill(const void *vp, NmSource *out, size_t cap)
{
    const HttpGetDrive *d = vp;
    if (!cap)
        return 0;
    NmSource src = nm_connection_source(d->conn);
    if (src.handle < 0 || !src.flags)
        return 0;
    out[0] = src;
    return 1;
}

static int hg_wait_ms(const void *vp)
{
    const HttpGetDrive *d = vp;
    int left = nm_until_ms(d->deadline);
    if (left <= 0)
        return 0;
    int cw = nm_connection_wait_ms(d->conn);
    return cw >= 0 && cw < left ? cw : left;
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
    if (!url || !opts || opts->timeout_ms <= 0) {
        snprintf(res->detail, sizeof(res->detail), "invalid request");
        return NM_HTTPGET_FAILED;
    }

    char host[256];
    int port = 0;
    NmTransportMode mode = NM_TRANSPORT_PLAIN;
    const char *path = NULL;
    if (nm_openai_split_url(url, host, sizeof(host), &port, &mode, &path) !=
        0) {
        snprintf(res->detail, sizeof(res->detail), "invalid URL");
        return NM_HTTPGET_BAD_URL;
    }
    if (!path || !*path)
        path = "/";

    NmConnectInfo ci;
    ci.status = NM_TRANSPORT_OK;
    ci.detail[0] = '\0';
    NmConnection *conn = nm_connect_async_policy(host, port, mode,
                                                 opts->connect_policy, &ci);
    if (!conn) {
        snprintf(res->detail, sizeof(res->detail), "%s",
                 ci.detail[0] ? ci.detail : "connect failed");
        return NM_HTTPGET_FAILED;
    }

    NmTransportStatus qs = nm_request_queue(conn, "GET", path, opts->headers,
                                            opts->n_headers, NULL, 0);
    if (qs != NM_TRANSPORT_OK && qs != NM_TRANSPORT_PENDING) {
        const char *err = nm_connection_last_error(conn);
        snprintf(res->detail, sizeof(res->detail), "%s",
                 err && *err ? err : "request failed");
        nm_connection_close(conn);
        return NM_HTTPGET_FAILED;
    }

    HttpGetDrive d = { 0 };
    d.conn = conn;
    d.res = res;
    d.opts = opts;
    d.deadline = nm_monotonic_seconds() + (double)opts->timeout_ms / 1000.0;
    NmDrive drive = { &d, hg_step, hg_fill, hg_wait_ms, NULL };
    nm_drive_run(&drive);

    if (!d.failed) {
        /* Capture the response fields before the close: both are owned
         * by the connection. */
        const NmResponse *resp = nm_response(conn);
        res->status = resp ? resp->status : 0;
        if (resp && resp->content_type)
            snprintf(res->content_type, sizeof(res->content_type), "%s",
                     resp->content_type);
        const char *loc = nm_response_header(conn, "location");
        if (loc)
            snprintf(res->location, sizeof(res->location), "%s", loc);
    }
    nm_connection_close(conn);
    if (d.failed)
        return d.status;
    return NM_HTTPGET_OK;
}

void nm_httpget_result_free(NmHttpGetResult *res)
{
    if (!res)
        return;
    nm_strbuf_free(&res->body);
    res->status = 0;
    res->body_truncated = 0;
    res->content_type[0] = '\0';
    res->location[0] = '\0';
    res->detail[0] = '\0';
}
