/* test_drop.c - the dropped-file paste classifier (src/drop.c).
 *
 * Pure C: the injected stat is a fake, so every shape is a function of
 * the payload bytes and the platform argument. No filesystem, no nacre,
 * no terminal.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drop.h"
#include "test_helpers.h"

/* A fake stat: every path exists unless only_path names one; dir_path
 * reports a directory. */
typedef struct
{
    const char *only_path;
    const char *dir_path;
    int calls;
} FakeFs;

static int fake_stat(void *ud, const char *path, int *is_dir)
{
    FakeFs *f = ud;
    f->calls++;
    if (f->only_path && strcmp(path, f->only_path) != 0)
        return 1;
    if (is_dir)
        *is_dir = (f->dir_path && strcmp(path, f->dir_path) == 0) ? 1 : 0;
    return 0;
}

static size_t parse_payload(const char *payload, size_t len,
                            NmDropPlatform plat, FakeFs *f,
                            NmDropRef out[NM_DROP_MAX_REFS])
{
    NmDropFs fs = { fake_stat, f };
    return nm_drop_parse(payload, len, plat, &fs, out);
}

static size_t parse_str(const char *payload, NmDropPlatform plat, FakeFs *f,
                        NmDropRef out[NM_DROP_MAX_REFS])
{
    return parse_payload(payload, strlen(payload), plat, f, out);
}

typedef struct
{
    const char *payload;
    NmDropPlatform plat;
    size_t want_n;
    const char *want0;
    const char *want1;
} ShapeCase;

static void check_shape(const ShapeCase *c)
{
    FakeFs f = { 0 };
    NmDropRef refs[NM_DROP_MAX_REFS];
    memset(refs, 0, sizeof(refs));
    size_t n = parse_str(c->payload, c->plat, &f, refs);
    ASSERT_EQ(n, c->want_n);
    if (c->want_n >= 1) {
        ASSERT_NOT_NULL(refs[0].path);
        ASSERT_STR_EQ(refs[0].path, c->want0);
    }
    if (c->want_n >= 2) {
        ASSERT_NOT_NULL(refs[1].path);
        ASSERT_STR_EQ(refs[1].path, c->want1);
    }
    nm_drop_refs_free(refs, n);
}

/* Every terminal shape on both platform tokenisers. Where the two
 * differ (single quotes, backslash escapes, doubled quotes, UNC), the
 * expectation follows the active tokeniser. */
