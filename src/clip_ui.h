/* clip_ui.h - the clipboard fetch job, temp file and result notices.
 *
 * One clipboard read at a time, run as a hidden process job on the event
 * loop. The module knows proc, the filesystem and clip_image's exit
 * protocol; it does NOT know the app: no session, no agent, no config,
 * no palette. The app supplies the workdir, the resolved override
 * command, the note sink and the two result callbacks.
 *
 * A fetched image is handed to host.image WHILE THE TEMP FILE STILL
 * EXISTS (the app attaches it, then the module unlinks it); fetched
 * text transfers ownership of a malloc'd buffer to host.text. Every
 * other outcome is a note line.
 */

#ifndef NM_CLIP_UI_H
#define NM_CLIP_UI_H

#include <stddef.h>
#include <stdint.h>

#include "clip_image.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmClipUi NmClipUi;

/* How a note reads in the transcript. The app maps the kind to a role
 * (error-ish kinds red). */
typedef enum
{
    NM_CLIP_NOTE_ERROR = 0,
    NM_CLIP_NOTE_WARN,
    NM_CLIP_NOTE_DIM
} NmClipNoteKind;

typedef struct
{
    const char *(*workdir)(void *ud);      /* cwd for the job (NULL ok)    */
    const char *(*override_cmd)(void *ud); /* resolved clipboard_image_cmd */
    /* One note line (printf grammar); the kind picks the colour. */
    void (*note)(void *ud, int kind, const char *fmt, ...);
    /* A fetched IMAGE file is ready; the app attaches it (the file is
     * still there during the call and unlinked right after). */
    void (*image)(void *ud, const char *path);
    /* Fetched TEXT (malloc'd, ownership passes); the app feeds
     * paste_text(). */
    void (*text)(void *ud, char *bytes, size_t len);
    void *ud;
} NmClipUiHost;

NmClipUi *nm_clip_ui_new(const NmClipUiHost *host);
void nm_clip_ui_free(NmClipUi *c); /* kills a job, unlinks the file */

/* Start a fetch. 0 = started; -1 = refused (the note is already
 * printed: already running, no helper, or the job could not start). */
int nm_clip_ui_start(NmClipUi *c, NmClipMode mode);
int nm_clip_ui_running(const NmClipUi *c);

/* Esc / Ctrl+C: kill the group, unlink the temp file, print nothing. */
void nm_clip_ui_interrupt(NmClipUi *c);

/* D7: the chat boundary. The in-flight fetch (if any) is marked stale;
 * its result is discarded with its temp file and no note. */
void nm_clip_ui_cancel_stale(NmClipUi *c);

/* Does this loop handle belong to the running fetch? */
int nm_clip_ui_owns_handle(const NmClipUi *c, intptr_t h);

/* The fetch's handle became ready: drain it, finish when it exited. */
void nm_clip_ui_ready(NmClipUi *c);

/* When the caller's timer must next fire for the fetch (0 = none): the
 * 5 s timeout (and a reap poll once the handle has left the wait set). */
uint64_t nm_clip_ui_deadline(const NmClipUi *c);

/* The timer fired: timeout -> kill the group, say "timed out", unlink. */
void nm_clip_ui_tick(NmClipUi *c);

#ifdef __cplusplus
}
#endif

#endif /* NM_CLIP_UI_H */
