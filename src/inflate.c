/* inflate.c - the gzip member decoder behind inflate.h.
 *
 * Layout of the machinery, in the order a byte meets it:
 *
 *   feed()   -> in[] backlog -> process() drives the stage machine:
 *                gzip member header (byte fields) -> deflate blocks
 *                (stored / fixed / dynamic Huffman) -> per-member trailer
 *                (CRC32 + ISIZE) -> concatenated-member peek.
 *   drain()  -> hands the caller what decode produced. The decode history
 *                doubles as the LZ77 window AND the drain source, so it is
 *                append-only here — an overlapping match may reference
 *                bytes the caller already took.
 *   finish() -> the wire body's framing end: verify the stream ended
 *                cleanly (every member complete, nothing trailing) and
 *                flip done.
 *
 * Two disciplines keep the bit layer honest:
 *
 *  - The accumulator holds AT MOST ONE pulled byte (refill only when
 *    empty), so "align to a byte boundary" is well defined: drop the
 *    remainder bits, or hand a wholly-unconsumed byte back to the backlog.
 *  - Every bit-level parse saves its position (the shared walk candidate or
 *    an InfPhase), because a stall is the NORMAL mid-stream state: the
 *    input simply has not arrived yet. Nothing is dropped between feeds —
 *    the same contract the transport's head parser keeps.
 *
 * Canonical Huffman decoding is the textbook incremental walk (counts +
 * symbols sorted by (length, symbol), the first-value recurrence,
 * membership checked at every length) rather than expanded tables: O(codelen)
 * per symbol, and the fixture matrix pins it against the system gzip's own
 * output.
 */

#include "inflate.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- */
/* Bounds + error vocabulary                                        */
/* ---------------------------------------------------------------- */

#define INF_MAXBITS 15
/* The input backstop's slack over max_out: gzip can EXPAND slightly
 * (stored blocks carry five bytes of overhead), so the compressed side is
 * allowed to run a little ahead of the decoded cap — anything past this is
 * a peer whose input cannot possibly stay inside the decoded budget. */
#define INF_IN_SLACK (64u * 1024u)
/* Gzip option fields (extra/name/comment) together: bounded, never grown
 * by a verbose peer. */
#define INF_HDR_FIELDS_MAX 1024

static const char E_MAGIC[] = "not a gzip member: bad magic";
static const char E_CM[] = "unsupported compression method";
static const char E_BIGNAME[] = "gzip header fields exceed the cap";
static const char E_BTYPE[] = "invalid deflate block type";
static const char E_STOREDLEN[] = "stored block length mismatch";
static const char E_HUFF[] = "invalid Huffman code";
static const char E_LITLEN[] = "invalid literal/length symbol";
static const char E_DISTSYM[] = "invalid distance symbol";
static const char E_WINDOW[] = "match distance beyond the window";
static const char E_CAP[] = "decoded output exceeded the cap";
static const char E_INPUT[] = "gzip input exceeds the decoded budget";
static const char E_TRUNC[] = "truncated gzip stream";
static const char E_TAIL[] = "trailing bytes after gzip stream";
static const char E_EMPTY[] = "empty gzip stream";
static const char E_CRC[] = "gzip checksum mismatch";
static const char E_ISIZE[] = "gzip size mismatch";
static const char E_DDICT[] = "deflate preset dictionary not supported";
static const char E_ADLER[] = "deflate checksum mismatch";
static const char E_TRUNC_DF[] = "truncated deflate stream";
static const char E_TAIL_DF[] = "trailing bytes after deflate stream";
static const char E_EMPTY_DF[] = "empty deflate stream";

/* Which framing the stream carries (inflate.h): gzip members, or one
 * deflate stream whose zlib-or-raw framing ST_DF_HDR sniffs. */
typedef enum
{
    INF_MODE_GZIP = 0,
    INF_MODE_DEFLATE
} InfMode;

/* ---------------------------------------------------------------- */
/* Canonical Huffman tree (built per dynamic block; the fixed presets
 * reuse the same builder)                                          */
/* ---------------------------------------------------------------- */

typedef struct
{
    uint16_t count[INF_MAXBITS + 2];   /* codes of each length       */
    uint16_t idxbase[INF_MAXBITS + 2]; /* symbols' slot per length   */
    uint16_t firstv[INF_MAXBITS + 2];  /* first code VALUE per length*/
    uint16_t sym[320];                 /* (length, symbol) ordered   */
} InflTree;

/* Build from a length array (0 = unused). Returns 0, or -1 when the
 * lengths are over-subscribed. An INCOMPLETE set is legal (real encoders
 * emit them; zlib's own output among them) — only a decode attempt names
 * it, as E_HUFF. */
