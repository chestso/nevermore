/* test_request.c - the shared request-header set (src/request.c).
 * Pure strings, no network: the builder's order, defaults, skipping,
 * exact auth sizing and redaction markers. */

#include "request.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <signal.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conf.h"
#include "fake_clock.h"
#include "identity.h"
#include "net_server.h"
#include "test_helpers.h"
#include "test_keepalive_pin.h"
#include "test_net_helpers.h"

/* Header order: Content-Type, Authorization (secret-marked), extras in
 * array order (empty pairs skipped), User-Agent last (default when the
 * caller names none). */
static void test_headers_order_and_defaults(void)
{
    NmRequestHeader extras[4] = {
        { .name = "x-first", .value = "one", .secret = 0 },
        { .name = "x-empty", .value = "", .secret = 0 },
        { .name = "x-null", .value = NULL, .secret = 0 },
        { .name = "x-secret", .value = "token", .secret = 1 },
    };
    NmRequestHeaderOpts opts = { .json_content_type = 1,
                                 .auth_header = "Bearer %s",
                                 .api_key = "sk-test",
                                 .extra = extras,
                                 .n_extra = 4,
                                 .user_agent = NULL };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, 5);
    ASSERT_STR_EQ(hs.hdrs[0].name, "Content-Type");
    ASSERT_STR_EQ(hs.hdrs[0].value, "application/json");
    ASSERT_EQ(hs.hdrs[0].secret, 0);
    ASSERT_STR_EQ(hs.hdrs[1].name, "Authorization");
    ASSERT_STR_EQ(hs.hdrs[1].value, "Bearer sk-test");
    ASSERT_EQ(hs.hdrs[1].secret, 1);
    ASSERT_STR_EQ(hs.hdrs[2].name, "x-first");
    ASSERT_STR_EQ(hs.hdrs[2].value, "one");
    ASSERT_EQ(hs.hdrs[2].secret, 0);
    ASSERT_STR_EQ(hs.hdrs[3].name, "x-secret");
    ASSERT_STR_EQ(hs.hdrs[3].value, "token");
    ASSERT_EQ(hs.hdrs[3].secret, 1);
    ASSERT_STR_EQ(hs.hdrs[4].name, "User-Agent");
    ASSERT_STR_EQ(hs.hdrs[4].value, NM_USER_AGENT);
    ASSERT_EQ(hs.hdrs[4].secret, 0);
    nm_request_headers_free(&hs);
    ASSERT_NULL(hs.auth);
    ASSERT_EQ(hs.n, 0);
}

static void test_headers_custom_ua_and_optional_parts(void)
{
    NmRequestHeaderOpts opts = { .user_agent = "nevermore-test" };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    /* No body, no key, no extras: User-Agent is the whole set. */
    ASSERT_EQ(hs.n, 1);
    ASSERT_STR_EQ(hs.hdrs[0].name, "User-Agent");
    ASSERT_STR_EQ(hs.hdrs[0].value, "nevermore-test");
    nm_request_headers_free(&hs);

    /* An empty key omits Authorization (empty is not sent). */
    NmRequestHeaderOpts empty_key = { .auth_header = "Bearer %s",
                                      .api_key = "" };
    ASSERT_EQ(nm_request_headers_build(&hs, &empty_key), 0);
    ASSERT_EQ(hs.n, 1);
    ASSERT_STR_EQ(hs.hdrs[0].name, "User-Agent");
    nm_request_headers_free(&hs);

    NmRequestHeaderOpts no_key = { .auth_header = "Bearer %s",
                                   .api_key = NULL };
    ASSERT_EQ(nm_request_headers_build(&hs, &no_key), 0);
    ASSERT_EQ(hs.n, 1);
    nm_request_headers_free(&hs);
}

/* The auth value is sized exactly from the format and the key: a long
 * key is never truncated by a fixed backing buffer. */
