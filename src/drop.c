/* drop.c - dropped files as prompt text (see drop.h).
 *
 * Pure C: the tokenisers, the URI decoder and the renderers are all
 * functions of their arguments; the only filesystem call goes through
 * the caller's NmDropFs.stat_fn.
 */

#include "drop.h"

#include <stdlib.h>
#include <string.h>

#include "mention.h"

/* ---------------------------------------------------------------- */
/* Shared helpers                                                   */
/* ---------------------------------------------------------------- */

static int is_blank(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int ascii_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/* A growable buffer for one decoded word. A NUL terminator is kept at
 * w->len so a word is a C string too; the explicit length carries
 * embedded NULs to the rejection rule. */
typedef struct
{
    char *p;
    size_t len;
    size_t cap;
} WordBuf;

static int word_push(WordBuf *w, unsigned char c)
{
    if (!w->p || w->len + 2 > w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 64;
        while (ncap < w->len + 2)
            ncap *= 2;
        char *np = realloc(w->p, ncap);
        if (!np)
            return -1;
        w->p = np;
        w->cap = ncap;
    }
    w->p[w->len++] = (char)c;
    w->p[w->len] = '\0';
    return 0;
}

static void word_reset(WordBuf *w)
{
    w->len = 0;
    if (w->p)
        w->p[0] = '\0';
}

/* An absolute path in any spelling the plan accepts: POSIX root, a
 * Windows drive with a separator, or a UNC share. */
static int is_absolute_ref(const char *p, size_t n)
{
    if (n == 0)
        return 0;
    if (p[0] == '/')
        return 1;
    if (n >= 3 && ascii_alpha((unsigned char)p[0]) && p[1] == ':' &&
        (p[2] == '\\' || p[2] == '/'))
        return 1;
    if (n > 2 && p[0] == '\\' && p[1] == '\\')
        return 1;
    return 0;
}

/* A decoded ref cannot be written as a mention token if it holds NUL,
 * a newline (the quoted form runs to the line end) or a quote (the
 * quoted form has no escape). */
static int ref_has_forbidden(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\0' || p[i] == '\n' || p[i] == '"')
            return 1;
    }
    return 0;
}

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Decode a file:// word. 1 = not a file URL (caller uses the word as
 * is); 0 = decoded into *out; -1 = invalid URL or OOM (whole paste is
 * not a drop). */
static int decode_file_url(const char *s, size_t n, NmDropPlatform plat,
                           char **out, size_t *out_len)
{
    if (n < 7 || memcmp(s, "file://", 7) != 0)
        return 1;

    size_t slash = 7;
    while (slash < n && s[slash] != '/')
        slash++;
    if (slash >= n)
        return -1;
    size_t alen = slash - 7;
    if (alen != 0 && !(alen == 9 && memcmp(s + 7, "localhost", 9) == 0))
        return -1;

    char *buf = malloc(n - slash + 1);
    if (!buf)
        return -1;
    size_t o = 0;
    for (size_t i = slash; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '%') {
            if (i + 2 >= n) {
                free(buf);
                return -1;
            }
            int hi = hex_value((unsigned char)s[i + 1]);
            int lo = hex_value((unsigned char)s[i + 2]);
            if (hi < 0 || lo < 0) {
                free(buf);
                return -1;
            }
            buf[o++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            buf[o++] = (char)c;
        }
    }
    buf[o] = '\0';
    if (plat == NM_DROP_WINDOWS && o >= 3 && buf[0] == '/' &&
        ascii_alpha((unsigned char)buf[1]) && buf[2] == ':') {
        memmove(buf, buf + 1, o);
        o--;
    }
    *out = buf;
    *out_len = o;
    return 0;
}

/* Decode one word and append it to the refs if it is a valid, existing
 * absolute path. 0 on success, -1 when the whole paste stops being a
 * drop. */
