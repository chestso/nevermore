#!/bin/sh
# install.sh — install the latest nevermore release bundle for the current user.
#
# Usage:
#   curl -fsSL https://chest.so/nevermore/install.sh | sh
#   sh install.sh [--version vX.Y.Z] [--prefix DIR] [--app-dir DIR]
#                 [--uninstall]
#
# Linux installs the relocatable bundle under $HOME/.local/opt/nevermore and
# links $HOME/.local/bin/nevermore. macOS installs Nevermore.app into
# /Applications (or ~/Applications) and links $HOME/.local/bin/nevermore.
#
# Environment overrides:
#   NEVERMORE_VERSION        release tag to install (default: latest release)
#   NEVERMORE_PREFIX         Linux install directory
#   NEVERMORE_APP_DIR        macOS application directory
#   NEVERMORE_BIN_DIR        directory for the nevermore launcher (default: ~/.local/bin)
#   NEVERMORE_UNINSTALL=1    remove the installed files
#   NEVERMORE_DOWNLOAD_BASE  base URL holding the release assets and SHA256SUMS

set -eu

say() { printf '==> %s\n' "$*"; }
warn() { printf 'nevermore-install: warning: %s\n' "$*" >&2; }
die() {
	printf 'nevermore-install: error: %s\n' "$*" >&2
	exit 1
}

have() { command -v "$1" >/dev/null 2>&1; }

http_get() {
	# http_get URL OUTFILE
	if have curl; then
		curl -fsSL --retry 3 -o "$2" "$1"
	elif have wget; then
		wget -q -O "$2" "$1"
	else
		die "curl or wget is required"
	fi
}

latest_tag() {
	if have curl; then
		effective=$(curl -fsSLI -o /dev/null -w '%{url_effective}' \
			https://github.com/chestso/nevermore/releases/latest) ||
			die "could not resolve the latest release"
		tag=${effective##*/}
	elif have wget; then
		tag=$(wget -q -O - \
			https://api.github.com/repos/chestso/nevermore/releases/latest |
			sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p' | head -1)
	else
		die "curl or wget is required"
	fi
	case "$tag" in
	v[0-9]*) ;;
	*) die "could not determine the latest release tag (got '$tag')" ;;
	esac
	printf '%s' "$tag"
}

sha256_of() {
	if have sha256sum; then
		sha256sum "$1" | awk '{ print $1 }'
	elif have shasum; then
		shasum -a 256 "$1" | awk '{ print $1 }'
	elif have openssl; then
		openssl dgst -sha256 "$1" | awk '{ print $NF }'
	else
		return 1
	fi
}

usage() {
	cat <<'EOF'
Install the latest nevermore release bundle for the current user.

Usage:
  curl -fsSL https://chest.so/nevermore/install.sh | sh
  sh install.sh [options]

Options:
  --version TAG      release tag to install (default: latest release)
  --prefix DIR       Linux install directory (default: ~/.local/opt/nevermore)
  --app-dir DIR      macOS application directory (default: /Applications,
                     or ~/Applications when /Applications is not writable)
  --uninstall        remove the installed files
  -h, --help         show this help

Pass options through a pipe as: curl -fsSL ... | sh -s -- --version vX.Y.Z
Environment: NEVERMORE_VERSION, NEVERMORE_PREFIX, NEVERMORE_APP_DIR,
NEVERMORE_BIN_DIR, NEVERMORE_UNINSTALL, NEVERMORE_DOWNLOAD_BASE.
EOF
}

version=${NEVERMORE_VERSION:-}
prefix=${NEVERMORE_PREFIX:-}
app_dir=${NEVERMORE_APP_DIR:-}
bin_dir=${NEVERMORE_BIN_DIR:-$HOME/.local/bin}
uninstall=0
case "${NEVERMORE_UNINSTALL:-0}" in 1 | true | yes) uninstall=1 ;; esac

while [ $# -gt 0 ]; do
	case "$1" in
	--version)
		[ $# -ge 2 ] || die "--version needs a value"
		version=$2
		shift 2
		;;
	--version=*)
		version=${1#*=}
		shift
		;;
	--prefix)
		[ $# -ge 2 ] || die "--prefix needs a value"
		prefix=$2
		shift 2
		;;
	--prefix=*)
		prefix=${1#*=}
		shift
		;;
	--app-dir)
		[ $# -ge 2 ] || die "--app-dir needs a value"
		app_dir=$2
		shift 2
		;;
	--app-dir=*)
		app_dir=${1#*=}
		shift
		;;
	--uninstall)
		uninstall=1
		shift
		;;
	-h | --help)
		usage
		exit 0
		;;
	*)
		die "unknown option: $1 (try --help)"
		;;
	esac
done

os=$(uname -s)
arch_raw=$(uname -m)
case "$os" in
Linux)
	platform=linux
	case "$arch_raw" in
	x86_64 | amd64) arch=x86_64 ;;
	*) die "no Linux bundle for architecture $arch_raw (x86_64 only); build from source" ;;
	esac
	;;
Darwin)
	platform=macos
	case "$arch_raw" in
	arm64 | aarch64) arch=arm64 ;;
	*) die "no macOS bundle for architecture $arch_raw (Apple Silicon only); build from source" ;;
	esac
	;;
*)
	die "unsupported operating system: $os (Windows users run install.ps1 in PowerShell)"
	;;
esac

if [ "$platform" = macos ]; then
	if [ -z "$app_dir" ]; then
		if [ -d /Applications/Nevermore.app ]; then
			app_dir=/Applications
		elif [ -d "$HOME/Applications/Nevermore.app" ]; then
			app_dir=$HOME/Applications
		elif [ -w /Applications ]; then
			app_dir=/Applications
		else
			app_dir=$HOME/Applications
		fi
	fi
