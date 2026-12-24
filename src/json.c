/* json.c - minimal JSON reader/writer
 *
 * Hand-rolled, zero-dependency, no regex. The reader is a single-pass
 * recursive descent parser producing a document tree; the writer is a
 * small serialization layer with string escaping. Enough for chat
 * completion requests, SSE deltas, tool-call arguments, and model
 * catalogs — nothing more, on purpose.
 *
 * The reader is strict about string content: raw (unescaped) bytes
 * must be well-formed UTF-8 and control characters must be escaped,
 * as RFC 8259 requires. Malformed UTF-8 is named and rejected rather
 * than copied through into a file or the session. The number grammar
 * is enforced literally, an out-of-range literal is refused, and only
 * whitespace may follow the value.
 *
 * The writer holds the other half of that contract: it never emits a
 * JSON text a strict reader (this one included) would reject — with
 * one deliberate exception, the raw node (nm_json_new_raw): a
 * caller-vouched-for pre-serialized value embedded verbatim, whose
 * whole point is to skip the escape/copy of a large payload (the
 * image content part). Raw bytes that are not well-formed UTF-8
 * become U+FFFD (one replacement
 * per ill-formed maximal subpart), control characters are escaped, and
 * a non-finite double dumps as null — the writer has no error channel,
 * so it repairs rather than refuses. Numbers are emitted at maximum
 * fidelity (the shortest %g precision — 15, 16 or 17 significant
 * digits — that strtod round-trips bit-exactly) and in the C locale
 * whatever LC_NUMERIC says: the wire decimal point is always '.', so
 * a later setlocale for localization cannot move the bytes.
 *
 * Reader memory model (memory-reuse principle): all strings, keys,
 * and numbers for one parsed document live in a single append-only
 * arena owned by the root node — one malloc at parse time, one free
 * at nm_json_free time. Nodes are blocks carved out of the same
 * arena. Parsing a 2KB SSE delta is exactly two mallocs (nodes +
 * strings), freed once when the caller is done with the event.
 *
 * Writer memory model: built trees use one arena too (grown
 * geometrically); nm_json_dump serializes into one growable buffer.
 *
 * The reader-facing reflow (nm_json_pretty) is not a writer and not a
 * parser: it re-lays out JSON text for a human reader (2-space indent,
 * one value per line, ": " after a key, empty {} and [] compact) by
 * scanning structure bytes outside strings, copying everything else
 * through. It never validates and never fails on malformed input, and
 * it stops at a caller-given output cap.
 */

#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

/* Silences -Wunused-function on helpers kept for upcoming phases. */
#if defined(__GNUC__)
#define NM_UNUSED __attribute__((unused))
#else
#define NM_UNUSED
#endif

/* ---------------------------------------------------------------- */
/* Arena (chunked — pointers carved from it are stable for life)    */
/* ---------------------------------------------------------------- */

/* Chunks are never realloc'd (that would move every previously carved
 * pointer), so growth allocates a fresh chunk, geometrically sized.
 * Whole document: one free of the chunk list at nm_json_free time. */

#define ARENA_MIN_CAP 256

typedef struct ArenaChunk
{
    struct ArenaChunk *next;
    size_t used;
    size_t cap;
    /* data follows the header */
} ArenaChunk;

typedef struct Arena
{
    ArenaChunk *head; /* most recent chunk; list is singly linked */
} Arena;

static void *arena_alloc(Arena *a, size_t n)
{
    n = (n + 15) & ~(size_t)15; /* 16-byte alignment */
    ArenaChunk *c = a->head;
    if (!c || c->used + n > c->cap) {
        size_t cap = ARENA_MIN_CAP;
        while (cap < n)
            cap *= 2;
        c = malloc(sizeof(ArenaChunk) + cap);
        if (!c)
            return NULL;
        c->next = a->head;
        c->used = 0;
        c->cap = cap;
        a->head = c;
    }
    char *p = (char *)(c + 1) + c->used;
    c->used += n;
    return p;
}

static void arena_free(Arena *a)
{
    /* Save the head before freeing: the Arena copy lives inside the
     * root NmJson node, which itself is carved from the last chunk —
     * after the final free(), `a` is dangling memory and writing
     * a->head would be a use-after-free. */
    ArenaChunk *c = a->head;
    while (c) {
        ArenaChunk *next = c->next;
        free(c);
        c = next;
    }
}

/* Arena-strdup: reserved for object keys that must outlive the
 * parse buffer (phase 4 tool schemas); currently unused. */
static char NM_UNUSED *arena_strdup(Arena *a, const char *s, size_t len)
{
    char *p = arena_alloc(a, len + 1);
    if (!p)
        return NULL;
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

/* ---------------------------------------------------------------- */
/* Node                                                             */
/* ---------------------------------------------------------------- */

typedef struct NmJsonMember
{
    char *key;
    struct NmJson *val;
} NmJsonMember;

struct NmJson
{
    NmJsonType type;
    int heap_owned; /* built via nm_json_new_*: strings/arrays are
                     * individual mallocs; parsed trees share an arena
                     * and free in one shot. */
    union
    {
        int boolean;
        double number;
        char *string;
        struct
        {
            NmJsonMember *members; /* object: array of key/val pairs */
            size_t len;
            size_t cap;
        } obj;
        struct
        {
            struct NmJson **items; /* array: array of node pointers */
            size_t len;
            size_t cap;
        } arr;
        struct
        {
            const char *text; /* BORROWED pre-serialized JSON */
            size_t len;
        } raw;
    } u;
    Arena arena; /* root node owns the chunk list for the whole tree */
};

NmJsonType nm_json_type(const NmJson *v)
{
    return v ? v->type : NM_JSON_NULL;
}

/* ---------------------------------------------------------------- */
/* Parser                                                           */
/* ---------------------------------------------------------------- */

typedef struct Parser
{
    const char *s;
    size_t pos;
    size_t len;
    const char **err;
    Arena *arena;
} Parser;

static NmJson *parse_value(Parser *p);

static void skip_ws(Parser *p)
{
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            p->pos++;
        else
            break;
    }
}

static NmJson *new_node(Parser *p, NmJsonType t)
{
    NmJson *v = arena_alloc(p->arena, sizeof(NmJson));
    if (!v)
        return NULL;
    memset(v, 0, sizeof(*v));
    v->type = t;
    return v;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Four hex digits at s[0..3] → the 16-bit unit they spell, or -1 if
 * any digit is not hex. */
static int hex4(const char *s)
{
    int v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexval(s[k]);
        if (h < 0)
            return -1;
        v = (v << 4) | h;
    }
    return v;
}