static void test_headers_auth_is_exact_length(void)
{
    char key[1200];
    memset(key, 'k', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    NmRequestHeaderOpts opts = { .auth_header = "Bearer %s", .api_key = key };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, 2);
    ASSERT_STR_EQ(hs.hdrs[0].name, "Authorization");
    ASSERT_EQ(strlen(hs.hdrs[0].value), strlen("Bearer ") + strlen(key));
    ASSERT_TRUE(strncmp(hs.hdrs[0].value, "Bearer kkkk", 11) == 0);
    ASSERT_EQ(hs.hdrs[0].secret, 1);
    nm_request_headers_free(&hs);
}

/* More extras than the cap are clamped (a programming error, no
 * allocation); the first NM_EXTRA_HEADERS_MAX pairs survive. */
static void test_headers_extra_cap_clamps(void)
{
    NmRequestHeader extras[NM_EXTRA_HEADERS_MAX + 2];
    for (size_t i = 0; i < NM_EXTRA_HEADERS_MAX + 2; i++) {
        extras[i].name = "x-extra";
        extras[i].value = "v";
        extras[i].secret = 0;
    }
    NmRequestHeaderOpts opts = { .extra = extras,
                                 .n_extra = NM_EXTRA_HEADERS_MAX + 2 };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, NM_EXTRA_HEADERS_MAX + 1); /* extras + UA */
    ASSERT_STR_EQ(hs.hdrs[hs.n - 1].name, "User-Agent");
    nm_request_headers_free(&hs);
}

/* ---------------------------------------------------------------- */
/* The one-shot exchange engine against the scripted pump server     */
/* ---------------------------------------------------------------- */

static NmTsServer *rx_start(const NmTsRound *rs, int n)
{
    NmTsServer *s = nm_ts_start(rs, n);
    if (!s)
        fprintf(stderr, "  FAIL: %s:%d: nm_ts_start\n", __FILE__, __LINE__);
    return s;
}

static int ex_drive(NmTsServer *s, NmExchange *x)
{
    for (;;) {
        NmFetchStatus st = nm_exchange_step(x);
        if (st != NM_FETCH_PENDING)
            return st == NM_FETCH_OK ? 0 : -1;
        NmSource src = nm_exchange_source(x);
        if (src.handle >= 0 && src.flags) {
            if (nm_ts_wait(s, src.handle, src.flags, 5000) == 0)
                return -2;
        } else {
            nm_ts_pump(s);
        }
    }
}

/* Drive with two scripted servers in play (a cross-origin redirect hop):
 * pump both, wait on the first with the client fd. */
static int ex_drive2(NmTsServer *a, NmTsServer *b, NmExchange *x)
{
    for (;;) {
        NmFetchStatus st = nm_exchange_step(x);
        if (st != NM_FETCH_PENDING)
            return st == NM_FETCH_OK ? 0 : -1;
        nm_ts_pump(a);
        nm_ts_pump(b);
        NmSource src = nm_exchange_source(x);
        if (src.handle >= 0 && src.flags) {
            if (nm_ts_wait(a, src.handle, src.flags, 10) < 0)
                return -2;
        }
    }
}

#define RX_REPLY_201                                       \
    "HTTP/1.1 201 Created\r\nContent-Type: text/plain\r\n" \
    "X-Thing: yes\r\nContent-Length: 5\r\n"                \
    "Connection: close\r\n\r\nhello"
#define RX_REPLY_404                                  \
    "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n" \
    "Connection: close\r\n\r\nmiss"
#define RX_REPLY_JSON_NO_CLOSE                              \
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" \
    "Content-Length: 2\r\n\r\n{}"

