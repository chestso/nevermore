# e2e_portty — the built binary through a real PTY (Phase 7)

`make check` runs every other suite by linking the sources directly: no
test ever execs `src/nevermore`. This directory closes that gap. It
drives the **built binary** through coffer's `coffer` CLI (a headless
PTY inspector: spawn a child on a PTY, pipe its output through coffer's
VT engine, assert on the rendered grid) with `tools/fake-ollama` as the
canned provider — startup, a turn end to end, the transcript's bytes,
a `!` shell run, a dropped file list, terminal clipboard paste events,
and a clean exit, all through a real terminal.

The scenarios live in `*.script` (the coffer CLI's script vocabulary);
`e2e-driver.sh` is the shared driver; each scenario gets a one-line
wrapper that is the automake `TESTS` entry.

## Running one

```sh
NM_E2E_NEVERMORE=$PWD/build/src/nevermore \
NM_E2E_TOOLS=$PWD/tools \
    tests/e2e_portty/e2e_turn.sh
```

Under `make check` the Makefile exports both variables
(`NM_E2E_NEVERMORE` = `$(abs_top_builddir)/src/nevermore`, never
`PATH`), so the same driver covers the release build, `build-asan`
(the ASan binary is what gets driven there), and `distcheck`.

The same rig is the debugging tool: `NM_E2E_NEVERMORE` points at any build (the
ASan tree included), an ad-hoc `*.script` beside the driver replays any gesture
you can type, and a failing run prints the raw PTY capture's tail with escapes
visible — the first thing worth seeing when the grid lies.

## What the driver does

1. **Preconditions** (each failing one exits 77, the automake SKIP —
   see below): `python3`, `coffer` on `PATH`, the built binary, and
   `coffer --help-spec` naming every command the scenario uses.
2. **A hermetic sandbox**: `mktemp -d /tmp/nm-e2e.XXXXXX`
   becomes `HOME`, `XDG_CONFIG_HOME` and `XDG_STATE_HOME`;
   `NEVERMORE_AUTHINFO=/dev/null`. The root is pinned to `/tmp`, NOT
   `$TMPDIR`: macOS's per-user TMPDIR is ~80 columns long, and a
   `@SANDBOX@` needle that wraps across rows of the 90-column grid
   cannot match (on an MSYS/MINGW host the app sees the Windows
   spelling, six characters longer, so the sandbox leaf stays short).
   The user's config, history and keys are never touched. An optional
   `<scenario>.setup.sh` builds the scenario's fixtures inside it, and
   `@SANDBOX@` in the script is replaced by the sandbox path the APP
   sees — `/tmp/...` on POSIX, `cygpath -m`'s `C:/...` spelling on
   MSYS/MINGW (a drop scenario needs absolute paths that exist on this
   run). `@Q@` and `@APOS@` carry the host's portty word quoting: its
   quote character and its in-word apostrophe spelling.
3. **The canned provider** on an _ephemeral_ port
   (`fake_ollama.py --host 127.0.0.1 --port 0`, whose startup line
   reports the real port), with `NEVERMORE_BASE_URL` pointing at the IP
   literal — no `localhost` resolution order to get wrong, and no
   collision with a real ollama on 11434. The port is polled for
   readiness before the app starts.
4. **The scenario**: `coffer -r 28 -c 90 -w 0 -f <scenario>.script
   -o <raw> -- <binary> -p ollama:local -m fake:1b`. `-w 0` because the
   scenario's first `wait-for` is the startup gate. Arguments after the
   canned scenario name go to coffer before `--` (with `@SANDBOX@`
   expanded too), which is how `clip_term` supplies `--clipboard`.
5. **One wire-level pin**: the raw PTY capture must contain the focused
   prompt's pink (`38;2;255;121;198`). Everything else asserts on
   coffer's parse of the grid; this one proves the transcript's _bytes_
   end to end.

## The skip matrix (exit 77)

`make check` must never go red because a tool is missing from the box
or the runner. The driver skips, naming the reason, when:

| Missing                           | Message                                                  |
| --------------------------------- | -------------------------------------------------------- |
| `python3`                         | `python3 not found (fake-ollama is the canned provider)` |
| `coffer` on `PATH`                | `coffer not installed (coffer's PTY inspector CLI)`      |
| `--help-spec` lacks a command     | `coffer has no 'wait-for' command (rebuild coffer)`      |
| `--help-spec` lacks `paste-event` | `coffer has no 'paste-event' command (rebuild coffer)`   |
| the built binary                  | `nevermore binary not built at <path> (run make)`        |

The inspector is a coffer tool, not a nevermore one: `linux.yml` and
`macos.yml` check out and build a pinned coffer, so the e2e runs there.
A Windows build of coffer is driven through its ConPTY backend when it
is on `PATH`; MSYS2 CI has none, and a cross tree cannot drive a PE
anyway, so the e2e reports SKIP (77) there. That is the intended state,
not a gap. `COFFER_BIN` overrides which `coffer` the driver execs
(default: `coffer` from `PATH`).

## Writing a scenario

Scope first: this set is BASIC SMOKE plus the debugging rig, deliberately
not everything. A scenario earns its place only by proving what no unit test
can — the BUILT binary's bytes through a real terminal (a turn end to end, a
`!` run, a dropped file list arriving as `@path` mentions, an OSC 5522 paste
event attaching an image and pasting text). Everything else stays where the
unit tests own it: grid and reflow facts are nacre's, and the colour tiers,
the tool-round phases, the web-search semantics and the codec bytes are
nevermore's own pins. Four scenarios ship; no fifth is owed unless that
built-binary-through-a-terminal question appears again.

