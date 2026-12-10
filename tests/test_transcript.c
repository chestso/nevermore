/* test_transcript.c - the owned transcript record (transcript.h), pure
 * C: no nacre, no app, no terminal. What this pins, in the order the
 * design cares:
 *   - ORDER is the contract: entries appear in the order the funnels
 *     appended them, which is the order nacre freezes units in (the
 *     append rule, transcript.h);
 *   - RUN COALESCING: same-stream deltas fold into one entry; a stream
 *     end, any other feed, or a different stream opens a new one;
 *   - the SHELL entry coalesces the same way, and keeps its bytes
 *     VERBATIM, SGR included;
 *   - a blank row is a SYS entry with no text;
 *   - the IMAGE entry references its source by hash + length (never a
 *     copied payload), and the commit pass's completion matches FIFO
 *     among the not-yet-completed and never rewrites a completed one;
 *   - a reset drops every entry and keeps the arrays (a fresh chat's
 *     transcript is fresh by design).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h> /* _getpid */
#define getpid _getpid
#else
#include <unistd.h> /* getpid */
#endif

#include "colors.h"      /* NmSgrRole: the record's role vocabulary */
#include "image_bytes.h" /* NmImageFormat */
#include "test_helpers.h"
#include "transcript.h"
#include "transcript_md.h"

/* The entry at `i`, with the suite's own bounds guarantee. */
static const NmTrEntry *at(NmTranscript *t, size_t i)
{
    const NmTrEntry *e = nm_transcript_get(t, i);
    if (!e) {
        fprintf(stderr, "  FATAL: no entry %zu (len %zu)\n", i,
                nm_transcript_len(t));
        exit(1);
    }
    return e;
}

/* Entry text as a C string ("" for a blank row). */
static const char *txt(const NmTrEntry *e)
{
    return e->text ? e->text : "";
}

static void test_entries_append_in_order(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    nm_transcript_submit(t, "hello");
    nm_transcript_run(t, 0, "answer", 6);
    nm_transcript_run_close(t);
    nm_transcript_sys(t, 5, "a notice", 8);
    nm_transcript_tool_row(t, 1, NM_TRF_FIRST, "Process exited with code 0", 26);
    nm_transcript_shell(t, "raw \033[31mbytes", 14);
    nm_transcript_image(t, 3, "pic", "data:image/png;base64,AAAA", 26, 0, 64,
                        32, 100);

    ASSERT_EQ(nm_transcript_len(t), (size_t)6);
    ASSERT_EQ(at(t, 0)->kind, NM_TR_SUBMIT);
    ASSERT_STR_EQ(txt(at(t, 0)), "hello");
    ASSERT_EQ(at(t, 1)->kind, NM_TR_RUN);
    ASSERT_EQ(at(t, 1)->stream, 0);
    ASSERT_STR_EQ(txt(at(t, 1)), "answer");
    ASSERT_EQ(at(t, 2)->kind, NM_TR_SYS);
    ASSERT_EQ(at(t, 2)->role, 5);
    ASSERT_STR_EQ(txt(at(t, 2)), "a notice");
    ASSERT_EQ(at(t, 3)->kind, NM_TR_TOOL_ROW);
    ASSERT_EQ(at(t, 3)->flags, (unsigned)NM_TRF_FIRST);
    ASSERT_STR_EQ(txt(at(t, 3)), "Process exited with code 0");
    ASSERT_EQ(at(t, 4)->kind, NM_TR_SHELL);
    ASSERT_STR_EQ(txt(at(t, 4)), "raw \033[31mbytes"); /* verbatim, SGR kept */
    ASSERT_EQ(at(t, 5)->kind, NM_TR_IMAGE);
    ASSERT_EQ(at(t, 5)->image_id, 3);
    ASSERT_STR_EQ(at(t, 5)->alt, "pic");
    ASSERT_EQ(at(t, 5)->image_url_len, (size_t)26);
    ASSERT_EQ(at(t, 5)->image_transport, -1); /* spec not completed yet */

    ASSERT_EQ(nm_transcript_dropped(t), 0u);
    nm_transcript_free(t);
}

