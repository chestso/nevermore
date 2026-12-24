/* test_keepalive.c - the idle pool against the scripted pump server
 *
 * The suite's only binary that serves a canned reply TWICE on one
 * connection (the opt-in: the pin is set per test, not in main). The
 * server is the shared scripted pump (tests/net_server.[ch]) - one
 * thread, one poll, serviced by this drive between every client step.
 * The fake clock is this binary's clock: the idle window is MOVED
 * past, never slept through. Plain HTTP only; the TLS reuse cases
 * live in test_tls, where the in-process TLS server already is.
 *
 * Cases: reuse across two fetches (one accept, two requests, no
 * Connection field, xchg 1 then 2), the peer's own close, an HTTP/1.0
 * answer, a mid-stream drop and a capped body (never reused), the
 * idle window and the Keep-Alive hint (moved with the fake clock),
 * keepalive=off (two accepts + the byte pin), a 204 on a persistent
 * socket completing without waiting for EOF, the gzip exchange rows (a
 * real fetch drive consuming a compressed body end to end; the reset
 * guard — a reused connection carries no decode state into its next
 * plain exchange), the redial shapes (repairs a dropped reuse, replays a
 * POST body, fails final), and a byte-after failure that is never
 * redialled.
 */

#include "clock.h" /* nm_until_ms */
#include "conf.h"
#include "fake_clock.h" /* this binary IS the clock (see fake_clock.h) */
#include "json.h"
#include "net_server.h"    /* the scripted pump: no thread, no timer */
#include "openai_client.h" /* nm_fetch_begin / step / end: the pool's caller */
#include "transport.h"
#include "transport_internal.h"
#include "wire_recorder.h"
/* A failed assert returns early, so a recorder armed mid-test would leak
 * into the next case (the tap is process-global). Release it after every
 * test, pass or fail — the shape test_chat_app uses for its pins. */
static void ka_recorder_release(void);
#define TEST_AFTER_EACH() ka_recorder_release()
#include "test_helpers.h"
#include "test_keepalive_pin.h"
#include "test_net_helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h> /* WSAPoll: the buffered-reply readability probe */
#else
#include <poll.h>
#endif

static NmConfig *g_cfg;

static void keepalive_on(void)
{
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_KEEPALIVE, "on");
}

static void keepalive_off(void)
{
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_KEEPALIVE, "off");
}

/* The scripted server for this test, with the failure reported where
 * the test macros can act on it: ka_start prints, the caller's
 * ASSERT_NOT_NULL counts it (the helpers return values, so the
 * ASSERT macros' `return;` cannot live inside them). */
static NmTsServer *ka_start(const NmTsRound *rs, int n)
{
    NmTsServer *s = nm_ts_start(rs, n);
    if (!s)
        fprintf(stderr, "  FAIL: %s:%d: nm_ts_start\n", __FILE__, __LINE__);
    return s;
}

/* The client lets go of every shelved connection first (the pool owns
 * them), then the server's fds close once, in stop. */
static void ka_stop(NmTsServer *s)
{
    nm_connection_pool_flush();
    nm_ts_stop(s);
}

/* ---------------------------------------------------------------- */
/* The recorder (the redial line is the evidence)                    */
/* ---------------------------------------------------------------- */

static char g_rec_path[640];
static char g_log[16384];
static int g_rec_armed; /* TEST_AFTER_EACH releases a recorder a failed
                         * assert left armed (the tap is process-global). */

static void recorder_arm(void)
{
    ASSERT_TRUE(test_scratch_prepare() == 0);
    snprintf(g_rec_path, sizeof(g_rec_path), "%s/ka-%d.ndjson",
             test_scratch_dir(), (int)getpid());
#ifdef _WIN32
    _putenv_s("NEVERMORE_DEBUG_WIRE", g_rec_path);
#else
    setenv("NEVERMORE_DEBUG_WIRE", g_rec_path, 1);
#endif
    ASSERT_EQ(nm_wire_recorder_init(NULL, NULL), 1);
    g_rec_armed = 1;
}

static int recorder_disarm(void)
{
    nm_wire_recorder_shutdown();
#ifdef _WIN32
    _putenv_s("NEVERMORE_DEBUG_WIRE", "");
#else
    setenv("NEVERMORE_DEBUG_WIRE", "", 1);
#endif
    /* Off again: later tests run as they always did. */
    int rc = nm_wire_recorder_init(NULL, NULL);
    g_rec_armed = 0;
    return rc;
}

static void recorder_take(void)
{
    ASSERT_EQ(recorder_disarm(), 0);
    FILE *f = fopen(g_rec_path, "rb");
    ASSERT_NOT_NULL(f);
    size_t got = fread(g_log, 1, sizeof(g_log) - 1, f);
    fclose(f);
    g_log[got] = '\0';
#ifdef _WIN32
    _unlink(g_rec_path);
#else
    unlink(g_rec_path);
#endif
}