static int tree_build(InflTree *t, const uint8_t *lens, int nsym)
{
    memset(t, 0, sizeof(*t));
    for (int i = 0; i < nsym; i++)
        if (lens[i]) {
            if (lens[i] > INF_MAXBITS)
                return -1;
            t->count[lens[i]]++;
        }
    /* The Kraft sum, incrementally: a negative remainder means more codes
     * than the length space holds — over-subscribed, rejected here. */
    long remain = 1;
    for (int l = 1; l <= INF_MAXBITS; l++) {
        remain = (remain << 1) - (long)t->count[l];
        if (remain < 0)
            return -1;
    }
    /* Slot bases (prefix sums of counts) and the canonical first-value
     * recurrence: firstv[1] = 0; firstv[l+1] = (firstv[l]+count[l]) << 1.
     * A passing tree's values provably fit the width (the Kraft check
     * bounds them), so the uint16 arithmetic cannot wrap. */
    t->firstv[1] = 0;
    for (int l = 1; l <= INF_MAXBITS; l++) {
        t->idxbase[l + 1] = (uint16_t)(t->idxbase[l] + t->count[l]);
        t->firstv[l + 1] = (uint16_t)((t->firstv[l] + t->count[l]) << 1);
    }
    uint16_t pos[INF_MAXBITS + 2];
    for (int l = 1; l <= INF_MAXBITS; l++)
        pos[l] = t->idxbase[l];
    for (int l = 1; l <= INF_MAXBITS; l++)
        for (int i = 0; i < nsym; i++)
            if (lens[i] == (uint8_t)l)
                t->sym[pos[l]++] = (uint16_t)i;
    return 0;
}

/* The two preset trees of a FIXED block (RFC 1951 §3.2.6), built per use
 * on the stack: cheap, and no shared mutable state to think about. */
static void fixed_trees(InflTree *lit, InflTree *dist)
{
    uint8_t lens[288];
    for (int i = 0; i <= 143; i++)
        lens[i] = 8;
    for (int i = 144; i <= 255; i++)
        lens[i] = 9;
    for (int i = 256; i <= 279; i++)
        lens[i] = 7;
    for (int i = 280; i < 288; i++)
        lens[i] = 8;
    tree_build(lit, lens, 288);
    uint8_t dl[32];
    memset(dl, 0, sizeof(dl));
    for (int i = 0; i < 30; i++)
        dl[i] = 5;
    tree_build(dist, dl, 30);
}

/* Length/distance tables (RFC 1951 §3.2.5). Literal/length symbols
 * 257..284 live here; 285 is the special 258-no-extra case; 286/287 are
 * invalid on arrival. */
static const uint16_t LEN_BASE[28] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19,
    23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163,
    195, 227
};
static const uint8_t LEN_EXTRA[28] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4,
    5, 5, 5, 5
};
static const uint16_t DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13,
    17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073,
    4097, 6145, 8193, 12289, 16385, 24577
};
static const uint8_t DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* The code-length code's symbol order (RFC 1951 §3.2.7). */
static const uint8_t CLEN_ORDER[19] = { 16, 17, 18, 0, 8, 7, 9, 6,
                                        10, 5, 11, 4, 12, 3, 13, 2,
                                        14, 1, 15 };

/* ---------------------------------------------------------------- */
/* The decoder                                                      */
/* ---------------------------------------------------------------- */

/* Stage machine. Bit-level parses keep their position here (the shared
 * walk fields or an InfPhase) so a stall is a pause, never a loss. */
enum
{
    ST_GH_HDR = 0,    /* the fixed 10-byte member header              */
    ST_GH_EXTRA_LEN,  /* FEXTRA: the 2-byte length field              */
    ST_GH_EXTRA_DATA, /* FEXTRA: the payload                          */
    ST_GH_NAME,       /* FNAME: NUL-terminated                        */
    ST_GH_COMMENT,    /* FCOMMENT: NUL-terminated                     */
    ST_GH_FHCRC,      /* FHCRC: skipped, not verified (see the note)  */
    ST_BLOCK_HDR,     /* BFINAL + BTYPE (3 bits)                      */
    ST_STORED_LEN,    /* stored block: LEN + ~LEN (4 bytes)           */
    ST_STORED_DATA,   /* stored block: the raw run                    */
    ST_DH,            /* dynamic header (sub-stepped, see dh_step)    */
    ST_SYMBOL,        /* the literal/length walk                      */
    ST_EXTRA_BITS,    /* a length's or a distance's extra bits        */
    ST_DIST,          /* the distance walk                            */
    ST_TRAILER,       /* gzip: CRC32 + ISIZE (8 bytes)                */
    ST_MEMBER_DONE,   /* gzip: aligned; peek for another member's magic */
    ST_DF_HDR,        /* deflate: peek the 2-byte zlib/raw framing    */
    ST_ADLER,         /* deflate: the 4-byte zlib Adler-32 trailer    */
    ST_DF_DONE,       /* deflate: aligned single-stream end           */
    ST_FINISHED
};

/* Sub-steps of the dynamic header. */
enum
{
    DH_HLIT = 0,
    DH_HDIST,
    DH_HCLEN,
    DH_CLEN_SEQ,
    DH_FILL
};

/* A saved bit phase: `got` of `need` bits collected, MSB-first (codes) or
 * LSB-first (extra fields). Resumable across feeds by construction. */
typedef struct
{
    int got;
    unsigned val;
    int need;
} InfPhase;

struct NmInflate
{
    /* Compressed backlog: bytes not yet pushed into the bit accumulator.
     * ip is the consumption cursor; feed() compacts after processing. */
    uint8_t *in;
    size_t in_len, in_cap, ip;

    /* Decode history: append-only (the cap bounds it), serving as BOTH
     * the LZ77 window and the drain source — drain_off marks what the
     * caller already took. Append-only is what makes an overlapping match
     * correct even after bytes were drained: the history never moves. */
    uint8_t *hist;
    size_t hist_len, hist_cap, drain_off;
    size_t max_out, out_total; /* the bomb ceiling and the running total */

    size_t fed_total; /* accepted input ever (the backstop's counter) */

