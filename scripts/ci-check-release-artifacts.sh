#!/bin/bash
# Check that every release artifact is stamped with the tag's version.
set -eu
tag="${1:?usage: $0 TAG [ARTIFACTS_DIR]}"
dir="${2:-artifacts}"
v="${tag#v}"
echo "tag $tag -> version $v"
ls -l "$dir/linux-x86_64" "$dir/macos-arm64" "$dir/windows-x86_64" \
	"$dir/tarball"
test -f "$dir/tarball/nevermore-$v.tar.gz" || {
	echo "ERROR: no nevermore-$v.tar.gz in the tarball artifact" >&2
	exit 1
}
test -n "$(ls "$dir"/linux-x86_64/nevermore-"$v"-linux-*.tar.gz 2>/dev/null)" || {
	echo "ERROR: the Linux bundle is not stamped $v" >&2
	exit 1
}
test -n "$(ls "$dir"/macos-arm64/nevermore-"$v"-macos-*.zip 2>/dev/null)" || {
	echo "ERROR: the macOS bundle is not stamped $v" >&2
	exit 1
}
test -n "$(ls "$dir"/windows-x86_64/nevermore-"$v"-windows-*.zip 2>/dev/null)" || {
	echo "ERROR: the Windows bundle is not stamped $v" >&2
	exit 1
}
stamped=$(tar xzf "$dir/tarball/nevermore-$v.tar.gz" -O "nevermore-$v/version" |
	tr -d '[:space:]')
test "$stamped" = "$v" || {
	echo "ERROR: the tarball's version file says '$stamped', the tag says '$v'" >&2
	exit 1
}
echo "  every artifact is stamped $v"
