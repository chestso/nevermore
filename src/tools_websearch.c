/* tools_websearch.c - web_search: a local SearXNG query tool
 *
 * GET {base}/search?q=<q>&format=json
 * from a local SearXNG instance, normalize the JSON into a markdown
 * list of results (engine + score on each, so the model can weigh
 * relevance), sort by score, dedup by URL, cap at max_results, and
 * append the instance's infoboxes/suggestions. No regex anywhere: the
 * URL builder, the encoder and the JSON walk are character-level
 * scans.
 *
 * Process-backed (the event-driven principle): the query runs in the
 * hidden tool worker (tool_worker.c), where the request is a synchronous
 * nm_drive_run pump over the transport's async step machine, bounded by
 * the same per-request budget (`searxng_timeout`) end to end. The parent
 * only polls the worker's response pipe; its total deadline kills the
 * worker as the backstop and its timeout hook applies the reachability
 * latch. No async phase machine lives in the parent.
 *
 * Reachability gating: the first request is the probe. An
 * unreachable instance or a timeout sets the store's `searxng_enabled`
 * RUNTIME value to `off`, so later calls short-circuit with no HTTP
 * request — a dead server must not be hammered on every tool round,
 * and /config shows (and resets) the self-disabling. A success leaves
 * it on; a changed endpoint (the store's `searxng` value differs from
 * the one last probed) clears the latch for a fresh probe. An HTTP
 * STATUS response never latches: the instance answered, so it IS
 * reachable, and a 400/403/429 is about the one request that earned
 * it (the status latch was how a malformed request line — see below —
 * turned into a session-long "SearXNG is unreachable"). The URL and
 * the enabled bool are resolved from the config store at the point of
 * use (no store = the built-in default URL, enabled); the parent keeps
 * only the endpoint the current latch belongs to (`g_probed_url`), so a
 * changed endpoint re-arms the probe.
 *
 * A request line is not a fixed-size thing: the query is
 * percent-encoded (3 bytes per byte of UTF-8, so a Thai or Japanese
 * query is ~3x its character count) and rides the URL, and the
 * transport formats the request line at its exact length — it used to
 * cut it at 511 bytes, which is exactly the HTTP 400 this tool used
 * to see on a long non-ASCII query.
 *
 * Memory: one connection + one growing body buffer per call in the
 * worker; the parsed JSON is freed at the end. The worker exits after
 * the result, so nothing is held across calls.
 */

/* winsock2.h must precede <windows.h>, which clock.h pulls in. */
#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#include <sys/time.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "conf.h"          /* the store the tool reads (no proxies) */
#include "openai_client.h" /* nm_openai_split_url: the ONE URL parser */
#include "tool_runner.h"
#include "tools.h"
#include "tools_internal.h"
#include "transport.h"
#include "clock.h" /* the request budget's deadline */
#include "drive.h" /* nm_drive_run (the worker-side bounded pump) */

#define NM_WEBSEARCH_DEFAULT_URL         "http://127.0.0.1:8888"
#define NM_WEBSEARCH_DEFAULT_MAX_RESULTS 8
#define NM_WEBSEARCH_MAX_RESULTS         8 /* the default cap */
#define NM_WEBSEARCH_BODY_MAX            (4u * 1024u * 1024u)
#define NM_WEBSEARCH_URL_MAX             1024

/* The endpoint we last probed. The latch we keep is a "when", not a
 * "what": the URL itself is resolved from the store, but we remember
 * which one the current `searxng_enabled=off` latch belongs to, so a
 * newly pointed endpoint gets a fresh probe (the latch is dropped). */
static char g_probed_url[NM_WEBSEARCH_URL_MAX];

/* ---------------------------------------------------------------- */
/* Runtime knobs (resolved from the store, never copied)             */
/* ---------------------------------------------------------------- */

/* The effective endpoint: the store's `searxng` value, else the
 * built-in default. */
const char *nm_tool_web_search_base_url(void)
{
    NmConfig *c = nm_config_store();
    const char *v = c ? nm_config_resolve(c, NM_CFG_KEY_SEARXNG, NULL)
                      : NULL;
    return (v && *v) ? v : NM_WEBSEARCH_DEFAULT_URL;
}

/* May web_search run? The store's `searxng_enabled` bool, default on. */
int nm_tool_web_search_enabled(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_bool(c, NM_CFG_KEY_SEARXNG_ENABLED, 1) : 1;
}

