/* transport.h - pluggable HTTP(S) transport
 *
 * Minimal dependencies: plain HTTP is a hand-rolled HTTP/1.1 client
 * over BSD sockets / Winsock. TLS is delegated to an OS-native or
 * optional backend selected at configure time:
 *
 *   Windows  Schannel          (NM_TLS_SCHANNEL)
 *   macOS    Secure Transport  (NM_TLS_SECTRANSPORT)
 *   Linux    mbedTLS or OpenSSL (NM_TLS_MBEDTLS / NM_TLS_OPENSSL), or none
 *
 * The backend pattern follows portty's five backend interfaces:
 * a struct of function pointers with init()/destroy() lifecycle.
 */

#ifndef NM_TRANSPORT_H
#define NM_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmTransport NmTransport;

typedef enum
{
    NM_TRANSPORT_PLAIN = 0, /* http:// — zero deps on every platform */
    NM_TRANSPORT_TLS = 1    /* https:// — requires a configured TLS backend */
} NmTransportMode;

typedef struct NmRequestHeader
{
    const char *name;
    const char *value;
    /* Wire-recording redaction marker: 1 =
     * the value is a secret — any wire recording redacts it
     * (<redacted>); 0 logs as-is. Set where the secret is built,
     * never searched for afterwards: the constructor knows, the
     * recorder honors. */
    int secret;
} NmRequestHeader;

/* ---------------------------------------------------------------- */
/* Status + diagnostics                                              */
/* ---------------------------------------------------------------- */

/* Error-detail cap: failure reasons are short strings (errno text,
 * TLS backend messages, framing notes). Fixed-size, never heap. */
#define NM_ERR_DETAIL_MAX 192

typedef enum
{
    NM_TRANSPORT_OK = 0,
    NM_TRANSPORT_ERR_SOCKET,   /* connect/socket failure */
    NM_TRANSPORT_ERR_TLS,      /* handshake / cert failure */
    NM_TRANSPORT_ERR_SEND,     /* write failure mid-request */
    NM_TRANSPORT_ERR_PROTOCOL, /* malformed response, bad chunked framing */
    NM_TRANSPORT_ERR_CLOSED,   /* peer closed before body complete */
    NM_TRANSPORT_ERR_NOMEM
} NmTransportStatus;

/* Connect diagnostics (out-parameter of nm_connect / nm_connect_async).
 * detail is ALWAYS set when status != NM_TRANSPORT_OK — the always-set
 * contract: every failure carries a human-readable reason. */
typedef struct NmConnectInfo
{
    NmTransportStatus status;
    char detail[NM_ERR_DETAIL_MAX];
} NmConnectInfo;

/* ---------------------------------------------------------------- */
/* Connection: one request/response exchange (keep-alive comes later) */
/* ---------------------------------------------------------------- */

typedef struct NmConnection NmConnection;

/* Open a connection to host:port, negotiating TLS when mode asks for it.
 * NULL + info out on failure. info may be NULL. */
NmConnection *nm_connect(const char *host, int port, NmTransportMode mode,
                         NmConnectInfo *info);
void nm_connection_close(NmConnection *conn);

/* The idle-connection pool (the keep-alive seam). One idle connection
 * per key (mode + host + port), four slots, process-global,
 * single-threaded (the app's model; the addr_cache is the lifetime
 * precedent).
 *
 *   acquire: a matching key inside the idle window (`keepalive_idle`,
 *            tightened by the response's `Keep-Alive: timeout` hint)
 *            pops the connection — IDLE, already handshaken,
 *            non-blocking, counting exchanges on it (xchg keeps
 *            going) — otherwise dials fresh, exactly like
 *            nm_connect_async. A pure LOOKUP: acquire never touches
 *            the socket; a stale one is discovered by the exchange
 *            and repaired (the redial), not probed.
 *   release: the ONE verb every non-test caller calls on every path.
 *            A reusable connection (nm_connection_reusable, and the
 *            policy on) is shelved — one per key, oldest evicted,
 *            phase normalised to IDLE; anything else is closed.
 *            Ownership always passes to the pool; a caller never
 *            closes a pooled connection.
 *   flush:   main.c at teardown, and tests that want the fds closed
 *            mid-run. No atexit: reachable globals are not leaks and
 *            the kernel closes the fds at exit.
 *
 * The blocking transport (nm_connect and friends, test-only) stays
 * out of the pool by construction: its connections are blocking and
 * release refuses to shelve one. */
