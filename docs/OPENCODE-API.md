# OpenCode Zen + Go API Reference (live-probed 2026-09-15, extended 2026-09-22, 2026-10-31, 2026-11-18, 2026-12-05)

> Status: verified against the live wire on 2026-09-15 with the
> box's real key (`machine opencode.ai` in `~/.authinfo`). Every
> claim below was probed unless explicitly marked "documented, not
> probed". Nevermore consumes both tiers through the shared
> OpenAI-compatible client (`src/openai_client.c`), exactly like
> OpenRouter (docs/OPENROUTER-API.md). This file supersedes the
> pre-work guesses about this provider — several of those were wrong
> (see §8).
>
> The 2026-09-22 extension probed a failure nevermore hit live: the
> routing headers that name the upstream behind a Go request, and the
> thinking-mode `reasoning_content` replay rule one of those upstreams
> enforces (§3, "Thinking-mode tool-call replay"). The 2026-11-18
> note in §3 records that neither reproduces any more — the header is
> gone, 130 replays of the failing shapes all returned 200 — and the
> tables stand as their dates' record.
>
> The 2026-12-05 re-probe found the wire moved under three claims:
> the tier catalogs now carry **full first-party metadata** — name,
> limits, capabilities, cost, per-route bases — so "the catalog
> carries ids only" is dead (§5); a parallel `/inference/...` base
> family serves the same chat wire, and the Go tier's Anthropic
> route is live where it 500'd (§3); and several error shapes moved
> — unknown models answer **400** (not 401), the balance 402 has a
> new message and a bare `{"error":...}` envelope, and a workspace
> model-access policy 403s ahead of billing (§4). The trailing
> `{"choices":[],"cost":"0"}` event is gone — `cost` rides inside
> the usage object as a number (§3) — and `billing_source` now
> reads `"go-plus"` on this box (§7.2).

## 1. Overview

OpenCode is an open-source coding agent; Zen is its optional model
gateway ("a curated list of tested and verified models"). Two tiers
share one API key and one OpenAI-compatible wire:

| Tier    | What it is                           | Base URL                        | `x-opencode-session`                         |
| ------- | ------------------------------------ | ------------------------------- | -------------------------------------------- |
| **Zen** | pay-per-use gateway (credits)        | `https://opencode.ai/zen/v1`    | required for free models; optional otherwise |
| **Go**  | monthly subscription (plans in §7.1) | `https://opencode.ai/zen/go/v1` | **required for every request**               |

