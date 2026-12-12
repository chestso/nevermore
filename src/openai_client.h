/* openai_client.h - shared OpenAI-compatible wire client (internal)
 *
 * One HTTP+SSE chat-completions client shared by the openai, ollama,
 * and openrouter providers. Only base URL, auth headers, and model
 * catalogs differ between them. Wire behavior is specified in
 * docs/OLLAMA-CLOUD-API.md (Ollama) and docs/OPENROUTER-API.md
 * (OpenRouter).
 *
 * nevermore identifies as itself on every wire surface; no other
 * client's identity string is ever impersonated.
 */

#ifndef NM_OPENAI_CLIENT_H
#define NM_OPENAI_CLIENT_H

#include "identity.h" /* NM_USER_AGENT — the one identity string */
#include "json.h"
#include "provider.h"
#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The User-Agent nevermore identifies as, on every wire surface:
 * chat requests (via NmOpenaiEndpoint.user_agent) and one-shot
 * catalog fetches alike, is NM_USER_AGENT in identity.h — one
 * definition so they cannot drift, and the same string the TUI banner
 * and `--version` render. */

/* Provider-supplied extra request headers on top of the fixed set
 * (Content-Type, auth, User-Agent). Two tiers of one gateway that
 * differ only in a routing header are the motivating case
 * (x-opencode-session); the seam is deliberately a small ordered
 * array, not a header map.
 *
 * Rules (mirror the auth header's redaction contract):
 *  - appended in array order, between the auth header and
 *    User-Agent (UA stays the tail);
 *  - a pair with name == NULL, or value == NULL/empty, is SKIPPED,
 *    never sent empty (empty and absent are equivalent on the wire
 *    for the header this seam was built for);
 *  - `secret` is the wire-recorder redaction marker, marked where
 *    the value is built. The session id is
 *    explicitly not a secret; the flag exists for the next
 *    key-in-a-header provider so it cannot forget.
 *  - n_extra_headers above the cap is a programming error and is
 *    clamped defensively (no allocation). */
#define NM_EXTRA_HEADERS_MAX 4

typedef struct NmExtraHeader
{
    const char *name;  /* borrowed, e.g. "x-opencode-session" */
    const char *value; /* borrowed; NULL/"" => pair skipped */
    int secret;        /* redaction marker (wire_recorder) */
} NmExtraHeader;

/* The reasoning-effort wire shape: how NmChatRequest.reasoning_effort
 * reaches the body. The endpoint's dialect fact (cache_control's
 * precedent) — the provider's builder sets it where the endpoint is
 * born. */
typedef enum
{
    NM_EFFORT_NONE = 0, /* send no effort field, even when set (an
                           unprobed wire: local ollama until probed) */
    NM_EFFORT_TOP,      /* "reasoning_effort": "<level>" — proven on
                           openrouter, ollama:cloud and opencode:go
                           (2026-11-07) */
    NM_EFFORT_OBJECT    /* "reasoning": {"effort": "<level>"} — accepted
                           by openrouter/ollama, REJECTED by
                           opencode:go, so no provider sets it today */
} NmEffortWire;

