/* test_url.c - the pure URL module (src/url.c): the authority split,
 * the path-prefix helper, the http-scheme check and the reference
 * resolver. Canned strings only: no network, no nacre, no config. */

#include "url.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_helpers.h"

static void test_url_absolute_and_fragment(void)
{
    NmStrBuf o = { 0 };
    ASSERT_EQ(nm_url_resolve(NULL, "HTTPS://Example.com:8080/a?b=1#frag",
                             &o),
              0);
    ASSERT_STR_EQ(o.p, "https://Example.com:8080/a?b=1");
    ASSERT_EQ(nm_url_resolve(NULL, "http://host", &o), 0);
    ASSERT_STR_EQ(o.p, "http://host/");
    ASSERT_EQ(nm_url_resolve(NULL, "http://host?q=1", &o), 0);
    ASSERT_STR_EQ(o.p, "http://host/?q=1");
    nm_strbuf_free(&o);
}

static void test_url_relative_resolution(void)
{
    NmStrBuf o = { 0 };
    const char *base = "https://example.com/a/b/page.html?x=1#f";
    ASSERT_EQ(nm_url_resolve(base, "/root/p?q=2", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/root/p?q=2");
    ASSERT_EQ(nm_url_resolve(base, "//cdn.example.org/lib.js", &o), 0);
    ASSERT_STR_EQ(o.p, "https://cdn.example.org/lib.js");
    ASSERT_EQ(nm_url_resolve(base, "rel.html", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/b/rel.html");
    ASSERT_EQ(nm_url_resolve(base, "../up.html", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/up.html");
    ASSERT_EQ(nm_url_resolve(base, "./same", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/b/same");
    ASSERT_EQ(nm_url_resolve(base, "?q=3", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/b/page.html?q=3");
    ASSERT_EQ(nm_url_resolve(base, "#other", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/b/page.html?x=1");
    ASSERT_EQ(nm_url_resolve(base, "", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/a/b/page.html?x=1");
    ASSERT_EQ(nm_url_resolve("http://h/dir/sub/", "file.txt", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/dir/sub/file.txt");
    ASSERT_EQ(nm_url_resolve("http://h", "a", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/a");
    ASSERT_EQ(nm_url_resolve("http://h", "?q", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/?q");
    nm_strbuf_free(&o);
}

/* An IRI resolves to the ASCII URI a request line carries: a non-ASCII
 * host becomes its A-labels, a non-ASCII path or query is
 * percent-encoded, and a host that cannot be encoded refuses the URL. */
static void test_url_iri_is_ascii(void)
{
    NmStrBuf o = { 0 };
    ASSERT_EQ(nm_url_resolve(NULL, "https://bücher.de/", &o), 0);
    ASSERT_STR_EQ(o.p, "https://xn--bcher-kva.de/");
    ASSERT_EQ(nm_url_resolve(NULL, "https://münchen.de/x?y=1", &o), 0);
    ASSERT_STR_EQ(o.p, "https://xn--mnchen-3ya.de/x?y=1");
    ASSERT_EQ(nm_url_resolve(NULL, "https://Bücher.de:8443/x", &o), 0);
    ASSERT_STR_EQ(o.p, "https://xn--bcher-kva.de:8443/x");
    ASSERT_EQ(nm_url_resolve(NULL, "https://example.com/café", &o), 0);
    ASSERT_STR_EQ(o.p, "https://example.com/caf%C3%A9");
    ASSERT_EQ(nm_url_resolve(NULL, "https://example.com/日本?q=語", &o), 0);
    ASSERT_STR_EQ(o.p,
                  "https://example.com/%E6%97%A5%E6%9C%AC?q=%E8%AA%9E");
    /* A bracketed IPv6 literal is not a host to encode. */
    ASSERT_EQ(nm_url_resolve(NULL, "http://[2606:4700:4700::1111]/", &o), 0);
    ASSERT_STR_EQ(o.p, "http://[2606:4700:4700::1111]/");
    /* A relative reference against an IDN base keeps the encoded host. */
    ASSERT_EQ(nm_url_resolve("https://bücher.de/a/b", "c", &o), 0);
    ASSERT_STR_EQ(o.p, "https://xn--bcher-kva.de/a/c");
    /* An encodable-looking host that is not representable refuses. */
    ASSERT_EQ(nm_url_resolve(NULL, "https://bücher..de/x", &o), -1);
    ASSERT_EQ(o.len, 0);
    ASSERT_EQ(nm_url_resolve(NULL, "https://a\xff.com/x", &o), -1);
    ASSERT_EQ(o.len, 0);
    nm_strbuf_free(&o);
}

static void test_url_dot_segments(void)
{
    NmStrBuf o = { 0 };
    ASSERT_EQ(nm_url_resolve("http://h/", "../../../x", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/x");
    ASSERT_EQ(nm_url_resolve("http://h/a/b/c", "../../d", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/d");
    ASSERT_EQ(nm_url_resolve("http://h/a/./b", "../c", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/c");
    ASSERT_EQ(nm_url_resolve("http://h/a/b/", "..", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/a/");
    ASSERT_EQ(nm_url_resolve("http://h/a/b/", ".", &o), 0);
    ASSERT_STR_EQ(o.p, "http://h/a/b/");
    nm_strbuf_free(&o);
}

static void test_url_refusals(void)
{
    NmStrBuf o = { 0 };
    const char *base = "https://example.com/page";
    ASSERT_EQ(nm_url_resolve(base, "javascript:alert(1)", &o), -1);
    ASSERT_NULL(o.p); /* reset on failure */
    ASSERT_EQ(nm_url_resolve(base, "mailto:a@b", &o), -1);
    ASSERT_EQ(nm_url_resolve(base, "a b", &o), -1);
    ASSERT_EQ(nm_url_resolve(base, "http://u:p@h/x", &o), -1);
    ASSERT_EQ(nm_url_resolve(NULL, "ftp://h/x", &o), -1);
    ASSERT_EQ(nm_url_resolve(NULL, "relative", &o), -1);
    ASSERT_EQ(nm_url_resolve("ftp://h/", "x", &o), -1);
    ASSERT_EQ(nm_url_resolve(base, "x\r\nHeader: 1", &o), -1);
    nm_strbuf_free(&o);
}

/* The authority split: a bracketed IPv6 literal must survive, because
 * "http://[::1]:8080/v1" is the only way to point an endpoint at a v6
 * host (and the only way a test can drive one address). */
static void test_url_split_accepts_bracketed_ipv6(void)
{
    char host[256];
    int port = 0;
    const char *path = NULL;
    NmTransportMode mode = NM_TRANSPORT_PLAIN;

    ASSERT_EQ(nm_url_split("http://[2001:db8:dead::1]:9/v1", host,
                           sizeof(host), &port, &mode, &path),
              0);
    ASSERT_STR_EQ(host, "2001:db8:dead::1");
    ASSERT_EQ(port, 9);
    ASSERT_EQ(mode, NM_TRANSPORT_PLAIN);
    ASSERT_STR_EQ(path, "/v1");

    /* TLS + the scheme's default port, bracketed literal. */
    ASSERT_EQ(nm_url_split("https://[::1]/v1", host, sizeof(host), &port,
                           &mode, &path),
              0);
    ASSERT_STR_EQ(host, "::1");
    ASSERT_EQ(port, 443);
    ASSERT_EQ(mode, NM_TRANSPORT_TLS);
    ASSERT_STR_EQ(path, "/v1");

    /* Plain host:port still splits on the colon. */
    ASSERT_EQ(nm_url_split("http://127.0.0.1:8123/v1", host, sizeof(host),
                           &port, &mode, &path),
              0);
    ASSERT_STR_EQ(host, "127.0.0.1");
    ASSERT_EQ(port, 8123);
    ASSERT_STR_EQ(path, "/v1");

    /* No path: the borrowed pointer names the terminating empty string. */
    ASSERT_EQ(nm_url_split("http://example.org", host, sizeof(host), &port,
                           &mode, &path),
              0);
    ASSERT_STR_EQ(host, "example.org");
    ASSERT_EQ(port, 80);
    ASSERT_STR_EQ(path, "");

    /* Malformed brackets are refused, not silently half-parsed. */
    ASSERT_TRUE(nm_url_split("http://[::1/v1", host, sizeof(host), &port,
                             &mode, NULL) != 0);
    ASSERT_TRUE(nm_url_split("http://[]:80/v1", host, sizeof(host), &port,
                             &mode, NULL) != 0);

    /* Strict port: non-digits, overflow and trailing junk are refused. */
    ASSERT_TRUE(nm_url_split("http://h:abc/v1", host, sizeof(host), &port,
                             &mode, NULL) != 0);
    ASSERT_TRUE(nm_url_split("http://h:65536/v1", host, sizeof(host), &port,
                             &mode, NULL) != 0);
    ASSERT_TRUE(nm_url_split("http://h:80x/v1", host, sizeof(host), &port,
                             &mode, NULL) != 0);
    ASSERT_TRUE(nm_url_split("ftp://h/v1", host, sizeof(host), &port, &mode,
                             NULL) != 0);
    ASSERT_TRUE(nm_url_split(NULL, host, sizeof(host), &port, &mode, NULL) !=
                0);
}

/* A host carrying a non-ASCII label splits to its A-labels, the same
 * encoding the URL resolver gives a link's host; a host that cannot be
 * encoded, or does not fit the caller's buffer, is refused. */
static void test_url_split_punycodes_host(void)
{
    char host[256];
    int port = 0;
    NmTransportMode mode = NM_TRANSPORT_PLAIN;

    ASSERT_EQ(nm_url_split("https://bücher.de/v1", host, sizeof(host), &port,
                           &mode, NULL),
              0);
    ASSERT_STR_EQ(host, "xn--bcher-kva.de");
    ASSERT_EQ(port, 443);
    ASSERT_EQ(mode, NM_TRANSPORT_TLS);

    ASSERT_EQ(nm_url_split("http://münchen.de:8080/v1", host, sizeof(host),
                           &port, &mode, NULL),
              0);
    ASSERT_STR_EQ(host, "xn--mnchen-3ya.de");
    ASSERT_EQ(port, 8080);

    /* A host that is not representable is refused, not passed through. */
    ASSERT_TRUE(nm_url_split("http://bücher..de/v1", host, sizeof(host),
                             &port, &mode, NULL) != 0);
    /* A buffer too small for the encoded host is refused. */
    char tiny[8];
    ASSERT_TRUE(nm_url_split("https://bücher.de/v1", tiny, sizeof(tiny),
                             &port, &mode, NULL) != 0);
}

static void test_url_path_prefix(void)
{
    ASSERT_STR_EQ(nm_url_path_prefix("https://api.example.com/v1"),
                  "/v1");
    ASSERT_STR_EQ(nm_url_path_prefix("https://api.example.com"), "");
    ASSERT_STR_EQ(nm_url_path_prefix("http://127.0.0.1:9/a/b?c=1"),
                  "/a/b?c=1");
    ASSERT_STR_EQ(nm_url_path_prefix("not a url"), "");
    ASSERT_STR_EQ(nm_url_path_prefix(NULL), "");
}

static void test_url_http_scheme(void)
{
    ASSERT_EQ(nm_url_http_scheme("http://example.com"), 1);
    ASSERT_EQ(nm_url_http_scheme("https://example.com"), 1);
    ASSERT_EQ(nm_url_http_scheme("HTTP://example.com"), 1);
    ASSERT_EQ(nm_url_http_scheme("HtTpS://example.com"), 1);
    ASSERT_EQ(nm_url_http_scheme("ftp://example.com"), 0);
    ASSERT_EQ(nm_url_http_scheme("httpss://example.com"), 0);
    ASSERT_EQ(nm_url_http_scheme("example.com"), 0);
    ASSERT_EQ(nm_url_http_scheme(""), 0);
    ASSERT_EQ(nm_url_http_scheme(NULL), 0);
}

int main(void)
{
    printf("test_url:\n");
    RUN_TEST(test_url_absolute_and_fragment);
    RUN_TEST(test_url_relative_resolution);
    RUN_TEST(test_url_iri_is_ascii);
    RUN_TEST(test_url_dot_segments);
    RUN_TEST(test_url_refusals);
    RUN_TEST(test_url_split_accepts_bracketed_ipv6);
    RUN_TEST(test_url_split_punycodes_host);
    RUN_TEST(test_url_path_prefix);
    RUN_TEST(test_url_http_scheme);
    TEST_SUMMARY();
}
