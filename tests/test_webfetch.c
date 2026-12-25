/* test_webfetch.c - the web_fetch tool against canned loopback servers.
 *
 * Driven on the generic process runner (begin/step/source/end), like
 * test_web_search: the hidden worker runs the bounded GET and the pump
 * services its socket alongside the worker's response pipe. Covers the
 * schema (url plus optional offset) and rendered timeout, request shaping,
 * HTML and text decoding, content-type refusal, redirects (relative
 * resolution and the hop cap), non-2xx reporting, truncation and resumable
 * paging (output and raw body caps), the empty body, argument validation,
 * and both timeout paths. No real network.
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
            if (nm_ts_wait_src(s, &src, 5000) == 0)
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

/* The next offset named by the truncation footer, or -1 when the result
 * was not cut (or carried no offset hint). */
static long wf_footer_offset(const char *out)
{
    const char *cut = out ? strstr(out, "Content truncated") : NULL;
    if (!cut)
        return -1;
    const char *p = strstr(cut, "offset=");
    if (!p)
        return -1;
    return strtol(p + strlen("offset="), NULL, 10);
}

/* The result body after the tool's head ("…\nOutput:\n"): what
 * web_fetch_max_output actually bounds. */
static const char *wf_body(const char *out)
{
    const char *p = out ? strstr(out, "\nOutput:\n") : NULL;
    return p ? p + strlen("\nOutput:\n") : NULL;
}

/* The page text of one result: after the untrusted-content notice's
 * blank line and before the truncation footer. Heap copy (caller frees). */
static char *wf_page_part(const char *out)
{
    if (!out)
        return NULL;
    const char *p = strstr(out, "External web content follows.");
    if (!p)
        return NULL;
    p = strstr(p, "\n\n");
    if (!p)
        return NULL;
    p += 2;
    const char *end = strstr(p, "\n\n(Content truncated");
    size_t n = end ? (size_t)(end - p) : strlen(p);
    char *s = malloc(n + 1);
    if (!s)
        return NULL;
    memcpy(s, p, n);
    s[n] = '\0';
    return s;
}

/* One canned HTML page fetched through the tool; the caller frees the
 * result. A helper for the page-shape tests: the reply buffer is sized
 * from the body so a big fixture still fits. */
static NmToolResult wf_get_html(const char *body)
{
    NmToolResult out = { 0 };
    size_t cap = strlen(body) + 512;
    char *resp = malloc(cap);
    if (!resp) {
        out.status = NM_TOOL_ERR;
        return out;
    }
    set_reply(resp, cap, 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    if (!s) {
        free(resp);
        out.status = NM_TOOL_ERR;
        return out;
    }
    char base[64], args[160];
    base_for(nm_ts_port(s), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/p\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    out = wf_drive(s, ts, args);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
    return out;
}

/* A GitHub-like file listing: every row repeats the same href in two
 * cells (icon link + name link), with the commit/date prose beside it. */
static size_t put_dup_table(char *buf, size_t cap, size_t off)
{
    off += (size_t)snprintf(buf + off, cap - off,
                            "<table><tr><th>Name</th><th>Name</th>"
                            "<th>Last commit message</th><th>Date</th></tr>");
    for (int i = 0; i < 6; i++)
        off += (size_t)snprintf(
            buf + off, cap - off,
            "<tr><td><a href=\"/f/file-%d.txt\">file-%d.txt</a></td>"
            "<td><a href=\"/f/file-%d.txt\">file-%d.txt</a></td>"
            "<td>initial commit</td><td>2026-12-25</td></tr>",
            i, i, i, i);
    off += (size_t)snprintf(buf + off, cap - off, "</table>");
    return off;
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
    ASSERT_NOT_NULL(strstr(t->params_schema, "\"offset\""));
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
    ASSERT_NOT_NULL(strstr(w.description, "offset"));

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
    ASSERT_NOT_NULL(strstr(r.output, "Content truncated"));
    ASSERT_NOT_NULL(strstr(r.output, "Call web_fetch with offset="));
    ASSERT_TRUE(wf_footer_offset(r.output) > 0);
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
    ASSERT_NOT_NULL(strstr(r.output, "web_fetch_allow_private"));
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

    /* JSON is reflowed (nm_json_pretty): one value per line, ": " after a
     * key — a single-line API reply gets line structure to read and page
     * on. */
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
    ASSERT_NOT_NULL(strstr(r2.output, "{\n  \"a\": 1\n}"));
    ASSERT_NULL(strstr(r2.output, "{\"a\":1}"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts2);
    nm_ts_stop(s2);

    /* A text/plain body that happens to look like JSON is not touched. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "{\"a\":1}");
    const NmTsRound rs3[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s3 = wf_start(rs3, 1);
    ASSERT_NOT_NULL(s3);
    base_for(nm_ts_port(s3), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/log\"}", base);
    NmToolset *ts3 = nm_toolset_new_defaults();
    NmToolResult r3 = wf_drive(s3, ts3, args);
    ASSERT_EQ(r3.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r3.output, "{\"a\":1}"));
    nm_tool_result_free(&r3);
    nm_toolset_free(ts3);
    nm_ts_stop(s3);
}

/* A single-line JSON body is reflowed before slicing, so the paging cut
 * lands on a line boundary, every resumed page starts a line, and the
 * stitch equals a single reflowed fetch byte for byte. */
static void test_web_fetch_json_paging_lands_on_lines(void)
{
    static char body[32768];
    size_t bl = 0;
    body[bl++] = '[';
    for (int i = 0; i < 60; i++)
        bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                               "%s{\"id\":%d,\"name\":\"item %d\","
                               "\"tags\":[\"a\",\"b\"]}",
                               i ? "," : "", i, i);
    body[bl++] = ']';
    body[bl] = '\0';

    static char resp[32768 + 512];
    set_reply(resp, sizeof(resp), 200, "OK", "application/json", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    static char joined[32768];
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    int prev_nl = 1;
    for (;;) {
        char args[192];
        snprintf(args, sizeof(args), "{\"url\":\"%s/api\",\"offset\":%zu}",
                 base, off);
        wf_set_max_output(512);
        NmToolset *ts = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts, args);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, application/json"));
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(pl > 0);
        ASSERT_TRUE(pl <= 512);
        /* Every resumed page starts on a line: the page before it ended
         * with '\n'. */
        ASSERT_TRUE(prev_nl);
        ASSERT_TRUE(jl + pl < sizeof(joined));
        memcpy(joined + jl, part, pl);
        jl += pl;
        prev_nl = part[pl - 1] == '\n';
        long next = wf_footer_offset(r.output);
        if (next >= 0) {
            ASSERT_TRUE((size_t)next > off);
            ASSERT_EQ((size_t)next, off + pl);
        }
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 40);
    }
    ASSERT_TRUE(pages > 1);
    joined[jl] = '\0';

    /* The reflowed shape is there, not the single-line source. */
    static const char prefix[] = "[\n  {\n    \"id\": 0,\n";
    ASSERT_TRUE(strncmp(joined, prefix, sizeof(prefix) - 1) == 0);
    ASSERT_NULL(strstr(joined, "[{\"id\""));

    /* The stitch equals one fetch of the whole reflowed page. */
    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/api\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    char *whole = wf_page_part(r.output);
    ASSERT_NOT_NULL(whole);
    ASSERT_EQ(strlen(whole), jl);
    ASSERT_TRUE(strcmp(whole, joined) == 0);
    free(whole);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* A vendor JSON type reflows too; application/xml stays verbatim. */
static void test_web_fetch_json_vendor_type_and_xml_verbatim(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "application/vnd.api+json",
              "{\"a\":1}");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/v\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output,
                           "(HTTP 200 OK, application/vnd.api+json)"));
    ASSERT_NOT_NULL(strstr(r.output, "{\n  \"a\": 1\n}"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    set_reply(resp, sizeof(resp), 200, "OK", "application/xml",
              "<a><b>1</b></a>");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/x.xml\"}", base);
    NmToolset *ts2 = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts2, args);
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "(HTTP 200 OK, application/xml)"));
    ASSERT_NOT_NULL(strstr(r2.output, "<a><b>1</b></a>"));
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

