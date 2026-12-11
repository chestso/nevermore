/* tools_file.c - built-in file tools
 *
 * read_file, write_file, edit_file, list_dir, search_dir — byte-exact
 * UTF-8 reads and writes, cat -n numbering, literal whole-text
 * matching (multiline
 * spans are first-class; matching is character-level, never per-line,
 * never regex). Edit_file requires a unique match unless replace_all;
 * zero or ambiguous matches are error results naming the match lines,
 * so a stale copy fails loudly instead of clobbering the file.
 * Write_file (create or overwrite the WHOLE file) and edit_file's
 * splice both go through write_atomic — a same-directory tmp file plus
 * a rename, so a crash mid-write can never truncate the previous
 * content. The rename replaces the inode, so the seam also carries the
 * target's own metadata onto the replacement (its mode before the first
 * byte, its owner, the Windows attributes) and resolves the path to the
 * file it MEANS — see the seam's comment for what it preserves, what it
 * deliberately drops and what it refuses.
 *
 * Every result rides the output budget (NM_TOOL_MAX_OUTPUT): the head
 * is kept and the tail dropped, with a marker. read_file's marker
 * names the dropped lines and the resume offset (its window can be
 * continued); the other tools' output is not resumable, so theirs
 * names what was cut instead. All of it flows through the shared
 * truncation seam in tools.c (nm_truncate_tail / nm_clamp_output), so
 * the rendered transcript and the session see the same bytes.
 *
 * read_file also consults the SESSION's file ledger (file_ledger.h,
 * reached through the call context): a read whose bytes this
 * conversation already holds — same path, same window, same hash, and
 * that result still in context — answers with a pointer instead of a
 * second copy, and a file that is not what the session last read
 * reports itself as changed. The write tools tell the ledger about
 * their own writes, so a read after the model's own edit is never
 * mistaken for somebody else's change.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "json.h"
#include "file_ledger.h"
#include "image_bytes.h"
#include "size.h"
#include "skills.h"
#include "tool_runner.h"
#include "tools.h"

#include "tools_internal.h"

/* Result shaping (the format-result convention) and the args
 * plumbing: the status line + Output: section is the SHARED
 * nm_tool_format_result (tools_internal.h) — one shaper for the file
 * tools and web_search alike. */

/* ---------------------------------------------------------------- */
/* Args plumbing                                                     */
/* ---------------------------------------------------------------- */

/* Read a string arg out of the JSON args object; NULL when absent or
 * not a string. Borrowed from the arena — copy before the arena dies. */
static const char *arg_str(NmJson *args, const char *key)
{
    return nm_json_str(nm_json_get(args, key));
}

/* Resolve the `path' arg against `workdir' (the ctx's, else the process
 * cwd when the arg is absent). Returns a malloc'd path or NULL when the
 * arg is missing/empty. A leading ~ is expanded via the HOME env var
 * (POSIX; Windows callers pass absolute paths). */
static char *resolve_path(NmJson *args, const NmToolCtx *ctx)
{
    const char *path = arg_str(args, "path");
    if (!path || !*path)
        return NULL;
    const char *base = arg_str(args, "workdir");
    if (!base || !*base)
        base = ctx ? ctx->workdir : NULL;
    if (!base || !*base)
        base = ".";

    char *full;
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (!home)
            home = getenv("USERPROFILE");
#endif
        if (home) {
            full = malloc(strlen(home) + strlen(path + 1) + 2);
            if (full)
                snprintf(full, strlen(home) + strlen(path + 1) + 2, "%s/%s",
                         home, path + 1);
            return full;
        }
    }
    if (path[0] == '/'
#ifdef _WIN32
        || (path[0] && path[1] == ':')
#endif
    )
        return strdup(path);
    full = malloc(strlen(base) + strlen(path) + 2);
    if (!full)
        return NULL;
    snprintf(full, strlen(base) + strlen(path) + 2, "%s/%s", base, path);
    return full;
}

/* Parent directory of a resolved path: "/a/b" -> "/a", "/b" -> "/",
 * "C:/b" -> "C:/"; a bare name (no separator) has the CWD as its
 * parent. Heap-owned, or NULL on OOM. */
static char *parent_dir_of(const char *path)
{
    char *p = strdup(path);
    if (!p)
        return NULL;
    char *sep = strrchr(p, '/');
    char *bs = strrchr(p, '\\');
    if (bs && (!sep || bs > sep))
        sep = bs;
    if (!sep) {
        free(p);
        return strdup(".");
    }
#ifdef _WIN32
    if (sep == p + 2 && p[1] == ':') { /* "C:/b" -> "C:/" */
        sep[1] = '\0';
        return p;
    }
#endif
    if (sep == p) { /* "/b" -> "/" */
        sep[1] = '\0';
        return p;
    }
    *sep = '\0';
    return p;
}

/* Read a whole file into a heap buffer. NULL + errno text on error.
 * Byte-exact: no newline translation, no charset conversion. A path that
 * is not a REGULAR file fails here rather than in fopen: opening a fifo
 * for reading BLOCKS until a writer arrives, which would hang the tool
 * (the same finding as probe_file_size's, on the read side). */
static char *read_file_bytes(const char *path, size_t *len_out)
{
    struct stat pre;
    if (stat(path, &pre) == 0 && !S_ISREG(pre.st_mode)) {
        errno = EINVAL; /* read_failed_result names the kind */
        return NULL;
    }
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        errno = ENOMEM;
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    /* A short read with the error flag set is NOT a short file: a
     * DIRECTORY opens fine and the read goes wrong (glibc fails the
     * fseek; a host that lets that through returns zero bytes with
     * EISDIR), so the old read reported a directory as an empty file —
     * and once the empty-file reminder existed, as "the file exists and
     * is empty". The read has to fail. */
    int failed = ferror(f) != 0;
    int e = errno; /* fread's, before fclose can touch it */
    fclose(f);
    if (failed) {
        free(buf);
        errno = e;
        return NULL;
    }
    buf[got] = '\0';
    if (len_out)
        *len_out = got;
    return buf;
}

/* What a non-regular path IS, for a refusal message ("not a file — it is
 * a fifo: /tmp/pipe"). One spelling, shared by the read and the write
 * side. S_ISSOCK is not defined on MinGW (Windows has no sockets as
 * paths), hence the guard. */
static const char *not_file_kind(mode_t mode)
{
    if (S_ISDIR(mode))
        return "a directory";
    if (S_ISFIFO(mode))
        return "a fifo";
    if (S_ISCHR(mode))
        return "a character device";
    if (S_ISBLK(mode))
        return "a block device";
#ifdef S_ISSOCK
    if (S_ISSOCK(mode))
        return "a socket";
#endif
    return "not a regular file";
}

/* The one "the read did not happen" result: the path, and WHY. A
 * directory is named as one, because it is the failure the errno names
 * worst (glibc's fseek fails with a bare EINVAL before anything notices
 * EISDIR) and the one the model can act on — list_dir, not a retry.
 * Everything else carries the platform's own text (a permission, a
 * vanished file), which the bare "cannot read" used to swallow. */
static NmToolResult read_failed_result(const char *path)
{
    size_t need = strlen(path) + 96;
    char *msg = malloc(need);
    if (msg) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            snprintf(msg, need, "not a file — it is a directory: %s (use "
                                "list_dir)",
                     path);
        /* Any other non-regular path: named too, since read_file_bytes
         * refuses it before fopen can block on it (a fifo). */
        else if (stat(path, &st) == 0 && !S_ISREG(st.st_mode))
            snprintf(msg, need, "not a file — it is %s: %s",
                     not_file_kind(st.st_mode), path);
        else if (errno)
            snprintf(msg, need, "cannot read %s: %s", path, strerror(errno));
        else
            snprintf(msg, need, "cannot read %s", path);
    }
    NmToolResult r = nm_tool_result_error(msg);
    free(msg); /* the constructor copies the text */
    return r;
}

/* UTF-8 validity scan: accepts 1-4 byte sequences, rejects
 * overlongs, surrogates, and > U+10FFFF. */