NmConnection *nm_connection_acquire(const char *host, int port,
                                    NmTransportMode mode,
                                    NmConnectInfo *info);
void nm_connection_release(NmConnection *conn);
void nm_connection_pool_flush(void);

/* The most recent failure's human-readable reason (DNS/connect/TLS/
 * send/framing/truncation). Borrowed pointer: valid until the next
 * request is queued on the connection or it is closed. "" when the
 * connection has no failure recorded. */
const char *nm_connection_last_error(const NmConnection *conn);

/* Bound the BLOCKING reads on this connection (SO_RCVTIMEO): a read
 * that sees no bytes within `seconds` fails instead of hanging. For
 * the one-shot fetch paths (model catalogs, /models) so a wedged
 * peer (a local daemon that accepted but never answers) degrades to
 * the static fallback instead of freezing the app. seconds 0 clears
 * the timeout. Best-effort: returns ERR_SOCKET on failure. */
NmTransportStatus nm_connection_set_recv_timeout(NmConnection *conn,
                                                 int seconds);

/* Per-address connect budget (ms). A hostname can resolve to several
 * addresses (typically IPv6 first, then IPv4); the connect walks them
 * one at a time and moves on when one goes silent for this long, so a
 * black-holed address family degrades in under a second per address
 * instead of the OS's ~130 s connect timeout (which is what an
 * IPv4-only network with advertised-but-unroutable IPv6 looks like).
 * Applies to both the blocking nm_connect and the async step machine.
 * 750 ms: the budget bounds SYN-ACK, and a healthy peer answers a
 * loopback/co-LAN/anycast endpoint far inside it, while a black hole
 * surfaces in time for a human to still connect the dots with the
 * notice line. The value lives in the config store's `connect_timeout`
 * key (NEVERMORE_CONNECT_TIMEOUT_MS / the user+shadow files); the
 * transport resolves it at the point of use and keeps no copy. */
#define NM_CONNECT_ATTEMPT_MS 750
int nm_connection_connect_timeout_ms(void);

/* TLS handshake budget (ms) — the connect phase's second half. The
 * per-address budget above bounds the TCP connect; this bounds the TLS
 * handshake that follows it on the same connection. Without it, a peer
 * that completes the TCP handshake and then goes silent (a black hole
 * mid-exchange, a wedged middlebox) sits in a blocking read until the
 * OS's own timeout — minutes, on a dropped SYN/ACK-less path — and on
 * the async path that is the UI thread. The handshake is a PHASE of the
 * connection state machine on a non-blocking fd: each step makes ONE
 * attempt and returns with the direction it needs, so nothing blocks the
 * UI thread, and this deadline is what the loop is handed between those
 * steps (nm_connection_wait_ms) — which is how the budget bounds the
 * WHOLE handshake, not one read.
 *
 * 10 s: a handshake is ~1 RTT plus local crypto once the socket is up,
 * so anything inside it is a healthy peer on any real network, while a
 * wedged one surfaces while a human is still watching. Go's
 * http.DefaultTransport picks the same number (TLSHandshakeTimeout).
 * The value lives in the config store's `handshake_timeout` key (a
 * positive decimal ms, or `off` for no deadline — the OS default); the
 * connection resolves it at the point of use and keeps no copy, exactly
 * as the connect walk does with its own budget. */
#define NM_HANDSHAKE_TIMEOUT_MS 10000
int nm_connection_handshake_timeout_ms(void);

/* The keep-alive pool's idle window (ms): how long a completed
 * exchange's connection may sit in the pool before the next acquire
 * dials fresh. 30 s: the live ladder (the keep-alive evidence) held
 * every peer's idle connection open past 120 s, so 30 s never races a
 * measured cutoff; the window serves a turn's sequences and does not
 * chase cross-turn warmth. A response's `Keep-Alive: timeout=N` hint
 * tightens it per connection. The value lives in the config store's
 * `keepalive_idle` key (`off` refused); the transport resolves it at
 * the point of use and keeps no copy, like every budget here. */
#define NM_KEEPALIVE_IDLE_MS 30000

/* The margin a response's `Keep-Alive: timeout=N` hint loses from its
 * own window: a peer that says "I hold it N seconds" is trusted for
 * N-2, so the client never races the peer's cutoff by a rounding
 * error. Node defaults to 5 s, which a flat 30 s window would hit
 * every time. */
