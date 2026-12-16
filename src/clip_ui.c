/* clip_ui.c - the clipboard fetch job (see clip_ui.h).
 *
 * Mirrors shell_ui's job ownership: one hidden proc job on the event
 * loop, the handle kept by value, a 5 s timeout deadline and the reap
 * poll for a child whose handle left the wait set before it was reaped.
 * The temp file is created before the command and unlinked on every
 * exit (result, failure, timeout, interrupt, stale, free).
 */

#include "clip_ui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "proc.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

#define NM_CLIP_TIMEOUT_MS   5000
#define NM_CLIP_REAP_POLL_MS 100
#define NM_CLIP_TEXT_MAX     (1024 * 1024)
#define NM_CLIP_PATH_MAX     1024
#define NM_CLIP_OUTPUT_TAIL  1024

typedef enum
{
    NM_CLIP_IDLE = 0,
    NM_CLIP_RUNNING
} NmClipState;

struct NmClipUi
{
    NmClipUiHost host;
    int state;
    int job_id;
    intptr_t handle;
    NmClipMode mode;
    char out_path[NM_CLIP_PATH_MAX];
    unsigned gen;     /* bumped by cancel_stale */
    unsigned job_gen; /* the generation this fetch started under */
    uint64_t deadline_ms;
    uint64_t poll_deadline_ms;
    /* The tail of the child's rendered output, for the failed note's
     * "last stderr line". */
    char output[NM_CLIP_OUTPUT_TAIL];
    size_t output_len;
};

/* Printed once per process/session (plan D? A5): the install hint, then
 * the short form forever after. */
static int g_clip_missing_hinted;

static uint64_t clip_now_ms(void)
{
    return (uint64_t)(nm_monotonic_seconds() * 1000.0);
}

static const char *real_getenv(void *ud, const char *name)
{
    (void)ud;
    return getenv(name);
}

static void clip_unlink_path(const char *path)
{
    if (path && *path)
        remove(path);
}

static void clip_note(NmClipUi *c, int kind, const char *fmt, ...)
{
    if (!c || !c->host.note)
        return;
    char body[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    c->host.note(c->host.ud, kind, "%s", body);
}

/* ---------------------------------------------------------------- */
/* Temp file                                                         */
/* ---------------------------------------------------------------- */

static int clip_make_temp(char *out, size_t cap)
{
#ifdef _WIN32
    wchar_t dir[MAX_PATH + 2];
    if (GetTempPathW(MAX_PATH + 1, dir) == 0)
        return -1;
    for (unsigned i = 0; i < 100; i++) {
        unsigned r = (unsigned)GetTickCount() ^
                     ((unsigned)GetCurrentProcessId() << 16) ^
                     (i * 2654435761u);
        wchar_t path[MAX_PATH + 2];
        if (_snwprintf(path, MAX_PATH + 2, L"%snevermore-clip-%06x.tmp",
                       dir, r & 0xffffffu) < 0)
            return -1;
        HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                               CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        CloseHandle(h);
        if (WideCharToMultiByte(CP_UTF8, 0, path, -1, out, (int)cap, NULL,
                                NULL) <= 0) {
            DeleteFileW(path);
            return -1;
        }
        return 0;
    }
    return -1;
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = "/tmp";
    size_t tl = strlen(tmp);
    int slash = !(tl > 0 && tmp[tl - 1] == '/');
    static const char name[] = "nevermore-clip-XXXXXX";
    if (tl + (size_t)slash + sizeof(name) > cap)
        return -1;
    snprintf(out, cap, "%s%s%s", tmp, slash ? "/" : "", name);
    int fd = mkstemp(out);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
#endif
}

/* ---------------------------------------------------------------- */
/* State                                                             */
/* ---------------------------------------------------------------- */

static void clip_clear_state(NmClipUi *c)
{
    c->state = NM_CLIP_IDLE;
    c->job_id = 0;
    c->handle = -1;
    c->out_path[0] = '\0';
    c->deadline_ms = 0;
    c->poll_deadline_ms = 0;
    c->output[0] = '\0';
    c->output_len = 0;
}

static void clip_clear_output(NmClipUi *c)
{
    c->output[0] = '\0';
    c->output_len = 0;
}

static void clip_append_output(NmClipUi *c, const char *s)
{
    if (!s || !*s)
        return;
    size_t n = strlen(s);
    if (n >= sizeof(c->output)) {
        size_t keep = sizeof(c->output) - 1;
        memcpy(c->output, s + n - keep, keep);
        c->output_len = keep;
        c->output[keep] = '\0';
        return;
    }
    if (c->output_len + n > sizeof(c->output) - 1) {
        size_t drop = c->output_len + n - (sizeof(c->output) - 1);
        memmove(c->output, c->output + drop, c->output_len - drop);
        c->output_len -= drop;
    }
    memcpy(c->output + c->output_len, s, n);
    c->output_len += n;
    c->output[c->output_len] = '\0';
}

static void clip_take_output(NmClipUi *c, NmProc *p)
{
    nm_proc_drain(p);
    const char *out = nm_proc_take_output(p);
    if (out && *out)
        clip_append_output(c, out);
}

static void clip_last_line(const char *buf, size_t len, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = '\0';
    size_t end = len;
    while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r' ||
                       buf[end - 1] == ' ' || buf[end - 1] == '\t'))
        end--;
    size_t start = end;
    while (start > 0 && buf[start - 1] != '\n' && buf[start - 1] != '\r')
        start--;
    size_t n = end - start;
    if (n >= cap) {
        start = end - (cap - 1);
        n = cap - 1;
    }
    memcpy(out, buf + start, n);
    out[n] = '\0';
}