/* TEST_AFTER_EACH: a failed assert returns before recorder_take, so the
 * armed tap would ride into the next case. Drop it (and its file) here. */
static void ka_recorder_release(void)
{
    if (!g_rec_armed)
        return;
    recorder_disarm();
#ifdef _WIN32
    _unlink(g_rec_path);
#else
    unlink(g_rec_path);
#endif
}

/* Is the client's socket readable RIGHT NOW (a zero-timeout poll, no
 * bytes consumed)? The buffered-reply deadline case reads this at the
 * instant it steps: 0 means the reply had not arrived yet (the flake),
 * 1 means it was buffered and the step should have read it. */
static int ka_fd_readable(intptr_t fd)
{
    if (fd < 0)
        return -1;
#ifdef _WIN32
    WSAPOLLFD p = { (SOCKET)fd, POLLIN, 0 };
    int r = WSAPoll(&p, 1, 0);
#else
    struct pollfd p = { (int)fd, POLLIN, 0 };
    int r = poll(&p, 1, 0);
#endif
    if (r < 0)
        return -1;
    return (p.revents & POLLIN) ? 1 : 0;
}

static int count_of(const char *hay, const char *needle)
{
    int n = 0;
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p++;
    }
    return n;
}

/* ---------------------------------------------------------------- */
/* The fetch drive (the pool's caller shape, one thread)             */
/* ---------------------------------------------------------------- */

static int fetch_drive(NmTsServer *s, NmFetchStream *f)
{
    for (;;) {
        NmCatalogStatus st = nm_fetch_step(f);
        if (st != NM_CATALOG_PENDING)
            return st == NM_CATALOG_OK ? 0 : -1;
        NmSource src = nm_fetch_source(f);
        if (!(src.handle >= 0 && src.flags)) {
            nm_ts_pump(s); /* the step advances on its own */
            continue;
        }
        /* THE wait: the client's fd and the server's fds in one poll.
         * A quiet 5 s slice is a stall, not a step - say so, so the
         * next failed assertion reads with a cause. */
        if (nm_ts_wait(s, src.handle, src.flags, 5000) == 0)
            fprintf(stderr,
                    "  (keepalive drive stalled: neither end moved for"
                    " 5 s)\n");
    }
}

static int fetch_run(NmTsServer *s, const char *base, const char *path)
{
    NmFetchStream *f = nm_fetch_begin(base, "GET", path, NULL, NULL, NULL, 0,
                                      NULL);
    if (!f)
        return -1;
    int rc = fetch_drive(s, f);
    nm_fetch_end(f);
    return rc;
}

#define RESP_200_CL                                         \
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" \
    "Content-Length: 2\r\n\r\n{}"

/* ---------------------------------------------------------------- */
/* Cases                                                             */
/* ---------------------------------------------------------------- */

static void test_reuse_across_two_fetches(void)
{
    /* Two fetches, one accept: the second acquire pops the shelved
     * connection (no Connection field on either request, xchg 1 then
     * 2, same conn). One round, repeating - the persistent peer. */
    static const NmTsRound rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();

    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 1);
    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_TRUE(strstr(nm_ts_request(s, 0), "Connection:") == NULL);

    keepalive_off();
    ka_stop(s);
}

static void test_reuse_records_one_conn_and_rising_xchg(void)
{
    /* The wire-recorder assertion: one conn id across the exchanges,
     * xchg incrementing, no second connect (the async path never
     * fires one). */
    static const NmTsRound rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    recorder_arm();

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    recorder_take();

    /* Two request lines: the first xchg 1, the second xchg 2, and the
     * two conn ids equal. */
    const char *r1 = strstr(g_log, "\"kind\":\"request\"");
    ASSERT_NOT_NULL(r1);
    const char *r2 = r1 ? strstr(r1 + 1, "\"kind\":\"request\"") : NULL;
    ASSERT_NOT_NULL(r2);
    ASSERT_NOT_NULL(strstr(r1, "\"xchg\":1"));
    ASSERT_TRUE(strstr(r2, "\"xchg\":2") > r2); /* the 2 is the second's */
    /* Same conn on both request lines. */
    const char *c1 = strstr(r1, "\"conn\":");
    const char *c2 = strstr(r2, "\"conn\":");
    ASSERT_NOT_NULL(c1);
    ASSERT_NOT_NULL(c2);
    long id1 = atol(c1 + 7);
    long id2 = atol(c2 + 7);
    ASSERT_TRUE(id1 > 0);
    ASSERT_EQ(id1, id2);

    keepalive_off();
    ka_stop(s);
}

