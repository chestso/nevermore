/* test_request.c - the shared request-header set (src/request.c).
 * Pure strings, no network: the builder's order, defaults, skipping,
 * exact auth sizing and redaction markers. */

#include "request.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "identity.h"
#include "test_helpers.h"

/* Header order: Content-Type, Authorization (secret-marked), extras in
 * array order (empty pairs skipped), User-Agent last (default when the
 * caller names none). */
static void test_headers_order_and_defaults(void)
{
    NmRequestHeader extras[4] = {
        { .name = "x-first", .value = "one", .secret = 0 },
        { .name = "x-empty", .value = "", .secret = 0 },
        { .name = "x-null", .value = NULL, .secret = 0 },
        { .name = "x-secret", .value = "token", .secret = 1 },
    };
    NmRequestHeaderOpts opts = { .json_content_type = 1,
                                 .auth_header = "Bearer %s",
                                 .api_key = "sk-test",
                                 .extra = extras,
                                 .n_extra = 4,
                                 .user_agent = NULL };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, 5);
    ASSERT_STR_EQ(hs.hdrs[0].name, "Content-Type");
    ASSERT_STR_EQ(hs.hdrs[0].value, "application/json");
    ASSERT_EQ(hs.hdrs[0].secret, 0);
    ASSERT_STR_EQ(hs.hdrs[1].name, "Authorization");
    ASSERT_STR_EQ(hs.hdrs[1].value, "Bearer sk-test");
    ASSERT_EQ(hs.hdrs[1].secret, 1);
    ASSERT_STR_EQ(hs.hdrs[2].name, "x-first");
    ASSERT_STR_EQ(hs.hdrs[2].value, "one");
    ASSERT_EQ(hs.hdrs[2].secret, 0);
    ASSERT_STR_EQ(hs.hdrs[3].name, "x-secret");
    ASSERT_STR_EQ(hs.hdrs[3].value, "token");
    ASSERT_EQ(hs.hdrs[3].secret, 1);
    ASSERT_STR_EQ(hs.hdrs[4].name, "User-Agent");
    ASSERT_STR_EQ(hs.hdrs[4].value, NM_USER_AGENT);
    ASSERT_EQ(hs.hdrs[4].secret, 0);
    nm_request_headers_free(&hs);
    ASSERT_NULL(hs.auth);
    ASSERT_EQ(hs.n, 0);
}

static void test_headers_custom_ua_and_optional_parts(void)
{
    NmRequestHeaderOpts opts = { .user_agent = "nevermore-test" };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    /* No body, no key, no extras: User-Agent is the whole set. */
    ASSERT_EQ(hs.n, 1);
    ASSERT_STR_EQ(hs.hdrs[0].name, "User-Agent");
    ASSERT_STR_EQ(hs.hdrs[0].value, "nevermore-test");
    nm_request_headers_free(&hs);

    /* An empty key omits Authorization (empty is not sent). */
    NmRequestHeaderOpts empty_key = { .auth_header = "Bearer %s",
                                      .api_key = "" };
    ASSERT_EQ(nm_request_headers_build(&hs, &empty_key), 0);
    ASSERT_EQ(hs.n, 1);
    ASSERT_STR_EQ(hs.hdrs[0].name, "User-Agent");
    nm_request_headers_free(&hs);

    NmRequestHeaderOpts no_key = { .auth_header = "Bearer %s",
                                   .api_key = NULL };
    ASSERT_EQ(nm_request_headers_build(&hs, &no_key), 0);
    ASSERT_EQ(hs.n, 1);
    nm_request_headers_free(&hs);
}

/* The auth value is sized exactly from the format and the key: a long
 * key is never truncated by a fixed backing buffer. */
static void test_headers_auth_is_exact_length(void)
{
    char key[1200];
    memset(key, 'k', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    NmRequestHeaderOpts opts = { .auth_header = "Bearer %s", .api_key = key };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, 2);
    ASSERT_STR_EQ(hs.hdrs[0].name, "Authorization");
    ASSERT_EQ(strlen(hs.hdrs[0].value), strlen("Bearer ") + strlen(key));
    ASSERT_TRUE(strncmp(hs.hdrs[0].value, "Bearer kkkk", 11) == 0);
    ASSERT_EQ(hs.hdrs[0].secret, 1);
    nm_request_headers_free(&hs);
}

/* More extras than the cap are clamped (a programming error, no
 * allocation); the first NM_EXTRA_HEADERS_MAX pairs survive. */
static void test_headers_extra_cap_clamps(void)
{
    NmRequestHeader extras[NM_EXTRA_HEADERS_MAX + 2];
    for (size_t i = 0; i < NM_EXTRA_HEADERS_MAX + 2; i++) {
        extras[i].name = "x-extra";
        extras[i].value = "v";
        extras[i].secret = 0;
    }
    NmRequestHeaderOpts opts = { .extra = extras,
                                 .n_extra = NM_EXTRA_HEADERS_MAX + 2 };
    NmRequestHeaders hs = { 0 };
    ASSERT_EQ(nm_request_headers_build(&hs, &opts), 0);
    ASSERT_EQ(hs.n, NM_EXTRA_HEADERS_MAX + 1); /* extras + UA */
    ASSERT_STR_EQ(hs.hdrs[hs.n - 1].name, "User-Agent");
    nm_request_headers_free(&hs);
}

int main(void)
{
    printf("test_request:\n");
    RUN_TEST(test_headers_order_and_defaults);
    RUN_TEST(test_headers_custom_ua_and_optional_parts);
    RUN_TEST(test_headers_auth_is_exact_length);
    RUN_TEST(test_headers_extra_cap_clamps);
    TEST_SUMMARY();
}