static void test_runs_coalesce_per_stream(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    /* same stream, contiguous deltas: ONE entry */
    nm_transcript_run(t, 0, "Hel", 3);
    nm_transcript_run(t, 0, "lo ", 3);
    nm_transcript_run(t, 0, "world", 5);
    ASSERT_EQ(nm_transcript_len(t), (size_t)1);
    ASSERT_STR_EQ(txt(at(t, 0)), "Hello world");

    /* the reasoning stream is a DIFFERENT run, never a fold */
    nm_transcript_run(t, 1, "thinking", 8);
    ASSERT_EQ(nm_transcript_len(t), (size_t)2);
    ASSERT_EQ(at(t, 1)->stream, 1);

    /* any other feed closes the run: the next delta opens a new one */
    nm_transcript_sys(t, -1, "mid", 3);
    nm_transcript_run(t, 0, "tail", 4);
    ASSERT_EQ(nm_transcript_len(t), (size_t)4);
    ASSERT_EQ(at(t, 3)->kind, NM_TR_RUN);
    ASSERT_STR_EQ(txt(at(t, 3)), "tail");

    /* a stream end closes the run even with nothing in between */
    nm_transcript_run(t, 0, "a", 1);
    nm_transcript_run_close(t);
    nm_transcript_run(t, 0, "b", 1);
    ASSERT_EQ(nm_transcript_len(t), (size_t)5);
    ASSERT_STR_EQ(txt(at(t, 4)), "b"); /* not "ab" */

    nm_transcript_free(t);
}

static void test_submit_and_blank_and_body(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    /* a blank row is a SYS entry with no text and no role */
    nm_transcript_sys(t, -1, NULL, 0);
    ASSERT_EQ(nm_transcript_len(t), (size_t)1);
    ASSERT_NULL(at(t, 0)->text);
    ASSERT_EQ(at(t, 0)->text_len, (size_t)0);

    /* a submit closes the run: the speech after it is a new entry */
    nm_transcript_run(t, 0, "one", 3);
    nm_transcript_submit(t, "next line");
    nm_transcript_run(t, 0, "two", 3);
    ASSERT_EQ(nm_transcript_len(t), (size_t)4);
    ASSERT_EQ(at(t, 2)->kind, NM_TR_SUBMIT);
    ASSERT_STR_EQ(txt(at(t, 3)), "two");

    /* a multi-line body is ONE declaration, newlines kept */
    nm_transcript_sys(t, -1, "line one\nline two\n", 18);
    ASSERT_EQ(nm_transcript_len(t), (size_t)5);
    ASSERT_STR_EQ(txt(at(t, 4)), "line one\nline two\n");

    nm_transcript_free(t);
}

static void test_shell_chunks_coalesce(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    nm_transcript_shell(t, "out", 3);
    nm_transcript_shell(t, "put", 3);
    ASSERT_EQ(nm_transcript_len(t), (size_t)1);
    ASSERT_STR_EQ(txt(at(t, 0)), "output");

    /* a system line between two chunks splits them */
    nm_transcript_sys(t, -1, "note", 4);
    nm_transcript_shell(t, "!", 1);
    ASSERT_EQ(nm_transcript_len(t), (size_t)3);
    ASSERT_EQ(at(t, 2)->kind, NM_TR_SHELL);

    nm_transcript_free(t);
}

static void test_image_spec_completion_matches_fifo(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    const char url_a[] = "data:image/png;base64,AAAA";
    const char url_b[] = "data:image/png;base64,BBBB";
    /* the same source posted twice: two entries, one key */
    nm_transcript_image(t, 1, "a", url_a, sizeof(url_a) - 1, 0, 8, 8, 10);
    nm_transcript_image(t, 2, "a", url_a, sizeof(url_a) - 1, 0, 8, 8, 10);
    nm_transcript_image(t, 3, "b", url_b, sizeof(url_b) - 1, 0, 8, 8, 10);

    /* A model-authored line with an unknown source completes nothing */
    nm_transcript_image_spec(t, nm_transcript_url_hash("data:x", 7), 7, 0,
                             1, 1, "no source");
    ASSERT_EQ(at(t, 0)->image_spec_done, 0);

    /* The completion matches the OLDEST pending entry with the key */
    nm_transcript_image_spec(t, nm_transcript_url_hash(url_a, sizeof(url_a) - 1),
                             sizeof(url_a) - 1, 1, 7, 4, "");
    ASSERT_EQ(at(t, 0)->image_spec_done, 1);
    ASSERT_EQ(at(t, 0)->image_transport, 1);
    ASSERT_EQ(at(t, 0)->image_cols, 7);
    ASSERT_EQ(at(t, 0)->image_rows, 4);
    ASSERT_STR_EQ(at(t, 0)->image_reason, "");
    ASSERT_EQ(at(t, 1)->image_spec_done, 0); /* the duplicate waits */
    ASSERT_EQ(at(t, 2)->image_spec_done, 0);

    /* The duplicate completes on the second verdict; a completed entry
     * is never rewritten. */
    nm_transcript_image_spec(t, nm_transcript_url_hash(url_a, sizeof(url_a) - 1),
                             sizeof(url_a) - 1, -1, 0, 0,
                             "no graphics support");
    ASSERT_EQ(at(t, 1)->image_spec_done, 1);
    ASSERT_STR_EQ(at(t, 1)->image_reason, "no graphics support");
    ASSERT_EQ(at(t, 1)->image_transport, -1);
    ASSERT_EQ(at(t, 0)->image_transport, 1); /* untouched */

    /* A different length with the same head is a different source */
    nm_transcript_image_spec(t, nm_transcript_url_hash(url_b, sizeof(url_b) - 2),
                             sizeof(url_b) - 2, 1, 1, 1, "");
    ASSERT_EQ(at(t, 2)->image_spec_done, 0);
    nm_transcript_image_spec(t, nm_transcript_url_hash(url_b, sizeof(url_b) - 1),
                             sizeof(url_b) - 1, 2, 3, 2, "");
    ASSERT_EQ(at(t, 2)->image_spec_done, 1);

    nm_transcript_free(t);
}