/* An unsupported charset declaration (ISO-2022-JP here: the decoder
 * speaks UTF-8/16, Shift_JIS, EUC-JP, windows-1252 and the single-byte
 * tables)
 * is named in a note ABOVE the untrusted-content notice instead of
 * silently UTF-8-sanitizing the body into mojibake. A body that is
 * already ASCII, or a supported label, earns no note. */
static void test_web_fetch_unsupported_charset_note(void)
{
    char resp[1024];
    /* ISO-2022-JP meta + two high bytes the UTF-8 fallback cannot read. */
    static const char iso2022_body[] =
        "<html><head><meta http-equiv=\"content-type\" "
        "content=\"text/html;charset=ISO-2022-JP\"></head>"
        "<body><p>\xA4\xA2</p></body></html>";
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", iso2022_body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/iso2022\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    /* The output: status line, Output:, the note, then the notice. */
    const char *out = strstr(r.output, "Output:\nNote: the page declares "
                                       "charset iso-2022-jp, which is not "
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
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=iso-2022-jp",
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
    set_reply(resp, sizeof(resp), 204, "No Content", "text/html; charset=iso-2022-jp",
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

/* EUC-JP is decoded, not just announced: the meta-declared page reads あ
 * from its JIS X 0208 table with no unsupported-charset note. */
static void test_web_fetch_euc_jp_decodes(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<html><head><meta http-equiv=\"content-type\" "
              "content=\"text/html;charset=EUC-JP\"></head>"
              "<body><p>\xA4\xA2</p></body></html>");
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
    ASSERT_NOT_NULL(strstr(r.output, "\xE3\x81\x82")); /* あ */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* Big5 is decoded from its Content-Type charset: 一 (0xA4 0x40) reads
 * as its UTF-8 with no unsupported-charset note. */
static void test_web_fetch_big5_decodes(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=big5",
              "<html><body><p>\xA4\x40</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/big5\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "\xE4\xB8\x80")); /* 一 */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* EUC-KR is decoded from its Content-Type charset: 가 (0xB0 0xA1) reads
 * as its UTF-8 with no unsupported-charset note. */
static void test_web_fetch_euc_kr_decodes(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=euc-kr",
              "<html><body><p>\xB0\xA1</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/euckr\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "\xEA\xB0\x80")); /* 가 */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* gb18030 is decoded both from the Content-Type label (gbk) and from a
 * gb2312 meta declaration, astral plane included. */
static void test_web_fetch_gb18030_decodes(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html; charset=gbk",
              "<html><body><p>\xD6\xD0</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/gbk\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "\xE4\xB8\xAD")); /* 中 */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<html><head><meta charset=\"gb2312\"></head>"
              "<body><p>\xD6\xD0 \x94\x39\xFC\x36</p></body></html>");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/gb2312\"}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s2, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "\xE4\xB8\xAD"));     /* 中 */
    ASSERT_NOT_NULL(strstr(r.output, "\xF0\x9F\x98\x80")); /* 😀 */
    ASSERT_NULL(strstr(r.output, "Note: the page declares"));
    ASSERT_NULL(strstr(r.output, "\xEF\xBF\xBD"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s2);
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

/* The link-farm rung of the boilerplate ladder: a page whose whole body is
 * one container of links is dropped by the first two passes (the link-farm
 * rule answers both) and returned by the last one, instead of an empty
 * result. */
static void test_web_fetch_linkfarm_retry(void)
{
    static char body[4096];
    size_t off = (size_t)snprintf(body, sizeof(body), "<html><body><div>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(body + off, sizeof(body) - off,
                                "<a href=\"/l%d\">Language %d</a>", i, i);
    snprintf(body + off, sizeof(body) - off, "</div></body></html>");

    char resp[8192];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/links\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "External web content follows."));
    char needle[192];
    snprintf(needle, sizeof(needle), "[Language 0](%s/l0)", base);
    ASSERT_NOT_NULL(strstr(r.output, needle));
    ASSERT_NOT_NULL(strstr(r.output, "Language 19"));
    ASSERT_NULL(strstr(r.output, "Content truncated"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The ladder is decided the same way with and without an explicit offset
 * 0, so a resumed page of link-only content finds the same text. */
static void test_web_fetch_linkfarm_retry_stable_across_offsets(void)
{
    static char body[4096];
    size_t off = (size_t)snprintf(body, sizeof(body), "<div>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(body + off, sizeof(body) - off,
                                "<a href=\"/l%d\">Language %d</a>", i, i);
    snprintf(body + off, sizeof(body) - off, "</div>");

    char resp[8192];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 },
                             { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/links\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult a = wf_drive(s, ts, args);
    ASSERT_EQ(a.status, NM_TOOL_OK);
    nm_toolset_free(ts);

    snprintf(args, sizeof(args), "{\"url\":\"%s/links\",\"offset\":0}", base);
    ts = nm_toolset_new_defaults();
    NmToolResult b = wf_drive(s, ts, args);
    ASSERT_EQ(b.status, NM_TOOL_OK);
    ASSERT_TRUE(strcmp(a.output, b.output) == 0);
    ASSERT_NOT_NULL(strstr(a.output, "Language 19"));
    nm_tool_result_free(&a);
    nm_tool_result_free(&b);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* Row-duplicate tables: repo-home chrome drops, a tree page (the table
 * is the page's content) keeps it through the keep-tables fallback, and
 * a link-heavy content table with distinct links is never dropped. */
static void test_web_fetch_duplicate_table_fallback(void)
{
    static char body[8192];
    size_t o = (size_t)snprintf(body, sizeof(body), "<main>");
    o = put_dup_table(body, sizeof(body), o);
    o += (size_t)snprintf(body + o, sizeof(body) - o, "<p>");
    for (int i = 0; i < 40; i++)
        o += (size_t)snprintf(body + o, sizeof(body) - o,
                              "README prose that stays on the repo home. ");
    snprintf(body + o, sizeof(body) - o, "</p></main>");

    NmToolResult r = wf_get_html(body);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "README prose"));
    ASSERT_NULL(strstr(r.output, "file-0.txt")); /* chrome dropped */
    nm_tool_result_free(&r);

    /* Tree page: the table is the content. */
    o = (size_t)snprintf(body, sizeof(body), "<main><h1>src</h1>");
    o = put_dup_table(body, sizeof(body), o);
    snprintf(body + o, sizeof(body) - o, "</main>");
    r = wf_get_html(body);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "file-0.txt"));
    ASSERT_NOT_NULL(strstr(r.output, "file-5.txt"));
    nm_tool_result_free(&r);

    /* A link-only content table (distinct links) stays by the rule. */
    o = (size_t)snprintf(body, sizeof(body), "<table>");
    for (int i = 0; i < 8; i++)
        o += (size_t)snprintf(
            body + o, sizeof(body) - o,
            "<tr><td><a href=\"/item/%d\">Item %d</a></td>"
            "<td><a href=\"/other/%d\">Other %d</a></td></tr>",
            i, i, i, i);
    snprintf(body + o, sizeof(body) - o, "</table>");
    r = wf_get_html(body);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Item 0"));
    ASSERT_NOT_NULL(strstr(r.output, "Other 7"));
    nm_tool_result_free(&r);
}

/* The keep-tables decision is the same at every offset: a resumed repo
 * home does not resurrect the file table. */
static void test_web_fetch_duplicate_table_stable_across_offsets(void)
{
    static char body[8192];
    size_t o = (size_t)snprintf(body, sizeof(body), "<main>");
    o = put_dup_table(body, sizeof(body), o);
    o += (size_t)snprintf(body + o, sizeof(body) - o, "<p>");
    for (int i = 0; i < 40; i++)
        o += (size_t)snprintf(body + o, sizeof(body) - o,
                              "README prose that stays on the repo home. ");
    snprintf(body + o, sizeof(body) - o, "</p></main>");

    char *resp = malloc(strlen(body) + 512);
    ASSERT_NOT_NULL(resp);
    set_reply(resp, strlen(body) + 512, 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 },
                             { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/p\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult a = wf_drive(s, ts, args);
    ASSERT_EQ(a.status, NM_TOOL_OK);
    nm_toolset_free(ts);

    snprintf(args, sizeof(args), "{\"url\":\"%s/p\",\"offset\":0}", base);
    ts = nm_toolset_new_defaults();
    NmToolResult b = wf_drive(s, ts, args);
    ASSERT_EQ(b.status, NM_TOOL_OK);
    ASSERT_TRUE(strcmp(a.output, b.output) == 0);
    ASSERT_NULL(strstr(a.output, "file-0.txt"));
    nm_tool_result_free(&a);
    nm_tool_result_free(&b);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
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

static void test_web_fetch_offset_args(void)
{
    NmToolset *ts = nm_toolset_new_defaults();
    const char *bad[] = {
        "{\"url\":\"http://x/y\",\"offset\":-1}",
        "{\"url\":\"http://x/y\",\"offset\":0.5}",
        "{\"url\":\"http://x/y\",\"offset\":\"10\"}",
        "{\"url\":\"http://x/y\",\"offset\":4194305}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        NmToolResult r = nm_toolset_execute(ts, "web_fetch", bad[i], NULL);
        ASSERT_EQ(r.status, NM_TOOL_ERR);
        ASSERT_NOT_NULL(strstr(r.output, "invalid offset"));
        nm_tool_result_free(&r);
    }
    nm_toolset_free(ts);
}

/* Page through a UTF-8 body with the footer's offset; the stitched pages
 * must reconstruct the whole text, with no character split and no gap
 * or overlap at the page boundary. */
static void test_web_fetch_offset_text_paging(void)
{
    char body[4096];
    size_t bl = 0;
    const char *unit = "h\xC3\xA9llo w\xC3\xB6rld ";
    for (int i = 0; i < 200; i++) {
        size_t ul = strlen(unit);
        memcpy(body + bl, unit, ul);
        bl += ul;
    }
    body[bl] = '\0';

    static char resp[8192];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char joined[4096];
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char args[192];
        snprintf(args, sizeof(args), "{\"url\":\"%s/text\",\"offset\":%zu}",
                 base, off);
        wf_set_max_output(512);
        NmToolset *ts = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts, args);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(pl > 0);
        ASSERT_TRUE(pl <= 512);
        ASSERT_TRUE(jl + pl < sizeof(joined));
        memcpy(joined + jl, part, pl);
        jl += pl;
        long next = wf_footer_offset(r.output);
        if (next >= 0) {
            ASSERT_TRUE((size_t)next > off);
            ASSERT_EQ((size_t)next, off + pl);
        }
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 40);
    }
    ASSERT_TRUE(pages > 1);
    joined[jl] = '\0';
    ASSERT_EQ(jl, bl);
    ASSERT_TRUE(strcmp(joined, body) == 0);
    nm_ts_stop(s);
}

/* The same stitch over HTML: the resumed fetch re-renders the document
 * and slices the converted text, so the pages match a single fetch at a
 * raised cap byte for byte. */
static void test_web_fetch_offset_html_paging(void)
{
    static char body[8192];
    size_t bl = 0;
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                           "<html><body><h1>Title</h1>");
    for (int i = 0; i < 40; i++)
        bl += (size_t)snprintf(
            body + bl, sizeof(body) - bl,
            "<p>Paragraph %d with a <a href=\"/docs/%d\">link</a> and "
            "some prose.</p>",
            i, i);
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl, "</body></html>");

    static char resp[16384];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/page\"}", base);
    wf_set_max_output(60000);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult whole = wf_drive(s, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(whole.status, NM_TOOL_OK);
    char *expected = wf_page_part(whole.output);
    ASSERT_NOT_NULL(expected);
    size_t el = strlen(expected);
    ASSERT_TRUE(el > 1000);
    nm_tool_result_free(&whole);
    nm_toolset_free(ts);

    char *joined = malloc(el + 1);
    ASSERT_NOT_NULL(joined);
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char pargs[192];
        snprintf(pargs, sizeof(pargs),
                 "{\"url\":\"%s/page\",\"offset\":%zu}", base, off);
        wf_set_max_output(512);
        NmToolset *ts2 = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts2, pargs);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(jl + pl <= el);
        memcpy(joined + jl, part, pl);
        jl += pl;
        long next = wf_footer_offset(r.output);
        if (next >= 0)
            ASSERT_EQ((size_t)next, off + pl);
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts2);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 60);
    }
    joined[jl] = '\0';
    ASSERT_TRUE(pages > 1);
    ASSERT_EQ(jl, el);
    ASSERT_TRUE(strcmp(joined, expected) == 0);
    free(joined);
    free(expected);
    nm_ts_stop(s);
}