    /* The bit accumulator: AT MOST ONE pulled byte (the refill discipline
     * the align-to-byte rule depends on). */
    uint8_t acc;
    int cnt;

    int stage;
    int bfinal; /* the current block's FINAL bit, held across the block */
    size_t stored_left;

    /* Framing (inflate.h). Gzip is the default; deflate sniffs its own
     * framing at ST_DF_HDR (df_zlib: 1 = RFC 1950, header consumed). */
    InfMode mode;
    int df_zlib;
    uint32_t adler_a, adler_b; /* running Adler-32 (zlib trailer) */

    /* Member-header option fields. */
    int gh_todo;         /* remaining optional-field flags, in RFC order */
    int gh_after_member; /* entered via a concatenated member: the magic was
                          * checked at the seam, only the rest validates */
    size_t gh_xlen;      /* FEXTRA payload left */
    size_t gh_scan;      /* name/comment bytes scanned (the oversized guard) */

    /* Dynamic header state. */
    int dh_step;
    int hlit, hdist, hclen;
    uint8_t d_clen[19];
    uint8_t d_lens[288];
    uint8_t d_dists[32];
    InflTree clen_t, lit_t, dist_t;

    /* The shared symbol-walk position (candidate value + length, MSB-first):
     * the LIT, DIST and code-length walks all pause HERE, one at a time. */
    int walk_len;
    unsigned walk_cand;
    InfPhase ph;                /* the active extra/repeat bit phase */
    int ex_target;              /* ST_EXTRA_BITS: 0 = length, 1 = distance */
    size_t pend_len, pend_dist; /* resolved pending copy operands */

    /* DH_FILL's repeat-code state. */
    int fill_i;                       /* length slots stored so far (across both arrays) */
    int rep_left;                     /* repeats owed by the current 16/17/18 */
    int rep_has_prev;                 /* whether a repeated length exists yet */
    uint8_t rep_val;                  /* what the repeats write (prev length, or 0) */
    int dh_wait_rep;                  /* paused INSIDE a repeat's extra-bit count */
    int rep_bits, rep_base, rep_keep; /* that count's shape */

    /* Integrity, per member. */
    uint32_t crc;
    uint32_t member_plain;
    size_t stream_produced; /* bytes emitted in THIS member (the window) */

    int members_done;
    int done;
    const char *err;
};

/* ---------------------------------------------------------------- */
/* Small helpers                                                    */
/* ---------------------------------------------------------------- */

static void set_err(NmInflate *s, const char *why)
{
    if (!s->err)
        s->err = why;
}

/* The sticky-error predicate every stage entry reads. */
static int failed(const NmInflate *s) { return s->err != NULL; }

/* Grow the compressed backlog to hold `want` bytes. 0 ok, -1 OOM. */
static int in_reserve(NmInflate *s, size_t want)
{
    if (want <= s->in_cap)
        return 0;
    size_t c = s->in_cap ? s->in_cap : 256;
    while (c < want)
        c *= 2;
    uint8_t *p = realloc(s->in, c);
    if (!p)
        return -1;
    s->in = p;
    s->in_cap = c;
    return 0;
}

/* Append one decoded byte: cap-checked, history-fed, CRC-fed. 0 ok, -1
 * sticky error (the cap or memory). */
static int emit_byte(NmInflate *s, uint8_t b)
{
    if (s->out_total >= s->max_out) {
        set_err(s, E_CAP);
        return -1;
    }
    if (s->hist_len == s->hist_cap) {
        size_t c = s->hist_cap ? s->hist_cap * 2 : 1024;
        if (c > s->max_out)
            c = s->max_out;
        uint8_t *p = realloc(s->hist, c);
        if (!p) {
            set_err(s, NM_INFLATE_E_OOM);
            return -1;
        }
        s->hist = p;
        s->hist_cap = c;
    }
    s->hist[s->hist_len++] = b;
    s->out_total++;
    s->member_plain++;
    s->stream_produced++;
    /* CRC32 (reflected, poly 0xEDB88320), bitwise: tens of millions of
     * trivial iterations across a 6 MB document — milliseconds of work on
     * a fetch path, and no table to allocate. */
    s->crc ^= b;
    for (int i = 0; i < 8; i++)
        s->crc = (s->crc >> 1) ^
                 (0xEDB88320u & (uint32_t)(-(int32_t)(s->crc & 1)));
    /* Adler-32 (RFC 1950), the zlib framing's checksum; gzip ignores it. */
    s->adler_a += b;
    if (s->adler_a >= 65521u)
        s->adler_a -= 65521u;
    s->adler_b = (s->adler_b + s->adler_a) % 65521u;
    return 0;
}

/* The bit accumulator: pop one bit (-1 = the backlog is dry: a stall).
 * Refill discipline: exactly one byte at a time, only when empty — so the
 * accumulator never spans a byte boundary and align is exact. */
static int pop_bit(NmInflate *s)
{
    if (s->cnt == 0) {
        if (s->ip >= s->in_len)
            return -1;
        s->acc = s->in[s->ip++];
        s->cnt = 8;
    }
    int b = s->acc & 1;
    s->acc >>= 1;
    s->cnt--;
    return b;
}

/* Collect `need` bits MSB-first (codes) or LSB-first (extra fields),
 * resumable. 1 = complete, 0 = stalled (the position is kept). */
