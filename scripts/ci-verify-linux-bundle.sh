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

needed=$(readelf -d "$stage/nevermore" |
	sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
bad=""
while IFS= read -r dep; do
	[ -n "$dep" ] || continue
	case "$dep" in
	libc.so.6 | libm.so.6 | libgcc_s.so.1 | libpthread.so.0 | librt.so.1 | libdl.so.2) ;;
	*) bad="$bad
    $dep" ;;
	esac
done <<EOF
$needed
EOF
if [ -n "$bad" ]; then
	echo "ERROR: the Linux bundle links a library the bundle does not ship:$bad" >&2
	exit 1
fi
echo "  links only the system C runtime:"
printf '%s\n' "$needed" | sed 's/^/    /'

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