#define NM_KEEPALIVE_HINT_MARGIN_MS 2000

/* Address-family skip: the answer to "that address went silent — so
 * don't dial that FAMILY first again". Not an OS knob (no portable
 * socket option exists) and not a getaddrinfo knob (AI_ADDRCONFIG is
 * documented-unreliable: a static interface enumeration, not a route
 * probe); instead the walk itself remembers, once per process, which
 * families have burned an address budget, and nm_socket_resolve_addrs
 * moves those addresses to the TAIL of the walk. IPv6 is the case that
 * matters: a host whose advertised IPv6 path is unroutable (an
 * IPv4-only network, a broken tunnel) otherwise pays the budget on
 * EVERY connect, while IPv4 answers instantly.
 *
 * THE LATCH IS A HINT, NEVER A VETO. The evidence behind it is one
 * address of one host going silent (a firewall DROP on a single A
 * record, a lost SYN — the budget sits below TCP's 1 s first
 * retransmit), so it is deliberately not allowed to make anything
 * unreachable: a skipped family's addresses stay in the list, after
 * the un-skipped ones, and are dialled when those fail. Wrong evidence
 * therefore costs a budget; it can never cost a host. That is what
 * makes a process-wide, family-keyed latch defensible at all: keying
 * it per host would scope the evidence properly, but the fallback
 * already bounds the harm.
 *
 * The state is a VALUE in the config store — the `skip_families` key
 * (a family set: none/IPv4/IPv6/IPv4+IPv6), written by the walk on the
 * store's RUNTIME layer, never persisted, shown and reset by /config.
 * The `family_skip` bool (also a store key) is the user's POLICY and
 * the ONE switch: off (the default) means the walk neither EARNS a
 * latch nor HONOURS one, so a `skip_families` value left in a config
 * file is inert. (The value stays readable — /config shows it and
 * marks it inert — because that is what /config reset clears.) The
 * transport keeps no globals for either; these two getters resolve the
 * store at the point of use (no store = policy off, no latch). */
int nm_connection_family_skip(void);

/* Which families the walk has actually skipped (a bitmask of
 * NM_FAMILY_*), resolved from the store's `skip_families` value. The
 * walk's PREFERENCE, not a veto, and inert while `family_skip` is off. */
#define NM_FAMILY_V4 1 /* AF_INET */
#define NM_FAMILY_V6 2 /* AF_INET6 */
int nm_connection_skipped_families(void);

/* Address-family vocabulary: the ONE spelling per family ("IPv4",
 * "IPv6"), shared by the walk's diagnostics, the agent's notice line,
 * the app's skip notice AND the store's `skip_families` value — so a
 * family can never be named two ways. 0 (no family) is "none".
 * nm_family_name takes a NM_FAMILY_* mask; nm_family_mask parses a
 * canonical set string back to the mask. Defined in transport.c. */
const char *nm_family_name(int family);
int nm_family_mask(const char *set);

/* Human-readable detail of the LAST connect failure, for a UI that
 * wants to say something even when the transport status is the only
 * signal it kept. NULL when the last connect succeeded. Process-
 * global, borrow-until-next-connect — the same one-shot shape as an
 * NmConnectInfo's detail, kept for the paths that do not carry one
 * (the app's status-line notice). */
const char *nm_connection_connect_error(void);
void nm_connection_set_connect_error(const char *detail);

/* ---------------------------------------------------------------- */
/* Async connect + resumable send (N1; nacre subscriptions seam)      */
/* ---------------------------------------------------------------- */

/* Interest bits, mirroring nacre's TUI_IO_* (the app forwards these
 * straight into its fill_io_sources array). */
#define NM_INTEREST_READ  (1u << 0) /* readable / EOF */
#define NM_INTEREST_WRITE (1u << 1) /* connect completion, send room */

/* What an NmSource's handle names — mirrors nacre's TUI_SRC_* kinds.
 * main.c translates one to the other. POSIX has only descriptors; a
 * socket and a pipe readiness event are both non-sockets on Windows,
 * which is the whole reason the kind exists. */
#define NM_SRC_FD     0 /* a POSIX file descriptor */
#define NM_SRC_SOCKET 1 /* a Windows SOCKET */
#define NM_SRC_HANDLE 2 /* a Windows waitable HANDLE (a job's event) */

