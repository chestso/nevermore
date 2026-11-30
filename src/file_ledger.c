/* file_ledger.c - the per-session file ledger (see the header).
 *
 * House rules observed here: no allocation on the lookup path (the
 * table is fixed and lives in the struct), exact string keys (never a
 * truncated copy — a path that does not fit would alias another and
 * turn into a wrong skip), and one pass over the table per question.
 */

#include "file_ledger.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

typedef struct NmFileEntry
{
    char *path;              /* heap; NULL = the slot is free */
    long offset, limit;      /* the read's window */
    int numbered;            /* cat -n rendering */
    unsigned long long hash; /* the bytes that read returned */
    long long size;          /* the file's size when it was read */
    long long mtime_ns;      /* its modification time then */
    int ours;                /* the model wrote the path afterwards: this
                              * record no longer describes the file */
    unsigned long long seq;  /* recency, for eviction */
} NmFileEntry;

struct NmFileLedger
{
    NmFileEntry e[NM_FILE_LEDGER_MAX_ENTRIES];
    unsigned long long seq; /* insertion/refresh counter */
};

NmFileLedger *nm_file_ledger_new(void)
{
    return calloc(1, sizeof(NmFileLedger));
}

void nm_file_ledger_free(NmFileLedger *l)
{
    if (!l)
        return;
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++)
        free(l->e[i].path);
    free(l);
}

size_t nm_file_ledger_count(const NmFileLedger *l)
{
    if (!l)
        return 0;
    size_t n = 0;
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++)
        if (l->e[i].path)
            n++;
    return n;
}

/* The slot holding this (path, window), a free slot, or the oldest
 * record (evicted). */
static NmFileEntry *entry_for(NmFileLedger *l, const NmFileRead *r)
{
    NmFileEntry *free_slot = NULL;
    NmFileEntry *oldest = NULL;
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++) {
        NmFileEntry *e = &l->e[i];
        if (!e->path) {
            if (!free_slot)
                free_slot = e;
            continue;
        }
        if (e->offset == r->offset && e->limit == r->limit &&
            e->numbered == r->numbered && strcmp(e->path, r->path) == 0)
            return e;
        if (!oldest || e->seq < oldest->seq)
            oldest = e;
    }
    if (free_slot)
        return free_slot;
    if (!oldest)
        return NULL; /* unreachable: a full table always has an oldest */
    /* Full: the oldest record goes (its file simply reads normally
     * again). Free the path here — the caller overwrites the slot. */
    free(oldest->path);
    memset(oldest, 0, sizeof(*oldest));
    return oldest;
}

static void record(NmFileLedger *l, const NmFileRead *r)
{
    NmFileEntry *e = entry_for(l, r);
    if (!e)
        return;
    if (!e->path) {
        /* A fresh slot: the path is the key, so it is copied. An
         * allocation failure leaves the ledger ignorant rather than
         * wrong — the read is simply not remembered. */
        char *p = strdup(r->path);
        if (!p)
            return;
        e->path = p;
    }
    e->offset = r->offset;
    e->limit = r->limit;
    e->numbered = r->numbered;
    e->hash = r->hash;
    e->size = r->size;
    e->mtime_ns = r->mtime_ns;
    e->ours = 0;
    e->seq = ++l->seq;
}

NmFileVerdict nm_file_ledger_note_read(NmFileLedger *l, const NmFileRead *r)
{
    if (!l || !r || !r->path || !*r->path)
        return NM_FILE_VERDICT_NONE;

    int known = 0;     /* the session has a live record for this path */
    int same_file = 0; /* ... and one of them matches what is on disk now */
    NmFileVerdict v = NM_FILE_VERDICT_NONE;

    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++) {
        const NmFileEntry *e = &l->e[i];
        if (!e->path || e->ours)
            continue; /* our own write: no longer knowledge of the file */
        if (strcmp(e->path, r->path) != 0)
            continue;
        known = 1;
        if (e->size == r->size && e->mtime_ns == r->mtime_ns)
            same_file = 1;
        /* The skip needs ALL of it: the same window and the same bytes
         * (the hash is the proof). */
        if (v != NM_FILE_VERDICT_REPEAT && e->offset == r->offset &&
            e->limit == r->limit && e->numbered == r->numbered &&
            e->hash == r->hash)
            v = NM_FILE_VERDICT_REPEAT;
    }
    if (v == NM_FILE_VERDICT_NONE && known && !same_file)
        v = NM_FILE_VERDICT_CHANGED;

    /* A repeat keeps the earlier record: the content is above, and it
     * is still true. */
    if (v != NM_FILE_VERDICT_REPEAT)
        record(l, r);
    return v;
}

