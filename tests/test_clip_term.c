/* test_clip_term.c - the terminal clipboard picker and paste-event
 * state machine (src/clip_term.c).
 *
 * Pure module: a fake host records every callback, the fake clock
 * moves the 5 s deadline (never slept), and the temp root is pinned to
 * a scratch subdir so the image path's creation/removal is observable.
 */

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void unpin_tmpdir(void);
#define TEST_AFTER_EACH() \
    do {                  \
        unpin_tmpdir();   \
    } while (0)

#include "clip_term.h"
#include "clip_ui.h"
#include "fake_clock.h"
#include "image_bytes.h"
#include "test_helpers.h"
#include "test_net_helpers.h"

/* ---------- scratch tmpdir (same shape as the clipboard tests) ------- */

#define TERM_DIR_MAX (TEST_SCRATCH_DIR_MAX + 16)

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static void unset_env(const char *name)
{
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

typedef struct
{
    const char *name;
    char saved[512];
    int had;
} SavedEnv;

static SavedEnv g_saved[3];
static int g_saved_n;

static void pin_one(const char *name, const char *value)
{
    const char *old = getenv(name);
    SavedEnv *s = &g_saved[g_saved_n++];
    s->name = name;
    s->had = old != NULL && strlen(old) < sizeof(s->saved);
    if (s->had)
        snprintf(s->saved, sizeof(s->saved), "%s", old);
    set_env(name, value);
}

static void unpin_tmpdir(void)
{
    while (g_saved_n > 0) {
        SavedEnv *s = &g_saved[--g_saved_n];
        if (s->had)
            set_env(s->name, s->saved);
        else
            unset_env(s->name);
    }
}

static const char *tmpdir_begin(void)
{
    static char d[TERM_DIR_MAX];
    snprintf(d, sizeof(d), "%s/termtmp", test_scratch_dir());
    if (!test_wipe_tree(d)) {
        fprintf(stderr, "  setup: cannot wipe %s\n", d);
        exit(1);
    }
    if (mkdir(d, 0755) != 0) {
        fprintf(stderr, "  setup: cannot create %s\n", d);
        exit(1);
    }
#ifdef _WIN32
    pin_one("TMP", d);
    pin_one("TEMP", d);
#else
    pin_one("TMPDIR", d);
#endif
    return d;
}

static int tmp_files(const char *dir)
{
    DIR *dp = opendir(dir);
    if (!dp)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n++;
    }
    closedir(dp);
    return n;
}

/* ---------- fake host ------------------------------------------------- */

typedef struct
{
    int requests;
    char req_mime[128];
    char req_pw[128];
    int req_primary;

    int images;
    char img_path[1024];
    unsigned char img_bytes[64];
    size_t img_len;
    int img_existed;

    int texts;
    char text[512];
    size_t text_len;
    int text_nul_ok;

    int notes;
    int note_kind[32];
    char note_text[32][128];
} FakeHost;

static void fake_request(void *ud, const char *mime, const char *password,
                         int primary)
{
    FakeHost *h = ud;
    h->requests++;
    snprintf(h->req_mime, sizeof(h->req_mime), "%s", mime ? mime : "");
    snprintf(h->req_pw, sizeof(h->req_pw), "%s", password ? password : "");
    h->req_primary = primary;
}

static void fake_image(void *ud, const char *path)
{
    FakeHost *h = ud;
    h->images++;
    snprintf(h->img_path, sizeof(h->img_path), "%s", path);
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    h->img_existed = 1;
    h->img_len = fread(h->img_bytes, 1, sizeof(h->img_bytes), f);
    fclose(f);
}

static void fake_text(void *ud, char *bytes, size_t len)
{
    FakeHost *h = ud;
    h->texts++;
    size_t n = len < sizeof(h->text) - 1 ? len : sizeof(h->text) - 1;
    if (n)
        memcpy(h->text, bytes, n);
    h->text[n] = '\0';
    h->text_len = len;
    h->text_nul_ok = (bytes[len] == '\0');
    free(bytes);
}