static int utf8_valid(const unsigned char *b, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = b[i];
        if (c < 0x80) {
            i++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (b[i + 1] & 0xC0) != 0x80)
                return 0;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 >= n || (b[i + 1] & 0xC0) != 0x80 || (b[i + 2] & 0xC0) != 0x80)
                return 0;
            if (c == 0xE0 && b[i + 1] < 0xA0)
                return 0; /* overlong */
            if (c == 0xED && b[i + 1] >= 0xA0)
                return 0; /* surrogate */
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 >= n || (b[i + 1] & 0xC0) != 0x80 || (b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
                return 0;
            if (c == 0xF0 && b[i + 1] < 0x90)
                return 0; /* overlong */
            if (c == 0xF4 && b[i + 1] > 0x8F)
                return 0; /* > U+10FFFF */
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* Atomic whole-file write (the family's write seam)                 */
/* ---------------------------------------------------------------- */

/* Write `len` bytes to `path` atomically: a tmp file in the SAME
 * directory (a rename never crosses filesystems), then rename over the
 * target. A crash, disk-full or kill mid-write therefore leaves the
 * PREVIOUS content intact — never a truncated file, which is the worst
 * failure mode a write tool can have. No fsync: parity with
 * conf.c's shadow flush (a crash may lose the write, never
 * corrupt what was there). The tmp name is `<path>.tmp-<pid>-<n>` — a
 * process-global counter, because a pid alone repeats across calls in
 * one process, so sequential writes cannot collide; a crash can strand
 * one, named so it is recognizable and skippable. Removed on failure.
 * Returns the outcome, with `*err` holding the reason on WRITE_FAILED
 * and `*mode` the target's bits (for the refusal message).
 *
 * A rename REPLACES the inode, so everything the old file carried has
 * to be carried onto the replacement or it is silently gone — and the
 * mode is the one a user notices (an executable that stops being one, a
 * 0600 file that comes back 0644). The seam therefore:
 *
 *   - resolves the path to the file it MEANS (a symlink chain, dangling
 *     links included), because read_file follows links (fopen does) and
 *     a rename onto the link itself would edit nothing while reporting
 *     success;
 *   - copies the target's permission bits onto the tmp BEFORE the first
 *     byte is written — fchmod, not open()'s mode argument, which umask
 *     masks (a 0664 file under umask 077 came back 0600), and before the
 *     content so a private file's new bytes never sit in a
 *     world-readable tmp;
 *   - restores the owner when the process is allowed to (best effort:
 *     another user's ownership needs privilege);
 *   - carries the Windows attributes (HIDDEN / SYSTEM / ARCHIVE ...)
 *     onto the tmp, since MoveFileEx takes the SOURCE's attributes.
 *
 * Deliberately NOT preserved, and why: setuid / setgid / sticky (the
 * kernel clears setuid and setgid when a file's content changes, and a
 * rename bypasses that — carrying them would keep a trust bit on bytes
 * the model just wrote), hard links (the rename IS the atomicity;
 * writing in place would keep them and lose the crash safety), POSIX
 * xattrs/ACLs and a Windows DACL's explicit (non-inherited) ACEs (the
 * tmp inherits the directory's defaults, which is what a new file in
 * that directory gets).
 *
 * Refusals the seam owns, because a rename would do them silently: a
 * read-only target (no write bit — the in-place write the seam replaced
 * could not have written it either), a directory, and a special file (a
 * fifo / socket / device, which a rename would replace with a regular
 * file). Windows additionally refuses a reparse point it could not
 * resolve — renaming over a link destroys it and edits nothing.
 *
 * Both callers are in this TU (write_file, edit_file's splice), so the
 * seam is static — an unused export would read as live API. */
typedef enum
{
    WRITE_OK = 0,
    WRITE_READONLY, /* the target exists and no write bit is set */
    WRITE_NOT_FILE, /* a directory, fifo, socket or device */
    WRITE_LINK,     /* Windows: a link whose target could not be resolved */
    WRITE_FAILED,   /* *err holds the reason */
} WriteOutcome;

static unsigned long g_write_seq;

#define NM_WRITE_LINK_MAX 8 /* symlink hops before ELOOP, as the kernel */

#ifndef _WIN32
/* Follow `path`'s symlink chain by hand, whether or not the final
 * target exists. realpath() covers the common case but refuses a
 * DANGLING chain — and a dangling link's target is exactly where a
 * create must land: fopen follows the link and creates the target, so
 * the write must not replace the link instead. A relative link target
 * resolves against the directory the link was found in; a cycle is
 * refused like the kernel's ELOOP (bounded, never a hang).
 * Returns a malloc'd path, or NULL with errno set (ELOOP / ENOMEM). */
static char *resolve_links(const char *path, int depth)
{
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISLNK(st.st_mode))
        return strdup(path); /* a plain file, or nothing there yet */
    if (depth >= NM_WRITE_LINK_MAX) {
        errno = ELOOP;
        return NULL;
    }
    size_t cap = st.st_size > 0 ? (size_t)st.st_size + 1 : 256;
    char *link = malloc(cap);
    if (!link)
        return NULL;
    ssize_t n = readlink(path, link, cap - 1);
    if (n < 0) { /* raced away: let the write name the real error */
        free(link);
        return strdup(path);
    }
    link[n] = '\0';
    char *next;
    if (link[0] == '/') {
        next = strdup(link);
    } else {
        char *dir = parent_dir_of(path);
        size_t need = (dir ? strlen(dir) : 1) + strlen(link) + 2;
        next = malloc(need);
        if (next)
            snprintf(next, need, "%s/%s", dir ? dir : ".", link);
        free(dir);
    }
    free(link);
    if (!next)
        return NULL;
    char *out = resolve_links(next, depth + 1);
    free(next);
    return out;
}
#else
/* Windows: resolve a reparse point (a symlink or a junction) to the
 * file it names, so the rename replaces the TARGET and not the link —
 * the same read/write agreement the POSIX half keeps. Best effort: a
 * handle that will not open (Wine refuses host symlinks outright, and a
 * dangling link has no target to open) returns the path as given, and
 * the caller then REFUSES a reparse point rather than destroy it. The
 * normalized form arrives as `\\?\C:\...`; the prefix is stripped,
 * since the CRT cannot open a `\\?\` path (the buffer is MAX_PATH, so a
 * longer real path falls back rather than truncate).
 * Returns a malloc'd path, or NULL with errno set (ENOMEM). */
static char *resolve_links(const char *path, int depth)
{
    (void)depth;
    HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                           NULL);
    if (h == INVALID_HANDLE_VALUE)
        return strdup(path);
    char buf[MAX_PATH];
    DWORD n = GetFinalPathNameByHandleA(h, buf, (DWORD)sizeof(buf),
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (n == 0 || n >= (DWORD)sizeof(buf))
        return strdup(path);
    if (strncmp(buf, "\\\\?\\UNC\\", 8) == 0) {
        char *out = malloc(strlen(buf) + 2);
        if (out)
            snprintf(out, strlen(buf) + 2, "\\\\%s", buf + 8);
        return out;
    }
    if (strncmp(buf, "\\\\?\\", 4) == 0)
        return strdup(buf + 4);
    return strdup(buf);
}
#endif

#ifdef _WIN32
/* MoveFileExA reports through GetLastError, never errno: map the cases
 * a caller can act on (a locked or denied target) and fall back to EIO,
 * so the refusal message names something true. */
static void errno_from_last_error(void)
{
    switch (GetLastError()) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        errno = ENOENT;
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        errno = EACCES;
        break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        errno = ENOSPC;
        break;
    default:
        errno = EIO;
        break;
    }
}
#endif

static WriteOutcome write_atomic(const char *path, const void *buf, size_t len,
                                 int *err, mode_t *mode)
{
    *err = 0;
    *mode = 0;
    if (!path || !*path) {
        *err = EINVAL;
        return WRITE_FAILED;
    }

    /* The file the path MEANS: a symlink chain resolves to its target,
     * so the rename replaces the file and not the link. */
    char *target = resolve_links(path, 0);
    if (!target) {
        *err = errno ? errno : ENOMEM;
        return WRITE_FAILED;
    }

    /* The target's own state, read BEFORE the tmp exists: its bits are
     * what the replacement must carry, and a target that must not be
     * replaced is refused here rather than by the rename. */
    int exists = 0;
    mode_t perm = 0666; /* a new file: the usual create mode (umask trims) */
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(target);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            *mode = S_IFDIR;
            free(target);
            return WRITE_NOT_FILE;
        }
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            /* resolve_links could not follow it (a dangling link, or one
             * this host will not open): a rename would destroy the link
             * and edit nothing. */
            free(target);
            return WRITE_LINK;
        }
        if (attrs & FILE_ATTRIBUTE_READONLY) {
            *mode = 0444;
            free(target);
            return WRITE_READONLY;
        }
        exists = 1;
        perm = _S_IREAD | _S_IWRITE;
    }
#else
    struct stat st;
    if (stat(target, &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            *mode = st.st_mode; /* the message names the kind */
            free(target);
            return WRITE_NOT_FILE;
        }
        if ((st.st_mode & 0222) == 0) {
            *mode = st.st_mode & 07777;
            free(target);
            return WRITE_READONLY;
        }
        exists = 1;
        perm = st.st_mode & 0777;
    }
#endif

    size_t need = strlen(target) + 40;
    char *tmp = malloc(need);
    if (!tmp) {
        *err = ENOMEM;
        free(target);
        return WRITE_FAILED;
    }
#ifdef _WIN32
    snprintf(tmp, need, "%s.tmp-%ld-%lu", target, (long)_getpid(),
             ++g_write_seq);
    int fd = _open(tmp, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, perm);
#else
    snprintf(tmp, need, "%s.tmp-%ld-%lu", target, (long)getpid(),
             ++g_write_seq);
    int fd = open(tmp, O_CREAT | O_EXCL | O_WRONLY, perm);
#endif
    if (fd < 0) {
        *err = errno;
        free(tmp);
        free(target);
        return WRITE_FAILED;
    }
#ifndef _WIN32
    if (exists) {
        /* Best effort: restoring another user's ownership needs
         * privilege, and for our own file it is already right. The
         * result is ignored ON PURPOSE, but read at least once: glibc
         * marks fchown warn_unused_result, and not every gcc honours a
         * (void) cast for it. */
        int chowned = fchown(fd, st.st_uid, st.st_gid);
        (void)chowned;
        /* The target's bits EXACTLY (open's mode argument is masked by
         * umask), and before the first byte — a private file's new
         * content must never sit in a world-readable tmp. A failure
         * refuses the write: landing the content with the wrong mode is
         * the silent leak this seam exists to prevent. */
        if (fchmod(fd, perm) != 0) {
            *err = errno;
            close(fd);
            remove(tmp);
            free(tmp);
            free(target);
            return WRITE_FAILED;
        }
    }
#endif
    int ok = 1;
    const char *p = buf;
    size_t left = len;
    while (left > 0) {
#ifdef _WIN32
        unsigned int chunk = left > (1u << 20) ? (1u << 20)
                                               : (unsigned int)left;
        int n = _write(fd, p, chunk);
#else
        ssize_t n = write(fd, p, left);
#endif
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = 0;
            break;
        }
        if (n == 0) {
            ok = 0;
            break;
        }
        p += (size_t)n;
        left -= (size_t)n;
    }
#ifdef _WIN32
    if (_close(fd) != 0)
        ok = 0;
#else
    if (close(fd) != 0)
        ok = 0;
#endif
    int e = errno; /* errno from the failing step, not the cleanup */
    if (!ok) {
        remove(tmp);
        free(tmp);
        free(target);
        *err = e;
        return WRITE_FAILED;
    }