static void test_reset_drops_entries_and_keeps_reuse(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    nm_transcript_run(t, 0, "before the reset", 16);
    nm_transcript_image(t, 1, "a", "data:image/png;base64,AAAA", 26, 0, 8, 8,
                        10);
    nm_transcript_reset(t);
    ASSERT_EQ(nm_transcript_len(t), (size_t)0);
    ASSERT_NULL(nm_transcript_get(t, 0));

    /* the record works again after a reset (a fresh chat's events) */
    nm_transcript_submit(t, "new chat");
    ASSERT_EQ(nm_transcript_len(t), (size_t)1);
    ASSERT_EQ(at(t, 0)->kind, NM_TR_SUBMIT);
    ASSERT_STR_EQ(txt(at(t, 0)), "new chat");

    ASSERT_EQ(nm_transcript_dropped(t), 0u);
    nm_transcript_free(t);
}

static void test_text_growth_keeps_the_terminator_room(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    /* A body of exactly the first cap's size: the heap text carries a
     * NUL for its readers, and it rides the same allocation — so an
     * append that lands exactly ON the cap must still grow. (Found by
     * the from-scratch ASAN build: the plain dev build could not see
     * the one-byte overflow.) */
    char sixtyfour[64];
    memset(sixtyfour, 'a', sizeof(sixtyfour));
    nm_transcript_sys(t, -1, sixtyfour, sizeof(sixtyfour));
    ASSERT_EQ(at(t, 0)->text_len, (size_t)64);
    ASSERT_EQ(at(t, 0)->text[64], '\0');
    ASSERT_EQ(nm_transcript_dropped(t), 0u);

    /* The coalescing path across the same boundary: 60 + 4 = 64. */
    nm_transcript_run(t, 0, sixtyfour, 60);
    nm_transcript_run(t, 0, sixtyfour + 60, 4);
    ASSERT_EQ(at(t, 1)->text_len, (size_t)64);
    ASSERT_EQ(at(t, 1)->text[64], '\0');
    ASSERT_EQ(nm_transcript_dropped(t), 0u);

    nm_transcript_free(t);
}

static void test_null_and_bounds_are_harmless(void)
{
    ASSERT_EQ(nm_transcript_len(NULL), (size_t)0);
    ASSERT_NULL(nm_transcript_get(NULL, 0));
    ASSERT_EQ(nm_transcript_dropped(NULL), 0u);
    nm_transcript_free(NULL);
    nm_transcript_reset(NULL);
    nm_transcript_submit(NULL, "x");
    nm_transcript_run(NULL, 0, "x", 1);
    nm_transcript_run_close(NULL);
    nm_transcript_sys(NULL, -1, "x", 1);
    nm_transcript_tool_row(NULL, 0, 0, "x", 1);
    nm_transcript_shell(NULL, "x", 1);
    nm_transcript_image(NULL, 1, "a", "u", 1, 0, 0, 0, 0);
    nm_transcript_image_spec(NULL, 0, 0, 0, 0, 0, "");
    ASSERT_TRUE(1);
}

/* The markdown serializer (transcript_md.c): the record's declarations,
 * written by kind and role — never a replay of SGR. The file is read
 * back as bytes, which is the one place in this suite where that is the
 * subject (the file IS the product here). */
