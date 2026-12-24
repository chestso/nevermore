/* test_webfetch.c - the web_fetch tool against canned loopback servers.
 *
 * Driven on the generic process runner (begin/step/source/end), like
 * test_web_search: the hidden worker runs the bounded GET and the pump
 * services its socket alongside the worker's response pipe. Covers the
 * one-argument schema and rendered timeout, request shaping, HTML and
 * text decoding, content-type refusal, redirects (relative resolution
 * and the hop cap), non-2xx reporting, truncation (output and raw body
 * caps), the empty body, argument validation, and both timeout paths.
 * No real network.
 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <signal.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conf.h"
#include "fake_clock.h" /* this binary IS the clock (see fake_clock.h) */
#include "net_server.h" /* the scripted pump: no thread, no timer */
#include "tools.h"
#include "transport.h" /* NM_INTEREST_* */

#include "test_helpers.h"
#include "test_net_helpers.h"
#include "test_keepalive_pin.h"

static NmConfig *g_cfg;

static void wf_set_timeout(int ms)
{
    char v[32];
    snprintf(v, sizeof(v), "%d", ms);
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_WEB_FETCH_TIMEOUT, v);
}

static void wf_clear_timeout(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_WEB_FETCH_TIMEOUT);
}

static void wf_set_allow_private(int on)
{
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_WEB_FETCH_ALLOW_PRIVATE,
                          on ? "on" : "off");
}

static void wf_clear_allow_private(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_WEB_FETCH_ALLOW_PRIVATE);
}

static void wf_set_max_output(int n)
{
    char v[32];
    snprintf(v, sizeof(v), "%d", n);
    nm_config_runtime_set(g_cfg, NM_CFG_KEY_WEB_FETCH_MAX_OUTPUT, v);
}

static void wf_clear_max_output(void)
{
    nm_config_runtime_clear(g_cfg, NM_CFG_KEY_WEB_FETCH_MAX_OUTPUT);
}

static char *base_for(int port, char *buf, size_t cap)
{
    snprintf(buf, cap, "http://127.0.0.1:%d", port);
    return buf;
}

static NmTsServer *wf_start(const NmTsRound *rs, int n)
{
    NmTsServer *s = nm_ts_start(rs, n);
    if (!s)
        fprintf(stderr, "  FAIL: %s:%d: nm_ts_start\n", __FILE__, __LINE__);
    return s;
}

/* The drive: begin, step, THE wait (worker pipe + server fds in one
 * poll), end — the same shape test_web_search uses. */
static NmToolResult wf_drive(NmTsServer *s, NmToolset *ts, const char *args)
{
    const NmTool *t = nm_toolset_find(ts, "web_fetch");
    NmToolExec *e = t->begin(t, args, NULL);
    NmToolResult out = { 0 };
    if (!e) {
        out.status = NM_TOOL_ERR;
        return out;
    }
    for (;;) {
        NmToolStatus st = t->step(e, &out);
        if (st != NM_TOOL_RUNNING)
            break;
        NmSource src = { -1, 0, NM_SRC_FD };
        if (t->source(e, &src) && src.handle >= 0 && src.flags) {
            if (nm_ts_wait(s, src.handle, src.flags, 5000) == 0)
                fprintf(stderr,
                        "  (web_fetch drive stalled: neither end moved"
                        " for 5 s)\n");
            continue;
        }
        nm_ts_pump(s);
    }
    t->end(e);
    return out;
}

/* One full HTTP/1.1 response with a byte-exact body; ctype NULL omits
 * the Content-Type header (the sniff path). */
static void set_reply(char *buf, size_t cap, int status, const char *reason,
                      const char *ctype, const char *body)
{
    if (ctype)
        snprintf(buf, cap,
                 "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                 "Connection: close\r\n\r\n%s",
                 status, reason, ctype, strlen(body), body);
    else
        snprintf(buf, cap,
                 "HTTP/1.1 %d %s\r\nContent-Length: %zu\r\n"
                 "Connection: close\r\n\r\n%s",
                 status, reason, strlen(body), body);
}

/* ---------------------------------------------------------------- */
/* Tests                                                             */
/* ---------------------------------------------------------------- */