#ifdef _WIN32
    if (exists) {
        /* MoveFileEx takes the SOURCE's attributes, so the target's are
         * carried onto the tmp first (the read-only bit never reaches
         * here — that target was refused above). Best effort: an
         * attribute that will not set is not a reason to lose the
         * write. */
        SetFileAttributesA(tmp, attrs & ~(FILE_ATTRIBUTE_DIRECTORY |
                                          FILE_ATTRIBUTE_REPARSE_POINT));
    }
    if (!MoveFileExA(tmp, target, MOVEFILE_REPLACE_EXISTING)) {
        errno_from_last_error();
        e = errno;
        DeleteFileA(tmp);
        free(tmp);
        free(target);
        *err = e;
        return WRITE_FAILED;
    }
#else
    if (rename(tmp, target) != 0) {
        e = errno;
        remove(tmp);
        free(tmp);
        free(target);
        *err = e;
        return WRITE_FAILED;
    }
#endif
    free(tmp);
    free(target);
    return WRITE_OK;
}

/* The family's ONE write-refusal message, built from the seam's own
 * finding — the two callers must not spell a refusal differently, and a
 * bare errno cannot name the fix. `mode` is the target's bits (the
 * read-only case reports them; on Windows the read-only attribute is
 * reported as 0444, the POSIX spelling for it). Heap-owned, or NULL on
 * OOM. */
static char *write_refusal_message(const char *path, WriteOutcome out,
                                   int err, mode_t mode)
{
    size_t need = strlen(path) + 224;
    char *msg = malloc(need);
    if (!msg)
        return NULL;
    switch (out) {
    case WRITE_READONLY:
        snprintf(msg, need,
                 "cannot write %s: the file is read-only (mode %04o) — "
                 "chmod +w it if the change is intended",
                 path, (unsigned)mode);
        break;
    case WRITE_NOT_FILE:
        snprintf(msg, need, "cannot write %s: it is %s, not a file", path,
                 not_file_kind(mode));
        break;
    case WRITE_LINK:
        snprintf(msg, need,
                 "cannot write %s: it is a link whose target could not be "
                 "resolved (write the target path instead)",
                 path);
        break;
    default:
        snprintf(msg, need, "cannot write %s: %s", path,
                 err ? strerror(err) : "failed");
        break;
    }
    return msg;
}

/* Pre-write size probe: byte count when `path` exists as a readable
 * REGULAR file, -1 otherwise. An existence probe, never a read into
 * memory — the created/overwrote report is the only thing it feeds. A
 * stat, not an fopen: opening a fifo for reading BLOCKS until a writer
 * arrives, which would hang the tool before the seam could refuse it
 * (found by the fifo refusal's own test). */
static long probe_file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return -1;
    return (long)st.st_size;
}

/* ---------------------------------------------------------------- */
/* read_file                                                         */
/* ---------------------------------------------------------------- */

/* Headroom kept out of the window budget for read_file's resume marker
 * (the message is the one truncation notice that continues from an
 * offset), so window + marker stay inside NM_TOOL_MAX_OUTPUT. */
#define READ_MARKER_RESERVE 128

/* Bytes a `-`/`+` mini-diff line rendering of `s` occupies: every LF
 * split adds a marker byte, and a non-empty fragment adds a line
 * terminator. The one exact size for the span, shared by the allocator
 * and the emission loop so the two can never drift apart (the old
 * hand-written `olen + nlen + 16` budget did — a multi-line new_string
 * overran the body buffer). Empty for an empty span, matching the
 * emission loop's `while (*q)` guard. */
static size_t diff_render_len(const char *s)
{
    size_t n = 0;
    for (const char *q = s; *q; n++) {
        const char *nl = strchr(q, '\n');
        size_t ll = nl ? (size_t)(nl - q) : strlen(q);
        n += ll + 1; /* marker + content */
        q = nl ? nl + 1 : q + ll;
    }
    return n;
}

/* Literal needle scan over the whole text (no regex): 0-based start
 * index of the first hit at/after `from', or -1. */
static long find_literal(const char *hay, size_t hay_len, const char *needle,
                         size_t from)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || from >= hay_len)
        return -1;
    for (size_t i = from; i + nlen <= hay_len; i++)
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0)
            return (long)i;
    return -1;
}

/* 1-based line number of a 0-based offset (LF splits; CR is content). */
static long line_at(const char *text, size_t pos)
{
    long line = 1;
    for (size_t i = 0; i < pos; i++)
        if (text[i] == '\n')
            line++;
    return line;
}

/* The last path component ("/a/b/foo.png" and "C:\a\foo.png" both give
 * "foo.png") — the image result's name and its alt/marker text. Both
 * separators are honoured whatever the host is: a Windows path can
 * appear in a session read on POSIX. */
static const char *file_base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\')
            b = p + 1;
    }
    return *b ? b : path;
}

/* The image branch's result: a one-line summary the model reads, plus
 * the captured bytes and the base name. The probe's buffer is STOLEN
 * (the probe is emptied) so the file is read exactly once — the session
 * copies the bytes into its frozen data URL, so no third read and no
 * ownership transfer across the seam. */
static NmToolResult image_result_from_probe(const char *path, NmImageProbe *p)
{
    const char *alt = file_base_name(path);
    char desc[NM_IMAGE_DESC_MAX];
    nm_image_describe(nm_image_kind_name(p->kind), p->w, p->h, p->len, desc,
                      sizeof(desc));
    size_t need = strlen(alt) + strlen(desc) + 96;
    char *body = malloc(need);
    if (!body) {
        nm_image_probe_free(p);
        return nm_tool_result_error("out of memory");
    }
    snprintf(body, need,
             "[image] %s — %s — attached; the image follows as a user message",
             alt, desc);
    /* The same shape every other read_file result has (the marker line
     * is the tool's output; the image rides the result's own slot, not
     * the text). */
    NmToolResult r = nm_tool_format_result(body, 0);
    free(body); /* the shaper copies the text */
    r.image = p->bytes;
    r.image_len = p->len;
    snprintf(r.image_alt, sizeof(r.image_alt), "%s", alt);
    p->bytes = NULL; /* ownership moved into the result */
    p->len = 0;
    return r;
}

/* The refusal for a container we RECOGNISE but cannot attach as it
 * stands: either the WIRE does not take it (a WebP, a BMP), or its
 * dimensions could not be read (a truncated image). Name what the file
 * IS — container, dims, size — and why, so the model is never left with
 * the text path's "file is not valid UTF-8" on a binary it can see is
 * an image (observed live: the model shelled out to ImageMagick and
 * converted, two rounds it did not have to spend). */
static NmToolResult unreadable_image_result(const char *path,
                                            const NmImageProbe *p)
{
    const char *alt = file_base_name(path);
    char desc[NM_IMAGE_DESC_MAX];
    nm_image_describe(nm_image_kind_name(p->kind), p->w, p->h, p->file_bytes,
                      desc, sizeof(desc));
    char why[128];
    if (nm_image_format_from_kind(p->kind) == NM_IMAGE_FMT_UNKNOWN) {
        char list[NM_IMAGE_DESC_MAX];
        nm_image_attachable_list(list, sizeof(list));
        snprintf(why, sizeof(why),
                 "not an attachable container (%s); convert it first", list);
    } else {
        snprintf(why, sizeof(why),
                 "its dimensions could not be read — the file looks truncated");
    }
    size_t need = strlen(alt) + strlen(desc) + strlen(why) + 16;
    char *msg = malloc(need);
    if (!msg)
        return nm_tool_result_error("out of memory");
    snprintf(msg, need, "%s — %s — %s", alt, desc, why);
    NmToolResult r = nm_tool_result_error(msg);
    free(msg); /* the constructor copies the text */
    return r;
}

/* Over the wire cap: refuse, naming both sizes. The probe stats the
 * file, never reads it whole. */
static NmToolResult oversize_result(const char *path, const NmImageProbe *p)
{
    const char *alt = file_base_name(path);
    char big[32], cap[32];
    nm_size_text(p->file_bytes, big, sizeof(big));
    nm_size_text(NM_IMAGE_MAX_WIRE_BYTES, cap, sizeof(cap));
    size_t need = strlen(alt) + strlen(big) + strlen(cap) + 64;
    char *msg = malloc(need);
    if (!msg)
        return nm_tool_result_error("out of memory");
    snprintf(msg, need,
             "image too large to attach: %s — %s over the %s wire cap", alt,
             big, cap);
    NmToolResult r = nm_tool_result_error(msg);
    free(msg); /* the constructor copies the text */
    return r;
}

/* Common non-text containers, named for the refusal line below. A tiny
 * table, not a file(1): these are the ones a model actually asks a text
 * tool to read. Image containers are NOT here — image_bytes owns
 * container identity, and the image branch has already had its turn.
 * Ordered; the first match wins. */
static const struct
{
    const char *magic;
    size_t off;
    size_t len;
    const char *name;
} BINARY_MAGICS[] = {
    { "%PDF-", 0, 5, "PDF document" },
    { "PK\x03\x04", 0, 4, "ZIP archive" },
    { "PK\x05\x06", 0, 4, "ZIP archive" },
    { "\x1f\x8b", 0, 2, "gzip stream" },
    { "\x7f"
      "ELF",
      0, 4, "ELF binary" },
    { "ftyp", 4, 4, "ISO media (MP4/MOV)" },
    { "OggS", 0, 4, "Ogg stream" },
    { "SQLite format 3", 0, 15, "SQLite database" },
    { "RIFF", 0, 4, "RIFF container (WAV/AVI)" },
};

