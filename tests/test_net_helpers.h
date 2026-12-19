/* Socket helpers shared by the wire tests: WSAStartup on Windows
 * (the tests talk raw sockets directly, not through transport.c),
 * a scratch-dir resolver that works on both platforms and wipes what
 * an earlier run left there, small MinGW shims, and the
 * offline-catalog pin every app/provider test needs. POSIX/Windows
 * dual. */

#ifndef TEST_NET_HELPERS_H
#define TEST_NET_HELPERS_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <direct.h> /* _chdir/_getpid/_rmdir/_wrmdir */
#include <io.h>     /* _findfirst/_wfindfirst */
#include <process.h>
#include <stdint.h> /* intptr_t */
#include <wchar.h>  /* wcscmp/wcslen/swprintf */
#define getpid      _getpid
#define mkdir(d, m) _mkdir(d)
/* Spelled out so this header stays free of <windows.h>, which every
 * test TU would then inherit (its min/max macros, its winsock
 * ordering). */
#ifndef FILE_ATTRIBUTE_REPARSE_POINT
#define FILE_ATTRIBUTE_REPARSE_POINT 0x0400
#endif
#else
#include <dirent.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define TEST_NET_HELPERS_UNUSED __attribute__((unused))
#else
#define TEST_NET_HELPERS_UNUSED
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

/* MinGW shims: close() -> closesocket(), usleep() -> Sleep(). */
#define close(s)   closesocket(s)
#define usleep(us) Sleep((DWORD)((us) / 1000))

/* Every socket call in the tests needs WSA initialized first. */
static int test_wsa_init(void) TEST_NET_HELPERS_UNUSED;
static int test_wsa_init(void)
{
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0 ? 0 : -1;
}
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

static int test_wsa_init(void) TEST_NET_HELPERS_UNUSED;
static int test_wsa_init(void)
{
    return 0; /* POSIX: nothing to init */
}
#endif

/* Bind a listener on the LAST address "localhost" resolves to, so a
 * connect by NAME must walk past the earlier one(s). That makes the
 * transport's bounded connect walk deterministic to exercise whatever
 * the resolver's family order is (glibc ranks IPv4 first; other stacks
 * may not). Returns the listening fd with *port filled, or -1 when the
 * name resolves to a single address (nothing to walk), a list whose
 * first and last entries are the SAME address (nothing to walk PAST —
 * the walk's first dial is then the listener this helper binds, and no
 * address is ever abandoned — the shape a macOS CI VM produced), or the
 * tail family has no loopback
 * to bind — all healthy boxes, which callers report as "walk not
 * exercised" rather than a failure. */