static int phase_bits(NmInflate *s, InfPhase *p, int msb_first)
{
    while (p->got < p->need) {
        int b = pop_bit(s);
        if (b < 0)
            return 0;
        if (msb_first)
            p->val = (p->val << 1) | (unsigned)b;
        else
            p->val |= (unsigned)b << p->got;
        p->got++;
    }
    return 1;
}

/* Align to the next byte boundary of the BIT STREAM: drop the current
 * byte's remainder bits — or hand back a wholly unconsumed pulled byte,
 * which the one-byte-at-a-time discipline makes identifiable. */
static void align_bits(NmInflate *s)
{
    if (s->cnt == 8) {
        s->ip--; /* pulled but never consumed: give it back */
    }
    s->cnt = 0;
    s->acc = 0;
}

static size_t bytes_have(const NmInflate *s) { return s->in_len - s->ip; }

/* Walk the given tree with the SHARED saved position; 1 = a symbol is
 * ready in *out, 0 = stalled (position kept), -1 = invalid (no code
 * within MAXBITS — over-subscribed trees were rejected at build). */
static int tree_walk(NmInflate *s, const InflTree *t, unsigned *out)
{
    while (s->walk_len < INF_MAXBITS) {
        int b = pop_bit(s);
        if (b < 0)
            return 0; /* stall: walk_len/walk_cand keep the position */
        s->walk_cand = (s->walk_cand << 1) | (unsigned)b;
        s->walk_len++;
        int l = s->walk_len;
        if (t->count[l] && s->walk_cand >= t->firstv[l] &&
            s->walk_cand < (unsigned)(t->firstv[l] + t->count[l])) {
            *out = t->sym[t->idxbase[l] + (s->walk_cand - t->firstv[l])];
            s->walk_len = 0;
            s->walk_cand = 0;
            return 1;
        }
    }
    return -1;
}

static uint16_t rd_u16(NmInflate *s, size_t off)
{
    return (uint16_t)(s->in[s->ip + off] | (s->in[s->ip + off + 1] << 8));
}

static uint32_t rd_u32(NmInflate *s, size_t off)
{
    return (uint32_t)rd_u16(s, off) | ((uint32_t)rd_u16(s, off + 2) << 16);
}

/* ---------------------------------------------------------------- */
/* Lifecycle                                                        */
/* ---------------------------------------------------------------- */

static NmInflate *inflate_new(size_t max_out, InfMode mode)
{
    NmInflate *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->max_out = max_out;
    s->mode = mode;
    s->stage = mode == INF_MODE_DEFLATE ? ST_DF_HDR : ST_GH_HDR;
    s->crc = 0xFFFFFFFFu;
    s->adler_a = 1;
    s->adler_b = 0;
    return s;
}

NmInflate *nm_inflate_new(size_t max_out)
{
    return inflate_new(max_out, INF_MODE_GZIP);
}

NmInflate *nm_inflate_new_deflate(size_t max_out)
{
    return inflate_new(max_out, INF_MODE_DEFLATE);
}

void nm_inflate_free(NmInflate *s)
{
    if (!s)
        return;
    free(s->in);
    free(s->hist);
    free(s);
}

int nm_inflate_done(const NmInflate *s) { return s ? s->done : 0; }

/* ---------------------------------------------------------------- */
/* The gzip member header                                           */
/* ---------------------------------------------------------------- */

/* What the FLG bits leave to handle, in RFC 1952 order. FHCRC is parsed
 * and SKIPPED, not verified: the flag is rare in the wild, and member
 * integrity rides the CRC32/ISIZE trailer anyway (verified, hard).
 * Reserved FLG bits are ignored the same way most decoders ignore them. */
static void gh_next_after_fields(NmInflate *s)
{
    if (s->gh_todo & 0x04)
        s->stage = ST_GH_EXTRA_LEN;
    else if (s->gh_todo & 0x08)
        s->stage = ST_GH_NAME;
    else if (s->gh_todo & 0x10)
        s->stage = ST_GH_COMMENT;
    else if (s->gh_todo & 0x02)
        s->stage = ST_GH_FHCRC;
    else {
        s->stage = ST_BLOCK_HDR;
        s->ph.got = 0;
        s->ph.val = 0;
        s->ph.need = 3;
    }
}

/* Header progress, one unit per call. Returns 1 = advanced (the caller
 * re-loops), 0 = stalled (input not here yet), -1 = error (sticky). */