| Field        | Value                                                                                                                      |
| ------------ | -------------------------------------------------------------------------------------------------------------------------- |
| Chat         | `POST {base}/chat/completions` (the tier base already ends in `/v1`)                                                       |
| Catalog      | `GET {base}/models` — public, tokenless, `{"object":"list","data":[…]}`; entries carry full metadata since 2026-12-05 (§5) |
| Auth         | `Authorization: Bearer <key>`                                                                                              |
| Key env      | `OPENCODE_API_KEY` (nevermore's one key; no alias)                                                                         |
| Content type | `application/json` (chat request + catalog response)                                                                       |
| Transport    | HTTP/2 to Cloudflare; SSE `text/event-stream` for streaming                                                                |

The key is one key for both tiers: a Go subscription does not
grant Zen credits and vice versa (Zen rejects with `CreditsError`
when the workspace balance is empty — observed on this box, which
has Go and no Zen credits).

**A second base-URL family went live** (probed 2026-12-05): the
tier catalogs' `api` blocks point at `https://opencode.ai/inference/...`
— Go chat at `/inference/go/openai/v1`, Go Anthropic at
`/inference/go/anthropic/v1`, Zen chat at `/inference/openai/v1`
(§5) — and the old `/zen{,/go}/v1` family still serves
byte-identical catalogs (the two `/models` answers differ only in
the per-request `created` stamp) and the same chat wire: a streamed
Go round answered with the same SSE framing on both bases, and a
request without `x-opencode-session` gets the same
`MissingSessionID` 400 on either. Pick one family per client;
nevermore stays on the `/zen` family.

**The general `/v1/models` discovery endpoint does not exist.**
`GET https://opencode.ai/v1/models` → **404 `text/html`** (the
marketing site). The catalog lives under the tier prefix
(`/zen/v1/models`, `/zen/go/v1/models`) and answers **without any
header** (200, probed tokenless).

### 1.1 Connection persistence (verified 2026-11-18)

Every live surface answers **HTTP/1.1 and keeps the connection open**:
`/zen/v1/models` and `/zen/go/v1/models` (Cloudflare) say `Connection:
keep-alive`, Content-Length; `models.opencode.ai/api.json` (the runtime
coverage's document) says the same — the document is now 6,762,311 bytes
at the 2026-12-05 re-probe (6,736,600 on 2026-11-18; 5.9 MB when the
gzip note was written). Even the 400
`MissingSessionID` answer (a chat request without `x-opencode-session`)
stays `keep-alive`, so an error exchange does not cost the connection. A
**real streamed chat POST** (`stream: true`, SSE chunked, `Connection:
keep-alive`) leaves the connection reusable: the next chat POST rides
the same socket. The idle ladder held every surface **open and answering
past 120 s** at every rung. Evidence dumps: `/tmp/nm-ka-*` (2026-11-18).
Re-checked 2026-12-05: every surface still says `Connection: keep-alive`
on HTTP/1.1 and two catalog GETs ride one connect; the 120 s ladder
stands as the 2026-11-18 record.

## 2. The session header — the non-negotiable part

Go monitors traffic for abuse and asks every client to identify
itself (documented: "Where can I use it?", opencode.ai/docs/go):

1. a **non-generic User-Agent** (own client name, not an SDK/HTTP
   library), and
2. a **stable `x-opencode-session` conversation id**.

Probed behavior — this is a hard gate, not a hint:

| Request                                                 | Result                                                                                                                                                                                                                                                                                                           |
| ------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Go chat, no `x-opencode-session`                        | **400** `{"type":"error","error":{"type":"MissingSessionID","message":"Request is missing x-opencode-session and cannot be routed efficiently. Please see https://opencode.ai/docs/console/go/#where-can-i-use-it"}}` (2026-09-15 record carried an `Error from provider (Console Go):` prefix that is gone now) |
| Go chat, header present (any stable value)              | 200                                                                                                                                                                                                                                                                                                              |
| Go chat, header present but **empty**                   | **400 MissingSessionID** (empty is treated as missing)                                                                                                                                                                                                                                                           |
| Zen chat, paid model (e.g. `deepseek-v4-flash`)         | session header **not** required (reached `CreditsError`, i.e. routing accepted the request; the 2026-12-05 no-header probe reached the balance 402 the same way)                                                                                                                                                 |
| Zen chat, any `*-free` model                            | **400 MissingSessionID**, message: `"OpenCode's free tier can only be used in OpenCode"` (2026-09-15; the trough was empty at the 2026-12-05 re-probe, so the free-trough 429 answered first — §7.3)                                                                                                             |
| Zen chat, free model, header + non-generic UA           | 200 — **free tier works from a third-party client** (2026-09-15)                                                                                                                                                                                                                                                 |
| Go chat, free id (`iceman-contributor-free`), no header | **400 MissingSessionID** — the Go gate is first for every model, free or not (2026-12-05)                                                                                                                                                                                                                        |

Notes:

- Header name is case-insensitive on the wire (`x-opencode-session`
  and `X-OpenCode-Session` both pass — HTTP semantics).
- A generic `User-Agent: Mozilla/5.0` did **not** get rejected on
  the Go path (session header present); the UA rule is documented
  policy, not (yet) a wire gate. Send a real UA anyway.
- **A GENERIC UA IS A 403 AT THE EDGE** (probed 2026-10-21;
  re-probed 2026-12-05, same answer): a
  `python-urllib` request (UA `Python-urllib/3.x`) gets
  **403 `error code: 1010`** (Cloudflare) on the Go path — before
  the session header is even looked at. A real UA **plus** the
  session header is the working pair. (The `Mozilla/5.0` probe above
  was answered by the routing layer; Cloudflare's rule is stricter
  and sits in front of it.)
- No server-issued id: the client picks the value. The service
  wants it **stable per conversation** (routing + prompt cache);
  it is not checked for format, not a secret, and needs no
  redaction.
- Documented-but-unprobed alternative message for the Zen free
  gate: `"MissingSessionID … not supported on this endpoint"`.
  Expect the same 400 shape.

## 3. Chat streaming (live, authenticated)

SSE framing is OpenAI `chat.completion.chunk`, but Zen/Go is **not
byte-identical** to OpenAI — four deltas from real responses:

1. **`[DONE]` is NOT guaranteed, and when present it is not the
   last event.** Two observed terminations, per upstream model:
   - most models (`glm-5.3`, `glm-5.3-flash`, `deepseek-v4-flash`,
     `deepseek-v4.1-flash`) send `data: [DONE]`, then a final data
     event with no choices but a `cost` field:
     `data: {"choices":[],"cost":"0"}`. Harmless to a client that
     stops at `[DONE]`; a client that treats "any further event" as
     malformed will break.
   - **`minimax-m3` (Go) never sends `[DONE]` at all** (re-probed
     five times, 2026-09-15): the stream ends
     `finish_reason:"stop"` chunk → choices-empty `usage` chunk →
     `data: {"choices":[],"cost":"0"}` → the chunked `0` terminator,
     with no marker event anywhere. A client that hard-requires
     `[DONE]` renders the whole answer and then reports a
     truncation ("stream ended before [DONE]") — exactly the bug
     nevermore shipped until it was caught here. The completion
     signal that _is_ universal is the non-empty
     `choices[0].finish_reason`; `[DONE]` is a bonus, not a
     contract. Nevermore treats a finish_reason chunk plus a clean
     framing end as a complete stream, and still flags a stream
     that ends with neither.

   **2026-12-05 re-probe: the trailing `cost` event is gone.** On
   `glm-5.3-flash` — both base families — `[DONE]` is now the LAST
   event, and the choices-empty usage chunk carries `"cost":0` as a
   JSON **number** inside the usage object (the separate
   `{"choices":[],"cost":"0"}` event after the marker is gone).
   `minimax-m3` still sends no `[DONE]` (re-probed) and now ends on
   the same cost-bearing usage chunk. The September shapes above
   stand as their dates' record; the rule that survives every one
   of them is the one already in this item — finish_reason plus a
   clean framing end, `[DONE]` optional.
2. **`: keep-alive` SSE comments** arrive while the upstream
   provider thinks (seen heavily on the Zen free models, 170+
   between the first chunk and `[DONE]` in one probe). Standard
   SSE comments; `sse.c`'s `SSE_IGNORE_LINE` handles them exactly
   as it does OpenRouter's `: OPENROUTER PROCESSING`.
3. **The `usage` object rides along on more than one chunk.** With
   `stream_options.include_usage` the usage object appeared on the
   `finish_reason:"stop"` chunk **and** on a later choices-empty
   chunk (the `[DONE]`-adjacent one). Never assume the
   second-to-last event is the usage carrier. (2026-12-05: the glm
   flash rounds carried usage on the final choices-empty chunk only
   — the position rule is the durable part.)
4. **The DeepSeek endpoint stamps `"usage":null` on every chunk**
   (probed from a nevermore wire dump, 2026-09-22): the load-balanced
   upstream that reports DeepSeek-shaped usage
   (`prompt_cache_hit_tokens` / `prompt_cache_miss_tokens` alongside
   `prompt_tokens_details.cached_tokens`) carries a `"usage":null`
   member on _each_ reasoning/content chunk, with the real object only
   at the end of the round. A client that reads the member's presence
   as "usage reported" hands its receiver an all-unknown report
   mid-round — nevermore's context gauge blanked to `-/-` while the
   model thought, then snapped back at the round's end. Fire on a
   usage **object** (JSON type), never on the key's mere presence.
   (2026-12-05: `minimax-m3`'s upstream stamps `"usage":null` on
   every chunk too — the mannerism is not DeepSeek-only.)

Delta shape (Go, `glm-5.3-flash`, probed):

- Content: `choices[0].delta.content` — OpenAI-identical
  (empty string on every reasoning chunk; a final non-empty chunk
  carries the answer).
- **Reasoning is phase-sequential** — same shape class as
  OpenRouter, but the key differs by upstream:
  - GLM/Go: `delta.reasoning_content` (string).
  - Zen free models (mimo): `delta.reasoning` (string) **plus**
    `delta.reasoning_details:[{type:"reasoning.text",text,
    format,index}]`. The non-streaming body also carries a
    top-level `reasoning`.
  - **`minimax-m3` (Go): no reasoning channel at all** (re-probed
    2026-09-16, alongside a live nevermore smoke; still true at the
    2026-12-05 re-probe, where the old chat-completions route still
    served the model — CoT inline, no reasoning channel, no `[DONE]`
    — even though the Go catalog now files it under `messages`
    only, §5). Its CoT arrives
    inline in `delta.content`, wrapped in literal
    `<think>`…`</think>` tags, so nevermore renders it as content
    (undimmed) rather than on the reasoning stream. The key is a
    **per-model** distinction, not per-tier: `glm-5.3` (same Go
    tier, same probe) uses `delta.reasoning_content`. Do not
    assume "Go ⇒ reasoning_content".
    Nevermore reads `delta.content` (and now the reasoning channel)
    from here; a client that
    does not surface reasoning must not treat an empty `content:""`
    delta that carries reasoning as the end of stream.
  - **The per-model key is now a catalog field** (2026-12-05, §5):
    each `api` route block may carry
    `compatibility.reasoning_field`, and every Go chat-completions
    entry that has it says `"reasoning_content"` (15 of 19);
    `hy3`, `hy4`, `hy4-preview` and `iceman-contributor-free`
    carry none, and `minimax-m3` has no chat-completions block on
    Go at all — the Go catalog files it under `messages` only,
    while Zen serves it over chat-completions **with** the field.
    The distinctions above stopped being guesswork: a client can
    read the key off the catalog.
- Tool calls: byte-identical to OpenAI. Leaked argument: one
  delta carries `delta.tool_calls[0]` with `index`, `id`
  (`chatcmpl-tool-<hex>`), `type:"function"`, and the complete
  `function.name` + `function.arguments` string, then
  `finish_reason:"tool_calls"`. No fragment reassembly was
  needed on the GLM probe, but the framing is the standard
  fragment-assembly contract `openai_client.c` already implements.
- Tool-result round-trip (assistant `tool_calls` + `role:"tool"` +
  `tool_call_id`) echoed back verbatim and produced a normal
  answer — the common-subset message shape is accepted. (That probe
  landed on a tolerant endpoint: the _validation_ of the round trip
  is endpoint-dependent, see "Thinking-mode tool-call replay" below.)
- Usage/cost: `prompt_tokens`, `completion_tokens`, `total_tokens`,
  `prompt_tokens_details.{cached_tokens,cache_write_tokens}`,
  `completion_tokens_details.{audio_tokens,reasoning_tokens}`,
  and a top-level `cost` — on the September wire a `"0"` string on
  a trailing event after `[DONE]`, since the 2026-12-05 re-probe a
  JSON **number** inside the usage object (`0` on the Go
  subscription — flat-rate, so cost is 0).
  **Read vs. write are distinct facts** (distinct billing): `cached_tokens`
  is the cache **read** (a prefix replayed), `cache_write_tokens` the cache
  **write** (a prefix stored) — never conflate them. nevermore's live
  captures (2026-09, 194 rounds) show `cache_write_tokens: 0` on every
  round, alongside `cache_creation_input_tokens: 0` and `audio_tokens: 0`;
  `cached_tokens` tracked the read count and equalled DeepSeek's
  `prompt_cache_hit_tokens` whenever that key was also present. The shared
  client folds both into the canonical `NmUsage` (`provider.h`), and the
  session ledger pairs read with the input it was measured against.

Request body: the OpenAI-shaped subset `compose_body` already
emits (`model`, `messages` with `tool_calls`/`tool_call_id`,
`stream:true`, `tools`+`tool_choice`, `stream_options` is optional)
is accepted by both tiers. No Anthropic-shaped field is needed for
the chat-completions route.

### Thinking-mode tool-call replay: `reasoning_content` (live-probed 2026-09-22)

**One Go model id is fronted by several upstream endpoints, and the
gateway picks one per request.** Every reply names the one that served
it: `x-opencode-endpoint-id`, `x-opencode-upstream-model-id`,
`x-opencode-log-id`. Observed on Go, same key, minutes apart:

| Model id              | `x-opencode-endpoint-id` (upstream model id)       |
| --------------------- | -------------------------------------------------- |
| `deepseek-v4.1-flash` | `novita-deepseek` (`deepseek/deepseek-v4.1-flash`) |
|                       | `deepseek` (`deepseek-flash`)                      |
|                       | `deepinfra-dsv4.1flash`                            |
|                       | `orcarouter`                                       |
| `deepseek-v4-flash`   | `radixark-deepseek-v4-flash`                       |
| `glm-5.3`             | `fireworks` (`accounts/fireworks/models/glm-5p3`)  |

The endpoints do **not** agree on validation, so the same conversation
with the same body can 200 or 400 depending on where the request lands
— a retry is a coin flip, not a fix, and the same model looks flaky
rather than broken. Triaging a Go failure: the error body alone does
not say which host refused; the `x-opencode-endpoint-id` header does.

**The `deepseek` endpoint enforces DeepSeek's thinking-mode replay
rule.** An assistant message in the request that carries `tool_calls`
must include `reasoning_content` — the assistant turn the client is
replaying is the one that streamed a thinking trace — otherwise the
gateway relays the upstream refusal:

```
HTTP/1.1 400
{"error":{"param":null,"type":"invalid_request_error","code":"invalid_request_error","message":"Upstream request failed: [invalid_request_error] The `reasoning_content` in the thinking mode must be passed back to the API."}}
```

Probed shapes (Go, `stream:true` + `tools`, fresh random
`x-opencode-session`; a cell shows the verdict and how many requests
landed on that endpoint):

| assistant message in the request                      | `deepseek`                   | other endpoints |
| ----------------------------------------------------- | ---------------------------- | --------------- |
| `tool_calls`, `reasoning_content` **omitted**         | **400** (7/7, 8/8, 6/6, 9/9) | 200             |
| `tool_calls`, `"reasoning_content": ""`               | 200 (6/6, 5/5)               | 200             |
| `tool_calls`, `"reasoning_content": "<the trace>"`    | 200 (8/8, 12/12)             | 200             |
| `tool_calls`, `content: null`, omitted                | **400** (6/6)                | 200             |
| `tool_calls`, `content: null`, `""`                   | 200 (5/5)                    | 200             |
| `tool_calls`, id `call_00_ET_…`, omitted              | 200 (9/9, 3/3)               | 200             |
| `tool_calls`, id `call_00_ZZ_…` (fabricated), omitted | **400** (9/9)                | 200             |
| no `tool_calls` (plain answer), omitted               | 200 (5/5)                    | 200             |
| plain answer, `reasoning_content` present             | 200 (6/6)                    | 200             |
| two tool-call rounds, one round omits                 | **400** (7/7, 9/9)           | 200             |

So what is checked is the **presence** of the field, not its content:
`""` is as good as the real trace, a `null` `content` is irrelevant,
plain (non-`tool_calls`) assistant messages are exempt, and _every_
tool-call-carrying assistant message in the request is checked, not
just the newest one (a two-round loop whose first round omits the
field 400s even when the second carries it, and vice versa).

The model sweep behaved the same way for the other DeepSeek ids —
`deepseek-v4-flash` (5/5), `deepseek-v4-pro` (6/6) and `deepseek-flash`
(6/6) all 400'd on `deepseek` with the field omitted — with one
exception, `deepseek-v4-flash-vision-exp` (6/6 × 200 on `deepseek`),
i.e. the rule is per-endpoint, not per-model-id.

The one bypass the probes found is keyed to the tool-call id's shape:
ids shaped `call_00_ET_…` pass this endpoint with the field omitted
(fabricated ones included, 12/12 across two runs), while a fabricated
3-group id (`call_00_<lowercase>`, 8/8) and the same 4-group shape
under another tag (`call_00_ZZ_…`, 9/9) are refused. Which shape a real
round carries is the issuing upstream's choice (one `novita-deepseek`
stream produced an `ET` id, the next a 3-group one), so a client cannot
lean on this; see §7.

**What a client must do about it.** Stream a thinking trace and replay
the turn in a tool loop? Then put `reasoning_content` back on every
tool-call-carrying assistant message, or the request 400s whenever it
lands on `deepseek` (roughly half the attempts during this probe).
Echoing is validation-safe everywhere probed: the tolerant endpoints
and this one accept the field wherever it is present, including on
plain assistant messages, and an empty string is enough for a round
whose trace the client did not keep. Nevermore's `opencode:go` endpoint
sets the tool-call presence placeholder
(`NmOpenaiEndpoint.tool_reasoning_placeholder`) so a trace-less tool-call
message still carries `"reasoning_content":""`. Nevermore echoes the
trace back by default (`all` — every assistant message with one), so
this route's
requirement is met without the user knowing anything about it. It is
granular — `off` / `tools` / `turn` / `all` — and the store's
`reasoning_echo` key, `$NEVERMORE_REASONING_ECHO`, or
`/config set reasoning_echo off|tools|turn|all` decides. That is the
exact shape of the bug this
section was probed for: a nevermore tool round on `opencode:go` +
`deepseek-v4.1-flash` fails with that 400, the next attempt succeeds,
and the failure returns a few rounds later; the default (or an
explicit `reasoning_echo = tools`) ends it. One client-side caveat that
follows from prefix caching: once a
request has actually carried a trace, the mode must not change
mid-conversation (a prefix that gains or loses the field is a
different prefix) — nevermore freezes it for the chat
(`nm_agent_reasoning_echo_frozen`), and a key change applies to the next
one.

**Reproducibility note (2026-11-18): this section's failure does not
reproduce any more.** 130 requests replayed the known-failing shapes —
the baseline (`deepseek-v4.1-flash`, one turn, field omitted, 10/10)
plus `deepseek-v4-flash`, `deepseek-v4-pro`, `deepseek-flash`,
`glm-5.3` and `kimi-k2.7-code` (8/8 each), with two-turn shapes and
real-shaped `call_00_…` ids — and every one returned 200. The gateway
no longer sends `x-opencode-endpoint-id`, so the strict endpoint can no
longer be told apart (the triage advice above is dead: the error body
alone still does not say which host refused, and nothing else does
either). Consequences, stated plainly: nothing here can say whether
`""` on an _old_ tool-call message satisfies the check; the table stays
as the 2026-09-22 record; and the echo default must not rest on this
wire alone — it rests on the vendors' documented contracts. A
community write-up claims native DeepSeek treats a present-but-empty
field as missing on tool-call turns; unverified (no DeepSeek key on
this box), and it is the reason `turn` stays opt-in on DeepSeek wires.
Spot-checked again 2026-12-05: three replays of the baseline shape
(`deepseek-v4.1-flash`, fresh sessions, field omitted) returned
200/200/200. `x-opencode-endpoint-id` is still absent; a new
`x-zen-model` reply header names the model id — the model, not the
upstream, so endpoint attribution is as impossible as it was.

**Trace-form echo probe (2026-12-28).** Go's chat-completions routes
return `reasoning_content` only — no `reasoning_details` array — on the
models probed (`deepseek-v4.1-flash`, `kimi-k3.2-flash`, `minimax-m4`,
`glm-5.3`, `glm-5.4`). Replaying the trace as `reasoning_content`
restored a token held only in turn 1's reasoning on kimi-k3.2-flash,
minimax-m4 and glm-5.3 (both question phrasings answered the stored
token; with none they did not); the `reasoning` alias did not restore
it on minimax-m4/glm-5.3, so `reasoning_content` is the field this wire
reads. DeepSeek v4.1-flash did not restore it under either field, on a
plain answer replay or a tool-call replay. Nevermore sends the trace as
`reasoning_content` for trace-form messages; a message carrying a
`reasoning_details` carrier never also carries `reasoning_content`.

### Endpoint variants (Zen, per the docs' endpoint table)

The public endpoint table lists **three** Zen routes, chosen per
model — not one:

| Rows                    | Endpoint                   | SDK package                  |
| ----------------------- | -------------------------- | ---------------------------- |
| GPT-5.x / Grok / Muse   | `/zen/v1/responses`        | `@ai-sdk/openai` (Responses) |
| Claude / Qwen / MiniMax | `/zen/v1/messages`         | `@ai-sdk/anthropic`          |
| DeepSeek / GLM / Kimi   | `/zen/v1/chat/completions` | `@ai-sdk/openai-compatible`  |

Probed (Zen, credited workspace would be needed for a 200):

- `POST /zen/v1/responses` — parsed (reached `CreditsError`,
  2026-10-31). At the 2026-12-05 re-probe this workspace's
  model-access policy answered first: **403 `permission_error`**
  "Model access is disabled." for `gpt-5` and `gpt-5.6-luna` (§4) —
  a console setting that gates models ahead of billing.
- `POST /zen/v1/messages` with `Authorization: Bearer` — 401
  `Missing API key` (re-probed 2026-12-05, unchanged); with
  `x-api-key: <key>` and a real id (`claude-opus-5-5`) — the
  balance 402 (§4), i.e. routing accepted it. So the Anthropic
  route wants the `x-api-key` header, not bearer.
- `POST /zen/v1/chat/completions` — parses for **every** model id
  tested and for a bogus id alike (routing happens upstream; a
  workspace access-blocked id 403s here too, §4).

The last row is the important negative result: for the Zen tier,
`/chat/completions` is the single uniform surface. The
per-model endpoint table describes which upstream SDK the _gateway_
uses, not a client-side routing rule — and since 2026-12-05 that
table is a wire field: every catalog entry names its
`recommended_api` and carries an `api` block per route family with
its own base URL (§5).

The **Go** tier has its own parallel routes (re-probed 2026-12-05
with real requests):

- `/zen/go/v1/chat/completions` — 200, OpenAI-shaped SSE (§3).
- `/zen/go/v1/responses` — **200**: a full Responses body for
  `gpt-5.6-luna` (`resp_…` id, `status:"completed"`), whose `usage`
  carries the same `cost` + `opencode` block as the chat route
  (§7.2). The 2026-10-31 probe only reached a validation error;
  the route has since served whole rounds.
- `/zen/go/v1/messages` — **200 for `minimax-m3`**: Anthropic-
  shaped SSE (`message_start`, `ping`, `content_block_start` /
  `_delta` / `_stop`, then `message_delta` whose `usage` carries
  the same `cost` + `opencode` block, then `message_stop`). **Both
  auth spellings work** — `x-api-key` and `Authorization: Bearer` —
  where Zen's messages route takes `x-api-key` only. The
  2026-10-31 probe's **500** (`glm-5.3`) stands as its date's
  record, but the route is live now and the Go catalog RECOMMENDS
  it for `minimax-m3` (§5); the new
  `/inference/go/anthropic/v1/messages` base serves the same
  stream.

## 4. Auth + error taxonomy (probed; re-probed 2026-12-05)

Two envelopes are live. The usage/console surfaces answer
`{"type":"error","error":{"type":…,"message":…}}`; the chat and
inference surfaces now answer several failures with a BARE
`{"error":{"type":…,"message":…}}` — no outer `type` member — so a
parser must take either shape. The table says which envelope a row
was seen in:

| Case                                                                             | HTTP    | `error.type` + message (2026-12-05 unless dated)                                                                                                                                                                                                    |
| -------------------------------------------------------------------------------- | ------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Missing / invalid key, chat surfaces (bare)                                      | 401     | `authentication_error` (`"Invalid credential"`); the 2026-09-15 spellings were `AuthError` `"Missing API key."` / `"Invalid API key."`                                                                                                              |
| Missing / invalid key, usage surface (enveloped)                                 | 401     | `AuthError` (`"Unauthorized"`)                                                                                                                                                                                                                      |
| No Go subscription, Go chat                                                      | 401     | `AuthError` (probed: bad key on the Go path)                                                                                                                                                                                                        |
| Unknown model, Go (bare)                                                         | **400** | `server_error` (`"Model nope-1 isn't included in OpenCode Go. See the models it includes at https://opencode.ai/console/go."`)                                                                                                                      |
| Unknown model, Zen (bare)                                                        | **400** | `server_error` (`"Upstream request failed: Model is unavailable."`); the 2026-09-15 record was **401** `ModelError` (`"Model nope-1 is not supported"`) — the polarity flipped                                                                      |
| Empty Zen credit balance, `/chat/completions` (bare)                             | 402     | `invalid_request_error` (`"This model is from OpenCode API, which is billed from your balance, not your Go subscription. Your balance is empty. …"` + the console billing URL); 2026-10-31: `"Upstream request failed: Insufficient account funds"` |
| Empty Zen credit balance, `/messages` (enveloped)                                | 402     | `invalid_request_error`, same message as the row above                                                                                                                                                                                              |
| Workspace model-access policy (bare; new 2026-12-05)                             | 403     | `permission_error` (`"Model access is disabled. Change model access at <console models URL>"`) — a console setting, observed for the `gpt-*` family on this workspace, both `/responses` and `/chat/completions`, ahead of the balance check        |
| Missing `x-opencode-session` (enveloped)                                         | 400     | `MissingSessionID` (message now cites the docs page, §2)                                                                                                                                                                                            |
| Free model via third-party session                                               | 400     | `MissingSessionID` (2026-09-15; the free-trough 429 answers first while the trough is empty, §7.3)                                                                                                                                                  |
| Tool-call turn replayed without `reasoning_content` (on the `deepseek` endpoint) | 400     | `invalid_request_error` (`"Upstream request failed: … must be passed back to the API."` — see §3; does not reproduce, 3/3 200 at the 2026-12-05 spot-check)                                                                                         |

nevermore maps 401/403 → `NM_CHAT_ERR_AUTH` generically; the
specific `error.type` is inside the body, which the existing
error-body drain already carries, so the banner text is
informative without new parsing — and the model-access 403 lands
there too, so "auth rejected" may now mean "this workspace has that
model turned off". (`ModelError` arriving as 401 in September, and
unknown models answering 400 `server_error` since 2026-12-05, are
worth remembering when reading a failure: "auth rejected" may mean
"bad model id".) The
`reasoning_content` row is different in kind from the others: it is
the _upstream's_ refusal relayed by the gateway, it depends on which
endpoint took the request (§3), and only `x-opencode-endpoint-id`
says which one that was — the same conversation retried may 200.
(2026-11-18, §3's note: the header is gone and neither this row nor
the endpoint attribution reproduces; the row stands as the
2026-09-22 record.)