static void fake_note(void *ud, int kind, const char *fmt, ...)
{
    FakeHost *h = ud;
    if (h->notes < 32) {
        int i = h->notes;
        h->note_kind[i] = kind;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(h->note_text[i], sizeof(h->note_text[i]), fmt, ap);
        va_end(ap);
    }
    h->notes++;
}

static NmClipTermHost fake_host(FakeHost *h)
{
    NmClipTermHost host = { 0 };
    host.request = fake_request;
    host.image = fake_image;
    host.text = fake_text;
    host.note = fake_note;
    host.ud = h;
    return host;
}

static NmClipTerm *begin(FakeHost *h)
{
    memset(h, 0, sizeof(*h));
    NmClipTermHost host = fake_host(h);
    NmClipTerm *t = nm_clip_term_new(&host);
    if (!t) {
        fprintf(stderr, "  setup: no term\n");
        exit(1);
    }
    return t;
}

static TuiClipboardMsg msg_types(const char *data, const char *pw, int primary)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_TYPES;
    m.data = (char *)data;
    m.len = data ? strlen(data) : 0;
    m.pw = (char *)pw;
    m.primary = primary;
    return m;
}

static TuiClipboardMsg msg_data(const char *mime, const void *bytes,
                                size_t len)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_DATA;
    m.mime = (char *)mime;
    m.data = (char *)bytes;
    m.len = len;
    return m;
}

static TuiClipboardMsg msg_error(const char *status)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_ERROR;
    m.data = (char *)status;
    m.len = strlen(status);
    return m;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* ---------- pick ------------------------------------------------------ */

static void pick_case(const char *types, NmClipTermKind want,
                      const char *want_mime)
{
    char mime[128];
    NmClipTermKind k = nm_clip_term_pick(types, mime, sizeof(mime));
    ASSERT_EQ(k, want);
    ASSERT_STR_EQ(mime, want_mime);
}

static void test_pick_priority(void)
{
    /* Image beats uri-list beats text, regardless of list order. */
    pick_case("text/plain text/uri-list image/png", NM_CT_IMAGE,
              "image/png");
    pick_case("text/plain image/jpeg text/uri-list", NM_CT_IMAGE,
              "image/jpeg");
    pick_case("text/plain text/uri-list", NM_CT_URI_LIST, "text/uri-list");
    pick_case("text/plain STRING", NM_CT_TEXT, "text/plain");

    /* png beats jpeg beats gif. */
    pick_case("image/jpeg image/png", NM_CT_IMAGE, "image/png");
    pick_case("image/gif image/jpeg", NM_CT_IMAGE, "image/jpeg");
    pick_case("image/gif text/plain", NM_CT_IMAGE, "image/gif");

    /* Unknown types -> NONE. */
    pick_case("text/html application/json", NM_CT_NONE, "");
    pick_case("", NM_CT_NONE, "");
    pick_case(NULL, NM_CT_NONE, "");

    /* Case-insensitive comparison; the chosen spelling is kept. */
    pick_case("IMAGE/JPEG TEXT/PLAIN", NM_CT_IMAGE, "IMAGE/JPEG");
    pick_case("TEXT/URI-LIST", NM_CT_URI_LIST, "TEXT/URI-LIST");

    /* text/plain;charset=utf-8 is preferred over bare text/plain, in
     * either order, and UTF8_STRING/STRING are text too. */
    pick_case("text/plain text/plain;charset=utf-8", NM_CT_TEXT,
              "text/plain;charset=utf-8");
    pick_case("text/plain;charset=utf-8 text/plain", NM_CT_TEXT,
              "text/plain;charset=utf-8");
    pick_case("STRING UTF8_STRING", NM_CT_TEXT, "UTF8_STRING");
    pick_case("STRING", NM_CT_TEXT, "STRING");

    /* A ";param" suffix is kept in mime and ignored for image/uri-list. */
    pick_case("image/png;charset=binary text/plain", NM_CT_IMAGE,
              "image/png;charset=binary");
    pick_case("text/uri-list;charset=utf-8", NM_CT_URI_LIST,
              "text/uri-list;charset=utf-8");
}

