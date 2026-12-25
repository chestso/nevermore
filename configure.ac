AC_PREREQ([2.69])
AC_INIT([nevermore],
        m4_esyscmd_s([cat version 2>/dev/null || echo "0.0.0-unknown"]),
        [https://codeberg.org/thomasc/nevermore/issues])
AC_CONFIG_SRCDIR([src/nevermore.c])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIR([m4])

AM_INIT_AUTOMAKE([1.14 foreign subdir-objects -Wall -Werror])
AM_SILENT_RULES([yes])

AC_CANONICAL_HOST

dnl Detect target platform
case "$host_os" in
  mingw*|msys*) host_windows=yes ;;
  darwin*)      host_macos=yes ;;
  *)            host_windows=no; host_macos=no ;;
esac
AM_CONDITIONAL([HOST_WINDOWS], [test "x$host_windows" = "xyes"])
AM_CONDITIONAL([HOST_MACOS], [test "x$host_macos" = "xyes"])

dnl Build identity for the User-Agent, the --version line and the TUI
dnl banner (src/identity.h): the TARGET, not the build machine. The OS
dnl label is the canonical triple's own word, not `uname` — so a GNU
dnl system on the Linux kernel reads GNU/Linux (`linux-gnu`, the
dnl autotools/glibc case), a musl target reads Linux, and the
dnl mingw/msys targets read Windows. The CPU is canonicalized to the
dnl GNU spelling (config.guess already says aarch64 for Apple Silicon;
dnl the arm64 branch is belt-and-braces for other guessers).
case "$host_os" in
  linux-gnu*)   nm_identity_os="GNU/Linux" ;;
  linux*)       nm_identity_os="Linux" ;;
  mingw*|msys*) nm_identity_os="Windows" ;;
  darwin*)      nm_identity_os="macOS" ;;
  *)            nm_identity_os="$host_os" ;;
esac
case "$host_cpu" in
  amd64) nm_identity_arch="x86_64" ;;
  arm64) nm_identity_arch="aarch64" ;;
  *)     nm_identity_arch="$host_cpu" ;;
esac
AC_DEFINE_UNQUOTED([NM_BUILD_OS], ["$nm_identity_os"],
                   [target OS label for the identity strings])
AC_DEFINE_UNQUOTED([NM_BUILD_ARCH], ["$nm_identity_arch"],
                   [target CPU label for the identity strings])

dnl A cross build FOR WINDOWS: the target is MinGW while the machine
dnl doing the build is not Windows at all. Autoconf's `cross_compiling`
dnl is NOT the test — it stays "maybe" until an AC_RUN_IFELSE settles it,
dnl and this configure never runs one, so a Windows cross tree would
dnl keep reporting "maybe". The build and host OSes are the two facts.
dnl (An MSYS2 tree configured with a plain ./configure, and one given
dnl --host, are both native: the build OS is Windows either way.)
case "$build_os" in
  mingw*|msys*|cygwin*) build_windows=yes ;;
  *) build_windows=no ;;
esac
cross_windows=no
if test "x$host_windows" = "xyes" && test "x$build_windows" = "xno"; then
  cross_windows=yes
fi
AM_CONDITIONAL([CROSS_WINDOWS], [test "x$cross_windows" = "xyes"])

dnl Recompute the version at configure time so a rebuild after new commits
dnl picks up the current version without needing to re-run autoreconf. Falls
dnl back to PACKAGE_VERSION (set at autoreconf time via m4_esyscmd_s above)
dnl for tarball builds where build-aux/git-version.sh has nothing to read.
NEVERMORE_VERSION=`"$srcdir/build-aux/git-version.sh" "$srcdir" 2>/dev/null`
AS_IF([test -z "$NEVERMORE_VERSION"],
      [NEVERMORE_VERSION="$PACKAGE_VERSION"])
AC_SUBST([NEVERMORE_VERSION])
AC_MSG_NOTICE([nevermore version: $NEVERMORE_VERSION])

dnl Derive the automake VERSION (and thus the dist tarball name and the
dnl PACKAGE_VERSION/VERSION macros in config.h) from the version recomputed
dnl above. Without this, `make dist` after a tag still names the tarball
dnl with the autoreconf-time version.
PACKAGE_VERSION="$NEVERMORE_VERSION"
VERSION="$NEVERMORE_VERSION"