/* Decode the UTF-8 sequence at s[0..len). Returns the length of a
 * well-formed sequence, or 0 when the bytes are ill-formed (a stray
 * continuation byte, a truncated sequence, an overlong form, an
 * encoded surrogate, or a codepoint above U+10FFFF). *subpart, when
 * non-NULL, receives the number of bytes to skip: the sequence length
 * on success, or — per Unicode 15 §3.9 — the length of the ill-formed
 * maximal subpart on failure, the longest prefix that is still a
 * prefix of some well-formed sequence. Every byte of bad input falls
 * inside exactly one such subpart, so the writer can replace one
 * subpart with one U+FFFD and resume without losing sync.
 *
 * One scanner serves both ends of RFC 8259's "JSON text ... MUST be
 * encoded using UTF-8": the reader rejects on a 0 return, the writer
 * repairs. */
static size_t utf8_scan(const char *s, size_t len, size_t *subpart)
{
    const unsigned char *u = (const unsigned char *)s;
    unsigned char c = u[0];
    size_t expected;
    unsigned char lo = 0x80, hi = 0xBF; /* bounds on the 2nd byte */

    if (c < 0x80) {
        if (subpart)
            *subpart = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        expected = 2; /* 0xC0/0xC1 would be overlong */
    } else if (c >= 0xE0 && c <= 0xEF) {
        expected = 3;
        if (c == 0xE0)
            lo = 0xA0; /* overlong */
        else if (c == 0xED)
            hi = 0x9F; /* surrogate */
    } else if (c >= 0xF0 && c <= 0xF4) {
        expected = 4;
        if (c == 0xF0)
            lo = 0x90; /* overlong */
        else if (c == 0xF4)
            hi = 0x8F; /* > U+10FFFF */
    } else {
        if (subpart)
            *subpart = 1; /* 0x80-0xC1: stray or overlong lead */
        return 0;
    }
    size_t k = 1;
    for (; k < expected; k++) {
        unsigned l = (k == 1) ? lo : 0x80;
        unsigned h = (k == 1) ? hi : 0xBF;
        if (k >= len || u[k] < l || u[k] > h)
            break;
    }
    if (k == expected) {
        if (subpart)
            *subpart = expected;
        return expected;
    }
    if (subpart)
        *subpart = k; /* the bytes that were a valid prefix */
    return 0;
}

