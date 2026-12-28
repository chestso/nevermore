# Contributing to nevermore

nevermore is plain C with no framework but
[nacre](https://chest.so/nacre/) for the terminal. Keep changes small, tested
and formatted.

- Building and installing: [README.md](README.md#build).
- Using nevermore: [docs/USAGE.md](docs/USAGE.md),
  [docs/CONFIGURATION.md](docs/CONFIGURATION.md),
  [docs/SKILLS.md](docs/SKILLS.md), [docs/IMAGES.md](docs/IMAGES.md).
- Why the code is shaped this way: [ARCHITECTURE.md](ARCHITECTURE.md).
- The wire behavior a provider document describes: `docs/*-API.md`.

## The gate

Nothing lands without these:

1. `make check` is green. The suite uses canned loopback servers only; **no
   test ever hits a real API.**
2. `make format` leaves nothing behind you did not intend. Re-run `check` if it
   touched a file.
3. `make distcheck`, for a phase-closing push or a release.

Commits are `scope: lowercase summary`, one behavior each.

## What a change owes

- **Tests with the code,** not after it. A fix lands with the test that fails
  without it.
- **No dead code,** including code only a test references: a test hook is not a
  consumer. Pre-alpha means deleting is free.
- **No warnings.** Fix the smell at its root; accept the noise (an OS-native
  deprecation notice, a real false positive) without pragmas or reshaped
  helpers. Nothing passes `-Werror`.
- **Names.** A file is the module word, unprefixed (`conf.h`, `proc_w32.c`), and
  the Windows token is `w32`, never `win` (ARCHITECTURE.md, Naming).
- **Milliseconds, everywhere.** A time-valued key is a positive decimal in ms,
  its env spelling ends in `_MS`, and `off` disables where a key takes it;
  `docs/CONFIGURATION.md` owns the set.
- **Columns are DISPLAY columns, never bytes.** Pad through `columns.h`, clip
  with `tui_text_fit`: a printf field width counts bytes, so `%-16s` on a cell
  carrying `·` shifts every row that has a tag.
- **Never name a file that does not ship.** A commit message, doc or comment
  pointing at an untracked path dangles for every other checkout. Describe what
  the commit does to the tree, not the state of a working copy: no "the file
  was missing from git" or "the local exclude hid it". Check before committing:

  ```sh
  git status --ignored --porcelain   # everything a reference could name
  git grep -n "docs/"                # references in code and documents
  ```

- **Keep machine-local agent tooling out of the repository.** The `AGENTS.md`
  _format_ is nevermore's product and appears throughout the docs and code on
  purpose; a checkout's local agent configuration is not. No `CLAUDE.md`,
  `.claude/`, `.crush/`, `crush.json`, `.crushignore`, `opencode.jsonc`,
  `.cursor*`, `.aider*`, `.cline*`, `.windsurf*`, `.copilot*`, `.mcp*`,
  `memory-bank/` in the tree, `.gitignore` or history — they belong in the
  machine-local `.git/info/exclude`. When one turns up, remove it from both the
  tree and the log.
- **`TODO.md` holds open work only.** A landed item leaves it: its durable half
  moves to the owning document (`CONTRIBUTING.md`, `ARCHITECTURE.md`,
  `docs/`), and the rest belongs to git history. Gate numbers, push statuses
  and per-commit narratives are diary, not items.
- **Docs move with behavior.** A changed key, protocol or rule updates the
  document that owns it — `README.md`, `ARCHITECTURE.md`, `docs/*-API.md` or the
  user guide under `docs/` — in the same commit.

## Writing a test

`tests/test_helpers.h` owns the harness macros: `ASSERT__` uses a bare `return;`,
so it works only in void functions (check setup in `main` with plain `if`), and
exit code 77 marks a missing prerequisite (skip). A new `tests/test_*.c` joins
the suite through `tests/Makefile.am` alone.

The suite is deterministic by construction, and the three rules that make it so:

- **Canned servers only.** Loopback, one scripted round per request, never a real
  API. `tests/net_server.[ch]` is the pump every wire test shares: nonblocking
  accept, drain, flush, serviced by the same poll that waits on the client's fd.
  A `usleep` or a worker thread is how a suite grows hangs and platform flakes;
  a case that cannot be written as a pump is dropped.
- **A server that serves one request and closes says `Connection: close`.** Under
  a keep-alive pool a reply without the header invites reuse, and the next
  exchange races the server's FIN. Send canned replies through `test_send_reply`;
  the dialing binaries pin keepalive off through `test_keepalive_pin.h`.
- **A test moves the clock; it never sleeps a deadline out.** `tests/fake_clock.c`
  virtualizes `src/clock.c`, so a turn advances by the cadence nacre reports.
  Real time is for a child's own I/O and for a paced server (a round's
  `chunk_events`), never a guessed sleep.

Two platform shapes that are rules rather than habits: listen with backlog 8
through `test_bind_loopback` (macOS/BSD silently drop a second SYN, Windows
refuses it), and take a connection BEFORE writing to it (`nm_ts_wait` with no
client fd) — a send into a not-yet-accepted socket is a race the kernel happens
to buffer on Linux. Pin everything the machine could vary (cwd, skills dir,
catalog, `COLORTERM`), or the capture is not reproducible. The per-PID scratch
dir `test_scratch_dir()` hands out is wiped and recreated once per process; a
fixed path is not, so remove a fixture there before writing it.

**An assertion's subject is a decision nevermore owns.** Ask "whose bug is
it?" of a failing one: if the answer can only be "nacre", the test belongs in
nacre. What the app declares is asserted where it is declared — the owned
transcript record (`src/transcript.h`) for what the app said, the row log
(`src/markdown_render.h`) for what the renderer asked nacre to draw, and the
components' models (`TuiStatusLine.pieces`, the popup's items and filtered
view, the textinput's text and rows) for the frame's chrome. Never re-derive
nacre's layout in a test, and never scan the frame for a fact a model already
holds.

The one exception is the **interlock thread** in `tests/test_chat_app.c`: a
handful of raw committed-byte assertions (a needle plus the commit pass's row
signature) kept on purpose, because no model assertion can prove nacre still
commits our rows. There is no screen model anywhere — that would be VT
emulation — and the thread's sites are named in its section comment. A new raw
byte assertion needs a reason of that kind, not convenience.

## Make targets

- `make check`: the full suite (canned loopback servers), its tests run
  CONCURRENTLY — one per online CPU (`tests/jobs.mk`). `make check
  NM_TEST_JOBS=1` is the serial run, for a stack trace or a `gdb`; `make -jN
  check` is honored as it stands.
- `make format` / `make format-check`: clang-format, shfmt, black, dprint, plus
  the markdown code-span check. From a build dir, `make -C build format`.
- `make catalogs`: regenerate `src/catalog_data.h` (`make catalogs-check`
  compares). A release-time step, since the shipped binary must not depend on a
  third-party document; commit the result.
- `make bear`: `compile_commands.json` for clangd.
- `make regen-icon`: re-render `icons/nevermore.ico` from the SVG; commit it.
- `make dist` / `make distcheck`: the Linux artifact and its self-test.
- `make dist-portable`: the self-contained Linux, macOS or Windows bundle, from
  a build dir configured `--enable-release --enable-bundle` against a
  **release** nacre (a sanitized binary is not a shippable bundle).
  `--enable-bundle` links nacre (and mbedTLS on Linux) from static archives.
  On Linux the bundle is fully static (musl), so the build host's glibc sets no
  floor: build mbedTLS, nacre and nevermore with
  `CC="$PWD/scripts/zig-musl-cc.sh"` (Zig ships the musl libc) and configure
  `--host="$(uname -m)-linux-musl"`; `scripts/build-bundle-deps.sh --prefix
  DIR` builds the pinned mbedTLS archive into DIR. The archive lands in the
  source root. `DIST_TARGET=windows` packs the wine cross tree.

`make -j` does not rebuild test binaries: use `make -C build/tests test_x` or
`make check`.

**Where the time goes.** `NM_TEST_TIMING=1 ./test_x` (from `build/tests`) prints
one `TIME <ms> <case>` line per case, the census that answers "which test is
slow" at a millisecond; `build/tests/test-progress.log` (the watchdog) times
whole tests at one second, and its START/END pairs interleave when the tests
run concurrently.

## Dependencies

- **[nacre](https://chest.so/nacre/)** is separate and not vendored: build and
  install it first, and re-run its `make install` after any nacre edit or
  nevermore links yesterday's symbols. The dev suite runs against an ASan nacre
  and CI against a release one (its `assert()`s compiled out), so install the
  one you mean. `configure.ac` carries the version floor and all three workflow
  files carry the same nacre ref: bump the floor and the refs together, and push
  nacre before nevermore.
- **stb** is fetched into `third_party/stb/` by the first `configure` (pinned in
  `scripts/fetch-stb.sh`, never committed): a fresh checkout needs network.
- **TLS**: mbedTLS >= 2.28 or OpenSSL on Linux, Schannel on Windows, Secure
  Transport on macOS; `--with-tls=none` builds a plain-HTTP client.

## Pre-flight before pushing

CI runs `linux.yml`, `macos.yml` and `windows.yml`, and a round trip costs
minutes, so catch failures locally:

- **Linux** is the dev box: `make check`, plus a build from scratch after
  touching `configure` or `Makefile.am`. The static bundle needs `zig`.
- **macOS:** `scripts/zig-macos-check.sh` compiles the app and every test
  program for aarch64 (compile-only: a real link needs an SDK).
- **Windows:** `scripts/w32-wine-check.sh` cross-builds for Windows and runs the
  suite under wine; `--no-zip` skips the bundle half.

Run the scripts from the repo root (0 results from a build dir) and read the
logs once: `build-w32/{configure,build,check}.log` with `build-w32/tests/*.log`,
and `build-macos-zig/{configure,src-build,tests-build}.log`. Both trees are
wiped per run and the harness owns the roster: neither script names a source, a
test or a backend, so anything new reaches both through `Makefile.am` alone.

When CI is red anyway, every workflow uploads its test logs on failure
(`test-suite.log` has the assertion detail the console omits):
`gh run view <id> --log-failed`, or
`gh api repos/chestso/nevermore/actions/artifacts/<id>/zip`.

## Releasing

A pushed `v*` tag is the whole trigger: `release.yml` (the only workflow with a
`tags:` trigger) calls the three platform workflows and publishes the Linux,
macOS and Windows bundles, the source tarball and `SHA256SUMS`, checking that
every artifact is stamped with the tag's own version
(`scripts/ci-check-release-artifacts.sh`). The Linux bundle is built with
zig cc for musl (`scripts/zig-musl-cc.sh`) and linked statically, so the
runner's glibc sets no floor; CI also runs it inside Alpine to prove it needs
no glibc. Each platform workflow verifies its built bundle with
`scripts/ci-verify-{linux,macos,windows}-bundle.sh` and tests its installer
with `scripts/ci-test-install.{sh,ps1}`.

The installers (`scripts/install.sh`, `scripts/install.ps1`) are served at
`https://chest.so/nevermore/install.{sh,ps1}` by the chest.so site's worker,
which proxies them from this repository's `master` branch. Each platform
workflow tests its installer against the bundle it built with a `file://`
download base (`scripts/ci-test-install.{sh,ps1}`).

- Push master, see it green, THEN tag: a red required job skips the release.
- Notes go on afterwards with `gh release edit <tag> -R chestso/nevermore
  --notes-file notes.md`, one line per paragraph and per bullet (a release body
  renders newlines as hard breaks).
- The Windows portable bundle is packed from the wine cross tree
  (`make -C build-rel dist-portable DIST_TARGET=windows`); after unzipping it,
  `wine nevermore-*/nevermore.exe --version` proves self-containment.
- Codeberg mirrors master and tags but has no CI and no release automation: a
  tag there never releases.

## Manual smoke without a provider

The suite never needs a network; a manual or visual pass does.

- **Fake SSE server:** `tools/fake-ollama/fake_ollama.py` with `-p ollama:local`
  (its README has the tmux recipe; `--scenario table-fence` and `--both` cover
  the two shapes).
- **`tools/wire-replay`** replays a recorded dump byte-exact. It matches on
  method + path + exact body, so a dump only matches the revision and session
  that produced it; a mismatch is a 503 plus a byte-offset diff.
- **Image tiers** go through portty's script system (`-S FILE`); escape payloads
  are `\xNN` per byte, and the parser has no `\"` case. portty's `sendln` is
  CRLF and the wrong driver for a raw-mode TUI: use `send` plus a lone `\r`, or
  tmux `send-keys "text" Enter`.
- **Let the app settle first** (~2 s before the first keystroke): the
  terminal-profile round trip is still in flight, so the attach declines. That
  is not a bug.

**The standing matrix,** to re-run by hand after any transcript-region change —
bytes through tmux `capture-pane -e`, pixels through portty's `screendump`:
reasoning/table/fence rendering and the one-line-kind boundaries; a resize
mid-stream and Ctrl+C mid-stream then resubmit; a `/provider` switch, the
history round trip, 40-column wrap; the spinner in all three color tiers; the
connect walk against a black-holed address; an image attach and the sixel tier;
live turns through openrouter and `opencode:go`.

### Wine smoke (optional — avoiding a boot into Windows)

The manual proof that the Windows PE boots and runs `!` commands, on any box
with a mingw cross toolchain and wine, without Windows hardware. It is never
CI and never a gate: anybody who downloads the tarball with a wine setup can
run it, which is the whole point.

1. Cross-build from the commit being proven — `scripts/w32-wine-check.sh
   --no-zip` leaves `build-w32/src/nevermore.exe` behind. The pre-flights wipe
   their trees per run, so never drive somebody else's leftover.
2. Drive it on a real unix PTY — tmux is enough — with the fidelity pins:
   - `WINEPATH` at the MinGW runtime dir (wherever
     `x86_64-w64-mingw32-gcc -print-sysroot` puts `libwinpthread-1.dll`, or
     the loader refuses with wine exit 53); `WINEDEBUG=-all`; `COLORTERM`
     pinned; and **SHELL deliberately unset** — the shell-request path honours
     `$SHELL` even on Windows, so the dev box's shell would change what runs,
     while unset reaches the cmd.exe default a Windows user gets.
   - Boot may print connect-walk notices while the default catalog endpoint is
     probed; that is noise, not failure.
3. In the pane: once the banner lands, type `!ver` + Enter, and expect
   `Microsoft Windows` on its own row — the echoed input (`!ver`) cannot
   contain the string contiguously, so the row can only come from the child's
   bytes. `/quit` leaves; the pane closing is the exit signal.

What the capture rules mean: every byte from a PE under wine-on-unix-PTY rides
a console bridge that rewrites all of them — glyphs double-encoded whatever
the console code page says (the fd/stdio delivery path ignores it), LF→CRLF,
cursor moves suppressed or recomputed, escape prefixes dropped, stray
characters on busy frames. Native controls through the same path are
byte-exact; the mangling sits below every write API. So assert ASCII
single-token NEEDLES (spaces are not safe) or grid semantics — never a full
SGR sequence with its ESC, never exact paint chunks, never spacing. POSIX
children inherit the pty as STDERR, so a command's error text can land
outside the app's transcript: do not assert stderr's presence or absence. Not
covered here: the Esc interrupt ladder (the polite interrupt IS the Job
Object kill under wine, so the grace deadline is moot there) and anything a
real console answers differently — hardware remains the only judge.

### A real Windows box (native MSYS2/UCRT64, Schannel)

Wine is not a Windows: where one is at hand, these run on the real thing and
outrank the wine smoke above.

- **The suite** builds and runs natively (`make check`), and the e2e
  scenarios under `tests/e2e_portty` run through coffer's ConPTY backend when
  `coffer` and `python3` are on `PATH` — including the `!` shell run.
- **Real Schannel:** `NM_LIVE_TLS=1 build/tests/test_tls.exe -v` runs two live
  legs against a public endpoint: the tests' synchronous pump over the step
  seam and one driven through `nm_connect_async` with the fd armed by
  `WSAEventSelect`, the TUI's own shape
  (a held association owns the socket's mode, so this is the composition the
  step machine runs in on Windows). The full path adds a turn through the TUI
  under coffer with a throwaway `NEVERMORE_AUTHINFO` holding the one provider
  line — never the real file, and never in a committed capture.
- **The dot breathes through a stalled handshake:** a raw TCP stub that accepts
  and never answers, `NEVERMORE_BASE_URL=https://127.0.0.1:<port>/v1`, a short
  `NEVERMORE_HANDSHAKE_TIMEOUT_MS`, and an ad-hoc coffer script that renders
  across the stall. `render` shows only glyphs (the dot is `●` throughout);
  the pulse is colour, so read the `-o` raw capture for the `38;2;r;g;b` runs
  before each `●` — a smooth ramp up and down for the budget's length is the
  property, and the turn must then fail with the handshake's timeout reason.
- **A send into a closed peer does not park on real Winsock** (it did under
  wine 11.20). Loopback takes the whole megabyte before the peer's reset is
  visible to `send()`, so the send reports done and the exchange ends at the
  response head with the peer-closed error; `test_transport_survives_a_closed_peer`
  drives the step seam synchronously and pins that it ENDS with an error,
  inline (no `fork`, no SIGPIPE to survive).
- **SSPI resources are pinned as a balance, not a measurement.** A skipped
  `FreeCredentialsHandle`/`DeleteSecurityContext` leaves HeapWalk and
  private-bytes totals inside their noise, so a heap probe would pass over a
  leak. `test_tls` interposes the five SSPI calls with `-Wl,--wrap`
  (`tests/Makefile.am`, Schannel build only) and requires the live counts back
  at zero after hundreds of cancelled handshakes. Two traps: `FreeCredentialsHandle`
  and `DeleteSecurityContext` are `dllimport` in the MinGW headers, so their
  wrap targets the import slot (`--wrap=__imp_…`, a function-pointer variable
  named `__wrap___imp_…`); and the token still outstanding at close (a send
  that would block with the token unsent) cannot be forced over loopback, so
  that path is held by audit: one ownership slot, freed by the handshake's send
  state once the last byte is out, or by `schannel_close`.
