#!/bin/bash
# Test scripts/install.sh against the bundle built in this job, using a
# file:// download base so the test needs no network. Installs into a temp
# directory, checks the installed files and binary, uninstalls, and checks
# that a tampered checksum is rejected.
set -eu

archive="${1:?usage: $0 BUNDLE_ARCHIVE}"
name="$(basename "$archive")"
case "$name" in
nevermore-*-linux-*.tar.gz) platform=linux ;;
nevermore-*-macos-*.zip) platform=macos ;;
*)
	echo "ERROR: unexpected bundle name: $name" >&2
	exit 1
	;;
esac
version="${name#nevermore-}"
version="${version%-"$platform"-*}"
[ -n "$version" ] && [ "$version" != "$name" ] || {
	echo "ERROR: could not parse the version from $name" >&2
	exit 1
}

if command -v sha256sum >/dev/null 2>&1; then
	sha256() { sha256sum "$1" | awk '{ print $1 }'; }
else
	sha256() { shasum -a 256 "$1" | awk '{ print $1 }'; }
fi

dir="$(mktemp -d)"
trap 'rm -rf "$dir"' EXIT
cp "$archive" "$dir/$name"
printf '%s  %s\n' "$(sha256 "$dir/$name")" "$name" >"$dir/SHA256SUMS"

export NEVERMORE_VERSION="v$version"
export NEVERMORE_DOWNLOAD_BASE="file://$dir"
export NEVERMORE_BIN_DIR="$dir/bin"
if [ "$platform" = linux ]; then
	prefix="$dir/prefix"
	export NEVERMORE_PREFIX="$prefix"
else
	app_dir="$dir/Applications"
	export NEVERMORE_APP_DIR="$app_dir"
fi

# Pipe the script in, as the one-liner does, to prove it does not read stdin.
# Pass the version as an option to exercise the option parser too.
cat scripts/install.sh | sh -s -- --version "$NEVERMORE_VERSION"

launcher="$dir/bin/nevermore"
[ -x "$launcher" ] || {
	echo "ERROR: $launcher was not installed" >&2
	exit 1
}
out="$("$launcher" --version 2>&1)" || {
	echo "ERROR: installed nevermore failed to start: $out" >&2
	exit 1
}
case "$out" in
*"$version"*) ;;
*)
	echo "ERROR: installed nevermore reports '$out', expected $version" >&2
	exit 1
	;;
esac
echo "installed nevermore reports: $out"

if [ "$platform" = linux ]; then
	[ -f "$prefix/nevermore" ] || {
		echo "ERROR: $prefix/nevermore missing after install" >&2
		exit 1
	}
	[ -f "$prefix/README-PORTABLE.txt" ] || {
		echo "ERROR: README-PORTABLE.txt missing under $prefix" >&2
		exit 1
	}
	[ -f "$prefix/licenses/mbedtls.txt" ] || {
		echo "ERROR: third-party notices missing under $prefix" >&2
		exit 1
	}
else
	[ -f "$app_dir/Nevermore.app/Contents/Info.plist" ] || {
		echo "ERROR: Nevermore.app was not installed" >&2
		exit 1
	}
	[ -f "$app_dir/Nevermore.app/Contents/MacOS/nevermore" ] || {
		echo "ERROR: Nevermore.app has no nevermore binary" >&2
		exit 1
	}
fi

export NEVERMORE_UNINSTALL=1
cat scripts/install.sh | sh
if [ "$platform" = linux ]; then
	[ ! -e "$prefix" ] || {
		echo "ERROR: uninstall left $prefix" >&2
		exit 1
	}
else
	[ ! -e "$app_dir/Nevermore.app" ] || {
		echo "ERROR: uninstall left Nevermore.app" >&2
		exit 1
	}
fi
[ ! -e "$launcher" ] || {
	echo "ERROR: uninstall left the launcher" >&2
	exit 1
}

# A tampered checksum must abort the install before anything is written.
bad="$dir/bad"
bad_prefix="$dir/bad-prefix"
mkdir -p "$bad"
cp "$dir/$name" "$bad/$name"
printf '0000000000000000000000000000000000000000000000000000000000000000  %s\n' "$name" >"$bad/SHA256SUMS"
export NEVERMORE_UNINSTALL=0 NEVERMORE_DOWNLOAD_BASE="file://$bad"
if [ "$platform" = linux ]; then
	export NEVERMORE_PREFIX="$bad_prefix"
else
	export NEVERMORE_APP_DIR="$dir/bad-Applications"
fi
if cat scripts/install.sh | sh 2>"$dir/bad.err"; then
	echo "ERROR: installer accepted a checksum mismatch" >&2
	exit 1
fi
grep -q 'checksum mismatch' "$dir/bad.err" || {
	echo "ERROR: tampered install did not fail on the checksum:" >&2
	cat "$dir/bad.err" >&2
	exit 1
}
[ ! -e "$bad_prefix" ] && [ ! -e "$dir/bad-Applications/Nevermore.app" ] || {
	echo "ERROR: tampered install wrote files" >&2
	exit 1
}

echo "installer test passed"