static char *parse_string_raw(Parser *p)
{
    /* Parses a JSON string literal (with quotes) into a heap/arena
     * string. Character-level unescaping, no regex. Raw bytes are
     * validated as UTF-8 here (see utf8_scan); escaped ones are
     * already spec-checked by the escape switch. */
    if (p->pos >= p->len || p->s[p->pos] != '"') {
        if (p->err)
            *p->err = "expected string";
        return NULL;
    }
    p->pos++;
    size_t start = p->pos;
    size_t arena_out_len = 0;
    /* First pass: find the closing quote (unescaped) so the arena
     * slice is one alloc with a known bound. */
    int closed = 0;
    size_t i = start;
    while (i < p->len) {
        char c = p->s[i];
        if (c == '"') {
            closed = 1;
            break;
        }
        if (c == '\\')
            i++; /* skip the escaped character too */
        i++;
    }
    if (!closed) {
        if (p->err)
            *p->err = "unterminated string";
        return NULL;
    }
    /* Sizing pass counts worst-case UTF-8 bytes: each \u escape is
     * charged 3 bytes for the escape plus 1 for the hex digit the
     * skip lands on, so an astral pair (two escapes, 4 bytes out)
     * stays inside the bound; any other escape is 1 byte. */
    {
        size_t i = start;
        size_t out_len = 0;
        while (i < p->len && p->s[i] != '"') {
            if (p->s[i] == '\\') {
                i++;
                if (i >= p->len)
                    break;
                if (p->s[i] == 'u')
                    out_len += 3, i += 4;
                else
                    out_len += 1, i++;
            } else {
                out_len++;
                i++;
            }
        }
        arena_out_len = out_len;
    }
    size_t qend = i; /* index of the closing quote */
    char *out = arena_alloc(p->arena, arena_out_len + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    i = start;
    while (i < qend) {
        char c = p->s[i];
        if (c == '\\') {
            i++;
            if (i >= p->len)
                break;
            char e = p->s[i];
            switch (e) {
            case '"':
                out[o++] = '"';
                break;
            case '\\':
                out[o++] = '\\';
                break;
            case '/':
                out[o++] = '/';
                break;
            case 'b':
                out[o++] = '\b';
                break;
            case 'f':
                out[o++] = '\f';
                break;
            case 'n':
                out[o++] = '\n';
                break;
            case 'r':
                out[o++] = '\r';
                break;
            case 't':
                out[o++] = '\t';
                break;
            case 'u':
            {
                if (i + 4 >= p->len) {
                    if (p->err)
                        *p->err = "bad \\u escape";
                    return NULL;
                }
                int unit = hex4(p->s + i + 1);
                if (unit < 0) {
                    if (p->err)
                        *p->err = "bad \\u escape";
                    return NULL;
                }
                unsigned cp = (unsigned)unit;
                i += 4;
                /* An astral character arrives as a surrogate pair
                 * (\ud83d\ude00) and must be recombined into the one
                 * codepoint UTF-8 can encode. Encoding the halves as
                 * if they were standalone codepoints writes CESU-8
                 * (0xED 0xA0 0xBD ...) — bytes no UTF-8 reader
                 * accepts, which is how a model's emoji in
                 * edit_file's new_string reached a file verbatim and
                 * read_file then refused the file. A lone surrogate
                 * has no UTF-8 form at all: it is malformed input, so
                 * it is named and rejected, never silently mangled. */
                if (cp >= 0xD800 && cp <= 0xDFFF) {
                    int low = -1;
                    if (cp <= 0xDBFF && i + 6 < p->len &&
                        p->s[i + 1] == '\\' && p->s[i + 2] == 'u')
                        low = hex4(p->s + i + 3);
                    if (low < 0xDC00 || low > 0xDFFF) {
                        if (p->err)
                            *p->err = "unpaired surrogate in \\u escape";
                        return NULL;
                    }
                    cp = 0x10000u + ((cp - 0xD800u) << 10) +
                         ((unsigned)low - 0xDC00u);
                    i += 6; /* the low half's \uXXXX */
                }
                /* UTF-8 encode. */
                if (cp < 0x80) {
                    out[o++] = (char)cp;
                } else if (cp < 0x800) {
                    out[o++] = (char)(0xC0 | (cp >> 6));
                    out[o++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    out[o++] = (char)(0xE0 | (cp >> 12));
                    out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[o++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    out[o++] = (char)(0xF0 | (cp >> 18));
                    out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[o++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                if (p->err)
                    *p->err = "bad escape";
                return NULL;
            }
            i++;
        } else {
            /* Raw (unescaped) byte. RFC 8259 allows only %x20-21 /
             * %x23-5B / %x5D-10FFFF inside a string, so a bare
             * control character (U+0000-U+001F) must be escaped and
             * every other byte must be well-formed UTF-8. Validate
             * the whole sequence at once — never copy bytes on
             * faith, or invalid UTF-8 rides out into a file or the
             * session. */
            if ((unsigned char)c < 0x20) {
                if (p->err)
                    *p->err = "unescaped control character in string";
                return NULL;
            }
            size_t n = utf8_scan(p->s + i, qend - i, NULL);
            if (n == 0) {
                if (p->err)
                    *p->err = "invalid UTF-8 in string";
                return NULL;
            }
            memcpy(out + o, p->s + i, n);
            o += n;
            i += n;
        }
    }
    out[o] = '\0';
    p->pos = qend + 1; /* consume closing quote */
    return out;
}

/* ---------------------------------------------------------------- */
/* The skipper: a value's bytes, scanned but not built              */
/* ---------------------------------------------------------------- */

/* The number token's end (exclusive) when the bytes at start spell a
 * number under RFC 8259's grammar; 0 when they do not. The reader
 * (parse_number) and the skipper share it, so the two cannot disagree
 * about what a number is. */
static size_t scan_number(const char *s, size_t len, size_t start)
{
    size_t i = start;
    if (i < len && s[i] == '-')
        i++;
    if (i >= len)
        return 0;
    if (s[i] == '0') {
        i++; /* a leading zero may not be followed by more digits */
    } else if (s[i] >= '1' && s[i] <= '9') {
        do
            i++;
        while (i < len && s[i] >= '0' && s[i] <= '9');
    } else {
        return 0;
    }
    if (i < len && s[i] == '.') {
        i++;
        if (i >= len || s[i] < '0' || s[i] > '9')
            return 0;
        do
            i++;
        while (i < len && s[i] >= '0' && s[i] <= '9');
    }
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < len && (s[i] == '+' || s[i] == '-'))
            i++;
        if (i >= len || s[i] < '0' || s[i] > '9')
            return 0;
        do
            i++;
        while (i < len && s[i] >= '0' && s[i] <= '9');
    }
    return i;
}

/* Skip a JSON string (with quotes), advancing past it. The escapes
 * are checked (a document with a broken escape is malformed), the
 * string's BYTES are not: the skipper never copies them out, so the
 * reader's UTF-8 strictness has nothing to say about them. */
static int skip_string(Parser *p)
{
    if (p->pos >= p->len || p->s[p->pos] != '"')
        return -1;
    p->pos++;
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == '"') {
            p->pos++;
            return 0;
        }
        if (c == '\\') {
            p->pos++;
            if (p->pos >= p->len)
                return -1;
            char e = p->s[p->pos];
            if (e == 'u') {
                if (p->pos + 4 >= p->len)
                    return -1;
                for (int k = 1; k <= 4; k++)
                    if (hexval(p->s[p->pos + k]) < 0)
                        return -1;
                p->pos += 5;
                continue;
            }
            if (!strchr("\"\\/bfnrt", e))
                return -1;
            p->pos++;
            continue;
        }
        if (c < 0x20)
            return -1; /* a raw control byte is not allowed in a string */
        p->pos++;
    }
    return -1; /* unterminated */
}

/* Skip one JSON value, advancing p->pos past it. NO node is built.
 *
 * This is the reader's SKIP half, and it exists for one shape: a big
 * document of which only a few members are wanted. The model catalog
 * document is 5.9 MB and 230 providers; building all of them is ~50 MB
 * of tree (measured) for the two that are ours, and the skipper turns
 * that into the two alone.
 *
 * The skipper is a SCANNER, not a validator: it holds the structure
 * (the strings' escapes, the numbers' grammar, the brackets) so a
 * truncated or malformed document is refused rather than half-read,
 * but the bytes inside a skipped string are not UTF-8-validated and a
 * skipped number is not range-checked — the reader's strictness is
 * about the values it BUILDS, and a value nobody reads cannot poison
 * a document. */
static int skip_value(Parser *p)
{
    skip_ws(p);
    if (p->pos >= p->len)
        return -1;
    char c = p->s[p->pos];
    if (c == '"')
        return skip_string(p);
    if (c == '{' || c == '[') {
        char close = (c == '{') ? '}' : ']';
        p->pos++;
        skip_ws(p);
        if (p->pos < p->len && p->s[p->pos] == close) {
            p->pos++;
            return 0;
        }
        for (;;) {
            if (c == '{') {
                /* A member: the key, the colon, the value. */
                skip_ws(p);
                if (skip_string(p) != 0)
                    return -1;
                skip_ws(p);
                if (p->pos >= p->len || p->s[p->pos] != ':')
                    return -1;
                p->pos++;
            }
            if (skip_value(p) != 0)
                return -1;
            skip_ws(p);
            if (p->pos >= p->len)
                return -1;
            if (p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->s[p->pos] == close) {
                p->pos++;
                return 0;
            }
            return -1;
        }
    }
    if (c == 't') {
        if (p->len - p->pos < 4 || memcmp(p->s + p->pos, "true", 4) != 0)
            return -1;
        p->pos += 4;
        return 0;
    }
    if (c == 'f') {
        if (p->len - p->pos < 5 || memcmp(p->s + p->pos, "false", 5) != 0)
            return -1;
        p->pos += 5;
        return 0;
    }
    if (c == 'n') {
        if (p->len - p->pos < 4 || memcmp(p->s + p->pos, "null", 4) != 0)
            return -1;
        p->pos += 4;
        return 0;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t i = scan_number(p->s, p->len, p->pos);
        if (i == 0 || i - p->pos >= 64)
            return -1; /* not a number, or longer than the reader takes */
        p->pos = i;
        return 0;
    }
    return -1;
}

/* Is the member's key one of the kept names? */
static int key_is_kept(const char *const *keys, size_t n_keys, const char *key)
{
    for (size_t i = 0; i < n_keys; i++)
        if (keys[i] && strcmp(keys[i], key) == 0)
            return 1;
    return 0;
}

/* Append one member to an object node. The member array grows
 * geometrically inside the document's arena (one free at the end). */
static int obj_add(NmJson *v, Parser *p, char *key, NmJson *val)
{
    if (v->u.obj.len == v->u.obj.cap) {
        size_t nc = v->u.obj.cap ? v->u.obj.cap * 2 : 8;
        NmJsonMember *nm = arena_alloc(p->arena, nc * sizeof(NmJsonMember));
        if (!nm)
            return -1;
        if (v->u.obj.len)
            memcpy(nm, v->u.obj.members, v->u.obj.len * sizeof(NmJsonMember));
        v->u.obj.members = nm;
        v->u.obj.cap = nc;
    }
    v->u.obj.members[v->u.obj.len].key = key;
    v->u.obj.members[v->u.obj.len].val = val;
    v->u.obj.len++;
    return 0;
}

static NmJson *parse_object(Parser *p)
{
    NmJson *v = new_node(p, NM_JSON_OBJECT);
    if (!v)
        return NULL;
    p->pos++; /* { */
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        p->pos++;
        return v;
    }
    for (;;) {
        skip_ws(p);
        char *key = parse_string_raw(p);
        if (!key)
            return NULL;
        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            if (p->err)
                *p->err = "expected ':'";
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        NmJson *val = parse_value(p);
        if (!val)
            return NULL;
        if (obj_add(v, p, key, val) != 0)
            return NULL;
        skip_ws(p);
        if (p->pos >= p->len) {
            if (p->err)
                *p->err = "unterminated object";
            return NULL;
        }
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            return v;
        }
        if (p->err)
            *p->err = "expected ',' or '}'";
        return NULL;
    }
}

