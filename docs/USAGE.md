# Using nevermore

## Command line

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

## API keys

Keys come from the environment (`OLLAMA_API_KEY`, `OPENROUTER_API_KEY`,
`OPENCODE_API_KEY`) or, when the variable is unset, from `~/.authinfo` (override
with `NEVERMORE_AUTHINFO`):

```text
machine ollama.com         login apikey password ...
machine openrouter.ai      login apikey password ...
machine opencode.ai        login apikey password ...
```

`ollama:local` (the default) needs no key and never reads one. Starting or
switching to a provider with no key says so up front, before the first turn.

## The chat screen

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

### `@` file mentions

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

### `!` shell mode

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

### Slash commands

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

The configuration keys behind these commands are in
[Configuration](CONFIGURATION.md).

## What the model sees

The system prompt is assembled once per chat and then frozen, so it stays inside
the provider's prompt cache:

- the base prompt;
- an `<env>` block: working directory, git-repo flag, platform, date, and (in a
  git repo) the branch, `git status --short` (20 lines) and the last three
  commits, gathered asynchronously while you type;
- a `<project_context>` block from `AGENTS.md` files: the global
  `~/.config/AGENTS.md`, then each `AGENTS.md` from the repo root down to the
  working directory, nearest last, capped at 32 KiB;
- a `<skills>` menu (see [Skills](SKILLS.md)).

The whole session rides every request. nevermore never trims it to a guessed
token budget, so a context that is too large is the provider's error, reported
verbatim.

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
