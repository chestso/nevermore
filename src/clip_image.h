/* clip_image.h - the clipboard image helper's command selection and
 * exit protocol (pure C, no processes, no filesystem but the WSL
 * probe).
 *
 * The clipboard is read by a child job: this module decides WHICH
 * command runs on this host and what the child's exit code meant. The
 * UI half (clip_ui.h) owns the job, the temp file and the notices; this
 * half is a function of the environment it is handed, pinned by a
 * table test without a real clipboard.
 */

#ifndef NM_CLIP_IMAGE_H
#define NM_CLIP_IMAGE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    NM_CLIP_POSIX = 0,
    NM_CLIP_WINDOWS,
    NM_CLIP_MACOS,
    NM_CLIP_WSL
} NmClipHost;

typedef enum
{
    NM_CLIP_IMAGE_ONLY = 0,
    NM_CLIP_IMAGE_OR_TEXT
} NmClipMode;

/* The environment the selection reads, injected so the table test
 * drives every host on one machine. `getenv_fn` returns NULL for an
 * unset name. */
typedef struct
{
    const char *(*getenv_fn)(void *ud, const char *name);
    void *ud;
} NmClipEnv;

/* The whole command line to hand to the job runner (malloc'd), or NULL
 * = "no way to read a clipboard here" with *why = a static one-line
 * reason. `override`: the clipboard_image_cmd value ("" / "auto" = none;
 * `off` is the caller's rule and never reaches this function). `out_path`
 * is the temp file; it is quoted INTO the command (the job's environment
 * is the parent's, but no variable can be added to it any other way), as
 * NM_CLIP_OUT. */
char *nm_clip_image_command(const NmClipEnv *env, NmClipHost host,
                            NmClipMode mode, const char *override,
                            const char *out_path, const char **why);

typedef enum
{
    NM_CLIP_RES_IMAGE,   /* exit 0 : image bytes in out_path */
    NM_CLIP_RES_TEXT,    /* exit 4 : text (or a uri-list) in out_path */
    NM_CLIP_RES_NONE,    /* exit 3 : nothing usable, quiet */
    NM_CLIP_RES_MISSING, /* exit 127: helper not installed */
    NM_CLIP_RES_FAILED   /* anything else */
} NmClipResult;

/* The exit protocol: 0 image, 4 text (IMAGE_OR_TEXT only; IMAGE_ONLY
 * maps it to NONE), 3 nothing, 127 helper missing, anything else
 * (including a signal spelling) failed. */
NmClipResult nm_clip_image_result(int exit_code, NmClipMode mode);

/* What to tell the user when a helper is missing: names the package or
 * command to install for the selected leg (wl-clipboard on Wayland,
 * xclip on X11). Static storage. */
const char *nm_clip_image_missing_hint(NmClipHost host, const NmClipEnv *env);

/* Compile-time host, with WSL detected from /proc/version. The only
 * impure line in this module. */
NmClipHost nm_clip_image_host(void);

#ifdef __cplusplus
}
#endif

#endif /* NM_CLIP_IMAGE_H */
