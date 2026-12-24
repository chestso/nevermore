/* openai_client.c - shared OpenAI-compatible wire client
 *
 * POST {base_url}/chat/completions with "stream": true, parse SSE
 * deltas, drive req->on_delta. Shared by the openai, ollama, and
 * openrouter providers — only the endpoint struct differs. Wire truth:
 * docs/OLLAMA-CLOUD-API.md (Ollama), docs/OPENROUTER-API.md
 * (OpenRouter).
 *
 * Streaming step: pull nm_read_body chunks into the connection's
 * reused read buffer, feed the SSE parser, dispatch complete events.
 * The step (nm_openai_chat_step) is the one implementation both drives
 * run: the event loop steps it on the stream's source, and the blocking
 * nm_openai_chat drives the same seam through nm_drive_run().
 *
 * Memory model (memory-reuse principle): one NmSseParser and one read
 * buffer per chat call; every SSE event is parsed into an arena tree
 * freed before the next pull. No per-token allocation survives the
 * callback.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openai_client.h"
#include "clock.h" /* nm_monotonic_seconds (the pump's deadline) */
#include "idna.h"  /* a non-ASCII host -> its A-labels */
#include "sse.h"
#include "size.h" /* nm_size_text (the body-cap refusal's human sizes) */
#include "transport_internal.h"
#include "drive.h" /* the blocking pump over the step seam */

/* Blocking-pump wait (nm_openai_chat): one 10ms readiness poll. */
#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#include <sys/time.h>
#endif

#define READ_BUF_CAP 16384
/* Non-SSE error-body capture cap: larger than NM_CHAT_MSG_MAX so
 * the "body too long" marker can note what was dropped. */
#define ERROR_BODY_MAX (NM_CHAT_MSG_MAX + 32)

/* The framing-tail budget, in milliseconds: how long a stream that has
 * seen [DONE] keeps waiting for the chunked terminator and trailer
 * section
 * §3.5.2) before completing the round without it. The terminator
 * normally rides the same read as [DONE], so the budget costs nothing;
 * a server that computes the figure after the marker sends it in a
 * LATER segment (draining to EOF for that shape would let a laggy
 * gateway stall the turn — exactly what we do not want).
 * The figure is worth a bounded wait and nothing more: telemetry,
 * never a reason to stall — or fail — a turn whose answer has already
 * rendered. The wait itself is fd-driven with this as the deadline;
 * no read ever blocks. */
#define NM_CHAT_TAIL_BUDGET_MS 250

/* Silences -Wunused-parameter on params kept for vtable symmetry. */
#if defined(__GNUC__)
#define NM_UNUSED __attribute__((unused))
#else
#define NM_UNUSED
#endif

/* Append provider extra headers to a header array, in array order.
 * Skips name == NULL and value == NULL/empty (the seam's contract:
 * empty is not sent). Clamps n_extra at NM_EXTRA_HEADERS_MAX (a
 * programming error, not a runtime condition — no allocation).
 * Shared by both request builders so the two cannot drift. */
static void append_extra_headers(NmRequestHeader *hdrs, size_t *nh,
                                 const NmExtraHeader *extra, size_t n_extra)
{
    if (!extra)
        return;
    if (n_extra > NM_EXTRA_HEADERS_MAX)
        n_extra = NM_EXTRA_HEADERS_MAX;
    for (size_t i = 0; i < n_extra; i++) {
        if (!extra[i].name || !extra[i].value || !*extra[i].value)
            continue;
        hdrs[*nh].name = extra[i].name;
        hdrs[*nh].value = extra[i].value;
        hdrs[*nh].secret = extra[i].secret;
        (*nh)++;
    }
}

/* One request-header set (the shape BOTH request builders make):
 * Content-Type (bodies), the secret-marked auth, provider extras in
 * array order, User-Agent last. The auth value is the ONE heap
 * allocation here, sized exactly from the format and the key — the
 * fixed 512 the builders used to share silently truncated a long key.
 * Owned by the set, freed by request_headers_free at the call site,
 * right after the queue copied the headers into the request buffer.
 * The redaction seam rides the array: the auth value is marked secret
 * HERE, at its construction site. */
typedef struct NmRequestHeaders
{
    NmRequestHeader hdrs[3 + NM_EXTRA_HEADERS_MAX];
    size_t n;
    char *auth; /* owned; NULL when keyless */
} NmRequestHeaders;

/* The composed length of a format whose only substitution is %s (the
 * auth value is the only format in play). */
static size_t fmt_sub_len(const char *fmt, const char *s)
{
    size_t n = 0;
    for (const char *p = fmt; *p; p++) {
        if (p[0] == '%' && p[1] == 's') {
            n += strlen(s);
            p++;
        } else
            n++;
    }
    return n;
}

/* 0 = built, -1 = out of memory (nothing to free; hs->auth is NULL). */
static int request_headers_build(NmRequestHeaders *hs, int content_type,
                                 const char *auth_header,
                                 const char *api_key,
                                 const NmExtraHeader *extra, size_t n_extra,
                                 const char *user_agent)
{
    hs->n = 0;
    hs->auth = NULL;
    if (content_type) {
        hs->hdrs[hs->n].name = "Content-Type";
        hs->hdrs[hs->n].value = "application/json";
        hs->hdrs[hs->n].secret = 0;
        hs->n++;
    }
    if (auth_header && api_key && *api_key) {
        size_t need = fmt_sub_len(auth_header, api_key);
        char *auth = malloc(need + 1);
        if (!auth)
            return -1;
        /* Exact size: the format cannot truncate (the fixed 512 it
         * replaced could, and did, for a long key). */
        snprintf(auth, need + 1, auth_header, api_key);
        hs->auth = auth;
        hs->hdrs[hs->n].name = "Authorization";
        hs->hdrs[hs->n].value = auth;
        hs->hdrs[hs->n].secret = 1;
        hs->n++;
    }
    append_extra_headers(hs->hdrs, &hs->n, extra, n_extra);
    hs->hdrs[hs->n].name = "User-Agent";
    hs->hdrs[hs->n].value = user_agent ? user_agent : NM_USER_AGENT;
    hs->hdrs[hs->n].secret = 0;
    hs->n++;
    return 0;
}

/* The headers are copied into the request buffer at queue time; the
 * auth value's memory does not outlive the call. */
static void request_headers_free(NmRequestHeaders *hs)
{
    free(hs->auth);
    hs->auth = NULL;
}

/* ---------------------------------------------------------------- */
/* URL / endpoint plumbing                                          */
/* ---------------------------------------------------------------- */

/* Strict port text: digits only, <= 65535, ending at '/' or the
 * string end — "host:abc" and "host:99999999" are malformed, not
 * port 0. Shared by both authority shapes below. */
static int url_port(const char *s)
{
    if (!s || *s < '0' || *s > '9')
        return 0;
    int v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (*s - '0');
        if (v > 65535)
            return 0;
    }
    return (*s == '\0' || *s == '/') ? v : 0;
}

/* THE URL parser (see the header). One implementation for every
 * split — chat/fetch base and the websearch tool's query URL — so
 * the pool key cannot learn a second opinion. */
int nm_openai_split_url(const char *url, char *host, size_t host_cap,
                        int *port, NmTransportMode *mode, const char **path)
{
    *mode = NM_TRANSPORT_PLAIN;
    *port = 80;
    if (path)
        *path = NULL;
    if (!url)
        return -1;
    if (strncmp(url, "https://", 8) == 0) {
        *mode = NM_TRANSPORT_TLS;
        *port = 443;
        url += 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        url += 7;
    } else {
        return -1;
    }
    const char *slash = strchr(url, '/');
    size_t hlen = slash ? (size_t)(slash - url) : strlen(url);
    /* The path is the part after the authority: borrowed into url. */
    if (path)
        *path = slash ? slash : url + strlen(url);
    /* Bracketed IPv6 literal ("[::1]:8080"): the colons inside the
     * literal are not the port delimiter, so the split must skip to the
     * closing bracket and only a colon AFTER it is the port. Without
     * this a v6 endpoint was silently impossible: "[::1]:8080" split at
     * the first colon, leaving the host as "[". */
    if (hlen > 0 && url[0] == '[') {
        const char *close = memchr(url, ']', hlen);
        if (!close)
            return -1; /* malformed: no closing bracket */
        size_t lit_len = (size_t)(close - url - 1);
        if (lit_len == 0 || lit_len >= host_cap)
            return -1;
        memcpy(host, url + 1, lit_len);
        host[lit_len] = '\0';
        if (close + 1 < url + hlen) {
            if (close[1] != ':')
                return -1; /* host:port — anything else is malformed */
            *port = url_port(close + 2);
            if (*port == 0)
                return -1;
        }
        return 0;
    }
    const char *colon = memchr(url, ':', hlen);
    if (colon) {
        hlen = (size_t)(colon - url);
        *port = url_port(colon + 1);
        if (*port == 0)
            return -1;
    }
    if (hlen == 0 || hlen >= host_cap)
        return -1;
    int high = 0;
    for (size_t i = 0; i < hlen; i++)
        if ((unsigned char)url[i] >= 0x80)
            high = 1;
    if (high) {
        /* A non-ASCII host goes out as its A-labels, the same encoding
         * the URL resolver gives a link's host. */
        if (nm_idna_host(url, hlen, host, host_cap) != 0)
            return -1;
        return 0;
    }
    memcpy(host, url, hlen);
    host[hlen] = '\0';
    return 0;
}

int nm_openai_split_base_url(const char *url, char *host, size_t host_cap,
                             int *port, NmTransportMode *mode)
{
    return nm_openai_split_url(url, host, host_cap, port, mode, NULL);
}

/* Path prefix from base_url ("" or "/v1"); the request path appends
 * "/chat/completions". base_url is caller-owned and lives through
 * the call, so the pointer is borrowed. */
static const char *url_path_prefix(const char *url)
{
    const char *p = strstr(url, "://");
    if (!p)
        return "";
    p = strchr(p + 3, '/');
    return p ? p : "";
}

/* ---------------------------------------------------------------- */
/* Request composition                                              */
/* ---------------------------------------------------------------- */

/* Build the chat/completions JSON body. One heap document, freed at
 * the end of nm_openai_chat — the request body is per-call by
 * nature, but it is ONE allocation tree, not per-message churn. */