static void test_pick_cap_and_image_rows(void)
{
    char buf[8];
    memset(buf, 'x', sizeof(buf));
    char *out = buf;
    ASSERT_EQ(nm_clip_term_pick("image/png", out, 5), NM_CT_NONE);
    ASSERT_EQ(out[0], '\0');
    /* Nothing was written past the declared cap. */
    for (size_t i = 5; i < sizeof(buf); i++)
        ASSERT_EQ(buf[i], 'x');

    /* Every image row is one the wire accepts; WebP is not on the list. */
    static const char *rows[] = { "image/png", "image/jpeg", "image/gif" };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        ASSERT_TRUE(nm_image_format_from_mime(rows[i], strlen(rows[i])) !=
                    NM_IMAGE_FMT_UNKNOWN);
        pick_case(rows[i], NM_CT_IMAGE, rows[i]);
    }
    ASSERT_EQ(nm_image_format_from_mime("image/webp", 10),
              NM_IMAGE_FMT_UNKNOWN);
    pick_case("image/webp", NM_CT_NONE, "");
}

/* ---------- state machine -------------------------------------------- */

static void test_image_happy_path(void)
{
    const char *dir = tmpdir_begin();
    nm_test_clock_reset();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg types = msg_types("image/png text/plain", "otp-A", 1);
    nm_clip_term_event(t, &types);
    ASSERT_EQ(h.requests, 1);
    ASSERT_STR_EQ(h.req_mime, "image/png");
    ASSERT_STR_EQ(h.req_pw, "otp-A");
    ASSERT_EQ(h.req_primary, 1);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    ASSERT_TRUE(nm_clip_term_deadline(t) != 0);

    static const unsigned char png[] = { 0x89, 'P', 'N', 'G',
                                         0x0d, 0x0a, 0x1a, 0x0a };
    TuiClipboardMsg data = msg_data("image/png", png, sizeof(png));
    nm_clip_term_event(t, &data);

    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    ASSERT_EQ(nm_clip_term_deadline(t), 0);
    ASSERT_EQ(h.images, 1);
    ASSERT_EQ(h.img_existed, 1);
    ASSERT_EQ(h.img_len, sizeof(png));
    ASSERT_EQ(memcmp(h.img_bytes, png, sizeof(png)), 0);
    ASSERT_FALSE(file_exists(h.img_path));
    ASSERT_EQ(tmp_files(dir), 0);
    ASSERT_EQ(h.notes, 0);
    nm_clip_term_free(t);
}

static void test_text_paths(void)
{
    tmpdir_begin();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg types = msg_types("text/plain", "otp-B", 0);
    nm_clip_term_event(t, &types);
    ASSERT_EQ(h.requests, 1);
    ASSERT_STR_EQ(h.req_mime, "text/plain");

    /* The module passes the bytes through verbatim: nacre's textinput
     * normalises line endings when the paste lands. */
    static const char crlf[] = "a\r\nb";
    TuiClipboardMsg data = msg_data("text/plain", crlf, sizeof(crlf) - 1);
    nm_clip_term_event(t, &data);
    ASSERT_EQ(h.texts, 1);
    ASSERT_EQ(h.text_len, sizeof(crlf) - 1);
    ASSERT_TRUE(h.text_nul_ok);
    ASSERT_EQ(memcmp(h.text, crlf, sizeof(crlf) - 1), 0);

    /* DATA for another mime is ignored and the wait stays open. */
    nm_clip_term_event(t, &types);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    TuiClipboardMsg other = msg_data("image/png", "x", 1);
    nm_clip_term_event(t, &other);
    ASSERT_EQ(h.texts, 1);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    TuiClipboardMsg hello = msg_data("TEXT/PLAIN", "hello", 5);
    nm_clip_term_event(t, &hello);
    ASSERT_EQ(h.texts, 2);
    ASSERT_EQ(h.text_len, 5);
    ASSERT_EQ(memcmp(h.text, "hello", 5), 0);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    nm_clip_term_free(t);
}

