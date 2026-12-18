/* rewrap.c - reasoning-stream display rewrapper (see rewrap.h).
 *
 * Pure character-level state machine: no allocation per delta beyond
 * the reused output buffer, no callbacks until the feed returns. */

#include "rewrap.h"

#include <stdlib.h>
#include <string.h>

static int is_ascii_letter(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static int is_ascii_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static int is_ascii_alnum(unsigned char c)
{
    return is_ascii_letter(c) || is_ascii_digit(c);
}

static int is_marker_starter(unsigned char c)
{
    return c == '-' || c == '*' || c == '+' || c == '#' || c == '>' ||
           c == '|' || c == '`' || c == '~' || is_ascii_digit(c);
}

/* A line starting with bare punctuation after a break is never clean
 * Markdown prose; on the corrupted routes it is a token split. */
static int is_artifact_punct(unsigned char c)
{
    return c == '.' || c == ',' || c == ';' || c == ':' || c == '!' ||
           c == '?' || c == ')' || c == ']' || c == '}' || c == '\'' ||
           c == '"';
}

/* Append bytes to the reused output buffer. OOM drops the bytes; the
 * caller's state still advances (a display-only loss, never a crash). */
static void put_raw(NmRewrap *r, const char *s, size_t n)
{
    if (!r || !s || n == 0)
        return;
    /* The callback contract is a C string (callers use strlen), so the
     * buffer always carries a trailing NUL after the bytes. */
    if (r->out_len + n + 1 > r->out_cap) {
        size_t ncap = r->out_cap ? r->out_cap : 256;
        while (ncap < r->out_len + n + 1)
            ncap *= 2;
        char *nb = realloc(r->out, ncap);
        if (!nb)
            return;
        r->out = nb;
        r->out_cap = ncap;
    }
    memcpy(r->out + r->out_len, s, n);
    r->out_len += n;
    r->out[r->out_len] = '\0';
}

/* Emit bytes into the output while tracking the display state: the
 * last byte (for punctuation rules), the trailing letter run (for
 * long-word splits), and line-start fence detection. */
static void emit_bytes(NmRewrap *r, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        r->prev = (int)c;
        if (c == '\n') {
            r->prev_word = 0;
            r->line_pending = 1;
            r->line_char = 0;
            r->line_run = 0;
            r->line_fence = 0;
            continue;
        }
        if (is_ascii_letter(c))
            r->prev_word++;
        else
            r->prev_word = 0;
        if (!r->line_pending)
            continue;
        if (r->line_run == 0) {
            if (c == '`' || c == '~') {
                r->line_char = c;
                r->line_run = 1;
            } else {
                r->line_pending = 0;
            }
        } else if ((int)c == r->line_char) {
            r->line_run++;
            if (r->line_run == 3) {
                r->line_fence = 1;
                if (!r->in_fence) {
                    r->in_fence = 1;
                    r->fence_char = r->line_char;
                } else if (r->fence_char == r->line_char) {
                    r->in_fence = 0;
                }
                r->line_pending = 0;
            }
        } else {
            r->line_pending = 0;
        }
    }
    put_raw(r, s, n);
}

static const char NLS[] = "\n\n\n\n\n\n\n\n"
                          "\n\n\n\n\n\n\n\n";

/* Emit a preserved newline run: `exact` keeps the run length, otherwise
 * a run collapses to one line break or one blank line. */
static void emit_breaks(NmRewrap *r, size_t count, int exact)
{
    if (exact) {
        while (count > 0) {
            size_t k = count > sizeof(NLS) - 1 ? sizeof(NLS) - 1 : count;
            emit_bytes(r, NLS, k);
            count -= k;
        }
        return;
    }
    emit_bytes(r, NLS, count >= 2 ? 2 : 1);
}

/* Marker verdict for the bytes held after a pending newline run:
 * 1 = a Markdown block marker starts the next line, 0 = not a marker,
 * -1 = need more bytes to decide. */
static int marker_verdict(const char *look, size_t n)
{
    if (n == 0)
        return -1;
    unsigned char c = (unsigned char)look[0];
    if (c == '|' || c == '>')
        return 1;
    if (c == '-' || c == '*' || c == '+' || c == '#') {
        if (n < 2)
            return -1;
        return (look[1] == ' ' || look[1] == '\t') ? 1 : 0;
    }
    if (c == '`' || c == '~') {
        size_t lim = n < 3 ? n : 3;
        for (size_t i = 1; i < lim; i++)
            if (look[i] != (char)c)
                return 0;
        return n >= 3 ? 1 : -1;
    }
    if (is_ascii_digit(c)) {
        size_t i = 0;
        while (i < n && is_ascii_digit((unsigned char)look[i]))
            i++;
        if (i == n)
            return n >= 8 ? 0 : -1;
        if (look[i] != '.' && look[i] != ')')
            return 0;
        if (n < i + 2)
            return -1;
        return (look[i + 1] == ' ' || look[i + 1] == '\t') ? 1 : 0;
    }
    return 0;
}

