/* The DNS host encoder (src/idna.c): RFC 3492 punycode for a label that
 * carries a non-ASCII byte, byte-exact passthrough for an all-ASCII host,
 * and the refusals (malformed UTF-8, empty/over-long label, over-long
 * host, too-small output). Pure strings: no nacre, no socket, no tables. */

#include "idna.h"

#include <stdio.h>
#include <string.h>

#include "test_helpers.h"

/* Encode and compare; `cap` is the whole output buffer. */
static void expect_host(const char *host, const char *want)
{
    char out[320];
    ASSERT_EQ(nm_idna_host(host, strlen(host), out, sizeof(out)), 0);
    ASSERT_STR_EQ(out, want);
}

static void test_idna_punycode_vectors(void)
{
    expect_host("bücher", "xn--bcher-kva");
    expect_host("münchen", "xn--mnchen-3ya");
    /* The label's ASCII letters are lowercased before encoding. */
    expect_host("Bücher", "xn--bcher-kva");
    expect_host("例え", "xn--r8jz45g");
    expect_host("日本語", "xn--wgv71a119e");
    expect_host("www.bücher.de", "www.xn--bcher-kva.de");
}

static void test_idna_ascii_passthrough(void)
{
    /* An all-ASCII host keeps its case and its bytes. */
    expect_host("Example.COM", "Example.COM");
    expect_host("127.0.0.1", "127.0.0.1");
    expect_host("a-b", "a-b");
    expect_host("host.", "host.");
    expect_host("example.com.", "example.com.");
    /* The root dot survives an encoded name too. */
    expect_host("bücher.de.", "xn--bcher-kva.de.");
}

static void test_idna_refusals(void)
{
    char out[320];
    /* Empty and doubled labels, a leading dot. */
    ASSERT_EQ(nm_idna_host("", 0, out, sizeof(out)), -1);
    ASSERT_EQ(nm_idna_host(".example.com", 12, out, sizeof(out)), -1);
    ASSERT_EQ(nm_idna_host("a..b", 4, out, sizeof(out)), -1);
    ASSERT_EQ(nm_idna_host("bücher..de", strlen("bücher..de"), out,
                           sizeof(out)),
              -1);
    /* Malformed UTF-8 in a label: a lone continuation byte, a truncated
     * two-byte sequence, a NUL. */
    ASSERT_EQ(nm_idna_host("a\xff.com", 7, out, sizeof(out)), -1);
    ASSERT_EQ(nm_idna_host("a\xc3", 2, out, sizeof(out)), -1);
    ASSERT_EQ(nm_idna_host("a\0b.com", 7, out, sizeof(out)), -1);
    /* A label over 63 bytes after encoding: 60 "ü" is xn-- plus 60. */
    char big[200];
    size_t off = 0;
    for (int i = 0; i < 60; i++)
        off += (size_t)snprintf(big + off, sizeof(big) - off, "ü");
    ASSERT_EQ(nm_idna_host(big, off, out, sizeof(out)), -1);
    /* 30 of them encode to 36 bytes and pass. */
    off = 0;
    for (int i = 0; i < 30; i++)
        off += (size_t)snprintf(big + off, sizeof(big) - off, "ü");
    ASSERT_EQ(nm_idna_host(big, off, out, sizeof(out)), 0);
    ASSERT_TRUE(strncmp(out, "xn--", 4) == 0);
    ASSERT_EQ(strlen(out), (size_t)36);
    /* A 64-byte ASCII label is over the limit too. */
    char ascii[70];
    memset(ascii, 'a', 64);
    memcpy(ascii + 64, ".de", 4);
    ASSERT_EQ(nm_idna_host(ascii, 67, out, sizeof(out)), -1);
    /* A 255-byte name is over the 253 limit (a trailing dot is free). */
    char host[300];
    off = 0;
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 63; j++)
            host[off++] = 'a';
        if (i < 3)
            host[off++] = '.';
    }
    ASSERT_EQ(off, (size_t)255);
    ASSERT_EQ(nm_idna_host(host, off, out, sizeof(out)), -1);
    /* The output buffer is respected: one byte short of the result. */
    ASSERT_EQ(nm_idna_host("bücher.de", strlen("bücher.de"), out,
                           strlen("xn--bcher-kva.de")),
              -1);
    ASSERT_EQ(nm_idna_host("bücher.de", strlen("bücher.de"), out,
                           strlen("xn--bcher-kva.de") + 1),
              0);
}

int main(void)
{
    printf("test_idna:\n");
    RUN_TEST(test_idna_punycode_vectors);
    RUN_TEST(test_idna_ascii_passthrough);
    RUN_TEST(test_idna_refusals);
    TEST_SUMMARY();
}