static void test_uri_list_drops_comments(void)
{
    tmpdir_begin();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg types = msg_types("text/uri-list", "otp-C", 0);
    nm_clip_term_event(t, &types);
    static const char list[] =
        "# comment\r\nfile:///tmp/a.txt\r\n# another\nfile:///tmp/b.txt";
    static const char want[] = "file:///tmp/a.txt\r\nfile:///tmp/b.txt";
    TuiClipboardMsg data = msg_data("text/uri-list", list, sizeof(list) - 1);
    nm_clip_term_event(t, &data);
    ASSERT_EQ(h.texts, 1);
    ASSERT_EQ(h.text_len, sizeof(want) - 1);
    ASSERT_EQ(memcmp(h.text, want, sizeof(want) - 1), 0);

    /* A list that is only comments leaves nothing to deliver. */
    nm_clip_term_event(t, &types);
    static const char only[] = "# only\n";
    TuiClipboardMsg empty = msg_data("text/uri-list", only, sizeof(only) - 1);
    nm_clip_term_event(t, &empty);
    ASSERT_EQ(h.texts, 1);
    ASSERT_EQ(h.notes, 1);
    ASSERT_EQ(h.note_kind[0], NM_CLIP_NOTE_DIM);
    ASSERT_STR_EQ(h.note_text[0], "clipboard: empty");
    nm_clip_term_free(t);
}

static void test_ignored_events(void)
{
    tmpdir_begin();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    /* No wait: DATA and ERROR are ignored. */
    TuiClipboardMsg data = msg_data("text/plain", "x", 1);
    nm_clip_term_event(t, &data);
    TuiClipboardMsg err = msg_error("EPERM");
    nm_clip_term_event(t, &err);
    ASSERT_EQ(h.texts, 0);
    ASSERT_EQ(h.notes, 0);

    /* TYPES without a password are ignored. */
    TuiClipboardMsg nopw = msg_types("image/png", NULL, 0);
    nm_clip_term_event(t, &nopw);
    ASSERT_EQ(h.requests, 0);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);

    /* No usable type: DIM note, and an earlier wait is forgotten. */
    TuiClipboardMsg types = msg_types("image/png", "otp-D", 0);
    nm_clip_term_event(t, &types);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    TuiClipboardMsg html = msg_types("text/html", "otp-E", 0);
    nm_clip_term_event(t, &html);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    ASSERT_EQ(h.notes, 1);
    ASSERT_EQ(h.note_kind[0], NM_CLIP_NOTE_DIM);
    ASSERT_STR_EQ(h.note_text[0], "clipboard: nothing usable");

    /* An empty list says "empty". */
    TuiClipboardMsg empty = msg_types("", "otp-F", 0);
    nm_clip_term_event(t, &empty);
    ASSERT_EQ(h.notes, 2);
    ASSERT_EQ(h.note_kind[1], NM_CLIP_NOTE_DIM);
    ASSERT_STR_EQ(h.note_text[1], "clipboard: empty");
    nm_clip_term_free(t);
}

static void test_second_types_replaces_wait(void)
{
    tmpdir_begin();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg first = msg_types("image/png", "otp-old", 0);
    nm_clip_term_event(t, &first);
    TuiClipboardMsg second = msg_types("text/plain", "otp-new", 1);
    nm_clip_term_event(t, &second);
    ASSERT_EQ(h.requests, 2);
    ASSERT_STR_EQ(h.req_mime, "text/plain");
    ASSERT_STR_EQ(h.req_pw, "otp-new");
    ASSERT_EQ(h.req_primary, 1);

    TuiClipboardMsg stale = msg_data("image/png", "x", 1);
    nm_clip_term_event(t, &stale);
    ASSERT_EQ(h.images, 0);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);

    TuiClipboardMsg ok = msg_data("text/plain", "hi", 2);
    nm_clip_term_event(t, &ok);
    ASSERT_EQ(h.texts, 1);
    ASSERT_EQ(h.text_len, 2);
    nm_clip_term_free(t);
}

