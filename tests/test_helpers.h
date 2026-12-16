#ifndef NM_TEST_HELPERS_H
#define NM_TEST_HELPERS_H

/* Ported from portty/coffer house pattern: RUN_TEST / TEST_SUMMARY
 * macros + ASSERT_* helpers. Every test binary is standalone and
 * links libnevermore.a. Pass -v for verbose output. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#define test_getcwd _getcwd
#else
#include <unistd.h>
#define test_getcwd getcwd
#endif

#if defined(__GNUC__) || defined(__clang__)
#define TEST_HELPERS_UNUSED __attribute__((unused))
#else
#define TEST_HELPERS_UNUSED
#endif

/* The test binary's own directory, resolved ABSOLUTE at startup (see
 * test_set_prog_path). The worker helper is built NEXT TO the binary,
 * not next to whatever cwd it was launched from — a hand run from
 * build/ or the repo root must still find it. */
static TEST_HELPERS_UNUSED char test_prog_dir[4096];

/* Capture where THIS binary lives, from argv[0] — the one string that
 * tracks the binary instead of the launch. Call it first thing in
 * main(), before any chdir: a relative argv[0] ("./test_x",
 * "tests/test_x") is resolved against the startup cwd there, and the
 * app tests chdir to scratch before their first tool. A slashless
 * argv[0] (PATH invocation — never how the suite is run) means the
 * cwd, and a leading-separator one ("/test_x", a binary in the root)
 * is not a directory prefix at all; both fall back to the cwd. */
static TEST_HELPERS_UNUSED void test_set_prog_path(const char *argv0)
{
    if (!argv0 || !*argv0)
        return;
    const char *sep = NULL;
    for (const char *p = argv0; *p; p++)
        if (*p == '/' || *p == '\\')
            sep = p;
    const char *dir = ".";
    size_t dlen = 1;
    if (sep && sep > argv0) {
        dir = argv0;
        dlen = (size_t)(sep - argv0);
    }
    int absolute = dir[0] == '/' || dir[0] == '\\';
#ifdef _WIN32
    absolute = absolute ||
               (dlen >= 2 && dir[1] == ':' &&
                ((dir[0] >= 'A' && dir[0] <= 'Z') ||
                 (dir[0] >= 'a' && dir[0] <= 'z')));
#endif
    if (absolute) {
        snprintf(test_prog_dir, sizeof(test_prog_dir), "%.*s", (int)dlen,
                 dir);
        return;
    }
    if (!test_getcwd(test_prog_dir, (int)sizeof(test_prog_dir)))
        return;
    if (dlen == 1 && dir[0] == '.') /* "./x": the startup cwd is it */
        return;
    size_t n = strlen(test_prog_dir);
    if (n + 1 >= sizeof(test_prog_dir))
        return;
    const char *slash =
        (test_prog_dir[n - 1] == '/' || test_prog_dir[n - 1] == '\\')
            ? ""
            : "/";
    snprintf(test_prog_dir + n, sizeof(test_prog_dir) - n, "%s%.*s",
             slash, (int)dlen, dir);
}

/* The worker helper built next to this test binary: resolved from the
 * binary's own location when test_set_prog_path captured it, and from
 * the startup cwd otherwise (every binary that never calls it).
 * Absolute either way, because app tests chdir to their scratch dir
 * before spawning a tool. */
static TEST_HELPERS_UNUSED int test_worker_path(char *out, size_t cap)
{
    if (!out || cap < 32)
        return -1;
    const char *name =
#ifdef _WIN32
        "\\test_tool_worker.exe";
#else
        "/test_tool_worker";
#endif
    if (test_prog_dir[0])
        snprintf(out, cap, "%s", test_prog_dir);
    else if (!test_getcwd(out, (int)cap))
        return -1;
    size_t n = strlen(out);
    if (n + strlen(name) + 1 > cap)
        return -1;
    strcpy(out + n, name);
    return 0;
}

static TEST_HELPERS_UNUSED int test_pass_count = 0;
static TEST_HELPERS_UNUSED int test_fail_count = 0;

/* The slow-case census, opt-in: NM_TEST_TIMING in the environment makes
 * RUN_TEST print one `  TIME <ms> ms <case>` line after each case.
 * test-progress.log (scripts/test-watchdog.sh) times whole binaries at
 * one second; this names the cases, at a millisecond. -1 = not looked
 * up yet. */
static TEST_HELPERS_UNUSED int test_timing_on = -1;