void nm_file_ledger_note_write(NmFileLedger *l, const char *path)
{
    if (!l || !path || !*path)
        return;
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++) {
        NmFileEntry *e = &l->e[i];
        if (e->path && strcmp(e->path, path) == 0)
            e->ours = 1;
    }
}

/* ---------------------------------------------------------------- */
/* Cross-process serialization                                      */
/* ---------------------------------------------------------------- */

static char *hex_encode(const char *s)
{
    size_t n = strlen(s);
    char *out = malloc(n * 2 + 1);
    if (!out)
        return NULL;
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i * 2] = d[c >> 4];
        out[i * 2 + 1] = d[c & 15];
    }
    out[n * 2] = '\0';
    return out;
}

static char *hex_decode(const char *s)
{
    size_t n = strlen(s);
    if (n % 2 != 0)
        return NULL;
    char *out = malloc(n / 2 + 1);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i += 2) {
        if (!isxdigit((unsigned char)s[i]) ||
            !isxdigit((unsigned char)s[i + 1])) {
            free(out);
            return NULL;
        }
        int hi = isdigit((unsigned char)s[i])
                     ? s[i] - '0'
                     : (tolower((unsigned char)s[i]) - 'a' + 10);
        int lo = isdigit((unsigned char)s[i + 1])
                     ? s[i + 1] - '0'
                     : (tolower((unsigned char)s[i + 1]) - 'a' + 10);
        out[i / 2] = (char)((hi << 4) | lo);
    }
    out[n / 2] = '\0';
    return out;
}

static int set_str(NmJson *o, const char *key, const char *v)
{
    if (!v)
        return -1;
    NmJson *s = nm_json_new_string(v);
    if (!s)
        return -1;
    nm_json_set(o, key, s);
    return 0;
}

static int set_num(NmJson *o, const char *key, double v)
{
    NmJson *n = nm_json_new_number(v);
    if (!n)
        return -1;
    nm_json_set(o, key, n);
    return 0;
}

char *nm_file_ledger_export(const NmFileLedger *l)
{
    NmJson *arr = nm_json_new_array();
    if (!arr)
        return NULL;
    if (l) {
        for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++) {
            const NmFileEntry *e = &l->e[i];
            if (!e->path)
                continue;
            NmJson *o = nm_json_new_object();
            char *hex = hex_encode(e->path);
            char num[32];
            if (!o || !hex) {
                nm_json_free(o);
                free(hex);
                nm_json_free(arr);
                return NULL;
            }
            snprintf(num, sizeof(num), "%016llx", e->hash);
            int bad = set_str(o, "path", hex);
            free(hex);
            if (bad == 0)
                bad = set_num(o, "offset", (double)e->offset);
            if (bad == 0)
                bad = set_num(o, "limit", (double)e->limit);
            if (bad == 0)
                bad = set_num(o, "numbered", e->numbered);
            if (bad == 0)
                bad = set_str(o, "hash", num);
            snprintf(num, sizeof(num), "%lld", e->size);
            if (bad == 0)
                bad = set_str(o, "size", num);
            snprintf(num, sizeof(num), "%lld", e->mtime_ns);
            if (bad == 0)
                bad = set_str(o, "mtime", num);
            if (bad == 0)
                bad = set_num(o, "ours", e->ours);
            snprintf(num, sizeof(num), "%llu", e->seq);
            if (bad == 0)
                bad = set_str(o, "seq", num);
            if (bad != 0) {
                nm_json_free(o);
                nm_json_free(arr);
                return NULL;
            }
            nm_json_push(arr, o);
        }
    }
    char *out = nm_json_dump(arr);
    nm_json_free(arr);
    return out;
}