static void test_connected_queue_drains_before_the_wait(void)
{
    /* The invariant the step drives ride: a queue on a CONNECTED (here:
     * pooled) socket puts the request ON THE WIRE in the same call, so
     * the loop is asked for the RESPONSE (READ) and never for
     * writability. WinSock's FD_WRITE is edge-triggered — the socket's
     * first connect, or a send that hit WSAEWOULDBLOCK and later
     * succeeded — so an already-connected pooled socket signals nothing:
     * a request left queued-unsent there stalls the round to its
     * inactivity deadline (`no response for 10000 ms`), which is what
     * every tool round's second request did. POSIX's level-triggered
     * poll masked it, and so would a select-based test that stepped
     * after the queue; this asserts the transport fact itself. */
    static const NmTsRound rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();

    /* Exchange 1: dials, completes, and goes back to the pool. */
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 1);

    /* Exchange 2 straight from the pool: acquire, queue, and read the
     * connection BEFORE any step. */
    NmConnectInfo ci;
    NmConnection *c = nm_connection_acquire("127.0.0.1", nm_ts_port(s),
                                            NM_TRANSPORT_PLAIN, 0, &ci);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(nm_request_queue(c, "GET", "/models", NULL, 0, NULL, 0),
              NM_TRANSPORT_OK);
    NmSource src = nm_connection_source(c);
    ASSERT_EQ(src.handle, (intptr_t)nm_connection_fd(c));
    ASSERT_EQ(src.flags, NM_INTEREST_READ); /* the send drained in the queue */
    ASSERT_EQ(nm_ts_accepts(s), 1);         /* and no redial was needed */

    /* The server finds those bytes without another client step, and the
     * response drains on the declared READ interest alone. A read that
     * arrives before the reply byte is a WOULD_BLOCK, not the end of the
     * body: the loop waits on the ONE interest the queue declared and
     * reads again (the shape every production drive has). */
    nm_ts_pump(s);
    ASSERT_EQ(nm_ts_requests(s), 2);
    nm_ts_pump(s); /* the reply's head, then its body, one piece per pass */
    char buf[64];
    size_t got = 0;
    for (;;) {
        long n = nm_read_body(c, buf, sizeof(buf));
        if (n == NM_READ_WOULD_BLOCK) {
            NmSource i = nm_connection_source(c);
            ASSERT_EQ(i.flags, NM_INTEREST_READ);
            if (nm_ts_wait(s, i.handle, i.flags, 5000) == 0) {
                fprintf(stderr, "  (queue case stalled: no reply byte "
                                "for 5 s)\n");
                break;
            }
            continue;
        }
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    ASSERT_EQ(got, 2);

    nm_connection_release(c); /* shelves the reusable one */
    keepalive_off();
    ka_stop(s);
}

/* The connect policy is part of the pool key: a public-only request
 * must never acquire a connection dialed unrestricted (its resolved
 * addresses were not filtered), even for the same host and port. */
static void test_pool_key_includes_connect_policy(void)
{
    static const NmTsRound rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();

    /* One successful exchange shelves an unrestricted connection. */
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 1);

    /* Public-only: loopback is non-public, so the acquire must dial
     * (and be refused) rather than pop the unrestricted pooled one. */
    NmConnectInfo ci;
    NmConnection *pub = nm_connection_acquire(
        "127.0.0.1", nm_ts_port(s), NM_TRANSPORT_PLAIN,
        NM_CONNECT_POLICY_PUBLIC_ONLY, &ci);
    ASSERT_NULL(pub);
    ASSERT_NOT_NULL(strstr(ci.detail, "non-public address refused"));
    ASSERT_EQ(nm_ts_accepts(s), 1); /* no extra dial, no pool pop */

    /* The unrestricted slot is still there for an unrestricted acquire. */
    NmConnection *c = nm_connection_acquire("127.0.0.1", nm_ts_port(s),
                                            NM_TRANSPORT_PLAIN, 0, &ci);
    ASSERT_NOT_NULL(c);
    nm_connection_release(c);
    ASSERT_EQ(nm_ts_accepts(s), 1);

    keepalive_off();
    ka_stop(s);
}

static void test_peer_close_is_never_reused(void)
{
    /* The response says close: the verdict forbids, the release
     * closes, the second fetch dials. */
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                   "Connection: close\r\n\r\n{}",
          .close_after_reply = 1 },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 2);

    keepalive_off();
    ka_stop(s);
}

static void test_http10_without_keepalive_is_never_reused(void)
{
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\n{}",
          .close_after_reply = 1 },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 2);

    keepalive_off();
    ka_stop(s);
}

static void test_midstream_drop_is_never_reused(void)
{
    /* The reply truncates mid-body and the server hangs up: the read
     * fails, the release closes, the second fetch dials fresh. */
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort",
          .close_after_reply = 1 },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), -1); /* the drop is the error */
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    ASSERT_EQ(nm_ts_accepts(s), 2);

    keepalive_off();
    ka_stop(s);
}

