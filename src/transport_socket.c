/* transport_socket.c - Winsock/BSD socket layer + HTTP/1.1 framing
 *
 * Portable across Linux/macOS/Windows: the only platform seams are
 * nm_socket_connect_async (WSAStartup on Windows, getaddrinfo everywhere)
 * and nm_socket_shutdown (closesocket vs close). HTTP/1.1 + chunked
 * decoding is written by hand — no regex, character-level parsing
 * (mudlark principle).
 *
 * Memory model (memory-reuse principle): every buffer lives in the
 * NmConnection for the connection's lifetime. The head-scan scratch
 * (scratch) and the dechunk window are state fields, not locals —
 * nothing is allocated per read, per chunk, or per event.
 *
 * Event-driven shape (phase-4 constraint): nm_socket_read_body is a
 * pure "pull some decoded bytes" step — the phase-1 ask driver calls
 * it in a loop, but the loop lives in the caller, never in here.
 * The dechunker is a byte-at-a-time state machine so a future nacre
 * readable-callback can feed it the same way tests do.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h> /* LLONG_MAX: the strict Content-Length's overflow */

#include "transport_internal.h"

#include "conf.h" /* the store the machinery reads (no proxies) */

#include "inflate.h" /* the decoder the head's verdict arms */

#include "addr_cache.h"  /* the name service's answers, remembered */
#include "addr_policy.h" /* the connect policy's address predicate */

/* The transport-side ceiling on TOTAL decoded output of one exchange: the
 * decompression-bomb backstop for a gzip body. Production callers keep
 * tighter budgets anyway — the fetch caps count DECODED bytes (the wrapper
 * below nm_read_body hands those over), so this is the last line, not the
 * first. */
#define NM_GZIP_MAX_OUT (64u * 1024u * 1024u)

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/* The SIGPIPE seam: a socket whose peer has closed must answer EPIPE,
 * never take the process down. Included after the platform headers
 * because it needs <sys/socket.h> for SO_NOSIGPIPE. */
#include "sigpipe.h"

/* The one clock (clock.h) for the connect walk's per-attempt
 * budget. Included after winsock2.h on Windows (clock.h pulls in
 * <windows.h>, and winsock2.h must come first — house rule). */
#include "clock.h"

/* ---------------------------------------------------------------- */
/* Diagnostics                                                        */
/* ---------------------------------------------------------------- */

/* errno text for diagnostics ("" when errno is not set). Shared with
 * transport.c via transport_internal.h. */
const char *nm_sock_errstr(void)
{
#ifdef _WIN32
    static char buf[64];
    int e = WSAGetLastError();
    if (e == 0)
        return "";
    snprintf(buf, sizeof(buf), "WSA error %d", e);
    return buf;
#else
    return errno ? strerror(errno) : "";
#endif
}

/* Full definition lives in transport.c — this file needs field access,
 * so pull it in via the shared connection layout. */
#define NM_TRANSPORT_LAYOUT_HERE
#include "connection_layout.h"

/* The remembered address list is capped ABOVE the walk's cap on purpose
 * (a list pre-truncated to the walk's cap would take choices away from
 * the family ordering — see addr_cache.h), but the walk must still be
 * able to take its full list out of it. */
typedef char nm_addr_cache_covers_the_walk
    [(NM_ADDR_CACHE_MAX_ADDRS >= NM_CONNECT_MAX_ADDRS) ? 1 : -1];

/* Record a failure reason on the connection (always-set contract).
 * printf-shaped, capped at NM_ERR_DETAIL_MAX; the tail truncates
 * silently — it's a diagnostic, not data. */
static void conn_set_err_detail(NmConnection *conn, const char *fmt, ...)
{
    if (!conn)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(conn->err_detail, sizeof(conn->err_detail), fmt, ap);
    va_end(ap);
}

/* ----------------------------------------------------------------
 * Wire-tap stage tags + error emission
 * ---------------------------------------------------------------- */

/* Which seam a failure hit, decided by connection state: a completed
 * head means body-stage failures, a queued request means the head
 * was in flight, nothing queued is still connect. */
static const char *conn_stage(const NmConnection *conn)
{
    if (conn->body_started)
        return "body";
    if (conn->xchg > 0)
        return "head";
    return "connect";
}

/* Emit the wire-tap error line for a failure whose detail is
 * already stamped on the connection (callers set conn->err — the
 * ERR_* class is theirs to pick; this only names the reason and
 * fires the stage-tagged event). */
static void conn_tap_error(NmConnection *conn)
{
    nm_wire_tap_error(conn, conn_stage(conn), conn->err_detail);
}

/* ---------------------------------------------------------------- */
/* Socket lifecycle                                                  */
/* ---------------------------------------------------------------- */

#ifdef _WIN32
static int wsa_started = 0;

static int socket_init(void)
{
    if (!wsa_started) {
        WSADATA d;
        if (WSAStartup(MAKEWORD(2, 2), &d) != 0)
            return -1;
        wsa_started = 1;
    }
    return 0;
}
#else
static int socket_init(void)
{
    return 0;
}
#endif

/* The ONE place a TCP socket is opened: the per-fd platform options
 * ride here, so no later call site (the walk's
 * per-attempt arm, the async connect) can forget them. On BSD/macOS
 * that option is what keeps a write into a closed peer from raising
 * SIGPIPE inside a TLS backend's own write() — see sigpipe.h. The
 * other is close-on-exec: a socket that outlives one exchange (the
 * keep-alive pool) sits idle exactly while tools run, and children
 * inherit every descriptor today; a child holding the fd past our
 * close() never lets the peer see the FIN. Returns -1 with errno/WSA
 * error set, exactly like socket(). */
