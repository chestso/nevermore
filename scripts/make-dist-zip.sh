#!/bin/sh
# make-dist-zip.sh - assemble a release bundle of nevermore.
#
# A release bundle is a folder the user drops anywhere and runs with no
# installer, no MSYS2, no Homebrew:
#
#   nevermore-<ver>-windows-<arch>/      nevermore-<ver>-macos-<arch>/
#     nevermore.exe                        Nevermore.app/
#     <the non-system DLLs it imports>       Contents/MacOS/nevermore
#     README.md                            README.md
#     COPYING                              COPYING
#     README-PORTABLE.txt                  README-PORTABLE.txt
#     licenses/                            licenses/
#
#   nevermore-<ver>-linux-<arch>/
#     nevermore
#     README.md
#     COPYING
#     README-PORTABLE.txt
#     licenses/
#
# Windows: the .exe links nacre as a STATIC archive and uses the OS TLS
# (Schannel), so the only DLLs it can need beyond Windows' own are the
# MinGW runtime ones. They are read out of the binary's import table and
# bundled beside it - Windows looks in the executable's own directory
# first, so the folder is self-contained wherever it goes.
#
# macOS: same story in reverse - static nacre, Secure Transport, every
# dependency a system one - wrapped in a .app bundle (Info.plist, icon).
# A non-system path here means a link-time regression, so the script says
# so loudly instead of shipping a ZIP that dies on someone else's
# machine.
#
# GNU/Linux: static nacre and static mbedTLS (--enable-bundle) linked with
# musl (CC=scripts/zig-musl-cc.sh), so the binary has no shared dependency
# at all - packed as a .tar.gz. The static audit below refuses a dynamic
# binary.
#
# Usage (invoked from the top-level Makefile):
#   make dist-portable                    # pack the host platform
#   make dist-portable DIST_TARGET=windows  # pack a cross-built MinGW tree
#
# Or directly:
#   scripts/make-dist-zip.sh [BUILD_DIR] [OUTPUT_DIR] [TARGET]
#
# BUILD_DIR defaults to "build", OUTPUT_DIR to the source root, TARGET to
# the host platform. The result is nevermore-<version>-<target>-<arch>.zip
# (.tar.gz on GNU/Linux).

set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${1:-$SRC_DIR/build}"
OUTPUT_DIR="${2:-$SRC_DIR}"
TARGET="${3:-}"
OUTPUT_DIR="$(cd "$OUTPUT_DIR" && pwd)"

VERSION="$("$SRC_DIR/build-aux/git-version.sh" "$SRC_DIR" 2>/dev/null || echo "")"
[ -n "$VERSION" ] || {
	echo "ERROR: cannot determine the version ($SRC_DIR is neither a git checkout nor a tarball with a version file)" >&2
	exit 1
}

# --- Target platform --------------------------------------------------------
# From the argument (the cross-packing case) or the host. The binary's own
# format is checked below, so a wrong target cannot silently pack the wrong
# shape: it fails with "no <file> - build it first".
if [ -z "$TARGET" ]; then
	case "$(uname -s)" in
	Darwin) TARGET=macos ;;
	MINGW* | MSYS*) TARGET=windows ;;
	*) TARGET=linux ;;
	esac
fi

BIN_DIR="$BUILD_DIR/src"
case "$TARGET" in
macos)
	NAME=nevermore
	EXT=""
	;;
windows)
	NAME=nevermore
	EXT=".exe"
	;;
linux)
	NAME=nevermore
	EXT=""
	;;
*)
	echo "ERROR: unknown target '$TARGET' (linux, macos or windows)" >&2
	exit 1
	;;
esac

# libtool wraps a program in .libs/ when the link goes through it; this
# build links a plain static archive, so the direct path is the usual one.
REAL_BIN="$BIN_DIR/$NAME$EXT"
if [ ! -f "$REAL_BIN" ] && [ -f "$BIN_DIR/.libs/$NAME$EXT" ]; then
	REAL_BIN="$BIN_DIR/.libs/$NAME$EXT"
fi
[ -f "$REAL_BIN" ] || {
	echo "ERROR: no $NAME$EXT under $BIN_DIR - build it first (make -C src)." >&2
	exit 1
}

