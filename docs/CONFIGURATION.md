# Configuration

`/config` shows every setting with its current value and where it came from; the
reference below covers the same keys.

Settings resolve lowest to highest:

1. built-in defaults
2. **user config**: `~/.config/nevermore/config`, written by you
   (`$XDG_CONFIG_HOME` honored; `%USERPROFILE%\.config` on Windows)
3. **runtime shadow**: `~/.local/state/nevermore/config`, written by the chat
   (`$XDG_STATE_HOME`; `%LOCALAPPDATA%` on Windows)
4. **environment**: `NEVERMORE_*` variables named after the key, some with a
   unit suffix (`NEVERMORE_PROVIDER`, `NEVERMORE_MODEL`, `NEVERMORE_TIMEOUT_MS`,
   `NEVERMORE_SEARXNG_URL`, ...)
5. **command line**: `-p`, `-m`

The environment outranks both files on purpose, so a scripted
`NEVERMORE_MODEL=x nevermore` is never overridden by what you last typed in a
chat; the chat tells you when a change is inert for that reason. Changes made in
the chat (`/config set`, `/model`, `/provider`) go to the shadow file only and
never touch your config. `rm ~/.local/state/nevermore/config` (or
`/config reset all`) puts your config back in charge.

The file format is `key = value`, one per line. `#` starts a comment line, the
value is the rest of the line taken verbatim (no quoting, no inline comments),
and unknown keys or bad values warn and are skipped. No secrets belong here.

```ini
# ~/.config/nevermore/config
provider          = opencode:go
model.opencode:go = glm-5.3
rounds            = 40
searxng           = http://127.0.0.1:8888
```

A model is remembered **per provider** — `model.<provider>` is the only
spelling; there is no plain `model` key. With no model set for the active
provider, nevermore asks you to choose one with `/model` instead of guessing an
id from another provider's catalog. `-m ID` / `$NEVERMORE_MODEL` set the model
for this run only, for the provider the run resolved.

Every time-valued setting below is milliseconds, and the matching environment
variable says so with an `_MS` suffix.

## Settings

- `provider` (default `ollama:local`): active provider
- `model.<provider>` (default none): model id, remembered per provider
- `rounds` (default 25): max tool rounds in one turn; past it the turn stops
  with "too many tool rounds"
- `temperature` (default unset, range 0-2): unset means the field is not sent
  and the provider decides
- `max_tokens` (default unset): output cap per round; unset means not sent
- `timeout` (default 300000 ms): stream inactivity budget; any wire byte
  (including SSE keep-alives) resets it; `off` disables
- `run_command_timeout` (default 300000 ms): the same for `run_command`: a child
  silent that long is stopped and its partial output returned; `off` disables
- `tool_timeout` (default 300000 ms): total budget for a tool worker
  (`read_file`, `write_file`, `edit_file`, `list_dir`, `search_dir`,
  `load_skill`); the worker is killed past it and the call reports the
  timeout; `off` disables. `web_search` uses `searxng_timeout`; `web_fetch`
  uses `web_fetch_timeout`; jobs keep their own windows
- `connect_timeout` (default 750 ms): per-address budget when dialing a host's
  addresses in turn
- `handshake_timeout` (default 10000 ms): TLS handshake budget; `off` restores
  the OS default
- `keepalive` (default on): reuse a completed exchange's connection for the
  next exchange on the same host (a turn's rounds stop paying connect + TLS
  per round); off sends `Connection: close` again — today's wire — as the
  escape hatch for a middlebox that mishandles persistence
- `keepalive_idle` (default 30000 ms): how long the pool may hold an idle
  connection before the next exchange dials fresh; a response's
  `Keep-Alive: timeout` hint tightens it; `off` is refused (`keepalive off`
  is the no-reuse spelling)
- `family_skip` (default off): once one IP family (IPv4 or IPv6) burns the
  connect budget and the other answers, dial the slow family last for the
  session
- `skip_families` (default `none`): the latch `family_skip` writes at runtime to
  remember which family to dial last; inert while `family_skip` is off
- `searxng` (default `http://127.0.0.1:8888`): SearXNG endpoint for `web_search`
- `searxng_enabled` (default on): set to off at runtime when the instance is
  unreachable; `/config reset searxng_enabled` re-arms it