/* The per-request budget in ms: the store's `searxng_timeout`, else the
 * built-in default (no store = the default, exactly as the URL). */
int nm_tool_web_search_timeout_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_int(c, NM_CFG_KEY_SEARXNG_TIMEOUT,
                                     NM_WEBSEARCH_DEFAULT_TIMEOUT_MS)
             : NM_WEBSEARCH_DEFAULT_TIMEOUT_MS;
}

/* Record that the instance did not answer: latch `searxng_enabled=off`
 * on the store's RUNTIME layer (visible to /config, resettable, never
 * persisted). No store = nothing to latch (headless/test with no
 * config). */
static void ws_mark_unreachable(void)
{
    NmConfig *c = nm_config_store();
    if (c)
        nm_config_runtime_set(c, NM_CFG_KEY_SEARXNG_ENABLED, "off");
}

/* A new endpoint deserves a fresh probe: if the configured URL differs
 * from the one the latch belongs to, drop the self-disabling and
 * remember the new one. */
static void ws_note_endpoint(const char *url)
{
    if (strcmp(url, g_probed_url) == 0)
        return;
    /* A changed endpoint re-arms the SELF-disabling latch. On the first
     * call there is no endpoint memory yet: a user-set `searxng_enabled=off`
     * must survive, so only a real change (a previously probed URL) clears
     * it. */
    if (g_probed_url[0]) {
        NmConfig *c = nm_config_store();
        if (c)
            nm_config_runtime_clear(c, NM_CFG_KEY_SEARXNG_ENABLED);
    }
    snprintf(g_probed_url, sizeof(g_probed_url), "%s", url);
}

/* ---------------------------------------------------------------- */
/* Small growable byte buffer (per call, freed with the call)        */
/* ---------------------------------------------------------------- */

typedef struct Buf
{
    char *p;
    size_t len, cap;
} Buf;

static int buf_grow(Buf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap)
        return 0;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < b->len + extra + 1)
        ncap *= 2;
    char *np = realloc(b->p, ncap);
    if (!np)
        return -1;
    b->p = np;
    b->cap = ncap;
    return 0;
}

static void buf_add(Buf *b, const char *s, size_t n)
{
    if (!s || n == 0 || buf_grow(b, n) != 0)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void buf_puts(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }

static void buf_addc(Buf *b, char c) { buf_add(b, &c, 1); }

/* Percent-encode with the RFC 3986 unreserved set untouched (and a
 * space as %20, not a '+': SearXNG takes the query verbatim). */
static void buf_add_encoded(Buf *b, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
            c == '~') {
            buf_addc(b, (char)c);
        } else {
            char esc[3] = { '%', hex[c >> 4], hex[c & 0x0F] };
            buf_add(b, esc, 3);
        }
    }
}

/* ---------------------------------------------------------------- */
/* URL build / parse                                                 */
/* ---------------------------------------------------------------- */

/* "{base}/search?q=<enc>&format=json[&categories=..][&engines=..]".
 * A trailing slash on the base is folded so a path prefix still yields
 * exactly one separator. Heap text (caller frees). */
static char *build_url(const char *base, const char *query,
                       const char *categories, const char *engines)
{
    Buf b = { 0 };
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/')
        blen--;
    buf_add(&b, base, blen);
    buf_puts(&b, "/search?q=");
    buf_add_encoded(&b, query);
    buf_puts(&b, "&format=json");
    if (categories && *categories) {
        buf_puts(&b, "&categories=");
        buf_add_encoded(&b, categories);
    }
    if (engines && *engines) {
        buf_puts(&b, "&engines=");
        buf_add_encoded(&b, engines);
    }
    return b.p; /* NULL on OOM */
}

/* ---------------------------------------------------------------- */
/* Response normalization (search-result rendering)                  */
/* ---------------------------------------------------------------- */

static double score_of(const NmJson *r)
{
    const NmJson *s = nm_json_get(r, "score");
    return nm_json_type(s) == NM_JSON_NUMBER ? nm_json_num(s) : 0.0;
}

/* One result block:
 *
 *   Result [engine: E, score: S]:
 *   # TITLE
 *   URL
 *   CONTENT
 */
