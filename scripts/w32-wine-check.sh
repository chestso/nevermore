#!/bin/sh
# scripts/w32-wine-check.sh - build + run the Windows binaries under
# local wine before pushing (MSYS2 CI does the real run).
#
# The cross compilation is AUTOTOOLS' work; this script provisions what
# it needs and reads the logs:
#
#   nacre       cross-built by its OWN configure --host into a prefix of
#              its own (or taken from $NACRE_PREFIX), so pkg-config
#              answers WINDOWS cflags/libs for it.
#   nevermore  configure --host=x86_64-w64-mingw32, then `make` (the
#              .exe — src/nevermore.rc and its version fields come from
#              src/Makefile.am's own rules) and `make check`: the test
#              roster, the per-test sources, the TLS backend and the
#              wine runner all come from Makefile.am and configure
#              (--with-wine).
#
# Nothing here names a source file, an include dir, a link library or a
# test, so a new TU, a new test or a new TLS backend reaches this
# pre-flight through the build system alone. In particular the four
# nacre-linking binaries are not special any more: in a cross tree EVERY
# test binary links nacre, exactly as on CI.
#
# The bundle half (--no-zip skips it) is the Windows end of the release
# recipe, run the same way: a second, --enable-release --enable-bundle
# cross tree, `make dist-portable DIST_TARGET=windows`, then the
# EXTRACTED .exe under wine with the MinGW bin dirs OFF the path — the
# self-containment proof AGENTS.md otherwise asks for by hand.
#
# Prereqs: x86_64-w64-mingw32-gcc, wine, and nacre for the Windows target
# — a source tree ($NACRE_SRC, else ./nacre, else ../nacre) to cross-build,
# or a cross install ($NACRE_PREFIX). Configure requires nacre for the
# target, so this exits 77 without either: it is ONE build now, not a
# hand-kept per-test list that can quietly skip the nacre half.
#
# Logs — read them, never buy a second run:
#   build-w32/nacre-{autogen,configure,make,install}.log
#   build-w32/configure.log, build-w32/build.log, build-w32/check.log
#   build-w32/nevermore-res.strings (the version the resource carries)
#   build-w32/tests/*.log + test-suite.log + test-progress.log
#   build-w32-rel/{configure,build,zip}.log           (the ZIP half)
#
# Exit: 0 = every binary built and passed under wine (and, with the ZIP
# half, the packed .exe ran); 1 = a build, a run or the packaging failed;
# 77 = a prereq is missing.
#
# Usage: scripts/w32-wine-check.sh [--no-zip]

set -e

DO_ZIP=1
for arg in "$@"; do
	case "$arg" in
	--no-zip) DO_ZIP=0 ;;
	*)
		echo "usage: scripts/w32-wine-check.sh [--no-zip]" >&2
		exit 2
		;;
	esac
done

cd "$(dirname "$0")/.."
srcdir=$PWD

CC=x86_64-w64-mingw32-gcc
command -v $CC >/dev/null 2>&1 || {
	echo "SKIP: $CC not found (mingw-w64 cross toolchain)"
	exit 77
}
command -v wine >/dev/null 2>&1 || {
	echo "SKIP: wine not found"
	exit 77
}

builddir=$srcdir/build-w32
relbuild=$srcdir/build-w32-rel

