/* addr_policy.c - pure network-order address classification. */

#include "addr_policy.h"

static int v4_public(const unsigned char *b)
{
    unsigned a0 = b[0], a1 = b[1], a2 = b[2];
    if (a0 == 0 || a0 == 10 || a0 == 127)
        return 0; /* this network, RFC1918, loopback */
    if (a0 == 100 && (a1 & 0xC0) == 64)
        return 0; /* CGNAT 100.64/10 */
    if (a0 == 169 && a1 == 254)
        return 0; /* link-local (cloud metadata) */
    if (a0 == 172 && a1 >= 16 && a1 <= 31)
        return 0; /* RFC1918 */
    if (a0 == 192 && a1 == 0 && a2 == 0)
        return 0; /* IETF protocol assignments */
    if (a0 == 192 && a1 == 0 && a2 == 2)
        return 0; /* TEST-NET-1 */
    if (a0 == 192 && a1 == 88 && a2 == 99)
        return 0; /* deprecated 6to4 relay */
    if (a0 == 192 && a1 == 168)
        return 0; /* RFC1918 */
    if (a0 == 198 && (a1 == 18 || a1 == 19))
        return 0; /* benchmarking 198.18/15 */
    if (a0 == 198 && a1 == 51 && a2 == 100)
        return 0; /* TEST-NET-2 */
    if (a0 == 203 && a1 == 0 && a2 == 113)
        return 0; /* TEST-NET-3 */
    if (a0 >= 224)
        return 0; /* multicast + reserved + broadcast */
    return 1;
}

int nm_addr_is_public(int af, const unsigned char *b)
{
    if (!b)
        return 0;
    if (af == 4)
        return v4_public(b);
    if (af != 6)
        return 0;

    int first10_zero = 1;
    for (int i = 0; i < 10; i++)
        if (b[i] != 0)
            first10_zero = 0;
    if (first10_zero && b[10] == 0xFF && b[11] == 0xFF)
        return v4_public(b + 12); /* IPv4-mapped */
    if (first10_zero && b[10] == 0 && b[11] == 0) {
        int tail_zero = b[12] == 0 && b[13] == 0 && b[14] == 0;
        if (tail_zero && (b[15] == 0 || b[15] == 1))
            return 0;             /* :: unspecified, ::1 loopback */
        return v4_public(b + 12); /* IPv4-compatible */
    }
    /* NAT64 well-known prefix 64:ff9b::/96: judge the embedded v4. */
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B) {
        int z = 1;
        for (int i = 4; i < 12; i++)
            if (b[i] != 0)
                z = 0;
        if (z)
            return v4_public(b + 12);
    }
    if ((b[0] & 0xFE) == 0xFC)
        return 0; /* unique local fc00::/7 */
    if (b[0] == 0xFE)
        return 0; /* link-local fe80::/10 + site-local fec0::/10 */
    if (b[0] == 0xFF)
        return 0; /* multicast */
    if (b[0] == 0x01 && b[1] == 0 && b[2] == 0 && b[3] == 0 && b[4] == 0 &&
        b[5] == 0 && b[6] == 0 && b[7] == 0)
        return 0; /* discard 100::/64 */
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8)
        return 0; /* documentation 2001:db8::/32 */
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x02 &&
        b[4] == 0 && b[5] == 0)
        return 0; /* benchmarking 2001:2::/48 */
    return 1;
}
