# tests/Makefile.am - standalone test binaries (link sources directly,
# portty style — no library to link against)

check_PROGRAMS = \
    test_sse \
    test_json \
    test_inflate \
    test_addr_cache \
    test_authinfo \
    test_config \
    test_args \
    test_banner \
    test_version \
    test_provider \
    test_source \
    test_wire \
    test_keepalive \
    test_wire_recorder \
    test_openai_client \
    test_tls \
    test_session \
    test_context \
    test_skills \
    test_tools \
    test_web_search \
    test_proc \
    test_scratch \
    test_helpers \
    test_strbuf \
    test_idna \
    test_request \
    test_url \
    test_html_text \
    test_charset \
    test_addr_policy \
    test_webfetch \
    test_agent \
    test_spinner \
    test_history \
    test_markdown \
    test_highlight \
    test_image \
    test_image_codec \
    test_file_ledger \
    test_mention \
    test_drop \
    test_clip_image \
    test_temp_file \
    test_clip_term \
    test_mention_source \
    test_sysout \
    test_transcript \
    test_credit \
    test_shell_ui \
    test_chat_app \
    test_tool_worker

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/third_party/stb \
    -I$(top_builddir) \
    -I$(top_builddir)/src \
    $(NACRE_CFLAGS)

# Per-test runtime cap (house rule: a hang is a bug, not a condition
# to wait out). The watchdog wraps every test binary: NM_TEST_TIMEOUT
# seconds (default 60), then a stack snapshot into the .log and a
# core-dumping kill — so a hung test FAILS loudly with a diagnosable
# core in CI artifacts instead of stalling the workflow until the 4h
# job watchdog cancels it.
# Override for interactive debugging: NM_TEST_TIMEOUT=0 turns it off.
#
# WHY 60 AND NOT 10 (2026-10-03): the cap is a HANG DETECTOR, so it
# must sit far above the binary's legitimate runtime — and on the
# MSYS2 runner it did not. The heaviest binary (test_chat_app, 73
# tests) runs 0.7 s here, 11 s there, and the gap is NOT the tests'
# sleeps: the suite's sleeps were removed (test_wire went 1.4 s -> 0.2 s
# here) and the Windows number did not move at all. It is per-test
# environment overhead (thread/socket setup on a slow runner), so the
# old 10 s was measuring the runner, not a hang — and killed
# test_chat_app twice. 60 s is ~5x the worst legitimate runtime
# observed, still bounded, and still loud.
#
# HARNESS GOTCHA (found the hard way, 2026-09): automake runs a
# suffix-less binary (and a `.sh` script) through LOG_COMPILER;
# TEST_LOG_COMPILER only ever applies to `.test`-suffix scripts.
# Setting only TEST_LOG_COMPILER wired the watchdog into a dead
# variable: it never ran, on any OS, which is why the macOS hangs
# burned 4h with the "watchdog" in place. LOG_COMPILER is the one
# that fires. (That was written against the SERIAL harness; automake
# since 1.13 generates the PARALLEL one by default — one `.log` rule
# per test, which is what the concurrency block below overlaps.)
#
# TEST_RUNNER (configure: empty natively, `wine` for a Windows cross
# build — --with-wine) is the LAST word, so it stays INSIDE the
# watchdog: the watchdog has to be the process that times and kills the
# run, and under wine the run is `wine test_x.exe`. A cross tree that
# configures without wine leaves it empty and simply cannot run its
# tests — the build still works.
LOG_COMPILER = $(SHELL) $(top_srcdir)/scripts/test-watchdog.sh $(TEST_RUNNER)
TEST_LOG_COMPILER = $(SHELL) $(top_srcdir)/scripts/test-watchdog.sh $(TEST_RUNNER)

# THE TESTS RUN CONCURRENTLY. The harness is one `.log` rule per test
# (above), and `-j` is what overlaps them: the 49 tests sum to ~17 s of
# runtime but the longest is ~4 s, so a plain `make check` costs the
# longest test plus the harness, not the sum (measured here: 18 s
# serial, 4-6 s at -j12; the serial sum was 51 s before the suite's own
# waits went). The tests were built for it: every fixture root is
# per-PID or per-binary (tests/test_net_helpers.h), every server binds
# an ephemeral port, and no two binaries share a file.
#
# The flag itself lives in tests/jobs.mk, -included: it is GNU make's
# own conditional vocabulary (a makefile-set -j is added only when the
# caller brought none), which automake's -Werror portability walk
# refuses to read in a Makefile.am.
-include $(srcdir)/jobs.mk

TEST_CFLAGS = -Wall -Wextra

# TLS backend source: same conditional as src/Makefile.am — exactly
# one backend .c, selected at configure time (each guards itself with
# its NM_TLS_* define). On macOS the Secure Transport backend needs
# -framework Security/CoreFoundation; Schannel needs secur32.
#
# automake gotcha: the variable must carry the FULL path and be the
# last element of each _SOURCES list — `../src/$(TEST_TLS_SOURCE)`
# (path prefix + variable) is silently dropped from the generated
# am_*_OBJECTS, so the backend never links. Verified with automake
# 1.18 minimal repro.
if TLS_SECTRANSPORT
TEST_TLS_SOURCE = ../src/tls_sectransport.c
endif
if TLS_SCHANNEL
TEST_TLS_SOURCE = ../src/tls_schannel.c
endif
if TLS_MBEDTLS
TEST_TLS_SOURCE = ../src/tls_mbedtls.c
TEST_TLS_LIBS = $(MBEDTLS_LIBS)
TEST_TLS_CFLAGS_EXTRA = $(MBEDTLS_CFLAGS)
endif
if TLS_OPENSSL
TEST_TLS_SOURCE = ../src/tls_openssl.c
TEST_TLS_LIBS = $(OPENSSL_LIBS)
TEST_TLS_CFLAGS_EXTRA = $(OPENSSL_CFLAGS)
endif