static int nm_socket_open(int fam)
{
#ifdef _WIN32
    /* Plain socket() creates an INHERITABLE handle by default; the
     * WSASocket flag is the one place inheritance is refused. */
    int fd = (int)WSASocketW(fam, SOCK_STREAM, IPPROTO_TCP, NULL, 0,
                             WSA_FLAG_OVERLAPPED |
                                 WSA_FLAG_NO_HANDLE_INHERIT);
#else
#ifdef SOCK_CLOEXEC
    int fd = socket(fam, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#else
    int fd = socket(fam, SOCK_STREAM, IPPROTO_TCP);
#endif
    /* Belt and braces: where SOCK_CLOEXEC does not exist, and as
     * insurance where it does, FD_CLOEXEC lands either way. */
    int fl = fcntl(fd, F_GETFD);
    if (fl >= 0)
        (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
#endif
    if (fd < 0)
        return -1;
    /* Best effort: where the option does not exist this is a no-op, and
     * where it does, a refusal (EBADF, ENOPROTOOPT) means the platform
     * is not what the header describes — the transport's own writes are
     * guarded independently, so the fd is still usable. */
    (void)nm_socket_quiet_sigpipe(fd);
    return fd;
}

/* The Host header value for `host` at `port` over plain or TLS: the bare
 * host when the port is the scheme's default (80 plain, 443 TLS) and
 * host:port otherwise — RFC 7230's host[:port] authority, minus the
 * default port every server fills in anyway. An IPv6 literal is bracketed
 * (RFC 3986) so the colons inside it cannot be mistaken for the port
 * colon. `tls` is the connection's verdict at request time (the transport
 * attaches the backend after the dial), so the header is built when the
 * request serializes, not at connect. Returns 0 on success, -1 when the
 * host is empty, carries a byte a header line cannot (control, space) or
 * does not fit `cap`. */
int nm_host_header_value(const char *host, int port, int tls, char *out,
                         size_t cap)
{
    if (!out || cap == 0)
        return -1;
    out[0] = '\0';
    if (!host || !*host)
        return -1;
    for (const char *p = host; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c == 0x7f)
            return -1;
    }
    int default_port = tls ? (port == 443) : (port == 80);
    int n;
    if (default_port)
        n = snprintf(out, cap, "%s", host);
    else if (strchr(host, ':'))
        n = snprintf(out, cap, "[%s]:%d", host, port);
    else
        n = snprintf(out, cap, "%s:%d", host, port);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    return 0;
}

/* Allocate + fill a connection around an existing fd (the connect path). */
static long g_conn_seq; /* wire-tap correlation ids: monotonic, never reused */

static NmConnection *nm_socket_conn_new(int fd, const char *host, int port)
{
    NmConnection *conn = calloc(1, sizeof(NmConnection));
    if (!conn) {
        nm_socket_shutdown(fd);
        return NULL;
    }
    conn->fd = fd;
    conn->port = port;
    conn->phase = NM_CONN_IDLE;
    conn->resp.content_len = -1;
    conn->conn_id = ++g_conn_seq;
    conn->xchg = 0; /* bumped per queued request (1-based) */
    /* The bare name: SNI + certificate verification reject a ported
     * form, and the Host header is built from it at request time
     * (nm_host_header_value: the scheme decides whether the port rides
     * along, and the scheme is not known until the TLS backend is
     * attached). */
    snprintf(conn->tls_host, sizeof(conn->tls_host), "%s",
             host ? host : "");
    return conn;
}

/* Flip a socket non-blocking (portable). */
static int socket_set_nonblocking(int fd)
{
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0 ? 0 : -1;
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ? -1 : 0;
#endif
}

/* ---------------------------------------------------------------- */
/* The bounded connect walk                                          */
/* ---------------------------------------------------------------- */

/* Address-family text for the walk's diagnostics — the shared
 * vocabulary (nm_family_name), mapped from a sockaddr's family. */
static const char *addr_family_name(const struct sockaddr_storage *a)
{
    if (a->ss_family == AF_INET6)
        return nm_family_name(NM_FAMILY_V6);
    if (a->ss_family == AF_INET)
        return nm_family_name(NM_FAMILY_V4);
    return "address";
}

/* ---------------------------------------------------------------- */
/* The address-family skip latch (see transport.h)                    */
/* ---------------------------------------------------------------- */

/* The connect walk's family state lives in the config store
 * (conf.h), NOT in transport globals: `family_skip` (bool) is the
 * user's POLICY — the ONE switch, gating both earning and honouring
 * the latch — and `skip_families` (a family set) is the latch the walk
 * writes on the store's RUNTIME layer. The transport resolves both at
 * the point of use and keeps no copy; with no store installed (a unit
 * test with no config) the policy is off and nothing is latched. */
int nm_connection_family_skip(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_bool(c, NM_CFG_KEY_FAMILY_SKIP, 0) : 0;
}

int nm_connection_skipped_families(void)
{
    NmConfig *c = nm_config_store();
    if (!c)
        return 0;
    return nm_family_mask(
        nm_config_resolve(c, NM_CFG_KEY_SKIP_FAMILIES, NULL));
}

static int family_bit(int af)
{
    if (af == AF_INET)
        return NM_FAMILY_V4;
    if (af == AF_INET6)
        return NM_FAMILY_V6;
    return 0;
}

/* The skip decision AT connection completion: the walk abandoned at
 * least one family's address (each burned the budget — silence), and
 * an address of a DIFFERENT family has just answered. That
 * combination is the only evidence worth latching on: the peer is
 * reachable, one family reaches it, another does not. A walk that
 * failed everywhere proves nothing (the host may be down), so it
 * latches nothing. The latch is silent: the app re-reads
 * nm_connection_skipped_families and prints its own line, the same
 * way it re-reads the connect error. It is written to the store's
 * RUNTIME layer, so /config shows and can reset it.
 *
 * A fallback-tail address (one already in the latch) burning its
 * budget re-records a family that is already there — `~cur` drops it —
 * so walking the tail never re-earns anything. */
static void note_family_skips(NmConnection *conn, int winner_af)
{
    NmConfig *c = nm_config_store();
    if (!c || !conn->conn_abandoned_fams)
        return;
    int wbit = family_bit(winner_af);
    if (!wbit)
        return; /* the winner is not one of the families we judge */
    int cur = nm_connection_skipped_families();
    int new_skips = conn->conn_abandoned_fams & ~cur & ~wbit;
    if (!new_skips)
        return;
    /* The POLICY decides: `family_skip` off (the default) never
     * latches. */
    if (!nm_connection_family_skip())
        return;
    int mask = cur | new_skips;
    char name[32];
    snprintf(name, sizeof(name), "%s", nm_family_name(mask));
    nm_config_runtime_set(c, NM_CFG_KEY_SKIP_FAMILIES, name);
}

/* Is this family's address DEFERRED to the walk's tail? The latch IS
 * the decision, but the `family_skip` POLICY is the one switch: off
 * (the default) means a latched family is inert — neither earned (see
 * note_family_skips) nor honoured here, so a `skip_families` value
 * left in a config file cannot outvote the policy. An address of an
 * unrecognized family is never deferred. */
static int family_skip_allowed(int af)
{
    int bit = family_bit(af);
    if (!bit || !nm_connection_family_skip())
        return 0;
    return (nm_connection_skipped_families() & bit) ? 1 : 0;
}

/* Resolve host:port into conn->conn_addrs (the first
 * NM_CONNECT_MAX_ADDRS of the resolver's order — see the header on why
 * the order is the only sane policy). Addresses whose family the walk
 * has been told to skip do NOT disappear: they move to the TAIL, after
 * the un-skipped ones, and are dialled when those fail. That is the
 * latch's "hint, never a veto" rule (transport.h) — wrong evidence (one
 * address of some other host going silent) costs a budget, never a
 * host, and a name whose only address is of the latched family (a
 * 127.0.0.1 literal, an IPv6-only service) stays reachable. Returns 0
 * on success, -1 on failure (err_detail stamped).
 *
 * The list comes from the table when the table has it and from the name
 * service otherwise (addr_cache.h), and either way it lands in the same
 * array and passes through the same ordering loop below — a remembered
 * answer and a fresh one cannot drift apart, and the latch stays the
 * walk's per-walk decision rather than something a cache froze. */
int nm_socket_resolve_addrs(NmConnection *conn, const char *host, int port)
{
    /* The resolver's order, before the pass below reorders it. The walk
     * dials at most NM_CONNECT_MAX_ADDRS of these (the tie is asserted
     * where the connection layout is pulled in), so one array is enough
     * for both. */
    struct sockaddr_storage list[NM_ADDR_CACHE_MAX_ADDRS];
    unsigned list_lens[NM_ADDR_CACHE_MAX_ADDRS];

    /* The walk starts HERE: drop the previous walk's state (the
     * abandoned-family set included — the header's invariant is "in
     * THIS walk", which only the one-walk-per-connection allocation
     * discipline enforced before). */
    conn->conn_abandoned_fams = 0;
    conn->conn_deferred_addrs = 0;
    memset(conn->conn_attempt_reason, 0, sizeof(conn->conn_attempt_reason));

    int n_list =
        nm_addr_cache_get(host, port, list, list_lens, NM_ADDR_CACHE_MAX_ADDRS);
    if (n_list == 0) {
        char portstr[8];
        snprintf(portstr, sizeof(portstr), "%d", port);
        struct addrinfo hints, *res = NULL, *ai;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        int grc = getaddrinfo(host, portstr, &hints, &res);
        if (grc != 0 || !res) {
            conn_set_err_detail(conn, "DNS: %s: %s", host,
                                grc != 0 ? gai_strerror(grc) : "no addresses");
            return -1;
        }
        for (ai = res; ai && n_list < NM_ADDR_CACHE_MAX_ADDRS; ai = ai->ai_next) {
            if ((size_t)ai->ai_addrlen > sizeof(struct sockaddr_storage))
                continue;
            memcpy(&list[n_list], ai->ai_addr, ai->ai_addrlen);
            list_lens[n_list] = (unsigned)ai->ai_addrlen;
            n_list++;
        }
        freeaddrinfo(res);
        if (n_list == 0) {
            conn_set_err_detail(conn, "DNS: %s: no usable addresses", host);
            return -1;
        }
        /* Ask once, not once per round: a turn's rounds, its tool rounds,
         * a catalog fetch and the retry after a failure all dial this same
         * name, and the walk gets a fresh connection each time. A failed
         * resolve stores nothing, so a name service that comes back is
         * believed immediately. */
        nm_addr_cache_put(host, port, list, list_lens, n_list);
    }

    /* The connect policy filters the resolved list per connection (the
     * cache keeps the resolver's full answer, so a public address and a
     * private one for the same name cannot drift apart across dials).
     * Drop non-public addresses; a host with none left fails with the
     * named reason, and mixed answers keep only the public ones. */
    if (conn->connect_policy & NM_CONNECT_POLICY_PUBLIC_ONLY) {
        int kept = 0;
        for (int i = 0; i < n_list; i++) {
            const struct sockaddr_storage *a = &list[i];
            int public = 0;
            if (a->ss_family == AF_INET) {
                const struct sockaddr_in *sin =
                    (const struct sockaddr_in *)a;
                unsigned char b[4];
                memcpy(b, &sin->sin_addr.s_addr, sizeof(b));
                public = nm_addr_is_public(4, b);
            } else if (a->ss_family == AF_INET6) {
                const struct sockaddr_in6 *sin6 =
                    (const struct sockaddr_in6 *)a;
                public = nm_addr_is_public(6, sin6->sin6_addr.s6_addr);
            }
            if (!public)
                continue;
            if (kept != i) {
                list[kept] = list[i];
                list_lens[kept] = list_lens[i];
            }
            kept++;
        }
        if (kept == 0) {
            conn_set_err_detail(conn, "non-public address refused for %s",
                                host);
            return -1;
        }
        n_list = kept;
    }

    /* Two passes over the resolver's order: the kept addresses first
     * (pass 0), the latched family's addresses as the fallback tail
     * (pass 1). The cap bounds the whole walk, so a name that resolves
     * to more than NM_CONNECT_MAX_ADDRS addresses keeps the kept ones
     * first — the tail is the part that overflows, which is the right
     * side to lose. */
    int n = 0;
    int kept = 0;
    for (int deferred = 0; deferred <= 1; deferred++) {
        for (int i = 0; i < n_list && n < NM_CONNECT_MAX_ADDRS; i++) {
            if (family_skip_allowed(list[i].ss_family) != deferred)
                continue; /* pass 0 keeps, pass 1 defers */
            memcpy(&conn->conn_addrs[n], &list[i], list_lens[i]);
            conn->conn_addr_lens[n] = list_lens[i];
            n++;
        }
        if (!deferred)
            kept = n;
    }
    conn->conn_deferred_addrs = n - kept;
    if (n == 0) {
        conn_set_err_detail(conn, "DNS: %s: no usable addresses", host);
        return -1;
    }
    /* The un-skipped addresses come first; if the latch covered every
     * one of them the walk starts on the fallback tail, which
     * conn_deferred_addrs = n reports (the walk's failure summary
     * names the latch as the explanation — see walk_fail). */
    conn->conn_n_addrs = n;
    conn->conn_addr_idx = 0;
    return 0;
}

/* Start attempt `idx`: close the socket the previous attempt left,
 * open a fresh one, put connect() in flight non-blocking, and stamp
 * the monotonic attempt start. Returns 0 when the attempt is in
 * flight (or already connected synchronously), -1 when even the
 * socket could not be created. */
void nm_socket_arm_attempt(NmConnection *conn, int idx)
{
    if (conn->fd >= 0)
        nm_socket_shutdown(conn->fd);
    conn->fd = -1;
    conn->conn_addr_idx = idx;
    conn->conn_attempt_t0 = nm_monotonic_seconds();
    if (idx < 0 || idx >= conn->conn_n_addrs)
        return;
    int fam = conn->conn_addrs[idx].ss_family;
    int fd = nm_socket_open(fam);
    if (fd < 0)
        return;
    if (socket_set_nonblocking(fd) != 0) {
        nm_socket_shutdown(fd);
        return;
    }
    conn->fd = fd;
    conn->addr_len = conn->conn_addr_lens[idx];
    connect(fd, (struct sockaddr *)&conn->conn_addrs[idx], conn->addr_len);
    /* Whether EINPROGRESS or an immediate verdict, the probe below
     * classifies it — the two-stage probe tolerates both. */
}

/* Human text of the current attempt's target, for err_detail. */
static void target_text(const NmConnection *conn, char *out, size_t cap)
{
    const char *host = conn->tls_host[0] ? conn->tls_host : "?";
    if (conn->conn_n_addrs > 0 && conn->conn_addr_idx >= 0 &&
        conn->conn_addr_idx < conn->conn_n_addrs) {
        snprintf(out, cap, "%s (%s)", host,
                 addr_family_name(&conn->conn_addrs[conn->conn_addr_idx]));
    } else {
        snprintf(out, cap, "%s", host);
    }
}

/* Numeric text of attempt `idx`: "104.18.2.3 (IPv4)". The exhaustion
 * summary needs this — two A records of one family are distinguished by
 * their address, which target_text's "<host> (IPv4)" cannot do. */
static void attempt_text(const NmConnection *conn, int idx, char *out,
                         size_t cap)
{
    if (idx < 0 || idx >= conn->conn_n_addrs) {
        snprintf(out, cap, "%.90s",
                 conn->tls_host[0] ? conn->tls_host : "?");
        return;
    }
    char addr[64];
    addr[0] = '\0';
    const struct sockaddr_storage *a = &conn->conn_addrs[idx];
    if (getnameinfo((const struct sockaddr *)a, (socklen_t)conn->conn_addr_lens[idx],
                    addr, (socklen_t)sizeof(addr), NULL, 0,
                    NI_NUMERICHOST) != 0)
        addr[0] = '\0';
    if (addr[0])
        snprintf(out, cap, "%s (%s)", addr, addr_family_name(a));
    else
        snprintf(out, cap, "%.80s (%s)",
                 conn->tls_host[0] ? conn->tls_host : "?",
                 addr_family_name(a));
}

/* Remember why attempt `idx` was abandoned, for walk_fail's summary.
 * `reason` is the bare cause (errno text, the budget verdict), never the
 * "connect host: " prefix. */
static void record_attempt_reason(NmConnection *conn, int idx,
                                  const char *reason)
{
    if (!conn || idx < 0 || idx >= NM_CONNECT_MAX_ADDRS)
        return;
    char at[96];
    attempt_text(conn, idx, at, sizeof(at));
    snprintf(conn->conn_attempt_reason[idx],
             sizeof(conn->conn_attempt_reason[idx]), "%.50s: %.40s", at,
             reason && *reason ? reason : "failed");
}

/* A dead peer reached AFTER the connect probe said "connected" (macOS
 * 26's re-connect hint can answer 0/EISCONN before SO_ERROR carries the
 * RST) fails in SEND or READ, not in the walk. Such a failure is still
 * a failure of the DIAL, so it names the target the same way the walk's
 * "connect <target>: ..." details do: the always-set contract's reason
 * must never be a bare "read: Connection reset by peer". Capture the
 * errno-derived reason BEFORE calling this — target_text's snprintf
 * may touch errno. */
static void conn_target_detail(NmConnection *conn, const char *stage,
                               const char *reason)
{
    char target[300];
    target_text(conn, target, sizeof(target));
    conn_set_err_detail(conn, "%s %s: %s", stage, target, reason);
}

/* The NM_FAMILY_* bit of attempt `idx` (0 when the index is out of the
 * walk or the address is of no family we judge) — the walk's own
 * vocabulary for the notice event. */
static int attempt_family_bit(const NmConnection *conn, int idx)
{
    if (idx < 0 || idx >= conn->conn_n_addrs)
        return 0;
    return family_bit(conn->conn_addrs[idx].ss_family);
}

/* Exhaustion report: every address in the walk failed or went silent.
 * The detail names the host, the number of attempts and EACH attempt's
 * address, family and cause (record_attempt_reason). The per-attempt
 * notices only reach the UI wire tap, so a tool worker's error text —
 * this string — must carry the whole walk on its own. A walk that
 * consisted ENTIRELY of the latch's fallback tail says so: "the host is
 * down" and "the host is reachable only over the family you told me to
 * skip" are different stories, and the second one is the user's own
 * setting talking. */
static void walk_fail(NmConnection *conn)
{
    char target[300];
    target_text(conn, target, sizeof(target));
    /* Join the recorded reasons in address order (the walk visits them
     * so). A list that will not fit ends with a marker instead of a
     * silently cut reason. */
    char list[200];
    size_t used = 0;
    list[0] = '\0';
    int cut = 0;
    for (int i = 0; i < conn->conn_n_addrs && i < NM_CONNECT_MAX_ADDRS; i++) {
        const char *r = conn->conn_attempt_reason[i];
        if (!r[0])
            continue;
        const char *sep = used ? "; " : "";
        size_t sl = strlen(sep);
        size_t rl = strlen(r);
        if (used + sl + rl + 5 > sizeof(list)) { /* "; ..." + NUL */
            cut = 1;
            break;
        }
        memcpy(list + used, sep, sl);
        used += sl;
        memcpy(list + used, r, rl);
        used += rl;
        list[used] = '\0';
    }
    if (cut) {
        memcpy(list + used, "; ...", 5);
        used += 5;
        list[used] = '\0';
    }
    /* The latch's own tail, named when it was the whole walk. */
    char note[96];
    note[0] = '\0';
    if (conn->conn_deferred_addrs == conn->conn_n_addrs)
        snprintf(note, sizeof(note),
                 " (skipped family %s — all of them dialled anyway)",
                 nm_family_name(nm_connection_skipped_families()));
    /* Compose through the capped store helper: a long host or reason is
     * expected to overrun NM_ERR_DETAIL_MAX, and conn_set_err_detail's
     * vsnprintf truncates the tail by contract (a diagnostic, not data). */
    if (list[0])
        conn_set_err_detail(conn, "connect %s: all %d attempt%s failed — %s%s",
                            target, conn->conn_n_addrs,
                            conn->conn_n_addrs == 1 ? "" : "s", list, note);
    else
        conn_set_err_detail(conn, "connect %s: all %d attempt%s failed%s",
                            target, conn->conn_n_addrs,
                            conn->conn_n_addrs == 1 ? "" : "s", note);
    conn->addr_len = 0;
    nm_connection_set_connect_error(conn->err_detail);
}

/* Is the per-address budget spent? (The black-hole detector — every
 * attempt that is still EALREADY/EWOULDBLOCK past this is moved on.) */
static int attempt_budget_spent(const NmConnection *conn)
{
    return (nm_monotonic_seconds() - conn->conn_attempt_t0) * 1000.0 >=
           (double)nm_connection_connect_timeout_ms();
}

/* See nm_connection_wait_ms (transport.h). Two phases have an
 * interest-less wait to hand the loop: the connect walk's CONNECTING (a
 * black-holed address never signals, so the per-address budget has to
 * arrive as a deadline) and the TLS HANDSHAKE (a peer that completes the
 * TCP handshake and then says nothing never signals either, so the
 * handshake budget does). Everything else is purely interest-driven. */
int nm_socket_wait_ms(const NmConnection *conn)
{
    if (!conn)
        return -1;
    if (conn->phase == NM_CONN_HANDSHAKE) {
        /* nm_handshake_left's vocabulary is 0 = no budget
         * (`handshake_timeout = off`), < 0 = spent, > 0 = ms left; the
         * seam's is -1 = nothing to wait for, 0 = due now. So: no budget
         * is purely interest-driven, a spent budget is due now (the next
         * step names the timeout), and the rest is the ms left — with
         * nm_handshake_left's 1 ms floor keeping a spent budget from
         * reading as an unbounded wait. */
        int left = nm_handshake_left(conn->hs_t0,
                                     nm_connection_handshake_timeout_ms());
        return left < 0 ? 0 : (left == 0 ? -1 : left);
    }
    if (conn->phase != NM_CONN_CONNECTING)
        return -1;
    int budget = nm_connection_connect_timeout_ms();
    double left =
        (double)budget - (nm_monotonic_seconds() - conn->conn_attempt_t0) * 1000.0;
    if (left <= 0)
        return 0; /* spent: the next step advances the walk */
    if (left > (double)budget)
        return budget; /* clock skew / not armed: never overshoot */
    /* A sub-millisecond remainder must NOT truncate to 0: 0 means
     * "due now" to the caller (the tick steps on it), but a step with
     * 0.9 ms of budget still unspent finds the attempt in flight and
     * does nothing — and a tick-driven loop waits 0 ms before asking
     * again, so the budget is never crossed and the walk spins
     * forever. agent.c's inactivity deadline carries the same guard;
     * report 1 ms and wake again instead. */
    int ms = (int)left;
    if (ms == 0)
        ms = 1;
    return ms;
}

/* Advance from the attempt at conn_addr_idx to the next address.
 * Fires the connect-walk notice (the UI's "trying the next address"
 * line) exactly once per re-arm, naming the attempt that was
 * abandoned (0-based — walk_next is called before the index moves on)
 * AND its family, which the event carries so no reader has to look it
 * up in walk state. Returns 0 if a new attempt is in flight, -1 when
 * the walk is exhausted. */
static int walk_next(NmConnection *conn)
{
    if (conn->conn_addr_idx + 1 < conn->conn_n_addrs)
        nm_wire_tap_connect_retry(conn, conn->tls_host, conn->port,
                                  conn->conn_addr_idx, conn->conn_n_addrs,
                                  attempt_family_bit(conn, conn->conn_addr_idx));
    conn->conn_addr_idx++;
    if (conn->conn_addr_idx >= conn->conn_n_addrs)
        return -1;
    nm_socket_arm_attempt(conn, conn->conn_addr_idx);
    return conn->fd >= 0 ? 0 : walk_next(conn);
}

/* One step of the CONNECTING phase machine: 1 = connected, 0 = still
 * in flight (or re-armed on the next address), -1 = all failed.
 *
 * The loop is what makes the walk transparent to the caller: an
 * address that fails instantly (refused) or that burned its budget is
 * replaced within the same step, so the phase machine only ever sees
 * "in flight" or "connected" — except for the final verdict, which
 * carries the summary. */
int nm_socket_connect_walk(NmConnection *conn)
{
    for (;;) {
        if (conn->fd < 0)
            nm_socket_arm_attempt(conn, conn->conn_addr_idx);
        if (conn->fd < 0) {
            /* Capture the error text before target_text(): its
             * snprintf may touch errno. */
            const char *reason = nm_sock_errstr();
            char target[300];
            target_text(conn, target, sizeof(target));
            conn_set_err_detail(conn, "socket for %s: %s", target, reason);
            record_attempt_reason(conn, conn->conn_addr_idx, reason);
            if (walk_next(conn) == 0)
                continue;
            walk_fail(conn);
            return -1;
        }
        int probe = nm_socket_connect_probe(conn);
        if (probe == 1) {
            note_family_skips(conn, conn->conn_addrs[conn->conn_addr_idx]
                                        .ss_family);
            conn->addr_len = 0;
            return 1;
        }
        if (probe < 0) {
            /* An INSTANT failure (refused, unreachable) is not
             * evidence about the family: a refusal means the family
             * does reach the peer. Only silence — the budget — is. */
            /* Capture the probe's verdict before target_text():
             * its snprintf may touch errno. */
            const char *reason = nm_sock_errstr();
            char target[300];
            target_text(conn, target, sizeof(target));
            conn_set_err_detail(conn, "connect %s: %s", target, reason);
            record_attempt_reason(conn, conn->conn_addr_idx, reason);
            if (walk_next(conn) == 0)
                continue;
            walk_fail(conn);
            return -1;
        }
        /* In flight. A black-holed address (no RST, no SYN-ACK) never
         * fails — the budget is what moves the walk on. Note the
         * abandoned FAMILY: this is a candidate for the skip latch,
         * but not evidence yet — the host may simply be down. The
         * latch fires when another family answers (below). */
        if (attempt_budget_spent(conn)) {
            conn->conn_abandoned_fams |=
                (unsigned)attempt_family_bit(conn, conn->conn_addr_idx);
            char target[300];
            target_text(conn, target, sizeof(target));
            /* Name the knob: the budget is per address and configurable,
             * and a tool worker sees only this line — "timed out after
             * 750 ms" alone reads like the request's own deadline. */
            char why[80];
            snprintf(why, sizeof(why), "timed out after %d ms (connect_timeout)",
                     nm_connection_connect_timeout_ms());
            conn_set_err_detail(conn, "connect %s: %s", target, why);
            record_attempt_reason(conn, conn->conn_addr_idx, why);
            if (walk_next(conn) == 0)
                continue;
            walk_fail(conn);
            return -1;
        }
        return 0;
    }
}

/* Wait for readiness in one direction with a deadline — the TLS
 * handshake's wait (the backends run on a non-blocking fd, so the
 * handshake's own loop is what turns "no bytes yet" into a budget).
 * ms <= 0 = no deadline (the `handshake_timeout = off` spelling).
 * EINTR is retried: a SIGWINCH (the TUI resizing mid-handshake) must
 * not read as a spent budget. */
int nm_socket_wait_ready_ms(int fd, int for_write, int ms)
{
    if (fd < 0)
        return 0;
    fd_set fds;
    struct timeval tv;
    struct timeval *tvp = NULL;
    if (ms > 0) {
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        tvp = &tv;
    }
    for (;;) {
        FD_ZERO(&fds);
#ifdef _WIN32
        FD_SET((SOCKET)fd, &fds);
        int rc = for_write ? select(0, NULL, &fds, NULL, tvp)
                           : select(0, &fds, NULL, NULL, tvp);
#else
        FD_SET(fd, &fds);
        int rc = for_write ? select(fd + 1, NULL, &fds, NULL, tvp)
                           : select(fd + 1, &fds, NULL, NULL, tvp);
#endif
        if (rc >= 0)
            return rc > 0 ? 1 : 0;
        if (errno != EINTR)
            return 0;
    }
}

/* The dial on an EXISTING connection: resolve (the addr_cache makes a
 * repeat free), arm attempt 0, phase CONNECTING. The async connect
 * calls it on a fresh connection today; the stale-reuse redial calls
 * it later on a connection whose exchange died before a response
 * byte — by then its fd and TLS context are closed and the retained
 * req_buf drains after the (new) handshake. The walk state is the
 * caller's to have reset; only what THIS dial owns is set here.
 * Returns 0 or -1 (err_detail stamped, never tapped — a caller that
 * closes on it taps "connect"). */
static int begin_dial(NmConnection *conn)
{
    conn->addr_len = 0; /* the walk's "attempt in flight" flag */
    if (nm_socket_resolve_addrs(conn, conn->tls_host, conn->port) != 0)
        return -1;
    nm_socket_arm_attempt(conn, 0);
    if (conn->fd < 0) {
        conn_set_err_detail(conn, "socket (attempt 1): %s", nm_sock_errstr());
        return -1;
    }
    conn->phase = NM_CONN_CONNECTING;
    return 0;
}

/* Async connect: non-blocking socket, connect() in flight, the rest
 * of the address list kept on the connection so the CONNECTING phase
 * can move on when one address is black-holed (the bounded walk —
 * see nm_connect_async's contract in transport.h). */
NmConnection *nm_socket_connect_async(const char *host, int port,
                                      unsigned policy, NmConnectInfo *info)
{
    if (info) {
        info->status = NM_TRANSPORT_OK;
        info->detail[0] = '\0';
    }
    if (socket_init() != 0) {
        if (info) {
            info->status = NM_TRANSPORT_ERR_SOCKET;
            snprintf(info->detail, sizeof(info->detail),
                     "WSAStartup failed");
        }
        return NULL;
    }

    int fd = nm_socket_open(AF_INET);
    if (fd < 0) {
        if (info) {
            info->status = NM_TRANSPORT_ERR_SOCKET;
            snprintf(info->detail, sizeof(info->detail),
                     "socket: %s", nm_sock_errstr());
        }
        return NULL;
    }
    NmConnection *conn = nm_socket_conn_new(fd, host, port);
    if (!conn) {
        if (info) {
            info->status = NM_TRANSPORT_ERR_NOMEM;
            snprintf(info->detail, sizeof(info->detail), "out of memory");
        }
        return NULL;
    }
    conn->connect_policy = policy;
    if (begin_dial(conn) != 0) {
        if (info) {
            info->status = NM_TRANSPORT_ERR_SOCKET;
            snprintf(info->detail, sizeof(info->detail), "%s",
                     nm_connection_last_error(conn));
        }
        nm_connection_set_connect_error(nm_connection_last_error(conn));
        nm_connection_close(conn);
        return NULL;
    }
    return conn;
}

/* Completion probe for the CONNECTING phase. Platform-divergent,
 * because the platforms disagree on how an async connect reports
 * completion AND failure:
 *
 *  - POSIX: SO_ERROR is the truth about a FINISHED attempt — the
 *    socket carries the refusal (ECONNREFUSED and friends) the
 *    moment the RST lands, and it is the only channel that says so
 *    on every kernel. The re-connect is only a hint about the
 *    state, and it is not a reliable one: macOS 26 answers a
 *    re-connect on a REFUSED socket with 0 (or EISCONN) — "connected"
 *    — where the older kernels answered the refusal itself. A probe
 *    that trusts the re-connect turns a refusal into a live
 *    connection, and the first write into a dead peer (SIGPIPE on
 *    macOS). So the socket's own error is asked FIRST, and the
 *    re-connect only separates "connected" from "still in flight".
 *  - Winsock/MSYS2: a FAILED non-blocking connect keeps answering
 *    WSAEWOULDBLOCK on re-connect forever, and on MSYS2 SO_ERROR
 *    can stay 0 past the RST — neither channel carries the
 *    refusal. Winsock's one deterministic channel is select():
 *    a failed connect reports in the EXCEPTION set (exceptfds),
 *    and SO_ERROR IS set once select has flagged it. So the probe
 *    is select(w, e) on a 0-timeout: exception = failed (read
 *    SO_ERROR for the reason), write = completed (verify SO_ERROR
 *    in case completion carried an error), neither = in flight.
 *
 * Returns: 1 = connected, 0 = still in flight, -1 = failed. */
int nm_socket_connect_probe(NmConnection *conn)
{
    if (!conn || conn->fd < 0 || conn->addr_len == 0)
        return -1;
#ifdef _WIN32
    fd_set w, e;
    struct timeval tv = { 0, 0 };
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(conn->fd, &w);
    FD_SET(conn->fd, &e);
    if (select(0, NULL, &w, &e, &tv) == SOCKET_ERROR)
        return -1;
    if (FD_ISSET(conn->fd, &e)) {
        /* Failed: SO_ERROR carries the reason once select flagged. */
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl);
        (void)soerr; /* the reason is diagnostic; the verdict is fail */
        return -1;
    }
    if (FD_ISSET(conn->fd, &w)) {
        /* Writable: completed — but completion can carry an error. */
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl);
        if (soerr != 0)
            return -1;
        return 1;
    }
    return 0; /* neither set: still genuinely in flight */