# The toolchain's own tree, DERIVED (never a hardcoded path): it is
# pkg-config's search path for the target (so a mingw dependency
# resolves), and the home of the MinGW runtime DLL, which wine needs when
# the cross gcc links libwinpthread dynamically (Fedora's does; MSYS2's
# UCRT64 gcc links it statically and needs none). `-print-sysroot` names
# the tree and each toolchain layout keeps the DLL somewhere under it.
sysroot=$($CC -print-sysroot 2>/dev/null || echo "")
[ -n "$sysroot" ] && [ -d "$sysroot" ] || sysroot=
dll_dir=
for d in "$sysroot/mingw/bin" "$sysroot/bin" "$sysroot/mingw/lib" \
	"$sysroot/lib" /usr/x86_64-w64-mingw32/lib \
	/usr/lib/gcc/x86_64-w64-mingw32/*/; do
	[ -n "$d" ] && [ -f "$d/libwinpthread-1.dll" ] && dll_dir=$d && break
done

# Every TU is compiled by THIS run: a reused tree would report yesterday's
# objects as today's OK.
rm -rf "$builddir"
mkdir -p "$builddir"

# ---------------------------------------------------------------------
# nacre for Windows
# ---------------------------------------------------------------------
# configure requires nacre for the TARGET, and the native install's
# nacre.pc describes a LINUX library — it must not be what pkg-config
# answers with, which is why the configure calls below use
# PKG_CONFIG_LIBDIR (it REPLACES the default search path; PKG_CONFIG_PATH
# would only prepend to it and the host nacre could still win).
nacre_pc_dir=
if [ -n "${NACRE_PREFIX:-}" ] && [ -f "$NACRE_PREFIX/lib/pkgconfig/nacre.pc" ]; then
	nacre_pc_dir=$NACRE_PREFIX/lib/pkgconfig
	echo "==> nacre: cross install in $NACRE_PREFIX"
else
	NACRE_SRC=${NACRE_SRC:-}
	if [ -z "$NACRE_SRC" ]; then
		for d in ./nacre ../nacre; do
			[ -f "$d/src/Makefile.am" ] && NACRE_SRC=$d && break
		done
	fi
	if [ -z "$NACRE_SRC" ] || [ ! -f "$NACRE_SRC/src/Makefile.am" ]; then
		echo "SKIP: no nacre for the Windows target (set NACRE_SRC to a nacre" >&2
		echo "      source tree, or NACRE_PREFIX to a cross install)" >&2
		exit 77
	fi
	nacre_src=$(cd "$NACRE_SRC" && pwd)
	nacre_prefix=$builddir/nacre-prefix
	nacre_build=$builddir/nacre-build
	mkdir -p "$nacre_prefix" "$nacre_build"

	# nacre's `configure` is autogen.sh's output (gitignored): generate it
	# when this checkout has never been configured.
	if [ ! -x "$nacre_src/configure" ]; then
		echo "==> nacre: ./autogen.sh (no configure in $nacre_src)"
		(cd "$nacre_src" && ./autogen.sh) >"$builddir/nacre-autogen.log" 2>&1 ||
			echo "WARN: nacre autogen.sh failed (see $builddir/nacre-autogen.log)"
	fi

	echo "==> nacre: cross-building for Windows"
	# --enable-release, the same mode every CI job builds: nacre is the
	# dependency, its own suite is nacre's CI, and a pre-flight that linked
	# a different nacre than the runners do would be answering another
	# question.
	(cd "$nacre_build" &&
		"$nacre_src/configure" --host=x86_64-w64-mingw32 \
			--prefix="$nacre_prefix" --enable-release) \
		>"$builddir/nacre-configure.log" 2>&1 || {
			echo "FAIL: nacre configure (see $builddir/nacre-configure.log)"
			tail -20 "$builddir/nacre-configure.log"
			exit 1
		}
	if ! make -C "$nacre_build" -j"$(nproc)" >"$builddir/nacre-make.log" 2>&1 ||
		! make -C "$nacre_build" install >"$builddir/nacre-install.log" 2>&1 ||
		[ ! -f "$nacre_prefix/lib/libnacre.a" ]; then
		echo "FAIL: nacre build/install (see $builddir/nacre-make.log,"
		echo "      $builddir/nacre-install.log)"
		tail -20 "$builddir/nacre-make.log" "$builddir/nacre-install.log"
		exit 1
	fi
	nacre_pc_dir=$nacre_prefix/lib/pkgconfig

	# Which nacre this run verified: the CI pin is what a release uses, so
	# say when they differ (an uncommitted nacre change is the one case this
	# pre-flight is MOST wanted for).
	bo_sha="$(git -C "$nacre_src" rev-parse --short HEAD 2>/dev/null || echo unknown)"
	# The pin is a literal at the nacre checkout in windows.yml, and it is a
	# TAG — so resolve it in the tree on disk instead of comparing the
	# string (the tree may not carry the tag at all, which is worth saying
	# rather than assuming). `^{commit}` peels the annotated tag: without it
	# `rev-parse` answers with the tag OBJECT's sha, which never equals HEAD.
	pin_ref="$(sed -n 's/^ *ref: *\(v[^ ]*\)$/\1/p' .github/workflows/windows.yml |
		head -1)"
	pin_short="$(git -C "$nacre_src" rev-parse --short "$pin_ref^{commit}" 2>/dev/null ||
		true)"
	echo "PASS: libnacre.a (Windows, $NACRE_SRC @ $bo_sha)"
	if [ -z "$pin_ref" ]; then
		echo "NOTE: no nacre pin in windows.yml — has its checkout shape changed?"
	elif [ -z "$pin_short" ]; then
		echo "NOTE: the pin $pin_ref is not in $NACRE_SRC (HEAD $bo_sha)"
	elif [ "$bo_sha" != "$pin_short" ]; then
		echo "NOTE: nacre HEAD $bo_sha is not the pinned $pin_ref ($pin_short)"
		echo "      (the run verifies the tree on disk, not the pin)"
	fi
fi

pkg_libdir=$nacre_pc_dir
[ -n "$sysroot" ] && [ -d "$sysroot/mingw/lib/pkgconfig" ] &&
	pkg_libdir="$pkg_libdir:$sysroot/mingw/lib/pkgconfig"

# ---------------------------------------------------------------------
# nevermore for Windows
# ---------------------------------------------------------------------
# PKG_CONFIG, not PKG_CONFIG_PATH alone: with --host set, autoconf's
# PKG_PROG_PKG_CONFIG finds the CROSS-prefixed tool first
# (x86_64-w64-mingw32-pkg-config), and Fedora's "personality" for it
# prefixes every -I/-L with the toolchain sysroot — which mangles a nacre
# installed outside that sysroot (-I/usr/.../sys-root/mingw/tmp/... and
# the build dies on nacre/components/textinput.h). The plain tool plus an
# explicit PKG_CONFIG_LIBDIR is what a cross build means here.
echo "==> nevermore: configure (--host=x86_64-w64-mingw32)"
(cd "$builddir" && env -u PKG_CONFIG_PATH PKG_CONFIG=pkg-config \
	PKG_CONFIG_LIBDIR="$pkg_libdir" \
	"$srcdir/configure" --host=x86_64-w64-mingw32) \
	>"$builddir/configure.log" 2>&1 || {
		echo "FAIL: configure (see $builddir/configure.log)"
		tail -20 "$builddir/configure.log"
		exit 1
	}
grep -E '^  (compiler|TLS backend|nacre|test runner):' "$builddir/configure.log" || true

echo "==> nevermore: make (the app; src/nevermore.rc rides along)"
make -C "$builddir" -j"$(nproc)" >"$builddir/build.log" 2>&1 || {
	echo "FAIL: make (see $builddir/build.log)"
	tail -20 "$builddir/build.log"
	exit 1
}

# The version resource: windres compiled it (src/Makefile.am's own rule,
# run by the make above) from THIS tree's generated header, so the quad
# the .exe carries cannot drift from the version the binary prints — the
# same check MSYS2 CI's test_version pins on the host side.
version=$(sed -n 's/^#define NEVERMORE_VERSION "\(.*\)"$/\1/p' \
	"$builddir/src/nevermore_version.h")
if command -v strings >/dev/null 2>&1 && [ -n "$version" ]; then
	# Into a file, not a pipe: grep -q exits on the first match, and the
	# early close would SIGPIPE strings — plus the dump is evidence.
	strings -el "$builddir/src/nevermore-res.o" >"$builddir/nevermore-res.strings"
	if grep -qF "$version" "$builddir/nevermore-res.strings"; then
		echo "PASS: nevermore-res.o (version $version)"
	else
		echo "FAIL: nevermore-res.o does not carry version $version"
		exit 1
	fi
else
	echo "SKIP: nevermore-res.o version grep (no strings, or no header)"
fi

echo "==> nevermore: build the test binaries"
make -C "$builddir/tests" -j"$(nproc)" check-programs >>"$builddir/build.log" 2>&1 || {
	echo "FAIL: make check-programs (see $builddir/build.log)"
	tail -20 "$builddir/build.log"
	exit 1
}

# WINEDEBUG=-all: wine's fixme chatter would otherwise land in every
# test's .log. WINEPATH: a dynamically linked libwinpthread-1.dll has to
# be findable by the loader. The runner itself is configure's business
# (TEST_RUNNER, wired into tests/Makefile.am's LOG_COMPILER behind the
# per-test watchdog), so the roster, the logs and the timeout are the
# ones the native suite uses.
echo "==> nevermore: make check under wine"
run_wine() {
	if [ -n "$dll_dir" ]; then
		env WINEDEBUG=-all WINEPATH="$dll_dir" "$@"
	else
		env -u WINEPATH WINEDEBUG=-all "$@"
	fi
}

check_failed=
run_wine make -C "$builddir/tests" check >"$builddir/check.log" 2>&1 ||
	check_failed=1
if [ -n "$check_failed" ]; then
	echo "FAIL: make check (see $builddir/check.log, $builddir/tests/*.log)"
	grep -E '^(FAIL|ERROR):' "$builddir/check.log" || true
	exit 1
fi
# The harness's OWN summary, read with sed: `grep -c` exits 1 when it
# counts zero, and under `set -e` that would end the run silently on a
# suite with no skipped tests — the exact shape of the green run.
passed=$(sed -n 's/^# PASS: *//p' "$builddir/check.log")
skipped=$(sed -n 's/^# SKIP: *//p' "$builddir/check.log")
echo "PASS: ${passed:-?} tests under wine, ${skipped:-?} skipped ($builddir/check.log)"