static void test_exchange_raw_status_body_and_headers(void)
{
    static const NmTsRound rs[] = {
        { .reply = RX_REPLY_201, .close_after_reply = 1 },
        { .reply = RX_REPLY_404, .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/a/b?c=1",
             nm_ts_port(s));

    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .path = NULL,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_status(x), 201);
    const NmStrBuf *b = nm_exchange_body(x);
    ASSERT_NOT_NULL(b);
    ASSERT_EQ(b->len, 5);
    ASSERT_TRUE(strncmp(b->p, "hello", 5) == 0);
    ASSERT_EQ(nm_exchange_body_truncated(x), 0);
    ASSERT_STR_EQ(nm_exchange_header(x, "content-type"), "text/plain");
    ASSERT_STR_EQ(nm_exchange_header(x, "X-THING"), "yes");
    ASSERT_NULL(nm_exchange_header(x, "location"));
    nm_exchange_end(x);

    /* A non-2xx response is an ordinary OK exchange with its status;
     * accepting it is the caller's policy. */
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_status(x), 404);
    b = nm_exchange_body(x);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(strncmp(b->p, "miss", 4) == 0);
    nm_exchange_end(x);

    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_TRUE(strstr(nm_ts_request(s, 0), "GET /a/b?c=1 HTTP/1.1"));
    nm_ts_stop(s);
}

static void test_exchange_body_cap_exact_and_modes(void)
{
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n"
                   "Connection: close\r\n\r\nhello",
          .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/x", nm_ts_port(s));

    /* Exactly the cap: success, not truncated. */
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .body_max = 5,
                          .cap_mode = NM_BODY_CAP_FAIL,
                          .timeout_mode = NM_TIMEOUT_NONE };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_body(x)->len, 5);
    ASSERT_EQ(nm_exchange_body_truncated(x), 0);
    nm_exchange_end(x);

    /* Over the cap in fail mode: BODY_LIMIT error. */
    xo.body_max = 4;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), -1);
    ASSERT_EQ(nm_exchange_error(x), NM_XERR_BODY_LIMIT);
    ASSERT_TRUE(nm_exchange_error_detail(x)[0] != '\0');
    nm_exchange_end(x);

    /* Over the cap in truncate mode: keep the prefix and flag it. */
    xo.cap_mode = NM_BODY_CAP_TRUNCATE;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_body(x)->len, 4);
    ASSERT_TRUE(strncmp(nm_exchange_body(x)->p, "hell", 4) == 0);
    ASSERT_EQ(nm_exchange_body_truncated(x), 1);
    nm_exchange_end(x);

    nm_ts_stop(s);
}

/* Pump the drive until the scripted server has the request, then
 * advance the virtual clock past a budget and step once more. */
static void ex_land_and_expire(NmTsServer *s, NmExchange *x,
                               NmTimeoutMode mode, int timeout_ms)
{
    nm_test_clock_reset();
    for (int i = 0; i < 200 && nm_ts_requests(s) == 0; i++) {
        NmFetchStatus st = nm_exchange_step(x);
        if (st != NM_FETCH_PENDING)
            return;
        NmSource src = nm_exchange_source(x);
        if (src.handle >= 0 && src.flags)
            nm_ts_wait(s, src.handle, src.flags, 20);
        else
            nm_ts_pump(s);
    }
    ASSERT_EQ(nm_ts_requests(s), 1);
    ASSERT_EQ(nm_exchange_step(x), NM_FETCH_PENDING);
    nm_test_clock_advance_ms(timeout_ms + 50);
    ASSERT_EQ(nm_exchange_step(x), NM_FETCH_ERR);
    ASSERT_EQ(nm_exchange_error(x), NM_XERR_TIMEOUT);
    (void)mode;
}

static void test_exchange_timeouts_total_and_idle(void)
{
    static const NmTsRound rs[] = { { .action = NM_TS_STALL } };
    NmTsServer *s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/stall", nm_ts_port(s));

    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_TOTAL,
                          .timeout_ms = 150 };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ex_land_and_expire(s, x, NM_TIMEOUT_TOTAL, 150);
    ASSERT_NOT_NULL(strstr(nm_exchange_error_detail(x),
                           "timed out after 150 ms"));
    nm_exchange_end(x);

    /* Idle mode: the clock is only armed on the wire and expires the
     * same way once the peer goes silent. */
    nm_test_clock_reset();
    xo.timeout_mode = NM_TIMEOUT_IDLE;
    xo.timeout_ms = 150;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ex_land_and_expire(s, x, NM_TIMEOUT_IDLE, 150);
    nm_exchange_end(x);

    nm_ts_stop(s);
}