## 5. Model catalogs (probed 2026-09-15; re-probed 2026-12-05)

`GET {base}/models`, **no auth needed**. The 2026-09-15 shape —
`{"object":"list","data":[{"id","object":"model","created",
"owned_by":"opencode"}]}`, nothing else useful — is DEAD: at the
2026-12-05 re-probe every entry carries **full first-party
metadata**, and the list is no longer chat-only.

- **Zen**: 110 ids live (`/zen/v1/models`, 142,579 B, 2026-12-05) —
  by `type`: 83 chat, 5 decision, 12 embedding, 3 image, 2 realtime,
  3 video, 2 transcription. Eleven `*-free` ids, ten of them chat
  (`mimo-v2.6-flash-free`, `deepseek-v4.1-flash-free`,
  `iceman-free`, `flint-40b-free`, `nemotron-3.5-super-vl-free`,
  `nemotron-3.5-lightning-free`, `hy4-flash-free`,
  `seaglass-alpha-free`, `subq-savant-1.4-free`,
  `tinsel-alpha-free`) plus the decision id `jev-1.13-free`.
- **Go**: 37 ids live (`/zen/go/v1/models`, 49,677 B, 2026-12-05) —
  31 chat, 3 decision, 3 embedding — including one `*-free` id
  (`iceman-contributor-free`): the free tier is no longer a
  Zen-only fact.