# Architecture: what the binary IS, falling back to the host (every CI
# build here is native, so the two agree).
detect_arch() {
	if command -v file >/dev/null 2>&1; then
		case "$(file -b "$REAL_BIN" 2>/dev/null || true)" in
		*arm64* | *aarch64*)
			[ "$TARGET" = macos ] && echo arm64 || echo aarch64
			return 0
			;;
		*x86-64* | *x86_64*)
			echo x86_64
			return 0
			;;
		esac
	fi
	case "$(uname -m)" in
	arm64 | aarch64) [ "$TARGET" = macos ] && echo arm64 || echo aarch64 ;;
	*) uname -m ;;
	esac
}
ARCH="$(detect_arch)"

PKG_NAME="nevermore-${VERSION}-${TARGET}-${ARCH}"
STAGE_DIR="$OUTPUT_DIR/$PKG_NAME"
if [ "$TARGET" = linux ]; then
	ARCHIVE_FILE="$OUTPUT_DIR/${PKG_NAME}.tar.gz"
else
	ARCHIVE_FILE="$OUTPUT_DIR/${PKG_NAME}.zip"
fi

echo "==> Packaging nevermore $VERSION ($TARGET $ARCH)"

rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"
cp "$REAL_BIN" "$STAGE_DIR/$NAME$EXT"
chmod 755 "$STAGE_DIR/$NAME$EXT"

# --- Docs -------------------------------------------------------------------
for doc in README.md COPYING; do
	if [ -f "$SRC_DIR/$doc" ]; then
		cp "$SRC_DIR/$doc" "$STAGE_DIR/$doc"
	fi
done
if [ -d "$SRC_DIR/licenses" ]; then
	cp -R "$SRC_DIR/licenses" "$STAGE_DIR/licenses"
fi

# --- Windows: bundle the runtime DLLs the .exe actually imports ------------
# The import table is read with objdump (any binutils reads a PE, native or
# cross), walked recursively, and every import that is not something Windows
# itself provides is resolved from the toolchain's bin dir and copied next to
# the exe: nacre is a static archive and TLS is Schannel, so what is left is
# the MinGW runtime, and only when the toolchain links it dynamically -
# Fedora's mingw64 gcc does, and the .exe then names libwinpthread-1.dll
# (nacre's archive calls pthread_once, the mutexes and thread keys), while
# MSYS2's UCRT64 gcc links the same references in statically and the ZIP
# carries nothing but the exe. The walk is the contract either way: what
# ships is what the import table says, never a guess.
#
# The filter is a case-insensitive PREFIX match, so CRYPT32.dll and
# cryptbase.dll share one word. Everything it names ships with Windows, and
# bundling it would be worse than useless: a DLL next to the exe is found
# before the OS one, so the copy in the ZIP would outlive every security
# patch the user's machine has. api-ms-win / ext-ms-win are the API sets -
# forwarders by name, the largest family of them.
if [ "$TARGET" = windows ]; then
	SYSTEM_DLLS='KERNEL32|kernelbase|NTDLL|msvcrt|ucrtbase|vcruntime|msvcp|api-ms-win|ext-ms-win|ADVAPI32|USER32|GDI32|gdi32full|win32u|SHELL32|SHLWAPI|SHCORE|ole32|COMDLG32|WS2_32|wsock32|mswsock|Secur32|SSPICLI|schannel|CRYPT32|BCRYPT|NCRYPT|cryptbase|dpapi|WINHTTP|iphlpapi|DNSAPI|wkscli|netutils|wldap32|SAMLIB|USERENV|AUTHZ|IMM32|VERSION|WINMM|MMDevApi|powrprof|PSAPI|SETUPAPI|CFGMG32|DEVOBJ|gpapi|apphelp|sechost|RPCRT4|WINSPOOL|USP10|OLEAUT32|combase|clbcat|propsys|dwmapi|dwrite|D3D|DXGI|SensApi'

	command -v objdump >/dev/null 2>&1 || {
		echo "ERROR: objdump not found - cannot read the .exe import table." >&2
		exit 1
	}

	imports() {
		objdump -p "$1" 2>/dev/null |
			awk 'toupper($1) == "DLL" && toupper($2) == "NAME:" { print $3 }' |
			sort -u
	}

	# Where a named DLL lives. $BIN_DIR first (an MSYS2 build tree keeps
	# nothing there, a cross-checkout may), then the toolchain's own bin.
	find_dll() {
		for dir in "$BIN_DIR" ${MINGW_PREFIX:+"$MINGW_PREFIX/bin"} \
			/ucrt64/bin /mingw64/bin /clang64/bin /clangarm64/bin \
			/usr/x86_64-w64-mingw32/sys-root/mingw/bin \
			/usr/i686-w64-mingw32/sys-root/mingw/bin \
			/usr/aarch64-w64-mingw32/sys-root/mingw/bin; do
			if [ -f "$dir/$1" ]; then
				printf '%s\n' "$dir/$1"
				return 0
			fi
		done
		return 1
	}

	echo "==> Bundling runtime DLLs"
	queue="$(mktemp "${TMPDIR:-/tmp}/nm-dist-queue.XXXXXX")"
	seen="$(mktemp "${TMPDIR:-/tmp}/nm-dist-seen.XXXXXX")"
	imports "$REAL_BIN" >"$queue"

	while [ -s "$queue" ]; do
		name="$(head -1 "$queue")"
		tail -n +2 "$queue" >"$queue.tmp" && mv "$queue.tmp" "$queue"
		[ -n "$name" ] || continue
		if echo "$name" | grep -iqE "^($SYSTEM_DLLS)"; then
			continue
		fi
		if grep -qxF "$name" "$seen" 2>/dev/null; then
			continue
		fi
		echo "$name" >>"$seen"
		path="$(find_dll "$name")" || {
			echo "ERROR: $name is imported but was not found next to the toolchain's bin dirs." >&2
			echo "  the ZIP would not run on a machine without MSYS2 - refusing to ship it." >&2
			exit 1
		}
		cp "$path" "$STAGE_DIR/"
		echo "  bundled: $name ($(basename "$(dirname "$path")"))"
		imports "$path" >>"$queue"
	done

	rm -f "$queue" "$seen" "$queue.tmp"