static const char *binary_kind_name(const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < sizeof(BINARY_MAGICS) / sizeof(BINARY_MAGICS[0]);
         i++) {
        if (n >= BINARY_MAGICS[i].off + BINARY_MAGICS[i].len &&
            memcmp(b + BINARY_MAGICS[i].off, BINARY_MAGICS[i].magic,
                   BINARY_MAGICS[i].len) == 0)
            return BINARY_MAGICS[i].name;
    }
    return NULL;
}

/* A NUL or a control byte in the head: text files do not carry them, so
 * "binary file" is a better answer than naming a UTF-8 problem the
 * reader cannot act on. Only the head is looked at (cheap), and the
 * precise UTF-8 wording survives for what this misses: a file that is
 * otherwise text with a stray bad byte. */
static int looks_binary(const unsigned char *b, size_t n)
{
    size_t head = n < 256 ? n : 256;
    for (size_t i = 0; i < head; i++) {
        unsigned char c = b[i];
        if (c == 0)
            return 1;
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f' &&
            c != '\v')
            return 1;
    }
    return 0;
}

static NmToolResult not_text_result(const char *path, const char *text,
                                    size_t len)
{
    const char *kind = binary_kind_name((const unsigned char *)text, len);
    size_t cap = strlen(path) + (kind ? strlen(kind) : 0) + 64;
    char *msg = malloc(cap);
    if (!msg)
        return nm_tool_result_error("out of memory");
    if (kind)
        snprintf(msg, cap, "binary file — %s: %s", kind, path);
    else if (looks_binary((const unsigned char *)text, len))
        snprintf(msg, cap, "binary file (not UTF-8 text): %s", path);
    else
        snprintf(msg, cap, "file is not valid UTF-8: %s", path);
    NmToolResult r = nm_tool_result_error(msg);
    free(msg); /* the constructor copies the text */
    return r;
}

/* read_file's image branch: a two-step
 * probe so the text hot path never pays for a full read. Returns 1 when
 * it handled the call (`out` filled), 0 when the file is not an image
 * the WIRE takes (fall through to the text path UNCHANGED). */
static int read_file_image_branch(const char *path, NmToolResult *out)
{
    /* Step 1: a 64-byte header probe. Any file over 64 bytes answers
     * OVERSIZE with the HEAD held — the container and dims are known
     * either way, so the text path costs one 64-byte read. */
    NmImageProbe h;
    NmImageStatus hs = nm_image_file_probe(path, 64, &h);
    int known = (hs == NM_IMAGE_OK) || (h.kind != NM_IMAGE_KIND_UNKNOWN);
    if (!known) {
        nm_image_probe_free(&h);
        return 0; /* no container we know: the text path's job */
    }
    /* A tiny image (<= 64 bytes) answers OK with the full bytes already
     * held (a 43-byte 1x1 GIF is real) — take them, no second read. */
    if (hs == NM_IMAGE_OK) {
        *out = image_result_from_probe(path, &h);
        nm_image_probe_free(&h);
        return 1;
    }
    /* A known container over 64 bytes: full probe at the wire cap. */
    nm_image_probe_free(&h);
    NmImageProbe full;
    NmImageStatus fs =
        nm_image_file_probe(path, NM_IMAGE_MAX_WIRE_BYTES, &full);
    if (fs == NM_IMAGE_OK) {
        *out = image_result_from_probe(path, &full);
        nm_image_probe_free(&full);
        return 1;
    }
    /* A recognised container the wire does not take: the fatal problem,
     * and it wins over the size refusal below — converting is the fix,
     * and shrinking would not help. */
    if (full.kind != NM_IMAGE_KIND_UNKNOWN &&
        nm_image_format_from_kind(full.kind) == NM_IMAGE_FMT_UNKNOWN) {
        *out = unreadable_image_result(path, &full);
        nm_image_probe_free(&full);
        return 1;
    }
    /* Over the cap: refuse, naming both sizes. */
    if (fs == NM_IMAGE_ERR_OVERSIZE) {
        *out = oversize_result(path, &full);
        nm_image_probe_free(&full);
        return 1;
    }
    /* A container the wire takes, but with no dimensions to be had (a
     * truncated image): named, not handed to the text path. */
    if (full.kind != NM_IMAGE_KIND_UNKNOWN) {
        *out = unreadable_image_result(path, &full);
        nm_image_probe_free(&full);
        return 1;
    }
    /* A race that shrank or removed the file between the two probes: the
     * text path reports that honestly ("cannot read"). */
    nm_image_probe_free(&full);
    return 0;
}

/* The file's modification time in nanoseconds, where the host has that
 * resolution (Linux's st_mtim, macOS's st_mtimespec); seconds x 1e9
 * elsewhere (Windows' struct stat). The ledger uses it only as the
 * staleness HEURISTIC — the byte hash is what proves a read unchanged
 * — so a coarse stamp costs a missed nudge, never a wrong skip. */
static long long stat_mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
    return (long long)st->st_mtimespec.tv_sec * 1000000000LL +
           (long long)st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    return (long long)st->st_mtime * 1000000000LL;
#else
    return (long long)st->st_mtim.tv_sec * 1000000000LL +
           (long long)st->st_mtim.tv_nsec;
#endif
}

/* The ledger's content hash: FNV-1a-64 over the bytes the tool just
 * read. A fingerprint, not a checksum contract: equal means "the
 * same bytes were already shown", and at 64 bits a false positive is
 * not a realistic read of a local file. */