static int test_bind_last_localhost_addr(int *port) TEST_NET_HELPERS_UNUSED;
static int test_bind_last_localhost_addr(int *port)
{
    struct addrinfo hints, *res = NULL, *ai;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (getaddrinfo("localhost", "0", &hints, &res) != 0 || !res)
        return -1;
    struct sockaddr_storage first, last;
    socklen_t first_len = 0, last_len = 0;
    int n = 0;
    for (ai = res; ai; ai = ai->ai_next) {
        if ((size_t)ai->ai_addrlen > sizeof(last))
            continue;
        if (n == 0) {
            memcpy(&first, ai->ai_addr, ai->ai_addrlen);
            first_len = (socklen_t)ai->ai_addrlen;
        }
        memcpy(&last, ai->ai_addr, ai->ai_addrlen);
        last_len = (socklen_t)ai->ai_addrlen;
        n++;
    }
    freeaddrinfo(res);
    if (n < 2 || last_len == 0)
        return -1;
    if (first_len == last_len && memcmp(&first, &last, last_len) == 0)
        return -1;

    int fd = socket(last.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0)
        return -1;
    if (bind(fd, (struct sockaddr *)&last, last_len) < 0) {
        close(fd);
        return -1;
    }
    socklen_t gl = last_len;
    if (getsockname(fd, (struct sockaddr *)&last, &gl) < 0) {
        close(fd);
        return -1;
    }
    if (last.ss_family == AF_INET)
        *port = ntohs(((struct sockaddr_in *)&last)->sin_port);
    else
        *port = ntohs(((struct sockaddr_in6 *)&last)->sin6_port);
    if (listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The scratch cwd is a pid formatting, never a user path:
 * "/tmp/nm-test-cwd-2147483647" is 28 bytes, and Windows' spelling
 * under C:/Users/Public is 36. This is both the room the helpers
 * below keep and the bound a caller appends a leaf to — so a
 * "%s/leaf" snprintf into a buffer sized from it is provably a fit
 * instead of a 511-byte maybe (-Wformat-truncation). */
#define TEST_SCRATCH_DIR_MAX 64

/* The scratch cwd test_chdir_to_scratch() selected (the current
 * directory), for tests that need their own subdirectory beside it —
 * a config file, a fixture tree — without guessing the temp root. */
static const char *test_scratch_dir(void) TEST_NET_HELPERS_UNUSED;
static const char *test_scratch_dir(void)
{
    static char dir[TEST_SCRATCH_DIR_MAX];
#ifdef _WIN32
    snprintf(dir, sizeof(dir), "C:/Users/Public/nm-test-cwd-%d",
             (int)getpid());
#else
    snprintf(dir, sizeof(dir), "/tmp/nm-test-cwd-%d", (int)getpid());
#endif
    return dir;
}

/* "dir/leaf", on the heap: the walk below appends to a path of any
 * depth, so the size is computed rather than a fixed buffer a deep
 * tree could outgrow. NULL on OOM. */
static char *test_join_path(const char *dir, const char *leaf)
    TEST_NET_HELPERS_UNUSED;
static char *test_join_path(const char *dir, const char *leaf)
{
    size_t n = strlen(dir) + 1 + strlen(leaf) + 1;
    char *p = malloc(n);
    if (p)
        snprintf(p, n, "%s/%s", dir, leaf);
    return p;
}

#ifdef _WIN32
/* MultiByteToWideChar, spelled out so this header stays free of
 * <windows.h> (its min/max macros, its winsock ordering): the CRT's
 * wide file calls below take UTF-16, and the fixtures' paths are
 * UTF-8 (the app's own mention lookup is wide too). */
__declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned int cp,
                                                        unsigned long flags,
                                                        const char *str,
                                                        int cbmb, wchar_t *widestr,
                                                        int cchwide);
#ifndef CP_UTF8
#define CP_UTF8 65001
#endif

/* UTF-8 -> a fresh UTF-16 string (NULL on OOM or a bad sequence). */
static wchar_t *test_to_wide(const char *s) TEST_NET_HELPERS_UNUSED;
static wchar_t *test_to_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = malloc((size_t)n * sizeof *w);
    if (!w)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) != n) {
        free(w);
        return NULL;
    }
    return w;
}

/* "dir/leaf" in UTF-16, on the heap (test_join_path's wide twin). */
static wchar_t *test_join_wide(const wchar_t *dir, const wchar_t *leaf)
    TEST_NET_HELPERS_UNUSED;
static wchar_t *test_join_wide(const wchar_t *dir, const wchar_t *leaf)
{
    size_t n = wcslen(dir) + 1 + wcslen(leaf) + 1;
    wchar_t *p = malloc(n * sizeof *p);
    if (p)
        swprintf(p, n, L"%ls/%ls", dir, leaf);
    return p;
}

/* The wide walk test_wipe_tree() drives: a UTF-8 name such as café.txt
 * is not in the ANSI code page, so the narrow _findfirst/remove pair
 * cannot see or delete it. */