static int process_header(NmInflate *s)
{
    switch (s->stage) {
    case ST_GH_HDR:
    {
        /* The fixed part is ten bytes INCLUDING the magic. A concatenated
         * member arrives past its magic (checked at the seam), so only the
         * remaining eight are here — CM/FLG sit one slot earlier. Only the
         * stream's FIRST member validates the magic itself; CM applies to
         * every member. */
        int first = !s->gh_after_member;
        size_t need = (size_t)(first ? 10 : 8);
        if (bytes_have(s) < need)
            return 0;
        const uint8_t *h = s->in + s->ip;
        int cm_at = first ? 2 : 0;
        int flg_at = first ? 3 : 1;
        if (first && (h[0] != 0x1F || h[1] != 0x8B)) {
            set_err(s, E_MAGIC);
            return -1;
        }
        s->gh_after_member = 0;
        if (h[cm_at] != 8) {
            set_err(s, E_CM);
            return -1;
        }
        s->ip += need; /* MTIME/XFL/OS: recorded nowhere, consumed */
        s->gh_todo = h[flg_at] & (0x04 | 0x08 | 0x10 | 0x02);
        s->gh_scan = 0;
        gh_next_after_fields(s);
        return 1;
    }
    case ST_GH_EXTRA_LEN:
        if (bytes_have(s) < 2)
            return 0;
        s->gh_xlen = rd_u16(s, 0);
        s->ip += 2;
        s->stage = ST_GH_EXTRA_DATA;
        return 1;
    case ST_GH_EXTRA_DATA:
        if (s->gh_scan + s->gh_xlen > INF_HDR_FIELDS_MAX) {
            set_err(s, E_BIGNAME);
            return -1;
        }
        if (bytes_have(s) < s->gh_xlen)
            return 0;
        s->ip += s->gh_xlen;
        s->gh_scan = 0;
        s->gh_todo &= ~0x04;
        gh_next_after_fields(s);
        return 1;
    case ST_GH_NAME:
    case ST_GH_COMMENT:
    {
        int bit = (s->stage == ST_GH_NAME) ? 0x08 : 0x10;
        while (s->ip < s->in_len) {
            if (++s->gh_scan > INF_HDR_FIELDS_MAX) {
                set_err(s, E_BIGNAME);
                return -1;
            }
            if (s->in[s->ip] == 0) {
                s->ip++; /* past the NUL */
                s->gh_scan = 0;
                s->gh_todo &= ~bit;
                gh_next_after_fields(s);
                return 1;
            }
            s->ip++;
        }
        return 0; /* NUL not here yet: wait for more input */
    }
    case ST_GH_FHCRC:
        if (bytes_have(s) < 2)
            return 0;
        s->ip += 2;
        s->gh_todo &= ~0x02;
        gh_next_after_fields(s);
        return 1;
    default:
        return 0;
    }
}

/* ---------------------------------------------------------------- */
/* Deflate blocks                                                   */
/* ---------------------------------------------------------------- */

/* Start a fresh bit phase (the caller owns which shape: MSB-first for
 * codes, LSB-first for extra fields). */
static void phase_begin(NmInflate *s, int need)
{
    s->ph.got = 0;
    s->ph.val = 0;
    s->ph.need = need;
}

/* Reset the shared symbol-walk position. The LIT, DIST and code-length
 * walks pause HERE, one at a time, so every tree change goes through
 * this. */
static void walk_begin(NmInflate *s)
{
    s->walk_len = 0;
    s->walk_cand = 0;
}

/* Block tables: STORED skips to its length fields; FIXED builds the
 * presets on the spot; DYNAMIC opens its own resumable header parse. */
static void begin_block_tables(NmInflate *s, int btype)
{
    walk_begin(s);
    if (btype == 0) {
        align_bits(s); /* a stored block starts ON a byte boundary */
        s->stage = ST_STORED_LEN;
        return;
    }
    if (btype == 1) {
        fixed_trees(&s->lit_t, &s->dist_t);
        s->stage = ST_SYMBOL;
        return;
    }
    s->stage = ST_DH;
    s->dh_step = DH_HLIT;
    phase_begin(s, 5);
}

/* One slot of the dynamic fill (lit lengths first, then dist lengths). */
static void fill_store(NmInflate *s, uint8_t v)
{
    if (s->fill_i < s->hlit)
        s->d_lens[s->fill_i] = v;
    else
        s->d_dists[s->fill_i - s->hlit] = v;
    s->fill_i++;
}

/* Close a repeat code once its extra bits are in. */
static void rep_finalize(NmInflate *s)
{
    s->rep_left = s->rep_base + (int)s->ph.val;
    if (!s->rep_keep)
        s->rep_val = 0; /* 17/18 write zeros */
    s->dh_wait_rep = 0;
}

/* The dynamic header, sub-stepped and fully resumable. Returns 1 =
 * advanced, 0 = stalled (every position kept), -1 = error (sticky). */