static void test_web_fetch_schema_and_render(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "web_fetch");
    ASSERT_NOT_NULL(t);
    ASSERT_STR_EQ(t->name, "web_fetch");
    ASSERT_NOT_NULL(t->params_schema);
    ASSERT_NOT_NULL(strstr(t->params_schema, "\"url\""));
    ASSERT_NULL(strstr(t->params_schema, "\"prompt\""));
    ASSERT_NULL(strstr(t->params_schema, "\"max_length\""));
    ASSERT_NOT_NULL(strstr(t->params_schema, "\"required\":[\"url\"]"));
    ASSERT_NOT_NULL(strstr(t->description, "HTTP(S) URL"));
    ASSERT_NOT_NULL(t->begin);
    ASSERT_NOT_NULL(t->step);
    ASSERT_NOT_NULL(t->source);
    ASSERT_NOT_NULL(t->wait_ms);
    ASSERT_NOT_NULL(t->end);
    ASSERT_NOT_NULL(t->timeout_ms);
    ASSERT_EQ(t->timeout_ms(), NM_WEBFETCH_DEFAULT_TIMEOUT_MS);

    wf_clear_timeout();
    NmToolWire w = { 0 };
    t->render(t, &w);
    ASSERT_NOT_NULL(strstr(w.description, "30000 ms (30 s)"));
    ASSERT_NOT_NULL(strstr(w.description, "cannot be set per call"));
    ASSERT_NOT_NULL(strstr(w.description, "Output cap: 30000 bytes"));

    wf_set_timeout(2500);
    NmToolWire w2 = { 0 };
    t->render(t, &w2);
    ASSERT_NOT_NULL(strstr(w2.description, "2500 ms"));
    wf_clear_timeout();
    nm_toolset_free(ts);
}

static void test_web_fetch_timeout_resolves_from_store(void)
{
    wf_clear_timeout();
    ASSERT_EQ(nm_tool_web_fetch_timeout_ms(),
              NM_WEBFETCH_DEFAULT_TIMEOUT_MS);
    wf_set_timeout(2500);
    ASSERT_EQ(nm_tool_web_fetch_timeout_ms(), 2500);
    wf_clear_timeout();
    ASSERT_EQ(nm_tool_web_fetch_timeout_ms(),
              NM_WEBFETCH_DEFAULT_TIMEOUT_MS);
}

static void test_web_fetch_allow_private_resolves_from_store(void)
{
    wf_clear_allow_private();
    int off = nm_tool_web_fetch_allow_private();
    wf_set_allow_private(1);
    int on = nm_tool_web_fetch_allow_private();
    ASSERT_EQ(off, 0);
    ASSERT_EQ(on, 1);
}

static void test_web_fetch_max_output_resolves_from_store(void)
{
    wf_clear_max_output();
    ASSERT_EQ(nm_tool_web_fetch_max_output(), (size_t)NM_TOOL_MAX_OUTPUT);
    wf_set_max_output(1000);
    ASSERT_EQ(nm_tool_web_fetch_max_output(), 1000u);
    wf_set_max_output(900000);
    ASSERT_EQ(nm_tool_web_fetch_max_output(),
              (size_t)NM_WEBFETCH_MAX_OUTPUT_CEILING);
    wf_clear_max_output();
    ASSERT_EQ(nm_tool_web_fetch_max_output(), (size_t)NM_TOOL_MAX_OUTPUT);
}

