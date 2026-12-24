/* strbuf.c - the shared growable byte buffer (see strbuf.h). */

#include "strbuf.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void nm_strbuf_free(NmStrBuf *b)
{
    if (!b)
        return;
    free(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = 0;
}

void nm_strbuf_reset(NmStrBuf *b)
{
    if (!b)
        return;
    b->len = 0;
    b->failed = 0;
    if (b->p)
        b->p[0] = '\0';
}

int nm_strbuf_grow(NmStrBuf *b, size_t extra)
{
    if (!b || b->failed)
        return -1;
    if (extra > SIZE_MAX - b->len - 1) {
        b->failed = 1;
        return -1;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap)
        return 0;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *np = realloc(b->p, ncap);
    if (!np) {
        b->failed = 1;
        return -1;
    }
    b->p = np;
    b->cap = ncap;
    return 0;
}

void nm_strbuf_add(NmStrBuf *b, const char *s, size_t n)
{
    if (!b || !s || n == 0)
        return;
    if (nm_strbuf_grow(b, n) != 0)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

void nm_strbuf_puts(NmStrBuf *b, const char *s)
{
    if (s)
        nm_strbuf_add(b, s, strlen(s));
}

void nm_strbuf_putc(NmStrBuf *b, char c)
{
    if (!b || b->failed)
        return;
    if (nm_strbuf_grow(b, 1) != 0)
        return;
    b->p[b->len++] = c;
    b->p[b->len] = '\0';
}

int nm_strbuf_ok(const NmStrBuf *b)
{
    return !b || !b->failed;
}

char *nm_strbuf_detach(NmStrBuf *b)
{
    if (!b)
        return NULL;
    char *p = b->p;
    if (p)
        p[b->len] = '\0';
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = 0;
    return p;
}
