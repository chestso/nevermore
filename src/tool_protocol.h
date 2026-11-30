/* tool_protocol.h - the parent<->tool-worker wire
 *
 * One request in, one framed response out. The worker is a filter
 * process: the parent stages the request in an unlinked temp fd and hands
 * it as stdin; the worker writes OUT/IMG/META frames to stdout. The
 * protocol is deliberately tiny and binary: raw args and image bytes
 * never ride a JSON string, and the parent's parser is one length-prefix
 * state machine (no tool logic).
 *
 * Version 1:
 *
 *   request: "NMT1" | u32 version | u32 name_len | u32 args_len |
 *            u32 ctx_len | name | args | ctx
 *   frame:   u8 type | u32 len | payload
 *            OUT = body bytes, IMG = alt + image bytes, META = result flags
 *
 * All integers little-endian. Lengths are capped here; the parent and
 * worker both refuse a malformed request/frame rather than trust it.
 */

#ifndef NM_TOOL_PROTOCOL_H
#define NM_TOOL_PROTOCOL_H

#include <stddef.h>
#include <stdio.h>

#include "tools.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_TOOL_PROTO_VERSION 1u
#define NM_TOOL_NAME_MAX      64u
#define NM_TOOL_ARGS_MAX      (16u * 1024u * 1024u)
#define NM_TOOL_CTX_MAX       (2u * 1024u * 1024u)
#define NM_TOOL_FRAME_MAX     (64u * 1024u * 1024u)
#define NM_TOOL_REQUEST_MAX                                    \
    (4u + 4u + 4u * 3u + NM_TOOL_NAME_MAX + NM_TOOL_ARGS_MAX + \
     NM_TOOL_CTX_MAX)

typedef enum
{
    NM_TOOL_FRAME_OUT = 1, /* body bytes (may be split into several) */
    NM_TOOL_FRAME_IMG = 2, /* u32 alt_len + alt + raw image bytes */
    NM_TOOL_FRAME_META = 3 /* result flags/deltas JSON, sent last */
} NmToolFrameType;

typedef struct
{
    char *name;
    char *args;
    char *ctx;
} NmToolRequest;

/* Build a request buffer. Returns 0, or -1 on invalid sizes/OOM. */
int nm_tool_request_build(const char *name, const char *args, const char *ctx,
                          unsigned char **out, size_t *out_len);
/* Parse and validate a request buffer; allocates the three strings. */
int nm_tool_request_parse(const unsigned char *buf, size_t len,
                          NmToolRequest *req);
void nm_tool_request_free(NmToolRequest *req);

/* The worker's frame writer. `out` must be unbuffered/binary. Returns 0,
 * or -1 on write/size failure. */
int nm_tool_frame_write(FILE *out, unsigned type, const void *payload,
                        size_t len);

/* Result flags and the session-state delta in META. The body/image ride
 * their own frames. The parent starts with a zero NmToolResult and
 * applies this to its flags. `ledger_json` (NULL for none) is the
 * worker's exported file ledger; decode hands it back as heap text for
 * the parent to import. */
char *nm_tool_meta_encode(const NmToolResult *r, const char *ledger_json,
                          const char *runtime_json);
int nm_tool_meta_decode(const char *json, NmToolResult *r,
                        char **ledger_json_out, char **runtime_json_out);

/* Streaming frame parser. A sink returns nonzero to abort the feed. The
 * payload is borrowed for the duration of the sink call. */
typedef int (*NmToolFrameSink)(void *user, unsigned type,
                               const unsigned char *payload, size_t len);

typedef struct
{
    unsigned char hdr[5];
    size_t hdr_n;
    unsigned type;
    size_t need;
    unsigned char *payload;
    size_t cap;
    size_t got;
    int bad;
} NmToolFrameParser;

void nm_tool_frame_parser_init(NmToolFrameParser *p);
int nm_tool_frame_parser_feed(NmToolFrameParser *p, const unsigned char *data,
                              size_t len, NmToolFrameSink sink, void *user);
void nm_tool_frame_parser_free(NmToolFrameParser *p);

#ifdef __cplusplus
}
#endif

#endif /* NM_TOOL_PROTOCOL_H */
