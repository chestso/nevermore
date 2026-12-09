/* transcript.c - the owned transcript's record (see transcript.h).
 *
 * No nacre, no I/O, no config: the funnels (chat_app.c) hand it
 * declarations and it remembers them in order. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "transcript.h"

struct NmTranscript
{
    NmTrEntry *e; /* grown geometrically, reused across resets */
    size_t n, cap;
    int run_closed;   /* a stream ended: the next delta opens a new run */
    unsigned dropped; /* allocation failures swallowed */
};

NmTranscript *nm_transcript_new(void)
{
    return calloc(1, sizeof(NmTranscript));
}

void nm_transcript_free(NmTranscript *t)
{
    if (!t)
        return;
    for (size_t i = 0; i < t->n; i++)
        free(t->e[i].text);
    free(t->e);
    free(t);
}

void nm_transcript_reset(NmTranscript *t)
{
    if (!t)
        return;
    for (size_t i = 0; i < t->n; i++)
        free(t->e[i].text);
    t->n = 0;
    t->run_closed = 0;
    /* `dropped` survives: it counts the chat's whole history of
     * swallowed failures, and a reset must not zero a number a test
     * is about to read. */
}

size_t nm_transcript_len(const NmTranscript *t)
{
    return t ? t->n : 0;
}

const NmTrEntry *nm_transcript_get(const NmTranscript *t, size_t i)
{
    if (!t || i >= t->n)
        return NULL;
    return &t->e[i];
}

unsigned nm_transcript_dropped(const NmTranscript *t)
{
    return t ? t->dropped : 0;
}

uint64_t nm_transcript_url_hash(const char *url, size_t len)
{
    uint64_t h = 1469598103934665603ULL; /* FNV-1a offset basis */
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)url[i];
        h *= 1099511628211ULL; /* FNV-1a prime */
    }
    return h;
}

/* Append one blank entry; NULL when the array cannot grow (the loss
 * is counted, never lied about). */
static NmTrEntry *ts_push(NmTranscript *t)
{
    if (t->n == t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 32;
        NmTrEntry *ne = realloc(t->e, ncap * sizeof(*ne));
        if (!ne) {
            t->dropped++;
            return NULL;
        }
        t->e = ne;
        t->cap = ncap;
    }
    NmTrEntry *e = &t->e[t->n++];
    memset(e, 0, sizeof(*e));
    e->stream = -1;
    e->role = -1;
    e->image_id = -1;
    e->image_transport = -1;
    return e;
}

/* Copy `bytes` into the entry's text (a fresh copy for a new entry, a
 * geometric append for a coalescing one). A failure counts as dropped
 * and leaves whatever text the entry already held. len 0 leaves the
 * entry blank (text NULL) - the callers coalesce nothing empty.
 *
 * The growth keeps the cap STRICTLY greater than the bytes held: the
 * heap text carries a NUL for the readers, and it rides the same
 * allocation - so an append that lands exactly on the cap must still
 * grow (the from-scratch ASAN build caught that off-by-one; the dev
 * tree's plain build could not see it). */
static void ts_text(NmTranscript *t, NmTrEntry *e, const char *bytes,
                    size_t len)
{
    if (!bytes || !len)
        return;
    size_t need = e->text_len + len;
    if (need >= e->text_cap) {
        size_t ncap = e->text_cap ? e->text_cap : 64;
        while (ncap <= need)
            ncap *= 2;
        char *nb = realloc(e->text, ncap);
        if (!nb) {
            t->dropped++;
            return;
        }
        e->text = nb;
        e->text_cap = ncap;
    }
    memcpy(e->text + e->text_len, bytes, len);
    e->text_len += len;
    e->text[e->text_len] = '\0';
}

void nm_transcript_submit(NmTranscript *t, const char *text)
{
    if (!t)
        return;
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_SUBMIT;
    ts_text(t, e, text, text ? strlen(text) : 0);
    t->run_closed = 0; /* any other feed already broke the run; the
                        * flag means nothing from here on */
}

void nm_transcript_run(NmTranscript *t, int stream, const char *bytes,
                       size_t len)
{
    if (!t || !bytes || !len)
        return;
    NmTrEntry *last = t->n ? &t->e[t->n - 1] : NULL;
    if (last && last->kind == NM_TR_RUN && last->stream == stream &&
        !t->run_closed) {
        ts_text(t, last, bytes, len);
        return;
    }
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_RUN;
    e->stream = stream;
    ts_text(t, e, bytes, len);
    t->run_closed = 0;
}

void nm_transcript_run_close(NmTranscript *t)
{
    if (t)
        t->run_closed = 1;
}

void nm_transcript_sys(NmTranscript *t, int role, const char *bytes,
                       size_t len)
{
    if (!t)
        return;
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_SYS;
    e->role = role;
    ts_text(t, e, bytes, len);
    t->run_closed = 0;
}

void nm_transcript_tool_row(NmTranscript *t, int role, unsigned flags,
                            const char *bytes, size_t len)
{
    if (!t)
        return;
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_TOOL_ROW;
    e->role = role;
    e->flags = flags;
    ts_text(t, e, bytes, len);
    t->run_closed = 0;
}

void nm_transcript_shell(NmTranscript *t, const char *bytes, size_t len)
{
    if (!t || !bytes || !len)
        return;
    NmTrEntry *last = t->n ? &t->e[t->n - 1] : NULL;
    if (last && last->kind == NM_TR_SHELL) {
        ts_text(t, last, bytes, len);
        return;
    }
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_SHELL;
    ts_text(t, e, bytes, len);
    t->run_closed = 0;
}

void nm_transcript_image(NmTranscript *t, long image_id, const char *alt,
                         const char *data_url, size_t url_len, int format,
                         int w, int h, size_t bytes)
{
    if (!t || !data_url || !url_len)
        return;
    NmTrEntry *e = ts_push(t);
    if (!e)
        return;
    e->kind = NM_TR_IMAGE;
    e->image_id = image_id;
    e->image_hash = nm_transcript_url_hash(data_url, url_len);
    e->image_url_len = url_len;
    if (alt)
        snprintf(e->alt, sizeof(e->alt), "%s", alt);
    e->image_format = format;
    e->image_w = w;
    e->image_h = h;
    e->image_bytes = bytes;
    t->run_closed = 0;
}

void nm_transcript_image_spec(NmTranscript *t, uint64_t url_hash,
                              size_t url_len, int transport, int disp_cols,
                              int disp_rows, const char *reason)
{
    if (!t)
        return;
    for (size_t i = 0; i < t->n; i++) {
        NmTrEntry *e = &t->e[i];
        if (e->kind != NM_TR_IMAGE || e->image_spec_done)
            continue;
        if (e->image_hash != url_hash || e->image_url_len != url_len)
            continue;
        /* FIFO among equals: the same image attached twice completes
         * its entries in the order they were posted. */
        e->image_transport = transport;
        e->image_cols = disp_cols;
        e->image_rows = disp_rows;
        if (reason && *reason)
            snprintf(e->image_reason, sizeof(e->image_reason), "%s", reason);
        else
            e->image_reason[0] = '\0';
        e->image_spec_done = 1;
        return;
    }
}