static void test_idle_window_and_hint(void)
{
    /* The window is moved with the fake clock, never slept: 5 s idle
     * reuses, 31 s dials fresh; a Keep-Alive: timeout=10 hint
     * tightens the window to 8 s (the 2 s margin). */
    static const NmTsRound hint_rs[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                   "Keep-Alive: timeout=10\r\n\r\n{}" },
    };
    NmTsServer *hint = ka_start(hint_rs, 1);
    ASSERT_NOT_NULL(hint);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1",
             nm_ts_port(hint));
    keepalive_on();
    ASSERT_EQ(fetch_run(hint, base, "/models"), 0);
    nm_test_clock_advance_ms(5000);
    ASSERT_EQ(fetch_run(hint, base, "/models"), 0); /* inside the 8 s */
    ASSERT_EQ(nm_ts_accepts(hint), 1);
    nm_test_clock_advance_ms(9000); /* 14 s idle > 8 s */
    ASSERT_EQ(fetch_run(hint, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(hint), 2);
    keepalive_off();
    ka_stop(hint);
    nm_test_clock_reset();

    static const NmTsRound plain_rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *plain = ka_start(plain_rs, 1);
    ASSERT_NOT_NULL(plain);
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1",
             nm_ts_port(plain));
    keepalive_on();
    ASSERT_EQ(fetch_run(plain, base, "/models"), 0);
    nm_test_clock_advance_ms(5000);
    ASSERT_EQ(fetch_run(plain, base, "/models"), 0); /* inside 30 s */
    ASSERT_EQ(nm_ts_accepts(plain), 1);
    nm_test_clock_advance_ms(31000); /* 36 s idle > 30 s */
    ASSERT_EQ(fetch_run(plain, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(plain), 2);
    keepalive_off();
    ka_stop(plain);
    nm_test_clock_reset();
}

static void test_keepalive_off_is_todays_wire(void)
{
    /* The escape hatch: two accepts, and the request carries
     * `Connection: close` — today's bytes. */
    static const NmTsRound rs[] = { { .reply = RESP_200_CL } };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_off(); /* the suite's pin, asserted here */
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 2);
    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_TRUE(strstr(nm_ts_request(s, 0),
                       "Connection: close\r\n") != NULL);

    ka_stop(s);
}

static void test_204_on_a_persistent_socket(void)
{
    /* A 204 answers with no body and NO close: the framing is 0 (the
     * old -1 would wait for an EOF a persistent peer never sends, and
     * the test would hang into the watchdog). The fetch's own
     * empty-body rule still errors the fetch - an application
     * judgment, not a framing fault - so both runs report -1 while
     * the SOCKET serves two exchanges on one accept. */
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 204 No Content\r\n\r\n" },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    ASSERT_EQ(nm_ts_accepts(s), 1);
    ASSERT_EQ(nm_ts_requests(s), 2);

    keepalive_off();
    ka_stop(s);
}

static void test_redial_repairs_a_dropped_reuse(void)
{
    /* The stale-reuse shape, made deterministic: the server answers
     * the first exchange, reads the REUSED connection's request and
     * closes WITHOUT answering (what a FIN in flight past the
     * exchange looks like), and serves the redial's new connection.
     * The client sees only success - and the wire log one redial
     * line naming both ids. */
    static const NmTsRound rs[] = {
        { .reply = RESP_200_CL },
        { .action = NM_TS_DROP },
        { .reply = RESP_200_CL },
    };
    NmTsServer *s = ka_start(rs, 3);
    ASSERT_NOT_NULL(s);

    recorder_arm();
    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0); /* the redial repaired it */
    recorder_take();

    ASSERT_EQ(nm_ts_accepts(s), 2);
    ASSERT_EQ(nm_ts_requests(s), 3);
    /* The redial line: exactly one, and it names both ids. */
    ASSERT_EQ(count_of(g_log, "\"stage\":\"redial\""), 1);
    const char *red = strstr(g_log, "\"stage\":\"redial\"");
    ASSERT_NOT_NULL(red);
    ASSERT_TRUE(strstr(red, "redialled as connection") != NULL);
    /* The request anchor was re-fired under the NEW ids: three
     * request lines total (exchange 1, exchange 2 on the dead conn,
     * the replay). */
    ASSERT_EQ(count_of(g_log, "\"kind\":\"request\""), 3);

    keepalive_off();
    ka_stop(s);
}

