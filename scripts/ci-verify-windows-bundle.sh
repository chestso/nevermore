#!/bin/bash
# Verify a nevermore Windows bundle archive or extracted stage.
set -eu
input="${1:?usage: $0 ARCHIVE_OR_STAGE [DEST] [EXPECTED_VERSION [EXPECTED_NACRE]]}"
dest="${2:-}"
expected="${3:-}"
expected_nacre="${4:-}"

if [ -d "$input" ]; then
	stage="${input%/}"
else
	if [ -z "$dest" ]; then
		dest="$(mktemp -d)"
		trap 'rm -rf "$dest"' EXIT
	fi
	mkdir -p "$dest"
	unzip -q "$input" -d "$dest"
	stages=("$dest"/nevermore-*/)
	[ "${#stages[@]}" -eq 1 ] || {
		echo "ERROR: expected one bundle directory in $input" >&2
		exit 1
	}
	stage="${stages[0]%/}"
fi

exe="$stage/nevermore.exe"
for file in "$exe" "$stage/README.md" "$stage/COPYING" \
	"$stage/README-PORTABLE.txt" "$stage/licenses/nacre.txt" \
	"$stage/licenses/mbedtls.txt"; do
	test -f "$file" || {
		echo "ERROR: bundle is missing $file" >&2
		exit 1
	}
done
echo "  the bundle:"
ls -l "$stage" | sed 's/^/    /'

# Windows resolves an executable's imports from its own directory first, so a
# PATH holding nothing but System32 proves the bundle is self-contained:
# whatever it does not provide has to come from Windows. System32 has its own
# timeout.exe, so name the coreutils one outright.
timeout_bin=$(command -v timeout)
test -n "$timeout_bin"
system32="$(cygpath -u "${SYSTEMROOT:-C:\\Windows}")/System32"
if ! out=$(cd "$stage" && PATH="$system32" "$timeout_bin" 60 "$exe" --version); then
	echo "ERROR: the packaged nevermore.exe did not start with only $system32 on PATH" >&2
	exit 1
fi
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