typedef struct NmOpenaiEndpoint
{
    const char *base_url;    /* e.g. "https://api.openai.com/v1" */
    const char *auth_header; /* e.g. "Authorization: Bearer %s", or NULL */
    const char *api_key;
    const char *user_agent;             /* never NULL */
    const NmExtraHeader *extra_headers; /* may be NULL */
    size_t n_extra_headers;             /* capped at NM_EXTRA_HEADERS_MAX */
    /* Send "stream_options":{"include_usage":true} in the request body so
     * the provider emits a usage chunk while streaming. Off = no
     * stream_options field is sent. The composer decides nothing: this is
     * the provider's wire fact, set where the endpoint is built. */
    int include_usage;
    /* The catalog request's query string ("?limit=1000"), or NULL for
     * none. A provider whose catalog endpoint PAGES its list sets it
     * here: the default page size is the provider's own, and a list
     * that truncates silently is a model nevermore cannot see
     * (OpenRouter's /v1/models documents `limit`, default 500, max
     * 1000). The endpoint is the provider's wire fact, so the query
     * rides with it. The cache seam below is the struct's tail for
     * the same reason: the endpoint's initializers are positional,
     * and a field in the middle of them would shift every one. */
    const char *catalog_query;
    /* Prompt-cache opt-in (docs/OPENROUTER-API.md §10): 0 = send
     * nothing (the shipped behavior, and what every implicit
     * provider wants), 1 = a top-level
     *   "cache_control": { "type": "ephemeral" }
     * (the 5-minute TTL), 2 = the same with "ttl": "1h". The
     * Anthropic-shaped upstreams are the only family that caches on
     * request; a field any other provider ignores is bytes for
     * nothing, so they leave this 0 and their bodies stay
     * byte-identical to what they always were. */
    int cache_control;
    /* Provider session/route key, emitted as a top-level "session_id"
     * body member (OpenRouter's sticky routing and session grouping,
     * docs/OPENROUTER-API.md §10.1/§10.6). NULL or "" = no field.
     * Borrowed: the value outlives the compose call. */
    const char *session_id;
    /* THE seam for a provider's own request-body fields (OpenRouter's
     * `service_tier` and `provider.max_price` today; ollama's
     * `keep_alive`, a future provider's own field tomorrow). Called by
     * the composer with the body object FIRST — before nevermore's own
     * fields are set — so nevermore's shape always wins and a provider
     * can never break the request. Compose values with nm_json (never a
     * snprintf'd JSON string): an adopted built node is the same node,
     * so a second writer merges into it rather than replacing it.
     * NULL = the provider has no own body fields. */
    void (*body_extra)(const NmProvider *p, NmJson *body);
    /* The provider that built this endpoint (borrowed; it outlives the
     * endpoint). `body_extra` needs it for a two-tier provider. NULL on
     * a hand-built endpoint (a unit test): the hook must tolerate it.
     * Set in openaicompat_preset, the ONE place every endpoint is born. */
    const NmProvider *provider;
    /* Nonzero = this endpoint's RESPONSE dialect is OpenRouter's: the
     * served upstream (a top-level `provider` on every chunk) and the
     * tier (`service_tier` on the final one) may be read into
     * NmChatResult.meta (§7.9), and a non-2xx error envelope's
     * `error.metadata` object may be folded into the round's refusal
     * facts before the raw body rides the message (§11). 0 = never
     * read any of it: `provider` is a generic word, and another wire's
     * error body has no such metadata. Set only by the openrouter
     * builder. */
    int parse_openrouter_meta;
    /* The reasoning-effort wire shape (NmEffortWire above): how the
     * request's reasoning_effort reaches the body. A tail field (the
     * struct's positional-initializer rule): set by the provider's
     * chat-endpoint builder; the zero value is NONE, so a hand-built
     * endpoint sends nothing. */
    NmEffortWire effort_wire;
    /* The provider's REQUEST-body cap in bytes: the ceiling its own
     * server enforces, or 0 = unknown/no cap (the shipped behavior for
     * providers with no measured limit). Ollama's edge answers an
     * oversized body with an opaque 400 ("failed to read request body"
     * — byte-exact at 32 MiB, docs/OLLAMA-CLOUD-API.md §6.19) that reads
     * like a transport failure and never succeeds on retry; naming the
     * cap here lets chat_begin refuse LOCALLY before anything leaves the
     * process, with the size, the cap and the way out instead. Another
     * tail field (positional-initializer rule): set by the provider's
     * chat-endpoint builder; the zero value refuses nothing. */
    size_t max_request_body;
} NmOpenaiEndpoint;

/* POST {base_url}/chat/completions, stream: true. Parses SSE deltas
 * (choices[0].delta.content / .tool_calls) and drives req->on_delta.
 * Blocking; returns the final status. Implemented as chat_begin +
 * a step pump over the event-driven seam below — one implementation,
 * two drive styles. */
NmChatResult nm_openai_chat(const NmOpenaiEndpoint *ep,
                            const NmChatRequest *req);

/* Event-driven split (phase 4; see NmProvider.chat_begin in
 * provider.h for the drive contract). begin connects and sends the
 * request (blocking connect/send — documented transport.h
 * deferral), then the caller steps from its event loop:
 *
 *   fd = nm_openai_stream_fd(h)      // -1 while none open
 *   readable -> nm_openai_chat_step  // -> NM_CHAT_PENDING (keep
 *                                     //    stepping later), OK
 *                                     //    (complete), ERR_* (fatal)
 *   nm_openai_chat_end(h)            // free; cancel any time
 *
 * on_delta fires from inside chat_step exactly as from chat. */