static int test_wipe_tree_w(const wchar_t *path) TEST_NET_HELPERS_UNUSED;
static int test_wipe_tree_w(const wchar_t *path)
{
    struct _wfinddata_t self;
    intptr_t s = _wfindfirst(path, &self); /* the path itself */
    if (s == -1)
        return 1; /* absent, or unreadable: the mkdir that follows says */
    _findclose(s);
    if (!(self.attrib & _A_SUBDIR))
        return _wremove(path) == 0; /* a file, or a link to one */
    if (self.attrib & FILE_ATTRIBUTE_REPARSE_POINT)
        return _wrmdir(path) == 0; /* a junction or a directory symlink */
    int ok = 1;
    wchar_t *glob = test_join_wide(path, L"*");
    struct _wfinddata_t e;
    intptr_t h = glob ? _wfindfirst(glob, &e) : -1;
    free(glob);
    if (h == -1)
        return _wrmdir(path) == 0; /* empty, or unreadable: then it fails */
    do {
        if (wcscmp(e.name, L".") == 0 || wcscmp(e.name, L"..") == 0)
            continue;
        wchar_t *child = test_join_wide(path, e.name);
        if (!child) {
            ok = 0;
            continue;
        }
        int child_ok = test_wipe_tree_w(child);
        free(child);
        ok = child_ok && ok;
    } while (_wfindnext(h, &e) == 0);
    _findclose(h);
    return _wrmdir(path) == 0 && ok;
}
#endif

/* Remove `path` and whatever is under it. Returns 1 when the path is
 * gone afterwards — including when it never existed — and 0 when
 * anything survived, so the caller fails loudly instead of inheriting
 * it.
 *
 * A LINK IS REMOVED, NEVER WALKED. The scratch dir is a predictable
 * name in a directory every account can write (/tmp, C:/Users/Public),
 * and a fixture tree can hold links of its own (test_mention_source
 * and test_tools build them), so following one would delete whatever
 * it points at: somebody else's files, or this run's own fixture
 * standing beside the tree being wiped.
 *
 * Removing entries while enumerating them is safe here because
 * nothing is ever added: an entry a platform's readdir happened to
 * skip is caught by the final rmdir, which removes only an EMPTY
 * directory — so a skipped entry is a reported failure, never a
 * silently inherited file. */
static int test_wipe_tree(const char *path) TEST_NET_HELPERS_UNUSED;
static int test_wipe_tree(const char *path)
{
#ifdef _WIN32
    wchar_t *w = test_to_wide(path);
    if (!w)
        return 0;
    int ok = test_wipe_tree_w(w);
    free(w);
    return ok;
#else
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0; /* a file, or a link to one */
    DIR *d = opendir(path);
    if (!d)
        return 0;
    int ok = 1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char *child = test_join_path(path, e->d_name);
        if (!child) {
            ok = 0;
            continue;
        }
        int child_ok = test_wipe_tree(child);
        free(child);
        ok = child_ok && ok;
    }
    closedir(d);
    return rmdir(path) == 0 && ok;
#endif
}

/* Wipe the scratch dir and create it fresh, ONCE per process: a run
 * handed a PID an earlier run used must start from nothing, not from
 * that run's files (under wine the PID repeats, and a layer that
 * merges what it loads — the config shadow — fails exact-content
 * asserts on an inherited file). Every later call is a no-op, which
 * is what lets a test re-enter the scratch cwd mid-run
 * (test_mention_source does, after a fixture chdir) without losing
 * the fixtures it just built.
 *
 * Returns 0 on success. The guard is a per-TU static, which is the
 * process here: only a binary's own main TU calls it. A wipe that
 * cannot finish is a FAILURE, never a silent inheritance. */
static int test_scratch_prepare(void) TEST_NET_HELPERS_UNUSED;
static int test_scratch_prepare(void)
{
    static int state; /* 0 = not yet, 1 = ready, -1 = failed */
    if (state != 0)
        return state > 0 ? 0 : -1;
    const char *dir = test_scratch_dir();
    if (!test_wipe_tree(dir) || mkdir(dir, 0755) != 0) {
        fprintf(stderr, "  FAIL: scratch dir %s is not this run's to wipe\n",
                dir);
        state = -1;
        return -1;
    }
    state = 1;
    return 0;
}