if [ "$DO_ZIP" = 1 ]; then
	echo "==> bundle (release cross tree)"
	rm -rf "$relbuild"
	mkdir -p "$relbuild"
	rm -f "$srcdir"/nevermore-*-windows-*.zip
	(cd "$relbuild" && env -u PKG_CONFIG_PATH PKG_CONFIG=pkg-config \
		PKG_CONFIG_LIBDIR="$pkg_libdir" \
		"$srcdir/configure" --host=x86_64-w64-mingw32 \
		--enable-release --enable-bundle) \
		>"$relbuild/configure.log" 2>&1 || {
			echo "FAIL: release configure (see $relbuild/configure.log)"
			tail -20 "$relbuild/configure.log"
			exit 1
		}
	if ! make -C "$relbuild" -j"$(nproc)" >"$relbuild/build.log" 2>&1 ||
		! make -C "$relbuild" dist-portable DIST_TARGET=windows \
			>"$relbuild/zip.log" 2>&1; then
		echo "FAIL: release build/pack (see $relbuild/build.log,"
		echo "      $relbuild/zip.log)"
		tail -20 "$relbuild/build.log" "$relbuild/zip.log"
		exit 1
	fi
	zip=$(find "$srcdir" -maxdepth 1 -name 'nevermore-*-windows-*.zip' |
		head -1)
	if [ -z "$zip" ]; then
		echo "FAIL: dist-portable produced no bundle in $srcdir"
		exit 1
	fi
	echo "PASS: $(basename "$zip")"

	if ! command -v unzip >/dev/null 2>&1; then
		echo "WARN: unzip not found — the packed .exe was not run"
	else
		stage=$(mktemp -d "${TMPDIR:-/tmp}/nm-w32-zip.XXXXXX")
		unzip -q "$zip" -d "$stage"
		exe=$(find "$stage" -name nevermore.exe | head -1)
		zipver=$(basename "$zip" | sed 's/^nevermore-//; s/-windows-.*$//')
		if [ -z "$exe" ]; then
			echo "FAIL: no nevermore.exe in the ZIP"
			exit 1
		fi
		# The self-containment proof: WINEPATH is UNSET and the MinGW bin
		# dir is off PATH, so a DLL the bundle needs has to sit beside the
		# .exe — exactly what make-dist-zip.sh's import walk bundled.
		if out=$(env -u WINEPATH PATH=/usr/bin:/bin WINEDEBUG=-all \
			wine "$exe" --version 2>&1); then
			echo "PASS: extracted nevermore.exe: $out"
			case "$out" in
			*"nevermore $zipver"*) ;;
			*)
				echo "FAIL: the ZIP's .exe does not report $zipver"
				exit 1
				;;
			esac
		else
			echo "FAIL: the extracted nevermore.exe did not run:"
			echo "$out"
			exit 1
		fi
		rm -rf "$stage"
	fi
fi

echo "==> done"