/* ---------------------------------------------------------------- */
/* Finish                                                            */
/* ---------------------------------------------------------------- */

static void clip_arm_poll(NmClipUi *c)
{
    c->poll_deadline_ms = clip_now_ms() + NM_CLIP_REAP_POLL_MS;
}

static void clip_poll_if_out_of_set(NmClipUi *c)
{
    NmProc *p = nm_proc_find(c->job_id);
    if (!p || nm_proc_handle(p) < 0)
        clip_arm_poll(c);
    else
        c->poll_deadline_ms = 0;
}

/* The one result path: map the exit code, call the app, unlink the temp
 * file, reset. A stale generation prints nothing and calls nobody. */
static void clip_complete(NmClipUi *c, int code)
{
    int stale = c->job_gen != c->gen;
    NmClipResult res = nm_clip_image_result(code, c->mode);

    if (!stale) {
        switch (res) {
        case NM_CLIP_RES_IMAGE:
            if (c->host.image)
                c->host.image(c->host.ud, c->out_path);
            break;
        case NM_CLIP_RES_TEXT:
        {
            FILE *f = fopen(c->out_path, "rb");
            char *bytes = NULL;
            size_t len = 0;
            int too_big = 0;
            if (!f) {
                clip_note(c, NM_CLIP_NOTE_ERROR,
                          "clipboard: failed: cannot read output");
                break;
            }
            bytes = malloc(NM_CLIP_TEXT_MAX + 1);
            if (!bytes) {
                fclose(f);
                clip_note(c, NM_CLIP_NOTE_ERROR, "clipboard: failed: no memory");
                break;
            }
            len = fread(bytes, 1, NM_CLIP_TEXT_MAX + 1, f);
            fclose(f);
            if (len > NM_CLIP_TEXT_MAX) {
                too_big = 1;
                free(bytes);
                bytes = NULL;
            }
            if (too_big) {
                clip_note(c, NM_CLIP_NOTE_ERROR, "clipboard: text too large");
                break;
            }
            bytes[len] = '\0';
            if (c->host.text)
                c->host.text(c->host.ud, bytes, len);
            else
                free(bytes);
            break;
        }
        case NM_CLIP_RES_NONE:
            clip_note(c, NM_CLIP_NOTE_DIM, "%s",
                      c->mode == NM_CLIP_IMAGE_ONLY ? "clipboard: no image"
                                                    : "clipboard: empty");
            break;
        case NM_CLIP_RES_MISSING:
        {
            if (!g_clip_missing_hinted) {
                NmClipEnv env = { real_getenv, NULL };
                const char *hint = nm_clip_image_missing_hint(
                    nm_clip_image_host(), &env);
                clip_note(c, NM_CLIP_NOTE_WARN, "%s", hint);
                g_clip_missing_hinted = 1;
            } else {
                clip_note(c, NM_CLIP_NOTE_WARN, "clipboard: helper missing");
            }
            break;
        }
        case NM_CLIP_RES_FAILED:
        default:
        {
            char line[256];
            clip_last_line(c->output, c->output_len, line, sizeof(line));
            if (line[0])
                clip_note(c, NM_CLIP_NOTE_ERROR, "clipboard: failed: %s",
                          line);
            else
                clip_note(c, NM_CLIP_NOTE_ERROR,
                          "clipboard: failed (exit %d)", code);
            break;
        }
        }
    }
    clip_unlink_path(c->out_path);
    clip_clear_state(c);
}

/* Kill the running job (if any) and drop the temp file with no note. */
static void clip_discard(NmClipUi *c)
{
    if (c->job_id > 0) {
        NmProc *p = nm_proc_find(c->job_id);
        if (p)
            nm_proc_close(p);
    }
    clip_unlink_path(c->out_path);
    clip_clear_state(c);
}

/* ---------------------------------------------------------------- */
/* Public surface                                                    */
/* ---------------------------------------------------------------- */

NmClipUi *nm_clip_ui_new(const NmClipUiHost *host)
{
    if (!host)
        return NULL;
    NmClipUi *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->host = *host;
    c->state = NM_CLIP_IDLE;
    c->handle = -1;
    return c;
}

void nm_clip_ui_free(NmClipUi *c)
{
    if (!c)
        return;
    if (c->state != NM_CLIP_IDLE)
        clip_discard(c);
    else
        clip_unlink_path(c->out_path);
    free(c);
}