static int get_str(const NmJson *o, const char *key, const char **out)
{
    const char *s = nm_json_str(nm_json_get(o, key));
    if (!s)
        return -1;
    *out = s;
    return 0;
}

static int parse_u64(const char *s, unsigned long long *out)
{
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (!end || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

static int parse_i64(const char *s, long long *out)
{
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (!end || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

NmFileLedger *nm_file_ledger_import(const char *json)
{
    if (!json)
        return NULL;
    const char *err = NULL;
    NmJson *arr = nm_json_parse(json, strlen(json), &err);
    if (!arr || nm_json_type(arr) != NM_JSON_ARRAY) {
        nm_json_free(arr);
        return NULL;
    }
    NmFileLedger *l = nm_file_ledger_new();
    if (!l) {
        nm_json_free(arr);
        return NULL;
    }
    size_t n = nm_json_len(arr);
    if (n > NM_FILE_LEDGER_MAX_ENTRIES)
        n = NM_FILE_LEDGER_MAX_ENTRIES;
    for (size_t i = 0; i < n; i++) {
        const NmJson *o = nm_json_at(arr, i);
        if (!o || nm_json_type(o) != NM_JSON_OBJECT)
            goto fail;
        const char *hex = NULL, *hash = NULL, *size = NULL, *mtime = NULL,
                   *seq = NULL;
        if (get_str(o, "path", &hex) != 0 ||
            get_str(o, "hash", &hash) != 0 ||
            get_str(o, "size", &size) != 0 ||
            get_str(o, "mtime", &mtime) != 0 ||
            get_str(o, "seq", &seq) != 0)
            goto fail;
        NmFileEntry *e = &l->e[i];
        e->path = hex_decode(hex);
        if (!e->path)
            goto fail;
        char *end = NULL;
        e->hash = strtoull(hash, &end, 16);
        if (!end || *end != '\0')
            goto fail;
        if (parse_i64(size, (long long *)&e->size) != 0 ||
            parse_i64(mtime, &e->mtime_ns) != 0)
            goto fail;
        unsigned long long sq = 0;
        if (parse_u64(seq, &sq) != 0)
            goto fail;
        e->seq = sq;
        const NmJson *v = nm_json_get(o, "offset");
        if (nm_json_type(v) != NM_JSON_NUMBER)
            goto fail;
        e->offset = (long)nm_json_num(v);
        v = nm_json_get(o, "limit");
        if (nm_json_type(v) != NM_JSON_NUMBER)
            goto fail;
        e->limit = (long)nm_json_num(v);
        v = nm_json_get(o, "numbered");
        if (nm_json_type(v) != NM_JSON_NUMBER)
            goto fail;
        e->numbered = (int)nm_json_num(v);
        v = nm_json_get(o, "ours");
        if (nm_json_type(v) != NM_JSON_NUMBER)
            goto fail;
        e->ours = (int)nm_json_num(v);
        if (sq > l->seq)
            l->seq = sq;
    }
    nm_json_free(arr);
    return l;

fail:
    nm_json_free(arr);
    nm_file_ledger_free(l);
    return NULL;
}

int nm_file_ledger_assign(NmFileLedger *dst, const NmFileLedger *src)
{
    if (!dst || !src)
        return -1;
    if (dst == src)
        return 0;
    NmFileLedger *tmp = nm_file_ledger_new();
    if (!tmp)
        return -1;
    tmp->seq = src->seq;
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++) {
        const NmFileEntry *s = &src->e[i];
        if (!s->path)
            continue;
        NmFileEntry *d = &tmp->e[i];
        d->path = strdup(s->path);
        if (!d->path) {
            nm_file_ledger_free(tmp);
            return -1;
        }
        d->offset = s->offset;
        d->limit = s->limit;
        d->numbered = s->numbered;
        d->hash = s->hash;
        d->size = s->size;
        d->mtime_ns = s->mtime_ns;
        d->ours = s->ours;
        d->seq = s->seq;
    }
    for (size_t i = 0; i < NM_FILE_LEDGER_MAX_ENTRIES; i++)
        free(dst->e[i].path);
    memset(dst, 0, sizeof(*dst));
    *dst = *tmp;
    free(tmp);
    return 0;
}
