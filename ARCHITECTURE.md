# ARCHITECTURE.md: nevermore

The durable design: what each module is, why it is shaped that way, and the
principles every decision is judged against. Read the relevant section before
touching a module. A change that contradicts it needs the principle re-argued at
the root, not worked around.

Wire truth lives in the tracked `docs/*-API.md` specs. A rule is stated here as
the rule, never as a pointer to a note that does not ship.

nevermore is an interactive coding agent in pure C: five providers (Ollama
local and cloud, OpenRouter, OpenCode Go and Zen) over a hand-rolled
HTTP/1.1 + SSE transport with OS-native TLS, a nacre TUI front end modeled on
ditty, and first-class portty support.

Pre-alpha: **no backwards-compatibility constraint.** APIs change freely; never
write migration shims, compat wrappers or deprecated aliases. Fix a design flaw
at its root (refactor the types and seams), not by patching around it.

## Contents

- [Principles](#principles)
- [Source map](#source-map)
- [Providers and catalogs](#providers-and-catalogs)
- [Configuration](#configuration)
- [Wire client and transport](#wire-client-and-transport)
- [Agent loop](#agent-loop)
- [Conversation state](#conversation-state): session, context, skills,
  file ledger
- [Tools](#tools)
- [Images](#images)
- [Chat UI](#chat-ui)
- [The chat transcript protocol](#the-chat-transcript-protocol)
- [Naming](#naming)
- [Platform contracts](#platform-contracts)

## Principles

- **Event-driven.** No polling loops, no threads beyond what tests and the OS
  require, no blocking sleeps. nacre owns the event loop and nevermore reacts
  (socket readable, feed parser, callback, render). If a nacre limitation forces
  a compromise (a blocking read, a poll, a side thread), **improve nacre**
  instead of working around it here.
- **Memory reuse.** Never churn the heap. Transport read buffers and SSE/JSON
  parse buffers are allocated once per connection (or app lifetime) and reused;
  per-event values are borrowed pointers into them. Tools and session use
  growable buffers, never realloc-per-token. A malloc/free per streamed token or
  SSE event is a bug. One allocation per tool call or turn is fine.
- **No regex.** SSE parsing, tool search and command parsing are character-level
  scans and state machines (`strncmp` over literals), never POSIX regex.
- **Minimal dependencies.** Hand-rolled transport, OS-native TLS.
- **Prefix-cache stability.** The whole session rides every request, because
  a sliding window or a guessed token budget would change the request prefix the
  provider's prompt cache keys on. Anything that would alter earlier bytes
  mid-chat (the system prompt, the reasoning echo fields, an image's text
  marker) is either frozen once, resolved while the prefix is cold, or
  appended at the end of the session. The cache is now
  REQUESTED on the Anthropic family (docs/OPENROUTER-API.md §10), so the
  guarantee is load-bearing on the bill and not only on the wire: a byte that
  drifts is a paid-for cache miss.
- **Transparency.** Everything the model received is in the transcript.
  Anything the harness injects (a synthetic user message, an image the
  provider will strip) is shown at the point it was injected, in a role that
  says who is talking (warnings are red). A hidden injection is a bug.
- **Never invent a number.** Context and usage figures are provider-reported or
  catalog metadata, never estimates. An unknown fact reads as unknown (`-`, or
  absent), and a reported `0` is not the same as unreported.

## Source map

```
src/                the nevermore binary: entry point, config, providers, wire client,
                    transport, SSE, JSON, agent loop, tools, skills, session, TUI
                    (headers live beside sources; a CLI app, no library)
tests/              standalone test binaries (RUN_TEST/TEST_SUMMARY pattern)
tools/fake-ollama/  stdlib fake provider for manual runs
tools/wire-replay/  replay server for captured wire dumps
docs/               wire specs and platform notes
```

- `identity.h`: the one version string and User-Agent token, plus the app
  identity facts
- `args.{h,c}`: argv grammar, pure C
- `nevermore.c`, `provider*.c`, `source.c`, `catalog_data.h`: provider registry,
  vtables, shared OpenAI-compatible surface, picker data
- `conf.c`: config store and its layers
- `request.c`: the shared request-header set and the one-shot HTTP exchange
  engine (connect/read/deadline loop; the fetch and web-tool wrappers ride it)
- `openai_client.c`: shared wire client, SSE, usage mapping
- `transport*.c`, `addr_cache.c`, TLS backends: connect walk, TLS handshake
  phase, HTTP framing
- `agent.c`: agent loop state machine
- `session.c`, `context.c`, `skills.c`, `file_ledger.c`:
  conversation state
- `tools*.c`, `httpget.c`, `html_text.c`, `url.c`, `idna.c`, `proc*.c`:
  tools, the shared bounded GET, the HTML-to-text converter, the URL
  resolver (with the punycode host encoder behind it) and the process-job
  registry
- `chat_app.c`, `markdown*.c`, `colors.c`, `spinner.c`, `image*.c`, `sysout.c`,
  `banner.c`: the TUI
- `columns.c`, `size.c`: the two formatters a row shares — a field filled to a
  count of terminal COLUMNS (nacre's display width, never a byte field width),
  and a human byte size

## Providers and catalogs

### Registry and adding a provider

The registry (`src/nevermore.c`) is a table of vtables (`nm_<name>_provider`,
declared in `provider_internal.h`) indexed by `NmProviderId`, so **enum order is
the discipline**. Adding a provider touches, in one change:

- a `src/provider_<name>.c` vtable and its registry line;
- the `NmProviderId` arm in `provider.h` and the extern in
  `provider_internal.h`;
- `provider_labels[]` in `source.c`;
- `TEST_PROVIDER_SOURCES` in `tests/Makefile.am` (one variable, referenced bare)
  and `scripts/w32-wine-check.sh`;
- `test_source.c`'s provider-count assertion;
- main.c's usage text, and the README if user-visible.

`grep -rn provider_ollama_local` finds every spot. Stack arrays bounded by
`NM_PROVIDER_MAX` need nothing until the registry passes 16.

A provider on the shared OpenAI-compatible wire (all six) also registers an
`NmOpenaiCompat` descriptor in `provider_openaicompat.c`: its endpoint builders,
static table and a row mapper for one catalog entry. Its vtable's chat and
catalog slots point at the shared functions, and chat is event-driven only
(`chat_begin` + `chat_step`, the drive the agent uses) — a blocking chat entry
point is deliberately absent. A provider that diverges beyond the descriptor
keeps its own slots (Ollama's catalog machine, below). This is
deliberately **not** a registry-level base class: the vtable stays flat, and a
descriptor that needs a callback per slot is the sign that the provider does not
belong in it.

`provider_openaicompat.c` owns the chat endpoint's one build site
(chat_begin), a process-lifetime live-catalog cache indexed by `NmProviderId`
(two tiers of one service never share a cache), the async fetch seam, and the
merge loop. The merge loop is the only place that copies an id or label, presets
a field, or commits a cache, so a provider cannot silently drop a field the
picker or agent reads. A table-enriched live catalog must copy every field those
readers use.

**Request headers** a provider needs (OpenCode's session id,
OpenRouter's app attribution) go through the shared client's `NmExtraHeader`
array, between the auth header and the UA. The shared client appends them in
order so the one chat implementation cannot drift. A value must outlive
the queue call: a literal, a process-static slot, or the environment's own
string.

**Request BODY fields** a provider needs go through the endpoint's one
`body_extra` hook (`void (*)(const NmProvider *p, NmJson *body)`), set where the
endpoint is built (OpenRouter's `service_tier` and `provider.max_price` today;
ollama's `keep_alive` or a future provider's field tomorrow). The composer calls
it with the body object FIRST, before nevermore's own fields, so nevermore's
shape always wins: a provider can add a field but never repoint `model` or
`messages`. The hook composes with `nm_json` (never a `snprintf`'d JSON string),
and a built node that is grafted is the same node, so a second writer merges
into an existing object instead of creating a rival member. The endpoint
carries its own provider (`NmOpenaiEndpoint.provider`) for a two-tier provider,
set by `openaicompat_preset` — the one place every endpoint is born; a
hand-built endpoint (a unit test) leaves it NULL and the hook tolerates it.

**The model id is the provider's grammar**, not the client's. Two vtable hooks
on `NmProvider` own it: `request_model` composes the id a WIRE request carries
(the catalog id plus the provider's active routing mode — a `:nitro`-style
suffix), and `catalog_model` resolves a wire id back to the catalog id a lookup
uses (OpenRouter's four ROUTING variants are dropped; its CATALOG variants such
as `:free` are entries of their own and stay). NULL on both means "the id is the
request's model, verbatim", which every other provider uses. `model_entry` (the
ONE catalog lookup behind the window, the vision claim, the tool-use claim and
the image-gen badge) asks `catalog_model` first, so a suffixed id keeps its row,
while the agent's `a->model`, the status row and the session keep the catalog
id — a wire id is never a display fact. The provider's pricing/routing
vocabulary (`NmProviderKnobs`: which scoped keys exist, and the canonical
spelling of each value) is the third tail field, read only through the store's
installed scoped-value validator.

**Auth preflight:** a provider that `needs_auth` with no key configured is
announced before the turn (`warn_missing_key`, at startup and on `/provider`).
It uses the same `nm_provider_api_key` seam as the request, so an `~/.authinfo`
entry counts and `getenv` is never consulted directly.

### The catalog seam

`provider.h` exposes two drives over one parse:

- `models()` is **blocking**: `models_begin` + `nm_catalog_run` +
  `models_cached`.
- `models_begin/step/source/wait_ms/end` is the event-driven drive.
  `models_cached` is the **never-fetching** read to use after a terminal
  step; calling `models()` after a failed fetch would start a second,
  blocking one. `models_begin`
  returns 0 when there is nothing to fetch (cached, gated off, or already in
  flight).

The engine is `NmFetchStream` (`request.c`, a thin JSON wrapper over the
shared `NmExchange`), an async one-shot JSON fetch with a per-request
**inactivity** budget (5 s of silence). A total budget cannot
tell a slow peer from a hung one (the OpenRouter catalog is ~907 KB: ~0.3 s from
the Cloudflare edge cache that serves it today, 2-3 s when a miss makes the
origin generate it — the re-probe's "fast until it isn't", docs/OPENROUTER-API.md
§2). The window covers a stalled **send** phase too (armed at `NM_CONN_SENDING`
and re-armed on a writable wake): the connect walk and TLS handshake keep
their own budgets, but a peer whose window is closed announces nothing and
would otherwise leave `wait_ms` at -1 forever.

The catalog source (`source.c`) is the model picker's data seam: `NmListSource`,
not `NmSource`, because `transport.h` owns `NmSource` for a waitable I/O source.
A provider with no live catalog answers at `fetch_begin`, so sync and async look
alike to the picker.

Rules that follow from where the seam runs:

- **The UI thread reads `models_cached`, never `models()`.** A live fetch there
  freezes the TUI for the whole round trip and, with a dead peer, pays the
  deadline again every round. The agent's catalog readers (`nm_agent_new`,
  `begin_round`) also read the cache and degrade correctly when cold: an unknown
  model claims no capability and keeps its tools. The one-shot CLI is the
  exception, because it has no event loop to protect: ask mode warms the catalog
  before building the agent, as `nevermore models` does.
- **The fetch is waited on directly, never polled.** `nm_chat_app_sources`
  emits the agent's source, an in-flight catalog fetch's socket, an in-flight
  balance fetch's socket, then the jobs (`TUI_IO_SOURCE_MAX` is full: 29 jobs
  plus those three). A fetch that goes silent is bounded by its own deadline
  (`models_wait_ms` / `nm_credits_fetch_wait_ms`, folded into the tick timeout
  by the app's timer table), so the loop is event driven end to end and no
  fetch depends on which state the agent is in. Asking "is the agent waiting on
  I/O?" is still a question about the agent (`nm_agent_source`), never the
  app's first source: during the tool phase the agent's own source is the
  worker's response pipe (or a job handle), never a fetch's socket; reading a
  fetch's socket as the agent's would end the step loop before the tool runs,
  with nothing left to resume it.
- **The context window, vision claim and tool claim are resolved at the point of
  use** through one lookup (`agent.c`'s `model_entry`), so a catalog warming
  mid-chat moves the gauge and the tier color with no push.
- **The vision clause lives in the system prompt**, so it is resolved only while
  the active model's prefix is cold: at the chat's first request and at every
  model change. `apply_vision_clause` inserts or removes it in place through
  `nm_context_set_vision` and keeps the `<env>` splice offset in step, gated by
  a `clause_pending` flag that `begin_round` clears. A catalog warming for the
  same model mid-chat never churns a warm prefix, and switching away and back
  restores the earlier prompt byte for byte.
- `/model <exact id>` validates against the cache; an id the cache cannot
  confirm opens the picker with the text as its query. `! <id>` is the exact-set
  escape hatch.

### Catalogs are generated, with full coverage

`tools/generate-catalogs.py` (`make catalogs`, a release-time step) resolves
every provider's catalog and writes `src/catalog_data.h`, the fallback the app
uses until runtime resolution lands. A model is in the catalog only when its
label, context window and capability claims are all known; an id-only row would
show a `-` window and a silent gauge, and a model nobody serves is a footgun.
Sources:

- OpenRouter: `/api/v1/models?limit=1000`.
- Ollama cloud: `/v1/models?verbose=true` (the whole catalog in one request; the
  native `/api/tags` plus one `/api/show` per model cost 29.9 s for the
  23-model catalog of the 2026-10-23 probe — 27 rows at the 2026-12-05
  re-probe, so the fan-out's cost only scales).
  The native machine is the fallback for a peer that does not speak it.
- OpenCode tiers: the tier's own tokenless `GET {base}/models` is the
  truth — every entry has carried full first-party metadata since the
  2026-12-05 re-probe (label, window, capabilities, richer than the
  models.dev document the old design fetched as a second stage). Rows
  resolve in `provider_opencode.c` as entry → shipped table → document:
  the live entry first (the tier's OWN window, which is what the
  tier's-own-window rule always wanted), the generated table second
  (the same catalog's snapshot and the offline fallback), and the
  catalog document at `models.opencode.ai/api.json` LAST — fetched
  only when a live chat entry lacks a window, a degenerate shape the
  2026-12-05 wire does not carry, so the fetch is dormant machinery
  the seam's tests still pin. Non-chat types on the list (embeddings,
  decision, image, realtime, video, transcription) are not membership:
  nevermore is a chat client. The document, when it does fire, is
  fetched at most once per process, shared by both tiers, and read
  with the kept parse (`nm_json_parse_kept` keeps the two wanted
  members instead of building a 50 MB tree).
  `NEVERMORE_OPENCODE_CATALOG_URL` overrides it explicitly and is
  never gated; the default URL is unbidden traffic and
  `NM_NO_UNBIDDEN_FETCH` governs it. See `docs/OPENCODE-API.md` §5.1.

### Model flags

- `vision`, `image_gen` and `tools` are picker UX and agent inputs. Every badge
  is a **positive claim only**: the flags are 0 when a catalog says nothing,
  which is not "known absent". 🔧 shows iff `tools == 1`.
- **`NmModel.tools` is tri-state wire truth.** OpenRouter filters a request's
  endpoints by the parameters it carries, so a toolset sent to a model without
  `"tools"` in `supported_parameters` 404s the whole request. `1` = claimed; `0`
  = the catalog says nothing (send, as before); `-1` = listed without tools
  (omit `tools` and `tool_choice`). Sources: OpenRouter's `supported_parameters`
  (the only place `-1` arises), OpenCode tables' `tool_call` (never `-1`, since
  its endpoint takes a toolset regardless), and Ollama (`0`). See
  `docs/OPENROUTER-API.md` §2.
- The `/model` argument is a small query grammar (`ModelQuery`,
  `model_query_parse`): free text (id substring) plus `cap:vision`,
  `cap:image`, `cap:tools`, `tag:NAME` and `ctx:<op>N` (`>N`, `>=N`, `<N`,
  `<=N`, `=N`, bare N = at least, `k`/`M` suffix). Tokens AND together, and a
  malformed token is a named refusal, never a silent id query. The capability
  claim was spelled `@vision` until the prompt's file mentions took `@`; the
  old spelling is refused with the replacement, not reinterpreted.
- The picker's right-aligned meta column (`ctx 👀 🖼 🔧`) is display-only. The
  row's item stays the bare id, so compose never sees the meta, and the item
  truncates first.
- **Reasoning effort is a per-model catalog vocab, not a provider knob.**
  `NmModel.effort_levels` is the `"|"`-joined level list and
  `effort_default` the catalog's default (NULL = no selectable effort: the
  model reasons implicitly or fixed, and there is no knob). Sources: Ollama
  Cloud's `supported_reasoning_levels[].effort`, models.dev's first `type: effort`
  `values` (toggle-only and budget-only rows get no knob), and OpenRouter's
  provider-level shorthand enum gated on `supported_parameters` carrying
  `reasoning`/`reasoning_effort`. The default, where the catalog names one,
  is that same row's own field (Ollama Cloud's `default_reasoning_level`,
  OpenRouter's `reasoning.default_effort`; models.dev names none) — adopted
  verbatim under the same gate as the levels, informational only, and shown
  by `/effort` so an unset effort still names what the request will do by
  default. The wire shape is one top-level
  `reasoning_effort` field on every probed provider (the object shape is
  rejected by OpenCode Go); the endpoint's `effort_wire` declares it, the
  composer stays a dumb serializer, and the agent validates the level
  against the current model's list — refuse, never clamp, because the wire
  enum is wider than some catalogs. Two Ollama-local facts are deliberately absent: the daemon was
  unprobed, so local rows claim no levels and local endpoints send nothing.
  See the `docs/*-API.md` wire specs for the probed shapes.

## Configuration

`src/conf.c` is the config store. **One name per knob, one resolution order**
(default < user file < runtime shadow < environment < CLI), and never a proxy:
machinery resolves each value from the store at its point of use. The app writes
only the shadow, never the user file.

- **`model` is provider-scoped, and only `model.<provider>` is a key.** A model
  id belongs to one provider (the same id can even carry a different window on
  two tiers of one service), so the scoped spelling (validated through the
  registry hook that `provider =` uses) is the memory:
  `-m > $NEVERMORE_MODEL > shadow model.P > user model.P` for the provider the
  run resolved, and just the two persisted layers for any other. There is no
  plain `model` key at all — a persisted global id could only fire on a
  provider with no memory, which is exactly the state that must ask.
  `-m` and `$NEVERMORE_MODEL` are that provider's top layers, bound once by
  `nm_config_bind_model`; a `/provider` switch never carries the pin.
  `nm_config_model_for` is the single implementation. `/model` and the picker
  write `model.<provider>`; `/config` shows the active provider's scoped row.
- `provider` has a built-in default (`ollama:local`); the model has none. With
  every layer empty, ask mode exits 1 before any traffic and the TUI refuses the
  send until `/model` sets one (one hint spelling, `nm_config_no_model_hint`).
- **The echo knobs are modes, not bools** (`off` / `tools` / `turn` / `all`, one
  vocabulary and canon, with the old bool spellings and the vendors' history
  names folded in). `reasoning_echo`
  (trace text) and `signature_echo` (`reasoning_details`) are each decided by
  their store key alone, with no provider layer and a built-in default of `all`.
  Each has its own freeze latch in the agent (see [Agent loop](#agent-loop)). A
  `/config` row shows what the **next request will send** (the frozen mode, else
  the store's value), not what the file says.
- Values are resolved at the point of use, so `/config set temperature 0`
  applies to the next round. A request field with no default (`temperature`,
  `max_tokens`) is not sent when unset.
- **Reasoning effort is runtime state, not a store key.** The vocab is per
  model (see [Model flags](#model-flags)), so a durable `effort.<provider>`
  key would survive exactly the model change that must clear it, and the
  store's scoped grammar cannot spell per-model keys. The agent owns the
  current level (`nm_agent_effort`), resets it on every model change
  (re-setting the same id is not a change), and reads it at the point of
  use; `/effort` and `/config set reasoning_effort` are one write path onto
  it, and `/config` shows it as `this chat`. Unlike the echo modes it is
  never frozen: the field rides top-level, outside the cached prefix, so a
  change applies to the next round for free.
- **One presentation rule for a config fact.** `nm_config_view` (`NmCfgView`)
  turns a resolution into the pair every surface prints: the value, and the
  layer that dictates it. A resolution with no text is `-` and `unset` — never
  "built-in default", which would claim a compiled-in value for the keys that
  have none (`temperature`, `max_tokens`, an unset `model`). `/config`'s rows
  and the knob commands' rows are one renderer (`config_row`) over that pair,
  so the same fact cannot read two ways; every command that writes ends in one
  sentence (`report_write`) over one write path (`config_persist`).

## Wire client and transport

### `openai_client.c`

The shared OpenAI-compatible client: Ollama, OpenRouter and OpenCode all
reuse it, and only endpoint, auth, headers and catalog differ. Wire truth:
`docs/OLLAMA-CLOUD-API.md`, `docs/OPENROUTER-API.md`,
`docs/OPENCODE-API.md`, all live-probed.

**Usage accounting is a contract** (`NmUsage` in `provider.h`): `prompt_tokens`
(input), `completion_tokens` (output), `total_tokens` (derived when absent),
`cached_tokens` = cache **read**, `cache_write_tokens` = cache **write**; `-1`
means not reported, which is never a reported `0` (a real miss). The dialect
mapping lives in one place, `parse_usage()`, the only reader of a provider's
wire keys.

The session ledger (`agent.c`) accumulates once per completed round. Each
accumulator has its own `seen` latch, since a sum cannot hold the unknown, so
accessors answer `-1` off the latch. The cache pair is paired: `sess_cache_read`
moves with `sess_cache_base` (the input of the rounds that reported a read), so
a round that omits the field is excluded from the rate, not counted as a miss.
The status row's `↓` is the sum of completion tokens, and `⚡` is cached over
prompt on read-reporting rounds. Output is never cacheable.

**A step drains every byte available.** `stream_one_step` loops `nm_read_body`
until would-block, so `NM_CHAT_PENDING` means "no more input is immediately
available". Callers step on socket readiness, and nevermore's own buffers (TLS
plaintext, chunk-decoder scratch, SSE staging) are not a wakeup source, so a
tail left behind waits for a wakeup that may never come. On Windows that is
permanent at the end of a turn (FD_CLOSE is consumed once); POSIX's
level-triggered poll only masks it. The one PENDING whose wakeup is not the fd
is the post-`[DONE]` tail below.

**A queued request is on the wire before the loop is asked to wait.** `PENDING`
from `nm_request_queue` means a real would-block (room is a genuine event) or a
stale-reuse redial in flight, never "the request is still in the buffer". A
queue that leaves `SENDING` with nothing sent is a wait no readiness model owes
the loop — POSIX's level-triggered poll happens to answer it, and Windows'
`WSAEventSelect` happens to answer a _declared_ interest at association
(measured: FD_WRITE on a connected socket, FD_READ for bytes that arrived under
a retired slot's event) — but the request itself can arrive before the loop's
next binding, and there is no reason to spend a round trip on the question. It is
the step drive's rule, which is what makes the pool's `acquire + queue` sequence
leave `READING` behind it.

**Provider response metadata is a per-round fact** with its own seam
(`NmRoundMeta` in `NmChatResult.meta`): the upstream that served
the round and the tier it was billed at (OpenRouter's chunk-level `provider`
and final-chunk `service_tier`), read by the client only when the endpoint's
`parse_served_meta` is set — `provider` is a generic word, and another wire's
means something else, so the gate is structural rather than a check of what
the other providers happen to send. `NmRoundMeta.source` names the reporting
provider, and it is set only when the wire actually reported something.

- The agent keeps the last completed round's copy (`nm_agent_round_meta`, zeroed
  at round start) and fires `nm_agent_on_round_meta` once per round that has
  something to say, since each tool round is a request of its own. A
  served-by round speaks only when it carries
  SIGNAL (a non-`default` tier, or an upstream different from the previous
  completed round's), because every chunk carries the upstream and a line per
  round is noise that buries the fallback it should reveal. The text has one
  spelling for both entry paths
  (`nm_agent_round_meta_served_text`) and prints through `nm_sysout_notice`, so a
  tool panel never starts on the notice's heels on either carrier.
- `served_notice` gates the **line**, not the capture:
  the hooks, the meta and `/context` ignore them. The notice is a system message
  that joins neither the conversation nor the saved session. An unreported
  tier reads "tier unknown" — a
  workspace default fills the field in server-side, so absent is not `default`.
- **A trailer that lands after `[DONE]` is still captured, on a bounded wait**
  (`tail_step`, 250 ms): a chunked response's terminator and trailers can arrive
  in a later segment than the marker. The deadline rides `chat_wait_ms`,
  the stream-inactivity deadline stands down meanwhile
  (`chat_finishing`), and however the tail ends the round is OK because
  the answer has already rendered.

**A provider's request-body cap is a wire fact, and crossing it is refused
locally.** Where a provider's own server bounds the request body (the Ollama
family: 32 MiB, byte-exact — `docs/OLLAMA-CLOUD-API.md` §6.19), the cap rides
the endpoint (`NmOpenaiEndpoint.max_request_body`, 0 = unknown/no cap) and
`nm_openai_chat_begin` refuses an oversized composed body BEFORE headers,
connection or queue: a local sentence naming the size, the cap and the way out,
instead of the provider's opaque "failed to read request body", which reads
like a transport failure and never succeeds on retry. The bound is not the
policy — `image_live` still owns keeping bodies small; the cap is the backstop
for a huge TEXT transcript, and the comparison is byte-exact (a body equal to
the cap passes, one byte over is refused — the provider's own cliff).

### Transport

Connection lifecycle and the TLS handshake are in `transport.c`; sockets,
HTTP/1.1 framing and chunked dechunking in `transport_socket.c`. TLS backends
are guarded stubs (`#ifdef NM_TLS_*`), one file per OS.

- **A request field is serialized at its exact length.** `rb_printf` measures
  (`vsnprintf(NULL, 0, ...)` + `va_copy`) before formatting into the growable
  buffer. A fixed scratch once dropped the tail of a long request line and glued
  the next header onto it (a 400). A body-less `GET` or `HEAD` carries no
  `Content-Length` (RFC 9110 §8.6); every other request states its body length,
  including a `POST`'s zero-length body.
- **The response head grows; its bound is a protocol limit.** The head
  accumulates in a connection-owned growable buffer (`head`, geometric growth,
  64 KiB cap `NM_RESPONSE_HEAD_MAX`, capacity reused across a pooled
  connection's exchanges); `scratch[4096]` is only the body staging/pending
  window, and each head read is at most 4096 bytes so body bytes arriving with
  the blank line always fit it. Past the cap is a named `response head exceeds
  65536 bytes` protocol error, not a generic malformed-head verdict — CSP-heavy
  sites (GitHub, Wikipedia) routinely exceed the old fixed 4 KiB scratch.
- **Connect policy is a per-connection address filter.** `nm_connect_async`
  is the unrestricted wrapper; `nm_connect_async_policy` carries the
  `NM_CONNECT_POLICY_*` bits, and `PUBLIC_ONLY` drops non-public addresses
  (`addr_policy.c`) from the resolved list before the walk (the cache keeps the
  resolver's full answer — the filter runs per connection, so a cached private
  address cannot bypass it; mixed answers keep only the public ones). Policy 0
  everywhere local endpoints are deliberate.
- **Connect is a bounded address walk** in the step machine. Addresses are
  dialled one at a time and a black-holed
  one (the v6-first address on a v4-only network) is abandoned after
  `connect_timeout` (default 750 ms) instead of the OS's ~130 s. Each abandoned
  attempt's address, family and cause are recorded as it happens, so the
  exhaustion summary names every dial (`all 2 attempts failed — <addr>
  (<family>): <cause>; …`) rather than only the last; a budget timeout names
  its knob (`(connect_timeout)`). The failure is process-global
  (`nm_connection_connect_error`) for the app's error line, and the summary is
  the one string a tool worker sees (the per-attempt notices reach the UI wire
  tap only).
- **Two tap seams, deliberately separate slots:** the wire tap's
  `on_connect_retry` (the recorder) and the UI's connect notice
  (`nm_transport_set_connect_notice`, installed by the agent around each round
  and routed to the system stream). The event carries the abandoned attempt's
  family (`NM_FAMILY_*`), named by `nm_family_name`.
- **`family_skip` is a hint, never a veto.** When one family burns the budget
  and a different family then answers, the latch defers the slow family to the
  **tail** of later walks, never drops it, so a `127.0.0.1` literal or an
  IPv6-only service stays reachable. It is the one switch: with it off the walk
  neither earns nor honors a latch, so a stale `skip_families` line is inert
  (`/config` marks it). A walk that failed everywhere latches nothing. The latch
  is resolved from the store at the point of use.
- **A name is asked once** (`addr_cache.c`). On the async path a blocking
  `getaddrinfo` is the UI thread (measured 200-300 ms for a name whose A record
  answers in 4 ms, and minutes on a network that drops DNS). A small
  process-local table keyed by host and port is consulted before `getaddrinfo`.
  Only two rules: an answer **expires** (`NM_ADDR_CACHE_TTL_SECONDS`, a minute),
  and nothing else invalidates. No negative caching, no persistence, and it
  stores the resolver's order with no policy, so the family latch can still
  reorder a remembered name. It holds more addresses than a walk dials
  (`NM_ADDR_CACHE_MAX_ADDRS`, tied to `NM_CONNECT_MAX_ADDRS` at build time). Any
  miss means "ask". It is UI-thread state, unlocked.
- **The TLS handshake is a phase** (`NM_CONN_HANDSHAKE`, between CONNECTING and
  SENDING) with its own budget (`handshake_timeout`, default 10 s, or `off`).
  **A step never waits:** the backend vtable is `handshake_new` (context, no
  I/O) plus `handshake_step` (one attempt, reporting WANT with `*want_write`,
  DONE, or ERR with a reason), so the event loop owns every wait and
  `nm_connection_source` declares exactly the direction asked (a standing
  WRITE on a connected socket would busy-loop). The budget lives on the
  connection (`hs_t0`, `nm_handshake_left`), and `nm_connection_wait_ms` hands
  the loop the remaining time as a deadline, since a silent peer produces no
  socket event. Schannel has no would-block status, so its step is an explicit
  state machine; its SSPI token is owned by the connection's context and freed
  exactly once.
- **A certificate refusal names its reason.** When the handshake fails on
  certificate verification the backend reports `certificate verification
  failed: <reason>`, not the library's generic text: mbedTLS maps its
  verification flags (expired, not yet valid, hostname mismatch, not trusted
  — self-signed or unknown issuer — revoked, revocation check failed; expired
  ahead of not-trusted), OpenSSL uses `X509_verify_cert_error_string` of
  `SSL_get_verify_result`; Schannel and Secure Transport keep their own
  wording (no live probe there yet).
- **A write backend reports progress, not a binary verdict.** A partial send
  returns the bytes accepted, and only would-block with nothing accepted is `-1`
  / `NM_WRITE_WOULD_BLOCK`. Answering "nothing written" for a partly sent buffer
  makes `nm_socket_step_send` re-send records already on the wire (a corrupt
  body, a 400). mbedTLS holds the record it could not flush, so its adapter must
  hand back the offset it reached.
- **A write into a peer that has closed answers `EPIPE`, never a death.** POSIX
  raises `SIGPIPE` on such a write, and its default action kills the process
  before the write's error reaches the caller — Linux exactly as much as the
  BSDs; `EPIPE` is what the write returns when the signal is ignored or
  blocked. `sigpipe.h` owns the per-platform mechanism. Where `SO_NOSIGPIPE`
  exists it is set on the fd, and that is the only thing that also covers a TLS
  backend's own `write()` inside `SSL_write` / `mbedtls_ssl_write` / the
  handshake, where no per-call flag can be passed; on Linux a guard blocks the
  signal for one write and drains the one the kernel parked before restoring
  the mask. `nm_conn_write` wires both branches, the handshake step and the
  TLS close in `transport.c` wrap theirs, and `nm_socket_open` is the single
  place a socket is created, so the option cannot be forgotten at a new call
  site. A process-wide `SIG_IGN` is rejected on purpose: a disposition survives
  `execve`, so every tool child would inherit the ignore — and a launcher's own
  ignore reaches us the same way: bash catches `SIGPIPE` for itself but restores
  the inherited ignore in every child it execs, so a terminal that ignores the
  pair (portty does, with `SIGXFSZ`) hands it to every nevermore started from
  its shell. The children are reset at spawn: the `!` shell sets SIGPIPE and
  SIGINT to default after fork, the tool spawns carry `POSIX_SPAWN_SETSIGDEF`
  for the same pair.
  Sockets open close-on-exec there too: a pooled fd idles exactly while tools
  run, and a child that inherits it would hold the connection past `close()`
  so the peer never sees the FIN (`WSA_FLAG_NO_HANDLE_INHERIT` on Windows).
- **The pool, and the response's reuse verdict.** `keepalive` (default on)
  lets a completed exchange's connection be shelved in a small fixed pool
  keyed by mode+host+port (one idle connection per key, the `addr_cache`
  lifetime precedent), and the next exchange on the same endpoint pops it
  instead of paying connect + TLS per round — a turn's rounds, ollama's
  per-model chain and boot's back-to-back fetches all ride one connection
  (`xchg` counts the exchanges on it). Whether a connection is reusable is
  THE RESPONSE's verdict, computed inline in `parse_head` (never read back
  from the retained-header store, whose 24-header cap would silently turn a
  dropped `Connection: close` into reuse): 1.1 with no `close` is persistent,
  1.0 needs an explicit `keep-alive`, and the framing must have ENDED
  (chunked at its terminator, length-delimited at its `Content-Length`) with
  nothing failed and no bytes undelivered — a cancel, a mid-body drop, a body
  cap or a capped error drain closes, never pools. 204/304 are body-less by
  definition (framing 0). `keepalive_idle` (default 30 s, `off` refused)
  bounds how long a slot may idle, tightened per connection by a
  `Keep-Alive: timeout` hint minus a margin. Acquire is a pure lookup: a
  stale slot is discovered by the exchange and repaired — **one transparent
  redial** when a REUSED connection fails before ANY response byte (a send
  failure, or EOF with nothing read), on the same `NmConnection` with a new
  conn id, a `redial` wire line naming both ids, and the retained request
  re-drained after the dial. One redial per exchange; a failure after the
  first response byte is final (it can never reach the round-level retry, so
  a POST is never re-billed after the model started answering). Every
  connection is non-blocking from birth, so the pool has no second mode.
- **Content-Encoding is negotiated explicitly, and decoded below every caller.** Every request carries
  `Accept-Encoding: gzip, deflate` — unconditional wire policy emitted at the ONE seam (`nm_socket_request_queue`, beside
  the keep-alive switch); there is no knob. The response side is verdict-inline in `parse_head`: absent or
  `identity` passes, `gzip` and `deflate` arm the exchange's decoder, and any other encoding is refused BY NAME — bytes never
  reach a parser, which is what turns a misbehaving peer's compressed answer into a named error instead of one
  opaque "not JSON". The decoder is `src/inflate.c`: hand-rolled DEFLATE/gzip member decode (zero dependencies),
  incremental (feed/drain/finish, positions kept across would-block), CRC32+ISIZE verified per member, concatenated
  members supported, overlap-safe match copies. It also speaks `Content-Encoding: deflate`
  (`nm_inflate_new_deflate`): one RFC 1951 stream whose framing is sniffed from its first two bytes — a valid
  RFC 1950 header selects the zlib framing (header consumed, Adler-32 verified; FDICT refused), anything else is
  raw DEFLATE on those bytes; one stream only, bytes past its end are a named error. `nm_read_body` routes an armed exchange through a wrapper that feeds
  the untouched inner reader's wire bytes to the decoder and hands DECODED output to the caller — so every consumer
  above counts decoded bytes, the fetch caps are already the bomb backstop, and SSE stays incremental. The module
  keeps its own absolute ceiling (`NM_GZIP_MAX_OUT`) and an input budget over incompressible junk. No decode state
  survives an exchange: arming, resetting and freeing are per-exchange, so a pooled connection carries nothing into
  its next one. When the head parse arms the decoder mid-read, `nm_read_body` finishes the handoff in the SAME call:
  `NM_READ_WOULD_BLOCK` is only ever returned with nothing buffered, so an event loop never waits on a fd that has
  already delivered its last byte (the head-plus-body-in-one-record case).
- `nm_socket_wait_ready_ms` retries EINTR (SIGWINCH can land mid-handshake).

## Agent loop

`src/agent.c`: stream, tool call, execute, stream; a plain C state machine with
UI callbacks fired from inside. The event-driven seam is `nm_agent_start` /
`nm_agent_step` / `nm_agent_source` / `nm_agent_wait_ms` / `nm_agent_cancel`,
and `nm_agent_turn` is the blocking drive over the same seam (`nm_drive_run`,
one implementation, two drivers). Tool work
lives in an external process: a worker-backed tool spawns the hidden `__tool`
filter and the parent polls its response pipe; the job family owns long-lived
processes and polls their PTY. The step drains the source, parses frames, and
applies the state delta; the loop's tick enforces the budget. There is no
per-tool scheduler. A provider switch builds a fresh agent, and with it a fresh
session, ledger and skills registry.

**One drive contract, two drivers (`drive.h`).** Every async operation — a
connection, a chat stream, a catalog fetch, a tool call, an agent turn —
exposes the same three answers: `step` (make progress without blocking),
`source`/`fill` (what `NmSource` to wait on while pending), and `wait_ms`
(-1 readiness-driven, 0 due now, >0 ms until the next deadline or poll
cadence). The event loop waits on the sources (`nm_chat_app_sources`) and
ticks at the nearest `wait_ms` (`nm_chat_app_tick_ms`); synchronous contexts
drive the same contract with `nm_drive_run`, which waits on the source (or a
short poll when there is none) and steps again. There is no other wait loop
and no per-seam slice constant.

**Inactivity counts wire bytes, not events.** `NmChatResult.traffic` (set
whenever a step moved response bytes, including SSE keep-alive comments that
bridge a long image-generation gap) resets `last_activity` just like a delta, so
a live-but-eventless stream is never cut while real silence still times out.

### Reasoning echo

Received reasoning is always displayed and stored; only what rides back is a
choice. There are two carriers and two independent knobs:

- **Trace text** (`reasoning_content` / `reasoning`): `NM_STREAM_REASONING`, the
  session's `reasoning` field, sent back as `reasoning_content` per
  `reasoning_echo`.
- **Structured carrier** (`delta.reasoning_details[]`, e.g. Gemini's encrypted
  thought signature, which the model must see again with the tool result):
  accumulated on a per-round reused buffer (elements in arrival order) and
  delivered **once** at stream completion on `NM_STREAM_REASONING_DETAILS`, the
  same whole-object delivery the assembled tool calls use. The session dups it
  onto the round's assistant message (`reasoning_details_json`, frozen once
  written, saved on its own `<!-- reasoning_details: … -->` line). It is sent as
  a message-level `reasoning_details` field per `signature_echo`. It is never
  displayed, and a void round's partial array dies with the round.

Rules:

- `begin_round` attaches a field to an outgoing message only when the mode and
  the turn scope say so (`echo_trace` / `echo_details` in `agent.c`, the whole
  table in one place), so the wire client stays a dumb serializer. The modes:
  `off` = nothing; `tools` = only assistant messages carrying `tool_calls`;
  `turn` = the active turn's messages, decided by `i >= turn_first` — the
  REAL user message that started the turn, recorded in `nm_agent_start`
  before it is appended (never a role scan: mention notes and the tool-image
  fan-out are user-role messages inside a turn);
  `all` = every assistant message with one, every turn. At the boundary
  `turn` strips once and never re-attaches: an old tool-call message keeps
  `"reasoning_content":""` (presence without the bytes), an old plain answer
  loses its field, so between boundaries every request still extends the
  previous one byte-for-byte and across a boundary only the older messages'
  echo fields differ.
- **Strict echo-back for the signature:** only elements the model itself sent,
  never a synthesized placeholder, so a model that never speaks
  `reasoning_details` never receives the field. And only a CARRIER array
  rides: at least one element must be more than a plain `reasoning.text`
  fragment (a signature, an encrypted payload, a summary, a non-`unknown`
  format). Plain text wrappers (DeepSeek via Fireworks:
  `{"type":"reasoning.text","text":…,"format":"unknown"}`) are kept in the
  session but never sent — the model does not need them, and replaying them on
  older assistant messages trips an upstream token-boundary newline artifact
  (2026-12-21 wire, `deepseek/deepseek-v4.1-flash-1214` on Fireworks).
  The trace-less presence placeholder is an ENDPOINT fact, not a composer
  decision: `NmOpenaiEndpoint.tool_reasoning_placeholder` (set for
  `opencode:go` only) makes the client emit `"reasoning_content":""` on an
  assistant tool-call message with no echo; another provider sends nothing.
- **Each knob freezes separately** once a request has actually carried its field
  (`nm_agent_reasoning_echo_frozen`). A prefix that gains or loses either field
  is a different prefix, so a mid-chat change would throw the prompt cache away
  and could re-trip the replay check. The change lands in the next chat, and
  `/config` says so.
- **The default is `all` because it is the newest models' contract, and the
  models use what the host renders.** The newest generation (DeepSeek V4, Kimi
  K3, GLM 5.x, Claude ≥ 4.6, Gemini, GPT-5.6) is preserved-by-default or
  preserved-by-contract; live probes found the echoed old reasoning reaches
  the model on ten of thirteen routes (a fact only the hidden reasoning held
  recalled 39/45 with the echo, 0/45 without) and is billed as input where it
  does. The former wire-only reason stands as a wire fact but no longer
  carries the decision: `opencode:go`'s deepseek endpoint 400s a tool-call
  message missing `reasoning_content` (2026-09-22 record) and Google's thought
  signature is required with the tool result (OpenRouter's Gemini models 400
  on `missing thought_signature`) — but the 400's strict endpoint is no longer
  distinguishable and 130 re-probes with real-shaped ids all passed (see
  `docs/OPENCODE-API.md` §3), so the default rests on the vendors' contract,
  not on that wire alone. `turn` (opt-in) costs 0-20% of billed input less on
  honoring hosts and is free on interleaved-native ones (gpt-oss, Nemotron 3,
  Kimi K2.6 on Ollama Cloud drop the echo server-side); the echo is also
  cache-safe, but it costs: `reasoning_details` was 8-11% of the request body
  at peak on a long tool session, mostly billed as cache reads, with a
  one-time tail re-bill at the freeze. `off` is the cheap answer when nothing
  fails.
- `NEVERMORE_DEBUG_WIRE=1` is the human's window on the carrier the transcript
  never shows.

### Void rounds

A round that produced nothing (`round_is_void`: no text, no tool call, no
generated image) is not an answer. The typical cause is OpenRouter relaying
Google's `native_finish_reason: "MALFORMED_FUNCTION_CALL"` with
`finish_reason: "error"` and an all-zero usage object. Without handling, a turn
stopped mid-sentence with nothing shown.

- A void round ends the turn in a real error — it is never retried: the round
  produced nothing, and asking the same question again is what the human was
  reduced to in the 2026-10-27 session ("continue" after "continue").
- It does not enter the session (an empty assistant message is not a
  message) and does not move the usage gauge (its zeros are the error
  envelope's).
- The human is told twice: `nm_agent_on_warning` (red in the chat, stderr in
  ask mode) and the turn's own error carry the same cause, so a void round
  never passes in silence.
- The cause is NAMED, not just relayed. A round cut by the output limit names
  the `max_tokens` value the request carried (or says none was set) and the
  `/config set max_tokens` that raises it; a round whose whole budget went to
  its reasoning trace is the common case, and it is never retried under the
  same cap, because the same cap reproduces the cut. A `content_filter`
  refusal (native `refusal`) names itself; a refusal that still produced
  content keeps the turn and is reported on the warning channel.
- An upstream refusal on OpenRouter's error envelope is labelled before the
  raw body: the display name, the upstream's error code, and whether the round
  billed the router's key or the user's own. The client folds those fields
  once when it captures the body; the display path never parses the body
  again, and the raw body still rides the message untouched.

## Conversation state

### Session (`src/session.c`)

The session, owned by the agent. **The whole session rides every request**
(see the prefix-cache principle); a context that is too large is the provider's
error, reported verbatim. The agent iterates `nm_session_len` / `nm_session_get`
to build a request.

**The one exception is images, the LIVE-N age rule.** An image rides the request
that introduced it and the next `N-1` requests (`image_live`, default 1, `off` =
every request), then is replaced by a **byte-stable text marker** frozen at
attach and never re-derived (a marker whose bytes change re-bills the tail on
every request). The unit is the **request**, not the turn: one turn can compose
dozens of requests, and a turn-based window would keep every image live for the
whole turn. The prefix is byte-stable except one change per image at the swap,
which costs a one-time tail re-bill (measured: 12,295 fresh tokens on one Ollama
run, 2,858 on opencode:go). The user path swaps the image part for a text part
in the same content-parts array (the shape never flips); the assistant path
drops the message-level `images` array (it takes image parts only) and puts the
marker in `content`.

**The UI reads the session through one const door**, `nm_agent_session(a)`,
which backs `/session`, `/session list` and `/session save`. The session is
append-only and the agent is its only writer, so the one non-const door is a
whole-session SWAP — `nm_agent_adopt_session(a, s)`, which backs
`/session load` and `/new` (the fresh chat adopts a session minted with
`nm_agent_system_prompt`, the agent's own current prompt — never the ended
conversation's copy): refused while a turn is in flight, and on success the agent
owns the loaded session, kills the `<env>` git stage, closes the capability
clause's gate (a loaded message 0 is final; re-deriving it would change the
prefix the loaded chat already paid for) and resets what a fresh agent starts
empty. A mid-turn save is fine: appends land at round boundaries, so the file
is the session as of the last completed round. The load is ONE interactive
event — the transcript boundary plus the notice; the loaded conversation is
never projected into rows (a recording does not re-enact), and `/session list`
is the visibility.

**The saved file is markdown whose structure is the session's, and it loads back**
(`nm_session_load(path, reason, cap)` — refuse-don't-degrade):

- `user` and `assistant` bodies are prose, written live, including the round's
  reasoning trace under its own `### reasoning` label (then `### content`).
- The system prompt and every tool result are relayed bytes and ride a fence one
  backtick longer than the body's longest backtick run: opaque and byte-exact
  without rewriting anything.
- A body is arbitrary bytes, so no delimiter may decide structure. A
  `<!-- meta: … -->` line per message carries the role, the tool facts, and
  every body's **exact byte count**; the loader consumes that many bytes and
  never scans inside a body.
- That guarantee covers bodies only. The `## <role> (tool) id=…` heading is the
  one uncounted line, and its tool name and call id are wire strings, so control
  bytes are escaped to visible `\xNN` (a `\n` would split the heading and forge
  a meta line). The loader requires the meta comment to be the first line after
  the heading LF and takes the tool facts from meta, never the display-only
  heading.
- Relayed wire JSON rides optional comment lines beside the body, never in meta
  and never counted: `<!-- tool_calls: … -->` and
  `<!-- reasoning_details: … -->`. The same writer escapes `-->` as `--\u003e`
  (the same JSON value), and the format version does not move for an optional
  line.
- Images are declared in meta but not written (a data URL is megabytes), so the
  loader refuses such a file rather than rebuild a session whose request
  prefix differs.
- The build mapping is the append doors themselves (message 0 through
  `nm_session_set_system`), so a loaded session re-saves byte-identically and
  its request prefix is the saved chat's own. Every refusal names its class in
  the attach family's register (`"unreadable"`, `"empty file"`,
  `"not a nevermore session"`, `"unknown format"`, `"truncated"`,
  `"malformed structure"`, `"declares images"`, `"no memory"`), and no file is
  ever half-loaded: the load either returns a whole session or nothing.

### Context (`src/context.c`)

System-prompt assembly, owned by the agent, built once at `nm_agent_new`: the
base prompt, the `<env>` block, the `<project_context>` block, then the
`<skills>` menu.

- **`AGENTS.md` is the one filename**, with no fallback list of other tools'
  conventions. Discovery is a walk from the repo root (nearest ancestor with
  `.git`) down to the cwd, nearest last so it wins by recency, plus
  `~/.config/AGENTS.md` first. The block is capped at 32 KiB with an in-band
  truncation notice.
- **The `<env>` git section** (branch, `status --short` capped at 20 lines,
  three recent commits) must not run on the UI thread (`git status` hangs on a
  monorepo). The context exposes the stage as data (`nm_context_env_git_pending`
  / `_cwd` / `_git_command` / `_apply_git`), and the **agent** owns the process:
  a hidden job (skipped by `/ps`) spawned at `nm_agent_new`, driven through the
  agent's own source/step/timeout seam, bounded by `NM_CONTEXT_GIT_TIMEOUT_MS`
  (10 s). **The first round waits for it** (`awaiting_env`). When the stage
  lands, the agent splices the section in and reseeds the system prompt
  (`nm_session_set_system`, the session's one mutation, safe because no request
  exists yet). A section added mid-chat would invalidate the cache, which is why
  the wait exists instead of a late splice. A non-git cwd starts nothing; a
  failed or hung stage degrades to the gitless prompt.
- **The image-transport clause is unconditional** and sits right after the
  identity: it says an image arrives as an image content part inside a
  message, never as text bytes to decode, and one on disk is attached by
  reading it with `read_file`. **Both transports must be named**: a clause
  that spoke only of the pasted image left a model holding an image path with
  nothing telling it to read the file (it answered "I cannot see images" over a
  PNG it was handed). The same fact is repeated in `read_file`'s description
  (`tools_file.c`), since that is the text a model reads while choosing a tool.
  The capability half ("You can see images") is the catalog's answer, resolved
  separately (see the vision clause above).

### Skills (`src/skills.{c,h}`)

Agent Skills discovery in the open format at the open locations:
`~/.agents/skills/` (user tier) and every `<dir>/.agents/skills/` from the repo
root down to the cwd (project tier). **No vendor directory is read**
(`.claude/skills` is another product's trust domain) **and no
nevermore-namespaced one**, because a third location is a third place a skill
hides. Project overrides user, and the nearest directory wins a clash (the
`AGENTS.md` rule).

- **Progressive disclosure is the design.** Discovery reads metadata only. The
  `<skills>` menu (one line per skill, capped at 8 KiB of whole entries,
  truncation announced in-band) is assembled once at agent construction and
  appended after `</project_context>`, so it disturbs neither the `<env>` splice
  nor the vision clause. A body loads only when the model calls
  `load_skill(name)`, which returns the `SKILL.md` body (frontmatter stripped)
  plus the skill's directory. That is an ordinary tool result, so transparency
  holds with no new channel.
- nevermore executes nothing for a skill; a script goes through `run_command`
  and its existing gates. `allowed-tools` is ignored because there is no
  approval system to pre-approve into.
- **Nothing is refused silently.** Lenient rules are implemented literally: a
  bad name grammar, a name that disagrees with its directory, or an over-long
  description is kept and **noted**; a missing `description` or unparseable
  frontmatter is refused and **named**. `/skills` prints both lists plus
  anything the caps held back.
- The frontmatter scan is a character-level line walk (no regex, no YAML
  dependency) handling plain, quoted and `>`/`|` block scalars, and taking the
  rest of the line as the value, which is what lets the invalid-YAML
  `description: Use when: X` parse.
- The registry is **owned by the agent** (built at `nm_agent_new`, freed with
  it), not process-global, so a `/provider` switch (an agent rebuild) is when a
  changed `skills` key is seen, and no borrowed pointer outlives a refresh. No
  entries or the key off means no menu **and no tool**
  (`nm_toolset_add_skills`).

### File ledger (`src/file_ledger.{h,c}`, one per session)

What this conversation has already read and whether the file is still what it
read. Pure C, no I/O (`test_file_ledger`): the tool observes and hands in facts,
the ledger answers. It lives and dies with the agent.

- **Two proofs, deliberately different.** "These bytes are already in the
  conversation" is a **content hash** (FNV-1a-64 of what the tool just read;
  free and — at 64 bits — cannot lie in practice). "The file is not what the session read" is a **size + mtime
  heuristic**, where a coarse stamp can miss a change, never turn a read
  into a wrong skip.
  record lasts for the session, since the whole session rides every request.
- On a repeat read, `read_file` answers with a **pointer body** instead of the
  bytes. This is a hard rule (like `edit_file`'s exact-match refusal), not a
  suggestion: the content is provably above, and re-sending bills it twice.
  Write tools report their own writes (`nm_file_ledger_note_write`), so a read
  after the model's own edit re-learns the file instead of being treated as an
  external change.
- Not covered: image reads (the image store attaches bytes once) and a pre-write
  staleness check.

## Tools

- **A tool call's context is `NmToolCtx`** (`tools.h`), not a bare `void *`: it
  carries the workdir and the session's file ledger. Every `execute`/`begin`
  takes `const NmToolCtx *`, and NULL means "process cwd, no ledger", which is
  what direct callers and tests want.
- **Every tool result has one shape:** a one-line status, then the product under
  `Output:`, or the structural `Output: (empty)`. Assembly lives in one place
  (`nm_tool_result_head` / `_job` / `_run` in tools.c) and no tool writes
  `.output` itself. The status is the tool's honest fact
  (`Process exited with code 3`, `Process running with job ID 7`,
  `Job 7 killed`, or the inactivity stop's note, since that path SIGKILLs and
  the child's wait status would report the tool's kill as the command's exit). A
  refusal (a call that never ran) is `nm_tool_result_error()`: status line only,
  with no empty section to mistake for a result.
- **Command tools accept `cmd` / `cmdline` as parser aliases** while the schema
  advertises only `command`: `run_command` and `exec_command` consult the
  aliases only when the canonical key is absent (a present `command` wins).
- **A tool tells the model the timeout it enforces.** `NmTool.render` fills the
  wire description (and the parameter schema when it embeds a number) from the
  config store at serialization: `run_command` quotes its inactivity budget (or
  that none is set) and that it is not settable per call; `exec_command`
  quotes its fixed yield window (a per-call `yield_time_ms`, no kill);
  `write_stdin` quotes the `poll_timeout` ceiling; `web_search` quotes
  `searxng_timeout` and `web_fetch` quotes `web_fetch_timeout`, each a total
  deadline. `nm_toolset_to_json` rebuilds only when
  the rendered text changed, so an unchanged config keeps the request bytes
  stable. The tools lead the provider's cache order, so a `/config` edit of one
  of these keys is one prefix miss (probed on a live session: an implicit cache
  keeps the tools before the edited one and drops the rest; Anthropic's rewrites
  the whole prompt once). That is the accepted price of telling the model the
  truth; hook text depends on config values only, never on runtime state like
  the `web_search` latch. To keep that miss small, `nm_toolset_to_json`
  serializes tools without a `render` hook first and hooked ones last (a stable
  partition, so `load_skill`, registered later, still precedes them).
- **Output clamps are per family.** One-shot tools (file tools, web_search,
  `web_fetch`, `run_command`) use `nm_clamp_output` (head-only; `read_file`'s
  carries a resumable offset, `web_fetch`'s names the next offset to
  continue from or a narrower URL) — `nm_clamp_output_max` is the same clamp
  at a caller-chosen budget,
  which only `web_fetch` passes (its `web_fetch_max_output` key) through
  `nm_tool_result_head_budget`. Job tools use `nm_clamp_job_output` (70/30
  head/tail, since a build log's failures live at the tail). Both flow through
  `nm_tool_result_body`, so the shape is identical.
- **`write_atomic`** (`tools_file.c`) is the one path behind `write_file` and
  `edit_file`. A rename replaces the inode, so it resolves the path to the file
  it means (symlink chains, dangling links included, because `read_file` follows
  links), `fchmod`s the tmp to the target's permission bits **before the first
  byte** (so private content never sits in a world-readable tmp), restores the
  owner best-effort, and carries Windows attributes. It deliberately does not
  preserve setuid/setgid/sticky (they must clear on a content change), hard
  links, xattrs or ACLs. It **refuses** what a rename would do silently
  (read-only target, directory, special file, unresolvable reparse point)
  through one `WriteOutcome` + `write_refusal_message`.
- **Read paths never `fopen` what may not be a regular file** (a fifo blocks
  with no deadline to rescue a synchronous call). `probe_file_size` is a `stat`;
  `read_file_bytes` refuses non-regular paths before `fopen` and checks `ferror`
  after `fread`; a failed read fails with the cause and never reads as empty.
- **One bounded GET serves the web tools** (`httpget.c`): `nm_httpget_run` is
  a thin policy wrapper over the shared exchange engine (`request.c`) — a
  synchronous `nm_drive_run` pump with ONE total deadline covering connect,
  handshake, send, response head and body, a truncating `body_max` (one byte
  past the cap is read so an exact-cap body is not falsely marked truncated)
  and no connection pool. The body lives in the caller's `NmStrBuf` and is
  reset at entry with capacity kept, so a redirect chain reuses one
  allocation; only one connection is open at a time and it is closed on every
  path. The response `Content-Type` and `Location` are copied before the
  close. GET only.
- **`web_search`** (`tools_websearch.c`) queries a local SearXNG from the
  hidden tool worker over that shared bounded GET, bounded by
  `searxng_timeout`, so no HTTP ever runs on the event-loop thread and the
  worker's own waits are bounded too; the parent's deadline kills the worker
  as the backstop and its timeout hook applies the reachability latch. The latch is **transport-level only: an HTTP status is an
  answer and never latches** (latching on a 4xx once turned one long query
  into "unreachable" for every later call).
- **`web_fetch`** (`tools_webfetch.c`) fetches one HTTP(S) URL from the hidden
  worker over the same bounded GET. Its model-facing schema is the trained
  web-fetch shape — a required `url` string plus the optional resumable
  `offset` byte position into the page text: the deadline and the output cap
  are deployment policy, never model arguments, and unknown extra keys are
  ignored. An offset is a byte offset into the page text (the decoded body or
  the converted HTML text, never counting the charset note, the
  untrusted-content notice or the footer), is valid UTF-8, rounds forward to
  a character boundary when it lands inside a character, and is capped at
  `NM_WEBFETCH_MAX_OFFSET` (4 MiB) because the converter renders the prefix
  through `offset + room`. A resumed page re-emits the note and notice, so
  every page is framed as untrusted. When the page text at the offset is
  empty the call is refused: `web_fetch: offset <N> is past the end of the
  page text (<M> bytes).` IS the status line (no `Fetched`, no `Output:`
  section, no notice — nothing was produced); a body that was fetched and
  decodes to no readable text keeps the result shape (`NM_TOOL_OK` per the
  status rule below) and says
  `Note: no readable text in the page body (<N> bytes fetched).` in the
  result body — an app-authored note in the unsupported-charset note's
  voice, never the `web_fetch: ` prefix, which is the refusal voice only —
  and offset 0 on a zero-byte body stays the structural `(empty)` marker.
  One
  `web_fetch_timeout` deadline covers the whole
  call: the exchange engine follows up to five redirect hops
  (301/302/303/307/308, the `Location` resolved by the pure `url.c` resolver
  — absolute, scheme-relative, root-relative, path-relative; dot segments
  removed, fragment dropped, credentials and non-http(s) schemes refused, an
  IRI reduced to ASCII: a non-ASCII host punycoded through `idna.c`, a
  non-ASCII path or query byte percent-encoded; cross-origin hops drop
  secret-marked headers), with the request body capped at 2 MiB. GET
  only, no cookies, auth or POST; `User-Agent` is `identity.h`'s own identity
  and `Accept` is `text/html, text/markdown;q=0.9, text/plain;q=0.8, */*;q=0.1`
  (a site that negotiates markdown lands in the verbatim `text/` path); the
  transport adds `Accept-Encoding: gzip, deflate`. No `Accept-Language` is
  sent: the tool makes no locale claim, so a multilingual site's own default
  stands.
  The result keeps the canonical shape with an honest status line
  `Fetched <final-url> (HTTP <status> <reason>, <media-type>[, offset <N>])`
  — the reason from a static canonical table in the tool (the transport
  keeps only the status code, and a server's phrase is arbitrary), omitted
  when the code is unknown; the normalized Content-Type when the response
  carried one, omitted otherwise; and `, offset <N>` only on a resumed call
  (`offset > 0`), so a continuation names where it starts from its first
  line. (`NM_TOOL_OK` iff 2xx; a non-2xx still carries its decoded body, and
  a 2xx or non-2xx response with an empty body renders the structural
  `(empty)` marker while the status line still gives the code.) The result
  then carries the untrusted-content notice, the decoded text, and a
  truncation footer naming
  the next offset (`Call web_fetch with offset=<next> to continue, or fetch
  a more specific URL.`) when more page text exists; when the page-text
  total is known the full footer names it too (`Content truncated at <next>
  of <total> bytes. ...`). The total is the slice's own rendered length when
  the conversion was not capped, or comes from one bounded second pass with
  the chosen options at `NM_WEBFETCH_MAX_OFFSET` (4 MiB) when it was; a pass
  still capped there, or a source-capped body, leaves the total unknown and
  keeps the plain wording. The next offset is
  computed from the page bytes that actually fit, so consecutive pages stitch
  with no gap or overlap, and the cut pulls back to just after the last `\n`
  within 2 KiB of it when the window has one there (a document with giant
  lines pages at the raw byte budget instead), so a resumed page starts on a
  line and a markdown link is never torn across the footer; a tiny output budget falls back to a short
  footer (`(Content truncated; offset=<next>)`). A source body that hit the
  2 MiB fetch cap names that limit in the footer (`(Content truncated: the
  page exceeded the 2 MiB fetch limit, so the remaining text is
  unavailable.)`) and offers no offset: those bytes were never received. The
  output cap is the
  `web_fetch_max_output` key (default `NM_TOOL_MAX_OUTPUT`, 30000 bytes; the
  tool clamps the effective value to `NM_WEBFETCH_MAX_OUTPUT_CEILING`, 256
  KiB, well under the protocol's 1 MiB cap) and the tool finishes through
  `nm_tool_result_head_budget` so the shared clamp cannot cut a raised budget
  back to 30 KB; the wire description names both deployment caps (timeout and
  output cap), config-derived only. `text/html` goes
  through the pure one-pass `html_text.c` converter (no DOM, no recursion, no
  regex, no per-tag allocation: script/style/head/hidden subtrees and
  landmark markup — `nav`/`aside`/`footer` and the ARIA navigation/banner/
  contentinfo/complementary roles, depth-tracked so nested containers close
  with their opener — dropped, link-farm containers (`div`/`section`/`ul`/
  `ol`/`header` with no heading or `<pre>`, ≥80 bytes of visible text, ≥85% of it link
  text and under 400 bytes of non-link prose — markdown punctuation,
  collapsed whitespace and resolved URLs are not counted — buffered in a
  bounded candidate stack and discarded whole; a `<header>` with two or more
  links is judged without the 80-byte floor, because a masthead's link text
  is short, and so is a candidate whose visible text is two or more links
  and nothing else — every visible byte link text, whatever its size, no
  prose byte ever dropped by that arm; and a data table with no heading or
  `<pre>`, at least 8 links, at least 40% of its links repeating the same
  resolved href within one row, at least 80 bytes of visible text and under
  400 bytes of non-link prose — the repo file-listing shape — buffered as a
  table candidate and dropped, while a link-heavy table without that
  duplicate signature stays content and `opts->keep_tables` turns the drop
  off) dropped, a `<header>` with a heading
  or prose kept,
  block/heading/list/pre/link/table markup (an image contributes its alt
  text only, never its URL; Markdown header separator;
  a table row and a link label stay on one line — inside a data cell or a
  link a block break becomes a space and the heading prefix, the list
  bullet (`· ` instead), the pre fence, an `<hr>` and a nested table's
  pipes are suppressed; a table whose first non-empty row has one cell is a
  layout wrapper (bounded lookahead at `<table>`): rows are plain lines, no
  pipes or separator, cells space-separated, a nested data table inside it
  keeping its own markdown rows; a table nested inside a data cell flattens
  into the row; a link whose label produced no bytes is dropped whole, no
  `[](url)` shell, and does not count for the header rule), HTML5 named and
  numeric entities
  decoded in text and in href/src/alt attributes, whitespace collapsed,
  relative links resolved against the final URL, early stop at the output
  cap). A page whose converted text comes back empty or heading-only under
  256 bytes climbs a three-rung boilerplate ladder, each rung the same
  conversion with one more drop turned off: the defaults, then
  `opts->keep_landmarks` (some sites keep their content in an `<aside>`),
  then `opts->keep_linkfarms` too (a page that is nothing but links).
  The largest product wins and the raw-text tags are never kept, so a
  page whose whole text lived in dropped boilerplate returns that text
  instead of nothing. A page where a row-duplicate table was dropped gets
  one more pass with `opts->keep_tables`: the kept product replaces the
  dropped one when the suppressed text is under 1 KiB or under half the
  kept length, so a repo tree page keeps its file list while a repo home
  still drops its chrome. The ladder is decided the same way at every offset
  (the converter renders the prefix through `offset + room`), so a resumed
  page of boilerplate-only content finds its text instead of reporting
  past-end. A heading line repeated verbatim right after
  itself (desktop + mobile banners carrying the same title) collapses
  into one; a fenced pre block is never touched. JSON types
  (`application/json`, `*+json`) are reflowed by `nm_json_pretty` (2-space
  indent, one value per line, `": "` after a key, empty `{}`/`[]` compact;
  no parse, no validation, bounded by the page budget) before the slice, so
  a single-line API reply has lines to read and page on — offsets name the
  reflowed text, which depends only on the body; other text types and XML
  pass through verbatim; any other
  content type is refused by name instead of dumping binary. Every decoded
  body is normalized to valid UTF-8 first (`charset.c`): labels are
  lowercased, trimmed and alias-resolved (`utf8`, `latin1`/`cp1252`,
  `sjis`/`cp932`, `ucs-2`, …) to one canonical spelling; a BOM beats the
  Content-Type charset, which beats the markup's own declaration — an
  XML `<?xml encoding=…?>` for XML types, an HTML `<meta>` for HTML
  (first 1024 bytes; RFC 7303 makes HTTP win over the PI) — which beats
  UTF-8; UTF-8, UTF-16LE/BE, US-ASCII, Shift_JIS (the WHATWG single
  algorithm over a Windows-932 pair table), EUC-JP (the WHATWG algorithm
  over generated JIS X 0208 and JIS X 0212 pair tables), Big5 (the WHATWG
  algorithm over a 32-bit HKSCS-inclusive table, the four two-codepoint
  pointers expanded by the decoder), EUC-KR (the WHATWG algorithm over a
  Unified Hangul Code table), gb18030 (the WHATWG algorithm over a
  two-byte table and a four-byte ranges table, astral plane included;
  gb2312/gbk labels decode through it) and the
  single-byte tables
  are decoded (windows-1252, windows-1250/1251/1254, iso-8859-2/5/7/15,
  koi8-r/koi8-u — iso-8859-1 decodes as windows-1252, the HTML C1
  mapping; `charset_tables.h` is generated by
  `tools/generate-charset-tables.py`, `make charset-tables`), malformed
  bytes become U+FFFD, and an unsupported label is UTF-8-sanitized with a note
  above the untrusted-content notice naming the declared charset (only when
  the raw body carries a byte above ASCII, where the fallback actually
  costs something). There is no
  reachability latch: a dead host is a fact about that URL, not the tool's
  health. The connect is public-only by default: the transport's per-connection
  `NM_CONNECT_POLICY_PUBLIC_ONLY` filters the resolved address list
  (`addr_policy.h`) and the tool passes it on every redirect hop, so loopback,
  LAN, link-local/cloud-metadata and other non-public ranges are refused with
  `non-public address refused for <host>`, which the tool's message extends
  with the way out — `web_fetch_allow_private = on` permits them; the
  transport's detail itself stays generic (the canned loopback tests opt in).
  `web_search` and the providers pass no policy — their local endpoints stay
  reachable.
- **Worker processes are the one tool shape.** A worker-backed tool (every
  thing except the job family) spawns the hidden `nevermore __tool` filter: the
  parent stages the request (tool name, raw args, a context snapshot) in an
  unlinked temp fd, polls the response pipe, and applies the `OUT`/`IMG`/`META`
  frames. The worker runs the tool body synchronously (`NmTool.run`) — a file
  read, a recursive `search_dir` walk, a blocking SearXNG GET — so no tool code
  runs on the event-loop thread and no tool implements its own scheduling: each
  tool points its `begin/step/source/wait_ms/end` drive at the one generic
  runner (`tool_runner.c`), which owns the spawn, the frame parser, the
  output/ledger/config deltas, the `tool_timeout` budget and the process-group
  kill. `nm_toolset_execute` is the blocking drive of that same seam
  (`nm_drive_run`), never a second execution path. `search_dir` is the reason
  the worker exists: its synchronous walk once froze the spinner and the tty
  for minutes; it now blocks only its worker. The job family
  (`exec_command`/`write_stdin`/`kill_job`) is the deliberate exception: its
  process already exists, and its generic job runner polls that PTY (see
  Process jobs).
  walk once froze the spinner and the tty for minutes; it now blocks only its
  worker. The job family (`exec_command`/`write_stdin`/`kill_job`) is the
  deliberate exception: its process already exists, and its generic job runner
  polls that PTY (see Process jobs).

### Process jobs (`proc.c`, `proc_posix.c`, `proc_w32.c`)

The process-global registry behind `exec_command` / `write_stdin` / `kill_job`.
A job is a long-lived command on a PTY (POSIX: fork/exec with child-side
`setsid` + `TIOCSCTTY`, which `posix_spawn` cannot express) with merged
stdout/stderr, a sanitized env (pagers off, `TERM=dumb`), a bounded buffer with
an omission counter, group-kill on close, and a dumb-terminal renderer that
collapses CR-spinner frames and drops SGR/OSC. On Windows it is a shell on two
anonymous pipes (`cmd.exe /d /c`), a Job Object for the group kill, and a
per-job reader thread whose auto-reset event is the job's loop handle. The
registry is global because `NmToolCtx` carries no manager.

- Background output is the **model's** to poll and is never auto-streamed. A
  person sees jobs through `/ps` and `/kill <id>`. `nm_proc_set_hidden` marks
  machinery (the `<env>` git stage, Windows's async `run_command`): still
  registered and drained, but skipped by `/ps`, which keeps `/ps` identical
  across platforms.
- **The spawn takes a shell request** (`NmProcShell`: path + login) and an
  opts struct (`NmProcOpts`), and `nm_proc_start_ex` is the entry point
  (`nm_proc_start` is it with nothing set). NULL means the deterministic
  platform default (`/bin/sh`, `cmd.exe`) that nevermore's own commands assume,
  so naming a shell is opt-in. One table in `proc.c` (`nm_proc_shell_kind` /
  `_has_login` / `_flags`) holds the flag vector (`-c` / `-lc`, PowerShell's
  `-NoProfile` unless login, cmd's `/d /c`), so flags and "has a login mode"
  cannot drift; an unknown name is sh-like. `login_shell` (default off, because
  a profile is code) is the policy key and the call's `login` argument overrides
  it. An unhonorable request is a **named refusal** before any spawn, never
  silent. A login shell cannot keep the sanitized env, which is why it is
  opt-in. An exec failure says why on the job's output (written with
  async-signal-safe `write(2)` only).
- **The opts are for the one caller that is not the model** (the prompt's `!`
  mode): `user_env` hands the child the parent's environment untouched (TERM,
  colours, pagers — a person's own command), `raw_output` makes
  `nm_proc_take_raw` the reader (bytes as written: SGR, CR, no rendering, with
  `nm_proc_take_dropped` as the omission count, and each take refusing a job
  that belongs to the other reader — they share one report position), `hidden`
  marks it out of `/ps` at birth, and `cols`/`rows` set the PTY window before
  the fork so a child that asks how wide the screen is gets the app's answer.
  `nm_proc_interrupt` is the polite stop: SIGINT to the child's process group
  (the signal a person's Ctrl+C sends), the Job Object kill on Windows, with
  the escalation left to the caller's grace deadline. A child also resets
  SIGINT to default before exec, the way it resets SIGPIPE: a binary started as
  a background job of a non-interactive shell inherits SIGINT ignored, and an
  ignored disposition survives `execve`, so without it every polite interrupt
  was a no-op under exactly that wrapper.
- **`run_command` and `exec_command` are complements.** `run_command` waits for
  the exit and returns one result; `exec_command` returns a job id the model
  must poll and kill, and only it gets a PTY on POSIX. Merging them was
  re-examined against ~5000 recorded calls and rejected (one genuine mis-route).
  Both resolve `workdir` the same way — the call's argument, else
  `NmToolCtx.workdir`, else inherit the agent's cwd — and refuse a directory
  that cannot be entered before spawning (`run_command` reaches it through
  `posix_spawn_file_actions_addchdir_np` on POSIX and `CreateProcessW`'s
  `lpCurrentDirectory` on Windows). `run_command` waits for the **child's own
  exit**, not pipe EOF: the pipe can close while the child is still exiting,
  and a SIGKILL there would turn a normal exit into 137. It reaps with
  `waitpid(WNOHANG)`; a child that closed its output and kept working is
  stopped after a short grace, and the stop rides the note.
- **Job-pair invariants** (`tools_exec.c`): (1) the exec handle holds the job
  **id, never an `NmProc *`** (`kill_job` and teardown free jobs), `step`
  re-resolves with `nm_proc_find`, and `end` must not close the job; (2)
  `nm_proc_take_output` is a **delta** since the last take; a job whose exit was
  reported is closed, one that outlived its window stays registered; (3) the
  yield window is `NmTool.wait_ms`, not a poll, since the wait set only wakes
  on fd activity; a live job whose output handle retired polls at
  `NM_PROC_IDLE_POLL_MS` (nothing can announce its exit). `nm_proc_close_all` is on the teardown path.
- **Never block the loop on a child's reap** (macOS PTY deadlock). XNU finishes
  a pty leader's exit only after its output queue drains, and the parent is the
  only reader, so a blocking `waitpid` and the child wait on each other.
  `nm_proc_os_reap()` is `WNOHANG` by construction; `nm_proc_close` kills,
  drains (`nm_proc_os_gather`), reaps only if the child is gone, and otherwise
  hands the `NmProcOs` to an orphan list swept by a later close. `run_command`
  is unaffected (pipes, no tty).
- **A child's stdin is EOF, never an inherited pipe.** POSIX opens `/dev/null`;
  Windows closes the stdin pipe after spawn (or passes `NUL` on the synchronous
  path). A backgrounded child reading the terminal gets SIGTTIN, and one reading
  an inherited pipe blocks forever.
- **Windows jobs:** `CREATE_UNICODE_ENVIRONMENT` is required whenever
  `lpEnvironment` is passed (else error 87, no reason). Inheritance is per
  handle: the child's ends ride `STARTF_USESTDHANDLES` +
  `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, and the parent's ends are cleared with
  `SetHandleInformation` (an inheritable parent write end keeps the child's
  stdin open forever). **`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` holds a pointer,
  not a copy**: the array must outlive `CreateProcessW` (same error 87; Wine
  copies it, so only Windows CI catches it). The reader thread stops when
  killing the child closes the last write end (`CancelSynchronousIo` covers a
  surviving grandchild), and a join that times out **leaks** the state rather
  than freeing under a live reader. stdin EOF is a closed handle, never a
  marker; `WriteFile` on a pipe has no non-blocking form, so the stdin pipe is
  64 KiB and a write is a bounded deferral.

## Images

Two halves, one sniffer.

- **Bytes** (`image_bytes.{h,c}`, pure C): header-only container sniffer, base64
  both ways, the `data:` URL builder, and the one file probe. **Two
  vocabularies, two types:** `NmImageKind` is what the bytes are
  (PNG/JPEG/GIF/WebP) and `NmImageFormat` is what the wire takes (PNG/JPEG/GIF).
  `nm_image_format_from_kind()` is the one conversion and the single place "may
  it be sent?" is answered, so a new recognized container can never silently
  open the attach path. `read_file` uses the wider set to name an image it can
  see but not attach (container, dims, size, the attachable set).
- **Pixels** (`image_codec.{h,c}`, pure C, the only TU including vendored stb):
  the display prep. Every raster lane decodes the source once and rebuilds it
  at the **exact cell-box pixel rect** (`disp_cols*cell_w × disp_rows*cell_h`):
  the image fit-width at the top-left, the leftover sliver transparent
  (`nm_image_fit_pad_rgba`), then encoded to the transport's payload — a PNG
  for kitty (`f=100`) and iTerm2, an INDEXED8 quantization for sixel. A terminal
  **stretches** the payload to the reserved cells (kitty and coffer/portty
  alike; it does not letterbox), so a payload already at that pixel size renders
  **1:1** instead of upscaling the source — the chafa rule. The cell figures
  the box is built from are **device pixels**: `CSI 16 t` reports the physical
  cell on kitty, foot, wezterm and portty alike — the graphics-terminal
  convention — so the cell box and the canvas are device-resolution and the
  payload renders 1:1 on a scaled display instead of half-size and upscaled.
  (`OSC 1337 ReportCellSize` is the one report in other units, iTerm2's points
  plus a device-px-per-point scale; the cell-size query the profile reads is
  device pixels.) The source's own pixels are smaller than the ceiled cell box,
  and that gap was the stretch this removes. The prep is display-local and the
  wire bytes are never touched.
  `nm_image_decode_rgba` checks the decoded pixel count (`NM_IMAGE_MAX_PIXELS`,
  32 MP) from the sniffer's dims **before** stb allocates, since the wire cap
  bounds bytes, not a decompression bomb. Failure degrades to the marker with
  the existing `undecodable source` reason.
- **Display** (`image.c`): nacre transports, the profile ladder, the one-slot
  cache. It stores `NmImageFormat`; nacre's `TuiImageFormat` appears only at the
  spec it fills. `nm_image_supported` is the tier table's front door, shared by
  the attach path and the commit pass so the "if supported" answer cannot drift.
- **Attach** lives in the session: `NmImage` holds the canonical `data:` URL,
  the pre-serialized wire part and the frozen marker, all captured when
  `nm_session_attach_image` reads the file **once** (a re-read would swap the
  image and break the cache). Messages carry image indices; the agent turns them
  into borrowed `NmMessage.image_parts` (live part or marker, picked by
  `nm_session_image_part`), and the composer embeds each verbatim through
  `nm_json_new_raw`. One cap, `NM_IMAGE_MAX_WIRE_BYTES` (8 MiB), bounds one
  image at attach. There is no display-side cap: refusing to render a payload
  already in the conversation would make the transcript lie.
- **Reload on demand.** An ATTACHed image also gets `reload_path`: a private
  `temp_file` copy of the frozen bytes (unique `nevermore-tmp-XXXXXX`, 0600),
  named in the frozen ATTACH marker so an aged-out model can call `read_file`
  on it and get the picture back. `read_file`'s image branch returns the bytes
  as a tool result, the agent attaches them as a new store entry and fans them
  out as a user message at the tail (append, never an in-place flip, so the
  prefix cache stays whole); the tool image's own marker keeps the "call
  read_file again" affordance. The copy is unlinked when the session is freed;
  a failed temp write leaves the marker without the affordance and never fails
  the attach. Tool-read images need no copy (their source path is the
  affordance), and received images keep their no-affordance marker.
- **A user image is shown once, where it is attached.** `/image <path>` posts
  the `![alt](data_url)` block to the content stream right under the naming line
  when the terminal renders it, and finalizes the block (so a second `/image`
  opens its own). The submit-time echo covers only images the attach could not
  show (no graphics, unresolved probe, unsupported container), so each image
  reaches the terminal exactly once, as a picture or a marker, through one
  pipeline. The data URL, never the path, is what shows.
- **A row belongs to the terminal.** kitty reserves the picture's rows, while a
  sixel or iTerm2 row closes with no terminator (the cursor lands below), so the
  model's trailing blank line is the one CRLF after the image, and the unit's
  row count is the picture's height.
- **`/image` is one command, both directions:** bare lists the pending set,
  `<path>` attaches, `-<n>` drops, `list` names every image in the conversation,
  `save [n] [path]` writes one. Subcommands match as whole words (`save.png` is
  a path) and the path rule (`trim_path`, shared with `/session save`) is the
  whole remainder with trailing blanks trimmed.
- **The clipboard path.** `clip_image.{h,c}` (pure) selects the reader command
  — the `clipboard_image_cmd` override, else Wayland (`wl-paste`), X11 (`xclip`
  with `xsel` text fallback), macOS (`osascript`/`pbpaste`), WSL or Windows
  (`powershell`) — and maps its exit protocol (0 image, 4 text, 3 nothing, 127
  helper missing, else failed); the output path is written into the command as
  `NM_CLIP_OUT` because the child's environment cannot be extended otherwise.
  `clip_ui.{h,c}` owns the one hidden `proc` job (`user_env = 1`), its temp file
  (the shared `temp_file` primitive, unlinked on every outcome), the 5 s
  timeout and reap poll, the result mapping and the stale-chat generation
  bumped by `chat_boundary`. The app's
  `clip` host turns a fetched image into an attach named `clipboard-<n>.png`
  (`n` is the chat-scoped image number, so every paste is distinct)
  (through `attach_done`, so a busy attach prints a notice and rides the next
  submit) and feeds fetched text through `paste_text` (the same classifier and
  one-edit path as a terminal paste). Triggers are Ctrl+V / Alt+V before nacre
  (plain Ctrl+Shift+V stays nacre's), an empty bracketed paste (image-only) and
  `/image paste` (image-only). A running fetch is not part of `app_busy`; Esc
  and Ctrl+C cancel it first, before the shell or the turn. Every non-attach
  outcome is a transcript notice only — no session, ledger or gauge write —
  and a text fallback is only an input edit. The status row's `+N img `
  segment is the armed state.
- **The terminal clipboard path.** On a terminal that answers nacre's DECRQM
  probe for paste events (`CSI ? 5522`), the view declares
  `clipboard_events`, nacre enables the mode (`CSI ? 5522 h`), and the
  terminal's own paste key stops sending text: it sends a paste event with the
  type list and a one-time password, and nevermore requests exactly one type
  with that password. nacre owns the probe, the mode, the read command
  (`TUI_CMD_CLIPBOARD_READ`) and the chunked reply reassembly
  (`TUI_MSG_CLIPBOARD`); nevermore's `clip_term.{h,c}` is the pure state
  machine that picks one type in priority order (`image/png`, `image/jpeg`,
  the other wire-accepted images, `text/uri-list`, then the text types), keeps
  one wait keyed by that password with a 5 s deadline and the stale-chat
  generation, and delivers through the same image (`clip_attach_image`,
  `clipboard-<n>.png`) and text (`clip_deliver_text` / `paste_text` plus the
  mention and shell re-sync) hosts tier 1 uses. The declaration is gated on
  the profile being resolved with `clipboard_events` and the
  `terminal_clipboard` key not being `off`, because with
  the mode on a supported terminal no longer sends text pastes; tmux, an
  unanswered probe and `off` keep today's bracketed paste. The read request
  rides the update tail named "Paste event"; the wait is not part of
  `app_busy`, Esc/Ctrl+C cancels it first, `chat_boundary` bumps the stale
  generation, and a `k_app_timers` row fires the timeout notice. The user's
  paste keypress is the consent, so there is no nevermore-initiated read.
  Tier 1 stays for Ctrl+V / Alt+V / `/image paste` and as the fallback; over
  SSH the helper reads the remote machine's clipboard while paste events cross
  the terminal in-band.
- **Received images** (`delta.images`) arrive as one `NM_STREAM_IMAGE` event
  with the full data URL (a bare http(s) URL becomes a notice; nevermore fetches
  nothing). The agent attaches it **verbatim** (`nm_session_attach_image_url`:
  received bytes are canonical, never re-encoded, no wire cap since the cap
  bounds what we send) and the round's assistant message carries the ids.
  Compose is asymmetric, as the providers are (`docs/OPENROUTER-API.md` §5.1):
  user images ride the content-parts array, assistant images a message-level
  `images` array with `content` a plain string. The UI posts the same explicit
  image unit (`stream_end_all` first, so a still-open text run commits into its
  own block and the data URL never lands as paragraph text). A received image's
  **number** is its handle (session index + 1, shared with attachments, wiped on
  a `/provider` switch), printed as a caption
  (`image #N — JPEG 1408x768, 209 KiB`, or plain `image #N` where the marker
  carries the facts), and `/image save` writes the conversation's bytes exactly.
  Its stored `alt` is the plain noun "image", never round-relative. Saving is
  not the model's errand: an image-output model's row usually has no `tools`
  claim, so the request goes out toolless and "save this image" could only be
  answered with another picture. Ask mode saves `nevermore-image-N.<ext>` and
  keeps stdout clean. Image output tokens are completion tokens.

## Chat UI

- **chat_app** (`chat_app.c`) is the nacre Elm component: textinput, popups,
  spinner, and a nacre `TuiTranscript` driven by nevermore's markdown grammar
  (`markdown.c`, `markdown_render.c`).
- **The prompt area is one geometry.** `apply_input_geometry` gives nacre's
  textinput the whole answer in one struct: `NATURAL` sizing soft-wrapped at the
  terminal width, `INLINE` placement (the composer paints the frame, so the input
  carries no screen row of its own), and a row cap of `term_h - 2` — the status
  row plus the slack the transcript budget keeps. nacre requires an inline
  component's rows to fit the screen; capped, a paste taller than the terminal
  scrolls inside the prompt with the cursor on a row it actually painted, instead
  of stranding the frame's top rows in the terminal. The transcript budget
  reads `tui_textinput_visible_rows` — the number the component will paint,
  wrapped rows and cap included — so the two row counts cannot drift.
- **Prompt history has one owner per side.** nacre's ring is navigation (Up/Down
  with prefix matching) and, since nacre 0.8, an opaque model: nevermore keeps the
  durable copy it writes (`history.c` — newest first, duplicates squashed, capped
  at `NM_HISTORY_MAX`, the same cap the ring is given), feeds both through
  `nm_history_record`, and writes that copy oldest-first at exit, so a save/load
  round trip leaves the order as it was.
- **Interrupt keys.** **Ctrl+C** is a ladder: a busy agent cancels the round, an
  idle prompt holding text aborts the edit, an idle empty prompt quits. **Esc**
  cancels the round and **nothing else**: input keeps its text, the app does not
  quit, and at an idle prompt Esc is inert. The cancel is `nm_agent_cancel`:
  close the stream, reap a live worker/job, close the tool-call group with a
  synthetic "cancelled: …" result, return to `NM_AGENT_IDLE`, and print
  `🛑 interrupted`. A tool run is busy too, so Esc kills a long `run_command`. A
  popup keeps its own Esc (the popup branch runs first). A key **release** never
  cancels.
- **Keyboard tier** (`kbd_declaration`). The kitty keyboard protocol is declared
  per frame from the `kbd` key at the point of use (`auto` only once the startup
  probe proves support). The declared set is flags 1|8|16: unambiguous Esc and
  Ctrl+keys, **Shift+Enter as newline** (`CSI 13;2u`, which no legacy encoding
  can express), and the text each key produced. A terminal granting less
  degrades to what it grants (without flag 8, `Ctrl+J` is the newline; without
  16, a shifted letter is recovered as its capital). Flag 8 also reports
  modifier keys as functional keys (the Private Use Area), which the parser
  drops, so Shift types nothing. The modifier field is a bit field, and with
  this flag the terminal reports **lock state** in it on every key, so the
  parser masks the locks off (with Num Lock on, Shift+Enter is `CSI 13;130u`,
  and a decoder that knew only 2..8 read it as a submit). `/config` prints the
  terminal's answer as well as the value. The flags are popped at stop in both
  render modes.
- **Status row** (`compose_status`). A nacre `TuiStatusLine` the app declares and
  nacre lays out (it was once a field of the text input, which could not measure
  it). Segments are declared into a fixed local array sized for the worst case
  and counted in the comment beside it (12 today; nacre's `TuiStatusLine` has no
  segment cap of its own): the spinner glyph (left, fixed; its color rides the
  frame the spinner hands over), the `shell` segment while `!` is armed or
  running (fixed), then the gauge fields (counts, output count, cache rate; one
  segment each so each carries its own color: `nm_color_gauge_output` for the
  output, the tier's color for counts and rate), then the reasoning effort,
  always (a star + a clipped token, left and fixed like the gauge; the token is
  the effective effort — the set level, else the catalog default, else `-` — and
  provenance rides the mark and its color: filled `✦` in the identity's
  Foreground when `/effort` set it, hollow `✧` in the gauge's Comment when it is
  the model's default), then the pending-attachment indicator (`+N img `, ASCII,
  declared only when `N > 0`, fixed in `nm_color_gauge_output`; its display
  width is part of the credit admission's fixed sum), all left and fixed chrome
  that is never cut; then up to three **credit cells** (see below); then a `─`
  fill (priority 1) and the right-aligned identity (priority 2). The ladder is a
  declaration, not app arithmetic: the identity
  elides before the rule gives, the rule before the chrome, and a row with a
  fill is always exactly the terminal width. **nacre owns the columns; the app
  owns the content** (`compose_gauge`, `nm_chat_app_identity`). A field with
  nothing to report is a segment the row does not declare, and each field is
  written whole into a buffer sized for the worst its type can print. The
  identity is `<provider> · <label>` (`nm_chat_app_model_label` is the one
  `(no model)` spelling). The composer owns the frame: it paints the row between
  transcript and input, adds the chrome row to the cursor row the view declares,
  and `app->submitting` means "declare no row".
- **Credit cells** (`nm_credit_status_cells`, `credit.{h,c}`). One segment per
  cell, so each carries the color its OWN pressure earns — a spent 5h window
  never reddens a healthy monthly number. The cells are chosen SEMANTICALLY,
  never by position: the **budget** is the longest window (a purse or a paid
  period), the **gate** is the short window closest to refusing, the third is
  whatever is left; `SPENT` meters are fillers only. They are written in the
  provider's declared ladder order, so the row's positions are learnable and
  an exhausted window keeps its slot and turns red instead of jumping to the
  front. Each cell carries an ADMISSION RANK (budget last to leave) and
  `compose_status` admits the cells against the columns that are left before
  declaring them FIXED: nacre elides what it must shrink, and half a cell
  (`74%·…`) says nothing, so the cluster decides what fits and the identity —
  whose floor is one column — is what gives way. `/credits` reads the same
  numbers from the other end: percent cells are REMAINING (the wire's `percent`
  is used; the mapper inverts once), a refused window prints `5h!`, and every
  bracket with a `resets_at` counts down to it, because a percentage without
  its reset instant cannot be acted on. The ladder pads its columns by DISPLAY
  WIDTH, never by byte count: the cell is the only field that can carry `·`
  (two bytes, one column), so a byte-measured `%-16s` ragged exactly the rows
  that had a window tag.
- **Foreground only, no surface.** The row (and the prompt below it) paints no
  background: the canvas stays the terminal's, which in chest.so's projects is
  pitch-black or transparent, and a painted band shows as a rectangle under the
  chrome. This is the one deliberate departure from the Dracula UI palette. The
  `─` rule is `nm_color_status_rule`, the spec's Current Line token.
- **Spinner** (`spinner.{h,c}`): an object owning the phase of one animation,
  while the animation is a const style descriptor. Two spinners share no mutable
  state, and a style switch resets the phase, so a frame index can never outlive
  the set it indexes. Two animations: the **dot** (a single held `●` — the
  glyph stands still and the COLOR carries the whole animation) while the model
  streams, and the rotating **stars** (`· ✢ * ✶ ✻ ✽`) while a tool runs. On a
  truecolor terminal the dot's green **pulses** (a 16-point cosine between
  Dracula's `#282A36` and `#50FA7B`, sampled since the link carries no libm); on
  a 16-color terminal it **blinks**, with the dark phase declared as spaces so
  the row never shifts. The tier is passed into the tick, since the model knows
  nothing of nacre, and the frame comes back by value, so no consumer can lean
  on pointer identity.
- **The spinner is a timer with its own clock.** It is one entry in the app's
  timer table: `nm_spinner_next_ms` reports the ETA to the next frame, one
  style period after the frame that was actually painted, and
  `nm_chat_app_tick` steps it only when that ETA is 0. A tick fired for another
  deadline (a fetch, the shell's stop grace, the agent's silence budget) — or a
  keystroke, an fd, the ESC deadline — can neither step the animation nor move
  its period, and a late frame is measured from the frame that was shown, so
  the cadence cannot drift. A start or a style switch makes the first frame due
  now; re-asserting the running state does not restart the period.

### `@` file mentions

`mention.{h,c}` (pure), `mention_source.{h,c}` + `mention_source_posix.c` /
`mention_source_w32.c` (I/O), `mention_ui.{h,c}` (nacre glue). The feature is a
prompt-side file picker: typing `@` at a token boundary browses the working
directory, and a completed mention is plain text the user can backspace into.

- **The mode is derived, never stored.** "In mention mode" means the cursor sits
  inside a token of the buffer; `nm_mention_ui_sync` re-answers that from
  `(text, cursor)` after every input event, and `tui_textinput_revision` is what
  tells an edit from a cursor move. There is no completed-path object to drift
  from the bytes, so typing, paste, undo, history recall and re-editing an old
  mention are one code path. The only memory is one bit (the token Esc
  dismissed) and the list on screen.
- **Typing opens; moving never does.** Arrowing through a line must not make
  popups flash. `Tab` re-enters on demand — and the app routes Tab **before**
  nacre, because nacre only asks for completion when the byte before the cursor is
  a word character, which `@a.` and `@"x"` are not.
- **The grammar** is `@bare` (to whitespace) or `@"quoted"`, bounded at buffer
  start or after whitespace or `( [ { , ;`. An open quote is a valid in-progress
  state and runs only to the end of the line. Paths are stored with `/`; a typed
  `\` is normalised, so one prompt means one path on every platform. A bare
  token's trailing sentence punctuation is prose, not path (`@a.c.` mentions
  `a.c`; `@bugs/.` mentions `bugs/`), remembered as the span's tail: a cursor in
  the tail still filters for dotfiles, while the underline and the submit note
  stop at the path. A whole-path `.`/`..` survives, a balanced closer stays, and
  the quoted form keeps a name that really ends in punctuation. A file pick
  writes its label and trailing space as one edit, and that space is a removable
  suffix — a punctuation key typed next replaces it, in the same one Undo step.
- **Listing** is one bounded directory read (2000 entries) — no index, no
  recursion — ranked prefix-first then subsequence, directories first, deduped by
  case-folded name. `pinned_browse` (re-entry) lists the whole directory and
  preselects the token's own leaf.
- **Styling** is nacre style spans (`tui_textinput_set_spans`), declared by
  `sync` only: absolute byte ranges, so a token split by soft-wrap or half
  scrolled out of view is underlined where its bytes are. Only mentions that
  RESOLVE are declared (a fresh stat per token), so the prompt never claims a
  path that is not there.
- **Submit** sends the line verbatim and, for the mentions that resolve, queues
  one note (`nm_agent_note_mentions`) that `nm_agent_start` appends as a
  synthetic user message right after the user's own, bounded by the number of
  refs. Bytes are never inlined: the model reads with `read_file`, and the
  file ledger keeps de-duplicating.
- **`/`-lines are never scanned** (a command keeps its own grammar), and the
  `mentions` key turns the whole feature off. `/model`'s capability claim moved
  from `@vision` to `cap:vision` when `@` became the prompt's sigil; the old
  spelling is refused with the replacement rather than reinterpreted.
- **A drop is normalised mentions.** `drop.{h,c}` is the pure classifier behind
  a terminal drop's bracketed paste (portty sends shell-quoted words; other
  terminals send bare, backslash-escaped or `file://` paths). It tokenises
  POSIX or Windows words without ever expanding or handing them to a shell,
  decodes `file://` URLs, and accepts the WHOLE payload only when it is 1–16
  absolute paths that the injected stat finds: anything else — prose, a missing
  file, a relative path, more than 16 refs, a newline or quote in a ref — is
  left byte-for-byte as the terminal sent it. `nm_drop_render` makes chat-line
  `@path` mentions (joined by one space plus a trailing one, a leading space at
  a word byte, a quoted directory's quote closed) and a single bare path for a
  `/` command line; `!` shell mode skips the rewrite so its own quoting stands.
  Every chat-line drop whose refs all sniff as attachable images (a 64-byte
  head probe; `nm_image_file_probe` with `max = 0`) prints one
  `note: /image <path> attaches it as a picture` hint — a hint, never an
  automatic attach. Busy drops only edit the prompt; the mention note rides the
  existing submit seam.

### `!` shell mode

`shell_ui.{h,c}` (prompt + proc glue) over `proc`'s opts. Typing `!` as the
first character of an empty prompt turns the line into a command line that runs
through the user's shell; its output streams into the transcript, and Esc/Ctrl+C
stop it.

- **One armed bit, a decision not a spelling.** `armed` implies `text[0] == '!'`,
  it is set only by a keystroke (a paste of `!foo` stays a chat line; an Up/Down
  recall of a `!cmd` entry arms, because the user asked for it), and
  `nm_shell_ui_sync` re-derives it after every input event — so backspace,
  select-all-delete, Ctrl+C-clear and undo-past-the-`!` all leave the mode
  through that one rule. The `!` stays in the buffer and the command is
  `text + 1`, which is what keeps history, undo and paste honest. While armed,
  the other prompt grammars stand down: the mention picker answers `enabled()`
  false and the command/`!`-line rules do the rest.
- **Submit** branches before the no-model refusal (a person's command needs no
  model) and shares the app's factored echo — one history record (with the `!`),
  one echo, one clear, which also disarms through the invariant.
- **The run is a small state machine** (`IDLE → RUNNING → STOPPING → IDLE`) over
  a `proc` job id, never a pointer (a close frees the job). `app_busy` is the
  agent's ladder plus this one: Enter during either is the silent type-ahead
  no-op, Esc stops whichever is busy (the shell first), Ctrl+C never quits while
  a command runs.
- **The output path is the prompt's own.** `NmProcOpts` gives the child the
  user's environment, raw bytes (`nm_proc_take_raw`, no dumb-terminal rendering),
  a hidden job (`/ps` lists what the user started, and the prompt owns this one)
  and a PTY the size of the terminal. The bytes go to nacre's system stream with
  `TUI_STREAM_TERMINAL`: a child's bytes are a terminal's bytes, so a
  bare CR is a carriage return and a progress meter animates on one row. nacre
  owns framing, tabs, UTF-8 completeness and SGR containment; the only thing the
  module owes it is the trailing row (one LF if the last post ended mid-row) and
  the footer.
- **Interrupt is two-step.** `nm_proc_interrupt` sends SIGINT to the child's
  process group (the signal a person's Ctrl+C sends; on Windows the Job Object
  kill, where pipes have no polite form); `STOPPING` arms a 2 s grace and the
  app's timer kills the group when it passes, so a child that traps or ignores
  INT cannot hang the prompt. A second press means "now".
- **Transcript, never the wire (D9/R2).** Every event is written through the one
  transcript seam — the echo, each output row, the exit status, the omitted-bytes
  count, the interrupt marker, the refusal, the closing blank row — and nothing
  derived from a command reaches the session: no note, no file ledger entry,
  no gauge change, so the next request is byte-identical to the one
  the same turns would have made without it. That is enforced structurally, not
  by discipline: the module's link set has no session or agent in it
  (`tests/test_shell_ui` is the guard binary, and it links `shell_ui.c` and
  `proc.c` alone), and the host interface hands it a post, a note, an echo, the
  shell request and a clock — never a conversation.

### Color tier

`colors.{h,c}` plus nacre. Dracula publishes two tables (Standard §1.2.1, ANSI
§1.2.2), and the app paints from whichever the terminal can show. `NmColorDepth`
lives in `colors.h` because a tier is a color fact. **Every** role goes through
one tier-aware constructor: `nm_color_pick()` for `TuiColor` roles, `nm_sgr()`
for raw-SGR writers, `nm_attr_*()` for the markdown renderer's `TuiAttr`s.
nacre's `TuiAttr` carries a `TuiColor` so an attribute can be a palette slot, and
the row sink never downsamples.

- For every role named in both tables the two **agree** (`AnsiCyan` is
  `#8BE9FD`), so 16 colors is an exact rendering. Two roles have no ANSI entry
  and are handled explicitly: Orange borrows `AnsiBrightYellow` (not
  `AnsiYellow`, which would collide with Yellow's role), and Selection uses
  **reverse video**.
- The tier is resolved in one place (`chat_app.c`'s `color_depth`: the `color`
  key over the terminal's env hint, `COLORTERM` or a direct-color `TERM`),
  applied to the chrome **on the frame where it changes**
  (`apply_chrome_colors`; the prompt and popup styles are built before the
  runtime exists, so a one-shot application would freeze a truecolor terminal at
  the floor), passed to the renderer via `NmMarkdownRenderState.depth`, and
  named by the banner. **The floor is 16 wherever a tier is unknown.**

## The chat transcript protocol

Read before touching `chat_app`. The inline chat renders in the primary terminal
buffer. **Three stores hold history, one owner each**: the terminal owns the
committed bytes (the output history the user scrolls), nacre owns the streaming
state (zero history in inline mode — the alt-screen canvas is the only history
it may ever hold, material only), and nevermore owns two records — the
**session** (`session.h`, the wire conversation, which rides every request) and
the **transcript** (`transcript.h`, the recording of everything that happens
interactively: submissions, agent runs, system lines, tool panels, images,
notices, `!` shell output). chat_app does not own transcript mechanics: it
owns a nacre `TuiTranscript` and posts stream messages; nacre is the only
caller of `tui_runtime_transcript_write`.

The record is fed at the funnels, in the same breath as their posts (the
append rule, `transcript.h`): nacre freezes units in post order, so the
record's order is the screen's order — a commit-time append would invert it.
It never rides the wire: a local-only event (a slash reply, a notice, `!`
output) writes the record and never the session, so the next request is
byte-identical to one made without it. Entries are declarations (kind, role,
source text), never composed SGR bytes — the one exception is `!` shell
output, recorded verbatim because a terminal's own bytes are the record. The
image entry references its source by hash + length and never copies the
payload; the commit pass's measure seam completes its display spec (the
transport and cells, or the degradation reason). A transcript clear resets
the record — a fresh chat's transcript is fresh, and a restored chat's
records the LOAD itself, never a projection of what was loaded.

The record **serializes on demand** (`/transcript save [path]`,
`transcript_md.c`) and is never a background journal: markdown by kind and
role, never a replay of SGR. The user's line is quoted (its markdown can never
become the transcript's structure), the agent's text is written verbatim (it is
markdown already), errors carry a bold label, the tool panel
spells the elbow from its `FIRST`/`FAILED` flags, `!` output rides a fence
verbatim (SGR included), and an image is DECLARED — alt, format, dims, size,
the chat-scoped id and the `/image save <id>` that writes the bytes — never
embedded. There is no reader: `/session load` restores a session, and the
transcript after a restore is a NEW one that records the load.

Assertions about any of this read a declaration, never a frame: the record for
what the app said, the row log (`markdown_render.h`) for what the renderer asked
nacre to draw, and the components' own models (`TuiStatusLine.pieces`, the
popup's items and filtered view, the textinput's text and rows) for the chrome.
The one raw-byte thread that remains is the interlock witness in
`tests/test_chat_app.c` — it exists because no model assertion can prove nacre
still commits our rows.

- **Streams.** `content` (0, the assistant answer), `reasoning` (1, CoT), and
  nacre's system stream `-1` for every non-agent writer (tool panels, command
  replies, errors, `/help`). The ids are `NM_STREAM_ID_*` in `markdown_render.h`
  (the renderer reads `blk->stream` to dim reasoning); `NM_STREAM_*` stays a
  wire concept.
- **One seam.** `sys_line` / `sys_text` write the system stream and
  `stream_text` writes content/reasoning; nothing else calls
  `tui_msg_stream_text` (except `sys_tool_result`, which posts a reused
  multi-line buffer whole). They wrap the `NmSysOut` carrier (`sysout.{h,c}`,
  pure C), whose sink posts one raw unit per line, CRLF-framed. Ask mode's
  stderr is a sink of the same shape, so the composition cap, empty-line rule
  and notice ordering (close the run, print, close the block with a blank row)
  are one implementation for both entry paths. Unsolicited news (connect-walk
  notice, warning, served line) is a notice on both carriers;
  `report_family_skips` deliberately is not (it runs after every
  step and would split a streaming answer).
- **When it prints.** The commit pass runs at the top of every
  `tui_runtime_flush` and coalesces all units finalized since the last flush
  into one `transcript_write`. The app flushes only inside an effect, where
  the ordering is the effect's own (`nm_chat_app_step`, `echo_and_clear`,
  submit's handoff), **never inside a stream helper**; everything else waits
  for the loop's batch flush.
- **The loop paints what it dispatches.** No handler owes a wake: nacre's
  loop flushes the batch it dispatched (stdin bytes, an fd-ready, a tick, a
  capability verdict) and paints nothing for an iteration that dispatched
  nothing. The app's own flushes are the ones inside an effect —
  `echo_and_clear` before `finish_inline` moves the cursor, submit's handoff
  before the turn's start can block on the resolver, and the step pump's
  per-step flush. A producer from OUTSIDE the loop would declare its source
  in `fill_io_sources` and post from `on_io_ready`; nevermore has none. The
  property is pinned by driving the `/model` landing through the tick entry
  point with no flush of the app's own: the dispatch completes the landing
  and one flush delivers it.
- **The markdown grammar is nevermore's.** `markdown.c` classifies each
  completed line (fence, table, heading, list, quote) and `markdown_render.c`
  draws committed rows and owns all styling. A styled row always resets before
  `tui_row_end`, and base and span attrs compose by OR-ing into **one** SGR run,
  never nested. Only bytes that can no longer change reach the terminal; the
  live region renders in `view()`. Tables and standalone image lines are
  block-granular. Table cells are styled runs from day one: the shared
  inline walker flattens a cell into display text (delimiters stripped,
  `\|` unescaped) plus a run overlay, and the width and wrap walks see
  only those plain bytes — no SGR byte ever reaches a measurement walk.
  Column widths are the maximum rendered display width over the header
  and every parsed body cell (floor 2, widest-shrink to fit), so a late
  body row may reflow the LIVE table. Measurement, fitting and row
  heights form one `TableLayout`; `rows_cap` windows EMISSION only, so
  rows clipped out of the live tail still move the borders. Finalization
  freezes that geometry for the complete committing table, whose bytes
  are never revised afterwards. Cells wrap vertically on cluster
  boundaries and a full grid separates every row. The widest-first fit
  works a level at a time, with source-order tie breaking, so its cost
  depends on the column count rather than a cell's natural width.
  - **A blank line the model wrote is content.** nacre draws no row for a `BLANK`
    verdict, so the first blank of a run continues its block and the renderer
    draws the empty row; the second blank is a separator. Tables and images are
    each followed by the blank the model wrote.
  - **A kind that owns one line ends at it** (an ATX heading, a standalone
    image). nacre's `CONTINUES` extends whatever is live, and only the classifier
    knows the grammar, so a following non-blank line opens its own block. Table
    rows are the deliberate exception (GFM).
- **Submit is the one place the frame persists.** The rendered input line
  becomes the user's entry via `tui_runtime_finish_inline`.
  `tui_msg_transcript_submit` finalizes live blocks and does **not** echo;
  echoing twice double-prints the user's line. Render the input,
  `finish_inline`, then clear it.
- **Paint, then work.** Nothing that may block runs between a keypress and the
  flush that shows its result. `submit` paints the **handoff frame** (emptied
  composer, first thinking frame) before `nm_agent_start`, because starting a
  turn resolves the provider's host on the UI thread. The dot is read from the
  animation (`nm_spinner_frame`), not ticked, so it is exactly the frame the
  first tick would paint. Slash commands are excluded.
- **Reasoning is phase-sequential.** Content starting finalizes the reasoning
  stream first. Reasoning **dims**, committed and live: the renderer reads
  `blk->stream` and nacre applies `TuiStreamSpec.live_attr` (`&NM_DIM`) to live
  rows it paints itself, the one deliberate exception to "nacre never styles".
- **A tool block is one call.** The plan (name plus every argument,
  `nm_tool_plan`) prints before the tool runs, then the full output body (the
  `╰─` elbow, `NM_SGR_TOOL_ELBOW`, Zinc `#10B1AE`), then one blank line. The
  agent announces each call as it is about to run and executes one per step, so
  parallel calls read plan, result, plan, result. chat_app emits the blank on
  the tool END event, and a block left open (cancel or fatal before END) is
  closed on the IDLE/ERROR transition.
- **Committed bytes carry no width break; the live frame is the exception.** A
  logical line reaches the terminal as one byte run (`\r\n` only at its real
  end), so the terminal owns soft-wrapping and history reflows on resize. The
  live region wraps explicitly (the row sink wraps at sink width for
  `SINK_FRAME`/`SINK_COUNT` only, with an EL before each row), because nacre
  counts rows by newlines in the frame buffer and a soft-wrapped live row breaks
  the cursor math.
- **Images render once, at commit, never live.** A standalone `![alt](src)` line
  is a block-granular image block. While model-authored text streams,
  `render_live` paints one dim placeholder row, because megabytes of base64 must
  never touch the live region. Rendering depends on the terminal profile, so
  nacre **defers** the unit (and everything freezing behind it, in order) until
  the probe's verdict. nacre encodes (kitty `f=100`, iTerm2 1337, explicit cells,
  `C=1`) and nevermore decides (`image.c`). Degradation is a one-line marker
  (alt · format WxH · size · reason), and the payload is never the fallback
  text. `TuiBlock.image_id` is nacre-assigned and monotonic across clear.
  nevermore's own images are explicit whole-unit messages
  (`tui_msg_stream_image`), with no classifier and no live region; the
  classifier path serves model-authored lines only.
- **The banner** is a plain write before the first flush, outside the seam's
  jurisdiction. It states the identity (the UA, verbatim), the **width model**
  nacre resolved at startup (the terminal's rule for a cluster; a mismatch
  reserves a column the terminal does not draw and wraps the status row) and the
  TERM that decided it, the color tier, so a bug report can read them off.

## Naming

- Public API: `nm_*`, types `Nm*`, macros `NM_*`. Static functions are
  unprefixed. Internal cross-file helpers are also `nm_`, declared in
  `src/*_internal.h`.
- **File names are the module word, unprefixed** (`markdown_render.c`, `conf.h`,
  `proc_w32.c`, `test_config.c`). `nm_` is the symbol namespace, and a file name
  is not a symbol. Generated build headers (`config.h`, `nevermore_version.h`)
  are not modules.
- **`w32`, never `win`,** is our platform token in a file name, shell variable,
  glob or identifier. The word `Windows` is fine in prose, as are the platform's
  own spellings (`winsock2.h`, `WINAPI`, `_WIN32`, `windres`, `libwinpthread`,
  `windows.yml`, `host_windows`).
- **A `src/` header must never share a name with a header the toolchain
  resolves** (`process.h` on MinGW/zig, `config.h` for configure's output). Pick
  a different word (`process.*` became `proc.*`, `config.*` became `conf.*`, the
  one file whose stem differs from its symbols), never a prefix and never
  include order. Before adding one, compare `ls src/*.h` with
  `git grep -n '#include <'` and the platform's include dir.

## Platform contracts

### The async connect

| Platform | In-flight probe                                                              | Failed-connect reporting                   |
| -------- | ---------------------------------------------------------------------------- | ------------------------------------------ |
| Linux    | re-connect gives EALREADY; `SO_ERROR == 0`                                   | re-connect errno / `SO_ERROR` after wakeup |
| macOS    | `SO_ERROR == EINPROGRESS` while pending (`SO_ERROR != 0` misreads in-flight) | re-connect errno                           |
| Wine     | re-connect gives WSAEWOULDBLOCK; `SO_ERROR` works                            | `SO_ERROR` after select flags              |
| MSYS2    | as Wine, but neither re-connect nor `SO_ERROR` surfaces the refusal          | **select exceptfds**                       |

A completed non-blocking connect may return 0 rather than EINPROGRESS; treat it
as connected. The async seam's contract in one line: `interest()` says what to
wait on, `step()` makes progress, and PENDING means "step again when interest is
ready". Never spin, never block, **never treat PENDING as a verdict.**

### Windows sockets and Schannel

- **`WSAEventSelect` owns the socket's mode.** nacre subscribes every agent/job
  fd, which pins it non-blocking, and while the association stands
  `ioctlsocket(fd, FIONBIO, 0)` fails with WSAEINVAL (10022). Dissociating first
  would drop nacre's binding, so nevermore never does: the transport treats the
  flip as best-effort and the backend waits for readiness itself.
- **`FD_READ` re-arms while data remains**, so one chunk per dispatch is safe.
- **`DecryptMessage`:** the DATA buffer returns the plaintext (shorter than its
  record) and bytes of the following record come back as `SECBUFFER_EXTRA`.
  Advance by `in_len - extra` and carry the leftovers; advancing by the DATA
  length desynchronizes every later record (`nm_schannel_record_view` plus a
  synthetic test pin it, since no Windows TLS test server exists).
- **`InitializeSecurityContext` on a partial flight** returns
  `SEC_E_INCOMPLETE_MESSAGE`; accumulate and call again with the whole
  accumulation. Print other failures as a code (`0x80090308` is
  `SEC_E_INVALID_TOKEN`).
- **Request targets survive MSYS2 argv conversion only with
  `MSYS2_ARG_CONV_EXCL='*'`** (otherwise `/3/tutorial/index.html` arrives as
  `C:/msys64/3/...`). The same applies to any CLI argument that looks like a
  path.