else
	[ -n "$prefix" ] || prefix=$HOME/.local/opt/nevermore
fi

if [ "$uninstall" -eq 1 ]; then
	if [ "$platform" = linux ]; then
		rm -rf "$prefix"
		rm -f "$bin_dir/nevermore" 2>/dev/null || true
		say "Removed $prefix"
		say "Your configuration in ${XDG_CONFIG_HOME:-$HOME/.config}/nevermore and ${XDG_STATE_HOME:-$HOME/.local/state}/nevermore is untouched"
	else
		rm -rf "$app_dir/Nevermore.app"
		rm -f "$bin_dir/nevermore" 2>/dev/null || true
		say "Removed $app_dir/Nevermore.app"
		say "Your configuration in ${XDG_CONFIG_HOME:-$HOME/.config}/nevermore and ${XDG_STATE_HOME:-$HOME/.local/state}/nevermore is untouched"
	fi
	exit 0
fi

if [ -n "$version" ]; then
	case "$version" in
	v*) tag=$version ;;
	*) tag=v$version ;;
	esac
else
	tag=$(latest_tag)
fi
ver=${tag#v}
asset="nevermore-$ver-$platform-$arch"
if [ "$platform" = linux ]; then
	asset="$asset.tar.gz"
else
	asset="$asset.zip"
fi
base=${NEVERMORE_DOWNLOAD_BASE:-https://github.com/chestso/nevermore/releases/download/$tag}
base=${base%/}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/nevermore-install.XXXXXX")
trap 'rm -rf "$tmp"' 0
trap 'exit 1' 1 2 3 15

say "nevermore $tag ($platform-$arch)"
say "Downloading $base/$asset"
http_get "$base/$asset" "$tmp/$asset" ||
	die "failed to download $asset from $base (no $platform-$arch bundle in $tag?)"
[ -s "$tmp/$asset" ] || die "empty download: $asset"

if http_get "$base/SHA256SUMS" "$tmp/SHA256SUMS" 2>/dev/null; then
	want=$(awk -v f="$asset" '$2 == f || $2 == ("*" f) { print $1; exit }' "$tmp/SHA256SUMS")
	[ -n "$want" ] || die "SHA256SUMS has no entry for $asset"
	if got=$(sha256_of "$tmp/$asset"); then
		[ "$got" = "$want" ] || die "checksum mismatch for $asset"
		say "Checksum verified"
	else
		warn "no sha256 tool found; skipping checksum verification"
	fi
else
	warn "no SHA256SUMS in $tag; skipping checksum verification"
fi

if [ "$platform" = linux ]; then
	case "$prefix" in
	/*) ;;
	*) die "install prefix must be an absolute path: $prefix" ;;
	esac
	case "$prefix" in
	/ | /usr | /usr/local | "$HOME") die "refusing to install into $prefix" ;;
	esac

	say "Extracting $asset"
	mkdir -p "$tmp/stage"
	tar -xzf "$tmp/$asset" -C "$tmp/stage"
	src=""
	for candidate in "$tmp/stage"/*; do
		if [ -d "$candidate" ]; then
			src=$candidate
			break
		fi
	done
	[ -n "$src" ] || die "unexpected archive layout in $asset"
	mkdir -p "$(dirname "$prefix")" || die "cannot create $(dirname "$prefix")"
	if ! rm -rf "$prefix" 2>/dev/null; then
		die "cannot replace $prefix (check permissions or use --prefix)"
	fi
	mv "$src" "$prefix"
	say "Installed to $prefix"

	mkdir -p "$bin_dir"
	ln -sf "$prefix/nevermore" "$bin_dir/nevermore"
	say "Linked $bin_dir/nevermore -> $prefix/nevermore"

	case ":${PATH:-}:" in
	*":$bin_dir:"*) ;;
	*) say "Add $bin_dir to PATH: export PATH=\"$bin_dir:\$PATH\"" ;;
	esac
	say "Run: nevermore"
else
	say "Extracting $asset"
	mkdir -p "$tmp/stage"
	if have ditto; then
		ditto -xk "$tmp/$asset" "$tmp/stage"
	elif have unzip; then
		unzip -q "$tmp/$asset" -d "$tmp/stage"
	else
		die "unzip or ditto is required"
	fi
	app=$(find "$tmp/stage" -name Nevermore.app -type d -prune | head -1)
	[ -n "$app" ] || die "no Nevermore.app in $asset"
	mkdir -p "$app_dir" || die "cannot create $app_dir"
	if ! rm -rf "$app_dir/Nevermore.app" 2>/dev/null; then
		die "cannot replace $app_dir/Nevermore.app (check permissions or use --app-dir)"
	fi
	mv "$app" "$app_dir/Nevermore.app"
	say "Installed $app_dir/Nevermore.app"

	# nevermore resolves nothing relative to its executable, so a link into
	# the app bundle is enough.
	mkdir -p "$bin_dir"
	ln -sf "$app_dir/Nevermore.app/Contents/MacOS/nevermore" "$bin_dir/nevermore"
	say "Linked $bin_dir/nevermore -> $app_dir/Nevermore.app/Contents/MacOS/nevermore"

	case ":${PATH:-}:" in
	*":$bin_dir:"*) ;;
	*) say "Add $bin_dir to PATH: export PATH=\"$bin_dir:\$PATH\"" ;;
	esac
	say "Run: nevermore"
fi