static unsigned long long fnv1a_64(const char *data, size_t len)
{
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned long long)(unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static NmToolResult read_file_exec(const NmTool *tool, const char *args_json,
                                   const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args =
        nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");

    char *path = resolve_path(args, ctx);
    if (!path) {
        nm_json_free(args);
        return nm_tool_result_error("missing or empty path");
    }

    /* A path that is not a REGULAR file is refused BEFORE the image
     * probe opens it: opening a fifo blocks until a writer arrives, and
     * a synchronous tool call has no timeout to rescue the turn (the
     * same finding as read_file_bytes' and probe_file_size's guards).
     * read_failed_result names the kind. The same stat is the identity
     * the file ledger records below (a failed stat means the read will
     * fail too, so the ledger simply gets no identity). */
    struct stat pre;
    int have_pre = stat(path, &pre) == 0;
    if (have_pre && !S_ISREG(pre.st_mode)) {
        NmToolResult r = read_failed_result(path);
        free(path);
        nm_json_free(args);
        return r;
    }

    /* Image branch (D2/D3): a supported image is the useful answer, so
     * it wins over the window args (offset/limit/line_numbers are text
     * concepts; the model guessed the type wrong). Returns 0 for a file
     * that is not an image, and the text path below runs unchanged. */
    NmToolResult img;
    if (read_file_image_branch(path, &img)) {
        free(path);
        nm_json_free(args);
        return img;
    }

    size_t len = 0;
    char *text = read_file_bytes(path, &len);
    if (!text) {
        NmToolResult r = read_failed_result(path);
        free(path);
        nm_json_free(args);
        return r;
    }
    if (!utf8_valid((const unsigned char *)text, len)) {
        /* Not text: say WHAT it is when we can (a container by magic, or
         * plain "binary file" for a NUL/control head), and keep the
         * precise UTF-8 wording only for a file that is otherwise text
         * with a stray bad byte. "file is not valid UTF-8" for a ZIP or
         * a PDF names a problem the model cannot act on. */
        NmToolResult r = not_text_result(path, text, len);
        free(text);
        free(path);
        nm_json_free(args);
        return r;
    }

    /* Optional window: offset (1-based first line) + limit (max line
     * count), with cat -n numbering on request. The budget is spent
     * on whole rendered lines, head first; a marker names dropped
     * lines and the resume offset. */
    NmJson *joff = nm_json_get(args, "offset");
    NmJson *jlim = nm_json_get(args, "limit");
    long offset = joff ? (long)nm_json_num(joff) : 1;
    long limit = jlim ? (long)nm_json_num(jlim) : 0; /* 0 = unlimited */
    int numbered = nm_json_get(args, "line_numbers") && nm_json_bool(nm_json_get(args, "line_numbers"));
    if (offset < 1) {
        char *msg = malloc(64);
        if (msg)
            snprintf(msg, 64, "offset must be a positive integer, got %ld",
                     offset);
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    if (jlim && limit < 1) {
        char *msg = malloc(64);
        if (msg)
            snprintf(msg, 64, "limit must be a positive integer, got %ld",
                     limit);
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }

    /* Line table walk: advance to the start of line `offset',
     * counting total lines; an offset past EOF is an error. */
    size_t start = 0;
    long line = 1;
    long total_lines = 0;
    {
        /* total_lines: LF-split; a trailing fragment (no final LF)
         * is a line, a final LF is NOT a phantom extra line, and an
         * empty file has zero lines. The phantom line used to make a
         * complete read of a well-formed file report "lines N-N
         * omitted (1 line)". */
        size_t j = 0;
        while (j < len) {
            if (text[j] == '\n')
                total_lines++;
            j++;
        }
        if (len > 0 && text[len - 1] != '\n')
            total_lines++;
        while (start < len && line < offset) {
            if (text[start] == '\n')
                line++;
            start++;
        }
    }
    /* An offset past the last line is an error. Compare against the
     * line count, not the walk's `line` (which is total_lines + 1 when
     * the file ends with a final LF — the same phantom-line thinking
     * that made a complete read report an omitted line). */
    if (len > 0 && offset > total_lines) {
        char *msg = malloc(strlen(path) + 64);
        if (msg)
            snprintf(msg, strlen(path) + 64,
                     "offset %ld is past the last line (%ld)", offset,
                     total_lines);
        free(text);
        free(path);
        nm_json_free(args);
        /* The fact behind the message: the file is SHORTER than the
         * offset, not missing and not unreadable (reminder.h's
         * offset-past-eof). The message is the refusal's status line. */
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        r.read_state = NM_READ_STATE_PAST_EOF;
        return r;
    }

    /* The session's file ledger (file_ledger.h): this read against
     * what the conversation already read. A REPEAT means the SAME bytes
     * are already above — the hash of what we just read is the proof —
     * and that result is still in context, so returning them again
     * would bill the same content twice. The identity (size + mtime)
     * answers the other question: is this file still the one the
     * session saw? The call sits BELOW every error return on purpose: a
     * read that returned no content (an empty file, an offset past the
     * last line, a binary, a failure) must not be remembered as one —
     * the next identical request would then be answered with "it is
     * already above" for content that was never there. The image branch
     * above returns before this too: an image is the session's image
     * store's business (its bytes are attached once), not the text
     * ledger's. */
    NmFileVerdict verdict = NM_FILE_VERDICT_NONE;
    if (ctx && ctx->ledger && len > 0) {
        NmFileRead fr = {
            .path = path,
            .offset = offset,
            .limit = limit,
            .numbered = numbered,
            .hash = fnv1a_64(text, len),
            .size = have_pre ? (long long)pre.st_size : 0,
            .mtime_ns = have_pre ? stat_mtime_ns(&pre) : 0,
        };
        verdict = nm_file_ledger_note_read(ctx->ledger, &fr);
    }
    if (verdict == NM_FILE_VERDICT_REPEAT) {
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_format_result(
            "read_file: unchanged — an identical read of this file (same "
            "path, same offset/limit, same bytes) is already in this "
            "conversation above, and it is still in context. The content is "
            "not repeated here: use that result.\n",
            0);
        r.file_state = NM_FILE_VERDICT_REPEAT;
        return r;
    }

    /* Walk window lines spending the budget on whole rendered lines. */
    long keep_lines = 0;
    size_t consumed = 0;
    size_t i = start;
    while (i < len) {
        size_t eol = i;
        while (eol < len && text[eol] != '\n')
            eol++;
        size_t line_len = (eol < len) ? eol - i + 1 : len - i;
        /* +7 for a cat -n prefix (6 digits + TAB) when numbered. */
        size_t cost = line_len + (numbered ? 7 : 0);
        if (consumed + cost > NM_TOOL_MAX_OUTPUT - READ_MARKER_RESERVE)
            break;
        consumed += cost;
        keep_lines++;
        if (eol >= len)
            break;
        i = eol + 1;
        if (limit && keep_lines >= limit)
            break;
    }

    /* Build the body: numbered rendering or byte-exact slice. */
    char *body = malloc(consumed + keep_lines * 8 + 1);
    size_t bo = 0;
    i = start;
    long lineno = offset;
    long rendered = 0;
    while (i < len && rendered < keep_lines) {
        size_t eol = i;
        while (eol < len && text[eol] != '\n')
            eol++;
        size_t line_len = (eol < len) ? eol - i + 1 : len - i;
        if (numbered) {
            /* 16: never truncates for any long line number — snprintf
             * returns the would-be length, so a truncated write would
             * skew bo past the bytes actually written. */
            bo += (size_t)snprintf(body + bo, 16, "%6ld\t", lineno);
            memcpy(body + bo, text + i, line_len);
            bo += line_len;
            if (eol >= len)
                body[bo++] = '\n'; /* numbered view is a rendering */
        } else {
            memcpy(body + bo, text + i, line_len);
            bo += line_len;
        }
        lineno++;
        rendered++;
        if (eol >= len)
            break;
        i = eol + 1;
    }

    /* Truncation marker when lines were actually dropped (budget or
     * limit): names the omitted range and the resume offset (the
     * marker shape). A window that reaches the last line emits
     * nothing — the old `limit == 0` special case counted 0 lines and
     * still printed "lines A-B omitted (0 lines)". */
    long window_end = offset + keep_lines - 1;
    long remaining = total_lines > window_end ? total_lines - window_end : 0;
    size_t marker_len = 0;
    char marker[128];
    if (remaining > 0) {
        marker_len = (size_t)snprintf(
            marker, sizeof(marker),
            "... lines %ld-%ld omitted (%ld %s). Use offset=%ld to "
            "resume ...\n",
            window_end + 1, total_lines, remaining,
            remaining == 1 ? "line" : "lines", window_end + 1);
    }

    /* Append the resume marker through the shared truncation seam
     * (window head + caller message, capped at the budget). */
    body[bo] = '\0';
    char *full = marker_len
                     ? nm_truncate_tail(body, NM_TOOL_MAX_OUTPUT, marker)
                     : strdup(body);
    NmToolResult r = nm_tool_format_result((full && full[0]) ? full : NULL, 0);
    /* A windowed read is a PARTIAL VIEW (2), not a clamped render (1):
     * the rest of the file exists on disk and is not in context, which
     * is the fact the model has to act on (reminder.h's read-partial
     * rule). The window is the stronger statement, so it wins. */
    if (marker_len)
        r.truncated = 2;
    /* An empty file is COMPLETE — nothing was withheld — but it is
     * worth saying: the model asked for content and got none, and the
     * body's "(empty)" reads like a failed or wrong-path read
     * (reminder.h's empty-file). A DIRECTORY never reaches here: the
     * read fails now instead of reporting zero bytes. */
    if (len == 0)
        r.read_state = NM_READ_STATE_EMPTY;
    /* The ledger's verdict about the file itself (NONE, or CHANGED when
     * this path is not what the session last read — the fact behind the
     * `file-changed` reminder). REPEAT returned above. */
    r.file_state = verdict;
    free(full);
    free(body);
    free(text);
    free(path);
    nm_json_free(args);
    return r;
}

/* ---------------------------------------------------------------- */
/* edit_file                                                         */
/* ---------------------------------------------------------------- */

static NmToolResult edit_file_exec(const NmTool *tool, const char *args_json,
                                   const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args =
        nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");

    char *path = resolve_path(args, ctx);
    const char *old = arg_str(args, "old_string");
    const char *new = arg_str(args, "new_string");
    int replace_all = nm_json_get(args, "replace_all") && nm_json_bool(nm_json_get(args, "replace_all"));

    if (!path) {
        nm_json_free(args);
        return nm_tool_result_error("missing or empty path");
    }
    if (!old) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error("missing old_string");
    }
    if (!*old) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error(
            "old_string is empty: an empty search string matches everywhere "
            "and means nothing");
    }
    if (!new) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error(
            "missing new_string (use an empty string to delete the matched "
            "text)");
    }
    if (strcmp(old, new) == 0) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error(
            "old_string and new_string are identical (no-op edit)");
    }

    size_t len = 0;
    char *text = read_file_bytes(path, &len);
    if (!text) {
        NmToolResult r = read_failed_result(path);
        free(path);
        nm_json_free(args);
        return r;
    }
    if (!utf8_valid((const unsigned char *)text, len)) {
        free(text);
        free(path);
        nm_json_free(args);
        return nm_tool_result_error("file is not valid UTF-8");
    }

    /* Collect all literal matches over the whole text. */
    size_t olen = strlen(old), nlen = strlen(new);
    size_t cap = 8, nhits = 0;
    size_t *hits = malloc(cap * sizeof(*hits));
    long at = 0;
    while ((at = find_literal(text, len, old, (size_t)at)) >= 0) {
        if (nhits == cap) {
            cap *= 2;
            size_t *nh = realloc(hits, cap * sizeof(*nh));
            if (!nh) {
                free(hits);
                free(text);
                free(path);
                nm_json_free(args);
                return nm_tool_result_error("out of memory");
            }
            hits = nh;
        }
        hits[nhits++] = (size_t)at;
        at += (long)olen;
    }

    if (nhits == 0) {
        char *msg = malloc(strlen(path) + 128);
        if (msg)
            snprintf(msg, strlen(path) + 128,
                     "no match for old_string in %s; read the file fresh "
                     "before editing",
                     path);
        free(hits);
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    if (nhits > 1 && !replace_all) {
        /* Name the match lines so the model can disambiguate. */
        size_t need = strlen(path) + 128 + nhits * 12;
        char *msg = malloc(need);
        if (msg) {
            size_t cap = strlen(path) + 128 + nhits * 12;
            size_t used = 0;
            char *p = msg + snprintf(msg, cap,
                                     "old_string occurs %zu times (lines ",
                                     nhits);
            for (size_t i = 0; i < nhits && i < 10; i++) {
                used = (size_t)(p - msg);
                p += (size_t)snprintf(p, cap - used, "%s%ld", i ? ", " : "",
                                      line_at(text, hits[i]));
            }
            if (nhits > 10) {
                used = (size_t)(p - msg);
                p += (size_t)snprintf(p, cap - used, ", ...");
            }
            used = (size_t)(p - msg);
            snprintf(p, cap - used,
                     "); include surrounding lines to make it unique, or set "
                     "replace_all");
        }
        free(hits);
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }

    /* Splice: one pass writes the new text into a single output
     * buffer sized exactly. */
    size_t out_len = len + nhits * (nlen > olen ? nlen - olen : 0);
    char *out = malloc(out_len + 1);
    if (!out) {
        free(hits);
        free(text);
        free(path);
        nm_json_free(args);
        return nm_tool_result_error("out of memory");
    }
    size_t wi = 0, prev = 0;
    for (size_t i = 0; i < nhits; i++) {
        memcpy(out + wi, text + prev, hits[i] - prev);
        wi += hits[i] - prev;
        memcpy(out + wi, new, nlen);
        wi += nlen;
        prev = hits[i] + olen;
    }
    memcpy(out + wi, text + prev, len - prev);
    wi += len - prev;
    out[wi] = '\0';

    /* Byte-exact write (LF stays LF; no translation) through the
     * family's atomic seam: a crash, disk-full or kill mid-write leaves
     * the previous content intact instead of a truncated file. The seam
     * carries the target's mode onto the replacement and refuses what a
     * rename would silently destroy (a read-only file, a link). */
    int werr = 0;
    mode_t wmode = 0;
    WriteOutcome wout = write_atomic(path, out, wi, &werr, &wmode);
    if (wout != WRITE_OK) {
        char *msg = write_refusal_message(path, wout, werr, wmode);
        free(out);
        free(hits);
        free(text);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    free(out);

    /* The model's own write (file_ledger.h): what the session knew
     * about this file's content is stale now, and the newest copy is
     * the model's own. Without this, a read after the model's own edit
     * would be reported as a change somebody else made. */
    if (ctx && ctx->ledger)
        nm_file_ledger_note_write(ctx->ledger, path);

    /* Status line: path, count, match lines; then a mini context
     * diff of the replaced span (the span is short by construction).
     * The diff's exact size is
     * computed, never estimated: a multi-line new_string can need
     * several times olen + nlen once markers and terminators are
     * counted. */
    size_t need = strlen(path) + 128 + nhits * 12 +
                  diff_render_len(old) + diff_render_len(new) + 16;
    char *body = malloc(need);
    if (!body) {
        free(hits);
        free(text);
        free(path);
        nm_json_free(args);
        return nm_tool_result_error("out of memory");
    }
    char *p = body;
    size_t bcap = need;
    size_t used = 0;
    p += (size_t)snprintf(p, bcap, "Edited %s: replaced %zu occurrence%s at "
                                   "line%s ",
                          path, nhits, nhits == 1 ? "" : "s",
                          nhits == 1 ? "" : "s");
    for (size_t i = 0; i < nhits && i < 10; i++) {
        used = (size_t)(p - body);
        p += (size_t)snprintf(p, bcap - used, "%s%ld", i ? ", " : "",
                              line_at(text, hits[i]));
    }
    if (nhits > 10) {
        used = (size_t)(p - body);
        p += (size_t)snprintf(p, bcap - used, ", ...");
    }
    used = (size_t)(p - body);
    p += (size_t)snprintf(p, bcap - used, "\n");
    /* Mini diff: '-'-prefixed old lines, then '+'-prefixed new lines
     * (split on LF only). */
    for (const char *q = old; *q;) {
        const char *nl = strchr(q, '\n');
        size_t ll = nl ? (size_t)(nl - q) : strlen(q);
        *p++ = '-';
        memcpy(p, q, ll);
        p += ll;
        *p++ = '\n';
        q = nl ? nl + 1 : q + ll;
    }
    for (const char *q = new; *q;) {
        const char *nl = strchr(q, '\n');
        size_t ll = nl ? (size_t)(nl - q) : strlen(q);
        *p++ = '+';
        memcpy(p, q, ll);
        p += ll;
        *p++ = '\n';
        q = nl ? nl + 1 : q + ll;
    }
    *p = '\0';

    free(hits);
    free(text);
    free(path);
    nm_json_free(args);
    NmToolResult r = nm_tool_format_result(body, 0);
    free(body);
    return r;
}

/* ---------------------------------------------------------------- */
/* write_file                                                        */
/* ---------------------------------------------------------------- */

static NmToolResult write_file_exec(const NmTool *tool, const char *args_json,
                                    const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args =
        nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");

    char *path = resolve_path(args, ctx);
    if (!path) {
        nm_json_free(args);
        return nm_tool_result_error("missing or empty path");
    }
    /* `content' is REQUIRED: an absent key (or a non-string) is a
     * validation error, distinct from the empty string, which is a
     * legal create-empty / truncate-to-zero. The schema says so too. */
    NmJson *jcontent = nm_json_get(args, "content");
    if (!jcontent || nm_json_type(jcontent) != NM_JSON_STRING) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error(
            "missing content (an empty string creates or truncates to an "
            "empty file)");
    }
    const char *content = nm_json_str(jcontent);
    size_t clen = strlen(content);

    /* A missing (or non-directory) parent REFUSES: the blast radius is
     * exactly one file, so a typo'd path must error and name the fix
     * rather than silently materialize a tree of typos. */
    char *parent = parent_dir_of(path);
    struct stat pst;
    if (!parent || stat(parent, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
        const char *dir = parent ? parent : path;
        size_t need = strlen(dir) + 128;
        char *msg = malloc(need);
        if (msg)
            snprintf(msg, need,
                     "no such directory: %s — create it first "
                     "(run_command \"mkdir -p %s\")",
                     dir, dir);
        free(parent);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    free(parent);

    /* created vs overwrote comes from the pre-write size (an existence
     * probe, never a read); -1 means the file was not there. */
    long old_size = probe_file_size(path);
    int werr = 0;
    mode_t wmode = 0;
    WriteOutcome wout = write_atomic(path, content, clen, &werr, &wmode);
    if (wout != WRITE_OK) {
        char *msg = write_refusal_message(path, wout, werr, wmode);
        free(path);
        nm_json_free(args);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }

    /* The model's own write (file_ledger.h): the file is no longer
     * what the session read, and the model is the one who changed it —
     * the ledger must not later report that as somebody else's edit. */
    if (ctx && ctx->ledger)
        nm_file_ledger_note_write(ctx->ledger, path);

    /* The result is a SUMMARY, never the content (the model knows what
     * it wrote; echoing it burns the output budget for nothing). Line
     * count is over the NEW content, and a missing final newline is
     * reported because byte-exact means the omission was written as
     * given. */
    size_t nl = 0;
    for (size_t i = 0; i < clen; i++)
        if (content[i] == '\n')
            nl++;
    int no_trailing = clen > 0 && content[clen - 1] != '\n';
    size_t lines = nl + (no_trailing ? 1 : 0);

    size_t need = strlen(path) + 200;
    char *body = malloc(need);
    if (!body) {
        free(path);
        nm_json_free(args);
        return nm_tool_result_error("out of memory");
    }
    size_t used;
    if (old_size >= 0)
        used = (size_t)snprintf(body, need,
                                "Wrote %s: %zu bytes, %zu %s (overwrote "
                                "%ld bytes",
                                path, clen, lines,
                                lines == 1 ? "line" : "lines", old_size);
    else
        used = (size_t)snprintf(body, need,
                                "Wrote %s: %zu bytes, %zu %s (created",
                                path, clen, lines,
                                lines == 1 ? "line" : "lines");
    if (no_trailing)
        used += (size_t)snprintf(body + used, need - used,
                                 "; no trailing newline");
    snprintf(body + used, need - used, ")\n");

    NmToolResult r = nm_tool_format_result(body, 0);
    free(body);
    free(path);
    nm_json_free(args);
    return r;
}

/* ---------------------------------------------------------------- */
/* list_dir                                                          */
/* ---------------------------------------------------------------- */

#ifdef _WIN32
#include <windows.h>

/* UTF-8 -> UTF-16 for the W find APIs (heap via LocalAlloc, caller
 * LocalFrees — same convention as tools_spawn_w32.c). */
static wchar_t *utf8_to_wide_path(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = LocalAlloc(LMEM_FIXED, (size_t)n * sizeof(wchar_t));
    if (!w)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
#else
#include <dirent.h>
#endif

static NmToolResult list_dir_exec(const NmTool *tool, const char *args_json,
                                  const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args =
        nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");
    char *path = resolve_path(args, ctx);
    nm_json_free(args);
    if (!path)
        return nm_tool_result_error("missing or empty path");

    char *body = malloc(NM_TOOL_MAX_OUTPUT + NM_TOOL_BODY_SLACK);
    size_t bo = 0;
    if (!body) {
        free(path);
        return nm_tool_result_error("out of memory");
    }
    int nentries = 0;
#ifdef _WIN32
    /* FindFirstFileW is the only find API on MinGW that sees UTF-8
     * paths correctly; convert (LocalFree pattern from
     * tools_spawn_w32.c). */
    wchar_t *wpath = utf8_to_wide_path(path);
    if (!wpath) {
        free(body);
        free(path);
        return nm_tool_result_error("out of memory");
    }
    wchar_t wpat[1024];
    _snwprintf(wpat, 1024, L"%s\\*", wpath);
    wpat[1023] = L'\0';
    LocalFree(wpath);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        free(body);
        char *msg = malloc(strlen(path) + 64);
        if (msg)
            snprintf(msg, strlen(path) + 64, "cannot list %s", path);
        free(path);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    do {
        char name[256];
        /* names are UTF-16; downconvert to the active code page —
         * ASCII-safe for our own files; non-ASCII fidelity is a
         * phase-6 concern (kitty charset frames). */
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name,
                            sizeof(name), NULL, NULL);
        const char *mark = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                               ? "/"
                               : "";
        bo += (size_t)snprintf(body + bo, NM_TOOL_MAX_OUTPUT + NM_TOOL_BODY_SLACK - bo,
                               "%s%s\n", name, mark);
        nentries++;
    } while (FindNextFileW(h, &fd) && bo < NM_TOOL_MAX_OUTPUT);
    FindClose(h);
#else
    DIR *d = opendir(path);
    if (!d) {
        free(body);
        char *msg = malloc(strlen(path) + 64);
        if (msg)
            snprintf(msg, strlen(path) + 64, "cannot list %s", path);
        free(path);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    struct dirent *ent;
    char full[4096];
    while ((ent = readdir(d)) != NULL) {
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        struct stat st;
        const char *mark = (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                               ? "/"
                               : "";
        bo += (size_t)snprintf(body + bo, NM_TOOL_MAX_OUTPUT + NM_TOOL_BODY_SLACK - bo,
                               "%s%s\n", ent->d_name, mark);
        nentries++;
        if (bo >= NM_TOOL_MAX_OUTPUT)
            break;
    }
    closedir(d);
#endif
    (void)nentries;
    free(path);
    /* The listing stopped at the budget: say so through the shared
     * truncation seam (the tool output cannot be resumed from an
     * offset, so the notice names the budget, not a cursor). */
    int truncated = bo >= NM_TOOL_MAX_OUTPUT;
    char *shaped = NULL;
    if (truncated) {
        char marker[96];
        snprintf(marker, sizeof(marker),
                 "\n... output truncated at the %d-byte budget ...\n",
                 NM_TOOL_MAX_OUTPUT);
        shaped = nm_truncate_tail(body, NM_TOOL_MAX_OUTPUT, marker);
    } else if (bo) {
        shaped = strdup(body);
    }
    NmToolResult r = nm_tool_format_result(shaped, 0);
    if (truncated)
        r.truncated = 1; /* the walk stopped at the budget */
    free(shaped);
    free(body);
    return r;
}

/* Worker-side entry for list_dir: the same synchronous body the parent
 * used to run in-process. The hidden `__tool` process calls it. */
static NmToolResult list_dir_run(const char *args_json, NmToolCtx *ctx)
{
    return list_dir_exec(NULL, args_json, ctx);
}

/* ---------------------------------------------------------------- */
/* search_dir                                                        */
/* ---------------------------------------------------------------- */

/* Literal-string search, character-level scan, no regex. The root is
 * a directory (recursively walked) or a single file (searched on its
 * own) — the model often already knows the file it wants. Reports
 * path:line:content for every line containing the needle, under the
 * output budget. */

/* Bytes of a matching line's content shown for one hit (the rest of
 * the line is dropped — the model greps for the line, then reads it). */
#define SEARCH_LINE_CLAMP 200

/* How one file's scan ended. The recursive walk only cares WHETHER the
 * file was searched (a binary blob inside a tree is skipped silently),
 * but an explicit FILE root must tell "searched, no hits" apart from
 * "never searched" — the whole reason a path that is not a directory
 * is an error instead of a silent miss — so the reason survives to the
 * caller's message. */
typedef enum
{
    SEARCH_FILE_UNREADABLE = 0, /* could not be read at all */
    SEARCH_FILE_NOT_TEXT,       /* read, but not UTF-8 text */
    SEARCH_FILE_SEARCHED        /* scanned (zero hits is still searched) */
} SearchFileOutcome;

static SearchFileOutcome search_file(const char *path, const char *needle,
                                     char *body, size_t *bo)
{
    size_t len = 0;
    char *text = read_file_bytes(path, &len);
    if (!text)
        return SEARCH_FILE_UNREADABLE;
    if (!utf8_valid((const unsigned char *)text, len)) {
        free(text);
        return SEARCH_FILE_NOT_TEXT;
    }
    long lineno = 1;
    size_t line_start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n') {
            if (i > line_start && find_literal(text + line_start, i - line_start, needle,
                                               0) >= 0) {
                /* The line clamp is a byte count but the line is text:
                 * a fixed 200 split a 2-byte letter and the hit came
                 * out with a lone 0xC3 in it. */
                size_t clen =
                    nm_utf8_clamp_len(text + line_start, i - line_start,
                                      SEARCH_LINE_CLAMP);
                /* Room is checked before the append: snprintf's return
                 * value counts bytes it did NOT write, so adding it to
                 * *bo would step over the NUL and leave a hole of
                 * uninitialized bytes before the next hit. */
                size_t room = NM_TOOL_MAX_OUTPUT + NM_TOOL_BODY_SLACK - 1 - *bo;
                int w = snprintf(body + *bo, room + 1, "%s:%ld:%.*s\n", path,
                                 lineno, (int)clen, text + line_start);
                if (w < 0 || (size_t)w > room) {
                    /* One entry cannot fit — only possible with a
                     * pathologically long path this close to the
                     * budget. Mark the budget spent so the caller adds
                     * its truncation notice; the body itself stays
                     * NUL-terminated for strlen. */
                    *bo = NM_TOOL_MAX_OUTPUT;
                    break;
                }
                *bo += (size_t)w;
                if (*bo >= NM_TOOL_MAX_OUTPUT)
                    break;
            }
            lineno++;
            line_start = i + 1;
        }
    }
    free(text);
    return SEARCH_FILE_SEARCHED;
}

/* Returns nonzero when `dir' was actually searched. Only the ROOT's
 * answer matters to the caller: a subdirectory that cannot be opened
 * is skipped silently (a stale entry, a race), but a root that cannot
 * be opened is the whole call failing — see search_dir_exec. */
static int search_dir_walk(const char *dir, const char *needle, char *body,
                           size_t *bo, int depth)
{
    if (depth > 8 || *bo >= NM_TOOL_MAX_OUTPUT)
        return 1; /* out of depth/budget, not a failure to open */
    /* Skip VCS/build noise: .git, node_modules, build dirs. */
#ifdef _WIN32
    wchar_t *wdir = utf8_to_wide_path(dir);
    if (!wdir)
        return 0; /* unsearchable path (allocation), not a miss */
    wchar_t wpat[1024];
    _snwprintf(wpat, 1024, L"%s\\*", wdir);
    wpat[1023] = L'\0';
    LocalFree(wdir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    do {
        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name,
                            sizeof(name), NULL, NULL);
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        char full[2048];
        snprintf(full, sizeof(full), "%s\\%s", dir, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 || strcmp(name, "build") == 0)
                continue;
            search_dir_walk(full, needle, body, bo, depth + 1);
        } else {
            search_file(full, needle, body, bo);
        }
    } while (FindNextFileW(h, &fd) && *bo < NM_TOOL_MAX_OUTPUT);
    FindClose(h);
    return 1;
#else
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    struct dirent *ent;
    char full[4096];
    while ((ent = readdir(d)) != NULL && *bo < NM_TOOL_MAX_OUTPUT) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(ent->d_name, ".git") == 0 || strcmp(ent->d_name, "node_modules") == 0 || strcmp(ent->d_name, "build") == 0)
                continue;
            search_dir_walk(full, needle, body, bo, depth + 1);
        } else {
            search_file(full, needle, body, bo);
        }
    }
    closedir(d);
    return 1;
