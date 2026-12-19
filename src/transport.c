/* transport.c - transport public API over sockets/TLS
 *
 * Hand-rolled HTTP/1.1 to keep dependencies minimal. Plain HTTP talks
 * straight over BSD sockets / Winsock; TLS is delegated to the backend
 * chosen at configure time (see transport.h). Chunked transfer decoding
 * lives in transport_socket.c alongside the response reader.
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h> /* snprintf — connect/step diagnostics */

#ifdef HAVE_CONFIG_H
#include "config.h" /* NM_TLS_* — configure-time backend selection */
#endif

#include "transport.h"

#include "conf.h" /* the store the machinery reads (no proxies) */
#include "transport_internal.h"

#include "inflate.h" /* the decoder nm_read_body drives when armed */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <errno.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#endif

/* The SIGPIPE seam (see sigpipe.h): the handshake step and the TLS
 * close write into the socket too, so a peer that dies there must
 * answer EPIPE like any other failed write. */
#include "sigpipe.h"

/* The one clock (clock.h): the handshake budget's t0 stamps and the
 * remaining-budget arithmetic. After the platform headers — clock.h
 * pulls <windows.h> on Windows, and winsock2.h must come first. */
#include "clock.h"

/* Full definition lives in transport.c — this file needs field access,
 * so pull it in via the shared connection layout. */
#define NM_TRANSPORT_LAYOUT_HERE
#include "connection_layout.h"

/* ---------------------------------------------------------------- */

/* ---------------------------------------------------------------- */
/* TLS backend selection                                             */
/* ---------------------------------------------------------------- */

const NmTlsBackend *nm_tls_backend(void)
{
#if defined(NM_TLS_SCHANNEL)
    return nm_tls_backend_schannel();
#elif defined(NM_TLS_SECTRANSPORT)
    return nm_tls_backend_sectransport();
#elif defined(NM_TLS_MBEDTLS)
    return nm_tls_backend_mbedtls();
#elif defined(NM_TLS_OPENSSL)
    return nm_tls_backend_openssl();
#else
    return NULL; /* TLS disabled at configure time: plain HTTP only */
#endif
}

/* ---------------------------------------------------------------- */
/* Wire tap: the recording seam                                      */
/* ---------------------------------------------------------------- */

/* Process-global, installed once at startup (nm_tls_backend
 * precedent). NULL = recording off: every hook is one pointer
 * check. */
static const NmWireTap *g_wire_tap;

void nm_transport_set_wire_tap(const NmWireTap *tap)
{
    g_wire_tap = tap;
}

const NmWireTap *nm_wire_tap(void)
{
    return g_wire_tap;
}

void nm_wire_tap_connect(const struct NmConnection *conn, const char *host,
                         int port, NmTransportMode mode)
{
    if (g_wire_tap && g_wire_tap->on_connect)
        g_wire_tap->on_connect(conn, host, port, mode);
}

void nm_wire_tap_request(const struct NmConnection *conn, const char *method,
                         const char *path, const NmRequestHeader *headers,
                         size_t n_headers, const char *body, size_t body_len)
{
    if (g_wire_tap && g_wire_tap->on_request)
        g_wire_tap->on_request(conn, method, path, headers, n_headers, body,
                               body_len);
}

void nm_wire_tap_response_head(const struct NmConnection *conn, int status,
                               const char *status_text,
                               const char *http_version,
                               const char *content_type, int chunked,
                               long long content_length)
{
    if (g_wire_tap && g_wire_tap->on_response_head)
        g_wire_tap->on_response_head(conn, status, status_text, http_version,
                                     content_type, chunked, content_length);
}

void nm_wire_tap_response_trailers(const struct NmConnection *conn)
{
    if (g_wire_tap && g_wire_tap->on_response_trailers)
        g_wire_tap->on_response_trailers(conn);
}

void nm_wire_tap_response(const struct NmConnection *conn, const char *body,
                          size_t body_len)
{
    if (g_wire_tap && g_wire_tap->on_response)
        g_wire_tap->on_response(conn, body, body_len);
}

void nm_wire_tap_stream_event(const struct NmConnection *conn,
                              const char *event, const char *data,
                              size_t data_len)
{
    if (g_wire_tap && g_wire_tap->on_stream_event)
        g_wire_tap->on_stream_event(conn, event, data, data_len);
}

void nm_wire_tap_error(const struct NmConnection *conn, const char *stage,
                       const char *detail)
{
    if (g_wire_tap && g_wire_tap->on_error)
        g_wire_tap->on_error(conn, stage, detail);
}

void nm_wire_tap_error_status(const struct NmConnection *conn,
                              const char *stage, const char *detail,
                              int http_status)
{
    /* The recorder reads the status off the connection's response
     * head (the wire answered — that IS the status); the plain
     * error hook carries the rest. Kept separate so a future tap
     * that wants the status as data has the seam. */
    (void)http_status;
    nm_wire_tap_error(conn, stage, detail);
}

/* The UI's connect-walk notice channel (see transport.h). One
 * process-global slot, set around each round by the agent; a wire tap
 * cannot serve it because the debug recorder owns that slot when
 * armed. */
static NmConnectNoticeFn g_connect_notice;
static void *g_connect_notice_ud;

void nm_transport_set_connect_notice(NmConnectNoticeFn fn, void *ud)
{
    g_connect_notice = fn;
    g_connect_notice_ud = ud;
}

void nm_wire_tap_connect_retry(const struct NmConnection *conn,
                               const char *host, int port, int idx,
                               int n_addrs, int family)
{
    if (g_wire_tap && g_wire_tap->on_connect_retry)
        g_wire_tap->on_connect_retry(conn, host, port, idx, n_addrs, family);
    if (g_connect_notice)
        g_connect_notice(g_connect_notice_ud, host, port, idx, n_addrs, family);
}

/* ---------------------------------------------------------------- */
/* Connect budget + last connect failure                             */
/* ---------------------------------------------------------------- */