/* A page whose visible text lives in a dropped landmark keeps the same
 * render on resumed pages (the retry is decided the same way), so page 2
 * continues the aside text instead of reporting past-end. */
static void test_web_fetch_offset_landmark_paging(void)
{
    static char body[4096];
    size_t bl = 0;
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                           "<html><body><h1>Hidden</h1><aside><p>");
    for (int i = 0; i < 40; i++)
        bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                               "aside prose sentence %d. ", i);
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                           "</p></aside></body></html>");

    static char resp[8192];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/aside\"}", base);
    wf_set_max_output(60000);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult whole = wf_drive(s, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(whole.status, NM_TOOL_OK);
    char *expected = wf_page_part(whole.output);
    ASSERT_NOT_NULL(expected);
    size_t el = strlen(expected);
    ASSERT_NOT_NULL(strstr(expected, "aside prose sentence"));
    nm_tool_result_free(&whole);
    nm_toolset_free(ts);

    char joined[4096];
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char pargs[192];
        snprintf(pargs, sizeof(pargs),
                 "{\"url\":\"%s/aside\",\"offset\":%zu}", base, off);
        wf_set_max_output(512);
        NmToolset *ts2 = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts2, pargs);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(pl > 0);
        ASSERT_TRUE(jl + pl < sizeof(joined));
        memcpy(joined + jl, part, pl);
        jl += pl;
        long next = wf_footer_offset(r.output);
        if (next >= 0)
            ASSERT_EQ((size_t)next, off + pl);
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts2);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 40);
    }
    joined[jl] = '\0';
    ASSERT_EQ(jl, el);
    ASSERT_TRUE(strcmp(joined, expected) == 0);
    free(expected);
    nm_ts_stop(s);
}

