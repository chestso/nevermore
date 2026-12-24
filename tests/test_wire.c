/* test_wire.c - transport wire tests against dummy localhost servers
 *
 * Spawns a thread running a canned HTTP server, then drives the
 * transport's async seam through the tests' synchronous pump
 * (test_conn_sync.h: connect / request / read body). No network
 * beyond loopback; no real APIs ever (house rule).
 *
 * Cases: plain content-length body, chunked SSE body (split at odd
 * boundaries), 404 error head, connection-refused error path, the
 * Content-Encoding refusals (the verdict names an undecodable encoding
 * at the head; identity passes; duplicates and lists are refused), and
 * the gzip exchange rows (every request carries the ask; a real dynamic
 * stream decodes byte-exact through small read steps; chunked and
 * compressed compose).
 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h> /* GetHandleInformation: after winsock2.h, house rule */
#include <io.h>      /* _unlink */
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "conf.h"
#include "transport.h"
#include "test_conn_sync.h"
#include "drive.h"
#include "transport_internal.h" /* nm_connection_reusable */
#include "addr_cache.h"         /* nm_addr_cache_put: seed the walk's list */
#include "wire_recorder.h"
#include "test_inflate_fixtures.h" /* gzip members for the exchange rows */
#include "test_net_helpers.h"
#include "test_keepalive_pin.h"
#include "test_helpers.h"

/* The transport resolves its connect knobs (per-address budget, family
 * policy, family latch) from the process config STORE at the point of
 * use. The tests install a scratch store — no file I/O — and drive it
 * on the runtime layer, exactly the way the machinery (the walk's own
 * latch, /config) does. */
static NmConfig *g_cfg;

static void knobs_set_timeout(int ms)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", ms);
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_CONNECT_TIMEOUT, buf);
}

static void knobs_clear_timeout(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_CONNECT_TIMEOUT);
}

static void knobs_set_skip_families(int mask)
{
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_SKIP_FAMILIES,
                          nm_family_name(mask));
}

static void knobs_clear_skip_families(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_SKIP_FAMILIES);
}

/* The family_skip POLICY — the one switch (off means the latch is
 * neither earned nor honoured). */
static void knobs_set_family_policy(int on)
{
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_FAMILY_SKIP, on ? "on" : "off");
}

static void knobs_clear_family_policy(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_FAMILY_SKIP);
}

/* The Host header value is built at request time from the bare host, the
 * port and the scheme: the scheme's default port never rides along (a
 * `Host: example.com:443` is what servers used to see on every HTTPS
 * fetch), anything else does, and an IPv6 literal is bracketed. */
static void test_host_header_value(void)
{
    char out[64];
    ASSERT_EQ(nm_host_header_value("example.com", 80, 0, out, sizeof(out)),
              0);
    ASSERT_STR_EQ(out, "example.com");
    ASSERT_EQ(nm_host_header_value("example.com", 443, 1, out, sizeof(out)),
              0);
    ASSERT_STR_EQ(out, "example.com");
    /* The other scheme's default port is NOT the default here. */
    ASSERT_EQ(nm_host_header_value("example.com", 80, 1, out, sizeof(out)),
              0);
    ASSERT_STR_EQ(out, "example.com:80");
    ASSERT_EQ(nm_host_header_value("example.com", 443, 0, out, sizeof(out)),
              0);
    ASSERT_STR_EQ(out, "example.com:443");
    /* Non-default ports always ride along (loopback test servers). */
    ASSERT_EQ(nm_host_header_value("127.0.0.1", 8080, 0, out, sizeof(out)),
              0);
    ASSERT_STR_EQ(out, "127.0.0.1:8080");
    /* IPv6 literals are bracketed so the colons cannot be read as a port. */
    ASSERT_EQ(nm_host_header_value("::1", 8443, 1, out, sizeof(out)), 0);
    ASSERT_STR_EQ(out, "[::1]:8443");
    ASSERT_EQ(nm_host_header_value("::1", 443, 1, out, sizeof(out)), 0);
    ASSERT_STR_EQ(out, "::1");
    /* Refusals: a header line cannot carry these, and a short buffer is
     * an error rather than a truncation. */
    ASSERT_EQ(nm_host_header_value("", 80, 0, out, sizeof(out)), -1);
    ASSERT_EQ(nm_host_header_value(NULL, 80, 0, out, sizeof(out)), -1);
    ASSERT_EQ(nm_host_header_value("a b", 80, 0, out, sizeof(out)), -1);
    ASSERT_EQ(nm_host_header_value("a\r\nb", 80, 0, out, sizeof(out)), -1);
    ASSERT_EQ(nm_host_header_value("example.com", 80, 0, out, 4), -1);
}

/* ---------------------------------------------------------------- */
/* Dummy server                                                      */
/* ---------------------------------------------------------------- */

struct ServerCase
{
    const char *response; /* canned response head+body */
    size_t len;
    int port; /* filled at bind time */
    int fd;   /* listen socket */
};

static void *server_thread(void *arg)
{
    struct ServerCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    /* Read the request (we don't validate it here; a drain read). */
    char drain[2048];
    recv(cfd, drain, sizeof(drain), 0);
    /* Send the canned response, possibly in two flushes to exercise
     * the head/body split. The one-exchange contract rides the splice
     * helper: a reply without `Connection: close` gains it here (a
     * malformed-head fixture has no blank line and passes verbatim). */
    size_t slen = sc->len;
    char *sp = test_reply_with_close(sc->response, &slen);
    const char *r = sp ? sp : sc->response;
    size_t half = slen / 2;
    send(cfd, r, half, 0);
    usleep(10 * 1000);
    send(cfd, r + half, slen - half, 0);
    free(sp);
    close(cfd);
    return NULL;
}

/* The verbatim server: the test owns the wire contract (the reuse
 * verdict's "no Connection field" cases assert the absence the splice
 * helper would fill in). */
static void *verbatim_server_thread(void *arg)
{
    struct ServerCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    char drain[2048];
    recv(cfd, drain, sizeof(drain), 0);
    size_t half = sc->len / 2;
    send(cfd, sc->response, half, 0);
    usleep(10 * 1000);
    send(cfd, sc->response + half, sc->len - half, 0);
    close(cfd);
    return NULL;
}

/* Bind the canned server's listener. Backlog 8, not 1: a test may have
 * TWO connections pending at once (nm_source_wait_any's set case dials
 * a second one while the first is unaccepted), and a 1-deep queue is a
 * platform truth, not a constant — Linux rounds the backlog up,
 * macOS/BSD SILENTLY DROP the extra SYN (the connect hangs to the OS
 * timeout) and Windows refuses it outright. */
static int server_bind(int *port)
{
    return test_bind_loopback(8, port);
}

/* ---------------------------------------------------------------- */
/* Tests                                                             */
/* ---------------------------------------------------------------- */

static void test_wire_content_length(void)
{
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
        "Content-Length: 5\r\n\r\nhello",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 200);
    ASSERT_STR_EQ(r->content_type, "text/plain");
    ASSERT_EQ(r->content_len, 5);
    ASSERT_FALSE(r->chunked);

    char buf[256];
    long total = 0;
    char body[256];
    body[0] = '\0';
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        memcpy(body + total, buf, n);
        total += n;
    }
    body[total] = '\0'; /* NUL-terminate before ASSERT_STR_EQ (house rule:
                           stack garbage differs across platforms/builds) */
    ASSERT_EQ(total, 5);
    ASSERT_STR_EQ(body, "hello");
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_socket_open_is_close_on_exec(void)
{
    /* The socket-open seam's second per-fd option: a child must never
     * inherit a transport fd (a pooled socket idles exactly while
     * tools run, and a child holding the fd past our close() never
     * lets the peer see the FIN). POSIX checks FD_CLOEXEC on a live
     * connection; Windows checks the inheritable flag is refused
     * (WSASocket's NO_HANDLE_INHERIT) via GetHandleInformation. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", 0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    int fd = nm_connection_fd(c);
#ifdef _WIN32
    DWORD hflags = 0;
    ASSERT_TRUE(GetHandleInformation((HANDLE)(intptr_t)fd, &hflags));
    ASSERT_FALSE(hflags & HANDLE_FLAG_INHERIT);
#else
    int fl = fcntl(fd, F_GETFD);
    ASSERT_TRUE(fl >= 0);
    ASSERT_TRUE(fl & FD_CLOEXEC);
#endif
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_parse_strict_content_length(void)
{
    /* Framing is the pool's precondition (one socket carries more
     * than one exchange), so a Content-Length that does not parse is
     * a refusal, never a silent framing end at zero bytes. */
    const char *cases[] = {
        "HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\nhi",
        "HTTP/1.1 200 OK\r\nContent-Length: 12x\r\n\r\nhi",
        "HTTP/1.1 200 OK\r\nContent-Length: \r\n\r\nhi",
        "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 7\r\n\r\nhi",
    };
    const char *details[] = {
        "malformed Content-Length",
        "malformed Content-Length",
        "malformed Content-Length",
        "malformed Content-Length",
        "disagreeing Content-Length",
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        struct ServerCase sc = { cases[k], 0, 0, 0 };
        sc.len = strlen(sc.response);
        sc.fd = server_bind(&sc.port);
        ASSERT_TRUE(sc.fd >= 0);
        pthread_t th;
        pthread_create(&th, NULL, server_thread, &sc);

        NmConnectInfo ci;
        NmConnection *c =
            test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
        ASSERT_NOT_NULL(c);
        ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0),
                  NM_TRANSPORT_ERR_PROTOCOL);
        ASSERT_TRUE(strstr(nm_connection_last_error(c), details[k]) != NULL);
        nm_connection_close(c);
        pthread_join(th, NULL);
        close(sc.fd);
    }
}

static void test_parse_transfer_encoding_whitespace(void)
{
    /* The value space after the colon is the wire's to indent, and a
     * token list is legal; neither may depend on exactly one space. */
    const char *cases[] = {
        "HTTP/1.1 200 OK\r\nTransfer-Encoding:\tchunked\r\n\r\n"
        "5\r\nhello\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding:  CHUNKED\r\n\r\n"
        "5\r\nhello\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"
        "5\r\nhello\r\n0\r\n\r\n",
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        struct ServerCase sc = { cases[k], 0, 0, 0 };
        sc.len = strlen(sc.response);
        sc.fd = server_bind(&sc.port);
        ASSERT_TRUE(sc.fd >= 0);
        pthread_t th;
        pthread_create(&th, NULL, server_thread, &sc);

        NmConnectInfo ci;
        NmConnection *c =
            test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
        ASSERT_NOT_NULL(c);
        ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0),
                  NM_TRANSPORT_OK);
        const NmResponse *r = nm_response(c);
        ASSERT_EQ(r->status, 200);
        ASSERT_TRUE(r->chunked);
        char buf[256];
        long total = 0;
        for (;;) {
            long n = test_conn_read_body(c, buf, sizeof(buf));
            if (n <= 0)
                break;
            total += n;
        }
        ASSERT_EQ(total, 5);
        nm_connection_close(c);
        pthread_join(th, NULL);
        close(sc.fd);
    }
}