/* Per-address connect budget in ms (see nm_connection_connect_timeout_
 * ms). The VALUE lives in the config store's `connect_timeout` key —
 * the transport keeps no copy, it resolves the store at the point of
 * use (the transport reads no config FILES; it reads the one shared
 * value store main.c installs). With no store (a unit test
 * with no config) the built-in default applies. */
int nm_connection_connect_timeout_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_int(c, NM_CFG_KEY_CONNECT_TIMEOUT,
                                     NM_CONNECT_ATTEMPT_MS)
             : NM_CONNECT_ATTEMPT_MS;
}

/* The TLS handshake's budget in ms (see nm_connection_handshake_timeout
 * _ms). Same point-of-use resolution as the connect budget above, with
 * one difference: the key is a DURATION, so `off` is a legal value and
 * resolves to 0 — "no deadline" (the OS default, which is what the
 * handshake had before the key existed). nm_config_resolve_duration_ms
 * is the one reader of that value space (it skips parse_int's clamp:
 * a handshake budget is legitimately seconds). */
int nm_connection_handshake_timeout_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_duration_ms(c, NM_CFG_KEY_HANDSHAKE_TIMEOUT,
                                             NM_HANDSHAKE_TIMEOUT_MS)
             : NM_HANDSHAKE_TIMEOUT_MS;
}

/* The keep-alive POLICY and window, resolved from the store at the
 * point of use like every budget above. on = a completed exchange may
 * be shelved for reuse and the request omits `Connection` (HTTP/1.1
 * defaults to persistent); off (the default) = today's wire, `Connection:
 * close` on every request. No store (a bare unit test) = off. The
 * window is the pool's idle budget; the pool reads it at acquire. */
int nm_connection_keepalive_on(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_bool(c, NM_CFG_KEY_KEEPALIVE, 0) : 0;
}

int nm_connection_keepalive_idle_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_duration_ms(c, NM_CFG_KEY_KEEPALIVE_IDLE,
                                             NM_KEEPALIVE_IDLE_MS)
             : NM_KEEPALIVE_IDLE_MS;
}

/* The handshake's remaining budget, measured from `t0` (a
 * nm_monotonic_seconds() stamp the backend takes before its first TLS call):
 * the ms left, 0 when there is NO budget (budget_ms <= 0, the
 * `handshake_timeout = off` spelling — the wait is then the OS
 * default), or -1 when the budget is spent and the backend must fail.
 *
 * A sub-millisecond remainder must NOT truncate to 0: 0 means "no
 * deadline" to nm_socket_wait_ready_ms, so a spent budget would read as
 * an unbounded wait. Report 1 ms and wake again instead — the same
 * guard nm_socket_wait_ms carries for the connect walk. */
int nm_handshake_left(double t0, int budget_ms)
{
    if (budget_ms <= 0)
        return 0;
    double left = (double)budget_ms - (nm_monotonic_seconds() - t0) * 1000.0;
    if (left <= 0)
        return -1;
    int ms = (int)left;
    return ms > 0 ? ms : 1;
}

/* A spent handshake budget, named ONE way for every backend, so the
 * four handshake loops cannot spell the same failure four ways. The
 * caller's wrapper adds the "TLS handshake with <host> failed: "
 * prefix. Borrow-until-next-call (the backends read it immediately, in
 * the same single-threaded turn that spent the budget). */
const char *nm_handshake_timeout_reason(int budget_ms)
{
    static char buf[64];
    snprintf(buf, sizeof(buf), "timed out after %d ms", budget_ms);
    return buf;
}

/* Address-family vocabulary: the ONE spelling per family (see
 * transport.h). Pure naming, so it lives in this TU (which links no
 * socket code) — the walk's diagnostics, the agent's notice line and
 * the app's skip notice all read it from here. */
const char *nm_family_name(int family)
{
    if ((family & (NM_FAMILY_V4 | NM_FAMILY_V6)) ==
        (NM_FAMILY_V4 | NM_FAMILY_V6))
        return "IPv4+IPv6";
    if (family & NM_FAMILY_V6)
        return "IPv6";
    if (family & NM_FAMILY_V4)
        return "IPv4";
    return "none";
}

/* The inverse: a canonical family-set string (nm_family_name's output
 * vocabulary, the `skip_families` store value) -> a NM_FAMILY_* mask.
 * A small character scan, no regex; unknown text yields 0. This is the
 * one translation between the store's family-set value and the walk's
 * bitmask, so the tokens can never drift from nm_family_name. */
int nm_family_mask(const char *set)
{
    int mask = 0;
    if (!set)
        return 0;
    const char *p = set;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *s = p;
        while (*p && *p != '+')
            p++;
        size_t n = (size_t)(p - s);
        if (n == 4 && strncmp(s, "IPv4", 4) == 0)
            mask |= NM_FAMILY_V4;
        else if (n == 4 && strncmp(s, "IPv6", 4) == 0)
            mask |= NM_FAMILY_V6;
        else if (n == 4 && strncmp(s, "none", 4) == 0)
            ;
        else
            return 0;
        if (*p == '+')
            p++;
    }
    return mask;
}

/* Last connect failure detail (process-global, borrow-until-next-
 * connect). The app's status-line notice reads it: by the time a
 * turn errors, nm_agent_last_error carries "chat failed: …", not the
 * transport's own reason, and the reason is exactly what a human
 * needs ("connect opencode.ai:443: timed out"). */
static char g_connect_error[NM_ERR_DETAIL_MAX];

const char *nm_connection_connect_error(void)
{
    return g_connect_error[0] ? g_connect_error : NULL;
}

void nm_connection_set_connect_error(const char *detail)
{
    if (!detail) {
        g_connect_error[0] = '\0';
        return;
    }
    snprintf(g_connect_error, sizeof(g_connect_error), "%s", detail);
}

/* Record a failure with its stage tag AND stamp the in-memory detail
 * (the always-set contract keeps running for the UI regardless of
 * recording). */