Per entry (Go sample: `glm-5.3`): `name`, `description`, `family`,
`canonical_id`, `knowledge`, `release_date`/`last_updated`,
`open_weights`, `type`; `modalities.input`/`output` as MIME lists
(`"image/png"` ⇒ vision); `capabilities` — `tools.supported`,
`reasoning.supported` + an `effort` ladder, `structured_output`,
`temperature`, `top_p`, `top_k`, `system_updates`,
`effort_updates`; `limit.{context,input,output}`; `cost` —
`text.{input,output}.price`, `input.cache.read`, and `multipliers`
(batch, `service_tier`, date windows); `api` — one block per route
family the model is served over (`chat-completions`, `messages`,
`responses`, `embeddings`, `generate-content`, `interactions`,
`systemone`, `images`, `videos`, `live`, `transcriptions`), each
with its own `/inference/…` base URL (§1), the SDK packages,
`compatibility` (`reasoning_field`, §3) and the accepted
`tool_choice` vocabulary; `recommended_api` picks the route. Go
entries add a `go` block — `monthly_usage` dollars per plan (§7.1),
`training`, `zdr`, `limited_regions`, `featured`.

- `created` is stamped **per request**: two fetches of the same
  list differ in that member alone, so the catalog is not
  byte-stable — compare ids, not bytes.