/* Parse an object, keeping ONLY the named members: the other
 * members' values are SKIPPED (scanned, not built). The kept-parse's
 * reason to exist is a document where a few members matter and the
 * rest is bulk — the model catalog document (230 providers, two of
 * them ours) is 5.9 MB and ~50 MB of tree when built whole. */
static NmJson *parse_object_kept(Parser *p, const char *const *keys,
                                 size_t n_keys)
{
    NmJson *v = new_node(p, NM_JSON_OBJECT);
    if (!v)
        return NULL;
    p->pos++; /* { */
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        p->pos++;
        return v;
    }
    for (;;) {
        skip_ws(p);
        char *key = parse_string_raw(p);
        if (!key)
            return NULL;
        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            if (p->err)
                *p->err = "expected ':'";
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        if (key_is_kept(keys, n_keys, key)) {
            NmJson *val = parse_value(p);
            if (!val)
                return NULL;
            if (obj_add(v, p, key, val) != 0)
                return NULL;
        } else {
            /* Not wanted: the member's bytes are scanned, not built.
             * The key stays in the arena (a few bytes per skipped
             * member) — the arena is one free at the end, and a
             * per-member free would cost more than it saves. */
            if (skip_value(p) != 0) {
                if (p->err)
                    *p->err = "malformed value";
                return NULL;
            }
        }
        skip_ws(p);
        if (p->pos >= p->len) {
            if (p->err)
                *p->err = "unterminated object";
            return NULL;
        }
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            return v;
        }
        if (p->err)
            *p->err = "expected ',' or '}'";
        return NULL;
    }
}

static NmJson *parse_array(Parser *p)
{
    NmJson *v = new_node(p, NM_JSON_ARRAY);
    if (!v)
        return NULL;
    p->pos++; /* [ */
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        p->pos++;
        return v;
    }
    for (;;) {
        skip_ws(p);
        NmJson *val = parse_value(p);
        if (!val)
            return NULL;
        if (v->u.arr.len == v->u.arr.cap) {
            size_t nc = v->u.arr.cap ? v->u.arr.cap * 2 : 8;
            NmJson **ni = arena_alloc(p->arena, nc * sizeof(NmJson *));
            if (!ni)
                return NULL;
            if (v->u.arr.len)
                memcpy(ni, v->u.arr.items, v->u.arr.len * sizeof(NmJson *));
            v->u.arr.items = ni;
            v->u.arr.cap = nc;
        }
        v->u.arr.items[v->u.arr.len++] = val;
        skip_ws(p);
        if (p->pos >= p->len) {
            if (p->err)
                *p->err = "unterminated array";
            return NULL;
        }
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == ']') {
            p->pos++;
            return v;
        }
        if (p->err)
            *p->err = "expected ',' or ']'";
        return NULL;
    }
}

/* ---------------------------------------------------------------- */
/* Locale-independent numbers                                       */
/* ---------------------------------------------------------------- */

/* RFC 8259's number grammar is C-locale: the decimal point is '.', and
 * nevermore's wire format is that text. strtod and snprintf are not —
 * under a setlocale(LC_ALL, "") (what a gettext-based localization does
 * at startup) LC_NUMERIC is free to say otherwise. In de_DE, say,
 * strtod("0.1") stops at the '.' and returns 0, and snprintf emits
 * "0,1", which is not JSON at all. Both directions therefore go through
 * localeconv(): the active locale's decimal point is swapped for '.' on
 * the way out and for its own spelling on the way in, so the bytes on
 * the wire never depend on LC_NUMERIC.
 *
 * localeconv() rather than the _l strtod/snprintf variants (or
 * uselocale): this is standard C99, so one implementation covers
 * glibc, macOS and Windows (MSVC/MinGW, where the _l spellings differ
 * and the printf one does not exist in UCRT) with no platform guards.
 * nevermore is single-threaded, so the shared struct lconv is not a
 * race; the C locale is the fast path (one byte compare) and the whole
 * pair is a no-op while nothing calls setlocale. */

/* Copy the C-locale number token src[0..n) into dst (capacity cap),
 * spelling each '.' as the active locale's decimal point so strtod
 * reads it, and NUL-terminate. Returns the length written, or 0 if it
 * does not fit. */
static size_t localize_number(char *dst, size_t cap, const char *src, size_t n)
{
    const char *dp = localeconv()->decimal_point;
    if (!dp || !*dp || (dp[0] == '.' && dp[1] == '\0')) { /* C locale */
        if (n + 1 > cap)
            return 0;
        memcpy(dst, src, n);
        dst[n] = '\0';
        return n;
    }
    size_t dplen = strlen(dp);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '.') {
            if (o + dplen + 1 > cap)
                return 0;
            memcpy(dst + o, dp, dplen);
            o += dplen;
        } else {
            if (o + 2 > cap)
                return 0;
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
    return o;
}

/* The inverse, in place: rewrite the active locale's decimal point in
 * a formatted number back to '.', so the emitted text is C-locale JSON
 * whatever LC_NUMERIC says. Localized decimal points can be multibyte
 * (or empty), so this memmoves; the replacement is always one byte, so
 * the buffer only ever shrinks. */