/* Pin the process cwd to a scratch directory (per-pid temp dir,
 * wiped and created by test_scratch_prepare()).
 *
 * Why: agents discover AGENTS.md from the working directory. A test
 * that runs inside the repo tree would pick up the repo's own
 * AGENTS.md — which is git-excluded, so CI checkouts would behave
 * differently from a dev box (and the extra ~20 KiB changes the
 * captured wire request size). Test agents must start somewhere
 * with no context files.
 *
 * Returns 0 on success. Call from main() before any agent is built.
 * Some test binaries (json, sse, wire) never build one, so the
 * definition is marked unused — -Wall stays clean either way. */
static int test_chdir_to_scratch(void) TEST_NET_HELPERS_UNUSED;
static int test_chdir_to_scratch(void)
{
    if (test_scratch_prepare() != 0)
        return -1;
#ifdef _WIN32
    return _chdir(test_scratch_dir()) == 0 ? 0 : -1;
#else
    return chdir(test_scratch_dir()) == 0 ? 0 : -1;
#endif
}

/* Pin the model catalogs offline for the whole test process.
 *
 * Why: a catalog lookup with NO endpoint override resolves the
 * provider's DEFAULT base (api.ollama.com, opencode.ai, ...) and,
 * since unbidden fetches are allowed unless NM_NO_UNBIDDEN_FETCH is
 * set, goes straight to the real service. That breaks the make-check
 * rule (canned loopback servers only), and it is not a benign extra
 * round-trip: the fetched list REPLACES the static catalog the tests
 * assert against (the 2026-09-17 flake — model ids differed per run
 * in test_chat_app, and a slow fetch blew the per-test watchdog),
 * the probe blocks, and a networked CI runner takes the same path
 * because no workflow exports the gate.
 *
 * NM_NO_UNBIDDEN_FETCH is the production knob nm_unbidden_fetch_enabled()
 * reads — it refuses fetches nobody asked for and default-base probes,
 * which includes both app warms and the idle balance refresh; setting
 * it here rather than asking every caller to export it keeps "tests
 * never probe a default base" true by construction. The canned-base
 * fetches the wire tests DO want are unaffected — an explicit base_url
 * is honored whatever the gate says.
 *
 * Returns 0 on success. Call from main() before any app, agent or
 * provider call, and pair it with TEST_OFFLINE_CATALOG_PIN_CHECK. */
static int test_pin_offline_catalog(void) TEST_NET_HELPERS_UNUSED;
static int test_pin_offline_catalog(void)
{
#ifdef _WIN32
    return _putenv_s("NM_NO_UNBIDDEN_FETCH", "1") == 0 ? 0 : -1;
#else
    return setenv("NM_NO_UNBIDDEN_FETCH", "1", 1) == 0 ? 0 : -1;
#endif
}

/* Is the pin in effect? (The tripwire's question.) */
static int test_offline_catalog_pinned(void) TEST_NET_HELPERS_UNUSED;
static int test_offline_catalog_pinned(void)
{
    return getenv("NM_NO_UNBIDDEN_FETCH") != NULL ? 1 : 0;
}

/* Tripwire for the pin above: expand ONCE at file scope, then
 * RUN_TEST(test_offline_catalog_is_pinned) as the FIRST test in a
 * binary that touches provider catalogs. A dropped
 * test_pin_offline_catalog() call then fails loudly instead of
 * quietly probing a real endpoint. Uses test_helpers.h's counter, so
 * include that first. */
#define TEST_OFFLINE_CATALOG_PIN_CHECK()                      \
    static void test_offline_catalog_is_pinned(void)          \
    {                                                         \
        if (test_offline_catalog_pinned())                    \
            return;                                           \
        fprintf(stderr,                                       \
                "  FAIL: %s: live catalog not pinned - call " \
                "test_pin_offline_catalog() in main\n",       \
                __FILE__);                                    \
        test_fail_count++;                                    \
    }

