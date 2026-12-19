#!/bin/sh
# e2e-driver.sh — run one scripted PTY scenario against the built binary.
#
# Usage: e2e-driver.sh SCENARIO [FAKE-OLLAMA-SCENARIO] [COFFER-ARG...]
#
# Spawns the built nevermore through coffer's PTY inspector (the
# `coffer` CLI), points it at tools/fake-ollama on an ephemeral port,
# and replays tests/e2e_portty/<SCENARIO>.script against it. Extra
# arguments are passed to coffer before `--` (the clipboard host's
# --clipboard flags, say), with @SANDBOX@ expanded. Exit 0 = the
# scenario passed, 1 = it failed, 77 = this box cannot run it (the
# automake skip convention; see README.md).
#
# TIMING DISCIPLINE: every wait in a scenario is a `wait-for` with an
# explicit budget, bounded by the real clock; a `wait` is the rare
# exception and says what it waits out (README.md, "Two rules"). The
# budgets are the only timing the scenario states, and their SUM must
# stay well under scripts/test-watchdog.sh's NM_TEST_TIMEOUT (60 s),
# which wraps this driver like any test binary.
set -u

dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

scenario=${1:-}
if [ -z "$scenario" ]; then
	echo "usage: e2e-driver.sh SCENARIO [FAKE-OLLAMA-SCENARIO] [COFFER-ARG...]" >&2
	exit 2
fi
shift
fake_scenario=${1:-table-fence}
if [ $# -gt 0 ]; then
	shift
fi

skip() {
	echo "SKIP: $*" >&2
	exit 77
}

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

# --- preconditions (77 = "this box cannot run the scenario") ---------
command -v python3 >/dev/null 2>&1 ||
	skip "python3 not found (fake-ollama is the canned provider)"

COFFER_BIN=${COFFER_BIN:-coffer}
command -v "$COFFER_BIN" >/dev/null 2>&1 ||
	skip "coffer not installed (coffer's PTY inspector CLI)"

# The binary under test comes from the BUILD TREE (NM_E2E_NEVERMORE,
# exported by tests/Makefile.am) — never from PATH, so a stale installed
# nevermore can never be what the scenario proves.
NEVERMORE_BIN=${NM_E2E_NEVERMORE:-$dir/../../src/nevermore}
[ -x "$NEVERMORE_BIN" ] ||
	skip "nevermore binary not built at $NEVERMORE_BIN (run make)"

script=$dir/$scenario.script
[ -f "$script" ] || fail "no such scenario: $script"

# Feature detection: the installed coffer must know the commands the
# scenario uses, else 77 naming the reason instead of a mystery failure.
spec=$("$COFFER_BIN" --help-spec 2>/dev/null) ||
	skip "coffer --help-spec failed"
for c in wait-for await-exit assert-exit; do
	case "$spec" in
	*"$(printf 'CMD\t%s' "$c")"*) ;;
	*) skip "coffer has no '$c' command (rebuild coffer)" ;;
	esac
done
# A clipboard scenario drives coffer's OSC 5522 paste-event extension.
if grep -q '^[[:space:]]*paste-event' "$script"; then
	case "$spec" in
	*"$(printf 'CMD\t%s' paste-event)"*) ;;
	*) skip "coffer has no 'paste-event' command (rebuild coffer)" ;;
	esac
fi

# --- hermetic sandbox ------------------------------------------------
# A SHORT root, deliberately not $TMPDIR: macOS's per-user TMPDIR is a
# /var/folders/.../T/tmp.XXXXXX path ~80 columns long, and a scenario
# substitutes @SANDBOX@ into wait-for needles that must fit on ONE row of
# coffer's 90-column grid (a wrapped mention cannot match). The leaf is
# short on purpose: under an MSYS/MINGW host the app sees the Windows
# spelling (C:/msys64/tmp/...), six characters longer than /tmp/.
tmp=$(mktemp -d /tmp/nm-e2e.XXXXXX) || exit 1

# What the APP sees as @SANDBOX@, and its platform's drop-word quoting:
# a native Windows nevermore stats the Windows path (cygpath -m gives
# the forward-slash form the app accepts) and portty spells dropped
# words "..." there, while POSIX hosts keep /tmp and '...'.
host_win=0
case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) host_win=1 ;;
esac
if [ "$host_win" = 1 ]; then
	sandbox=$(cygpath -m "$tmp") || exit 1
	q='"'
	apos="'"
else
	sandbox=$tmp
	q="'"
	apos="'\\''"