static int process_dynamic_header(NmInflate *s)
{
    switch (s->dh_step) {
    case DH_HLIT:
    case DH_HDIST:
    case DH_HCLEN:
    {
        /* These are INTEGERS (like the extra-bits fields below), and DEFLATE
         * packs integers LSB-first — only Huffman CODES are MSB-first. */
        if (!phase_bits(s, &s->ph, 0))
            return 0; /* stalled: the phase keeps its place */
        unsigned val = s->ph.val;
        if (s->dh_step == DH_HLIT) {
            s->hlit = 257 + (int)val;
            s->dh_step = DH_HDIST;
            phase_begin(s, 5);
        } else if (s->dh_step == DH_HDIST) {
            s->hdist = 1 + (int)val;
            s->dh_step = DH_HCLEN;
            phase_begin(s, 4);
        } else {
            s->hclen = 4 + (int)val;
            memset(s->d_clen, 0, sizeof(s->d_clen));
            s->fill_i = 0; /* reused as the CLEN sequence index */
            s->dh_step = DH_CLEN_SEQ;
            phase_begin(s, 3);
        }
        return 1;
    }
    case DH_CLEN_SEQ:
    {
        if (s->fill_i >= s->hclen) {
            if (tree_build(&s->clen_t, s->d_clen, 19)) {
                set_err(s, E_HUFF);
                return -1;
            }
            s->fill_i = 0; /* the store counter proper */
            s->rep_left = 0;
            s->rep_has_prev = 0;
            walk_begin(s);
            s->dh_step = DH_FILL;
            return 1;
        }
        if (!phase_bits(s, &s->ph, 0))
            return 0;
        s->d_clen[CLEN_ORDER[s->fill_i++]] = (uint8_t)s->ph.val;
        phase_begin(s, 3);
        return 1;
    }
    case DH_FILL:
    {
        /* Paused inside a repeat count? Finish it first — the tree walk
         * already ran, and re-walking would consume the count's bits as
         * another symbol. */
        if (s->dh_wait_rep) {
            if (!phase_bits(s, &s->ph, 0))
                return 0;
            rep_finalize(s);
            return 1;
        }
        /* Owed repeats (code 16 copies the previous length; 17/18 write
         * zeros): capped by the declared totals — a repeat running past
         * them is a protocol fault. */
        if (s->rep_left > 0) {
            if (s->fill_i + s->rep_left > s->hlit + s->hdist) {
                set_err(s, E_HUFF);
                return -1;
            }
            while (s->rep_left-- > 0)
                fill_store(s, s->rep_val);
            return 1;
        }
        if (s->fill_i >= s->hlit + s->hdist) {
            if (tree_build(&s->lit_t, s->d_lens, s->hlit) ||
                tree_build(&s->dist_t, s->d_dists, s->hdist)) {
                set_err(s, E_HUFF);
                return -1;
            }
            walk_begin(s);
            s->stage = ST_SYMBOL;
            return 1;
        }
        unsigned sym;
        int w = tree_walk(s, &s->clen_t, &sym);
        if (w == 0)
            return 0; /* stalled mid-walk: the position is kept */
        if (w < 0 || sym > 18) {
            set_err(s, E_HUFF);
            return -1;
        }
        if (sym <= 15) {
            fill_store(s, (uint8_t)sym);
            s->rep_has_prev = 1;
            s->rep_val = (uint8_t)sym;
            return 1;
        }
        if (sym == 16 && !s->rep_has_prev) {
            set_err(s, E_HUFF); /* a repeat before any length exists */
            return -1;
        }
        /* 16: repeat the previous length (2 extra bits); 17: zeros (3);
         * 18: zeros (7) — LSB-first counts, stall-resumable. */
        s->rep_bits = (sym == 16) ? 2 : (sym == 17) ? 3
                                                    : 7;
        s->rep_base = (sym == 18) ? 11 : 3;
        s->rep_keep = (sym == 16);
        s->dh_wait_rep = 1;
        phase_begin(s, s->rep_bits);
        if (!phase_bits(s, &s->ph, 0))
            return 0;
        rep_finalize(s);
        return 1;
    }
    default:
        return 0;
    }
}

/* Copy the pending match out of the window. Byte-at-a-time on purpose: a
 * run shorter than its distance MUST copy byte by byte or its tail would
 * read bytes that do not exist yet — the overlap is the point of LZ77. */
static int do_copy(NmInflate *s)
{
    if (s->pend_dist == 0 || s->pend_dist > 32768 ||
        s->pend_dist > s->stream_produced) {
        set_err(s, E_WINDOW);
        return -1;
    }
    size_t start = s->out_total;
    for (size_t i = 0; i < s->pend_len; i++) {
        uint8_t b = s->hist[start - s->pend_dist + i];
        if (emit_byte(s, b))
            return -1;
    }
    return 0;
}

/* The stream's final block ended: align to the byte boundary and go where
 * the framing's end lives — gzip's CRC32+ISIZE trailer, or the deflate
 * trailer (zlib's Adler-32) / the aligned end of a raw stream. */
static void end_of_stream(NmInflate *s)
{
    align_bits(s);
    if (s->mode == INF_MODE_GZIP) {
        s->stage = ST_TRAILER;
    } else if (s->df_zlib) {
        s->stage = ST_ADLER;
    } else {
        /* Raw deflate has no trailer: the final block's end IS the
         * stream's end (members_done is the "a stream completed" flag
         * finish() checks in both modes). */
        s->members_done++;
        s->stage = ST_DF_DONE;
    }
}

/* ---------------------------------------------------------------- */
/* The stage machine                                                */
/* ---------------------------------------------------------------- */

/* Drive the stages until they stall (input exhausted at a decision point)
 * or fail. One unit of progress per turn; every handler keeps its
 * position, so leaving the loop anywhere is safe — the next feed() picks
 * up exactly here. */
