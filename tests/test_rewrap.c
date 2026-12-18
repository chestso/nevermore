/* test_rewrap.c - reasoning display rewrapper tests
 *
 * Pure C, no nacre: feeds the OpenCode Go token-boundary newline
 * shapes and clean Markdown through nm_rewrap and checks the display
 * text, including chunk-boundary invariance.
 */

#include <stdio.h>
#include <string.h>

#include "rewrap.h"
#include "test_helpers.h"

typedef struct
{
    char text[4096];
    size_t len;
    int calls;
} Capture;

static void cap_emit(void *userdata, const char *s, size_t n)
{
    Capture *c = userdata;
    c->calls++;
    if (c->len + n < sizeof(c->text)) {
        memcpy(c->text + c->len, s, n);
        c->len += n;
        c->text[c->len] = '\0';
    }
}

/* Feed `in` in chunks of `step` bytes (0 = whole string at once), then
 * finish, and return the collected output. */
static const char *rewrap_run(const char *in, size_t step, Capture *c)
{
    NmRewrap r;
    memset(c, 0, sizeof(*c));
    nm_rewrap_init(&r);
    size_t n = strlen(in);
    if (step == 0)
        nm_rewrap_feed(&r, in, n, cap_emit, c);
    else
        for (size_t off = 0; off < n; off += step) {
            size_t k = n - off < step ? n - off : step;
            nm_rewrap_feed(&r, in + off, k, cap_emit, c);
        }
    nm_rewrap_finish(&r, cap_emit, c);
    nm_rewrap_free(&r);
    return c->text;
}

static void test_rewrap_joins_token_newlines(void)
{
    const char *in =
        "The\n thom\nasc1971\n Codeberg\n user\n redirect\n doesn't\n"
        " exist\n —\n AGENTS.md says mirrored\n repos\n via `gh api"
        " repos\n/thomasc1971/<repo>/\ntopics` (\nGitHub\n!)\n, not\n"
        " Codeberg. Let\n's check\n GitHub topics\n for\n those\n three"
        " mirrored repos\n.";
    const char *want =
        "The thomasc1971 Codeberg user redirect doesn't exist — AGENTS.md"
        " says mirrored repos via `gh api repos/thomasc1971/<repo>/topics`"
        " (GitHub!), not Codeberg. Let's check GitHub topics for those"
        " three mirrored repos.";
    Capture c;
    ASSERT_STR_EQ(rewrap_run(in, 0, &c), want);
    /* The same stream cut at every byte boundary must land identically. */
    ASSERT_STR_EQ(rewrap_run(in, 1, &c), want);
    ASSERT_STR_EQ(rewrap_run(in, 3, &c), want);
}

static void test_rewrap_keeps_clean_markdown(void)
{
    const char *in =
        "Let's summarize findings.\n\nLatest releases:\n"
        "- portty v0.27.0 → stale\n"
        "- ditty v0.16.0 → current\n\n"
        "Topics: live topics match `projects.json`.\n\n"
        "Now check the table.\n";
    Capture c;
    ASSERT_STR_EQ(rewrap_run(in, 0, &c), in);
    ASSERT_STR_EQ(rewrap_run(in, 1, &c), in);
}

static void test_rewrap_keeps_fences(void)
{
    const char *in =
        "Plan:\n\n"
        "```c\n"
        "int x = 1;\n"
        "if (x) {\n"
        "  return x;\n"
        "}\n"
        "```\n"
        "After the block.\n";
    Capture c;
    ASSERT_STR_EQ(rewrap_run(in, 0, &c), in);
    ASSERT_STR_EQ(rewrap_run(in, 1, &c), in);

    /* A CRLF stream normalizes to LF but keeps the fence lines intact. */
    const char *crlf =
        "Plan:\r\n\r\n```\r\nline one\r\nline two\r\n```\r\nAfter.\r\n";
    const char *want =
        "Plan:\n\n```\nline one\nline two\n```\nAfter.\n";
    ASSERT_STR_EQ(rewrap_run(crlf, 0, &c), want);
}

