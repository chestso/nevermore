/* tool_protocol.c - see tool_protocol.h */

#include "tool_protocol.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

static void put_u32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static uint32_t get_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int nm_tool_request_build(const char *name, const char *args, const char *ctx,
                          unsigned char **out, size_t *out_len)
{
    if (out)
        *out = NULL;
    if (out_len)
        *out_len = 0;
    if (!name || !args || !out || !out_len)
        return -1;
    if (!ctx)
        ctx = "";
    size_t nlen = strlen(name);
    size_t alen = strlen(args);
    size_t clen = strlen(ctx);
    if (nlen == 0 || nlen > NM_TOOL_NAME_MAX || alen > NM_TOOL_ARGS_MAX ||
        clen > NM_TOOL_CTX_MAX)
        return -1;
    if (nlen > UINT32_MAX || alen > UINT32_MAX || clen > UINT32_MAX)
        return -1;

    size_t total = 20 + nlen + alen + clen;
    unsigned char *buf = malloc(total);
    if (!buf)
        return -1;
    memcpy(buf, "NMT1", 4);
    put_u32(buf + 4, NM_TOOL_PROTO_VERSION);
    put_u32(buf + 8, (uint32_t)nlen);
    put_u32(buf + 12, (uint32_t)alen);
    put_u32(buf + 16, (uint32_t)clen);
    memcpy(buf + 20, name, nlen);
    memcpy(buf + 20 + nlen, args, alen);
    memcpy(buf + 20 + nlen + alen, ctx, clen);
    *out = buf;
    *out_len = 20 + nlen + alen + clen;
    return 0;
}

void nm_tool_request_free(NmToolRequest *req)
{
    if (!req)
        return;
    free(req->name);
    free(req->args);
    free(req->ctx);
    req->name = req->args = req->ctx = NULL;
}

int nm_tool_request_parse(const unsigned char *buf, size_t len,
                          NmToolRequest *req)
{
    if (req)
        memset(req, 0, sizeof(*req));
    if (!buf || !req || len < 20)
        return -1;
    if (memcmp(buf, "NMT1", 4) != 0)
        return -1;
    if (get_u32(buf + 4) != NM_TOOL_PROTO_VERSION)
        return -1;
    uint32_t nlen = get_u32(buf + 8);
    uint32_t alen = get_u32(buf + 12);
    uint32_t clen = get_u32(buf + 16);
    if (nlen == 0 || nlen > NM_TOOL_NAME_MAX || alen > NM_TOOL_ARGS_MAX ||
        clen > NM_TOOL_CTX_MAX)
        return -1;
    size_t need = 20 + (size_t)nlen + (size_t)alen + (size_t)clen;
    if (len != need)
        return -1;
    const unsigned char *p = buf + 20;
    char *name = malloc((size_t)nlen + 1);
    char *args = malloc((size_t)alen + 1);
    char *ctx = malloc((size_t)clen + 1);
    if (!name || !args || !ctx) {
        free(name);
        free(args);
        free(ctx);
        return -1;
    }
    memcpy(name, p, nlen);
    name[nlen] = '\0';
    memcpy(args, p + nlen, alen);
    args[alen] = '\0';
    memcpy(ctx, p + nlen + alen, clen);
    ctx[clen] = '\0';
    req->name = name;
    req->args = args;
    req->ctx = ctx;
    return 0;
}

int nm_tool_frame_write(FILE *out, unsigned type, const void *payload,
                        size_t len)
{
    if (!out || len > NM_TOOL_FRAME_MAX)
        return -1;
    unsigned char hdr[5];
    hdr[0] = (unsigned char)type;
    put_u32(hdr + 1, (uint32_t)len);
    if (fwrite(hdr, 1, sizeof(hdr), out) != sizeof(hdr))
        return -1;
    if (len && fwrite(payload, 1, len, out) != len)
        return -1;
    return 0;
}

char *nm_tool_meta_encode(const NmToolResult *r, const char *ledger_json,
                          const char *runtime_json)
{
    if (!r)
        return NULL;
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    nm_json_set(o, "status", nm_json_new_number((double)r->status));
    nm_json_set(o, "truncated", nm_json_new_number((double)r->truncated));
    nm_json_set(o, "untrusted", nm_json_new_number((double)r->untrusted));
    nm_json_set(o, "read_state", nm_json_new_number((double)r->read_state));
    nm_json_set(o, "file_state", nm_json_new_number((double)r->file_state));
    if (ledger_json && *ledger_json) {
        NmJson *s = nm_json_new_string(ledger_json);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "ledger", s);
    }
    if (runtime_json && *runtime_json) {
        NmJson *s = nm_json_new_string(runtime_json);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "runtime", s);
    }
    char *s = nm_json_dump(o);
    nm_json_free(o);
    return s;
}