/* One waitable I/O source: the object, what to wait for, and what the
 * object IS. The event loop (nacre) needs the kind on Windows — a
 * SOCKET rides WSAEventSelect, a HANDLE rides WaitForMultipleObjects
 * directly — and every nevermore layer that feeds the loop (a
 * transport connection, the agent's active stream/tool, a background
 * job) speaks this one shape. */
typedef struct NmSource
{
    intptr_t handle; /* fd / SOCKET / HANDLE; -1 = nothing to wait on */
    unsigned flags;  /* NM_INTEREST_READ / NM_INTEREST_WRITE / both */
    int kind;        /* NM_SRC_FD / NM_SRC_SOCKET / NM_SRC_HANDLE */
} NmSource;

/* The NmSource kind for a socket handle in this build: a POSIX fd or a
 * Windows SOCKET. The one place the #ifdef lives, so every feeder of
 * the event loop (a chat stream, a catalog fetch) agrees. */
int nm_socket_source_kind(void);

/* Blocking wait for the first ready source in `set`, up to `timeout_ms`:
 * 0 = a source is ready, 1 = timeout, -1 = error / nothing to wait on.
 * Every kind is handled — a POSIX fd, a Windows SOCKET, a Windows
 * HANDLE (a job's auto-reset event); on Windows a set that MIXES
 * sockets and handles is served by a short select slice with the
 * handles polled between slices, because no single call waits on both.
 * This is the ONE readiness wait for the BLOCKING drives — a one-shot
 * CLI's catalog fetch, a tool's direct-call pump, ask mode's turn pump
 * (which is why it takes a SET: a job left out of the wait set is a
 * child blocked on a full pipe); the event-driven path never reaches it
 * (nacre owns that wait).  A timeout is a normal answer, not a failure:
 * the caller loops and re-checks its deadline, which is what keeps a
 * silent peer bounded. */
int nm_source_wait_any(const NmSource *set, size_t n, int timeout_ms);

/* Current wait interest for the event loop: {handle, flags, kind} —
 * handle is -1 when there is nothing to wait on. Each connection
 * answers for itself; the app aggregates multiple sources into its
 * fill array (why the nacre seam is fill-array). WRITE while the connect
 * is in flight; the handshake's OWN declared direction while it is in
 * flight (the backend reports it: a connected socket is writable almost
 * always, so a standing WRITE there would busy-loop); READ|WRITE while a
 * send is pending; READ once the request is fully on the wire. */
NmSource nm_connection_interest(NmConnection *conn);

/* Open a connection WITHOUT blocking on connect(): the socket is
 * non-blocking and connect() is in flight (EINPROGRESS /
 * WSAEWOULDBLOCK). Returns a connection in the CONNECTING phase; step
 * it with nm_connection_step(). The TLS handshake is a PHASE of its own
 * (NM_CONN_HANDSHAKE, one attempt per step — see the drive contract
 * below), so nothing on this path ever waits on the wire: the budget
 * (`handshake_timeout`) bounds the handshake, and the event loop does
 * the waiting.
 *
 * What IS synchronous here is the name: the address list comes from the
 * table (addr_cache.h) when the table has it, and from getaddrinfo when
 * it does not — a call that blocks for as long as the machine's resolver
 * takes. The table is why that is paid once per host per minute and not
 * once per request: a turn's rounds, a catalog fetch and a retry all dial
 * the same name. Nothing else on this path waits, and no deadline bounds
 * the resolver (there is no portable knob for it) — which is the reason
 * the second ask must not happen.
 *
 * Drive contract:
 *   conn = nm_connect_async(host, port, PLAIN, &st)
 *   ... later, when ready per nm_connection_interest:
 *   nm_connection_step(conn)  // CONNECTING -> HANDSHAKE -> SENDING -> READING
 * A failed connect surfaces as ERR_SOCKET from the step (check
 * SO_ERROR semantics are the app's business — the step polls the
 * phase, so writability dispatch arrives with the failure). */
NmConnection *nm_connect_async(const char *host, int port,
                               NmTransportMode mode, NmConnectInfo *info);