static char *compose_body(const NmOpenaiEndpoint *ep,
                          const NmChatRequest *req)
{
    NmJson *body = nm_json_new_object();
    NmJson *messages = nm_json_new_array();

    /* The provider's own body fields FIRST (the seam's contract, see
     * openai_client.h): every field nevermore sets below then wins over
     * a colliding one, so a provider can add a field but never break the
     * request's shape. The hook's provider may be NULL (a hand-built
     * endpoint in a test) and must tolerate it. */
    if (ep->body_extra)
        ep->body_extra(ep->provider, body);

    if (req->system) {
        NmJson *m = nm_json_new_object();
        nm_json_set(m, "role", nm_json_new_string("system"));
        nm_json_set(m, "content", nm_json_new_string(req->system));
        nm_json_push(messages, m);
    }
    for (size_t i = 0; i < req->n_messages; i++) {
        NmJson *m = nm_json_new_object();
        nm_json_set(m, "role", nm_json_new_string(req->messages[i].role));
        if (req->messages[i].n_images > 0 &&
            strcmp(req->messages[i].role, "assistant") == 0) {
            /* The RECEIVE direction: an assistant
             * message's images ride a MESSAGE-LEVEL "images" array and
             * `content` stays a plain string ("" when the round
             * streamed no text) — the response's own shape, probed on
             * openrouter (docs/OPENROUTER-API.md §5.1); content-parts
             * on an assistant message is untested and unguessed. The
             * parts embed VERBATIM, exactly as a user turn's do. */
            nm_json_set(m, "content",
                        nm_json_new_string(req->messages[i].content
                                               ? req->messages[i].content
                                               : ""));
            NmJson *imgs = nm_json_new_array();
            for (size_t k = 0; k < req->messages[i].n_images; k++) {
                const char *part = req->messages[i].image_parts[k];
                if (part)
                    nm_json_push(imgs, nm_json_new_raw(part, strlen(part)));
            }
            nm_json_set(m, "images", imgs);
        } else if (req->messages[i].n_images > 0) {
            /* A user turn carrying images: `content` is a parts array,
             * text part FIRST then the image parts in attach order (the
             * order every probed provider example uses, and — more to
             * the point — the order is FROZEN here so the serialized
             * prefix is byte-stable round after round, which is what the
             * prompt cache keys on). Each part is embedded VERBATIM via
             * the raw node: it is pre-serialized JSON whose payload is
             * megabytes of base64, so a parse/copy/escape round trip per
             * round is exactly what the seam exists to avoid.
             *
             * A part may be an IMAGE part or a TEXT part (the frozen
             * marker that stands in for an aged image): the composer
             * does not care which, and the ARRAY keeps its shape either
             * way — a message that flips between "string" and "array"
             * is a different prefix, which is what the cache keys on. */
            NmJson *parts = nm_json_new_array();
            NmJson *text_part = nm_json_new_object();
            nm_json_set(text_part, "type", nm_json_new_string("text"));
            nm_json_set(text_part, "text",
                        nm_json_new_string(req->messages[i].content
                                               ? req->messages[i].content
                                               : ""));
            nm_json_push(parts, text_part);
            for (size_t k = 0; k < req->messages[i].n_images; k++) {
                const char *part = req->messages[i].image_parts[k];
                if (part)
                    nm_json_push(parts, nm_json_new_raw(part, strlen(part)));
            }
            nm_json_set(m, "content", parts);
        } else {
            nm_json_set(m, "content",
                        nm_json_new_string(req->messages[i].content));
        }
        /* Tool-call round-trip: an assistant message may carry its
         * tool_calls array (pre-serialized JSON, embedded verbatim);
         * a tool message names the call it answers. */
        if (req->messages[i].tool_calls_json && *req->messages[i].tool_calls_json) {
            const char *jerr = NULL;
            NmJson *tcs = nm_json_parse(req->messages[i].tool_calls_json,
                                        strlen(req->messages[i].tool_calls_json),
                                        &jerr);
            if (tcs) {
                nm_json_set(m, "tool_calls", tcs);
                nm_json_free(tcs); /* set() deep-copied it */
            }
            /* Malformed array: omit rather than fail the turn. */
        }
        if (req->messages[i].tool_call_id && *req->messages[i].tool_call_id)
            nm_json_set(m, "tool_call_id",
                        nm_json_new_string(req->messages[i].tool_call_id));
        /* Reasoning echo-back: an assistant message may carry its
         * round's trace as reasoning_content. The composer decides
         * whether it does — nevermore's agent attaches the field to
         * the messages its echo mode says so (`tools`: on every
         * message carrying tool_calls; `all`: that plus every
         * assistant message with a trace; `all` by default — see
         * nm_agent_reasoning_echo). The client serializes what it was
         * handed, nothing more. NULL omits the field; a non-NULL
         * string emits it, and "" is a deliberate empty string (the
         * presence is what DeepSeek's thinking-mode replay check
         * demands on a tool-call round whose trace was never
         * streamed — observed on opencode:go, docs/OPENCODE-API.md
         * §3; elsewhere it is inert documentation of the thinking). */
        if (req->messages[i].reasoning)
            nm_json_set(m, "reasoning_content",
                        nm_json_new_string(req->messages[i].reasoning));
        /* Reasoning details echo-back: an assistant message may carry
         * its round's reasoning_details[] array as pre-serialized JSON
         * (the thought signature — see provider.h's NmMessage field).
         * Embedded via a parse+set exactly like tool_calls: the
         * session's frozen bytes, re-serialized deterministically, so
         * the replayed prefix is byte-stable round after round. */
        if (req->messages[i].reasoning_details_json &&
            *req->messages[i].reasoning_details_json) {
            const char *jerr = NULL;
            NmJson *rd = nm_json_parse(
                req->messages[i].reasoning_details_json,
                strlen(req->messages[i].reasoning_details_json), &jerr);
            if (rd) {
                nm_json_set(m, "reasoning_details", rd);
                nm_json_free(rd); /* set() deep-copied it */
            }
            /* Malformed array: omit rather than fail the turn. */
        }
        nm_json_push(messages, m);
    }
    nm_json_set(body, "model", nm_json_new_string(req->model));
    /* The provider's session key (OpenRouter's body `session_id`):
     * sticky upstream routing and session grouping, never part of the
     * prompt prefix the cache keys on (docs/OPENROUTER-API.md §10.1).
     * Borrowed value, emitted verbatim; NULL/"" sends no field. */
    if (ep->session_id && *ep->session_id)
        nm_json_set(body, "session_id", nm_json_new_string(ep->session_id));
    nm_json_set(body, "messages", messages);
    nm_json_set(body, "stream", nm_json_new_bool(1));
    /* stream_options.include_usage asks the provider to emit a usage
     * chunk while streaming (OpenAI/Ollama; OpenRouter/OpenCode always
     * send usage, the flag is harmless). Kept off unless the
     * endpoint opted in, so a provider that rejects unknown fields is
     * never handed one. */
    if (ep->include_usage) {
        NmJson *so = nm_json_new_object();
        nm_json_set(so, "include_usage", nm_json_new_bool(1));
        nm_json_set(body, "stream_options", so);
    }
    /* Prompt-cache opt-in (docs/OPENROUTER-API.md §10): the top-level
     * `cache_control` the Anthropic family requires. 1 = the 5-minute
     * TTL, 2 = the 1-hour one; 0 sends no field, so a provider that
     * did not opt in composes exactly the body it always did.
     * Top-level members are not part of the cache key (§10.1), so
     * this changes no prefix byte either. */
    if (ep->cache_control == 1 || ep->cache_control == 2) {
        NmJson *cc = nm_json_new_object();
        nm_json_set(cc, "type", nm_json_new_string("ephemeral"));
        if (ep->cache_control == 2)
            nm_json_set(cc, "ttl", nm_json_new_string("1h"));
        nm_json_set(body, "cache_control", cc);
    }
    if (req->temperature >= 0)
        nm_json_set(body, "temperature", nm_json_new_number(req->temperature));
    if (req->max_tokens >= 0)
        nm_json_set(body, "max_tokens", nm_json_new_number((double)req->max_tokens));
    /* Reasoning effort: the request's level (the agent's effort
     * state), emitted in the endpoint's wire shape. NULL/"" sends
     * nothing — the provider's own default rules. A NONE endpoint
     * sends nothing even when set (defence in depth: the agent
     * already refuses, but a hand-built request can never put a
     * field on a wire that does not speak it). */
    if (req->reasoning_effort && *req->reasoning_effort) {
        if (ep->effort_wire == NM_EFFORT_TOP) {
            nm_json_set(body, "reasoning_effort",
                        nm_json_new_string(req->reasoning_effort));
        } else if (ep->effort_wire == NM_EFFORT_OBJECT) {
            NmJson *obj = nm_json_new_object();
            nm_json_set(obj, "effort",
                        nm_json_new_string(req->reasoning_effort));
            nm_json_set(body, "reasoning", obj);
        }
    }

    /* tools_json: pre-serialized array from the toolset, embedded
     * verbatim via a raw parse (arena document, short-lived). */
    if (req->tools_json && *req->tools_json) {
        const char *err = NULL;
        NmJson *tools = nm_json_parse(req->tools_json,
                                      strlen(req->tools_json), &err);
        if (tools) {
            nm_json_set(body, "tools", tools);
            nm_json_free(tools); /* set() deep-copied it */
            nm_json_set(body, "tool_choice", nm_json_new_string("auto"));
        }
        /* Malformed schema: omit tools rather than fail the turn —
         * the model just won't call them. */
    }

    char *s = nm_json_dump(body);
    nm_json_free(body);
    return s;
}

/* ---------------------------------------------------------------- */
/* SSE delta dispatch                                                */
/* ---------------------------------------------------------------- */
/* Stream handle: the StreamState + connection + reused read buffer.
 * One allocation per chat call (memory-reuse principle: the SSE
 * parser, read buffer, and tool-call array live here for the
 * stream's whole life; per-event values are borrowed pointers). */
struct NmChatStream
{
    NmConnection *conn;
    char rbuf[READ_BUF_CAP];
    NmSseParser *sse;
    /* Callback context, copied at begin: the NmChatRequest itself is
     * only valid during chat_begin (compose reads it); the stream's
     * lifetime outlives the caller's request object. */
    NmStreamCallback on_delta;
    NmUsageFn on_usage;
    void *userdata;
    /* The served-upstream parse is this endpoint's dialect fact (copied
     * at begin). 0 = the client never reads a top-level `provider` /
     * `service_tier` or an error envelope's `metadata`: the words are
     * generic and another wire's mean something else. */
    int parse_openrouter_meta;
    /* What the round's chunks reported: the upstream that served it and
     * the tier, first non-empty value each (an empty string = not
     * reported). The source name is the endpoint provider's own
     * (copied at begin, so it outlives the endpoint). */
    char source[NM_ROUND_META_STR_MAX];
    char served_provider[NM_ROUND_META_STR_MAX];
    char service_tier[NM_ROUND_META_STR_MAX];
    /* An upstream refusal folded from a non-2xx error envelope's
     * `metadata` object (OpenRouter, §11). -1 = not reported; the
     * fields are read once, off the captured body, in error_result. */
    char refusal_provider[NM_ROUND_META_STR_MAX];
    char refusal_code[NM_ROUND_META_STR_MAX];
    int refusal_byok;
    int done;             /* stream finished: a fatal error, or the OK path
                           * (framing end reached). NOT "[DONE] seen" — that is
                           * saw_done, because a chunked response's trailers
                           * arrive AFTER [DONE] and must still be read. */
    int saw_done;         /* the [DONE] marker was seen (the stream is
                           * logically complete, but the transport may still
                           * carry the chunked trailer section: the transport
                           * framing end, not [DONE], is what completes the
                           * round). */
    int in_tail;          /* [DONE] seen and the framing tail (terminator +
                           * trailer section) is still owed: the content is
                           * complete, the round waits — fd-driven, bounded by
                           * NM_CHAT_TAIL_BUDGET_MS — for the tail alone. */
    double tail_deadline; /* monotonic seconds at which the tail budget
                           * is spent. Armed once (the FIRST would-block
                           * after [DONE]); a later gap does not extend
                           * it, so the tail can never out-wait its own
                           * budget no matter how the bytes pace. */
    int finished;         /* a non-empty choices[0].finish_reason was
                           * seen: the generation is complete. [DONE]
                           * is not universal — OpenCode Go's
                           * minimax-m3 ends on the choices-empty,
                           * cost-bearing usage chunk with no marker
                           * at all (the 2026-12-05 shape; the
                           * September wire trailed a
                           * `{"choices":[],"cost":"0"}` event after
                           * the usage chunk instead) — so a clean
                           * transport end plus this flag is also a
                           * complete stream; see chat_step. */
    /* The reason itself, verbatim (NM_CHAT_FINISH_MAX): the FIRST
     * non-empty value wins (providers stamp null on every mid-stream
     * chunk), and it is published into NmChatResult.finish_reason so a
     * caller can tell a cut round (`length`) from a finished one. */
    char finish_reason[NM_CHAT_FINISH_MAX];
    /* The UPSTREAM's own word for the same moment
     * (`native_finish_reason`: "STOP", "MALFORMED_FUNCTION_CALL", ...),
     * verbatim and capped like its sibling, first non-empty value wins.
     * It is a diagnostic only — the wire's own `finish_reason` is the
     * normalized one, and this says WHY the round ended the way it
     * did ("error" + "MALFORMED_FUNCTION_CALL" is the whole story of a
     * round that came back empty). */
    char native_finish_reason[NM_CHAT_FINISH_MAX];
    NmChatStatus status; /* final status */
    int http_status;
    char error_body[ERROR_BODY_MAX]; /* captured non-SSE error body, capped */
    size_t error_len;
    /* Body bytes that rode along with the head-completing read,
     * before the content-type verdict decided their consumer (SSE
     * parser vs error-body capture). At most one pull's worth
     * (nm_read_body returns head-adjacent body bytes exactly once);
     * routed by the head check in chat_step, then always empty. */
    char preread[READ_BUF_CAP];
    size_t preread_len;
    int head_checked; /* SSE/content-type validation done */
    int error_mode;   /* non-SSE response: draining the error body */
    int error_tapped; /* the failure's error line already emitted */
    /* Byte-activity flag for the step's NmChatResult.traffic (the
     * agent's inactivity deadline resets on it — keep-alive comments
     * are bytes, and they are what a minutes-long image generation
     * bridges its gap with): set by every read that returned bytes,
     * cleared and published per chat_step. */
    int traffic;
    /* Assembled tool calls (index-addressed; buffers reused across
     * chunks). Ownership moves to the on_delta receiver at the final
     * NULL-content callback (freed by the receiver with
     * nm_tool_calls_free); freed by the client when the stream dies
     * or no receiver is registered. */
    NmToolCall *tool_calls;
    size_t n_tool_calls;
    size_t tc_cap;
    /* The round's assembled reasoning_details[] (the structured
     * reasoning carrier — thought signature / encrypted blob). One
     * growable buffer per stream (per round), appended per element in
     * arrival order, delivered ONCE at stream_finish with the final
     * NM_STREAM_REASONING_DETAILS callback, freed with the stream.
     * Bytes: '[' then each element's serialization, then ',', the
     * trailing comma overwritten with ']' at delivery. Zero per-event
     * allocation (nm_json_dump_append, geometric growth). */
    char *rdetails;
    size_t rdetails_len;
    size_t rdetails_cap;
    int rdetails_poisoned; /* an append failed: deliver nothing, rather
                            * than a half-built array (never fail the
                            * round — the signature is not the answer). */
};