#endif
}

static NmToolResult search_dir_exec(const NmTool *tool, const char *args_json,
                                    const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args =
        nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");
    char *path = resolve_path(args, ctx);
    const char *needle_raw = arg_str(args, "needle");
    char *needle = needle_raw ? strdup(needle_raw) : NULL;
    nm_json_free(args); /* needle copied; path is malloc'd */
    if (!path) {
        free(needle);
        return nm_tool_result_error("missing or empty path");
    }
    if (!needle || !*needle) {
        free(path);
        free(needle);
        return nm_tool_result_error("missing or empty needle");
    }

    char *body = malloc(NM_TOOL_MAX_OUTPUT + NM_TOOL_BODY_SLACK);
    if (!body) {
        free(path);
        free(needle);
        return nm_tool_result_error("out of memory");
    }
    size_t bo = 0;
    /* The root is a DIRECTORY (walk it) or a single FILE (search just
     * it) — the model often already knows the file it wants. The stat
     * picks between them: a non-ASCII directory path on Windows fails
     * stat but still takes the walk's wide-API path, so the
     * fall-through is the directory case and never a single-file
     * attempt on a directory (fopen on a directory SUCCEEDS on POSIX
     * and would read back as an empty "no hits").
     *
     * A root that is NEITHER is this call FAILING, never "no hits":
     * the empty body used to shape into an ok result with a bare
     * "(empty)" Output section, indistinguishable from a real miss,
     * so an agent that passed a bad path read the silence as a miss
     * and re-issued the same search. */
    struct stat rst;
    const char *why = NULL;
    if (stat(path, &rst) == 0 && S_ISREG(rst.st_mode)) {
        switch (search_file(path, needle, body, &bo)) {
        case SEARCH_FILE_SEARCHED:
            break;
        case SEARCH_FILE_NOT_TEXT:
            why = "not a UTF-8 text file";
            break;
        default:
            why = "not a readable file";
            break;
        }
    } else if (!search_dir_walk(path, needle, body, &bo, 0)) {
        why = "not a readable file or directory";
    }
    if (why) {
        free(body);
        /* "cannot search " (14) + path + ": " (2) + why + NUL. */
        size_t need = strlen(path) + strlen(why) + 18;
        char *msg = malloc(need);
        if (msg)
            snprintf(msg, need, "cannot search %s: %s", path, why);
        free(path);
        free(needle);
        NmToolResult r = nm_tool_result_error(msg);
        free(msg); /* the constructor copies the text */
        return r;
    }
    free(path);
    free(needle);
    /* Same seam as list_dir: the walk stopped at the budget, so name
     * the budget (search hits are not resumable from an offset). */
    int truncated = bo >= NM_TOOL_MAX_OUTPUT;
    char *shaped = NULL;
    if (truncated) {
        char marker[96];
        snprintf(marker, sizeof(marker),
                 "\n... output truncated at the %d-byte budget ...\n",
                 NM_TOOL_MAX_OUTPUT);
        shaped = nm_truncate_tail(body, NM_TOOL_MAX_OUTPUT, marker);
    } else if (bo) {
        shaped = strdup(body);
    }
    NmToolResult r = nm_tool_format_result(shaped, 0);
    if (truncated)
        r.truncated = 1; /* the walk stopped at the budget */
    free(shaped);
    free(body);
    return r;
}

