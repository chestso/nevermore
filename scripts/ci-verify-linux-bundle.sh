#!/bin/bash
# Verify a nevermore Linux bundle archive or extracted stage directory.
set -eu
input="${1:?usage: $0 ARCHIVE_OR_STAGE [EXPECTED_VERSION [EXPECTED_NACRE]]}"
expected="${2:-}"
expected_nacre="${3:-}"

tmp=""
if [ -d "$input" ]; then
	stage="${input%/}"
else
	tmp="$(mktemp -d)"
	trap 'rm -rf "$tmp"' EXIT
	tar -xzf "$input" -C "$tmp"
	stages=("$tmp"/nevermore-*/)
	[ "${#stages[@]}" -eq 1 ] || {
		echo "ERROR: expected one bundle directory in $input" >&2
		exit 1
	}
	stage="${stages[0]%/}"
fi

for file in nevermore README.md COPYING README-PORTABLE.txt \
	licenses/nacre.txt licenses/mbedtls.txt; do
	test -f "$stage/$file" || {
		echo "ERROR: bundle is missing $file" >&2
		exit 1
	}
done
if find "$stage" -name '*.so*' -print -quit | grep -q .; then
	echo "ERROR: the Linux bundle ships shared libraries" >&2
	find "$stage" -name '*.so*' >&2
	exit 1
fi

command -v readelf >/dev/null 2>&1 || {
	echo "ERROR: readelf not found - cannot audit the binary's ELF headers." >&2
	exit 1
}
if readelf -l "$stage/nevermore" | grep -q 'INTERP'; then
	echo "ERROR: the Linux bundle is dynamically linked (it has a PT_INTERP)" >&2
	exit 1
fi
if readelf -d "$stage/nevermore" | grep -q '(NEEDED)'; then
	echo "ERROR: the Linux bundle depends on shared libraries:" >&2
	readelf -d "$stage/nevermore" |
		sed -n 's/.*(NEEDED).*\[\(.*\)\]/    \1/p' >&2
	exit 1
fi
echo "  statically linked: no interpreter, no NEEDED entries"

out=$("$stage/nevermore" --version)
echo "  $out"
if [ -n "$expected" ]; then
	printf '%s\n' "$out" | grep -q "nevermore $expected (nacre " || {
		echo "ERROR: the bundle does not report nevermore $expected" >&2
		exit 1
	}
fi
if [ -n "$expected_nacre" ]; then
	printf '%s\n' "$out" | grep -q "nevermore $expected (nacre $expected_nacre; " || {
		echo "ERROR: the bundle does not name nacre $expected_nacre" >&2
		exit 1
	}
fi
