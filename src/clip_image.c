/* clip_image.c - clipboard helper selection and exit mapping
 * (see clip_image.h).
 *
 * The scripts are POSIX sh (the job runner gives POSIX children /bin/sh
 * -c) except the Windows leg, which is cmd.exe `set` plus a
 * PowerShell -Command payload. Every leg honours the same exit
 * protocol: 0 image in $NM_CLIP_OUT, 4 text, 3 nothing, 127 helper
 * missing, anything else failed.
 */

#include "clip_image.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *env_get(const NmClipEnv *env, const char *name)
{
    if (!env || !env->getenv_fn)
        return NULL;
    return env->getenv_fn(env->ud, name);
}

static int env_set(const NmClipEnv *env, const char *name)
{
    const char *v = env_get(env, name);
    return v && *v;
}

/* ---------------------------------------------------------------- */
/* Command builders                                                 */
/* ---------------------------------------------------------------- */

static char *join2(const char *a, const char *b)
{
    size_t al = strlen(a);
    size_t bl = strlen(b);
    char *out = malloc(al + bl + 1);
    if (!out)
        return NULL;
    memcpy(out, a, al);
    memcpy(out + al, b, bl + 1);
    return out;
}

/* POSIX single-quote quoting: wrap in '...' and write an embedded '
 * as '\''. */
static char *posix_quote(const char *s)
{
    size_t n = 2;
    for (const char *p = s; *p; p++)
        n += (*p == '\'') ? 4 : 1;
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    char *o = out;
    *o++ = '\'';
    for (const char *p = s; *p; p++) {
        if (*p == '\'') {
            memcpy(o, "'\\''", 4);
            o += 4;
        } else {
            *o++ = *p;
        }
    }
    *o++ = '\'';
    *o = '\0';
    return out;
}

/* NM_CLIP_OUT='<quoted>'; export NM_CLIP_OUT; */
static char *posix_prefix(const char *out_path)
{
    char *q = posix_quote(out_path);
    if (!q)
        return NULL;
    const char *head = "NM_CLIP_OUT=";
    const char *tail = "; export NM_CLIP_OUT; ";
    char *cmd = malloc(strlen(head) + strlen(q) + strlen(tail) + 1);
    if (!cmd) {
        free(q);
        return NULL;
    }
    sprintf(cmd, "%s%s%s", head, q, tail);
    free(q);
    return cmd;
}

/* set "NM_CLIP_OUT=<path>" && */
static char *win_prefix(const char *out_path)
{
    const char *head = "set \"NM_CLIP_OUT=";
    const char *tail = "\" && ";
    char *cmd = malloc(strlen(head) + strlen(out_path) + strlen(tail) + 1);
    if (!cmd)
        return NULL;
    sprintf(cmd, "%s%s%s", head, out_path, tail);
    return cmd;
}

/* ---------------------------------------------------------------- */
/* The scripts                                                      */
/* ---------------------------------------------------------------- */

/* Wayland: wl-paste lists the offered types; prefer image/png, then
 * the first image/<type>, then (IMAGE_OR_TEXT) a uri-list, then text. */
#define WAYLAND_HEAD                                                  \
    "command -v wl-paste >/dev/null 2>&1 || exit 127; "               \
    "t=$(wl-paste --list-types 2>/dev/null) || exit 3; "              \
    "ty=; for x in $t; do case \"$x\" in "                            \
    "image/png) ty=$x; break;; "                                      \
    "image/*) if [ -z \"$ty\" ]; then ty=$x; fi;; "                   \
    "esac; done; "                                                    \
    "if [ -n \"$ty\" ]; then wl-paste -t \"$ty\" > \"$NM_CLIP_OUT\" " \
    "|| exit 1; exit 0; fi; "