static void conn_fail(NmConnection *conn, const char *stage,
                      NmTransportStatus status, const char *fmt, ...)
{
    if (conn) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(conn->err_detail, sizeof(conn->err_detail), fmt, ap);
        va_end(ap);
        conn->err = status;
    }
    char detail[NM_ERR_DETAIL_MAX];
    detail[0] = '\0';
    if (conn)
        snprintf(detail, sizeof(detail), "%s", conn->err_detail);
    nm_wire_tap_error(conn, stage, detail);
}

/* ---------------------------------------------------------------- */
/* Connection lifecycle                                              */
/* ---------------------------------------------------------------- */

/* ONE handshake attempt — the whole handshake state machine, and the one
 * place that decides a step may do. Both drives come through here (the
 * event loop's nm_connection_step and the blocking pump
 * nm_connection_tls_handshake), so "one attempt per step" has one author
 * and neither drive can acquire a wait of its own.
 *
 * It owns three things the four backends used to own four copies of: the
 * budget verdict (nm_handshake_left + the one
 * nm_handshake_timeout_reason spelling), the context's creation (the
 * first attempt), and the phase exit. It owns NO waiting: the fd is
 * non-blocking, the backend's step reports the direction it needs, and
 * the caller's loop does the rest.
 *
 * On failure the phase leaves HANDSHAKE (or the deadline seam in
 * nm_connection_wait_ms would keep reporting "budget spent" and a caller
 * that keeps stepping would never see the end) and the reason lands on
 * the connection, per the always-set contract. */
static NmTransportStatus conn_handshake_step(NmConnection *conn)
{
    int budget = nm_connection_handshake_timeout_ms();
    if (nm_handshake_left(conn->hs_t0, budget) < 0) {
        conn->phase = NM_CONN_IDLE;
        conn_fail(conn, "tls", NM_TRANSPORT_ERR_TLS,
                  "TLS handshake with %s failed: %s", conn->tls_host,
                  nm_handshake_timeout_reason(budget));
        return NM_TRANSPORT_ERR_TLS;
    }

    const char *err = NULL;
    if (!conn->tls_ctx) {
        /* First attempt: the context, on the socket the connect walk
         * left connected. */
        conn->tls_ctx = conn->tls->handshake_new(conn->fd, conn->tls_host,
                                                 &err);
        if (!conn->tls_ctx) {
            conn->phase = NM_CONN_IDLE;
            conn_fail(conn, "tls", NM_TRANSPORT_ERR_TLS,
                      "TLS handshake with %s failed: %s", conn->tls_host,
                      err ? err : "unknown TLS error");
            return NM_TRANSPORT_ERR_TLS;
        }
    }

    int want = 0; /* zeroed every attempt: see NmTlsBackend.handshake_step */
    NmSigpipeGuard sp;
    nm_sigpipe_guard_enter(&sp);
    NmTlsStep st = conn->tls->handshake_step(conn->tls_ctx, &want, &err);
    nm_sigpipe_guard_leave(&sp, st == NM_TLS_STEP_ERR);
    if (st == NM_TLS_STEP_WANT) {
        conn->hs_want_write = want;
        return NM_TRANSPORT_PENDING;
    }
    if (st == NM_TLS_STEP_ERR) {
        conn->phase = NM_CONN_IDLE;
        conn_fail(conn, "tls", NM_TRANSPORT_ERR_TLS,
                  "TLS handshake with %s failed: %s", conn->tls_host,
                  err ? err : "unknown TLS error");
        return NM_TRANSPORT_ERR_TLS;
    }

    /* Done. A queued request drains in the SAME step chain — what the
     * connect completion did before the handshake had a phase of its
     * own. (The blocking drive never has one queued: its callers queue
     * after nm_connect; the async path always does.) */
    conn->hs_want_write = 0;
    conn->phase = conn->req_len > 0 ? NM_CONN_SENDING : NM_CONN_IDLE;
    if (conn->phase == NM_CONN_SENDING)
        return nm_socket_step_send(conn);
    return NM_TRANSPORT_OK;
}

/* The TLS-asked-but-no-backend guard, shared by the two connects: the
 * same status, the same detail text, the same pre-connection error
 * line (no conn to correlate to). Returns 1 when the caller must
 * fail. */
static int tls_backend_guard(NmTransportMode mode, NmConnectInfo *info)
{
    if (mode != NM_TRANSPORT_TLS || nm_tls_backend())
        return 0;
    if (info) {
        info->status = NM_TRANSPORT_ERR_TLS;
        snprintf(info->detail, sizeof(info->detail),
                 "TLS requested but no TLS backend is compiled in "
                 "(configure with a TLS backend or use http://)");
    }
    nm_wire_tap_error(NULL, "tls", info ? info->detail : "");
    return 1;
}

NmConnection *nm_connect(const char *host, int port, NmTransportMode mode,
                         NmConnectInfo *info)
{
    if (tls_backend_guard(mode, info))
        return NULL;
    /* Socket connect implemented in transport_socket.c (Winsock/BSD). */
    NmConnection *conn = nm_socket_connect(host, port, info);
    if (!conn) {
        /* Pre-connection failure: no conn exists to correlate to, so
         * the error line carries no xchg. The socket
         * layer stamped the process-global reason; surface it on the
         * tap too (info may be NULL on the catalog-fetch paths). */
        nm_wire_tap_error(NULL, "connect",
                          info && info->detail[0]
                              ? info->detail
                              : (nm_connection_connect_error()
                                     ? nm_connection_connect_error()
                                     : ""));
        return NULL;
    }
    if (mode == NM_TRANSPORT_TLS) {
        conn->tls = nm_tls_backend();
        /* The blocking drive of the step machine the event loop drives:
         * it waits (against the handshake budget) exactly where the async
         * path would return PENDING. The failure text is the connection's
         * (one author, and the wire tap already carries it), so this only
         * has to move it into the caller's info. */
        if (nm_connection_tls_handshake(conn, host) != NM_TRANSPORT_OK) {
            const char *d = nm_connection_last_error(conn);
            if (info) {
                info->status = NM_TRANSPORT_ERR_TLS;
                snprintf(info->detail, sizeof(info->detail), "%s",
                         *d ? d : "TLS handshake failed");
            }
            nm_connection_close(conn);
            return NULL;
        }
    }
    nm_wire_tap_connect(conn, host, port, mode);
    return conn;
}