/* One non-blocking pump over the connection's phase machine:
 *
 *   CONNECTING: finish connect() when writable — writable means
 *              completed (SO_ERROR distinguishes failure), then
 *              phase -> HANDSHAKE (TLS) or SENDING/IDLE (plain)
 *   HANDSHAKE:  ONE handshake attempt on the non-blocking fd. The
 *              backend reports the direction it needs and the step
 *              returns PENDING with that interest declared, so the
 *              loop waits; the budget (handshake_timeout) is handed to
 *              the loop through nm_connection_wait_ms, and a spent
 *              budget fails the step with its one reason. phase ->
 *              SENDING (draining a queued request in the same step) or
 *              IDLE on completion
 *   SENDING:   drain req_buf into the socket; EAGAIN leaves the
 *              remainder for the next step, phase -> READING when
 *              fully sent
 *   READING:   no-op (the resumable head/body machinery of
 *              nm_read_body is driven by the caller's steps)
 *
 * Returns NM_TRANSPORT_OK on progress or completion of a phase,
 * NM_TRANSPORT_PENDING (see below) when the socket would block,
 * or an ERR_* code on failure. Idempotent per phase. */
NmTransportStatus nm_connection_step(NmConnection *conn);

/* Returned by nm_connection_step when the phase needs the event
 * loop's wait (connect in flight, the handshake waiting on the peer,
 * send buffer full). Not an error: step again when the interest fd is
 * ready (or when nm_connection_wait_ms says the deadline is due). */
#define NM_TRANSPORT_PENDING 100

/* Queue a request on the connection: serialize into the owned request
 * buffer (grown geometrically, reused across requests), then SEND when
 * the socket is already connected. Returns OK once the bytes are on the
 * wire (the response head is NOT read: nm_read_body() steps pull it),
 * PENDING when the send buffer had no room or a stale-reuse redial is
 * dialling (`nm_connection_step` drives both), or an ERR_* with the
 * reason on the connection.
 *
 * The drain belongs here because a queued-but-unsent request is a wait
 * no readiness model owes the loop: POSIX's level-triggered poll sees a
 * writable socket at once, and WinSock's FD_WRITE is EDGE-triggered (the
 * first connect, or a send that hit WSAEWOULDBLOCK and later succeeded),
 * so an already-connected pooled socket signals nothing at all. One
 * implementation, two drives: the blocking nm_request() pumps the same
 * drain. A connection still CONNECTING/HANDSHAKE is NOT drained here —
 * the phase machine owns that order. */
NmTransportStatus nm_request_queue(NmConnection *conn, const char *method,
                                   const char *path,
                                   const NmRequestHeader *headers,
                                   size_t n_headers, const char *body,
                                   size_t body_len);

/* The BLOCKING drive of the handshake step machine — one implementation,
 * two drives (nm_connection_step is the event-driven one). It runs one
 * attempt per iteration and waits for the declared direction between
 * them, against the handshake budget, so the wait it owns is the budget's
 * and nothing else. The TLS tail of the blocking nm_connect and any
 * one-shot caller that needs a ready connection use it; the async path
 * never does. Idempotent: a handshake already done is a no-op returning
 * OK. On failure the reason is on the connection
 * (nm_connection_last_error), named the one way. */
NmTransportStatus nm_connection_tls_handshake(NmConnection *conn,
                                              const char *host);
/* Send an HTTP/1.1 request and read the response head (status line +
 * headers). The body is then streamed via nm_read_body() so SSE events
 * surface as they arrive.
 *
 * method: "GET" | "POST"
 * path:   request target including query string
 * body:   may be NULL for GET; sent as-is (caller pre-serializes JSON)
 */
NmTransportStatus nm_request(NmConnection *conn, const char *method,
                             const char *path, const NmRequestHeader *headers,
                             size_t n_headers, const char *body, size_t body_len);

/* Event-driven split of nm_request (phase 4): send only. Returns
 * once the request bytes are on the wire — the response head is NOT
 * read. The head then arrives through nm_read_body() steps (the
 * head parser is resumable; nm_response() fields fill in as bytes
 * land). Callers may switch to non-blocking reads after this
 * returns; set_nonblocking after request_send is the expected order. */
NmTransportStatus nm_request_send(NmConnection *conn, const char *method,
                                  const char *path,
                                  const NmRequestHeader *headers,
                                  size_t n_headers, const char *body,
                                  size_t body_len);

typedef struct NmResponse
{
    int status;            /* HTTP status code (200, 404, ...) */
    char *content_type;    /* e.g. "text/event-stream"; heap, owned */
    int chunked;           /* Transfer-Encoding: chunked */
    long long content_len; /* Content-Length, -1 if absent */
} NmResponse;