static int add_ref(NmDropRef *out, size_t *count, const NmDropFs *fs,
                   NmDropPlatform plat, const char *word, size_t wlen)
{
    char *decoded = NULL;
    const char *path = word;
    size_t plen = wlen;

    int r = decode_file_url(word, wlen, plat, &decoded, &plen);
    if (r < 0)
        return -1;
    if (r == 0)
        path = decoded;

    if (ref_has_forbidden(path, plen) || !is_absolute_ref(path, plen)) {
        free(decoded);
        return -1;
    }

    int is_dir = 0;
    if (!fs || !fs->stat_fn ||
        fs->stat_fn(fs->ud, path, &is_dir) != 0) {
        free(decoded);
        return -1;
    }

    if (*count >= NM_DROP_MAX_REFS) {
        free(decoded);
        return -1;
    }
    char *copy = malloc(plen + 1);
    if (!copy) {
        free(decoded);
        return -1;
    }
    memcpy(copy, path, plen);
    copy[plen] = '\0';
    free(decoded);

    out[*count].path = copy;
    out[*count].is_dir = is_dir ? 1 : 0;
    (*count)++;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Tokenisers                                                       */
/* ---------------------------------------------------------------- */

typedef struct
{
    NmDropRef *out;
    size_t count;
    const NmDropFs *fs;
    NmDropPlatform plat;
} ParseCtx;

static int flush_word(ParseCtx *pc, const WordBuf *w)
{
    return add_ref(pc->out, &pc->count, pc->fs, pc->plat,
                   w->p ? w->p : "", w->len);
}

static void parse_cleanup(ParseCtx *pc)
{
    for (size_t i = 0; i < pc->count; i++) {
        free(pc->out[i].path);
        pc->out[i].path = NULL;
        pc->out[i].is_dir = 0;
    }
    pc->count = 0;
}

/* POSIX shell words: '...' literal; "..." with backslash escaping only
 * " \ $ `; \x outside quotes literal x; blanks (space, tab, CR, LF)
 * separate words. Never expanded, never handed to a shell. */
static int parse_posix(const char *p, size_t len, const NmDropFs *fs,
                       NmDropRef *out, size_t *count)
{
    ParseCtx pc = { out, 0, fs, NM_DROP_POSIX };
    WordBuf w = { 0 };
    int in_word = 0, in_single = 0, in_double = 0;
    int fail = 0;
    size_t i = 0;

    while (i < len && !fail) {
        unsigned char c = (unsigned char)p[i];
        if (in_single) {
            if (c == '\'') {
                in_single = 0;
                i++;
            } else {
                if (word_push(&w, c) != 0) {
                    fail = 1;
                    break;
                }
                i++;
            }
            continue;
        }
        if (in_double) {
            if (c == '"') {
                in_double = 0;
                i++;
            } else if (c == '\\') {
                if (i + 1 >= len) {
                    fail = 1;
                    break;
                }
                unsigned char n = (unsigned char)p[i + 1];
                if (n == '"' || n == '\\' || n == '$' || n == '`') {
                    if (word_push(&w, n) != 0) {
                        fail = 1;
                        break;
                    }
                } else {
                    if (word_push(&w, '\\') != 0 ||
                        word_push(&w, n) != 0) {
                        fail = 1;
                        break;
                    }
                }
                i += 2;
            } else {
                if (word_push(&w, c) != 0) {
                    fail = 1;
                    break;
                }
                i++;
            }
            continue;
        }
        if (is_blank(c)) {
            if (in_word) {
                if (flush_word(&pc, &w) != 0) {
                    fail = 1;
                    break;
                }
                word_reset(&w);
                in_word = 0;
            }
            i++;
            continue;
        }
        in_word = 1;
        if (c == '\'') {
            in_single = 1;
            i++;
        } else if (c == '"') {
            in_double = 1;
            i++;
        } else if (c == '\\') {
            if (i + 1 >= len) {
                fail = 1;
                break;
            }
            if (word_push(&w, (unsigned char)p[i + 1]) != 0) {
                fail = 1;
                break;
            }
            i += 2;
        } else {
            if (word_push(&w, c) != 0) {
                fail = 1;
                break;
            }
            i++;
        }
    }
    if (!fail && (in_single || in_double))
        fail = 1;
    if (!fail && in_word && flush_word(&pc, &w) != 0)
        fail = 1;
    free(w.p);
    if (fail) {
        parse_cleanup(&pc);
        *count = 0;
        return -1;
    }
    *count = pc.count;
    return 0;
}

/* Windows portty words: backslash is never an escape; "..." quotes,
 * with "" as an embedded quote; blanks separate words. */
static int parse_windows(const char *p, size_t len, const NmDropFs *fs,
                         NmDropRef *out, size_t *count)
{
    ParseCtx pc = { out, 0, fs, NM_DROP_WINDOWS };
    WordBuf w = { 0 };
    int in_word = 0, in_quote = 0;
    int fail = 0;
    size_t i = 0;

    while (i < len && !fail) {
        unsigned char c = (unsigned char)p[i];
        if (in_quote) {
            if (c == '"') {
                if (i + 1 < len && p[i + 1] == '"') {
                    if (word_push(&w, '"') != 0) {
                        fail = 1;
                        break;
                    }
                    i += 2;
                } else {
                    in_quote = 0;
                    i++;
                }
            } else {
                if (word_push(&w, c) != 0) {
                    fail = 1;
                    break;
                }
                i++;
            }
            continue;
        }
        if (is_blank(c)) {
            if (in_word) {
                if (flush_word(&pc, &w) != 0) {
                    fail = 1;
                    break;
                }
                word_reset(&w);
                in_word = 0;
            }
            i++;
            continue;
        }
        in_word = 1;
        if (c == '"') {
            in_quote = 1;
            i++;
        } else {
            if (word_push(&w, c) != 0) {
                fail = 1;
                break;
            }
            i++;
        }
    }
    if (!fail && in_quote)
        fail = 1;
    if (!fail && in_word && flush_word(&pc, &w) != 0)
        fail = 1;
    free(w.p);
    if (fail) {
        parse_cleanup(&pc);
        *count = 0;
        return -1;
    }
    *count = pc.count;
    return 0;
}

size_t nm_drop_parse(const char *payload, size_t len, NmDropPlatform plat,
                     const NmDropFs *fs, NmDropRef out[NM_DROP_MAX_REFS])
{
    if (!payload || len == 0 || !out)
        return 0;
    size_t count = 0;
    int rc = plat == NM_DROP_WINDOWS
                 ? parse_windows(payload, len, fs, out, &count)
                 : parse_posix(payload, len, fs, out, &count);
    return rc == 0 ? count : 0;
}

void nm_drop_refs_free(NmDropRef *refs, size_t n)
{
    if (!refs)
        return;
    for (size_t i = 0; i < n; i++)
        free(refs[i].path);
}

/* ---------------------------------------------------------------- */
/* Rendering                                                        */
/* ---------------------------------------------------------------- */

typedef struct
{
    char *p;
    size_t len;
    size_t cap;
} StrBuf;

static int str_push(StrBuf *b, const char *s, size_t n)
{
    if (!b->p || b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 64;
        while (ncap < b->len + n + 1)
            ncap *= 2;
        char *np = realloc(b->p, ncap);
        if (!np)
            return -1;
        b->p = np;
        b->cap = ncap;
    }
    if (n)
        memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
    return 0;
}

static int str_push_char(StrBuf *b, char c)
{
    return str_push(b, &c, 1);
}

/* The one-prompt spelling is '/'-separated (mention.h); a Windows ref
 * normalised for a chat mention. */
static char *slashes(const char *path)
{
    size_t n = strlen(path);
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++)
        out[i] = path[i] == '\\' ? '/' : path[i];
    out[n] = '\0';
    return out;
}