# Checks for programs
user_cflags="$CFLAGS"
AC_PROG_CC
AC_PROG_RANLIB
AM_PROG_AR

# Build mode selection (--enable-release > --enable-debug > default ASan)
AC_ARG_ENABLE([debug],
  [AS_HELP_STRING([--enable-debug],
    [unsanitized debug build (-O0 -g3, no ASan)])],
  [enable_debug=$enableval],
  [enable_debug=no])

AC_ARG_ENABLE([release],
  [AS_HELP_STRING([--enable-release],
    [optimized release build (-O3 -DNDEBUG)])],
  [enable_release=$enableval],
  [enable_release=no])

dnl Bundle mode is for the distributed bundles: nacre and the Linux TLS
dnl backend (mbedTLS) link from their static archives, leaving the system C
dnl runtime as the only shared dependency. Windows and macOS already use the
dnl OS TLS; on Linux the bundle requires mbedTLS and refuses a shared one.
AC_ARG_ENABLE([bundle],
  [AS_HELP_STRING([--enable-bundle],
    [statically link nacre, and mbedTLS on Linux, for a self-contained bundle])],
  [enable_bundle=$enableval],
  [enable_bundle=no])

if test "x$enable_release" = "xyes"; then
  CFLAGS="-O3 -DNDEBUG"
  AC_MSG_NOTICE([Release mode: CFLAGS set to -O3 -DNDEBUG])
elif test "x$enable_debug" = "xyes"; then
  CFLAGS="-O0 -g3"
  AC_MSG_NOTICE([Debug mode: CFLAGS set to -O0 -g3])
elif test "x$user_cflags" = "x"; then
  dnl ASan/UBSan is not available on Windows/MinGW. Fall back to
  dnl unsanitized debug when building natively on Windows (MinGW).
  if test "x$host_windows" = "xyes"; then
    CFLAGS="-O1 -g3 -fno-omit-frame-pointer -fno-common"
    AC_MSG_NOTICE([Debug mode (no ASan on Windows): CFLAGS=$CFLAGS])
  else
    CFLAGS="-O1 -g3 -fno-omit-frame-pointer -fno-common -fsanitize=address,undefined -fno-sanitize-recover=undefined"
    LDFLAGS="-fsanitize=address,undefined $LDFLAGS"
    AC_MSG_NOTICE([ASan+UBSan mode (default): CFLAGS=$CFLAGS])
  fi
fi

# Check for pkg-config
PKG_PROG_PKG_CONFIG