#else
    if (conn->conn_addr_idx < 0 || conn->conn_addr_idx >= conn->conn_n_addrs)
        return -1;
    /* The socket's own error first: a refusal is recorded there the
     * moment the RST lands, and it is the one channel that says so on
     * every kernel. errno carries the reason out to the detail. */
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr != 0) {
        errno = soerr;
        return -1; /* the attempt failed; SO_ERROR has the reason */
    }
    /* The hint: the re-connect separates "connected" from "in flight".
     * Its positive answer is not trusted on its own: macOS 26 answers a
     * re-connect on a socket whose refusal landed AFTER the SO_ERROR
     * read above with 0 (or EISCONN) — "connected" — instead of the
     * refusal, so a probe that only asks connect() hands a dead dial to
     * SEND (the walk's notice never fires and the exchange fails). The
     * PEER is the ground truth: a socket with no peer is not connected,
     * whatever connect() answered, and the attempt fails here so the
     * walk moves on to the next address. */
    int rc = connect(conn->fd,
                     (struct sockaddr *)&conn->conn_addrs[conn->conn_addr_idx],
                     conn->addr_len);
    if (rc == 0 || errno == EISCONN) {
        struct sockaddr_storage peer;
        socklen_t plen = sizeof(peer);
        if (getpeername(conn->fd, (struct sockaddr *)&peer, &plen) == 0)
            return 1;
        /* No peer: the refusal raced the probe. Report its own reason
         * (SO_ERROR may still carry it) rather than getpeername's
         * ENOTCONN, so the failure detail names the refusal. */
        int after = 0;
        socklen_t al = sizeof(after);
        getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &after, &al);
        errno = after ? after : ECONNREFUSED;
        return -1;
    }
    if (errno != EALREADY)
        return -1; /* POSIX: the re-connect carries the failure */
    return 0;      /* genuinely still in flight */