/* 1 when every markdown link `](…)` in part is closed inside part: a
 * paged cut that landed inside an href leaves one open. */
static int links_closed(const char *part)
{
    const char *p = part;
    while ((p = strstr(p, "](")) != NULL) {
        const char *close = strchr(p, ')');
        const char *nl = strchr(p, '\n');
        if (!close || (nl && close > nl))
            return 0;
        p = close;
    }
    return 1;
}

/* A paged cut ends on a line boundary: a raw byte budget would stop
 * mid-line, and the resumed page would begin mid-word. */
static void test_web_fetch_paging_snaps_to_line(void)
{
    static char body[8192];
    size_t bl = 0;
    for (int i = 0; i < 60; i++) {
        bl += (size_t)snprintf(body + bl, sizeof(body) - bl, "line %03d ", i);
        memset(body + bl, 'a' + (i % 26), 100);
        bl += 100;
        body[bl++] = '\n';
    }
    body[bl] = '\0';

    static char resp[16384];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char *joined = malloc(bl + 1);
    ASSERT_NOT_NULL(joined);
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char args[192];
        snprintf(args, sizeof(args), "{\"url\":\"%s/lines\",\"offset\":%zu}",
                 base, off);
        wf_set_max_output(512);
        NmToolset *ts = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts, args);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(pl > 0);
        ASSERT_TRUE(jl + pl <= bl);
        long next = wf_footer_offset(r.output);
        if (next >= 0) {
            /* A paged chunk ends on the newline (the cut never sits
             * mid-line), and the footer's offset is its exact end. */
            ASSERT_EQ(part[pl - 1], '\n');
            ASSERT_EQ((size_t)next, off + pl);
        }
        memcpy(joined + jl, part, pl);
        jl += pl;
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 60);
    }
    joined[jl] = '\0';
    ASSERT_TRUE(pages > 1);
    ASSERT_EQ(jl, bl);
    ASSERT_TRUE(strcmp(joined, body) == 0);
    free(joined);
    nm_ts_stop(s);
}

