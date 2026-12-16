/* drop.h - a dropped/pasted file list as prompt text: the classifier.
 *
 * A terminal delivers a drop as a bracketed paste of shell-quoted words
 * (portty), bare paths, backslash-escaped paths or file:// URLs. This
 * module decides whether the WHOLE payload is a list of existing
 * absolute paths and normalises it for the prompt. It is PURE C: the
 * only I/O is the caller's injected stat, so the grammar is pinned
 * without a filesystem or a terminal.
 *
 * All or nothing: a sentence containing a path, prose, code, a relative
 * path, a missing file or more than NM_DROP_MAX_REFS refs is not a drop
 * and the caller leaves the paste untouched. Tokens are NEVER expanded
 * or handed to a shell.
 */

#ifndef NM_DROP_H
#define NM_DROP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    NM_DROP_POSIX = 0,
    NM_DROP_WINDOWS
} NmDropPlatform;

#define NM_DROP_MAX_REFS 16

/* One reference from a payload. `path` is decoded (quotes/escapes/URI
 * encoding resolved) and owned; the separators are the source's. */
typedef struct
{
    char *path;
    int is_dir;
} NmDropRef;

/* The injected filesystem check: 0 = `path` exists, *is_dir says which
 * kind; non-zero = missing. */
typedef struct
{
    int (*stat_fn)(void *ud, const char *path, int *is_dir);
    void *ud;
} NmDropFs;

/* Parse `payload` (length-delimited: it may hold NUL bytes) as a drop.
 * Returns the number of refs written to `out` (1..NM_DROP_MAX_REFS), or
 * 0 when the payload is not a drop (including empty/blank/all-invalid
 * or OOM). The caller releases a non-zero result with
 * nm_drop_refs_free. */
size_t nm_drop_parse(const char *payload, size_t len, NmDropPlatform plat,
                     const NmDropFs *fs, NmDropRef out[NM_DROP_MAX_REFS]);

/* Release the strings in `n` refs; the array itself is the caller's. */
void nm_drop_refs_free(NmDropRef *refs, size_t n);

typedef enum
{
    NM_DROP_CHAT,
    NM_DROP_COMMAND
} NmDropContext;

/* The text to insert, malloc'd, or NULL = "do not rewrite" (also on
 * OOM, so the original paste goes through).
 *
 * NM_DROP_CHAT: `@path` mentions joined by one space, one trailing
 * space, and one leading space when `lead_space` (the cursor sits
 * against a word byte). A quoted directory is a completed token here,
 * so its quote is closed.
 *
 * NM_DROP_COMMAND: exactly one ref -> its bare path, native separators,
 * no `@`, no trailing space; more than one ref -> NULL.
 *
 * NM_DROP_COMMAND ignores `lead_space` (its caller passes 0). */
char *nm_drop_render(const NmDropRef *refs, size_t n, NmDropContext ctx,
                     int lead_space);

#ifdef __cplusplus
}
#endif

#endif /* NM_DROP_H */