static void format_block(Buf *b, const NmJson *r)
{
    const char *title = nm_json_str(nm_json_get(r, "title"));
    const char *url = nm_json_str(nm_json_get(r, "url"));
    const char *content = nm_json_str(nm_json_get(r, "content"));

    Buf eng = { 0 };
    const NmJson *es = nm_json_get(r, "engines");
    if (nm_json_type(es) == NM_JSON_ARRAY) {
        for (size_t i = 0; i < nm_json_len(es); i++) {
            const char *en = nm_json_str(nm_json_at(es, i));
            if (!en || !*en)
                continue;
            if (eng.len)
                buf_puts(&eng, ", ");
            buf_puts(&eng, en);
        }
    }
    if (!eng.len) {
        /* simplified payloads carry the singular `engine` */
        const char *en = nm_json_str(nm_json_get(r, "engine"));
        buf_puts(&eng, en && *en ? en : "unknown");
    }

    char sc[32];
    const NmJson *score = nm_json_get(r, "score");
    if (nm_json_type(score) == NM_JSON_NUMBER)
        snprintf(sc, sizeof(sc), "%g", nm_json_num(score));
    else
        snprintf(sc, sizeof(sc), "unknown");

    /* Plain concatenation, not a fixed-scratch format: the engine list
     * comes from the instance and has no length the tool can know (the
     * same shape the transport's request line had). */
    buf_puts(b, "Result [engine: ");
    buf_puts(b, eng.p ? eng.p : "unknown");
    buf_puts(b, ", score: ");
    buf_puts(b, sc);
    buf_puts(b, "]:\n");
    buf_puts(b, "# ");
    buf_puts(b, title ? title : "");
    buf_puts(b, "\n");
    buf_puts(b, url ? url : "");
    buf_puts(b, "\n");
    buf_puts(b, content ? content : "");
    free(eng.p);
}

/* Join a string array's non-empty members with ", " into `b`,
 * prefixed by `label`; nothing when the array is absent/empty. */
static void format_string_array(Buf *b, const char *label, const NmJson *arr)
{
    if (nm_json_type(arr) != NM_JSON_ARRAY)
        return;
    Buf t = { 0 };
    for (size_t i = 0; i < nm_json_len(arr); i++) {
        const char *s = nm_json_str(nm_json_at(arr, i));
        if (!s || !*s)
            continue;
        if (t.len)
            buf_puts(&t, ", ");
        buf_puts(&t, s);
    }
    if (t.len) {
        if (b->len)
            buf_puts(b, "\n\n");
        buf_puts(b, label);
        buf_puts(b, t.p);
    }
    free(t.p);
}

/* SearXNG infoboxes: each entry's `infobox` (or `title`) becomes an
 * "Info: a, b" line. */
static void format_infoboxes(Buf *b, const NmJson *ib)
{
    if (nm_json_type(ib) != NM_JSON_ARRAY)
        return;
    Buf t = { 0 };
    for (size_t i = 0; i < nm_json_len(ib); i++) {
        const NmJson *o = nm_json_at(ib, i);
        const char *title = nm_json_str(nm_json_get(o, "infobox"));
        if (!title || !*title)
            title = nm_json_str(nm_json_get(o, "title"));
        if (!title || !*title)
            continue;
        if (t.len)
            buf_puts(&t, ", ");
        buf_puts(&t, title);
    }
    if (t.len) {
        if (b->len)
            buf_puts(b, "\n\n");
        buf_puts(b, "Info: ");
        buf_puts(b, t.p);
    }
    free(t.p);
}