# Each test links only the sources it exercises.

# SSE parser (pure C, no transport/JSON dependency).
test_sse_SOURCES = test_sse.c ../src/sse.c
test_sse_CFLAGS = $(TEST_CFLAGS)

# JSON parser/builders (pure C).
test_json_SOURCES = test_json.c ../src/json.c
test_json_CFLAGS = $(TEST_CFLAGS)

# The gzip decoder (pure C; its fixtures are embedded vectors proven against
# the system gzip by scripts/gen-inflate-fixtures.py).
test_inflate_SOURCES = test_inflate.c ../src/inflate.c
test_inflate_CFLAGS = $(TEST_CFLAGS)

# The name service's answers, remembered: a pure table, so the only
# dependency is the clock — and this binary owns it (fake_clock.c INSTEAD
# of src/clock.c), which is how expiry is moved through instead of waited
# out. No resolver, no sockets, no network.
test_addr_cache_SOURCES = test_addr_cache.c ../src/addr_cache.c fake_clock.c
test_addr_cache_CFLAGS = $(TEST_CFLAGS)

# authinfo key lookup (pure C: stdio/stdlib/string only, no sockets).
test_authinfo_SOURCES = test_authinfo.c ../src/authinfo.c
test_authinfo_CFLAGS = $(TEST_CFLAGS)

# Central config (user file + runtime shadow layer): pure C, no nacre,
# no network, no registry (the provider-name validator is a hook).
test_config_SOURCES = test_config.c ../src/conf.c ../src/json.c
test_config_CFLAGS = $(TEST_CFLAGS)

# The command line (src/args.c): the verb position, the flags, the
# prompt rules — pure C, so the grammar is pinned without a process
# (main.c owns the printing and the exit status).
test_args_SOURCES = test_args.c ../src/args.c
test_args_CFLAGS = $(TEST_CFLAGS)

# The startup banner (src/banner.c): the identity line, the width model
# in force, and the TERM that named the terminal. Links nacre (the width
# model the banner prints) and nothing else — no terminal, no provider.
test_banner_SOURCES = test_banner.c ../src/banner.c
test_banner_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)
test_banner_LDADD = $(NACRE_LIBS)

# The generated version header (nevermore_version.h): the version string
# and the numeric quad src/nevermore.rc embeds as the .exe's
# FILEVERSION/PRODUCTVERSION must agree. The header is generated in the
# src subdir's build dir (on the include path above), and this rule
# builds it when it is missing — which is the macOS CI's case, where the
# tests subdir is the ONLY thing built (`make -C tests check-programs`,
# so no `make all` ever reached src). The object keeps its default name
# on purpose: per-target CFLAGS would rename it and the prerequisite
# below would miss.
test_version_SOURCES = test_version.c

test_version.$(OBJEXT): $(top_builddir)/src/nevermore_version.h
$(top_builddir)/src/nevermore_version.h:
	$(MAKE) -C $(top_builddir)/src nevermore_version.h

# Every test object that expands the identity macros (the wire client
# and provider TUs through identity.h, and test_version's pin) embeds
# the generated version header. The gcc depfiles record that
# dependency for rebuilds; the check-programs recipe below supplies the
# build-ORDER half (the file must exist before any cc runs), which is
# the macOS pre-flight's fresh-tree case.

# The provider TUs: one variable, referenced BARE (never
# ../src/$(TEST_PROVIDER_SOURCES) — automake silently drops a path
# prefix glued to a variable). Every test binary that links the
# registry pulls the same set, so a new provider TU lands in all of
# them at once instead of in each hand-kept list.
TEST_PROVIDER_SOURCES = \
    ../src/provider_openaicompat.c \
    ../src/provider_ollama.c \
    ../src/provider_ollama_local.c \
    ../src/provider_openrouter.c \
    ../src/provider_opencode.c ../src/provider_opencode_zen.c \
    ../src/columns.c ../src/credit.c

# Provider registry (nevermore.c + the provider vtables; the ollama
# vtables call into the shared openai_client, so it links too). The
# wire peers are the shared scripted pump (net_server.c): the chat
# drives drive chat_begin/chat_step, the catalog drives
# models_begin/step, one thread, no timers.
test_provider_SOURCES = test_provider.c net_server.c ../src/clock.c ../src/conf.c \
    ../src/nevermore.c \
    ../src/authinfo.c \
    ../src/conversation_id.c \
    $(TEST_PROVIDER_SOURCES) \
    ../src/openai_client.c ../src/size.c ../src/json.c ../src/sse.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/wire_recorder.c $(TEST_TLS_SOURCE) ../src/idna.c ../src/url.c ../src/strbuf.c ../src/request.c
test_provider_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_provider_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_provider_LDADD = $(NACRE_LIBS) $(TEST_TLS_LIBS)