/* ---------------------------------------------------------------- */
/* The canned-reply helper (the one-exchange contract)               */
/* ---------------------------------------------------------------- */

/* A canned server that serves one request and closes MUST say
 * `Connection: close` (CONTRIBUTING's rule): under a keep-alive pool
 * a reply without the header is an invitation to reuse, and the next
 * exchange on that socket races the server's FIN.
 *
 * Two shapes, one rule:
 *  - test_send_reply: send a canned reply whole through HERE;
 *  - test_reply_with_close: build the spliced reply once, for a
 *    server that must send it in pieces (the head/body split the
 *    wire tests exercise). The caller owns (and frees) the buffer.
 *
 * The header is spliced in after the last header line's CRLF when the
 * reply lacks it, so a new canned server cannot forget; a reply that
 * already says so passes through untouched (NULL reply, the caller
 * sends the original), and a reply with no blank line at all is a
 * malformed-head fixture on purpose (also untouched). */
static char *test_reply_with_close(const char *reply, size_t *out_len)
    TEST_NET_HELPERS_UNUSED;
static char *test_reply_with_close(const char *reply, size_t *out_len)
{
    size_t len = strlen(reply);
    *out_len = len;
    const char *blank = strstr(reply, "\r\n\r\n");
    if (!blank)
        return NULL; /* malformed fixture: send it verbatim */
    /* Any header line already named Connection? (case-insensitive,
     * line starts within the head only). */
    const char *p = reply;
    while (p < blank) {
        const char *eol = memchr(p, '\n', (size_t)(blank - p) + 2);
        if (!eol || eol > blank)
            eol = blank + 1; /* the last header line's end */
        size_t llen = (size_t)(eol - p);
        if (llen > 12) {
            const char *c = p;
            while (c < p + llen && (*c == ' ' || *c == '\t'))
                c++;
            size_t off = (size_t)(c - p);
            if (off + 11 <= llen &&
                strncasecmp(c, "connection:", 11) == 0)
                return NULL; /* says so: verbatim */
        }
        p = eol + 1;
    }
    static const char hdr[] = "Connection: close\r\n";
    size_t hlen = sizeof(hdr) - 1;
    size_t at = (size_t)(blank - reply) + 2; /* past the header CRLF */
    char *buf = malloc(len + hlen);
    if (!buf)
        return NULL;
    memcpy(buf, reply, at);
    memcpy(buf + at, hdr, hlen);
    memcpy(buf + at + hlen, reply + at, len - at);
    *out_len = len + hlen;
    return buf;
}

static long test_send_reply(int cfd, const char *reply)
    TEST_NET_HELPERS_UNUSED;
static long test_send_reply(int cfd, const char *reply)
{
    size_t len;
    char *buf = test_reply_with_close(reply, &len);
    long r = buf ? (long)send(cfd, buf, (int)len, 0)
                 : (long)send(cfd, reply, (int)strlen(reply), 0);
    free(buf);
    return r;
}

/* Bind a BLOCKING loopback listener on an ephemeral port: every canned
 * server's one-liner, from the pump (which sets its own fds nonblocking
 * afterwards) to the TLS and wire harnesses (whose accept threads keep
 * the fd blocking). `backlog` is the CALLER'S platform truth, never a
 * hidden constant: a test that lets two connections pend at once needs
 * the queue to hold them, and a one-deep queue is a platform trap
 * (Linux rounds the backlog up, macOS/BSD SILENTLY DROP the extra SYN,
 * Windows refuses it outright — CONTRIBUTING's listen rule says 8).
 * Returns the fd or -1, fills *port. */
static int test_bind_loopback(int backlog, int *port) TEST_NET_HELPERS_UNUSED;
static int test_bind_loopback(int backlog, int *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_in got;
    socklen_t gl = sizeof(got);
    if (getsockname(fd, (struct sockaddr *)&got, &gl) < 0) {
        close(fd);
        return -1;
    }
    *port = ntohs(got.sin_port);
    if (listen(fd, backlog) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#endif /* TEST_NET_HELPERS_H */