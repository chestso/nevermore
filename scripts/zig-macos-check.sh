#!/bin/sh
# zig-macos-check.sh - local macOS CI pre-flight via zig cc.
#
# Cross-compiles every nevermore TU to aarch64-macos by running the
# project's OWN build: configure picks the darwin backend (Secure
# Transport), the flags and the include paths, and `make compile-check`
# compiles the exact TU set the real build compiles — src/ AND every
# test program's objects. No source list, no -I list, no backend SKIP
# list lives here, so a new TU or a new test reaches this check through
# Makefile.am alone. The check is therefore "does the macOS compiler
# accept this tree", which is what CI's macOS job answers first.
#
# Compile-only BY DESIGN: a macOS binary cannot be linked on this box —
# a real SDK is needed, and what is staged below is headers (zig's
# bundled darwin libc carries no Security.framework stub either) — so
# compile-check stops before the linker, which is the whole reach of a
# Mac-less box.
#
# Security/CoreFoundation headers are fetched from Apple's open-source
# releases into ~/.cache/nevermore-zig-macos-sdk on first run; the
# SDK's availability/swift annotations are neutralized by a shim header
# since the full real SDK is not redistributable.
#
# Logs (read them; do not re-run for information already on disk):
# <builddir>/configure.log, <builddir>/src-build.log,
# <builddir>/tests-build.log.
#
# Exit: 0 = every TU compiled for macOS; 1 = compile errors; 77 = no zig
# (or no gh, which staging needs).
#
# Usage: scripts/zig-macos-check.sh [builddir]
set -e

builddir=${1:-build-macos-zig}
cd "$(dirname "$0")/.."

cache=$HOME/.cache/nevermore-zig-macos-sdk

command -v zig >/dev/null 2>&1 || {
	echo "zig not found (dnf install zig)"
	exit 77
}
command -v gh >/dev/null 2>&1 || {
	echo "gh not found (sdk staging uses it)"
	exit 77
}

# Stage the Apple-SDK shim once. Idempotent.
#
# Pinned upstream tags (NOT main): the headers are shimmed/patched per
# exact content, so a moving main branch silently breaks the cache
# (2026-09: main grew CF_ASSUME_NONNULL_* / new CF_ENUM forms that
# main-branch CFAvailability.h no longer defines). Bump both tags
# together after re-verifying the patch block below.
STAG=Security-61901.101.4
CTAG=CF-1153.18

if [ ! -f "$cache/.ready" ]; then
	echo "staging macOS SDK shim into $cache ..."
	rm -rf "$cache"
	mkdir -p "$cache/usr/include"
	mkdir -p "$cache/Security.framework/Headers"
	curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/Security/$STAG/OSX/libsecurity_ssl/Security/SecureTransport.h" \
		-o "$cache/Security.framework/Headers/SecureTransport.h"
	curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/Security/$STAG/OSX/libsecurity_ssl/Security/CipherSuite.h" \
		-o "$cache/Security.framework/Headers/CipherSuite.h"
	for p in $(gh api "repos/apple-oss-distributions/Security/git/trees/$STAG?recursive=1" --jq '.tree[].path' | grep -E "^header_symlinks/Security/.*\.h$"); do
		curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/Security/$STAG/$p" \
			-o "$cache/Security.framework/Headers/$(basename "$p")"
	done
	mkdir -p "$cache/CoreFoundation.framework/Headers"
	for p in $(gh api "repos/apple-oss-distributions/CF/git/trees/$CTAG?recursive=1" --jq '.tree[].path' | grep -E "\.h$"); do
		curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/CF/$CTAG/$p" \
			-o "$cache/CoreFoundation.framework/Headers/$(basename "$p")"
	done
	# cssm chain (SecTrust.h → cssmtype.h → cssmconfig.h → x509defs.h)
	for h in cssmtype.h cssmapi.h cssmerr.h cssmerrors.h cssmconfig.h x509defs.h; do
		curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/Security/$STAG/OSX/libsecurity_cssm/lib/$h" \
			-o "$cache/Security.framework/Headers/$h"
	done
	curl -sL "https://raw.githubusercontent.com/apple-oss-distributions/Security/$STAG/cssm/cssmapple.h" \
		-o "$cache/Security.framework/Headers/cssmapple.h"
	echo done >"$cache/.ready"
fi

# Neutralize the SDK annotations zig's bundled darwin libc does not
# provide (Availability.h does not chain to os/availability.h here).
cat >"$cache/nm-zig-shim.h" <<'SHIM'
#ifndef NM_ZIG_SHIM_H
#define NM_ZIG_SHIM_H
/* Nullability auditing is a clang-source-tree feature the bundled
 * headers rely on CoreFoundation to define; staged CFAvailability.h
 * predates CF_ASSUME_NONNULL_*, so define the whole family here. */