# Listing-plane sources (registry + static catalog) — the picker's
# data seam. Same link set as test_provider (sources wrap providers).
test_source_SOURCES = test_source.c ../src/clock.c ../src/source.c ../src/conf.c \
    ../src/nevermore.c \
    ../src/authinfo.c \
    ../src/conversation_id.c \
    $(TEST_PROVIDER_SOURCES) \
    ../src/openai_client.c ../src/size.c ../src/json.c ../src/sse.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/wire_recorder.c $(TEST_TLS_SOURCE) ../src/idna.c ../src/url.c ../src/strbuf.c ../src/request.c
test_source_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_source_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_source_LDADD = $(NACRE_LIBS) $(TEST_TLS_LIBS)

# Transport wire tests (dummy threaded localhost servers, canned
# responses; loopback only, never real APIs). POSIX threads.
test_wire_SOURCES = test_wire.c ../src/clock.c ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c \
    ../src/wire_recorder.c ../src/json.c $(TEST_TLS_SOURCE)
test_wire_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_wire_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_wire_LDADD = -lpthread $(TEST_TLS_LIBS)

# The keep-alive pool: canned servers that serve TWO exchanges on one
# connection, the idle window moved with the fake clock (linked
# INSTEAD of src/clock.c, the test_addr_cache precedent). Plain only —
# the TLS reuse cases live in test_tls, where the TLS server already
# is. The server is the shared scripted pump (net_server.c): one
# thread, no timers, driven between every client step.
test_keepalive_SOURCES = test_keepalive.c net_server.c fake_clock.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c ../src/wire_recorder.c ../src/json.c ../src/sse.c \
    ../src/openai_client.c ../src/size.c $(TEST_TLS_SOURCE) ../src/idna.c ../src/url.c ../src/strbuf.c ../src/request.c
test_keepalive_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_keepalive_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_keepalive_LDADD = $(TEST_TLS_LIBS)

# Wire debug recorder: banner + NDJSON event
# lines + redaction via the header secret marker, plus a tap round
# trip against the scripted pump server (net_server.c - one thread,
# the step sends, the pump answers, the read pulls). Direct recorder
# calls, no real network.
test_wire_recorder_SOURCES = test_wire_recorder.c net_server.c ../src/clock.c ../src/wire_recorder.c \
    ../src/json.c ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c \
    $(TEST_TLS_SOURCE)
test_wire_recorder_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_wire_recorder_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_wire_recorder_LDADD = $(TEST_TLS_LIBS)

# End-to-end: the shared OpenAI-compatible client against a canned
# chat/completions SSE server (request validation + delta assembly).
# The one-round peers are the shared scripted pump (net_server.c):
# the drives run the chat seam (chat_begin/step), one thread, no
# timers.
test_openai_client_SOURCES = test_openai_client.c net_server.c ../src/clock.c \
    ../src/openai_client.c ../src/size.c ../src/json.c ../src/sse.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/conf.c ../src/wire_recorder.c $(TEST_TLS_SOURCE) \
    ../src/nevermore.c ../src/authinfo.c ../src/conversation_id.c \
    $(TEST_PROVIDER_SOURCES) ../src/idna.c ../src/url.c ../src/strbuf.c ../src/request.c
test_openai_client_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_openai_client_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_openai_client_LDADD = $(NACRE_LIBS) $(TEST_TLS_LIBS)

# TLS: negative handshake over loopback with the committed self-signed
# cert (system trust must reject it). Live probe is manual
# (NM_LIVE_TLS=1), never in make check.
test_tls_SOURCES = test_tls.c ../src/clock.c ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c ../src/json.c \
    $(TEST_TLS_SOURCE)
test_tls_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_tls_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
# The Schannel resource-balance case interposes the SSPI acquire/release
# calls at link time (tests/test_tls.c says why a memory measurement cannot
# see them); the two dllimport ones are wrapped at their import slot.
if TLS_SCHANNEL
test_tls_LDFLAGS += -Wl,--wrap=AcquireCredentialsHandleA \
    -Wl,--wrap=InitializeSecurityContextA -Wl,--wrap=FreeContextBuffer \
    -Wl,--wrap=__imp_FreeCredentialsHandle \
    -Wl,--wrap=__imp_DeleteSecurityContext
endif
test_tls_LDADD = -lpthread $(TEST_TLS_LIBS)

# Session: transcript + context window (pure C, links session.c +
# the image byte half, which the attach path shares with the display
# path — image_bytes.c is nacre-free precisely so this stays so; the
# save's meta line is JSON, so json.c rides along).
test_session_SOURCES = test_session.c ../src/session.c ../src/image_bytes.c ../src/size.c ../src/json.c ../src/temp_file.c
test_session_CFLAGS = $(TEST_CFLAGS)

# Context: AGENTS.md discovery + system-prompt assembly (pure C,
# links context.c only — no network, no nacre).
test_context_SOURCES = test_context.c ../src/context.c \
    ../src/skills.c ../src/conf.c ../src/json.c
test_context_CFLAGS = $(TEST_CFLAGS)

# Skills: Agent Skills discovery (the open SKILL.md format) — scratch
# trees only, no network, no nacre. The store rides along because the
# `skills` key is resolved from it at the point of use.
test_skills_SOURCES = test_skills.c ../src/skills.c ../src/conf.c ../src/json.c
test_skills_CFLAGS = $(TEST_CFLAGS)