fi
server_pid=
cleanup() {
	if [ -n "$server_pid" ]; then
		kill "$server_pid" 2>/dev/null
		wait "$server_pid" 2>/dev/null
	fi
	rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

# A scenario's optional setup hook builds its fixtures inside the
# sandbox; @SANDBOX@ in the script names that directory (a scenario
# dropping files needs absolute paths that exist on this run).
setup=$dir/$scenario.setup.sh
if [ -f "$setup" ]; then
	sh "$setup" "$tmp" || fail "$scenario: fixture setup failed"
fi
rendered=$tmp/$scenario.script
# A sed replacement is literal once its \, & and | are escaped (the
# POSIX apostrophe spelling carries a backslash).
sed_esc() {
	printf '%s' "$1" | sed 's/[\\&|]/\\&/g'
}
sed -e "s|@SANDBOX@|$(sed_esc "$sandbox")|g" \
	-e "s|@Q@|$(sed_esc "$q")|g" \
	-e "s|@APOS@|$(sed_esc "$apos")|g" \
	"$script" >"$rendered" ||
	fail "$scenario: cannot render the script"
# Any trailing arguments are coffer CLI options; render @SANDBOX@ in
# them like the script. One per line so spaces survive the read back.
extra_args=$tmp/coffer.args
: >"$extra_args"
for a in "$@"; do
	printf '%s\n' "$a"
done | sed "s|@SANDBOX@|$(sed_esc "$sandbox")|g" >"$extra_args" ||
	fail "$scenario: cannot render the coffer options"

# The user's config, state dir and keys are never touched: the scenario
# runs in a throwaway home with an authinfo of /dev/null (ollama:local
# is keyless anyway).
HOME=$tmp
XDG_CONFIG_HOME=$tmp/config
XDG_STATE_HOME=$tmp/state
NEVERMORE_AUTHINFO=/dev/null
# The COLOR TIER is pinned, not inherited: the wire-level pin below
# asserts the prompt's 24-bit pink, and the tier decides which of the
# spec's two tables the app paints from. The runner's own environment
# would otherwise decide it (a runner without COLORTERM resolves as
# 16-color, and the assertion would be a coin flip that happens to pass
# on the machine that wrote it).
COLORTERM=truecolor
export HOME XDG_CONFIG_HOME XDG_STATE_HOME NEVERMORE_AUTHINFO COLORTERM

# --- the canned provider on an ephemeral port ------------------------
tools=${NM_E2E_TOOLS:-$dir/../../tools}
# `</dev/null`: a background job that inherits the harness's stdin can
# be STOPPED by SIGTTIN the moment anything reads it (observed on the
# macOS runner: a silent, live python3 that never printed its startup
# line). A server has no business reading stdin.
python3 "$tools/fake-ollama/fake_ollama.py" --host 127.0.0.1 --port 0 \
	--scenario "$fake_scenario" >"$tmp/server.log" 2>&1 </dev/null &
server_pid=$!

port=
i=0
while [ "$i" -lt 150 ]; do
	port=$(sed -n 's/^fake-ollama: 127\.0\.0\.1:\([0-9][0-9]*\),.*/\1/p' \
		"$tmp/server.log" 2>/dev/null | head -1)
	[ -n "$port" ] && break
	kill -0 "$server_pid" 2>/dev/null || break
	sleep 0.1
	i=$((i + 1))
done
if [ -z "$port" ]; then
	echo "--- fake-ollama: pid $server_pid, $(kill -0 "$server_pid" 2>/dev/null && echo alive || echo dead)" >&2
	ps -o pid=,stat=,command= -p "$server_pid" >&2 2>/dev/null
	echo "--- python3: $(command -v python3)" >&2
	echo "--- python3 probe: $(python3 -c 'print(1+1)' 2>&1 | head -3)" >&2
	ls -la "$tmp" >&2
	echo "--- fake-ollama output ---" >&2
	cat "$tmp/server.log" >&2
	fail "fake-ollama never reported a port"
fi

# Readiness: the port is bound, but be sure the server answers before
# the app's first request. Real-clock bounded.
python3 - "$port" <<'PY' || fail "fake-ollama never answered /api/tags"
import sys, time, urllib.request
port = sys.argv[1]
deadline = time.monotonic() + 5
while time.monotonic() < deadline:
    try:
        with urllib.request.urlopen(
            f"http://127.0.0.1:{port}/api/tags", timeout=0.5
        ) as r:
            if r.status == 200:
                sys.exit(0)
    except Exception:
        time.sleep(0.05)
sys.exit(1)
PY

# The IP literal (not `localhost`) is deliberate: one stack, one
# address, no resolution order to get wrong.
NEVERMORE_BASE_URL="http://127.0.0.1:$port/v1"
export NEVERMORE_BASE_URL

# --- run the scenario ------------------------------------------------
raw=$tmp/raw
set --
while IFS= read -r a; do
	set -- "$@" "$a"
done <"$extra_args"
"$COFFER_BIN" -r 28 -c 90 -w 0 -f "$rendered" -o "$raw" "$@" \
	-- "$NEVERMORE_BIN" -p ollama:local -m fake:1b
rc=$?
if [ "$rc" -ne 0 ]; then
	echo "--- server log ---" >&2
	cat "$tmp/server.log" >&2
	# The last of the terminal's own bytes, escapes made visible: when
	# a scenario fails, what the app actually wrote is the first thing
	# worth seeing (the grid render died with the child).
	echo "--- raw PTY capture (tail, escapes visible) ---" >&2
	tail -c 4000 "$raw" 2>/dev/null | cat -v >&2
	echo >&2
	fail "$scenario: coffer exited $rc"
fi

# One wire-level pin: the focused prompt's pink (colors.h's app accent)
# must have reached the terminal, proving the transcript's BYTES end to
# end. Everything else asserts on coffer's parse of the grid. The
# 24-bit spelling is the one COLORTERM (pinned above) asks for; the
# 16-color tier's palette index is what test_chat_app pins.
grep -q '38;2;255;121;198' "$raw" ||
	fail "$scenario: the prompt's accent SGR never reached the terminal"

echo "PASS: $scenario ($fake_scenario)" >&2
exit 0