/* Worker-side entries: the synchronous bodies the hidden __tool process
 * runs. The parent's vtable below points every file tool at the one
 * generic process runner. */
static NmToolResult read_file_run(const char *args_json, NmToolCtx *ctx)
{
    return read_file_exec(NULL, args_json, ctx);
}
static NmToolResult write_file_run(const char *args_json, NmToolCtx *ctx)
{
    return write_file_exec(NULL, args_json, ctx);
}
static NmToolResult edit_file_run(const char *args_json, NmToolCtx *ctx)
{
    return edit_file_exec(NULL, args_json, ctx);
}
static NmToolResult search_dir_run(const char *args_json, NmToolCtx *ctx)
{
    return search_dir_exec(NULL, args_json, ctx);
}

/* ---------------------------------------------------------------- */
/* vtables                                                           */
/* ---------------------------------------------------------------- */

static const char read_file_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Target path, "
    "absolute or relative to workdir; tilde is expanded.\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Base directory "
    "for a relative path; defaults to the agent's working "
    "directory.\"},"
    "\"line_numbers\":{\"type\":\"boolean\",\"description\":\"Prefix each "
    "line with its 1-based number in cat -n style (N\\tcontent). Off by "
    "default.\"},"
    "\"offset\":{\"type\":\"integer\",\"description\":\"1-based first line "
    "to return. An offset past the last line is an error.\"},"
    "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum line count. "
    "A window running past the last line is clamped.\"}},"
    "\"required\":[\"path\"]}";