static void test_error_notes(void)
{
    struct
    {
        const char *status;
        int kind;
        const char *text;
    } cases[] = {
        { "EPERM", NM_CLIP_NOTE_WARN, "clipboard: the terminal refused the read" },
        { "EFBIG", NM_CLIP_NOTE_ERROR, "clipboard: too large" },
        { "ENODATA", NM_CLIP_NOTE_DIM, "clipboard: empty" },
        { "EBUSY", NM_CLIP_NOTE_ERROR, "clipboard: failed: EBUSY" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        FakeHost h;
        NmClipTerm *t = begin(&h);
        TuiClipboardMsg types = msg_types("image/png", "otp", 0);
        nm_clip_term_event(t, &types);
        TuiClipboardMsg err = msg_error(cases[i].status);
        nm_clip_term_event(t, &err);
        ASSERT_EQ(nm_clip_term_waiting(t), 0);
        ASSERT_EQ(h.notes, 1);
        ASSERT_EQ(h.note_kind[0], cases[i].kind);
        ASSERT_STR_EQ(h.note_text[0], cases[i].text);
        nm_clip_term_free(t);
    }
}

static void test_timeout(void)
{
    tmpdir_begin();
    nm_test_clock_reset();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg types = msg_types("text/plain", "otp", 0);
    nm_clip_term_event(t, &types);
    ASSERT_TRUE(nm_clip_term_deadline(t) != 0);

    nm_test_clock_advance_ms(4999);
    nm_clip_term_tick(t);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    ASSERT_EQ(h.notes, 0);

    nm_test_clock_advance_ms(1);
    nm_clip_term_tick(t);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    ASSERT_EQ(nm_clip_term_deadline(t), 0);
    ASSERT_EQ(h.notes, 1);
    ASSERT_EQ(h.note_kind[0], NM_CLIP_NOTE_ERROR);
    ASSERT_STR_EQ(h.note_text[0], "clipboard: timed out");

    nm_clip_term_tick(t); /* idle: no second note */
    ASSERT_EQ(h.notes, 1);
    nm_clip_term_free(t);
}

static void test_cancel_stale_and_interrupt(void)
{
    const char *dir = tmpdir_begin();
    nm_test_clock_reset();
    FakeHost h;
    NmClipTerm *t = begin(&h);

    TuiClipboardMsg types = msg_types("image/png", "otp", 0);
    nm_clip_term_event(t, &types);
    nm_clip_term_cancel_stale(t);
    TuiClipboardMsg data = msg_data("image/png", "PNG", 3);
    nm_clip_term_event(t, &data);
    ASSERT_EQ(h.images, 0);
    ASSERT_EQ(h.texts, 0);
    ASSERT_EQ(h.notes, 0);
    ASSERT_EQ(tmp_files(dir), 0);

    /* A stale timeout also clears with no note. */
    nm_clip_term_event(t, &types);
    nm_clip_term_cancel_stale(t);
    nm_test_clock_advance_ms(5000);
    nm_clip_term_tick(t);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    ASSERT_EQ(h.notes, 0);

    /* Esc forgets the wait, no note, and the next DATA does nothing. */
    nm_clip_term_event(t, &types);
    ASSERT_EQ(nm_clip_term_waiting(t), 1);
    nm_clip_term_interrupt(t);
    ASSERT_EQ(nm_clip_term_waiting(t), 0);
    nm_clip_term_event(t, &data);
    ASSERT_EQ(h.images, 0);
    ASSERT_EQ(h.notes, 0);
    nm_clip_term_free(t);
}

int main(void)
{
    if (test_chdir_to_scratch() != 0) {
        fprintf(stderr, "cannot enter a scratch directory\n");
        return 1;
    }
    printf("test_clip_term:\n");
    RUN_TEST(test_pick_priority);
    RUN_TEST(test_pick_cap_and_image_rows);
    RUN_TEST(test_image_happy_path);
    RUN_TEST(test_text_paths);
    RUN_TEST(test_uri_list_drops_comments);
    RUN_TEST(test_ignored_events);
    RUN_TEST(test_second_types_replaces_wait);
    RUN_TEST(test_error_notes);
    RUN_TEST(test_timeout);
    RUN_TEST(test_cancel_stale_and_interrupt);
    TEST_SUMMARY();
}
