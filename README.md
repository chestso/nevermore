# nevermore

**Homepage:** <https://chest.so/nevermore/>

An interactive coding agent in pure C.

nevermore chats with AI models from a terminal. Its agent loop can read, edit
and search files, run commands, fetch a URL as readable text, and search the
web through a local SearXNG instance. It is a first-class citizen of the
[portty](https://github.com/chestso/portty) terminal (kitty keyboard protocol,
sixel image attach) and degrades gracefully elsewhere.

- **Providers:** Ollama (`ollama:local`, `ollama:cloud`),
  OpenRouter, OpenCode (`opencode:go`, `opencode:zen`). The colon keeps the
  service and its endpoint tier distinct.
- **Transport:** hand-rolled HTTP/1.1 + SSE with the OS's own TLS, keeping
  dependencies minimal.
- **Tools:** file read/write/edit, shell commands, long-running jobs, web
  search, URL fetch, skills.
- **Vision:** attach images to a prompt; image-output models render in the
  terminal.

> **Status:** pre-alpha. There is no backwards-compatibility constraint.

## Contents

- [Documentation](#documentation)
- [Install](#install)
- [Build](#build)
- [Usage](#usage)
- [Configuration](#configuration)
- [Skills](#skills)
- [Images](#images)
- [The session](#the-session)
- [Long-running commands](#long-running-commands)
- [Smoke testing without a provider](#smoke-testing-without-a-provider)
- [License](#license)

## Documentation

- [ARCHITECTURE.md](ARCHITECTURE.md): what each module is, why it is shaped that
  way, and the principles behind it
- [CONTRIBUTING.md](CONTRIBUTING.md): gates, test conventions, CI, and traps
- [docs/PORTTY.md](docs/PORTTY.md): the terminal-feature matrix
- Provider API notes (live-probed wire behavior): [Ollama Cloud](docs/OLLAMA-CLOUD-API.md),
  [OpenCode](docs/OPENCODE-API.md),
  [OpenRouter](docs/OPENROUTER-API.md)

## Install

**macOS (Apple Silicon) and Windows (x86_64):** download the portable ZIP from
the [releases](https://github.com/chestso/nevermore/releases) page and extract it
anywhere. There is no installer and no MSYS2 or Homebrew. On macOS the ZIP
carries `Nevermore.app`; run it from a terminal:
`Nevermore.app/Contents/MacOS/nevermore`. On Windows, run `nevermore.exe`.
Each ZIP carries a `README-PORTABLE.txt` that says where the two files
nevermore writes live.

**GNU/Linux:** build from the source tarball on the
[releases](https://github.com/chestso/nevermore/releases) page (below).

## Build

From the source tarball, `configure` is already generated. From a git checkout,
run `./autogen.sh` first (it needs autoconf and automake).

```sh
./autogen.sh                         # git checkout only
mkdir -p build && cd build
# PKG_CONFIG_PATH: wherever nacre was installed (here, under ~/.local)
PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$HOME/.local/lib64/pkgconfig" \
    ../configure --prefix="$HOME/.local"
make -j$(nproc)
make check
make install
```

Dependencies:

- **[nacre](https://chest.so/nacre/)** (required): TUI runtime, text input, styles.
  A separate project, not vendored. Build and install it first; `configure`
  finds it through pkg-config.
- **TLS** (optional, per OS): Schannel on Windows, Secure Transport on macOS,
  mbedTLS (>= 2.28) or OpenSSL on Linux. `--with-tls=none` builds a
  plain-HTTP-only client, which is fine for a local Ollama daemon.
- **stb** (image transcoding): single-file headers fetched into
  `third_party/stb/` by the first `configure` of a git checkout (pinned commit,
  needs network, never committed); the source tarball already includes them. By
  Sean Barrett, public domain.

## Usage

```sh
nevermore                            # interactive chat
nevermore ask "explain this repo"    # one-shot
nevermore models                     # provider model catalog
nevermore -p opencode:go -m glm-5.3  # one run, ignoring the saved config
nevermore -i shot.png "what is wrong in this screenshot?"
```

`ask` and `models` are subcommands and must come **first**. A bare prompt is ask
mode: `nevermore "x"` equals `nevermore ask "x"`. A mode word anywhere else is a
usage error, not a prompt.

### API keys

Keys come from the environment (`OLLAMA_API_KEY`,
`OPENROUTER_API_KEY`, `OPENCODE_API_KEY`) or, when the variable is unset, from
`~/.authinfo` (override with `NEVERMORE_AUTHINFO`):

```text
machine ollama.com         login apikey password ...
machine openrouter.ai      login apikey password ...
machine opencode.ai        login apikey password ...
```

`ollama:local` (the default) needs no key and never reads one. Starting or
switching to a provider with no key says so up front, before the first turn.

### The chat screen

- The input row is always live. Text typed during a turn is kept for the next
  prompt; Enter does nothing until the turn ends. A drop or a paste only ever
  edits the prompt — never submits — and a clipboard image fetched while busy
  is armed for the next message (`+N img` in the status row).
- **Esc** cancels a clipboard fetch first, then the running round (a running
  tool included), and nothing else. **Ctrl+C** takes the same ladder; at an
  idle prompt with no fetch it clears the text, then quits.
- **Shift+Enter** inserts a newline on terminals with the kitty keyboard
  protocol; **Ctrl+J** works everywhere.
- The status row above the prompt shows `<used>/<limit> ↓<out> ⚡<pct>`, the
  reasoning effort, `+N img` when N images are armed for the next message, and
  `provider · model`. `used` is what the provider last reported, `limit` is the
  model's catalog window, `↓` is accumulated output tokens, `⚡` is the
  session's prompt-cache hit rate. Unknown values read `-`, never an estimate,
  and `↓` and `⚡` are absent until a round reports them. The spinner at the
  left shows what the turn is doing: a pulsing dot while the model streams,
  rotating stars while a tool runs.
- The app paints **foreground colors only**; the terminal keeps its own
  background.

#### `@` file mentions

Typing `@` at the start of a word opens a picker over the working directory:
`@src/` browses, `@src/cha` filters, Up/Down (or Tab/Shift-Tab) moves, Enter
picks and never submits, and Esc keeps the text exactly as typed. A directory
picks with a trailing `/` and stays open inside it; a path with spaces is
inserted as `@"my dir/a b.txt"`, and an open quote is a valid half-typed state.
`Tab` on an already-complete mention re-opens it on its own directory with the
current file selected — the "swap it for its neighbour" gesture. Any edit
inside a mention re-opens the picker filtered up to the cursor.

A mention that resolves is underlined; one that does not (`@property`, a path
that is not there) is just text. Punctuation typed right after a path is prose,
not part of it: `@a.c.` mentions `a.c`, and the space a pick adds after a file
is eaten by a following `. , ; : ! ? ) ] }`. Quote the path (`@"a.c."`) to keep
a name that really ends in punctuation. The line you send is verbatim — the
model also gets one short note naming the files and directories you pointed at,
and reads them with `read_file` if they matter. `mentions off` turns the whole
feature off.

Files dropped onto the terminal (dragged from a file manager) arrive as a
bracketed paste of shell-quoted paths; the whole payload is normalised into
`@path` mentions when every word is an existing absolute path (shell quotes,
backslash escapes and `file://` URLs are decoded, a directory gets its
trailing `/`, and anything else — prose, a missing file, more than 16 refs — is
left byte-for-byte as the terminal sent it). A dropped image-only list also
prints `note: /image <path> attaches it as a picture`: the hint is never an
automatic upload. In `!` shell mode a paste stays verbatim so the shell gets
its own quoting.

#### `!` shell mode

Typing `!` as the first character of an empty prompt turns the line into a real
command line: submitting it runs the text through your shell, in the session's
working directory, and streams the output into the transcript — colours,
progress meters and all. Esc or Ctrl+C stops it (a polite interrupt first, the
whole process group killed if the command ignores it). `exit N` is reported, and
`... N bytes omitted ...` when a burst outran the output buffer.

The `!` stays in the line, so history keeps it and Up/Down recalls the command
you typed. Only a keystroke arms the mode: a pasted `!foo` is still a chat line.
A command's output never reaches the model — it is your terminal, not the
conversation — and the switch is `shell_mode off`.

#### Slash commands

- `/model`, `/provider`: switch model or provider (the model picker filters, see
  below)
- `/config`, `/config <key>`, `/config set <key> <value>`, `/config reset [key|all]`:
  show every setting and where it came from; one key's detail card (what it
  does, accepted values, how to reset it); change or reset one
- `/routing [mode]`, `/tier [name]`, `/maxprice [prompt,completion]`: the
  provider's routing mode, service tier and price ceiling (OpenRouter today; no
  argument prints the value and the accepted spellings)
- `/preset cheap|fast|balanced`: both levers at once — `cheap` is `:floor` on the
  `flex` tier, `fast` `:nitro` on `priority`, `balanced` neither
- `/effort [level]`: how hard the model thinks (bare lists the current
  model's levels; `off` clears). The levels are per model, and changing the
  model resets the effort to the provider default; the status row shows the
  current level as `✦hi`-style shorthand, filled `✦` when `/effort` set
  it and hollow `✧` when it is the model's default
- `/context`: the exact token breakdown (last round, session totals, cache read
  rate)
- `/session`, `/session list`, `/session save [path]`, `/session load [path]`:
  inspect the session, write it as markdown, or replace the chat with a saved
  one
- `/image [<path>|paste|-<n>|list|save [n] [path]]`: attach a path or the
  clipboard's image, drop, list or save images
- `/ps`, `/kill <id>`: list or stop background jobs
- `/skills`: list discovered skills and any validation findings

The `/model` picker takes free text (id substring) plus `cap:vision`,
`cap:image`, `cap:tools`, `tag:NAME` and `ctx:>200k`-style tokens, all ANDed
(the old `@vision` spelling is refused with the fix, since `@` is the prompt's
file-mention sigil). Its badges are `ctx 👀 🖼 🔧` (window, vision, image
output, tools).

### What the model sees

The system prompt is assembled once per chat and then frozen, so it stays inside
the provider's prompt cache:

- the base prompt;
- an `<env>` block: working directory, git-repo flag, platform, date, and (in a
  git repo) the branch, `git status --short` (20 lines) and the last three
  commits, gathered asynchronously while you type;
- a `<project_context>` block from `AGENTS.md` files: the global
  `~/.config/AGENTS.md`, then each `AGENTS.md` from the repo root down to the
  working directory, nearest last, capped at 32 KiB;
- a `<skills>` menu (see Skills).

The whole session rides every request. nevermore never trims it to a guessed
token budget, so a context that is too large is the provider's error, reported
verbatim.

## Configuration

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
  next `offset` to continue from, or the 2 MiB fetch limit when the source
  body itself was capped
- `reasoning_echo`, `signature_echo` (default `all`): what reasoning data is
  sent back to the provider: `off`, `tools` or `all` (see below)
- `login_shell` (default off): let `exec_command` run a login shell that sources
  your profile; a call's own `login: false` always wins
- `mentions` (default on): the prompt's `@path` picker, the underline on a
  mention that resolves, and the note a submitted mention adds
- `shell_mode` (default on): typing `!` at the start of an empty prompt runs the
  line as a shell command (see `!` shell mode above); off makes `!` an ordinary
  character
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
  text marker; `off` keeps it on every request
- `credits_ttl` (default 300000 ms): how stale the credit balance may get before
  a background refresh fires — at a turn's end and on the idle tick alike;
  `off` disables both (`/credits` still fetches on demand); sub-second values
  are refused

Environment-only knobs: `NEVERMORE_CONFIG` and `NEVERMORE_SHADOW_CONFIG`
relocate the two files, `NEVERMORE_BASE_URL` overrides the endpoint for one run,
`NEVERMORE_APP_URL` changes the app URL OpenRouter attributes traffic to (an
absolute `http(s)` URL, else ignored), `OPENROUTER_PROMPT_CACHE=off|5m|1h` picks
the prompt-cache TTL OpenRouter's Anthropic models are asked for (`off` sends
no marker), and `NEVERMORE_DEBUG_WIRE=1` records every request body and stream
event verbatim under `$XDG_STATE_HOME/nevermore/wire/`.

### Routing, tier and price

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

### Reasoning echo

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

### Prompt cache and usage

OpenRouter and the OpenCode tiers report cache reads; the OpenCode
upstreams also report cache writes; Ollama reports cache reads, but never cache
writes and never a per-request cost. Where a fact is not reported the display
degrades instead of inventing it.

## Skills

A skill is a folder holding a `SKILL.md` (YAML frontmatter with `name` and
`description`, instructions in the body) in the open
[Agent Skills](https://agentskills.io) format.

```text
~/.agents/skills/<name>/SKILL.md           yours, every project
<dir>/.agents/skills/<name>/SKILL.md       the project's, from the repo root down to the cwd
```

A project skill overrides a user skill of the same name, and the nearest
directory wins within a project. `.claude/skills/` is not read; link it into
`~/.agents/skills/` if you want it.

Only each skill's name and description go into the prompt. When a task matches,
the model calls `load_skill` and gets the body as an ordinary tool result.
nevermore runs nothing on a skill's behalf: a script a skill mentions goes
through `run_command`. `/skills` lists what was found, where, and every
validation finding or refusal. With no skills, the menu and the `load_skill`
tool are absent.

## Images

**Attach:** `/image <path>` attaches an image to the next message (repeatable);
`-i <path>` does the same in ask mode. PNG, JPEG and GIF up to 8 MiB are
accepted. The file is read once at attach and frozen into the session, so later
rounds never re-read it. The store also keeps a private 0600 temp copy of the
frozen bytes for the chat's life and names it in the aged-out marker. On a
graphics terminal (kitty, iTerm2/WezTerm, sixel) the image shows right under
the attach line; elsewhere you get a one-line marker.

**Clipboard:** On a terminal that speaks the clipboard paste-event protocol
(kitty, Ghostty, portty), the terminal's own paste key attaches an image or
pastes files and text: the bytes come in-band through the terminal, so over
SSH it reads the clipboard of the machine you are sitting at. A terminal that
does not answer the capability probe, tmux, and `terminal_clipboard = off` keep
that key as an ordinary bracketed paste.

`Ctrl+V` or `Alt+V` reads the clipboard through the helper (plain
`Ctrl+Shift+V` stays the terminal's own paste action). Image data is attached
to the next message as `clipboard-<n>.png` (`n` is the image's chat-scoped
number, the `#n` `/image list` prints), exactly like `/image <path>` and armed
for the next submit — `/image paste` does the image-only half and says
`clipboard: no image` when there is none. With no image on the clipboard,
`Ctrl+V` / `Alt+V` paste the clipboard's text through the same path a terminal
paste takes (a copied file list lands as `@` mentions). Wayland needs
`wl-clipboard` (`wl-paste`) and X11 needs `xclip` (or `xsel` for text only);
`osascript`/`pbpaste` on macOS and `powershell` on Windows ship with the OS.
`clipboard_image_cmd` overrides the helper or disables the whole feature with
`off`. These commands read the clipboard of the machine nevermore runs on; over
SSH, use the terminal's paste key. A fetch never blocks a submit; Esc or Ctrl+C
cancels it first, before the running turn. Attach failures and empty clipboards
are transcript notices only — they never reach the session or the next
request.

**Age-out:** an image rides the request that introduced it and the next
`image_live - 1` requests. After that it becomes a short frozen text marker such
as `[image shot.png — PNG 800x600, 42.0 KiB — attached earlier, not repeated;
call read_file /tmp/nevermore-tmp-XXXXXX to see it again]`. Calling `read_file`
on that path attaches the picture again for that turn (the path is a private
temp copy of the frozen bytes, removed when the chat ends); tool-read images
keep their `call <tool> again` marker instead. The swap costs one re-bill of
the prompt tail and keeps the cache valid after it.

**Vision flag:** sending an image to a text-only model is only a warning, never
a refusal.

**Generated images:** image-output models (marked 🖼 in `/model`) return a
picture that renders like an attachment and is captioned `image #N`. Save one
with `/image save [n] [path]` (default `nevermore-image-<n>.<ext>` in the cwd).
Ask mode saves it automatically and keeps stdout clean. The model cannot save
images itself.

## The session

```text
/session              # shape: messages by role, size, images
/session list         # every message, numbered
/session save [path]  # markdown, default nevermore-session.md
/session load [path]  # replace the chat with a saved one
```

Message 0 is the assembled system prompt. The saved file is markdown (prose as
written, system prompt and tool results in fenced blocks) with a `<!-- meta -->`
line per message carrying exact body byte counts. Images are not written; use
`/image save`.

`/session load` swaps the whole chat for a saved one: the transcript starts over
with the load itself recorded (the loaded conversation is never replayed as
rows), the next request carries every loaded message, and a file that declares
images — or any file that is not a session — is refused with the reason, leaving
the live chat untouched. It is refused while a turn or a shell command runs.

## Long-running commands

- `run_command`: one short, non-interactive command, one result. Its output
  opens with `Process exited with code N`.
- `exec_command`: anything long-lived or interactive (dev server, REPL, `ssh`,
  test watcher). It returns the exit status, or a job id once its yield window
  (capped at 30 s) closes. `shell` and `login` arguments choose the interpreter
  and whether to source your profile (`login_shell` gates the latter).
- Both command tools take `workdir` for the directory the command runs in
  (default: the agent's working directory); a directory that cannot be entered
  is refused before any command runs.
- The model drives a job with `write_stdin` (feed input, read new output; an
  empty poll waits up to 5 minutes) and `kill_job`. Job output is buffered for
  the model and never streamed into the transcript.
- You watch the same jobs with `/ps` and stop one with `/kill <id>` (the shell
  and its descendants).
- At most 29 jobs run at once, and they die with nevermore.

## Smoke testing without a provider

The test suite never uses the network. For a manual pass, use the fake provider
and wire replay in `tools/`; the recipes are in
[CONTRIBUTING.md](CONTRIBUTING.md#manual-smoke-without-a-provider).

## License

MIT, see COPYING.
