/* tls_mbedtls.c - mbedTLS TLS backend (Linux/BSD; embedded targets)
 *
 * Compiled only when NM_TLS_MBEDTLS is defined. Used when OpenSSL
 * isn't present (or for small/embedded builds): --with-tls=mbedtls.
 *
 * mbedTLS 2.28+/3.x API: mbedtls_ssl_config + mbedtls_ssl_context over a
 * mbedtls_net_context wrapper of the existing fd, system trust via
 * mbedtls_x509_crt_parse_path, hostname verification via
 * mbedtls_ssl_set_hostname. The 2.28 floor is deliberate: Ubuntu
 * 24.04 LTS ships 2.28.8 and every API used here predates 3.0, so the
 * distro package configure recommends actually compiles (CI's
 * linux-mbedtls job pins exactly that).
 *
 * Memory model: one config + trust store + DRBG for the process
 * lifetime (created on first use, never freed); one ssl context + bio
 * per connection, freed at close. No per-read allocation.
 */

#ifdef HAVE_CONFIG_H
#include "config.h" /* NM_TLS_* configure-time backend */
#endif

#ifdef NM_TLS_MBEDTLS

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include "transport_internal.h"

#define MB_MAX_ERR 128

typedef struct MbCtx
{
    mbedtls_ssl_context ssl;
    int fd;
} MbCtx;

/* Process-lifetime shared state (memory reuse). */
static mbedtls_ssl_config g_conf;
static mbedtls_x509_crt g_cacert;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static int g_ready;

static const char *mb_errstr(int ret)
{
    static char buf[MB_MAX_ERR];
    mbedtls_strerror(ret, buf, sizeof(buf));
    return buf;
}

/* The verification verdict outranks mbedtls's one generic
 * "X509 - Certificate verification failed" text: the flag names the cause
 * a reader can act on. First match wins, expired ahead of not-trusted so
 * an expired self-signed certificate reads as expired. */
static const char *mb_verify_reason(uint32_t flags)
{
    if (flags & MBEDTLS_X509_BADCERT_EXPIRED)
        return "certificate has expired";
    if (flags & MBEDTLS_X509_BADCERT_FUTURE)
        return "certificate is not yet valid";
    if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH)
        return "certificate hostname mismatch";
    if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
        return "certificate not trusted (self-signed or unknown issuer)";
    if (flags & MBEDTLS_X509_BADCERT_REVOKED)
        return "certificate revoked";
    if (flags & (MBEDTLS_X509_BADCRL_NOT_TRUSTED |
                 MBEDTLS_X509_BADCRL_EXPIRED | MBEDTLS_X509_BADCRL_FUTURE))
        return "certificate revocation check failed";
    return "certificate verification failed";
}

/* The handshake failure text: a certificate verification verdict is
 * named by its reason, everything else by the library's message. */
static const char *mb_step_errstr(mbedtls_ssl_context *ssl, int ret)
{
    uint32_t vf = mbedtls_ssl_get_verify_result(ssl);
    if (vf != 0) {
        static char buf[MB_MAX_ERR];
        snprintf(buf, sizeof(buf), "certificate verification failed: %s",
                 mb_verify_reason(vf));
        return buf;
    }
    return mb_errstr(ret);
}

static int mb_init_once(void)
{
    if (g_ready)
        return 0;
    mbedtls_ssl_config_init(&g_conf);
    mbedtls_x509_crt_init(&g_cacert);
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);
    int ret = mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                                    (const unsigned char *)"nevermore", 9);
    if (ret != 0)
        return ret;
    ret = mbedtls_ssl_config_defaults(&g_conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0)
        return ret;
    /* System trust anchors: the usual paths; at least one must load. */
    const char *paths[] = { "/etc/ssl/certs/ca-certificates.crt",
                            "/etc/pki/tls/certs/ca-bundle.crt",
                            "/etc/ssl/cert.pem", NULL };
    int loaded = 0;
    for (int i = 0; paths[i]; i++) {
        /* A system bundle may carry individual certificates the
         * parser skips; parse_file answers "0 + how many were kept"
         * on success and a POSITIVE "error class + how many failed"
         * when some were skipped — the kept ones are in the store
         * either way. Only a hard read/parse error (< 0) means "this
         * path is not a bundle": try the next. A strict == 0 test
         * made one skipped certificate in the distribution bundle
         * read as "no trust store at all". */
        int pr = mbedtls_x509_crt_parse_file(&g_cacert, paths[i]);
        if (pr >= 0) {
            loaded = 1;
            break;
        }
    }
    if (!loaded)
        return MBEDTLS_ERR_X509_FILE_IO_ERROR;
    /* Plus any anchor the env names (see NM_TLS_CA_FILE_ENV): a
     * private CA, and the loopback positive test's self-signed cert.
     * A named file that will not parse fails the init — a trust knob
     * that silently does nothing is worse than a loud refusal. */
    const char *extra = getenv(NM_TLS_CA_FILE_ENV);
    if (extra && *extra) {
        ret = mbedtls_x509_crt_parse_file(&g_cacert, extra);
        if (ret != 0)
            return ret;
    }
    mbedtls_ssl_conf_ca_chain(&g_conf, &g_cacert, NULL);
    mbedtls_ssl_conf_authmode(&g_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&g_conf, mbedtls_ctr_drbg_random, &g_drbg);
    g_ready = 1;
    return 0;
}