#define WAYLAND_TEXT                                               \
    "for x in $t; do case \"$x\" in "                              \
    "text/uri-list) wl-paste -t text/uri-list | grep -v '^#' | "   \
    "head -c 1048576 > \"$NM_CLIP_OUT\"; exit 4;; "                \
    "esac; done; "                                                 \
    "if [ -n \"$t\" ]; then "                                      \
    "wl-paste --no-newline | head -c 1048576 > \"$NM_CLIP_OUT\"; " \
    "exit 4; fi; exit 3"

#define WAYLAND_SCRIPT(mode)                                     \
    ((mode) == NM_CLIP_IMAGE_OR_TEXT ? WAYLAND_HEAD WAYLAND_TEXT \
                                     : WAYLAND_HEAD "exit 3")

/* X11: xclip lists TARGETS and reads a named target; xsel cannot list
 * types, so it serves text only (and image mode is then unavailable). */
#define XCLIP_HEAD                                                      \
    "if command -v xclip >/dev/null 2>&1; then "                        \
    "t=$(xclip -selection clipboard -t TARGETS -o 2>/dev/null) "        \
    "|| exit 3; "                                                       \
    "ty=; for x in $t; do case \"$x\" in "                              \
    "image/png) ty=$x; break;; "                                        \
    "image/*) if [ -z \"$ty\" ]; then ty=$x; fi;; "                     \
    "esac; done; "                                                      \
    "if [ -n \"$ty\" ]; then xclip -selection clipboard -t \"$ty\" -o " \
    "> \"$NM_CLIP_OUT\" || exit 1; exit 0; fi; "

#define XCLIP_TEXT                                                     \
    "for x in $t; do case \"$x\" in "                                  \
    "text/uri-list) xclip -selection clipboard -t text/uri-list -o | " \
    "grep -v '^#' | head -c 1048576 > \"$NM_CLIP_OUT\"; exit 4;; "     \
    "esac; done; "                                                     \
    "if [ -n \"$t\" ]; then "                                          \
    "xclip -selection clipboard -o | head -c 1048576 "                 \
    "> \"$NM_CLIP_OUT\"; exit 4; fi; exit 3; fi; "

#define XSEL_TEXT                                                         \
    "if command -v xsel >/dev/null 2>&1; then "                           \
    "xsel -bo 2>/dev/null | head -c 1048576 > \"$NM_CLIP_OUT\"; exit 4; " \
    "fi; exit 127"

#define X11_SCRIPT(mode)                                          \
    ((mode) == NM_CLIP_IMAGE_OR_TEXT                              \
         ? XCLIP_HEAD XCLIP_TEXT XSEL_TEXT                        \
         : XCLIP_HEAD "exit 3; fi; "                              \
                      "if command -v xsel >/dev/null 2>&1; then " \
                      "exit 3; fi; exit 127")

/* macOS: osascript writes the clipboard's PNG flavour to the file,
 * exit 3 when there is no picture; pbpaste covers the text fallback. */
/* The macOS image body without its own command -v/|| exit, so the
 * OR_TEXT branch can fall through to pbpaste. The error path is the
 * same: no picture is an ordinary "nothing usable". */
#define MACOS_IMAGE_SCRIPT_NO_HEAD                                        \
    "osascript "                                                          \
    "-e 'set p to (system attribute \"NM_CLIP_OUT\")' "                   \
    "-e 'try' "                                                           \
    "-e 'set d to the clipboard as \xc2\xab"                              \
    "class PNGf\xc2\xbb' "                                                \
    "-e 'on error' "                                                      \
    "-e 'error \"noimage\"' "                                             \
    "-e 'end try' "                                                       \
    "-e 'set f to open for access (POSIX file p) with write permission' " \
    "-e 'set eof f to 0' "                                                \
    "-e 'write d to f' "                                                  \
    "-e 'close access f'"

#define MACOS_IMAGE_SCRIPT \
    "command -v osascript >/dev/null 2>&1 || exit 127; " MACOS_IMAGE_SCRIPT_NO_HEAD " >/dev/null 2>&1 || exit 3; exit 0"

