/* clip_term.c - terminal clipboard paste-event state machine (see
 * clip_term.h).
 *
 * One wait at a time. A paste event's TYPES list picks one type and
 * asks the terminal for it with the event's one-time password; the
 * matching DATA completes the wait (image temp file or text delivery),
 * an ERROR reports the terminal's status, and the 5 s deadline is the
 * caller's timeout (the app owns the timer).
 */

#include "clip_term.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "temp_file.h"
#include "clip_ui.h"
#include "clock.h"

#define NM_CT_TIMEOUT_MS 5000
#define NM_CT_TEXT_MAX   (1024 * 1024)
#define NM_CT_PATH_MAX   1024
#define NM_CT_MIME_MAX   512

typedef struct
{
    const char *name;
    NmClipTermKind kind;
    int ignore_param; /* compare the name before ';' only */
} PickEntry;

/* The image rows are the wire-accepted containers: nm_image_format_from_kind
 * maps PNG, JPEG and GIF to a format and returns NM_IMAGE_FMT_UNKNOWN for
 * WebP, so those three (and only those three) match. The test pins every
 * row against nm_image_format_from_mime. */
static const PickEntry pick_table[] = {
    { "image/png", NM_CT_IMAGE, 1 },
    { "image/jpeg", NM_CT_IMAGE, 1 },
    { "image/gif", NM_CT_IMAGE, 1 },
    { "text/uri-list", NM_CT_URI_LIST, 1 },
    { "text/plain;charset=utf-8", NM_CT_TEXT, 0 },
    { "text/plain", NM_CT_TEXT, 0 },
    { "UTF8_STRING", NM_CT_TEXT, 0 },
    { "STRING", NM_CT_TEXT, 0 },
};

struct NmClipTerm
{
    NmClipTermHost host;
    unsigned gen;
    int waiting;
    NmClipTermKind wait_kind;
    char *wait_mime;
    uint64_t deadline_ms;
    unsigned started_gen;
};