- The `/zen{,/go}/v1` and `/inference/…` base families serve the
  same catalog (§1).
- **Every live chat entry claims tools** —
  `capabilities.tools.supported: true` on all 83 Zen and 31 Go chat
  rows — and every chat model's `tool_choice` vocabulary includes
  `"auto"` (nevermore's spelling; some models add `none`,
  `required`, `tool`). The non-chat types are the ones that do
  not.
- `GET /zen/v1/models/{id}` → 404 html (re-probed 2026-12-05):
  there is still no per-model path.

**The document is no longer the only metadata source.** "The live
list is membership only" was true until 2026-10-23; the tier
catalog is now the richest unauthenticated first-party surface
there is. What nevermore does with that is a design question (the
runtime document fetch, §5.1); the wire fact is that the label, the
window and the capability claims now arrive with the membership in
one request. Two external, derivable sources were also checked:

- **models.dev** (`https://models.dev/api.json`, probed
  2026-12-05): provider entries `opencode` (name "OpenCode",
  `api:https://opencode.ai/inference/openai/v1`, env
  `OPENCODE_API_KEY`, 148 models) and `opencode-go` (name "OpenCode
  Go", `api:https://opencode.ai/inference/go/openai/v1`, 47
  models) — the entry names lost their "Zen" suffix and the api
  URLs moved to the `/inference` family with the wire. Per model:
  `limit.context`, `limit.output`, `modalities.input`
  (`"image"` ⇒ vision), `tool_call`, `reasoning`, `cost`.
  It covers every live **chat** id (83/83 Zen, 31/31 Go) and none
  of the non-chat types — the 27 Zen and 6 Go live ids it lacks
  (`jev-1.14`, the embeddings, the decision, image, realtime,
  video and transcription ids) are exactly the non-chat entries,
  so the document indexes chat models only. (2026-10-23 record:
  seven Go and four Zen chat ids were missing then — `omen-alpha`
  among them — so it also lags on chat ids by hours to days.)

  **models.dev is OpenCode's own model database** (its README: "We
  also use it internally in opencode"; OpenCode's docs: "OpenCode uses
  the AI SDK and Models.dev"; its Model Registry is sourced from
  models.dev), which is why it — not OpenCode's `/models` — was
  nevermore's metadata authority while `/models` carried ids only.
  `tool_call` **is**
  read (`tools`, 1/0, never -1: the endpoint takes a toolset whatever
  the catalog says, so omitting is never warranted); probed
  2026-12-05 it is `true` for **every** row (148/148 Zen, 47/47 Go —
  OpenCode only lists models it can drive with tools), so the whole
  tier claims tools and the picker badges every row. models.dev also
  carries fields nevermore does not use: `structured_output`,
  `attachment`, `reasoning`/`reasoning_options`, `temperature`,
  `open_weights`, `cost` (incl. `cache_read` and tiers),
  `limit.output`, `canonical_model_id`, `family`, `description`,
  `release_date`, `last_updated`. It is served as one monolithic
  `/api.json` (6,762,311 B, 327 providers, 2026-12-05); there is no
  per-provider path (302). It drifts both ways now: the live ids it
  lacks are the non-chat types, and 65 Zen / 16 Go document ids are
  no longer served by either tier at all (`minimax-m2.7`,
  `glm-5.1`, `beam-free` among them), so the live `/models` list
  stays the authority for membership.

- **OpenCode's own source** (`packages/web/src/content/docs/…` and
  the provider registry) is the upstream of both the endpoint
  table and the model ids, and is the long-term authority if
  models.dev drifts.

### 5.1 The runtime coverage: the document as a SECOND fetch

The tier's `/models` list is the MEMBERSHIP; the coverage (the
label, the window, the claims) came from the catalog document while
`/models` carried ids only — the wire has since moved (§5), and the
"premise changed" bullet below says what that does and does not
touch. nevermore reads the document at RUNTIME, as a second fetch,
when the shipped table cannot
cover the live list — the drift (a tier serves a model the shipped
table has never heard of).

- **The document's URL**: `https://models.opencode.ai/api.json` —
  OpenCode's OWN domain, serving the byte-identical document
  models.dev serves (probed 2026-10-23: 5 880 175 bytes; re-probed
  2026-12-05: 6 762 311 bytes, still the same bytes on both
  hosts). It is what OpenCode's own client fetches at startup
  (`packages/core/src/models-dev.ts`).
