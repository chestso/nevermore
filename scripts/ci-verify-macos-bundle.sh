#!/bin/bash
# Verify a nevermore macOS bundle archive or extracted stage and print the
# app path.
set -eu
input="${1:?usage: $0 ARCHIVE_OR_STAGE [DEST] [EXPECTED_VERSION [EXPECTED_NACRE]]}"
dest="${2:-}"
expected="${3:-}"
expected_nacre="${4:-}"

if [ -d "$input" ]; then
	if [ -d "$input/Nevermore.app" ]; then
		stage="${input%/}"
		app="$stage/Nevermore.app"
	else
		app="${input%/}"
		stage="$(dirname "$app")"
	fi
else
	if [ -z "$dest" ]; then
		dest="$(mktemp -d)"
		trap 'rm -rf "$dest"' EXIT
	fi
	mkdir -p "$dest"
	ditto -x -k "$input" "$dest"
	stages=("$dest"/nevermore-*/)
	[ "${#stages[@]}" -eq 1 ] || {
		echo "ERROR: expected one bundle directory in $input" >&2
		exit 1
	}
	stage="${stages[0]%/}"
	app="$stage/Nevermore.app"
fi

bin="$app/Contents/MacOS/nevermore"
for file in "$bin" "$app/Contents/Info.plist" \
	"$app/Contents/Resources/nevermore.icns" \
	"$stage/README.md" "$stage/COPYING" "$stage/README-PORTABLE.txt" \
	"$stage/licenses/nacre.txt" "$stage/licenses/mbedtls.txt"; do
	test -f "$file" || {
		echo "ERROR: bundle is missing $file" >&2
		exit 1
	}
done

# Every load command must be a system one — the same rule the packing
# script applies, checked on the bytes that shipped.
deps=$(otool -l "$bin" |
	awk '$1 == "cmd" { want = ($2 ~ /^LC_(LOAD|LOAD_WEAK|REEXPORT|LOAD_UPWARD|LAZY_LOAD)_DYLIB$/) }
	     want && $1 == "name" { sub(/^[[:space:]]*name /, ""); sub(/ \(offset [0-9]+\)$/, ""); print; want = 0 }')
bad=""
while IFS= read -r dep; do
	[ -n "$dep" ] || continue
	case "$dep" in
	/usr/lib/* | /System/Library/* | /usr/lib/swift/*) ;;
	*) bad="$bad
    $dep" ;;
	esac
done <<EOF
$deps
EOF
if [ -n "$bad" ]; then
	echo "ERROR: the macOS bundle links a non-system library:$bad" >&2
	exit 1
fi
echo "  links only system libraries:" >&2
printf '%s\n' "$deps" | sed 's/^/    /' >&2

codesign --verify --strict "$bin"
out=$("$bin" --version)
echo "  $out" >&2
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
printf '%s\n' "$app"