NmConnection *nm_connect_async(const char *host, int port,
                               NmTransportMode mode, NmConnectInfo *info)
{
    if (tls_backend_guard(mode, info))
        return NULL;
    /* The TLS handshake is a PHASE of the step machine (one attempt
     * per step, the direction the backend asks for): the connect walk
     * and the handshake both stay off the UI thread here. */
    NmConnection *conn = nm_socket_connect_async(host, port, info);
    if (!conn) {
        nm_wire_tap_error(NULL, "connect", info ? info->detail : "");
        return NULL;
    }
    if (mode == NM_TRANSPORT_TLS) {
        conn->tls = nm_tls_backend();
        /* tls_ctx is created by nm_connection_step on completion. */
    }
    return conn;
}

const char *nm_connection_last_error(const NmConnection *conn)
{
    return conn ? conn->err_detail : "";
}

NmSource nm_connection_interest(NmConnection *conn)
{
    /* A connection's handle is always a socket: a descriptor on
     * POSIX, a Windows SOCKET (which WSAEventSelect binds). */
#ifdef _WIN32
    NmSource i = { -1, 0, NM_SRC_SOCKET };
#else
    NmSource i = { -1, 0, NM_SRC_FD };
#endif
    if (!conn || conn->fd < 0)
        return i;
    i.handle = (intptr_t)conn->fd;
    switch (conn->phase) {
    case NM_CONN_CONNECTING:
        i.flags = NM_INTEREST_WRITE; /* writability = completion */
        break;
    case NM_CONN_HANDSHAKE:
        /* The backend's declared direction, and nothing else. A
         * connected socket is writable almost always, so a standing
         * WRITE here would busy-loop the runtime; READ is the safe
         * default a backend that reported nothing gets. */
        i.flags = conn->hs_want_write ? NM_INTEREST_WRITE : NM_INTEREST_READ;
        break;
    case NM_CONN_SENDING:
        /* Both: the server may start replying mid-send; the send
         * drains on writability. */
        i.flags = NM_INTEREST_READ | NM_INTEREST_WRITE;
        break;
    case NM_CONN_READING:
    case NM_CONN_IDLE:
    default:
        /* READING with a request on the wire: wait for the response.
         * IDLE after nm_connect (blocking) with no request queued:
         * nothing to wait for — READ would busy-loop on EOF. */
        i.flags = conn->phase == NM_CONN_READING ? NM_INTEREST_READ : 0;
        if (i.flags == 0)
            i.handle = -1;
        break;
    }
    return i;
}

/* The BLOCKING drive of the handshake step machine: the event loop's
 * nm_connection_step is the other one, and this is that machine with the
 * wait moved inside. The two drives exist because the same states have to
 * serve a loop that owns its waits (the TUI) and a one-shot caller that
 * does not (the ask path, a catalog fetch); one implementation means the
 * blocking path cannot drift into a second handshake.
 *
 * The fd is flipped non-blocking (best effort) for the drive, because a
 * step must never sit inside recv(): the wait between attempts is the
 * budget's (nm_socket_wait_ready_ms, ms <= 0 = no deadline — the
 * `handshake_timeout = off` spelling) and nothing else's. The mode the
 * caller had is restored on the way out; a Windows socket subscribed with
 * WSAEventSelect refuses the flip back and is already non-blocking, which
 * is why the restore is best-effort.
 *
 * A connection with no queued request (which is every caller of this:
 * nm_request queues after nm_connect) comes out IDLE; a handshake already
 * done is a no-op. */
NmTransportStatus nm_connection_tls_handshake(NmConnection *conn,
                                              const char *host)
{
    if (!conn || !conn->tls)
        return conn ? NM_TRANSPORT_OK : NM_TRANSPORT_ERR_SOCKET;
    if (conn->phase != NM_CONN_HANDSHAKE && conn->tls_ctx)
        return NM_TRANSPORT_OK; /* already handshaken */

    int owner_blocking = !conn->nonblocking;
    if (owner_blocking)
        nm_socket_set_nonblocking(conn); /* sets conn->nonblocking */
    conn->phase = NM_CONN_HANDSHAKE;
    conn->hs_t0 = nm_monotonic_seconds();
    conn->hs_want_write = 0;

    /* The phase is the state: the step leaves it on completion or failure
     * (which is also how a step that chained the queued request's first
     * drain is recognised as done), and the loop condition reads that
     * instead of trying to interpret one status for two things. */
    int failed = 0;
    while (conn->phase == NM_CONN_HANDSHAKE) {
        NmTransportStatus s = conn_handshake_step(conn);
        if (s != NM_TRANSPORT_PENDING && s != NM_TRANSPORT_OK) {
            failed = 1; /* ERR_TLS: the reason is on the connection */
            break;
        }
        if (conn->phase != NM_CONN_HANDSHAKE)
            break; /* done (possibly with a queued request's first drain) */
        /* Still handshaking: the attempt wants the fd, and hs_want_write
         * is the direction it asked for. */
        int left = nm_handshake_left(conn->hs_t0,
                                     nm_connection_handshake_timeout_ms());
        if (left < 0)
            continue; /* spent between the step and here: the step names it */
        if (!nm_socket_wait_ready_ms(conn->fd, conn->hs_want_write, left)) {
            /* The wait was bounded by the budget, so "did the budget run
             * out, or did the socket fail?" is a sub-millisecond rounding
             * question at this point — the answer the old per-backend
             * loops gave, and the reason a spent budget must keep its one
             * spelling: with a budget set, re-check through the step (its
             * nm_handshake_left test is the authority; a genuine expiry
             * fails there with nm_handshake_timeout_reason). With `off`
             * (left == 0, an indefinite wait) only a socket-layer failure
             * can have ended it. */
            if (nm_connection_handshake_timeout_ms() > 0)
                continue;
            conn_fail(conn, "tls", NM_TRANSPORT_ERR_TLS,
                      "TLS handshake with %s failed: %s",
                      host ? host : conn->tls_host,
                      "connection failed during the TLS handshake");
            conn->phase = NM_CONN_IDLE;
            failed = 1;
            break;
        }
    }

    if (owner_blocking) {
        nm_socket_set_blocking(conn->fd);
        conn->nonblocking = 0;
    }
    return failed ? NM_TRANSPORT_ERR_TLS : NM_TRANSPORT_OK;
}

