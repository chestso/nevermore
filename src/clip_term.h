/* clip_term.h - terminal clipboard paste-event state machine.
 *
 * Pure module: no nacre runtime, no proc, no chat_app. It knows what
 * the MIME types a terminal offers mean (an image, a URI list, text),
 * asks the terminal for one type with the paste event's one-time
 * password, and delivers the answer through the same host callbacks
 * the tier-1 clipboard job uses.
 */

#ifndef NM_CLIP_TERM_H
#define NM_CLIP_TERM_H

#include <stddef.h>
#include <stdint.h>

#include <nacre/msg.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    NM_CT_NONE = 0,
    NM_CT_IMAGE,
    NM_CT_URI_LIST,
    NM_CT_TEXT
} NmClipTermKind;

/* Choose a type from a TYPES list (space-separated, as nacre delivers
 * it). Writes the chosen type into mime (NUL-terminated; <= cap-1 bytes)
 * and returns its kind, or NM_CT_NONE (mime[0] = '\0'). Pure.
 *
 * Priority: image/png, image/jpeg, then the other wire image type, then
 * text/uri-list, then text/plain;charset=utf-8, text/plain, UTF8_STRING,
 * STRING. Comparison is case-insensitive; a ";param" suffix is kept in
 * mime as listed and ignored when matching the image/ and uri-list
 * families. */
NmClipTermKind nm_clip_term_pick(const char *types, char *mime, size_t cap);

typedef struct NmClipTerm NmClipTerm;

typedef struct
{
    /* Ask the terminal for one type (the app turns it into a TUI_CMD). */
    void (*request)(void *ud, const char *mime, const char *password,
                    int primary);
    /* Temp file; removed right after the call. */
    void (*image)(void *ud, const char *path);
    /* malloc'd, NUL-terminated; ownership passes. */
    void (*text)(void *ud, char *bytes, size_t len);
    /* NM_CLIP_NOTE_* kind. */
    void (*note)(void *ud, int kind, const char *fmt, ...);
    void *ud;
} NmClipTermHost;

NmClipTerm *nm_clip_term_new(const NmClipTermHost *host);
void nm_clip_term_free(NmClipTerm *t);
/* Borrowed for the call. */
void nm_clip_term_event(NmClipTerm *t, const TuiClipboardMsg *m);
int nm_clip_term_waiting(const NmClipTerm *t);
/* Esc: forget the wait, no note. */
void nm_clip_term_interrupt(NmClipTerm *t);
/* D7: generation++ ; a wait started before is forgotten, no note. */
void nm_clip_term_cancel_stale(NmClipTerm *t);
/* 0 = none; same clock/units as nm_clip_ui_deadline. */
uint64_t nm_clip_term_deadline(const NmClipTerm *t);
/* Timeout -> note "clipboard: timed out". */
void nm_clip_term_tick(NmClipTerm *t);

#ifdef __cplusplus
}
#endif

#endif /* NM_CLIP_TERM_H */