fi

# --- macOS: a .app bundle that needs nothing we are not shipping -----------
if [ "$TARGET" = macos ]; then
	echo "==> Assembling Nevermore.app"
	APP_DIR="$STAGE_DIR/Nevermore.app"
	mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"
	mv "$STAGE_DIR/$NAME" "$APP_DIR/Contents/MacOS/$NAME"
	BUNDLED_BIN="$APP_DIR/Contents/MacOS/$NAME"

	cat >"$APP_DIR/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>
    <string>nevermore</string>
    <key>CFBundleDisplayName</key>
    <string>Nevermore</string>
    <key>CFBundleIdentifier</key>
    <string>so.chestso.nevermore</string>
    <key>CFBundleVersion</key>
    <string>${VERSION}</string>
    <key>CFBundleShortVersionString</key>
    <string>${VERSION}</string>
    <key>CFBundleExecutable</key>
    <string>nevermore</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleIconFile</key>
    <string>nevermore.icns</string>
    <key>LSMinimumSystemVersion</key>
    <string>11.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST
	echo "APPL????" >"$APP_DIR/Contents/PkgInfo"

	# Generate .icns from SVG if tools are available, else skip.
	if command -v rsvg-convert >/dev/null 2>&1 && command -v iconutil >/dev/null 2>&1; then
		echo "==> Generating app icon"
		ICONSET="$APP_DIR/Contents/Resources/icon.iconset"
		mkdir -p "$ICONSET"
		for size in 16 32 64 128 256 512; do
			rsvg-convert -w "$size" -h "$size" "$SRC_DIR/icons/nevermore.svg" \
				-o "$ICONSET/icon_${size}x${size}.png"
		done
		iconutil -c icns "$ICONSET" -o "$APP_DIR/Contents/Resources/nevermore.icns"
		rm -rf "$ICONSET"
	else
		echo "  WARNING: rsvg-convert or iconutil not found - skipping icon"
	fi

	echo "==> Checking the binary links only system libraries"
	# LC_LOAD_*_DYLIB commands, not `otool -L` columns: a library path with
	# a space in it survives the awk-free read. Audit the bundled copy -
	# the bytes that go into the ZIP.
	deps="$(otool -l "$BUNDLED_BIN" |
		awk '$1 == "cmd" { want = ($2 ~ /^LC_(LOAD|LOAD_WEAK|REEXPORT|LOAD_UPWARD|LAZY_LOAD)_DYLIB$/) }
		     want && $1 == "name" { sub(/^[[:space:]]*name /, ""); sub(/ \(offset [0-9]+\)$/, ""); print; want = 0 }')"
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
		echo "ERROR: the macOS binary links a non-system library:$bad" >&2
		echo "  nevermore's only dependency is nacre, which links as a static" >&2
		echo "  archive, and its TLS is the OS's. Something changed: bundle the" >&2
		echo "  library here (see the Windows branch) or undo the change." >&2
		exit 1
	fi

	# Nothing here edits the Mach-O, so the linker's ad-hoc signature is
	# intact; sign and verify anyway so the bytes that enter the ZIP are
	# the bytes that were checked.
	codesign --force --sign - "$BUNDLED_BIN"
	codesign --verify --strict "$BUNDLED_BIN"
	echo "  system libraries only"