const NmResponse *nm_response(NmConnection *conn);

/* ---------------------------------------------------------------- */
/* Response-header retention (named lookup)                          */
/* ---------------------------------------------------------------- */

/* Bounded retention of response headers — the head AND, for a chunked
 * response, its trailers — so a caller can read a header AFTER the
 * exchange. The wire recorder motivates it (chunked TRAILERS are
 * logged as their own event). The store is
 * FIXED-SIZE (memory-reuse principle: nothing allocated per header,
 * per read, or per chunk); a response carrying more than
 * NM_RESPONSE_HEADERS_MAX headers keeps the first N and drops the
 * rest, and an over-long value is truncated — a malformed or verbose
 * peer is bounded, never trusted. Names are matched case-insensitively
 * and retained trimmed. */
#define NM_RESPONSE_HEADERS_MAX      24
#define NM_RESPONSE_HEADER_NAME_MAX  48
#define NM_RESPONSE_HEADER_VALUE_MAX 192

typedef struct NmResponseHeader
{
    char name[NM_RESPONSE_HEADER_NAME_MAX];
    char value[NM_RESPONSE_HEADER_VALUE_MAX];
} NmResponseHeader;

/* Look up a retained response header by name (case-insensitive).
 * Returns the value (borrowed; valid until the connection is closed or
 * reused), or NULL when the header was not sent, was past the
 * retention cap, or — for a chunked trailer — has not arrived yet
 * (trailers are retained only once the body is complete, so a read
 * before then misses them). */
const char *nm_response_header(const NmConnection *conn, const char *name);

/* Stream the body. Returns chunk size > 0, 0 = complete, -1 = error.
 * For chunked responses the de-chunking is transparent: the caller sees
 * a plain byte stream.
 *
 * Non-blocking mode (phase 4, event-driven): call
 * nm_connection_set_nonblocking() after nm_request() returns OK, then
 * nm_read_body() becomes a "pull what's ready" step: it additionally
 * returns NM_READ_WOULD_BLOCK (-2) when the socket has no bytes
 * pending. Reads are resumable at any boundary (mid response-head,
 * mid chunk header, mid chunk data) — all parse state lives in the
 * connection, nothing is dropped between calls.
 *
 * Gzip bodies are decoded transparently below this same call: every
 * byte handed over is decoded body, and NM_READ_WOULD_BLOCK means
 * nothing is immediately available to hand over — even when the head
 * itself was parsed inside that call (the decoder handoff completes
 * before the call returns). */
long nm_read_body(NmConnection *conn, char *buf, size_t buf_len);

#define NM_READ_WOULD_BLOCK  (-2) /* socket would block: call again later */
#define NM_WRITE_WOULD_BLOCK (-3) /* socket send would block: later */

/* Flip the connection's socket to non-blocking for the body-streaming
 * phase. Call AFTER nm_request() (the request send + response-head
 * wait are the blocking phase; the body stream is the event-driven
 * one). Works for plain AND TLS connections: the TLS record layer
 * reports would-block so the body stream is event-driven there too. */
NmTransportStatus nm_connection_set_nonblocking(NmConnection *conn);

/* The OS socket fd, for an event loop's poll set (nacre's
 * get_external_fd). -1 if not connected. TLS connections still expose
 * the underlying fd, but reads must go through nm_read_body. */
int nm_connection_fd(NmConnection *conn);

/* Milliseconds until this connection wants a step even though no fd is
 * ready, or -1 when it is purely interest-driven.
 *
 * The connect walk is the reason this exists. A black-holed address
 * (no SYN-ACK, no RST — an IPv6 route that goes nowhere) produces NO
 * socket event at all: never writable, never exceptional, never
 * readable. An interest-driven loop therefore never steps the walk,
 * and the per-address budget — the whole point of the walk — never
 * fires. Folding this into the loop's tick gives the budget a drive
 * on the event-driven path, exactly as a tool's deadline_ms gives a
 * silent child a drive (see NmTool.deadline_ms).
 *
 * 0 = the current attempt's budget is spent: step NOW and the walk
 * advances to the next address. -1 = nothing to wait for (not
 * connecting).
 *
 * The HANDSHAKE phase answers here too, for the same reason: a peer that
 * completes the TCP handshake and then says nothing produces no socket
 * event either, so the handshake budget reaches the loop as this
 * deadline. It reads: 0 = the budget is spent (step NOW and the step
 * names the timeout), -1 = no budget (`handshake_timeout = off`, so the
 * phase is purely interest-driven), positive = the ms left.
 *
 * Non-blocking drives only: the blocking nm_connect walks and handshakes
 * inline and needs no external drive. */