static void test_redial_replays_a_post_body(void)
{
    /* The same shape on the chat's verb: the POST is re-sent WHOLE
     * (the retained req_buf drains after the dial) and the stream
     * completes. */
    static const NmTsRound rs[] = {
        { .reply = RESP_200_CL },
        { .action = NM_TS_DROP },
        { .reply = RESP_200_CL },
    };
    NmTsServer *s = ka_start(rs, 3);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    const char *body = "{\"model\":\"m\",\"messages\":[]}";
    ASSERT_EQ(fetch_run(s, base, "/chat/completions"), 0);
    /* The second fetch carries the POST: dropped once, redialled,
     * served - and the body rides the replay intact. */
    NmFetchStream *f = nm_fetch_begin(base, "POST", "/chat/completions",
                                      NULL, NULL, NULL, 0, body);
    ASSERT_NOT_NULL(f);
    ASSERT_EQ(fetch_drive(s, f), 0);
    nm_fetch_end(f);
    ASSERT_EQ(nm_ts_accepts(s), 2);
    ASSERT_EQ(nm_ts_requests(s), 3);
    const char *last = nm_ts_request(s, nm_ts_requests(s) - 1);
    ASSERT_TRUE(strstr(last, body) != NULL);
    ASSERT_TRUE(strstr(last, "Content-Length: 27\r\n") != NULL);

    keepalive_off();
    ka_stop(s);
}

static void test_redial_that_fails_is_final(void)
{
    /* The whole server dies with the second exchange: the redial
     * dials a corpse, the connect is refused, and the exchange fails
     * - exactly ONE redial line, no loop. */
    static const NmTsRound rs[] = {
        { .reply = RESP_200_CL },
        { .action = NM_TS_DIE },
    };
    NmTsServer *s = ka_start(rs, 2);
    ASSERT_NOT_NULL(s);

    recorder_arm();
    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    recorder_take();

    ASSERT_EQ(count_of(g_log, "\"stage\":\"redial\""), 1);
    ASSERT_TRUE(strstr(g_log, "redialled as connection") != NULL);

    keepalive_off();
    ka_stop(s);
}

static void test_byte_after_failure_is_not_redialled(void)
{
    /* A failure AFTER a response byte is final: the truncated reply
     * lands bytes (the head), the drop comes mid-body, and the wire
     * log carries NO redial line. */
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort",
          .close_after_reply = 1 },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    recorder_arm();
    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    ASSERT_EQ(fetch_run(s, base, "/models"), -1);
    recorder_take();

    ASSERT_EQ(count_of(g_log, "\"stage\":\"redial\""), 0);
    ASSERT_EQ(nm_ts_accepts(s), 2); /* plain fresh dials, no repair */

    keepalive_off();
    ka_stop(s);
}

/* ---------------------------------------------------------------- */
/* The gzip exchange (the decoder rides below nm_read_body)         */
/* ---------------------------------------------------------------- */

/* A gzip member around `payload`, in STORED blocks only — built HERE because
 * the tree carries no compressor and must not grow one. The CRC32 is computed
 * bitwise locally: independent arithmetic acting as the oracle (the module's
 * own constants are not its own proof — the same shape the unit suite keeps).
 * Recipe, verified against the system gzip while writing these rows:
 *   python3 - <<'EOF' … same construction, gunzip -dc compares … EOF */

static uint32_t ka_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return ~c;
}

static size_t ka_gz_stored(uint8_t *dst, size_t cap, const char *payload)
{
    size_t pl = strlen(payload);
    if (cap < 10 + 1 + 4 + pl + 8 || pl > 65535)
        return 0;
    size_t n = 0;
    dst[n++] = 0x1F;
    dst[n++] = 0x8B;
    dst[n++] = 8;
    dst[n++] = 0; /* magic, CM=8(deflate), FLG */
    memset(dst + n, 0, 4);
    n += 4;          /* MTIME */
    dst[n++] = 0x00; /* XFL */
    dst[n++] = 0xFF; /* OS: unknown */
    dst[n++] = 0x01; /* BFINAL=1, BTYPE=00, pad to byte */
    dst[n++] = (uint8_t)(pl & 0xFF);
    dst[n++] = (uint8_t)(pl >> 8);
    uint16_t nl = (uint16_t)(~(uint16_t)pl);
    dst[n++] = (uint8_t)(nl & 0xFF);
    dst[n++] = (uint8_t)(nl >> 8);
    memcpy(dst + n, payload, pl);
    n += pl;
    uint32_t c = ka_crc32((const uint8_t *)payload, pl);
    dst[n++] = (uint8_t)(c & 0xFF);
    dst[n++] = (uint8_t)((c >> 8) & 0xFF);
    dst[n++] = (uint8_t)((c >> 16) & 0xFF);
    dst[n++] = (uint8_t)((c >> 24) & 0xFF);
    dst[n++] = (uint8_t)(pl & 0xFF);
    dst[n++] = (uint8_t)((pl >> 8) & 0xFF);
    dst[n++] = (uint8_t)((pl >> 16) & 0xFF);
    dst[n++] = (uint8_t)((pl >> 24) & 0xFF);
    return n;
}