# Tools: registry + schemas + file tools + spawn (canned temp files).
# Same spawn split as src/Makefile.am — one file per OS.
if HOST_WINDOWS
TOOLS_SPAWN_SOURCE = ../src/tools_spawn_w32.c ../src/os_compat_w32.c
PROCESS_SOURCE = ../src/proc_w32.c
TOOL_PROC_SOURCE = ../src/tool_proc_w32.c
else
TOOLS_SPAWN_SOURCE = ../src/tools_spawn_posix.c
PROCESS_SOURCE = ../src/proc_posix.c
TOOL_PROC_SOURCE = ../src/tool_proc_posix.c
endif
# The generic tool executor: protocol + runner + the OS seam. Every binary
# that links a worker-backed tool vtable needs these.
TOOL_PROCESS_SOURCES = ../src/tool_protocol.c ../src/tool_runner.c $(TOOL_PROC_SOURCE)
# web_search rides transport (the async HTTP step machine), so the
# tools binary links the wire stack and the TLS backend source; the
# spawn source is still needed for run_command's vtable.
test_tools_SOURCES = test_tools.c fake_clock.c ../src/tools.c ../src/tools_file.c \
    ../src/tools_websearch.c ../src/tools_webfetch.c ../src/strbuf.c ../src/httpget.c ../src/html_text.c ../src/charset.c ../src/url.c ../src/idna.c ../src/tools_exec.c \
    ../src/file_ledger.c ../src/skills.c \
    ../src/proc.c $(PROCESS_SOURCE) \
    $(TOOLS_SPAWN_SOURCE) ../src/json.c ../src/sse.c ../src/openai_client.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/conf.c \
    ../src/wire_recorder.c ../src/image_bytes.c ../src/size.c \
    $(TOOL_PROCESS_SOURCES) \
    $(TEST_TLS_SOURCE) ../src/request.c
test_tools_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_tools_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_tools_LDADD = -lpthread $(TEST_TLS_LIBS)

# web_search: the SearXNG HTTP tool against the scripted pump server —
# request shaping, result normalization (sort/dedup/cap), errors, the
# reachability cache and its timeout. The tool is driven on its async
# seam; the budget is VIRTUAL (fake_clock.c linked instead of
# src/clock.c), so the deadline tests move the clock, never sleep it.
test_web_search_SOURCES = test_web_search.c net_server.c fake_clock.c \
    ../src/tools.c ../src/tools_file.c ../src/tools_websearch.c ../src/tools_webfetch.c \
    ../src/strbuf.c ../src/httpget.c ../src/html_text.c ../src/charset.c ../src/url.c ../src/idna.c \
    ../src/file_ledger.c ../src/skills.c \
    ../src/tools_exec.c ../src/proc.c $(PROCESS_SOURCE) \
    $(TOOLS_SPAWN_SOURCE) ../src/json.c ../src/sse.c ../src/openai_client.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/conf.c \
    ../src/wire_recorder.c ../src/image_bytes.c ../src/size.c \
    $(TOOL_PROCESS_SOURCES) \
    $(TEST_TLS_SOURCE) ../src/request.c
test_web_search_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_web_search_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_web_search_LDADD = -lpthread $(TEST_TLS_LIBS)

# Process jobs: the PTY registry, bounded buffer, dumb-terminal
# renderer, stdin writes, and group-kill (loopback-free; the OS seam is
# exercised for real on POSIX, and reports unsupported on Windows).
test_proc_SOURCES = test_proc.c ../src/proc.c $(PROCESS_SOURCE)
test_proc_CFLAGS = $(TEST_CFLAGS)

# The scratch dir's contract (test_net_helpers.h): what the wipe
# removes, the link it must never walk, and the once-per-process
# prepare that keeps an inherited PID's files out of a run. Pure
# harness: no src/ source, no nacre, no socket.
test_scratch_SOURCES = test_scratch.c
test_scratch_CFLAGS = $(TEST_CFLAGS)

# The assert macros' contract (test_helpers.h): an operand is evaluated
# once, so a failure line reports what was compared and a side effect
# in an argument runs one time. Pure harness: no src/ source, no nacre,
# no socket.
test_helpers_SOURCES = test_helpers.c
test_helpers_CFLAGS = $(TEST_CFLAGS)

# The shared growable byte buffer (src/strbuf.c): capacity reuse across
# reset, byte-exact appends (embedded NULs included), detach and the
# sticky OOM latch. Pure C.
test_strbuf_SOURCES = test_strbuf.c ../src/strbuf.c
test_strbuf_CFLAGS = $(TEST_CFLAGS)

# The DNS host encoder (src/idna.c): RFC 3492 punycode for a non-ASCII
# label, byte-exact passthrough for an ASCII host, the refusals. Pure
# strings: no network, no nacre, no tables.
test_idna_SOURCES = test_idna.c ../src/idna.c
test_idna_CFLAGS = $(TEST_CFLAGS)

# The pure URL module: authority split, path prefix, http-scheme check,
# reference resolver. Canned strings only: no network, no nacre.
test_url_SOURCES = test_url.c ../src/url.c ../src/idna.c ../src/strbuf.c
test_url_CFLAGS = $(TEST_CFLAGS)