#endif
}

/* ---------------------------------------------------------------- */
/* Request serialization                                             */
/* ---------------------------------------------------------------- */

/* Owned request buffer (memory-reuse principle): the serialized
 * request lives in the connection itself — one allocation per
 * connection, grown geometrically, reused across request rounds.
 * The per-request malloc/free of the old ReqBuf died with this. */
static int rb_reserve(NmConnection *conn, size_t extra)
{
    if (conn->req_len + extra <= conn->req_cap)
        return 0;
    size_t nc = conn->req_cap ? conn->req_cap : 1024;
    while (nc < conn->req_len + extra)
        nc *= 2;
    char *ns = realloc(conn->req_buf, nc);
    if (!ns)
        return -1;
    conn->req_buf = ns;
    conn->req_cap = nc;
    return 0;
}

static int rb_put(NmConnection *conn, const char *s, size_t n)
{
    if (rb_reserve(conn, n) != 0)
        return -1;
    memcpy(conn->req_buf + conn->req_len, s, n);
    conn->req_len += n;
    return 0;
}

static int rb_puts(NmConnection *conn, const char *s)
{
    return rb_put(conn, s, strlen(s));
}

/* One field, at its exact length: the buffer is growable, so there is
 * no length to guess. It used to format into a 512-byte stack scratch
 * and SILENTLY drop the tail — a request line past 511 bytes (a
 * percent-encoded UTF-8 query is 3 bytes per character, so ~165 of
 * them) went on the wire without its ` HTTP/1.1` and with the next
 * header glued onto it, and the peer can only answer 400. The same
 * cut hit any header past the cap (a long bearer token). Measure,
 * reserve, then format into place. */
static int rb_printf(NmConnection *conn, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return -1;
    }
    if (rb_reserve(conn, (size_t)n + 1) != 0) {
        va_end(ap2);
        return -1;
    }
    vsnprintf(conn->req_buf + conn->req_len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    conn->req_len += (size_t)n;
    return 0;
}

/* Dechunk states (chunk_remaining holds the current chunk's bytes). */
enum
{
    CHUNK_SIZE,      /* reading hex size (extensions skipped to EOL) */
    CHUNK_SIZE_EXT,  /* after ';' in the size line: eat to EOL */
    CHUNK_DATA,      /* streaming chunk_remaining body bytes */
    CHUNK_DATA_CRLF, /* CR LF after the chunk data */
    CHUNK_TRAILER,   /* after the 0-chunk: lines until an empty one */
    CHUNK_DONE       /* final blank line seen: stream complete */
};

static int parse_head(NmConnection *conn);
static int head_pump(NmConnection *conn);
static int conn_redial(NmConnection *conn, const char *reason);

/* Reset response state for a new exchange (called once the request
 * is queued — the head arrives through nm_read_body steps; the head
 * parser is resumable). */
static void reset_response_state(NmConnection *conn)
{
    conn->body_started = 0;
    conn->head_len = 0;
    conn->scratch_len = 0;
    conn->pending_len = 0;
    conn->body_read = 0;
    conn->chunk_state = CHUNK_SIZE;
    conn->chunk_remaining = 0;
    conn->trailer_line_empty = 1;
    conn->trailer_len = 0;
    conn->resp_hdr_n = 0;
    conn->resp_head_hdr_n = 0;
    conn->http_minor = 1;
    conn->content_encoding[0] = '\0';
    /* The armed decoder belongs to THIS exchange only: a pooled
     * connection carries no decode state into its next one. */
    nm_inflate_free(conn->gz);
    conn->gz = NULL;
    conn->gz_end_checked = 0;
    conn->reuse_ok = 0;
    conn->ka_hint_s = 0;
    conn->err = NM_TRANSPORT_OK;
    conn->err_detail[0] = '\0';
    free(conn->resp.content_type);
    conn->resp.content_type = NULL;
    conn->resp.status = 0;
    conn->resp.chunked = 0;
    conn->resp.content_len = -1;
}