fi

# --- Linux: the binary is fully static (musl) -------------------------------
if [ "$TARGET" = linux ]; then
	echo "==> Checking the binary is fully static"
	command -v readelf >/dev/null 2>&1 || {
		echo "ERROR: readelf not found - cannot audit the binary's ELF headers." >&2
		exit 1
	}
	if readelf -l "$STAGE_DIR/$NAME" | grep -q 'INTERP'; then
		echo "ERROR: the Linux binary is dynamically linked (it has a PT_INTERP)." >&2
		echo "  The portable Linux bundle is fully static (musl): build mbedTLS," >&2
		echo "  nacre and nevermore with CC=scripts/zig-musl-cc.sh and configure" >&2
		echo "  --enable-release --enable-bundle --with-tls=mbedtls" >&2
		echo "  --host=\$(uname -m)-linux-musl." >&2
		exit 1
	fi
	if readelf -d "$STAGE_DIR/$NAME" | grep -q '(NEEDED)'; then
		echo "ERROR: the Linux binary depends on shared libraries:" >&2
		readelf -d "$STAGE_DIR/$NAME" |
			sed -n 's/.*(NEEDED).*\[\(.*\)\]/    \1/p' >&2
		echo "  Build it with CC=scripts/zig-musl-cc.sh (static musl)." >&2
		exit 1
	fi
	echo "  statically linked: no interpreter, no NEEDED entries"
fi

# --- README ----------------------------------------------------------------
echo "==> Writing README-PORTABLE.txt"
if [ "$TARGET" = linux ]; then
	cat >"$STAGE_DIR/README-PORTABLE.txt" <<'README'
nevermore (Linux portable)
==========================

A statically linked build of nevermore for Linux (x86_64): no package
manager, no build tools, no glibc. Extract the tarball anywhere and run it
from a terminal:

  ./nevermore-<ver>-linux-x86_64/nevermore --version
  ./nevermore-<ver>-linux-x86_64/nevermore           interactive chat
  ./nevermore-<ver>-linux-x86_64/nevermore ask "explain this repo"

To install the latest release for the current user instead:
  curl -fsSL https://chest.so/nevermore/install.sh | sh

Add the folder to PATH (or symlink nevermore somewhere on it) and `nevermore`
works from anywhere.

Keys: set OLLAMA_API_KEY / OPENAI_API_KEY /
OPENROUTER_API_KEY / OPENCODE_API_KEY, or put one
`machine <name> password <secret>` line per provider in ~/.authinfo.
`ollama:local` - the default - needs no key at all.

Files nevermore writes:
  ~/.config/nevermore/config            your settings, if you make any
  ~/.local/state/nevermore/             the chat's own settings, history
To uninstall: delete this folder and those two, if you want them gone.

The binary is fully static (musl libc): it needs no system library at all,
so it runs on glibc and musl distributions alike, with no glibc version
floor - the kernel is the only requirement. nacre and mbedTLS are linked
in, and TLS is mbedTLS. Third-party notices are in licenses/.
README
elif [ "$TARGET" = windows ]; then
	cat >"$STAGE_DIR/README-PORTABLE.txt" <<'README'
nevermore (Windows portable)
============================

A self-contained build of nevermore: no MSYS2, no installer, nothing to
configure. Extract this folder anywhere and run it from any terminal.

  nevermore.exe --version
  nevermore.exe                      interactive chat
  nevermore.exe ask "explain this repo"

To install the latest release for the current user instead (PowerShell):
  irm https://chest.so/nevermore/install.ps1 | iex

Add the folder to PATH (or make a shortcut to nevermore.exe) and `nevermore`
works from PowerShell, cmd, or Windows Terminal.

Keys: set OLLAMA_API_KEY / OPENAI_API_KEY /
OPENROUTER_API_KEY / OPENCODE_API_KEY, or put one
`machine <name> password <secret>` line per provider in %USERPROFILE%\.authinfo.
`ollama:local` - the default - needs no key at all.