- **There is no smaller path.** Probed 2026-10-23, re-probed
  2026-12-05: `?provider=` is
  ignored (the whole document comes back, byte-identical), and every
  other path 302s to the marketing site (`/api/opencode-go`,
  `/opencode-go.json`, `/providers/opencode-go.json`,
  `/api/providers.json`).
- **The cost** (measured, this box, 2026-10-23): 5.9 MB, 2.6 s (1.2 s
  to the first byte, 2.1 s for the body at ~2.7 MB/s — the server
  generates the document per request; it is 6,762,311 B at the 2026-12-05
  re-probe and 6,942,615 B on 2026-12-12). **Since 2026-12-12 the transport
  speaks gzip** (ARCHITECTURE's transport section owns the mechanism): every
  request asks, and the served answer arrives compressed — 721,585 B on the
  wire measured the same day (~9.6× smaller; ~2.1 s vs ~3.0 s wall from this
  box, edge-cached both ways), decoded and parsed whole by the landed stack.
  Parsed whole it is a **50 MB** tree
  (36 ms); parsed with only the two entries we want (`opencode` and
  `opencode-go`) it is **~1 MB** (8 ms) — hence the kept parse
  (`nm_json_parse_kept`): the unwanted members are SCANNED, not built.
- **The seam**: `NEVERMORE_OPENCODE_CATALOG_URL` points the fetch at
  another URL (the canned-wire test's own server). Env-only, the
  `NEVERMORE_BASE_URL` precedent: the document lives on another host
  than the inference API, so the base-URL override cannot carry it.
  An OVERRIDE is an explicit request and is never gated; the default
  URL is unbidden traffic like any other, so `NM_NO_UNBIDDEN_FETCH`
  governs it (the suite pins that knob and never reaches the
  network).
- **The join**: the tier's own entry first, the SIBLING tier's entry
  for the ids the tier's own entry does not carry (the filing moves),
  and the tier's own window always wins (minimax-m3: 1M on Go, 512k
  on Zen — still true 2026-12-05). The generated table fills the ids
  the document does not carry, and is the offline fallback.
- **The drift, measured 2026-12-05**: the Go tier serves 37 ids, the
  Zen tier 110; the document knows 31 and 83 of them — exactly the
  chat models, on both tiers. The ids it does NOT know are the
  non-chat types (Go: `gemini-decision-1`, `gemini-embedding-2`,
  `gpt-6-luna-decision`, `jev-1.14`, `qwen3-embedding-8b`,
  `text-embedding-3-small`; Zen: the same classes plus
  `jev-1.13`/`jev-1.13-free`), so the runtime resolution buys the
  window between "models.dev indexed a new chat model" and "the
  next release regenerated the table", and NOT the models neither
  source knows. The 2026-10-23 record (36/85 served, 34/81 known,
  `omen-alpha` the freshest miss) stands as its date's snapshot of
  the same lag.
- **The console API** (`GET https://opencode.ai/console/api/providers/opencode`,
  173,050 B, **200 with the API key** — `Authorization: Bearer`,
  not `x-api-key`; 126 KB at the 2026-10-31 probe) carries the same
  facts per model and then some (`limits`, `capabilities`,
  `name`, `modelId`/`apiId`, `available`, `enabled`, `family`,
  `status`, `type`, `variants`) — but it is the ACCOUNT's view of
  the **Zen** tier only: 111 models, covering every one of the 110
  live Zen ids and 20 of the 37 live Go ids. It is an undocumented
  console surface, so nevermore does not depend on it; it is
  recorded here as the fast alternative (~39× smaller than the
  document) and as the measurement behind that decision.
- **The premise changed under the design** (2026-12-05): this
  second fetch existed because the tier's `/models` carried ids
  only. It now carries the label, the window, the capability
  claims and the cost first-party (§5), on the same request that
  answers membership — richer than the document's entries, and
  without the 6.7 MB download. nevermore's decision, made the same
  day: the tier's own ENTRY is the first source (the generator
  resolves the shipped tables from the same catalog, so the
  snapshot and the live row agree), the shipped table second, the
  document LAST — fetched only when a live chat entry lacks a
  window, a degenerate shape the 2026-12-05 wire does not carry,
  so the fetch is dormant machinery the seam's tests still pin.
  The join's sibling rule is satisfied better than before: the
  tier's own window is now first-party on the tier's own entry
  (minimax-m3: 1M on Go, 512k on Zen, each from its own list). The
  seam above and the shipped tables are unaffected by the wire's
  change.

Practical shape for a static fallback: id + label (a title-cased id
is fine) + vision/context, exactly the four `NmModel`
fields. nevermore ships that as a generated table
(`src/catalog_data.h`, produced by `tools/generate-catalogs.py` —
which resolves the opencode tiers from the tier catalogs themselves
since the re-probe, no document download), and a
live fetch does **not** replace it with bare ids: the wire supplies
**membership** and every id is **enriched from the tier's own entry
first** (the live truth since 2026-12-05), the shipped table second,
the document last — so the context window and vision the picker and
the context gauge read survive the fetch, and the list's non-chat
types (embeddings, decision, image, realtime, video, transcription)
are not membership. An id NO source covers is **not offered** at all
(the coverage rule: an id-only row is a half-row). Model
ids are expected to drift quickly — the live fetch is the source of
truth for membership; the embedded list is both the metadata source
and the offline fallback.

## 6. What nevermore must send (summary)

For `provider_opencode.c` (Go, provider name `opencode:go`) and the
`opencode:zen` vtable over the shared client:

- base URL `https://opencode.ai/zen/v1` / `…/zen/go/v1` (the
  parallel `/inference/…` family serves the same wire, §1);