static void normalize_number(char *s)
{
    const char *dp = localeconv()->decimal_point;
    if (!dp || !*dp || (dp[0] == '.' && dp[1] == '\0'))
        return; /* C locale: already '.' */
    size_t dplen = strlen(dp);
    for (char *p = strstr(s, dp); p; p = strstr(p + 1, dp)) {
        *p = '.';
        memmove(p + 1, p + dplen, strlen(p + dplen) + 1);
    }
}

/* Strict RFC 8259 number grammar (character-level scan, no regex):
 *   number = [ '-' ] int [ frac ] [ exp ]
 *   int    = '0' / ( [1-9] *DIGIT )
 *   frac   = '.' 1*DIGIT
 *   exp    = ('e'/'E') [ '+'/'-' ] 1*DIGIT
 * Anything else (leading zero, bare '.', trailing '.', empty/exponent
 * sign, a second sign) is malformed and named. The scan fixes the
 * token's end before strtod runs, so "1.2.3" or "0x1" cannot parse
 * as a prefix of a number. */
static NmJson *parse_number(Parser *p)
{
    const char *s = p->s;
    size_t len = p->len;
    size_t start = p->pos;

    size_t i = scan_number(s, len, start);
    if (i == 0)
        goto bad;

    /* 63 bytes of token, plus room for a multibyte locale decimal
     * point (the grammar allows a single '.', so a handful of spare
     * bytes is ample); the token limit is the pre-existing one. */
    char tmp[72];
    size_t n = i - start;
    if (n >= 64)
        goto bad;
    size_t tn = localize_number(tmp, sizeof(tmp), s + start, n);
    if (tn == 0)
        goto bad;
    char *end;
    double d = strtod(tmp, &end);
    if (end != tmp + tn) /* backstop: the grammar above already holds */
        goto bad;
    /* A literal too large for a double comes back as ±infinity, which
     * no JSON value can carry and which a later cast to an integer
     * type would make undefined. Name it rather than smuggle it in. */
    if (!(d >= -DBL_MAX && d <= DBL_MAX)) {
        if (p->err)
            *p->err = "number out of range";
        return NULL;
    }
    p->pos = i;
    {
        NmJson *v = new_node(p, NM_JSON_NUMBER);
        if (!v)
            return NULL;
        v->u.number = d;
        return v;
    }

bad:
    if (p->err)
        *p->err = "bad number";
    return NULL;
}

static NmJson *parse_value(Parser *p)
{
    skip_ws(p);
    if (p->pos >= p->len) {
        if (p->err)
            *p->err = "unexpected end of input";
        return NULL;
    }
    switch (p->s[p->pos]) {
    case '{':
        return parse_object(p);
    case '[':
        return parse_array(p);
    case '"':
    {
        NmJson *v = new_node(p, NM_JSON_STRING);
        if (!v)
            return NULL;
        v->u.string = parse_string_raw(p);
        return v->u.string ? v : NULL;
    }
    case 't':
        if (p->len - p->pos < 4 || memcmp(p->s + p->pos, "true", 4) != 0) {
            if (p->err)
                *p->err = "bad literal";
            return NULL;
        }
        p->pos += 4;
        {
            NmJson *v = new_node(p, NM_JSON_BOOL);
            if (v)
                v->u.boolean = 1;
            return v;
        }
    case 'f':
        if (p->len - p->pos < 5 || memcmp(p->s + p->pos, "false", 5) != 0) {
            if (p->err)
                *p->err = "bad literal";
            return NULL;
        }
        p->pos += 5;
        {
            NmJson *v = new_node(p, NM_JSON_BOOL);
            if (v)
                v->u.boolean = 0;
            return v;
        }
    case 'n':
        if (p->len - p->pos < 4 || memcmp(p->s + p->pos, "null", 4) != 0) {
            if (p->err)
                *p->err = "bad literal";
            return NULL;
        }
        p->pos += 4;
        return new_node(p, NM_JSON_NULL);
    default:
        if (p->s[p->pos] == '-' || (p->s[p->pos] >= '0' && p->s[p->pos] <= '9'))
            return parse_number(p);
        if (p->err)
            *p->err = "unexpected character";
        return NULL;
    }
}

NmJson *nm_json_parse(const char *text, size_t len, const char **err)
{
    if (err)
        *err = NULL;
    if (!text || len == 0) {
        if (err)
            *err = "empty input";
        return NULL;
    }
    Arena *arena = calloc(1, sizeof(Arena));
    if (!arena)
        return NULL;
    Parser p = { text, 0, len, err, arena };
    NmJson *root = parse_value(&p);
    if (root) {
        /* RFC 8259: a JSON text is a single value; only whitespace may
         * follow it. Without this, trailing garbage is silently
         * ignored ("0x1" parses as the number 0). */
        skip_ws(&p);
        if (p.pos != p.len) {
            if (err)
                *err = "trailing characters after JSON value";
            root = NULL;
        }
    }
    if (!root) {
        arena_free(arena);
        free(arena);
        return NULL;
    }
    /* The root node IS the arena owner: fold the arena descriptor in. */
    root->arena = *arena;
    free(arena);
    return root;
}

/* The KEPT parse: an object of which only the named members are
 * built. The other members' values are scanned and dropped (see
 * skip_value), so a document with a lot of bulk costs only what is
 * asked for. A NULL/empty keep set means "keep everything", which is
 * nm_json_parse. The root must be an OBJECT.
 *
 * The kept members are the only ones the reader's strictness covers
 * in full: a skipped member's strings are not UTF-8-validated and its
 * numbers are not range-checked (the skipper is a scanner — see
 * skip_value). The STRUCTURE is strict everywhere: a malformed
 * document is refused, not half-read. */
NmJson *nm_json_parse_kept(const char *text, size_t len,
                           const char *const *keys, size_t n_keys,
                           const char **err)
{
    if (err)
        *err = NULL;
    if (!text || len == 0) {
        if (err)
            *err = "empty input";
        return NULL;
    }
    if (!keys || n_keys == 0)
        return nm_json_parse(text, len, err); /* keep everything */
    Arena *arena = calloc(1, sizeof(Arena));
    if (!arena)
        return NULL;
    Parser p = { text, 0, len, err, arena };
    NmJson *root = parse_object_kept(&p, keys, n_keys);
    if (root) {
        skip_ws(&p);
        if (p.pos != p.len) {
            if (err)
                *err = "trailing characters after JSON value";
            root = NULL;
        }
    }
    if (!root) {
        arena_free(arena);
        free(arena);
        return NULL;
    }
    root->arena = *arena;
    free(arena);
    return root;
}