int nm_connection_wait_ms(const NmConnection *conn);

/* ---------------------------------------------------------------- */
/* TLS backend interface (internal — implemented per OS)            */
/* ---------------------------------------------------------------- */

/* One handshake step's verdict (NmTlsBackend.handshake_step). A
 * vocabulary of its own rather than NmTransportStatus: the record layer
 * below already carries its own sentinels (NM_READ_WOULD_BLOCK /
 * NM_WRITE_WOULD_BLOCK), and WANT here is a readiness request the
 * connection translates into an interest — not a transport phase. */
typedef enum
{
    NM_TLS_STEP_ERR = -1, /* failed: *err names the reason (borrowed)  */
    NM_TLS_STEP_DONE = 0, /* the context is ready for write/read       */
    NM_TLS_STEP_WANT = 1  /* the fd must become ready: *want_write     */
} NmTlsStep;

typedef struct NmTlsBackend
{
    const char *name;
    /* Create the TLS state for an already-connected socket: allocate the
     * context, set the fd, install SNI and the verification target. NO
     * I/O — the caller steps it. Returns an opaque context, or NULL with
     * *err set (always) on failure. */
    void *(*handshake_new)(int fd, const char *host, const char **err);
    /* ONE attempt at the handshake. The contract is the reason this is a
     * step and not a loop: a step NEVER waits (no select, no blocking
     * recv), never changes the fd's blocking mode, and never consults the
     * budget — it does protocol work and reports what it needs next, so
     * the event loop owns every wait (and the connection owns the
     * deadline, which is what makes a silent peer cost the budget).
     *
     * *want_write is 1 = the fd must become WRITABLE, 0 = READABLE. The
     * caller zeroes it before the call: a backend that forgets must not
     * be able to leave a stale WRITE in the interest, because a connected
     * socket is almost always writable and a standing WRITE busy-loops
     * the runtime (see nm_connection_interest). */
    NmTlsStep (*handshake_step)(void *ctx, int *want_write,
                                const char **err);
    /* Returns bytes written, or -1 on failure or would-block. A
     * would-block write (a non-blocking fd whose send window is full)
     * is reported as -1 with *err left NULL, so the caller steps again
     * on writability; a real failure sets *err. The blocking send path
     * (request drain before the fd is flipped) never sees would-block,
     * so -1 is unambiguously fatal there. */
    long (*write)(void *ctx, const char *buf, size_t len, const char **err);
    /* Returns bytes read, 0 = EOF, -1 = error, or NM_READ_WOULD_BLOCK
     * when the socket is non-blocking and nothing is pending. The
     * record layer holds any partial ciphertext across the call, so
     * would-block is a normal "re-step when the loop says readable",
     * never a dropped byte. */
    long (*read)(void *ctx, char *buf, size_t len, const char **err);
    void (*close)(void *ctx);
} NmTlsBackend;

/* The backend selected at configure time. Plain when no TLS backend
 * was found — nm_connect() fails with NM_TRANSPORT_ERR_TLS for
 * NM_TRANSPORT_TLS in that case. */
const NmTlsBackend *nm_tls_backend(void);

/* ---------------------------------------------------------------- */
/* Wire tap: the recording seam                                      */
/* ---------------------------------------------------------------- */

struct NmConnection; /* tap signatures borrow it opaquely */

/* One tap per process, installed once at startup — mirrors the
 * nm_tls_backend() precedent (process-global, selected once,
 * single-threaded app). The transport calls these hooks at the
 * structured capture points; the wire recorder (wire_recorder.c) is
 * the implementation. NULL tap = zero overhead (one pointer check
 * per hook). conn may be NULL only for pre-connection errors. */