/* A document with no newline in the window (minified JSON, a base64 blob)
 * keeps the raw byte budget: no snap, no crawl. */
static void test_web_fetch_paging_without_newlines_raw_cuts(void)
{
    static char body[4096];
    memset(body, 'x', sizeof(body) - 1);
    body[sizeof(body) - 1] = '\0';

    static char resp[8192];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    size_t total = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char args[192];
        snprintf(args, sizeof(args), "{\"url\":\"%s/one\",\"offset\":%zu}",
                 base, off);
        wf_set_max_output(512);
        NmToolset *ts = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts, args);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        long next = wf_footer_offset(r.output);
        if (next >= 0) {
            /* The raw budget (cap − notice − footer), not a crawl. */
            ASSERT_TRUE(pl > 250);
            ASSERT_EQ((size_t)next, off + pl);
        }
        total += pl;
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 20);
    }
    ASSERT_TRUE(pages > 1);
    ASSERT_EQ(total, strlen(body));
    nm_ts_stop(s);
}

/* The link case the snap exists for: a paged HTML page never splits a
 * markdown link across the footer, and the resumed pages still stitch
 * with a single fetch at a raised cap. */
static void test_web_fetch_paging_does_not_tear_a_link(void)
{
    static char body[8192];
    size_t bl = 0;
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl,
                           "<html><body><h1>Title</h1>");
    for (int i = 0; i < 40; i++)
        bl += (size_t)snprintf(
            body + bl, sizeof(body) - bl,
            "<p>Paragraph %d with a <a href=\"/docs/%d\">anchor %d</a> "
            "and some prose around it.</p>",
            i, i, i);
    bl += (size_t)snprintf(body + bl, sizeof(body) - bl, "</body></html>");

    static char resp[16384];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/page\"}", base);
    wf_set_max_output(60000);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult whole = wf_drive(s, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(whole.status, NM_TOOL_OK);
    char *expected = wf_page_part(whole.output);
    ASSERT_NOT_NULL(expected);
    size_t el = strlen(expected);
    nm_tool_result_free(&whole);
    nm_toolset_free(ts);

    char *joined = malloc(el + 1);
    ASSERT_NOT_NULL(joined);
    size_t jl = 0;
    size_t off = 0;
    int pages = 0;
    for (;;) {
        char pargs[192];
        snprintf(pargs, sizeof(pargs),
                 "{\"url\":\"%s/page\",\"offset\":%zu}", base, off);
        wf_set_max_output(512);
        NmToolset *ts2 = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts2, pargs);
        wf_clear_max_output();
        ASSERT_EQ(r.status, NM_TOOL_OK);
        char *part = wf_page_part(r.output);
        ASSERT_NOT_NULL(part);
        size_t pl = strlen(part);
        ASSERT_TRUE(jl + pl <= el);
        long next = wf_footer_offset(r.output);
        if (next >= 0) {
            ASSERT_EQ(part[pl - 1], '\n');
            ASSERT_TRUE(links_closed(part));
            ASSERT_EQ((size_t)next, off + pl);
        }
        memcpy(joined + jl, part, pl);
        jl += pl;
        free(part);
        nm_tool_result_free(&r);
        nm_toolset_free(ts2);
        if (next < 0)
            break;
        off = (size_t)next;
        ASSERT_TRUE(++pages < 60);
    }
    joined[jl] = '\0';
    ASSERT_TRUE(pages > 1);
    ASSERT_EQ(jl, el);
    ASSERT_TRUE(strcmp(joined, expected) == 0);
    free(joined);
    free(expected);
    nm_ts_stop(s);
}

static void test_web_fetch_offset_past_end(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "hello world");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\",\"offset\":11}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    /* The refusal shape: the sentence IS the status line, with no
     * `Fetched` head and no `Output:` section (nothing was produced). */
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output,
                           "web_fetch: offset 11 is past the end of the "
                           "page text (11 bytes)."));
    ASSERT_NULL(strstr(r.output, "Fetched "));
    ASSERT_NULL(strstr(r.output, "Output:"));
    ASSERT_NULL(strstr(r.output, "External web content follows."));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);

    snprintf(args, sizeof(args), "{\"url\":\"%s/x\",\"offset\":6}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    char *part = wf_page_part(r.output);
    ASSERT_NOT_NULL(part);
    ASSERT_TRUE(strcmp(part, "world") == 0);
    ASSERT_TRUE(wf_footer_offset(r.output) < 0);
    free(part);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* An offset that lands inside a multi-byte character rounds forward
     * to the next character and never emits a lone continuation byte. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain",
              "h\xC3\xA9llo w\xC3\xB6rld");
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/u\",\"offset\":2}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s2, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    part = wf_page_part(r.output);
    ASSERT_NOT_NULL(part);
    ASSERT_TRUE(strcmp(part, "llo w\xC3\xB6rld") == 0);
    free(part);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s2);
}

/* The past-end total counts the CONVERTED page text, not the HTML body:
 * an offset past the rendered text is refused even when the source is
 * longer, and an offset equal to the converted length is refused too. */
static void test_web_fetch_offset_past_end_on_html(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<html><body><p>hello</p></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    /* Converted text is "hello" (5 bytes); the HTML body is 40. */
    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/h\",\"offset\":30}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output,
                           "web_fetch: offset 30 is past the end of the "
                           "page text (5 bytes)."));
    ASSERT_NULL(strstr(r.output, "Fetched "));
    ASSERT_NULL(strstr(r.output, "Output:"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);

    /* Offset equal to the converted length: no text there either. */
    snprintf(args, sizeof(args), "{\"url\":\"%s/h\",\"offset\":5}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(strstr(r.output, "offset 5 is past the end of the "
                                     "page text (5 bytes)."));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* Absent offset and offset 0 produce byte-identical results. */
