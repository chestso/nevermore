#!/bin/sh
# zig-musl-cc.sh - C compiler wrapper for the portable Linux bundle.
#
# The Linux release bundle links musl statically, so the binary has no
# shared dependency at all: it runs on glibc and musl distributions alike,
# with no glibc version floor. Zig ships the musl libc and a clang driver,
# so one pinned zig is the whole toolchain (no system musl-gcc). Use it as
# CC for every object and archive in the bundle - mbedTLS, nacre and
# nevermore:
#
#   CC="$PWD/scripts/zig-musl-cc.sh" scripts/build-bundle-deps.sh --prefix ...
#
# The Zig target defaults to the host CPU with musl libc; set
# ZIG_MUSL_TARGET to cross-compile (e.g. aarch64-linux-musl).
#
# -g0: compile our objects without debug info (zig's bundled C runtime
# still contributes its own to the static link).
set -eu
command -v zig >/dev/null 2>&1 || {
	echo "ERROR: zig is not on PATH - the static Linux bundle needs Zig (scripts/zig-musl-cc.sh)." >&2
	exit 127
}
case "$(uname -m)" in
x86_64 | amd64) arch=x86_64 ;;
aarch64 | arm64) arch=aarch64 ;;
*) arch="$(uname -m)" ;;
esac
target="${ZIG_MUSL_TARGET:-$arch-linux-musl}"
exec zig cc -target "$target" -g0 "$@"