# The shared request layer: the header-set builder (order, defaults,
# skip rules, exact auth sizing, redaction markers) and the one-shot
# exchange engine against the scripted pump server.
test_request_SOURCES = test_request.c net_server.c fake_clock.c \
    ../src/request.c ../src/transport.c ../src/transport_socket.c \
    ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c ../src/wire_recorder.c ../src/json.c ../src/strbuf.c \
    ../src/url.c ../src/idna.c $(TEST_TLS_SOURCE)
test_request_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_request_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_request_LDADD = $(TEST_TLS_LIBS)

# The pure web-text half: the http(s) reference resolver (src/url.c) and
# the one-pass HTML to markdown-ish converter (src/html_text.c). Canned
# strings only: no network, no nacre, no config.
test_html_text_SOURCES = test_html_text.c ../src/html_text.c ../src/url.c ../src/idna.c \
    ../src/strbuf.c
test_html_text_CFLAGS = $(TEST_CFLAGS)

# Charset resolution + UTF-8 normalization: pure strings, no network.
test_charset_SOURCES = test_charset.c ../src/charset.c ../src/strbuf.c
test_charset_CFLAGS = $(TEST_CFLAGS)

# Non-public address classification: pure byte arrays, no network.
test_addr_policy_SOURCES = test_addr_policy.c ../src/addr_policy.c
test_addr_policy_CFLAGS = $(TEST_CFLAGS)

# web_fetch: the one-URL tool against the scripted pump server —
# request shaping, HTML/text decoding, content-type refusal, redirects,
# truncation, timeouts. The tool is driven on its async seam; the
# parent's budget is VIRTUAL (fake_clock.c instead of src/clock.c).
test_webfetch_SOURCES = test_webfetch.c net_server.c fake_clock.c \
    ../src/tools.c ../src/tools_file.c ../src/tools_websearch.c \
    ../src/tools_webfetch.c ../src/httpget.c ../src/html_text.c ../src/charset.c \
    ../src/url.c ../src/idna.c ../src/strbuf.c \
    ../src/file_ledger.c ../src/skills.c \
    ../src/tools_exec.c ../src/proc.c $(PROCESS_SOURCE) \
    $(TOOLS_SPAWN_SOURCE) ../src/json.c ../src/sse.c ../src/openai_client.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/conf.c \
    ../src/wire_recorder.c ../src/image_bytes.c ../src/size.c \
    $(TOOL_PROCESS_SOURCES) \
    $(TEST_TLS_SOURCE) ../src/request.c
test_webfetch_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_webfetch_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_webfetch_LDADD = -lpthread $(TEST_TLS_LIBS)

# Agent: the full stream -> tool -> stream loop against a canned
# loopback SSE server (the openai vtable with a test endpoint).
test_agent_SOURCES = test_agent.c net_server.c ../src/clock.c ../src/agent.c ../src/conversation_id.c ../src/session.c \
    ../src/image_bytes.c ../src/size.c ../src/temp_file.c \
    ../src/context.c \
    ../src/skills.c \
    ../src/file_ledger.c \
    ../src/tools.c ../src/tools_file.c ../src/tools_websearch.c ../src/tools_webfetch.c ../src/strbuf.c ../src/httpget.c ../src/html_text.c ../src/charset.c ../src/url.c ../src/idna.c \
    ../src/tools_exec.c ../src/proc.c $(PROCESS_SOURCE) \
    $(TOOLS_SPAWN_SOURCE) \
    $(TOOL_PROCESS_SOURCES) \
    ../src/json.c ../src/sse.c ../src/openai_client.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/conf.c ../src/wire_recorder.c $(TEST_TLS_SOURCE) \
    ../src/nevermore.c ../src/authinfo.c \
    $(TEST_PROVIDER_SOURCES) ../src/request.c
test_agent_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_agent_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
# -lpthread stays: the job-drain pair keeps its one deliberate worker
# thread (the ask-mode blocking pump cannot be served from its own
# thread - see the tests' own comment).
test_agent_LDADD = $(NACRE_LIBS) -lpthread $(TEST_TLS_LIBS)

# Spinner: pure model — the spinner OBJECT (one phase per object, a
# style switch resets it), the dot's color pulse, the 16-color
# blink, the star rotation, cycle + stop semantics. No
# terminal I/O and no nacre here (the color tier is an argument), so the
# binary also runs under the Wine pre-flight; chat_app wires the ticks
# to nacre's on_tick and pins the app-side paint.
test_spinner_SOURCES = test_spinner.c ../src/spinner.c
test_spinner_CFLAGS = $(TEST_CFLAGS)

# History: escape/unescape + real save/load against a temp file via
# the path-override seam, plus the durable copy's squash/cap rules.
# Links nacre's textinput (Up/Down navigation and its ring are nacre's;
# nevermore keeps the copy it writes, since that ring is opaque).
test_history_SOURCES = test_history.c ../src/history.c
test_history_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)
test_history_LDADD = $(NACRE_LIBS)

# Markdown: nevermore's line classifier (pure C, no I/O) + the nacre
# transcript integration (classifier verdicts -> commit behavior).
# Links nacre because the renderer writes through a TuiRowSink; the
# renderer's fence path calls the highlighter, so highlight.c links
# too.
test_markdown_SOURCES = test_markdown.c ../src/markdown.c \
    ../src/markdown_render.c ../src/highlight.c ../src/image.c \
    ../src/image_bytes.c ../src/image_codec.c ../src/size.c \
    ../src/transcript.c
test_markdown_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)
test_markdown_LDADD = $(NACRE_LIBS)

