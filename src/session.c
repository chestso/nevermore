/* session.c - the wire conversation (see the header).
 *
 * One growable message array per session (geometric growth,
 * memory-reuse principle); the whole session is what the agent
 * sends — nevermore never trims it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image_bytes.h"
#include "json.h"
#include "session.h"
#include "temp_file.h"

struct NmSession
{
    NmSessionMessage *msgs;
    size_t n;
    size_t cap;
    /* The image store: attached files, read once and
     * frozen as data URLs. Grown geometrically — an attach is an event,
     * not churn. Messages carry INDICES into this array. */
    NmImage *images;
    size_t n_images;
    size_t image_cap;
    /* The REQUEST counter: how many requests the session has composed.
     * 1-BASED (the first composed request is 1), so an image's
     * first_seq == 0 stays the "never sent" sentinel. The age unit is
     * the request, not the turn: one turn can compose dozens of
     * requests, and a turn-based window would keep every image live
     * for the whole turn. */
    unsigned long request_seq;
};

static char *dup_or_null(const char *s)
{
    return s ? strdup(s) : NULL;
}

static NmSessionMessage *push_slot(NmSession *s)
{
    if (s->n == s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 16;
        NmSessionMessage *nm =
            realloc(s->msgs, ncap * sizeof(*s->msgs));
        if (!nm)
            return NULL;
        memset(nm + s->cap, 0, (ncap - s->cap) * sizeof(*nm));
        s->msgs = nm;
        s->cap = ncap;
    }
    NmSessionMessage *m = &s->msgs[s->n++];
    memset(m, 0, sizeof(*m));
    return m;
}

NmSession *nm_session_new(const char *system_prompt)
{
    NmSession *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    if (system_prompt && *system_prompt) {
        NmSessionMessage *m = push_slot(s);
        if (!m) {
            free(s);
            return NULL;
        }
        m->role = NM_ROLE_SYSTEM;
        m->content = strdup(system_prompt);
    }
    return s;
}

int nm_session_set_system(NmSession *s, const char *prompt)
{
    if (!s || !prompt)
        return -1;
    char *dup = strdup(prompt);
    if (!dup)
        return -1;
    if (s->n > 0 && s->msgs[0].role == NM_ROLE_SYSTEM) {
        free(s->msgs[0].content);
        s->msgs[0].content = dup;
        return 0;
    }
    /* No system message yet: insert one at the front (message 0 is the
     * system prompt by contract, so it must lead). */
    NmSessionMessage *m = push_slot(s);
    if (!m) {
        free(dup);
        return -1;
    }
    memmove(&s->msgs[1], &s->msgs[0], (s->n - 1) * sizeof(*s->msgs));
    memset(&s->msgs[0], 0, sizeof(s->msgs[0]));
    s->msgs[0].role = NM_ROLE_SYSTEM;
    s->msgs[0].content = dup;
    return 0;
}

void nm_session_free(NmSession *s)
{
    if (!s)
        return;
    for (size_t i = 0; i < s->n; i++) {
        free(s->msgs[i].content);
        free(s->msgs[i].tool_calls_json);
        free(s->msgs[i].tool_call_id);
        free(s->msgs[i].tool_name);
        free(s->msgs[i].reasoning);
        free(s->msgs[i].echo_json);
        free(s->msgs[i].echo_provider);
        free(s->msgs[i].echo_model);
        free(s->msgs[i].images);
    }
    for (size_t i = 0; i < s->n_images; i++) {
        free(s->images[i].data_url);
        free(s->images[i].part_json);
        free(s->images[i].marker_json);
        free(s->images[i].marker_text);
        nm_temp_file_remove(s->images[i].reload_path);
        free(s->images[i].reload_path);
    }
    free(s->images);
    free(s->msgs);
    free(s);
}

const NmSessionMessage *nm_session_append(NmSession *s, NmRole role,
                                          const char *content)
{
    if (!s)
        return NULL;
    NmSessionMessage *m = push_slot(s);
    if (!m)
        return NULL;
    m->role = role;
    m->content = dup_or_null(content);
    return m;
}

/* One assistant slot: every assistant append door differs only in
 * which optional members it supplies. Slot fields are zeroed by
 * push_slot, so NULL arguments leave their fields unset. */
static NmSessionMessage *append_assistant(NmSession *s,
                                          const char *reasoning,
                                          const char *echo_json,
                                          const char *echo_provider,
                                          const char *echo_model,
                                          const char *content,
                                          const char *tool_calls_json,
                                          size_t *ids, size_t n_images)
{
    if (!s)
        return NULL;
    NmSessionMessage *m = push_slot(s);
    if (!m)
        return NULL;
    m->role = NM_ROLE_ASSISTANT;
    m->content = dup_or_null(content);
    m->reasoning = dup_or_null(reasoning);
    m->echo_json = dup_or_null(echo_json);
    m->echo_provider = dup_or_null(echo_provider);
    m->echo_model = dup_or_null(echo_model);
    m->tool_calls_json = dup_or_null(tool_calls_json);
    m->images = ids;
    m->n_images = n_images;
    return m;
}

const NmSessionMessage *nm_session_append_reasoning(
    NmSession *s, const char *reasoning, const char *echo_json,
    const char *echo_provider, const char *echo_model, const char *content)
{
    return append_assistant(s, reasoning, echo_json, echo_provider,
                            echo_model, content, NULL, NULL, 0);
}

const NmSessionMessage *nm_session_append_tool_call(
    NmSession *s, const char *tool_calls_json, const char *reasoning,
    const char *echo_json, const char *echo_provider, const char *echo_model)
{
    return append_assistant(s, reasoning, echo_json, echo_provider,
                            echo_model, NULL, tool_calls_json, NULL, 0);
}

const NmSessionMessage *nm_session_append_tool_result(NmSession *s,
                                                      const char *tool_call_id,
                                                      const char *tool_name,
                                                      const char *output)
{
    if (!s)
        return NULL;
    NmSessionMessage *m = push_slot(s);
    if (!m)
        return NULL;
    m->role = NM_ROLE_TOOL;
    m->tool_call_id = dup_or_null(tool_call_id);
    m->tool_name = dup_or_null(tool_name);
    m->content = dup_or_null(output);
    return m;
}

/* ---------------------------------------------------------------- */
/* Images (capture, not reference)                                   */
/* ---------------------------------------------------------------- */

static void attach_reason(char *reason, size_t cap, const char *msg)
{
    if (reason && cap)
        snprintf(reason, cap, "%s", msg);
}

/* The last path component ("/a/b/foo.png" and "C:\a\foo.png" both give
 * "foo.png") — the image's alt/marker text. Both separators are
 * honoured whatever the host is: a Windows path can appear in a
 * session read on POSIX. */
static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\')
            b = p + 1;
    }
    return *b ? b : path;
}

/* The pre-serialized wire part for one image. Assembled by hand (not
 * through nm_json) because the payload is the point: a megabyte of
 * base64 must not be copied into a node and copied again on dump. The
 * data URL is base64, whose alphabet is JSON-escape-free, so embedding
 * it inside the JSON string is exact — that is the raw-node contract
 * (json.h). */
static char *build_part_json(const char *data_url, size_t url_len,
                             size_t *out_len)
{
    static const char pre[] =
        "{\"type\":\"image_url\",\"image_url\":{\"url\":\"";
    static const char post[] = "\"}}";
    size_t n = sizeof(pre) - 1 + url_len + sizeof(post) - 1;
    char *p = malloc(n + 1);
    if (!p)
        return NULL;
    size_t o = 0;
    memcpy(p + o, pre, sizeof(pre) - 1);
    o += sizeof(pre) - 1;
    memcpy(p + o, data_url, url_len);
    o += url_len;
    memcpy(p + o, post, sizeof(post) - 1);
    o += sizeof(post) - 1;
    p[o] = '\0';
    if (out_len)
        *out_len = o;
    return p;
}

