/* test_conn_sync.h - the tests' synchronous drive of the transport seam
 *
 * The transport has ONE drive: the async phase machine (nm_connect_async,
 * nm_request_queue, nm_connection_step, nm_connection_read_head,
 * nm_read_body) with nm_connection_source / nm_connection_wait_ms as its
 * wait seam. The tests drive that same seam synchronously through
 * nm_drive_run — the pump the one-shot callers use — with a hang-detector
 * deadline. This header is the test analogue of the deleted blocking
 * request API: connect, send, read the response head, block for body
 * bytes. No production code includes it.
 */

#ifndef TEST_CONN_SYNC_H
#define TEST_CONN_SYNC_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "clock.h"
#include "drive.h"
#include "transport.h"

#if defined(__GNUC__) || defined(__clang__)
#define TEST_CONN_UNUSED __attribute__((unused))
#else
#define TEST_CONN_UNUSED
#endif

/* A generous ceiling for one test operation: the transport's own budgets
 * (connect per-address, handshake) bound a failing dial; this is the
 * hang detector for a bug. */
#define TEST_CONN_DEADLINE_MS 30000

typedef struct
{
    NmConnection *conn;
    NmTransportStatus status;
    double deadline;
} TestConnDrive;

static TEST_CONN_UNUSED double test_conn_deadline(void)
{
    return nm_monotonic_seconds() + (double)TEST_CONN_DEADLINE_MS / 1000.0;
}

static TEST_CONN_UNUSED size_t test_conn_fill(const void *vp, NmSource *out,
                                              size_t cap)
{
    const TestConnDrive *d = vp;
    if (!cap)
        return 0;
    NmSource s = nm_connection_source(d->conn);
    if (s.handle < 0 || !s.flags)
        return 0;
    out[0] = s;
    return 1;
}

static TEST_CONN_UNUSED int test_conn_wait_ms(const void *vp)
{
    const TestConnDrive *d = vp;
    int left = nm_until_ms(d->deadline);
    if (left <= 0)
        return 0;
    int cw = nm_connection_wait_ms(d->conn);
    return cw >= 0 && cw < left ? cw : left;
}

/* ---- connect: nm_connect_async + the phase machine to IDLE ---- */

static TEST_CONN_UNUSED int test_conn_connect_step(void *vp)
{
    TestConnDrive *d = vp;
    if (nm_monotonic_seconds() >= d->deadline) {
        d->status = NM_TRANSPORT_ERR_SOCKET;
        return 0;
    }
    NmTransportStatus ts = nm_connection_step(d->conn);
    if (ts == NM_TRANSPORT_PENDING)
        return 1;
    d->status = ts;
    return 0;
}

/* Connect (and handshake, when mode is TLS). Returns NULL with *info
 * carrying the always-set reason on failure. */
static TEST_CONN_UNUSED NmConnection *test_conn_connect(
    const char *host, int port, NmTransportMode mode, NmConnectInfo *info)
{
    NmConnectInfo local = { 0 };
    if (!info)
        info = &local;
    info->status = NM_TRANSPORT_OK;
    info->detail[0] = '\0';
    NmConnection *conn = nm_connect_async(host, port, mode, info);
    if (!conn)
        return NULL;
    TestConnDrive d = { conn, NM_TRANSPORT_OK, test_conn_deadline() };
    NmDrive drive = { &d, test_conn_connect_step, test_conn_fill,
                      test_conn_wait_ms, NULL };
    nm_drive_run(&drive);
    if (d.status != NM_TRANSPORT_OK) {
        const char *err = nm_connection_last_error(conn);
        info->status = d.status;
        snprintf(info->detail, sizeof(info->detail), "%s",
                 err && *err ? err : "connect failed");
        nm_connection_close(conn);
        return NULL;
    }
    return conn;
}

/* ---- send: queue + drain the request onto the wire (phase READING) ---- */

static TEST_CONN_UNUSED int test_conn_send_step(void *vp)
{
    TestConnDrive *d = vp;
    if (nm_connection_phase(d->conn) == NM_CONN_READING) {
        d->status = NM_TRANSPORT_OK;
        return 0;
    }
    if (nm_monotonic_seconds() >= d->deadline) {
        d->status = NM_TRANSPORT_ERR_SEND;
        return 0;
    }
    NmTransportStatus ts = nm_connection_step(d->conn);
    if (ts == NM_TRANSPORT_PENDING)
        return 1;
    d->status = ts;
    return 0;
}

static TEST_CONN_UNUSED NmTransportStatus test_conn_send(
    NmConnection *conn, const char *method, const char *path,
    const NmRequestHeader *headers, size_t n_headers, const char *body,
    size_t body_len)
{
    NmTransportStatus rs = nm_request_queue(conn, method, path, headers,
                                            n_headers, body, body_len);
    if (rs != NM_TRANSPORT_OK && rs != NM_TRANSPORT_PENDING)
        return rs;
    if (nm_connection_phase(conn) == NM_CONN_READING)
        return NM_TRANSPORT_OK;
    TestConnDrive d = { conn, rs, test_conn_deadline() };
    NmDrive drive = { &d, test_conn_send_step, test_conn_fill,
                      test_conn_wait_ms, NULL };
    nm_drive_run(&drive);
    return d.status;
}

/* ---- response head only (body bytes stay pending) ---- */

static TEST_CONN_UNUSED int test_conn_head_step(void *vp)
{
    TestConnDrive *d = vp;
    if (nm_monotonic_seconds() >= d->deadline) {
        d->status = NM_TRANSPORT_ERR_CLOSED;
        return 0;
    }
    NmTransportStatus ts = nm_connection_read_head(d->conn);
    if (ts == NM_TRANSPORT_PENDING)
        return 1;
    d->status = ts;
    return 0;
}

static TEST_CONN_UNUSED NmTransportStatus test_conn_head(NmConnection *conn)
{
    TestConnDrive d = { conn, NM_TRANSPORT_OK, test_conn_deadline() };
    NmDrive drive = { &d, test_conn_head_step, test_conn_fill,
                      test_conn_wait_ms, NULL };
    nm_drive_run(&drive);
    return d.status;
}

/* Request on the wire, response head parsed. */
static TEST_CONN_UNUSED NmTransportStatus test_conn_request(
    NmConnection *conn, const char *method, const char *path,
    const NmRequestHeader *headers, size_t n_headers, const char *body,
    size_t body_len)
{
    NmTransportStatus s = test_conn_send(conn, method, path, headers,
                                         n_headers, body, body_len);
    if (s != NM_TRANSPORT_OK)
        return s;
    return test_conn_head(conn);
}

/* A blocking body read over the non-blocking seam: returns what
 * nm_read_body returns (>0 bytes, 0 complete, -1 error), waiting on the
 * connection's source at WOULD_BLOCK (bounded by the test deadline). */
static TEST_CONN_UNUSED long test_conn_read_body(NmConnection *conn, char *buf,
                                                 size_t cap)
{
    double deadline = test_conn_deadline();
    for (;;) {
        long n = nm_read_body(conn, buf, cap);
        if (n != NM_READ_WOULD_BLOCK)
            return n;
        int left = nm_until_ms(deadline);
        int cw = nm_connection_wait_ms(conn);
        if (cw >= 0 && cw < left)
            left = cw;
        NmSource src = nm_connection_source(conn);
        if (left <= 0 || src.handle < 0 || !src.flags ||
            nm_source_wait_any(&src, 1, left) < 0)
            return -1;
    }
}

#endif /* TEST_CONN_SYNC_H */