static void normalize(const NmJson *doc, Buf *b, long max)
{
    const NmJson *raw = nm_json_get(doc, "results");
    size_t n = nm_json_type(raw) == NM_JSON_ARRAY ? nm_json_len(raw) : 0;

    const NmJson **items = n ? malloc(n * sizeof(*items)) : NULL;
    double *scores = n ? malloc(n * sizeof(*scores)) : NULL;
    if (n && (!items || !scores)) {
        free(items);
        free(scores);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        items[i] = nm_json_at(raw, i);
        scores[i] = items[i] ? score_of(items[i]) : 0.0;
    }
    /* Stable insertion sort, descending by score (ties keep result
     * order). */
    for (size_t i = 1; i < n; i++) {
        const NmJson *it = items[i];
        double sc = scores[i];
        size_t j = i;
        while (j > 0 && scores[j - 1] < sc) {
            items[j] = items[j - 1];
            scores[j] = scores[j - 1];
            j--;
        }
        items[j] = it;
        scores[j] = sc;
    }

    /* Dedup by URL keeping the highest score (the sorted order makes
     * the first occurrence the best), capped at `max`. */
    const char **seen = NULL;
    size_t nseen = 0, cap_seen = 0;
    for (size_t i = 0; i < n && (long)nseen < max; i++) {
        const NmJson *r = items[i];
        if (!r)
            continue;
        const char *url = nm_json_str(nm_json_get(r, "url"));
        int dup = 0;
        for (size_t k = 0; k < nseen; k++) {
            if ((!url && !seen[k]) ||
                (url && seen[k] && strcmp(url, seen[k]) == 0)) {
                dup = 1;
                break;
            }
        }
        if (dup)
            continue;
        if (nseen == cap_seen) {
            size_t ncap = cap_seen ? cap_seen * 2 : 8;
            const char **ns = realloc(seen, ncap * sizeof(*ns));
            if (!ns)
                break; /* no room to track more: stop deduping */
            seen = ns;
            cap_seen = ncap;
        }
        seen[nseen++] = url;
        if (b->len)
            buf_puts(b, "\n\n");
        format_block(b, r);
    }
    free(seen);
    free(items);
    free(scores);

    format_infoboxes(b, nm_json_get(doc, "infoboxes"));
    format_string_array(b, "Suggestions: ", nm_json_get(doc, "suggestions"));
}

/* ---------------------------------------------------------------- */
/* Parent-side setup and timeout latch                               */
/* ---------------------------------------------------------------- */

/* A newly pointed endpoint deserves a fresh probe: if the configured URL
 * differs from the one the latch belongs to, drop the self-disabling.
 * Runs in the PARENT before the worker's config snapshot is taken. */
static void ws_prepare(void)
{
    ws_note_endpoint(nm_tool_web_search_base_url());
}

/* The parent's total budget killed the worker (the worker cannot return
 * its own latch): apply the same reachability fact here. */
static void ws_on_timeout(void)
{
    ws_mark_unreachable();
}

/* ---------------------------------------------------------------- */
/* The worker-side bounded drive over the transport step machine     */
/* ---------------------------------------------------------------- */

/* ws_run's request is the async phase machine driven synchronously by
 * nm_drive_run, with searxng_timeout as the TOTAL deadline (the same
 * budget the parent arms around the worker): connect, handshake, send,
 * response head and body all end at it. The worker may block in this
 * pump, but no single wait inside it is unbounded. */
typedef struct
{
    NmConnection *conn;
    Buf *body;
    double deadline;
    int sent; /* request on the wire (phase READING) */
    int failed;
    NmToolResult early;
} WsDrive;

static void ws_drive_fail(WsDrive *d, const char *msg)
{
    nm_tool_result_free(&d->early);
    d->early = nm_tool_result_error(msg);
    d->failed = 1;
}

static int ws_drive_step(void *vp)
{
    WsDrive *d = vp;
    for (;;) {
        if (nm_monotonic_seconds() >= d->deadline) {
            ws_drive_fail(d, "web_search: SearXNG request timed out");
            ws_mark_unreachable();
            return 0;
        }
        if (!d->sent) {
            NmTransportStatus ts = nm_connection_step(d->conn);
            if (ts == NM_TRANSPORT_PENDING)
                return 1;
            if (ts != NM_TRANSPORT_OK) {
                const char *err = nm_connection_last_error(d->conn);
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "web_search: SearXNG unreachable: %s",
                         err && *err ? err : "request failed");
                ws_drive_fail(d, msg);
                ws_mark_unreachable();
                return 0;
            }
            d->sent = 1;
        }
        if (d->body->len >= NM_WEBSEARCH_BODY_MAX) {
            ws_drive_fail(
                d, "web_search: SearXNG response exceeded the size cap");
            ws_mark_unreachable();
            return 0;
        }
        if (buf_grow(d->body, 4096) != 0) {
            ws_drive_fail(d, "web_search: out of memory");
            return 0;
        }
        long n = nm_read_body(d->conn, d->body->p + d->body->len,
                              d->body->cap - d->body->len - 1);
        if (n == NM_READ_WOULD_BLOCK)
            return 1;
        if (n < 0) {
            const char *err = nm_connection_last_error(d->conn);
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "web_search: SearXNG unreachable: %s",
                     err && *err ? err : "read failed");
            ws_drive_fail(d, msg);
            ws_mark_unreachable();
            return 0;
        }
        if (n == 0)
            return 0; /* body complete */
        d->body->len += (size_t)n;
        d->body->p[d->body->len] = '\0';
    }
}