int nm_clip_ui_running(const NmClipUi *c)
{
    return c && c->state == NM_CLIP_RUNNING;
}

int nm_clip_ui_start(NmClipUi *c, NmClipMode mode)
{
    if (!c)
        return -1;
    if (c->state != NM_CLIP_IDLE) {
        clip_note(c, NM_CLIP_NOTE_WARN,
                  "clipboard: a fetch is already running");
        return -1;
    }
    if (clip_make_temp(c->out_path, sizeof(c->out_path)) != 0) {
        clip_note(c, NM_CLIP_NOTE_ERROR,
                  "clipboard: failed: cannot create a temp file");
        clip_clear_state(c);
        return -1;
    }

    const char *override =
        c->host.override_cmd ? c->host.override_cmd(c->host.ud) : NULL;
    NmClipEnv env = { real_getenv, NULL };
    const char *why = NULL;
    char *cmd = nm_clip_image_command(&env, nm_clip_image_host(), mode,
                                      override, c->out_path, &why);
    if (!cmd) {
        clip_note(c, NM_CLIP_NOTE_WARN, "%s",
                  why ? why : "clipboard: no clipboard helper");
        clip_unlink_path(c->out_path);
        clip_clear_state(c);
        return -1;
    }

    NmProcOpts opts = { 0 };
    opts.user_env = 1;
    opts.hidden = 1;
    const char *cwd =
        c->host.workdir ? c->host.workdir(c->host.ud) : NULL;
    char err[256];
    int job_id = -1;
    NmProc *p = nm_proc_start_ex(cmd, cwd, NULL, &opts, &job_id, err,
                                 sizeof(err));
    free(cmd);
    if (!p) {
        clip_note(c, NM_CLIP_NOTE_ERROR, "clipboard: failed: %s",
                  err[0] ? err : "could not start");
        clip_unlink_path(c->out_path);
        clip_clear_state(c);
        return -1;
    }

    c->state = NM_CLIP_RUNNING;
    c->job_id = job_id;
    c->handle = nm_proc_handle(p);
    c->mode = mode;
    c->job_gen = c->gen;
    c->deadline_ms = clip_now_ms() + NM_CLIP_TIMEOUT_MS;
    c->poll_deadline_ms = 0;
    clip_clear_output(c);
    if (c->handle < 0)
        clip_arm_poll(c);
    return 0;
}

void nm_clip_ui_interrupt(NmClipUi *c)
{
    if (!c || c->state == NM_CLIP_IDLE)
        return;
    clip_discard(c);
}

void nm_clip_ui_cancel_stale(NmClipUi *c)
{
    if (c)
        c->gen++;
}

int nm_clip_ui_owns_handle(const NmClipUi *c, intptr_t h)
{
    return c && c->state == NM_CLIP_RUNNING && h >= 0 && h == c->handle;
}

void nm_clip_ui_ready(NmClipUi *c)
{
    if (!c || c->state != NM_CLIP_RUNNING)
        return;
    NmProc *p = nm_proc_find(c->job_id);
    if (!p) {
        clip_unlink_path(c->out_path);
        clip_clear_state(c);
        return;
    }
    clip_take_output(c, p);
    if (nm_proc_handle(p) < 0 && !nm_proc_live(p)) {
        int code = nm_proc_exit(p);
        nm_proc_close(p);
        c->job_id = 0;
        c->handle = -1;
        clip_complete(c, code);
    } else {
        clip_poll_if_out_of_set(c);
    }
}

uint64_t nm_clip_ui_deadline(const NmClipUi *c)
{
    if (!c || c->state != NM_CLIP_RUNNING)
        return 0;
    uint64_t d = c->deadline_ms;
    if (c->poll_deadline_ms && c->poll_deadline_ms < d)
        d = c->poll_deadline_ms;
    return d;
}

void nm_clip_ui_tick(NmClipUi *c)
{
    if (!c || c->state != NM_CLIP_RUNNING)
        return;
    uint64_t now = clip_now_ms();
    if (c->deadline_ms && now >= c->deadline_ms) {
        int stale = c->job_gen != c->gen;
        if (c->job_id > 0) {
            NmProc *p = nm_proc_find(c->job_id);
            if (p)
                nm_proc_close(p);
        }
        c->job_id = 0;
        c->handle = -1;
        if (!stale)
            clip_note(c, NM_CLIP_NOTE_ERROR, "clipboard: timed out");
        clip_unlink_path(c->out_path);
        clip_clear_state(c);
        return;
    }
    NmProc *p = nm_proc_find(c->job_id);
    if (!p) {
        clip_unlink_path(c->out_path);
        clip_clear_state(c);
        return;
    }
    if (nm_proc_handle(p) < 0 ||
        (c->poll_deadline_ms && now >= c->poll_deadline_ms)) {
        nm_clip_ui_ready(c);
        if (c->state == NM_CLIP_RUNNING)
            clip_poll_if_out_of_set(c);
    }
}
