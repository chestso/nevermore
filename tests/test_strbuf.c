/* The shared growable byte buffer (src/strbuf.c): the reuse contract
 * (reset keeps the allocation), byte-exact appends (embedded NULs
 * included), geometric growth, detach, and the sticky OOM latch.
 * Pure C: no src dependency beyond the module, no nacre, no socket. */

#include "strbuf.h"

#include <stdint.h>

#include "test_helpers.h"

static void test_empty_buffer(void)
{
    NmStrBuf b = { 0 };
    ASSERT_TRUE(nm_strbuf_ok(&b));
    ASSERT_EQ(b.len, 0);
    ASSERT_NULL(b.p);
    ASSERT_NULL(nm_strbuf_detach(&b));
    nm_strbuf_free(&b);
}

static void test_appends_and_terminates(void)
{
    NmStrBuf b = { 0 };
    nm_strbuf_puts(&b, "hello");
    nm_strbuf_putc(&b, ' ');
    nm_strbuf_add(&b, "world", 5);
    ASSERT_TRUE(nm_strbuf_ok(&b));
    ASSERT_EQ(b.len, 11);
    ASSERT_STR_EQ(b.p, "hello world");
    /* Embedded NULs are kept; the buffer stays NUL-terminated at len. */
    static const char with_nul[3] = { 'a', '\0', 'b' };
    nm_strbuf_add(&b, with_nul, sizeof(with_nul));
    ASSERT_EQ(b.len, 14);
    ASSERT_EQ(b.p[11], 'a');
    ASSERT_EQ(b.p[12], '\0');
    ASSERT_EQ(b.p[13], 'b');
    ASSERT_EQ(b.p[14], '\0');
    nm_strbuf_free(&b);
}

static void test_reset_keeps_capacity(void)
{
    NmStrBuf b = { 0 };
    nm_strbuf_puts(&b, "first");
    char *before = b.p;
    size_t cap = b.cap;
    ASSERT_NOT_NULL(before);
    nm_strbuf_reset(&b);
    ASSERT_EQ(b.len, 0);
    ASSERT_TRUE(b.p == before);
    ASSERT_EQ(b.cap, cap);
    ASSERT_STR_EQ(b.p, "");
    nm_strbuf_puts(&b, "second");
    ASSERT_TRUE(b.p == before); /* reused, not reallocated */
    ASSERT_STR_EQ(b.p, "second");
    nm_strbuf_free(&b);
}

static void test_grows_geometrically(void)
{
    NmStrBuf b = { 0 };
    char chunk[100];
    memset(chunk, 'x', sizeof(chunk));
    for (int i = 0; i < 1000; i++)
        nm_strbuf_add(&b, chunk, sizeof(chunk));
    ASSERT_TRUE(nm_strbuf_ok(&b));
    ASSERT_EQ(b.len, 100000);
    ASSERT_TRUE(b.cap >= b.len + 1);
    ASSERT_EQ(b.p[b.len], '\0');
    ASSERT_EQ(b.p[0], 'x');
    ASSERT_EQ(b.p[99999], 'x');
    nm_strbuf_free(&b);
}

static void test_detach_hands_over(void)
{
    NmStrBuf b = { 0 };
    nm_strbuf_puts(&b, "body");
    char *p = nm_strbuf_detach(&b);
    ASSERT_NOT_NULL(p);
    ASSERT_STR_EQ(p, "body");
    ASSERT_NULL(b.p);
    ASSERT_EQ(b.len, 0);
    ASSERT_EQ(b.cap, 0);
    /* The reset buffer is usable again. */
    nm_strbuf_puts(&b, "next");
    ASSERT_STR_EQ(b.p, "next");
    free(p);
    nm_strbuf_free(&b);
}

static void test_oom_latch(void)
{
    NmStrBuf b = { 0 };
    nm_strbuf_puts(&b, "keep");
    ASSERT_EQ(nm_strbuf_grow(&b, SIZE_MAX), -1);
    ASSERT_FALSE(nm_strbuf_ok(&b));
    /* Later appends are no-ops: the content before the failure stands. */
    nm_strbuf_puts(&b, " dropped");
    ASSERT_STR_EQ(b.p, "keep");
    ASSERT_EQ(b.len, 4);
    ASSERT_EQ(nm_strbuf_grow(&b, 1), -1);
    /* reset clears the latch for the next use of the same buffer. */
    nm_strbuf_reset(&b);
    ASSERT_TRUE(nm_strbuf_ok(&b));
    ASSERT_EQ(b.len, 0);
    nm_strbuf_free(&b);
}

int main(void)
{
    printf("test_strbuf:\n");
    RUN_TEST(test_empty_buffer);
    RUN_TEST(test_appends_and_terminates);
    RUN_TEST(test_reset_keeps_capacity);
    RUN_TEST(test_grows_geometrically);
    RUN_TEST(test_detach_hands_over);
    RUN_TEST(test_oom_latch);
    TEST_SUMMARY();
}