void nm_tool_calls_free(NmToolCall *calls, size_t n)
{
    if (!calls)
        return;
    for (size_t i = 0; i < n; i++) {
        free(calls[i].id);
        free(calls[i].name);
        free(calls[i].args_json);
    }
    free(calls);
}

/* Fold one provider `usage` object into the canonical NmUsage (see the
 * contract in provider.h). This is the ONE place a provider's cache
 * dialect is decoded: every onboarded provider on this client is
 * accounted for here, and adding a spelling is a clause here, not a
 * branch in a caller.
 *
 * Rules:
 *  - every field defaults to -1 ("not reported"); nm_json_num returns 0
 *    for an absent key, so absence is checked explicitly (a real 0 is a
 *    real report — a cache MISS, not a gap).
 *  - total_tokens comes from the wire, or is derived as prompt+completion
 *    when both are present (belt-and-braces for a terse upstream).
 *  - cache read and cache write are DISTINCT facts with distinct billing
 *    and are read from
 *    distinct keys; prompt_tokens_details carries both on the providers
 *    that report them. DeepSeek's `prompt_cache_hit_tokens` is a second
 *    spelling of the read count, never a second source — it is not read
 *    here (the canonical key always rides alongside it on the wire). */
static void parse_usage(NmJson *uobj, NmUsage *u)
{
    NmJson *pt = nm_json_get(uobj, "prompt_tokens");
    NmJson *ct = nm_json_get(uobj, "completion_tokens");
    NmJson *tt = nm_json_get(uobj, "total_tokens");
    u->prompt_tokens = pt ? (long)nm_json_num(pt) : -1;
    u->completion_tokens = ct ? (long)nm_json_num(ct) : -1;
    u->total_tokens = tt ? (long)nm_json_num(tt) : -1;
    if (u->total_tokens < 0 && u->prompt_tokens >= 0 &&
        u->completion_tokens >= 0)
        u->total_tokens = u->prompt_tokens + u->completion_tokens;

    NmJson *details = nm_json_get(uobj, "prompt_tokens_details");
    NmJson *cr = details ? nm_json_get(details, "cached_tokens") : NULL;
    NmJson *cw = details ? nm_json_get(details, "cache_write_tokens") : NULL;
    u->cached_tokens = cr ? (long)nm_json_num(cr) : -1;
    u->cache_write_tokens = cw ? (long)nm_json_num(cw) : -1;

    u->cost_usd = -1.0;
    u->opencode_list_cost = -1.0;
    u->opencode_allowance = -1.0;

    NmJson *cost = nm_json_get(uobj, "cost");
    if (cost) {
        if (nm_json_type(cost) == NM_JSON_OBJECT) {
            NmJson *usd = nm_json_get(cost, "usd");
            if (usd && nm_json_type(usd) == NM_JSON_NUMBER)
                u->cost_usd = nm_json_num(usd);
        } else if (nm_json_type(cost) == NM_JSON_NUMBER) {
            u->cost_usd = nm_json_num(cost);
        }
    }

    NmJson *oc = nm_json_get(uobj, "opencode");
    if (oc && nm_json_type(oc) == NM_JSON_OBJECT) {
        NmJson *lc = nm_json_get(oc, "list_cost");
        NmJson *al = nm_json_get(oc, "allowance");
        if (lc && nm_json_type(lc) == NM_JSON_NUMBER)
            u->opencode_list_cost = nm_json_num(lc);
        if (al && nm_json_type(al) == NM_JSON_NUMBER)
            u->opencode_allowance = nm_json_num(al);
    }
}

/* Append one raw byte sequence onto the stream's reasoning_details
 * accumulator, growing geometrically (never per event). Returns 1 on
 * success; 0 when the grow failed. */
static int rd_put(NmChatStream *st, const char *s)
{
    size_t n = strlen(s);
    if (st->rdetails_len + n + 1 > st->rdetails_cap) {
        size_t ncap = st->rdetails_cap ? st->rdetails_cap : 256;
        while (ncap < st->rdetails_len + n + 1)
            ncap *= 2;
        char *nb = realloc(st->rdetails, ncap);
        if (!nb)
            return 0;
        st->rdetails = nb;
        st->rdetails_cap = ncap;
    }
    memcpy(st->rdetails + st->rdetails_len, s, n);
    st->rdetails_len += n;
    st->rdetails[st->rdetails_len] = '\0';
    return 1;
}

/* Handle one complete SSE event's data payload (already JSON-parsed
 * arena tree `obj`, borrowed). Delta extraction + tool-call merging;
 * tool_calls are reported through on_delta as complete JSON strings
 * when finish_reason arrives. */
static void handle_event(NmChatStream *st, const char *data, size_t len)
{
    if (strcmp(data, "[DONE]") == 0) {
        st->saw_done = 1;
        return;
    }
    const char *err = NULL;
    NmJson *obj = nm_json_parse(data, len, &err);
    if (!obj)
        return; /* per-event malformed payload: skip, stream continues */

    /* Provider error event: {"error": {...}} — fatal. */
    NmJson *eobj = nm_json_get(obj, "error");
    if (eobj) {
        st->done = 1;
        st->status = NM_CHAT_ERR_HTTP;
        st->http_status = 0;
        const char *msg = nm_json_str(nm_json_get(eobj, "message"));
        if (!msg)
            msg = nm_json_str(eobj);
        snprintf(st->error_body, sizeof(st->error_body), "server error "
                                                         "event: %s",
                 msg ? msg : "(unparseable error payload)");
        st->error_len = strlen(st->error_body);
        nm_json_free(obj);
        return;
    }

    /* Token usage: an independent carrier (not tied to `choices`). It may
     * ride the finish_reason chunk, a
     * standalone choices:[] chunk (most providers), or more than one
     * chunk (OpenCode Zen) — so fire on any event that has it; the
     * receiver keeps the last.
     *
     * Only an OBJECT is a report: some upstreams stamp a `"usage":null`
     * placeholder on every chunk of a round (the DeepSeek endpoint
     * behind opencode:go does — wire dump 2026-09-22), and firing on it
     * would hand the receiver an all-unknown report, wiping a known
     * gauge mid-round. JSON null parses to a real node, so the type
     * check is what tells "not reported" from "reported empty". */
    NmJson *uobj = nm_json_get(obj, "usage");
    if (nm_json_type(uobj) == NM_JSON_OBJECT && st->on_usage) {
        NmUsage u;
        parse_usage(uobj, &u);
        st->on_usage(&u, st->userdata);
    }

    /* The served upstream and the tier (D6): every chunk of an
     * OpenRouter round carries a top-level `provider`, and the final one
     * carries `service_tier`. BOTH are generic words ("provider" is
     * echoed by other wires meaning something else), so the parse is
     * gated by the endpoint's flag: only the builder that knows the
     * dialect turns it on. A non-string value is not a report
     * (nm_json_str answers NULL for an object/array). */
    if (st->parse_openrouter_meta) {
        const char *prov = nm_json_str(nm_json_get(obj, "provider"));
        if (prov && *prov && !st->served_provider[0])
            snprintf(st->served_provider, sizeof(st->served_provider), "%s",
                     prov);
        const char *tier = nm_json_str(nm_json_get(obj, "service_tier"));
        if (tier && *tier && !st->service_tier[0])
            snprintf(st->service_tier, sizeof(st->service_tier), "%s", tier);
    }

    NmJson *choices = nm_json_get(obj, "choices");
    NmJson *choice = nm_json_at(choices, 0);
    if (choice) {
        /* finish_reason marks the generation complete. It rides a
         * chunk whose delta may be empty (the answer text can come
         * in the same chunk, as minimax-m3 does). Only a
         * non-empty string counts: providers send
         * `"finish_reason": null` on every mid-stream chunk, and
         * `nm_json_str` is NULL for JSON null. The VALUE is kept
         * (first one wins) — it is how a caller learns the round was
         * cut by the output limit rather than finished. */
        const char *finish = nm_json_str(nm_json_get(choice, "finish_reason"));
        if (finish) {
            st->finished = 1;
            if (!st->finish_reason[0])
                snprintf(st->finish_reason, sizeof(st->finish_reason), "%s",
                         finish);
        }
        /* The upstream's OWN word for the same moment
         * (`native_finish_reason`: "STOP", "MALFORMED_FUNCTION_CALL",
         * ...). It rides the SAME chunk as the normalized reason and is
         * kept verbatim: the round's `finish_reason` says "error" and
         * this says what the error WAS — the difference between a
         * provider that rejected the model's function call and one
         * that ran out of tokens. First non-empty value wins, like its
         * sibling. */
        const char *native =
            nm_json_str(nm_json_get(choice, "native_finish_reason"));
        if (native && !st->native_finish_reason[0])
            snprintf(st->native_finish_reason, sizeof(st->native_finish_reason),
                     "%s", native);
        NmJson *delta = nm_json_get(choice, "delta");
        if (delta) {
            /* Reasoning first: providers stream it phase-sequential
             * with content (never concurrent). Two key spellings:
             * reasoning_content (GLM/Go, OpenRouter) and
             * reasoning (Zen free models, OpenRouter's other shape).
             * Read the first present one; both carry the same text. */
            const char *reasoning =
                nm_json_str(nm_json_get(delta, "reasoning_content"));
            if (!reasoning)
                reasoning = nm_json_str(nm_json_get(delta, "reasoning"));
            if (reasoning && *reasoning && st->on_delta)
                st->on_delta(NM_STREAM_REASONING, reasoning, NULL, 0,
                             st->userdata);

            /* The structured reasoning carrier: delta.reasoning_details[]
             * — one element per chunk, in stream order; a round's full
             * set is the concatenation (docs/OPENROUTER-API.md §3.2).
             * The array's PRESENCE is the trigger: elements arrive on
             * chunks whose reasoning TEXT is null (the trailing
             * encrypted element), so this must not sit under the text
             * read. Non-object elements are skipped (not a carrier).
             * Accumulated onto the stream's reused buffer — zero
             * allocation per event — and delivered whole at
             * stream_finish. */
            NmJson *rds = nm_json_get(delta, "reasoning_details");
            size_t n_rds = nm_json_len(rds);
            for (size_t i = 0; i < n_rds && !st->rdetails_poisoned; i++) {
                NmJson *el = nm_json_at(rds, i);
                if (nm_json_type(el) != NM_JSON_OBJECT)
                    continue;
                /* first element opens the array */
                if (!st->rdetails_len && !rd_put(st, "["))
                    continue;
                if (!nm_json_dump_append(el, &st->rdetails,
                                         &st->rdetails_len,
                                         &st->rdetails_cap) ||
                    !rd_put(st, ",")) {
                    /* Poison: a half-built array must never ride out
                     * (it would reach the session and be dropped by
                     * the composer's malformed guard anyway). The
                     * round still completes — the signature is not the
                     * answer. */
                    st->rdetails_poisoned = 1;
                    st->rdetails_len = 0;
                    break;
                }
            }

            const char *content = nm_json_str(nm_json_get(delta, "content"));
            /* Empty content is not a content delta: providers put ""
             * on every reasoning chunk and on the trailing cost
             * event; emitting them would garble region boundaries.
             * (This is why "reasoning-only" deltas never fabricate
             * answer text or look like end-of-stream.) */
            if (content && *content && st->on_delta)
                st->on_delta(NM_STREAM_CONTENT, content, NULL, 0,
                             st->userdata);

            /* Generated images: an image-output
             * model delivers the WHOLE image as one `delta.images`
             * event — an array of content parts, the payload inline
             * in image_url.url (a single SSE line to ~1.2 MiB; the
             * parser's buffers grow). One NM_STREAM_IMAGE callback
             * per element, the full URL as the payload, never
             * byte-deltas. The "" content that rides alongside is not
             * a content delta (the rule above already skips it), and
             * a bare http(s) URL is forwarded as-is — nevermore
             * fetches no remote source, so the RECEIVER degrades it
             * (a notice), never a turn failure. Wire truth:
             * docs/OPENROUTER-API.md §5.1. */
            NmJson *imgs = nm_json_get(delta, "images");
            size_t n_imgs = nm_json_len(imgs);
            for (size_t i = 0; i < n_imgs; i++) {
                NmJson *part = nm_json_at(imgs, i);
                const char *url = nm_json_str(
                    nm_json_get(nm_json_get(part, "image_url"), "url"));
                if (url && *url && st->on_delta)
                    st->on_delta(NM_STREAM_IMAGE, url, NULL, 0,
                                 st->userdata);
            }
            /* Tool-call deltas: merge fragments by index. Arguments
             * accumulate across chunks; assembled calls are delivered
             * from finish_stream when the stream completes.
             *
             * The wire index is a PER-DELTA fragment key, not a
             * stable slot id: providers emitting parallel calls in
             * one delta (ollama cloud) stamp "index":0 on every
             * entry. Merging on the raw number therefore glued the
             * second call's arguments onto the first slot (and
             * stranded the second id), producing concatenated
             * non-JSON args the API rejects with HTTP 400. Key the
             * merge on (index, id) instead: slots within one delta
             * are told apart by id, while a continuation delta that
             * omits/!duplicates the id still finds its slot. */
            NmJson *tcs = nm_json_get(delta, "tool_calls");
            for (size_t i = 0; tcs && i < nm_json_len(tcs); i++) {
                NmJson *tc = nm_json_at(tcs, i);
                long idx = (long)nm_json_num(nm_json_get(tc, "index"));
                if (idx < 0)
                    continue;
                const char *id = nm_json_str(nm_json_get(tc, "id"));
                /* Find the existing slot this fragment continues:
                 * same index, and (when the fragment carries an id)
                 * the same id. Else it opens a new call. */
                NmToolCall *slot = NULL;
                for (size_t s = 0; s < st->n_tool_calls; s++) {
                    NmToolCall *cand = &st->tool_calls[s];
                    if (cand->index != idx)
                        continue;
                    if (id && cand->id && strcmp(cand->id, id) != 0)
                        continue;
                    slot = cand;
                    break;
                }
                if (!slot) {
                    if (st->n_tool_calls >= st->tc_cap) {
                        size_t ncap = st->tc_cap ? st->tc_cap * 2 : 4;
                        NmToolCall *nt =
                            realloc(st->tool_calls, ncap * sizeof(*nt));
                        if (!nt)
                            continue;
                        memset(nt + st->tc_cap, 0,
                               (ncap - st->tc_cap) * sizeof(*nt));
                        st->tool_calls = nt;
                        st->tc_cap = ncap;
                    }
                    slot = &st->tool_calls[st->n_tool_calls++];
                    slot->index = idx;
                }
                NmJson *fn = nm_json_get(tc, "function");
                if (fn) {
                    const char *args =
                        nm_json_str(nm_json_get(fn, "arguments"));
                    if (args && *args) {
                        /* Growable per-call args buffer, reused across
                         * chunks (memory-reuse principle). */
                        size_t alen = strlen(args);
                        if (slot->args_len + alen + 1 > slot->args_cap) {
                            size_t ncap = slot->args_cap ? slot->args_cap : 64;
                            while (ncap < slot->args_len + alen + 1)
                                ncap *= 2;
                            char *nb = realloc(slot->args_json, ncap);
                            if (nb) {
                                slot->args_json = nb;
                                slot->args_cap = ncap;
                            }
                        }
                        if (slot->args_len + alen + 1 <= slot->args_cap) {
                            memcpy(slot->args_json + slot->args_len, args,
                                   alen);
                            slot->args_len += alen;
                            slot->args_json[slot->args_len] = '\0';
                        }
                    }
                    /* id/name ride the first fragment for their index;
                     * copied out of the per-event arena immediately
                     * (the arena is freed below). */
                    const char *name = nm_json_str(nm_json_get(fn, "name"));
                    if (name && !slot->name)
                        slot->name = strdup(name);
                }
                if (id && !slot->id)
                    slot->id = strdup(id);
            }
        }
    }
    nm_json_free(obj);
}

