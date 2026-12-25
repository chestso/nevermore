#!/bin/sh
# build-bundle-deps.sh - build the static third-party library the Linux
# release bundle links.
#
# --enable-bundle needs static archives for mbedTLS. Distro packages often
# ship no .a files, or not the version the bundle should carry, so the bundle
# job builds a pinned release into one prefix. Only archives are installed: a
# stray .so in the prefix would win over its .a at link time.
#
# The compiler is the environment's CC (CMake reads it): the Linux bundle
# build sets CC=scripts/zig-musl-cc.sh, so these archives are musl objects
# and the binary it links is fully static.
#
# Usage: scripts/build-bundle-deps.sh --prefix DIR [--work DIR] [--jobs N]
#
# After this, configure nevermore with:
#   PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/lib64/pkgconfig" \
#   CC="$PWD/scripts/zig-musl-cc.sh" \
#     ../configure --enable-release --enable-bundle --with-tls=mbedtls \
#       --host="$(uname -m)-linux-musl"

set -eu

MBEDTLS_VERSION="3.6.8"

usage() {
	echo "Usage: $0 --prefix DIR [--work DIR] [--jobs N]" >&2
	exit 2
}

PREFIX=""
WORK=""
JOBS=""
while [ $# -gt 0 ]; do
	case "$1" in
	--prefix)
		[ $# -ge 2 ] || usage
		PREFIX="$2"
		shift 2
		;;
	--work)
		[ $# -ge 2 ] || usage
		WORK="$2"
		shift 2
		;;
	--jobs)
		[ $# -ge 2 ] || usage
		JOBS="$2"
		shift 2
		;;
	-h | --help) usage ;;
	*)
		echo "ERROR: unknown argument: $1" >&2
		usage
		;;
	esac
done

[ -n "$PREFIX" ] || usage
if [ -z "$JOBS" ]; then
	if command -v nproc >/dev/null 2>&1; then
		JOBS="$(nproc)"
	else
		JOBS="4"
	fi
fi
if [ -z "$WORK" ]; then
	WORK="$(mktemp -d "${TMPDIR:-/tmp}/nevermore-bundle-deps.XXXXXX")"
fi
mkdir -p "$PREFIX" "$WORK"
PREFIX="$(cd "$PREFIX" && pwd)"
WORK="$(cd "$WORK" && pwd)"

for tool in curl tar cmake; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "ERROR: $tool is required to build the bundle dependencies" >&2
		exit 1
	fi
done

fetch() {
	url="$1"
	dest="$2"
	if [ -f "$dest" ]; then
		echo "==> Using cached $(basename "$dest")"
		return
	fi
	echo "==> Fetching $url"
	curl -fsSL "$url" -o "$dest.part"
	mv "$dest.part" "$dest"
}

echo "==> Bundle dependency prefix: $PREFIX"
echo "==> Work directory: $WORK"

# ── mbedTLS (static libraries only; nevermore's Linux TLS backend) ──
fetch "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2" \
	"$WORK/mbedtls-${MBEDTLS_VERSION}.tar.bz2"
[ -d "$WORK/mbedtls-${MBEDTLS_VERSION}" ] || tar -xf "$WORK/mbedtls-${MBEDTLS_VERSION}.tar.bz2" -C "$WORK"
rm -rf "$WORK/mbedtls-build"
cmake -S "$WORK/mbedtls-${MBEDTLS_VERSION}" -B "$WORK/mbedtls-build" \
	-DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_POSITION_INDEPENDENT_CODE=ON \
	-DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
	-DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
	-DMBEDTLS_FATAL_WARNINGS=OFF
cmake --build "$WORK/mbedtls-build" --parallel "$JOBS"
cmake --install "$WORK/mbedtls-build"

# A shared object in the prefix would make the bundle non-static.
shared="$(find "$PREFIX/lib" "$PREFIX/lib64" -type f \( -name '*.so' -o -name '*.so.*' \) 2>/dev/null || true)"
if [ -n "$shared" ]; then
	echo "ERROR: shared libraries were installed into the static prefix:" >&2
	printf '%s\n' "$shared" >&2
	exit 1
fi

echo "==> Static bundle dependencies installed under $PREFIX"