/* Where an image came from — the marker's provenance. It decides what
 * the marker says, and the one thing it may say is an AFFORDANCE the
 * model can actually take: a file a tool can re-read may be re-read; a
 * user attachment's bytes live in the store (no path, no tool), and a
 * generated picture has no re-read at all. */
typedef enum
{
    NM_MARKER_ATTACH,  /* the user attached a file */
    NM_MARKER_TOOL,    /* a tool read the file (read_file) */
    NM_MARKER_RECEIVED /* the model generated it */
} NmMarkerKind;

/* The marker's TEXT: what the image was, and that it is not repeated.
 * Frozen at attach and never re-derived — the provider's cache is a
 * PREFIX cache, so a marker whose bytes change re-bills the whole tail
 * on EVERY request (measured). It is also short: the marker rides
 * every later request for the rest of the conversation, so a marker
 * that cost a paragraph would cost a paragraph forever. */
static char *build_marker_text(const char *alt, const char *tool,
                               NmMarkerKind kind, NmImageFormat fmt, int w,
                               int h, size_t bytes, const char *reload_path)
{
    char desc[NM_IMAGE_DESC_MAX];
    nm_image_describe(nm_image_format_name(fmt), w, h, bytes, desc,
                      sizeof(desc));
    const char *name = (alt && *alt) ? alt : "image";
    char buf[1024];
    switch (kind) {
    case NM_MARKER_TOOL:
        /* The one honest affordance: the tool that read the file can
         * read it again, and the re-read brings the picture back. */
        snprintf(buf, sizeof(buf),
                 "[image from %s: %s — %s — sent earlier, not repeated; "
                 "call %s again to see it]",
                 tool ? tool : "read_file", name, desc, tool ? tool : "read_file");
        break;
    case NM_MARKER_RECEIVED:
        snprintf(buf, sizeof(buf),
                 "[image — %s — generated earlier, not repeated]", desc);
        break;
    case NM_MARKER_ATTACH:
    default:
        /* The store keeps the frozen bytes and a private temp copy: the
         * marker hands the model the path read_file can take to bring
         * the picture back. No path (the write failed): no affordance. */
        if (reload_path && *reload_path)
            snprintf(buf, sizeof(buf),
                     "[image %s — %s — attached earlier, not repeated; "
                     "call read_file %s to see it again]",
                     name, desc, reload_path);
        else
            snprintf(buf, sizeof(buf),
                     "[image %s — %s — attached earlier, not repeated]", name,
                     desc);
        break;
    }
    return strdup(buf);
}

/* The marker's pre-serialized content part: a TEXT part, so the
 * content-parts array KEEPS its shape when the image ages out (the
 * wire shape never flips between "string" and "array" — that is the
 * prefix-cache discipline, and it is what every probe measured).
 * Built with the JSON writer because the marker's text can hold a
 * quote or a backslash (a Windows path in the alt), which a
 * hand-assembled string cannot escape. */
static char *build_marker_json(const char *text, size_t *out_len)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    nm_json_set(o, "type", nm_json_new_string("text"));
    nm_json_set(o, "text", nm_json_new_string(text));
    char *js = nm_json_dump(o);
    nm_json_free(o);
    if (js && out_len)
        *out_len = strlen(js);
    return js;
}

static NmImage *image_slot(NmSession *s)
{
    if (s->n_images == s->image_cap) {
        size_t ncap = s->image_cap ? s->image_cap * 2 : 4;
        NmImage *ni = realloc(s->images, ncap * sizeof(*ni));
        if (!ni)
            return NULL;
        memset(ni + s->image_cap, 0, (ncap - s->image_cap) * sizeof(*ni));
        s->images = ni;
        s->image_cap = ncap;
    }
    return &s->images[s->n_images++];
}

/* The one attach core (both the path and the bytes variants land here):
 * sniff the container from the buffer's head, enforce the wire cap,
 * freeze the data URL + its pre-serialized wire part into a store slot.
 * The store COPIES the bytes (via base64) into the frozen URL, so the
 * caller's buffer is never retained — the tool that read the file frees
 * it with the result. `alt` is the file path (or a base name): the
 * marker/alt text is its last component. On refusal nothing is stored
 * and `reason` carries the shared vocabulary.
 *
 * The MARKER is frozen here too: the stand-in the image becomes once it
 * ages out. `kind` says where the image came from, which is the only
 * thing that decides whether the marker may name an affordance. */