Add `<name>.script` (the CLI's vocabulary: `wait-for`, `send`,
`raw`, `assert-contains`, `assert-not-contains`, `await-exit`,
`assert-exit`, `resize`, `render`), a one-line wrapper
`e2e_<name>.sh`, an optional `<name>.setup.sh` that takes the sandbox
directory and builds fixtures (its script can name it as `@SANDBOX@`), then
the `TESTS` entry and its `EXTRA_DIST` entries in `tests/Makefile.am`.
A `wait-for` needle must fit on ONE row of the 90-column grid — the
short sandbox root is what keeps a substituted `@SANDBOX@` path from
wrapping — because a needle spanning a soft wrap never matches.
A scenario that sends dropped-path words spells them with `@Q@` (the
host's quote character) and `@APOS@` (its escaped in-word apostrophe) so
the same script feeds POSIX and Windows portty's quoting.

Two rules that come from the app, not from the inspector:

- **Every wait is a `wait-for` with an explicit budget**, bounded by the
  real clock. The budgets' SUM must stay under the watchdog's
  `NM_TEST_TIMEOUT` (60 s) — the driver is wrapped by
  `scripts/test-watchdog.sh` like any test binary. A `wait` is the rare
  exception, and states what it waits out and how long the bound is
  (`clip_term.script`: twice the terminal probe's 250 ms deadline;
  `turn.script`: the pace tick between the last delta and `[DONE]`).
  Seconds take decimals — a blind whole-second `wait` is what made the
  four scenarios 17 s of sleeping.
- **Enter is a silent no-op while a turn is in flight** (`chat_app`'s
  type-ahead rule: the typed text stays in the input, nothing is
  submitted). A `wait-for` on the last visible delta therefore does NOT
  prove the turn is over — the stream's `[DONE]` can still be in
  flight. Type the command first, let the stream settle, then Enter,
  and send a second Enter as a cheap no-op retry (`turn.script` is the
  worked example). Where nothing is ever in flight (the drop and paste
  scenarios submit no turn) Enter follows the command at once: the keys
  arrive in order, and the app acts on them in order.

## Files

| File                 | Purpose                                             |
| -------------------- | --------------------------------------------------- |
| `e2e-driver.sh`      | the shared driver (not a `TESTS` entry itself)      |
| `e2e_turn.sh`        | scenario 1's `TESTS` entry                          |
| `turn.script`        | scenario 1: boot, one `table-fence` turn, quit      |
| `e2e_shell.sh`       | scenario 2's `TESTS` entry                          |
| `shell.script`       | scenario 2: boot, one `!` shell run, quit           |
| `e2e_drop.sh`        | scenario 3's `TESTS` entry                          |
| `drop.script`        | scenario 3: dropped paths become mentions, quit     |
| `drop.setup.sh`      | scenario 3's fixture tree (`@SANDBOX@/dropfx`)      |
| `e2e_clip_term.sh`   | scenario 4's `TESTS` entry                          |
| `clip_term.script`   | scenario 4: paste event attaches image, pastes text |
| `clip_term.setup.sh` | scenario 4's fixtures (`@SANDBOX@/clip.{png,txt}`)  |