char *nm_drop_render(const NmDropRef *refs, size_t n, NmDropContext ctx,
                     int lead_space)
{
    if (!refs || n == 0)
        return NULL;
    if (ctx == NM_DROP_COMMAND) {
        if (n != 1 || !refs[0].path)
            return NULL;
        return strdup(refs[0].path);
    }
    if (ctx != NM_DROP_CHAT)
        return NULL;

    StrBuf b = { 0 };
    if (lead_space && str_push_char(&b, ' ') != 0)
        goto fail;
    for (size_t i = 0; i < n; i++) {
        if (!refs[i].path)
            goto fail;
        if (i > 0 && str_push_char(&b, ' ') != 0)
            goto fail;
        char *norm = slashes(refs[i].path);
        if (!norm)
            goto fail;
        char *tok = nm_mention_format(norm, refs[i].is_dir);
        free(norm);
        if (!tok)
            goto fail;
        size_t tl = strlen(tok);
        int close_quote = refs[i].is_dir && tl >= 2 && tok[0] == '@' &&
                          tok[1] == '"' && tok[tl - 1] != '"';
        if (str_push(&b, tok, tl) != 0 ||
            (close_quote && str_push_char(&b, '"') != 0)) {
            free(tok);
            goto fail;
        }
        free(tok);
    }
    if (str_push_char(&b, ' ') != 0)
        goto fail;
    return b.p;

fail:
    free(b.p);
    return NULL;
}