static long attach_core(NmSession *s, const unsigned char *bytes, size_t len,
                        const char *alt, const char *tool, NmMarkerKind kind,
                        char *reason, size_t reason_cap)
{
    int w = 0, h = 0;
    NmImageFormat fmt = nm_image_sniff(bytes, len, &w, &h);
    if (fmt == NM_IMAGE_FMT_UNKNOWN) {
        attach_reason(reason, reason_cap, "unknown container");
        return -1;
    }
    /* The wire cap is the attach cap: these bytes ride every request
     * they are live in (chat/completions has no upload endpoint), so
     * refusing locally keeps the message ours instead of a provider
     * 400. The cap bounds ONE image, not the conversation: the age
     * rule (LIVE-N) is what bounds the conversation. */
    if (len > NM_IMAGE_MAX_WIRE_BYTES) {
        attach_reason(reason, reason_cap, "too large");
        return -1;
    }

    size_t url_len = 0;
    char *url = nm_image_data_url(fmt, bytes, len, &url_len);
    if (!url) {
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    size_t part_len = 0;
    char *part = build_part_json(url, url_len, &part_len);
    if (!part) {
        free(url);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    /* A user attachment's re-read copy: the store's frozen bytes land
     * in a private temp file, and the marker names that path so the
     * model can read_file it again. A failed write is not an attach
     * failure: the marker simply keeps the no-affordance shape. */
    char *reload_path = NULL;
    if (kind == NM_MARKER_ATTACH) {
        char tb[1024];
        if (nm_temp_file_write(bytes, len, tb, sizeof(tb)) == 0) {
            reload_path = strdup(tb);
            if (!reload_path)
                nm_temp_file_remove(tb);
        }
    }
    /* The name the marker and the alt show: the caller's name, reduced
     * to its last component (the path variant passes a path; the tool
     * passes a base name already). */
    const char *name = base_name(alt ? alt : "");
    char *marker_text = build_marker_text(name, tool, kind, fmt, w, h, len,
                                          reload_path);
    size_t marker_len = 0;
    char *marker_json = marker_text ? build_marker_json(marker_text,
                                                        &marker_len)
                                    : NULL;
    if (!marker_text || !marker_json) {
        free(url);
        free(part);
        free(marker_text);
        free(marker_json);
        nm_temp_file_remove(reload_path);
        free(reload_path);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }

    NmImage *img = image_slot(s);
    if (!img) {
        free(url);
        free(part);
        free(marker_text);
        free(marker_json);
        nm_temp_file_remove(reload_path);
        free(reload_path);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    img->data_url = url;
    img->data_url_len = url_len;
    img->part_json = part;
    img->part_json_len = part_len;
    img->marker_json = marker_json;
    img->marker_json_len = marker_len;
    img->marker_text = marker_text;
    img->reload_path = reload_path;
    img->format = fmt;
    img->w = w;
    img->h = h;
    img->bytes = len;
    snprintf(img->alt, sizeof(img->alt), "%s", name);
    return (long)(s->n_images - 1);
}

long nm_session_attach_image_named(NmSession *s, const char *path,
                                   const char *name, char *reason,
                                   size_t reason_cap)
{
    attach_reason(reason, reason_cap, "");
    if (!s || !path || !*path) {
        attach_reason(reason, reason_cap, "no path");
        return -1;
    }
    NmImageProbe p;
    NmImageStatus st = nm_image_file_probe(path, NM_IMAGE_MAX_WIRE_BYTES, &p);
    if (st != NM_IMAGE_OK) {
        const char *msg;
        switch (st) {
        case NM_IMAGE_ERR_UNREADABLE:
            msg = "source unreadable";
            break;
        case NM_IMAGE_ERR_EMPTY:
            msg = "empty file";
            break;
        case NM_IMAGE_ERR_OVERSIZE:
            msg = "too large";
            break;
        case NM_IMAGE_ERR_NOMEM:
            msg = "no memory";
            break;
        case NM_IMAGE_ERR_UNKNOWN:
        default:
            msg = "unknown container";
            break;
        }
        nm_image_probe_free(&p);
        attach_reason(reason, reason_cap, msg);
        return -1;
    }
    const char *display = (name && *name) ? name : path;
    long id = attach_core(s, p.bytes, p.len, display, NULL, NM_MARKER_ATTACH,
                          reason, reason_cap);
    nm_image_probe_free(&p);
    return id;
}

long nm_session_attach_image(NmSession *s, const char *path, char *reason,
                             size_t reason_cap)
{
    return nm_session_attach_image_named(s, path, NULL, reason, reason_cap);
}

long nm_session_attach_image_bytes(NmSession *s, const unsigned char *bytes,
                                   size_t len, const char *alt,
                                   const char *tool, char *reason,
                                   size_t reason_cap)
{
    attach_reason(reason, reason_cap, "");
    if (!s || !bytes || len == 0) {
        attach_reason(reason, reason_cap, "empty file");
        return -1;
    }
    return attach_core(s, bytes, len, alt ? alt : "image", tool,
                       NM_MARKER_TOOL, reason, reason_cap);
}

long nm_session_attach_image_url(NmSession *s, const char *url, size_t len,
                                 char *reason, size_t reason_cap)
{
    attach_reason(reason, reason_cap, "");
    if (!s || !url || len == 0) {
        attach_reason(reason, reason_cap, "not a base64 data URL");
        return -1;
    }
    NmImageFormat fmt;
    const char *b64;
    size_t b64_len;
    if (nm_image_data_url_split(url, len, &fmt, &b64, &b64_len) != 0) {
        attach_reason(reason, reason_cap, "not a base64 data URL");
        return -1;
    }

    /* Decode the payload ONCE, into scratch, for the marker facts
     * (container, dims, decoded size). The store keeps the URL
     * verbatim, never the decoded bytes — a re-encode would change
     * the bytes the replay prefix keys on. */
    unsigned char *scratch = malloc(b64_len / 4 * 3 + 1);
    if (!scratch) {
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    long n = nm_image_b64_decode(b64, b64_len, scratch, b64_len / 4 * 3 + 1);
    if (n < 0) {
        free(scratch);
        attach_reason(reason, reason_cap, "undecodable payload");
        return -1;
    }
    int w = 0, h = 0;
    NmImageKind kind = nm_image_sniff_kind(scratch, (size_t)n, &w, &h);
    free(scratch);
    /* The MIME's claim and the bytes' own answer usually agree; the
     * bytes win when they name a container (they are what replays). */
    NmImageFormat sniffed = nm_image_format_from_kind(kind);
    if (sniffed != NM_IMAGE_FMT_UNKNOWN)
        fmt = sniffed;

    /* Freeze the URL VERBATIM (the received bytes are the canonical
     * part) and pre-serialize the wire part around it. */
    char *url_copy = malloc(len + 1);
    if (!url_copy) {
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    memcpy(url_copy, url, len);
    url_copy[len] = '\0';
    size_t part_len = 0;
    char *part = build_part_json(url_copy, len, &part_len);
    if (!part) {
        free(url_copy);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    NmImage *img = image_slot(s);
    if (!img) {
        free(url_copy);
        free(part);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    /* A received image's marker names NO affordance: the bytes are in
     * the store, and the model has no tool that could send them
     * again. */
    char *marker_text = build_marker_text("image", NULL, NM_MARKER_RECEIVED,
                                          fmt, w, h, (size_t)n, NULL);
    size_t marker_len = 0;
    char *marker_json = marker_text ? build_marker_json(marker_text,
                                                        &marker_len)
                                    : NULL;
    if (!marker_text || !marker_json) {
        free(url_copy);
        free(part);
        free(marker_text);
        free(marker_json);
        attach_reason(reason, reason_cap, "no memory");
        return -1;
    }
    img->data_url = url_copy;
    img->data_url_len = len;
    img->part_json = part;
    img->part_json_len = part_len;
    img->marker_json = marker_json;
    img->marker_json_len = marker_len;
    img->marker_text = marker_text;
    img->format = fmt;
    img->w = w;
    img->h = h;
    img->bytes = (size_t)n;
    /* A received image has no name of its own (a generated picture did
     * not come from a file): the store calls it what it is, and the
     * handle a person uses is the CHAT-scoped index this call returns,
     * which the UI prints as the block's caption (`image #<id>`) and
     * /image save takes. */
    memcpy(img->alt, "image", sizeof("image"));
    return (long)(s->n_images - 1);
}

const NmImage *nm_session_image(const NmSession *s, size_t idx)
{
    return (s && idx < s->n_images) ? &s->images[idx] : NULL;
}

size_t nm_session_image_count(const NmSession *s)
{
    return s ? s->n_images : 0;
}

/* ---------------------------------------------------------------- */
/* The age rule: LIVE-N                                              */
/* ---------------------------------------------------------------- */

/* The request counter: bumped once per request the agent composes.
 * 1-BASED — the first composed request is 1, so an image's first_seq
 * == 0 stays the "never sent" sentinel. */
unsigned long nm_session_next_request(NmSession *s)
{
    if (!s)
        return 0;
    s->request_seq++;
    return s->request_seq;
}

/* Is the image still live in the session's CURRENT request? The window
 * is `live` requests: the image rides the request that introduced it
 * and the next live-1 requests after that, so it is live while
 * `seq - first_seq < live`. `live == 0` spells `off` — every request
 * carries the image, and the image never ages.
 *
 * The count pass must not STAMP first_seq (only a ride is a ride), so
 * this answers the question without recording anything; the stamp
 * happens in nm_session_image_part, which is the one place that
 * chooses to carry the bytes. */
int nm_session_image_live(const NmSession *s, size_t idx,
                          unsigned long live_requests)
{
    const NmImage *img = nm_session_image(s, idx);
    if (!img)
        return 0;
    if (live_requests == 0)
        return 1; /* `off`: the image rides every request */
    if (img->first_seq == 0)
        return 1; /* never sent yet: it is live in its first ride */
    return s->request_seq - img->first_seq < live_requests;
}

/* The part for one image in THIS request: the live image part while
 * the image is inside the window, else the frozen marker part. The
 * image's first ride stamps first_seq.
 *
 * `live_requests == 0` spells `off` (every request carries the
 * image). The returned pointer is borrowed from the session's store
 * and outlives the request. */
const char *nm_session_image_part(NmSession *s, size_t idx,
                                  unsigned long live_requests, size_t *len)
{
    if (len)
        *len = 0;
    NmImage *img = (NmImage *)nm_session_image(s, idx);
    if (!img)
        return NULL;
    if (nm_session_image_live(s, idx, live_requests)) {
        /* The ride: stamp the sequence the first time the bytes go
         * out. An attachment that never reached a request must not
         * age, so the stamp is here and not at attach. */
        if (img->first_seq == 0)
            img->first_seq = s->request_seq ? s->request_seq : 1;
        if (len)
            *len = img->part_json_len;
        return img->part_json;
    }
    if (len)
        *len = img->marker_json_len;
    return img->marker_json;
}

/* The marker TEXT for one image (the assistant path puts it in the
 * message's content). Never NULL for an image in the store: every
 * attach path builds one. */
const char *nm_session_image_marker_text(const NmSession *s, size_t idx)
{
    const NmImage *img = nm_session_image(s, idx);
    return img ? img->marker_text : NULL;
}

/* The image's first ride sequence (0 = never sent). The UI's seam for
 * "when did this image last go out". */
unsigned long nm_session_image_first_seq(const NmSession *s, size_t idx)
{
    const NmImage *img = nm_session_image(s, idx);
    return img ? img->first_seq : 0;
}

/* The deterministic text part for an image-only send: the alt names
 * when they fit, else a count. Never empty, never absent — some
 * upstreams dislike a textless user message, and the shape has to be
 * frozen for the prefix cache anyway. */
static void fallback_text(const NmSession *s, const size_t *ids, size_t n,
                          char *out, size_t cap)
{
    if (n == 1) {
        const NmImage *img = nm_session_image(s, ids[0]);
        snprintf(out, cap, "%s attached", img ? img->alt : "image");
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        const NmImage *img = nm_session_image(s, ids[i]);
        const char *name = img ? img->alt : "image";
        size_t len = strlen(name);
        /* ", " between names, " attached" at the end, NUL */
        if (o + len + (i ? 2 : 0) + 10 > cap)
            break;
        if (i)
            o += (size_t)snprintf(out + o, cap - o, ", ");
        o += (size_t)snprintf(out + o, cap - o, "%s", name);
    }
    if (o == 0 || o + 10 > cap)
        snprintf(out, cap, "%zu images attached", n);
    else
        snprintf(out + o, cap - o, " attached");
}

const NmSessionMessage *nm_session_append_user_images(NmSession *s,
                                                      const char *text,
                                                      const size_t *image_ids,
                                                      size_t n_images)
{
    if (!s)
        return NULL;
    for (size_t i = 0; i < n_images; i++) {
        if (image_ids[i] >= s->n_images)
            return NULL; /* caller bug: an id that does not resolve */
    }
    char fallback[256];
    if ((!text || !*text) && n_images > 0) {
        fallback_text(s, image_ids, n_images, fallback, sizeof(fallback));
        text = fallback;
    }
    size_t *ids = NULL;
    if (n_images > 0) {
        ids = malloc(n_images * sizeof(*ids));
        if (!ids)
            return NULL;
        memcpy(ids, image_ids, n_images * sizeof(*ids));
    }
    NmSessionMessage *m = push_slot(s);
    if (!m) {
        free(ids);
        return NULL;
    }
    m->role = NM_ROLE_USER;
    m->content = dup_or_null(text);
    m->images = ids;
    m->n_images = n_images;
    return m;
}

const NmSessionMessage *nm_session_append_assistant_images(
    NmSession *s, const char *reasoning, const char *echo_json,
    const char *echo_provider, const char *echo_model, const char *content,
    const char *tool_calls_json, const size_t *image_ids, size_t n_images)
{
    if (!s)
        return NULL;
    for (size_t i = 0; i < n_images; i++) {
        if (image_ids[i] >= s->n_images)
            return NULL; /* caller bug: an id that does not resolve */
    }
    size_t *ids = NULL;
    if (n_images > 0) {
        ids = malloc(n_images * sizeof(*ids));
        if (!ids)
            return NULL;
        memcpy(ids, image_ids, n_images * sizeof(*ids));
    }
    /* The wire shape is frozen at append: content stays a plain string
     * ("" when the round streamed no text — the probed replay shape,
     * OPENROUTER-API.md §5.1) and the images ride the message-level
     * array the composer emits for an assistant message. */
    NmSessionMessage *m = append_assistant(s, reasoning, echo_json,
                                           echo_provider, echo_model,
                                           content ? content : "",
                                           tool_calls_json, ids, n_images);
    if (!m)
        free(ids);
    return m;
}

const NmSessionMessage *nm_session_get(const NmSession *s, size_t i)
{
    return (s && i < s->n) ? &s->msgs[i] : NULL;
}

size_t nm_session_len(const NmSession *s) { return s ? s->n : 0; }

/* ---------------------------------------------------------------- */
/* Persistence (markdown session with a metadata header)            */
/* ---------------------------------------------------------------- */

static const char *role_tag(NmRole r)
{
    switch (r) {
    case NM_ROLE_SYSTEM:
        return "system";
    case NM_ROLE_USER:
        return "user";
    case NM_ROLE_ASSISTANT:
        return "assistant";
    case NM_ROLE_TOOL:
        return "tool";
    }
    return "?";
}

/* The save is BOTH a session and a markdown document, and the two
 * jobs only coexist if the document's structure is the session's,
 * never the content's. Which body is markdown is a question about its
 * PRODUCER, not about how it looks:
 *
 *   - `user` and `assistant` bodies are prose — a person typed it or a
 *     model wrote it, and both mean markdown — so they are emitted
 *     live and render as the speaker's own markdown. That includes the
 *     round's REASONING trace: a model's CoT is markdown from the same
 *     producer (the transcript renders it as markdown too, dimmed —
 *     markdown.h gives every stream its own classifier, so a trace's
 *     fence state and the answer's never mix).
 *   - the `system` prompt and every `tool` result are bytes we
 *     assembled (`<env>`, `<project_context>`) or relayed verbatim (a
 *     file's contents, a diff, a command's output). They are not
 *     markdown, and emitting them live hands the document to them: a
 *     `#` joins the outline, a diff's `- `/`+ ` lines become bullets,
 *     an unbalanced ``` swallows everything after it, and a `<env>`
 *     opens an HTML block that ends at the next blank line, releasing
 *     the markdown inside it. So they ride a fenced block — opaque,
 *     byte-exact, and still one screen of markdown.
 *
 * The fence is length-adaptive (a body can only close a fence as long
 * as its own longest backtick run), which is what makes the block
 * opaque without escaping a single byte of the session.
 *
 * THE FILE IS ALSO A SESSION THAT READS BACK, and that is the other
 * half of the design. Prose bodies cannot be fenced — a trace rendered
 * as a code block is not a trace — so they carry the other unforgeable
 * device instead: a DECLARED BYTE COUNT, in the `<!-- meta: ... -->`
 * line that follows every heading. A body is arbitrary bytes, so no
 * delimiter it can contain (`## user`, `### content`, `-->`, an
 * unbalanced fence) may decide the structure; with the count, a reader
 * consumes an exact number of bytes and never scans inside a body. The
 * `### reasoning` / `### content` labels are for the READER alone: what
 * tells a human where the trace ended and the answer began. The
 * machine facts the meta line carries are in meta_json() below, and the
 * NULL/empty distinctions a request cannot see in the first place are
 * in message_part().
 *
 * THAT GUARANTEE IS ABOUT BODIES, AND ONLY BODIES. The heading line
 * (`## tool (name) id=…`) is the format's one uncounted channel: its
 * tool name and call id are WIRE strings, and a `\n` in one would split
 * the heading and put a `<!-- meta: … -->` line exactly where a reader
 * looks for the real one — the writer's own device turned against the
 * writer, invisible in a rendered document. So the heading escapes
 * control bytes to visible `\xNN` (heading_field below). Nothing is
 * lost: the truth is in meta, the heading is display-only, and the
 * escape is a pure function of the same fields, so a re-save derives
 * the same bytes. The reader's half of the rule: the meta comment is
 * the FIRST line after the heading LF (anything between them is a
 * structural error), and the tool facts come from meta, never here. */

static size_t fence_len(const char *body)
{
    size_t best = 0;
    size_t run = 0;
    for (const char *p = body ? body : ""; *p; p++) {
        run = (*p == '`') ? run + 1 : 0;
        if (run > best)
            best = run;
    }
    return best < 3 ? 3 : best + 1;
}

/* One fenced block, opening fence on the line the caller left us on,
 * closing fence ending the last line (no blank line either side). */
static void fenced_write(FILE *f, const char *body)
{
    const char *text = body ? body : "";
    size_t n = fence_len(text);
    for (size_t i = 0; i < n; i++)
        fputc('`', f);
    /* Info string `text`: honest, and highlighting that guesses a
     * language would lie about a diff or a file dump. */
    fputs("text\n", f);
    fputs(text, f);
    if (*text && text[strlen(text) - 1] != '\n')
        fputc('\n', f);
    for (size_t i = 0; i < n; i++)
        fputc('`', f);
    fputc('\n', f);
}

/* A comment ends at the first `-->`, and this JSON holds tool
 * arguments — an edit whose new text contains `-->` would end the
 * comment early and spill its arguments into the document as prose.
 * JSON has no structural `>`, so `--\u003e` is the same value: the
 * escape keeps the metadata inert and the JSON valid. */
static void comment_write(FILE *f, const char *json)
{
    for (const char *p = json; p && *p; p++) {
        if (p[0] == '-' && p[1] == '-' && p[2] == '>') {
            fputs("--\\u003e", f);
            p += 2;
        } else {
            fputc(*p, f);
        }
    }
}

/* The reasoning echo's save line payload:
 * {"provider":"…","model":"…","echo":{…}}.
 * One comment line per message holding all three facts, in place of the old
 * reasoning_details line. Returns a malloc'd JSON string, NULL on OOM. */
static char *echo_comment_json(const NmSessionMessage *m)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    nm_json_set(o, "provider",
                nm_json_new_string(m->echo_provider ? m->echo_provider : ""));
    nm_json_set(o, "model",
                nm_json_new_string(m->echo_model ? m->echo_model : ""));
    nm_json_set(o, "echo",
                nm_json_new_raw(m->echo_json, strlen(m->echo_json)));
    char *js = nm_json_dump(o);
    nm_json_free(o);
    return js;
}

/* The parts a message writes, in SPEECH order: the round's trace, then
 * the answer (reasoning streams first — the transcript's own commit
 * order). ONE source of truth: the meta line's counts and the bodies
 * themselves both come from here, so they cannot drift.
 *
 * A part exists iff its body is non-empty. NULL and "" are the same
 * bytes in a request — the client serializes content with
 * nm_json_new_string(NULL) → "" and skips empty tool ids/calls with an
 * `&& *s` test — so the save records what a request can see and never a
 * distinction it cannot use (which is why no part ever has a count of
 * zero). */
static int message_part(const NmSessionMessage *m, int idx, const char **name,
                        const char **body)
{
    if (idx == 0 && m->reasoning && *m->reasoning) {
        *name = "reasoning";
        *body = m->reasoning;
        return 1;
    }
    if (idx == 1 && m->content && *m->content) {
        *name = "content";
        *body = m->content;
        return 1;
    }
    return 0;
}

/* The machine half of one message, as JSON: its role, the tool facts
 * (a heading cannot carry them safely — a tool name holding `)` would
 * make it ambiguous), the ordered parts with their exact byte counts,
 * and the images the message carried. The images are DECLARED, never
 * carried: a data URL is megabytes, and a load that silently dropped
 * the parts would rebuild a request prefix the chat never had. Built
 * with the JSON writer, escaped by comment_write like tool_calls, so no
 * payload can end the comment early. Returns a malloc'd string, NULL on
 * OOM (the caller turns that into a failed save, never a file with no
 * meta). */
static char *meta_json(const NmSession *s, const NmSessionMessage *m)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    nm_json_set(o, "role", nm_json_new_string(role_tag(m->role)));
    if (m->tool_name && *m->tool_name)
        nm_json_set(o, "tool_name", nm_json_new_string(m->tool_name));
    if (m->tool_call_id && *m->tool_call_id)
        nm_json_set(o, "tool_call_id", nm_json_new_string(m->tool_call_id));
    NmJson *parts = nm_json_new_array();
    for (int k = 0; k < 2; k++) {
        const char *name, *body;
        if (!message_part(m, k, &name, &body))
            continue;
        NmJson *pair = nm_json_new_array();
        nm_json_push(pair, nm_json_new_string(name));
        nm_json_push(pair, nm_json_new_number((double)strlen(body)));
        nm_json_push(parts, pair);
    }
    nm_json_set(o, "parts", parts);
    if (m->n_images) {
        /* The alts, in the order the message holds them: enough for a
         * reader to see what the chat had, and enough for a loader to
         * refuse the file rather than load a different session. */
        NmJson *imgs = nm_json_new_array();
        for (size_t k = 0; k < m->n_images; k++) {
            const NmImage *img = nm_session_image(s, m->images[k]);
            if (img)
                nm_json_push(imgs, nm_json_new_string(img->alt));
        }
        nm_json_set(o, "images", imgs);
    }
    char *js = nm_json_dump(o);
    nm_json_free(o);
    return js;
}

/* One body of a message: the optional label line, then the bytes.
 * The label is the READER's marker — a loader uses meta's counts,
 * because a body may contain a line that looks exactly like this one.
 * The body goes out verbatim, and one LF follows it only when it does
 * not already end with one, so the count is what tells the body's own
 * trailing newline from the syntactic one. Relayed roles ride the
 * fence (see the producer note above). */
static void part_write(FILE *f, const char *label, NmRole role,
                       const char *body)
{
    if (!body || !*body)
        return; /* a part exists iff it has bytes */
    if (label)
        fprintf(f, "\n### %s\n\n", label);
    else
        fputc('\n', f);
    if (role == NM_ROLE_SYSTEM || role == NM_ROLE_TOOL) {
        fenced_write(f, body);
        return;
    }
    fputs(body, f);
    if (body[strlen(body) - 1] != '\n')
        fputc('\n', f);
}

/* One heading field — a tool name or a call id — with control bytes
 * escaped to visible `\xNN`. The heading is the file's ONE uncounted
 * line (see the producer note above): every other channel is defended
 * by a count or by the `--\u003e` escape, and this one was printed raw,
 * so a `\n` in a wire string split it and fabricated a line a reader
 * takes as the message's own. Escaping costs no fidelity — the truth is
 * in meta and the heading is display-only — and it is deterministic, so
 * the round trip stays byte-identical. `\` is deliberately NOT escaped:
 * the heading is a display, not a channel, and a Windows path in an id
 * is commoner than a name spelling out `\x0a`. */
static void heading_field(FILE *f, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f)
            fprintf(f, "\\x%02x", *p);
        else
            fputc(*p, f);
    }
}

int nm_session_save(const NmSession *s, const char *path)
{
    if (!s || !path)
        return -1;
    /* BINARY on purpose: the file is an artifact (diffed, shared,
     * re-read by a test), so it is LF on every platform — text mode would
     * translate every newline to CRLF on Windows and make the same save
     * two different files. */
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fprintf(f, "<!-- nevermore session: %zu messages -->\n", s->n);
    /* The body rule above is format 2 (format 1 emitted every body raw);
     * 3 added the per-message meta line and the trace's labelled
     * passage; 4 replaces the reasoning_details comment with the
     * reasoning_echo comment (provider, model and wire-built echo).
     * Every body's bytes are counted in meta so that reading it back needs no
     * delimiter at all. */
    fputs("<!-- nevermore session-format: 4 -->\n", f);
    for (size_t i = 0; i < s->n; i++) {
        const NmSessionMessage *m = &s->msgs[i];
        fprintf(f, "\n## %s", role_tag(m->role));
        if (m->tool_name) {
            fputs(" (", f);
            heading_field(f, m->tool_name);
            fputc(')', f);
        }
        if (m->tool_call_id) {
            fputs(" id=", f);
            heading_field(f, m->tool_call_id);
        }
        fputc('\n', f);
        char *meta = meta_json(s, m);
        if (!meta) {
            /* A message without its meta is a lie about its own
             * structure: no file at all beats a file that cannot be
             * read back. */
            fclose(f);
            remove(path);
            return -1;
        }
        fputs("<!-- meta: ", f);
        comment_write(f, meta);
        fputs(" -->\n", f);
        free(meta);
        /* A message carrying a trace labels EVERY part — that is what
         * tells a reader where the trace ended and the answer began.
         * Without a trace the section keeps format 2's shape: one
         * unlabelled body. */
        int labeled = m->reasoning && *m->reasoning;
        for (int k = 0; k < 2; k++) {
            const char *name, *body;
            if (!message_part(m, k, &name, &body))
                continue;
            part_write(f, labeled ? name : NULL, m->role, body);
        }
        if (m->tool_calls_json && *m->tool_calls_json) {
            fputs("\n<!-- tool_calls: ", f);
            comment_write(f, m->tool_calls_json);
            fputs(" -->\n", f);
        }
        /* The reasoning echo: one comment line holding the provider and
         * model the round was requested with and the wire-built echo object, the
         * sibling of tool_calls. Relayed wire bytes ride a comment
         * (no meta change, no body count). */
        if (m->echo_json && *m->echo_json) {
            char *wrap = echo_comment_json(m);
            if (!wrap) {
                fclose(f);
                remove(path);
                return -1;
            }
            fputs("\n<!-- reasoning_echo: ", f);
            comment_write(f, wrap);
            fputs(" -->\n", f);
            free(wrap);
        }
    }
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------------- */
/* The load (the save's reader half)                                 */
/* ---------------------------------------------------------------- */

/* The loadable-session contract. The save is the session, and the
 * loader rebuilds it through the same append doors that built the
 * original, so a loaded chat's request prefix is the saved chat's own
 * (the provider's cache key) and a re-save is byte-identical. Three
 * rules make that true, and each one is enforced below:
 *
 *   1. No delimiter a BODY can contain may decide the structure. The
 *      meta line's DECLARED COUNTS are the structure: a body is
 *      consumed by its count, never scanned, so a body holding `## `,
 *      `### content`, a meta line or an unbalanced fence is inert
 *      bytes. The `--\u003e` escape and the heading's `\xNN` escape
 *      are the writer's devices for the two UNCOUNTED channels (the
 *      comment lines and the heading), and the reader holds the
 *      writer to them: the meta comment is the FIRST line after the
 *      heading LF, and the tool facts come from meta, never the
 *      display-only heading.
 *   2. The loader refuses rather than degrades. Any mismatch — a
 *      wrong label, a short body, a fence that does not close, bytes
 *      past the declared message count, a role or part shape the
 *      append doors never produce — fails the WHOLE load, and the
 *      refusal names its class in the attach family's register.
 *   3. The build mapping is the writer's own inverse. Message 0 is
 *      the system prompt (nm_session_set_system, "" when the section
 *      carries no part, so an empty prompt round trips); a tool
 *      message goes through nm_session_append_tool_result with its
 *      facts from meta; an assistant with tool_calls through
 *      nm_session_append_tool_call, else nm_session_append_reasoning.
 *      NULL and "" are the same bytes in a request, so the mapping
 *      never needs to care which one the original had — the save
 *      records only what a request can see, and the re-save agrees.
 *
 * Images are the one thing the file DECLARES instead of carries (a
 * data URL is megabytes), so a message declaring them is refused
 * whole-file: a load that dropped the parts would rebuild a session
 * whose request prefix differs from the chat that was saved. */

/* The reader's refusal slot: one vocabulary word, set at the moment
 * of refusal, never a byte offset — the file is a document a person
 * can open, and the reason says why it is not a session. */
static void load_reason(char *reason, size_t cap, const char *msg)
{
    if (reason && cap)
        snprintf(reason, cap, "%s", msg);
}

/* The reader state: the whole file in memory (read once, BINARY) and
 * a cursor into it, plus the caller's refusal slot. */
typedef struct
{
    const char *p, *end;
    char *reason;
    size_t reason_cap;
} Rd;

static void rd_refuse(Rd *r, const char *msg)
{
    load_reason(r->reason, r->reason_cap, msg);
}

/* One parsed message: exactly the fields the append doors take. Every
 * field is heap-owned by the struct; a refusal frees them all, so a
 * half-built message never reaches the session. */
typedef struct
{
    NmRole role;
    char *tool_name;
    char *tool_call_id;
    char *reasoning;
    char *content;
    char *tool_calls;
    char *echo_json;
    char *echo_provider;
    char *echo_model;
} RdMsg;

static void rd_msg_free(RdMsg *m)
{
    free(m->tool_name);
    free(m->tool_call_id);
    free(m->reasoning);
    free(m->content);
    free(m->tool_calls);
    free(m->echo_json);
    free(m->echo_provider);
    free(m->echo_model);
    memset(m, 0, sizeof(*m));
}

/* Does the cursor sit on this literal? (A peek: nothing is consumed.) */
static int rd_at(const Rd *r, const char *lit)
{
    size_t n = strlen(lit);
    return (size_t)(r->end - r->p) >= n && memcmp(r->p, lit, n) == 0;
}

/* Consume a literal. A file that ends INSIDE the literal was cut (the
 * bytes present are its true prefix): "truncated". Bytes that differ
 * are the caller's `wrong`. */
static int rd_lit(Rd *r, const char *lit, const char *wrong)
{
    size_t n = strlen(lit);
    size_t left = (size_t)(r->end - r->p);
    if (left < n) {
        rd_refuse(r, memcmp(r->p, lit, left) == 0 ? "truncated" : wrong);
        return -1;
    }
    if (memcmp(r->p, lit, n) != 0) {
        rd_refuse(r, wrong);
        return -1;
    }
    r->p += n;
    return 0;
}

/* One line, without its LF. Every structural line the save writes ends
 * with one, so a line the file ends inside was cut, not forged. */
static int rd_line(Rd *r, const char **line, size_t *len)
{
    const char *nl = memchr(r->p, '\n', (size_t)(r->end - r->p));
    if (!nl) {
        rd_refuse(r, "truncated");
        return -1;
    }
    *line = r->p;
    *len = (size_t)(nl - r->p);
    r->p = nl + 1;
    return 0;
}

/* One `<!-- <name>: <json> -->` comment line — the caller has already
 * consumed the introducing literal, so the cursor sits on the JSON.
 * The writer escapes every `-->` inside a payload as `--\u003e`, so
 * the FIRST terminator is the comment's own: a payload cannot end it
 * early. Returns the parsed value; the caller frees it. */
static NmJson *rd_comment(Rd *r)
{
    const char *term = NULL;
    for (const char *q = r->p; q + 4 <= r->end; q++) {
        if (memcmp(q, " -->", 4) == 0) {
            term = q;
            break;
        }
    }
    if (!term) {
        rd_refuse(r, "truncated");
        return NULL;
    }
    const char *jerr = NULL;
    NmJson *j = nm_json_parse(r->p, (size_t)(term - r->p), &jerr);
    if (!j) {
        rd_refuse(r, "malformed structure");
        return NULL;
    }
    r->p = term + 4;
    if (rd_lit(r, "\n", "malformed structure") != 0) {
        nm_json_free(j);
        return NULL;
    }
    return j;
}

/* One part's introduction: the single LF that opens it, then — for a
 * traced message — the label line and its blank. The label is the
 * READER's marker, so the loader verifies it names the part meta
 * declared; a body containing a line that looks like one is inside
 * the counted bytes and is never read as an introduction. */
static int rd_part_intro(Rd *r, int labeled, const char *name)
{
    if (labeled) {
        if (rd_lit(r, "\n### ", "malformed structure") != 0)
            return -1;
        const char *line;
        size_t len;
        if (rd_line(r, &line, &len) != 0)
            return -1;
        if (len != strlen(name) || memcmp(line, name, len) != 0) {
            rd_refuse(r, "malformed structure");
            return -1;
        }
        return rd_lit(r, "\n", "malformed structure");
    }
    return rd_lit(r, "\n", "malformed structure");
}

/* One body, taken by its DECLARED COUNT — the whole loadability claim.
 * A relayed body rides a fence, and the fence is the writer's own
 * property, checked here: a run of ticks with the `text` info string,
 * closed by a run of the same length, so a body carrying backticks
 * still reads back and no body can close its own block early. */
static char *rd_body(Rd *r, int fenced, size_t count)
{
    size_t ticks = 0;
    if (fenced) {
        while (r->p + ticks < r->end && r->p[ticks] == '`')
            ticks++;
        if (ticks < 3) {
            rd_refuse(r, r->p + ticks == r->end ? "truncated"
                                                : "malformed structure");
            return NULL;
        }
        r->p += ticks;
        if (rd_lit(r, "text\n", "malformed structure") != 0)
            return NULL;
    }
    if ((size_t)(r->end - r->p) < count) {
        rd_refuse(r, "truncated");
        return NULL;
    }
    char *body = malloc(count + 1);
    if (!body) {
        rd_refuse(r, "no memory");
        return NULL;
    }
    memcpy(body, r->p, count);
    body[count] = '\0';
    r->p += count;
    /* The writer adds one LF when the body does not end with one; the
     * count is what tells the body's own trailing newline from the
     * syntactic one. */
    if (body[count - 1] != '\n' &&
        rd_lit(r, "\n", "malformed structure") != 0) {
        free(body);
        return NULL;
    }
    if (fenced) {
        for (size_t k = 0; k < ticks; k++) {
            if ((size_t)(r->end - r->p) <= k) {
                rd_refuse(r, "truncated");
                free(body);
                return NULL;
            }
            if (r->p[k] != '`') {
                rd_refuse(r, "malformed structure");
                free(body);
                return NULL;
            }
        }
        r->p += ticks;
        if (rd_lit(r, "\n", "malformed structure") != 0) {
            free(body);
            return NULL;
        }
    }
    return body;
}

/* One message: the heading (consumed whole — display only, its tool
 * facts never read), the meta comment (the FIRST line after the
 * heading LF: anything between the two is a structural error, which
 * is what the heading's escape makes enforceable), the parts by
 * count, then the optional relayed-JSON comments in the writer's
 * order. On refusal the message's own fields are freed here; on
 * success the caller owns them and frees them once the append doors
 * have copied what they need. */
static int rd_message(Rd *r, size_t idx, RdMsg *m)
{
    NmJson *meta = NULL;
    int rc = -1;
    memset(m, 0, sizeof(*m));
    const char *line;
    size_t len;

    if (rd_lit(r, "\n## ", "malformed structure") != 0)
        return -1;
    if (rd_line(r, &line, &len) != 0)
        return -1;
    if (rd_lit(r, "<!-- meta: ", "malformed structure") != 0)
        return -1;
    meta = rd_comment(r);
    if (!meta)
        return -1;
    if (nm_json_type(meta) != NM_JSON_OBJECT) {
        rd_refuse(r, "malformed structure");
        goto fail;
    }

    /* A message declaring images is refused: the bytes are not in the
     * file (a data URL is megabytes, and the save is an inspection
     * surface), so a load that dropped them would rebuild a session
     * whose request prefix differs from the chat that was saved. */
    if (nm_json_get(meta, "images") != NULL) {
        rd_refuse(r, "declares images");
        goto fail;
    }

    NmJson *jrole = nm_json_get(meta, "role");
    NmJson *jparts = nm_json_get(meta, "parts");
    const char *role = nm_json_str(jrole);
    if (!role || !jparts || nm_json_type(jparts) != NM_JSON_ARRAY) {
        rd_refuse(r, "malformed structure");
        goto fail;
    }
    NmRole rrole;
    if (strcmp(role, "system") == 0)
        rrole = NM_ROLE_SYSTEM;
    else if (strcmp(role, "user") == 0)
        rrole = NM_ROLE_USER;
    else if (strcmp(role, "assistant") == 0)
        rrole = NM_ROLE_ASSISTANT;
    else if (strcmp(role, "tool") == 0)
        rrole = NM_ROLE_TOOL;
    else {
        rd_refuse(r, "malformed structure");
        goto fail;
    }
    /* Message 0 is the system prompt by contract (the one door is
     * nm_session_set_system), so a system section anywhere else has
     * no build mapping. */
    if (rrole == NM_ROLE_SYSTEM && idx != 0) {
        rd_refuse(r, "malformed structure");
        goto fail;
    }
    /* The tool facts are the TOOL role's (the writer takes them from
     * a tool message alone); on any other role they are a shape the
     * build mapping cannot carry. */
    NmJson *jtn = nm_json_get(meta, "tool_name");
    NmJson *jti = nm_json_get(meta, "tool_call_id");
    const char *tn = jtn ? nm_json_str(jtn) : NULL;
    const char *ti = jti ? nm_json_str(jti) : NULL;
    if ((jtn && !tn) || (jti && !ti) ||
        ((jtn || jti) && rrole != NM_ROLE_TOOL)) {
        rd_refuse(r, "malformed structure");
        goto fail;
    }

    /* Every pair first: [name, count], a positive whole count the
     * file can hold, a name the writer can spell. A zero-count part
     * is a lie (a part exists iff it has bytes). */
    size_t nparts = nm_json_len(jparts);
    for (size_t k = 0; k < nparts; k++) {
        NmJson *pair = nm_json_at(jparts, k);
        NmJson *jname = pair ? nm_json_at(pair, 0) : NULL;
        NmJson *jcount = pair ? nm_json_at(pair, 1) : NULL;
        if (!pair || nm_json_type(pair) != NM_JSON_ARRAY ||
            nm_json_len(pair) != 2 || !jname ||
            nm_json_type(jname) != NM_JSON_STRING || !jcount ||
            nm_json_type(jcount) != NM_JSON_NUMBER) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        const char *name = nm_json_str(jname);
        if (strcmp(name, "reasoning") != 0 &&
            strcmp(name, "content") != 0) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        double dcount = nm_json_num(jcount);
        if (dcount < 1.0) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        if (dcount > (double)(size_t)(r->end - r->p)) {
            rd_refuse(r, "truncated");
            goto fail;
        }
        if (dcount != (double)(size_t)dcount) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
    }

    /* The labeled equivalence: a message carrying a trace labels
     * every part and its trace part comes FIRST, and the converse
     * holds too — a `reasoning` part is always labeled — so either
     * side alone is a shape the writer never made (and a body the
     * re-save would write differently, which is what refuses it).
     * Around it, the writer's own per-role shapes: system, user and
     * tool sections are never labeled and carry at most one body. */
    int labeled = 0;
    if (nparts > 0) {
        labeled = rd_at(r, "\n### ");
        const char *name0 =
            nm_json_str(nm_json_at(nm_json_at(jparts, 0), 0));
        int trace_first = strcmp(name0, "reasoning") == 0;
        if (labeled != trace_first ||
            (rrole != NM_ROLE_ASSISTANT && labeled) ||
            (rrole != NM_ROLE_ASSISTANT && nparts > 1) ||
            (labeled && nparts > 2) || (!labeled && nparts > 1)) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        if (labeled && nparts == 2) {
            const char *name1 =
                nm_json_str(nm_json_at(nm_json_at(jparts, 1), 0));
            if (strcmp(name1, "content") != 0) {
                rd_refuse(r, "malformed structure");
                goto fail;
            }
        }
    }

    /* The bodies, in speech order (the meta's order is the file's). */
    int fenced = (rrole == NM_ROLE_SYSTEM || rrole == NM_ROLE_TOOL);
    for (size_t k = 0; k < nparts; k++) {
        NmJson *pair = nm_json_at(jparts, k);
        const char *name = nm_json_str(nm_json_at(pair, 0));
        size_t count = (size_t)nm_json_num(nm_json_at(pair, 1));
        if (rd_part_intro(r, labeled, name) != 0)
            goto fail;
        char *body = rd_body(r, fenced, count);
        if (!body)
            goto fail;
        if (strcmp(name, "reasoning") == 0)
            m->reasoning = body;
        else
            m->content = body;
    }

    /* The relayed wire JSON, in the writer's order, each at most once.
     * Both are the assistant's alone; anywhere else they are a shape
     * the doors cannot carry. */
    if (rd_at(r, "\n<!-- tool_calls: ")) {
        if (rrole != NM_ROLE_ASSISTANT) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        if (rd_lit(r, "\n<!-- tool_calls: ", "malformed structure") != 0)
            goto fail;
        NmJson *tc = rd_comment(r);
        if (!tc)
            goto fail;
        m->tool_calls = nm_json_dump(tc);
        nm_json_free(tc);
        if (!m->tool_calls) {
            rd_refuse(r, "no memory");
            goto fail;
        }
    }
    if (rd_at(r, "\n<!-- reasoning_echo: ")) {
        if (rrole != NM_ROLE_ASSISTANT) {
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        if (rd_lit(r, "\n<!-- reasoning_echo: ", "malformed structure") !=
            0)
            goto fail;
        NmJson *re = rd_comment(r);
        if (!re)
            goto fail;
        NmJson *jmodel = nm_json_get(re, "model");
        NmJson *jecho = nm_json_get(re, "echo");
        const char *provider = nm_json_str(nm_json_get(re, "provider"));
        const char *model = nm_json_str(jmodel);
        if (!provider || !model || !jecho ||
            nm_json_type(jecho) != NM_JSON_OBJECT) {
            nm_json_free(re);
            rd_refuse(r, "malformed structure");
            goto fail;
        }
        m->echo_provider = strdup(provider);
        m->echo_model = strdup(model);
        m->echo_json = nm_json_dump(jecho);
        nm_json_free(re);
        if (!m->echo_provider || !m->echo_model || !m->echo_json) {
            rd_refuse(r, "no memory");
            goto fail;
        }
    }
    /* An assistant section carrying content AND tool_calls is the one
     * shape only the images flavor produces (the round's images ride
     * the message-level array beside the calls), and images are
     * refused — the mapping (nm_session_append_tool_call, which
     * carries no content) would drop the content and the re-save
     * would differ. */
    if (m->content && m->tool_calls) {
        rd_refuse(r, "malformed structure");
        goto fail;
    }

    m->role = rrole;
    if (tn) {
        m->tool_name = strdup(tn);
        if (!m->tool_name) {
            rd_refuse(r, "no memory");
            goto fail;
        }
    }
    if (ti) {
        m->tool_call_id = strdup(ti);
        if (!m->tool_call_id) {
            rd_refuse(r, "no memory");
            goto fail;
        }
    }
    rc = 0;
out:
    nm_json_free(meta);
    return rc;
fail:
    rd_msg_free(m);
    goto out;
}

NmSession *nm_session_load(const char *path, char *reason, size_t reason_cap)
{
    load_reason(reason, reason_cap, "");
    if (!path || !*path) {
        load_reason(reason, reason_cap, "unreadable");
        return NULL;
    }
    /* BINARY, the whole file at once: the save writes LF on purpose,
     * and a reader that streamed would have to reconcile partial
     * reads with counts that span them. One read, one buffer, one
     * cursor — a refusal is a fact about the bytes, not about I/O. */
    FILE *f = fopen(path, "rb");
    if (!f) {
        load_reason(reason, reason_cap, "unreadable");
        return NULL;
    }
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 4096;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(f);
                load_reason(reason, reason_cap, "no memory");
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len, f);
        if (n == 0)
            break;
        len += n;
    }
    int io_bad = ferror(f);
    fclose(f);
    if (io_bad) {
        free(buf);
        load_reason(reason, reason_cap, "unreadable");
        return NULL;
    }
    if (len == 0) {
        free(buf);
        load_reason(reason, reason_cap, "empty file");
        return NULL;
    }
    /* strtol reads through the buffer, so terminate it; the read loop
     * leaves room (it only fread's into space it has). */
    buf[len] = '\0';

    Rd r = { buf, buf + len, reason, reason_cap };
    NmSession *s = nm_session_new(NULL);
    if (!s) {
        free(buf);
        load_reason(reason, reason_cap, "no memory");
        return NULL;
    }

    /* The header: the file's own declaration. */
    if (rd_lit(&r, "<!-- nevermore session: ",
               "not a nevermore session") != 0)
        goto fail;
    if (r.p == r.end || *r.p < '0' || *r.p > '9') {
        rd_refuse(&r, "not a nevermore session");
        goto fail;
    }
    char *endp = NULL;
    long count = strtol(r.p, &endp, 10);
    r.p = endp;
    if (rd_lit(&r, " messages -->\n", "not a nevermore session") != 0)
        goto fail;
    /* The format line is the one version channel. A file whose second
     * line is not the format comment is a format this loader does not
     * speak — format 2 carried no meta at all. */
    if (rd_lit(&r, "<!-- nevermore session-format: ",
               "unknown format") != 0)
        goto fail;
    if (r.p == r.end || *r.p < '0' || *r.p > '9') {
        rd_refuse(&r, "unknown format");
        goto fail;
    }
    {
        char *fend = NULL;
        long fmt = strtol(r.p, &fend, 10);
        r.p = fend;
        if (fmt != 4) {
            rd_refuse(&r, "unknown format");
            goto fail;
        }
    }
    if (rd_lit(&r, " -->\n", "unknown format") != 0)
        goto fail;

    /* The messages, by the header's count. The loop's two ends are the
     * two count refusals: bytes past the declared count are structure
     * the file did not declare, and an EOF before it is a cut. */
    {
        size_t idx = 0;
        for (;;) {
            if (r.p == r.end)
                break;
            if ((long)idx == count) {
                rd_refuse(&r, "malformed structure");
                goto fail;
            }
            RdMsg m;
            if (rd_message(&r, idx, &m) != 0)
                goto fail;
            /* The build mapping (rule 3 above): the append doors
             * themselves, so the loaded session is one the doors
             * could have built. */
            int ok;
            if (m.role == NM_ROLE_SYSTEM)
                ok = nm_session_set_system(
                         s, m.content ? m.content : "") == 0;
            else if (m.role == NM_ROLE_TOOL)
                ok = nm_session_append_tool_result(s, m.tool_call_id,
                                                   m.tool_name,
                                                   m.content) != NULL;
            else if (m.role == NM_ROLE_ASSISTANT && m.tool_calls)
                ok = nm_session_append_tool_call(s, m.tool_calls,
                                                 m.reasoning, m.echo_json,
                                                 m.echo_provider,
                                                 m.echo_model) != NULL;
            else if (m.role == NM_ROLE_ASSISTANT)
                ok = nm_session_append_reasoning(s, m.reasoning, m.echo_json,
                                                 m.echo_provider,
                                                 m.echo_model,
                                                 m.content) != NULL;
            else
                ok = nm_session_append(s, NM_ROLE_USER, m.content) !=
                     NULL;
            rd_msg_free(&m);
            if (!ok) {
                rd_refuse(&r, "no memory");
                goto fail;
            }
            idx++;
        }
        if ((long)idx != count) {
            rd_refuse(&r, "truncated");
            goto fail;
        }
    }
    free(buf);
    return s;
fail:
    free(buf);
    nm_session_free(s); /* never a half-built session */
    return NULL;
}