static const char edit_file_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Target path; the match "
    "is over the whole file text (multiline strings are first-class, "
    "CR-sensitive on CRLF files).\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Base directory for a "
    "relative path.\"},"
    "\"old_string\":{\"type\":\"string\",\"description\":\"Literal text to "
    "replace; must occur exactly once unless replace_all is true.\"},"
    "\"new_string\":{\"type\":\"string\",\"description\":\"Replacement "
    "text, written verbatim; an empty string deletes the matched "
    "text.\"},"
    "\"replace_all\":{\"type\":\"boolean\",\"description\":\"Replace every "
    "occurrence instead of requiring a unique match.\"}},"
    "\"required\":[\"path\",\"old_string\",\"new_string\"]}";

static const char write_file_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Target path; the "
    "file's entire new content is written verbatim (LF stays LF; no "
    "newline translation).\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Base directory for "
    "a relative path.\"},"
    "\"content\":{\"type\":\"string\",\"description\":\"The file's complete "
    "new content, byte-exact. An empty string creates or truncates to an "
    "empty file. For targeted changes to an existing file use "
    "edit_file.\"}},"
    "\"required\":[\"path\",\"content\"]}";

static const char list_dir_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Directory to list; "
    "entries are names, directories suffixed with /.\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Base directory for "
    "a relative path.\"}},"
    "\"required\":[\"path\"]}";

static const char search_dir_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Directory to search "
    "recursively (VCS and build noise skipped), or a single file to search "
    "on its own; a path that is neither is an error, not a silent "
    "miss.\"},"
    "\"workdir\":{\"type\":\"string\",\"description\":\"Base directory for "
    "a relative path.\"},"
    "\"needle\":{\"type\":\"string\",\"description\":\"Literal string to "
    "find; no regex.\"}},"
    "\"required\":[\"path\",\"needle\"]}";

/* ---------------------------------------------------------------- */
/* load_skill (Agent Skills activation)                              */
/* ---------------------------------------------------------------- */

/* The guide's "dedicated tool activation", in nevermore's shape: the
 * model reads a skill's instructions BY NAME, and the result names the
 * directory the instructions' relative paths live in. The frontmatter
 * is stripped (discovery already read it) and the body rides the one
 * result shape every tool uses — a status line, then Output:.
 *
 * There is no permission gate to allowlist: nevermore's file tools read
 * anything on this machine already, which is the product's contract, so
 * a bundled references/ file is a normal read_file away. */
static const char load_skill_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"The skill's name, "
    "exactly as the <skills> block lists it.\"}},"
    "\"required\":[\"name\"]}";

static NmToolResult load_skill_exec(const NmTool *tool,
                                    const char *args_json,
                                    const NmToolCtx *ctx)
{
    (void)tool;
    const char *jerr = NULL;
    NmJson *args = nm_json_parse(args_json, strlen(args_json), &jerr);
    if (!args)
        return nm_tool_result_error("arguments are not a JSON object");
    NmJson *jn = nm_json_get(args, "name");
    const char *name = jn ? nm_json_str(jn) : NULL;
    if (!name || !*name) {
        nm_json_free(args);
        return nm_tool_result_error("missing or empty name");
    }

    const NmSkills *skills = ctx ? ctx->skills : NULL;
    if (!skills || nm_skills_count(skills) == 0) {
        nm_json_free(args);
        return nm_tool_result_error(
            "no skills are available: nothing was discovered under "
            ".agents/skills");
    }

    const NmSkill *sk = nm_skills_find(skills, name);
    if (!sk) {
        /* A near miss names the miss (the model read the menu; a wrong
         * guess is its own fact), and never a fuzzy match. */
        char msg[NM_SKILL_NAME_MAX + 96];
        snprintf(msg, sizeof(msg),
                 "no skill named '%.64s' — the <skills> block lists what "
                 "was found",
                 name);
        nm_json_free(args);
        return nm_tool_result_error(msg);
    }
    nm_json_free(args);

    size_t blen = 0;
    char *body = nm_skill_body(sk, &blen);
    if (!body) {
        char msg[NM_SKILL_PATH_MAX + 32];
        snprintf(msg, sizeof(msg), "cannot read %s/SKILL.md", sk->dir);
        return nm_tool_result_error(msg);
    }

    /* The directory line comes first: a skill's instructions reference
     * its bundled files by RELATIVE path, and the model resolves them
     * from here (the guide's own note on what a dedicated tool owes). */
    size_t need = strlen(sk->dir) + blen + 160;
    char *text = malloc(need);
    if (!text) {
        free(body);
        return nm_tool_result_error("out of memory");
    }
    snprintf(text, need,
             "Skill directory: %s\n"
             "Relative paths in this skill are relative to that "
             "directory.\n\n%s",
             sk->dir, body);
    free(body);

    char status[NM_SKILL_NAME_MAX + 32];
    snprintf(status, sizeof(status), "Loaded skill '%s'", sk->name);
    NmToolResult r = nm_tool_result_head(status, 1, text);
    free(text);
    return r;
}

static NmToolResult load_skill_run(const char *args_json, NmToolCtx *ctx)
{
    return load_skill_exec(NULL, args_json, ctx);
}

const NmTool nm_tool_read_file = {
    .name = "read_file",
    /* The image case comes FIRST: the model reads this list to find out
     * how to look at something, and "Read a UTF-8 text file" reads as a
     * text tool (the 2026-10-11 wire: 116 requests of pixel archaeology
     * with read_file on a PNG never once tried).
     *
     * It is also stated as the model's OWN act, the way the harnesses
     * that get this right say it ("This tool allows Claude Code to read
     * images ... presented visually as Claude Code is a multimodal
     * LLM"; Codex's "View a local image file ... when visual inspection
     * is needed"; Gemini CLI's "Handles text, images (PNG, JPG, ...)").
     * "Attached to the conversation" alone left the model to work out
     * that the attachment reaches IT: gemini-3.8-flash read a PNG here
     * and answered "I cannot see images" (wire, 2026-10-28) with the
     * picture in the next request. The imperative is the same
     * harnesses' — a path the user hands over is read, not described —
     * and is stated here as well as in the system prompt's gated twin
     * because THIS is the text a model reads while choosing a tool. */
    .description = "Read a file. This reads images too: a PNG/JPEG/GIF is "
                   "attached to the conversation and shown to you as a "
                   "picture — you see it, it is never returned as bytes — "
                   "so a path the user gives you (a screenshot, a diagram, "
                   "a rendering) is worth reading here. Another image "
                   "container (WebP, BMP, ...) is named but not attached, "
                   "so convert it to PNG/JPEG/GIF first. A UTF-8 text file "
                   "is returned byte-exact, optionally line-numbered and "
                   "windowed (offset/limit)",
    .emoji = "📖",
    .params_schema = read_file_schema,
    .execute = nm_tool_process_exec,
    .run = read_file_run,
    .ctx_flags = NM_TOOL_CTX_LEDGER,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
const NmTool nm_tool_load_skill = {
    .name = "load_skill",
    .description = "Read a discovered Agent Skill's instructions by name. "
                   "The <skills> block in the system prompt lists the "
                   "names; the result is that skill's SKILL.md body, and "
                   "names its directory so the files the instructions "
                   "reference resolve",
    .emoji = "📜",
    .params_schema = load_skill_schema,
    .execute = nm_tool_process_exec,
    .run = load_skill_run,
    .ctx_flags = NM_TOOL_CTX_SKILLS,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
const NmTool nm_tool_edit_file = {
    .name = "edit_file",
    .description = "Edit a file by literal find/replace; the old_string "
                   "must match uniquely unless replace_all. For whole-file "
                   "creation or a complete rewrite, use write_file",
    .emoji = "✏️",
    .params_schema = edit_file_schema,
    .execute = nm_tool_process_exec,
    .run = edit_file_run,
    .ctx_flags = NM_TOOL_CTX_LEDGER,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
const NmTool nm_tool_write_file = {
    .name = "write_file",
    .description = "Write a file's entire content, byte-exact (create or "
                   "overwrite). For a targeted change to an existing file, "
                   "use edit_file, which fails safely when the match is "
                   "ambiguous",
    .emoji = "📝",
    .params_schema = write_file_schema,
    .execute = nm_tool_process_exec,
    .run = write_file_run,
    .ctx_flags = NM_TOOL_CTX_LEDGER,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
const NmTool nm_tool_list_dir = {
    .name = "list_dir",
    .description = "List directory entries (directories suffixed with /)",
    .emoji = "📂",
    .params_schema = list_dir_schema,
    .execute = nm_tool_process_exec,
    .run = list_dir_run,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
const NmTool nm_tool_search_dir = {
    .name = "search_dir",
    .description = "Search files recursively for a literal string (no "
                   "regex), or a single file when the path names one; "
                   "reports path:line:content",
    .emoji = "🔍",
    .params_schema = search_dir_schema,
    .execute = nm_tool_process_exec,
    .run = search_dir_run,
    .begin = nm_tool_process_begin,
    .step = nm_tool_process_step,
    .source = nm_tool_process_source,
    .deadline_ms = nm_tool_process_deadline_ms,
    .end = nm_tool_process_end,
};