- `searxng_timeout` (default 10000 ms): per-query budget
- `web_fetch_timeout` (default 30000 ms): total deadline for one
  `web_fetch` request, redirect hops included
- `web_fetch_allow_private` (default off): let `web_fetch` connect to
  loopback, LAN, link-local or other non-public addresses; off refuses them on
  every redirect hop (`web_search` and the providers are unaffected)
- `web_fetch_max_output` (default 30000 bytes, effective ceiling 262144): the
  body budget of one `web_fetch` result; a cut ends with a footer naming the
  next `offset` to continue from (and the page-text total when known), or the
  2 MiB fetch limit when the source body itself was capped
- `reasoning_echo`, `signature_echo` (default `all`): what reasoning data is
  sent back to the provider: `off`, `tools` or `all` (see [Reasoning
  echo](#reasoning-echo))
- `login_shell` (default off): let `exec_command` run a login shell that sources
  your profile; a call's own `login: false` always wins
- `mentions` (default on): the prompt's `@path` picker, the underline on a
  mention that resolves, and the note a submitted mention adds
- `shell_mode` (default on): typing `!` at the start of an empty prompt runs the
  line as a shell command (see [! shell mode](USAGE.md)); off makes `!` an
  ordinary character
- `clipboard_image_cmd` (default `auto`): the clipboard reader behind Ctrl+V,
  Alt+V and `/image paste`; `auto` picks the host's helper (`wl-paste`, `xclip`,
  `osascript` or `powershell`), `off` disables the feature, and anything else
  is a command writing the result to `$NM_CLIP_OUT` and exiting 0 (image), 4
  (text), 3 (nothing) or 127 (helper missing)
- `terminal_clipboard` (default `auto`): use the terminal's own clipboard
  paste events (OSC 5522) when the capability probe reports support, so the
  terminal's paste key attaches an image or pastes files and text instead of
  sending bracketed text; `off` keeps that key on bracketed paste only
- `kbd` (default `auto`): kitty keyboard protocol: `auto` (after the terminal
  proves it), `on`, `off`
- `color` (default `auto`): `auto`, `16` (ANSI palette) or `rgb` (24-bit);
  `auto` goes by `COLORTERM`, and `rgb` is the escape hatch
- `served_notice` (default on): print which upstream served a round and at which
  service tier (`openrouter: served by Azure (flex tier)`), when it carries
  signal — a non-`default` tier, or an upstream that changed. `/context` reports
  the same facts with the key off
- `skills` (default on): skill discovery, read when a chat starts
- `image_live` (default 1): how many requests an image rides before it becomes a
  text marker; `off` keeps it on every request (see [Images](IMAGES.md))
- `credits_ttl` (default 300000 ms): how stale the credit balance may get before
  a background refresh fires — at a turn's end and on the idle tick alike;
  `off` disables both (`/credits` still fetches on demand); sub-second values
  are refused

## Environment-only knobs

`NEVERMORE_CONFIG` and `NEVERMORE_SHADOW_CONFIG` relocate the two files,
`NEVERMORE_BASE_URL` overrides the endpoint for one run,
`NEVERMORE_APP_URL` changes the app URL OpenRouter attributes traffic to (an
absolute `http(s)` URL, else ignored), `OPENROUTER_PROMPT_CACHE=off|5m|1h` picks
the prompt-cache TTL OpenRouter's Anthropic models are asked for (`off` sends
no marker), and `NEVERMORE_DEBUG_WIRE=1` records every request body and stream
event verbatim under `$XDG_STATE_HOME/nevermore/wire/`.

## Routing, tier and price

OpenRouter hosts one model on many upstreams and routes each request to one of
them. nevermore can steer that, with three keys that belong to a provider (so
each is spelled `<key>.<provider>`, and a provider that has no such vocabulary
refuses them):

- `routing.<provider>`: `balanced` (the provider's own routing), `nitro` (sort
  by throughput, admitting priority-tier endpoints), `floor` (sort by price,
  admitting flex-tier endpoints) or `exacto` (quality signals tuned for tool
  use). The mode rides the model ID as its last suffix, never the body: the
  suffix is the provider's own semantics, and the catalog lookup drops it again,
  so a routed model keeps its window and badges.