static void test_web_fetch_offset_zero_is_unchanged(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<p>same page</p>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/p\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult a = wf_drive(s, ts, args);
    ASSERT_EQ(a.status, NM_TOOL_OK);
    nm_toolset_free(ts);

    snprintf(args, sizeof(args), "{\"url\":\"%s/p\",\"offset\":0}", base);
    ts = nm_toolset_new_defaults();
    NmToolResult b = wf_drive(s, ts, args);
    ASSERT_EQ(b.status, NM_TOOL_OK);
    ASSERT_TRUE(strcmp(a.output, b.output) == 0);
    nm_tool_result_free(&a);
    nm_tool_result_free(&b);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* A resumed call names its offset on the status line: the parenthetical
 * gains `, offset <N>` after the media type (or after the reason when
 * there is none), so a continuation is self-describing from line one. */
static void test_web_fetch_offset_in_status_line(void)
{
    const char *body = "abcdefghijklmnopqrst"; /* 20 bytes */
    char resp[512];
    char base[64];
    char args[192];
    NmToolset *ts;
    NmToolResult r;

    /* With a media type. */
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", body);
    const NmTsRound rs1[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs1, 1);
    ASSERT_NOT_NULL(s);
    base_for(nm_ts_port(s), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\",\"offset\":5}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, text/plain, offset 5)"));
    char *part = wf_page_part(r.output);
    ASSERT_NOT_NULL(part);
    ASSERT_STR_EQ(part, "fghijklmnopqrst");
    free(part);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* No Content-Type: the offset follows the reason. */
    set_reply(resp, sizeof(resp), 200, "OK", NULL, body);
    const NmTsRound rs2[] = { { .reply = resp, .close_after_reply = 1 } };
    s = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s);
    base_for(nm_ts_port(s), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\",\"offset\":3}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, offset 3)"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);

    /* Unknown code and no Content-Type: the bare number then the offset. */
    set_reply(resp, sizeof(resp), 599, "Custom", NULL, body);
    const NmTsRound rs3[] = { { .reply = resp, .close_after_reply = 1 } };
    s = wf_start(rs3, 1);
    ASSERT_NOT_NULL(s);
    base_for(nm_ts_port(s), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/x\",\"offset\":3}", base);
    ts = nm_toolset_new_defaults();
    r = wf_drive(s, ts, args);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 599, offset 3)"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The request's own headers: the Accept preference, the app's User-Agent,
 * the transport's Accept-Encoding, and no Content-Length on a GET. */
static char g_req_capture[4096];

static void wf_capture_request(NmTsServer *srv, int round, const char *req,
                               size_t len)
{
    (void)srv;
    (void)round;
    size_t n = len < sizeof(g_req_capture) - 1 ? len
                                               : sizeof(g_req_capture) - 1;
    memcpy(g_req_capture, req, n);
    g_req_capture[n] = '\0';
}

static void test_web_fetch_request_headers(void)
{
    char resp[256];
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", "hi");
    g_req_capture[0] = '\0';
    NmTsRound rs[] = { { .reply = resp,
                         .close_after_reply = 1,
                         .on_request = wf_capture_request } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/h\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(
        strstr(g_req_capture,
               "Accept: text/html, text/markdown;q=0.9, text/plain;q=0.8, "
               "*/*;q=0.1"));
    ASSERT_NOT_NULL(strstr(g_req_capture, "User-Agent: nevermore/"));
    ASSERT_NOT_NULL(strstr(g_req_capture, "Accept-Encoding: gzip, deflate"));
    /* No locale claim: the tool has no user locale and a multilingual
     * site's own default stands. */
    ASSERT_NULL(strstr(g_req_capture, "Accept-Language"));
    ASSERT_NULL(strstr(g_req_capture, "\r\nContent-Length:"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* text/markdown is under text/: the body passes through verbatim, never
 * through the HTML converter. */
static void test_web_fetch_markdown_passthrough(void)
{
    char resp[512];
    set_reply(resp, sizeof(resp), 200, "OK", "text/markdown",
              "<b>bold</b> is literal\n");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/md\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, text/markdown)"));
    char *part = wf_page_part(r.output);
    ASSERT_NOT_NULL(part);
    ASSERT_STR_EQ(part, "<b>bold</b> is literal\n");
    free(part);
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

/* The empty-body shape matrix: the status line carries the HTTP code (and
 * the canonical reason and media type), the body is the structural
 * `(empty)` marker, and no sentence is invented. */
static void test_web_fetch_empty_body_status_shapes(void)
{
    struct Case
    {
        int status;
        const char *reason;
        const char *ctype;
        const char *want;
        int ok;
    };
    static const struct Case CASES[] = {
        { 200, "OK", "text/plain", "(HTTP 200 OK, text/plain)", 1 },
        { 204, "No Content", "text/plain",
          "(HTTP 204 No Content, text/plain)", 1 },
        /* 304 is not 2xx, so it is an error result (the one rule: OK iff
         * 2xx) even though it still renders the structural empty body. */
        { 304, "Not Modified", NULL, "(HTTP 304 Not Modified)", 0 },
    };
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        char resp[256];
        set_reply(resp, sizeof(resp), CASES[i].status, CASES[i].reason,
                  CASES[i].ctype, "");
        const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
        NmTsServer *s = wf_start(rs, 1);
        ASSERT_NOT_NULL(s);
        char base[64];
        base_for(nm_ts_port(s), base, sizeof(base));
        char args[160];
        snprintf(args, sizeof(args), "{\"url\":\"%s/empty\"}", base);
        NmToolset *ts = nm_toolset_new_defaults();
        NmToolResult r = wf_drive(s, ts, args);
        ASSERT_EQ(r.status, CASES[i].ok ? NM_TOOL_OK : NM_TOOL_ERR);
        ASSERT_NOT_NULL(strstr(r.output, CASES[i].want));
        ASSERT_NOT_NULL(strstr(r.output, "(empty)"));
        ASSERT_NULL(strstr(r.output, "External web content follows."));
        nm_tool_result_free(&r);
        nm_toolset_free(ts);
        nm_ts_stop(s);
    }
}

/* A body that had bytes and decodes to no readable text says so instead of
 * looking like a zero-byte response: an app-authored "Note: " sentence
 * replaces the empty product in the result body (the call is a result, so
 * OK, and never the refusal prefix), and the untrusted notice stays absent
 * because no page text is shown. */
static void test_web_fetch_page_without_text(void)
{
    char resp[1024];
    set_reply(resp, sizeof(resp), 200, "OK", "text/html",
              "<html><head><title>T</title></head><body>"
              "<script>var a = 1;</script><!-- c --></body></html>");
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 },
                             { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 2);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));

    char args[192];
    snprintf(args, sizeof(args), "{\"url\":\"%s/shell\"}", base);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "(HTTP 200 OK, text/html)"));
    ASSERT_NOT_NULL(
        strstr(r.output, "Note: no readable text in the page body ("));
    ASSERT_NOT_NULL(strstr(r.output, "bytes fetched)."));
    ASSERT_NULL(strstr(r.output, "web_fetch:"));
    ASSERT_NULL(strstr(r.output, "External web content follows."));
    ASSERT_NULL(strstr(r.output, "offset "));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);

    /* An offset past a text-less body keeps the past-end refusal (it was
     * never a result: the page text is 0 bytes, so every offset is past
     * its end). */
    snprintf(args, sizeof(args),
             "{\"url\":\"%s/shell\",\"offset\":50}", base);
    ts = nm_toolset_new_defaults();
    NmToolResult p = wf_drive(s, ts, args);
    ASSERT_EQ(p.status, NM_TOOL_ERR);
    ASSERT_NOT_NULL(
        strstr(p.output, "offset 50 is past the end of the page text"));
    ASSERT_NULL(strstr(p.output, "no readable text"));
    ASSERT_NULL(strstr(p.output, "Fetched "));
    nm_tool_result_free(&p);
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
    ASSERT_NOT_NULL(strstr(r.output, "Content truncated"));
    ASSERT_NOT_NULL(strstr(r.output, "Call web_fetch with offset="));
    ASSERT_TRUE(wf_footer_offset(r.output) > 0);
    ASSERT_NULL(strstr(r.output, "2 MiB fetch limit"));
    ASSERT_NULL(strstr(r.output, "bytes omitted"));
    ASSERT_NOT_NULL(strstr(r.output, "of 39999 bytes"));
    ASSERT_TRUE(strlen(r.output) < 30500);
    /* The body fills the cap: only the reserved footer width (sized for
     * 20-digit offset and total numbers) and the clamp's absence show in
     * the difference. */
    const char *resbody = wf_body(r.output);
    ASSERT_NOT_NULL(resbody);
    ASSERT_TRUE(strlen(resbody) <= 30000);
    ASSERT_TRUE(strlen(resbody) >= 29940);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The footer's reserve is measured from the footer itself: at a small cap
 * the kept page slice fills the budget, and the footer's offset names
 * exactly the page-text bytes that survived. */