static int process(NmInflate *s)
{
    for (;;) {
        if (failed(s))
            return -1;
        int r;
        switch (s->stage) {
        case ST_GH_HDR:
        case ST_GH_EXTRA_LEN:
        case ST_GH_EXTRA_DATA:
        case ST_GH_NAME:
        case ST_GH_COMMENT:
        case ST_GH_FHCRC:
            r = process_header(s);
            break;

        case ST_DF_HDR:
        {
            /* The deflate framing sniff (inflate.h): a valid RFC 1950
             * header — CM 8, CINFO <= 7, the FCHECK rule — selects the
             * zlib framing (header consumed, FDICT refused), anything
             * else is raw DEFLATE starting on these very bytes. */
            if (bytes_have(s) < 2)
                return 0;
            unsigned cmf = s->in[s->ip];
            unsigned flg = s->in[s->ip + 1];
            int zlib = (cmf & 0x0f) == 8 && (cmf >> 4) <= 7 &&
                       ((cmf << 8) | flg) % 31 == 0;
            if (zlib && (flg & 0x20)) {
                set_err(s, E_DDICT);
                return -1;
            }
            if (zlib) {
                s->df_zlib = 1;
                s->ip += 2;
            }
            phase_begin(s, 3);
            s->stage = ST_BLOCK_HDR;
            r = 1;
            break;
        }

        case ST_ADLER:
        {
            align_bits(s);
            if (bytes_have(s) < 4)
                return 0;
            uint32_t want = ((uint32_t)s->in[s->ip] << 24) |
                            ((uint32_t)s->in[s->ip + 1] << 16) |
                            ((uint32_t)s->in[s->ip + 2] << 8) |
                            (uint32_t)s->in[s->ip + 3];
            s->ip += 4;
            uint32_t got = (s->adler_b << 16) | s->adler_a;
            if (want != got) {
                set_err(s, E_ADLER);
                return -1;
            }
            s->members_done++;
            s->stage = ST_DF_DONE;
            r = 1;
            break;
        }

        case ST_DF_DONE:
        {
            /* A deflate body is ONE stream: any byte past its end is a
             * peer's bug, named rather than ignored (gzip's concatenation
             * rule is the gzip framing's own). */
            align_bits(s);
            if (bytes_have(s) > 0) {
                set_err(s, E_TAIL_DF);
                return -1;
            }
            return 0;
        }

        case ST_BLOCK_HDR:
        {
            /* BFINAL first, then BTYPE's two bits, LSB-first overall:
             * v&1 is the final bit, (v>>1)&3 the type. */
            if (!phase_bits(s, &s->ph, 0))
                return 0;
            unsigned v = s->ph.val;
            s->bfinal = (int)(v & 1);
            int btype = (int)((v >> 1) & 3);
            if (btype == 3) {
                set_err(s, E_BTYPE);
                return -1;
            }
            begin_block_tables(s, btype);
            r = 1;
            break;
        }

        case ST_STORED_LEN:
        {
            if (bytes_have(s) < 4)
                return 0;
            uint16_t len = rd_u16(s, 0), nlen = rd_u16(s, 2);
            s->ip += 4;
            if (len != (uint16_t)(~nlen)) {
                set_err(s, E_STOREDLEN);
                return -1;
            }
            s->stored_left = len;
            s->stage = ST_STORED_DATA;
            r = 1;
            break;
        }

        case ST_STORED_DATA:
        {
            size_t avail = bytes_have(s);
            size_t take = avail < s->stored_left ? avail : s->stored_left;
            for (size_t i = 0; i < take; i++) {
                uint8_t b = s->in[s->ip + i];
                if (emit_byte(s, b))
                    return -1;
            }
            s->ip += take;
            s->stored_left -= take;
            if (s->stored_left)
                return 0; /* resume the run on more input */
            if (s->bfinal) {
                end_of_stream(s);
            } else {
                phase_begin(s, 3);
                s->stage = ST_BLOCK_HDR;
            }
            r = 1;
            break;
        }

        case ST_DH:
            r = process_dynamic_header(s);
            break;

        case ST_SYMBOL:
        {
            unsigned sym;
            int w = tree_walk(s, &s->lit_t, &sym);
            if (w == 0)
                return 0; /* stalled mid-code */
            if (w < 0) {
                set_err(s, E_HUFF);
                return -1;
            }
            if (sym < 256) {
                if (emit_byte(s, (uint8_t)sym))
                    return -1;
                r = 1;
            } else if (sym == 256) {
                if (s->bfinal) {
                    end_of_stream(s);
                } else {
                    phase_begin(s, 3);
                    s->stage = ST_BLOCK_HDR;
                }
                r = 1;
            } else if (sym <= 284) {
                int idx = (int)sym - 257;
                s->pend_len = LEN_BASE[idx];
                s->ex_target = 0;
                if (LEN_EXTRA[idx]) {
                    phase_begin(s, LEN_EXTRA[idx]);
                    s->stage = ST_EXTRA_BITS;
                } else {
                    walk_begin(s);
                    s->stage = ST_DIST;
                }
                r = 1;
            } else if (sym == 285) {
                s->pend_len = 258;
                walk_begin(s);
                s->stage = ST_DIST;
                r = 1;
            } else {
                set_err(s, E_LITLEN); /* 286/287 are not symbols */
                return -1;
            }
            break;
        }

        case ST_EXTRA_BITS:
        {
            if (!phase_bits(s, &s->ph, 0))
                return 0;
            unsigned val = s->ph.val;
            if (s->ex_target == 0) {
                s->pend_len += val;
                walk_begin(s);
                s->stage = ST_DIST;
            } else {
                s->pend_dist += val;
                if (do_copy(s))
                    return -1;
                s->stage = ST_SYMBOL;
            }
            r = 1;
            break;
        }

        case ST_DIST:
        {
            unsigned sym;
            int w = tree_walk(s, &s->dist_t, &sym);
            if (w == 0)
                return 0;
            if (w < 0) {
                set_err(s, E_HUFF);
                return -1;
            }
            if (sym > 29) {
                set_err(s, E_DISTSYM);
                return -1;
            }
            s->pend_dist = DIST_BASE[sym];
            s->ex_target = 1;
            if (DIST_EXTRA[sym]) {
                phase_begin(s, DIST_EXTRA[sym]);
                s->stage = ST_EXTRA_BITS;
            } else {
                if (do_copy(s))
                    return -1;
                s->stage = ST_SYMBOL;
            }
            r = 1;
            break;
        }

        case ST_TRAILER:
        {
            align_bits(s); /* the last symbol's padding bits */
            if (bytes_have(s) < 8)
                return 0;
            uint32_t crc_t = rd_u32(s, 0);
            uint32_t isize = rd_u32(s, 4);
            s->ip += 8;
            if ((~s->crc) != crc_t) {
                set_err(s, E_CRC);
                return -1;
            }
            if (s->member_plain != isize) {
                set_err(s, E_ISIZE);
                return -1;
            }
            s->members_done++;
            s->stage = ST_MEMBER_DONE;
            r = 1;
            break;
        }

        case ST_MEMBER_DONE:
        {
            align_bits(s);
            if (bytes_have(s) >= 2) {
                if (s->in[s->ip] == 0x1F && s->in[s->ip + 1] == 0x8B) {
                    s->ip += 2;
                    /* A new member: everything per-member resets. The magic
                     * was just checked HERE, so the header parse skips its
                     * own magic validation. */
                    s->crc = 0xFFFFFFFFu;
                    s->member_plain = 0;
                    s->stream_produced = 0;
                    s->gh_after_member = 1;
                    s->stage = ST_GH_HDR;
                    r = 1;
                    break;
                }
                set_err(s, E_TAIL);
                return -1;
            }
            return 0; /* fewer than two bytes left: wait; finish decides */
        }

        case ST_FINISHED:
            return 0;
        default:
            return 0;
        }
        if (r < 0)
            return -1;
        if (r == 0)
            return 0;
    }
}

