/* strbuf.h - the shared growable byte buffer.
 *
 * One shape for every tool-side accumulation: a response body, a built
 * URL, the extracted page text. The memory model is the repo's
 * (memory reuse): the buffer grows geometrically and
 * nm_strbuf_reset() keeps the capacity for the next hop or round
 * instead of freeing and re-growing. Appends never fail the caller one
 * by one: an allocation failure latches `failed`, later appends become
 * no-ops, and the caller checks once at the boundary with
 * nm_strbuf_ok(). Pure C: no OS, no nacre, no transport.
 */

#ifndef NM_STRBUF_H
#define NM_STRBUF_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmStrBuf
{
    char *p;    /* NUL-terminated at p[len]; NULL until the first append */
    size_t len; /* bytes held (embedded NULs are kept) */
    size_t cap; /* allocated bytes, including the NUL */
    int failed; /* sticky OOM latch: 1 = the buffer could not be grown */
} NmStrBuf;

/* Release the heap bytes and return to the zero state. */
void nm_strbuf_free(NmStrBuf *b);

/* Keep the allocation, drop the content: len = 0, p[0] = '\0' (when
 * allocated), failed cleared. The reuse verb every per-hop/per-call
 * loop calls. */
void nm_strbuf_reset(NmStrBuf *b);

/* Make room for `extra` more bytes plus the trailing NUL, growing
 * geometrically. 0 on success; -1 on OOM (latches `failed`). */
int nm_strbuf_grow(NmStrBuf *b, size_t extra);

/* Append bytes (embedded NULs included) and keep the NUL terminator. */
void nm_strbuf_add(NmStrBuf *b, const char *s, size_t n);
void nm_strbuf_puts(NmStrBuf *b, const char *s);
void nm_strbuf_putc(NmStrBuf *b, char c);

/* 0 when an append could not be held (the sticky OOM latch). */
int nm_strbuf_ok(const NmStrBuf *b);

/* Hand the heap bytes to the caller (heap-owned NUL-terminated text);
 * the buffer returns to the zero state. NULL when nothing was held. */
char *nm_strbuf_detach(NmStrBuf *b);

#ifdef __cplusplus
}
#endif

#endif /* NM_STRBUF_H */
