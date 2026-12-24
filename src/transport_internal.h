/* transport_internal.h - internal transport plumbing
 *
 * The socket layer (transport_socket.c) owns connect/read/write and
 * HTTP/1.1 + chunked framing. transport.c owns connection lifecycle
 * and the TLS handshake. This header is the seam between them and the
 * TLS backend files.
 */

#ifndef NM_TRANSPORT_INTERNAL_H
#define NM_TRANSPORT_INTERNAL_H

#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Defined in transport.c; the full NmConnection struct lives there. */
struct NmConnection;

/* An extra trust anchor file, read at the TLS config's init when the
 * env names one (both Linux backends). It adds to the system store — a
 * private/enterprise CA is the production use — and it is what lets the
 * loopback positive TLS test (test_tls) trust the committed self-signed
 * cert. Env-only on purpose, the NEVERMORE_BASE_URL precedent: an
 * exploratory knob, not a durable profile. The Windows/macOS backends
 * take their trust from the OS and ignore it. */
#define NM_TLS_CA_FILE_ENV "NEVERMORE_TLS_CA_FILE"

/* transport_socket.c */
NmConnection *nm_socket_connect_async(const char *host, int port,
                                      unsigned policy, NmConnectInfo *info);

/* The Host header value for `host` at `port` over plain (tls == 0) or TLS:
 * bare host on the scheme's default port (80 plain, 443 TLS), host:port
 * otherwise, [v6] bracketed. Pure: the request serializer and the tests
 * are its callers. 0 on success, -1 on an empty/hostile host or a
 * too-small buffer. */
int nm_host_header_value(const char *host, int port, int tls, char *out,
                         size_t cap);
int nm_socket_connect_probe(NmConnection *conn);
NmTransportStatus nm_socket_request_queue(NmConnection *conn,
                                          const char *method, const char *path,
                                          const NmRequestHeader *headers,
                                          size_t n_headers, const char *body,
                                          size_t body_len);
NmTransportStatus nm_socket_step_send(NmConnection *conn);
int nm_socket_fd(NmConnection *conn);
int nm_socket_wait_ms(const NmConnection *conn);
long nm_socket_read_body(NmConnection *conn, char *buf, size_t buf_len);
NmTransportStatus nm_socket_head_step(NmConnection *conn);

/* Has the body reached a real FRAMING end (see the definition above
 * nm_socket_read_body): the one thing the request queue's refusal and
 * the reuse verdict both ask. */
int nm_socket_body_framing_end(const NmConnection *conn);

/* The reuse verdict (transport.c): the RESPONSE's, computed from the
 * derived framing end + the inline verdict in parse_head — no
 * boolean for a caller to get wrong. The pool's release is its only
 * production caller. */
int nm_connection_reusable(const NmConnection *conn);

/* The keep-alive policy and idle window (transport.c), resolved from
 * the store at the point of use: on = omit `Connection` on requests
 * and shelve completed exchanges; off (the default) = `Connection:
 * close`, today's wire. idle_ms is the pool's window (off is refused
 * by the key's canon, so the resolver's default always applies). */
int nm_connection_keepalive_on(void);
int nm_connection_keepalive_idle_ms(void);

/* Copy the retained response headers (head + trailers — the store
 * nm_response_header reads) into out, up to cap. Returns how many.
 * The fetch's terminal release snapshots them, so nm_fetch_header
 * keeps serving after the connection is gone (it may be reused by
 * the next exchange the moment it is shelved). */
size_t nm_response_headers_copy(const NmConnection *conn,
                                NmResponseHeader *out, size_t cap);

void nm_socket_shutdown(int fd);

/* Wait for `fd` to become ready in one direction (the TLS handshake's
 * wait): 1 = ready, 0 = the deadline passed or the wait failed. ms <= 0
 * = NO deadline (wait indefinitely — the `handshake_timeout = off`
 * spelling). EINTR is retried, never reported as a spent budget: the
 * TUI's SIGWINCH lands mid-handshake. Portable (Windows select ignores
 * nfds). */
int nm_socket_wait_ready_ms(int fd, int for_write, int ms);

/* The TLS handshake's deadline arithmetic (transport.c — next to the
 * budget resolver both read). The handshake used to have four copies of
 * this, one per backend's wait loop; now the connection's step machine
 * reads it and the spent verdict has ONE author (conn_handshake_step),
 * so the four backends cannot spell the same timeout four ways. */