static void flush_out(NmRewrap *r, NmRewrapEmit emit, void *userdata)
{
    if (r->out_len && emit)
        emit(userdata, r->out, r->out_len);
    r->out_len = 0;
}

/* Emit held bytes through the normal state-tracking path. */
static void emit_look(NmRewrap *r)
{
    if (!r->look_len)
        return;
    char tmp[NM_REWRAP_LOOK];
    size_t n = r->look_len;
    memcpy(tmp, r->look, n);
    r->look_len = 0;
    emit_bytes(r, tmp, n);
}

/* Resolve a corrupted-mode marker decision: keep the break for a
 * marker, drop it otherwise, then emit the held lookahead bytes. */
static void resolve_marker(NmRewrap *r, int preserve)
{
    size_t nl = r->nl;
    r->nl = 0;
    if (preserve)
        emit_breaks(r, nl, 0);
    emit_look(r);
}

static int pending_break_emits_space(const NmRewrap *r, unsigned char c)
{
    /* A long word before a blank-line split: the artifact hit a
     * token boundary between two words (e.g. "current\n\n\nthomasc"),
     * not inside a word ("ver\n\nification" keeps its 3-letter half
     * unsplit). */
    return r->nl >= 2 && r->prev >= 0 &&
           is_ascii_letter((unsigned char)r->prev) && r->prev_word >= 4 &&
           is_ascii_letter(c);
}

static int pending_break_preserves(const NmRewrap *r, unsigned char c)
{
    if (r->prev < 0 || r->nl < 2)
        return 0;
    if (c >= 'A' && c <= 'Z')
        return 1;
    if (is_ascii_letter(c) &&
        (r->prev == '.' || r->prev == '!' || r->prev == '?' ||
         r->prev == ':' || r->prev == ';'))
        return 1;
    return 0;
}

/* The corrupted-mode decision for byte c after a pending newline run. */
static void corrupt_byte(NmRewrap *r, unsigned char c)
{
    if (r->look_len > 0) {
        if (r->look_len < NM_REWRAP_LOOK)
            r->look[r->look_len++] = (char)c;
        int v = marker_verdict(r->look, r->look_len);
        if (v < 0 && r->look_len < NM_REWRAP_LOOK)
            return;
        resolve_marker(r, v == 1);
        return;
    }
    if (r->in_fence || r->line_fence) {
        size_t nl = r->nl;
        r->nl = 0;
        emit_breaks(r, nl, 1);
        emit_bytes(r, (const char *)&c, 1);
        return;
    }
    if (is_marker_starter(c)) {
        r->look[0] = (char)c;
        r->look_len = 1;
        int v = marker_verdict(r->look, 1);
        if (v < 0)
            return; /* wait for the next byte */
        resolve_marker(r, v == 1);
        return;
    }
    if (pending_break_preserves(r, c)) {
        size_t nl = r->nl;
        r->nl = 0;
        emit_breaks(r, nl, 0);
        emit_bytes(r, (const char *)&c, 1);
        return;
    }
    if (pending_break_emits_space(r, c))
        emit_bytes(r, " ", 1);
    r->nl = 0;
    emit_bytes(r, (const char *)&c, 1);
}

/* Clean-mode decision for byte c after a pending newline run: preserve
 * the Markdown, but latch repair on a strong token-newline signature. */
