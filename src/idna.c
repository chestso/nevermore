/* idna.c - a DNS host name to its ASCII (A-label) form (see idna.h). */

#include "idna.h"

#include <stdint.h>
#include <string.h>

#define IDNA_LABEL_MAX 63
/* A label of 63 code points is at most 252 UTF-8 bytes; anything longer
 * cannot encode to a 63-byte A-label, so it is refused before encoding. */
#define IDNA_LABEL_IN_MAX 255
#define IDNA_HOST_MAX     253

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* Decode one UTF-8 code point at s[*pos] within s[0..n) and advance *pos.
 * Returns the code point, or -1 on malformed input: an over-long form, a
 * surrogate, anything above U+10FFFF, a truncated sequence or a NUL. */
static long utf8_next(const char *s, size_t n, size_t *pos)
{
    unsigned char c = (unsigned char)s[*pos];
    size_t i = *pos + 1;
    unsigned char lo = 0x80, hi = 0xBF;
    long cp;
    size_t need;

    if (c == 0)
        return -1;
    if (c < 0x80) {
        *pos = i;
        return (long)c;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        cp = c & 0x1F;
        need = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
        cp = c & 0x0F;
        need = 2;
        if (c == 0xE0)
            lo = 0xA0; /* no over-long 3-byte form */
        if (c == 0xED)
            hi = 0x9F; /* no surrogate */
    } else if (c >= 0xF0 && c <= 0xF4) {
        cp = c & 0x07;
        need = 3;
        if (c == 0xF0)
            lo = 0x90; /* no over-long 4-byte form */
        if (c == 0xF4)
            hi = 0x8F; /* nothing above U+10FFFF */
    } else {
        return -1;
    }
    if (n - i < need)
        return -1;
    for (size_t k = 0; k < need; k++) {
        unsigned char cc = (unsigned char)s[i + k];
        unsigned char l = k == 0 ? lo : 0x80;
        unsigned char h = k == 0 ? hi : 0xBF;
        if (cc < l || cc > h)
            return -1;
        cp = (cp << 6) | (cc & 0x3F);
    }
    *pos = i + need;
    return cp;
}

/* RFC 3492 bias adaptation. */
static uint32_t pc_adapt(uint32_t delta, uint32_t numpoints, int first)
{
    uint32_t k = 0;
    delta = first ? delta / 700u : delta / 2u;
    delta += delta / numpoints;
    while (delta > ((36u - 1u) * 26u) / 2u) {
        delta /= 36u - 1u;
        k += 36u;
    }
    return k + (36u * delta) / (delta + 38u);
}

/* One punycode digit: 0..25 -> a..z, 26..35 -> 0..9. */
static char pc_digit(uint32_t d)
{
    return d < 26u ? (char)('a' + d) : (char)('0' + (d - 26u));
}

/* Punycode-encode the label s[0..n) into out[*olen..cap), after the
 * "xn--" prefix the caller wrote. 0 on success; -1 on malformed input or
 * when cap cannot hold the result. */
static int pc_encode(const char *s, size_t n, char *out, size_t cap,
                     size_t *olen)
{
    size_t o = *olen;
    uint32_t total = 0, basic = 0;
    uint32_t h, delta = 0, nval = 0x80, bias = 72;

    for (size_t p = 0; p < n;) {
        size_t q = p;
        long cp = utf8_next(s, n, &q);
        if (cp < 0)
            return -1;
        total++;
        if (cp < 0x80) {
            if (o + 1 >= cap)
                return -1;
            out[o++] = ascii_lower((char)cp);
            basic++;
        }
        p = q;
    }
    h = basic;
    if (basic > 0) {
        if (o + 1 >= cap)
            return -1;
        out[o++] = '-';
    }
    while (h < total) {
        uint32_t m = UINT32_MAX;
        for (size_t p = 0; p < n;) {
            size_t q = p;
            long cp = utf8_next(s, n, &q);
            if (cp < 0)
                return -1;
            if ((uint32_t)cp >= nval && (uint32_t)cp < m)
                m = (uint32_t)cp;
            p = q;
        }
        delta += (m - nval) * (h + 1u);
        nval = m;
        for (size_t p = 0; p < n;) {
            size_t q = p;
            long cp = utf8_next(s, n, &q);
            if (cp < 0)
                return -1;
            if ((uint32_t)cp < nval) {
                delta++;
            } else if ((uint32_t)cp == nval) {
                uint32_t v = delta;
                for (uint32_t k = 36;; k += 36) {
                    uint32_t t =
                        k <= bias ? 1u : (k >= bias + 26u ? 26u : k - bias);
                    if (v < t)
                        break;
                    if (o + 1 >= cap)
                        return -1;
                    out[o++] = pc_digit(t + (v - t) % (36u - t));
                    v = (v - t) / (36u - t);
                }
                if (o + 1 >= cap)
                    return -1;
                out[o++] = pc_digit(v);
                bias = pc_adapt(delta, h + 1u, h == basic);
                delta = 0;
                h++;
            }
            p = q;
        }
        delta++;
        nval++;
    }
    *olen = o;
    return 0;
}

int nm_idna_host(const char *host, size_t len, char *out, size_t cap)
{
    if (!host || !out || cap == 0)
        return -1;
    /* A single trailing dot is the root: preserved, and not counted
     * against the 253. */
    size_t body = len;
    int root = 0;
    if (body > 0 && host[body - 1] == '.') {
        root = 1;
        body--;
    }
    if (body == 0 || body > IDNA_HOST_MAX)
        return -1;
    for (size_t p = 0; p < body;) {
        size_t q = p;
        if (utf8_next(host, body, &q) < 0)
            return -1;
        p = q;
    }
    size_t o = 0;
    for (size_t start = 0;;) {
        size_t end = start;
        while (end < body && host[end] != '.')
            end++;
        size_t n = end - start;
        if (n == 0 || n > IDNA_LABEL_IN_MAX)
            return -1;
        int high = 0;
        for (size_t i = 0; i < n; i++)
            if ((unsigned char)host[start + i] >= 0x80)
                high = 1;
        if (!high) {
            if (n > IDNA_LABEL_MAX || o + n + 1 > cap)
                return -1;
            memcpy(out + o, host + start, n);
            o += n;
        } else {
            size_t lstart = o;
            if (o + 5 > cap)
                return -1;
            memcpy(out + o, "xn--", 4);
            o += 4;
            if (pc_encode(host + start, n, out, cap, &o) != 0)
                return -1;
            if (o - lstart > IDNA_LABEL_MAX)
                return -1;
        }
        if (end == body)
            break;
        if (o + 2 > cap)
            return -1;
        out[o++] = '.';
        start = end + 1;
    }
    if (root) {
        if (o + 2 > cap)
            return -1;
        out[o++] = '.';
    }
    if (o + 1 > cap)
        return -1;
    out[o] = '\0';
    return 0;
}
