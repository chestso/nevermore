/* clip_temp.h - the clipboard temp file.
 *
 * The one file a clipboard read lands in: created empty, written in
 * one call, removed by the caller once it is done with it. The name is
 * nevermore-clip-XXXXXX under $TMPDIR (POSIX) or the system temp dir
 * (Windows), created 0600 and never reusing an existing name. No proc,
 * no clipboard helper, no app state.
 */

#ifndef NM_CLIP_TEMP_H
#define NM_CLIP_TEMP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create an empty temp file. 0 = ok (out holds the path), -1 = could
 * not create one (or cap is too small to hold the path). */
int nm_clip_temp_create(char *out, size_t cap);

/* Create a temp file and write all len bytes into it. Returns 0 on
 * success (out holds the path); on any failure the file is removed
 * and -1 is returned. */
int nm_clip_temp_write(const void *bytes, size_t len, char *out,
                       size_t cap);

/* Remove a temp file. NULL or "" is a no-op. */
void nm_clip_temp_remove(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* NM_CLIP_TEMP_H */