/* The stale-reuse redial: one TRANSPARENT redial when a REUSED
 * connection fails before ANY response byte landed — a send failure,
 * or an EOF / read error with the head not started and nothing in the
 * scratch. Nothing at acquire time can see a FIN still in flight, and
 * the first send into a half-dead socket almost always SUCCEEDS (the
 * kernel takes the bytes, the peer answers RST/FIN), so the failure a
 * pool actually produces is this read-side one; without a transport
 * answer it would surface as a new user-visible "connection closed
 * before a response arrived" — a regression no fresh-dial-per-round
 * client has.
 *
 * Mechanism, IN PLACE on the same NmConnection: the channel closes
 * (the TLS close is a write — guarded), a new conn_id is minted (a
 * redial IS a new TCP connection), xchg restarts at 1, the response
 * state and the send offset reset, and the dial begins again — the
 * retained req_buf (the request bytes, already serialized) drains
 * after the connect and handshake. Callers see only a would-block and
 * a changed nm_connection_source; every step calls
 * nm_connection_step first.
 *
 * The OLD id gets ONE error line, stage "redial", naming both ids
 * (fired BEFORE the id flips, so the line carries the old conn and
 * xchg); the request anchor is re-fired under the NEW ids from
 * req_buf — method and path off the request line, the body tail,
 * headers empty (the caller's header array is long gone by redial
 * time, and the full request bytes are already on the record under
 * the old id). No new hook kind.
 *
 * Returns 1 = a redial is in flight (the caller reports a would-block
 * and keeps stepping); 0 = the trigger does not apply (the caller
 * reports the failure as before); -1 = the redial itself failed (the
 * reason is stamped + tapped; the caller reports the failure). One
 * redial per exchange: the flag clears here, so a second failure is
 * final. */
static int conn_redial(NmConnection *conn, const char *reason)
{
    if (!conn->redial_ok)
        return 0;
    /* The trigger's second half: NO response byte landed. A byte in
     * the scratch (a partial head) or a started body is a failure the
     * redial must not paper over. */
    if (conn->body_started || conn->head_len > 0 || conn->scratch_len > 0)
        return 0;
    conn->redial_ok = 0; /* one redial per exchange */
    long old_id = conn->conn_id;
    long new_id = ++g_conn_seq;
    char detail[NM_ERR_DETAIL_MAX];
    snprintf(detail, sizeof(detail),
             "reused connection %ld was dead before a response byte (%s); "
             "redialled as connection %ld",
             old_id, reason ? reason : "no response byte", new_id);
    nm_wire_tap_error(conn, "redial", detail); /* the OLD ids */
    /* The channel closes. The TLS close is a write (a close_notify
     * record) and the peer may be gone: guarded, like
     * nm_connection_close. */
    if (conn->tls_ctx && conn->tls && conn->tls->close) {
        NmSigpipeGuard sp;
        nm_sigpipe_guard_enter(&sp);
        conn->tls->close(conn->tls_ctx);
        nm_sigpipe_guard_leave(&sp, 1);
    }
    conn->tls_ctx = NULL;
    nm_socket_shutdown(conn->fd);
    conn->fd = -1;
    /* The new TCP connection: a new id, and this exchange is the
     * first one on it. */
    conn->conn_id = new_id;
    conn->xchg = 1;
    reset_response_state(conn);
    conn->req_off = 0; /* the retained req_buf drains after the dial */
    if (begin_dial(conn) != 0) {
        conn->err = NM_TRANSPORT_ERR_SOCKET;
        conn->phase = NM_CONN_IDLE;
        conn_tap_error(conn); /* stage "connect": nothing queued yet */
        return -1;
    }
    /* The request anchor under the NEW ids. */
    size_t line_len = 0;
    while (line_len < conn->req_len && conn->req_buf[line_len] != '\r' &&
           conn->req_buf[line_len] != '\n')
        line_len++;
    const char *m1 = line_len ? memchr(conn->req_buf, ' ', line_len) : NULL;
    const char *m2 =
        m1 ? memchr(m1 + 1, ' ', line_len - (size_t)(m1 + 1 - conn->req_buf))
           : NULL;
    if (m1 && m2) {
        char method[16];
        char path[512];
        size_t mlen = (size_t)(m1 - conn->req_buf);
        size_t plen = (size_t)(m2 - (m1 + 1));
        if (mlen < sizeof(method) && plen < sizeof(path)) {
            memcpy(method, conn->req_buf, mlen);
            method[mlen] = '\0';
            memcpy(path, m1 + 1, plen);
            path[plen] = '\0';
            const char *body = NULL;
            size_t body_len = 0;
            for (size_t i = 0; i + 4 <= conn->req_len; i++) {
                if (conn->req_buf[i] == '\r' && conn->req_buf[i + 1] == '\n' &&
                    conn->req_buf[i + 2] == '\r' &&
                    conn->req_buf[i + 3] == '\n') {
                    body = conn->req_buf + i + 4;
                    body_len = conn->req_len - (i + 4);
                    break;
                }
            }
            nm_wire_tap_request(conn, method, path, NULL, 0, body, body_len);
        }
    }
    return 1;
}

/* RFC 9110 §8.6: a request whose method does not anticipate content
 * carries no Content-Length. GET/HEAD only — a POST's zero-length body
 * is a claim about its framing and stays. */
static int method_bodyless(const char *method)
{
    return (strncasecmp(method, "GET", 3) == 0 && method[3] == '\0') ||
           (strncasecmp(method, "HEAD", 4) == 0 && method[4] == '\0');
}

NmTransportStatus nm_socket_request_queue(NmConnection *conn, const char *method,
                                          const char *path,
                                          const NmRequestHeader *headers,
                                          size_t n_headers, const char *body,
                                          size_t body_len)
{
    if (!conn || conn->fd < 0 || !method || !path)
        return NM_TRANSPORT_ERR_PROTOCOL;

    /* Serialize into the owned buffer: request line + headers +
     * body, all in one contiguous byte stream so the drain can
     * resume at any partial-send boundary. The wire policy lives HERE
     * (the keep-alive switch below is its neighbour): every request
     * carries `Accept-Encoding: gzip, deflate` — unconditional, no knob
     * — and the head's verdict refuses anything the decoder does not
     * speak. A body-less GET or HEAD carries no Content-Length (RFC
     * 9110 §8.6); every other request states its body length. */
    conn->req_len = 0;
    conn->req_off = 0;
    /* The Host header value: host[:port] per RFC 7230, the port dropped on
     * the scheme's default (80 plain, 443 TLS) and bracketed for an IPv6
     * literal (RFC 3986). Built here, not at connect, because the scheme
     * is what decides the default — the transport attaches the TLS
     * backend after the dial. The wire recorder reads the same value as
     * the request's authority. */
    if (nm_host_header_value(conn->tls_host, conn->port, conn->tls != NULL,
                             conn->host, sizeof(conn->host)) != 0)
        return NM_TRANSPORT_ERR_SEND;
    if (rb_printf(conn, "%s %s HTTP/1.1\r\n", method, path) != 0 ||
        rb_printf(conn, "Host: %s\r\n", conn->host) != 0 ||
        rb_puts(conn, "Accept-Encoding: gzip, deflate\r\n") != 0)
        return NM_TRANSPORT_ERR_SEND;
    for (size_t i = 0; i < n_headers; i++) {
        if (rb_printf(conn, "%s: %s\r\n", headers[i].name, headers[i].value) != 0)
            return NM_TRANSPORT_ERR_SEND;
    }
    if (!(method_bodyless(method) && (!body || body_len == 0))) {
        if (!body || body_len == 0) {
            if (rb_puts(conn, "Content-Length: 0\r\n") != 0)
                return NM_TRANSPORT_ERR_SEND;
        } else {
            if (rb_printf(conn, "Content-Length: %zu\r\n", body_len) != 0)
                return NM_TRANSPORT_ERR_SEND;
        }
    }
    /* The wire switch: off (the default) emits `Connection: close` —
     * today's bytes exactly; on omits the field (HTTP/1.1 defaults to
     * persistent) and the pool's release does the rest. The one place
     * the policy touches the wire. */
    if (rb_puts(conn, nm_connection_keepalive_on()
                          ? "\r\n"
                          : "Connection: close\r\n"
                            "\r\n") != 0)
        return NM_TRANSPORT_ERR_SEND;
    if (body && body_len && rb_put(conn, body, body_len) != 0)
        return NM_TRANSPORT_ERR_SEND;

    reset_response_state(conn);

    /* Phase: a connected socket goes straight to draining; an
     * async-connecting (or handshaking) socket waits for its phase to
     * finish first (the step machine runs phases in order, and stomping
     * CONNECTING/HANDSHAKE here would strand the walk or the handshake). */
    if (conn->phase != NM_CONN_CONNECTING &&
        conn->phase != NM_CONN_HANDSHAKE)
        conn->phase = NM_CONN_SENDING;
    return NM_TRANSPORT_OK;
}

/* Drain the owned request buffer: send what the socket accepts,
 * EAGAIN leaves the remainder for the next step. Returns OK when
 * the buffer is fully on the wire, PENDING when the socket is full,
 * ERR_SEND on failure. */
NmTransportStatus nm_socket_step_send(NmConnection *conn)
{
    while (conn->req_off < conn->req_len) {
        long n = nm_conn_write(conn, conn->req_buf + conn->req_off,
                               conn->req_len - conn->req_off);
        if (n > 0) {
            conn->req_off += (size_t)n;
            continue;
        }
        if (n == 0) {
            conn->err = NM_TRANSPORT_ERR_SEND;
            conn_target_detail(conn, "send", "wrote 0 bytes");
            conn_tap_error(conn);
            return NM_TRANSPORT_ERR_SEND;
        }
        /* n < 0: a would-block send (the fd is non-blocking and the
         * send window is full) means step again on writability. Plain
         * sockets report it via errno; TLS backends report it as the
         * NM_WRITE_WOULD_BLOCK sentinel (errno does not reflect the
         * TLS layer's buffer state). Anything else is a hard error —
         * and the redial's send-side trigger: a REUSED connection
         * whose first write fails hard, before any response byte, is
         * repaired the same way the read side is. */
        if (n == NM_WRITE_WOULD_BLOCK)
            return NM_TRANSPORT_PENDING;
        if (!conn->tls_ctx) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEWOULDBLOCK)
                return NM_TRANSPORT_PENDING;
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return NM_TRANSPORT_PENDING;
#endif
        }
        {
            int rd = conn_redial(conn, nm_sock_errstr());
            if (rd == 1)
                return NM_TRANSPORT_PENDING; /* the dial is in flight */
            if (rd < 0)
                return conn->err; /* the redial failed: reason on the conn */
        }
        conn->err = NM_TRANSPORT_ERR_SEND;
        {
            char reason[128];
            snprintf(reason, sizeof(reason), "%s", nm_sock_errstr());
            conn_target_detail(conn, "send", reason);
        }
        conn_tap_error(conn);
        return NM_TRANSPORT_ERR_SEND;
    }
    conn->phase = NM_CONN_READING;
    return NM_TRANSPORT_OK;
}