static void test_web_fetch_footer_reserve_is_exact(void)
{
    char resp[8192];
    char text[4096];
    memset(text, 'y', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    set_reply(resp, sizeof(resp), 200, "OK", "text/plain", text);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/p\"}", base);

    wf_set_max_output(512);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_clear_max_output();

    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Call web_fetch with offset="));
    ASSERT_NULL(strstr(r.output, "bytes omitted"));
    const char *body = wf_body(r.output);
    ASSERT_NOT_NULL(body);
    ASSERT_TRUE(strlen(body) <= 512);
    /* The only slack under the cap is the width difference between the
     * 20-digit reserve (three numbers in the full footer) and the small
     * numbers actually printed. */
    ASSERT_TRUE(strlen(body) >= 512 - 50);
    const char *notice = strstr(body, "External web content follows.");
    ASSERT_NOT_NULL(notice);
    const char *page = strstr(notice, "\n\n");
    ASSERT_NOT_NULL(page);
    page += 2;
    const char *foot = strstr(page, "\n\n(Content truncated");
    ASSERT_NOT_NULL(foot);
    ASSERT_EQ((long)(foot - page), wf_footer_offset(body));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
}

/* The truncation footer names the page-text total when the conversion
 * fits the bounded total pass: text knows its length directly, HTML
 * reruns the chosen options at NM_WEBFETCH_MAX_OFFSET. */
static void test_web_fetch_footer_names_total(void)
{
    /* HTML: 50 paragraphs of ten characters each convert to
     * 50*10 + 49*2 = 598 bytes of page text. */
    static char body[4096];
    size_t o = 0;
    for (int i = 0; i < 50; i++)
        o += (size_t)snprintf(body + o, sizeof(body) - o,
                              "<p>0123456789</p>");
    char *resp = malloc(strlen(body) + 512);
    ASSERT_NOT_NULL(resp);
    set_reply(resp, strlen(body) + 512, 200, "OK", "text/html", body);
    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/p\"}", base);

    wf_set_max_output(512);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Content truncated at "));
    ASSERT_NOT_NULL(strstr(r.output, "of 598 bytes"));
    ASSERT_TRUE(wf_footer_offset(r.output) > 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);

    /* Plain text: the body length is the total, with no second pass. */
    char text[4096];
    memset(text, 'z', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    char resp2[8192];
    set_reply(resp2, sizeof(resp2), 200, "OK", "text/plain", text);
    const NmTsRound rs2[] = { { .reply = resp2, .close_after_reply = 1 } };
    NmTsServer *s2 = wf_start(rs2, 1);
    ASSERT_NOT_NULL(s2);
    base_for(nm_ts_port(s2), base, sizeof(base));
    snprintf(args, sizeof(args), "{\"url\":\"%s/t\"}", base);
    wf_set_max_output(512);
    ts = nm_toolset_new_defaults();
    NmToolResult r2 = wf_drive(s2, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(r2.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r2.output, "Content truncated at "));
    ASSERT_NOT_NULL(strstr(r2.output, "of 4095 bytes"));
    nm_tool_result_free(&r2);
    nm_toolset_free(ts);
    nm_ts_stop(s2);
}