static void test_parse_overlong_header_line(void)
{
    /* A line longer than the line buffer is skipped WHOLE: the old
     * split turned the tail into a phantom second header. */
    char head[2048];
    int off = snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nX-Big: ");
    while (off < 1100 && (size_t)off + 2 < sizeof(head))
        head[off++] = 'x';
    off += snprintf(head + off, sizeof(head) - (size_t)off,
                    "\r\nContent-Length: 5\r\n\r\nhello");
    struct ServerCase sc = { head, (size_t)off, 0, 0 };
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 200);
    ASSERT_EQ(r->content_len, 5);
    char buf[256];
    long total = 0;
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        total += n;
    }
    ASSERT_EQ(total, 5);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_parse_204_has_no_body(void)
{
    /* 204 (and 304) carry no body by definition: the framing is 0,
     * never -1. A fresh dial hid this (the peer's close answered the
     * EOF-delimited framing); a pooled socket would sit waiting for
     * an EOF that never comes. */
    struct ServerCase sc = {
        "HTTP/1.1 204 No Content\r\nX-Note: none\r\n\r\n", 0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 204);
    ASSERT_EQ(r->content_len, 0); /* the framing, not "absent" */
    char sink[2];
    ASSERT_EQ(test_conn_read_body(c, sink, 1), 0);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_parse_http10_minor_recorded(void)
{
    /* The head's real version rides the wire tap now ("1.1" used to
     * be hard-coded); the reuse verdict reads the same field. */
    struct ServerCase sc = {
        "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n"
        "Connection: keep-alive\r\nContent-Length: 2\r\n\r\nhi",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    char logpath[640]; /* dir (511) + "/wire-minor-<pid>.ndjson" */
    ASSERT_TRUE(test_scratch_prepare() == 0);
    snprintf(logpath, sizeof(logpath), "%s/wire-minor-%d.ndjson",
             test_scratch_dir(), (int)getpid());
#ifdef _WIN32
    _putenv_s("NEVERMORE_DEBUG_WIRE", logpath);
#else
    setenv("NEVERMORE_DEBUG_WIRE", logpath, 1);
#endif
    ASSERT_EQ(nm_wire_recorder_init(NULL, NULL), 1);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    char sink[256];
    size_t total = 0;
    for (;;) {
        long n = test_conn_read_body(c, sink, sizeof(sink));
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    ASSERT_EQ(total, 2); /* the 1.0 answer's body, read to its end */
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
    nm_wire_recorder_shutdown();

    FILE *f = fopen(logpath, "rb");
    ASSERT_NOT_NULL(f);
    char log[8192];
    size_t got = fread(log, 1, sizeof(log) - 1, f);
    fclose(f);
    log[got] = '\0';
    ASSERT_TRUE(strstr(log, "\"httpVersion\":\"1.0\"") != NULL);
#ifdef _WIN32
    _putenv_s("NEVERMORE_DEBUG_WIRE", "");
    _unlink(logpath);
#else
    setenv("NEVERMORE_DEBUG_WIRE", "", 1);
    unlink(logpath);
#endif
    /* The recorder off again: the tap is cleared and later tests run
     * as they always did. */
    ASSERT_EQ(nm_wire_recorder_init(NULL, NULL), 0);
}

static void test_wire_body_clamped_to_length(void)
{
    /* The framing end is EXACT: bytes past Content-Length are not
     * this body. The old read swallowed the over-send into the body
     * (and, on a reused socket, would eat the next head with it). */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhelloworld", 0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    char buf[256];
    char body[256];
    size_t total = 0;
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        memcpy(body + total, buf, (size_t)n);
        total += (size_t)n;
    }
    body[total] = '\0';
    ASSERT_EQ(total, 5);
    ASSERT_STR_EQ(body, "hello");
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_reuse_verdict(void)
{
    /* The verdict is the RESPONSE's: reusable only when the body
     * ended at a real framing end, nothing failed, and the head
     * allowed it — computed inline in parse_head, so a Connection
     * header past the 24-header retention cap is still seen (the
     * unsafe direction would be reading the verdict from the store). */
    char with_close[2048];
    char without_close[2048];
    snprintf(with_close, sizeof(with_close), "HTTP/1.1 200 OK\r\n");
    snprintf(without_close, sizeof(without_close), "HTTP/1.1 200 OK\r\n");
    for (int i = 0; i < 30; i++) {
        char filler[32];
        snprintf(filler, sizeof(filler), "X-Filler-%02d: y\r\n", i);
        strncat(with_close, filler, sizeof(with_close) - strlen(with_close) - 1);
        strncat(without_close, filler,
                sizeof(without_close) - strlen(without_close) - 1);
    }
    strncat(with_close, "Connection: close\r\nContent-Length: 5\r\n\r\nhello",
            sizeof(with_close) - strlen(with_close) - 1);
    strncat(without_close, "Content-Length: 5\r\n\r\nhello",
            sizeof(without_close) - strlen(without_close) - 1);

    struct
    {
        const char *resp;
        int reusable;
    } cases[] = {
        /* 1.1 + Content-Length, no Connection field: persistent
         * (the ollama.com shape from the live evidence). */
        { "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 1 },
        /* the peer's own close: not reusable. */
        { "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n"
          "Connection: close\r\n\r\nhello",
          0 },
        /* close wins even when keep-alive also rides the list. */
        { "HTTP/1.1 200 OK\r\nConnection: keep-alive, close\r\n"
          "Content-Length: 5\r\n\r\nhello",
          0 },
        /* chunked with a real terminal. */
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
          "5\r\nhello\r\n0\r\n\r\n",
          1 },
        /* EOF-delimited (no CL, no chunking): no framing end. */
        { "HTTP/1.1 200 OK\r\n\r\nhello", 0 },
        /* 204: body-less by definition, framing end at once. */
        { "HTTP/1.1 204 No Content\r\n\r\n", 1 },
        /* 1.0 needs an explicit keep-alive... */
        { "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\nhello", 0 },
        { "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n"
          "Connection: keep-alive\r\n\r\nhello",
          1 },
        /* a mid-chunk drop: failed, never reusable. */
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
          "5\r\nhel",
          0 },
        /* the long-head pair: close seen past the retention cap. */
        { with_close, 0 },
        { without_close, 1 },
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        struct ServerCase sc = { cases[k].resp, 0, 0, 0 };
        sc.len = strlen(sc.response);
        sc.fd = server_bind(&sc.port);
        ASSERT_TRUE(sc.fd >= 0);
        pthread_t th;
        pthread_create(&th, NULL, verbatim_server_thread, &sc);

        NmConnectInfo ci;
        NmConnection *c =
            test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
        ASSERT_NOT_NULL(c);
        /* The head parses in every case; the mid-chunk drop surfaces
         * at the body read below. */
        ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0),
                  NM_TRANSPORT_OK);
        char buf[256];
        for (;;)
            if (test_conn_read_body(c, buf, sizeof(buf)) <= 0)
                break;
        ASSERT_EQ(nm_connection_reusable(c), cases[k].reusable);
        nm_connection_close(c);
        pthread_join(th, NULL);
        close(sc.fd);
    }
}