NmTransportStatus nm_connection_step(NmConnection *conn)
{
    if (!conn || conn->fd < 0)
        return NM_TRANSPORT_ERR_SOCKET;

    switch (conn->phase) {
    case NM_CONN_CONNECTING:
    {
        /* Bounded address walk: the attempt at conn_addr_idx is
         * probed (1 = connected, 0 = in flight, -1 = failed). An
         * in-flight attempt that has burned the per-address budget
         * (a black-holed address: no RST, no SYN-ACK — an IPv6
         * address on an IPv4-only network) is abandoned for the next
         * one; the walk reports that with a tap notice, so the UI can
         * say something instead of going silent for a minute. */
        int w = nm_socket_connect_walk(conn);
        if (w == 0)
            return NM_TRANSPORT_PENDING;
        if (w < 0) {
            char detail[NM_ERR_DETAIL_MAX];
            snprintf(detail, sizeof(detail), "%s",
                     conn->err_detail[0] ? conn->err_detail : "connect failed");
            /* The walk is over: leave CONNECTING, or the deadline seam
             * (nm_connection_wait_ms) keeps reporting "budget spent" and
             * a caller that keeps stepping would never see the end. */
            conn->phase = NM_CONN_IDLE;
            conn_fail(conn, "connect", NM_TRANSPORT_ERR_SOCKET, "%s", detail);
            return NM_TRANSPORT_ERR_SOCKET;
        }
        nm_connection_set_connect_error(NULL); /* connected: clear the notice */
        /* Connect complete: the address walk's part is over (no probe
         * target), and the next phase takes over — the TLS handshake's
         * first attempt here, or the queued request's first drain. The
         * bare hostname (no port) is what the handshake uses: SNI/cert
         * verification. */
        conn->addr_len = 0;
        if (conn->tls) {
            conn->phase = NM_CONN_HANDSHAKE;
            conn->hs_t0 = nm_monotonic_seconds();
            conn->hs_want_write = 0;
            return conn_handshake_step(conn);
        }
        conn->phase = conn->req_len > 0 ? NM_CONN_SENDING : NM_CONN_IDLE;
        if (conn->phase == NM_CONN_SENDING)
            return nm_socket_step_send(conn);
        return NM_TRANSPORT_OK;
    }
    case NM_CONN_HANDSHAKE:
        /* ONE attempt (see conn_handshake_step): PENDING means the loop
         * waits on the interest nm_connection_interest now declares, and
         * nm_connection_wait_ms hands it the budget as a deadline. */
        return conn_handshake_step(conn);
    case NM_CONN_SENDING:
        return nm_socket_step_send(conn);
    case NM_CONN_READING:
        return NM_TRANSPORT_OK; /* caller drives nm_read_body */
    default:
        return NM_TRANSPORT_OK; /* IDLE: nothing in flight */
    }
}

/* The reuse verdict: the RESPONSE's, never a caller's guess. A
 * connection is reusable only when the body reached a real FRAMING
 * end (derived — nm_socket_body_framing_end), nothing failed, the
 * response allowed it (reuse_ok, computed inline in parse_head), and
 * no bytes sit undelivered. Callers hand the connection back and this
 * decides; there is no boolean for a caller to get wrong. */
int nm_connection_reusable(const NmConnection *conn)
{
    if (!conn || conn->fd < 0 || conn->err != NM_TRANSPORT_OK)
        return 0;
    if (!nm_socket_body_framing_end(conn))
        return 0;
    return conn->reuse_ok && conn->pending_len == 0 &&
           conn->scratch_len == 0;
}

/* ---------------------------------------------------------------- */
/* The idle pool (the keep-alive seam)                               */
/* ---------------------------------------------------------------- */

/* Four slots, one idle connection per key, no allocation (the
 * memory-reuse principle: the pool is a fixed array in the process,
 * like the addr_cache's table). Touched only by the client thread —
 * the app is single-threaded, and a canned server's thread never
 * calls into the transport. */
#define NM_POOL_SLOTS 4

typedef struct NmPoolSlot
{
    NmConnection *conn; /* NULL = free */
    double idle_at;     /* monotonic seconds, stamped at release */
} NmPoolSlot;

static NmPoolSlot g_pool[NM_POOL_SLOTS];

/* The key: the connection's own fields, so no key strings are stored
 * or compared beyond them (mode is the TLS pointer's presence — a
 * blocking connection never reaches the pool, and an async TLS
 * connection carries its backend from acquire time). */
static int pool_key_matches(const NmConnection *c, const char *host, int port,
                            NmTransportMode mode)
{
    if (c->port != port)
        return 0;
    if ((mode == NM_TRANSPORT_TLS) != (c->tls != NULL))
        return 0;
    return strcmp(c->tls_host, host ? host : "") == 0;
}

/* This connection's idle window: the policy's `keepalive_idle`,
 * tightened by the LAST response's `Keep-Alive: timeout=N` hint (the
 * hint loses its margin; 0 = no hint = the policy's window). */
static int pool_window_ms(const NmConnection *conn)
{
    int ms = nm_connection_keepalive_idle_ms();
    if (conn->ka_hint_s > 0) {
        int hint = conn->ka_hint_s * 1000 - NM_KEEPALIVE_HINT_MARGIN_MS;
        if (hint < ms)
            ms = hint > 0 ? hint : 0;
    }
    return ms;
}