# Image tier: the policy half (src/image.c) + integration through
# nacre's transcript with the real renderer pair. Links nacre (the
# TuiRowSink/transport path) and the markdown grammar (the image line
# is classified + parsed by markdown).
test_image_SOURCES = test_image.c ../src/image.c \
    ../src/image_bytes.c ../src/image_codec.c ../src/size.c \
    ../src/markdown.c ../src/markdown_render.c ../src/highlight.c \
    ../src/transcript.c
test_image_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)
test_image_LDADD = $(NACRE_LIBS)

# Image codec: the vendored stb decode/encode wrapper (src/image_codec.c).
# Pure C, NO nacre — it links the codec + the byte half only, which is
# the point (the codec must be usable without nacre, exactly as
# image_bytes is for the session/agent tests).
test_image_codec_SOURCES = test_image_codec.c ../src/image_codec.c \
    ../src/image_bytes.c ../src/size.c
test_image_codec_CFLAGS = $(TEST_CFLAGS)

# File ledger: the per-session read memory behind a repeated read's
# pointer body — pure C (no I/O, no nacre, no config store: the tool
# hands the facts in).
test_file_ledger_SOURCES = test_file_ledger.c ../src/file_ledger.c ../src/json.c
test_file_ledger_CFLAGS = $(TEST_CFLAGS)

# The `@path` token grammar: pure C (no filesystem, no nacre, no
# terminal) — the scanner, the quoting and the boundary rule.
test_mention_SOURCES = test_mention.c ../src/mention.c
test_mention_CFLAGS = $(TEST_CFLAGS)

# Dropped-file paste classifier: pure C with an injected stat — the
# POSIX/Windows tokenisers, all-or-nothing ref validation and the
# chat/command rendering (mention.c supplies nm_mention_format).
test_drop_SOURCES = test_drop.c ../src/drop.c ../src/mention.c
test_drop_CFLAGS = $(TEST_CFLAGS)

# Clipboard helper selection + exit mapping: pure C with an injected
# environment (no clipboard, no process) — the per-host table and the
# scripts' exit protocol.
test_clip_image_SOURCES = test_clip_image.c ../src/clip_image.c
test_clip_image_CFLAGS = $(TEST_CFLAGS)

# The shared temp file (src/temp_file.c): created empty 0600, written
# whole, removed — pure C, the temp root pinned to a scratch dir.
test_temp_file_SOURCES = test_temp_file.c ../src/temp_file.c
test_temp_file_CFLAGS = $(TEST_CFLAGS)

# Terminal clipboard paste-event state machine (src/clip_term.c): pure
# MIME picking and the one-wait machine with a fake host. The clock is
# the FAKE one (fake_clock.c INSTEAD of src/clock.c) so the 5 s timeout
# is moved, never slept; image_bytes.c is linked to pin the image rows.
test_clip_term_SOURCES = test_clip_term.c ../src/clip_term.c ../src/temp_file.c \
    ../src/image_bytes.c ../src/size.c fake_clock.c
test_clip_term_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)

# The mention listing: the portable half (resolve, rank, sort) plus ONE
# OS seam for the directory read, split like proc's.
if HOST_WINDOWS
MENTION_SOURCE_OS = ../src/mention_source_w32.c
else
MENTION_SOURCE_OS = ../src/mention_source_posix.c
endif
test_mention_source_SOURCES = test_mention_source.c ../src/mention.c \
    ../src/mention_source.c $(MENTION_SOURCE_OS)
test_mention_source_CFLAGS = $(TEST_CFLAGS)

# System line: the carrier seam both entry paths share (the TUI's
# transcript post and ask mode's stderr). Pure C — the sink IS the
# injection point, so the test's sink is a memory buffer and no nacre, no
# terminal and no pipe is involved. Pins the composition cap, the
# empty-line rule, the terminator policy living in the sink, and the
# notice's order: close the run, print, close the block.
test_sysout_SOURCES = test_sysout.c ../src/sysout.c
test_sysout_CFLAGS = $(TEST_CFLAGS)

# The owned transcript record (transcript.h): pure C — the record is
# the funnel's memory, so the test drives the funnels directly. Pins
# the append order (the append rule), the run/shell coalescing rules,
# the blank row, the image entry's hash+length reference and the
# commit-time spec completion (FIFO, never rewriting a completed
# entry), and the reset.
test_transcript_SOURCES = test_transcript.c ../src/transcript.c \
                          ../src/transcript_md.c
test_transcript_CFLAGS = $(TEST_CFLAGS)

# Fence token highlighter: pure C (no nacre, no I/O) — the resumable
# per-line tokenizer behind the labeled-fence body styling (IR step
# 4b). Unit-tests every language's token classes, cross-line block
# comment state, and language detection.
test_highlight_SOURCES = test_highlight.c ../src/highlight.c
test_highlight_CFLAGS = $(TEST_CFLAGS)

# Credit ladders, formatters and out-of-band fetch driver. The clock is
# the FAKE one (fake_clock.c INSTEAD of src/clock.c): the age formatter
# and the Retry-After latch are pure functions of "now", and a runner's
# uptime must not decide the verdict — a fresh CI VM reported a 2 h-old
# observation as "unknown" because now (a small monotonic value) minus
# 7200 ran below zero. The wire peer is the shared scripted pump
# (net_server.c): the refresh drives its own async seam
# (fetch_begin/step/source) against nm_ts_wait, one thread, no timers.
test_credit_SOURCES = test_credit.c net_server.c fake_clock.c ../src/conf.c \
    ../src/nevermore.c ../src/authinfo.c \
    ../src/conversation_id.c \
    $(TEST_PROVIDER_SOURCES) \
    ../src/openai_client.c ../src/size.c ../src/json.c ../src/sse.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c ../src/wire_recorder.c $(TEST_TLS_SOURCE) ../src/idna.c ../src/url.c ../src/strbuf.c ../src/request.c