/* Stream completion: deliver assembled tool calls (if any) with the
 * final NULL-content callback, exactly once. Ownership of the
 * tool-call array moves to the receiver (freed there with
 * nm_tool_calls_free); the client forgets the pointer. */
static void stream_finish(NmChatStream *st)
{
    /* The round's reasoning_details array: delivered whole, once, with
     * the same final-callback delivery the assembled tool calls use.
     * Borrowed for the call — the receiver copies (agent.c) — and
     * freed with the stream. A round that carried none delivers
     * nothing: the field never appears on the wire unless the model
     * itself sent one. */
    if (st->rdetails_len > 1 && st->on_delta) {
        if (st->rdetails[st->rdetails_len - 1] == ',')
            st->rdetails[st->rdetails_len - 1] = ']'; /* close in place */
        st->on_delta(NM_STREAM_REASONING_DETAILS, st->rdetails, NULL, 0,
                     st->userdata);
    }
    if (st->n_tool_calls > 0 && st->on_delta) {
        st->on_delta(NM_STREAM_CONTENT, NULL, st->tool_calls,
                     st->n_tool_calls, st->userdata);
        st->tool_calls = NULL;
        st->n_tool_calls = 0;
    }
}

/* Teardown: release the connection + SSE parser. The handle stays
 * alive (error/result fields) until chat_end frees it. Idempotent.
 * Fatal-exit paths tap the failure first (every client failure is an
 * error line; the HTTP status rides along when the wire answered). */
static void stream_teardown(NmChatStream *h)
{
    if (!h)
        return;
    if (h->status != NM_CHAT_OK && h->status != NM_CHAT_PENDING &&
        h->conn && !h->error_tapped) {
        h->error_tapped = 1;
        /* Body/protocol-stage failure on an exchange already
         * queued: xchg is the correlation the log already carries. */
        if (h->http_status)
            nm_wire_tap_error_status(h->conn, "protocol", h->error_body,
                                     h->http_status);
        else
            nm_wire_tap_error(h->conn, "body", h->error_body);
    }
    if (h->conn) {
        /* The pool owns the verdict: a stream that ended at a real
         * framing end is shelved for the next round on the same
         * endpoint; a drop, cancel, capped drain or error closes. */
        nm_connection_release(h->conn);
        h->conn = NULL;
    }
    if (h->sse) {
        nm_sse_free(h->sse);
        h->sse = NULL;
    }
}

/* Feed the SSE parser with bytes from one source (preread stash or
 * the socket), dispatching complete events. Returns 1 when a
 * complete event was dispatched, 0 = need more bytes, -1 = parse
 * error. Every complete event ALSO rides the wire tap (raw SSE
 * stream only — the derived tool-call events are deliberately not
 * recorded; the stream data carries them). */
static int feed_and_dispatch(NmChatStream *st, const char *data, size_t len)
{
    if (len == 0 || st->done || st->saw_done)
        return 0; /* stream finished (fatal error) or [DONE] seen:
                   * nothing more is dispatched. After [DONE] the bytes
                   * still drain — the trailer section is read for the
                   * response metadata, not for events. */
    NmSseEvent ev;
    int r = nm_sse_feed(st->sse, data, len, &ev);
    while (r == 1) {
        nm_wire_tap_stream_event(st->conn, ev.event, ev.data,
                                 strlen(ev.data));
        handle_event(st, ev.data, strlen(ev.data));
        if (st->done || st->saw_done)
            break;
        r = nm_sse_feed(st->sse, "", 0, &ev);
    }
    return r;
}

/* The framing tail: everything after [DONE]. The content is complete
 * the moment the marker is dispatched, but a chunked response is not —
 * the 0-chunk terminator and the trailer section are still owed, and a
 * server that computes a trailer after the marker sends it in a LATER
 * segment. Read what is buffered; if none of the tail
 * is here yet, arm the budget (once) and return PENDING — the wait
 * hook (nm_openai_chat_wait_ms) gives the loop the deadline, the fd
 * gives it the bytes, and neither blocks.
 *
 * However the tail ends, the round is OK, because the answer has
 * already been delivered:
 *   - framing end (n == 0): the terminator and trailer section are in
 *     the transport's header store — the savings figure is captured;
 *   - a hard read error (n < 0, not would-block): a peer that drops
 *     the socket instead of terminating the chunk. A framing fault
 *     AFTER a complete answer is telemetry for the wire recorder, not
 *     a failed turn — the truncation verdict in chat_step keeps it
 *     that way by refusing to classify a saw_done stream as cut;
 *   - the budget spent: complete without the figure, exactly what a
 *     client that does not wait reports.
 * Only a stream that never saw [DONE] (and never reported a
 * finish_reason) can be truncated; see the verdict in chat_step. */
static NmChatStatus tail_step(NmChatStream *st)
{
    /* Only a CHUNKED response can carry a trailer section. A length- or
     * EOF-delimited body has nothing after its last byte but the
     * connection's close, and waiting for THAT would hand the round's
     * end to the peer's teardown schedule — a completed answer is
     * complete the moment it ends. Return immediately, exactly what
     * the pre-tail client did. */
    if (!st->conn || !nm_response(st->conn)->chunked)
        return NM_CHAT_OK;
    char sink[512];
    for (;;) {
        long n = nm_read_body(st->conn, sink, sizeof(sink));
        if (n > 0)
            continue; /* tail bytes: the transport retains the trailer
                       * lines as response headers; the sink discards
                       * the rest, and the saw_done guard in
                       * feed_and_dispatch keeps the SSE parser out
                       * of all of it */
        if (n == 0)
            return NM_CHAT_OK; /* framing end: the tail is complete */
        if (n != NM_READ_WOULD_BLOCK)
            return NM_CHAT_OK; /* read error in the tail: the answer
                                * stands, the figure is abandoned */
        if (!st->in_tail) {
            st->in_tail = 1;
            st->tail_deadline = nm_monotonic_seconds() +
                                (double)NM_CHAT_TAIL_BUDGET_MS / 1000.0;
        }
        if (nm_monotonic_seconds() >= st->tail_deadline)
            return NM_CHAT_OK;  /* budget spent: no figure, no stall */
        return NM_CHAT_PENDING; /* bytes or budget, whichever wakes */
    }
}

/* One step: drain everything the transport can hand over right now,
 * feeding the SSE parser and dispatching every complete event.
 *
 * Draining to quiescence is the contract the callers rely on. A step
 * is driven by *socket* readiness (the TUI's event loop, the ask
 * pump's select), so a step that returns with bytes still buffered
 * strands them: the wakeup that announced them is already spent, and
 * nothing left to read means nothing left to wake the loop — the
 * streaming stall. The Windows symptom is sharpest because the last
 * wakeup is the peer's FD_CLOSE, which WSAEnumNetworkEvents consumes
 * once: the server's closing burst (finish_reason, `[DONE]`, the
 * chunked terminator) sat in nevermore's TLS/chunk buffers with the
 * loop waiting forever (live-probed: 33 extra steps drained the last
 * 540 bytes and completed the stream).
 *
 * So PENDING means exactly "no more input is immediately available",
 * which is the only state in which waiting on the fd is honest — with
 * one exception: a stream past [DONE] owes only the framing tail, and
 * its PENDING means "waiting for the terminator or the tail budget"
 * (tail_step). The budget is the tail's own wakeup, reported through
 * nm_openai_chat_wait_ms, because a server that never terminates
 * the chunk signals nothing an fd wait could ever see.
 *
 * Returns NM_CHAT_PENDING, NM_CHAT_OK (stream complete), or an error. */