Files nevermore writes:
  %USERPROFILE%\.config\nevermore\config    your settings, if you make any
  %LOCALAPPDATA%\nevermore\                 the chat's own settings, history
To uninstall: delete this folder, and those two if you want them gone.

The .exe needs only what Windows itself ships: the TLS stack (Schannel), the
socket stack (Winsock), the UCRT and the Win32 files it calls. If a MinGW
runtime DLL sits beside it (libwinpthread-1.dll), that is the one library the
build could not resolve from Windows - Windows looks in the executable's own
folder before anywhere else, so leave it where it is. A build whose toolchain
links that runtime in statically ships without it. Third-party notices are in
licenses/.
README
else
	cat >"$STAGE_DIR/README-PORTABLE.txt" <<'README'
nevermore (macOS portable)
==========================

A self-contained Nevermore.app: no Homebrew, no installer. Extract the ZIP
anywhere. nevermore is a terminal program, so run it from a terminal:

  /path/to/Nevermore.app/Contents/MacOS/nevermore --version
  /path/to/Nevermore.app/Contents/MacOS/nevermore           interactive chat
  /path/to/Nevermore.app/Contents/MacOS/nevermore ask "explain this repo"

To install the latest release for the current user instead:
  curl -fsSL https://chest.so/nevermore/install.sh | sh

To put it on PATH:

  ln -s /path/to/Nevermore.app/Contents/MacOS/nevermore ~/.local/bin/nevermore

First launch: the app is ad-hoc signed, not notarized, so macOS quarantines
it after a browser download. If Gatekeeper refuses it, open System Settings
> Privacy & Security and click "Open Anyway", or clear the quarantine flag
yourself:

  xattr -dr com.apple.quarantine /path/to/Nevermore.app

Keys: set OLLAMA_API_KEY / OPENAI_API_KEY /
OPENROUTER_API_KEY / OPENCODE_API_KEY, or put one
`machine <name> password <secret>` line per provider in ~/.authinfo.
`ollama:local` - the default - needs no key at all.

Files nevermore writes:
  ~/.config/nevermore/config            your settings, if you make any
  ~/.local/state/nevermore/             the chat's own settings, history
To uninstall: delete Nevermore.app and those two, if you want them gone.

The binary links nothing outside /usr/lib and /System/Library: nacre is
statically linked and TLS is the OS's Secure Transport. Third-party notices
are in licenses/.
README
fi

# --- Archive ---------------------------------------------------------------
if [ "$TARGET" = linux ]; then
	echo "==> Creating tarball: $(basename "$ARCHIVE_FILE")"
	rm -f "$ARCHIVE_FILE"
	tar -czf "$ARCHIVE_FILE" -C "$OUTPUT_DIR" "$PKG_NAME"
else
	echo "==> Creating ZIP: $(basename "$ARCHIVE_FILE")"
	rm -f "$ARCHIVE_FILE"
	if command -v zip >/dev/null 2>&1; then
		(cd "$OUTPUT_DIR" && zip -q -r -9 "$(basename "$ARCHIVE_FILE")" "$PKG_NAME")
	elif command -v 7z >/dev/null 2>&1 && 7z >/dev/null 2>&1; then
		# MSYS2's /usr/bin/7z is a wrapper script; use it only when it runs.
		(cd "$OUTPUT_DIR" && 7z a -tzip -mx=9 "$(basename "$ARCHIVE_FILE")" "$PKG_NAME" >/dev/null)
	elif [ -x /usr/lib/p7zip/7z ] || [ -x /usr/lib/p7zip/7z.exe ]; then
		p7z=/usr/lib/p7zip/7z
		[ -x "$p7z" ] || p7z=/usr/lib/p7zip/7z.exe
		(cd "$OUTPUT_DIR" && "$p7z" a -tzip -mx=9 "$(cygpath -w "$(basename "$ARCHIVE_FILE")" 2>/dev/null || echo "$(basename "$ARCHIVE_FILE")")" "$PKG_NAME" >/dev/null)
	else
		echo "ERROR: neither zip nor 7z found - cannot create the ZIP" >&2
		echo "  (the staged folder is left at $STAGE_DIR)" >&2
		exit 1
	fi
fi

rm -rf "$STAGE_DIR"

echo "==> Done: $ARCHIVE_FILE"
echo "    Size: $(du -h "$ARCHIVE_FILE" | cut -f1)"