#define KA_PROBE_JSON "{\"probe\":\"gzip-works\"}"

static uint8_t g_gz_blob[128];
static size_t g_gz_blob_len;

static size_t gz_head_into(char *dst, size_t cap, size_t body_len)
{
    return (size_t)snprintf(dst, cap,
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                            "Content-Encoding: gzip\r\nContent-Length: %zu\r\n\r\n",
                            body_len);
}

static void ka_blob_arm(void)
{
    if (!g_gz_blob_len) {
        g_gz_blob_len = ka_gz_stored(g_gz_blob, sizeof(g_gz_blob), KA_PROBE_JSON);
        ASSERT_TRUE(g_gz_blob_len > 0);
    }
}

/* The consumer-transparency proof: a REAL fetch drive (acquire, queue, the
 * step machine, the JSON parse) reading a REAL gzip body off the scripted peer.
 * The wire carried compressed octets; the parser received plain text — anything
 * less fails here, by construction. */
/* The failure dump for the gzipped-body drive. The flake this answers:
 * the drive ended with a status other than NM_CATALOG_OK (or the wait
 * timed out with the compressed body pending). The facts that tell a
 * server flush state from a client-side stall: the server's diag, the
 * request count, the last wait answer and the fetch's own declared
 * deadline. */
static void gz_fetch_dump(NmTsServer *s, NmFetchStream *f, intptr_t client_fd,
                          int st, int spins, long long elapsed_ms,
                          int last_ready, int last_flags)
{
    char diag[256];
    nm_ts_diag(s, diag, sizeof(diag));
    fprintf(stderr,
            "  [gz_fetch] the gzipped fetch drive ended st=%d after %d "
            "spins over %lld ms\n"
            "      server: %s\n"
            "      requests=%d client_fd=%lld last_flags=%d last_ready=%d "
            "fetch_wait_left_ms=%d\n",
            st, spins, elapsed_ms, diag, nm_ts_requests(s), (long long)client_fd,
            last_flags, last_ready, nm_fetch_wait_ms(f));
}

static void test_fetch_consumes_a_gzipped_body(void)
{
    ka_blob_arm();
    static char resp[512];
    size_t n = gz_head_into(resp, sizeof(resp), g_gz_blob_len);
    memcpy(resp + n, g_gz_blob, g_gz_blob_len);
    n += g_gz_blob_len;

    NmTsRound rs[1] = { { 0 } };
    rs[0].reply = resp;
    rs[0].reply_len = n;
    /* Head AND body in one pass: the one-record shape a real peer
     * sends for a small gzipped answer. The default split write would
     * dodge the very path this test pins. */
    rs[0].whole_reply = 1;
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();

    NmFetchStream *f = nm_fetch_begin(base, "GET", "/models", NULL, NULL, NULL,
                                      0, NULL);
    ASSERT_NOT_NULL(f);
    NmCatalogStatus st = NM_CATALOG_PENDING;
    long long t0 = test_wall_ms();
    intptr_t client_fd = -1;
    int last_ready = -2;
    int last_flags = 0;
    int spins = 0;
    for (; st == NM_CATALOG_PENDING && spins < 10000; spins++) {
        st = nm_fetch_step(f);
        if (st != NM_CATALOG_PENDING)
            break;
        NmSource src = nm_fetch_source(f);
        last_flags = (int)src.flags;
        if (src.handle >= 0 && src.flags) {
            client_fd = src.handle;
            /* The peer holds the connection open and its whole reply
             * is already delivered: a quiet slice here is a STALL, not
             * a step. A loopback event lands in microseconds; 2 s is
             * generous and still below the 5 s fetch idle deadline the
             * stall used to hide behind (the drive loop re-stepped
             * after the quiet timeout and completed anyway). */
            last_ready = nm_ts_wait(s, src.handle, src.flags, 2000);
            if (last_ready == 0) {
                gz_fetch_dump(s, f, client_fd, (int)st, spins,
                              test_wall_ms() - t0, last_ready, last_flags);
                fprintf(stderr,
                        "      gzip fetch stalled: the driver waited with "
                        "the head parsed and its compressed body pending\n");
            }
            ASSERT_TRUE(last_ready > 0);
        } else {
            nm_ts_pump(s);
        }
    }
    if (st != NM_CATALOG_OK)
        gz_fetch_dump(s, f, client_fd, (int)st, spins, test_wall_ms() - t0,
                      last_ready, last_flags);
    ASSERT_EQ(st, NM_CATALOG_OK);

    NmJson *doc = nm_fetch_take(f);
    ASSERT_NOT_NULL(doc);
    NmJson *probe = nm_json_get(doc, "probe");
    ASSERT_NOT_NULL(probe);
    ASSERT_STR_EQ(nm_json_str(probe), "gzip-works");
    nm_json_free(doc);
    nm_fetch_end(f);
    keepalive_off();
    ka_stop(s);
}