static void clean_byte(NmRewrap *r, unsigned char c)
{
    if (r->look_len > 0) {
        if (r->look[0] == ' ' || r->look[0] == '\t') {
            /* One indentation byte: a wrapped/indented clean line may
             * have more; a single space before text is the artifact. */
            if (c == ' ' || c == '\t') {
                if (r->look_len < NM_REWRAP_LOOK)
                    r->look[r->look_len++] = (char)c;
                return;
            }
            r->corrupt = 1;
            r->nl = 0;
            emit_look(r);
            emit_bytes(r, (const char *)&c, 1);
            return;
        }
        /* An unbroken word after a single newline: wait for the next
         * newline (artifact) or any break in the word (clean wrap). */
        if (is_ascii_alnum(c) && r->look_len < NM_REWRAP_LOOK) {
            r->look[r->look_len++] = (char)c;
            return;
        }
        size_t nl = r->nl;
        r->nl = 0;
        emit_breaks(r, nl, 1);
        emit_look(r);
        emit_bytes(r, (const char *)&c, 1);
        return;
    }
    if (r->in_fence || r->line_fence) {
        size_t nl = r->nl;
        r->nl = 0;
        emit_breaks(r, nl, 1);
        emit_bytes(r, (const char *)&c, 1);
        return;
    }
    int trigger = (r->nl >= 3) || is_artifact_punct(c);
    if (trigger) {
        r->corrupt = 1;
        corrupt_byte(r, c);
        return;
    }
    if (c == ' ' || c == '\t') {
        r->look[0] = (char)c;
        r->look_len = 1;
        return;
    }
    if (r->nl == 1 && r->prev >= 0 &&
        is_ascii_letter((unsigned char)r->prev) && is_ascii_letter(c)) {
        /* Could be a token split inside a word or a hard-wrapped clean
         * line; hold the word until a space or another newline says. */
        r->look[0] = (char)c;
        r->look_len = 1;
        return;
    }
    size_t nl = r->nl;
    r->nl = 0;
    emit_breaks(r, nl, 1);
    emit_bytes(r, (const char *)&c, 1);
}

static void on_reason_byte(NmRewrap *r, unsigned char c)
{
    if (r->nl == 0) {
        emit_bytes(r, (const char *)&c, 1);
        return;
    }
    if (r->corrupt)
        corrupt_byte(r, c);
    else
        clean_byte(r, c);
}

/* A newline byte arrived while a pending run already exists. */
static void on_newline_while_pending(NmRewrap *r)
{
    if (r->look_len > 0) {
        if (!r->corrupt) {
            if (r->look[0] == ' ' || r->look[0] == '\t') {
                /* Clean line(s) with indentation: preserve the earlier
                 * break and the spaces, then start a new run. */
                size_t nl = r->nl;
                r->nl = 0;
                emit_breaks(r, nl, 1);
                emit_look(r);
                r->nl = 1;
                return;
            }
            /* A word between two single breaks: token-boundary artifact. */
            r->corrupt = 1;
            r->nl = 0;
            emit_look(r);
            r->nl = 1;
            return;
        }
        /* Corrupted mode: an incomplete marker prefix is not a marker. */
        resolve_marker(r, 0);
        r->nl = 1;
        return;
    }
    r->nl++;
}

void nm_rewrap_reset(NmRewrap *r)
{
    if (!r)
        return;
    char *out = r->out;
    size_t cap = r->out_cap;
    memset(r, 0, sizeof(*r));
    r->prev = -1;
    r->line_pending = 1;
    r->out = out;
    r->out_cap = cap;
}

void nm_rewrap_init(NmRewrap *r)
{
    if (!r)
        return;
    memset(r, 0, sizeof(*r));
    r->prev = -1;
    r->line_pending = 1;
}

void nm_rewrap_free(NmRewrap *r)
{
    if (!r)
        return;
    free(r->out);
    memset(r, 0, sizeof(*r));
    r->prev = -1;
    r->line_pending = 1;
}

void nm_rewrap_feed(NmRewrap *r, const char *s, size_t n, NmRewrapEmit emit,
                    void *userdata)
{
    if (!r || !s || n == 0)
        return;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (r->skip_lf) {
            r->skip_lf = 0;
            if (c == '\n')
                continue; /* the LF of a CRLF pair */
        }
        if (c == '\r' || c == '\n') {
            if (c == '\r')
                r->skip_lf = 1;
            if (r->nl > 0)
                on_newline_while_pending(r);
            else
                r->nl = 1;
            continue;
        }
        on_reason_byte(r, c);
    }
    flush_out(r, emit, userdata);
}

void nm_rewrap_finish(NmRewrap *r, NmRewrapEmit emit, void *userdata)
{
    if (!r)
        return;
    r->skip_lf = 0;
    if (r->look_len > 0) {
        if (!r->corrupt) {
            /* Clean wrap/indent still awaiting bytes: keep it verbatim. */
            size_t nl = r->nl;
            r->nl = 0;
            if (r->prev >= 0)
                emit_breaks(r, nl, 1);
            emit_look(r);
        } else {
            resolve_marker(r, 0);
        }
    } else if (r->nl > 0) {
        if (r->prev >= 0) {
            if (r->corrupt)
                emit_breaks(r, 1, 0);
            else
                emit_breaks(r, r->nl, 1);
        }
        r->nl = 0;
    }
    flush_out(r, emit, userdata);
    nm_rewrap_reset(r);
}