/* Wall-clock milliseconds for that line. The suite's own bounds keep
 * their clocks (a deadline under test is the FAKE clock's); this one
 * only measures. CLOCK_MONOTONIC is on every target (MinGW-w64
 * ships it too), so no platform branch. */
static TEST_HELPERS_UNUSED long long test_wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define ASSERT_TRUE(expr)                                                      \
    do {                                                                       \
        if (!(expr)) {                                                         \
            fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            test_fail_count++;                                                 \
            return;                                                            \
        }                                                                      \
    } while (0)

#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))

/* Is `x` a floating operand? `_Generic` does not evaluate its
 * controlling expression, so `x` may be a call. */
#define TEST_EQ_REAL_(x) \
    _Generic((x), float: 1, double: 1, long double: 1, default: 0)

/* Each operand is evaluated ONCE, into a local, and the failure line
 * prints what was compared. (It used to evaluate `a` a second time to
 * print it, which ran a side-effecting operand twice and reported the
 * second answer.) The locals are the `long long` the line prints; a
 * FLOATING operand is refused here rather than truncated into a silent
 * pass — it belongs in ASSERT_DBL_EQ. */
#define ASSERT_EQ(a, b)                                                           \
    do {                                                                          \
        _Static_assert(!TEST_EQ_REAL_((a)) && !TEST_EQ_REAL_((b)),                \
                       "a floating operand belongs in ASSERT_DBL_EQ");            \
        long long _eq_a = (long long)(a);                                         \
        long long _eq_b = (long long)(b);                                         \
        if (_eq_a != _eq_b) {                                                     \
            fprintf(stderr, "  FAIL: %s:%d: %s == %s (%lld != %lld)\n", __FILE__, \
                    __LINE__, #a, #b, _eq_a, _eq_b);                              \
            test_fail_count++;                                                    \
            return;                                                               \
        }                                                                         \
    } while (0)

/* The floating equality ASSERT_EQ refuses: the operands are doubles
 * compared exactly, each evaluated once, and the line prints both. */
#define ASSERT_DBL_EQ(a, b)                                                 \
    do {                                                                    \
        double _eq_a = (double)(a);                                         \
        double _eq_b = (double)(b);                                         \
        if (_eq_a != _eq_b) {                                               \
            fprintf(stderr,                                                 \
                    "  FAIL: %s:%d: %s == %s (%.17g != %.17g)\n", __FILE__, \
                    __LINE__, #a, #b, _eq_a, _eq_b);                        \
            test_fail_count++;                                              \
            return;                                                         \
        }                                                                   \
    } while (0)

#define ASSERT_NULL(a)     ASSERT_TRUE((a) == NULL)
#define ASSERT_NOT_NULL(a) ASSERT_TRUE((a) != NULL)

#define ASSERT_STR_EQ(a, b)                                                 \
    do {                                                                    \
        const char *_a = (a);                                               \
        const char *_b = (b);                                               \
        if (_a == NULL && _b == NULL)                                       \
            break;                                                          \
        if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {              \
            fprintf(stderr, "  FAIL: %s:%d: %s == %s (\"%s\" != \"%s\")\n", \
                    __FILE__, __LINE__, #a, #b, _a ? _a : "(null)",         \
                    _b ? _b : "(null)");                                    \
            test_fail_count++;                                              \
            return;                                                         \
        }                                                                   \
    } while (0)

/* A suite may define TEST_AFTER_EACH() to release what a test left
 * behind, pass or fail (an ASSERT returns early). */
#ifndef TEST_AFTER_EACH
#define TEST_AFTER_EACH() ((void)0)
#endif

#define RUN_TEST(fn)                                                  \
    do {                                                              \
        if (test_timing_on < 0)                                       \
            test_timing_on = getenv("NM_TEST_TIMING") != NULL;        \
        int _before = test_fail_count;                                \
        long long _t0 = test_timing_on ? test_wall_ms() : 0;          \
        fn();                                                         \
        TEST_AFTER_EACH();                                            \
        if (test_fail_count == _before) {                             \
            printf("  PASS: %s\n", #fn);                              \
            test_pass_count++;                                        \
        } else {                                                      \
            printf("  FAIL: %s\n", #fn);                              \
        }                                                             \
        if (test_timing_on)                                           \
            printf("  TIME %lld ms %s\n", test_wall_ms() - _t0, #fn); \
        fflush(stdout);                                               \
    } while (0)

#define TEST_SUMMARY()                            \
    do {                                          \
        printf("\n%d passed, %d failed\n",        \
               test_pass_count, test_fail_count); \
        return test_fail_count > 0 ? 1 : 0;       \
    } while (0)

#endif // NM_TEST_HELPERS_H