int nm_socket_fd(NmConnection *conn)
{
    return conn ? conn->fd : -1;
}

/* ---------------------------------------------------------------- */
/* Response head parsing + body streaming                           */
/* ---------------------------------------------------------------- */

/* Store one response header line ("Name: value") into the retained
 * set, trimmed, bounded. Used by BOTH the head parser (from its line
 * buffer) and the chunked trailer scanner (from trailer_line), so a
 * trailer is retained exactly like a head header and nm_response_header
 * reads either. Silently drops the header when the name is empty or
 * too long, or when the store is full (the cap bounds a verbose peer;
 * the retention contract in transport.h says the first N win). */
static void resp_hdr_store(NmConnection *conn, const char *line, size_t llen)
{
    if (conn->resp_hdr_n >= NM_RESPONSE_HEADERS_MAX)
        return;
    const char *colon = memchr(line, ':', llen);
    if (!colon)
        return; /* not a header line */
    size_t nlen = (size_t)(colon - line);
    const char *v = colon + 1;
    size_t vlen = llen - nlen - 1;
    while (nlen > 0 && (line[nlen - 1] == ' ' || line[nlen - 1] == '\t'))
        nlen--;
    while (vlen > 0 && (*v == ' ' || *v == '\t')) {
        v++;
        vlen--;
    }
    while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t'))
        vlen--;
    if (nlen == 0 || nlen >= NM_RESPONSE_HEADER_NAME_MAX)
        return;
    NmResponseHeader *h = &conn->resp_hdrs[conn->resp_hdr_n];
    memcpy(h->name, line, nlen);
    h->name[nlen] = '\0';
    if (vlen >= NM_RESPONSE_HEADER_VALUE_MAX)
        vlen = NM_RESPONSE_HEADER_VALUE_MAX - 1;
    memcpy(h->value, v, vlen);
    h->value[vlen] = '\0';
    conn->resp_hdr_n++;
}

/* Is `token` one of a header's comma-separated values (the value
 * space after "Name:")? Case-insensitive, whitespace-tolerant around
 * both the colon and the commas — the exact-one-space assumption the
 * old Transfer-Encoding match made is not the wire's guarantee. The
 * token list is the shape BOTH list headers use (Transfer-Encoding
 * today, Connection when the reuse verdict lands), so one helper
 * serves them. */
static int hdr_value_is(const char *line, size_t llen, size_t name_len,
                        const char *token)
{
    size_t tlen = strlen(token);
    size_t j = name_len; /* just past the colon */
    while (j < llen && (line[j] == ' ' || line[j] == '\t'))
        j++;
    while (j < llen) {
        size_t s = j;
        while (j < llen && line[j] != ',')
            j++;
        size_t e = j;
        while (s < e && (line[s] == ' ' || line[s] == '\t'))
            s++;
        while (e > s && (line[e - 1] == ' ' || line[e - 1] == '\t'))
            e--;
        if (e - s == tlen && strncasecmp(line + s, token, tlen) == 0)
            return 1;
        j++; /* past the comma */
    }
    return 0;
}

/* Grow the connection's response-head accumulator to hold at least
 * `need` bytes, capped at NM_RESPONSE_HEAD_MAX. First allocation is
 * 4096; growth doubles (capacity is reused across exchanges on a pooled
 * connection, like req_buf). Returns 0, or -1 on OOM. */
static int head_grow(NmConnection *conn, size_t need)
{
    if (need <= conn->head_cap)
        return 0;
    size_t cap = conn->head_cap ? conn->head_cap : 4096;
    while (cap < need && cap < NM_RESPONSE_HEAD_MAX) {
        if (cap > NM_RESPONSE_HEAD_MAX / 2) {
            cap = NM_RESPONSE_HEAD_MAX;
            break;
        }
        cap *= 2;
    }
    if (cap > NM_RESPONSE_HEAD_MAX)
        cap = NM_RESPONSE_HEAD_MAX;
    if (cap < need)
        return -1;
    char *p = realloc(conn->head, cap);
    if (!p)
        return -1;
    conn->head = p;
    conn->head_cap = cap;
    return 0;
}

/* Parse the response head from conn->head once the blank line is
 * present. Character-level, case-insensitive header names we care
 * about; everything else is skipped. Returns:
 *   0  head parsed, body bytes (if any) moved to scratch
 *   -1 need more bytes (head incomplete)
 *   -2 malformed head
 * Side effects: fills conn->resp (status, content_type, chunked,
 * content_len), sets http_minor, advances head-parsing state. */
static int parse_head(NmConnection *conn)
{
    char *s = conn->head;
    size_t n = conn->head_len;

    /* Find the blank line: \r\n\r\n (or tolerant \n\n). Scan
     * character-level; remember: scratch is NUL-safe but not
     * NUL-terminated — bound by n. */
    size_t head_end = 0;
    int found = 0;
    for (size_t i = 0; i + 1 < n; i++) {
        if (s[i] == '\n') {
            if (s[i + 1] == '\n') {
                head_end = i + 2; /* body starts after the bare LF */
                found = 1;
                break;
            }
            if (i + 3 < n + 1 && s[i + 1] == '\r' && s[i + 2] == '\n') {
                head_end = i + 3;
                found = 1;
                break;
            }
        }
    }
    if (!found)
        return -1;

    /* Status line: HTTP/1.x NNN reason */
    if (n < 12 || memcmp(s, "HTTP/1.", 7) != 0 || s[8] != ' ')
        return -2;
    if (s[7] < '0' || s[7] > '9')
        return -2;
    conn->http_minor = s[7] - '0';
    conn->resp.status = (s[9] - '0') * 100 + (s[10] - '0') * 10 + (s[11] - '0');
    if (conn->resp.status < 100 || conn->resp.status > 599)
        return -2;
    /* The verdict's default: HTTP/1.1 is persistent, HTTP/1.0 is not
     * (an explicit `Connection: keep-alive` flips it back). */
    conn->reuse_ok = conn->http_minor >= 1 ? 1 : 0;

    /* Headers: walk line by line to head_end. */
    conn->resp.chunked = 0;
    conn->resp.content_len = -1;
    free(conn->resp.content_type);
    conn->resp.content_type = NULL;

    size_t i = 0;
    /* skip the status line */
    while (i < head_end && s[i] != '\n')
        i++;
    i++; /* past \n */

    char line[1024];
    long long cl_seen = 0;
    int have_cl = 0;
    while (i < head_end) {
        size_t llen = 0;
        int overlong = 0;
        while (i < head_end && s[i] != '\n') {
            if (llen + 1 < sizeof(line))
                line[llen++] = s[i++];
            else {
                /* Skip the tail WHOLE: a line longer than the line
                 * buffer used to be split, and the remainder parsed
                 * as a phantom second header. Nothing a peer sends
                 * past 1 KiB is a header this client parses; skipping
                 * it is bounded and cannot desync the framing. */
                i++;
                overlong = 1;
            }
        }
        i++; /* past \n */
        /* strip trailing CR */
        while (llen > 0 && (line[llen - 1] == '\r' || line[llen - 1] == ' ' || line[llen - 1] == '\t'))
            llen--;
        if (overlong)
            continue; /* the tail was skipped; there is nothing left */
        if (llen == 0)
            break; /* blank line: end of headers */

        /* Retain the header (head headers; trailers are stored the
         * same way by the de-chunker) for nm_response_header. */
        resp_hdr_store(conn, line, llen);

        if (llen > 19 && strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            if (hdr_value_is(line, llen, 18, "chunked"))
                conn->resp.chunked = 1;
        } else if (llen >= 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
            /* Strict: digits only, overflow-checked, and a duplicate
             * must agree. "abc" used to parse as 0 — a silent framing
             * end at zero bytes, a desync hazard once sockets are
             * reused (the next exchange would start mid-body). The
             * name-with-no-value case is caught by the same digits
             * check (the >=15 guard, unlike >15, reaches it). */
            long long cl = 0;
            int bad = 0;
            int digits = 0;
            size_t j = 15;
            while (j < llen && (line[j] == ' ' || line[j] == '\t'))
                j++;
            for (; j < llen && line[j] >= '0' && line[j] <= '9'; j++) {
                digits++;
                if (cl > (LLONG_MAX - (line[j] - '0')) / 10)
                    bad = 1;
                else
                    cl = cl * 10 + (line[j] - '0');
            }
            if (bad || digits == 0 || j != llen) {
                conn_set_err_detail(conn, "malformed Content-Length");
                return -2;
            }
            if (have_cl && cl != cl_seen) {
                conn_set_err_detail(conn, "disagreeing Content-Length");
                return -2;
            }
            have_cl = 1;
            cl_seen = cl;
            conn->resp.content_len = cl;
        } else if (llen > 17 && strncasecmp(line, "Content-Encoding:", 17) == 0) {
            /* The raw value, trimmed and bounded, for the inline verdict
             * below. A SECOND header is refused at capture: two encodings
             * are one claim this client cannot honour truthfully, and
             * naming the duplicate beats parsing a composed list nobody
             * asked for. An empty value claims nothing and is skipped. */
            size_t j = 17;
            while (j < llen && (line[j] == ' ' || line[j] == '\t'))
                j++;
            size_t vlen = llen - j;
            if (vlen > 0) {
                if (conn->content_encoding[0]) {
                    conn_set_err_detail(conn, "duplicate Content-Encoding");
                    return -2;
                }
                if (vlen > NM_RESPONSE_HEADER_VALUE_MAX)
                    vlen = NM_RESPONSE_HEADER_VALUE_MAX;
                memcpy(conn->content_encoding, line + j, vlen);
                conn->content_encoding[vlen] = '\0';
            }
        } else if (llen >= 11 && strncasecmp(line, "Connection:", 11) == 0) {
            /* The verdict reads the RESPONSE's own mind, inline (see
             * the layout note): `close` forbids reuse and wins over
             * anything else on the list; a 1.0 answer needs an
             * explicit keep-alive; anything else on 1.1 stays
             * persistent (the ollama.com case measured in the Phase 0
             * evidence: no Connection field at all = reusable). */
            if (hdr_value_is(line, llen, 11, "close"))
                conn->reuse_ok = 0;
            else if (conn->http_minor == 0 &&
                     hdr_value_is(line, llen, 11, "keep-alive"))
                conn->reuse_ok = 1;
        } else if (llen >= 11 && strncasecmp(line, "Keep-Alive:", 11) == 0) {
            /* `Keep-Alive: timeout=N, max=M`: the timeout tightens the
             * pool's idle window for THIS connection. No timeout
             * token, or a non-numeric one, leaves the hint at 0 — the
             * caller's own window, never an extension of it. */
            size_t j = 11;
            while (j < llen && (line[j] == ' ' || line[j] == '\t'))
                j++;
            while (j < llen) {
                size_t s = j;
                while (j < llen && line[j] != ',')
                    j++;
                size_t e = j;
                while (s < e && (line[s] == ' ' || line[s] == '\t'))
                    s++;
                while (e > s && (line[e - 1] == ' ' || line[e - 1] == '\t'))
                    e--;
                if ((size_t)(e - s) > 8 &&
                    strncasecmp(line + s, "timeout=", 8) == 0) {
                    long long v = 0;
                    int digits = 0;
                    for (size_t k = s + 8; k < e; k++) {
                        if (line[k] < '0' || line[k] > '9') {
                            digits = -1;
                            break;
                        }
                        if (v < 100000)
                            v = v * 10 + (line[k] - '0');
                        digits++;
                    }
                    if (digits > 0)
                        conn->ka_hint_s = (int)v;
                }
                j++;
            }
        } else if (llen > 13 && strncasecmp(line, "Content-Type:", 13) == 0) {
            size_t j = 13;
            while (j < llen && (line[j] == ' ' || line[j] == '\t'))
                j++;
            conn->resp.content_type = malloc(llen - j + 1);
            if (conn->resp.content_type) {
                memcpy(conn->resp.content_type, line + j, llen - j);
                conn->resp.content_type[llen - j] = '\0';
            }
        }
        /* every other header: skipped */
    }

    /* 204/304 carry no body by definition (and HEAD has no caller to
     * assume otherwise): a persistent peer's body-less answer must
     * not wait for an EOF that never comes. A kept-alive socket makes
     * the old -1 framing hang; 0 completes at the framing end. */
    if (conn->resp.status == 204 || conn->resp.status == 304)
        conn->resp.content_len = 0;

    /* The head's retained headers are the first resp_hdr_n; anything
     * the de-chunker adds later is a trailer (the wire recorder splits
     * the two groups on this index). */
    conn->resp_head_hdr_n = conn->resp_hdr_n;

    /* response-head capture point: the head is fully parsed. Fires
     * BEFORE the body-byte relocation below — head_len is cleared there
     * and the status text is read from conn->head. The reason phrase is
     * everything between the status code and the line end ("OK",
     * "Not Found", ...). */
    {
        char status_text[64];
        size_t rl = 0;
        const char *rp = s + 13; /* past "HTTP/1.x NNN" */
        const char *end = s + head_end;
        while (rp < end && *rp != '\r' && *rp != '\n' && rl + 1 < sizeof(status_text))
            status_text[rl++] = *rp++;
        status_text[rl] = '\0';
        /* Leading space of the reason phrase: skip it. */
        char *st = status_text;
        while (*st == ' ')
            st++;
        /* The head's real version, not a hard-coded "1.1": the minor
         * decides the reuse verdict's default (an HTTP/1.0 answer
         * needs an explicit keep-alive). */
        char version[8];
        snprintf(version, sizeof(version), "1.%d", conn->http_minor);
        nm_wire_tap_response_head(conn, conn->resp.status, st, version,
                                  conn->resp.content_type, conn->resp.chunked,
                                  conn->resp.content_len);
    }

    /* The encoding verdict, inline with the head (the reuse verdict's
     * reason): identity passes through; gzip and deflate ARM the
     * exchange's decoder (nm_read_body decodes transparently below it);
     * anything else is REFUSED BY NAME and never delivered as bytes —
     * this client asks for gzip and deflate only, so any other answer is
     * a peer misbehaving, and a JSON parser handed opaque bytes produces
     * one silent error where this produces a named refusal. 204/304 carry
     * no body by definition (the clamp above zeroed their lengths), so
     * their headers claim nothing and must not trip the negotiation. */
    if (conn->resp.status != 204 && conn->resp.status != 304 &&
        conn->content_encoding[0]) {
        const char *enc = conn->content_encoding;
        size_t elen = strlen(enc);
        int plain = (elen == 8 && strncasecmp(enc, "identity", 8) == 0);
        if (!plain) {
            int gz = elen == 4 && strncasecmp(enc, "gzip", 4) == 0;
            int dfl = elen == 7 && strncasecmp(enc, "deflate", 7) == 0;
            if (gz || dfl) {
                if (!conn->gz) {
                    conn->gz = gz ? nm_inflate_new(NM_GZIP_MAX_OUT)
                                  : nm_inflate_new_deflate(NM_GZIP_MAX_OUT);
                    if (!conn->gz) {
                        conn_set_err_detail(
                            conn,
                            gz ? "gzip decoder allocation failed"
                               : "deflate decoder allocation failed");
                        return -2;
                    }
                }
            } else {
                conn_set_err_detail(
                    conn,
                    "server sent %s-encoded response; this build "
                    "decodes identity, gzip and deflate",
                    enc);
                return -2;
            }
        }
    }

    /* Body bytes that arrived with the head: move them to the front
     * of the scratch as pending body input. head_pump reads at most
     * sizeof(scratch) bytes per round, so the remainder past the blank
     * line is always smaller than scratch — the guard is defensive. */
    size_t pending = n - head_end;
    if (pending > sizeof(conn->scratch)) {
        conn_set_err_detail(conn, "response head overrun: %zu pending bytes",
                            pending);
        return -2;
    }
    conn->pending_len = pending;
    if (pending)
        memcpy(conn->scratch, s + head_end, pending);
    conn->scratch_len = conn->pending_len;
    conn->body_started = 1;
    conn->head_len = 0; /* capacity reused by the next head */
    return 0;
}