# nacre is required (TUI: textinput, viewport, runtime event loop)
#
# The FLOOR is a release, not a date: 0.16.0 is the first nacre whose
# loop paints what it dispatched — every event (stdin bytes, an external
# fd, the tick, a capability verdict) is painted by one gated flush at
# the bottom of the iteration, and an idle iteration paints nothing.
# The self-wake machinery is deleted from that loop (a producer outside
# the loop declares its own source instead), so the app holds no wake
# and no trailing flush. An OLDER nacre still compiles the swept code
# and then silently freezes a frame changed by an fd dispatch or a tick
# — the /model popup bug, restored — which is why the floor moves with
# the code and the workflow pins together. The API probe below keeps its
# job: it catches an install NEWER than the floor that dropped something
# this tree calls.
PKG_CHECK_MODULES([NACRE], [nacre >= 0.18.0],
    [have_nacre=yes],
    [AC_MSG_ERROR([nacre TUI library is required (>= 0.18.0): pkg-config found no
  nacre.pc that satisfies it. nacre is a separate project — a sibling
  checkout built and installed on its own (see README.md's Dependencies),
  then found through pkg-config
  (PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$HOME/.local/lib64/pkgconfig").
  A distro package providing nacre.pc works the same way. 0.17.1 shipped
  the OSC 5522 clipboard read API (paste events, read requests,
  TuiClipboardMsg) this tree uses and deferred the live frame's row wrap:
  a row that fills exactly to the width stays open until tui_row_end, so
  a full-width app-rendered row is one row rather than a row plus a
  phantom blank. 0.17.2 brackets each paint in synchronized-output
  markers (DECSET 2026) on terminals that support the mode, so a wide
  table frame leaves as one unit instead of tearing mid-write. 0.18.0
  is the floor because tui_transcript_view returns the row count from
  the same live plan as its bytes, letting the app lay out a streaming
  table once per frame instead of once for counting and once for bytes.])])
AC_DEFINE([HAVE_NACRE], [1], [nacre TUI library is available])
NACRE_VERSION_STRING=$($PKG_CONFIG --modversion nacre)
AC_DEFINE_UNQUOTED([NACRE_VERSION], ["$NACRE_VERSION_STRING"], [nacre library version])

dnl The app calls the newest part of nacre's API: styled byte ranges on the
dnl text input, an edit revision, a whole-token replace, the list popup's
dnl empty-state/footer/preselection rows, the textinput's geometry
dnl reset (one TuiTextInputGeometry struct, an opaque model read through
dnl accessors), the history ring's read access, and the system stream's
dnl carriage-return reading (TUI_STREAM_TERMINAL on
dnl tui_msg_stream_text). An install older
dnl than those fails far from its cause — a stale header is an implicit
dnl declaration, a stale archive an undefined symbol among hundreds of
dnl objects. Probe the DECLARATIONS here, so the failure names the fix.
dnl
dnl The lone-Esc timeout is the same dependency with nothing of its own to
dnl call: tui_runtime_run() arms and fires it, and the app never asks for
dnl it — but without it a parked ESC byte settles into no key at all, so
dnl both Esc ladders (a `!` run and the round cancel) quietly stop
dnl existing on a terminal without the kitty keyboard protocol. Probe its
dnl declaration too, so a stale install fails here by name instead of
dnl misbehaving in silence.
dnl
dnl Compile, not link: a cross tree (the macOS pre-flight) has no
dnl macOS nacre to link against — its dependency is this box's install,
dnl by the script's own design — and a probe that cannot pass there
dnl would gate the whole check on a link the box cannot perform. A
dnl header that declares these and a library that lacks them is the
dnl other failure, and it is a loud one: an undefined symbol at link.
AC_MSG_CHECKING([for the nacre API this tree needs])
ac_save_CFLAGS="$CFLAGS"
CFLAGS="$CFLAGS $NACRE_CFLAGS"
AC_COMPILE_IFELSE(
  [AC_LANG_PROGRAM([[#include <nacre/components/textinput.h>
                     #include <nacre/components/list_popup.h>
                     #include <nacre/stream.h>
                     #include <nacre/runtime.h>]],
                   [[TuiTextSpan span;
                     TuiTextInputGeometry geom = { 0 };
                     (void)tui_textinput_set_spans(0, &span, 0);
                     (void)tui_textinput_revision(0);
                     tui_textinput_replace_range(0, 0, 0, "x");
                     tui_textinput_set_geometry(0, &geom);
                     geom = tui_textinput_geometry(0);
                     (void)tui_textinput_visible_rows(0);
                     (void)tui_textinput_total_rows(0);
                     tui_list_popup_set_empty_text(0, "x");
                     tui_list_popup_set_footer(0, "x");
                     (void)tui_list_popup_set_selected(0, 0);
                     (void)tui_msg_stream_text(-1, "x", 1, TUI_STREAM_TERMINAL);
                     int transcript_rows = tui_transcript_view(0, 0, 0, 0);
                     (void)transcript_rows;
                     (void)tui_runtime_input_timeout_ms(0);
                     (void)TUI_ESC_TIMEOUT_MS;]])],
  [AC_MSG_RESULT([yes])],
  [AC_MSG_RESULT([no])
   AC_MSG_ERROR([the installed nacre is too old: this tree needs
  tui_textinput_set_spans, tui_textinput_revision,
  tui_textinput_replace_range, TuiTextInputGeometry with
  tui_textinput_set_geometry/tui_textinput_geometry and
  tui_textinput_visible_rows/tui_textinput_total_rows,
  tui_list_popup_set_empty_text, tui_list_popup_set_footer,
  tui_list_popup_set_selected, tui_msg_stream_text with
  TUI_STREAM_TERMINAL, a row-returning tui_transcript_view,
  and the lone-Esc timeout
  (tui_runtime_input_timeout_ms, TUI_ESC_TIMEOUT_MS).
  Rebuild and install the nacre checkout (`make install` in its build
  dir), then re-run configure here.])])
CFLAGS="$ac_save_CFLAGS"

dnl ------------------------------------------------------------------
dnl TLS backend selection (minimal dependencies, OS-native where possible).
dnl
dnl   Windows: Schannel          (Win32 API, always present, -lsecur32)
dnl   macOS:   Secure Transport  (Security.framework, always present)
dnl   Linux/other: optional, auto-detected at configure time
dnl                (--with-tls=mbedtls|openssl|none)
dnl
dnl mbedTLS floor is 2.28 (Ubuntu 24.04 LTS ships 2.28.8, still
dnl Canonical-maintained there): the backend uses nothing newer, so
dnl the distro package our own error text recommends is accepted
dnl rather than silently falling through to OpenSSL.
dnl
dnl Plain HTTP (localhost Ollama / llama.cpp servers) works with TLS=none
dnl on every platform, so the zero-dependency core always builds.
dnl ------------------------------------------------------------------
AC_ARG_WITH([tls],
  [AS_HELP_STRING([--with-tls=BACKEND],
    [TLS backend for HTTPS: mbedtls, openssl, none (Windows/macOS use the OS backend and ignore this)])],
  [with_tls=$withval],
  [with_tls=auto])

tls_backend=none
if test "x$host_windows" = "xyes"; then
  tls_backend=schannel
  AC_DEFINE([NM_TLS_SCHANNEL], [1], [TLS backend: Windows Schannel])
  LIBS="-lsecur32 -lcrypt32 -lws2_32 $LIBS"
  AC_MSG_NOTICE([TLS backend: Windows Schannel])
elif test "x$host_macos" = "xyes"; then
  tls_backend=sectransport
  AC_DEFINE([NM_TLS_SECTRANSPORT], [1], [TLS backend: macOS Secure Transport])
  LIBS="-framework Security -framework CoreFoundation $LIBS"
  AC_MSG_NOTICE([TLS backend: macOS Secure Transport])
else
  if test "x$with_tls" = "xauto" || test "x$with_tls" = "xmbedtls"; then
    PKG_CHECK_MODULES([MBEDTLS], [mbedtls >= 2.28 mbedx509 mbedcrypto],
      [tls_backend=mbedtls
       AC_DEFINE([NM_TLS_MBEDTLS], [1], [TLS backend: mbedTLS])
       AC_MSG_NOTICE([TLS backend: mbedTLS])],
      [AS_IF([test "x$with_tls" = "xmbedtls"],
         [AC_MSG_ERROR([--with-tls=mbedtls requested but mbedTLS not found])],
         [AC_MSG_NOTICE([mbedTLS not found, trying OpenSSL])])])
  fi
  if test "x$tls_backend" = "xnone" && \
     (test "x$with_tls" = "xauto" || test "x$with_tls" = "xopenssl"); then
    PKG_CHECK_MODULES([OPENSSL], [openssl],
      [tls_backend=openssl
       AC_DEFINE([NM_TLS_OPENSSL], [1], [TLS backend: OpenSSL])
       AC_MSG_NOTICE([TLS backend: OpenSSL])],
      [AS_IF([test "x$with_tls" = "xopenssl"],
         [AC_MSG_ERROR([--with-tls=openssl requested but OpenSSL not found])])])
  fi
  if test "x$tls_backend" = "xnone"; then
    if test "x$with_tls" = "xnone"; then
      AC_MSG_NOTICE([TLS disabled (--with-tls=none): HTTPS providers unavailable, plain HTTP only])
    else
      AC_MSG_WARN([no TLS backend found — HTTPS providers unavailable, plain HTTP only (localhost Ollama/llama.cpp). Install libmbedtls-dev or libssl-dev to enable cloud providers.])
    fi
  fi
fi
AM_CONDITIONAL([TLS_SCHANNEL], [test "x$tls_backend" = "xschannel"])
AM_CONDITIONAL([TLS_SECTRANSPORT], [test "x$tls_backend" = "xsectransport"])
AM_CONDITIONAL([TLS_MBEDTLS], [test "x$tls_backend" = "xmbedtls"])
AM_CONDITIONAL([TLS_OPENSSL], [test "x$tls_backend" = "xopenssl"])
AM_CONDITIONAL([TLS_NONE], [test "x$tls_backend" = "xnone"])

dnl ------------------------------------------------------------------
dnl Bundle mode (--enable-bundle).
dnl
dnl nacre is always a static archive; on Linux the TLS backend must be
dnl mbedTLS built with static archives (scripts/build-bundle-deps.sh builds
dnl a pinned one). Each module's LIBS is rewritten to reference its .a by
dnl absolute path so a shared library elsewhere in the search path cannot
dnl win; system libraries such as -lm, -lpthread and -ldl are left to the
dnl toolchain. With CC=scripts/zig-musl-cc.sh (target musl) the toolchain
dnl links libc and those system libraries statically, and the binary has no
dnl shared dependency at all.
dnl ------------------------------------------------------------------
if test "x$enable_bundle" = "xyes"; then
  if test "x$tls_backend" = "xmbedtls"; then
    AC_MSG_NOTICE([Bundle mode: static linking for nacre and mbedTLS])
  else
    AC_MSG_NOTICE([Bundle mode: static linking for nacre])
  fi

  nevermore_bundle_pkg() {
    nevermore_pkg="$1"
    nevermore_module="$2"
    nevermore_search=""
    nevermore_libdir=`$PKG_CONFIG --variable=libdir "$nevermore_pkg" 2>/dev/null || true`
    nevermore_prefix=`$PKG_CONFIG --variable=prefix "$nevermore_pkg" 2>/dev/null || true`
    test -n "$nevermore_libdir" && nevermore_search="$nevermore_search $nevermore_libdir"
    test -n "$nevermore_prefix" && nevermore_search="$nevermore_search $nevermore_prefix/lib $nevermore_prefix/lib64"
    nmflag_l=`$PKG_CONFIG --libs-only-L "$nevermore_pkg" 2>/dev/null || true`
    for nmtoken in $nmflag_l; do
      case "$nmtoken" in
        -L*) nevermore_search="$nevermore_search ${nmtoken#-L}" ;;
      esac
    done
    nevermore_libs=`$PKG_CONFIG --static --libs "$nevermore_pkg" 2>/dev/null` || \
      AC_MSG_ERROR([--enable-bundle: pkg-config cannot report static libraries for $nevermore_pkg])
    nevermore_out=""
    nevermore_static_found=0
    for nmtoken in $nevermore_libs; do
      case "$nmtoken" in
        -l*)
          nevermore_name=${nmtoken#-l}
          nevermore_archive=""
          for nevermore_dir in $nevermore_search; do
            if test -f "$nevermore_dir/lib$nevermore_name.a"; then
              nevermore_archive="$nevermore_dir/lib$nevermore_name.a"
              break
            fi
          done
          if test -n "$nevermore_archive"; then
            nevermore_out="$nevermore_out $nevermore_archive"
            nevermore_static_found=1
          else
            nevermore_out="$nevermore_out $nmtoken"
          fi
          ;;
        *)
          nevermore_out="$nevermore_out $nmtoken"
          ;;
      esac
    done
    if test "$nevermore_static_found" = 0; then
      AC_MSG_ERROR([--enable-bundle: no static archive found for $nevermore_pkg (build it with static support and point PKG_CONFIG_PATH at that prefix)])
    fi
    AC_MSG_NOTICE([bundle: $nevermore_pkg ->$nevermore_out])
    eval "${nevermore_module}_LIBS=\"\$nevermore_out\""
  }

  nevermore_bundle_pkg nacre NACRE
  if test "x$tls_backend" = "xmbedtls"; then
    nevermore_bundle_pkg mbedtls MBEDTLS
  elif test "x$tls_backend" = "xopenssl" || test "x$tls_backend" = "xnone"; then
    AC_MSG_ERROR([--enable-bundle: the Linux bundle links mbedTLS statically; configure with --with-tls=mbedtls against a static mbedTLS prefix (scripts/build-bundle-deps.sh builds one)])
  fi
fi

# Check for Windows resource compiler (windres) — embeds icon/version metadata
# into the .exe on MinGW/MSYS2 builds.
if test "x$host_windows" = "xyes"; then
  AC_CHECK_TOOL([WINDRES], [windres], [no])
  if test "x$WINDRES" = "xno"; then
    AC_MSG_WARN([windres not found — .exe will not have an embedded icon])
  fi
fi
AM_CONDITIONAL([HAVE_WINDRES], [test "x$host_windows" = "xyes" && test "x$WINDRES" != "xno"])

dnl ------------------------------------------------------------------
dnl Test runner: WHO executes a test binary.
dnl
dnl   native build        nothing: the binary runs where it was built.
dnl   Windows cross build wine: the only way a .exe runs on a
dnl                       non-Windows host, and the reason a cross tree
dnl                       can be checked at all instead of only built.
dnl
dnl `--with-wine[=PATH]` forces it (a PATH is accepted for a wine that
dnl is not on PATH); `--without-wine` refuses it. The default is
dnl inferred: a cross build for Windows whose BUILD host has wine gets
dnl it, and is only warned when wine is missing, so a bare cross `make`
dnl still builds.
dnl
dnl tests/Makefile.am puts the runner behind the watchdog (which stays
dnl the process that times and kills the run) — see LOG_COMPILER there.
dnl ------------------------------------------------------------------
AC_ARG_WITH([wine],
  [AS_HELP_STRING([--with-wine@<:@=PATH@:>@],
    [run the test binaries through wine (the default: a Windows cross build does, when wine is on PATH)])],
  [with_wine=$withval],
  [with_wine=auto])

TEST_RUNNER=
case "$with_wine" in
  no)
    AC_MSG_NOTICE([test runner: none (wine refused)])
    ;;
  auto)
    if test "x$cross_windows" = "xyes"; then
      if command -v wine >/dev/null 2>&1; then
        TEST_RUNNER=wine
      else
        AC_MSG_WARN([cross build for Windows without wine on PATH: the test binaries cannot be run here (install wine, or pass --with-wine=PATH)])
      fi
    fi
    ;;
  yes)
    if command -v wine >/dev/null 2>&1; then
      TEST_RUNNER=wine
    else
      AC_MSG_ERROR([--with-wine requested but wine is not on PATH (pass --with-wine=/path/to/wine)])
    fi
    ;;
  *)
    TEST_RUNNER="$with_wine"
    ;;