static NmChatStatus stream_one_step(NmChatStream *st)
{
    /* Body bytes stashed by the head check (their consumer was not
     * known when they arrived): feed them first, then the socket. */
    if (st->preread_len) {
        st->traffic = 1; /* these bytes moved this stream */
        size_t take = st->preread_len;
        st->preread_len = 0;
        int r = feed_and_dispatch(st, st->preread, take);
        if (r < 0) {
            st->status = NM_CHAT_ERR_PARSE;
            return NM_CHAT_ERR_PARSE;
        }
        if (st->done) /* a fatal event rode the head-adjacent bytes */
            return st->status;
    }

    /* [DONE] seen (and the preread stash, which may itself carry the
     * marker, is consumed): nothing but the framing tail can remain,
     * and tail_step owns every step from here. The hoist matters: the
     * read loop below answers a would-block socket with PENDING —
     * "waiting on the fd is the only honest wait" — and a tail left
     * to that answer would wait on the fd FOREVER (a server that never
     * sends the terminator signals nothing), its budget never
     * consulted. The tail's own deadline is the honest wait instead. */
    if (st->saw_done)
        return tail_step(st);

    for (;;) {
        long n = nm_read_body(st->conn, st->rbuf, READ_BUF_CAP);
        if (n == NM_READ_WOULD_BLOCK)
            return NM_CHAT_PENDING; /* drained: the fd is the only wait */
        if (n < 0) {
            st->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(st->error_body, sizeof(st->error_body), "%s",
                     nm_connection_last_error(st->conn));
            st->error_len = strlen(st->error_body);
            return NM_CHAT_ERR_TRANSPORT;
        }
        if (n == 0)
            return NM_CHAT_OK; /* body complete: framing done or EOF
                                  (a truncated stream is the caller's
                                  status check, not a stall) */

        int r = feed_and_dispatch(st, st->rbuf, (size_t)n);
        st->traffic = 1;
        if (r < 0) {
            st->status = NM_CHAT_ERR_PARSE;
            return NM_CHAT_ERR_PARSE;
        }
        /* A fatal event (a provider error object) finished the stream
         * outright: return its status, do not keep draining. */
        if (st->done)
            return st->status;
        /* [DONE]: the content is complete; the framing tail (the
         * chunked terminator + trailer section, where a streamed
         * is all that
         * can still arrive. The dispatch guard above keeps the SSE
         * parser out of the tail bytes; tail_step owns the bounded,
         * fd-driven wait for them. */
        if (st->saw_done)
            return tail_step(st);
        /* Bytes arrived: loop for the next read, which returns
         * would-block (or 0) the moment the transport is drained. */
    }
}

/* Pull bytes until the response head completes (or stalls), WITHOUT
 * feeding the SSE parser: body bytes that ride along with the
 * head-completing read go to the preread stash, because their
 * consumer (SSE parser vs error-body capture) is decided by the
 * head's status/content-type verdict — the very next thing
 * chat_step does. This is the fix for the whole-response-in-one-
 * read race: a 401's body arrived before the verdict, and feeding
 * it to the SSE parser lost it.
 *
 * Returns NM_CHAT_PENDING (head still incomplete), NM_CHAT_OK (head
 * complete — check nm_response), or an error. */
static NmChatStatus head_pull_step(NmChatStream *st)
{
    if (st->preread_len) {
        /* A previous call completed the head and stashed the body;
         * there is nothing more to do here. */
        return NM_CHAT_OK;
    }
    long n = nm_read_body(st->conn, st->rbuf, READ_BUF_CAP);
    /* The head may complete INSIDE a read that then reports
     * would-block (its bytes were consumed by the transport's head
     * parser): a fresh head is wire traffic all the same. */
    if (nm_response(st->conn)->status != 0)
        st->traffic = 1;
    if (n == NM_READ_WOULD_BLOCK)
        return NM_CHAT_PENDING;
    if (n < 0) {
        st->status = NM_CHAT_ERR_TRANSPORT;
        snprintf(st->error_body, sizeof(st->error_body), "%s",
                 nm_connection_last_error(st->conn));
        st->error_len = strlen(st->error_body);
        return NM_CHAT_ERR_TRANSPORT;
    }
    if (n > 0) {
        /* nm_read_body parses the head transparently: any bytes it
         * returned AFTER the head are body bytes — stash them. */
        st->traffic = 1;
        memcpy(st->preread, st->rbuf, (size_t)n);
        st->preread_len = (size_t)n;
        return NM_CHAT_OK;
    }
    /* n == 0: EOF. EOF before any head: dead connection. A complete
     * head with a connection-close-framed empty body is also n == 0,
     * but that returns OK with resp->status != 0 first (the head
     * landed in an earlier call, or in this one's scratch parse). */
    const NmResponse *resp = nm_response(st->conn);
    if (resp->status == 0) {
        st->status = NM_CHAT_ERR_TRANSPORT;
        snprintf(st->error_body, sizeof(st->error_body),
                 "connection closed before a response arrived");
        st->error_len = strlen(st->error_body);
        return NM_CHAT_ERR_TRANSPORT;
    }
    return NM_CHAT_OK;
}

/* ---------------------------------------------------------------- */
/* Public: chat + models                                            */
/* ---------------------------------------------------------------- */

/* Bounded append to a half-composed message. ERROR_BODY_MAX is
 * deliberately larger than NM_CHAT_MSG_MAX (the body keeps the "too
 * long" marker so the diagnostic says what was dropped); the message
 * therefore clips the body rather than letting the formatter
 * implicitly truncate the whole composed string. */
static void message_append(char *message, size_t cap, const char *text)
{
    size_t n = strlen(message);
    if (n + 1 >= cap)
        return;
    size_t room = cap - 1 - n;
    size_t len = strlen(text);
    if (len > room)
        len = room;
    memcpy(message + n, text, len);
    message[n + len] = '\0';
}

/* Publish the stream's failure state into a result (always-set
 * contract: message is composed per status class). result may be
 * NULL (a step driven without a result out). */
static void result_publish(const NmChatStream *h, NmChatResult *result)
{
    if (!result)
        return;
    result->status = h->status;
    result->http_status = h->http_status;
    result->message[0] = '\0';
    /* The round's finish reason rides every publish (it is a fact about
     * the completed round, not about an error class); a stream that
     * never reported one publishes "" — never reported, not "stop". */
    snprintf(result->finish_reason, sizeof(result->finish_reason), "%s",
             h->finish_reason);
    /* The upstream's own word for the same moment, on the same terms:
     * "" when the wire reported none. */
    snprintf(result->native_finish_reason, sizeof(result->native_finish_reason),
             "%s", h->native_finish_reason);
    /* Provider response metadata: the round's served upstream and tier
     * (D6) and, on a non-2xx envelope, the upstream refusal's facts
     * (§11), captured whatever the keys say — the notice's key gates
     * the LINE, never the capture. Empty = the wire reported none, and
     * then the source name is empty too: the meta records a REPORT,
     * not a provider's willingness to report. All-empty when the
     * provider reports none. */
    memset(&result->meta, 0, sizeof(result->meta));
    result->meta.refusal_byok = -1;
    if (h->served_provider[0] || h->service_tier[0] ||
        h->refusal_provider[0] || h->refusal_code[0] ||
        h->refusal_byok >= 0) {
        snprintf(result->meta.source, sizeof(result->meta.source), "%s",
                 h->source);
        snprintf(result->meta.served_provider,
                 sizeof(result->meta.served_provider), "%s",
                 h->served_provider);
        snprintf(result->meta.service_tier, sizeof(result->meta.service_tier),
                 "%s", h->service_tier);
        snprintf(result->meta.refusal_provider,
                 sizeof(result->meta.refusal_provider), "%s",
                 h->refusal_provider);
        snprintf(result->meta.refusal_code,
                 sizeof(result->meta.refusal_code), "%s", h->refusal_code);
        result->meta.refusal_byok = h->refusal_byok;
    }
    switch (h->status) {
    case NM_CHAT_OK:
    case NM_CHAT_PENDING:
        return;
    case NM_CHAT_ERR_AUTH:
        snprintf(result->message, sizeof(result->message),
                 "auth rejected (HTTP %d): ", h->http_status);
        message_append(result->message, sizeof(result->message),
                       *h->error_body ? h->error_body
                                      : "no error body returned");
        break;
    case NM_CHAT_ERR_HTTP:
        snprintf(result->message, sizeof(result->message), "HTTP %d: ",
                 h->http_status);
        message_append(result->message, sizeof(result->message),
                       *h->error_body ? h->error_body
                                      : "no error body returned");
        break;
    case NM_CHAT_ERR_TRANSPORT:
        message_append(result->message, sizeof(result->message),
                       *h->error_body ? h->error_body
                                      : "connection failed");
        break;
    case NM_CHAT_ERR_PARSE:
        snprintf(result->message, sizeof(result->message),
                 "malformed response: ");
        message_append(result->message, sizeof(result->message),
                       *h->error_body ? h->error_body
                                      : "not valid SSE/JSON");
        break;
    }
}

NmChatStream *nm_openai_chat_begin(const NmOpenaiEndpoint *ep,
                                   const NmChatRequest *req, NmChatResult *err)
{
    if (err) {
        err->status = NM_CHAT_OK;
        err->http_status = 0;
        err->message[0] = '\0';
    }
    if (!ep || !req || !req->model) {
        if (err) {
            err->status = NM_CHAT_ERR_PARSE;
            snprintf(err->message, sizeof(err->message),
                     "internal: bad request (missing %s)",
                     !ep ? "endpoint" : "model");
        }
        return NULL;
    }

    char host[256];
    int port;
    NmTransportMode mode;
    if (nm_openai_split_base_url(ep->base_url, host, sizeof(host), &port, &mode) != 0) {
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message),
                     "bad base url '%s' (expected http:// or https://)",
                     ep->base_url ? ep->base_url : "(null)");
        }
        return NULL;
    }

    /* Compose + queue (the async transport seam, N2): non-blocking
     * connect in flight, request serialized into the connection's
     * owned buffer. NO blocking before returning — the connect/send
     * phases are driven by chat_step, which the event loop calls on
     * writability. The stream handle owns the connection from here.
     *
     * ACQUIRE LAST: the body, the stream and the headers are built
     * first, so the only failure after the acquire is the queue —
     * "the begin-failure paths release" is then a single path, not a
     * rule four sites have to remember. */
    char *body = compose_body(ep, req);
    if (!body) {
        if (err) {
            err->status = NM_CHAT_ERR_PARSE;
            snprintf(err->message, sizeof(err->message),
                     "internal: could not compose the request body");
        }
        return NULL;
    }

    /* The local body-cap refusal: the provider's own ceiling is a wire
     * fact (ep->max_request_body, 0 = unknown/no cap). Refuse HERE —
     * before headers, connection or queue — so an oversized body never
     * leaves the process and the user gets the size, the cap and the way
     * out instead of the provider's opaque error, which reads like a
     * transport failure and never succeeds on retry (ollama cloud:
     * 400 "failed to read request body", byte-exact at 32 MiB,
     * docs/OLLAMA-CLOUD-API.md §6.19). The bound is not the policy: the
     * image_live shrinker still owns keeping bodies small; this only
     * makes crossing its ceiling a readable sentence. */
    if (ep->max_request_body != 0) {
        size_t body_len = strlen(body);
        if (body_len > ep->max_request_body) {
            char got[24], lim[24];
            nm_size_text(body_len, got, sizeof(got));
            nm_size_text(ep->max_request_body, lim, sizeof(lim));
            free(body);
            if (err) {
                err->status = NM_CHAT_ERR_TRANSPORT;
                snprintf(err->message, sizeof(err->message),
                         "request body of %s exceeds this provider's %s "
                         "request-body limit — drop image attachments or "
                         "lower image_live, or start a fresh chat (/new)",
                         got, lim);
            }
            return NULL;
        }
    }

    /* Headers: one builder shared with the fetch path — Content-Type,
     * auth, provider extras, User-Agent (nevermore as itself). The
     * auth value is marked secret at its construction site (the
     * redaction seam) and sized exactly, so a long key cannot be
     * truncated; the set is freed after the queue copied it. */
    NmRequestHeaders hs;
    if (request_headers_build(&hs, 1, ep->auth_header, ep->api_key,
                              ep->extra_headers, ep->n_extra_headers,
                              ep->user_agent) != 0) {
        free(body);
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message), "out of memory");
        }
        return NULL;
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/chat/completions",
             url_path_prefix(ep->base_url));

    NmChatStream *st = calloc(1, sizeof(*st));
    if (!st) {
        request_headers_free(&hs);
        free(body);
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message),
                     "out of memory");
        }
        return NULL;
    }
    st->on_delta = req->on_delta;
    st->on_usage = req->on_usage;
    st->userdata = req->userdata;
    st->parse_openrouter_meta = ep->parse_openrouter_meta;
    st->refusal_byok = -1;
    if (ep->provider && ep->provider->name)
        snprintf(st->source, sizeof(st->source), "%s", ep->provider->name);
    st->status = NM_CHAT_OK;
    st->sse = nm_sse_new();
    if (!st->sse) {
        request_headers_free(&hs);
        free(body);
        free(st);
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message),
                     "out of memory (SSE parser)");
        }
        return NULL;
    }

    /* The pool: an idle, handshaken connection for this endpoint comes
     * out ready to queue; anything else dials fresh (non-blocking, as
     * before). */
    NmConnectInfo ci;
    NmConnection *conn = nm_connection_acquire(host, port, mode, &ci);
    if (!conn) {
        request_headers_free(&hs);
        free(body);
        nm_sse_free(st->sse);
        free(st);
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message), "%s", ci.detail);
        }
        return NULL;
    }
    st->conn = conn;

    /* Queue the request; the connect/send phases drain inside
     * chat_step. The stream is returned in CONNECTING (or SENDING, on
     * a reused connection). */
    NmTransportStatus rs = nm_request_queue(conn, "POST", path, hs.hdrs,
                                            hs.n, body, strlen(body));
    request_headers_free(&hs);
    free(body);
    /* PENDING is progress, not failure: a connected socket's request is
     * drained by the queue itself, so this can only come back when the
     * send buffer had no room (a real event to wait for) or a stale
     * reuse redialled — the stream's steps drive both. */
    if (rs != NM_TRANSPORT_OK && rs != NM_TRANSPORT_PENDING) {
        if (err) {
            err->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(err->message, sizeof(err->message),
                     "could not queue the request: %s",
                     nm_connection_last_error(conn));
        }
        /* The one failure past the acquire: the queue. Release, not
         * close — a queued-and-failed connection is never reusable,
         * so release closes it; and if the pool ever grows a smarter
         * verdict, this is still the right verb. */
        nm_connection_release(conn);
        nm_sse_free(st->sse);
        free(st);
        return NULL;
    }
    return st;
}