static void test_shapes(void)
{
    static const ShapeCase cases[] = {
        /* portty POSIX: shell-quoted words, including '\''. */
        { "'/home/u/my file.png' '/home/u/it'\\''s.txt'", NM_DROP_POSIX, 2,
          "/home/u/my file.png", "/home/u/it's.txt" },
        { "'/home/u/my file.png' '/home/u/it'\\''s.txt'", NM_DROP_WINDOWS, 0,
          NULL, NULL },
        /* portty Windows: "..." with backslashes kept; doubled quotes
         * are an embedded quote on Windows (rejected), quote toggles on
         * POSIX (so the decoded path has no quote and is accepted). */
        { "\"C:\\Users\\u\\a b.png\"", NM_DROP_POSIX, 1,
          "C:\\Users\\u\\a b.png", NULL },
        { "\"C:\\Users\\u\\a b.png\"", NM_DROP_WINDOWS, 1,
          "C:\\Users\\u\\a b.png", NULL },
        { "\"C:\\x\\say \"\"hi\"\".txt\"", NM_DROP_POSIX, 1,
          "C:\\x\\say hi.txt", NULL },
        { "\"C:\\x\\say \"\"hi\"\".txt\"", NM_DROP_WINDOWS, 0, NULL, NULL },
        /* bare absolute path. */
        { "/home/u/a.png", NM_DROP_POSIX, 1, "/home/u/a.png", NULL },
        { "/home/u/a.png", NM_DROP_WINDOWS, 1, "/home/u/a.png", NULL },
        /* backslash-escaped (POSIX only: Windows never escapes). */
        { "/home/u/my\\ file.png", NM_DROP_POSIX, 1, "/home/u/my file.png",
          NULL },
        { "/home/u/my\\ file.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        /* file:// URL, percent-decoded. */
        { "file:///home/u/a%20b.png", NM_DROP_POSIX, 1,
          "/home/u/a b.png", NULL },
        { "file:///home/u/a%20b.png", NM_DROP_WINDOWS, 1,
          "/home/u/a b.png", NULL },
        { "file://localhost/home/u/a.png", NM_DROP_POSIX, 1,
          "/home/u/a.png", NULL },
        { "file://localhost/home/u/a.png", NM_DROP_WINDOWS, 1,
          "/home/u/a.png", NULL },
        { "file://other/home/u/a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "file://other/home/u/a.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "file:///tmp/a%25b.png", NM_DROP_POSIX, 1, "/tmp/a%b.png", NULL },
        { "file:///tmp/a%25b.png", NM_DROP_WINDOWS, 1, "/tmp/a%b.png", NULL },
        { "file:///tmp/a%zz.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "file:///tmp/a%zz.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        /* file:///C:/x keeps its leading slash on POSIX, drops it on
         * Windows. */
        { "file:///C:/x.png", NM_DROP_POSIX, 1, "/C:/x.png", NULL },
        { "file:///C:/x.png", NM_DROP_WINDOWS, 1, "C:/x.png", NULL },
        /* UNC: Windows raw, POSIX single-quoted (raw POSIX \\ collapses
         * to one backslash). */
        { "'\\\\server\\share\\a.png'", NM_DROP_POSIX, 1,
          "\\\\server\\share\\a.png", NULL },
        { "'\\\\server\\share\\a.png'", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "\\\\server\\share\\a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "\\\\server\\share\\a.png", NM_DROP_WINDOWS, 1,
          "\\\\server\\share\\a.png", NULL },
        /* trailing newline/space and a CRLF uri-list. */
        { "/home/u/a.png \r\n", NM_DROP_POSIX, 1, "/home/u/a.png", NULL },
        { "/home/u/a.png \r\n", NM_DROP_WINDOWS, 1, "/home/u/a.png", NULL },
        { "file:///a.png\r\nfile:///b%20c.png\r\n", NM_DROP_POSIX, 2,
          "/a.png", "/b c.png" },
        { "file:///a.png\r\nfile:///b%20c.png\r\n", NM_DROP_WINDOWS, 2,
          "/a.png", "/b c.png" },
        /* A raw uri-list comment line is not stripped by the classifier
         * (the helper strips it), so the paste is not a drop. */
        { "# comment\r\nfile:///a.png\r\n", NM_DROP_POSIX, 0, NULL, NULL },
        { "# comment\r\nfile:///a.png\r\n", NM_DROP_WINDOWS, 0, NULL, NULL },
        /* Observed terminal drops: kitty sends bare paths, LF-separated
         * for a pair, with no quoting or trailing space; ptyxis/VTE
         * sends shell-quoted words with one trailing space. */
        { "/home/u/a.txt\n/home/u/b.txt", NM_DROP_POSIX, 2,
          "/home/u/a.txt", "/home/u/b.txt" },
        { "/home/u/a.txt\n/home/u/b.txt", NM_DROP_WINDOWS, 2,
          "/home/u/a.txt", "/home/u/b.txt" },
        { "/home/u/with space.txt", NM_DROP_POSIX, 0, NULL, NULL },
        { "/home/u/with space.txt", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "/home/u/it's.txt", NM_DROP_POSIX, 0, NULL, NULL },
        { "/home/u/it's.txt", NM_DROP_WINDOWS, 1, "/home/u/it's.txt", NULL },
        { "/home/u/caf\xc3\xa9.txt", NM_DROP_POSIX, 1,
          "/home/u/caf\xc3\xa9.txt", NULL },
        { "/home/u/caf\xc3\xa9.txt", NM_DROP_WINDOWS, 1,
          "/home/u/caf\xc3\xa9.txt", NULL },
        { "'/home/u/plain.txt' ", NM_DROP_POSIX, 1, "/home/u/plain.txt",
          NULL },
        { "'/home/u/plain.txt' ", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/with space.txt' ", NM_DROP_POSIX, 1,
          "/home/u/with space.txt", NULL },
        { "'/home/u/with space.txt' ", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/it'\\''s.txt' ", NM_DROP_POSIX, 1, "/home/u/it's.txt",
          NULL },
        { "'/home/u/it'\\''s.txt' ", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/say\"hi\".txt' ", NM_DROP_POSIX, 0, NULL, NULL },
        { "'/home/u/say\"hi\".txt' ", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/caf\xc3\xa9.txt' ", NM_DROP_POSIX, 1,
          "/home/u/caf\xc3\xa9.txt", NULL },
        { "'/home/u/caf\xc3\xa9.txt' ", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/a.txt' '/home/u/b.txt' ", NM_DROP_POSIX, 2,
          "/home/u/a.txt", "/home/u/b.txt" },
        { "'/home/u/a.txt' '/home/u/b.txt' ", NM_DROP_WINDOWS, 0, NULL,
          NULL },
        /* all-or-nothing rejections. */
        { "a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "a.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "look at /home/u/a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "look at /home/u/a.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/home/u/a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "'/home/u/a.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "\"C:\\Users\\u\\a.png", NM_DROP_POSIX, 0, NULL, NULL },
        { "\"C:\\Users\\u\\a.png", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "''", NM_DROP_POSIX, 0, NULL, NULL },
        { "''", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "", NM_DROP_POSIX, 0, NULL, NULL },
        { "", NM_DROP_WINDOWS, 0, NULL, NULL },
        { " \t\r\n", NM_DROP_POSIX, 0, NULL, NULL },
        { " \t\r\n", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/a\nb.png'", NM_DROP_POSIX, 0, NULL, NULL },
        { "'/a\nb.png'", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "\"C:\\a\nb.png\"", NM_DROP_POSIX, 0, NULL, NULL },
        { "\"C:\\a\nb.png\"", NM_DROP_WINDOWS, 0, NULL, NULL },
        { "'/a\"b.png'", NM_DROP_POSIX, 0, NULL, NULL },
        { "'/a\"b.png'", NM_DROP_WINDOWS, 0, NULL, NULL },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        check_shape(&cases[i]);
}

static void test_ref_count_bound(void)
{
    char payload[4096];
    size_t at = 0;
    for (int i = 0; i < 16; i++)
        at += (size_t)snprintf(payload + at, sizeof(payload) - at, "/f%d ", i);
    FakeFs f = { 0 };
    NmDropRef refs[NM_DROP_MAX_REFS];
    memset(refs, 0, sizeof(refs));
    size_t n = parse_payload(payload, at, NM_DROP_POSIX, &f, refs);
    ASSERT_EQ(n, 16);
    ASSERT_STR_EQ(refs[0].path, "/f0");
    ASSERT_STR_EQ(refs[15].path, "/f15");
    nm_drop_refs_free(refs, n);

    at += (size_t)snprintf(payload + at, sizeof(payload) - at, "/f16 ");
    memset(refs, 0, sizeof(refs));
    n = parse_payload(payload, at, NM_DROP_POSIX, &f, refs);
    ASSERT_EQ(n, 0);
}

static void test_stat_and_dir(void)
{
    FakeFs f = { "/tmp/dir", "/tmp/dir", 0 };
    NmDropRef refs[NM_DROP_MAX_REFS];
    memset(refs, 0, sizeof(refs));
    size_t n = parse_str("/tmp/dir", NM_DROP_POSIX, &f, refs);
    ASSERT_EQ(n, 1);
    ASSERT_EQ(refs[0].is_dir, 1);
    ASSERT_STR_EQ(refs[0].path, "/tmp/dir");
    nm_drop_refs_free(refs, n);

    f.only_path = "/exists.png";
    f.dir_path = NULL;
    memset(refs, 0, sizeof(refs));
    n = parse_str("/exists.png", NM_DROP_POSIX, &f, refs);
    ASSERT_EQ(n, 1);
    ASSERT_EQ(refs[0].is_dir, 0);
    nm_drop_refs_free(refs, n);

    memset(refs, 0, sizeof(refs));
    n = parse_str("/exists.png /missing.png", NM_DROP_POSIX, &f, refs);
    ASSERT_EQ(n, 0);
}

static void test_payload_length(void)
{
    FakeFs f = { 0 };
    NmDropRef refs[NM_DROP_MAX_REFS];
    memset(refs, 0, sizeof(refs));

    /* An embedded NUL makes the ref unwritable as a mention token. */
    const char nul_payload[] = "/a\0b.png";
    ASSERT_EQ(parse_payload(nul_payload, sizeof(nul_payload) - 1,
                            NM_DROP_POSIX, &f, refs),
              0);
    ASSERT_EQ(parse_payload("", 0, NM_DROP_POSIX, &f, refs), 0);
    const char blanks[] = " \t\r\n";
    ASSERT_EQ(parse_payload(blanks, sizeof(blanks) - 1, NM_DROP_POSIX, &f,
                            refs),
              0);
}

static void test_render_chat(void)
{
    NmDropRef one[] = { { "/tmp/a.png", 0 } };
    char *s = nm_drop_render(one, 1, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@/tmp/a.png ");
    free(s);

    NmDropRef spaced[] = { { "/tmp/my file.png", 0 } };
    s = nm_drop_render(spaced, 1, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@\"/tmp/my file.png\" ");
    free(s);

    NmDropRef dir[] = { { "/tmp/dir", 1 } };
    s = nm_drop_render(dir, 1, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@/tmp/dir/ ");
    free(s);

    NmDropRef spaced_dir[] = { { "/tmp/my dir", 1 } };
    s = nm_drop_render(spaced_dir, 1, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@\"/tmp/my dir/\" ");
    free(s);

    NmDropRef two[] = { { "/a", 0 }, { "/b", 0 } };
    s = nm_drop_render(two, 2, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@/a @/b ");
    free(s);

    s = nm_drop_render(one, 1, NM_DROP_CHAT, 1);
    ASSERT_STR_EQ(s, " @/tmp/a.png ");
    free(s);

    /* A Windows ref is '/' in the prompt's one spelling. */
    NmDropRef win[] = { { "C:\\Users\\u\\a b.png", 0 } };
    s = nm_drop_render(win, 1, NM_DROP_CHAT, 0);
    ASSERT_STR_EQ(s, "@\"C:/Users/u/a b.png\" ");
    free(s);

    ASSERT_NULL(nm_drop_render(NULL, 0, NM_DROP_CHAT, 0));
}

static void test_render_command(void)
{
    NmDropRef one[] = { { "/tmp/my file.png", 0 } };
    char *s = nm_drop_render(one, 1, NM_DROP_COMMAND, 1);
    ASSERT_STR_EQ(s, "/tmp/my file.png");
    free(s);

    /* Native separators stay native for a command path. */
    NmDropRef win[] = { { "C:\\Users\\u\\a.png", 0 } };
    s = nm_drop_render(win, 1, NM_DROP_COMMAND, 0);
    ASSERT_STR_EQ(s, "C:\\Users\\u\\a.png");
    free(s);

    NmDropRef two[] = { { "/a", 0 }, { "/b", 0 } };
    ASSERT_NULL(nm_drop_render(two, 2, NM_DROP_COMMAND, 0));
}

int main(void)
{
    RUN_TEST(test_shapes);
    RUN_TEST(test_ref_count_bound);
    RUN_TEST(test_stat_and_dir);
    RUN_TEST(test_payload_length);
    RUN_TEST(test_render_chat);
    RUN_TEST(test_render_command);
    TEST_SUMMARY();
}