/* One head pump: parse what the head buffer holds; when the head is
 * incomplete, pull more bytes and resume. The ONE owner of the
 * head-scan loop and its three verdicts (malformed head, oversized
 * head, peer gone before the head completed) — nm_socket_head_step and
 * nm_socket_read_body are the two callers, so neither can drift from the
 * other's strings.
 *
 * Returns: 1 the head is parsed (body bytes left in scratch); 0 the
 * socket would block (resume on the next call); -1 failure (err +
 * err_detail stamped, the wire-tap error fired). */
static int head_pump(NmConnection *conn)
{
    for (;;) {
        int r = parse_head(conn);
        if (r == 0)
            return 1;
        if (r == -2) {
            conn->err = NM_TRANSPORT_ERR_PROTOCOL;
            /* parse_head stamps its own reason for a framing fault it
             * can name (a malformed length); the generic text is the
             * fallback, not the overwrite. */
            if (!conn->err_detail[0])
                conn_set_err_detail(conn, "malformed response head");
            conn_tap_error(conn);
            return -1;
        }
        /* -1: need more bytes */
        if (conn->head_len >= NM_RESPONSE_HEAD_MAX) {
            conn->err = NM_TRANSPORT_ERR_PROTOCOL; /* oversized head */
            conn_set_err_detail(conn, "response head exceeds %u bytes",
                                NM_RESPONSE_HEAD_MAX);
            conn_tap_error(conn);
            return -1;
        }
        if (conn->head_len == conn->head_cap &&
            head_grow(conn, conn->head_len + 1) != 0) {
            conn->err = NM_TRANSPORT_ERR_NOMEM;
            conn_set_err_detail(conn, "response head buffer: out of memory");
            conn_tap_error(conn);
            return -1;
        }
        /* Read at most sizeof(scratch) bytes per round: the leftover
         * body past a blank line found in this chunk must fit scratch. */
        size_t want = conn->head_cap - conn->head_len;
        if (want > sizeof(conn->scratch))
            want = sizeof(conn->scratch);
        long n = nm_conn_read(conn, conn->head + conn->head_len, want);
        if (n == NM_READ_WOULD_BLOCK) {
            /* Head incomplete, no bytes pending. The partial head
             * stays in conn->head; resume on the next call. */
            return 0;
        }
        if (n <= 0) {
            const char *why = n == 0 ? "EOF" : nm_sock_errstr();
            /* The redial first: a REUSED connection that died before a
             * response byte is repaired here, not reported. */
            int rd = conn_redial(conn, why);
            if (rd == 1)
                return 0; /* the dial is in flight: resume on the step */
            if (rd < 0)
                return -1; /* the redial failed: the reason is on the conn */
            conn->err = NM_TRANSPORT_ERR_CLOSED;
            conn_target_detail(conn, "read",
                               "peer closed before the response "
                               "head completed");
            conn_tap_error(conn);
            return -1;
        }
        conn->head_len += (size_t)n;
        conn->redial_ok = 0; /* a response byte landed: failures are final */
    }
}

/* The head-only step: parse the response head WITHOUT consuming body
 * bytes (bytes that arrived with the head stay pending for nm_read_body).
 * Returns OK once parsed (nm_response is valid), PENDING while more bytes
 * are needed, or ERR_* (reason on the connection). */
NmTransportStatus nm_socket_head_step(NmConnection *conn)
{
    if (!conn)
        return NM_TRANSPORT_ERR_PROTOCOL;
    if (conn->body_started)
        return NM_TRANSPORT_OK;
    if (conn->phase != NM_CONN_READING) {
        conn->err = NM_TRANSPORT_ERR_PROTOCOL;
        conn_set_err_detail(conn,
                            "read_head before the request is on the wire");
        conn_tap_error(conn);
        return NM_TRANSPORT_ERR_PROTOCOL;
    }
    int hp = head_pump(conn);
    if (hp == 1)
        return NM_TRANSPORT_OK;
    if (hp == 0)
        return NM_TRANSPORT_PENDING;
    return conn->err != NM_TRANSPORT_OK ? conn->err
                                        : NM_TRANSPORT_ERR_PROTOCOL;
}

/* Has the body reached a real FRAMING end? The reuse verdict's core:
 * chunked terminates at CHUNK_DONE, a length-delimited body at its
 * Content-Length. Everything else — EOF-delimited, a cancel, an
 * error, a body cap, a capped error-body drain — leaves the socket
 * unusable for a second exchange. Defined here because the dechunker's
 * states are this file's vocabulary; the request queue's refusal and
 * the pool's verdict both read it. */
int nm_socket_body_framing_end(const NmConnection *conn)
{
    if (!conn || !conn->body_started)
        return 0;
    if (conn->resp.chunked)
        return conn->chunk_state == CHUNK_DONE;
    return conn->resp.content_len >= 0 &&
           conn->body_read >= conn->resp.content_len;
}

/* The size line ended (its LF consumed): either the chunk's data
 * starts or — at size 0 — the trailer section does. ONE author for
 * the transition and the trailer-line reset, so the framing end has
 * one author: both the plain size line and its extension tail reach
 * here. */
static void chunk_size_line_end(NmConnection *conn)
{
    conn->chunk_state =
        conn->chunk_remaining == 0 ? CHUNK_TRAILER : CHUNK_DATA;
    conn->trailer_line_empty = 1;
    conn->trailer_len = 0;
}