static void test_exchange_connect_refused_has_detail(void)
{
    static const NmTsRound rs[] = { { .reply = RX_REPLY_JSON_NO_CLOSE } };
    NmTsServer *s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    int port = nm_ts_port(s);
    nm_ts_kill(s); /* close the listener: the next dial is refused */

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/x", port);
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    if (x) {
        ASSERT_EQ(ex_drive(s, x), -1);
        ASSERT_EQ(nm_exchange_error(x), NM_XERR_OTHER);
        ASSERT_TRUE(nm_exchange_error_detail(x)[0] != '\0');
        nm_exchange_end(x);
    } else {
        ASSERT_TRUE(err[0] != '\0');
    }
    nm_ts_stop(s);
}

static void test_exchange_pooled_versus_fresh(void)
{
    static const NmTsRound rs[] = { { .reply = RX_REPLY_JSON_NO_CLOSE } };
    NmConfig *cfg = nm_config_store();

    /* pooled = 1: two exchanges ride one connection. */
    nm_config_runtime_set(cfg, NM_CFG_KEY_KEEPALIVE, "on");
    NmTsServer *s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/models",
             nm_ts_port(s));
    for (int i = 0; i < 2; i++) {
        NmExchangeOpts xo = { .method = "GET",
                              .base_url = url,
                              .pooled = 1,
                              .timeout_mode = NM_TIMEOUT_NONE };
        char err[NM_ERR_DETAIL_MAX];
        NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
        ASSERT_NOT_NULL(x);
        ASSERT_EQ(ex_drive(s, x), 0);
        nm_exchange_end(x);
    }
    ASSERT_EQ(nm_ts_accepts(s), 1);
    ASSERT_EQ(nm_ts_requests(s), 2);
    nm_connection_pool_flush();
    nm_ts_stop(s);

    /* pooled = 0: every exchange dials fresh and closes. */
    s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/models",
             nm_ts_port(s));
    for (int i = 0; i < 2; i++) {
        NmExchangeOpts xo = { .method = "GET",
                              .base_url = url,
                              .pooled = 0,
                              .timeout_mode = NM_TIMEOUT_NONE };
        char err[NM_ERR_DETAIL_MAX];
        NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
        ASSERT_NOT_NULL(x);
        ASSERT_EQ(ex_drive(s, x), 0);
        nm_exchange_end(x);
    }
    ASSERT_EQ(nm_ts_accepts(s), 2);
    ASSERT_EQ(nm_ts_requests(s), 2);
    nm_ts_stop(s);
    nm_config_runtime_set(cfg, NM_CFG_KEY_KEEPALIVE, "off");
}

/* Redirect following is the engine's opt-in GET/HEAD policy: relative
 * Location resolution, final_url, and the hop's body is never read. */
static void test_redirect_follow_and_final_url(void)
{
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 302 Found\r\nLocation: /final?x=1\r\n"
                   "Content-Length: 4\r\nConnection: close\r\n\r\njunk",
          .close_after_reply = 1 },
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n"
                   "Connection: close\r\n\r\nfinal",
          .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(s));
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE,
                          .max_redirects = 2 };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_status(x), 200);
    const NmStrBuf *b = nm_exchange_body(x);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(strncmp(b->p, "final", 5) == 0);
    char want[160];
    snprintf(want, sizeof(want), "http://127.0.0.1:%d/final?x=1",
             nm_ts_port(s));
    ASSERT_STR_EQ(nm_exchange_final_url(x), want);
    nm_exchange_end(x);

    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_NOT_NULL(strstr(nm_ts_request(s, 0), "GET /start HTTP/1.1"));
    ASSERT_NOT_NULL(
        strstr(nm_ts_request(s, 1), "GET /final?x=1 HTTP/1.1"));
    nm_ts_stop(s);
}