- `Authorization: Bearer $OPENCODE_API_KEY` or the authinfo
  machine `opencode.ai` (nevermore resolves exactly one env key per
  provider; the ecosystem's `OPENCODE_ZEN_API_KEY` alias is not part
  of nevermore's contract — set `OPENCODE_API_KEY`);
- `User-Agent: nevermore/<ver> (nacre <nacre-ver>; <os> <arch>)` — the
  shared default from `src/identity.h`, the same identity
  `nevermore --version` prints (e.g.
  `nevermore/0.16.9 (nacre 0.12.0; GNU/Linux x86_64)`);
- **`x-opencode-session: <stable conversation id>` on every
  request** (Go hard-requires it; Zen free ids require it and
  charge nothing);
- **`reasoning_content` on every assistant message that carries
  `tool_calls`** when the client streams/replays thinking traces
  (empty string is accepted when the trace was not kept) — without
  it the `deepseek` endpoint refused the round (§3; 2026-11-18 the
  refusal does not reproduce any more — a 2026-12-05 spot-check
  returned 200/200/200 — so this is the dated
  record). Nevermore's
  agent attaches the trace only when its echo mode says so
  (`reasoning_echo = tools` is exactly this, and the smallest such
  setting; `all` also covers answer rounds; `turn` keeps only the
  active turn's tool-call messages, presence included), so the key
  must be `tools`, `turn` or `all` for `opencode:go` DeepSeek
  routes — `all` is the
  built-in default, and the mode is frozen for a chat once a trace has
  been sent;
- catalog `GET {base}/models`, tokenless — the entries have
  carried full first-party metadata since 2026-12-05 (§5);
  nevermore resolves each row off the tier's own entry (the first
  source since the re-probe), the shipped table and the document as
  fallbacks, and filters to `type:"chat"` — the list also carries
  embeddings, decision, image, realtime, video and transcription ids,
  and they are not membership for a chat client (§5.1). A
  canned-wire test must assert the header set, the resolution order
  and the type filter, per the project's test conventions;
- **`GET {origin}/zen/go/v1/usage`** with the same bearer key (plus
  `x-opencode-org-id` for a multi-workspace key) is the Go
  allowance: three windows, percent USED, `ok` / `rate-limited`
  (§7.1). A `403` there means "no Go allowance visible", not a
  transport failure — no subscription, or (2026-12-05) a bogus
  org id answered `Workspace access denied`;
- **no Zen balance** is readable at any endpoint a client can call
  (§7.3) — a paid round's `402` is the only "exhausted" signal.

## 7. Credits and usage limits (probed 2026-10-31; re-probed 2026-12-05)

The two tiers do not share a credit surface: the Go allowance is
readable over the wire, the Zen purse is not readable at all.

### 7.1 The Go allowance: `GET /zen/go/v1/usage`

```bash
curl -H "Authorization: Bearer $OPENCODE_API_KEY" \
     -H "x-opencode-org-id: <workspace id>" \
     https://opencode.ai/zen/go/v1/usage
```

Response `200` (live, 2026-12-05; the 2026-10-31 sample was the
same shape):

```json
{
  "usage": {
    "rolling": {
      "status": "ok",
      "percent": 0,
      "resetsAt": "2026-12-05T07:33:58.000Z"
    },
    "weekly": {
      "status": "ok",
      "percent": 73,
      "resetsAt": "2026-12-07T00:00:00.000Z"
    },
    "monthly": {
      "status": "ok",
      "percent": 36,
      "resetsAt": "2027-01-01T09:33:36.000Z"
    }
  }
}
```

| Field      | Meaning                                                                                                     |
| ---------- | ----------------------------------------------------------------------------------------------------------- |
| `percent`  | **USED**, 0–100, of that window's allowance. Not remaining.                                                 |
| `status`   | `"ok"` or `"rate-limited"` — the whole vocabulary; a rate-limited window refuses requests until `resetsAt`. |
| `resetsAt` | ISO-8601 UTC instant of the next reset.                                                                     |
| `rolling`  | 5 hours from the window's FIRST use (so its reset moves with the first request, not the clock).             |
| `weekly`   | UTC calendar week.                                                                                          |
| `monthly`  | The paid period (the subscription anniversary, not the calendar month).                                     |

The dollar cap behind each percentage was plan metadata off the wire
at the 2026-10-31 probe (Console's product catalog):

| Plan     | Price      | 5 h | Week | Period |
| -------- | ---------- | --- | ---- | ------ |
| Go       | $10/mo     | $12 | $30  | $60    |
| Go Plus  | $40/mo     | $48 | $120 | $240   |
| Go Teams | $20/member | $12 | $30  | $60    |

Since 2026-12-05 the **tier catalog** carries a per-model
`go.monthly_usage` in dollars per plan (§5) — `glm-5.3` says
`{go: 200, go-plus: 400, go-teams: 205}`, most flash models
`{go: 15, go-plus: 60, go-teams: 20}` — a different fact from the
window caps above (per-model monthly dollars, not plan-wide 5 h /
week / period caps), and one whose exact reading is unprobed. The
window caps remain off this wire.

Rules:

- **`status` is a two-value union.** OpenCode's own schema
  (`packages/core/src/usage-limits.ts`, `GoMeter`) is
  `Schema.Literals(["ok", "rate-limited"])`, and its mapper is
  `limited: value.status === "rate-limited"`. There is no warn
  tier: a window either has room or refuses, and the reset instant
  is what says when the refusal ends.
- **Not per model.** The three meters are workspace-wide (the
  2026-12-05 body is the same shape). The
  per-model caps in the Console are _budget policies_
  (`per: "set" | "model"`, `coverage: "all" | "models"`) on a
  different surface, `/console/api/policies/current-budgets`,
  which answers `403` to a plain inference key (re-probed
  2026-12-05: `{"_tag":"Forbidden"}`). "Higher usage
  limits across the models below" (the marketing page) means the
  allowance spans models; it is not an endpoint shape.
- **Auth:** `401 AuthError` for a bad/missing key; **`403` = no Go
  allowance visible** (OpenCode treats it as "no allowance to
  show", not as a failure — the 2026-10-31 probe read it as "the
  member does not subscribe to Go"). `x-opencode-org-id`
  names the workspace: OpenCode always sends it, and a _bogus_
  value answered `400` with an empty body at the 2026-10-31 probe
  but **403 `api_error` "Workspace access denied"** at the
  2026-12-05 re-probe; a single-workspace key
  works with it omitted.
- **The path is absolute from the origin.** nevermore's fetch driver
  (`nm_fetch_begin`) sends the credits `endpoint` string verbatim as
  the request target and takes only scheme/host/port from the base
  URL — which for Go ends in `/zen/go/v1`. The endpoint is therefore
  `/zen/go/v1/usage`, not `/usage`: the short form asks
  `https://opencode.ai/usage`, gets the marketing site's
  `404 text/html`, and every window renders unknown. The canned-wire test
  asserts the request target, because a canned body cannot tell a
  wrong path from a right one.
- Query parameters are ignored (`?group_by=model`, `?detail=1`
  return the same body; re-probed 2026-12-05, byte-identical).
- Because the plan is not on this wire, a client must show
  **percent**, not dollars: the cap table above turns 26 % into
  $7.80 only for a known plan, and no endpoint reports the plan.
- **How nevermore renders the three windows.** The wire's `percent` is
  USED; the mapper inverts it once, so a cell reads REMAINING
  (`100 - used`), and `/credits` states that polarity in its header
  rather than flipping mid-line. All three windows reach the status
  row — the monthly included, which is the one a plan decision hangs
  on — as `100%·5h 74%·w 37%·mo`, with the paid period admitted last
  and dropped last when the row narrows. A `rate-limited` window
  prints `5h!` in its own slot (the surface has no warn tier: it has
  room or it refuses), and every bracket prints its `resetsAt` as a
  countdown, since the percentage alone does not say when the window
  comes back. Rules and the exact cell grammar live in
  `ARCHITECTURE.md` ("Credit cells").

### 7.2 The per-round spend: `usage.opencode`

A streamed Go round's usage object carries the gateway's own
accounting alongside the OpenAI fields (live sample, 2026-12-05):

```json
{
  "prompt_tokens": 19,
  "completion_tokens": 3,
  "total_tokens": 22,
  "cost": 0,
  "opencode": {
    "billing_source": "go-plus",
    "list_cost": 0.00000435,
    "allowance": 0.0000058,
    "tokens": {
      "input": 19,
      "output": 3,
      "reasoning": 0,
      "cache_read": 0,
      "cache_write_5m": 0,
      "cache_write_1h": 0
    }
  }
}
```

- `cost` (the standard OpenAI extension) is `0` on a subscription
  round; `list_cost` is the round's list price and `allowance` the
  part drawn from the plan.
- `billing_source` read `"go"` on every Go round probed 2026-10-31
  and reads `"go-plus"` on every round probed 2026-12-05 — the box
  moved to the Go Plus plan, so the spelling names the plan that
  paid; other plan spellings (`go-teams`) are unprobed. A credited
  Zen round could not be reached (empty balance), so the Zen-side
  spelling is unprobed too. The same block rides the Responses
  route's `usage` and the messages route's `message_delta`
  (§3), not just chat-completions.
- It is a per-round CHARGE, never a remaining figure: reconciling
  it with §7.1 needs the plan's cap, so a client keeps it as a
  session spend meter, not as a purse.
- `tokens.cache_write_5m` / `cache_write_1h` distinguish cache
  TTLs — a finer fact than the OpenAI `cache_write_tokens` this
  client maps.

### 7.3 The Zen purse is not over the wire

- `/zen/v1/{balance,credits,usage,me,key,account,billing,
  subscription,profile,limits}` all answer `404` (the marketing
  site's HTML; `balance` and `credits` re-checked 2026-12-05). The
  balance exists only in the web Console, and
  the upstream request for an endpoint is open (opencode issue
  #10448). Treat Zen's balance as unreadable — an unknown, never
  a zero.
- The empty-balance refusal is the `402` in §4, on both the
  chat-completions and the messages route. It carries **no**
  balance figure: it proves "cannot pay", not "the purse is 0"
  (the 2026-12-05 message spells the whole situation out and
  links the console billing page).
- The free-model trough is its own, separate cap:
  `429 {"type":"error","error":{"type":"FreeUsageLimitError",
  "message":"Free usage limit reached. Free models work in
  OpenCode (https://opencode.ai); subscribe to OpenCode Go to keep
  going: https://opencode.ai/go"}}` with a `Retry-After`
  in seconds (55501 observed 2026-10-31, 71665 on 2026-12-05 —
  both "the next daily reset" away). It is a
  rate fact, not a credit fact — and it answers even with **no**
  `x-opencode-session` (2026-12-05): on Zen the trough check
  precedes the session gate, where Go's session gate is first for
  every model (§2).
- What a client can therefore know for Zen: the per-round `cost`
  if a round reports one, and "exhausted" once a paid round 402s.

## 8. Unprobed / open questions

- No Zen credit on the box, so every **paid** Zen chat path was
  verified only as far as "the gateway parsed and routed" — no
  streaming delta from a paid Zen model was observed. The free
  ids prove the wire; the paid ids share the same
  `/chat/completions` route. Since 2026-12-05 "parsed and routed"
  also depends on the workspace's model-access policy: the `gpt-*`
  family 403s on this workspace before billing is ever consulted
  (§4), so a credited re-probe of those ids needs the policy
  lifted first.
- The `/zen/v1/responses` and `/zen/v1/messages` response shapes
  were not observed (they need a credited workspace). Not needed
  for the planned chat-completions integration.
- **A credited Zen round was never observed**, so the Zen-side
  `usage.opencode.billing_source` spelling is unknown; the Go side
  has read `"go"` (2026-10-31) and `"go-plus"` (2026-12-05, §7.2),
  and whether a credited round reports a remaining figure
  is unknown. The Zen purse itself has no endpoint (§7.3), so the
  gap is the round's own payload, not a balance call.
- **A `rate-limited` Go window was never observed** (§7.1): the
  vocabulary comes from OpenCode's schema, not from a refusal on
  this box. What a Go round answers once a window flips (a `429`?
  a `402` with the Zen body?) is unprobed, and so is whether the
  gateway names the window that refused.
- Go rate-limit / 429 headers on a **paid** Go round were not
  observed (the free tier's `429` + `Retry-After` is §7.3).
- Whether Zen's free-model gate ever accepts a non-OpenCode
  client beyond the session header is documented as flatly "no";
  the observed message says exactly that. Treat free access as
  best-effort. (Re-probing the 200 path waits for the trough to
  reset: while it is empty the 429 answers before the gate,
  session header or not.)
- `x-opencode-session` uniqueness expectations (per turn? per
  process?) are not specified beyond "stable session ID"; the
  docs' "each conversation" is the only guidance.
- **What exempts a `call_00_ET_…` tool-call id from the replay
  check on the `deepseek` endpoint** (real and fabricated ids both
  passed, 3-group ids and another tag both failed — §3). The shape
  is the issuing upstream's choice, so no client can lean on it,
  but the predicate is unexplained.
- Which upstreams serve which Go model id in general (only
  `deepseek-v4.1-flash`, `deepseek-v4-flash` and `glm-5.3` were
  sampled), and whether the routing mix is stable over time — if
  `deepseek` is ever the _only_ upstream, the echo stops being a
  coin-flip workaround and becomes mandatory. Attribution is
  harder now than at the 2026-09-22 probe: `x-opencode-endpoint-id`
  is still gone and the new `x-zen-model` names the model id, not
  the upstream, so the wire names no host at all.
- **The cache is per-UPSTREAM** (probed 2026-10-21, `deepseek-v4.1-
  flash`): the gateway load-balances one model id across several
  upstreams (`x-opencode-endpoint-id`: `deepseek`, `novita-deepseek`,
  `deepinfra-dsv4.1flash`, `orcarouter`), and each upstream has its
  OWN cache. So a byte-identical body can miss (the same body sent
  twice landed on two upstreams), and a fresh upstream can answer
  `429 {"type":"server_error","message":"Upstream request failed:
  Endpoint is rate limited"}`. A cache measurement on this stack is a
  SHAPE confirmation, not a benchmark.

## 9. Corrections to the pre-work notes

- **The Go allowance IS readable** (`GET /zen/go/v1/usage`, §7.1):
  three workspace windows, percent used, `ok`/`rate-limited`. The
  marketing page's "limits across the models" is not an endpoint
  shape; per-model caps are Console budget policies on a different
  surface.
- **The empty Zen balance is a `402`**, with
  `"Upstream request failed: Insufficient account funds"` on both
  routes at the 2026-10-31 probe (§4) — not the `401 CreditsError`
  the September probe recorded. The `CreditsError` type may still
  exist on another surface; on the two routes a client uses, 402
  is the shape. (2026-12-05: the message changed again — the
  "billed from your balance, not your Go subscription" wording
  with the console billing URL, §4 — the status and the meaning
  held.)

- **`/zen/v1/models` is public (tokenless)**, not key-gated —
  same as OpenRouter's catalog.
- **`/chat/completions` is the uniform Zen surface for all
  models**; the docs' per-model endpoint table is an internal
  routing note, not a client rule. The Anthropic route exists but
  wants `x-api-key` (and the Go tier's Anthropic route, 500 at the
  2026-10-31 probe, is live and takes both spellings — §3).
- **The session header is a hard 400 gate on Go and on Zen free
  ids**, and empty is as bad as absent.
- **The catalog carried ids only** at the pre-work probe —
  context/vision had to come from a static fallback
  (models.dev-derived), not from a metadata endpoint; and the
  static fallback must **enrich** the live fetch by id rather than
  being replaced by it (otherwise every live model reads back with
  `-1` context). Corrected again 2026-12-05: the tier catalog now
  carries the label, the window and the capability claims
  first-party (§5), so the enrichment design is a choice, not a
  wire necessity — nevermore's runtime still makes it.
- **`[DONE]` is not the last SSE event** (a `cost` event trailed it
  when it appeared at all — `minimax-m3` sends no `[DONE]`, see
  §3; the trailing event is gone since the 2026-12-05 re-probe and
  `cost` rides inside the usage object) and **`: keep-alive`
  comments are common**, both already
  tolerated by `sse.c` but worth asserting in the canned-wire test.
  The completion check must therefore rest on a non-empty
  `choices[0].finish_reason`, not on the `[DONE]` marker.
- **A Go model id is not one upstream** (§3, 2026-09-22): the
  gateway load-balances a single id across several endpoints
  (`novita-deepseek`, `deepseek`, `deepinfra-dsv4.1flash`,
  `orcarouter`… for `deepseek-v4.1-flash`) and they do not validate
  alike — so "the same request sometimes 400s" is a real property
  of the route, not a client bug, and `x-opencode-endpoint-id` is
  the only way to tell which host refused. Corollary: the Go tier's
  DeepSeek thinking-mode replay rule (§3) cannot be modelled as a
  per-model id property; it is per-endpoint. (2026-11-18: the header
  is gone and the 400 no longer reproduces — see §3's note; this
  bullet stands as the 2026-09-22 record. Still true at the
  2026-12-05 re-probe: no endpoint-id header, and the replay
  400 stayed absent.)