long nm_socket_read_body(NmConnection *conn, char *buf, size_t buf_len)
{
    if (!conn || !buf || buf_len == 0)
        return -1;

    /* -------- head -------- */
    if (!conn->body_started) {
        int hp = head_pump(conn);
        if (hp < 0)
            return -1; /* err + detail stamped, tapped */
        if (hp == 0)
            return NM_READ_WOULD_BLOCK;
        if (conn->gz)
            /* The head armed a decoder MID-CALL: from here the wrapper above
             * nm_read_body owns every byte, and a bare WOULD-BLOCK (never
             * data) is what guarantees no compressed octet crosses to a
             * caller undecoded. nm_read_body consumes this sentinel in the
             * SAME call (the body may already sit in scratch, and there is
             * no fd event left to wake a caller that returned to its loop). */
            return NM_READ_WOULD_BLOCK;
    }

    /* -------- plain (content-length or EOF-delimited) -------- */
    if (!conn->resp.chunked) {
        if (conn->resp.content_len >= 0 && conn->body_read >= conn->resp.content_len)
            return 0;
        if (conn->pending_len) {
            size_t take = conn->pending_len < buf_len ? conn->pending_len
                                                      : buf_len;
            /* The framing end is EXACT: bytes past Content-Length are
             * not this body (an over-sending peer, or the head of a
             * pipelined response nobody asked for) and must never be
             * delivered as body. The read below clamps the same way. */
            if (conn->resp.content_len >= 0 &&
                (long long)take > conn->resp.content_len - conn->body_read)
                take = (size_t)(conn->resp.content_len - conn->body_read);
            memcpy(buf, conn->scratch, take);
            conn->pending_len -= take;
            conn->body_read += (long long)take;
            if (conn->pending_len)
                memmove(conn->scratch, conn->scratch + take, conn->pending_len);
            /* The mirror invariant (see the layout note): after the
             * head, scratch_len IS the pending byte count. The reuse
             * verdict reads it. */
            conn->scratch_len = conn->pending_len;
            return (long)take;
        }
        size_t want = buf_len;
        if (conn->resp.content_len >= 0 &&
            (long long)buf_len > conn->resp.content_len - conn->body_read)
            want = (size_t)(conn->resp.content_len - conn->body_read);
        long n = nm_conn_read(conn, buf, want);
        if (n == NM_READ_WOULD_BLOCK)
            return NM_READ_WOULD_BLOCK;
        if (n < 0) {
            conn->err = NM_TRANSPORT_ERR_CLOSED;
            char reason[128];
            snprintf(reason, sizeof(reason), "%s", nm_sock_errstr());
            conn_target_detail(conn, "read", reason);
            conn_tap_error(conn);
            return -1;
        }
        if (n == 0) {
            /* EOF: complete only if content_len was satisfied (or was
             * absent — connection-close framing). */
            if (conn->resp.content_len < 0 || conn->body_read >= conn->resp.content_len)
                return 0;
            conn->err = NM_TRANSPORT_ERR_CLOSED;
            conn_set_err_detail(conn,
                                "peer closed with %lld of %lld body bytes",
                                conn->body_read, conn->resp.content_len);
            conn_tap_error(conn);
            return -1;
        }
        conn->body_read += n;
        return n;
    }

    /* -------- chunked: byte-at-a-time dechunk state machine --------
     *
     * One byte per step; data bytes are handed straight to the
     * caller's buf. No buffering of decoded bytes — the caller's
     * buffer IS the decode window. */
    size_t out = 0;
    for (;;) {
        if (conn->chunk_state == CHUNK_DONE)
            return (long)out > 0 ? (long)out : 0;

        if (conn->chunk_state == CHUNK_DATA) {
            if (conn->pending_len == 0) {
                if (out > 0)
                    return (long)out; /* deliver what we have */
                long n = nm_conn_read(conn, conn->scratch,
                                      sizeof(conn->scratch));
                if (n == NM_READ_WOULD_BLOCK) {
                    /* No bytes pending mid-chunk; decode state is all
                     * in conn fields — resumable at the next call. */
                    return NM_READ_WOULD_BLOCK;
                }
                if (n <= 0) {
                    conn->err = NM_TRANSPORT_ERR_CLOSED;
                    conn_set_err_detail(conn,
                                        "peer closed mid-chunk with %d of "
                                        "%d chunk bytes undelivered",
                                        conn->chunk_remaining,
                                        conn->chunk_remaining + (int)conn->body_read);
                    conn_tap_error(conn);
                    return -1;
                }
                conn->pending_len = (size_t)n;
                conn->scratch_len = conn->pending_len;
                continue;
            }
            size_t want = (size_t)conn->chunk_remaining < buf_len - out
                              ? (size_t)conn->chunk_remaining
                              : buf_len - out;
            if (want > conn->pending_len)
                want = conn->pending_len;
            if (want == 0 && out > 0)
                return (long)out; /* caller buf full */
            if (want == 0) {
                /* buf_len exhausted but no room: caller error, but
                 * read again next call; can't happen with buf_len>0
                 * unless chunk_remaining==0 (handled on entry). */
                conn->err = NM_TRANSPORT_ERR_PROTOCOL;
                conn_set_err_detail(conn, "chunked decode: no room in "
                                          "caller buffer");
                conn_tap_error(conn);
                return -1;
            }
            memcpy(buf + out, conn->scratch, want);
            conn->pending_len -= want;
            if (conn->pending_len)
                memmove(conn->scratch, conn->scratch + want, conn->pending_len);
            conn->scratch_len = conn->pending_len;
            out += want;
            conn->chunk_remaining -= (int)want;
            if (conn->chunk_remaining == 0)
                conn->chunk_state = CHUNK_DATA_CRLF;
            if (out == buf_len)
                return (long)out;
            continue;
        }

        /* Line-oriented states: consume one byte at a time. */
        if (conn->pending_len == 0) {
            if (out > 0)
                return (long)out; /* deliver partial data first */
            long n = nm_conn_read(conn, conn->scratch, 1);
            if (n == NM_READ_WOULD_BLOCK) {
                /* Mid chunk header/trailer, no byte pending; the state
                 * machine resumes on the next call. */
                return NM_READ_WOULD_BLOCK;
            }
            if (n <= 0) {
                conn->err = NM_TRANSPORT_ERR_CLOSED;
                conn_set_err_detail(conn, "peer closed inside chunked "
                                          "framing");
                conn_tap_error(conn);
                return -1;
            }
            conn->pending_len = 1;
            conn->scratch_len = conn->pending_len;
        }
        char c = conn->scratch[0];
        /* Consume exactly one byte from the pending window. */
        conn->pending_len--;
        if (conn->pending_len)
            memmove(conn->scratch, conn->scratch + 1, conn->pending_len);
        conn->scratch_len = conn->pending_len;

        switch (conn->chunk_state) {
        case CHUNK_SIZE:
        {
            int v;
            if (c >= '0' && c <= '9')
                v = c - '0';
            else if (c >= 'a' && c <= 'f')
                v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                v = c - 'A' + 10;
            else if (c == ';') {
                conn->chunk_state = CHUNK_SIZE_EXT;
                break;
            } else
                v = -1;
            if (v >= 0) {
                conn->chunk_remaining = conn->chunk_remaining * 16 + v;
                /* overflow guard: > 512MB chunk = protocol error */
                if (conn->chunk_remaining > 512 * 1024 * 1024) {
                    conn->err = NM_TRANSPORT_ERR_PROTOCOL;
                    conn_set_err_detail(conn,
                                        "chunk size %d exceeds 512MB",
                                        conn->chunk_remaining);
                    conn_tap_error(conn);
                    return -1;
                }
            } else if (c == '\n') {
                chunk_size_line_end(conn);
            } else if (c != '\r') {
                conn->err = NM_TRANSPORT_ERR_PROTOCOL;
                conn_set_err_detail(conn,
                                    "bad chunked framing: '0x%02x' in "
                                    "chunk size",
                                    (unsigned char)c);
                conn_tap_error(conn);
                return -1;
            }
            break;
        }
        case CHUNK_SIZE_EXT:
            if (c == '\n')
                chunk_size_line_end(conn);
            break; /* eat everything else in the extension */
        case CHUNK_DATA_CRLF:
            /* exactly CRLF after data; track both bytes */
            if (c == '\r') {
                break; /* wait for LF */
            }
            if (c == '\n') {
                conn->chunk_state = CHUNK_SIZE;
                conn->chunk_remaining = 0;
                break;
            }
            conn->err = NM_TRANSPORT_ERR_PROTOCOL;
            conn_set_err_detail(conn,
                                "missing CRLF after chunk data "
                                "(got '0x%02x')",
                                (unsigned char)c);
            conn_tap_error(conn);
            return -1;
        case CHUNK_TRAILER:
            /* Lines until an empty one. trailer_line_empty tracks
             * whether only CR has been seen on this line so far; the
             * line's bytes accumulate in trailer_line and are stored
             * as a response header when the line ends — a trailer is
             * retained exactly like a head header, so
             * nm_response_header reads either. */
            if (c == '\n') {
                if (conn->trailer_line_empty) {
                    conn->chunk_state = CHUNK_DONE;
                    /* Trailers complete: the late headers are all
                     * retained now. Fired only when at least one
                     * trailer line was actually stored. */
                    if (conn->resp_hdr_n > conn->resp_head_hdr_n)
                        nm_wire_tap_response_trailers(conn);
                    return (long)out; /* may be 0: stream complete */
                }
                resp_hdr_store(conn, conn->trailer_line, conn->trailer_len);
                conn->trailer_line_empty = 1; /* new line, empty so far */
                conn->trailer_len = 0;
            } else if (c == '\r') {
                /* stays; an LF next on an empty line terminates */
            } else {
                conn->trailer_line_empty = 0;
                if (conn->trailer_len + 1 < sizeof(conn->trailer_line))
                    conn->trailer_line[conn->trailer_len++] = c;
            }
            break;
        default:
            conn->err = NM_TRANSPORT_ERR_PROTOCOL;
            conn_set_err_detail(conn, "chunked decode: bad state");
            conn_tap_error(conn);
            return -1;
        }
    }
}

void nm_socket_shutdown(int fd)
{
    if (fd < 0)
        return;
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}

long nm_conn_write(NmConnection *conn, const char *buf, size_t len)
{
    NmSigpipeGuard sp;
    if (conn->tls_ctx) {
        const char *err = NULL;
        /* The backend writes into the socket itself (SSL_write, the
         * mbedTLS record layer), where no per-call flag can be passed:
         * the guard is what keeps a closed peer from killing the
         * process before the error reaches us. */
        nm_sigpipe_guard_enter(&sp);
        long n = conn->tls->write(conn->tls_ctx, buf, len, &err);
        nm_sigpipe_guard_leave(&sp, n < 0);
        /* A TLS write that fails without an error string is a
         * would-block (non-blocking fd, full send window): hand the
         * caller a distinct sentinel so it can wait for writability
         * instead of treating it as fatal. */
        if (n < 0 && !err)
            return NM_WRITE_WOULD_BLOCK;
        return n;
    }
    if (conn->fd < 0)
        return -1;
    long n;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL; /* Linux and friends: same effect, per call */
#else
    const int flags = 0; /* BSD/macOS: nm_socket_open set SO_NOSIGPIPE */
#endif
    nm_sigpipe_guard_enter(&sp);
    do {
        n = send(conn->fd, buf, (int)len, flags);
    } while (n < 0 && errno == EINTR);
    nm_sigpipe_guard_leave(&sp, n < 0);
    return n;
}

long nm_conn_read(NmConnection *conn, char *buf, size_t len)
{
    if (conn->tls_ctx)
        return conn->tls->read(conn->tls_ctx, buf, len, NULL);
    if (conn->fd < 0)
        return -1;
    long n;
    do {
        n = recv(conn->fd, buf, (int)len, 0);
    } while (n < 0 && errno == EINTR);

#ifdef _WIN32
    if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
        return NM_READ_WOULD_BLOCK;
#else
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return NM_READ_WOULD_BLOCK;
#endif
    return n;
}