static void free_built(NmJson *v);

void nm_json_free(NmJson *v)
{
    if (!v)
        return;
    if (v->heap_owned) {
        /* Built tree: recursively free each malloc'd node. */
        free_built(v);
        return;
    }
    /* Parsed tree: whole document shares the root's arena — walk the
     * chunk list once. */
    arena_free(&v->arena);
}

/* ---------------------------------------------------------------- */
/* Reader accessors                                                 */
/* ---------------------------------------------------------------- */

NmJson *nm_json_get(const NmJson *obj, const char *key)
{
    if (!obj || obj->type != NM_JSON_OBJECT || !key)
        return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.members[i].key, key) == 0)
            return obj->u.obj.members[i].val;
    }
    return NULL;
}

NmJson *nm_json_at(const NmJson *arr, size_t i)
{
    if (!arr || arr->type != NM_JSON_ARRAY || i >= arr->u.arr.len)
        return NULL;
    return arr->u.arr.items[i];
}

size_t nm_json_len(const NmJson *v)
{
    if (!v)
        return 0;
    if (v->type == NM_JSON_OBJECT)
        return v->u.obj.len;
    if (v->type == NM_JSON_ARRAY)
        return v->u.arr.len;
    return 0;
}

const char *nm_json_key(const NmJson *obj, size_t i)
{
    if (!obj || obj->type != NM_JSON_OBJECT || i >= obj->u.obj.len)
        return NULL;
    return obj->u.obj.members[i].key;
}

const char *nm_json_str(const NmJson *v)
{
    return (v && v->type == NM_JSON_STRING) ? v->u.string : NULL;
}

int nm_json_bool(const NmJson *v)
{
    return (v && v->type == NM_JSON_BOOL) ? v->u.boolean : 0;
}

double nm_json_num(const NmJson *v)
{
    return (v && v->type == NM_JSON_NUMBER) ? v->u.number : 0.0;
}

/* ---------------------------------------------------------------- */
/* Writer: build + serialize                                         */
/* ---------------------------------------------------------------- */

static NmJson *build_new(NmJsonType t)
{
    NmJson *v = calloc(1, sizeof(NmJson));
    if (!v)
        return NULL;
    v->type = t;
    v->heap_owned = 1;
    return v;
}

NmJson *nm_json_new_object(void) { return build_new(NM_JSON_OBJECT); }
NmJson *nm_json_new_array(void) { return build_new(NM_JSON_ARRAY); }
NmJson *nm_json_new_null(void) { return build_new(NM_JSON_NULL); }

NmJson *nm_json_new_string(const char *s)
{
    NmJson *v = build_new(NM_JSON_STRING);
    if (!v)
        return NULL;
    v->u.string = strdup(s ? s : "");
    return v;
}

NmJson *nm_json_new_number(double d)
{
    NmJson *v = build_new(NM_JSON_NUMBER);
    if (v)
        v->u.number = d;
    return v;
}

NmJson *nm_json_new_bool(int b)
{
    NmJson *v = build_new(NM_JSON_BOOL);
    if (v)
        v->u.boolean = b ? 1 : 0;
    return v;
}

/* Pre-serialized JSON, embedded verbatim at dump time. The text is
 * BORROWED: nothing is copied and nothing is escaped, so the owner
 * must outlive the document (see json.h). free_built leaves the
 * pointer alone for the same reason — the node owns only itself. */
NmJson *nm_json_new_raw(const char *text, size_t len)
{
    NmJson *v = build_new(NM_JSON_RAW);
    if (!v)
        return NULL;
    v->u.raw.text = text;
    v->u.raw.len = len;
    return v;
}

/* Writer nodes own individual mallocs (strings, keys, member/item
 * arrays), freed recursively by free_built() via nm_json_free. */

static void free_built(NmJson *v)
{
    if (!v)
        return;
    switch (v->type) {
    case NM_JSON_STRING:
        free(v->u.string);
        break;
    case NM_JSON_RAW:
        break; /* the text is borrowed: the node owns only itself */
    case NM_JSON_OBJECT:
        for (size_t i = 0; i < v->u.obj.len; i++) {
            free(v->u.obj.members[i].key);
            free_built(v->u.obj.members[i].val);
        }
        free(v->u.obj.members);
        break;
    case NM_JSON_ARRAY:
        for (size_t i = 0; i < v->u.arr.len; i++)
            free_built(v->u.arr.items[i]);
        free(v->u.arr.items);
        break;
    default:
        break;
    }
    free(v);
}

/* Deep-convert a parsed (arena-owned) subtree into a heap-owned
 * built tree. Object/array children are copied recursively; string
 * values and keys are strdup'd so nothing borrows arena memory.
 * Used when grafting parsed nodes into a built tree — a built tree
 * must be uniformly heap-owned, or free_built() bad-frees borrowed
 * pointers. Returns the same node if already built. */
static NmJson *clone_built(const NmJson *v)
{
    if (!v)
        return NULL;
    if (v->heap_owned)
        return (NmJson *)v;
    switch (v->type) {
    case NM_JSON_OBJECT:
    {
        NmJson *o = build_new(NM_JSON_OBJECT);
        if (!o)
            return NULL;
        for (size_t i = 0; i < v->u.obj.len; i++) {
            NmJson *cv = clone_built(v->u.obj.members[i].val);
            if (!cv)
                continue; /* OOM: skip member rather than alias arena */
            nm_json_set(o, v->u.obj.members[i].key, cv);
        }
        return o;
    }
    case NM_JSON_ARRAY:
    {
        NmJson *a = build_new(NM_JSON_ARRAY);
        if (!a)
            return NULL;
        for (size_t i = 0; i < v->u.arr.len; i++) {
            NmJson *cv = clone_built(v->u.arr.items[i]);
            if (cv)
                nm_json_push(a, cv);
        }
        return a;
    }
    case NM_JSON_STRING:
        return nm_json_new_string(v->u.string);
    case NM_JSON_NUMBER:
        return nm_json_new_number(v->u.number);
    case NM_JSON_BOOL:
        return nm_json_new_bool(v->u.boolean);
    default:
        return nm_json_new_null();
    }
}

void nm_json_set(NmJson *obj, const char *key, NmJson *v)
{
    if (!obj || obj->type != NM_JSON_OBJECT || !key || !v)
        return;
    v = clone_built(v); /* parsed nodes become heap-owned on graft */
    if (!v)
        return;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.members[i].key, key) == 0) {
            free_built(obj->u.obj.members[i].val);
            obj->u.obj.members[i].val = v;
            return;
        }
    }
    if (obj->u.obj.len == obj->u.obj.cap) {
        size_t nc = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
        NmJsonMember *nm = realloc(obj->u.obj.members, nc * sizeof(NmJsonMember));
        if (!nm)
            return;
        obj->u.obj.members = nm;
        obj->u.obj.cap = nc;
    }
    obj->u.obj.members[obj->u.obj.len].key = strdup(key);
    obj->u.obj.members[obj->u.obj.len].val = v;
    obj->u.obj.len++;
}

