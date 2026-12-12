/* The assert macros' contract (test_helpers.h): an operand is evaluated
 * ONCE, so a failure line reports what was compared and a side effect
 * in an argument runs one time. Pure harness: no src/ source, no nacre,
 * no socket.
 *
 * The property lives in the FAILURE path, and a failing assert returns
 * from its function, so the probe runs inside a helper whose stderr is
 * parked on the null device for the length of one call: a green run's
 * log carries no FAIL line, and the failure the probe causes is this
 * test's own (the counter is restored before it reports). */

#include "test_helpers.h"

#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#define test_dup         _dup
#define test_dup2        _dup2
#define test_open        _open
#define test_close       _close
#define TEST_NULL_DEVICE "NUL"
#else
#include <unistd.h>
#define test_dup         dup
#define test_dup2        dup2
#define test_open        open
#define test_close       close
#define TEST_NULL_DEVICE "/dev/null"
#endif

static int g_a_calls;
static int g_b_calls;

/* 0 the first time and 1 after; 1 the first time and 2 after — so the
 * two never agree, and a second evaluation would say so. */
static int counted_a(void)
{
    return g_a_calls++;
}

static int counted_b(void)
{
    return ++g_b_calls;
}

static void failing_assert(void)
{
    ASSERT_EQ(counted_a(), counted_b());
}

static void test_a_failing_assert_evaluates_each_operand_once(void)
{
    int before = test_fail_count;
    fflush(stderr);
    int saved = test_dup(2);
    int null = test_open(TEST_NULL_DEVICE, O_WRONLY);
    int parked = saved >= 0 && null >= 0 && test_dup2(null, 2) == 0;
    if (null >= 0)
        test_close(null);

    failing_assert();

    if (parked)
        test_dup2(saved, 2);
    if (saved >= 0)
        test_close(saved);

    ASSERT_EQ(test_fail_count, before + 1); /* it did fail */
    ASSERT_EQ(g_a_calls, 1);                /* and each operand ran once */
    ASSERT_EQ(g_b_calls, 1);
    test_fail_count = before; /* the probe's failure is this test's own */
}

int main(void)
{
    printf("test_helpers:\n");
    RUN_TEST(test_a_failing_assert_evaluates_each_operand_once);
    TEST_SUMMARY();
}