/* Error-body drain (non-SSE response): pull what's ready into the
 * capped error buffer. Returns 1 while more bytes may follow (the
 * caller reports PENDING), 0 when the body is complete/capped. */
static int error_drain_step(NmChatStream *h)
{
    /* Body bytes stashed by the head check arrive here first. */
    if (h->preread_len) {
        size_t take = h->preread_len;
        if (take > ERROR_BODY_MAX - 1 - h->error_len)
            take = ERROR_BODY_MAX - 1 - h->error_len;
        memcpy(h->error_body + h->error_len, h->preread, take);
        h->error_len += take;
        h->preread_len = 0;
        if (h->error_len >= ERROR_BODY_MAX - 1)
            return 0; /* capped: enough for a diagnostic */
    }
    for (;;) {
        long n = nm_read_body(h->conn, h->rbuf, READ_BUF_CAP);
        if (n == NM_READ_WOULD_BLOCK)
            return 1;
        if (n <= 0)
            return 0;
        h->traffic = 1;
        if (h->error_len < ERROR_BODY_MAX - 1) {
            size_t take = (size_t)n;
            if (take > ERROR_BODY_MAX - 1 - h->error_len)
                take = ERROR_BODY_MAX - 1 - h->error_len;
            memcpy(h->error_body + h->error_len, h->rbuf, take);
            h->error_len += take;
        }
        if (h->error_len >= ERROR_BODY_MAX - 1)
            return 0; /* capped: enough for a diagnostic */
    }
}

/* Fold the upstream-refusal facts out of a non-2xx error envelope
 * (OpenRouter's `error.metadata`, docs/OPENROUTER-API.md §11) into the
 * stream's meta. ONE parse, here, off the same captured body the
 * message carries: the label later reads these fields, so the display
 * path never parses the (capped) body again. A body that does not
 * parse (a router-level error, a plain-text proxy page, a capped
 * fragment) folds nothing — the raw body still says what it says. */
static void parse_error_meta(NmChatStream *h)
{
    if (!h->parse_openrouter_meta || h->error_len == 0)
        return;
    const char *err = NULL;
    NmJson *obj = nm_json_parse(h->error_body, h->error_len, &err);
    if (!obj)
        return;
    NmJson *e = nm_json_get(obj, "error");
    NmJson *m = e ? nm_json_get(e, "metadata") : NULL;
    if (m) {
        const char *name = nm_json_str(nm_json_get(m, "provider_name"));
        if (name && *name)
            snprintf(h->refusal_provider, sizeof(h->refusal_provider), "%s",
                     name);
        const char *code = nm_json_str(nm_json_get(m, "provider_error_code"));
        if (code && *code)
            snprintf(h->refusal_code, sizeof(h->refusal_code), "%s", code);
        NmJson *byok = nm_json_get(m, "is_byok");
        if (nm_json_type(byok) == NM_JSON_BOOL)
            h->refusal_byok = nm_json_bool(byok) ? 1 : 0;
    }
    nm_json_free(obj);
}

/* Finish the error result: trim the captured body's outer whitespace
 * (wire framing: error pages end with a trailing newline; a
 * diagnostic message is not a verbatim transcript), NULL-terminate,
 * fold the envelope's refusal metadata, publish to `result`, tear the
 * stream down, return the status. */
static NmChatStatus error_result(NmChatStream *h, NmChatResult *result)
{
    while (h->error_len > 0 &&
           (h->error_body[h->error_len - 1] == '\n' ||
            h->error_body[h->error_len - 1] == '\r' ||
            h->error_body[h->error_len - 1] == ' ' ||
            h->error_body[h->error_len - 1] == '\t'))
        h->error_len--;
    h->error_body[h->error_len] = '\0';
    parse_error_meta(h);
    h->done = 1;
    result_publish(h, result);
    stream_teardown(h);
    return h->status;
}

static NmChatStatus chat_step_impl(NmChatStream *h, NmChatResult *result)
{
    if (result) {
        result->status = NM_CHAT_OK;
        result->http_status = 0;
        result->message[0] = '\0';
        result->finish_reason[0] = '\0';
        result->native_finish_reason[0] = '\0';
        memset(&result->meta, 0, sizeof(result->meta));
        result->meta.refusal_byok = -1;
    }
    if (!h) {
        if (result) {
            result->status = NM_CHAT_ERR_PARSE;
            snprintf(result->message, sizeof(result->message),
                     "internal: stepped a NULL stream");
        }
        return NM_CHAT_ERR_PARSE;
    }
    if (h->done) {
        result_publish(h, result);
        return h->status;
    }

    /* Drive the transport phase machine first (async connect/send,
     * N2): the request is not on the wire until this returns OK at
     * the READING phase. PENDING = still connecting/sending; the
     * caller steps again per the interest bits. */
    if (h->conn) {
        NmTransportStatus ts = nm_connection_step(h->conn);
        if (ts == NM_TRANSPORT_PENDING)
            return NM_CHAT_PENDING;
        if (ts != NM_TRANSPORT_OK) {
            h->done = 1;
            h->status = NM_CHAT_ERR_TRANSPORT;
            snprintf(h->error_body, sizeof(h->error_body), "%s",
                     nm_connection_last_error(h->conn));
            h->error_len = strlen(h->error_body);
            result_publish(h, result);
            stream_teardown(h);
            return NM_CHAT_ERR_TRANSPORT;
        }
    }

    /* Error-body drain (non-SSE response): continue where the first
     * step left off; would-block means the rest arrives later. */
    if (h->error_mode) {
        if (error_drain_step(h))
            return NM_CHAT_PENDING;
        return error_result(h, result);
    }

    /* First step: the response head. It may still be incomplete
     * (PENDING until the blank line lands); once complete, validate
     * status + content-type, and on non-SSE switch to error mode.
     * The pull never feeds the SSE parser: body bytes riding the
     * head-completing read are stashed (preread) until the verdict
     * decides their consumer — a 401's body must reach the error
     * capture, not the SSE parser. */
    if (!h->head_checked && h->conn) {
        const NmResponse *resp = nm_response(h->conn);
        if (resp->status == 0) {
            NmChatStatus s = head_pull_step(h);
            if (s == NM_CHAT_PENDING)
                return NM_CHAT_PENDING; /* head still incomplete */
            if (s != NM_CHAT_OK) {
                /* Fatal during the head pull: same treatment as the
                 * SSE body path below (fill result, teardown). */
                h->done = 1;
                h->status = s;
                result_publish(h, result);
                stream_teardown(h);
                return s;
            }
            resp = nm_response(h->conn);
            if (resp->status == 0) {
                /* EOF before a parsable head: dead connection. */
                h->done = 1;
                h->status = NM_CHAT_ERR_TRANSPORT;
                result_publish(h, result);
                stream_teardown(h);
                return NM_CHAT_ERR_TRANSPORT;
            }
        }
        h->head_checked = 1;
        if (resp->status < 200 || resp->status >= 300 ||
            !resp->content_type ||
            strncmp(resp->content_type, "text/event-stream", 17) != 0) {
            h->error_mode = 1;
            h->status = (resp->status == 401 || resp->status == 403)
                            ? NM_CHAT_ERR_AUTH
                            : NM_CHAT_ERR_HTTP;
            h->http_status = resp->status;
            if (error_drain_step(h))
                return NM_CHAT_PENDING;
            return error_result(h, result);
        }
    }

    /* SSE body: pull what's ready. */
    NmChatStatus s = stream_one_step(h);
    if (s == NM_CHAT_OK) {
        /* Complete stream. stream_one_step returns OK either because
         * the TRANSPORT reached its framing end (nm_read_body == 0) or
         * because `[DONE]` was seen and the transport's already-buffered
         * tail (the chunked terminator + trailer section) was drained.
         * What "complete"
         * means for the CONTENT:
         *
         *  - `[DONE]` was seen (h->saw_done), the OpenAI-compatible
         *    marker almost every provider sends; or
         *  - the transport ended the body at a real framing
         *    boundary with a finish_reason chunk already delivered.
         *    `[DONE]` is *not* universal on the OpenAI-compatible
         *    wire: OpenCode Go's minimax-m3 sends finish_reason +
         *    a choices-empty usage chunk — the round's cost rides
         *    inside it as a JSON number since the 2026-12-05
         *    re-probe, where a separate `{"choices":[],"cost":…}`
         *    event trailed it — and then the chunked end, no
         *    `[DONE]` ever (live-probed; see docs/OPENCODE-API.md).
         *    Flagging that as a truncation
         *    failed an otherwise perfect turn *after* the answer
         *    had rendered (the chat_app prints the error at
         *    turn end, so the user sees correct output followed by
         *    "chat failed").
         *
         * EOF with neither is still a truncated stream: deliver
         * what arrived but flag the transport condition. */
        if (!h->saw_done && !h->finished) {
            h->status = NM_CHAT_ERR_TRANSPORT;
            /* Prefer the transport's specific truncation detail
             * (byte counts); the generic note is the fallback. */
            const char *d = *h->error_body ? h->error_body
                                           : nm_connection_last_error(h->conn);
            snprintf(h->error_body, sizeof(h->error_body), "%s",
                     *d ? d : "stream ended before [DONE]");
            h->error_len = strlen(h->error_body);
        }
        h->done = 1;
        stream_finish(h);
        result_publish(h, result);
        stream_teardown(h);
        return h->status;
    }
    if (s != NM_CHAT_PENDING) {
        /* Fatal mid-stream error. */
        h->done = 1;
        h->status = s;
        result_publish(h, result);
        stream_teardown(h);
    }
    return s;
}