void nm_json_push(NmJson *arr, NmJson *v)
{
    if (!arr || arr->type != NM_JSON_ARRAY || !v)
        return;
    v = clone_built(v); /* parsed nodes become heap-owned on graft */
    if (!v)
        return;
    if (arr->u.arr.len == arr->u.arr.cap) {
        size_t nc = arr->u.arr.cap ? arr->u.arr.cap * 2 : 8;
        NmJson **ni = realloc(arr->u.arr.items, nc * sizeof(NmJson *));
        if (!ni)
            return;
        arr->u.arr.items = ni;
        arr->u.arr.cap = nc;
    }
    arr->u.arr.items[arr->u.arr.len++] = v;
}

/* Serialization buffer (memory reuse: one buffer for the whole dump). */
typedef struct DumpBuf
{
    char *s;
    size_t len;
    size_t cap;
    int oom;
} DumpBuf;

/* Ensure room for `extra` more bytes; grows geometrically. */
static int db_reserve(DumpBuf *b, size_t extra)
{
    if (b->oom)
        return 0;
    if (b->len + extra <= b->cap)
        return 1;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + extra)
        nc *= 2;
    char *ns = realloc(b->s, nc);
    if (!ns) {
        b->oom = 1;
        return 0;
    }
    b->s = ns;
    b->cap = nc;
    return 1;
}

static void db_putc(DumpBuf *b, char c)
{
    if (!db_reserve(b, 1))
        return;
    b->s[b->len++] = c;
}

static void db_write(DumpBuf *b, const char *s, size_t n)
{
    if (!db_reserve(b, n))
        return;
    memcpy(b->s + b->len, s, n);
    b->len += n;
}

static void db_puts(DumpBuf *b, const char *s)
{
    while (*s)
        db_putc(b, *s++);
}

/* Dump one JSON string value (or object key): quotes + escaping. The
 * output is always well-formed UTF-8 — control characters (U+0000-
 * U+001F) are escaped, and any raw byte that is not part of a
 * well-formed UTF-8 sequence becomes U+FFFD instead of riding out as
 * mojibake. Bytes that are valid UTF-8 (2-, 3-, 4-byte forms) pass
 * through untouched. */
static void dump_string(DumpBuf *b, const char *s)
{
    static const char kReplacement[] = "\xEF\xBF\xBD"; /* U+FFFD */
    const char *p = s ? s : "";
    size_t len = strlen(p);
    db_putc(b, '"');
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)p[i];
        switch (c) {
        case '"':
            db_puts(b, "\\\"");
            i++;
            continue;
        case '\\':
            db_puts(b, "\\\\");
            i++;
            continue;
        case '\b':
            db_puts(b, "\\b");
            i++;
            continue;
        case '\f':
            db_puts(b, "\\f");
            i++;
            continue;
        case '\n':
            db_puts(b, "\\n");
            i++;
            continue;
        case '\r':
            db_puts(b, "\\r");
            i++;
            continue;
        case '\t':
            db_puts(b, "\\t");
            i++;
            continue;
        default:
            break;
        }
        if (c < 0x20) {
            char tmp[8];
            snprintf(tmp, sizeof(tmp), "\\u%04x", c);
            db_puts(b, tmp);
            i++;
        } else if (c < 0x80) {
            db_putc(b, (char)c);
            i++;
        } else {
            size_t sub = 0;
            size_t n = utf8_scan(p + i, len - i, &sub);
            if (n) {
                db_write(b, p + i, n); /* valid: bytes are the value */
                i += n;
            } else {
                db_puts(b, kReplacement); /* one U+FFFD per subpart */
                i += sub;
            }
        }
    }
    db_putc(b, '"');
}

/* Serialize one double with maximum fidelity: the text must parse
 * back (strtod) to the bit-identical value, and it must be a valid
 * RFC 8259 number — the exponent form %g can emit ("1e+20") is legal.
 * No libm, no dtoa: try the shortest of %.*g at 15, then 16, then 17
 * significant digits and keep the first that round-trips. 17 always
 * suffices for an IEEE-754 double, so the loop is bounded and the
 * final snprintf (the 17-digit fallback) is a formality.
 *
 * Values with human meaning stay readable: a whole number in long
 * long range prints as an integer (the wire format for counts and
 * indices), zero keeps its sign ("-0" is a valid RFC 8259 number and
 * strtod round-trips it), and NaN/±infinity have no JSON spelling, so
 * they become null (as cJSON and JSON.stringify substitute).
 *
 * The decimal point is normalized to '.' afterward: snprintf writes it
 * in whatever LC_NUMERIC is in force, and the round-trip strtod reads
 * that same spelling, so the two checks above are consistent — but the
 * bytes handed to the wire must be C-locale JSON (normalize_number). */
static void db_put_number(DumpBuf *b, double d)
{
    char tmp[64];
    if (!(d >= -DBL_MAX && d <= DBL_MAX)) { /* NaN or ±infinity */
        db_puts(b, "null");
        return;
    }
    if (d == 0.0) {
        snprintf(tmp, sizeof(tmp), "%s", signbit(d) ? "-0" : "0");
    } else if (d >= -9223372036854775808.0 && d < 9223372036854775808.0 &&
               d == (double)(long long)d) {
        /* The range guard must come first: casting an out-of-range
         * double to long long is undefined (UBSan traps it). */
        snprintf(tmp, sizeof(tmp), "%lld", (long long)d);
    } else {
        int prec = 15;
        for (; prec < 17; prec++) {
            snprintf(tmp, sizeof(tmp), "%.*g", prec, d);
            char *end = NULL;
            double back = strtod(tmp, &end);
            if (end && *end == '\0' && memcmp(&back, &d, sizeof(d)) == 0)
                break;
        }
        if (prec == 17) /* no shorter form round-tripped */
            snprintf(tmp, sizeof(tmp), "%.17g", d);
    }
    normalize_number(tmp);
    db_puts(b, tmp);
}