/* max_redirects = 0 leaves a 3xx as an ordinary response; a 3xx with no
 * Location is an ordinary response even when redirects are enabled. */
static void test_redirect_off_and_missing_location(void)
{
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\n"
                   "Content-Length: 4\r\nConnection: close\r\n\r\njunk",
          .close_after_reply = 1 },
        { .reply = "HTTP/1.1 302 Found\r\nContent-Length: 4\r\n"
                   "Connection: close\r\n\r\nbody",
          .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(s));
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_status(x), 302);
    ASSERT_TRUE(strncmp(nm_exchange_body(x)->p, "junk", 4) == 0);
    ASSERT_STR_EQ(nm_exchange_final_url(x), url);
    nm_exchange_end(x);

    xo.max_redirects = 2;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    ASSERT_EQ(nm_exchange_status(x), 302);
    ASSERT_TRUE(strncmp(nm_exchange_body(x)->p, "body", 4) == 0);
    nm_exchange_end(x);
    ASSERT_EQ(nm_ts_requests(s), 2);
    nm_ts_stop(s);
}

static void test_redirect_hop_limit_and_bad_location(void)
{
    static const NmTsRound rs[] = {
        { .reply = "HTTP/1.1 302 Found\r\nLocation: /loop\r\n"
                   "Content-Length: 0\r\nConnection: close\r\n\r\n",
          .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(s));
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE,
                          .max_redirects = 1 };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), -1);
    ASSERT_EQ(nm_exchange_error(x), NM_XERR_TOO_MANY_REDIRECTS);
    ASSERT_STR_EQ(nm_exchange_error_detail(x),
                  "too many redirects (limit 1)");
    nm_exchange_end(x);
    nm_ts_stop(s);

    /* A Location the URL resolver refuses is a named bad redirect. */
    static const NmTsRound bad[] = {
        { .reply = "HTTP/1.1 302 Found\r\nLocation: http://u:p@h/x\r\n"
                   "Content-Length: 0\r\nConnection: close\r\n\r\n",
          .close_after_reply = 1 },
    };
    NmTsServer *s2 = rx_start(bad, 1);
    ASSERT_NOT_NULL(s2);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(s2));
    xo.base_url = url;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s2, x), -1);
    ASSERT_EQ(nm_exchange_error(x), NM_XERR_BAD_REDIRECT);
    ASSERT_NOT_NULL(strstr(nm_exchange_error_detail(x),
                           "invalid redirect location: http://u:p@h/x"));
    nm_exchange_end(x);
    nm_ts_stop(s2);
}

static void test_redirect_requires_get_or_head(void)
{
    NmExchangeOpts xo = { .method = "POST",
                          .base_url = "http://127.0.0.1:1/x",
                          .body = "x",
                          .body_len = 1,
                          .max_redirects = 1 };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NULL(x);
    ASSERT_NOT_NULL(strstr(err, "redirects require GET or HEAD"));
    xo.method = "GET";
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NULL(x);
    ASSERT_NOT_NULL(strstr(err, "redirects require GET or HEAD"));
}

/* Cross-origin hops drop headers marked secret; a same-origin hop keeps
 * the whole set. */