NmConnection *nm_connection_acquire(const char *host, int port,
                                    NmTransportMode mode,
                                    NmConnectInfo *info)
{
    if (info) {
        info->status = NM_TRANSPORT_OK;
        info->detail[0] = '\0';
    }
    if (host && nm_connection_keepalive_on()) {
        double now = nm_monotonic_seconds();
        for (int i = 0; i < NM_POOL_SLOTS; i++) {
            NmConnection *c = g_pool[i].conn;
            if (!c || !pool_key_matches(c, host, port, mode))
                continue;
            double idle_ms = (now - g_pool[i].idle_at) * 1000.0;
            if (idle_ms > (double)pool_window_ms(c))
                continue; /* outside the window: leave it, evict later */
            /* Pop: the caller drives the exchange from here. IDLE,
             * already handshaken, non-blocking, xchg keeps counting. */
            g_pool[i].conn = NULL;
            g_pool[i].idle_at = 0;
            c->redial_ok = 1;
            return c;
        }
    }
    /* Nothing (or the policy off): a fresh dial, nm_connect_async's
     * contract unchanged. */
    return nm_connect_async(host, port, mode, info);
}

void nm_connection_release(NmConnection *conn)
{
    if (!conn)
        return;
    /* The blocking transport stays out of the pool by construction:
     * its connections are born blocking and a shelve would hand a
     * step-driven caller a socket that blocks. */
    if (conn->nonblocking && nm_connection_keepalive_on() &&
        nm_connection_reusable(conn)) {
        int same = -1, free_slot = -1, oldest = 0;
        for (int i = 0; i < NM_POOL_SLOTS; i++) {
            if (!g_pool[i].conn) {
                if (free_slot < 0)
                    free_slot = i;
                continue;
            }
            if (pool_key_matches(g_pool[i].conn, conn->tls_host, conn->port,
                                 conn->tls ? NM_TRANSPORT_TLS
                                           : NM_TRANSPORT_PLAIN)) {
                same = i; /* one idle conn per key: the older one goes */
                break;
            }
        }
        int target;
        if (same >= 0) {
            nm_connection_close(g_pool[same].conn);
            target = same;
        } else if (free_slot >= 0) {
            target = free_slot;
        } else {
            for (int i = 1; i < NM_POOL_SLOTS; i++)
                if (g_pool[i].idle_at < g_pool[oldest].idle_at)
                    oldest = i;
            nm_connection_close(g_pool[oldest].conn);
            target = oldest;
        }
        /* The verdict is derived, not the phase; IDLE is what an
         * acquired-but-not-yet-queued connection reports (interest
         * 0) until its next request flips it to SENDING. */
        conn->phase = NM_CONN_IDLE;
        g_pool[target].conn = conn;
        g_pool[target].idle_at = nm_monotonic_seconds();
        return;
    }
    nm_connection_close(conn);
}

void nm_connection_pool_flush(void)
{
    for (int i = 0; i < NM_POOL_SLOTS; i++) {
        if (g_pool[i].conn) {
            nm_connection_close(g_pool[i].conn);
            g_pool[i].conn = NULL;
        }
        g_pool[i].idle_at = 0;
    }
}

size_t nm_response_headers_copy(const NmConnection *conn,
                                NmResponseHeader *out, size_t cap)
{
    if (!conn || !out || cap == 0)
        return 0;
    size_t n = conn->resp_hdr_n < cap ? conn->resp_hdr_n : cap;
    memcpy(out, conn->resp_hdrs, n * sizeof(NmResponseHeader));
    return n;
}

NmTransportStatus nm_request_queue(NmConnection *conn, const char *method,
                                   const char *path,
                                   const NmRequestHeader *headers,
                                   size_t n_headers, const char *body,
                                   size_t body_len)
{
    if (!conn)
        return NM_TRANSPORT_ERR_PROTOCOL;
    /* One exchange at a time on one socket: a connection that is
     * neither fresh (CONNECTING/HANDSHAKE — the caller queues before
     * the dial completes and the step machine drains it in order) nor
     * idle-after-a-complete-exchange refuses a queue. An exchange
     * still in flight (SENDING, or READING with an unread body) would
     * interleave two exchanges on one wire. */
    if (conn->phase == NM_CONN_SENDING ||
        (conn->phase == NM_CONN_READING &&
         !nm_socket_body_framing_end(conn))) {
        conn_fail(conn, "queue", NM_TRANSPORT_ERR_PROTOCOL,
                  "queue refused: an exchange is still in flight");
        return NM_TRANSPORT_ERR_PROTOCOL;
    }
    NmTransportStatus st = nm_socket_request_queue(conn, method, path,
                                                   headers, n_headers, body,
                                                   body_len);
    if (st != NM_TRANSPORT_OK)
        return st;
    /* Correlation now, and only on success: the (conn, xchg) pair the
     * head/stream/error lines will carry exists for a request that
     * was actually queued. The event still carries the app's
     * constructed headers — serialization only copied them. */
    conn->xchg++;
    nm_wire_tap_request(conn, method, path, headers, n_headers, body,
                        body_len);
    /* A CONNECTED socket is fed here, never by a readiness event. A
     * queue that leaves `SENDING` with the request still unsent tells
     * the loop to wait for writability — and on Windows that wait can
     * never end: WSAEventSelect's FD_WRITE is EDGE-triggered (the
     * socket's FIRST connect, or a send that hit WSAEWOULDBLOCK and
     * later succeeded), so a pooled socket that connected rounds ago
     * signals nothing, and nothing was sent so FD_READ cannot fire
     * either. The round then sat until its inactivity deadline aborted
     * it (`no response for 10000 ms`) — the first request after every
     * tool phase, i.e. the first one on a reused connection. POSIX's
     * level-triggered poll masked it: a writable socket is ready at
     * once. The blocking drive has always worked this way
     * (nm_socket_request_send is queue + drain); this is the same rule
     * for the step drive, so `PENDING` from here means exactly what it
     * means elsewhere: a real would-block (room is a genuine event), or
     * a stale-reuse redial in flight. A fresh dial is not drained: its
     * phase is CONNECTING/HANDSHAKE and the step machine owns it. */
    if (conn->phase == NM_CONN_SENDING)
        st = nm_connection_step(conn);
    return st;
}

