/* temp_file.h - the one temp-file primitive.
 *
 * A unique empty file created on demand and written whole by the
 * caller: nevermore-tmp-XXXXXX under $TMPDIR (POSIX) or the system
 * temp dir (Windows), created 0600 and never reusing an existing name.
 * Two consumers: the clipboard fetch's scratch file (removed as soon as
 * the fetch is read) and the session's reloadable copy of an attached
 * image (kept for the chat's life). No proc, no clipboard helper, no
 * app state.
 */

#ifndef NM_TEMP_FILE_H
#define NM_TEMP_FILE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create an empty temp file. 0 = ok (out holds the path), -1 = could
 * not create one (or cap is too small to hold the path). */
int nm_temp_file_create(char *out, size_t cap);

/* Create a temp file and write all len bytes into it. Returns 0 on
 * success (out holds the path); on any failure the file is removed
 * and -1 is returned. */
int nm_temp_file_write(const void *bytes, size_t len, char *out,
                       size_t cap);

/* Remove a temp file. NULL or "" is a no-op. */
void nm_temp_file_remove(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* NM_TEMP_FILE_H */