static void test_redirect_secret_header_scope(void)
{
    static const NmTsRound ok[] = {
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                   "Connection: close\r\n\r\nok",
          .close_after_reply = 1 },
    };
    NmTsServer *dst = rx_start(ok, 1);
    ASSERT_NOT_NULL(dst);
    char loc[160];
    snprintf(loc, sizeof(loc),
             "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%d/x\r\n"
             "Content-Length: 0\r\nConnection: close\r\n\r\n",
             nm_ts_port(dst));
    char *reply = strdup(loc);
    ASSERT_NOT_NULL(reply);
    const NmTsRound redir[] = {
        { .reply = reply, .close_after_reply = 1 },
    };
    NmTsServer *src = rx_start(redir, 1);
    ASSERT_NOT_NULL(src);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(src));

    NmRequestHeader hdrs[2] = {
        { .name = "Authorization", .value = "Bearer secret", .secret = 1 },
        { .name = "X-Keep", .value = "yes", .secret = 0 },
    };
    NmExchangeOpts xo = { .method = "GET",
                          .base_url = url,
                          .headers = hdrs,
                          .n_headers = 2,
                          .pooled = 0,
                          .timeout_mode = NM_TIMEOUT_NONE,
                          .max_redirects = 1 };
    char err[NM_ERR_DETAIL_MAX];
    NmExchange *x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive2(src, dst, x), 0);
    nm_exchange_end(x);
    const char *rq = nm_ts_request(dst, 0);
    ASSERT_NOT_NULL(rq);
    ASSERT_NULL(strstr(rq, "Authorization:"));
    ASSERT_NOT_NULL(strstr(rq, "X-Keep: yes"));
    nm_ts_stop(src);
    nm_ts_stop(dst);
    free(reply);

    /* Same origin: both headers ride the second hop. */
    static const NmTsRound same[] = {
        { .reply = "HTTP/1.1 302 Found\r\nLocation: /next\r\n"
                   "Content-Length: 0\r\nConnection: close\r\n\r\n",
          .close_after_reply = 1 },
        { .reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                   "Connection: close\r\n\r\nok",
          .close_after_reply = 1 },
    };
    NmTsServer *s = rx_start(same, 2);
    ASSERT_NOT_NULL(s);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/start",
             nm_ts_port(s));
    xo.base_url = url;
    x = nm_exchange_begin(&xo, err, sizeof(err));
    ASSERT_NOT_NULL(x);
    ASSERT_EQ(ex_drive(s, x), 0);
    nm_exchange_end(x);
    rq = nm_ts_request(s, 1);
    ASSERT_NOT_NULL(rq);
    ASSERT_NOT_NULL(strstr(rq, "Authorization: Bearer secret"));
    ASSERT_NOT_NULL(strstr(rq, "X-Keep: yes"));
    nm_ts_stop(s);
}

TEST_KEEPALIVE_PIN_CHECK();

int main(void)
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); /* writes to closed sockets: EPIPE, not a signal */
#endif
    if (test_wsa_init() != 0) {
        fprintf(stderr, "  FAIL: WSAStartup\n");
        return 1;
    }
    NmConfig *cfg = nm_config_new();
    if (!cfg) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    nm_config_set_store(cfg);
    test_net_pin_keepalive_off(cfg);

    printf("test_request:\n");
    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_headers_order_and_defaults);
    RUN_TEST(test_headers_custom_ua_and_optional_parts);
    RUN_TEST(test_headers_auth_is_exact_length);
    RUN_TEST(test_headers_extra_cap_clamps);
    RUN_TEST(test_exchange_raw_status_body_and_headers);
    RUN_TEST(test_exchange_body_cap_exact_and_modes);
    RUN_TEST(test_exchange_timeouts_total_and_idle);
    RUN_TEST(test_exchange_connect_refused_has_detail);
    RUN_TEST(test_exchange_pooled_versus_fresh);
    RUN_TEST(test_redirect_follow_and_final_url);
    RUN_TEST(test_redirect_off_and_missing_location);
    RUN_TEST(test_redirect_hop_limit_and_bad_location);
    RUN_TEST(test_redirect_requires_get_or_head);
    RUN_TEST(test_redirect_secret_header_scope);
    nm_connection_pool_flush();
    nm_config_free(cfg);
    TEST_SUMMARY();
}