test_credit_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_credit_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_credit_LDADD = $(NACRE_LIBS) $(TEST_TLS_LIBS)

# The prompt's `!` shell mode: the armed bit, the submit branch and the
# run, over a real text input and the real proc layer. Its LINK SET is
# the isolation guard (D9/R2): no session.c, no agent.c — a shell
# exchange has no function it could call to reach the wire, so a later
# dependency on one fails HERE, at link time. Never add them.
test_shell_ui_SOURCES = test_shell_ui.c ../src/shell_ui.c ../src/proc.c \
    $(PROCESS_SOURCE) ../src/clock.c
test_shell_ui_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS)
test_shell_ui_LDADD = $(NACRE_LIBS) -lpthread

# Chat app: the inline TUI component, driven through nacre without a
# terminal (runtime over tmpfile output, hand-fed messages) against
# canned SSE servers. The full source stack rides along: the app owns
# an agent (provider + openai_client + transport) and drives the
# transcript through nacre's streaming IR (src/chat_app.c).
test_chat_app_SOURCES = test_chat_app.c net_server.c fake_clock.c ../src/chat_app.c ../src/conf.c \
    ../src/spinner.c ../src/colors.c \
    ../src/markdown.c ../src/markdown_render.c ../src/highlight.c \
    ../src/image.c ../src/image_bytes.c ../src/image_codec.c ../src/size.c ../src/agent.c ../src/conversation_id.c ../src/session.c ../src/context.c ../src/skills.c ../src/file_ledger.c ../src/tools.c ../src/tools_file.c ../src/tools_websearch.c ../src/tools_webfetch.c ../src/strbuf.c ../src/httpget.c ../src/html_text.c ../src/charset.c ../src/url.c ../src/idna.c \
    ../src/transcript.c ../src/transcript_md.c \
    ../src/tools_exec.c ../src/proc.c $(PROCESS_SOURCE) \
    $(TOOLS_SPAWN_SOURCE) ../src/json.c ../src/sse.c \
    $(TOOL_PROCESS_SOURCES) \
    ../src/openai_client.c ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    $(TEST_TLS_SOURCE) ../src/nevermore.c ../src/authinfo.c ../src/source.c \
    ../src/sysout.c ../src/history.c \
    ../src/mention.c ../src/mention_source.c $(MENTION_SOURCE_OS) \
    ../src/mention_ui.c ../src/drop.c \
    ../src/clip_image.c ../src/temp_file.c ../src/clip_term.c ../src/clip_ui.c \
    ../src/shell_ui.c \
    $(TEST_PROVIDER_SOURCES) ../src/request.c
test_chat_app_CFLAGS = $(TEST_CFLAGS) $(NACRE_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA)
test_chat_app_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_chat_app_LDADD = $(NACRE_LIBS) $(TEST_TLS_LIBS)

# The tool worker helper: the hidden `__tool` filter process the other
# tests spawn, plus a protocol self-test when run bare (so `make check`
# exercises it too). It links the real tool bodies and the production
# worker, with NM_TEST_WORKER adding the __test_* fixture modes the
# runner tests need. The real clock is deliberate: worker processes
# cannot share a test's fake clock.
test_tool_worker_SOURCES = test_tool_worker.c ../src/clock.c \
    ../src/tools.c ../src/tools_file.c ../src/tools_websearch.c ../src/tools_webfetch.c ../src/strbuf.c ../src/httpget.c ../src/html_text.c ../src/charset.c ../src/url.c ../src/idna.c \
    ../src/tools_exec.c ../src/file_ledger.c ../src/skills.c \
    ../src/proc.c $(PROCESS_SOURCE) $(TOOLS_SPAWN_SOURCE) \
    ../src/tool_worker.c ../src/tool_protocol.c ../src/tool_runner.c \
    $(TOOL_PROC_SOURCE) \
    ../src/json.c ../src/sse.c ../src/openai_client.c \
    ../src/transport.c ../src/transport_socket.c ../src/addr_policy.c ../src/inflate.c ../src/addr_cache.c \
    ../src/conf.c ../src/wire_recorder.c ../src/image_bytes.c ../src/size.c \
    $(TEST_TLS_SOURCE) ../src/request.c
test_tool_worker_CFLAGS = $(TEST_CFLAGS) $(TEST_TLS_CFLAGS_EXTRA) -DNM_TEST_WORKER
test_tool_worker_LDFLAGS = $(TEST_TLS_LDFLAGS_EXTRA)
test_tool_worker_LDADD = -lpthread $(TEST_TLS_LIBS)

# Each test binary gets a matching TESTS entry so `make check` runs it.
TESTS = $(check_PROGRAMS)