NmChatStream *nm_openai_chat_begin(const NmOpenaiEndpoint *ep,
                                   const NmChatRequest *req,
                                   NmChatResult *err);
NmChatStatus nm_openai_chat_step(NmChatStream *h, NmChatResult *result);
int nm_openai_stream_fd(NmChatStream *h);

/* The stream's wait interest (async connect/send phases): READ
 * while the response streams, READ|WRITE while connect/send are in
 * flight, 0 when nothing is open. Mirrors transport's
 * nm_connection_interest (NM_INTEREST_*); the app forwards it into
 * nacre's fill_io_sources array. */
unsigned nm_openai_stream_interest(NmChatStream *h);

/* The stream's wait source in the ONE shape every feeder of the
 * event loop speaks (NmSource): {handle, flags, kind}, handle -1
 * when there is nothing to wait on. The blocking pump
 * (nm_openai_chat) waits through it instead of hand-rolled select —
 * nm_source_wait_any is the one readiness wait for the blocking
 * drives. */
NmSource nm_openai_stream_source(NmChatStream *h);

/* The stream's deadline seam: milliseconds until it wants a step with
 * no fd ready (a connect attempt's per-address budget, or the
 * post-[DONE] framing tail's own budget — the stream owns the round's
 * end in both), or -1 when it is purely interest-driven. See
 * NmProvider.chat_stream_wait_ms. */
int nm_openai_stream_wait_ms(NmChatStream *h);

/* Nonzero once the stream's CONTENT is complete and only the framing
 * tail remains (the chunked terminator + trailer section, on the tail
 * budget nm_openai_stream_wait_ms reports). NmProvider
 * .chat_stream_finishing. */
int nm_openai_stream_finishing(NmChatStream *h);
void nm_openai_chat_end(NmChatStream *h);
/* Split "http(s)://host[:port]" into host/port/mode (shared with the
 * providers' catalog fetches). Writes into caller buffers. 0 on
 * success. */
int nm_openai_split_base_url(const char *url, char *host, size_t host_cap,
                             int *port, NmTransportMode *mode);

/* THE URL parser (one implementation for every split: the chat/fetch
 * base above AND the web_search tool's full query URL, so the pool
 * key cannot learn a second opinion). Split
 * "http(s)://host[:port][/path]" into host/port/mode, and — when
 * path_out is non-NULL — the path as a BORROWED pointer into `url`
 * (the part after the authority, "" when the URL carries none): the
 * caller keeps url alive as long as it reads the path. The port is
 * strict (digits only, <= 65535, ending at '/' or the string end);
 * bracketed IPv6 literals are accepted. 0 on success, -1 malformed. */
int nm_openai_split_url(const char *url, char *host, size_t host_cap,
                        int *port, NmTransportMode *mode,
                        const char **path);

/* Blocking one-shot JSON fetch — GONE (2026-10-07): the catalog seam
 * below is the only one-shot fetch. `nm_fetch_json` and
 * `nm_openai_models` had no production caller left once every provider
 * moved onto the seam, and a blocking drive nothing calls is dead
 * code. The blocking drive of the seam is `nm_catalog_run`. */

/* ---------------------------------------------------------------- */
/* Async one-shot JSON fetch (the catalog seam's engine)             */
/* ---------------------------------------------------------------- */

/* The fetch reports the SAME three states the provider catalog seam
 * does (NmCatalogStatus, provider.h): the fetch is that seam's engine,
 * and one vocabulary keeps step loops uniform. PENDING is not an
 * error: step again when nm_fetch_source says the socket is ready. */

typedef struct NmFetchStream NmFetchStream;

/* Open the connection (non-blocking) and queue the request; NULL when
 * the base URL is unusable, the connect could not start, or on OOM.
 * The connect's failure detail is in nm_fetch_json's *err slot. */
NmFetchStream *nm_fetch_begin(const char *base_url, const char *method,
                              const char *path, const char *auth_header,
                              const char *api_key,
                              const NmExtraHeader *extra, size_t n_extra,
                              const char *body);