void nm_connection_close(NmConnection *conn)
{
    if (!conn)
        return;
    if (conn->tls_ctx && conn->tls && conn->tls->close) {
        /* The close is a write (a close_notify record), and the peer
         * may be gone: guarded with `failed` = 1 because the vtable's
         * close returns void. Nothing else can have posted SIGPIPE
         * while the mask is on, so the drain is exactly what keeps a
         * dead peer from killing us on the way out. */
        NmSigpipeGuard sp;
        nm_sigpipe_guard_enter(&sp);
        conn->tls->close(conn->tls_ctx);
        nm_sigpipe_guard_leave(&sp, 1);
    }
    nm_socket_shutdown(conn->fd);
    free(conn->resp.content_type);
    free(conn->req_buf);
    nm_inflate_free(conn->gz);
    free(conn);
}

NmTransportStatus nm_connection_set_recv_timeout(NmConnection *conn,
                                                 int seconds)
{
    return nm_socket_set_recv_timeout(conn, seconds);
}

NmTransportStatus nm_request(NmConnection *conn, const char *method,
                             const char *path, const NmRequestHeader *headers,
                             size_t n_headers, const char *body, size_t body_len)
{
    return nm_socket_request(conn, method, path, headers, n_headers, body,
                             body_len);
}

NmTransportStatus nm_request_send(NmConnection *conn, const char *method,
                                  const char *path,
                                  const NmRequestHeader *headers,
                                  size_t n_headers, const char *body,
                                  size_t body_len)
{
    return nm_socket_request_send(conn, method, path, headers, n_headers,
                                  body, body_len);
}

const NmResponse *nm_response(NmConnection *conn)
{
    return conn ? &conn->resp : NULL;
}

/* Case-insensitive ASCII name equality (no strcasecmp: the house style
 * hand-rolls it, chat_app.c's precedent, so no platform shim is
 * needed). */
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

const char *nm_response_header(const NmConnection *conn, const char *name)
{
    if (!conn || !name)
        return NULL;
    for (size_t i = 0; i < conn->resp_hdr_n; i++)
        if (hdr_name_eq(conn->resp_hdrs[i].name, name))
            return conn->resp_hdrs[i].value;
    return NULL;
}

/* ---------------------------------------------------------------- */
/* The gzip exchange (the decoder rides below nm_read_body)         */
/* ---------------------------------------------------------------- */

/* Classify and stamp an inflater reason (the always-set contract): OOM maps to
 * ERR_NOMEM; everything else is a protocol violation — the peer answered with
 * something this build refuses to decode. Borrowed statics from the module. */
static void gz_stamp_error(NmConnection *conn, const char *why)
{
    conn->err = strcmp(why ? why : "", NM_INFLATE_E_OOM) == 0
                    ? NM_TRANSPORT_ERR_NOMEM
                    : NM_TRANSPORT_ERR_PROTOCOL;
    snprintf(conn->err_detail, sizeof(conn->err_detail), "%s",
             why ? why : "gzip decode failed");
    nm_wire_tap_error(conn, "body", conn->err_detail);
}

/* One read step of an ARMED (gzip-encoded) exchange. The untouched inner reader
 * keeps every framing verdict correct — Content-Length counts COMPRESSED octets,
 * chunked de-chunks — and here its returned bytes are wire bytes: they are fed
 * to the decoder, and the caller receives decoded output. Decoded bytes the
 * decoder holds between calls stay held (the caller's buffer pace never bounds
 * them); finish() runs once at the framing end and verifies the stream ended
 * where it should. The same vocabulary as nm_read_body: >0 data, 0 complete,
 * -1 error (stamped + tapped), -2 would-block (only when nothing was produced).
 */
static long gz_exchange(NmConnection *conn, char *buf, size_t buf_len)
{
    size_t prod = 0; /* decoded bytes handed over THIS call */
    const char *ier = NULL;
    for (;;) {
        long d = nm_inflate_drain(conn->gz, (uint8_t *)buf + prod,
                                  buf_len - prod, &ier);
        if (d < 0) {
            gz_stamp_error(conn, ier);
            return -1;
        }
        if (d > 0) {
            prod += (size_t)d;
            if (prod == buf_len)
                return (long)prod;
            continue; /* drain again: the decoder may hold more */
        }
        /* Nothing held over: either verified-complete or input-needed. */
        if (conn->gz_end_checked)
            return (long)prod;
        long n = nm_socket_read_body(conn, (char *)conn->gz_stage,
                                     sizeof(conn->gz_stage));
        if (n == NM_READ_WOULD_BLOCK)
            return prod > 0 ? (long)prod : NM_READ_WOULD_BLOCK;
        if (n < 0)
            return -1; /* the inner stamped and tapped its own reason */
        if (n == 0) {
            /* Framing end: verify the stream ONCE, then hand over whatever
             * remains (a re-entry after this returns 0 forever — the
             * exchange is complete). */
            if (nm_inflate_finish(conn->gz, &ier)) {
                gz_stamp_error(conn, ier);
                return -1;
            }
            conn->gz_end_checked = 1;
            continue;
        }
        if (nm_inflate_feed(conn->gz, conn->gz_stage, (size_t)n, &ier)) {
            gz_stamp_error(conn, ier);
            return -1;
        }
        /* loop: drain what the feed decoded */
    }
}

long nm_read_body(NmConnection *conn, char *buf, size_t buf_len)
{
    if (!conn || !buf || buf_len == 0)
        return -1;
    if (conn->gz)
        return gz_exchange(conn, buf, buf_len);
    long n = nm_socket_read_body(conn, buf, buf_len);
    /* A head parsed INSIDE this call can arm the gzip decoder and leave
     * the compressed body bytes pending in scratch. Re-drive the wrapper
     * here so WOULD-BLOCK only ever means "nothing buffered, wait for the
     * fd": the event loop may never see another FD_READ (the head parse
     * already consumed every byte from the socket). */
    if (n == NM_READ_WOULD_BLOCK && conn->gz)
        return gz_exchange(conn, buf, buf_len);
    return n;
}

NmTransportStatus nm_connection_set_nonblocking(NmConnection *conn)
{
    return nm_socket_set_nonblocking(conn);
}