esac
AC_SUBST([TEST_RUNNER])

dnl ------------------------------------------------------------------
dnl stb — single-file, public-domain image codecs: stb_image.h (decode
dnl to RGBA) and stb_image_write.h (encode RGBA to PNG). Vendored
dnl unmodified and auto-fetched at configure time by
dnl scripts/fetch-stb.sh (pinned commit), exactly as ../coffer does it:
dnl the two headers are gitignored, not committed. Used by
dnl src/image_codec.c for the kitty-vs-JPEG transcode.
dnl ------------------------------------------------------------------
STB_DIR="$srcdir/third_party/stb"
STB_HEADERS="$STB_DIR/stb_image.h $STB_DIR/stb_image_write.h"
stb_missing=no
for h in $STB_HEADERS; do
  test -f "$h" || stb_missing=yes
done
AS_IF([test "x$stb_missing" = "xyes"],
  [AC_MSG_NOTICE([stb headers missing, fetching via scripts/fetch-stb.sh])
   AS_IF([sh "$srcdir/scripts/fetch-stb.sh" "$STB_DIR"],
     [AC_MSG_NOTICE([stb headers fetched successfully])],
     [AC_MSG_ERROR([Failed to fetch stb headers. Run scripts/fetch-stb.sh manually or check network access.])])])

# Record the C compiler version for --version output
BUILD_CC_VERSION=$($CC --version 2>/dev/null | head -1 || echo "$CC")
AC_DEFINE_UNQUOTED([BUILD_CC], ["$BUILD_CC_VERSION"], [C compiler version string])AC_TYPE_SIZE_T

AC_CONFIG_FILES([
    Makefile
    src/Makefile
    tests/Makefile
])
AC_OUTPUT

echo "
nevermore $NEVERMORE_VERSION
  compiler:    $CC
  TLS backend: $tls_backend
  nacre:        $NACRE_VERSION_STRING
  test runner: ${TEST_RUNNER:-none}
"
