/* inflate.h - gzip member decoder (RFC 1950/1951/1952), pure and
 * incremental.
 *
 * Why hand-rolled: the transport asks for compressed bodies and must be
 * able to read them, and the house rule is zero dependencies — zlib stays
 * out unless the tree already links it, and it does not. Pure module: no
 * I/O, no globals, no thread state; every failure names its reason through
 * a borrowed static string (the one exception is the OOM reason, exported
 * as NM_INFLATE_E_OOM so the transport can map it to ERR_NOMEM).
 *
 * Streaming shape — the connection pulls:
 *
 *   inf = nm_inflate_new(max_out);
 *   while (wire bytes pending)      nm_inflate_feed(inf, chunk, n, &err);
 *   while (caller wants output)     nm_inflate_drain(inf, buf, cap, &err);
 *   at the wire body's framing end  nm_inflate_finish(inf, &err);
 *
 * feed() decodes greedily whatever the input allows; drain() moves decoded
 * bytes to the caller (what is produced but undrained is held internally,
 * bounded by max_out); finish() runs when the FRAMING of the compressed
 * stream ended — it verifies the gzip stream truly ended where it should
 * (every member complete, no trailing garbage) and flips done. A sticky
 * error repeats its reason on every later call and poisons finish().
 *
 * The bomb backstop: max_out bounds TOTAL decoded bytes across all members
 * of a concatenated stream; exceeding it mid-decode is a named error, never
 * an allocation blowup. Production callers keep their tighter budgets
 * anyway (the fetch's body cap counts DECODED bytes and trips first);
 * nm_inflate_new takes the ceiling the transport itself imposes.
 */

#ifndef NM_INFLATE_H
#define NM_INFLATE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The OOM reason, exported for the transport's status mapping. */
#define NM_INFLATE_E_OOM "out of memory"

typedef struct NmInflate NmInflate;

/* Create a decoder bounded at max_out total decoded bytes. NULL on OOM. */
NmInflate *nm_inflate_new(size_t max_out);

/* Push compressed bytes in (any chunking). Returns 0, or -1 with *err
 * naming the reason (a truncated input is NOT an error here — it is the
 * normal mid-stream stall; only corruption, caps and memory are). */
int nm_inflate_feed(NmInflate *, const uint8_t *in, size_t len,
                    const char **err);

/* Drain up to cap decoded bytes into out. >0 = produced, 0 = nothing
 * available now (need more input, or done), -1 = fatal (*err names it). */
long nm_inflate_drain(NmInflate *, uint8_t *out, size_t cap,
                      const char **err);

/* The wire body reached its framing end: verify the gzip stream ended
 * cleanly (all fed members complete, nothing trailing) and flip done.
 * Returns 0, or -1 with *err ("truncated gzip stream", trailing garbage,
 * an empty stream…). Call exactly once, at the framing end. */
int nm_inflate_finish(NmInflate *, const char **err);

/* 1 once finish() has verified the stream. */
int nm_inflate_done(const NmInflate *);

void nm_inflate_free(NmInflate *);

#ifdef __cplusplus
}
#endif

#endif /* NM_INFLATE_H */