/* The catalog DOCUMENT fetch: a big JSON document of which only a few
 * top-level members are wanted (the model catalog document: 5.9 MB,
 * 230 providers, two of them ours).
 *
 *  - `keep` names the members worth BUILDING; the rest of the document
 *    is scanned and dropped, so the tree is the wanted members and not
 *    the whole document (~50 MB of tree when built whole, measured).
 *    The names are copied: the caller's array need not outlive the
 *    fetch.
 *  - `max_body` is the response body cap in bytes (0 = the 4 MiB
 *    default). The document is bigger than the default and grows with
 *    every provider it lists, so the cap is the caller's — a backstop
 *    against a runaway peer, not a budget.
 *
 * The request is tokenless and carries no provider headers: the
 * document is public and belongs to another vendor. */
NmFetchStream *nm_fetch_begin_document(const char *base_url, const char *path,
                                       const char *const *keep,
                                       size_t n_keep, size_t max_body);

/* One non-blocking pump: connect -> send -> read head+body -> parse. */
NmCatalogStatus nm_fetch_step(NmFetchStream *f);

/* What to wait on (handle + interest), or {-1} when nothing is open. */
NmSource nm_fetch_source(NmFetchStream *f);

/* The fetch's deadline seam (the event loop's only timer input for a
 * fetch): milliseconds until it wants a step with no fd ready — the
 * transport's connect/handshake budget while those phases run, then
 * the response's own inactivity budget — or -1 when it is purely
 * interest-driven (or finished). 0 means a deadline is spent: the next
 * step fails the fetch. */
int nm_fetch_wait_ms(const NmFetchStream *f);

/* Transfer the parsed document out (NM_FETCH_OK only; NULL otherwise).
 * The caller owns it: nm_json_free when done. */
NmJson *nm_fetch_take(NmFetchStream *f);

/* Close the connection and free everything (cancel any time). */
void nm_fetch_end(NmFetchStream *f);

/* HTTP status code of the response (0 if not yet received or error). */
int nm_fetch_http_status(const NmFetchStream *f);

/* Header value from the response (NULL if absent or not yet received). */
const char *nm_fetch_header(const NmFetchStream *f, const char *name);

/* ---------------------------------------------------------------- */
/* A provider's one-request catalog fetch                            */
/* ---------------------------------------------------------------- */

/* The shared engine + the provider's parse: a provider owns ONE static
 * instance and wires its vtable's models_begin/step/source/end to
 * these. `parse` builds the provider's NmModel cache from the document
 * and returns 1 when it committed one (0 = nothing usable; the static
 * fallback stands either way). `ud` is the parse's own context (a
 * provider with two tiers passes the provider; most pass NULL). */
typedef struct NmCatalogFetch
{
    NmFetchStream *f;
    int (*parse)(const NmJson *doc, void *ud);
    void *ud;
} NmCatalogFetch;

/* Start a fetch (1 = in flight, 0 = could not start). */
int nm_catalog_fetch_begin(NmCatalogFetch *cf, const NmOpenaiEndpoint *ep,
                           int (*parse)(const NmJson *doc, void *ud),
                           void *ud);
NmCatalogStatus nm_catalog_fetch_step(NmCatalogFetch *cf);
NmSource nm_catalog_fetch_source(const NmCatalogFetch *cf);
int nm_catalog_fetch_wait_ms(const NmCatalogFetch *cf);
void nm_catalog_fetch_end(NmCatalogFetch *cf);

/* GET {base_url}{path}/models as an async fetch (the OpenAI-shaped
 * catalog: openai, openrouter, opencode). */
NmFetchStream *nm_openai_models_begin(const NmOpenaiEndpoint *ep);

/* The BLOCKING drive of the provider's catalog seam: begin + step +
 * nm_source_wait until it is no longer PENDING. This is what models()
 * calls, so the one-shot CLI and the event loop run the same
 * implementation. Returns the final status (OK when there was nothing
 * to fetch). */
NmCatalogStatus nm_catalog_run(const NmProvider *p);

#ifdef __cplusplus
}
#endif

#endif // NM_OPENAI_CLIENT_H
