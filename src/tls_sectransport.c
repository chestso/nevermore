/* tls_sectransport.c - macOS Secure Transport TLS backend
 *
 * Compiled only when NM_TLS_SECTRANSPORT is defined (macOS). Zero
 * external dependencies: Security.framework ships with the OS
 * (frameworks set in configure.ac).
 *
 * Secure Transport (SSLSetIOFuncs with custom read/write callbacks
 * bridging the BSD socket, SSLSetPeerDomainName for hostname
 * verification, system trust anchors via SSLSetSessionOption
 * kSSLSessionOptionBreakOnServerAuthenticated-CLOSED — modern usage
 * prefers the network TLS API, but Secure Transport remains the
 * broadly available C surface on the OSes we target).
 *
 * Memory model: one SSLContextRef per connection; the read/write
 * callbacks are stateless trampolines into the SchCtx. No per-read
 * allocation.
 */

#ifdef HAVE_CONFIG_H
#include "config.h" /* NM_TLS_* configure-time backend */
#endif

#ifdef NM_TLS_SECTRANSPORT

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <Security/SecureTransport.h>

/* Secure Transport is deprecated since macOS 10.15 in favor of
 * Network.framework — a known, accepted cost of the OS-native-only TLS
 * policy (see the header comment): it remains the broadly available C
 * surface on the OSes we target, and the deprecation is informational,
 * not a removal. The -Wdeprecated-declarations notes it raises on
 * every API here are therefore accepted noise, not something to
 * silence: a pragma outlives the reason it was added (and this build
 * has no -Werror to appease). Revisit if/when the backend moves to
 * Network.framework. */

#include "transport_internal.h"

typedef struct StCtx
{
    SSLContextRef ssl;
    int fd;
    int want_write; /* the last IO callback's direction: what the
                     * handshake step reports as its interest */
} StCtx;

/* Secure Transport IO callbacks: bridge the socket. The fd is
 * non-blocking (the transport runs the handshake and the stream that
 * way), so a would-block read/write callback returns errSSLWouldBlock —
 * Secure Transport surfaces that as errSSLWouldBlock out of
 * SSLRead/SSLWrite and the record layer maps it to the transport's
 * would-block sentinel, while the handshake step reports the direction for
 * the event loop to wait on (bounded by the handshake budget). The
 * direction is recorded because SSLHandshake does not say which side it
 * wants. */
static OSStatus st_read(SSLConnectionRef conn, void *data, size_t *len)
{
    /* SecureTransport hands the connection back as the const void* the
     * app passed to SSLSetConnection — this context IS that object. */
    StCtx *c = (StCtx *)conn;
    ssize_t n = read(c->fd, data, *len);
    if (n < 0) {
        *len = 0;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            c->want_write = 0;
            return errSSLWouldBlock;
        }
        return errSSLClosedAbort;
    }
    if (n == 0) {
        *len = 0;
        return errSSLClosedGraceful;
    }
    *len = (size_t)n;
    return noErr;
}

static OSStatus st_write(SSLConnectionRef conn, const void *data,
                         size_t *len)
{
    StCtx *c = (StCtx *)conn;
    ssize_t n = write(c->fd, data, *len);
    if (n < 0) {
        *len = 0;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            c->want_write = 1;
            return errSSLWouldBlock;
        }
        return errSSLClosedAbort;
    }
    *len = (size_t)n;
    return noErr;
}

static void sectransport_close(void *ctx);

/* The connection's TLS state, over an already-connected socket: the
 * context, the hostname-verification target, the IO callbacks and the
 * connection reference. No I/O — the caller steps it. */
static void *sectransport_handshake_new(int fd, const char *host,
                                        const char **err)
{
    if (err)
        *err = NULL;

    StCtx *c = calloc(1, sizeof(StCtx));
    if (!c) {
        if (err)
            *err = "out of memory";
        return NULL;
    }
    c->fd = fd;

    c->ssl = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
    if (!c->ssl) {
        if (err)
            *err = "SSLCreateContext failed";
        free(c);
        return NULL;
    }

    /* Hostname verification (RFC 2818 style) + system anchors. */
    OSStatus st = SSLSetPeerDomainName(c->ssl, host, strlen(host));
    if (st == noErr)
        st = SSLSetIOFuncs(c->ssl, st_read, st_write);
    if (st == noErr)
        st = SSLSetConnection(c->ssl, c);
    if (st != noErr) {
        if (err)
            *err = "SSL context setup failed";
        sectransport_close(c);
        return NULL;
    }
    return c;
}

/* ONE SSLHandshake attempt. Secure Transport does verification during the
 * handshake; a failure returns errSSLXCertChainInvalid etc. The fd is
 * non-blocking, so a step that needs the peer comes back errSSLWouldBlock:
 * report the direction the IO callbacks recorded and the connection waits
 * for it, against the handshake budget (handshake_timeout), which is what
 * bounds a peer that goes silent mid-exchange. (The old loop `continue`d on
 * would-block — an unbounded busy spin the moment the fd stopped blocking.)
 * Without a budget (`off`) the wait is indefinite: the OS default, by
 * request. */
static NmTlsStep sectransport_handshake_step(void *ctx, int *want_write,
                                             const char **err)
{
    StCtx *c = ctx;
    if (err)
        *err = NULL;
    OSStatus st = SSLHandshake(c->ssl);
    if (st == noErr)
        return NM_TLS_STEP_DONE;
    if (st == errSSLWouldBlock) {
        *want_write = c->want_write;
        return NM_TLS_STEP_WANT;
    }
    if (err)
        *err = "TLS handshake failed";
    return NM_TLS_STEP_ERR;
}

static long sectransport_write(void *ctx, const char *buf, size_t len,
                               const char **err)
{
    StCtx *c = ctx;
    if (err)
        *err = NULL;
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        OSStatus st = SSLWrite(c->ssl, buf + done, chunk, &chunk);
        if (st == errSSLWouldBlock)
            return done > 0 ? (long)done : -1; /* step again on writable */
        if (st != noErr) {
            if (err)
                *err = "SSLWrite failed";
            return -1;
        }
        done += chunk;
    }
    return (long)done;
}

static long sectransport_read(void *ctx, char *buf, size_t len,
                              const char **err)
{
    StCtx *c = ctx;
    if (err)
        *err = NULL;
    size_t got = len;
    OSStatus st = SSLRead(c->ssl, buf, got, &got);
    if (st == errSSLWouldBlock)
        return got > 0 ? (long)got : NM_READ_WOULD_BLOCK;
    if (st == noErr)
        return (long)got;
    if (st == errSSLClosedGraceful || st == errSSLClosedNoNotify)
        return got > 0 ? (long)got : 0;
    if (err)
        *err = "SSLRead failed";
    return -1;
}

static void sectransport_close(void *ctx)
{
    StCtx *c = ctx;
    if (!c)
        return;
    if (c->ssl) {
        SSLClose(c->ssl);
        CFRelease(c->ssl);
    }
    free(c);
}

const NmTlsBackend *nm_tls_backend_sectransport(void)
{
    static const NmTlsBackend backend = {
        "sectransport",
        sectransport_handshake_new,
        sectransport_handshake_step,
        sectransport_write,
        sectransport_read,
        sectransport_close,
    };
    return &backend;
}

#endif /* NM_TLS_SECTRANSPORT */