/* When the total pass itself hits NM_WEBFETCH_MAX_OFFSET the total is
 * unknown: the footer keeps the plain wording and offers the offset. A
 * 2 MiB one-line JSON array expands past 4 MiB when reflowed. */
static void test_web_fetch_footer_total_unknown_when_capped(void)
{
    size_t n = 2u * 1024u * 1024u - 64;
    char *body = malloc(n + 8);
    ASSERT_NOT_NULL(body);
    size_t o = 0;
    body[o++] = '[';
    while (o + 2 < n) {
        body[o++] = '0';
        body[o++] = ',';
    }
    body[o++] = '0';
    body[o++] = ']';
    body[o] = '\0';
    size_t len = o;
    size_t cap = len + 512;
    char *resp = malloc(cap);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(
        resp, cap,
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        len);
    memcpy(resp + off, body, len);
    off += len;
    resp[off] = '\0';
    free(body);

    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/j\"}", base);

    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "Content truncated"));
    ASSERT_NOT_NULL(strstr(r.output, "Call web_fetch with offset="));
    ASSERT_NULL(strstr(r.output, "Content truncated at "));
    ASSERT_TRUE(wf_footer_offset(r.output) > 0);
    ASSERT_NULL(strstr(r.output, "2 MiB fetch limit"));
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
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
    ASSERT_NOT_NULL(strstr(r.output, "exceeded the 2 MiB fetch limit"));
    ASSERT_NULL(strstr(r.output, "Content truncated at "));
    ASSERT_TRUE(wf_footer_offset(r.output) < 0);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_ts_stop(s);
    free(resp);
}

/* When the raw body cap and the output cap both bite, the result names
 * the fetch limit and offers no offset: the bytes past 2 MiB were never
 * received, so no continuation exists. */
static void test_web_fetch_body_cap_beats_offset(void)
{
    const size_t n = 2u * 1024u * 1024u + 1000u;
    char *resp = malloc(n + 256);
    ASSERT_NOT_NULL(resp);
    size_t off = (size_t)snprintf(
        resp, n + 256,
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        n);
    memset(resp + off, 'a', n);
    off += n;
    resp[off] = '\0';

    const NmTsRound rs[] = { { .reply = resp, .close_after_reply = 1 } };
    NmTsServer *s = wf_start(rs, 1);
    ASSERT_NOT_NULL(s);
    char base[64];
    base_for(nm_ts_port(s), base, sizeof(base));
    char args[160];
    snprintf(args, sizeof(args), "{\"url\":\"%s/bigtext\"}", base);

    wf_set_max_output(512);
    NmToolset *ts = nm_toolset_new_defaults();
    NmToolResult r = wf_drive(s, ts, args);
    wf_clear_max_output();
    ASSERT_EQ(r.status, NM_TOOL_OK);
    ASSERT_NOT_NULL(strstr(r.output, "exceeded the 2 MiB fetch limit"));
    ASSERT_NULL(strstr(r.output, "Call web_fetch with offset="));
    ASSERT_TRUE(wf_footer_offset(r.output) < 0);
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
            nm_ts_wait_src(s, &src, 5);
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
    RUN_TEST(test_web_fetch_json_paging_lands_on_lines);
    RUN_TEST(test_web_fetch_json_vendor_type_and_xml_verbatim);
    RUN_TEST(test_web_fetch_charset_decode);
    RUN_TEST(test_web_fetch_unsupported_charset_note);
    RUN_TEST(test_web_fetch_shift_jis_decodes);
    RUN_TEST(test_web_fetch_euc_jp_decodes);
    RUN_TEST(test_web_fetch_big5_decodes);
    RUN_TEST(test_web_fetch_euc_kr_decodes);
    RUN_TEST(test_web_fetch_gb18030_decodes);
    RUN_TEST(test_web_fetch_xml_declaration_charset);
    RUN_TEST(test_web_fetch_landmark_retry);
    RUN_TEST(test_web_fetch_linkfarm_retry);
    RUN_TEST(test_web_fetch_linkfarm_retry_stable_across_offsets);
    RUN_TEST(test_web_fetch_duplicate_table_fallback);
    RUN_TEST(test_web_fetch_duplicate_table_stable_across_offsets);
    RUN_TEST(test_web_fetch_missing_content_type);
    RUN_TEST(test_web_fetch_unsupported_content_type);
    RUN_TEST(test_web_fetch_follows_relative_redirect);
    RUN_TEST(test_web_fetch_redirect_cap);
    RUN_TEST(test_web_fetch_http_error_reports_body);
    RUN_TEST(test_web_fetch_empty_error_body);
    RUN_TEST(test_web_fetch_unknown_status_has_no_reason);
    RUN_TEST(test_web_fetch_offset_args);
    RUN_TEST(test_web_fetch_offset_text_paging);
    RUN_TEST(test_web_fetch_offset_html_paging);
    RUN_TEST(test_web_fetch_offset_landmark_paging);
    RUN_TEST(test_web_fetch_paging_snaps_to_line);
    RUN_TEST(test_web_fetch_paging_without_newlines_raw_cuts);
    RUN_TEST(test_web_fetch_paging_does_not_tear_a_link);
    RUN_TEST(test_web_fetch_offset_past_end);
    RUN_TEST(test_web_fetch_offset_past_end_on_html);
    RUN_TEST(test_web_fetch_offset_zero_is_unchanged);
    RUN_TEST(test_web_fetch_offset_in_status_line);
    RUN_TEST(test_web_fetch_request_headers);
    RUN_TEST(test_web_fetch_markdown_passthrough);
    RUN_TEST(test_web_fetch_empty_body);
    RUN_TEST(test_web_fetch_empty_body_status_shapes);
    RUN_TEST(test_web_fetch_page_without_text);
    RUN_TEST(test_web_fetch_output_truncation);
    RUN_TEST(test_web_fetch_footer_names_total);
    RUN_TEST(test_web_fetch_footer_total_unknown_when_capped);
    RUN_TEST(test_web_fetch_footer_reserve_is_exact);
    RUN_TEST(test_web_fetch_body_cap_truncates);
    RUN_TEST(test_web_fetch_body_cap_beats_offset);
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