int nm_connection_fd(NmConnection *conn)
{
    return nm_socket_fd(conn);
}

int nm_connection_wait_ms(const NmConnection *conn)
{
    return nm_socket_wait_ms(conn);
}

int nm_socket_source_kind(void)
{
#ifdef _WIN32
    return NM_SRC_SOCKET;
#else
    return NM_SRC_FD;
#endif
}

#ifdef _WIN32
/* The mixed-set poll slice: a Windows wait set holding both sockets and
 * waitable handles cannot be waited on in one call, so the sockets get
 * the select and the handles are polled between slices (≤ 20 wakeups/s,
 * only while a background job is live). */
#define NM_SRC_MIXED_SLICE_MS 50

/* The set-size bound: the source pool is 32 (nacre's TUI_IO_SOURCE_MAX),
 * and WaitForMultipleObjects refuses more than 64. */
#define NM_SRC_WAIT_MAX 64

/* select() over the socket sources of `set`: 0 = ready, 1 = timed out
 * (or interrupted, which the caller re-loops), -1 = error / nothing to
 * wait on. */
static int wait_sockets_w32(const NmSource *const *set, size_t n,
                            int timeout_ms)
{
    fd_set r, w;
    FD_ZERO(&r);
    FD_ZERO(&w);
    int any = 0;
    for (size_t i = 0; i < n; i++) {
        if (set[i]->handle < 0 || set[i]->flags == 0)
            continue;
        if (set[i]->flags & NM_INTEREST_READ)
            FD_SET((SOCKET)set[i]->handle, &r);
        if (set[i]->flags & NM_INTEREST_WRITE)
            FD_SET((SOCKET)set[i]->handle, &w);
        any = 1;
    }
    if (!any)
        return -1;
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rc = select(0, &r, &w, NULL, &tv);
    if (rc > 0)
        return 0;
    if (rc == 0)
        return 1;
    /* A WSAEINTR (a console event, a signal) is a spurious wake: report
     * it as a timeout and let the caller's loop come back. */
    return WSAGetLastError() == WSAEINTR ? 1 : -1;
}
#endif

/* Blocking wait for the first ready source in `set`, up to `timeout_ms`:
 * 0 = a source is ready, 1 = timeout, -1 = error / nothing to wait on.
 * Every kind is handled — a POSIX fd, a Windows SOCKET, a Windows
 * HANDLE (a job's auto-reset event).  This is the ONE readiness wait for
 * the BLOCKING drives (ask mode's turn pump, a tool's direct-call pump,
 * a one-shot fetch); the event-driven path never reaches it (nacre owns
 * that wait).  A timeout is a normal answer, not a failure: the caller
 * loops and re-checks its deadline, which is what keeps a silent peer
 * (and a silent child) bounded. */
int nm_source_wait_any(const NmSource *set, size_t n, int timeout_ms)
{
    if (!set || n == 0 || timeout_ms < 0)
        return -1;

#ifdef _WIN32
    /* A Windows set can hold SOCKETs and waitable HANDLEs at once, and
     * NO single call waits on both (select takes no events,
     * WaitForMultipleObjects takes no sockets).  All-sockets and
     * all-handles get one call each; a MIXED set gives the sockets a
     * slice of select and polls the handles between slices — the
     * streaming path keeps its immediate wakeups, and a job's event
     * (which only needs "the child must not block") is serviced at
     * ≤ NM_SRC_MIXED_SLICE_MS. */
    if (n > NM_SRC_WAIT_MAX)
        return -1;
    HANDLE hs[NM_SRC_WAIT_MAX];
    const NmSource *socks[NM_SRC_WAIT_MAX];
    size_t nh = 0, ns = 0;
    for (size_t i = 0; i < n; i++) {
        if (set[i].handle < 0 || set[i].flags == 0)
            continue;
        if (set[i].kind == NM_SRC_HANDLE)
            hs[nh++] = (HANDLE)set[i].handle;
        else
            socks[ns++] = &set[i];
    }
    if (nh == 0 && ns == 0)
        return -1;
    if (nh == 0)
        return wait_sockets_w32(socks, ns, timeout_ms);
    if (ns == 0) {
        DWORD w = WaitForMultipleObjects((DWORD)nh, hs, FALSE,
                                         (DWORD)timeout_ms);
        if (w == WAIT_TIMEOUT)
            return 1;
        return w == WAIT_FAILED ? -1 : 0;
    }
    int left = timeout_ms;
    for (;;) {
        int slice = left < NM_SRC_MIXED_SLICE_MS ? left : NM_SRC_MIXED_SLICE_MS;
        int rc = wait_sockets_w32(socks, ns, slice);
        if (rc == 0)
            return 0;
        if (rc < 0)
            return -1;
        DWORD w = WaitForMultipleObjects((DWORD)nh, hs, FALSE, 0);
        if (w != WAIT_TIMEOUT)
            return w == WAIT_FAILED ? -1 : 0;
        if (left <= slice)
            return 1; /* the budget is spent */
        left -= slice;
    }
#else
    /* POSIX: every kind is a pollable descriptor, so the set is native
     * and the wait is exact (the pool is 32 sources, far under
     * FD_SETSIZE). */
    fd_set r, w;
    FD_ZERO(&r);
    FD_ZERO(&w);
    int maxfd = -1;
    int any = 0;
    for (size_t i = 0; i < n; i++) {
        if (set[i].handle < 0 || set[i].flags == 0)
            continue;
        int fd = (int)set[i].handle;
        if (set[i].flags & NM_INTEREST_READ)
            FD_SET(fd, &r);
        if (set[i].flags & NM_INTEREST_WRITE)
            FD_SET(fd, &w);
        if (fd > maxfd)
            maxfd = fd;
        any = 1;
    }
    if (!any)
        return -1;
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rc;
    do {
        rc = select(maxfd + 1, &r, &w, NULL, &tv);
    } while (rc < 0 && errno == EINTR); /* a SIGWINCH lands mid-wait */
    if (rc > 0)
        return 0;
    return rc == 0 ? 1 : -1;
#endif
}