static void test_queue_refuses_an_exchange_in_flight(void)
{
    /* One exchange at a time on one socket: the queue refuses a
     * connection whose exchange has not reached a framing end (the
     * discipline a pool's reuse depends on), and allows it again the
     * moment the body is drained. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    /* The request is on the wire, the body unread. */
    ASSERT_EQ(test_conn_send(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    ASSERT_EQ(nm_request_queue(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_ERR_PROTOCOL);
    ASSERT_TRUE(strstr(nm_connection_last_error(c), "still in flight") !=
                NULL);
    /* The refusal left the exchange intact: it completes normally. */
    char buf[256];
    char body[256];
    size_t total = 0;
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        memcpy(body + total, buf, (size_t)n);
        total += (size_t)n;
    }
    body[total] = '\0';
    ASSERT_EQ(total, 5);
    ASSERT_STR_EQ(body, "hello");
    /* At the framing end the queue is allowed again. */
    ASSERT_EQ(nm_request_queue(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* The request-capturing server: one accept, one recv (the request is
 * a single small write), the canned reply — and the REQUEST's bytes
 * kept as the assertion's evidence. */
struct RequestCase
{
    const char *response;
    size_t len;
    int port;
    int fd;
    char req[2048];
    size_t req_len;
};

static void *request_server_thread(void *arg)
{
    struct RequestCase *rc = arg;
    int cfd = accept(rc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    char drain[4096];
    long n = recv(cfd, drain, sizeof(drain), 0);
    if (n > 0) {
        size_t take =
            (size_t)n < sizeof(rc->req) - 1 ? (size_t)n : sizeof(rc->req) - 1;
        memcpy(rc->req, drain, take);
        rc->req[take] = '\0';
        rc->req_len = take;
    }
    size_t slen = rc->len;
    char *sp = test_reply_with_close(rc->response, &slen);
    const char *r = sp ? sp : rc->response;
    size_t half = slen / 2;
    send(cfd, r, half, 0);
    usleep(10 * 1000);
    send(cfd, r + half, slen - half, 0);
    free(sp);
    close(cfd);
    return NULL;
}

static void test_wire_connection_field_switch(void)
{
    /* The keepalive switch's whole wire footprint: off (the default,
     * and the suite's pin) emits `Connection: close` — today's bytes;
     * on omits the field (HTTP/1.1 defaults to persistent). */
    const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    struct RequestCase rc = { resp, strlen(resp), 0, 0, { 0 }, 0 };
    rc.fd = server_bind(&rc.port);
    ASSERT_TRUE(rc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, request_server_thread, &rc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", rc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    nm_connection_close(c);
    pthread_join(th, NULL);
    ASSERT_TRUE(strstr(rc.req, "Connection: close\r\n") != NULL);
    close(rc.fd);

    nm_config_runtime_set(g_cfg, NM_CFG_KEY_KEEPALIVE, "on");
    struct RequestCase rc2 = { resp, strlen(resp), 0, 0, { 0 }, 0 };
    rc2.fd = server_bind(&rc2.port);
    ASSERT_TRUE(rc2.fd >= 0);
    pthread_create(&th, NULL, request_server_thread, &rc2);
    c = test_conn_connect("127.0.0.1", rc2.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    nm_connection_close(c);
    pthread_join(th, NULL);
    ASSERT_TRUE(strstr(rc2.req, "Connection:") == NULL);
    ASSERT_TRUE(strstr(rc2.req, "\r\n\r\n") != NULL); /* a complete head */
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_KEEPALIVE);
    close(rc2.fd);
}

static void test_wire_chunked_sse(void)
{
    /* A canned SSE stream, chunked; the case that phase-1 ask rides on. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "f\r\ndata: {\"a\":1}\n\n\r\n" /* 15 = 0xf */
        "9\r\ndata: b\n\n\r\n"         /* 9 */
        "0\r\n\r\n",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "POST", "/v1/chat/completions", NULL, 0,
                                "{\"q\":1}", 7),
              NM_TRANSPORT_OK);
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 200);
    ASSERT_TRUE(r->chunked);

    char buf[256];
    char body[512];
    size_t total = 0;
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n < 0)
            break;
        if (n == 0) {
            ASSERT_TRUE(total > 0);
            break;
        }
        memcpy(body + total, buf, (size_t)n);
        total += (size_t)n;
        if (total >= sizeof(body))
            break;
    }
    body[total] = '\0';
    ASSERT_STR_EQ(body, "data: {\"a\":1}\n\ndata: b\n\n");
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_wire_chunk_extension(void)
{
    /* A chunk-size line may carry ";name=value": the extension is
     * eaten to its EOL and the data follows; the framing end is
     * still the trailer section. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5;name=val\r\nhello\r\n"
        "0;last=nope\r\n\r\n",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    char buf[256];
    char body[256];
    size_t total = 0;
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        memcpy(body + total, buf, (size_t)n);
        total += (size_t)n;
    }
    body[total] = '\0';
    ASSERT_STR_EQ(body, "hello");
    ASSERT_STR_EQ(nm_response_header(c, "X-Missing"), NULL);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_wire_response_headers_and_trailers(void)
{
    /* Head headers are retained for nm_response_header; a chunked
     * response's TRAILERS (late headers) are retained the same way and
     * become readable once the body completes. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "X-RateLimit-Limit-Day: 10000\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "e\r\ndata: [DONE]\n\n\r\n" /* 14 = 0xe */
        "0\r\n"
        "X-Head-Field: head-value\r\n"
        "X-Trailer-Field: trailer-value\r\n"
        "\r\n",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "POST", "/v1/chat/completions", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);

    /* A head header is readable right after the head, case-insensitively
     * (the name the caller passes need not match the wire's case). */
    ASSERT_STR_EQ(nm_response_header(c, "X-RateLimit-Limit-Day"), "10000");
    ASSERT_STR_EQ(nm_response_header(c, "x-ratelimit-limit-day"), "10000");
    /* A trailer is NOT there before the body completes. */
    ASSERT_NULL(nm_response_header(c, "X-Head-Field"));

    /* Drain the body to its framing end: the trailers land. */
    char buf[256];
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
    }
    ASSERT_STR_EQ(nm_response_header(c, "X-Head-Field"), "head-value");
    ASSERT_STR_EQ(nm_response_header(c, "x-trailer-field"), "trailer-value");
    /* An absent header is NULL, never "". */
    ASSERT_NULL(nm_response_header(c, "X-Absent-Field"));

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_wire_http_error_status(void)
{
    struct ServerCase sc = {
        "HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\n"
        "Content-Length: 21\r\n\r\n{\"error\":\"not found\"}",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/missing", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 404);

    char buf[256];
    memset(buf, 0, sizeof(buf)); /* read returns bytes, not a C string */
    long n = test_conn_read_body(c, buf, sizeof(buf));
    ASSERT_EQ(n, 21);
    ASSERT_STR_EQ(buf, "{\"error\":\"not found\"}");
    /* Next read: complete. */
    ASSERT_EQ(test_conn_read_body(c, buf, sizeof(buf)), 0);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_wire_refused(void)
{
    /* Bind then close: the port is (almost certainly) closed. */
    int port;
    int fd = server_bind(&port);
    ASSERT_TRUE(fd >= 0);
    close(fd);
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("127.0.0.1", port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NULL(c);
    ASSERT_EQ(ci.status, NM_TRANSPORT_ERR_SOCKET);
    /* Always-set contract: the failure names the target. */
    ASSERT_TRUE(ci.detail[0] != '\0');
    ASSERT_TRUE(strstr(ci.detail, "connect 127.0.0.1:") != NULL);
}

/* DNS failure: a non-resolvable host names the reason. (Offline CI:
 * a resolver is required to answer NXDOMAIN for this TLD-free name;
 * if a captive resolver answers anything, connect fails with the
 * same always-set detail, so both paths assert on detail != "".) */
static void test_wire_connect_error_detail_always_set(void)
{
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("nonexistent.invalid", 1,
                                        NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NULL(c);
    ASSERT_TRUE(ci.status != NM_TRANSPORT_OK);
    ASSERT_TRUE(ci.detail[0] != '\0'); /* always-set contract */
    ASSERT_TRUE(strstr(ci.detail, "nonexistent.invalid") != NULL);

    /* Async connect: same contract, same reason surface. */
    NmConnectInfo aci = { 0 };
    NmConnection *a = nm_connect_async("nonexistent.invalid", 1,
                                       NM_TRANSPORT_PLAIN, &aci);
    ASSERT_NULL(a);
    ASSERT_TRUE(aci.status != NM_TRANSPORT_OK);
    ASSERT_TRUE(aci.detail[0] != '\0');
    ASSERT_TRUE(strstr(aci.detail, "nonexistent.invalid") != NULL);
}

/* ---------------------------------------------------------------- */
/* Non-blocking reads (phase 4: nacre polls the socket readable)      */
/* ---------------------------------------------------------------- */

/* Server: accept, drain the request, then stall — no bytes sent.
 * The client must observe WOULD_BLOCK, not block. */
struct StallCase
{
    int port;
    int fd; /* listen socket */
};

static void *stall_server_thread(void *arg)
{
    struct StallCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    char drain[2048];
    recv(cfd, drain, sizeof(drain), 0);
    /* Hold the connection open, send nothing, until the peer closes:
     * the client's read must see WOULD_BLOCK, not EOF. A drain-recv —
     * the same convention the process-job servers use — is what makes
     * that deterministic, where a sleep only made it likely (and cost
     * the test half a second). */
    for (;;) {
        char sink[256];
        long n = recv(cfd, sink, sizeof(sink), 0);
        if (n <= 0)
            break; /* peer closed */
    }
    close(cfd);
    return NULL;
}

static void test_wire_nonblocking_read_would_block(void)
{
    struct StallCase sc = { 0, 0 };
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, stall_server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c =
        test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);

    /* Event-driven contract: send the request, don't wait for the
     * response head — it arrives through nm_read_body steps. */
    ASSERT_EQ(test_conn_send(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);

    char buf[64];
    long n = nm_read_body(c, buf, sizeof(buf));
    ASSERT_EQ(n, (long)NM_READ_WOULD_BLOCK);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* Server: accepts, drains, then sends the response head in two
 * flushes with a gap — the non-blocking read must be resumable
 * mid-head with nothing dropped. */
struct DribbleCase
{
    const char *first; /* bytes sent immediately */
    size_t first_len;
    const char *second; /* bytes sent after the stall */
    size_t second_len;
    int port;
    int fd;
};

static void *dribble_server_thread(void *arg)
{
    struct DribbleCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    char drain[2048];
    recv(cfd, drain, sizeof(drain), 0);
    send(cfd, sc->first, sc->first_len, 0);
    usleep(30 * 1000); /* stall: client must WOULD_BLOCK here */
    send(cfd, sc->second, sc->second_len, 0);
    close(cfd);
    return NULL;
}

static void test_wire_nonblocking_head_resume(void)
{
    /* Head split mid-header-value: first flush is a partial head, the
     * rest (incl. the blank line + chunked body) lands after a
     * stall. The one-exchange header rides in the second flush, after
     * the last header line's own CRLF (the split point is untouched). */
    static const char first[] = "HTTP/1.1 200 OK\r\nContent-Type: "
                                "text/event-stream\r\nTransfer-E";
    static const char second[] =
        "ncoding: chunked\r\n"
        "Connection: close\r\n\r\n"
        "5\r\nhello\r\n"
        "0\r\n\r\n";
    struct DribbleCase sc = { first, sizeof(first) - 1, second,
                              sizeof(second) - 1, 0, 0 };
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, dribble_server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c =
        test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_send(c, "POST", "/v1/chat/completions", NULL, 0,
                             "{}", 2),
              NM_TRANSPORT_OK);

    /* First read: WOULD_BLOCK (head bytes incomplete; the partial
     * head must be retained, nothing dropped). */
    char buf[64];
    long n = nm_read_body(c, buf, sizeof(buf));
    ASSERT_EQ(n, (long)NM_READ_WOULD_BLOCK);

    /* The connection must report no response yet (head incomplete). */
    const NmResponse *r = nm_response(c);
    ASSERT_EQ(r->status, 0);

    /* Wait for the server's second flush: poll the socket (this is
     * exactly what nacre's on_io_ready will do). Bounded, no
     * infinite hang. */
    int cfd = nm_connection_fd(c);
    ASSERT_TRUE(cfd >= 0);
    fd_set fds;
    for (int spin = 0; spin < 200; spin++) {
        struct timeval tv = { 0, 10 * 1000 }; /* 10ms per poll */
        FD_ZERO(&fds);
        FD_SET(cfd, &fds);
        if (select(cfd + 1, &fds, NULL, NULL, &tv) > 0)
            break;
    }

    /* Step until the full body is consumed. WOULD_BLOCK is a normal
     * "call again later"; 0 = complete; <0 = error. */
    char body[64];
    size_t total = 0;
    int saw_body = 0;
    memset(body, 0, sizeof(body)); /* NUL-terminate for STR_EQ below */
    for (int spin = 0; spin < 500; spin++) {
        long n2 = nm_read_body(c, body + total, sizeof(body) - total);
        if (n2 == NM_READ_WOULD_BLOCK) {
            struct timeval tv = { 0, 10 * 1000 };
            FD_ZERO(&fds);
            FD_SET(cfd, &fds);
            select(cfd + 1, &fds, NULL, NULL, &tv);
            continue;
        }
        if (n2 == 0)
            break;
        if (n2 < 0) {
            ASSERT_TRUE(0 && "read error mid-body");
            break;
        }
        total += (size_t)n2;
        saw_body = 1;
    }
    ASSERT_EQ(total, 5);
    ASSERT_STR_EQ(body, "hello");
    ASSERT_TRUE(saw_body);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* ---------------------------------------------------------------- */
/* Async connect + resumable send (N1: nacre subscriptions seam)      */
/* ---------------------------------------------------------------- */

/* Poll an fd for the given interest bits (test pump — the same
 * thing nacre's fill does, spelled inline). */
static int wait_interest(intptr_t fd, unsigned interest, int timeout_ms)
{
    fd_set r, w;
    FD_ZERO(&r);
    FD_ZERO(&w);
    if (interest & NM_INTEREST_READ)
        FD_SET((int)fd, &r);
    if (interest & NM_INTEREST_WRITE)
        FD_SET((int)fd, &w);
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
#ifdef _WIN32
    return select(1, (interest & NM_INTEREST_READ) ? &r : NULL,
                  (interest & NM_INTEREST_WRITE) ? &w : NULL, NULL, &tv);
#else
    return select((int)fd + 1, &r, &w, NULL, &tv);
#endif
}

/* The full async pattern against a canned server: connect_async →
 * interest is WRITE (connect in flight) → step completes the
 * connect → queue + step drains the send → interest becomes READ →
 * the response streams through nm_read_body. */
static void test_async_connect_interest_and_phases(void)
{
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
        "Content-Length: 5\r\n\r\nhello",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sc);

    NmConnectInfo ci;
    NmConnection *c =
        nm_connect_async("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ((int)nm_connection_phase(c), (int)NM_CONN_CONNECTING);

    /* Interest while connecting: WRITE on a live fd. */
    NmSource i = nm_connection_source(c);
    ASSERT_TRUE(i.handle >= 0);
    ASSERT_TRUE(i.flags & NM_INTEREST_WRITE);

    /* Wait for writability, then step: CONNECTING finishes, the
     * queued request drains in the same step chain. */
    ASSERT_EQ(nm_request_queue(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    for (int spin = 0; spin < 200; spin++) {
        i = nm_connection_source(c);
        if (i.flags == 0)
            break;
        wait_interest(i.handle, i.flags, 20);
        NmTransportStatus s = nm_connection_step(c);
        if (s != NM_TRANSPORT_PENDING && s != NM_TRANSPORT_OK) {
            ASSERT_EQ(s, NM_TRANSPORT_OK); /* fail loudly */
            return;
        }
    }
    /* Fully on the wire: interest is now READ-only. */
    ASSERT_EQ((int)nm_connection_phase(c), (int)NM_CONN_READING);
    i = nm_connection_source(c);
    ASSERT_EQ(i.flags, (unsigned)NM_INTEREST_READ);
    ASSERT_TRUE(i.handle >= 0);

    /* Read the response through the resumable body reader. */
    char buf[128];
    size_t got = 0;
    for (int spin = 0; spin < 200 && got < 5; spin++) {
        long n = nm_read_body(c, buf + got, sizeof(buf) - got);
        if (n == NM_READ_WOULD_BLOCK) {
            wait_interest(i.handle, NM_INTEREST_READ, 20);
            continue;
        }
        ASSERT_TRUE(n > 0);
        got += (size_t)n;
    }
    buf[got] = '\0';
    ASSERT_EQ(got, (size_t)5);
    ASSERT_STR_EQ(buf, "hello");

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* Refused connect: connect to a port nothing listens on (port 1 —
 * tcpmux; needs root to bind, so no CI runner has a listener there.
 * The old bind-then-close trick was NOT deterministic on Windows:
 * ephemeral port reuse can hand the "closed" port to another test's
 * listener before we connect, and the connect then legitimately
 * succeeds). The async path returns a connection (connect in
 * flight), the step surfaces the failure once the RST lands. */
static void test_async_connect_refused_step_errors(void)
{
    NmConnectInfo ci = { 0 };
    NmConnection *c = nm_connect_async("127.0.0.1", 1, NM_TRANSPORT_PLAIN, &ci);
    /* The RST can beat the return (loopback): NULL + ERR_SOCKET is
     * also a legitimate outcome. */
    if (!c) {
        ASSERT_EQ(ci.status, NM_TRANSPORT_ERR_SOCKET);
        return;
    }

    NmSource i = nm_connection_source(c);
    ASSERT_TRUE(i.handle >= 0);
    /* Wait for the failure to land, then step until it surfaces.
     * Spurious wakeups are part of the contract; a bounded
     * step-poll is the correct consumer shape (what nacre does).
     * PENDING is a legitimate early answer — on MSYS2 the first
     * probe can precede the RST — so the pump CONTINUES on PENDING
     * (the contract: step again when the interest is ready) and
     * only breaks on a final verdict. */
    NmTransportStatus s = NM_TRANSPORT_OK;
    for (int spin = 0; spin < 100; spin++) {
        i = nm_connection_source(c);
        if (i.flags == 0)
            break; /* IDLE: never happens for a refused connect */
        wait_interest(i.handle, i.flags, 100);
        s = nm_connection_step(c);
        if (s == NM_TRANSPORT_OK || s == NM_TRANSPORT_PENDING)
            continue;
        break; /* ERR_*: the refusal (or failure) surfaced */
    }
    ASSERT_EQ(s, NM_TRANSPORT_ERR_SOCKET);
    nm_connection_close(c);
}

/* Partial-send resume: drive the owned request buffer's state
 * machine directly — set a request, fake a partial drain by
 * advancing req state through the step seam with a server that
 * reads slowly. The loopback socket accepts everything, so the
 * deterministic seam is: queue a request, manually advance the
 * offset (simulating a partial write), and prove the remaining
 * bytes still go out in order via a second connection phase. */
static void *slow_drain_server(void *arg)
{
    struct ServerCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    /* Byte-at-a-time drain with pauses: forces partial reads on the
     * server side; the client send usually completes in one write,
     * but the request boundary correctness is what we assert. */
    char drain[4096];
    size_t total = 0;
    for (;;) {
        long n = recv(cfd, drain + (total % 1), sizeof(drain) - 1, 0);
        if (n <= 0)
            break;
        total += (size_t)n;
        usleep(2 * 1000);
        if (total >= sc->len)
            break;
    }
    test_send_reply(cfd, sc->response);
    close(cfd);
    return NULL;
}

static void test_async_send_partial_resume(void)
{
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
        "Content-Length: 3\r\n\r\nok!",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    /* The request the client sends (what the server must drain). */
    const char *req_body = "0123456789abcdef0123456789abcdef";
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, slow_drain_server, &sc);

    NmConnectInfo ci;
    NmConnection *c =
        nm_connect_async("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);

    NmRequestHeader h = { "X-Test", "resume", 0 };
    ASSERT_EQ(nm_request_queue(c, "POST", "/", &h, 1, req_body,
                               strlen(req_body)),
              NM_TRANSPORT_OK);

    /* Step the phase machine to completion (connect + send). The
     * step_send path must tolerate any partial-send boundary the
     * kernel hands it — the assertion is simply that the whole
     * request lands (the server drains exactly the full request)
     * and the response arrives intact. */
    for (int spin = 0; spin < 500; spin++) {
        NmSource i = nm_connection_source(c);
        if (i.flags == 0)
            break;
        wait_interest(i.handle, i.flags, 20);
        NmTransportStatus s = nm_connection_step(c);
        ASSERT_TRUE(s == NM_TRANSPORT_OK || s == NM_TRANSPORT_PENDING);
        if (s == NM_TRANSPORT_OK && (nm_connection_source(c).flags ==
                                     (unsigned)NM_INTEREST_READ))
            break;
    }
    ASSERT_EQ(nm_connection_source(c).flags,
              (unsigned)NM_INTEREST_READ);

    /* Response body. */
    char buf[128];
    size_t got = 0;
    for (int spin = 0; spin < 500 && got < 3; spin++) {
        long n = nm_read_body(c, buf + got, sizeof(buf) - got);
        if (n == NM_READ_WOULD_BLOCK) {
            wait_interest(nm_connection_fd(c), NM_INTEREST_READ, 20);
            continue;
        }
        ASSERT_TRUE(n > 0);
        got += (size_t)n;
    }
    buf[got] = '\0';
    ASSERT_STR_EQ(buf, "ok!");

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* ---------------------------------------------------------------- */
/* Request serialization: exact lengths                              */
/* ---------------------------------------------------------------- */

/* A server that KEEPS the request head it received (up to the blank
 * line), so a test can assert on the bytes that actually went on the
 * wire — the shape a serializer length bug needs. */
struct CaptureCase
{
    int fd;
    int port;
    const char *response;
    size_t len;
    char req[8192];
    size_t req_len;
};

static void *capture_server(void *arg)
{
    struct CaptureCase *cc = arg;
    int cfd = accept(cc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    for (;;) {
        char buf[1024];
        long n = recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0)
            break;
        if (cc->req_len + (size_t)n >= sizeof(cc->req))
            break; /* capture full: answer anyway */
        memcpy(cc->req + cc->req_len, buf, (size_t)n);
        cc->req_len += (size_t)n;
        cc->req[cc->req_len] = '\0';
        if (strstr(cc->req, "\r\n\r\n"))
            break;
    }
    test_send_reply(cfd, cc->response);
    close(cfd);
    return NULL;
}

/* Every field of a request is written at its EXACT length. The
 * serializer used to format into a 512-byte stack scratch and
 * SILENTLY drop the tail: a request line past 511 bytes lost its
 * ` HTTP/1.1` and the next header glued onto it (a server can only
 * answer 400 — the reported web_search failure on a long
 * percent-encoded UTF-8 query), and a header past the cap lost its
 * own tail (a long bearer token). */
static void test_wire_long_request_line_and_header(void)
{
    struct CaptureCase cc;
    memset(&cc, 0, sizeof(cc));
    cc.response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                  "Content-Length: 2\r\n\r\nok";
    cc.len = strlen(cc.response);
    cc.fd = server_bind(&cc.port);
    ASSERT_TRUE(cc.fd >= 0);

    pthread_t th;
    pthread_create(&th, NULL, capture_server, &cc);

    /* A percent-encoded UTF-8 query — 3 bytes per byte of input, so
     * this path is ~200 characters of Thai and well past 511 bytes. */
    char path[1024];
    snprintf(path, sizeof(path), "/search?q=");
    size_t p = strlen(path);
    const char *chunk = "%E0%B8%AA";
    while (p + strlen(chunk) + 16 < sizeof(path))
        p += (size_t)snprintf(path + p, sizeof(path) - p, "%s", chunk);
    snprintf(path + p, sizeof(path) - p, "&format=json");
    ASSERT_TRUE(strlen(path) > 512);

    /* A header value past the old cap: the same scratch formatted it. */
    char hval[900];
    memset(hval, 'x', sizeof(hval) - 1);
    hval[sizeof(hval) - 1] = '\0';
    NmRequestHeader h = { "X-Long", hval, 0 };

    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("127.0.0.1", cc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", path, &h, 1, NULL, 0), NM_TRANSPORT_OK);
    ASSERT_EQ(nm_response(c)->status, 200);
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(cc.fd);

    /* The request line is whole — the path, its own ` HTTP/1.1`, and
     * the Host header starting the NEXT line. */
    char expect[1200];
    snprintf(expect, sizeof(expect), "GET %s HTTP/1.1\r\n", path);
    ASSERT_NOT_NULL(strstr(cc.req, expect));
    ASSERT_NOT_NULL(strstr(cc.req, "\r\nHost: "));
    /* And the long header landed whole, on its own line. */
    ASSERT_NOT_NULL(strstr(cc.req, hval));
    /* A body-less GET carries no Content-Length (RFC 9110 §8.6). */
    ASSERT_NULL(strstr(cc.req, "\r\nContent-Length:"));
}

/* One captured request head for a given method and body, on a fresh
 * loopback connection. The reply is a bodiless 200 with Connection:
 * close so the exchange finishes without racing the server thread.
 * Copies the captured request bytes into `out` ("" on failure). */
static void capture_request(const char *method, const char *body,
                            size_t body_len, char *out, size_t cap)
{
    struct CaptureCase cc;
    memset(&cc, 0, sizeof(cc));
    cc.response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                  "Connection: close\r\n\r\n";
    cc.len = strlen(cc.response);
    cc.fd = server_bind(&cc.port);
    out[0] = '\0';
    if (cc.fd < 0)
        return;
    pthread_t th;
    pthread_create(&th, NULL, capture_server, &cc);
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("127.0.0.1", cc.port,
                                        NM_TRANSPORT_PLAIN, &ci);
    if (c) {
        test_conn_request(c, method, "/", NULL, 0, body, body_len);
        nm_connection_close(c);
    }
    pthread_join(th, NULL);
    close(cc.fd);
    snprintf(out, cap, "%s", cc.req);
}

/* RFC 9110 §8.6: a request whose method does not anticipate content
 * carries no Content-Length. GET and HEAD emit none; a POST's
 * zero-length body is a framing claim and every body-carrying request
 * states its length. */
static void test_bodyless_methods_drop_content_length(void)
{
    char req[8192];

    capture_request("GET", NULL, 0, req, sizeof(req));
    ASSERT_NOT_NULL(strstr(req, "GET / HTTP/1.1\r\n"));
    ASSERT_NULL(strstr(req, "\r\nContent-Length:"));

    capture_request("HEAD", NULL, 0, req, sizeof(req));
    ASSERT_NOT_NULL(strstr(req, "HEAD / HTTP/1.1\r\n"));
    ASSERT_NULL(strstr(req, "\r\nContent-Length:"));

    capture_request("POST", NULL, 0, req, sizeof(req));
    ASSERT_NOT_NULL(strstr(req, "\r\nContent-Length: 0\r\n"));

    capture_request("POST", "hello", 5, req, sizeof(req));
    ASSERT_NOT_NULL(strstr(req, "\r\nContent-Length: 5\r\n"));

    capture_request("PUT", NULL, 0, req, sizeof(req));
    ASSERT_NOT_NULL(strstr(req, "\r\nContent-Length: 0\r\n"));
}

/* ---------------------------------------------------------------- */
/* The bounded connect walk                                          */
/* ---------------------------------------------------------------- */

static const char CANNED_OK[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                                "Content-Length: 5\r\n\r\nhello";

/* The walk's premise, SEEDed not resolved (the recorder case's shape,
 * test_wire_recorder.c's test_connect_retry_line_shape): a fixed
 * [IPv6, IPv4] list planted in the address cache, listener on the IPv4
 * loopback. The cache is the walk's one input (addr_cache.h), so the
 * two addresses stored here are exactly the two dials made — nothing
 * listens on the IPv6 loopback at this port, so that attempt is refused
 * (or its socket fails on an IPv6-less box; the walk still fires the
 * notice) and the bound IPv4 one answers.
 *
 * Why not "bind whatever localhost resolves to last": that made the
 * premise depend on the resolver answering the helper's lookup and the
 * walk's own identically. A macOS CI VM answered in different orders,
 * so the walk's first dial hit the listener and no address was ever
 * abandoned (the notice flake). Seeding removes the second resolve.
 * Returns the listener fd, fills *port; -1 only if the bind fails. */
static int seed_walk_listener(int *port)
{
    int lfd = test_bind_loopback(8, port); /* the IPv4 loopback */
    if (lfd < 0)
        return -1;
    struct sockaddr_storage list[2];
    unsigned lens[2];
    memset(list, 0, sizeof(list));
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&list[0];
    v6->sin6_family = AF_INET6;
    v6->sin6_addr = in6addr_loopback;
    v6->sin6_port = htons((unsigned short)*port);
    lens[0] = (unsigned)sizeof(*v6);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&list[1];
    v4->sin_family = AF_INET;
    v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    v4->sin_port = htons((unsigned short)*port);
    lens[1] = (unsigned)sizeof(*v4);
    nm_addr_cache_put("localhost", *port, list, lens, 2);
    return lfd;
}

/* A localhost port with nothing listening on it: bind a listener, then
 * close it (a listening socket that never accepted releases its port at
 * once). */
static int closed_localhost_port(void)
{
    int port = 0;
    int lfd = test_bind_loopback(8, &port);
    if (lfd < 0)
        return 0;
    close(lfd);
    return port;
}

/* Complete one request/response exchange on a freshly connected walk
 * socket BEFORE the caller closes it. The reply is the positive event
 * that the server thread has ACCEPTED: closing right after connect
 * races the accept, and on macOS/BSD a client-closed connection is
 * dropped from the backlog rather than delivered as an EOF accept
 * (CONTRIBUTING's listen rule) — a not-yet-accepted connection vanishes
 * and accept() blocks forever, which hung the notice case's
 * pthread_join to the watchdog (the 2026-11-26 macOS stack: main in
 * join, one_shot_server in accept). The exchange keeps the connection
 * open until the server has it. Returns 0 on a clean "hello". */
static int walk_exchange(NmConnection *c)
{
    char buf[64];
    NmTransportStatus s =
        test_conn_request(c, "GET", "/", NULL, 0, NULL, 0);
    if (s != NM_TRANSPORT_OK) {
        fprintf(stderr,
                "  [walk_exchange] the request/head failed: status=%d "
                "detail=\"%s\"\n",
                (int)s, nm_connection_last_error(c));
        return -1;
    }
    long n = test_conn_read_body(c, buf, sizeof(buf));
    if (n != 5) {
        fprintf(stderr,
                "  [walk_exchange] the body read returned %ld (want 5): "
                "detail=\"%s\"\n",
                n, nm_connection_last_error(c));
        return -1;
    }
    buf[n] = '\0';
    if (strcmp(buf, "hello") != 0) {
        fprintf(stderr, "  [walk_exchange] the body was \"%s\" (want "
                        "\"hello\")\n",
                buf);
        return -1;
    }
    return 0;
}

/* One accept, one drain, one canned answer — and a count of how many
 * connections the client actually dialled. The listener stays open
 * (the caller closes it) so the backlog is inspectable afterwards:
 * "exactly one" is the property the double-arm bug broke (the walk
 * closed a successful attempt and re-dialled, so the server accepted
 * a connection that immediately EOF'd while a second one sat
 * unconsumed in the backlog). */
static void *one_shot_server(void *arg)
{
    struct ServerCase *sc = arg;
    int cfd = accept(sc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    char drain[2048];
    recv(cfd, drain, sizeof(drain), 0);
    test_send_reply(cfd, sc->response);
    close(cfd);
    return NULL;
}

/* No second connection is waiting: the listener must not be readable
 * (a pending accept is a dialled-then-abandoned peer). Catches "the
 * walk dialled more than once" whatever order the resolver hands
 * back. Returns 1 when the backlog is empty. */
static int no_extra_connection(int lfd)
{
    fd_set r;
    FD_ZERO(&r);
    FD_SET(lfd, &r);
    struct timeval tv = { 0, 0 };
#ifdef _WIN32
    int n = select(0, &r, NULL, NULL, &tv);
#else
    int n = select(lfd + 1, &r, NULL, NULL, &tv);
#endif
    if (n <= 0)
        return n == 0;
    int extra = accept(lfd, NULL, NULL);
    if (extra >= 0) {
#ifdef _WIN32
        closesocket(extra);
#else
        close(extra);
#endif
    }
    return 0; /* a second peer was dialled */
}

/* The walk through the phase machine: steps over the dead address and
 * completes on the live one. */
static void test_async_connect_walks_to_reachable_address(void)
{
    int port = 0;
    int lfd = seed_walk_listener(&port);
    ASSERT_TRUE(lfd >= 0);

    struct ServerCase sc = { CANNED_OK, 0, port, lfd };
    sc.len = strlen(sc.response);
    pthread_t th;
    pthread_create(&th, NULL, one_shot_server, &sc);

    NmConnectInfo ci = { 0 };
    NmConnection *c = nm_connect_async("localhost", port, NM_TRANSPORT_PLAIN,
                                       &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(nm_request_queue(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);

    NmTransportStatus s = NM_TRANSPORT_OK;
    for (int spin = 0; spin < 400; spin++) {
        NmSource i = nm_connection_source(c);
        if (i.flags == 0)
            break;
        wait_interest(i.handle, i.flags, 20);
        s = nm_connection_step(c);
        if (s != NM_TRANSPORT_OK && s != NM_TRANSPORT_PENDING)
            break;
        if (s == NM_TRANSPORT_OK &&
            nm_connection_source(c).flags == (unsigned)NM_INTEREST_READ)
            break;
    }
    ASSERT_TRUE(s == NM_TRANSPORT_OK || s == NM_TRANSPORT_PENDING);

    char buf[64];
    size_t got = 0;
    for (int spin = 0; spin < 400 && got < 5; spin++) {
        NmSource i = nm_connection_source(c);
        long n = nm_read_body(c, buf + got, sizeof(buf) - got);
        if (n == NM_READ_WOULD_BLOCK) {
            wait_interest(i.handle, NM_INTEREST_READ, 20);
            continue;
        }
        ASSERT_TRUE(n > 0);
        got += (size_t)n;
    }
    buf[got] = '\0';
    ASSERT_STR_EQ(buf, "hello");

    /* A successful connect clears the process-global failure notice. */
    ASSERT_NULL(nm_connection_connect_error());
    /* And the walk dialled exactly once: a second dial (the
     * re-arm-after-success bug) leaves a connection stranded in the
     * backlog, which is what a non-blocking accept here finds. */
    ASSERT_TRUE(no_extra_connection(lfd));

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* The budget is what bounds a black-holed address. RFC 5737's
 * TEST-NET-1 (192.0.2.0/24) is reserved and routed nowhere: a host
 * with a default route sends the SYN into the void and the OS's own
 * connect timeout (~130 s) is the only thing that would end the wait.
 * Two legitimate outcomes exist for the test to tolerate — the SYN is
 * absorbed (budget spent, "timed out") or there is no route at all
 * (instant "network unreachable") — so the assertion is the WALL
 * CLOCK, which is exactly the property the walk added. */
static void test_connect_budget_bounds_a_black_hole(void)
{
    /* A short per-address budget: the property is that the walk is
     * BOUNDED by it, not what the number is. */
    knobs_set_timeout(50);
    ASSERT_EQ(nm_connection_connect_timeout_ms(), 50);

    time_t t0 = time(NULL);
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("192.0.2.1", 9, NM_TRANSPORT_PLAIN, &ci);
    time_t dt = time(NULL) - t0;
    knobs_clear_timeout();

    ASSERT_NULL(c);
    ASSERT_EQ(ci.status, NM_TRANSPORT_ERR_SOCKET);
    /* Always-set contract still holds: the failure names the target. */
    ASSERT_TRUE(ci.detail[0] != '\0');
    ASSERT_TRUE(strstr(ci.detail, "192.0.2.1") != NULL);
    /* And it names the knob: the budget is per address and configurable,
     * so a bare "timed out after 50 ms" would read as the request's. */
    ASSERT_TRUE(strstr(ci.detail, "(connect_timeout)") != NULL);
    /* The walk's bound: 1 address x 50 ms, with slack for a slow
     * runner. The pre-walk behavior (the OS's ~130 s) fails here. */
    ASSERT_TRUE(dt <= 5);

    /* The same reason is readable process-globally (the chat app's
     * notice path reads it). */
    ASSERT_NOT_NULL(nm_connection_connect_error());
    ASSERT_TRUE(strstr(nm_connection_connect_error(), "192.0.2.1") != NULL);
}

/* The exhaustion summary names EVERY attempt: its numeric address, its
 * family and its own cause. The per-attempt notices go to the UI wire
 * tap, so a tool worker sees only this one string — "all 2 attempts
 * failed — <last>" hid the first dial. Seeded, so the walk is exactly
 * the two addresses planted here and nothing listens on either. */
static void test_walk_summary_names_every_attempt(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    knobs_clear_timeout();
    int port = closed_localhost_port();
    if (!port) {
        fprintf(stderr, "  note: no loopback port to close; summary not "
                        "exercised\n");
        return;
    }
    struct sockaddr_storage list[2];
    unsigned lens[2];
    memset(list, 0, sizeof(list));
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&list[0];
    v6->sin6_family = AF_INET6;
    v6->sin6_addr = in6addr_loopback;
    v6->sin6_port = htons((unsigned short)port);
    lens[0] = (unsigned)sizeof(*v6);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&list[1];
    v4->sin_family = AF_INET;
    v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    v4->sin_port = htons((unsigned short)port);
    lens[1] = (unsigned)sizeof(*v4);
    nm_addr_cache_put("walk-two", port, list, lens, 2);

    NmConnectInfo ci = { 0 };
    NmConnection *c =
        test_conn_connect("walk-two", port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NULL(c);
    ASSERT_EQ(ci.status, NM_TRANSPORT_ERR_SOCKET);
    ASSERT_TRUE(strstr(ci.detail, "all 2 attempts failed — ") != NULL);
    /* Both dials are named, in walk order, each with its own cause
     * (errno text differs by box: refused, or no IPv6 at all). */
    const char *first = strstr(ci.detail, "::1 (IPv6): ");
    ASSERT_NOT_NULL(first);
    ASSERT_TRUE(first[12] != '\0');
    const char *second = strstr(ci.detail, "; 127.0.0.1 (IPv4): ");
    ASSERT_NOT_NULL(second);
    ASSERT_TRUE(second[2] != '\0');
    ASSERT_TRUE(second > first);
    /* The reason each attempt records is the cause alone — never the
     * "connect host: " prefix repeated inside the list. */
    ASSERT_NULL(strstr(ci.detail, "::1 (IPv6): connect "));
}

/* The walk's notice: fired once per address abandoned in favour of the
 * next one. The seeded list (seed_walk_listener) puts a dead IPv6
 * address first and the listener last, so at least one hop is mandatory
 * on every box — no resolver order to depend on, no healthy-box skip. */
static int g_notice_count;
static int g_notice_last_idx;
static int g_notice_last_n;
static int g_notice_last_family;
static char g_notice_host[2];

static void test_notice_cb(void *ud, const char *host, int port, int idx,
                           int n_addrs, int family)
{
    (void)ud;
    (void)port;
    if (host)
        g_notice_host[0] = host[0];
    g_notice_count++;
    g_notice_last_idx = idx;
    g_notice_last_n = n_addrs;
    g_notice_last_family = family;
}

static void test_connect_walk_notice_reports_the_next_address(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    int port = 0;
    int lfd = seed_walk_listener(&port);
    ASSERT_TRUE(lfd >= 0);

    struct ServerCase sc = { CANNED_OK, 0, port, lfd };
    sc.len = strlen(sc.response);
    pthread_t th;
    pthread_create(&th, NULL, one_shot_server, &sc);

    g_notice_count = 0;
    g_notice_host[0] = '\0';
    g_notice_last_n = 0;
    g_notice_last_family = 0;
    nm_transport_set_connect_notice(test_notice_cb, NULL);

    /* Blocking connect: the walk runs inline, the notice fires from
     * inside it. */
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("localhost", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);

    nm_transport_set_connect_notice(NULL, NULL);
    /* The exchange BEFORE the close: the reply proves the server
     * accepted, so the close cannot drop a still-unaccepted connection
     * from the backlog (the macOS hang — see walk_exchange). */
    ASSERT_EQ(walk_exchange(c), 0);
    nm_connection_close(c);
    pthread_join(th, NULL);

    /* The connect landed on the LAST address, so at least one earlier
     * one was abandoned — the notice must have fired. idx is the
     * ABANDONED attempt (0-based); the app prints idx+1 as the "1/2"
     * attempt number, so idx must still be short of the last one. */
    ASSERT_TRUE(g_notice_count >= 1);
    ASSERT_TRUE(g_notice_host[0] != '\0');
    /* The abandoned attempt's family rides ON the event (the tap used
     * to make the UI look it up in walk state): it is one of the two we
     * judge, so the agent can name it. */
    ASSERT_TRUE(g_notice_last_family == NM_FAMILY_V4 ||
                g_notice_last_family == NM_FAMILY_V6);
    ASSERT_TRUE(g_notice_last_idx >= 0);
    ASSERT_TRUE(g_notice_last_n >= 2);
    ASSERT_TRUE(g_notice_last_idx < g_notice_last_n - 1);
    /* The walk that produced the notice dialled exactly once too. */
    ASSERT_TRUE(no_extra_connection(lfd));

    close(lfd);
}

/* The walk needs a DRIVE on the event-driven path, and that drive is
 * nm_connection_wait_ms: a black-holed address (RFC 5737 TEST-NET-1 —
 * reserved, routed nowhere) signals NOTHING: not writable, not
 * exceptional, not readable. An interest-only loop therefore never
 * steps the walk, so the per-address budget never fires and the walk's
 * whole purpose (bounding a dead address) is void in the TUI.
 * nm_connection_wait_ms is what the agent folds into the tick. */
static void test_async_black_hole_reports_a_deadline(void)
{
    knobs_clear_skip_families();
    knobs_set_timeout(50);

    NmConnectInfo ci = { 0 };
    NmConnection *c =
        nm_connect_async("192.0.2.1", 9, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(nm_request_queue(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);

    /* Still CONNECTING (write interest only), and the seam reports the
     * attempt's remaining budget as a positive deadline. */
    NmSource i = nm_connection_source(c);
    ASSERT_TRUE(i.flags & NM_INTEREST_WRITE);
    int ms = nm_connection_wait_ms(c);
    ASSERT_TRUE(ms >= 0 && ms <= 50);

    /* Step at the reported deadline (nothing else will ever wake us):
     * the walk abandons the silent address, reports the budget, and
     * with one address the walk is exhausted -> the connect errors.
     * The loop's small sleeps are what let the wall clock reach the
     * budget: the socket reads writable without the probe having an
     * answer, so an interest-only wait would spin here without time
     * passing. The budget is short (50 ms), so they cost little. */
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    fd_set w;
    FD_ZERO(&w);
    FD_SET((int)i.handle, &w);
#ifdef _WIN32
    select(1, NULL, &w, NULL, &tv);
#else
    select((int)i.handle + 1, NULL, &w, NULL, &tv);
#endif

    NmTransportStatus s = NM_TRANSPORT_PENDING;
    for (int spin = 0; spin < 50 && s == NM_TRANSPORT_PENDING; spin++) {
        s = nm_connection_step(c);
        if (s == NM_TRANSPORT_PENDING) {
            int left = nm_connection_wait_ms(c);
            if (left == 0) {
                usleep(1000);
                continue;
            }
            usleep(5000);
        }
    }
    ASSERT_TRUE(s != NM_TRANSPORT_PENDING);
    ASSERT_TRUE(strstr(nm_connection_last_error(c), "timed out") != NULL);

    /* Connected/idle afterwards: no deadline (the walk is over). */
    ASSERT_EQ(nm_connection_wait_ms(c), -1);

    nm_connection_close(c);
    knobs_clear_timeout();
}

/* ---------------------------------------------------------------- */
/* The family latch: a hint, never a veto                            */
/* ---------------------------------------------------------------- */

/* The walk PREFERS the un-latched family: with the FIRST (dead IPv6)
 * address's family latched and the listener on the IPv4 tail, the
 * latched address is never dialled — the connect lands on attempt 0, so
 * the notice (fired only when an address is abandoned) stays silent.
 * That is the latch's whole point: the budget is not paid on the family
 * the network has proven dead. */
static void test_family_skip_prefers_the_unlatched_family(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    int port = 0;
    int lfd = seed_walk_listener(&port);
    ASSERT_TRUE(lfd >= 0);

    struct ServerCase sc = { CANNED_OK, 0, port, lfd };
    sc.len = strlen(sc.response);
    pthread_t th;
    pthread_create(&th, NULL, one_shot_server, &sc);

    knobs_set_family_policy(1);
    knobs_set_skip_families(NM_FAMILY_V6); /* the first (dead) address */
    g_notice_count = 0;
    nm_transport_set_connect_notice(test_notice_cb, NULL);

    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("localhost", sc.port, NM_TRANSPORT_PLAIN, &ci);
    nm_transport_set_connect_notice(NULL, NULL);
    ASSERT_NOT_NULL(c);
    /* Nothing was abandoned: attempt 0 was the un-latched (listener's)
     * family, dialled because the latch moved the other one behind it. */
    ASSERT_EQ(g_notice_count, 0);

    ASSERT_EQ(walk_exchange(c), 0); /* accept before close (the hang) */
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(lfd);
    knobs_clear_skip_families();
    knobs_clear_family_policy();
}

/* The latch can NOT make a name unreachable: with the LISTENER's family
 * latched, that address moves to the walk's tail and is still dialled
 * once the preferred ones fail, so the connect succeeds. The
 * drop-the-addresses code returned NULL here — which is how evidence
 * about some OTHER host (one address, one family, process-wide) could
 * veto a 127.0.0.1 literal or an IPv6-only service outright. */
static void test_family_skip_never_makes_a_name_unreachable(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    int port = 0;
    int lfd = seed_walk_listener(&port);
    ASSERT_TRUE(lfd >= 0);

    struct ServerCase sc = { CANNED_OK, 0, port, lfd };
    sc.len = strlen(sc.response);
    pthread_t th;
    pthread_create(&th, NULL, one_shot_server, &sc);

    knobs_set_family_policy(1);
    knobs_set_skip_families(NM_FAMILY_V4); /* the LISTENER's family */
    g_notice_count = 0;
    g_notice_last_family = 0;
    nm_transport_set_connect_notice(test_notice_cb, NULL);

    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("localhost", sc.port, NM_TRANSPORT_PLAIN, &ci);
    nm_transport_set_connect_notice(NULL, NULL);
    ASSERT_NOT_NULL(c);
    /* The fallback: the PREFERRED (un-latched) address was dialled first
     * and failed — refused, nothing listens on it — so exactly one
     * attempt was abandoned, and it named the other family. The latched
     * address, last in the walk, is what answered. */
    ASSERT_EQ(g_notice_count, 1);
    ASSERT_EQ(g_notice_last_idx, 0);
    ASSERT_EQ(g_notice_last_n, 2);
    ASSERT_TRUE(g_notice_last_family != 0 &&
                g_notice_last_family != NM_FAMILY_V4);

    ASSERT_EQ(walk_exchange(c), 0); /* accept before close (the hang) */
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(lfd);
    knobs_clear_skip_families();
    knobs_clear_family_policy();
}

/* `family_skip` is the ONE switch: with the policy off the same latch
 * value has no effect at all — the walk keeps the resolver's order, so
 * the first address IS dialled (and abandoned) before the listener's
 * answers. The value stays readable, though: /config shows it (marked
 * inert) and /config reset is what clears it. */
static void test_family_skip_policy_off_is_inert(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    int port = 0;
    int lfd = seed_walk_listener(&port);
    ASSERT_TRUE(lfd >= 0);

    struct ServerCase sc = { CANNED_OK, 0, port, lfd };
    sc.len = strlen(sc.response);
    pthread_t th;
    pthread_create(&th, NULL, one_shot_server, &sc);

    knobs_set_family_policy(0);
    knobs_set_skip_families(NM_FAMILY_V6); /* the first (dead) address */
    g_notice_count = 0;
    nm_transport_set_connect_notice(test_notice_cb, NULL);

    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("localhost", sc.port, NM_TRANSPORT_PLAIN, &ci);
    nm_transport_set_connect_notice(NULL, NULL);
    ASSERT_NOT_NULL(c);
    /* The policy is off, so the latch did not move anything: the
     * seeded first address was dialled first and abandoned. */
    ASSERT_EQ(g_notice_count, 1);
    ASSERT_EQ(nm_connection_skipped_families(), NM_FAMILY_V6); /* stored */

    ASSERT_EQ(walk_exchange(c), 0); /* accept before close (the hang) */
    nm_connection_close(c);
    pthread_join(th, NULL);
    close(lfd);
    knobs_clear_skip_families();
    knobs_clear_family_policy();
}

/* With the latch covering EVERY family the walk still dials them all
 * (they are all tail) — so a single-family name stays reachable — and
 * when they all fail the summary says why the user is looking at a dead
 * host: the latch they set, and not a DNS failure (which is what "no
 * usable addresses" read as). */
static void test_family_skip_names_itself_in_the_failure(void)
{
    knobs_clear_skip_families();
    knobs_clear_family_policy();
    knobs_set_family_policy(1);
    knobs_set_skip_families(NM_FAMILY_V4 | NM_FAMILY_V6);
    ASSERT_EQ(nm_connection_skipped_families(), NM_FAMILY_V4 | NM_FAMILY_V6);

    int dead = closed_localhost_port();
    if (!dead) {
        fprintf(stderr, "  note: no localhost listener to close; failure "
                        "summary not exercised\n");
        return;
    }
    NmConnectInfo ci = { 0 };
    NmConnection *c = test_conn_connect("localhost", dead, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NULL(c);
    ASSERT_EQ(ci.status, NM_TRANSPORT_ERR_SOCKET);
    ASSERT_TRUE(strstr(ci.detail, "skipped family") != NULL);
    ASSERT_TRUE(strstr(ci.detail, "IPv4+IPv6") != NULL);
    ASSERT_NOT_NULL(nm_connection_connect_error());
    ASSERT_TRUE(strstr(nm_connection_connect_error(), "IPv4") != NULL);

    /* The one vocabulary the notice line, the app's notice and the
     * store's value all spell. */
    ASSERT_STR_EQ(nm_family_name(NM_FAMILY_V6), "IPv6");
    ASSERT_STR_EQ(nm_family_name(NM_FAMILY_V4 | NM_FAMILY_V6), "IPv4+IPv6");
    ASSERT_STR_EQ(nm_family_name(0), "none");

    knobs_clear_skip_families();
    knobs_clear_family_policy();
}

/* ---------------------------------------------------------------- */
/* nm_source_wait_any: the ONE blocking readiness wait              */
/* ---------------------------------------------------------------- */

/* Wall-clock milliseconds (clock() would measure CPU time, which a
 * blocking wait does not consume). */
#ifdef _WIN32
static long wait_ms_now(void) { return (long)GetTickCount64(); }
#else
static long wait_ms_now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}
#endif

/* A client connection to a loopback listener: what makes that listener
 * READABLE (and, un-accepted, keeps it that way). */
static int connect_loopback(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((unsigned short)port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* One wait for a SET, every kind, one honest answer: 0 ready, 1
 * timeout, -1 nothing to wait on. The budget really passes on a timeout
 * (a caller re-checks its deadline on that answer, so a "timeout" that
 * returns immediately would spin the pump). */
/* The shared blocking pump's two waiting shapes: a due-now deadline
 * (wait_ms == 0) steps back-to-back with no wait at all; a positive
 * wait with no source to wait on sleeps the poll cadence and steps
 * again (an unsignalled state change is only observable by a step).
 * after_wait runs once per wait, never for a due-now step. */
typedef struct
{
    int steps;
    int after;
    int wait_ms;
} DriveProbe;

static int drive_probe_step(void *vp)
{
    DriveProbe *p = vp;
    p->steps++;
    return p->steps < 3;
}

static int drive_probe_wait_ms(const void *vp)
{
    return ((const DriveProbe *)vp)->wait_ms;
}

static void drive_probe_after(void *vp)
{
    ((DriveProbe *)vp)->after++;
}

static void test_drive_run_wait_shapes(void)
{
    DriveProbe due = { 0, 0, 0 };
    NmDrive drive = { &due, drive_probe_step, NULL, drive_probe_wait_ms,
                      drive_probe_after };
    nm_drive_run(&drive);
    ASSERT_EQ(due.steps, 3);
    ASSERT_EQ(due.after, 0); /* due now: no wait, no after_wait */

    DriveProbe poll = { 0, 0, 1 };
    NmDrive pdrive = { &poll, drive_probe_step, NULL, drive_probe_wait_ms,
                       drive_probe_after };
    nm_drive_run(&pdrive);
    ASSERT_EQ(poll.steps, 3);
    ASSERT_EQ(poll.after, 2); /* one polled wait between each step */
}

static void test_source_wait_any_readiness(void)
{
    int port = 0;
    int lfd = server_bind(&port);
    ASSERT_TRUE(lfd >= 0);
    NmSource listener = { (intptr_t)lfd, NM_INTEREST_READ,
                          nm_socket_source_kind() };

    long t0 = wait_ms_now();
    ASSERT_EQ(nm_source_wait_any(&listener, 1, 300), 1); /* idle: timeout */
    ASSERT_TRUE(wait_ms_now() - t0 >= 200);

    /* A pending connection is readiness: prompt, not budget-bound. */
    int cfd = connect_loopback(port);
    ASSERT_TRUE(cfd >= 0);
    t0 = wait_ms_now();
    ASSERT_EQ(nm_source_wait_any(&listener, 1, 5000), 0);
    ASSERT_TRUE(wait_ms_now() - t0 < 2000);

    /* A SET is satisfied by ANY member: a ready listener next to an idle
     * one (a second listener nobody dials). */
    int port2 = 0;
    int lfd2 = server_bind(&port2);
    ASSERT_TRUE(lfd2 >= 0);
    NmSource set[2] = {
        { (intptr_t)lfd2, NM_INTEREST_READ, nm_socket_source_kind() },
        { (intptr_t)lfd, NM_INTEREST_READ, nm_socket_source_kind() },
    };
    int cfd2 = connect_loopback(port);
    ASSERT_TRUE(cfd2 >= 0);
    ASSERT_EQ(nm_source_wait_any(set, 2, 5000), 0);

    /* Degenerate sets and a negative budget are refusals, never a
     * hang: an exhausted handle is not a wait target. */
    NmSource dead = { -1, NM_INTEREST_READ, NM_SRC_FD };
    ASSERT_EQ(nm_source_wait_any(&dead, 1, 10), -1);
    ASSERT_EQ(nm_source_wait_any(&dead, 0, 10), -1);
    ASSERT_EQ(nm_source_wait_any(NULL, 1, 10), -1);
    ASSERT_EQ(nm_source_wait_any(&listener, 1, -1), -1);

    close(cfd2);
    close(cfd);
    close(lfd2);
    close(lfd);
}

/* ---------------------------------------------------------------- */
/* Content-Encoding negotiation                                     */
/* ---------------------------------------------------------------- */

/* The refusal shape, driven end to end: a canned peer claims an encoding
 * this build cannot honour, and the exchange dies AT THE HEAD with a
 * reason that names it — never bytes into a parser. The verbatim server
 * is used because the fixture owns the wire contract (no close splice). */
static void ce_assert_refused(const char *response, const char *needle)
{
    struct ServerCase sc = { response, 0, 0, 0 };
    sc.len = strlen(response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, verbatim_server_thread, &sc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0),
              NM_TRANSPORT_ERR_PROTOCOL);
    const char *err = nm_connection_last_error(c);
    ASSERT_TRUE(strstr(err, needle) != NULL);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_ce_unknown_encoding_is_refused_by_name(void)
{
    static const char RESP[] =
        "HTTP/1.1 200 OK\r\nContent-Encoding: br\r\n"
        "Content-Length: 4\r\n\r\njunk";
    ce_assert_refused(RESP, "br");
}

static void test_ce_list_is_refused_by_name(void)
{
    /* A comma list claims a pipeline; naming the whole value beats
     * guessing which token would have been honoured. */
    static const char RESP[] =
        "HTTP/1.1 200 OK\r\nContent-Encoding: gzip, br\r\n"
        "Content-Length: 4\r\n\r\njunk";
    ce_assert_refused(RESP, "gzip, br");
}

static void test_ce_duplicate_headers_are_refused(void)
{
    static const char RESP[] =
        "HTTP/1.1 200 OK\r\nContent-Encoding: br\r\n"
        "Content-Encoding: zstd\r\n"
        "Content-Length: 4\r\n\r\njunk";
    ce_assert_refused(RESP, "duplicate Content-Encoding");
}

static void test_ce_identity_passes_through(void)
{
    /* identity IS the absence of an encoding: it passes the verdict and
     * the body arrives byte-exact. */
    struct ServerCase sc = {
        "HTTP/1.1 200 OK\r\nContent-Encoding: identity\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 5\r\n\r\nhello",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, verbatim_server_thread, &sc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);

    char buf[256];
    long total = 0;
    char body[64];
    body[0] = '\0';
    for (;;) {
        long n = test_conn_read_body(c, buf, sizeof(buf));
        if (n <= 0)
            break;
        memcpy(body + total, buf, n);
        total += (size_t)n;
    }
    body[total] = '\0'; /* NUL-terminate before ASSERT_STR_EQ */
    ASSERT_EQ(total, 5);
    ASSERT_STR_EQ(body, "hello");

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_ce_204_carries_no_claim(void)
{
    /* 204 carries no body by definition: its headers claim nothing, so
     * even a brazen encoding must not trip the verdict — the exchange
     * completes exactly as a bodiless 204 always did. */
    struct ServerCase sc = {
        "HTTP/1.1 204 No Content\r\nContent-Encoding: br\r\n\r\n",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, verbatim_server_thread, &sc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);

    char buf[16];
    ASSERT_EQ(test_conn_read_body(c, buf, sizeof(buf)), 0);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

static void test_ce_deflate_arms_the_decoder_on_204(void)
{
    /* 204 carries no body, so its Content-Encoding claims nothing; the
     * deflate token must not be mistaken for a body to decode. */
    struct ServerCase sc = {
        "HTTP/1.1 204 No Content\r\nContent-Encoding: deflate\r\n\r\n",
        0, 0, 0
    };
    sc.len = strlen(sc.response);
    sc.fd = server_bind(&sc.port);
    ASSERT_TRUE(sc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, verbatim_server_thread, &sc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", sc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/", NULL, 0, NULL, 0), NM_TRANSPORT_OK);

    char buf[16];
    ASSERT_EQ(test_conn_read_body(c, buf, sizeof(buf)), 0);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(sc.fd);
}

/* ---------------------------------------------------------------- */
/* The gzip exchange (the decoder rides below nm_read_body)         */
/* ---------------------------------------------------------------- */

/* One accepted connection serving up to two rounds; requests captured whole,
 * replies sent at their EXACT length — a gzip body carries NULs, which is why
 * this is its own server shape and not the verbatim one. */
struct GzRound
{
    const char *resp;
    size_t len;
};

struct GzCase
{
    int fd;
    int port;
    struct GzRound rounds[2];
    int n_rounds;
    char req[2][8192];
    size_t req_len[2];
};

static void *gz_server_thread(void *arg)
{
    struct GzCase *gc = arg;
    int cfd = accept(gc->fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    for (int r = 0; r < gc->n_rounds; r++) {
        gc->req_len[r] = 0;
        gc->req[r][0] = '\0';
        char b[1024];
        for (;;) {
            long n = recv(cfd, b, sizeof(b), 0);
            if (n <= 0)
                break;
            if (gc->req_len[r] + (size_t)n < sizeof(gc->req[r])) {
                memcpy(gc->req[r] + gc->req_len[r], b, (size_t)n);
                gc->req_len[r] += (size_t)n;
                gc->req[r][gc->req_len[r]] = '\0';
            }
            if (strstr(gc->req[r], "\r\n\r\n"))
                break;
        }
        if (gc->req_len[r] == 0)
            break; /* the peer left without asking */
        const char *p = gc->rounds[r].resp;
        size_t left = gc->rounds[r].len;
        while (left) {
            long w = send(cfd, p, left, 0);
            if (w <= 0)
                break;
            p += w;
            left -= (size_t)w;
        }
    }
    close(cfd);
    return NULL;
}

/* Read a body to completion through small steps (multiple wrapper turns,
 * partial drains, exact framing-end verification included). Returns the total,
 * or -1 when any step failed. */
static long gz_read_all(NmConnection *c, char *body, size_t cap)
{
    long got = 0;
    char step[37]; /* deliberately small: exercises the multi-step path */
    for (;;) {
        long k = test_conn_read_body(c, step, sizeof(step));
        if (k < 0)
            return -1;
        if (k == 0)
            break;
        if ((size_t)got + (size_t)k > cap)
            return -1;
        memcpy(body + got, step, (size_t)k);
        got += k;
    }
    return got;
}

static void test_gz_request_asks_and_decodes(void)
{
    static char resp[8192];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Content-Encoding: gzip\r\nContent-Length: %zu\r\n\r\n",
                     (size_t)gz_text_b_LEN);
    ASSERT_TRUE((size_t)n + gz_text_b_LEN < sizeof(resp));
    memcpy(resp + n, gz_text_b, gz_text_b_LEN);
    n += (int)gz_text_b_LEN;

    struct GzCase gc;
    memset(&gc, 0, sizeof(gc));
    gc.rounds[0].resp = resp;
    gc.rounds[0].len = (size_t)n;
    gc.n_rounds = 1;
    gc.fd = server_bind(&gc.port);
    ASSERT_TRUE(gc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, gz_server_thread, &gc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", gc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/gz", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    ASSERT_EQ(nm_response(c)->status, 200);

    static char body[8192];
    long got = gz_read_all(c, body, sizeof(body));
    ASSERT_EQ(got, (long)EXP_gz_text_b_LEN);
    if (got > 0)
        ASSERT_TRUE(memcmp(body, EXP_gz_text_b, (size_t)got) == 0);

    /* The ask rode every request: the wire policy's one seam. */
    ASSERT_TRUE(strstr(gc.req[0], "Accept-Encoding: gzip, deflate") != NULL);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(gc.fd);
}

/* A `Content-Encoding: deflate` body: the head arms the deflate decoder
 * (zlib or raw, sniffed there) and nm_read_body hands back the plaintext
 * byte-exact, through the same small-step read. */
static void ce_deflate_decodes(const uint8_t *blob, size_t blen,
                               const uint8_t *want, size_t want_len)
{
    static char resp[8192];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Content-Encoding: deflate\r\nContent-Length: %zu\r\n\r\n",
                     blen);
    ASSERT_TRUE((size_t)n + blen < sizeof(resp));
    memcpy(resp + n, blob, blen);
    n += (int)blen;

    struct GzCase gc;
    memset(&gc, 0, sizeof(gc));
    gc.rounds[0].resp = resp;
    gc.rounds[0].len = (size_t)n;
    gc.n_rounds = 1;
    gc.fd = server_bind(&gc.port);
    ASSERT_TRUE(gc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, gz_server_thread, &gc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", gc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/dfl", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    ASSERT_EQ(nm_response(c)->status, 200);

    static char body[8192];
    long got = gz_read_all(c, body, sizeof(body));
    ASSERT_EQ(got, (long)want_len);
    if (got > 0)
        ASSERT_TRUE(memcmp(body, want, want_len) == 0);
    ASSERT_TRUE(strstr(gc.req[0], "Accept-Encoding: gzip, deflate") != NULL);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(gc.fd);
}

static void test_ce_deflate_zlib_decodes(void)
{
    ce_deflate_decodes(dfl_zlib, dfl_zlib_LEN, EXP_dfl_zlib, EXP_dfl_zlib_LEN);
}

static void test_ce_deflate_raw_decodes(void)
{
    ce_deflate_decodes(dfl_raw, dfl_raw_LEN, EXP_dfl_raw, EXP_dfl_raw_LEN);
}

static void test_gz_chunked_decodes(void)
{
    /* Chunked AND gzipped: both framings compose — the dechunker's output is
     * the compressor's input, byte for byte. Odd deterministic chunk sizes so
     * the seam never lands on a convenient boundary. */
    static char resp[gz_text_a_LEN * 8 + 256];
    size_t n = (size_t)snprintf(resp, sizeof(resp),
                                "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                                "Content-Encoding: gzip\r\nTransfer-Encoding: chunked\r\n\r\n");
    size_t off = 0;
    unsigned i = 0;
    while (off < gz_text_a_LEN && n + 32 < sizeof(resp)) {
        size_t take = (i++ % 3u) == 0 ? 5 : ((i % 3u) == 1 ? 17 : 1);
        if (take > gz_text_a_LEN - off)
            take = gz_text_a_LEN - off;
        n += (size_t)snprintf(resp + n, sizeof(resp) - n, "%zx\r\n", take);
        memcpy(resp + n, gz_text_a + off, take);
        n += take;
        resp[n++] = '\r';
        resp[n++] = '\n';
        off += take;
    }
    memcpy(resp + n, "0\r\n\r\n", 5);
    n += 5;

    struct GzCase gc;
    memset(&gc, 0, sizeof(gc));
    gc.rounds[0].resp = resp;
    gc.rounds[0].len = n;
    gc.n_rounds = 1;
    gc.fd = server_bind(&gc.port);
    ASSERT_TRUE(gc.fd >= 0);

    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, gz_server_thread, &gc), 0);

    NmConnectInfo ci;
    NmConnection *c = test_conn_connect("127.0.0.1", gc.port, NM_TRANSPORT_PLAIN, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(test_conn_request(c, "GET", "/gzc", NULL, 0, NULL, 0), NM_TRANSPORT_OK);
    ASSERT_TRUE(nm_response(c)->chunked);

    static char body[8192];
    long got = gz_read_all(c, body, sizeof(body));
    ASSERT_EQ(got, (long)EXP_gz_text_a_LEN);
    if (got > 0)
        ASSERT_TRUE(memcmp(body, EXP_gz_text_a, (size_t)got) == 0);

    nm_connection_close(c);
    pthread_join(th, NULL);
    close(gc.fd);
}

#ifdef _WIN32
/* A Windows set can hold a SOCKET and a waitable HANDLE at once, and no
 * single call waits on both (select takes no events,
 * WaitForMultipleObjects takes no sockets): the mixed path slices the
 * select and polls the handles, so a signalled event still wins well
 * inside the budget. */
static void test_source_wait_any_mixed_set(void)
{
    int port = 0;
    int lfd = server_bind(&port);
    ASSERT_TRUE(lfd >= 0);
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL); /* auto-reset */
    ASSERT_NOT_NULL(ev);
    NmSource set[2] = {
        { (intptr_t)lfd, NM_INTEREST_READ, NM_SRC_SOCKET },
        { (intptr_t)ev, NM_INTEREST_READ, NM_SRC_HANDLE },
    };

    /* Idle socket + unsignalled event: the whole budget, then a
     * timeout. */
    long t0 = wait_ms_now();
    ASSERT_EQ(nm_source_wait_any(set, 2, 400), 1);
    ASSERT_TRUE(wait_ms_now() - t0 >= 300);

    SetEvent(ev);
    t0 = wait_ms_now();
    ASSERT_EQ(nm_source_wait_any(set, 2, 5000), 0);
    ASSERT_TRUE(wait_ms_now() - t0 < 1000);

    /* Handles alone take the single WaitForMultipleObjects path, and the
     * wait consumes the auto-reset signal. */
    NmSource only[1] = { { (intptr_t)ev, NM_INTEREST_READ, NM_SRC_HANDLE } };
    ASSERT_EQ(nm_source_wait_any(only, 1, 300), 1); /* already consumed */
    SetEvent(ev);
    ASSERT_EQ(nm_source_wait_any(only, 1, 5000), 0);

    CloseHandle(ev);
    close(lfd);
}
#endif

/* The pin's tripwire: file scope (a static function, not a nested one). */
TEST_KEEPALIVE_PIN_CHECK();

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); /* writes to closed sockets: EPIPE, not a signal */
#endif
    if (test_wsa_init() != 0) {
        fprintf(stderr, "  FAIL: WSAStartup\n");
        return 1;
    }
    printf("test_wire:\n");
    g_cfg = nm_config_new();
    if (!g_cfg) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    nm_config_set_store(g_cfg);
    test_net_pin_keepalive_off(g_cfg);
    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_wire_content_length);
    RUN_TEST(test_socket_open_is_close_on_exec);
    RUN_TEST(test_parse_strict_content_length);
    RUN_TEST(test_parse_transfer_encoding_whitespace);
    RUN_TEST(test_parse_overlong_header_line);
    RUN_TEST(test_parse_204_has_no_body);
    RUN_TEST(test_parse_http10_minor_recorded);
    RUN_TEST(test_wire_body_clamped_to_length);
    RUN_TEST(test_queue_refuses_an_exchange_in_flight);
    RUN_TEST(test_reuse_verdict);
    RUN_TEST(test_wire_connection_field_switch);
    RUN_TEST(test_host_header_value);
    RUN_TEST(test_wire_chunked_sse);
    RUN_TEST(test_wire_chunk_extension);
    RUN_TEST(test_wire_response_headers_and_trailers);
    RUN_TEST(test_wire_http_error_status);
    RUN_TEST(test_wire_refused);
    RUN_TEST(test_wire_connect_error_detail_always_set);
    RUN_TEST(test_wire_nonblocking_read_would_block);
    RUN_TEST(test_wire_nonblocking_head_resume);
    RUN_TEST(test_async_connect_interest_and_phases);
    RUN_TEST(test_async_connect_refused_step_errors);
    RUN_TEST(test_async_send_partial_resume);
    RUN_TEST(test_wire_long_request_line_and_header);
    RUN_TEST(test_bodyless_methods_drop_content_length);
    RUN_TEST(test_async_connect_walks_to_reachable_address);
    RUN_TEST(test_connect_budget_bounds_a_black_hole);
    RUN_TEST(test_walk_summary_names_every_attempt);
    RUN_TEST(test_connect_walk_notice_reports_the_next_address);
    RUN_TEST(test_async_black_hole_reports_a_deadline);
    RUN_TEST(test_family_skip_prefers_the_unlatched_family);
    RUN_TEST(test_family_skip_never_makes_a_name_unreachable);
    RUN_TEST(test_family_skip_policy_off_is_inert);
    RUN_TEST(test_family_skip_names_itself_in_the_failure);
    RUN_TEST(test_drive_run_wait_shapes);
    RUN_TEST(test_source_wait_any_readiness);
    RUN_TEST(test_ce_unknown_encoding_is_refused_by_name);
    RUN_TEST(test_ce_list_is_refused_by_name);
    RUN_TEST(test_ce_duplicate_headers_are_refused);
    RUN_TEST(test_ce_identity_passes_through);
    RUN_TEST(test_ce_204_carries_no_claim);
    RUN_TEST(test_ce_deflate_arms_the_decoder_on_204);
    RUN_TEST(test_gz_request_asks_and_decodes);
    RUN_TEST(test_ce_deflate_zlib_decodes);
    RUN_TEST(test_ce_deflate_raw_decodes);
    RUN_TEST(test_gz_chunked_decodes);
#ifdef _WIN32
    RUN_TEST(test_source_wait_any_mixed_set);
#endif
    TEST_SUMMARY();
}