#define MACOS_TEXT_SCRIPT                                        \
    "command -v pbpaste >/dev/null 2>&1 || exit 127; "           \
    "pbpaste 2>/dev/null | head -c 1048576 > \"$NM_CLIP_OUT\"; " \
    "[ -s \"$NM_CLIP_OUT\" ] || exit 3; exit 4"

#define MACOS_SCRIPT(mode)                                            \
    ((mode) == NM_CLIP_IMAGE_OR_TEXT                                  \
         ? "command -v osascript >/dev/null 2>&1 || exit 127; "       \
           "if " MACOS_IMAGE_SCRIPT_NO_HEAD " >/dev/null 2>&1; then " \
           "exit 0; fi; " MACOS_TEXT_SCRIPT                           \
         : MACOS_IMAGE_SCRIPT)

/* Windows PowerShell: GetImage() -> PNG in $env:NM_CLIP_OUT; for text,
 * GetFileDropList() as one double-quoted path per line, else GetText().
 * The payload avoids double quotes so the whole -Command argument can
 * ride inside cmd.exe's quotes and WSL's single quotes. */
#define PS_IMAGE                                        \
    "Add-Type -AssemblyName System.Windows.Forms; "     \
    "$i=[System.Windows.Forms.Clipboard]::GetImage(); " \
    "if($i -ne $null){$i.Save($env:NM_CLIP_OUT,"        \
    "[System.Drawing.Imaging.ImageFormat]::Png); exit 0}; exit 3"

#define PS_IMAGE_OR_TEXT                                              \
    "Add-Type -AssemblyName System.Windows.Forms; "                   \
    "$i=[System.Windows.Forms.Clipboard]::GetImage(); "               \
    "if($i -ne $null){$i.Save($env:NM_CLIP_OUT,"                      \
    "[System.Drawing.Imaging.ImageFormat]::Png); exit 0}; "           \
    "$f=[System.Windows.Forms.Clipboard]::GetFileDropList(); "        \
    "if($f.Count -gt 0){$o=@(); "                                     \
    "foreach($p in $f){$o+=([string][char]34+$p+[string][char]34)}; " \
    "[System.IO.File]::WriteAllText($env:NM_CLIP_OUT,"                \
    "($o -join ([string][char]13+[string][char]10))); exit 4}; "      \
    "$t=[System.Windows.Forms.Clipboard]::GetText(); "                \
    "if($t -ne $null -and $t.Length -gt 0){"                          \
    "[System.IO.File]::WriteAllText($env:NM_CLIP_OUT,$t); exit 4}; "  \
    "exit 3"

#define WIN_PS_SCRIPT(mode)                                               \
    ((mode) == NM_CLIP_IMAGE_OR_TEXT                                      \
         ? "powershell -NoProfile -STA -Command \"" PS_IMAGE_OR_TEXT "\"" \
         : "powershell -NoProfile -STA -Command \"" PS_IMAGE "\"")

/* WSL: translate the POSIX temp path for the Windows side, then run
 * the same PowerShell payload through powershell.exe. */
#define WSL_SCRIPT(mode)                                                \
    ((mode) == NM_CLIP_IMAGE_OR_TEXT                                    \
         ? "command -v powershell.exe >/dev/null 2>&1 || exit 127; "    \
           "command -v wslpath >/dev/null 2>&1 || exit 127; "           \
           "NM_CLIP_OUT=$(wslpath -w \"$NM_CLIP_OUT\") || exit 1; "     \
           "export NM_CLIP_OUT; "                                       \
           "powershell.exe -NoProfile -STA -Command '" PS_IMAGE_OR_TEXT \
           "'"                                                          \
         : "command -v powershell.exe >/dev/null 2>&1 || exit 127; "    \
           "command -v wslpath >/dev/null 2>&1 || exit 127; "           \
           "NM_CLIP_OUT=$(wslpath -w \"$NM_CLIP_OUT\") || exit 1; "     \
           "export NM_CLIP_OUT; "                                       \
           "powershell.exe -NoProfile -STA -Command '" PS_IMAGE "'")