static void test_web_fetch_max_output_small(void)
{
    char resp[8192];
    char body[4096];
    memset(body, 'y', sizeof(body) - 1);
    body[sizeof(body) - 1] = '\0';
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/big\"}", base);

    wf_set_max_output(512);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_clear_max_output();

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output,
                           "(Content truncated. Fetch a more specific URL "
                           "or section for the full text.)"));
    ASSERT_TRUE(strlen(r.output) < 600);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_max_output_large(void)
{
    static char resp[64 * 1024];
    static char body[40000];
    memset(body, 'z', sizeof(body) - 1);
    body[sizeof(body) - 1] = '\0';
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/huge\"}", base);

    wf_set_max_output(60000);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_clear_max_output();

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NULL(strstr(r.output, "Content truncated"));
    const char *z = strchr(r.output, 'z');
    ASSERT_NOT_NULL(z);
    ASSERT_EQ(strlen(z), sizeof(body) - 1);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_refuses_loopback_by_default(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "should not run");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/local\"}", base);

    wf_set_allow_private(0);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_set_allow_private(1);
    int requests = nm_ts_requests(s);

    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "non-public address refused"));
    ASSERT_EQ(requests, 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_args_validation(void)
{
    NmToolset *ts = nm_toolset_new_defaults();

    NmToolResult r = nm_toolset_execute(ts, "web_fetch", "{}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "missing url"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch", "{\"url\":\"file:///etc/passwd\"}",
                           NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "invalid URL"));
    ASSERT_NOT_NULL(strstr(r.output,
                           "(only http:// and https:// URLs are supported)"));
    ASSERT_NULL(strstr(r.output, "use an absolute"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch",
                           "{\"url\":\"ftp://example.com/x\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "invalid URL"));
    ASSERT_NOT_NULL(strstr(r.output,
                           "(only http:// and https:// URLs are supported)"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch", "{\"url\":\"example.com\"}",
                           NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "invalid URL"));
    ASSERT_NOT_NULL(strstr(r.output, "use an absolute"));
    ASSERT_NULL(strstr(r.output, "only http://"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch",
                           "{\"url\":\"mailto:someone@example.com\"}", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "invalid URL"));
    ASSERT_NOT_NULL(strstr(r.output, "use an absolute"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch", "{\"url\":\"http://x/a b\"}",
                           NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "invalid URL"));
    ASSERT_NULL(strstr(r.output, "use an absolute"));
    ASSERT_NULL(strstr(r.output, "only http://"));
    nm_tool_result_free(&r);

    r = nm_toolset_execute(ts, "web_fetch", "[]", NULL);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "JSON object"));
    nm_tool_result_free(&r);

    nm_toolset_free(ts);
}

static void test_web_fetch_html_happy_path(void)
{
    char resp[2048];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=utf-8",
              "<html><body><h1>Hello</h1><p>World "
              "<a href=\"/docs/x\">link</a> &amp; more</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[256];
    snprintf(args, sizeof(args),
             "{\"url\":\"%s/docs/page?q=1\",\"prompt\":\"ignored\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(r.output);
    char head[160];
    snprintf(head, sizeof(head),
             "Fetched %s/docs/page?q=1 (HTTP 200 OK, text/html)\n"
             "Output:\nExternal web content follows.",
             base);
    ASSERT_TRUE(strncmp(r.output, head, strlen(head)) == 0);
    ASSERT_NOT_NULL(strstr(r.output, "# Hello"));
    ASSERT_NOT_NULL(strstr(r.output, "World [link]("));
    ASSERT_NOT_NULL(strstr(r.output, "/docs/x) & more"));
    const char *req = nm_ts_request(s, 0);
    ASSERT_NOT_NULL(req);
    ASSERT_NOT_NULL(strstr(req, "GET /docs/page?q=1 HTTP/1.1"));
    ASSERT_NOT_NULL(strstr(req, "User-Agent: nevermore/"));
    ASSERT_NOT_NULL(strstr(req, "Accept: text/html"));
    ASSERT_NULL(strstr(req, "Cookie:"));
    ASSERT_NULL(strstr(req, "Authorization:"));

    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_plain_and_json_passthrough(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain",
              "hello\nworld <not html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/t.txt\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "hello\nworld <not html>"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    set_reply(resp, sizeof(resp), 200, "OK", "application/json",
              "{\"a\":1}");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/data\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "(HTTP 200 OK, application/json)"));
    ASSERT_NOT_NULL(strstr(r2.output, "{\"a\":1}"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);
}

/* Charset normalization: latin-1 HTML decodes to UTF-8, meta wins when
 * the header has no charset, BOM strips, invalid UTF-8 becomes U+FFFD,
 * and a UTF-16LE body with no Content-Type is still text. */
static void test_web_fetch_charset_decode(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK",
              "Text/HTML; Charset=\"ISO-8859-1\"",
              "<p>caf\xE9 &amp; th\xE9</p>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/latin1\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, text/html)"));
    ASSERT_NOT_NULL(strstr(r.output, "caf\xC3\xA9 & th\xC3\xA9"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* No charset header: the HTML meta declaration decides. */
    static const char meta_body[] =
        "<meta charset=\"windows-1252\"><p>caf\xE9 \x80</p>";
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", meta_body);
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/meta\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "caf\xC3\xA9 \xE2\x82\xAC"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);

    /* Plain text: latin-1 decodes too, and a UTF-8 BOM is stripped. */
    set_reply(resp, sizeof(resp), 200, "OK",
              "text/plain; charset=iso-8859-1", "caf\xE9");
    const NmTsRound rs3[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s3 = wf_start(rs3, 1);
    ASSERT_NOT_NULL(s3);
    base_for(nm_ts_port(s3), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/plain\"}", base);
    NmToolset *ts3 = nm_toolset_new_defaults();
    NmToolResult r3 = wf_drive(s3, ts3, args);
    ASSERT_EQ(r3.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r3.output, "caf\xC3\xA9"));
    nm_tool_result_free(&r3);
    nm_toolset_free(ts3);
    nm_ts_stop(s3);

    set_reply(resp, sizeof(resp), 200, "OK", "text/plain",
              "\xEF\xBB\xBFhello");
    const NmTsRound rs4[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s4 = wf_start(rs4, 1);
    ASSERT_NOT_NULL(s4);
    base_for(nm_ts_port(s4), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/bom\"}", base);
    NmToolset *ts4 = nm_toolset_new_defaults();
    NmToolResult r4 = wf_drive(s4, ts4, args);
    ASSERT_EQ(r4.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r4.output, "\n\nhello"));
    ASSERT_NULL(strstr(r4.output, "\xEF\xBB\xBF"));
    nm_tool_result_free(&r4);
    nm_toolset_free(ts4);
    nm_ts_stop(s4);

    /* Invalid UTF-8 becomes U+FFFD rather than riding out raw. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "a\xFF"
                                                           "b");
    const NmTsRound rs5[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s5 = wf_start(rs5, 1);
    ASSERT_NOT_NULL(s5);
    base_for(nm_ts_port(s5), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/bad\"}", base);
    NmToolset *ts5 = nm_toolset_new_defaults();
    NmToolResult r5 = wf_drive(s5, ts5, args);
    ASSERT_EQ(r5.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r5.output, "a\xEF\xBF\xBD"
                                      "b"));
    nm_tool_result_free(&r5);
    nm_toolset_free(ts5);
    nm_ts_stop(s5);

    /* UTF-16LE with BOM and no Content-Type: the BOM says text, so the
     * NUL bytes are not misread as binary. */
    {
        const char body[] = "\xFF\xFEh\0i\0";
        char head[256];
        int hl = snprintf(head, sizeof(head),
                          "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                          "Connection: close\r\n\r\n",
                          sizeof(body) - 1);
        char *reply = malloc((size_t)hl + sizeof(body) - 1);
        ASSERT_NOT_NULL(reply);
        memcpy(reply, head, (size_t)hl);
        memcpy(reply + hl, body, sizeof(body) - 1);
        size_t rlen = (size_t)hl + sizeof(body) - 1;
        const NmTsRound rs6[] = { { .reply = reply,
                                    .reply_len = rlen,
                                    .close_after_reply = 1 } };
        NmTsServer *s6 = wf_start(rs6, 1);
        ASSERT_NOT_NULL(s6);
        base_for(nm_ts_port(s6), base, sizeof(base));
        snprintf(args, sizeof(args), "{\"url\":\"%s/u16\"}", base);
        NmToolset *ts6 = nm_toolset_new_defaults();
        NmToolResult r6 = wf_drive(s6, ts6, args);
        ASSERT_EQ(r6.status, NM_TOOL_OK);
        ASSERT_NOT_NULL(strstr(r6.output, "hi"));
        nm_tool_result_free(&r6);
        nm_toolset_free(ts6);
        nm_ts_stop(s6);
        free(reply);
    }
}

/* An unsupported charset declaration (EUC-JP here: the decoder speaks
 * UTF-8/16, Shift_JIS, windows-1252 and the single-byte tables)
 * is named in a note ABOVE the untrusted-content notice instead of
 * silently UTF-8-sanitizing the body into mojibake. A body that is
 * already ASCII, or a supported label, earns no note. */
static void test_web_fetch_unsupported_charset_note(void)
{
    char resp[1024];
    /* EUC-JP meta + the two EUC-JP bytes for "あ" (0xA4 0xA2). */
    static const char eucjp_body[] =
        "<html><head><meta http-equiv=\"content-type\" "
        "content=\"text/html;charset=EUC-JP\"></head>"
        "<body><p>\xA4\xA2</p></body></html>";
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", eucjp_body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/eucjp\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    /* The output: status line, Output:, the note, then the notice. */
    const char *out = strstr(r.output, "Output:\nNote: the page declares "
                                       "charset euc-jp, which is not "
                                       "supported; decoded as UTF-8");
    ASSERT_NOT_NULL(out);
    const char *note = out + strlen("Output:\n");
    ASSERT_TRUE(strncmp(note, "Note:", 5) == 0);
    const char *notice = strstr(note, "External web content follows.");
    ASSERT_NOT_NULL(notice);
    ASSERT_TRUE(notice > note);
    /* The garbled text still rides through as valid UTF-8. */
    ASSERT_NOT_NULL(strstr(notice, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* Same label, pure ASCII body: nothing was lost, so no note. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=euc-jp",
              "<p>ascii only</p>");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/ascii\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NULL(strstr(r2.output, "Note: the page declares"));
    ASSERT_TRUE(strncmp(strstr(r2.output, "Output:\n") + 8,
                        "External web content follows.",
                        strlen("External web content follows.")) == 0);
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);

    /* A supported label gets no note either. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=utf-8",
              "<p>caf\xC3\xA9</p>");
    const NmTsRound rs3[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s3 = wf_start(rs3, 1);
    ASSERT_NOT_NULL(s3);
    base_for(nm_ts_port(s3), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/utf8\"}", base);
    NmToolset *ts3 = nm_toolset_new_defaults();
    NmToolResult r3 = wf_drive(s3, ts3, args);
    ASSERT_EQ(r3.status, NM_TOOL_OK);
    ASSERT_NULL(strstr(r3.output, "Note: the page declares"));
    ASSERT_NOT_NULL(strstr(r3.output, "caf\xC3\xA9"));
    nm_tool_result_free(&r3);
    nm_toolset_free(ts3);
    nm_ts_stop(s3);

    /* Unsupported label with an EMPTY body: the empty product marker,
     * never a note with nothing under it. */
    set_reply(resp, sizeof(resp), 204, "No Content", "text/html; charset=euc-jp",
              "");
    const NmTsRound rs4[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s4 = wf_start(rs4, 1);
    ASSERT_NOT_NULL(s4);
    base_for(nm_ts_port(s4), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/empty\"}", base);
    NmToolset *ts4 = nm_toolset_new_defaults();
    NmToolResult r4 = wf_drive(s4, ts4, args);
    ASSERT_EQ(r4.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r4.output, "Output: (empty)"));
    ASSERT_NULL(strstr(r4.output, "Note: the page declares"));
    nm_tool_result_free(&r4);
    nm_toolset_free(ts4);
    nm_ts_stop(s4);
}

/* Shift_JIS is decoded, not just announced: the same page shape that
 * used to come back as U+FFFD mojibake now reads あ, with no note. */
static void test_web_fetch_shift_jis_decodes(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<html><head><meta http-equiv=\"content-type\" "
              "content=\"text/html;charset=Shift_JIS\"></head>"
              "<body><p>\x82\xA0</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/sjis\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "\xE3\x81\x82")); /* あ */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* An XML body's charset can come from its own declaration when the HTTP
 * header does not name one (application/xml passes through verbatim,
 * decoded). */
static void test_web_fetch_xml_declaration_charset(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "application/xml",
              "<?xml version=\"1.0\" encoding=\"ISO-8859-2\"?>"
              "<x>caf\xE9 \xA1</x>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/feed.xml\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, application/xml)"));
    ASSERT_NOT_NULL(strstr(r.output, "caf\xC3\xA9 \xC4\x84"));
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* A page whose whole visible text sat inside dropped landmark markup
 * converts to almost nothing on the first pass; the tool retries once
 * with landmarks kept and returns that product (instead of a bare
 * heading). A page with real body content is untouched: the landmarks
 * stay dropped. */
static void test_web_fetch_landmark_retry(void)
{
    char resp[2048];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<header><h1>Site</h1></header>"
              "<aside id=\"featured\"><h2>Other resources</h2>"
              "<table><tr><td>Protocol</td><td>Location</td></tr></table>"
              "</aside>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/aside\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "# Site"));
    ASSERT_NOT_NULL(strstr(r.output, "## Other resources"));
    ASSERT_NOT_NULL(strstr(r.output, "Protocol"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* Real body content: the aside stays dropped (no retry). */
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<aside>Sidebar</aside><main><p>Article text, long enough to "
              "clear the retry threshold comfortably: this paragraph is the "
              "page's content and runs on for a while so the converter "
              "product is well past two hundred and fifty-six bytes.</p>"
              "</main>");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/article\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "Article text"));
    ASSERT_NULL(strstr(r2.output, "Sidebar"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);
}

/* Missing Content-Type: a NUL in the head says binary, clean text is
 * taken as text. */
static void test_web_fetch_missing_content_type(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", NULL, "plain mystery");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK)\n"));
    ASSERT_NOT_NULL(strstr(r.output, "plain mystery"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    char resp2[512];
    snprintf(resp2, sizeof(resp2),
             "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
             "Connection: close\r\n\r\n",
             (size_t)3);
    size_t off = strlen(resp2);
    memcpy(resp2 + off, "a\0b", 3);
    off += 3;
    resp2[off] = '\0';
    const NmTsRound rs2[] = { { .reply = resp2,
                                .reply_len = off,
                                .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/bin\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r2.output, "unsupported content type"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);
}

static void test_web_fetch_unsupported_content_type(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "image/png", "PNGDATA");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/p.png\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "unsupported content type: image/png"));
    ASSERT_NULL(strstr(r.output, "PNGDATA"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_follows_relative_redirect(void)
{
    char r302[512], r200[1024];
    set_reply(r302, sizeof(r302), 302, "Found", "text/plain", "");
    /* Replace the empty body reply with one carrying a relative Location. */
    snprintf(r302, sizeof(r302),
             "HTTP/1.1 302 Found\r\nLocation: sub/next\r\n"
             "Content-Length: 0\r\nConnection: close\r\n\r\n");
    set_reply(r200, sizeof(r200), 200, "OK", "text/html",
              "<p>landed</p>");
    const NmTsRound rs[] = { { .reply = r302, .close_after_reply = 1 },
                             { .reply = r200, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[256];
    snprintf(args, sizeof(args), "{\"url\":\"%s/dir/start\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_NOT_NULL(strstr(nm_ts_request(s, 0), "GET /dir/start HTTP/1.1"));
    ASSERT_NOT_NULL(strstr(nm_ts_request(s, 1), "GET /dir/sub/next HTTP/1.1"));
    char head[160];
    snprintf(head, sizeof(head),
             "Fetched %s/dir/sub/next (HTTP 200 OK, text/html)",
             base);
    ASSERT_NOT_NULL(strstr(r.output, head));
    ASSERT_NOT_NULL(strstr(r.output, "landed"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_redirect_cap(void)
{
    char r302[256];
    snprintf(r302, sizeof(r302),
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\n"
             "Content-Length: 0\r\nConnection: close\r\n\r\n");
    NmTsRound rs[6] = { 0 };
    for (int i = 0; i < 6; i++) {
        rs[i].reply = r302;
        rs[i].close_after_reply = 1;
    }
    NmTsServer *s = wf_start(rs, 6);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/start\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "too many redirects (limit 5)"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_http_error_reports_body(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 404, "Not Found", "text/html",
              "<p>gone</p>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/missing\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 404 Not Found, text/html)"));
    ASSERT_NOT_NULL(strstr(r.output, "gone"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* A non-2xx with an empty body: still NM_TOOL_ERR, the status line
 * carries the code and media type, and the structural (empty) marker
 * stands in for the body. */
static void test_web_fetch_empty_error_body(void)
{
    char resp[256];
    set_reply(resp, sizeof(resp), 500, "Internal Server Error", "text/html",
              "");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/boom\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 500 Internal Server Error, "
                                     "text/html)"));
    ASSERT_NOT_NULL(strstr(r.output, "(empty)"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* A status code outside the canonical table keeps the bare number: the
 * reason phrase is never invented from the wire text. */
static void test_web_fetch_unknown_status_has_no_reason(void)
{
    char resp[256];
    set_reply(resp, sizeof(resp), 599, "Custom", "text/html", "<p>odd</p>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/odd\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 599, text/html)"));
    ASSERT_NULL(strstr(r.output, "599 Custom"));
    ASSERT_NOT_NULL(strstr(r.output, "odd"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_empty_body(void)
{
    char resp[256];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", "");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/empty\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(empty)"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

static void test_web_fetch_output_truncation(void)
{
    static char resp[64 * 1024];
    static char body[40000];
    memset(body, 'x', sizeof(body) - 1);
    body[sizeof(body) - 1] = '\0';
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/big\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output,
                           "(Content truncated. Fetch a more specific URL "
                           "or section for the full text.)"));
    ASSERT_NULL(strstr(r.output, "bytes omitted"));
    ASSERT_TRUE(strlen(r.output) < 30500);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The raw body cap: a body over 2 MiB is cut while reading; the cut
 * lands inside an HTML comment, so the converter sees an unclosed
 * comment and the TAIL after it never exists. The truncation footer
 * says the output was cut. */
static void test_web_fetch_body_cap_truncates(void)
{
    const size_t pad = 2u * 1024u * 1024u;
    const char *head = "<p>HEAD</p><!--";
    const char *tail = "--><p>TAIL</p>";
    size_t body_len = strlen(head) + pad + strlen(tail);
    size_t cap = body_len + 256;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(
        resp, cap,
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
        body_len, head);
    memset(resp + off, 'x', pad);
    off += pad;
    memcpy(resp + off, tail, strlen(tail));
    off += strlen(tail);
    resp[off] = '\0';

    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/huge\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "HEAD"));
    ASSERT_NULL(strstr(r.output, "TAIL"));
    ASSERT_NOT_NULL(strstr(r.output, "Content truncated."));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

/* A response head over the old 4 KiB scratch (CSP-heavy sites) must
 * succeed: the head buffer grows with the response. */
static void test_web_fetch_large_response_head_succeeds(void)
{
    size_t cap = 40000;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(resp, cap, "HTTP/1.1 200 OK\r\n");
    for (int i = 0; i < 300; i++)
        off += (size_t)snprintf(
            resp + off, cap - off,
            "X-Pad-%03d: 0123456789012345678901234567890123456789\r\n", i);
    snprintf(resp + off, cap - off,
             "Content-Type: text/plain\r\nContent-Length: 2\r\n"
             "Connection: close\r\n\r\nOK");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/big-head\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "OK"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

/* A large head on a redirect hop must not poison the next hop: the
 * head length resets (capacity is reused). */
static void test_web_fetch_redirect_resets_head_buffer(void)
{
    size_t cap = 24000;
    char *r302 = malloc(cap);
    ASSERT_NOT_NULL(r302);
    size_t off = (size_t)snprintf(r302, cap,
                                  "HTTP/1.1 302 Found\r\nLocation: /next\r\n");
    for (int i = 0; i < 160; i++)
        off += (size_t)snprintf(
            r302 + off, cap - off,
            "X-Pad-%03d: 0123456789012345678901234567890123456789\r\n", i);
    snprintf(r302 + off, cap - off,
             "Content-Length: 0\r\nConnection: close\r\n\r\n");

    char r200[512];
    set_reply(r200, sizeof(r200), 200, "OK", "text/plain", "landed");
    const NmTsRound rs[] = { { .reply = r302, .close_after_reply = 1 },
                             { .reply = r200, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/dir/start\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_EQ(nm_ts_requests(s), 2);
    ASSERT_NOT_NULL(strstr(r.output, "landed"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(r302);
}

/* A single header line past the parser's 1 KiB line buffer is skipped
 * whole; the framing headers after it must still parse. */
static void test_web_fetch_long_header_line_is_skipped(void)
{
    size_t cap = 4096;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(resp, cap,
                                  "HTTP/1.1 200 OK\r\nX-Huge: ");
    memset(resp + off, 'x', 2000);
    off += 2000;
    snprintf(resp + off, cap - off,
             "\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n"
             "Connection: close\r\n\r\nOK");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/long-line\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "OK"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

/* Past the 64 KiB cap the error names the limit; it is not a
 * "malformed response head". */
static void test_web_fetch_oversized_response_head_is_named(void)
{
    static const size_t pad = 66000;
    size_t cap = pad + 256;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(resp, cap,
                                  "HTTP/1.1 200 OK\r\nX-Huge: ");
    memset(resp + off, 'x', pad);
    off += pad;
    resp[off++] = '\r';
    resp[off++] = '\n';
    resp[off] = '\0';
    const NmTsRound rs[] = { { .reply = resp,
                               .reply_len = off,
                               .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/huge-head\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "response head exceeds 65536 bytes"));
    ASSERT_NULL(strstr(r.output, "malformed response head"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

static void test_web_fetch_malformed_head_still_named(void)
{
    const char *resp = "NOTHTTP 200 OK\r\n\r\n";
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/bad-head\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "malformed response head"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The parent's deadline seam: the budget is VIRTUAL here, so the loop
 * moves the clock past it and the parent kills the worker. */
static void test_web_fetch_timeout_parent_kill(void)
{
    static const NmTsRound rs[] = { { .action = NM_TS_STALL } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\"}", base);

    wf_set_timeout(300);
    NmToolset *ts = nm_toolset_new_defaults();
    const NmTool *t = nm_toolset_find(ts, "web_fetch");
    NmToolExec *e = t->begin(t, args, NULL);
    ASSERT_NOT_NULL(e);

    NmToolResult out = { 0 };
    for (;;) {
        NmToolStatus st = t->step(e, &out);
        if (st != NM_TOOL_RUNNING)
            break;
        NmSource src = { -1, 0, NM_SRC_FD };
        if (t->source(e, &src) && src.handle >= 0 && src.flags)
            nm_ts_wait(s, src.handle, src.flags, 5);
        else
            nm_ts_pump(s);
        nm_test_clock_advance_ms(50);
    }
    t->end(e);
    wf_clear_timeout();

    ASSERT_EQ(out.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(out.output, "timed out"));
    nm_tool_result_free(&out);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The worker's own pump deadline, with the parent clock frozen: the
 * tool must return a named timeout, and — unlike web_search — a failed
 * fetch must NOT latch anything: the next call to a healthy server
 * succeeds. */
static void test_web_fetch_worker_timeout_no_latch(void)
{
    static const NmTsRound rs[] = { { .action = NM_TS_STALL } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\"}", base);

    wf_set_timeout(150);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "timed out after 150 ms"));
    nm_tool_result_free(&r);
    nm_ts_stop(s);

    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "ok");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/y\"}", base);
    NmToolResult r2 = wf_drive(s2, ts, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "ok"));
    nm_tool_result_free(&r2);
    wf_clear_timeout();
    nm_toolset_free(ts);
    nm_ts_stop(s2);
}

TEST_KEEPALIVE_PIN_CHECK();

/* A Wikipedia-like page: nav chrome, a language link list and an
 * article paragraph. The chrome and the language list are dropped; the
 * article survives. */
static void test_web_fetch_boilerplate_dropped(void)
{
    static char body[8192];
    size_t off = 0;
    off += (size_t)snprintf(body + off, sizeof(body) - off,
                            "<html><body><nav><a href=\"/menu\">Menu</a>");
    for (int i = 0; i < 10 && off < sizeof(body) - 512; i++)
        off += (size_t)snprintf(body + off, sizeof(body) - off,
                                "<a href=\"/n%d\">Nav %d</a>", i, i);
    off += (size_t)snprintf(body + off, sizeof(body) - off,
                            "</nav><h1>Article</h1>"
                            "<div id=\"p-lang-btn\"><div><ul>");
    for (int i = 0; i < 30 && off < sizeof(body) - 512; i++)
        off += (size_t)snprintf(body + off, sizeof(body) - off,
                                "<li><a href=\"/l%d\">Language %d</a></li>",
                                i, i);
    off += (size_t)snprintf(body + off, sizeof(body) - off,
                            "</ul></div></div>"
                            "<div><p>Lead paragraph with a "
                            "<a href=\"/cite\">citation</a>.</p></div>"
                            "</body></html>");

    size_t cap = off + 512;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    set_reply(resp, cap, 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/wiki/Article\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "# Article"));
    ASSERT_NOT_NULL(strstr(r.output, "Lead paragraph"));
    ASSERT_NOT_NULL(strstr(r.output, "[citation]("));
    ASSERT_NULL(strstr(r.output, "Language 0"));
    ASSERT_NULL(strstr(r.output, "Menu"));
    ASSERT_NULL(strstr(r.output, "Content truncated"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

int main(int argc, char **argv)
{
    (void)argc;
    test_set_prog_path(argc > 0 ? argv[0] : NULL);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    if (test_wsa_init() != 0) {
        fprintf(stderr, "  SKIP: WSAStartup failed\n");
        return 77;
    }
    printf("test_webfetch:\n");
    {
        char wpath[4096];
        if (test_worker_path(wpath, sizeof(wpath)) == 0) {
#ifdef _WIN32
            _putenv_s("NEVERMORE_TOOL_WORKER", wpath);
#else
            setenv("NEVERMORE_TOOL_WORKER", wpath, 1);
#endif
        }
    }
    g_cfg = nm_config_new();
    if (!g_cfg) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    nm_config_set_store(g_cfg);
    test_net_pin_keepalive_off(g_cfg);
    /* The canned servers are loopback: opt in for the existing cases;
     * the guard's own tests turn the key off and restore it. */
    wf_set_allow_private(1);

    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_web_fetch_schema_and_render);
    RUN_TEST(test_web_fetch_timeout_resolves_from_store);
    RUN_TEST(test_web_fetch_allow_private_resolves_from_store);
    RUN_TEST(test_web_fetch_max_output_resolves_from_store);
    RUN_TEST(test_web_fetch_max_output_small);
    RUN_TEST(test_web_fetch_max_output_large);
    RUN_TEST(test_web_fetch_refuses_loopback_by_default);
    RUN_TEST(test_web_fetch_args_validation);
    RUN_TEST(test_web_fetch_html_happy_path);
    RUN_TEST(test_web_fetch_plain_and_json_passthrough);
    RUN_TEST(test_web_fetch_charset_decode);
    RUN_TEST(test_web_fetch_unsupported_charset_note);
    RUN_TEST(test_web_fetch_shift_jis_decodes);
    RUN_TEST(test_web_fetch_xml_declaration_charset);
    RUN_TEST(test_web_fetch_landmark_retry);
    RUN_TEST(test_web_fetch_missing_content_type);
    RUN_TEST(test_web_fetch_unsupported_content_type);
    RUN_TEST(test_web_fetch_follows_relative_redirect);
    RUN_TEST(test_web_fetch_redirect_cap);
    RUN_TEST(test_web_fetch_http_error_reports_body);
    RUN_TEST(test_web_fetch_empty_error_body);
    RUN_TEST(test_web_fetch_unknown_status_has_no_reason);
    RUN_TEST(test_web_fetch_empty_body);
    RUN_TEST(test_web_fetch_output_truncation);
    RUN_TEST(test_web_fetch_body_cap_truncates);
    RUN_TEST(test_web_fetch_large_response_head_succeeds);
    RUN_TEST(test_web_fetch_redirect_resets_head_buffer);
    RUN_TEST(test_web_fetch_long_header_line_is_skipped);
    RUN_TEST(test_web_fetch_oversized_response_head_is_named);
    RUN_TEST(test_web_fetch_malformed_head_still_named);
    RUN_TEST(test_web_fetch_timeout_parent_kill);
    RUN_TEST(test_web_fetch_worker_timeout_no_latch);
    RUN_TEST(test_web_fetch_boilerplate_dropped);
    TEST_SUMMARY();
}