/* The step's public half: clears the stream's per-step traffic flag,
 * runs the impl, publishes the flag into the result (NmChatResult
 * .traffic — the agent's inactivity deadline resets on wire BYTES,
 * so a generation gap bridged by keep-alive comments is never cut).
 * One seam, so the impl's many return points cannot forget it. */
NmChatStatus nm_openai_chat_step(NmChatStream *h, NmChatResult *result)
{
    if (h)
        h->traffic = 0;
    NmChatStatus s = chat_step_impl(h, result);
    if (result)
        result->traffic = h ? h->traffic : 0;
    return s;
}

NmSource nm_openai_chat_source(NmChatStream *h)
{
    NmSource none = { -1, 0, nm_socket_source_kind() };
    if (!h || !h->conn)
        return none;
    return nm_connection_source(h->conn);
}

int nm_openai_chat_wait_ms(NmChatStream *h)
{
    /* The framing tail owns the wait while it is owed: the tail budget
     * is the deadline, and 0 means spent — the next step completes the
     * round with whatever the tail delivered (see tail_step). nm_until_ms
     * rounds up and clamps, so a sub-millisecond remainder reads 1 ms,
     * never a 0 that would spin the tick while the budget is unspent. */
    if (h && h->in_tail)
        return nm_until_ms(h->tail_deadline);
    if (!h || !h->conn)
        return -1;
    return nm_connection_wait_ms(h->conn);
}

int nm_openai_chat_finishing(NmChatStream *h)
{
    /* Armed exactly when the tail is owed (tail_step arms it at the
     * first would-block after [DONE]); before that, the round is still
     * producing content and the silence clock keeps its authority. */
    return h ? h->in_tail : 0;
}

void nm_openai_chat_end(NmChatStream *h)
{
    if (!h)
        return;
    stream_teardown(h);
    /* Cancelled or already-torn-down: tool calls still owned by the
     * client (never delivered) are freed here. */
    nm_tool_calls_free(h->tool_calls, h->n_tool_calls);
    h->tool_calls = NULL;
    free(h->rdetails);
    h->rdetails = NULL;
    h->rdetails_len = 0;
    h->rdetails_cap = 0;
    free(h);
}

/* The blocking drive of the chat seam (nm_drive_run's callbacks). */
typedef struct
{
    NmChatStream *h;
    NmChatResult *result;
} NmChatBlocking;

static int chat_blocking_step(void *vp)
{
    NmChatBlocking *b = vp;
    return nm_openai_chat_step(b->h, b->result) == NM_CHAT_PENDING;
}

static size_t chat_blocking_fill(const void *vp, NmSource *out, size_t cap)
{
    const NmChatBlocking *b = vp;
    if (!cap)
        return 0;
    NmSource s = nm_openai_chat_source(b->h);
    if (s.handle < 0 || !s.flags)
        return 0;
    out[0] = s;
    return 1;
}

static int chat_blocking_wait_ms(const void *vp)
{
    const NmChatBlocking *b = vp;
    return nm_openai_chat_wait_ms(b->h);
}

NmChatResult nm_openai_chat(const NmOpenaiEndpoint *ep,
                            const NmChatRequest *req)
{
    NmChatResult r = { 0 };
    NmChatStream *h = nm_openai_chat_begin(ep, req, &r);
    if (!h)
        return r;
    NmChatBlocking cb = { h, &r };
    NmDrive drive = { &cb, chat_blocking_step, chat_blocking_fill,
                      chat_blocking_wait_ms, NULL };
    nm_drive_run(&drive);
    nm_openai_chat_end(h);
    return r;
}

/* ---------------------------------------------------------------- */
/* Async one-shot JSON fetch (the catalog seam's engine)             */
/* ---------------------------------------------------------------- */

/* A catalog is a document, not a stream: one bounded body buffer. */
#define NM_FETCH_BODY_MAX (4u * 1024u * 1024u)
/* Per-request INACTIVITY bound (the old recv timeout's role): a peer
 * that answers the connection and then goes SILENT fails this request
 * instead of stalling its caller. Per request, not per fetch — ollama's
 * catalog is one GET plus one POST per model, and each of those is
 * entitled to its own budget.
 *
 * It bounds the exchange, not the connection: the clock starts when the
 * request goes on the wire (nm_fetch_step) and also covers a send phase
 * that makes no progress (a peer whose window is closed). The connect
 * walk and the TLS handshake that precede it have their own budgets
 * (the per-address `connect_timeout`, the `handshake_timeout`), and
 * arming this constant at nm_fetch_begin silently OVERRODE them: a cold
 * connect that spent an address budget on a black-holed address, or a
 * slow handshake, failed the fetch before the peer had been asked
 * anything. The background
 * catalog warm has no retry, so that failure was permanent — the gauge's
 * denominator read `-` for the whole session.
 *
 * It is an INACTIVITY budget, not a total one — the same rule the chat
 * stream's `timeout` follows ("a stream that keeps producing deltas is
 * never cut"). It used to be a TOTAL response budget: the clock ran
 * from the request to the last body byte, so a peer that was merely
 * SLOW was indistinguishable from a peer that was HUNG. The OpenRouter
 * catalog measured ~790 KB in 2.0-2.7 s at the 2026-10-23 probe (the
 * server generated it per request; the link was not the limit), so the
 * 2 s total budget landed the fetch exactly ON the line: the live
 * catalog degraded to the three-row static table in 3 of 20 live runs,
 * SILENTLY (no error, no hint — the gauge's denominator read `-` and
 * every capability claim read "unknown"). The clock now RESETS on
 * progress (every body byte), so a body that keeps arriving is never
 * cut, and only a peer that goes quiet for the whole window is given
 * up on. The 2026-12-05 re-probe moved the wire — the Cloudflare edge
 * now caches the catalog (~907 KB in 0.2-0.4 s) — but a stale
 * revalidate or a miss puts the generation cost back on the round, so
 * the inactivity rule stays: it is sized for the slow case, not the
 * fast one.
 *
 * The window is the silence budget, so it is sized for the slowest
 * observed peer rather than the fastest: the ollama cloud answers
 * /api/show with ~1.1 s of think time before its first byte, and the
 * catalog's peers are all "one response, then silence". */
#define NM_FETCH_IDLE_TIMEOUT_MS 5000

struct NmFetchStream
{
    NmConnection *conn;
    char *body; /* owned response body (grown geometrically) */
    size_t len, cap;
    size_t max_body; /* the body cap (0 = the default) */
    char **keep;     /* the members to build (owned copies) */
    size_t n_keep;
    NmJson *doc;     /* parsed; owned until taken or freed by end */
    double deadline; /* monotonic seconds; 0 = none */
    int on_wire;     /* the request reached the wire (READING): the
                      * response window started */
    int terminal;    /* 1 once the status is OK or ERR */
    int ok;
    /* The response facts, snapshotted at the terminal release: the
     * connection may be reused by the next exchange the moment it is
     * shelved, and the accessors (credit.c reads the status and
     * Retry-After after the step) keep serving from here. */
    int http_status;
    NmResponseHeader hdrs[NM_RESPONSE_HEADERS_MAX];
    size_t n_hdrs;
};

/* The fetch's terminal release: snapshot the response facts first
 * (the accessors serve them after the step), then hand the connection
 * back — the pool shelves it when the exchange was reusable, and it
 * may serve the next exchange the moment it is. Called by fetch_fail
 * (every error path) and at the OK terminal; nm_fetch_end keeps the
 * defensive release for a non-terminal teardown. */
static void fetch_release(NmFetchStream *f)
{
    if (!f || !f->conn)
        return;
    const NmResponse *resp = nm_response(f->conn);
    f->http_status = resp ? resp->status : 0;
    f->n_hdrs = nm_response_headers_copy(f->conn, f->hdrs,
                                         NM_RESPONSE_HEADERS_MAX);
    nm_connection_release(f->conn);
    f->conn = NULL;
}

/* Mark the fetch terminal-failed. The reason is not kept: no caller
 * has ever surfaced one (the providers discarded nm_fetch_json's
 * *err), and the wire recorder owns diagnostics. */
static void fetch_fail(NmFetchStream *f)
{
    f->terminal = 1;
    f->ok = 0;
    fetch_release(f);
}

/* The fetch's own begin: the common path of the two shapes (a catalog
 * list, a catalog document). `keep` names the top-level members worth
 * BUILDING (NULL = build them all); the names are COPIED, so the
 * caller's array need not outlive the fetch. `max_body` overrides the
 * body cap (0 = the default). */
static NmFetchStream *fetch_begin_common(const char *base_url,
                                         const char *method,
                                         const char *path,
                                         const char *auth_header,
                                         const char *api_key,
                                         const NmExtraHeader *extra,
                                         size_t n_extra, const char *body,
                                         size_t max_body,
                                         const char *const *keep,
                                         size_t n_keep)
{
    if (!base_url || !*base_url)
        return NULL;
    char host[256];
    int port;
    NmTransportMode mode;
    if (nm_openai_split_base_url(base_url, host, sizeof(host), &port,
                                 &mode) != 0)
        return NULL;

    /* Non-blocking connect via the POOL: a matching idle connection
     * inside the window is reused (already handshaken, xchg keeps
     * counting); anything else dials fresh. The caller drives it
     * (step + source). */
    NmConnectInfo ci;
    NmConnection *conn = nm_connection_acquire(host, port, mode, &ci);
    if (!conn)
        return NULL;

    NmFetchStream *f = calloc(1, sizeof(*f));
    if (!f) {
        nm_connection_release(conn);
        return NULL;
    }
    f->conn = conn;
    f->max_body = max_body;
    /* The response deadline is armed by the first step that puts the
     * request on the wire (nm_fetch_step): the connect + handshake that
     * precede it are the transport's own budgets to bound. */
    f->deadline = 0;

    /* The keep set: the names are copied into the fetch (the parse
     * happens at step time, long after this call returns). */
    if (keep && n_keep) {
        f->keep = calloc(n_keep, sizeof(char *));
        if (!f->keep) {
            nm_connection_release(conn);
            free(f);
            return NULL;
        }
        for (size_t i = 0; i < n_keep; i++) {
            f->keep[i] = strdup(keep[i] ? keep[i] : "");
            if (!f->keep[i]) {
                for (size_t k = 0; k < i; k++)
                    free(f->keep[k]);
                free(f->keep);
                f->keep = NULL;
                nm_connection_release(conn);
                free(f);
                return NULL;
            }
        }
        f->n_keep = n_keep;
    }

    /* Same header set as chat, through the same builder: Content-Type
     * (bodies only), auth (absent for tokenless catalogs (e.g. a
     * tokenless /v1/models) §5), provider extras, + User-Agent. The
     * auth value is marked secret at its construction site (the
     * redaction seam) and sized exactly; freed after the queue. */
    NmRequestHeaders hs;
    if (request_headers_build(&hs, body != NULL, auth_header, api_key,
                              extra, n_extra, NULL) != 0) {
        nm_connection_release(conn);
        for (size_t i = 0; i < f->n_keep; i++)
            free(f->keep[i]);
        free(f->keep);
        free(f);
        return NULL;
    }

    size_t body_len = body ? strlen(body) : 0;
    NmTransportStatus rs =
        nm_request_queue(conn, method, path, hs.hdrs, hs.n, body, body_len);
    request_headers_free(&hs);
    /* PENDING is progress (a full send buffer, or a redial in flight):
     * nm_fetch_step drives it, like the connect/send phases. */
    if (rs != NM_TRANSPORT_OK && rs != NM_TRANSPORT_PENDING) {
        nm_connection_release(conn);
        for (size_t i = 0; i < f->n_keep; i++)
            free(f->keep[i]);
        free(f->keep);
        free(f);
        return NULL;
    }
    return f;
}

NmFetchStream *nm_fetch_begin(const char *base_url, const char *method,
                              const char *path, const char *auth_header,
                              const char *api_key,
                              const NmExtraHeader *extra, size_t n_extra,
                              const char *body)
{
    return fetch_begin_common(base_url, method, path, auth_header, api_key,
                              extra, n_extra, body, 0, NULL, 0);
}