static size_t ws_drive_fill(const void *vp, NmSource *out, size_t cap)
{
    const WsDrive *d = vp;
    if (!cap)
        return 0;
    NmSource src = nm_connection_source(d->conn);
    if (src.handle < 0 || !src.flags)
        return 0;
    out[0] = src;
    return 1;
}

static int ws_drive_wait_ms(const void *vp)
{
    const WsDrive *d = vp;
    int left = nm_until_ms(d->deadline);
    if (left <= 0)
        return 0;
    int cw = nm_connection_wait_ms(d->conn);
    return cw >= 0 && cw < left ? cw : left;
}

/* ---------------------------------------------------------------- */
/* The synchronous tool body (worker side)                           */
/* ---------------------------------------------------------------- */

static NmToolResult ws_run(const char *args_json, NmToolCtx *ctx)
{
    (void)ctx;

    /* Disabled short-circuit: no HTTP request (do not hammer a dead
     * server). The store's `searxng_enabled` is off either because a
     * previous probe failed (the tool latched it) or because the user
     * turned it off — both mean "do not dial". */
    if (!nm_tool_web_search_enabled())
        return nm_tool_result_error(
            "web_search: SearXNG is unreachable (cached for this session); "
            "start the local server or reset searxng_enabled");

    const char *jerr = NULL;
    NmJson *args = args_json && *args_json
                       ? nm_json_parse(args_json, strlen(args_json), &jerr)
                       : NULL;
    if (!args || nm_json_type(args) != NM_JSON_OBJECT) {
        nm_json_free(args);
        return nm_tool_result_error(
            "web_search: arguments are not a JSON object");
    }
    const char *query = nm_json_str(nm_json_get(args, "query"));
    if (!query || !*query) {
        nm_json_free(args);
        return nm_tool_result_error("web_search: missing query");
    }
    long max = NM_WEBSEARCH_DEFAULT_MAX_RESULTS;
    const NmJson *jm = nm_json_get(args, "max_results");
    if (nm_json_type(jm) == NM_JSON_NUMBER) {
        max = (long)nm_json_num(jm);
        if (max < 1)
            max = 1;
        if (max > NM_WEBSEARCH_MAX_RESULTS)
            max = NM_WEBSEARCH_MAX_RESULTS;
    }
    const char *categories = nm_json_str(nm_json_get(args, "categories"));
    const char *engines = nm_json_str(nm_json_get(args, "engines"));

    char *url = build_url(nm_tool_web_search_base_url(), query, categories,
                          engines);
    nm_json_free(args);
    if (!url)
        return nm_tool_result_error("web_search: out of memory");

    char host[256];
    int port = 0;
    NmTransportMode mode = NM_TRANSPORT_PLAIN;
    const char *path = NULL;
    if (nm_openai_split_url(url, host, sizeof(host), &port, &mode, &path) !=
            0 ||
        !path || !*path) {
        char msg[NM_WEBSEARCH_URL_MAX + 64];
        snprintf(msg, sizeof(msg), "web_search: invalid SearXNG URL: %s",
                 nm_tool_web_search_base_url());
        free(url);
        return nm_tool_result_error(msg);
    }

    NmConnectInfo ci;
    ci.status = NM_TRANSPORT_OK;
    ci.detail[0] = '\0';
    NmConnection *conn = nm_connect_async(host, port, mode, &ci);
    if (!conn) {
        char msg[256];
        snprintf(msg, sizeof(msg), "web_search: SearXNG unreachable: %s",
                 ci.detail[0] ? ci.detail : "connect failed");
        ws_mark_unreachable();
        free(url);
        return nm_tool_result_error(msg);
    }

    NmTransportStatus qs =
        nm_request_queue(conn, "GET", path, NULL, 0, NULL, 0);
    free(url); /* the request line was serialized into the connection */
    if (qs != NM_TRANSPORT_OK && qs != NM_TRANSPORT_PENDING) {
        const char *err = nm_connection_last_error(conn);
        char msg[256];
        snprintf(msg, sizeof(msg), "web_search: SearXNG unreachable: %s",
                 err && *err ? err : "request failed");
        ws_mark_unreachable();
        nm_connection_close(conn);
        return nm_tool_result_error(msg);
    }

    Buf body = { 0 };
    WsDrive wd = { 0 };
    wd.conn = conn;
    wd.body = &body;
    wd.deadline = nm_monotonic_seconds() +
                  (double)nm_tool_web_search_timeout_ms() / 1000.0;
    NmDrive drive = { &wd, ws_drive_step, ws_drive_fill, ws_drive_wait_ms,
                      NULL };
    nm_drive_run(&drive);

    /* Capture the status BEFORE the close; nm_response is borrowed from
     * the connection. */
    const NmResponse *resp = nm_response(conn);
    int status = resp ? resp->status : 0;
    nm_connection_close(conn);
    if (wd.failed) {
        free(body.p);
        return wd.early;
    }

    if (status < 200 || status >= 300) {
        char msg[192];
        /* An HTTP status is an ANSWER: the instance is up and talking,
         * so nothing here may latch the reachability cache. 403 is
         * SearXNG's "json is missing from search.formats" refusal. */
        if (status == 403)
            snprintf(msg, sizeof(msg),
                     "web_search: SearXNG refused the JSON output format "
                     "(HTTP 403 — add `json` to search.formats)");
        else
            snprintf(msg, sizeof(msg),
                     "web_search: SearXNG returned HTTP %d", status);
        free(body.p);
        return nm_tool_result_error(msg);
    }
    if (body.len == 0) {
        free(body.p);
        ws_mark_unreachable();
        return nm_tool_result_error(
            "web_search: SearXNG returned an empty response");
    }
    const char *pjerr = NULL;
    NmJson *doc = nm_json_parse(body.p, body.len, &pjerr);
    free(body.p);
    if (!doc) {
        ws_mark_unreachable();
        return nm_tool_result_error(
            "web_search: SearXNG returned malformed JSON");
    }
    Buf out = { 0 };
    normalize(doc, &out, max);
    nm_json_free(doc);
    NmToolResult r = nm_tool_format_result(out.p, 0);
    free(out.p);
    return r;
}