# End-to-end PTY scenarios (Phase 7): the BUILT binary driven through
# coffer's `coffer` PTY inspector CLI with tools/fake-ollama as the
# canned provider. They exit 77 (the automake skip) when python3, coffer
# or the built binary is absent — CI without a coffer checkout reports
# SKIP, never red. The driver resolves the scenario files through its
# own $0, so the srcdir/builddir duality is its business, not
# automake's; the binary comes from NM_E2E_NEVERMORE (the build tree,
# never PATH).
#
# NOT in a Windows CROSS tree: the driver runs the binary through a host
# PTY inspector, and nevermore.exe only exists as something wine can
# run — coffer would be handed a PE it cannot drive. MSYS2 CI skips
# it too (no coffer there); a cross tree drops it from the roster
# outright instead of reporting a mystery failure.
if !CROSS_WINDOWS
TESTS += e2e_portty/e2e_turn.sh
TESTS += e2e_portty/e2e_shell.sh
TESTS += e2e_portty/e2e_drop.sh
TESTS += e2e_portty/e2e_clip_term.sh
endif

# Build the test binaries WITHOUT running them. CI uses this in the
# parallel Build step (make -j ... check-programs) so the timed Run
# tests step is pure execution — `make check` in the serial harness
# would otherwise compile all 15 binaries one-by-one inside it.
# (There is no built-in `make check_PROGRAMS`: the serial harness
# only expands that variable inside its own recursive rule.)
#
# The generated version header is built FIRST, by this recipe, because
# the objects that expand the identity macros (identity.h: the wire
# client, the provider TUs, test_version) need it to exist before cc
# runs — and `make -C tests check-programs` is a fresh tree's entry
# point on the macOS pre-flight, so no src `all` ever ran. The programs
# are built by the recursion, never as prerequisites here: prerequisites
# would compile in parallel with the header and race it.
.PHONY: check-programs
check-programs: $(top_builddir)/src/nevermore_version.h
	$(MAKE) $(AM_MAKEFLAGS) $(check_PROGRAMS)

# Compile every test TU, link nothing — the macOS cross pre-flight's
# entry point, where the link is not merely awkward but impossible (a
# macOS binary needs a real SDK). Unlike src's, this list cannot be
# written down directly: automake names each program's objects after the
# program (<prog>-<src>.$(OBJEXT)), and the POSIX-make indirection that
# would gather them — $(foreach p,$(check_PROGRAMS),$($(p)_OBJECTS)) —
# is rejected by this tree's automake flags (-Wall -Werror: non-POSIX
# variable name / recursive variable expansion), while a hand-kept list
# of 31 names is exactly the drift this target exists to end.
#
# So the recursion does the gathering instead: CCLD is the compiler
# driver automake uses AS the linker, so replacing it with a no-op makes
# every program's own rule walk its own object list and then "link"
# nothing. Derived from check_PROGRAMS, never hand-kept; no artifact is
# written and no compiler flag changes, so a compile error still fails
# the run the way it does in a real build.
.PHONY: compile-check
compile-check:
	$(MAKE) $(AM_MAKEFLAGS) CCLD=true check-programs

# Verbose logging flag convention: pass -v to any test binary.
#
# Network gate: the suite must never make a REAL network call. Tests
# that exercise wire paths point at scripted loopback servers via
# explicit base URLs; but catalog sources default to probing the
# provider's default endpoint (local daemon 127.0.0.1:11434,
# ...) when no base URL is given — on CI that probe's
# refusal latency is environment-dependent (a blackholed loopback
# connect stalled Windows CI past the 10s watchdog). NM_NO_UNBIDDEN_FETCH
# makes default-base probes no-ops (static fallback); explicit-base
# fetches are unaffected.
#
# Config paths: every test that builds an app pins both config paths
# into its own scratch dir (nm_config_set_paths), and test_chat_app
# pins them to a nonexistent path in main() — a dev box's real
# ~/.config/nevermore/config would otherwise change captured wire
# requests, and a runtime write would land in the user's state dir.
# Nothing is exported here on purpose: the pin is per-test state, not
# an environment variable, so a test cannot forget to export it and a
# suite cannot silently inherit one.
TESTS_ENVIRONMENT = NM_NO_UNBIDDEN_FETCH=1 \
    NM_E2E_NEVERMORE='$(abs_top_builddir)/src/nevermore$(EXEEXT)' \
    NM_E2E_TOOLS='$(abs_top_srcdir)/tools'

EXTRA_DIST = test_helpers.h test_net_helpers.h test_keepalive_pin.h \
    test_conn_sync.h fake_clock.h \
    test_inflate_fixtures.h \
    net_server.h jobs.mk \
    tls/test-cert.pem tls/test-key.pem \
    tls/README.md \
    e2e_portty/README.md e2e_portty/e2e-driver.sh \
    e2e_portty/e2e_turn.sh e2e_portty/turn.script \
    e2e_portty/e2e_shell.sh e2e_portty/shell.script \
    e2e_portty/e2e_drop.sh e2e_portty/drop.script \
    e2e_portty/drop.setup.sh \
    e2e_portty/e2e_clip_term.sh e2e_portty/clip_term.script \
    e2e_portty/clip_term.setup.sh

# The watchdog appends START/END pairs to test-progress.log by default
# (a hang is diagnosable from CI artifacts). It is a generated file;
# list it so `make distclean` removes it and distcheck's distcleancheck
# passes.
CLEANFILES = test-progress.log

# Wire tests (dummy local servers, no real network) — separate target.
check-wire:
	@echo "wire tests not yet implemented (phase 1)"