static void test_markdown_serializes_each_kind(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);

    nm_transcript_submit(t, "what is 2+2?");
    nm_transcript_run(t, 0, "**four**", 8);
    nm_transcript_run_close(t);
    nm_transcript_sys(t, -1, NULL, 0); /* the separator blank */
    nm_transcript_sys(t, NM_SGR_ERROR, "connect: nothing answered", 25);
    nm_transcript_tool_row(t, 1, NM_TRF_FIRST, "Process exited with code 0",
                           26);
    nm_transcript_tool_row(t, 1, 0, "hi-cmd", 6);
    nm_transcript_shell(t, "out \033[31mred\033[0m", 17);
    nm_transcript_image(t, 2, "shot.png", "data:image/png;base64,AAAA", 26,
                        NM_IMAGE_FMT_PNG, 64, 32, 126);
    nm_transcript_image_spec(t, nm_transcript_url_hash("data:image/png;base64,"
                                                       "AAAA",
                                                       26),
                             26, -1, 0, 0, "no graphics support");

    /* A file in the test's cwd, removed below: this suite has no
     * scratch-dir seam of its own (that one lives with the socket
     * helpers, which a pure-C test does not link). */
    char path[128];
    snprintf(path, sizeof(path), "nm-test-transcript-%d.md", (int)getpid());
    char err[256];
    ASSERT_EQ(nm_transcript_write_markdown(t, path, err, sizeof(err)), 0);

    FILE *f = fopen(path, "rb");
    ASSERT_NOT_NULL(f);
    static char got[8192];
    size_t n = fread(got, 1, sizeof(got) - 1, f);
    fclose(f);
    got[n] = '\0';

    ASSERT_NOT_NULL(strstr(got, "# nevermore transcript\n"));
    /* The user's line: quoted, with the prompt glyph. */
    ASSERT_NOT_NULL(strstr(got, "> **\xe2\x9d\xaf** what is 2+2?\n"));
    /* The model's speech: verbatim markdown. */
    ASSERT_NOT_NULL(strstr(got, "\n**four**\n"));
    /* An error gets its label; the blank row stays a blank line. */
    ASSERT_NOT_NULL(strstr(got, "> **error:** connect: nothing answered\n"));
    /* The panel: the elbow on the first row, the indent after. */
    ASSERT_NOT_NULL(strstr(got, ">   \xe2\x95\xb0\xe2\x94\x80 Process "
                                "exited with code 0\n"));
    ASSERT_NOT_NULL(strstr(got, ">      hi-cmd\n"));
    /* Shell output rides a fence VERBATIM, SGR included. */
    ASSERT_NOT_NULL(strstr(got, "```text\nout \033[31mred\033[0m\n```\n"));
    /* The image DECLARES: no payload, and it points at /image save. */
    ASSERT_NOT_NULL(strstr(got, "![shot.png](attachment"));
    ASSERT_NOT_NULL(strstr(got, "/image save 2)"));
    ASSERT_NOT_NULL(strstr(got, "PNG 64x32, 126 B"));
    ASSERT_NOT_NULL(strstr(got, "shown as a marker: no graphics support"));
    /* The payload never lands in the file. */
    ASSERT_NULL(strstr(got, "base64"));

    remove(path);
    nm_transcript_free(t);
}

/* A path that cannot be written is a reported failure, and no partial
 * file is left behind. */
static void test_markdown_reports_a_failed_write(void)
{
    NmTranscript *t = nm_transcript_new();
    ASSERT_NOT_NULL(t);
    nm_transcript_submit(t, "x");

    char path[160];
    snprintf(path, sizeof(path), "nm-no-such-dir-%d/transcript.md",
             (int)getpid());
    char err[256];
    ASSERT_EQ(nm_transcript_write_markdown(t, path, err, sizeof(err)), -1);
    ASSERT_TRUE(err[0] != '\0');
    FILE *f = fopen(path, "rb");
    ASSERT_NULL(f); /* nothing was left behind */

    nm_transcript_free(t);
}

int main(void)
{
    printf("test_transcript:\n");
    RUN_TEST(test_entries_append_in_order);
    RUN_TEST(test_runs_coalesce_per_stream);
    RUN_TEST(test_submit_and_blank_and_body);
    RUN_TEST(test_shell_chunks_coalesce);
    RUN_TEST(test_image_spec_completion_matches_fifo);
    RUN_TEST(test_reset_drops_entries_and_keeps_reuse);
    RUN_TEST(test_text_growth_keeps_the_terminator_room);
    RUN_TEST(test_null_and_bounds_are_harmless);
    RUN_TEST(test_markdown_serializes_each_kind);
    RUN_TEST(test_markdown_reports_a_failed_write);
    TEST_SUMMARY();
}