/* One drive iteration of the buffered-reply case, kept for the failure
 * dump: the wall instant, the step's status, the interest the fetch
 * declared, the server's request count and the wait's answer. */
struct ka_spin
{
    long long ms;
    int st, flags, req, wait;
};

/* The failure dump for the buffered-reply deadline case. The flake this
 * answers: the step after the clock moved past the idle window returned
 * ERR instead of OK. The discriminating fact is whether the reply was
 * ALREADY in the client's socket at the instant of that step:
 *   readable_before=0 + server reply=flushed  -> the answer had left the
 *     server but had not been delivered to the client yet (loopback
 *     delivery lagged the step on a loaded runner); the empty read then
 *     legitimately spent the budget.
 *   readable_before=1                        -> the bytes were buffered
 *     and the step should have read them: a real deadline-logic bug.
 * The wire log names which error path fired (the budget-expiry anchor). */
static void ka_deadline_dump(NmTsServer *s, intptr_t client_fd,
                             int readable_before, int wait_left_ms,
                             const struct ka_spin *hist, int nh,
                             long long total_ms)
{
    char diag[256];
    nm_ts_diag(s, diag, sizeof(diag));
    fprintf(stderr,
            "  [ka_deadline] the buffered-reply step failed after the idle "
            "window:\n"
            "      drive: %d recorded iterations over %lld ms\n",
            nh, total_ms);
    for (int i = 0; i < nh; i++)
        fprintf(stderr,
                "      t=+%lldms st=%d flags=%d requests=%d wait=%d\n",
                hist[i].ms, hist[i].st, hist[i].flags, hist[i].req,
                hist[i].wait);
    fprintf(stderr, "      server: %s\n", diag);
    fprintf(stderr,
            "      client fd=%lld readable_before_step=%d "
            "fetch_wait_left_ms=%d\n",
            (long long)client_fd, readable_before, wait_left_ms);
    /* The wire log, best-effort (the recorder is still armed; the fetch
     * is terminal so nothing more is written). Read it without asserting
     * so the dump survives a missing file. */
    FILE *wf = fopen(g_rec_path, "rb");
    if (wf) {
        size_t got = fread(g_log, 1, sizeof(g_log) - 1, wf);
        fclose(wf);
        g_log[got] = '\0';
        fprintf(stderr, "      wire log:\n%s\n", g_log);
    } else {
        fprintf(stderr, "      wire log: (no file at %s)\n", g_rec_path);
    }
    fprintf(stderr,
            "      read: readable_before=0 with reply=flushed means the "
            "reply was still in flight; readable_before=1 means it was "
            "buffered and the step should have read it.\n");
}

/* The deadline is checked ONLY when a read finds nothing: a step that wakes
 * after the idle window with the response already sitting in the socket must
 * deliver it, not fail with the budget expired. The fake clock moves past the
 * deadline; nothing sleeps. */
static void test_fetch_deadline_does_not_fail_buffered_reply(void)
{
    static const NmTsRound rs[] = {
        { .reply = RESP_200_CL, .whole_reply = 1 },
    };
    NmTsServer *s = ka_start(rs, 1);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));

    recorder_arm(); /* the wire log is the failure evidence */

    NmFetchStream *f = nm_fetch_begin(base, "GET", "/models", NULL, NULL, NULL,
                                      0, NULL);
    ASSERT_NOT_NULL(f);

    /* Drive until the request has landed and the whole reply is flushed,
     * WITHOUT reading it into the fetch: the bytes wait in the socket.
     * Keep a timeline and the client fd for the failure dump. */
    enum
    {
        HIST = 24
    };
    struct ka_spin hist[HIST];
    int nh = 0;
    long long t0 = test_wall_ms();
    intptr_t client_fd = -1;
    NmCatalogStatus st = NM_CATALOG_PENDING;
    for (int spins = 0; st == NM_CATALOG_PENDING && spins < 10000; spins++) {
        st = nm_fetch_step(f);
        if (st != NM_CATALOG_PENDING)
            break;
        NmSource src = nm_fetch_source(f);
        int ready = -2; /* -2 = no wait this pass (pumped only) */
        if (!(src.handle >= 0 && src.flags)) {
            nm_ts_pump(s);
        } else {
            client_fd = src.handle;
            ready = nm_ts_wait(s, src.handle, src.flags, 2000);
            ASSERT_TRUE(ready > 0);
        }
        if (nh < HIST) {
            hist[nh].ms = test_wall_ms() - t0;
            hist[nh].st = (int)st;
            hist[nh].flags = (int)src.flags;
            hist[nh].req = nm_ts_requests(s);
            hist[nh].wait = ready;
            nh++;
        }
        if (nm_ts_requests(s) >= 1)
            break; /* the reply was flushed in that pump */
    }
    ASSERT_EQ(st, NM_CATALOG_PENDING);
    ASSERT_EQ(nm_ts_requests(s), 1);

    /* The idle window passes while the reply waits unread. */
    nm_test_clock_advance_ms(6000);

    /* The fact the flake turns on: is the reply already in the client's
     * socket at the instant we step? Probe before the step (the failed
     * step releases the connection, so the fd is gone afterwards). */
    int readable_before = ka_fd_readable(client_fd);
    int wait_left = nm_fetch_wait_ms(f);
    st = nm_fetch_step(f);
    if (st != NM_CATALOG_OK)
        ka_deadline_dump(s, client_fd, readable_before, wait_left, hist, nh,
                         test_wall_ms() - t0);
    ASSERT_EQ(st, NM_CATALOG_OK);

    NmJson *doc = nm_fetch_take(f);
    ASSERT_NOT_NULL(doc);
    nm_json_free(doc);
    nm_fetch_end(f);
    recorder_take();
    nm_test_clock_reset();
    ka_stop(s);
}