/* The catalog DOCUMENT fetch: a big JSON document of which only a few
 * top-level members are wanted (the model catalog document: 5.9 MB,
 * 230 providers, two of them ours).
 *
 * Two things make it its own shape rather than a catalog list:
 *
 *  - the KEEP SET: the body is parsed with only the named members
 *    built, so the tree is the two members and not 230 — the whole
 *    document is ~50 MB of tree (measured), the kept two are ~1 MB;
 *  - the BODY CAP: the document is bigger than the 4 MiB default, and
 *    it grows with every provider it lists, so the cap is the
 *    caller's (a backstop against a runaway peer, not a budget).
 *
 * The request is tokenless (the document is public) and carries no
 * provider headers: it is another vendor's document, not this
 * provider's API. */
NmFetchStream *nm_fetch_begin_document(const char *base_url, const char *path,
                                       const char *const *keep,
                                       size_t n_keep, size_t max_body)
{
    return fetch_begin_common(base_url, "GET", path, NULL, NULL, NULL, 0,
                              NULL, max_body, keep, n_keep);
}

NmCatalogStatus nm_fetch_step(NmFetchStream *f)
{
    if (!f)
        return NM_CATALOG_ERR;
    if (f->terminal)
        return f->ok ? NM_CATALOG_OK : NM_CATALOG_ERR;

    /* Connect + send phases first (idempotent, PENDING while in
     * flight), then the resumable head/body read. The connect walk and
     * TLS handshake are the transport's budgets (connect_timeout,
     * handshake_timeout). The fetch's own window is the INACTIVITY
     * bound: it starts when the request reaches the wire (READING), and
     * it ALSO bounds the send phase — a peer whose window is closed
     * makes no progress and announces nothing, so SENDING arms the same
     * deadline and re-arms it on each writable wake (progress, not a
     * total). Without it, a stalled send's wait_ms was -1 forever. */
    NmTransportStatus ts = nm_connection_step(f->conn);
    if (ts == NM_TRANSPORT_PENDING) {
        if (nm_connection_phase(f->conn) == NM_CONN_SENDING) {
            double now = nm_monotonic_seconds();
            if (f->deadline > 0 && now >= f->deadline) {
                nm_wire_tap_error(f->conn, "fetch",
                                  "the send window expired (no progress "
                                  "for the whole window)");
                fetch_fail(f);
                return NM_CATALOG_ERR;
            }
            f->deadline =
                now + (double)NM_FETCH_IDLE_TIMEOUT_MS / 1000.0;
        }
        return NM_CATALOG_PENDING;
    }
    if (ts != NM_TRANSPORT_OK) {
        fetch_fail(f);
        return NM_CATALOG_ERR;
    }
    if (!f->on_wire) {
        f->on_wire = 1;
        f->deadline = nm_monotonic_seconds() +
                      (double)NM_FETCH_IDLE_TIMEOUT_MS / 1000.0;
    }

    for (;;) {
        if (f->len >= (f->max_body ? f->max_body : NM_FETCH_BODY_MAX)) {
            fetch_fail(f);
            return NM_CATALOG_ERR;
        }
        if (f->len + 4096 + 1 > f->cap) {
            size_t ncap = f->cap ? f->cap : 8192;
            while (ncap < f->len + 4096 + 1)
                ncap *= 2;
            char *np = realloc(f->body, ncap);
            if (!np) {
                fetch_fail(f);
                return NM_CATALOG_ERR;
            }
            f->body = np;
            f->cap = ncap;
        }
        long n =
            nm_read_body(f->conn, f->body + f->len, f->cap - f->len - 1);
        if (n == NM_READ_WOULD_BLOCK) {
            /* Only a read that found nothing can call the window silent:
             * checking BEFORE the attempt failed a step that woke late
             * with the body already buffered (the gzip head+body-in-
             * one-read shape). */
            if (nm_monotonic_seconds() >= f->deadline) {
                /* The degradation is on the record: the wire log says
                 * the fetch gave up, so a session that fell back to a
                 * degraded value is not a mystery. */
                nm_wire_tap_error(f->conn, "fetch",
                                  "the response budget expired (no bytes for the "
                                  "whole window)");
                fetch_fail(f);
                return NM_CATALOG_ERR;
            }
            return NM_CATALOG_PENDING;
        }
        if (n < 0) {
            fetch_fail(f);
            return NM_CATALOG_ERR;
        }
        if (n == 0)
            break; /* body complete */
        f->len += (size_t)n;
        /* PROGRESS re-arms the inactivity clock: a body that keeps
         * arriving is not a hung peer, however long it takes. The
         * budget is the silence between bytes, not the transfer. */
        f->deadline = nm_monotonic_seconds() +
                      (double)NM_FETCH_IDLE_TIMEOUT_MS / 1000.0;
    }

    /* Head + body are in: status, then parse. */
    const NmResponse *resp = nm_response(f->conn);
    if (!resp || resp->status < 200 || resp->status >= 300) {
        nm_wire_tap_error(f->conn, "protocol", "http error");
        fetch_fail(f);
        return NM_CATALOG_ERR;
    }
    if (f->len == 0) {
        nm_wire_tap_error(f->conn, "fetch", "the response body is empty");
        fetch_fail(f);
        return NM_CATALOG_ERR;
    }

    /* response capture point: a complete non-streaming body (the
     * one-shot fetch paths). */
    nm_wire_tap_response(f->conn, f->body, f->len);

    const char *jerr = NULL;
    /* The parse: the whole body, or — when the fetch carries a keep
     * set — only the named top-level members (the catalog document:
     * 5.9 MB of which two members are wanted). */
    f->doc = f->n_keep ? nm_json_parse_kept(f->body, f->len,
                                            (const char *const *)f->keep,
                                            f->n_keep, &jerr)
                       : nm_json_parse(f->body, f->len, &jerr);
    if (!f->doc) {
        nm_wire_tap_error(f->conn, "fetch",
                          jerr ? jerr : "the response body is not JSON");
        fetch_fail(f);
        return NM_CATALOG_ERR;
    }
    f->terminal = 1;
    f->ok = 1;
    fetch_release(f); /* the OK terminal: snapshot, then hand it back */
    return NM_CATALOG_OK;
}

NmSource nm_fetch_source(NmFetchStream *f)
{
    NmSource none = nm_source_none();
    if (!f || f->terminal || !f->conn)
        return none;
    return nm_connection_source(f->conn);
}

int nm_fetch_wait_ms(const NmFetchStream *f)
{
    if (!f || f->terminal || !f->conn)
        return -1;
    int ms = nm_connection_wait_ms(f->conn);
    if (f->deadline > 0) {
        int left = nm_until_ms(f->deadline);
        if (ms < 0 || left < ms)
            ms = left;
    }
    return ms;
}

NmJson *nm_fetch_take(NmFetchStream *f)
{
    if (!f || !f->terminal || !f->ok)
        return NULL;
    NmJson *doc = f->doc;
    f->doc = NULL; /* ownership moves to the caller */
    return doc;
}

void nm_fetch_end(NmFetchStream *f)
{
    if (!f)
        return;
    /* Terminal steps already released (and snapshotted); this is the
     * defensive path for a teardown before the terminal. */
    if (f->conn)
        nm_connection_release(f->conn);
    if (f->doc)
        nm_json_free(f->doc);
    for (size_t i = 0; i < f->n_keep; i++)
        free(f->keep[i]);
    free(f->keep);
    free(f->body);
    free(f);
}

int nm_fetch_http_status(const NmFetchStream *f)
{
    /* The snapshot: the connection is gone by the time these are
     * read (the terminal release). */
    return f ? f->http_status : 0;
}

/* Case-insensitive header-name match for the snapshot (the same rule
 * nm_response_header applies to the live store). */
static int fetch_hdr_name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return *a == *b;
}

const char *nm_fetch_header(const NmFetchStream *f, const char *name)
{
    if (!f || !name)
        return NULL;
    for (size_t i = 0; i < f->n_hdrs; i++)
        if (fetch_hdr_name_eq(f->hdrs[i].name, name))
            return f->hdrs[i].value;
    return NULL;
}

/* ---------------------------------------------------------------- */
/* A provider's one-request catalog fetch                            */
/* ---------------------------------------------------------------- */

int nm_catalog_fetch_begin(NmCatalogFetch *cf, const NmOpenaiEndpoint *ep,
                           int (*parse)(const NmJson *doc, void *ud),
                           void *ud)
{
    if (!cf || cf->f || !parse || !ep || !ep->base_url || !*ep->base_url)
        return 0;
    NmFetchStream *f = nm_openai_models_begin(ep);
    if (!f)
        return 0;
    cf->f = f;
    cf->parse = parse;
    cf->ud = ud;
    return 1;
}

NmCatalogStatus nm_catalog_fetch_step(NmCatalogFetch *cf)
{
    if (!cf || !cf->f)
        return NM_CATALOG_OK;
    NmCatalogStatus s = nm_fetch_step(cf->f);
    if (s == NM_CATALOG_PENDING)
        return NM_CATALOG_PENDING;
    int ok = 0;
    if (s == NM_CATALOG_OK) {
        NmJson *doc = nm_fetch_take(cf->f);
        if (doc) {
            ok = cf->parse ? cf->parse(doc, cf->ud) : 0;
            nm_json_free(doc);
        }
    }
    nm_fetch_end(cf->f);
    cf->f = NULL;
    return ok ? NM_CATALOG_OK : NM_CATALOG_ERR;
}

NmSource nm_catalog_fetch_source(const NmCatalogFetch *cf)
{
    NmSource none = nm_source_none();
    return cf && cf->f ? nm_fetch_source(cf->f) : none;
}

int nm_catalog_fetch_wait_ms(const NmCatalogFetch *cf)
{
    return cf && cf->f ? nm_fetch_wait_ms(cf->f) : -1;
}

void nm_catalog_fetch_end(NmCatalogFetch *cf)
{
    if (!cf || !cf->f)
        return;
    nm_fetch_end(cf->f);
    cf->f = NULL;
}

NmFetchStream *nm_openai_models_begin(const NmOpenaiEndpoint *ep)
{
    if (!ep || !ep->base_url || !*ep->base_url)
        return NULL;
    char path[512];
    snprintf(path, sizeof(path), "%s/models%s", url_path_prefix(ep->base_url),
             ep->catalog_query ? ep->catalog_query : "");
    return nm_fetch_begin(ep->base_url, "GET", path, ep->auth_header,
                          ep->api_key, ep->extra_headers, ep->n_extra_headers,
                          NULL);
}

/* The blocking drive of a provider's catalog seam (nm_drive_run's
 * callbacks). A PENDING step with neither a source nor a deadline is a
 * stalled provider: end it and report the failure instead of polling
 * forever. */
typedef struct
{
    const NmProvider *p;
    NmCatalogStatus result;
} NmCatalogBlocking;

static int catalog_blocking_step(void *vp)
{
    NmCatalogBlocking *b = vp;
    NmCatalogStatus s = b->p->models_step(b->p);
    if (s != NM_CATALOG_PENDING) {
        b->result = s;
        return 0;
    }
    NmSource src = nm_source_none();
    if (b->p->models_source)
        src = b->p->models_source(b->p);
    int wait = b->p->models_wait_ms ? b->p->models_wait_ms(b->p) : -1;
    if ((src.handle < 0 || !src.flags) && wait < 0) {
        if (b->p->models_end)
            b->p->models_end(b->p);
        b->result = NM_CATALOG_ERR;
        return 0;
    }
    return 1;
}

static size_t catalog_blocking_fill(const void *vp, NmSource *out, size_t cap)
{
    const NmCatalogBlocking *b = vp;
    if (!cap || !b->p->models_source)
        return 0;
    NmSource s = b->p->models_source(b->p);
    if (s.handle < 0 || !s.flags)
        return 0;
    out[0] = s;
    return 1;
}

static int catalog_blocking_wait_ms(const void *vp)
{
    const NmCatalogBlocking *b = vp;
    return b->p->models_wait_ms ? b->p->models_wait_ms(b->p) : -1;
}

NmCatalogStatus nm_catalog_run(const NmProvider *p)
{
    if (!p || !p->models_step)
        return NM_CATALOG_OK;
    NmCatalogBlocking cb = { p, NM_CATALOG_OK };
    NmDrive drive = { &cb, catalog_blocking_step, catalog_blocking_fill,
                      catalog_blocking_wait_ms, NULL };
    nm_drive_run(&drive);
    return cb.result;
}