- `tier.<provider>`: the service tier the round is billed at: `default`, `flex`,
  `priority` (the wire's `fast` means the same and is stored as `priority`), or
  `ultrafast`. Unset is NOT `default`: it means whatever the provider's
  workspace says, else the router's own. `ultrafast` is refused unless
  `max_tokens` is set, because without an output cap the provider silently falls
  back to `priority` — a knob that mostly lies is worse than none.
- `max_price.<provider>`: a ceiling as `<prompt>,<completion>` in $/Mtok, e.g.
  `3,15` means at most $3 per million input tokens and $15 per million output
  tokens. Unlike a preference it can PREVENT the request: if no endpoint fits,
  the round fails with the provider's own message.

```ini
routing.openrouter = nitro
tier.openrouter    = flex
max_price.openrouter = 3,15
```

In the TUI the same three are `/routing`, `/tier` and `/maxprice` (no argument
prints the value and the accepted spellings), and `/preset cheap|fast|balanced`
writes the two common pairs at once. There is no environment spelling for these
keys: a scoped key is the provider's, and a scripted run writes the user config.
A change applies to the very next round — none of the three is part of the
prompt, so the provider's cache is untouched and the conversation id is not
rotated.

## Reasoning echo

Reasoning models send two things besides the answer: a trace
(`reasoning_content`) and an opaque structured carrier (`reasoning_details`,
e.g. a Gemini thought signature). Both are always received and the trace is
shown; the two keys decide what rides back on later requests. The modes take
the vendors' own spellings as aliases (`interleaved` / `current_turn` /
`all_turns` / `preserved` fold into `turn` / `all`):

- `off`: nothing goes back.
- `tools`: only assistant messages that carry tool calls.
- `turn` (aliases `current`, `current-turn`, `interleaved`, …): the active
  turn's messages only — the trace of the turn you are in, stripped the
  moment a new turn starts. An old tool-call message keeps the field as an
  empty string (the replay checks test presence, not content); an old plain
  answer loses its field entirely.
- `all` (default): every assistant message that has one, every turn.

Which to leave: on a host that honors the echo (DeepSeek V4, Kimi K2.7/K3,
GLM 5.x, MiniMax, Claude ≥ 4.6, Gemini) old reasoning is used by the model,
re-billed as input and cached like everything else — measured, models recall
a fact only their hidden reasoning held 39/45 times with the echo and 0/45
without. There `all` is the vendor contract and `turn` trades cross-turn
continuity for a smaller prompt plus one cache re-bill at each turn's first
request; leave `all`. On interleaved-native models the host drops old
reasoning anyway (measured on gpt-oss, Nemotron 3 and Kimi K2.6 on Ollama
Cloud), so `turn` is a free byte saving; it also relieves a small context
window. `tools` is the smallest setting that satisfies the presence checks
with real traces; `off` is the escape hatch.

Some wires need the echo: `opencode:go`'s deepseek endpoint returns an
intermittent 400 on a tool round missing `reasoning_content`, and OpenRouter's
Gemini models require their thought signature back with the tool result. If
nothing is failing and you pay per token on a long session, `off` is cheaper.
The structured carrier is strict on both ends: it only rides when its array
carries something beyond plain `reasoning.text` fragments — a signature, an
encrypted or summary element, a non-`unknown` format. Plain text wrappers
(e.g. DeepSeek via Fireworks, whose elements are just
`{"type":"reasoning.text",...,"format":"unknown"}`) are kept in the session
but stay off the wire: the model does not need them, and replaying them on
older assistant messages trips an upstream newline-injection artifact.
Each knob freezes for the rest of a chat once a request has carried its field
(changing it mid-chat would invalidate the prompt cache), and `/config` shows
what the next request will actually send. The turn boundary is the user's
own message: mention notes and tool-image fan-outs ride user-role messages
inside a turn and never strip it.

## Prompt cache and usage

OpenRouter and the OpenCode tiers report cache reads; the OpenCode
upstreams also report cache writes; Ollama reports cache reads, but never cache
writes and never a per-request cost. Where a fact is not reported the display
degrades instead of inventing it.