static void dump_value(DumpBuf *b, const NmJson *v)
{
    if (!v) {
        db_puts(b, "null");
        return;
    }
    switch (v->type) {
    case NM_JSON_NULL:
        db_puts(b, "null");
        break;
    case NM_JSON_BOOL:
        db_puts(b, v->u.boolean ? "true" : "false");
        break;
    case NM_JSON_NUMBER:
        db_put_number(b, v->u.number);
        break;
    case NM_JSON_STRING:
    {
        const char *s = v->u.string ? v->u.string : "";
        dump_string(b, s);
        break;
    }
    case NM_JSON_RAW:
        /* Verbatim: the caller's vouched-for JSON text, byte for byte.
         * No escaping, no validation — that is the contract (json.h). */
        if (v->u.raw.text && v->u.raw.len)
            db_write(b, v->u.raw.text, v->u.raw.len);
        break;
    case NM_JSON_ARRAY:
        db_putc(b, '[');
        for (size_t i = 0; i < v->u.arr.len; i++) {
            if (i)
                db_putc(b, ',');
            dump_value(b, v->u.arr.items[i]);
        }
        db_putc(b, ']');
        break;
    case NM_JSON_OBJECT:
        db_putc(b, '{');
        for (size_t i = 0; i < v->u.obj.len; i++) {
            if (i)
                db_putc(b, ',');
            dump_string(b, v->u.obj.members[i].key);
            db_putc(b, ':');
            dump_value(b, v->u.obj.members[i].val);
        }
        db_putc(b, '}');
        break;
    }
}

char *nm_json_dump(const NmJson *v)
{
    DumpBuf b = { NULL, 0, 0, 0 };
    dump_value(&b, v);
    db_putc(&b, '\0');
    if (b.oom) {
        free(b.s);
        return NULL;
    }
    return b.s;
}

int nm_json_dump_append(const NmJson *v, char **s, size_t *len, size_t *cap)
{
    if (!s || !len || !cap)
        return 0;
    const size_t had = *len;
    /* The caller's state IS the dump state: no per-call copy, the
     * geometric growth inside db_reserve is the reuse. */
    DumpBuf b = { *s, *len, *cap, 0 };
    dump_value(&b, v);
    if (!b.oom)
        db_reserve(&b, 1); /* room for the terminator */
    /* Hand the (possibly regrown) allocation back before deciding: on
     * OOM the pointer may have moved, and the caller must not dangle. */
    *s = b.s;
    *cap = b.cap;
    if (b.oom) {
        /* Truncate back to what was there: a partial element must
         * never ride out as if it were the whole one. */
        *len = had < *cap ? had : (*cap ? *cap - 1 : 0);
        if (*s)
            (*s)[*len] = '\0';
        return 0;
    }
    *len = b.len;
    if (*s)
        (*s)[*len] = '\0';
    return 1;
}

/* ---------------------------------------------------------------- */
/* Reader-facing reflow                                             */
/* ---------------------------------------------------------------- */

/* Indent width and the depth past which nesting stops indenting (a
 * pathological nest must not spend the page budget on spaces). */
#define JSON_PRETTY_IND       2
#define JSON_PRETTY_MAX_DEPTH 16

typedef struct
{
    char **s;
    size_t *len;
    size_t *cap;
    size_t max_out;
    int oom;
    int capped;
} Pretty;

/* Room for `extra` more bytes, grown geometrically. */
static int pr_room(Pretty *p, size_t extra)
{
    if (p->oom)
        return 0;
    if (*p->len + extra <= *p->cap)
        return 1;
    size_t nc = *p->cap ? *p->cap : 256;
    while (nc < *p->len + extra)
        nc *= 2;
    char *ns = realloc(*p->s, nc);
    if (!ns) {
        p->oom = 1;
        return 0;
    }
    *p->s = ns;
    *p->cap = nc;
    return 1;
}

static void pr_putc(Pretty *p, char c)
{
    if (p->oom || p->capped)
        return;
    if (p->max_out && *p->len >= p->max_out) {
        p->capped = 1;
        return;
    }
    if (!pr_room(p, 1))
        return;
    (*p->s)[(*p->len)++] = c;
}

static void pr_indent(Pretty *p, int depth)
{
    int levels =
        depth > JSON_PRETTY_MAX_DEPTH ? JSON_PRETTY_MAX_DEPTH : depth;
    for (int i = 0; i < levels * JSON_PRETTY_IND; i++)
        pr_putc(p, ' ');
}

int nm_json_pretty(const char *json, size_t len, size_t max_out, char **s,
                   size_t *len_out, size_t *cap)
{
    if (!s || !len_out || !cap)
        return -1;
    const size_t had = *len_out;
    Pretty p = { s, len_out, cap, max_out, 0, 0 };
    int depth = 0;
    int in_str = 0;
    int esc = 0;
    size_t i = 0;
    while (i < len && !p.oom && !p.capped) {
        unsigned char c = (unsigned char)(json ? json[i] : '\0');
        if (in_str) {
            pr_putc(&p, (char)c);
            if (esc)
                esc = 0;
            else if (c == '\\')
                esc = 1;
            else if (c == '"')
                in_str = 0;
            i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            i++;
            continue;
        }
        if (c == '"') {
            in_str = 1;
            pr_putc(&p, '"');
            i++;
            continue;
        }
        if (c == '{' || c == '[') {
            int closing = c == '{' ? '}' : ']';
            /* An empty pair stays compact: nothing between the brackets
             * but whitespace means there is nothing to indent. */
            size_t j = i + 1;
            while (j < len && (json[j] == ' ' || json[j] == '\t' ||
                               json[j] == '\r' || json[j] == '\n'))
                j++;
            pr_putc(&p, (char)c);
            if (j < len && (unsigned char)json[j] == closing) {
                pr_putc(&p, (char)closing);
                i = j + 1;
                continue;
            }
            depth++;
            pr_putc(&p, '\n');
            pr_indent(&p, depth);
            i++;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth > 0)
                depth--;
            pr_putc(&p, '\n');
            pr_indent(&p, depth);
            pr_putc(&p, (char)c);
            i++;
            continue;
        }
        if (c == ',') {
            pr_putc(&p, ',');
            pr_putc(&p, '\n');
            pr_indent(&p, depth);
            i++;
            continue;
        }
        if (c == ':') {
            pr_putc(&p, ':');
            pr_putc(&p, ' ');
            i++;
            continue;
        }
        pr_putc(&p, (char)c);
        i++;
    }
    /* The terminator is not part of the output and never counts against
     * max_out. */
    if (!pr_room(&p, 1)) {
        *len_out = had < *cap ? had : (*cap ? *cap - 1 : 0);
        if (*s)
            (*s)[*len_out] = '\0';
        return -1;
    }
    if (*s)
        (*s)[*len_out] = '\0';
    return p.capped;
}