static uint64_t ct_now_ms(void)
{
    return (uint64_t)(nm_monotonic_seconds() * 1000.0);
}

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ci_eq(const char *a, size_t alen, const char *b)
{
    size_t blen = strlen(b);
    if (alen != blen)
        return 0;
    for (size_t i = 0; i < alen; i++) {
        if (ascii_lower(a[i]) != ascii_lower(b[i]))
            return 0;
    }
    return 1;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

NmClipTermKind nm_clip_term_pick(const char *types, char *mime, size_t cap)
{
    if (mime && cap > 0)
        mime[0] = '\0';
    if (!types || !*types || !mime || cap == 0)
        return NM_CT_NONE;

    for (size_t p = 0; p < sizeof(pick_table) / sizeof(pick_table[0]); p++) {
        const PickEntry *e = &pick_table[p];
        size_t i = 0;
        while (types[i]) {
            while (types[i] && is_space(types[i]))
                i++;
            size_t start = i;
            while (types[i] && !is_space(types[i]))
                i++;
            size_t tlen = i - start;
            if (tlen == 0)
                continue;
            const char *tok = types + start;
            size_t cmp_len = tlen;
            if (e->ignore_param) {
                const char *semi = memchr(tok, ';', tlen);
                if (semi)
                    cmp_len = (size_t)(semi - tok);
            }
            if (!ci_eq(tok, cmp_len, e->name))
                continue;
            if (tlen >= cap) {
                mime[0] = '\0';
                return NM_CT_NONE;
            }
            memcpy(mime, tok, tlen);
            mime[tlen] = '\0';
            return e->kind;
        }
    }
    return NM_CT_NONE;
}

static void ct_note(NmClipTerm *t, int kind, const char *fmt, ...)
{
    if (!t || !t->host.note)
        return;
    char body[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    t->host.note(t->host.ud, kind, "%s", body);
}

static void wait_clear(NmClipTerm *t)
{
    free(t->wait_mime);
    t->wait_mime = NULL;
    t->waiting = 0;
    t->wait_kind = NM_CT_NONE;
    t->deadline_ms = 0;
    t->started_gen = 0;
}

static char *dup_bytes(const char *s, size_t n)
{
    char *p = (char *)malloc(n + 1);
    if (!p)
        return NULL;
    if (n > 0)
        memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

NmClipTerm *nm_clip_term_new(const NmClipTermHost *host)
{
    if (!host)
        return NULL;
    NmClipTerm *t = (NmClipTerm *)calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->host = *host;
    return t;
}

void nm_clip_term_free(NmClipTerm *t)
{
    if (!t)
        return;
    wait_clear(t);
    free(t);
}

int nm_clip_term_waiting(const NmClipTerm *t)
{
    return t && t->waiting ? 1 : 0;
}

void nm_clip_term_interrupt(NmClipTerm *t)
{
    if (!t)
        return;
    wait_clear(t);
}

void nm_clip_term_cancel_stale(NmClipTerm *t)
{
    if (t)
        t->gen++;
}

uint64_t nm_clip_term_deadline(const NmClipTerm *t)
{
    if (!t || !t->waiting)
        return 0;
    return t->deadline_ms;
}

void nm_clip_term_tick(NmClipTerm *t)
{
    if (!t || !t->waiting)
        return;
    uint64_t now = ct_now_ms();
    if (now < t->deadline_ms)
        return;
    int stale = t->started_gen != t->gen;
    wait_clear(t);
    if (!stale)
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: timed out");
}

/* Delete every uri-list line whose first byte is '#', keeping the
 * remaining lines (and their line endings) as they came. */
static size_t uri_list_strip_comments(char *buf, size_t len)
{
    size_t r = 0, w = 0;
    while (r < len) {
        size_t line_start = r;
        while (r < len && buf[r] != '\n' && buf[r] != '\r')
            r++;
        size_t content_end = r;
        if (r < len && buf[r] == '\r' && r + 1 < len && buf[r + 1] == '\n')
            r += 2;
        else if (r < len)
            r += 1;
        int comment = content_end > line_start && buf[line_start] == '#';
        if (!comment) {
            size_t n = r - line_start;
            if (w != line_start)
                memmove(buf + w, buf + line_start, n);
            w += n;
        }
    }
    buf[w] = '\0';
    return w;
}

static int ci_match(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    return ci_eq(a, strlen(a), b);
}

static void handle_types(NmClipTerm *t, const TuiClipboardMsg *m)
{
    if (!m->pw)
        return;
    if (m->data == NULL || m->data[0] == '\0') {
        wait_clear(t);
        ct_note(t, NM_CLIP_NOTE_DIM, "clipboard: empty");
        return;
    }
    char mime[NM_CT_MIME_MAX];
    NmClipTermKind kind = nm_clip_term_pick(m->data, mime, sizeof(mime));
    if (kind == NM_CT_NONE) {
        wait_clear(t);
        ct_note(t, NM_CLIP_NOTE_DIM, "clipboard: nothing usable");
        return;
    }
    char *copy = dup_bytes(mime, strlen(mime));
    if (!copy) {
        wait_clear(t);
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: failed: no memory");
        return;
    }
    wait_clear(t);
    t->waiting = 1;
    t->wait_kind = kind;
    t->wait_mime = copy;
    t->started_gen = t->gen;
    t->deadline_ms = ct_now_ms() + NM_CT_TIMEOUT_MS;
    if (t->host.request)
        t->host.request(t->host.ud, t->wait_mime, m->pw, m->primary);
}

static void deliver_image(NmClipTerm *t, const TuiClipboardMsg *m)
{
    char path[NM_CT_PATH_MAX];
    if (nm_temp_file_write(m->data ? m->data : "", m->len, path,
                           sizeof(path)) != 0) {
        ct_note(t, NM_CLIP_NOTE_ERROR,
                "clipboard: failed: cannot create a temp file");
        return;
    }
    if (t->host.image)
        t->host.image(t->host.ud, path);
    nm_temp_file_remove(path);
}

static void deliver_text(NmClipTerm *t, const TuiClipboardMsg *m,
                         NmClipTermKind kind)
{
    if (m->len > (size_t)NM_CT_TEXT_MAX) {
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: text too large");
        return;
    }
    char *copy = dup_bytes(m->data ? m->data : "", m->len);
    if (!copy) {
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: failed: no memory");
        return;
    }
    /* nacre's textinput normalises CRLF/CR itself when the paste lands;
     * only the uri-list comment lines are this module's to drop. */
    size_t len = m->len;
    if (kind == NM_CT_URI_LIST)
        len = uri_list_strip_comments(copy, len);
    if (len == 0) {
        free(copy);
        ct_note(t, NM_CLIP_NOTE_DIM, "clipboard: empty");
        return;
    }
    if (t->host.text)
        t->host.text(t->host.ud, copy, len);
    else
        free(copy);
}

static void handle_data(NmClipTerm *t, const TuiClipboardMsg *m)
{
    if (!t->waiting)
        return;
    if (!ci_match(m->mime, t->wait_mime))
        return;
    NmClipTermKind kind = t->wait_kind;
    int stale = t->started_gen != t->gen;
    wait_clear(t);
    if (stale)
        return;
    if (kind == NM_CT_IMAGE)
        deliver_image(t, m);
    else
        deliver_text(t, m, kind);
}

static void handle_error(NmClipTerm *t, const TuiClipboardMsg *m)
{
    if (!t->waiting)
        return;
    int stale = t->started_gen != t->gen;
    wait_clear(t);
    if (stale)
        return;
    const char *status = m->data ? m->data : "";
    if (strcmp(status, "EPERM") == 0)
        ct_note(t, NM_CLIP_NOTE_WARN,
                "clipboard: the terminal refused the read");
    else if (strcmp(status, "EFBIG") == 0)
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: too large");
    else if (strcmp(status, "ENODATA") == 0)
        ct_note(t, NM_CLIP_NOTE_DIM, "clipboard: empty");
    else
        ct_note(t, NM_CLIP_NOTE_ERROR, "clipboard: failed: %s", status);
}

void nm_clip_term_event(NmClipTerm *t, const TuiClipboardMsg *m)
{
    if (!t || !m)
        return;
    switch (m->kind) {
    case TUI_CLIP_TYPES:
        handle_types(t, m);
        break;
    case TUI_CLIP_DATA:
        handle_data(t, m);
        break;
    case TUI_CLIP_ERROR:
        handle_error(t, m);
        break;
    }
}