#ifndef CF_ASSUME_NONNULL_BEGIN
#define CF_ASSUME_NONNULL_BEGIN
#endif
#ifndef CF_ASSUME_NONNULL_END
#define CF_ASSUME_NONNULL_END
#endif
#ifndef CF_ASSUME_NONNULL_IMPL
#define CF_ASSUME_NONNULL_IMPL
#endif
#ifndef CF_IMMPLICIT_BRIDGING_ENABLED
#define CF_IMMPLICIT_BRIDGING_ENABLED
#endif
#ifndef CF_IMPLICIT_BRIDGING_ENABLED
#define CF_IMPLICIT_BRIDGING_ENABLED
#endif
#ifndef CF_IMPLICIT_BRIDGING_DISABLED
#define CF_IMPLICIT_BRIDGING_DISABLED
#endif
#ifndef CF_SWIFT_SENDABLE
#define CF_SWIFT_SENDABLE
#endif
#ifndef CF_RETURNS_RETAINED
#define CF_RETURNS_RETAINED
#endif
#undef CF_AVAILABLE
#define CF_AVAILABLE(...)
#undef CF_AVAILABLE_MAC
#define CF_AVAILABLE_MAC(...)
#undef CF_AVAILABLE_IOS
#define CF_AVAILABLE_IOS(...)
#undef CF_DEPRECATED
#define CF_DEPRECATED(...)
#undef CF_SWIFT_NAME
#define CF_SWIFT_NAME(x)
#undef API_AVAILABLE
#define API_AVAILABLE(...)
#undef API_DEPRECATED
#define API_DEPRECATED(...)
#undef API_DEPRECATED_WITH_REPLACEMENT
#define API_DEPRECATED_WITH_REPLACEMENT(...)
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)
#undef CF_ENUM_DEPRECATED
#define CF_ENUM_DEPRECATED(...)
#undef CF_ENUM_AVAILABLE
#define CF_ENUM_AVAILABLE(...)
#endif
SHIM

# CFAvailability.h ships clang availability attributes; zig's darwin
# libc headers don't chain them. Patch the staged copy once.
cfav="$cache/CoreFoundation.framework/Headers/CFAvailability.h"
if ! grep -q "NM_ZIG_STAGED" "$cfav" 2>/dev/null; then
	python3 - "$cfav" <<'PY'
import sys
path = sys.argv[1]
src = open(path).read()
# typed-enum fallback (C11-safe): typedef form, not typed anonymous enums
old = """#if (__cplusplus && __cplusplus >= 201103L && (__has_extension(cxx_strong_enums) || __has_feature(objc_fixed_enum))) || (!__cplusplus && __has_feature(objc_fixed_enum))
#define CF_ENUM(_type, _name) enum _name : _type _name; enum _name : _type
#if (__cplusplus)
#define CF_OPTIONS(_type, _name) _type _name; enum : _type
#else
#define CF_OPTIONS(_type, _name) enum _name : _type _name; enum _name : _type
#endif
#else
#define CF_ENUM(_type, _name) _type _name; enum
#define CF_OPTIONS(_type, _name) _type _name; enum
#endif"""
new = """#define CF_ENUM(_type, _name) _type _name; enum
#define CF_OPTIONS(_type, _name) _type _name; enum"""
src = src.replace(old, new)
# strip the attribute-based availability expansions (target OS branches)
src = src.replace("#define CF_AVAILABLE(_mac, _ios) __attribute__((availability(macosx,__NSi_##_mac)))",
                  "#define CF_AVAILABLE(_mac, _ios)")
src = src.replace("#define CF_AVAILABLE_MAC(_mac) __attribute__((availability(macosx,__NSi_##_mac)))",
                  "#define CF_AVAILABLE_MAC(_mac)")
src = src.replace("#define CF_DEPRECATED(_macIntro, _macDep, _iosIntro, _iosDep, ...) __attribute__((availability(macosx,__NSi_##_macIntro __NSd_##_macDep,message=\"\" __VA_ARGS__)))",
                  "#define CF_DEPRECATED(_macIntro, _macDep, _iosIntro, _iosDep, ...)")
src = src.replace("#define CF_DEPRECATED_MAC(_macIntro, _macDep, ...) __attribute__((availability(macosx,__NSi_##_macIntro __NSd_##_macDep,message=\"\" __VA_ARGS__)))",
                  "#define CF_DEPRECATED_MAC(_macIntro, _macDep, ...)")