/* The reset guard: exchange 1 decodes a gzipped body; exchange 2 — the SAME
 * persistent socket, keep-alive on — answers PLAIN. The queue-side reset frees
 * the armed decoder, and a stale arm would route the plain answer through the
 * gzip wrapper, which names it at once ("not a gzip member: bad magic"). So two
 * clean fetches on one accepted connection ARE the proof. */
static void test_gz_exchange_leaves_no_decode_state(void)
{
    ka_blob_arm();
    static char r1[512];
    size_t n1 = gz_head_into(r1, sizeof(r1), g_gz_blob_len);
    memcpy(r1 + n1, g_gz_blob, g_gz_blob_len);
    n1 += g_gz_blob_len;

    static char r2[256];
    static const char BODY2[] = "{\"plain\":true}";
    snprintf(r2, sizeof(r2),
             "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
             "Content-Length: %zu\r\n\r\n%s",
             strlen(BODY2), BODY2);

    NmTsRound rs[2] = { { 0 }, { 0 } };
    rs[0].reply = r1;
    rs[0].reply_len = (size_t)n1;
    rs[1].reply = r2;
    NmTsServer *s = ka_start(rs, 2);
    ASSERT_NOT_NULL(s);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(s));
    keepalive_on();

    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(fetch_run(s, base, "/models"), 0);
    ASSERT_EQ(nm_ts_accepts(s), 1);
    ASSERT_EQ(nm_ts_requests(s), 2);
    /* The persistent wire on BOTH exchanges: no Connection field either. */
    ASSERT_TRUE(strstr(nm_ts_request(s, 0), "Connection:") == NULL);
    ASSERT_TRUE(strstr(nm_ts_request(s, 1), "Connection:") == NULL);

    keepalive_off();
    ka_stop(s);
}

/* The pin's tripwire: file scope (a static function, not a nested
 * one); main pins before the first test. */
TEST_KEEPALIVE_PIN_CHECK();

int main(void)
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); /* writes to closed sockets: EPIPE */
#endif
    if (test_wsa_init() != 0) {
        fprintf(stderr, "  FAIL: WSAStartup\n");
        return 1;
    }
    printf("test_keepalive:\n");
    g_cfg = nm_config_new();
    if (!g_cfg) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    nm_config_set_store(g_cfg);
    test_net_pin_keepalive_off(g_cfg);
    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_reuse_across_two_fetches);
    RUN_TEST(test_reuse_records_one_conn_and_rising_xchg);
    RUN_TEST(test_connected_queue_drains_before_the_wait);
    RUN_TEST(test_pool_key_includes_connect_policy);
    RUN_TEST(test_peer_close_is_never_reused);
    RUN_TEST(test_http10_without_keepalive_is_never_reused);
    RUN_TEST(test_midstream_drop_is_never_reused);
    RUN_TEST(test_idle_window_and_hint);
    RUN_TEST(test_keepalive_off_is_todays_wire);
    RUN_TEST(test_204_on_a_persistent_socket);
    RUN_TEST(test_fetch_consumes_a_gzipped_body);
    RUN_TEST(test_fetch_deadline_does_not_fail_buffered_reply);
    RUN_TEST(test_gz_exchange_leaves_no_decode_state);

    RUN_TEST(test_redial_repairs_a_dropped_reuse);
    RUN_TEST(test_redial_replays_a_post_body);
    RUN_TEST(test_redial_that_fails_is_final);
    RUN_TEST(test_byte_after_failure_is_not_redialled);
    nm_connection_pool_flush();
    nm_config_free(g_cfg);
    TEST_SUMMARY();
}
