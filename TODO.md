# TODO

Open work for nevermore. Each entry states the problem and its value, not
a design — every item will need some research before it is built.
Prioritisation is decided outside this file.

- **Windows: a full send window stalls the UI.** `schannel_write`
  (`src/tls_schannel.c`) waits inside one `write()` for up to 30 s when the
  send window fills, blocking the event loop instead of reporting
  would-block as the other TLS backends do.
  Value: removes a Windows freeze on large or streaming requests.
- **Windows: verify one frame per dispatched batch under ConPTY.**
  The loop paints once per dispatched batch; a Windows capture has not
  confirmed that co-arriving events (a key that opens a picker plus data
  arriving, the rebind drain) present once rather than twice.
  Value: confident frame pacing on the platform where every paint is
  presented; needs a Windows box.
- **Windows TLS token ownership.** An outstanding handshake token at
  close (a send that would block or failed with the token unsent) cannot
  be forced over loopback; the one ownership slot in `tls_schannel.c` is
  argued, not tested.
  Value: closes a Windows TLS lifetime risk the suite cannot reach;
  needs a real Windows box.
- **Windows CI runtime.** The Windows job rebuilds nacre every run
  (deliberate: a cached install can predate the pin); the open question
  is the job's runtime.
  Value: faster CI without risking a stale dependency.
- **Mentions: a workdir-wide find index.** Mentions list one directory at
  a time; there is no index over the whole tree, so reaching a file means
  typing its path or stepping through directories.
  Value: jump to any project file from `@`.
- **Mentions: bare-path completion for commands.** `/image` and
  `/session save` take file paths but do not complete them the way
  mentions do.
  Value: fewer typo'd paths.
- **Mentions: attach image files.** An image file offered by a mention
  should be attachable as an image, not just named in the text.
  Value: one-step image attach from the prompt.
- **Credits: the pace colour.** The credit cells carry a pressure colour;
  colouring the burn pace is the remaining piece of the credits display.
  Value: fast burn is visible before the balance looks low.
- **macOS: two intermittent test failures.**
  `test_fetch_deadline_does_not_fail_buffered_reply` (`tests/test_keepalive.c`)
  and `test_kill_job_stops_and_reports` (`tests/test_tools.c`) fail
  sporadically on macOS. Failure dumps are in place to name the cause on
  the next occurrence.
  Value: green CI without reruns; fix the named cause when it recurs.
- **Test scratch roots outlive their runs.** Several test binaries create
  per-PID temp roots and never wipe them (`test_tools`'s
  `nm-test-tools-<pid>`, `test_config`, `test_skills`, `test_context`,
  `test_agent`'s project/env roots, and the authinfo and wire-recorder
  files); the shared helper already wipes at create.
  Value: no cross-run litter or interference; act when one causes a
  flake.
- **One async vocabulary.** `shell_ui`, `clip_ui` and `clip_term` keep
  their own ready/deadline/tick hooks and reap-poll timers, and
  `chat_app` translates them for the event loop.
  Value: less glue and one set of timer ideas for future async sources.
- **Tool-worker spawn retry.** Transient EAGAIN under process pressure
  (low NPROC ceiling, build storms) collapses a round and reddens test
  families; a bounded retry would smooth it.
  Value: suite and app resilience under transient process exhaustion;
  only if seen again, and it changes main-loop behaviour.
- **TLS: www.aozora.gr.jp refuses the handshake.** A live `web_fetch`
  fails before any HTTP exchange with the peer closing the connection
  (backend, TLS version/ciphers or SNI unknown).
  Value: reach for one real site; triage if others show it.
- **TLS: certificate failure reasons on Windows/macOS.** Linux names
  expired, hostname-mismatch and untrusted certificates; Schannel and
  Secure Transport keep generic wording.
  Value: actionable errors on the other two platforms.
- **Images on a sixel-only terminal.** The device-pixel contract is
  verified on portty's kitty lane; the same HiDPI fixture has not been
  checked on a sixel-only device-pixel terminal (foot).
  Value: confidence in sixel rendering at device pixels.
- **Images: read them (pixel tier).** nevermore emits sixel but cannot
  decode it, and terminals without graphics still see a marker;
  halfblocks are the zero-capability floor. Also nacre's commit payload
  cap and `view()` sink hardening.
  Value: images visible on more terminals.
- **Images: fetch remote URLs (fetch tier).** A model's image URL is a
  notice today, never a fetch.
  Value: a model can point at a web image and have it shown.
- **Sessions: persist the transcript.** A chat is gone when nevermore
  exits unless `/session save` kept it, and loading one starts a new
  transcript; input history persists, the conversation does not.
  Value: resuming a chat after a restart.
- **Skills: three follow-ups.** An enum-constrained `name` for
  `load_skill`, an explicit `/skill <name>`, and bundled resources in the
  load result.
  Value: fewer wrong skill names and self-serve discovery.
- **web_fetch: Brotli/zstd bodies.** Only gzip and deflate are
  advertised; brotli is a large decoder subsystem.
  Value: only if a real site answers brotli-only.
- **web_fetch: converter cleanliness.** Leftover site chrome on Wikipedia
  (skip link, stray `Hidden categories:` label, `[edit]` links, a bare
  `Search` button); JS-rendered pages convert to almost nothing (GitLab);
  a "may need JavaScript" note might help.
  Value: cleaner text and clearer failures; strip only with generic
  rules that spare real content.
- **web_fetch: link-heavy output.** Link hrefs are 34–58% of converted
  bytes on link-heavy pages; compact same-host links would save 9–28%,
  but relative links break the absolute-URL contract.
  Value: more page per fetch budget; only as an opt-in mode if needed.
- **web_fetch: content scoping and titles.** `<main>`/`<article>`
  extraction saved little on sampled pages, and most content pages
  already lead with a matching `<h1>`.
  Value: low; revisit only with an evidence page.
- **web_fetch: Shift_JIS preferred code points.** The table is CP932, so
  NEC/IBM PUA rows decode differently from WHATWG's preferred mappings.
  Value: small correctness fix for Shift_JIS pages.
- **web_fetch: pages past the 2 MiB cap.** The body cap shows the first
  window and never resumes the tail (no Range on compressed bodies).
  Value: rarely needed; a stream-fed converter would fix it.
- **web_fetch: IDNA mapping.** Hosts are punycode only — no UTS#46, NFC
  normalization, non-ASCII case folding or bidi rules.
  Value: only if a real page needs a browser-normalized host.
- **Automatic wall-clock turn timeouts.** Every deadline today is
  per-operation (stream inactivity, connect, handshake, per-tool); a cap
  on the whole turn is an idea for later.
  Value: bounds a stalled turn with no active operation.
- **Concurrent all-provider catalog fetching.** Seven sequential rows
  per turn; the UX question comes before the code.
  Value: faster catalog refreshes; needs a UX answer.
- **Step pump's last-step duplicate paint.** The pump's final flush and
  the loop's batch flush paint the same state — harmless, one extra
  presented frame under ConPTY.
  Value: measured only; skip it if a capture shows cost.
- **Async wiring registry.** `chat_app` hand-wires each async source and
  its timer table; a small registry would make new ones pluggable.
  Value: internal coherence, no user-visible gap.
- **Naming and limits.** `NmListSource` keeps `fetch_begin`/`io`/
  `cancel`/`free` names; `nm_openai_chat` (test-only) has no response
  deadline; `nm_source_wait_any` uses `select()` on POSIX (an FD_SETSIZE
  cap where `poll()` would do).
  Value: internal consistency and no descriptor ceiling.