int nm_handshake_left(double t0, int budget_ms);
const char *nm_handshake_timeout_reason(int budget_ms);

/* Connect-walk helpers (transport_socket.c): resolve + store the
 * address list on the connection, start the attempt at index `idx`;
 * the per-attempt budget is measured against nm_monotonic_seconds()
 * (the one clock, clock.h). */
int nm_socket_resolve_addrs(NmConnection *conn, const char *host, int port);
void nm_socket_arm_attempt(NmConnection *conn, int idx);

/* The address walk, one CONNECTING step: arms the current address if
 * none is in flight (the async path does it itself), and otherwise
 * probes it, moving on when it failed or burned its per-address
 * budget. Returns 1 = connected, 0 = still in flight (or freshly
 * re-armed on the next address), -1 = every address failed
 * (err_detail + the process-global connect error carry the reason).
 * Each abandoned address fires the connect notice once. The ONE walk
 * implementation: the phase machine's CONNECTING step. */
int nm_socket_connect_walk(NmConnection *conn);

/* Raw I/O over whichever channel the connection uses (plain or TLS).
 * nm_conn_read returns bytes, 0 = EOF, -1 = error, or
 * NM_READ_WOULD_BLOCK when a non-blocking socket has nothing pending;
 * nm_conn_write returns bytes, -1 = error, or NM_WRITE_WOULD_BLOCK
 * (the write backends' sentinel: a full send window on a non-blocking
 * fd, distinct from a real failure). */
long nm_conn_write(NmConnection *conn, const char *buf, size_t len);
long nm_conn_read(NmConnection *conn, char *buf, size_t len);

/* errno/WSA text for diagnostics ("" when nothing is set). Defined
 * in transport_socket.c; shared with transport.c's step paths. */
const char *nm_sock_errstr(void);

/* TLS backend factories (one per file; guarded by NM_TLS_* defines). */
#if defined(NM_TLS_SCHANNEL)
const NmTlsBackend *nm_tls_backend_schannel(void);

/* tls_schannel.c: resolve a successful DecryptMessage buffer set into
 * "where the plaintext is / how much ciphertext was consumed /
 * what to carry over". The buffer array stays opaquely typed so this
 * header (and POSIX builds) need no Schannel headers; the Windows
 * test constructs real SecBuffers. Exposed because no TLS server
 * exists on Windows, so the record bookkeeping — the bug that shipped
 * silently — is pinned synthetically instead. */
typedef struct NmTlsRecordView
{
    const unsigned char *plain; /* SECBUFFER_DATA payload */
    size_t plain_len;
    int have_plain;
    size_t consumed;            /* ciphertext used: in_len - extra */
    const unsigned char *extra; /* SECBUFFER_EXTRA (the next record) */
    size_t extra_len;
} NmTlsRecordView;

void nm_schannel_record_view(const void *secbufs, size_t n_bufs, size_t in_len,
                             NmTlsRecordView *out);

/* tls_schannel.c: resolve the handshake's input staging — where the
 * bytes Schannel did NOT consume start, and how many there are. The
 * PSDK Schannel client sample's convention: the leftover is reported as
 * SECBUFFER_EXTRA on the second input buffer and sits at the END of the
 * staging buffer. Exposed for the record view's reason (no TLS server
 * exists on Windows to pin it live): a dropped leftover made the next
 * InitializeSecurityContext call parse a buffer starting mid-record,
 * which Schannel answers with SEC_E_INVALID_TOKEN — the intermittent
 * handshake failure. */
typedef struct NmTlsFlightView
{
    size_t keep_off; /* start of the unconsumed tail in the input */
    size_t keep_len; /* bytes to keep (0 = the input was taken whole) */
} NmTlsFlightView;

void nm_schannel_flight_view(int is_extra, size_t extra_len, size_t in_len,
                             NmTlsFlightView *out);
#elif defined(NM_TLS_SECTRANSPORT)
const NmTlsBackend *nm_tls_backend_sectransport(void);
#elif defined(NM_TLS_MBEDTLS)
const NmTlsBackend *nm_tls_backend_mbedtls(void);
#elif defined(NM_TLS_OPENSSL)
const NmTlsBackend *nm_tls_backend_openssl(void);
#endif

#ifdef __cplusplus
}
#endif

#endif // NM_TRANSPORT_INTERNAL_H
