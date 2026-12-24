/* test_addr_policy.c - pure address classification for the connect
 * policy. No network: byte arrays only. */

#include "addr_policy.h"

#include <string.h>

#include "test_helpers.h"

typedef struct
{
    unsigned char b[4];
    int want;
} V4Case;

static void test_addr_policy_v4(void)
{
    static const V4Case cases[] = {
        { { 0, 0, 0, 0 }, 0 },
        { { 0, 1, 2, 3 }, 0 },
        { { 8, 8, 8, 8 }, 1 },
        { { 10, 0, 0, 1 }, 0 },
        { { 93, 184, 216, 34 }, 1 },
        { { 100, 63, 255, 255 }, 1 },
        { { 100, 64, 0, 0 }, 0 },
        { { 100, 127, 255, 255 }, 0 },
        { { 100, 128, 0, 1 }, 1 },
        { { 127, 0, 0, 1 }, 0 },
        { { 169, 253, 255, 255 }, 1 },
        { { 169, 254, 169, 254 }, 0 },
        { { 172, 15, 255, 255 }, 1 },
        { { 172, 16, 0, 1 }, 0 },
        { { 172, 31, 255, 255 }, 0 },
        { { 172, 32, 0, 1 }, 1 },
        { { 192, 0, 0, 1 }, 0 },
        { { 192, 0, 1, 1 }, 1 },
        { { 192, 0, 2, 1 }, 0 },
        { { 192, 88, 99, 1 }, 0 },
        { { 192, 168, 1, 1 }, 0 },
        { { 198, 18, 0, 1 }, 0 },
        { { 198, 19, 255, 255 }, 0 },
        { { 198, 20, 0, 1 }, 1 },
        { { 198, 51, 100, 1 }, 0 },
        { { 203, 0, 113, 1 }, 0 },
        { { 224, 0, 0, 1 }, 0 },
        { { 239, 255, 255, 255 }, 0 },
        { { 240, 0, 0, 1 }, 0 },
        { { 255, 255, 255, 255 }, 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        ASSERT_EQ(nm_addr_is_public(4, cases[i].b), cases[i].want);
}

static void test_addr_policy_v6(void)
{
    static const unsigned char zero[16] = { 0 };
    static const unsigned char loop[16] = { 0, 0, 0, 0, 0, 0, 0,
                                            0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char ula[16] = { 0xFC, 0, 0, 0, 0, 0, 0,
                                           0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char link[16] = { 0xFE, 0x80, 0, 0, 0, 0, 0,
                                            0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char site[16] = { 0xFE, 0xC0, 0, 0, 0, 0, 0,
                                            0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char mcast[16] = { 0xFF, 0x02, 0, 0, 0, 0, 0,
                                             0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char doc[16] = { 0x20, 0x01, 0x0D, 0xB8, 0, 0, 0,
                                           0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char bench[16] = { 0x20, 0x01, 0x00, 0x02, 0, 0,
                                             0, 0, 0, 0, 0, 0, 0,
                                             0, 0, 1 };
    static const unsigned char discard[16] = { 0x01, 0, 0, 0, 0, 0, 0,
                                               0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const unsigned char mapped_lo[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                 0xFF, 0xFF, 127, 0, 0, 1 };
    static const unsigned char mapped_pub[16] = { 0, 0, 0, 0, 0, 0, 0,
                                                  0, 0, 0, 0xFF, 0xFF, 8, 8,
                                                  8, 8 };
    static const unsigned char nat64_lo[16] = { 0x00, 0x64, 0xFF, 0x9B, 0, 0,
                                                0, 0, 0, 0, 0, 0,
                                                127, 0, 0, 1 };
    static const unsigned char nat64_pub[16] = { 0x00, 0x64, 0xFF, 0x9B, 0,
                                                 0, 0, 0, 0, 0,
                                                 0, 0, 8, 8, 8,
                                                 8 };
    static const unsigned char pub1[16] = { 0x26, 0x06, 0x47, 0x00, 0, 0, 0,
                                            0, 0, 0, 0, 0, 0, 0,
                                            0, 0x11 };
    static const unsigned char pub2[16] = { 0x20, 0x01, 0x48, 0x60, 0x48,
                                            0x60, 0, 0, 0, 0, 0, 0,
                                            0, 0, 0, 0x88 };

    ASSERT_EQ(nm_addr_is_public(6, zero), 0);
    ASSERT_EQ(nm_addr_is_public(6, loop), 0);
    ASSERT_EQ(nm_addr_is_public(6, ula), 0);
    ASSERT_EQ(nm_addr_is_public(6, link), 0);
    ASSERT_EQ(nm_addr_is_public(6, site), 0);
    ASSERT_EQ(nm_addr_is_public(6, mcast), 0);
    ASSERT_EQ(nm_addr_is_public(6, doc), 0);
    ASSERT_EQ(nm_addr_is_public(6, bench), 0);
    ASSERT_EQ(nm_addr_is_public(6, discard), 0);
    ASSERT_EQ(nm_addr_is_public(6, mapped_lo), 0);
    ASSERT_EQ(nm_addr_is_public(6, mapped_pub), 1);
    ASSERT_EQ(nm_addr_is_public(6, nat64_lo), 0);
    ASSERT_EQ(nm_addr_is_public(6, nat64_pub), 1);
    ASSERT_EQ(nm_addr_is_public(6, pub1), 1);
    ASSERT_EQ(nm_addr_is_public(6, pub2), 1);
    ASSERT_EQ(nm_addr_is_public(5, pub1), 0);
    ASSERT_EQ(nm_addr_is_public(4, NULL), 0);
}

int main(void)
{
    printf("test_addr_policy:\n");
    RUN_TEST(test_addr_policy_v4);
    RUN_TEST(test_addr_policy_v6);
    TEST_SUMMARY();
}