static int meta_int(const NmJson *o, const char *key, int *out)
{
    const NmJson *v = nm_json_get(o, key);
    if (nm_json_type(v) != NM_JSON_NUMBER)
        return -1;
    *out = (int)nm_json_num(v);
    return 0;
}

int nm_tool_meta_decode(const char *json, NmToolResult *r,
                        char **ledger_json_out, char **runtime_json_out)
{
    if (ledger_json_out)
        *ledger_json_out = NULL;
    if (runtime_json_out)
        *runtime_json_out = NULL;
    if (!json || !r)
        return -1;
    const char *err = NULL;
    NmJson *o = nm_json_parse(json, strlen(json), &err);
    if (!o || nm_json_type(o) != NM_JSON_OBJECT) {
        nm_json_free(o);
        return -1;
    }
    int status = 0;
    int rc = meta_int(o, "status", &status);
    if (rc == 0 && status != NM_TOOL_OK && status != NM_TOOL_ERR)
        rc = -1;
    if (rc == 0)
        rc = meta_int(o, "truncated", &r->truncated);
    if (rc == 0)
        rc = meta_int(o, "untrusted", &r->untrusted);
    if (rc == 0)
        rc = meta_int(o, "read_state", &r->read_state);
    if (rc == 0)
        rc = meta_int(o, "file_state", &r->file_state);
    const char *ledger = nm_json_str(nm_json_get(o, "ledger"));
    if (rc == 0 && ledger && *ledger && ledger_json_out) {
        *ledger_json_out = strdup(ledger);
        if (!*ledger_json_out)
            rc = -1;
    }
    const char *runtime = nm_json_str(nm_json_get(o, "runtime"));
    if (rc == 0 && runtime && *runtime && runtime_json_out) {
        *runtime_json_out = strdup(runtime);
        if (!*runtime_json_out)
            rc = -1;
    }
    nm_json_free(o);
    if (rc != 0) {
        free(ledger_json_out ? *ledger_json_out : NULL);
        free(runtime_json_out ? *runtime_json_out : NULL);
        if (ledger_json_out)
            *ledger_json_out = NULL;
        if (runtime_json_out)
            *runtime_json_out = NULL;
        return -1;
    }
    r->status = (NmToolStatus)status;
    return 0;
}

void nm_tool_frame_parser_init(NmToolFrameParser *p)
{
    if (p)
        memset(p, 0, sizeof(*p));
}

void nm_tool_frame_parser_free(NmToolFrameParser *p)
{
    if (!p)
        return;
    free(p->payload);
    memset(p, 0, sizeof(*p));
}

int nm_tool_frame_parser_feed(NmToolFrameParser *p, const unsigned char *data,
                              size_t len, NmToolFrameSink sink, void *user)
{
    if (!p || (!data && len))
        return -1;
    if (p->bad)
        return -1;
    size_t off = 0;
    while (off < len) {
        if (p->hdr_n < 5) {
            size_t take = 5 - p->hdr_n;
            if (take > len - off)
                take = len - off;
            memcpy(p->hdr + p->hdr_n, data + off, take);
            p->hdr_n += take;
            off += take;
            if (p->hdr_n < 5)
                break;
            p->type = p->hdr[0];
            size_t need = get_u32(p->hdr + 1);
            if (need > NM_TOOL_FRAME_MAX ||
                (p->type != NM_TOOL_FRAME_OUT &&
                 p->type != NM_TOOL_FRAME_IMG &&
                 p->type != NM_TOOL_FRAME_META)) {
                p->bad = 1;
                return -1;
            }
            p->need = need;
            p->got = 0;
            if (need > p->cap) {
                unsigned char *nb = realloc(p->payload, need);
                if (!nb) {
                    p->bad = 1;
                    return -1;
                }
                p->payload = nb;
                p->cap = need;
            }
            if (need == 0) {
                if (sink && sink(user, p->type, NULL, 0) != 0) {
                    p->bad = 1;
                    return -1;
                }
                p->hdr_n = 0;
            }
            continue;
        }
        size_t take = p->need - p->got;
        if (take > len - off)
            take = len - off;
        if (take) {
            memcpy(p->payload + p->got, data + off, take);
            p->got += take;
            off += take;
        }
        if (p->got == p->need) {
            if (sink && sink(user, p->type, p->payload, p->need) != 0) {
                p->bad = 1;
                return -1;
            }
            p->hdr_n = 0;
            p->got = 0;
        }
    }
    return 0;
}