/* ---------------------------------------------------------------- */
/* The public surface                                               */
/* ---------------------------------------------------------------- */

int nm_inflate_feed(NmInflate *s, const uint8_t *in, size_t len,
                    const char **err)
{
    if (!s)
        return -1;
    if (s->err) {
        if (err)
            *err = s->err;
        return -1;
    }
    if (s->done) {
        /* Feeding past the verified end is a caller bug, not a stream
         * fault: ignore it (the framing ended; nothing decodes after). */
        if (err)
            *err = NULL;
        return 0;
    }
    s->fed_total += len;
    if (s->fed_total > s->max_out + INF_IN_SLACK) {
        set_err(s, E_INPUT);
        if (err)
            *err = s->err;
        return -1;
    }
    if (len) {
        if (in_reserve(s, s->in_len + len)) {
            set_err(s, NM_INFLATE_E_OOM);
            if (err)
                *err = s->err;
            return -1;
        }
        memcpy(s->in + s->in_len, in, len);
        s->in_len += len;
    }
    process(s); /* drives to a stall or an error; positions kept */
    /* Compact the backlog: ip only ever moves forward within one feed(). */
    if (s->ip) {
        memmove(s->in, s->in + s->ip, s->in_len - s->ip);
        s->in_len -= s->ip;
        s->ip = 0;
    }
    if (s->err) {
        if (err)
            *err = s->err;
        return -1;
    }
    if (err)
        *err = NULL;
    return 0;
}

long nm_inflate_drain(NmInflate *s, uint8_t *out, size_t cap,
                      const char **err)
{
    if (!s)
        return -1;
    if (s->err) {
        /* An error is fatal to the exchange: undrained history goes with
         * it, never split across a verdict the caller cannot see. */
        if (err)
            *err = s->err;
        return -1;
    }
    if (!out || cap == 0)
        return 0;
    size_t avail = s->hist_len - s->drain_off;
    size_t n = avail < cap ? avail : cap;
    if (!n)
        return 0;
    memcpy(out, s->hist + s->drain_off, n);
    s->drain_off += n;
    if (err)
        *err = NULL;
    return (long)n;
}

int nm_inflate_finish(NmInflate *s, const char **err)
{
    if (!s)
        return -1;
    if (s->err) {
        if (err)
            *err = s->err;
        return -1;
    }
    if (s->done) {
        if (err)
            *err = NULL;
        return 0;
    }
    if (s->mode == INF_MODE_DEFLATE) {
        align_bits(s);
        if (s->stage == ST_DF_DONE) {
            if (bytes_have(s) > 0) {
                set_err(s, E_TAIL_DF);
                if (err)
                    *err = s->err;
                return -1;
            }
            if (!s->members_done) {
                set_err(s, E_EMPTY_DF);
                if (err)
                    *err = s->err;
                return -1;
            }
            s->done = 1;
            s->stage = ST_FINISHED;
            if (err)
                *err = NULL;
            return 0;
        }
        set_err(s, s->fed_total == 0 && s->stage == ST_DF_HDR ? E_EMPTY_DF
                                                              : E_TRUNC_DF);
        if (err)
            *err = s->err;
        return -1;
    }
    align_bits(s);
    if (s->stage == ST_MEMBER_DONE) {
        if (bytes_have(s) > 0) {
            /* Whatever sits here can never become a member's magic: a
             * lone trailing byte included (one byte is half a claim). */
            set_err(s, E_TAIL);
            if (err)
                *err = s->err;
            return -1;
        }
        if (!s->members_done) {
            set_err(s, E_EMPTY);
            if (err)
                *err = s->err;
            return -1;
        }
        s->done = 1;
        s->stage = ST_FINISHED;
        if (err)
            *err = NULL;
        return 0;
    }
    /* Anything else means the stream did not end where it should. */
    if (!s->members_done && s->stage == ST_GH_HDR && s->fed_total == 0)
        set_err(s, E_EMPTY);
    else
        set_err(s, E_TRUNC);
    if (err)
        *err = s->err;
    return -1;
}