/* ---------------------------------------------------------------- */
/* Vtable                                                            */
/* ---------------------------------------------------------------- */

static const char web_search_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"query\":{\"type\":\"string\",\"description\":\"Search query.\"},"
    "\"max_results\":{\"type\":\"integer\",\"description\":\"Maximum number "
    "of results (1-8, default 8).\"},"
    "\"categories\":{\"type\":\"string\",\"description\":\"Comma-separated "
    "SearXNG categories (e.g. news,science); empty = all.\"},"
    "\"engines\":{\"type\":\"string\",\"description\":\"Comma-separated "
    "SearXNG engines (e.g. duckduckgo,wikipedia); empty = the instance "
    "default.\"}},"
    "\"required\":[\"query\"]}";

/* The wire description from live config: the request budget the tool
 * enforces (`searxng_timeout`). Only the configured value is quoted —
 * never the self-disable latch (`searxng_enabled`), which flips at
 * runtime and would move the request prefix for no reason. */
static void ws_render(const NmTool *tool, NmToolWire *out)
{
    char dur[48];
    nm_tool_fmt_ms(dur, sizeof(dur), nm_tool_web_search_timeout_ms());
    snprintf(out->description, sizeof(out->description),
             "%s. Per-request timeout: %s, a total deadline for the whole "
             "request that cannot be set per call. A timeout or an "
             "unreachable instance disables the tool for the rest of the "
             "session.",
             tool->description, dur);
}

const NmTool nm_tool_web_search = {
    .name = "web_search",
    .description = "Search the web through a local SearXNG instance and "
                   "return ranked result titles, URLs and snippets",
    .emoji = "🌐",
    .params_schema = web_search_schema,
    .render = ws_render,
    .run = ws_run,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .wait_ms = nm_tool_process_wait_ms,
    .end = nm_tool_process_end,
    .prepare = ws_prepare,
    .timeout_ms = nm_tool_web_search_timeout_ms,
    .on_timeout = ws_on_timeout,
};