/* I/O callbacks over the raw fd (mbedtls_net would own its own fd
 * state; we already have one). A would-block errno is MBEDTLS's
 * "not ready yet" (WANT_READ/WANT_WRITE), never a failure: the
 * transport runs the handshake and the record layer on a NON-BLOCKING
 * fd, and the callers wait for readiness themselves (the handshake
 * against its budget, the stream against the event loop). Mapping it
 * to -1 would report a healthy no-data-yet as a fatal read error. */
static int mb_recv(void *ctx, unsigned char *buf, size_t len)
{
    MbCtx *c = ctx;
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }
    if (n == 0)
        return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    return (int)n;
}

static int mb_send(void *ctx, const unsigned char *buf, size_t len)
{
    MbCtx *c = ctx;
    ssize_t n = send(c->fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        return -1;
    }
    return (int)n;
}

static void mbedtls_close(void *ctx);

/* The connection's TLS state, over an already-connected socket: the
 * process-global config init, the per-connection context, the SNI name and
 * the fd's bio. No I/O — the caller steps it. */
static void *mbedtls_handshake_new(int fd, const char *host,
                                   const char **err)
{
    if (err)
        *err = NULL;
    int ret = mb_init_once();
    if (ret != 0) {
        if (err) {
            static char dbg[96];
            snprintf(dbg, sizeof(dbg), "mbedTLS init failed: -0x%04x", -ret);
            *err = dbg;
        }
        return NULL;
    }

    MbCtx *c = calloc(1, sizeof(MbCtx));
    if (!c) {
        if (err)
            *err = "out of memory";
        return NULL;
    }
    c->fd = fd;
    mbedtls_ssl_init(&c->ssl);
    if ((ret = mbedtls_ssl_setup(&c->ssl, &g_conf)) != 0 ||
        (ret = mbedtls_ssl_set_hostname(&c->ssl, host)) != 0) {
        if (err)
            *err = mb_errstr(ret);
        mbedtls_close(c);
        return NULL;
    }
    mbedtls_ssl_set_bio(&c->ssl, c, mb_send, mb_recv, NULL);
    return c;
}

/* ONE mbedtls_ssl_handshake attempt. The transport runs this on a
 * NON-BLOCKING fd, so a step that needs the peer reports WANT_READ/WANT_WRITE
 * (the return code carries the direction); the connection waits, against
 * the handshake budget (handshake_timeout), which is what bounds a peer
 * that goes silent mid-exchange. Without a budget (`off`) the wait is
 * indefinite — the OS default, by request. */
static NmTlsStep mbedtls_handshake_step(void *ctx, int *want_write,
                                        const char **err)
{
    MbCtx *c = ctx;
    if (err)
        *err = NULL;
    int ret = mbedtls_ssl_handshake(&c->ssl);
    if (ret == 0)
        return NM_TLS_STEP_DONE;
    if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
        ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        *want_write = ret == MBEDTLS_ERR_SSL_WANT_WRITE;
        return NM_TLS_STEP_WANT;
    }
    if (err)
        *err = mb_step_errstr(&c->ssl, ret);
    return NM_TLS_STEP_ERR;
}

static long mbedtls_write(void *ctx, const char *buf, size_t len,
                          const char **err)
{
    MbCtx *c = ctx;
    if (err)
        *err = NULL;
    size_t off = 0;
    while (off < len) {
        int ret = mbedtls_ssl_write(&c->ssl, (const unsigned char *)buf + off,
                                    len - off);
        /* Not ready on a non-blocking fd: the send path steps again on
         * writability (-1 with *err NULL is the record layer's
         * would-block convention). The bytes ACCEPTED so far must be
         * reported, not discarded: mbedtls buffers the record it could
         * not flush, so the caller's next call re-enters here with the
         * remainder — and a caller told "nothing was written" re-passes
         * the whole buffer, re-sending the records that already went out
         * (a duplicated body the peer answers with HTTP 400). The fd's
         * send window filling mid-request is the trigger; `off > 0` is
         * the partial-write contract nm_conn_write documents. */
        if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
            ret == MBEDTLS_ERR_SSL_WANT_WRITE)
            return off > 0 ? (long)off : -1;
        if (ret <= 0) {
            if (err)
                *err = mb_errstr(ret);
            return -1;
        }
        off += (size_t)ret;
    }
    return (long)len;
}

static long mbedtls_read(void *ctx, char *buf, size_t len, const char **err)
{
    MbCtx *c = ctx;
    if (err)
        *err = NULL;
    for (;;) {
        int ret = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, len);
        if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
            ret == MBEDTLS_ERR_SSL_WANT_WRITE)
            return NM_READ_WOULD_BLOCK; /* event loop re-drives on ready */
        if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        if (ret < 0) {
            if (err)
                *err = mb_errstr(ret);
            return -1;
        }
        return ret; /* 0-length reads loop; peer-close maps to 0 */
    }
}

static void mbedtls_close(void *ctx)
{
    MbCtx *c = ctx;
    if (!c)
        return;
    mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
    free(c);
}

const NmTlsBackend *nm_tls_backend_mbedtls(void)
{
    static const NmTlsBackend backend = {
        "mbedtls",
        mbedtls_handshake_new,
        mbedtls_handshake_step,
        mbedtls_write,
        mbedtls_read,
        mbedtls_close,
    };
    return &backend;
}

#endif /* NM_TLS_MBEDTLS */