src = src.replace("#define CF_AVAILABLE(_mac, _ios) __attribute__((availability(macosx,unavailable)))",
                  "#define CF_AVAILABLE(_mac, _ios)")
src += """
/* zig-macos-check shim appended */
#undef CF_ENUM
#define CF_ENUM(_type, _name) _type _name; enum
#undef CF_OPTIONS
#define CF_OPTIONS(_type, _name) _type _name; enum
#undef CF_CLOSED_ENUM
#define CF_CLOSED_ENUM(_type, _name) _type _name; enum
"""
open(path, 'w').write(src)
print("patched", path)
PY
	# SecBase.h one-arg CF_ENUM(OSStatus) + nullability shims
	secbase="$cache/Security.framework/Headers/SecBase.h"
	python3 - "$secbase" <<'PY'
import sys
path = sys.argv[1]
src = open(path).read()
src = src.replace("#include <sys/cdefs.h>",
"""#include <sys/cdefs.h>
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)""", 1)
src = src.replace("CF_ENUM(OSStatus)\n{", "CF_ENUM(OSStatus, __nm_anon1)\n{")
src = src.replace("CF_ENUM(OSStatus) {", "CF_ENUM(OSStatus, __nm_anon2) {")
open(path, 'w').write(src)
PY
	csuite="$cache/Security.framework/Headers/CipherSuite.h"
	python3 - "$csuite" <<'PY'
import sys
path = sys.argv[1]
src = open(path).read()
src = src.replace("CF_ENUM(SSLCipherSuite)\n{", "CF_ENUM(SSLCipherSuite, __nm_css)\n{")
open(path, 'w').write(src)
PY
	# API_* re-definitions in headers that include zig's Availability.h
	for f in SecCertificate.h SecTrust.h SecItem.h SecPolicy.h SecKey.h CMSEncoder.h; do
		p="$cache/Security.framework/Headers/$f"
		[ -f "$p" ] && python3 - "$p" <<'PY'
import sys
path = sys.argv[1]
src = open(path).read()
src += """
/* zig-macos-check shim */
#undef API_AVAILABLE
#define API_AVAILABLE(...)
#undef API_DEPRECATED
#define API_DEPRECATED(...)
#undef API_DEPRECATED_WITH_REPLACEMENT
#define API_DEPRECATED_WITH_REPLACEMENT(...)
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)
"""
open(path, 'w').write(src)
PY
	done
	echo patched >>"$cache/.ready"
fi

# ---------------------------------------------------------------------
# The compile itself: autotools owns it
# ---------------------------------------------------------------------
# Out of tree, so the source tree stays clean, and wiped first: every TU
# must be compiled by THIS run — a reused tree would report yesterday's
# objects as today's OK. nacre comes from the install this box already
# has (the prefix the native build links); its HEADERS are all a compile
# needs, and a macOS nacre is not buildable here.
srcdir=$PWD
rm -rf "$builddir"
mkdir -p "$builddir"
cd "$builddir"
if ! PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$HOME/.local/lib64/pkgconfig" \
	"$srcdir/configure" --host=aarch64-apple-darwin \
	CC="zig cc -target aarch64-macos" \
	CPPFLAGS="-isysroot $cache -F $cache -include $cache/nm-zig-shim.h" \
	>configure.log 2>&1; then
	echo "FAIL: configure (see $builddir/configure.log)"
	tail -20 configure.log
	exit 1
fi
grep -E '^  (compiler|TLS backend|nacre|test runner):' configure.log || true

# compile-check compiles every object and links NOTHING, so the missing
# macOS SDK never comes up. Two trees' worth: src/ (the app's TUs) and
# tests/ (every test program's objects, each program's own copies of the
# src TUs included). `-k` keeps one broken TU from hiding the rest, and
# the compiler's output goes to a FILE — never into `| head`: head exits
# after its line count and SIGPIPEs the compiler, so a TU emitting more
# errors than the shown number could be killed mid-write and report
# fewer problems than it has (a trap both pre-flights hit before).
#
# The count is read with a LOOSE pattern on purpose: with -j, a warning
# whose diagnostic does not end in a newline (zig's do not always) runs
# straight into the next `  CC` banner on the same line, so an anchored
# `^  CC` undercounts by ~40 here.
fail=0
for part in src tests; do
	log="$part-build.log"
	if make -k -C "$part" -j"$(nproc)" compile-check >"$log" 2>&1; then
		echo "OK   $part ($(grep -o '  CC  *[^ ][^ ]*\.o' "$log" | wc -l) objects)"
	else
		echo "FAIL $part (log: $builddir/$log)"
		grep -E ' error:|Error [0-9]+$' "$log" | head -10
		fail=1
	fi
done

exit $fail