/* ---------------------------------------------------------------- */
/* Public API                                                       */
/* ---------------------------------------------------------------- */

char *nm_clip_image_command(const NmClipEnv *env, NmClipHost host,
                            NmClipMode mode, const char *override,
                            const char *out_path, const char **why)
{
    if (why)
        *why = NULL;
    if (!out_path)
        out_path = "";

    char *prefix = (host == NM_CLIP_WINDOWS) ? win_prefix(out_path)
                                             : posix_prefix(out_path);
    if (!prefix)
        return NULL;

    char *cmd;
    if (override && *override && strcmp(override, "auto") != 0)
        cmd = join2(prefix, override);
    else if (env_set(env, "WAYLAND_DISPLAY"))
        cmd = join2(prefix, WAYLAND_SCRIPT(mode));
    else if (env_set(env, "DISPLAY"))
        cmd = join2(prefix, X11_SCRIPT(mode));
    else if (host == NM_CLIP_MACOS)
        cmd = join2(prefix, MACOS_SCRIPT(mode));
    else if (host == NM_CLIP_WSL)
        cmd = join2(prefix, WSL_SCRIPT(mode));
    else if (host == NM_CLIP_WINDOWS)
        cmd = join2(prefix, WIN_PS_SCRIPT(mode));
    else {
        if (why)
            *why = "no clipboard helper: set WAYLAND_DISPLAY or DISPLAY "
                   "(wl-clipboard or xclip)";
        cmd = NULL;
    }
    free(prefix);
    return cmd;
}

NmClipResult nm_clip_image_result(int exit_code, NmClipMode mode)
{
    switch (exit_code) {
    case 0:
        return NM_CLIP_RES_IMAGE;
    case 4:
        return mode == NM_CLIP_IMAGE_OR_TEXT ? NM_CLIP_RES_TEXT
                                             : NM_CLIP_RES_NONE;
    case 3:
        return NM_CLIP_RES_NONE;
    case 127:
        return NM_CLIP_RES_MISSING;
    default:
        return NM_CLIP_RES_FAILED;
    }
}

const char *nm_clip_image_missing_hint(NmClipHost host, const NmClipEnv *env)
{
    if (env_set(env, "WAYLAND_DISPLAY"))
        return "clipboard helper missing: install wl-clipboard (wl-paste)";
    if (env_set(env, "DISPLAY"))
        return "clipboard helper missing: install xclip (or xsel)";
    switch (host) {
    case NM_CLIP_MACOS:
        return "clipboard helper missing: osascript/pbpaste ship with macOS";
    case NM_CLIP_WSL:
        return "clipboard helper missing: install wl-clipboard or enable "
               "powershell.exe";
    case NM_CLIP_WINDOWS:
        return "clipboard helper missing: powershell ships with Windows";
    case NM_CLIP_POSIX:
    default:
        return "clipboard helper missing: install wl-clipboard (Wayland) or "
               "xclip (X11)";
    }
}

NmClipHost nm_clip_image_host(void)
{
#ifdef _WIN32
    return NM_CLIP_WINDOWS;
#elif defined(__APPLE__)
    return NM_CLIP_MACOS;
#else
    FILE *f = fopen("/proc/version", "r");
    if (!f)
        return NM_CLIP_POSIX;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    static const char needle[] = "microsoft";
    for (size_t i = 0; i < n; i++) {
        size_t j = 0;
        while (j + 1 < sizeof(needle) && i + j < n &&
               tolower((unsigned char)buf[i + j]) == needle[j])
            j++;
        if (j + 1 == sizeof(needle))
            return NM_CLIP_WSL;
    }
    return NM_CLIP_POSIX;
#endif
}