typedef struct NmWireTap
{
    void (*on_connect)(const struct NmConnection *conn, const char *host,
                       int port, NmTransportMode mode);
    void (*on_request)(const struct NmConnection *conn, const char *method,
                       const char *path, const NmRequestHeader *headers,
                       size_t n_headers, const char *body, size_t body_len);
    void (*on_response_head)(const struct NmConnection *conn, int status,
                             const char *status_text, const char *http_version,
                             const char *content_type, int chunked,
                             long long content_length);
    /* Chunked trailers complete: the trailer section ended (its
     * terminating empty line). Fired only when the response carried at
     * least one trailer line — the moment a streamed response's late
     * headers are all
     * retained; nm_response_header reads them. */
    void (*on_response_trailers)(const struct NmConnection *conn);
    void (*on_response)(const struct NmConnection *conn, const char *body,
                        size_t body_len);
    void (*on_stream_event)(const struct NmConnection *conn,
                            const char *event, const char *data,
                            size_t data_len);
    void (*on_error)(const struct NmConnection *conn, const char *stage,
                     const char *detail);
    /* Connect-walk notice: the walk abandoned the attempt at `idx` and
     * moved on to the next address. Fired for any abandonment —
     * instant (refused) or the per-address budget running out on a
     * black-holed address. Pre-connection (no xchg), but the
     * connection exists by then (the walk lives on it), so conn_id
     * correlates the retry with the eventual connect/error line.
     * `family` is the abandoned attempt's NM_FAMILY_* bit (0 when the
     * address is of no family we judge) — the event carries it, so no
     * reader has to look the index up in walk state. */
    void (*on_connect_retry)(const struct NmConnection *conn, const char *host,
                             int port, int idx, int n_addrs, int family);
} NmWireTap;

/* Install (or clear with NULL) the process-global tap. */
void nm_transport_set_wire_tap(const NmWireTap *tap);

/* The installed tap (NULL when off). Internal call sites use this;
 * the hook wrappers below keep call sites terse. */
const NmWireTap *nm_wire_tap(void);

/* Hook wrappers (internal; no-op when no tap is installed). */
void nm_wire_tap_connect(const struct NmConnection *conn, const char *host,
                         int port, NmTransportMode mode);
void nm_wire_tap_request(const struct NmConnection *conn, const char *method,
                         const char *path, const NmRequestHeader *headers,
                         size_t n_headers, const char *body, size_t body_len);
void nm_wire_tap_response_head(const struct NmConnection *conn, int status,
                               const char *status_text,
                               const char *http_version,
                               const char *content_type, int chunked,
                               long long content_length);
void nm_wire_tap_response_trailers(const struct NmConnection *conn);
void nm_wire_tap_response(const struct NmConnection *conn, const char *body,
                          size_t body_len);
void nm_wire_tap_stream_event(const struct NmConnection *conn,
                              const char *event, const char *data,
                              size_t data_len);
void nm_wire_tap_error(const struct NmConnection *conn, const char *stage,
                       const char *detail);

/* Variant carrying the HTTP status (the error-body paths: the wire
 * answered, and the status is the machine-readable part of the
 * failure). Emitted as the same "error" line plus httpStatus. */
void nm_wire_tap_error_status(const struct NmConnection *conn,
                              const char *stage, const char *detail,
                              int http_status);

/* Connect-walk notice (see NmWireTap.on_connect_retry): the attempt at
 * index `idx` of `n_addrs` went silent for the per-address budget and
 * the walk is moving on. `family` is that attempt's NM_FAMILY_* bit.
 * No-op when no tap is installed. */
void nm_wire_tap_connect_retry(const struct NmConnection *conn,
                               const char *host, int port, int idx,
                               int n_addrs, int family);

/* Connect-walk notice channel for the UI (separate from the wire tap:
 * the recorder and the agent both want this event, and a tap is a
 * single process-global slot that only one of them can own). The agent
 * installs its thunk around each round; the walk fires it right before
 * re-arming the next address. idx is 0-based; n_addrs is the walk
 * length; `family` is the abandoned attempt's NM_FAMILY_* bit (0 when
 * the address is of no family we judge), carried ON the event so the
 * UI needs no walk state of its own — nm_family_name is the one
 * spelling. One process-global slot (one chat app per process). fn
 * NULL clears it. */
typedef void (*NmConnectNoticeFn)(void *ud, const char *host, int port,
                                  int idx, int n_addrs, int family);
void nm_transport_set_connect_notice(NmConnectNoticeFn fn, void *ud);

#ifdef __cplusplus
}
#endif

#endif // NM_TRANSPORT_H