static void test_rewrap_broken_with_list_and_paragraphs(void)
{
    const char *in =
        "Compare\n with\n user page tags:\n\n- cb\n: site\n"
        " [\"c\",\"cli\",\"codeberg\n\",\"forgejo\"] vs live [\"api\n-client\"]"
        " → same\n\n set.\n- logo\n: site\n [\n\"ditty\"] → same set\n\n.\n\n"
        "So tags all in sync.\n\nNow\n\n present findings\n in a table\n.\n\n"
        "Let\n\n's run.";
    const char *want =
        "Compare with user page tags:\n\n"
        "- cb: site [\"c\",\"cli\",\"codeberg\",\"forgejo\"] vs live"
        " [\"api-client\"] → same set.\n"
        "- logo: site [\"ditty\"] → same set.\n\n"
        "So tags all in sync.\n\n"
        "Now present findings in a table.\n\n"
        "Let's run.";
    Capture c;
    ASSERT_STR_EQ(rewrap_run(in, 0, &c), want);
    ASSERT_STR_EQ(rewrap_run(in, 1, &c), want);
}

static void test_rewrap_word_splits(void)
{
    Capture c;
    /* Each starts with an artifact signature, as the real stream does,
     * so the repair pass is latched for the later split. */
    ASSERT_STR_EQ(
        rewrap_run("start\n word current\n\n\nthomasc/projects.json", 0,
                   &c),
        "start word current thomasc/projects.json");
    ASSERT_STR_EQ(rewrap_run("start\n word ver\n\nification is fine", 0,
                             &c),
                  "start word verification is fine");
    ASSERT_STR_EQ(rewrap_run("start\n word v0.26.\n\n6 → v0.27.0", 0, &c),
                  "start word v0.26.6 → v0.27.0");
    ASSERT_STR_EQ(rewrap_run("start\n word `mud\nlark`", 0, &c),
                  "start word `mudlark`");
    ASSERT_STR_EQ(rewrap_run("start\n word The\n thom\nasc1971", 0, &c),
                  "start word The thomasc1971");
    /* A stream opening with mid-word breaks latches on the second break
     * before any space/punctuation signature appears. */
    ASSERT_STR_EQ(rewrap_run("The th\nom\nasc1971\n Codeberg", 0, &c),
                  "The thomasc1971 Codeberg");
    ASSERT_STR_EQ(rewrap_run("The th\nom\nasc1971\n Codeberg", 1, &c),
                  "The thomasc1971 Codeberg");
}

static void test_rewrap_trailing_break_and_idempotence(void)
{
    NmRewrap r;
    Capture c;
    memset(&c, 0, sizeof(c));
    nm_rewrap_init(&r);
    const char *in = "weighing options\n";
    nm_rewrap_feed(&r, in, strlen(in), cap_emit, &c);
    ASSERT_STR_EQ(c.text, "weighing options");
    nm_rewrap_finish(&r, cap_emit, &c);
    ASSERT_STR_EQ(c.text, "weighing options\n");
    /* A second finish emits nothing: the state reset at the first. */
    nm_rewrap_finish(&r, cap_emit, &c);
    ASSERT_STR_EQ(c.text, "weighing options\n");
    nm_rewrap_free(&r);
}

static void test_rewrap_markers(void)
{
    Capture c;
    /* Heading, quote, table row and numbered list keep their line breaks. */
    const char *in =
        "# Heading\n\n> quote\n\n| a | b |\n| - | - |\n\n1. first\n2. second\n";
    ASSERT_STR_EQ(rewrap_run(in, 0, &c), in);
    /* A clean lowercase paragraph and a clean wrapped line pass through
     * untouched: other providers must not be reshaped. */
    ASSERT_STR_EQ(rewrap_run("weighing options\n\nand another", 0, &c),
                  "weighing options\n\nand another");
    ASSERT_STR_EQ(rewrap_run("a wrapped line that\nends here", 0, &c),
                  "a wrapped line that\nends here");
    /* Once latched, a non-marker hyphen after a newline is artifact. */
    ASSERT_STR_EQ(rewrap_run("start\n word api\n-client", 0, &c),
                  "start word api-client");
    /* A clean stream keeps its leading blank lines as written. */
    ASSERT_STR_EQ(rewrap_run("\n\nHello\n", 0, &c), "\n\nHello\n");
}

int main(void)
{
    printf("test_rewrap:\n");
    RUN_TEST(test_rewrap_joins_token_newlines);
    RUN_TEST(test_rewrap_keeps_clean_markdown);
    RUN_TEST(test_rewrap_keeps_fences);
    RUN_TEST(test_rewrap_broken_with_list_and_paragraphs);
    RUN_TEST(test_rewrap_word_splits);
    RUN_TEST(test_rewrap_trailing_break_and_idempotence);
    RUN_TEST(test_rewrap_markers);
    TEST_SUMMARY();
}
