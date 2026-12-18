/* test_chat_app.c - the inline chat component against canned SSE
 * servers, driven through nacre without a terminal.
 *
 * The component's contract under test:
 *   - submit -> nm_agent_start; step-driven turn prints the user
 *     echo and the answer into the runtime's output FILE* (captured
 *     via tmpfile), never through view()
 *   - the submit's own beat paints the handoff: the emptied composer and
 *     the thinking row, before a step or a tick (starting a turn can
 *     block on the name service, and the user must not watch their own
 *     line while it does)
 *   - line-buffered transcript: deltas split across batches continue
 *     on ONE transcript line; the partial tail renders in the frame
 *     (view) while streaming; complete lines reach the output
 *   - /quit /model /models /provider /help as character-level
 *     commands; the model popup selects and applies a model
 *   - Ctrl+C cancels an in-flight turn and lands back in IDLE
 *   - connection failure prints an error and returns to IDLE
 *
 * The runtime is created with .output = tmpfile and driven by hand:
 * tui_runtime_send for keys, tui_runtime_flush for frames, the app's
 * own step/pump helpers for the agent — no tui_runtime_run (that
 * needs a tty; the event-loop wiring itself is main.c's job).
 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h> /* MultiByteToWideChar / _wfopen for UTF-8 test paths */
#include <dirent.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <nacre/dynamic_buffer.h>
#include <nacre/input_parser.h>
#include <nacre/msg.h>
#include <nacre/runtime.h>
#include <nacre/stream.h>
#include <nacre/terminal_profile.h>
#include <nacre/unicode.h>

#include "chat_app.h"
#include "credit.h"
#include "agent.h"
#include "conf.h"
#include "reminder.h"
#include "authinfo.h"
#include "colors.h"
#include "clip_image.h"
#include "image_bytes.h"
#include "proc.h"
#include "fake_clock.h"            /* nm_test_clock_advance_ms (virtual deadlines) */
static void reap_all(void);        /* RUN_TEST releases what a test left behind */
static void unpin_shell_env(void); /* ... and restores the ambient $SHELL */
static void unpin_tmpdir(void);    /* ... and the ambient $TMPDIR */
#define TEST_AFTER_EACH()  \
    do {                   \
        reap_all();        \
        unpin_shell_env(); \
        unpin_tmpdir();    \
    } while (0)
#include "test_helpers.h"
#include "test_net_helpers.h"
#include "net_server.h"
#include "test_keepalive_pin.h"

/* MinGW has no setenv (POSIX); the tests only ever set/replace. */
static void test_setenv(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static void test_unsetenv(const char *name)
{
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

/* The shell tests that spawn never inherit the ambient $SHELL: chat_app
 * honours it wherever the environment names one, so the box's login shell
 * would decide WHICH spawn route every `!` run takes — an accident of
 * whoever launched the binary, not a fact under test. Under wine-on-unix
 * the routing has teeth: a $SHELL-named native executable loses its
 * stdout (wine wires it to /dev/null) and comes back without a process
 * handle, so the run ends silently having written nothing — the zero-take
 * the record test first recorded as "Windows does not require the bytes".
 * Unset for the duration of the run, restored by TEST_AFTER_EACH so a
 * failing assert cannot leak it: the same shape as the COLORTERM pin. */
static char g_she_saved[256];
static int g_she_pinned;

static void pin_shell_env(void)
{
    const char *she = getenv("SHELL");
    g_she_pinned = she && *she && strlen(she) < sizeof(g_she_saved);
    if (g_she_pinned) {
        snprintf(g_she_saved, sizeof(g_she_saved), "%s", she);
        test_unsetenv("SHELL");
    }
}

static void unpin_shell_env(void)
{
    if (g_she_pinned) {
        test_setenv("SHELL", g_she_saved);
        g_she_pinned = 0;
    }
}

/* The clipboard tests pin TMPDIR to their own scratch subdir so the
 * temp file's disappearance is observable; restored after each test. */
static char g_tmpdir_saved[512];
static int g_tmpdir_pinned;
static int g_tmpdir_had;

static void pin_tmpdir(const char *dir)
{
    const char *old = getenv("TMPDIR");
    g_tmpdir_had = old != NULL;
    if (old && strlen(old) < sizeof(g_tmpdir_saved))
        snprintf(g_tmpdir_saved, sizeof(g_tmpdir_saved), "%s", old);
    test_setenv("TMPDIR", dir);
    g_tmpdir_pinned = 1;
}

static void unpin_tmpdir(void)
{
    if (!g_tmpdir_pinned)
        return;
    if (g_tmpdir_had)
        test_setenv("TMPDIR", g_tmpdir_saved);
    else
        test_unsetenv("TMPDIR");
    g_tmpdir_pinned = 0;
}

/* ---------------------------------------------------------------- */
/* Canned server: the scripted pump's test-side script               */
/* ---------------------------------------------------------------- */

/* Tool fixture path — string-pasted into the SSE literal (forward
 * slashes on Windows keep the JSON string escape-free, per the house
 * lessons). */
#ifdef _WIN32
#define FIXTURE_PATH        "C:/Users/Public/nm-test-chat.txt"
#define SEARCH_FIXTURE_PATH "C:/Users/Public/nm-test-chat-search.txt"
#else
#define FIXTURE_PATH        "/tmp/nm-test-chat.txt"
#define SEARCH_FIXTURE_PATH "/tmp/nm-test-chat-search.txt"
#endif

/* mkdir shim for the config scratch dirs (MinGW has no mkdir(d, mode)). */
#ifdef _WIN32
#define chat_mkdir(d) _mkdir(d)
#else
#define chat_mkdir(d) mkdir((d), 0755)
#endif

/* The AGENT's own wait source (the stream's socket, or a tool job's
 * handle) — what these tests drive by hand. Fetches have their own
 * entries in the app's interest set. */
static NmSource app_source(NmChatApp *app)
{
    return nm_agent_source(nm_chat_app_agent(app));
}

/* The agent's source handle as an int. */
static int app_fd(NmChatApp *app)
{
    return (int)app_source(app).handle;
}

/* Whether `handle` is in the app's declared wait set. */
static int interest_has(NmChatApp *app, intptr_t handle)
{
    NmSource set[TUI_IO_SOURCE_MAX];
    size_t n = nm_chat_app_interest(app, set, TUI_IO_SOURCE_MAX);
    for (size_t i = 0; i < n; i++)
        if (set[i].handle == handle && set[i].flags)
            return 1;
    return 0;
}

/* Whatever a test builds (harnesses, pumps, their built replies) is
 * registered here and released after the test, pass or fail: a test
 * frees early only when it needs the resource gone mid-way. LIFO, so a
 * harness goes before the pump it talked to. */
static struct
{
    void *p;
    void (*fn)(void *);
} g_reap[256];
static int g_reap_n;

static void reap_add(void *p, void (*fn)(void *))
{
    if (p && g_reap_n < 256) {
        g_reap[g_reap_n].p = p;
        g_reap[g_reap_n++].fn = fn;
    }
}

static void reap_del(void *p)
{
    for (int i = 0; i < g_reap_n; i++)
        if (g_reap[i].p == p) {
            memmove(&g_reap[i], &g_reap[i + 1],
                    (size_t)(g_reap_n - i - 1) * sizeof(g_reap[0]));
            g_reap_n--;
            return;
        }
}

static void reap_all(void)
{
    while (g_reap_n > 0) {
        g_reap_n--;
        g_reap[g_reap_n].fn(g_reap[g_reap_n].p);
    }
}

/* The test-side script: what the worker thread this file used to spawn
 * served, as shapes a test can read at a glance — chat_server_start
 * translates each round into a pump round (tests/net_server.[ch]).
 *
 * sse[i] is RAW EVENTS ("data: ...\n\n" pairs, no head, no framing):
 * the pump builds the 200 head and one computed chunk per event. An
 * EMPTY round is the stall shape (read the request, answer nothing,
 * hold the connection). delay_us and paced both ask for ONE EVENT PER
 * DRIVE PASS (chunk_events) — what the thread's inter-event sleeps and
 * rendezvous permits bought, deterministically. stall_at_end holds the
 * LAST round's socket open past its events: no terminator, no close,
 * until the peer (a cancel) closes it. */
struct ServerScript
{
    const char *sse[4];
    int n_rounds;
    int port;         /* filled by chat_server_start: the pump's bound port */
    int delay_us;     /* > 0 = one event per drive pass */
    int stall_at_end; /* hold the last round open past its events */
    int paced;        /* one event per step (the rendezvous's shape) */

    /* The pump translation: the rounds borrow the built replies, so
     * they live here (chat_server_stop frees them). */
    NmTsRound rounds[4];
    char *built[4];
    NmTsServer *ts;
};

/* The most recent pump: harness_new wires it into the harness's drives
 * (the drive helpers service the peer between every step — the work a
 * worker thread owned). Cleared by the stop that frees it, so a
 * serverless harness built after a stopped one never pumps a corpse. */
static NmTsServer *g_ts;

static void reap_pump(void *s)
{
    if (s == g_ts)
        g_ts = NULL;
    nm_ts_stop(s);
}

/* Translate the script and bind the pump. sc->port is filled for the
 * caller's base URL; the caller reads wire evidence through
 * nm_ts_request(sc->ts, ...) and tears down with chat_server_stop. */
static NmTsServer *chat_server_start(struct ServerScript *sc)
{
    memset(sc->rounds, 0, sizeof(sc->rounds));
    for (int i = 0; i < sc->n_rounds; i++) {
        int last = i == sc->n_rounds - 1;
        int hold = sc->stall_at_end && last;
        if (!sc->sse[i] || !*sc->sse[i]) {
            sc->rounds[i].action = NM_TS_STALL;
            continue;
        }
        sc->built[i] = nm_ts_sse_chunked(sc->sse[i], hold);
        if (!sc->built[i])
            return NULL;
        reap_add(sc->built[i], free);
        sc->rounds[i].reply = sc->built[i];
        sc->rounds[i].chunk_events = (sc->paced || sc->delay_us) ? 1 : 0;
        sc->rounds[i].close_after_reply = !hold;
    }
    sc->ts = nm_ts_start(sc->rounds, sc->n_rounds);
    if (!sc->ts)
        return NULL;
    sc->port = nm_ts_port(sc->ts);
    g_ts = sc->ts;
    reap_add(sc->ts, reap_pump);
    return sc->ts;
}

/* The scripted round's initializer: zeroed, with its round count. A
 * test sets delay_us / paced / stall_at_end after it. */
static void script_init(struct ServerScript *sc, int n_rounds)
{
    memset(sc, 0, sizeof(*sc));
    sc->n_rounds = n_rounds;
}

/* Free the pump and the built replies. Wire evidence dies here: every
 * nm_ts_request read must happen BEFORE the stop. */
static void chat_server_stop(struct ServerScript *sc)
{
    if (sc->ts == g_ts)
        g_ts = NULL;
    reap_del(sc->ts);
    nm_ts_stop(sc->ts);
    sc->ts = NULL;
    for (int i = 0; i < 4; i++) {
        reap_del(sc->built[i]);
        free(sc->built[i]);
        sc->built[i] = NULL;
    }
}

/* The LAST completed request, whole — the threaded server's greq(sc.ts)
 * semantics (every round overwrote it). */
static const char *greq(NmTsServer *s)
{
    return nm_ts_request(s, nm_ts_requests(s) - 1);
}

/* ---------------------------------------------------------------- */
/* The hand-built pump helpers: the families that script NmTsRound
 * by hand (the raw responder's verbatim replies) bind through these
 * so harness_new wires the peer into the drives the same way
 * chat_server_start does. */
/* ---------------------------------------------------------------- */

/* Bind a pump and make it the harness's peer. */
static NmTsServer *pump_start(const NmTsRound *rounds, int n_rounds)
{
    NmTsServer *s = nm_ts_start(rounds, n_rounds);
    if (s) {
        g_ts = s;
        reap_add(s, reap_pump);
    }
    return s;
}

/* Free a hand-built pump (wire evidence dies here: read
 * nm_ts_request BEFORE the stop). */
static void pump_stop(NmTsServer *s)
{
    if (s == g_ts)
        g_ts = NULL;
    reap_del(s);
    nm_ts_stop(s);
}

/* The shared bind (tests/test_net_helpers.h), the listener-only
 * shapes' own blocking fd: "a port nothing listens on" (bind-then-
 * close) and "a listening socket that is never accepted" (a pending
 * fetch the clock, not the wire, ends). */
static int server_bind(int *port)
{
    return test_bind_loopback(8, port);
}

/* ---------------------------------------------------------------- */
/* App harness: runtime over a tmpfile output, hand-driven          */
/* ---------------------------------------------------------------- */

#define OUT_CAP (256 * 1024)

typedef struct AppHarness
{
    NmChatApp *app;
    TuiRuntime *rt;
    FILE *out;
    char *text; /* snapshot of everything written */
    /* The scripted pump this harness's drives service (wired by
     * harness_new from the most recent chat_server_start — the work a
     * worker thread used to own now rides every step and every wait
     * wake these helpers make). NULL = no peer on this harness. */
    NmTsServer *ts;
} AppHarness;

/* Read the whole output FILE* into a heap string (rewinds nothing —
 * the file is opened r+ so we can read and reset). */
static const char *harness_read(AppHarness *h)
{
    fflush(h->out);
    long pos = ftell(h->out);
    rewind(h->out);
    size_t n = fread(h->text, 1, OUT_CAP - 1, h->out);
    h->text[n] = '\0';
    /* Restore the write position so later writes append. */
    fseek(h->out, pos, SEEK_SET);
    return h->text;
}

static void reap_harness(void *h);

static void harness_free(AppHarness *h)
{
    reap_del(h);
    /* The runtime owns the app (component->free). */
    if (h->rt)
        tui_runtime_free(h->rt);
    if (h->out)
        fclose(h->out);
    free(h->text);
    free(h);
}

static void reap_harness(void *h)
{
    harness_free(h);
}

/* The spinner's color tier comes from the terminal profile's
 * env-derived truecolor hint (COLORTERM, or a direct-color TERM), so the
 * TEST PROCESS's own environment must not decide a frame's bytes: pin
 * the 16-color tier — the blink — before the runtime exists. The probe
 * reads the environment when it starts (the first flush, inside
 * harness_new), so harness_new_rgb flips COLORTERM on for the duration
 * of the call and back off after: the profile keeps the hint it read,
 * and the tests that assert the pulse get the RGB tier. */
static void pin_color_env(int truecolor)
{
    if (truecolor) {
        test_setenv("COLORTERM", "truecolor");
    } else {
        test_unsetenv("COLORTERM");
        test_setenv("TERM", "xterm-256color"); /* never a -direct/-truecolor */
    }
}

/* What the renderer asked nacre to draw, for the harness that is live
 * (see nm_chat_app_render_state). Fixed storage: a test asserts on the
 * render its own action produced, so it resets first and the log holds
 * one turn's worth of rows with room to spare. */
static NmRowLog g_row_log;

/* Create the app + runtime pair wired like main.c does it. Provider
 * defaults to "ollama:local" (static catalog + openai_client wire). */
static AppHarness *harness_new_full(const char *provider, const char *model,
                                    const char *base_url, int truecolor)
{
    pin_color_env(truecolor);
    /* A test starts from a known instant: deadlines are all relative,
     * but a stale advance from a previous test would make a failure
     * depend on test order. */
    nm_test_clock_reset();
    AppHarness *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->app = nm_chat_app_new(provider, model);
    /* The harness's drives service the most recent scripted pump: a
     * test starts its server, then builds the harness that talks to it
     * (the base URL needs the port first). chat_server_stop clears the
     * slot when it frees one, so a serverless harness never pumps a
     * corpse. */
    h->ts = g_ts;
    if (!h->text || !h->out || !h->app) {
        harness_free(h);
        return NULL;
    }

    reap_add(h, reap_harness);
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = h->out,
        /* The probe arms no deadline (nacre's negative value): the
         * tmpfile terminal answers nothing on its own, and a test must
         * not resolve a verdict it is about to feed — nor spend 250 ms
         * of wall clock on one. harness_probe feeds the reply and then
         * settles; a harness that never probes is settled by whatever
         * asks for a verdict (the commit gate's ensure). */
        .probe_timeout_ms = -1,
    };
    h->rt = tui_runtime_create(
        (TuiComponent *)nm_chat_app_component(h->app), h->app, &cfg);
    if (!h->rt) {
        harness_free(h);
        return NULL;
    }
    nm_chat_app_set_runtime(h->app, h->rt);

    /* Record what the renderer ASKS nacre to draw (see row_log). The
     * cost is one pointer test per call; the point is that an assertion
     * can be about our call rather than about the SGR nacre made of it. */
    NmMarkdownRenderState *rs = nm_chat_app_render_state(h->app);
    if (rs) {
        nm_row_log_reset(&g_row_log);
        rs->log = &g_row_log;
    }
    if (base_url)
        nm_chat_app_set_endpoint(h->app, base_url, NULL);

    /* The startup credit warm main.c performs, pinned the harness's
     * way: the store reads "fetched at launch", so the post-turn
     * refresh TTL (credits_ttl, 300000 ms) is shut — and under this
     * harness's FROZEN clock it can never open. That is the point:
     * the refresh would fire a background balance GET at the first
     * turn's end, and the scripted servers here serve one chat round
     * per connection on a single thread, so a fetch the harness never
     * pumps (its request never even reaches the wire) deadlocks the
     * fixture: the server accepts the fetch's connection and blocks
     * reading a request that is never sent, never serving the next
     * scripted round. A test that exercises the refresh opts out by
     * resetting the store (nm_credits_reset) once the harness exists. */
    const NmProvider *p = nm_provider_by_name(provider);
    if (p && p->credits) {
        NmCredits *cr = nm_credits_get(p->id);
        cr->observed_at = cr->fetched_at = (long)nm_monotonic_seconds();
    }

    /* The event loop's first flush (run() does this before reading). */
    tui_runtime_flush(h->rt);

    /* The probe has read the environment: put the process back on the
     * pinned 16-color tier, so one RGB harness cannot leak its hint
     * into the next test's frames. */
    pin_color_env(0);
    return h;
}

/* A harness that cannot be built is not a test failure to report per
 * call site: nothing after it can run, so it ends the process. */
static AppHarness *harness_must(AppHarness *h)
{
    if (!h) {
        fprintf(stderr, "  FATAL: harness_new failed\n");
        exit(1);
    }
    return h;
}

/* The default harness: the 16-color tier (the dot blinks). */
static AppHarness *harness_new(const char *provider, const char *model,
                               const char *base_url)
{
    return harness_must(harness_new_full(provider, model, base_url, 0));
}

/* A harness whose provider talks to the loopback pump on `port`. */
static AppHarness *harness_new_port(const char *provider, const char *model,
                                    int port)
{
    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", port);
    return harness_new(provider, model, base);
}

/* The same harness on a truecolor terminal (the dot pulses). */
static AppHarness *harness_new_rgb(const char *provider, const char *model,
                                   const char *base_url)
{
    return harness_must(harness_new_full(provider, model, base_url, 1));
}

/* The scripted pump and the app that talks to it are one conversation:
 * start the rounds a test scripted and build the harness on the pump's
 * port. The caller keeps `sc` -- it is the wire evidence (greq(sc.ts))
 * and the port, until chat_server_stop frees both. A pump that cannot
 * bind ends the run: nothing after it can say anything, the same rule
 * harness_must applies to a harness that cannot be built. */
static AppHarness *script_harness(struct ServerScript *sc, const char *provider,
                                  const char *model)
{
    if (!chat_server_start(sc)) {
        fprintf(stderr, "  FATAL: the canned server did not start\n");
        exit(1);
    }
    return harness_new_port(provider, model, sc->port);
}

/* Type a string into the textinput (plain chars); each key is sent
 * through the runtime like the event loop would, flushing after (one
 * dispatch, then the batch's paint — finer than a real stdin batch,
 * which the loop paints once at the bottom). */
static void harness_type(AppHarness *h, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        tui_runtime_send(h->rt, tui_msg_char(*p, 0));
        tui_runtime_flush(h->rt);
    }
}

/* Feed raw terminal bytes the way the event loop's read does: through
 * the RUNTIME's own parser. The parser matters, not just the bytes — a
 * capability reply is parked there and only there, because that is the
 * parser the probe claimed replies on; a local one would parse the
 * reply as unknown input and drop it, which is the difference between
 * "the terminal answered" and "the terminal was silent". */
static void harness_wire(AppHarness *h, const char *bytes)
{
    tui_runtime_process_input(h->rt, (const unsigned char *)bytes,
                              strlen(bytes));
    tui_runtime_flush(h->rt);
}

/* What a terminal that speaks everything this app can use answers the
 * startup probe with: the kitty graphics ack, the keyboard-flags reply
 * (1 | 8 | 16 = 25) and a DA1. These are the TERMINAL's bytes, so a
 * test that needs a capability says so by feeding them — nacre's
 * decoder turns them into the profile (its test_terminal_profile owns
 * that grammar), and what the app concludes from the profile is read
 * from the app's own view() (see app_view). */
#define TERM_REPLY_ALL "\033_Gi=31;OK\033\\\033[?25u\033[?1;2;4c"

/* What a terminal that speaks only the kitty graphics protocol answers:
 * the graphics ack, with no keyboard-flags reply beside it (so the
 * keyboard tier stays legacy and the image tier is granted). */
#define TERM_REPLY_KITTY "\033_Gi=31;OK\033\\"

/* A terminal that answers the clipboard-events DECRQM with "set". */
#define TERM_REPLY_CLIP "\033[?5522;2$y"

/* Settle the startup probe the way a terminal settles it: the reply
 * arrives as INPUT, and the host then ends the probe — nacre arms no
 * deadline under a negative probe_timeout_ms, so nothing can resolve it
 * before the answer lands. The final flush paints the frame the app
 * declares FROM the verdict: one flush's view() runs before that
 * flush's own probe work, so a declaration can never follow the reply
 * it is derived from within the same frame.
 *
 * A NULL reply is a terminal that answered nothing (the profile then
 * holds the environment hints alone, exactly as a silent terminal's
 * verdict does). */
static void harness_probe(AppHarness *h, const char *reply)
{
    if (reply)
        harness_wire(h, reply);
    tui_runtime_probe_settle(h->rt);
    tui_runtime_flush(h->rt);
}

/* Ask the app for the view it would paint right now — the component's
 * own view(), the same function nacre calls. This is the declaration
 * itself, not a byte-scan of what nacre made of it: nothing here reads
 * the runtime's record or the terminal's output. */
static TuiView app_view(AppHarness *h, DynamicBuffer *scratch)
{
    dynamic_buffer_clear(scratch);
    return nm_chat_app_component(h->app)
        ->view((const TuiModel *)h->app, scratch);
}

/* ---------------------------------------------------------------- */
/* The status row, read as a DECLARATION                             */
/* ---------------------------------------------------------------- */

/* compose_status declares the row's segments and nacre lays them out
 * eagerly: TuiStatusLine.pieces IS the laid-out declaration (order,
 * text, style, columns) — while the frame's bytes are nacre's rendering
 * of it and belong to nacre's tests. Every status-row assertion below
 * reads the pieces; status_row_bytes/gauge_bytes (which re-implemented
 * nacre's layout in the test) are gone. */

static const TuiStatusLine *status_row(AppHarness *h)
{
    return nm_chat_app_status(h->app);
}

/* The piece count (0 when nothing is declared: the submit frame). */
static size_t status_pieces(AppHarness *h)
{
    const TuiStatusLine *sl = status_row(h);
    return sl ? sl->n_pieces : 0;
}

/* Piece `i`'s text as a C string. A piece covers its pad_left blanks and
 * its text, which is exactly what a row reader cares about. A small
 * ring, so a call site needs no free. */
static const char *status_piece_text(AppHarness *h, size_t i)
{
    static char ring[4][TUI_STATUSLINE_MAX_COLS * 4 + 1];
    static int k;
    char *b = ring[k++ & 3];
    b[0] = '\0';
    const TuiStatusLine *sl = status_row(h);
    if (!sl || i >= sl->n_pieces)
        return b;
    size_t len = sl->pieces[i].len;
    if (len > sizeof(ring[0]) - 1)
        len = sizeof(ring[0]) - 1;
    memcpy(b, sl->row + sl->pieces[i].off, len);
    b[len] = '\0';
    return b;
}

/* Piece `i`'s declared foreground. */
static TuiColor status_piece_fg(AppHarness *h, size_t i)
{
    TuiColor none = tui_color_none();
    const TuiStatusLine *sl = status_row(h);
    return (sl && i < sl->n_pieces) ? sl->pieces[i].style.fg : none;
}

/* The colours are compared field-wise: the tier's constructor is the
 * declaration, and this is the read of it. */
static int color_is(TuiColor a, TuiColor b)
{
    if (a.type != b.type)
        return 0;
    if (a.type == TUI_COLOR_ANSI16 || a.type == TUI_COLOR_ANSI256)
        return a.v.ansi == b.v.ansi;
    if (a.type == TUI_COLOR_RGB)
        return a.v.rgb.r == b.v.rgb.r && a.v.rgb.g == b.v.rgb.g &&
               a.v.rgb.b == b.v.rgb.b;
    return 1;
}

/* Index of the first piece whose text contains `needle`, or -1. */
static int status_index(AppHarness *h, const char *needle)
{
    for (size_t i = 0; i < status_pieces(h); i++)
        if (strstr(status_piece_text(h, i), needle))
            return (int)i;
    return -1;
}

/* Index of the first piece whose text IS `text` (pad included), or -1.
 * The glyph checks need this: a containment read answers on ANY piece
 * that carries the needle somewhere inside it — the identity block's
 * own "·" separator, another field's trailing pad — so the glyph
 * assertions demand the piece BE the glyph. */
static int status_index_exact(AppHarness *h, const char *text)
{
    for (size_t i = 0; i < status_pieces(h); i++)
        if (strcmp(status_piece_text(h, i), text) == 0)
            return (int)i;
    return -1;
}

/* Does a piece carry `needle` in its text? */
static int status_has(AppHarness *h, const char *needle)
{
    return status_index(h, needle) >= 0;
}

/* Does a piece carry exactly `text` (pad included)? */
static int status_has_exact(AppHarness *h, const char *text)
{
    for (size_t i = 0; i < status_pieces(h); i++)
        if (strcmp(status_piece_text(h, i), text) == 0)
            return 1;
    return 0;
}

/* Is `needle` declared with foreground `color`? */
static int status_has_in(AppHarness *h, const char *needle, TuiColor color)
{
    int i = status_index(h, needle);
    return i >= 0 && color_is(status_piece_fg(h, (size_t)i), color);
}

/* The same, on an EXACT piece text. */
static int status_has_in_exact(AppHarness *h, const char *text, TuiColor color)
{
    int i = status_index_exact(h, text);
    return i >= 0 && color_is(status_piece_fg(h, (size_t)i), color);
}

/* The row's declared columns: the sum of the pieces' display widths —
 * exactly what compose_status' layout covers, never the terminal's. */
static int status_cols(AppHarness *h)
{
    int cols = 0;
    for (size_t i = 0; i < status_pieces(h); i++)
        cols += tui_utf8_display_width(status_piece_text(h, i));
    return cols;
}

/* Piece `i`'s declared background (TUI_COLOR_NONE when the segment
 * asked for none — the status row is foreground-only). */
static TuiColor status_piece_bg(AppHarness *h, size_t i)
{
    TuiColor none = tui_color_none();
    const TuiStatusLine *sl = status_row(h);
    return (sl && i < sl->n_pieces) ? sl->pieces[i].style.bg : none;
}

/* The declared segment whose text contains `needle`. */
static const TuiSegment *status_seg_find(AppHarness *h, const char *needle)
{
    const TuiStatusLine *sl = status_row(h);
    if (!sl)
        return NULL;
    for (size_t i = 0; i < sl->n_segs; i++)
        if (sl->segs[i].text && strstr(sl->segs[i].text, needle))
            return &sl->segs[i];
    return NULL;
}

/* Is every cell declared, in this order, with its colour? (The credit
 * cluster's row assertion: one piece per cell, in rank order.) */
static int status_has_in_order(AppHarness *h, const TuiColor *colors,
                               const char *const *texts, size_t n)
{
    int at = 0;
    for (size_t k = 0; k < n; k++) {
        int found = -1;
        for (size_t i = (size_t)at; i < status_pieces(h); i++) {
            if (strcmp(status_piece_text(h, i), texts[k]) == 0) {
                found = (int)i;
                break;
            }
        }
        if (found < 0 || !color_is(status_piece_fg(h, (size_t)found), colors[k]))
            return 0;
        at = found + 1;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* The completion popup, read as a DECLARATION                       */
/* ---------------------------------------------------------------- */

/* The popup model carries BOTH halves of our declaration: the items and
 * metas we set (the catalog rows), and the filtered view nacre derives
 * from the filter we set. Reading them is reading our decision; the
 * popup's rendered region is nacre's. */
static TuiListPopup *popup_model(AppHarness *h)
{
    return nm_chat_app_popup(h->app);
}

/* The item a filtered row names (the popup keeps the filtered view's
 * order, the item array is ours). -1 when the row is not an item. */
static int popup_item_of(const TuiListPopup *p, int filtered)
{
    const char *text = tui_list_popup_filtered_text(p, filtered);
    if (!p || !text)
        return -1;
    for (int i = 0; i < p->item_count; i++)
        if (p->items[i] && strcmp(p->items[i], text) == 0)
            return i;
    return -1;
}

/* Does any row of the popup's FILTERED view carry `needle` — in its item
 * text or in its metadata column? The declaRED chrome counts too: the
 * title and the footer are ours, and so is the empty-state note (which
 * only shows when nothing passes the filter — the popup's own rule). */
static int popup_has(AppHarness *h, const char *needle)
{
    TuiListPopup *p = popup_model(h);
    if (!p || !tui_list_popup_is_visible(p))
        return 0;
    int rows = tui_list_popup_filtered_count(p);
    for (int i = 0; i < rows; i++) {
        const char *text = tui_list_popup_filtered_text(p, i);
        if (text && strstr(text, needle))
            return 1;
        int it = popup_item_of(p, i);
        if (it >= 0 && p->metas && p->metas[it] &&
            strstr(p->metas[it], needle))
            return 1;
    }
    if (p->title && strstr(p->title, needle))
        return 1;
    if (p->footer && strstr(p->footer, needle))
        return 1;
    if (rows == 0 && p->empty_text && strstr(p->empty_text, needle))
        return 1;
    return 0;
}

/* The keyboard tier the app declares. */
static TuiKeyboardEnhancements kbd_declared(AppHarness *h)
{
    DynamicBuffer *b = dynamic_buffer_create(4096);
    if (!b)
        return TUI_KBD_NONE;
    TuiView v = app_view(h, b);
    dynamic_buffer_destroy(b);
    return v.kbd_enhancements;
}

/* The full declarable tier — chat_app's own spelling of it, repeated
 * here so an assertion reads as the declaration, not as a bit soup. */
#define KBD_FULL \
    (TUI_KBD_KITTY | TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT)

/* ------------------------------------------------------------------ */
/* The owned transcript record (transcript.h): what the app SAID, in  */
/* the order nacre froze it in. The declaration-level assertions      */
/* below read THIS, never a replay of the escape bytes nacre wrote.   */
/* ------------------------------------------------------------------ */

/* The app's record; a harness without one is a test bug, not a skip. */
static NmTranscript *rec(AppHarness *h)
{
    NmTranscript *t = nm_chat_app_transcript_record(h->app);
    if (!t) {
        fprintf(stderr, "  FATAL: no transcript record\n");
        exit(1);
    }
    return t;
}

/* Entry i of the record, with the same policy. */
static const NmTrEntry *rec_at(NmTranscript *t, size_t i)
{
    const NmTrEntry *e = nm_transcript_get(t, i);
    if (!e) {
        fprintf(stderr, "  FATAL: record has no entry %zu (len %zu)\n", i,
                nm_transcript_len(t));
        exit(1);
    }
    return e;
}

/* Entry text as a C string ("" for a blank row). */
static const char *rec_txt(const NmTrEntry *e)
{
    return e->text ? e->text : "";
}

/* The record's entries of one kind. */
static size_t rec_count(AppHarness *h, NmTrKind kind)
{
    NmTranscript *t = rec(h);
    size_t n = 0;
    for (size_t i = 0; i < nm_transcript_len(t); i++)
        if (rec_at(t, i)->kind == kind)
            n++;
    return n;
}

/* The first entry at or after `from` whose text carries `needle`, or
 * (size_t)-1. `kind` < 0 matches any kind. A blank row carries no text
 * and so never matches: an order claim about two texts can never be
 * satisfied (or inverted) by a separator. */
static size_t rec_scan(NmTranscript *t, size_t from, int kind,
                       const char *needle)
{
    for (size_t i = from; i < nm_transcript_len(t); i++) {
        const NmTrEntry *e = rec_at(t, i);
        if (kind >= 0 && (int)e->kind != kind)
            continue;
        if (e->text && strstr(e->text, needle))
            return i;
    }
    return (size_t)-1;
}

/* The first entry of `kind` (-1: any) carrying `needle`, or (size_t)-1.
 * This is the record-level replacement for a `strstr` on committed
 * bytes: the subject is the app's declaration, not nacre's encoding. */
static size_t rec_find(NmTranscript *t, int kind, const char *needle)
{
    return rec_scan(t, 0, kind, needle);
}

/* Does any entry carry `needle` in its text? */
static int rec_says(NmTranscript *t, const char *needle)
{
    return rec_scan(t, 0, -1, needle) != (size_t)-1;
}

/* Does any entry of `kind` carry `needle`? */
static int rec_says_kind(NmTranscript *t, NmTrKind kind, const char *needle)
{
    return rec_scan(t, 0, (int)kind, needle) != (size_t)-1;
}

/* Does any entry carry `needle` in `role`? (The role is the declaration
 * the old `sgr16(role, text)` byte assertion was reaching for.) */
static int rec_says_role(NmTranscript *t, NmSgrRole role, const char *needle)
{
    for (size_t i = 0; i < nm_transcript_len(t); i++) {
        const NmTrEntry *e = rec_at(t, i);
        if (e->role == (int)role && e->text && strstr(e->text, needle))
            return 1;
    }
    return 0;
}

/* Blank rows (the text-less SYS separators) strictly between entries
 * `a` and `b`. `rec_blanks_between(t, a, b) == 1` is the record's
 * spelling of "exactly one blank row separates these two". */
static int rec_blanks_between(NmTranscript *t, size_t a, size_t b)
{
    size_t n = nm_transcript_len(t);
    if (a >= n || b >= n || a >= b)
        return 0;
    int blanks = 0;
    for (size_t i = a + 1; i < b; i++) {
        const NmTrEntry *e = rec_at(t, i);
        if (e->kind == NM_TR_SYS && !e->text)
            blanks++;
    }
    return blanks;
}

/* Everything the record says as one string, in append order, one '\n'
 * per entry (a blank row is an empty line). For whole-record claims
 * (a UTF-8 well-formedness read). Caller frees. The only claims that
 * read a whole record are the `/ps` ones, and the process registry is
 * POSIX-only — hence the guard around the definition. */
#ifndef _WIN32
static char *rec_all_text(NmTranscript *t)
{
    size_t n = nm_transcript_len(t), total = 1;
    for (size_t i = 0; i < n; i++)
        total += strlen(rec_txt(rec_at(t, i))) + 1;
    char *out = malloc(total);
    if (!out)
        return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(rec_txt(rec_at(t, i)));
        memcpy(out + o, rec_txt(rec_at(t, i)), len);
        o += len;
        out[o++] = '\n';
    }
    out[o] = '\0';
    return out;
}
#endif /* !_WIN32 */

/* ---------------------------------------------------------------- */
/* Config write-back harness                                         */
/* ---------------------------------------------------------------- */

/* The provider-name validator main.c installs (config.c has no registry
 * of its own). */
static int chat_valid_provider(const char *name)
{
    return nm_provider_by_name(name) != NULL;
}

static char g_cfg_root[600];
static char g_cfg_user[700];
static char g_cfg_shadow[700];

/* Pin both config paths into the test's own scratch dir — never the
 * real ~/.config or ~/.local/state. The two files are removed first,
 * for the reason test_config.c pins its own the same way: the scratch
 * root is PID-keyed and a Wine run reuses the previous run's PID, so a
 * leftover SHADOW leaks into this run — the app loads it and re-emits
 * what it finds, and an exact-content shadow assert then fails on a
 * file this run never wrote. */
static void pin_cfg_paths(const char *sub)
{
    snprintf(g_cfg_root, sizeof(g_cfg_root), "%s/cfg-%s",
             test_scratch_dir(), sub);
    chat_mkdir(g_cfg_root);
    snprintf(g_cfg_user, sizeof(g_cfg_user), "%s/config", g_cfg_root);
    snprintf(g_cfg_shadow, sizeof(g_cfg_shadow), "%s/shadow", g_cfg_root);
    remove(g_cfg_user);
    remove(g_cfg_shadow);
    nm_config_set_paths(g_cfg_user, g_cfg_shadow);
}

static const char *cfg_read_shadow(void)
{
    static char buf[4096];
    buf[0] = '\0';
    FILE *f = fopen(g_cfg_shadow, "rb");
    if (!f)
        return buf;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static int cfg_file_present(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

static void write_file_at(const char *path, const char *content)
{
#ifdef _WIN32
    /* fopen() decodes its path in the ANSI code page, so a UTF-8 fixture
     * such as café.txt lands under a mojibake name (or fails outright).
     * The test (and the product's wide mention lookup) work in UTF-8;
     * convert at the boundary. */
    wchar_t wpath[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath,
                                (int)(sizeof(wpath) / sizeof(wpath[0])));
    FILE *f = n > 0 ? _wfopen(wpath, L"wb") : NULL;
#else
    FILE *f = fopen(path, "wb");
#endif
    if (!f) {
        fprintf(stderr, "  setup: cannot write %s\n", path);
        return;
    }
    fwrite(content, 1, strlen(content), f);
    fclose(f);
}

/* The user config's bytes, verbatim (the "never touched" assertion). */
static const char *cfg_user_bytes(void)
{
    static char buf[4096];
    buf[0] = '\0';
    FILE *f = fopen(g_cfg_user, "rb");
    if (!f)
        return buf;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* Load a config for `h` and wire it exactly like main.c does: install
 * it on the app (which publishes it as the process store, so the
 * machinery — agent, connect walk, web_search — resolves every setting
 * from it at the point of use). Nothing is pushed. */
static NmConfig *cfg_for(AppHarness *h)
{
    NmConfig *cfg = nm_config_load();
    nm_config_set_env(cfg);
    /* The pin rides the app's own store, AFTER the env layer: neither
     * the Phase 6 default flip nor a developer's NEVERMORE_KEEPALIVE=on
     * export may reach the harness's dials. */
    test_net_pin_keepalive_off(cfg);
    nm_chat_app_set_config(h->app, cfg);
    return cfg;
}

/* The connect knobs and the family latch live in the config store; the
 * tests drive them on the runtime layer, the same way /config and the
 * walk's own latch do. A scratch store (no file I/O) is used when a
 * test has no config of its own — begin/end around the test so one
 * test's store never leaks into the next. */
static NmConfig *g_scratch_cfg;

static void scratch_store_begin(void)
{
    /* A store left installed (main's pin home, or a test that forgot
     * its end) is replaced here — freed, not orphaned, or the leak
     * checker reports it. */
    NmConfig *old = nm_config_store();
    nm_config_set_store(NULL);
    nm_config_free(old);
    g_scratch_cfg = nm_config_new();
    nm_config_set_store(g_scratch_cfg);
    /* The suite's pin: every store this binary installs carries it. */
    test_net_pin_keepalive_off(g_scratch_cfg);
}

static void scratch_store_end(void)
{
    if (nm_config_store() == g_scratch_cfg)
        nm_config_set_store(NULL);
    nm_config_free(g_scratch_cfg);
    g_scratch_cfg = NULL;
}

static void store_set(const char *key, const char *value)
{
    NmConfig *c = nm_config_store();
    if (c)
        nm_config_runtime_set(c, key, value);
}

static void store_clear(const char *key)
{
    NmConfig *c = nm_config_store();
    if (c)
        nm_config_runtime_clear(c, key);
}

static void knobs_set_timeout(int ms)
{
    char b[32];
    snprintf(b, sizeof(b), "%d", ms);
    store_set(NM_CFG_KEY_CONNECT_TIMEOUT, b);
}

static void knobs_set_skip_families(int mask)
{
    store_set(NM_CFG_KEY_SKIP_FAMILIES, nm_family_name(mask));
}

static void harness_enter(AppHarness *h)
{
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ENTER, 0, 0));
    tui_runtime_flush(h->rt);
}

/* Type a line and press Enter: the submit every command and prompt
 * test begins with. */
static void harness_submit(AppHarness *h, const char *s)
{
    harness_type(h, s);
    harness_enter(h);
}

/* Wait up to `timeout_ms` on an arbitrary source, the way nacre's loop
 * does. A Windows process job's readiness object is a waitable event, so
 * select() cannot be used on it — it would fail at once and every caller
 * here would spin instead of waiting (run_command and the job tools both
 * ride that mechanism). */
static void app_wait_src(const NmSource *sp, int timeout_ms)
{
    NmSource s = *sp;
#ifdef _WIN32
    if (s.kind == NM_SRC_HANDLE) {
        WaitForSingleObject((HANDLE)s.handle, (DWORD)timeout_ms);
        return;
    }
    fd_set r, w;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_ZERO(&w);
    if (s.flags & NM_INTEREST_READ)
        FD_SET((SOCKET)s.handle, &r);
    if (s.flags & NM_INTEREST_WRITE)
        FD_SET((SOCKET)s.handle, &w);
    select(0, (s.flags & NM_INTEREST_READ) ? &r : NULL,
           (s.flags & NM_INTEREST_WRITE) ? &w : NULL, NULL, &tv);
#else
    fd_set r, w;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_ZERO(&w);
    int fd = (int)s.handle;
    if (s.flags & NM_INTEREST_READ)
        FD_SET(fd, &r);
    if (s.flags & NM_INTEREST_WRITE)
        FD_SET(fd, &w);
    select(fd + 1, (s.flags & NM_INTEREST_READ) ? &r : NULL,
           (s.flags & NM_INTEREST_WRITE) ? &w : NULL, NULL, &tv);
#endif
}

/* Wait up to `timeout_ms` for the app's agent source. */
static void app_wait(AppHarness *h, int timeout_ms)
{
    NmSource s = app_source(h->app);
    if (s.handle < 0 || !s.flags)
        return;
    if (h->ts) {
        /* THE wait: the app's fd together with the server's, then one
         * pump — whichever end moved gets serviced. */
        nm_ts_wait(h->ts, s.handle, s.flags, timeout_ms);
        return;
    }
    app_wait_src(&s, timeout_ms);
}

/* One step, plus the pump pass the step just made possible: the request
 * the step sent is accepted and answered HERE (one event per pass when
 * the round paces) — the worker thread's share of the work, inline. */
static void harness_step_ack(AppHarness *h)
{
    nm_chat_app_step(h->app);
    if (h->ts)
        nm_ts_pump(h->ts);
}

static void harness_event_once(AppHarness *h, int wait_ms);

/* Whether the app declares anything to wait on (the agent, a fetch, a
 * job). */
static int app_waiting(NmChatApp *app)
{
    NmSource set[TUI_IO_SOURCE_MAX];
    return nm_chat_app_interest(app, set, TUI_IO_SOURCE_MAX) > 0;
}

/* Drive an in-flight catalog fetch the way the event loop does: wait on
 * the app's declared set, dispatch what is ready (the popup opens on
 * the terminal step), tick on a timeout. Bounded; 0 when nothing is
 * left to wait on. */
static int harness_pump_catalog(AppHarness *h, int max_spins)
{
    for (int i = 0; i < max_spins; i++) {
        if (!app_waiting(h->app))
            return 0;
        harness_event_once(h, 10);
    }
    return -1;
}

/* Drive the agent to completion the way the runtime's external-fd
 * loop would: poll fd -> step. Bounded. */
/* Drive the agent to completion the way the runtime's external-fd
 * loop would: wait on the app's source -> step. Bounded. */
static int harness_drive(AppHarness *h, int max_spins)
{
    for (int i = 0; i < max_spins; i++) {
        NmAgentState st = nm_chat_app_state(h->app);
        if (st == NM_AGENT_DONE || st == NM_AGENT_ERROR ||
            st == NM_AGENT_IDLE)
            return 0;
        NmSource s = app_source(h->app);
        if (s.handle >= 0 && s.flags) {
            app_wait(h, 10);
            harness_step_ack(h);
        } else if (s.handle < 0) {
            /* No source (the announce gap, a finished/failed exec, a job
             * control): step makes progress immediately. */
            harness_step_ack(h);
        } else {
            usleep(10 * 1000);
        }
        tui_runtime_flush(h->rt);
    }
    return -1;
}

/* Milliseconds from a portable wall clock: a test's own bound, never
 * the clock under test (that one is tests/fake_clock.c). */
static long long wall_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
#endif
}

/* Wait up to `timeout_ms` on one source; 1 when it became ready, 0 on
 * a timeout. The ready/timed-out distinction is what the event loop's
 * two branches turn on (an fd event vs the tick). */
static int app_wait_ready(const NmSource *sp, int timeout_ms)
{
    NmSource s = *sp;
#ifdef _WIN32
    if (s.kind == NM_SRC_HANDLE) {
        DWORD r = WaitForSingleObject((HANDLE)s.handle, (DWORD)timeout_ms);
        return r == WAIT_OBJECT_0 ? 1 : 0;
    }
    fd_set r, w;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_ZERO(&w);
    if (s.flags & NM_INTEREST_READ)
        FD_SET((SOCKET)s.handle, &r);
    if (s.flags & NM_INTEREST_WRITE)
        FD_SET((SOCKET)s.handle, &w);
    return select(0, (s.flags & NM_INTEREST_READ) ? &r : NULL,
                  (s.flags & NM_INTEREST_WRITE) ? &w : NULL, NULL,
                  &tv) > 0
               ? 1
               : 0;
#else
    fd_set r, w;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_ZERO(&w);
    int fd = (int)s.handle;
    if (s.flags & NM_INTEREST_READ)
        FD_SET(fd, &r);
    if (s.flags & NM_INTEREST_WRITE)
        FD_SET(fd, &w);
    return select(fd + 1, (s.flags & NM_INTEREST_READ) ? &r : NULL,
                  (s.flags & NM_INTEREST_WRITE) ? &w : NULL, NULL,
                  &tv) > 0
               ? 1
               : 0;
#endif
}

/* One turn of nacre's event loop over the app's WHOLE declared wait set
 * (nm_chat_app_interest: the agent, an in-flight catalog fetch, an
 * in-flight balance fetch, the jobs): wait for any of them up to
 * wait_ms, dispatch every ready one, and tick when nothing was ready
 * (the timeout branch). Nothing is polled — a source the app declares
 * is the only thing that wakes it. */
static void harness_event_once(AppHarness *h, int wait_ms)
{
    /* The server's pass for this iteration: whatever the last step
     * sent is accepted and answered before the wait, so the app's
     * wait set never sleeps on a peer the pump has not serviced. */
    if (h->ts)
        nm_ts_pump(h->ts);
    NmSource set[TUI_IO_SOURCE_MAX];
    size_t n = nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX);
    int ready = 0;
    if (n > 0 && nm_source_wait_any(set, n, wait_ms) == 0) {
        /* The accept-before-send rule (CONTRIBUTING): the wait above
         * watched the app's fds, not the listener — take the
         * connection HERE, so the ready dispatch below sends onto a
         * live socket pair, never into the accept backlog (a send
         * nobody accepted is a platform race; it hung macOS CI once). */
        if (h->ts)
            nm_ts_pump(h->ts);
        for (size_t i = 0; i < n; i++) {
            if (set[i].handle < 0 || !set[i].flags)
                continue;
            /* A waitable HANDLE's event is AUTO-RESET: the wait that just
             * returned consumed it, so re-probing would report "not ready"
             * and lose the wakeup entirely (a background job would then
             * never be drained). nacre's own loop dispatches the slot the
             * wait named; this one does the same, and re-probes only a
             * socket, where select() is level-triggered and the re-probe
             * merely picks which of several sockets fired. */
            int handle_kind = 0;
#ifdef _WIN32
            handle_kind = (set[i].kind == NM_SRC_HANDLE);
#endif
            if (handle_kind || app_wait_ready(&set[i], 0)) {
                nm_chat_app_external_ready(h->app, set[i].handle,
                                           set[i].flags);
                ready = 1;
            }
        }
    }
    if (!ready)
        nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
}

/* Pump an in-flight credits fetch the way nacre's loop does: wait on the
 * app's declared source, dispatch the ready branch, tick on timeout.
 * Bounded by WALL CLOCK (a ready fd costs microseconds). */
static int harness_pump_credits(AppHarness *h, int budget_ms, NmProviderId id)
{
    long long t0 = wall_ms();
    while (nm_credits_fetch_in_flight(id)) {
        if (wall_ms() - t0 > (long long)budget_ms)
            return -1;
        int wait_ms = nm_chat_app_tick_ms(h->app);
        harness_event_once(h, wait_ms < 0 ? 50 : wait_ms);
    }
    return 0;
}

/* Drive a turn the way nacre's EVENT LOOP does: wait on the app's wait
 * target, run the app's ready branch when it fires, and the app's tick
 * when the wait times out.
 *
 * The plain harness_drive steps on EVERY iteration, and that HIDES a
 * stall: the tool phase has no deadline, so a step is the only thing
 * that can move it — and in the real loop a step comes from an fd
 * event or from a due deadline, never from the passage of time. A turn
 * that waits for a step nobody makes looks alive to harness_drive and
 * dead to the user.
 *
 * Bounded by WALL CLOCK (a ready fd costs microseconds, so an
 * iteration count would not bound the wait). */
static int harness_drive_events(AppHarness *h, int budget_ms)
{
    long long t0 = wall_ms();
    for (;;) {
        NmAgentState st = nm_chat_app_state(h->app);
        if (st == NM_AGENT_DONE || st == NM_AGENT_ERROR ||
            st == NM_AGENT_IDLE)
            return 0;
        if (wall_ms() - t0 > (long long)budget_ms)
            return -1;
        int wait_ms = nm_chat_app_tick_ms(h->app);
        harness_event_once(h, wait_ms < 0 ? 50 : wait_ms);
    }
}

/* One step + frame repaint (for mid-stream assertions). Steps until
 * the round's text collector has content (bounded) — the server's
 * accept+send races the poll, and readability alone can fire before
 * any payload bytes have landed. */
/* One step, plus the flush the event loop would do. No payload wait:
 * for tests that intentionally STALL (no SSE payload at all), where
 * harness_step_once would burn its whole budget waiting for a tail
 * that never comes (5 s of the watchdog's 10 s per binary). */
/* Drive a turn to its end on VIRTUAL time: tick at the app's reported
 * cadence, advancing the fake clock by that cadence — the timer-driven
 * sibling of harness_drive (which waits on real I/O). For a turn whose
 * progress comes from a DEADLINE (a connect walk's per-attempt budget,
 * the stream-inactivity timeout) this is exact and instant, and it is
 * the same drive nacre's loop performs: the tick IS the timer. Returns 0
 * when the turn ended, -1 when the tick budget ran out. */
static int harness_drive_virtual(AppHarness *h, int max_ticks)
{
    for (int i = 0; i < max_ticks; i++) {
        NmAgentState st = nm_chat_app_state(h->app);
        if (st == NM_AGENT_DONE || st == NM_AGENT_ERROR ||
            st == NM_AGENT_IDLE)
            return 0;
        int wait = nm_chat_app_tick_ms(h->app);
        if (wait < 0)
            wait = 5;
        nm_test_clock_advance_ms(wait);
        /* The peer rides the tick too: a round whose bytes arrive on
         * the (virtual) clock lands here, one pass per tick. */
        if (h->ts)
            nm_ts_pump(h->ts);
        nm_chat_app_tick(h->app);
        tui_runtime_flush(h->rt);
    }
    return -1;
}

/* One step, plus the flush the event loop would do. No payload wait:
 * for tests that intentionally STALL (no SSE payload at all), where
 * harness_step_once would burn its whole budget waiting for a tail
 * that never comes (5 s of the watchdog's 10 s per binary). */
static void harness_single_step(AppHarness *h)
{
    app_wait(h, 50);
    harness_step_ack(h);
    tui_runtime_flush(h->rt);
}

/* Step until the app's collector has tail bytes, then flush. Bounded
 * (100 × 50 ms select) — the payload-waiting sibling of
 * harness_single_step. */
/* Step until the app's collector has tail bytes, then flush. Bounded
 * (100 × 50 ms wait) — the payload-waiting sibling of
 * harness_single_step. */
static void harness_step_once(AppHarness *h)
{
    for (int i = 0; i < 100; i++) {
        if (app_source(h->app).handle < 0)
            break;
        app_wait(h, 50);
        harness_step_ack(h);
        if (nm_chat_app_tail_len(h->app) > 0)
            break;
    }
    tui_runtime_flush(h->rt);
}

/* ONE pump pass, then the app's own step. A paced round sends exactly
 * one protocol piece (the head, or one SSE event) per pass, so serving
 * a single pass here leaves the NEXT delta on the server. The busy
 * attach cases need that seam: their notice must land BETWEEN two
 * deltas, and harness_step_once's inner walk (app_wait AND step_ack
 * each pump) can serve two or more events before it returns on a
 * loaded runner — the answer's second delta then precedes the notice
 * and the ordering assertion fails on the harness, not the app. */
static void harness_serve_paced_once(AppHarness *h)
{
    if (h->ts)
        nm_ts_pump(h->ts);
    NmSource s = app_source(h->app);
    if (s.handle >= 0 && s.flags)
        app_wait_src(&s, 20); /* readability, WITHOUT another pump */
    nm_chat_app_step(h->app);
    tui_runtime_flush(h->rt);
}

/* Step until the agent reaches the async tool phase — what every "working on
 * it" assertion stands on — the way the run loop does: wait on the app's source
 * together with the server pump's, step, then the pump pass the step made
 * possible. One helper for the eight sites that used to carry their own copy
 * of this walk.
 *
 * A miss explains itself instead of naming a bare mismatch: the timeline of the
 * states watched (with the worker fd's presence per step), the slowest iteration
 * (starvation evidence), and whether the record carries a worker spawn failure —
 * the environmental mode that folds a whole round between two samples (a
 * pressured machine fails the fork with EAGAIN, the error result rides the next
 * request, and the round completes without RUNNING_TOOL ever being observable). */
#define TOOL_PHASE_FD_LIVE 1u /* the caller needs a live worker fd too */

static int tool_phase_up(AppHarness *h, unsigned flags)
{
    enum
    {
        HIST = 16
    };
    long long hist_ms[HIST];
    int hist_state[HIST], hist_fd[HIST];
    int nh = 0, spins = 0;
    long long worst = 0;

    long long t0 = wall_ms();
    /* Bounded BOTH ways (the suite's law for drive loops): the spin count caps
     * a starved walk, the wall deadline caps a patient one. */
    while (spins++ < 2000 && wall_ms() - t0 < 20000) {
        NmAgentState st = nm_chat_app_state(h->app);
        int fdok = app_fd(h->app) >= 0;
        if (st == NM_AGENT_RUNNING_TOOL && (!flags || fdok))
            return 1;
        if (!nh || hist_state[nh - 1] != (int)st || hist_fd[nh - 1] != fdok) {
            if (nh < HIST) { /* the EARLY shape is the story; the tail repeats */
                hist_ms[nh] = wall_ms() - t0;
                hist_state[nh] = (int)st;
                hist_fd[nh] = fdok;
                nh++;
            }
        }
        long long tw = wall_ms();
        app_wait(h, 10);
        harness_step_ack(h);
        tui_runtime_flush(h->rt);
        long long dt = wall_ms() - tw;
        if (dt > worst)
            worst = dt;
    }

    fprintf(stderr,
            "  [tool_phase_up] the tool phase was not observed after %d "
            "spins (%lld ms):\n",
            spins, wall_ms() - t0);
    for (int i = 0; i < nh; i++)
        fprintf(stderr, "      t=+%lldms state=%d fd_live=%d\n", hist_ms[i],
                hist_state[i], hist_fd[i]);
    fprintf(stderr, "      slowest iteration: %lld ms\n", worst);
    NmTranscript *t = rec(h);
    size_t n = nm_transcript_len(t);
    for (size_t i = 0; i < n; i++) {
        const char *txt = rec_txt(rec_at(t, i));
        if (strstr(txt, "tool worker:")) {
            fprintf(stderr,
                    "      the record names it — entry %zu carries a worker "
                    "spawn failure: \"%s\"\n",
                    i, txt);
            break;
        }
    }
    return 0;
}

/* The exact bytes nacre's span path paints for one styled span (the status
 * line and the prompt are both TuiStyle span sets, not app byte writers),
 * so a test derives the expected bytes from the same color role the app
 * declares — that is what makes the assertion about the ROLE, not a
 * literal. Caller frees. */
/* One SGR role prefix + text, as the 16-COLOR harness paints it. The
 * byte writers resolve a role through nm_sgr() for the terminal's tier,
 * so an assertion on bytes has to spell the tier it pinned:
 * harness_new is 16-color (a palette-index SGR), harness_new_rgb is
 * 24-bit. A small ring, so a call site needs no free — these are
 * assertions, not data. */
static const char *sgr16(NmSgrRole role, const char *text)
{
    static char ring[4][512];
    static int i;
    char *b = ring[i++ & 3];
    snprintf(b, sizeof(ring[0]), "%s%s", nm_sgr(role, NM_COLOR_16), text);
    return b;
}

/* Allocation failure in a test helper ends the run: nothing after it
 * means anything, and no call site has a use for the NULL. */
static void *must(void *p)
{
    if (!p) {
        fprintf(stderr, "  FATAL: out of memory\n");
        exit(1);
    }
    return p;
}

/* The frame the runtime would paint now. */
static const char *render_frame(AppHarness *h)
{
    return must((void *)tui_runtime_render(h->rt));
}

/* Forget the recorded rows, so the next assertion is about the next
 * render. A caller first checks row_log_ok(): a truncated log would turn
 * "no such row" into a silent pass. */
static NmRowLog *row_log_reset(void)
{
    nm_row_log_reset(&g_row_log);
    return &g_row_log;
}

/* Did the whole render fit? Checked before trusting a "not found": a
 * truncated log turns an absent row into a silent pass, so both the
 * whole-log cap and every row's run cap count. */
static int row_log_ok(void)
{
    if (g_row_log.overflow)
        return 0;
    for (size_t i = 0; i < g_row_log.n_rows; i++)
        if (g_row_log.row[i].overflow)
            return 0;
    return 1;
}

/* Is row `i` blank — no run carrying text? A blank row the RENDERER
 * declared (the separator a block ends with), as opposed to the record's
 * blank, which is the funnel's. */
static int row_log_blank(size_t i)
{
    if (i >= g_row_log.n_rows)
        return 0;
    const NmRowLogRow *r = &g_row_log.row[i];
    for (size_t k = 0; k < r->n_runs; k++)
        if (r->run[k].len > 0)
            return 0;
    return 1;
}

/* Blank rows strictly between two logged rows. */
static int row_log_blanks_between(int a, int b)
{
    int n = 0;
    for (int i = a + 1; i < b; i++)
        if (row_log_blank((size_t)i))
            n++;
    return n;
}

/* The harness's identity for a provider/model pair: the ONE spelling the
 * status row's right block and the startup banner share. */
#define IDENT(p, m) p " \xc2\xb7 " m

/* Does an SGR parameter list in [from, to) carry `param`? The SUBJECT is
 * the attribute, not its spelling: nacre's row-attr encoder composes a
 * leading reset (`ESC[0;2m` for dim) while its style renderer does not
 * (`ESC[2m`), and both mean "dim". Reading the parameter list is what
 * lets an assertion say "the reasoning row DIMS" without re-implementing
 * either encoder, and without the substring false-positive a bare ";2"
 * needle gives on every truecolor sequence. */
static int sgr_param_in(const char *from, const char *to, int param)
{
    for (const char *p = from; (p = strstr(p, "\033[")) != NULL && p < to;
         p += 2) {
        const char *q = p + 2;
        long v = 0;
        int have = 0;
        while (*q && *q != 'm') {
            if (*q == ';') {
                if (have && v == param)
                    return 1;
                v = 0;
                have = 0;
            } else if (*q >= '0' && *q <= '9') {
                v = v * 10 + (*q - '0');
                have = 1;
            } else {
                break; /* not a plain SGR */
            }
            q++;
        }
        if (*q == 'm' && have && v == param)
            return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Tests                                                            */
/* ---------------------------------------------------------------- */

static void test_submit_echoes_and_prints_answer(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello world\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hi there");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    const char *out = harness_read(h);
    /* The user's message lands in the transcript with the echo marker. */
    ASSERT_TRUE(strstr(out, "hi there") != NULL);
    /* The streamed answer lands in the transcript. */
    ASSERT_TRUE(strstr(out, "Hello world") != NULL);
    /* The answer is terminated as a whole line (line-buffered). */
    ASSERT_TRUE(strstr(out, "Hello world\r\n") != NULL);
    /* The request rode the configured model. */
    ASSERT_TRUE(strstr(greq(sc.ts), "\"model\":\"test-model\"") != NULL);
}

/* The "remove if too many" half: a body that ends in blank lines — here
 * an unterminated fence, whose trailing blanks nacre would otherwise
 * commit verbatim — still yields exactly ONE blank line, never a stack.
 * Defined after the raw responder helpers below. */
static void test_separator_collapses_trailing_blank_lines(void);

/* Reasoning then content: the separator follows each run — one blank
 * line between the (dim) reasoning and the answer, one after the
 * answer — and never doubles at the turn end. Defined after the raw
 * responder helpers below. */
static void test_separator_between_reasoning_and_answer(void);

static void test_delta_line_continuation_is_preserved(void)
{
    /* The regression test for the line-buffer protocol: two deltas
     * split across readable events must continue on ONE transcript
     * line — no forced newline, no interleaved spinner row. The
     * server's rendezvous lets the app see exactly one delta per step
     * (a handshake, not a guessed delay). */
    struct ServerScript sc;
    script_init(&sc, 0);
    sc.paced = 1;
    sc.n_rounds = 1;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"world\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "continue");
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* The interlock thread: the committed rows as bytes. The
     * continuation never landed on a fresh transcript line (the frame's
     * own bytes legitimately contain "Hello \r\n" as the tail-row
     * separator — the regression is the *transcript* split, which would
     * print "world" as the start of the next line). */
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "Hello world\r\n") != NULL);
    ASSERT_TRUE(strstr(out, "Hello \r\nworld") == NULL);
}

/* Regression: with an EMPTY tail (the whole "thinking" phase), the busy frame
 * must not begin with \r\n — that painted a phantom leading blank
 * row between the submitted prompt and the spinner, and nacre's
 * newline row counting then tracked one row more than the spinner
 * ever used. */
static void test_busy_frame_with_empty_tail_has_no_phantom_row(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    /* Stalling round: no SSE payload at all — the app sits in
     * STREAMING state with an empty tail ("thinking"). */
    sc.sse[0] = "";
    sc.stall_at_end = 1;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hello");
    /* One step: this round never sends a payload, so the payload-wait
     * pump would just spin out its budget. */
    harness_single_step(h);
    nm_chat_app_tick(h->app); /* advance the spinner (the run loop's tick) */
    tui_runtime_flush(h->rt);

    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_EQ(nm_chat_app_tail_len(h->app), 0u);

    /* The layer the view declares: the transcript's live rows (none) then
     * the composer's erase and the chrome. No LEADING row separator —
     * that was the phantom row. (The separator is ours: the view appends
     * "\r\n" only when the transcript painted a row.) */
    DynamicBuffer *layer = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(layer);
    TuiView v = app_view(h, layer);
    const char *declared = dynamic_buffer_data(layer);
    ASSERT_TRUE(strncmp(declared, "\r\n", 2) != 0);

    /* The busy frame carries the INPUT AREA: its status row (the
     * spinner's glyph in its own color, the context gauge with no usage
     * and no known limit yet, the effort, the separator rule filling the
     * row, and the right-aligned identity block) on one row, then the
     * accent prompt on the next — the input is always where the next
     * prompt is gathered (R1). What the turn is doing is the glyph's
     * STYLE, so there is no label beside it. */
    const TuiColor ansi10 = tui_color_ansi(10);
    const TuiColor gauge_c = nm_color_gauge(NM_COLOR_16);
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", ansi10)); /* ● */
    ASSERT_TRUE(status_has_in(h, "-/- ", gauge_c));
    ASSERT_TRUE(status_has(h, "\xe2\x9c\xa7- ")); /* ✧- */
    /* The spinner's piece IS the row's first — the busy row's first
     * paint, with no separator ahead of it. */
    ASSERT_EQ(status_index_exact(h, "\xe2\x97\x8f "), 0);
    /* No busy label anywhere in the paint: the glyph is the whole
     * activity readout. */
    ASSERT_TRUE(strstr(declared, "thinking") == NULL);
    /* The order: [glyph][gauge][effort][rule][identity] on the status
     * row — the gauge is the row's one fixed landmark (only the
     * constant-width glyph sits left of it), the rule fills the row out
     * to the terminal width, and the identity closes it. */
    int gauge_at = status_index(h, "-/- ");
    int effort_at = status_index(h, "\xe2\x9c\xa7- ");
    int rule_at = status_index(h, "\xe2\x94\x80");
    int ident_at = status_index(h, IDENT("ollama:local", "test-model"));
    ASSERT_TRUE(gauge_at > 0);
    ASSERT_TRUE(effort_at > gauge_at);
    ASSERT_TRUE(rule_at > effort_at);
    ASSERT_TRUE(ident_at > rule_at);
    /* The identity's own pad: it closes the row. */
    ASSERT_TRUE(status_has_exact(
        h, " " IDENT("ollama:local", "test-model")));
    ASSERT_TRUE(color_is(status_piece_fg(h, (size_t)ident_at),
                         nm_color_status_identity(NM_COLOR_16)));
    /* The row is exactly the terminal width and the identity's last
     * column is the row's last column: the right edge is flush. */
    ASSERT_EQ(status_cols(h), 80);
    /* The prompt opens the NEXT row — the status row is a separator, so
     * the prompt never shares it: the view's cursor is on the input's
     * first row (1-based), the chrome having taken row 1. */
    ASSERT_EQ(v.cursor.row, 2);
    dynamic_buffer_destroy(layer);
    /* And once the tail grows, the tail row is frame row 0 too —
     * the first tail row renders where the spinner was, and the
     * spinner moves below it (no blank row in between). */
    /* (covered structurally: tail row 0 emits "\r" + EL, spinner
     * separated by exactly one "\r\n" — see render_tail_rows) */

    harness_free(h);
    /* Teardown cancels the agent; the runtime free closes the socket
     * and releases the server's stall loop (its `sc` is on this
     * frame). Join so the thread never outlives it. */
}

/* The dot on a TRUECOLOR terminal: the glyph's color is the pulse's,
 * frame by frame — it starts at the trough (the terminal background,
 * so the dot fades out of the background) and reaches the peak (Dracula
 * Green) one cycle's midpoint later, at the 100 ms cadence. The tier
 * comes from the terminal profile's env-derived hint, which is what
 * harness_new_rgb pins. */
static void test_dot_pulses_on_a_truecolor_terminal(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalling round: the app sits in STREAMING */
    sc.stall_at_end = 1;
    ASSERT_TRUE(chat_server_start(&sc) != NULL);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", sc.port);
    AppHarness *h = harness_new_rgb("ollama:local", "test-model", base);

    harness_submit(h, "hello");
    harness_single_step(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Tick 0: the dot at the pulse's trough (the terminal background
     * the palette assumes — the dot is fading in from it). */
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    (void)render_frame(h); /* the view composes the row */
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_rgb(40, 42, 54)));

    /* Eight FRAMES on: the peak — the palette's Green #50FA7B on the
     * same held ●. A frame is one style period: the tick steps the
     * animation only when its own clock (the frame that was shown, not
     * the ask) says the period has elapsed. */
    for (int i = 0; i < 8; i++) {
        nm_test_clock_advance_ms(100);
        nm_chat_app_tick(h->app);
    }
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_rgb(80, 250, 123)));

    /* The cadence is the style's, and the agent's own deadline is the
     * only thing that may shorten it. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 100);
}

/* The handoff (the Enter -> repaint lag): the beat that submits paints
 * the EMPTIED composer and the thinking row, before a step and before a
 * tick. Starting a turn resolves the provider's host on the UI thread
 * (the transport's connect walk needs the address list before it can arm
 * a non-blocking connect), so on a slow name service the work between the
 * keypress and the turn's first frame is hundreds of milliseconds — and
 * what the user watched for that long was their own line, still sitting
 * in the composer. The paint must therefore happen before the send does
 * any work, not after.
 *
 * The turn's first tick then hands back the SAME frame the handoff
 * painted: declaring busy is a read of the animation, not an advance of
 * its phase, so the paint cannot steal the pulse's first beat. */
static void test_submit_paints_the_handoff_frame(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalling: the turn sits in the thinking phase */
    sc.stall_at_end = 1;
    ASSERT_TRUE(chat_server_start(&sc) != NULL);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", sc.port);
    AppHarness *h = harness_new_rgb("ollama:local", "test-model", base);

    harness_type(h, "hello");
    harness_enter(h); /* no step, no tick: the submit's own beat only */

    /* The send did start the turn (this is the beat that does it). */
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    (void)render_frame(h); /* the handoff's own paint */
    /* The composer is empty: the sent line left the live region — it is
     * in the transcript, echoed once by finish_inline. */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    /* The status row already says thinking, in the pulse's own first
     * frame: the trough the dot fades in from. */
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_rgb(40, 42, 54)));

    /* And the animation is where a turn's animation starts: the tick
     * that follows paints the same frame, because the handoff read it
     * rather than ticking it. */
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_rgb(40, 42, 54)));
}

/* The dot on a 16-COLOR terminal: no pulse — the bright ANSI16 green
 * holds — and the BLINK carries the animation. The dark phase declares
 * its two columns as spaces rather than dropping the segment, so the
 * row behind the glyph does not move: the same rule length, the same
 * identity, one column of content swapped. */
static void test_dot_blinks_and_holds_its_column_on_16_colors(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = "";
    sc.stall_at_end = 1;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hello");
    harness_single_step(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* The lit phase (tick 0): the dot, in the bright green. */
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_ansi(10)));
    int lit_cols = status_cols(h);

    /* Ten frames on: the dark phase — the glyph's two columns are spaces
     * in the same color, and the row's LAYOUT is the same (same left
     * chrome width, so the same rule). The tick steps the blink only at
     * the style's cadence. */
    for (int i = 0; i < 10; i++) {
        nm_test_clock_advance_ms(100);
        nm_chat_app_tick(h->app);
    }
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "  ", tui_color_ansi(10)));
    ASSERT_FALSE(status_has_exact(h, "\xe2\x97\x8f ")); /* the dot is dark */
    /* The row's own layout did not move: the same columns. */
    ASSERT_EQ(status_cols(h), lit_cols);

    /* The 16-color tier still ticks at the dot's cadence (the pulse and
     * the blink share the style's clock). */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 100);
}

/* The spinner stops the moment the round completes (DONE), and the
 * status row must go glyphless then — not hold the last animated glyph
 * until the next turn starts. The idle cadence (nm_chat_app_tick_ms) is
 * -1 once the turn ends, so the loop never ticks again to refresh the
 * cached frame; the DONE transition clears it (the invariant
 * compose_status reads: glyphless when nothing runs). */
static void test_spinner_clears_when_round_completes(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hi");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Tick the spinner once mid-stream: an animated glyph is now cached
     * in the frame (the very condition the bug leaves lingering). */
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_ansi(10))); /* ● */

    /* Drive the round to completion. harness_drive steps + flushes but
     * never ticks, so the only thing that can clear the cached glyph is
     * the DONE transition itself — exactly what the fix does. */
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);

    /* The status row is glyphless now: the gauge, the effort, the rule
     * and the identity stand without a spinner (the idle-row layout),
     * and the glyph that was animated above is gone. */
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa7- ",
                              nm_color_gauge(NM_COLOR_16)));
    ASSERT_FALSE(status_has_exact(h, "\xe2\x97\x8f "));
    /* ... in the declared order. */
    ASSERT_TRUE(status_index(h, "-/- ") < status_index(h, "\xe2\x9c\xa7- "));
    ASSERT_TRUE(status_index(h, "\xe2\x9c\xa7- ") <
                status_index(h, "\xe2\x94\x80"));
    ASSERT_TRUE(status_index(h, "\xe2\x94\x80") <
                status_index(h, IDENT("ollama:local", "test-model")));
}

/* The spinner's glyphs are one display cell each in nacre's width
 * table — the dot's ● and the star set's first · — because the status
 * row's layout and the cursor arithmetic rest on that, and a table
 * change (or a glyph swap for an East-Asian-Wide one) must be caught
 * here rather than as a drifting row. */
static void test_spinner_glyphs_are_one_cell(void)
{
    ASSERT_EQ(tui_utf8_display_width("\xe2\x97\x8f"), 1); /* ● U+25CF */
    ASSERT_EQ(tui_utf8_display_width("\xc2\xb7"), 1);     /* · U+00B7 */
}

static void test_streaming_frame_shows_tail_and_spinner(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    /* No [DONE] and a held connection: the stream stays open mid-turn,
     * so the app has live tail content on the frame. */
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"streaming tail "
        "without newline yet\"}}]}\n\n";
    sc.stall_at_end = 1;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    /* The startup preflight note (a keyed provider with no key) is a
     * committed unit from BEFORE the stream: baseline it. */
    unsigned committed0 =
        tui_transcript_commit_count(nm_chat_app_transcript(h->app));

    harness_submit(h, "go");
    harness_step_once(h);
    nm_chat_app_tick(h->app); /* advance the spinner (the run loop's tick) */
    tui_runtime_flush(h->rt);

    /* Mid-stream: state STREAMING, the tail is LIVE-REGION content
     * (the view's own layer) and the INPUT ROW is rendered too — the
     * submitted text is cleared, but the status line + prompt are
     * always there (R1). */
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    DynamicBuffer *layer = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(layer);
    TuiView v = app_view(h, layer);
    const char *declared = dynamic_buffer_data(layer);
    ASSERT_TRUE(strstr(declared, "streaming tail") != NULL);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_TRUE(tui_textinput_visible_rows(nm_chat_app_textinput(h->app)) >= 1);
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));
    /* A spinner glyph is in the row, painted in its own color: the
     * 16-color tier's bright green (this harness pins the tier). */
    ASSERT_TRUE(status_has_in_exact(h, "\xe2\x97\x8f ", tui_color_ansi(10)));
    /* The live region took rows and the input is below them: the
     * declared cursor sits past the tail's rows. */
    ASSERT_TRUE(v.cursor.row >= 2);
    dynamic_buffer_destroy(layer);

    /* The tail is live-region content: nothing has committed to the
     * transcript since the turn began. This is a real state assertion
     * (the transcript's own commit count), not a byte-scan proxy. */
    ASSERT_EQ(tui_transcript_commit_count(nm_chat_app_transcript(h->app)),
              committed0);
    /* The interlock thread: the tail never became a committed row. */
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "\r\nstreaming tail without newline yet\r\n") == NULL);

    harness_free(h);
    /* The app was cancelled by teardown: the runtime free tears the
     * socket down, which releases the server's stall loop. Join so
     * the thread never outlives this frame (its `sc` is on it). */
}

/* ---------------------------------------------------------------- */
/* Context gauge (P2): provider-reported usage in the status line    */
/* ---------------------------------------------------------------- */

/* The output marker (U+2193) is ONE CELL under every width model — that
 * is the whole reason it is a plain arrow and not a VS15 cluster like the
 * ⚡ rate beside it. Pin the measurement, because the row's column math
 * (the rule's fill, the identity's right edge) is built on it: a nacre
 * regression that widened the arrow would leave the gauge's bytes
 * unchanged and shift every cell after it.
 *
 * Measured against every model EXPLICITLY, never the ambient one: a
 * dev box and a CI runner resolve the ambient model differently, so the
 * zero-suffix call would be a coin flip (the same reason the ⚡ test names
 * its model). KITTY is in the set since nacre v0.11.5 installs it under
 * TERM=xterm-kitty; it differs from the others only for selector
 * clusters, and the marker here has no selector. */
static void test_output_marker_is_one_cell_under_every_model(void)
{
    ASSERT_EQ(
        tui_utf8_display_width_model("\xe2\x86\x93", TUI_WIDTH_MODEL_GRID), 1);
    ASSERT_EQ(
        tui_utf8_display_width_model("\xe2\x86\x93", TUI_WIDTH_MODEL_WCWIDTH),
        1);
    ASSERT_EQ(
        tui_utf8_display_width_model("\xe2\x86\x93", TUI_WIDTH_MODEL_UTS51), 1);
    ASSERT_EQ(
        tui_utf8_display_width_model("\xe2\x86\x93", TUI_WIDTH_MODEL_KITTY), 1);
    /* And the ⚡ cluster it sits beside is the contrast that makes the
     * point: two cells under the grid rule without its selector. */
    ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9a\xa1", TUI_WIDTH_MODEL_GRID),
              2);
    /* Reasoning effort markers: ✦ U+2726 and ✧ U+2727 are one cell under
     * every width model. */
    for (int m = TUI_WIDTH_MODEL_GRID; m <= TUI_WIDTH_MODEL_KITTY; m++) {
        ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9c\xa6", (TuiWidthModel)m),
                  1);
        ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9c\xa7", (TuiWidthModel)m),
                  1);
    }
}

/* The gauge family is ONE program over the component with different
 * data: an optional canned round, then what the status row's three
 * fields and `/context` say once it lands. A case is its rounds (raw SSE
 * scripts) plus its steps (a prompt and the fields the row must then
 * carry, in order); the runner builds a fresh pump and harness per case,
 * so a step that reports a rate is not reading a previous case's
 * accrual.
 *
 * The runner also pins what every row shares: the three fields are one
 * row (the row above the prompt's, so the chrome never wraps into the
 * input), and the ⚡ cluster measures one cell under the UTS #51 and
 * kitty rules — the marker is written for the former, and a terminal
 * drawing with the latter agrees, which is what makes the row's column
 * math (the rule's fill, the identity's right edge) hold on both. */
typedef struct
{
    const char *prompt;         /* submit this; NULL = no round */
    const char *counts;         /* `<used>/<limit> ` field (NULL: no read) */
    const char *out;            /* `↓<out> ` field, NULL when absent */
    const char *rate;           /* `⚡<pct> ` field, NULL when absent */
    int tier;                   /* 0 at rest, 1 Orange, 2 Red */
    const char *absent;         /* a status-row text that must be absent */
    const char *const *context; /* `/context` lines, in order */
    const char *context_absent; /* a line `/context` must NOT carry */
} GaugeStep;

typedef struct
{
    const char *provider, *model;
    int n_rounds; /* 0: no canned server (the idle state) */
    const char *const *sse;
    int truecolor;          /* the harness's tier (default: 16 colors) */
    int needs_64bit_long;   /* the row's numbers are past a 32-bit long */
    const GaugeStep *steps; /* terminated by an all-empty step */
} GaugeCase;

/* The tier's color, spelled once: the row's own rule is
 * nm_agent_context_tier (Comment at rest, Orange past ~85 % of a KNOWN
 * limit, Red past ~95 %) and it lives in the agent, so this only spells
 * what a row expects. */
static TuiColor gauge_tier_color(int tier, NmColorDepth depth)
{
    if (tier == 2)
        return nm_color_gauge_warn_hot(depth);
    if (tier == 1)
        return nm_color_gauge_warn(depth);
    return nm_color_gauge(depth);
}

static void gauge_run(const GaugeCase *c)
{
    /* The rows with wide counts: the row's buffers are sized for the
     * worst a `long` can print, and `long` is 32-BIT on Windows
     * (LLP64) — where the values below cannot be held at all (casting
     * them would be UB, not a smaller number), so the row is vacuous
     * there. Say so out loud: a vacuous PASS that says nothing is how a
     * platform difference hides. */
    if (c->needs_64bit_long && sizeof(long) < 8) {
        fprintf(stderr, "  (skip: a %zu-byte long cannot reach the "
                        "buffer's old bound)\n",
                sizeof(long));
        return;
    }

    /* The ⚡ cluster's one-cell measurements, the contrast the sibling
     * marker test makes from the other side — measured under the NAMED
     * rules, never the ambient one, or a dev box and a runner would
     * disagree. */
    ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9a\xa1\xef\xb8\x8e",
                                           TUI_WIDTH_MODEL_UTS51),
              1);
    ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9a\xa1",
                                           TUI_WIDTH_MODEL_UTS51),
              2);
    ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9a\xa1\xef\xb8\x8e",
                                           TUI_WIDTH_MODEL_KITTY),
              1);
    ASSERT_EQ(tui_utf8_display_width_model("\xe2\x9a\xa1",
                                           TUI_WIDTH_MODEL_KITTY),
              2);

    struct ServerScript sc;
    AppHarness *h;
    if (c->n_rounds > 0) {
        script_init(&sc, c->n_rounds);
        for (int i = 0; i < c->n_rounds; i++)
            sc.sse[i] = c->sse[i];
        ASSERT_TRUE(chat_server_start(&sc) != NULL);
        char base[64];
        snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", sc.port);
        h = c->truecolor ? harness_new_rgb(c->provider, c->model, base)
                         : harness_new(c->provider, c->model, base);
    } else {
        h = harness_new(c->provider, c->model, NULL);
    }

    for (const GaugeStep *s = c->steps; s->prompt || s->counts; s++) {
        if (s->prompt) {
            harness_submit(h, s->prompt);
            ASSERT_EQ(harness_drive(h, 500), 0);
            ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
            tui_runtime_flush(h->rt);
        }
        NmColorDepth depth = c->truecolor ? NM_COLOR_RGB : NM_COLOR_16;
        if (s->counts) {
            (void)render_frame(h);
            /* The gauge's three fields, in declaration order: the counts
             * and the rate carry the tier's colour, the output count its
             * own (the window is not its fact). */
            const TuiColor tier_c = gauge_tier_color(s->tier, depth);
            ASSERT_TRUE(status_has_in(h, s->counts, tier_c));
            int counts_at = status_index(h, s->counts);
            int at = counts_at;
            if (s->out && s->out[0]) {
                ASSERT_TRUE(status_has_in(h, s->out,
                                          nm_color_gauge_output(depth)));
                int out_at = status_index(h, s->out);
                ASSERT_TRUE(out_at > at);
                at = out_at;
            }
            if (s->rate && s->rate[0]) {
                ASSERT_TRUE(status_has_in(h, s->rate, tier_c));
                ASSERT_TRUE(status_index(h, s->rate) > at);
            }
            /* The fields are ONE row, and the composer's prompt opens the
             * row BELOW it: the declared cursor is past the chrome. */
            DynamicBuffer *b = dynamic_buffer_create(4096);
            ASSERT_NOT_NULL(b);
            TuiView v = app_view(h, b);
            ASSERT_TRUE(v.cursor.row >
                        tui_statusline_get_height(nm_chat_app_status(h->app)));
            if (s->absent)
                ASSERT_FALSE(status_has(h, s->absent));
            dynamic_buffer_destroy(b);
        }
        for (const char *const *line = s->context; line && *line; line++) {
            harness_submit(h, "/context");
            ASSERT_TRUE(rec_says(rec(h), *line));
        }
        if (s->context_absent) {
            harness_submit(h, "/context");
            ASSERT_FALSE(rec_says(rec(h), s->context_absent));
        }
    }
}

/* The canned rounds: one array per case, the provider-reported usage
 * shapes the gauge reads. */
static const char *const g_sse_usage[] = {
    /* OpenRouter rides usage on the finish_reason chunk or a standalone
     * choices:[] chunk; either way the agent keeps the LAST report. */
    "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":12400,"
    "\"completion_tokens\":5,\"total_tokens\":12405,"
    "\"prompt_tokens_details\":{\"cached_tokens\":8100}}}\n\n"
    "data: [DONE]\n\n",
};

static const char *const g_sse_rate[] = {
    /* No prompt_tokens_details: no read reported. */
    "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":8936,"
    "\"completion_tokens\":153,\"total_tokens\":9089}}\n\n"
    "data: [DONE]\n\n",
    "data: {\"choices\":[{\"delta\":{\"content\":\"b\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":11322,"
    "\"completion_tokens\":164,\"total_tokens\":11486,"
    "\"prompt_tokens_details\":{\"cached_tokens\":9088,"
    "\"cache_write_tokens\":2048}}}\n\n"
    "data: [DONE]\n\n",
    "data: {\"choices\":[{\"delta\":{\"content\":\"c\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10000,"
    "\"completion_tokens\":100,\"total_tokens\":10100,"
    "\"prompt_tokens_details\":{\"cached_tokens\":0}}}\n\n"
    "data: [DONE]\n\n",
};

static const char *const g_sse_output[] = {
    /* A read count, NO completion_tokens. */
    "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1000,"
    "\"prompt_tokens_details\":{\"cached_tokens\":500}}}\n\n"
    "data: [DONE]\n\n",
    /* Output reported, and it is 0. */
    "data: {\"choices\":[{\"delta\":{\"content\":\"b\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":2000,"
    "\"completion_tokens\":0,\"total_tokens\":2000}}\n\n"
    "data: [DONE]\n\n",
};

/* The worst case's two rounds: a 1-token prompt (the rate's denominator)
 * with a huge read and half the output, then the huge prompt the used
 * count shows and the other half of the output — the sum stays inside a
 * long. Every value is a power of two, which is what makes the JSON
 * numbers land on the long exactly (a decimal past 2^53 is not
 * representable as a double, so the parse would round it and the
 * expected string would be a guess). */
static const char *const g_sse_worst[] = {
    "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1,"
    "\"completion_tokens\":2305843009213693952,"
    "\"prompt_tokens_details\":{\"cached_tokens\":4611686018427387904}"
    "}}\n\n"
    "data: [DONE]\n\n",
    "data: {\"choices\":[{\"delta\":{\"content\":\"b\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":4611686018427387904,"
    "\"completion_tokens\":2305843009213693952}}\n\n"
    "data: [DONE]\n\n",
};

/* The marker's tier round: the same usage on either terminal tier. */
static const char *const g_sse_tier[] = {
    "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1000,"
    "\"completion_tokens\":5,\"total_tokens\":1005,"
    "\"prompt_tokens_details\":{\"cached_tokens\":500}}}\n\n"
    "data: [DONE]\n\n",
};

static const char *const g_sse_warn[] = {
    "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":115000,"
    "\"completion_tokens\":1,\"total_tokens\":115001}}\n\n"
    "data: [DONE]\n\n",
    "data: {\"choices\":[{\"delta\":{\"content\":\"b\"}}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":126000,"
    "\"completion_tokens\":1,\"total_tokens\":126001}}\n\n"
    "data: [DONE]\n\n",
};

/* `/context`'s spelled-out halves, one array per step that reads them. */
static const char *const g_ctx_unknown[] = {
    "context: limit unknown",
    "context: no usage reported by the provider yet",
    NULL,
};

static const char *const g_ctx_usage[] = {
    "context: limit 131,072 tokens (model openai/gpt-oss-120b)",
    "context: 12,400 / 131,072 tokens used (9.5%)",
    "context: 8,100 tokens cached (65.3% of the prompt)",
    "context: session 1 round, 12,400 input / 5 output tokens",
    "context: session cache read 8,100 tokens (65.3% of the 12,400 input)",
    NULL,
};

static const char *const g_ctx_rate_1[] = {
    "context: session 1 round, 8,936 input / 153 output tokens",
    "context: session cache: not reported",
    NULL,
};

static const char *const g_ctx_rate_3[] = {
    "context: session 3 rounds, 30,258 input / 417 output tokens",
    "context: session cache read 9,088 tokens (42.6% of the 21,322 input)",
    "context: session cache write 2,048 tokens",
    NULL,
};

static const char *const g_ctx_output_2[] = {
    "context: session 2 rounds, 3,000 input / 0 output tokens",
    NULL,
};

/* The cases. `openai/gpt-oss-120b` carries a window (131072) in
 * openrouter's static catalog, so the denominator is real catalog
 * metadata resolved at the point of use — not an estimate, and no push. */
static const GaugeCase gauge_cases[] = {
    /* The idle frame says "unknown" honestly: no usage reported yet, and
     * the catalog carries no window for this model. (First: a case with
     * no server must not pick up a previous case's pump.) */
    { .provider = "ollama:local",
      .model = "test-model",
      .steps =
          (const GaugeStep[]){ { .counts = "-/- ", .context = g_ctx_unknown },
                               { 0 } } },

    /* A usage-carrying round fills the gauge from the provider's numbers
     * — used from the wire, limit from the catalog, cached from the
     * prompt_tokens_details breakdown — and the ↓ and ⚡ markers each
     * carry their own field. No write count on this shape: the line is
     * absent rather than printed as zero. */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 1,
      .sse = g_sse_usage,
      .steps = (const GaugeStep[]){ { .prompt = "hi",
                                      .counts = "12.4k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "5 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "65.3% ",
                                      .context = g_ctx_usage,
                                      .context_absent = "session cache write" },
                                    { 0 } } },

    /* The ⚡ rate is CUMULATIVE over the session, not a per-round number:
     * round 1 reports no cache fact at all (the gauge shows the counts
     * alone, never a fabricated 0 %), then two read-reporting rounds move
     * the rate to the session's own read/base. A reported 0 counts as a
     * miss (its input in the base), so round 3's read is 9088 / 21322. */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 3,
      .sse = g_sse_rate,
      .steps = (const GaugeStep[]){ { .prompt = "one",
                                      .counts = "8.9k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "153 ",
                                      .absent = "\xe2\x9a\xa1\xef\xb8\x8e",
                                      .context = g_ctx_rate_1 },
                                    { .prompt = "two",
                                      .counts = "11.3k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "317 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "80.3% " },
                                    { .prompt = "three",
                                      .counts = "10k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "417 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "42.6% ",
                                      .context = g_ctx_rate_3 },
                                    { 0 } } },

    /* The ↓ field appears only once a round has REPORTED output — and a
     * reported 0 is a report, not an unknown, so it prints "↓0". The
     * cache rate rides the same rounds and is INDEPENDENT: round 1
     * reports a read but no output, so the ⚡ is there while the ↓ is
     * not, which is what makes them a pair of conditions rather than
     * one. */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 2,
      .sse = g_sse_output,
      .steps = (const GaugeStep[]){ { .prompt = "one",
                                      .counts = "1k/131k ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "50.0% ",
                                      .absent = "\xe2\x86\x93" },
                                    { .prompt = "two",
                                      .counts = "2k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "0 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "50.0% ",
                                      .context = g_ctx_output_2 },
                                    { 0 } } },

    /* The gauge's buffers hold the WORST its fields can print, not the
     * worst seen in practice: a field is written WHOLE or not at all, so
     * an undersized buffer DROPS the ⚡ cluster (a truncated one would be
     * worse — cut before the VS15 it is two cells wide). 74 bytes of
     * row is past the old 64-byte bound, and tier 2 is the colour of a
     * used count this far over the catalog's window (the tier's
     * arithmetic is a double, so it does not overflow where a long
     * multiply would). */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 2,
      .sse = g_sse_worst,
      .needs_64bit_long = 1,
      .steps = (const GaugeStep[]){ { .prompt = "one" },
                                    { .prompt = "two",
                                      .counts = "4611686018427.3M/131k ",
                                      .out = "\xe2\x86\x93"
                                             "4611686018427.3M ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "461168601842738790400.0% ",
                                      .tier = 2 },
                                    { 0 } } },

    /* The gauge's tier tracks how full the window is: Orange past ~85 %
     * (115k of 131072) of a KNOWN limit, Red past ~95 % (126k). The
     * window is the catalog's, so the tiers are exercised through the
     * real path, not a pushed fixture. */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 2,
      .sse = g_sse_warn,
      .steps = (const GaugeStep[]){ { .prompt = "one",
                                      .counts = "115k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "1 ",
                                      .tier = 1 },
                                    { .prompt = "two",
                                      .counts = "126k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "2 ",
                                      .tier = 2 },
                                    { 0 } } },

    /* The output marker's colour resolves in the TIER, and the two rows
     * below are the same canned round on both terminals. The tier
     * decision is the COLOUR the gauge fields are declared with: the
     * steps' ns (gauge_tier_color at the harness's depth) compare
     * field-wise against the piece's foreground, so a 16-color app
     * declaring an RGB colour fails here — no SGR spelling involved. */
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 1,
      .sse = g_sse_tier,
      .steps = (const GaugeStep[]){ { .prompt = "hi",
                                      .counts = "1k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "5 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "50.0% " },
                                    { 0 } } },
    { .provider = "openrouter",
      .model = "openai/gpt-oss-120b",
      .n_rounds = 1,
      .sse = g_sse_tier,
      .truecolor = 1,
      .steps = (const GaugeStep[]){ { .prompt = "hi",
                                      .counts = "1k/131k ",
                                      .out = "\xe2\x86\x93"
                                             "5 ",
                                      .rate = "\xe2\x9a\xa1\xef\xb8\x8e"
                                              "50.0% " },
                                    { 0 } } },
};

static void test_context_gauge(void)
{
    for (size_t i = 0; i < sizeof(gauge_cases) / sizeof(gauge_cases[0]); i++)
        gauge_run(&gauge_cases[i]);
}
/* A multi-row input keeps the status line on ONE row and aligns
 * continuation rows under the prompt's text column. The status chrome
 * (spinner + gauge + label) is status about the TURN, not per visual
 * row: it never repeats down a wrapped input, and since it is a row of
 * its own, the continuation column is the prompt's width alone. */
static void test_multiline_input_continuation_aligns_under_prompt(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_type(h, "hello");
    /* Shift+Enter inserts a newline (multiline input). */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    harness_type(h, "world");

    DynamicBuffer *b = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(b);
    TuiView v = app_view(h, b);
    dynamic_buffer_destroy(b);

    /* The status row is ONE row however many rows the input takes: it is
     * chrome about the TURN, not per visual row. */
    ASSERT_EQ(tui_statusline_get_height(nm_chat_app_status(h->app)), 1);
    /* The input's own declaration: two rows, the text with its newline,
     * and the cursor on the second. (Where the continuation row lands
     * and how it indents are nacre's textinput's.) */
    ASSERT_EQ(tui_textinput_visible_rows(nm_chat_app_textinput(h->app)), 2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "hello\nworld");
    /* The declared cursor is on the input's last row: chrome (1) plus the
     * input's second row (2), 1-based. */
    ASSERT_EQ(v.cursor.row, 3);
}

/* One long prompt row soft-wraps at the terminal width instead of being
 * clipped: the tail of the line is on a second row, indented under the
 * prompt's text column, and the input reports two visible rows (the
 * composer's transcript budget reads the same number). */
static void test_long_prompt_soft_wraps_at_the_terminal_width(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    /* 80 columns, prompt 2 columns: 78 bytes fill the first row. */
    char line[128];
    memset(line, 'x', 78);
    memcpy(line + 78, "MARK", 4);
    line[82] = '\0';
    harness_type(h, line);

    ASSERT_EQ(tui_textinput_visible_rows(nm_chat_app_textinput(h->app)), 2);

    /* The wrap is the textinput's layout, but the DECLARATION is ours:
     * the whole line is in the buffer, two rows are visible, and the
     * layer carries the tail — so the wrap point is not clipped. */
    DynamicBuffer *b = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(b);
    TuiView v = app_view(h, b);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), line);
    ASSERT_TRUE(strstr(dynamic_buffer_data(b), "MARK") != NULL);
    ASSERT_TRUE(v.cursor.row >= 2);
    dynamic_buffer_destroy(b);
}

/* A paste taller than the terminal is capped to the rows an inline frame
 * may paint (the screen minus the status row and the budget's slack), so
 * the input scrolls inside the prompt rather than pushing the frame off
 * the screen: the rows painted fit, and the painted text is the tail —
 * where the cursor is. */
static void test_tall_paste_is_capped_to_the_screen(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    tui_runtime_send(h->rt, tui_msg_window_size(40, 10));
    tui_runtime_flush(h->rt);

    char text[512];
    size_t n = 0;
    for (int i = 0; i < 20; i++)
        n += (size_t)snprintf(text + n, sizeof(text) - n, "line %02d\n", i);
    tui_runtime_send(h->rt, tui_msg_paste(text, n));
    tui_runtime_flush(h->rt);

    /* The cap is term_h - 2 (status row + slack), well under the 21 rows
     * the pasted text needs. */
    int rows = tui_textinput_visible_rows(nm_chat_app_textinput(h->app));
    ASSERT_EQ(rows, 8);

    /* The frame itself fits the screen: the declared rows are the status
     * row plus the input's visible rows (the transcript contributed
     * none), and the cursor lands inside the terminal's height. */
    DynamicBuffer *layer = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(layer);
    TuiView v = app_view(h, layer);
    ASSERT_TRUE(v.cursor.row <= 10);
    ASSERT_EQ(v.cursor.row,
              tui_statusline_get_height(nm_chat_app_status(h->app)) + rows);

    /* Scrolled to the cursor: the newest lines are painted, the first is
     * not (the INPUT's own rendered layer, not nacre's frame). */
    ASSERT_TRUE(strstr(dynamic_buffer_data(layer), "line 19") != NULL);
    ASSERT_TRUE(strstr(dynamic_buffer_data(layer), "line 00") == NULL);
    dynamic_buffer_destroy(layer);
}

/* `auto` follows the terminal's own answer. What is asserted is the
 * tier the app DECLARED — the push/pop bytes a declaration becomes are
 * the runtime's, pinned once in nacre's test_runtime (push ahead of the
 * content, pop at stop); a test here that grepped for them would be a
 * change detector on nacre's encoder, and would fail for the right
 * reason in the wrong suite. The reply rides the real decoder, so the
 * chain under test is wire -> profile -> policy -> declaration. */
static void test_kbd_auto_follows_the_terminal(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    /* Nothing declared before the terminal has answered: a terminal
     * sends the legacy encodings until we push. */
    ASSERT_EQ(kbd_declared(h), TUI_KBD_NONE);

    /* It speaks the protocol: the full tier (1 | 8 | 16). */
    harness_probe(h, TERM_REPLY_ALL);
    ASSERT_EQ(kbd_declared(h), KBD_FULL);
}

/* `kbd = off` is the escape hatch and it wins over the terminal's
 * answer: a terminal whose implementation misbehaves gets the legacy
 * encodings anyway. `kbd = on` is the other override — declare it
 * without waiting for an answer that a late-answering terminal never
 * gives. */
static void test_kbd_mode_overrides_the_probe(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_KBD, "off"), 0);

    /* `on` needs no answer at all: while the probe is still unresolved
     * (a late-answering terminal never gives one) the user's override
     * is declared anyway. */
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_KBD, "on"), 0);
    tui_runtime_flush(h->rt);
    ASSERT_EQ(kbd_declared(h), KBD_FULL);

    /* ...and off wins over a terminal that grants the protocol. */
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_KBD, "off"), 0);
    harness_probe(h, TERM_REPLY_ALL);
    ASSERT_EQ(kbd_declared(h), TUI_KBD_NONE);

    /* auto is the third answer: follow what the terminal said — which
     * by now it has. */
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_KBD, "auto"), 0);
    tui_runtime_flush(h->rt);
    ASSERT_EQ(kbd_declared(h), KBD_FULL);

    nm_config_free(cfg);
}

/* Under the full tier the terminal reports the modifier keys
 * THEMSELVES (flag 8), so a Shift press arrives as a key event with no
 * character of its own. The app's Enter gate is what makes Shift+Enter
 * a newline instead of a submit — that gate is nevermore's, and this is
 * its assertion; that `CSI 57441;2u` decodes to nothing (the PUA
 * codepoint that once typed an invisible character) is the parser's,
 * pinned in nacre's test_input_parser. */
static void test_shift_enter_is_a_newline_under_the_full_tier(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_ALL);
    ASSERT_EQ(kbd_declared(h), KBD_FULL);

    harness_type(h, "one");
    /* Shift+Enter: a newline at the cursor, not a submit. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    tui_runtime_flush(h->rt);
    harness_type(h, "two");
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "one\ntwo");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);

    /* A text key that carries its text (the terminal's associated
     * text) inserts what the key produced — the capital arrives once,
     * never preceded by its codepoint as a character of its own. */
    TuiMsg cap = tui_msg_key(TUI_KEY_NONE, 'A', TUI_MOD_SHIFT);
    cap.data.key.text[0] = 'A';
    cap.data.key.text_len = 1;
    tui_runtime_send(h->rt, cap);
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "one\ntwoA");
}

/* /config reports the terminal's ANSWER for `auto`: the store value
 * alone would not say whether the protocol is actually in use, which is
 * the one thing the row is for. */
static void test_config_reports_the_kbd_tier(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "kbd") != NULL);
    ASSERT_TRUE(strstr(out, "terminal: legacy encodings") != NULL);
    size_t seen = strlen(out);

    /* The terminal answers: the same row now reports the protocol. */
    harness_probe(h, TERM_REPLY_ALL);
    harness_submit(h, "/config");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "terminal: kitty protocol") != NULL);

    nm_config_free(cfg);
}

/* The status row always carries the reasoning effort, and its
 * provenance: a level set by /effort is the filled ✦ in the
 * identity's Foreground, an unset one — the catalog default the
 * request will run at, or `-` when neither names one — is the
 * hollow ✧ in the gauge's Comment. OpenRouter's static catalog
 * gives openai/gpt-oss-120b its effort vocab
 * (none|minimal|low|medium|high|xhigh|max) and its default (medium). */
static void test_status_row_carries_the_effort(void)
{
    AppHarness *h = harness_new("openrouter", "openai/gpt-oss-120b", NULL);
    NmAgent *agent = nm_chat_app_agent(h->app);
    ASSERT_NOT_NULL(agent);

    /* Unset: the segment is present, carrying the default, hollow
     * and muted — not the filled Foreground span a set level gets. */
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa7med ",
                              nm_color_gauge(NM_COLOR_16)));

    ASSERT_EQ(nm_agent_set_effort(agent, "high"), 1);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa6hi ",
                              nm_color_status_identity(NM_COLOR_16)));

    /* An unlisted level is refused: the value is unchanged. */
    ASSERT_EQ(nm_agent_set_effort(agent, "ultra"), 0); /* not listed here */
    ASSERT_STR_EQ(nm_agent_effort(agent), "high");     /* refused: unchanged */

    /* Clearing restores the default on the next frame. */
    ASSERT_EQ(nm_agent_set_effort(agent, NULL), 1);
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa7med ",
                              nm_color_gauge(NM_COLOR_16)));

    harness_free(h);

    /* A model with no levels and no default still carries the
     * segment, as `✧-`, hollow and muted like any unset effort. */
    h = harness_new("ollama:local", "test-model", NULL);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa7- ",
                              nm_color_gauge(NM_COLOR_16)));
}

/* /effort sets through the agent (validated against the current
 * model's catalog list), bare lists the levels and the row
 * spelling, and an unsupported model refuses. */
static void test_effort_command_sets_and_lists(void)
{
    AppHarness *h = harness_new("openrouter", "openai/gpt-oss-120b", NULL);
    NmAgent *agent = nm_chat_app_agent(h->app);
    ASSERT_NOT_NULL(agent);

    harness_submit(h, "/effort high");
    ASSERT_STR_EQ(nm_agent_effort(agent), "high");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "reasoning_effort = high") != NULL);
    size_t seen = strlen(out);

    harness_submit(h, "/effort");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "accepted: none|minimal|low|medium|high|xhigh|max") != NULL);
    /* The set level's row spelling, marked set. */
    ASSERT_TRUE(strstr(out + seen, "row: \xe2\x9c\xa6hi (set)") != NULL);
    /* The catalog's default for this row (reasoning.default_effort):
     * shown when nothing is sent, so the bare command names what
     * the request will do by default. */
    ASSERT_TRUE(strstr(out + seen, "(default: medium)") != NULL);
    seen = strlen(out);

    /* An unlisted level is refused with the accepted list. */
    harness_submit(h, "/effort ultra");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "invalid value") != NULL);
    ASSERT_STR_EQ(nm_agent_effort(agent), "high");
    seen = strlen(out);

    /* `off` clears. */
    harness_submit(h, "/effort off");
    ASSERT_TRUE(nm_agent_effort(agent) == NULL);
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "reasoning_effort = -") != NULL);
    seen = strlen(out);

    /* Bare after clearing: the same default, hollow and marked
     * default — visibly not the set spelling above. */
    harness_submit(h, "/effort");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "row: \xe2\x9c\xa7med (default)") != NULL);
}

/* A provider/model with no effort vocab refuses the knob with the
 * unsupported sentence — distinct from an invalid value. */
static void test_effort_command_refused_without_levels(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmAgent *agent = nm_chat_app_agent(h->app);
    ASSERT_NOT_NULL(agent);

    harness_submit(h, "/effort low");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "has no selectable") != NULL);
    ASSERT_TRUE(nm_agent_effort(agent) == NULL);
}

/* /config shows the effort row (this chat when set, unset when not)
 * and sets it through the same write path as /effort. */
static void test_config_shows_and_sets_the_effort(void)
{
    AppHarness *h = harness_new("openrouter", "openai/gpt-oss-120b", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);
    NmAgent *agent = nm_chat_app_agent(h->app);
    ASSERT_NOT_NULL(agent);

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "reasoning_effort") != NULL);
    size_t seen = strlen(out);

    harness_submit(h, "/config set reasoning_effort high");
    ASSERT_STR_EQ(nm_agent_effort(agent), "high");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "config: reasoning_effort = high") != NULL);
    seen = strlen(out);

    harness_submit(h, "/config");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out + seen, "this chat") != NULL);

    nm_config_free(cfg);
}

/* A bracketed paste lands in the input as TEXT: every line ending a
 * terminal sends for the same copied text (CR, CRLF, LF) is one
 * newline, and no part of the payload submits. A terminal without
 * bracketed paste delivers the same bytes as Enter presses — which is
 * exactly the submit this must not be. */
static void test_paste_lands_as_text_with_newlines(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_type(h, "before ");
    const char *payload = "one\rtwo\r\nthree\nfour";
    TuiMsg paste = tui_msg_paste(strdup(payload), strlen(payload));
    tui_runtime_send(h->rt, paste);
    tui_msg_free(&paste);

    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "before one\ntwo\nthree\nfour");
    /* Nothing submitted: the whole block is still the prompt. */
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
}

/* The output marker's colour ROLE: one colour, two spellings — the
 * spec's Cyan hex and, on a 16-color terminal, the palette index whose
 * rendering is that same colour under Dracula's own palette. Which
 * spelling a frame carries is the gauge table's business (its two
 * truecolor rows drive both tiers through the real path). */
static void test_output_marker_role_spellings(void)
{
    TuiColor rgb = nm_color_gauge_output(NM_COLOR_RGB);
    TuiColor ansi = nm_color_gauge_output(NM_COLOR_16);
    ASSERT_EQ(rgb.type, TUI_COLOR_RGB);
    ASSERT_EQ(rgb.v.rgb.r, NM_DRACULA_CYAN_R);
    ASSERT_EQ(rgb.v.rgb.g, NM_DRACULA_CYAN_G);
    ASSERT_EQ(rgb.v.rgb.b, NM_DRACULA_CYAN_B);
    ASSERT_EQ(ansi.type, TUI_COLOR_ANSI16);
    ASSERT_EQ(ansi.v.ansi, NM_DRACULA_ANSI_CYAN);
    ASSERT_EQ(NM_DRACULA_ANSI_CYAN, 6); /* AnsiCyan, the spec's slot */
}

/* The app's chrome carries NO background: it paints FOREGROUND roles
 * only, so the status row sits on the terminal's own canvas. That is
 * deliberate and is the one departure from the spec's UI Color Palette —
 * this project's terminals run pitch-black/transparent, and a painted
 * surface would put a visible rectangle under the chrome. Asserted on
 * the frame's actual bytes — the whole frame, not the row alone: a
 * background anywhere in the paint is the bug, and locating a row to
 * check would be reading nacre's framing for no gain — in both tiers,
 * because "no background" is exactly the kind of thing a future role
 * added with a style helper can quietly undo. */
static void test_status_row_paints_no_background(void)
{
    AppHarness *h16 = harness_new("ollama:local", "test-model", NULL);
    (void)render_frame(h16); /* the view composes the row */
    /* No piece asks for a background: the row is foreground over the
     * canvas. (nacre's encoding of "no background" is nacre's.) */
    for (size_t i = 0; i < status_pieces(h16); i++)
        ASSERT_TRUE(color_is(status_piece_bg(h16, i), tui_color_none()));
    /* And the row is still PAINTED: the gauge, the effort, the rule and
     * the identity, each in its declared role. */
    ASSERT_TRUE(status_has(h16, "-/- "));
    ASSERT_TRUE(status_has(h16, "\xe2\x9c\xa7- "));
    ASSERT_TRUE(status_has(h16, "\xe2\x94\x80"));
    ASSERT_TRUE(status_has_in(h16, IDENT("ollama:local", "test-model"),
                              nm_color_status_identity(NM_COLOR_16)));

    AppHarness *h32 = harness_new_rgb("ollama:local", "test-model", NULL);
    (void)render_frame(h32);
    for (size_t i = 0; i < status_pieces(h32); i++)
        ASSERT_TRUE(color_is(status_piece_bg(h32, i), tui_color_none()));
}

/* ---------------------------------------------------------------- */
/* Status row identity: the right-aligned `provider · model` block   */
/* ---------------------------------------------------------------- */

/* The identity block's model follows /model, and the row it lands in is
 * re-declared (nacre's change detection is on the declarations, so a new
 * model id is a new row). */
static void test_status_row_identity_follows_model(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, " " IDENT("ollama:local", "test-model"),
                              nm_color_status_identity(NM_COLOR_16)));

    /* The exact-set form: this test is about the IDENTITY ROW changing,
     * not about catalog membership. (And not a prefix of the old id,
     * which would make the "old identity is gone" check below vacuous.) */
    harness_submit(h, "/model ! other-model");
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "other-model");

    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, " " IDENT("ollama:local", "other-model"),
                              nm_color_status_identity(NM_COLOR_16)));
    /* The old identity is gone (the declarations changed, not just the
     * text inside one of them). */
    ASSERT_FALSE(status_has(h, IDENT("ollama:local", "test-model")));
}

/* A /provider switch re-resolves the model for the NEW provider: the
 * identity follows the provider, and a provider with no model memory
 * shows the honest "(no model)" rather than the previous provider's id
 * (the store is the per-provider model memory — see switch_provider). */
static void test_status_row_identity_follows_provider(void)
{
    pin_cfg_paths("statusrow-provider");
    AppHarness *h = harness_new("openrouter", "openai/gpt-oss-120b", NULL);
    NmConfig *cfg = cfg_for(h); /* an empty store: no model memory */

    harness_submit(h, "/provider ollama:local");
    ASSERT_STR_EQ(nm_chat_app_provider(h->app), "ollama:local");

    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, " " IDENT("ollama:local", "(no model)"),
                              nm_color_status_identity(NM_COLOR_16)));
    /* The previous provider's id is nowhere on the row. */
    ASSERT_FALSE(status_has(h, IDENT("openrouter", "openai/gpt-oss-120b")));

    nm_config_free(cfg);
}

/* A model that was never set reads as the ONE "(no model)" spelling —
 * the row never shows an empty identity. */
static void test_status_row_identity_no_model(void)
{
    AppHarness *h = harness_new("ollama:local", NULL, NULL);
    ASSERT_NULL(nm_chat_app_model(h->app));

    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, " " IDENT("ollama:local", "(no model)"),
                              nm_color_status_identity(NM_COLOR_16)));

    /* The label seam is the same spelling the notices use. */
    ASSERT_STR_EQ(nm_chat_app_model_label(h->app), "(no model)");
}

/* A narrow terminal: the row's chrome is never cut — the identity is
 * what gives, and it gives by being ELIDED (head kept, the cut marked)
 * rather than vanishing. WHERE nacre cuts and how many columns it keeps
 * are nacre's arithmetic (tests/test_statusline.c owns elision); what
 * this pins is compose_status's declaration order — the gauge is FIXED,
 * the identity is the row's only shrinkable segment. */
static void test_status_row_identity_elides_on_narrow_terminal(void)
{
    /* A long, catalog-unknown id: the identity is 57 columns and the left
     * chrome 4 (the gauge reads "-/- ", no known window). */
    AppHarness *h = harness_new(
        "openrouter", "vendor/very-long-model-identifier-abcdefghij", NULL);
    tui_runtime_send(h->rt, tui_msg_window_size(46, 24));
    tui_runtime_flush(h->rt);

    (void)render_frame(h);
    /* The gauge is declared FIXED (priority 0) and the identity is the
     * row's only shrinkable segment — compose_status' declaration order,
     * not nacre's cut arithmetic. */
    const TuiSegment *gauge = status_seg_find(h, "-/- ");
    const TuiSegment *rule = status_seg_find(h, "\xe2\x94\x80");
    const TuiSegment *ident = status_seg_find(h, "openrouter");
    ASSERT_NOT_NULL(gauge);
    ASSERT_NOT_NULL(rule);
    ASSERT_NOT_NULL(ident);
    ASSERT_EQ(gauge->priority, 0); /* the chrome: never shrunk */
    ASSERT_EQ(rule->priority, 1);  /* the fill gives first */
    ASSERT_EQ(ident->priority, 2); /* the identity gives last, never whole */
    ASSERT_EQ(ident->min_cols, 1);
    /* ... and the outcome the user sees: the identity is shortened with
     * the cut marked, so the row still says whose budget this is. */
    ASSERT_TRUE(status_has(h, "openrouter"));
    ASSERT_TRUE(status_has(h, "\xe2\x80\xa6"));
    /* The rule survives (at least one column). */
    ASSERT_TRUE(status_has(h, "\xe2\x94\x80"));
}

/* Narrower still: the identity gives everything and is dropped whole,
 * leaving [chrome][rule] — compose_status declares the gauge, the effort
 * and the (at least one column) rule FIXED, so the identity is the only
 * segment left to go. Dropping a segment whole, pad included, is nacre's
 * (test_drop_takes_its_pad); that it IS the identity is ours. */
static void test_status_row_identity_dropped_when_short(void)
{
    AppHarness *h = harness_new(
        "openrouter", "vendor/very-long-model-identifier-abcdefghij", NULL);
    /* 7 columns: the 4-column gauge and the 3-column effort, with no
     * room left for a rule or the identity's own one-column floor
     * plus its pad. */
    tui_runtime_send(h->rt, tui_msg_window_size(7, 24));
    tui_runtime_flush(h->rt);

    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "openrouter"));
    ASSERT_FALSE(status_has(h, "vendor/"));
    /* No identity text at all — not even the elided head or the pad.
     * The chrome is whole: the gauge and the effort are still declared. */
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));
    ASSERT_TRUE(status_has_in(h, "\xe2\x9c\xa7- ", nm_color_gauge(NM_COLOR_16)));
}

/* The credit cluster's per-provider DATA: the same gesture (one provider
 * whose store carries these brackets, then read the row's right-hand
 * cells) with the vocabulary each provider reports in. A row states what
 * the wire filled in and the cells that must follow, in order, each with
 * the colour it carries. */
typedef struct
{
    const char *provider, *model;
    NmProviderId id;
    NmCreditBracket br[2];
    int n_br;
    const char *cell[2]; /* the expected cells, in order */
    int hot[2];          /* 1: that cell carries the hot colour */
    int n_cells;
    int gauge; /* the row also carries the at-rest gauge */
} CreditLadderCase;

static void credit_ladder_run(const CreditLadderCase *c)
{
    nm_credits_reset();
    AppHarness *h = harness_new(c->provider, c->model, NULL);
    NmCredits *cr = nm_credits_get(c->id);
    for (int i = 0; i < c->n_br; i++)
        cr->brackets[i] = c->br[i];
    tui_runtime_flush(h->rt);

    (void)render_frame(h);
    TuiColor base = nm_color_credit(NM_COLOR_16);
    TuiColor hot = nm_color_gauge_warn_hot(NM_COLOR_16);
    const TuiColor colors[2] = { c->hot[0] ? hot : base,
                                 c->hot[1] ? hot : base };
    ASSERT_TRUE(status_has_in_order(h, colors, c->cell, (size_t)c->n_cells));
    if (c->gauge)
        ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));
    if (c->n_cells == 0)
        ASSERT_FALSE(status_has(h, "$")); /* no cluster at all */
}

static const CreditLadderCase credit_ladder_cases[] = {
    /* Ollama Cloud: a purse with a ceiling — dollars in, dollars out. */
    { .provider = "ollama:cloud",
      .model = "kimi-k3",
      .id = NM_PROVIDER_OLLAMA,
      .br = { { .unit = NM_CREDIT_USD,
                .window = NM_CREDIT_PURSE,
                .state = NM_CREDIT_KNOWN,
                .value = 13.23,
                .limit = 60.0 } },
      .n_br = 1,
      .cell = { "$13.23/$60 " },
      .n_cells = 1 },

    /* OpenRouter: a purse with no ceiling — the figure alone. */
    { .provider = "openrouter",
      .model = "qwen3-coder",
      .id = NM_PROVIDER_OPENROUTER,
      .br = { { .unit = NM_CREDIT_USD,
                .window = NM_CREDIT_PURSE,
                .state = NM_CREDIT_KNOWN,
                .value = 7.71,
                .limit = -1 } },
      .n_br = 1,
      .cell = { "$7.71 " },
      .n_cells = 1 },

    /* OpenCode Go: two PERCENT windows, each tagged with the window it
     * measures. */
    { .provider = "opencode:go",
      .model = "deepseek",
      .id = NM_PROVIDER_OPENCODE,
      .br = { { .unit = NM_CREDIT_PERCENT,
                .window = NM_CREDIT_ROLLING_5H,
                .state = NM_CREDIT_KNOWN,
                .value = 100.0,
                .limit = 100.0 },
              { .unit = NM_CREDIT_PERCENT,
                .window = NM_CREDIT_WEEK,
                .state = NM_CREDIT_KNOWN,
                .value = 74.0,
                .limit = 100.0 } },
      .n_br = 2,
      .cell = { "100%\xc2\xb7"
                "5h ",
                "74%\xc2\xb7"
                "w " },
      .n_cells = 2 },

    /* OpenCode Zen: an exhausted window is a hot-coloured "cr!" — the
     * row's one cell that is not a number. The vocabulary is the
     * provider's own (opencode_zen_init_brackets: a zen purse with no
     * balance API), and a refusal proves it with no figure at all. */
    { .provider = "opencode:zen",
      .model = "deepseek",
      .id = NM_PROVIDER_OPENCODE_ZEN,
      .br = { { .unit = NM_CREDIT_ZEN,
                .window = NM_CREDIT_PURSE,
                .kind = NM_CREDIT_LEFT,
                .state = NM_CREDIT_EXHAUSTED,
                .limit = -1,
                .percent_used = -1 } },
      .n_br = 1,
      .cell = { "cr! " },
      .hot = { 1 },
      .n_cells = 1 },

    /* Ollama Local: unmetered, so no credit cluster at all — the row is
     * its gauge and the rule. */
    { .provider = "ollama:local",
      .model = "qwen3",
      .id = NM_PROVIDER_OLLAMA,
      .n_br = 0,
      .n_cells = 0,
      .gauge = 1 },
};

static void test_status_row_credit_ladders(void)
{
    for (size_t i = 0;
         i < sizeof(credit_ladder_cases) / sizeof(credit_ladder_cases[0]);
         i++)
        credit_ladder_run(&credit_ladder_cases[i]);
}

/* The row narrows CELL BY CELL, in the rank's order: the middle window
 * goes first and the budget (the paid period) is the last datum to leave
 * — which is the whole reason the rank exists. A cell is all-or-nothing:
 * it is never half-elided into "74%·…". */
static void test_status_row_credit_cells_shrink_in_rank_order(void)
{
    nm_credits_reset();
    AppHarness *h = harness_new("opencode:go", "vendor/some-model-identifier",
                                NULL);

    NmCredits *cr = nm_credits_get(NM_PROVIDER_OPENCODE);
    const NmCreditWindow win[3] = { NM_CREDIT_ROLLING_5H, NM_CREDIT_WEEK,
                                    NM_CREDIT_PERIOD };
    const double left[3] = { 100.0, 74.0, 37.0 };
    for (int i = 0; i < 3; i++) {
        cr->brackets[i].unit = NM_CREDIT_PERCENT;
        cr->brackets[i].window = win[i];
        cr->brackets[i].kind = NM_CREDIT_LEFT;
        cr->brackets[i].state = NM_CREDIT_KNOWN;
        cr->brackets[i].value = left[i];
        cr->brackets[i].limit = 100.0;
    }

    static const int widths[] = { 80, 60, 40, 23, 17, 13 };
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        tui_runtime_send(h->rt, tui_msg_window_size(widths[w], 24));
        tui_runtime_flush(h->rt);
        (void)render_frame(h);

        int has_5h = status_has(h, "5h");
        int has_w = status_has(h, "74%\xc2\xb7"
                                  "w");
        int has_mo = status_has(h, "37%\xc2\xb7"
                                   "mo");
        switch (widths[w]) {
        case 80:
        case 60:
        case 40:
            /* Roomy: the identity elides, never a cell. */
            ASSERT_TRUE(has_5h && has_w && has_mo);
            break;
        case 23:
            /* The MIDDLE window is what goes first. */
            ASSERT_TRUE(!has_5h && has_w && has_mo);
            break;
        case 17:
            /* Then the gate; the budget is the last datum standing. */
            ASSERT_TRUE(!has_5h && !has_w && has_mo);
            break;
        default:
            /* Nothing fits: the cluster is absent, not a stub. */
            ASSERT_TRUE(!has_5h && !has_w && !has_mo);
            break;
        }
    }
}

/* Sizing and Nacre shrink order: credit cluster is priority 1, min_cols 0
 * so it drops whole when the row narrows, before identity drops completely. */
static void test_status_row_credit_nacre_shrink_order(void)
{
    nm_credits_reset();
    AppHarness *h = harness_new("openrouter", "vendor/some-model-identifier", NULL);

    NmCredits *cr = nm_credits_get(NM_PROVIDER_OPENROUTER);
    cr->brackets[0].unit = NM_CREDIT_USD;
    cr->brackets[0].window = NM_CREDIT_PURSE;
    cr->brackets[0].state = NM_CREDIT_KNOWN;
    cr->brackets[0].value = 0.0;
    cr->brackets[0].limit = -1;

    cr->brackets[1].unit = NM_CREDIT_REQUESTS;
    cr->brackets[1].window = NM_CREDIT_DAY;
    cr->brackets[1].state = NM_CREDIT_KNOWN;
    cr->brackets[1].value = 100000;
    cr->brackets[1].limit = 100000;

    /* 80 columns: full row with credit cluster */
    tui_runtime_send(h->rt, tui_msg_window_size(80, 24));
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    TuiColor base = nm_color_credit(NM_COLOR_16);
    const TuiColor two_base[2] = { base, base };
    const char *or_texts[2] = { "$0 ", "100k\xc2\xb7"
                                       "d " };
    ASSERT_TRUE(status_has_in_order(h, two_base, or_texts, 2));
    /* The cluster is declared as cells; each is FIXED (priority 0) — the
     * cluster admits what fits and nacre never half-elides a cell. */
    const TuiSegment *cell0 = status_seg_find(h, "$0 ");
    ASSERT_NOT_NULL(cell0);
    ASSERT_EQ(cell0->priority, 0);

    /* Narrow down to 6 columns:
     * Gauge takes 4 cols ("-/- ").
     * Rule takes 1 col.
     * Identity drops.
     * Credit cluster (priority 1, min_cols 0) drops whole! */
    tui_runtime_send(h->rt, tui_msg_window_size(6, 24));
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    /* Credit cluster was dropped whole */
    ASSERT_FALSE(status_has(h, "$0"));
    /* Gauge is still present */
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));
}

static void test_credits_command_output(void)
{
    nm_credits_reset();
    AppHarness *h = harness_new("openrouter", "qwen3-coder", NULL);

    NmCredits *cr = nm_credits_get(NM_PROVIDER_OPENROUTER);
    /* An endpoint fetch landed 2m ago: the age line and the freshness
     * gate (`fetched_at`) are BOTH about that landing, so the command
     * prints the figure and does not go to the wire. */
    long landed = (long)nm_monotonic_seconds() - 120;
    cr->observed_at = landed;
    cr->fetched_at = landed;
    cr->brackets[0].state = NM_CREDIT_KNOWN;
    cr->brackets[0].value = 7.71;
    snprintf(cr->brackets[0].label, sizeof(cr->brackets[0].label),
             "account purse (265.00 credits - 257.29 used)");
    snprintf(cr->brackets[0].origin_desc, sizeof(cr->brackets[0].origin_desc),
             "GET /api/v1/credits");

    harness_submit(h, "/credits");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "credits: openrouter (as of 2m ago)") != NULL);
    ASSERT_TRUE(strstr(out, "$7.71") != NULL);
    ASSERT_TRUE(strstr(out, "account purse") != NULL);
    ASSERT_TRUE(strstr(out, "GET /api/v1/credits") != NULL);
}

/* ---------------------------------------------------------------- */
/* Routing pump: one repeating round, answered BY PATH — so a test  */
/* can script a provider's credit endpoints and its chat stream on  */
/* the SAME fixture (the worker thread's dispatch, inline in the     */
/* drive's pump).                                                     */
/* ---------------------------------------------------------------- */

/* The router's state. One test at a time owns it (the suite runs
 * single-threaded, one test at a time). */
static struct
{
    /* The purse the NEXT `GET /api/v1/credits` reports (total_credits;
     * total_usage is always 0). The test MOVES it between turns, so a
     * second fetch is only observable if it actually happened. */
    double purse;
    /* Answer the balance GET with 404: the fixture's "the endpoint is
     * not there today", for the refresh's failure paths. */
    int fail_credits;
    /* Answer the FIRST chat POST with a run_command tool call (a slow
     * child), so a turn spans a RUNNING_TOOL window the test can tick in. */
    int tool_first;
    int n_credits; /* GET /api/v1/credits served */
    int n_key;     /* GET /api/v1/key served */
    int n_chat;    /* chat completions served */
    /* The reply the last hook armed. The round borrows it until it is
     * written; the next hook (or the stop) is the first moment the
     * pump can no longer be holding it — a new request only completes
     * after an accept reset the slot's pending bytes. */
    char *built;
} g_credit;

/* The balance/key JSON: a computed Content-Length (the client must
 * read the body to its last byte — the canned server's house rule). */
static void credit_json(const char *body)
{
    free(g_credit.built);
    g_credit.built = NULL;
    size_t n = strlen(body) + 192;
    g_credit.built = malloc(n);
    if (g_credit.built)
        snprintf(g_credit.built, n,
                 "HTTP/1.1 200 OK\r\n"
                 "Connection: close\r\n"
                 "Content-Type: application/json\r\n"
                 "Content-Length: %zu\r\n\r\n%s",
                 strlen(body), body);
}

static void credit_route(NmTsServer *s, int round, const char *req,
                         size_t len)
{
    (void)round;
    (void)len;
    if (strstr(req, "GET /api/v1/credits")) {
        g_credit.n_credits++;
        if (g_credit.fail_credits) {
            free(g_credit.built);
            g_credit.built = strdup("HTTP/1.1 404 Not Found\r\n"
                                    "Connection: close\r\n"
                                    "Content-Length: 0\r\n\r\n");
        } else {
            char body[128];
            snprintf(body, sizeof(body),
                     "{\"data\":{\"total_credits\":%.2f,"
                     "\"total_usage\":0}}",
                     g_credit.purse);
            credit_json(body);
        }
    } else if (strstr(req, "GET /api/v1/key")) {
        g_credit.n_key++;
        credit_json("{\"data\":{}}");
    } else {
        int first = g_credit.n_chat++ == 0;
        free(g_credit.built);
        g_credit.built =
            nm_ts_sse_chunked((first && g_credit.tool_first)
                                  ? "data: {\"choices\":[{\"delta\":{"
                                    "\"tool_calls\":[{"
                                    "\"index\":0,\"id\":\"call_c\","
                                    "\"type\":\"function\","
                                    "\"function\":{\"name\":"
                                    "\"run_command\",\"arguments\":"
                                    "\"{\\\"command\\\":\\\"sleep 0.5\\\"}"
                                    "\"}}]}}]}\n\n"
                                    "data: [DONE]\n\n"
                                  : "data: {\"choices\":[{\"delta\":{"
                                    "\"content\":\"ok\"}}]}\n\n"
                                    "data: [DONE]\n\n",
                              0);
    }
    nm_ts_reply_override(s, g_credit.built);
}

/* Bind the router and make it the harness's peer; the caller resets
 * g_credit first (memset + the purse/flags it wants). */
static NmTsServer *credit_route_start(void)
{
    static const NmTsRound r = {
        .on_request = credit_route,
        .close_after_reply = 1,
    };
    return pump_start(&r, 1);
}

/* Stop the router and free the last armed reply. */
static void credit_route_stop(NmTsServer *ts)
{
    pump_stop(ts);
    free(g_credit.built);
    g_credit.built = NULL;
}

/* Regression (the purse froze at the startup fetch): the background
 * refresh TTL used to gate on the credits store's `observed_at`, which
 * EVERY 200 round restamped — the round's in-band fold stamped it
 * unconditionally, whether or not the round had reported a balance. A
 * provider whose round body carries no balance (openrouter,
 * ollama:cloud, opencode:go) therefore looked freshly observed after
 * every turn: the gate stayed shut for the whole session and the status
 * row kept the launch figure. The fold now stamps only when it folded
 * something, and the gate reads `fetched_at` (the last out-of-band
 * fetch's landing) — so a turn after the TTL really refetches and the
 * bar follows the wire. */
static void test_credits_status_refreshes_after_ttl(void)
{
    memset(&g_credit, 0, sizeof(g_credit));
    g_credit.purse = 7.71; /* the purse the launch fetch lands */
    NmTsServer *ts = credit_route_start();
    ASSERT_NOT_NULL(ts);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", nm_ts_port(ts));
    AppHarness *h = harness_new("openrouter", "test-model", base);
    /* Opt out of the harness's startup stamp: this test is ABOUT the
     * refresh, so the store starts "never fetched" and the first turn's
     * end must fetch on its own. */
    nm_credits_reset();

    /* Turn 1: the store has never been fetched (fetched_at == 0), so
     * the turn's end starts the fetch — the "initial setup" figure. */
    harness_submit(h, "one");
    ASSERT_EQ(harness_drive_events(h, 5000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    /* The loop can only pump what the app DECLARES: the credits socket
     * is in the wait set. */
    ASSERT_TRUE(interest_has(
        h->app, nm_credits_fetch_source(NM_PROVIDER_OPENROUTER).handle));
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);
    ASSERT_EQ(g_credit.n_credits, 1);
    ASSERT_EQ(g_credit.n_key, 1); /* openrouter's two-step chain ran */

    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "$7.71 "));

    /* Ten minutes later — well past the 300000 ms default — a second
     * turn completes. Its round folds nothing but still carries a 200,
     * and the wire's purse has moved. */
    nm_test_clock_advance_ms(600 * 1000);
    g_credit.purse = 5.00;
    harness_submit(h, "two");
    ASSERT_EQ(harness_drive_events(h, 5000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);

    /* A SECOND fetch landed, and the status row is the new figure. */
    ASSERT_EQ(g_credit.n_credits, 2);
    ASSERT_EQ(g_credit.n_key, 2);
    ASSERT_EQ(g_credit.n_chat, 2); /* one POST per turn, nothing else routed */
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "$5 "));
    ASSERT_FALSE(status_has(h, "$7.71 "));
    credit_route_stop(ts);
}

#ifndef _WIN32
/* The mid-turn half of the refresh (the purse froze across a long agent
 * turn): the tick used to START a balance fetch only while idle, and
 * the post-turn gate only fired once the whole turn ended — so a turn
 * of many tool rounds showed its first round's purse throughout. A
 * deadline that falls inside a RUNNING_TOOL window now starts the
 * fetch there, and the figure lands while the turn is still running. */
static void test_credits_refresh_starts_mid_turn(void)
{
    test_unsetenv("NM_NO_UNBIDDEN_FETCH");

    memset(&g_credit, 0, sizeof(g_credit));
    g_credit.purse = 7.71;
    g_credit.tool_first = 1;
    NmTsServer *ts = credit_route_start();
    ASSERT_NOT_NULL(ts);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", nm_ts_port(ts));
    AppHarness *h = harness_new("openrouter", "test-model", base);

    harness_submit(h, "run it");
    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    ASSERT_FALSE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));

    /* The deadline falls while the child runs (the store reads "never
     * fetched" — due now; the clock itself must not jump, it would
     * also expire the tool's own deadline) and the wire's purse moved. */
    nm_credits_reset();
    g_credit.purse = 5.00;
    nm_chat_app_tick(h->app);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_RUNNING_TOOL);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    /* The fetch's socket is in the app's declared wait set NEXT TO the
     * running tool's: the loop is woken by it, not by a poll. */
    {
        NmSource set[TUI_IO_SOURCE_MAX];
        size_t n = nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX);
        intptr_t want = nm_credits_fetch_source(NM_PROVIDER_OPENROUTER).handle;
        int found = 0;
        for (size_t i = 0; i < n; i++)
            found |= set[i].handle == want;
        ASSERT_TRUE(want >= 0 && found);
    }

    ASSERT_EQ(harness_drive_events(h, 5000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);
    ASSERT_EQ(g_credit.n_credits, 1); /* the mid-turn fetch; the gate saw it fresh */
    ASSERT_EQ(g_credit.n_chat, 2);
    credit_route_stop(ts);
}
#endif

/* The idle half of the refresh: the TTL is not only a turn-end gate but
 * the app's own idle cadence, so the purse follows the wire while
 * nobody types. (Both idle tests lift the suite's NM_NO_UNBIDDEN_FETCH
 * pin — the idle refresh is exactly the unbidden traffic that knob
 * refuses, gated like the startup warm — and are registered LAST so no
 * later test can read the lifted value.) */
static void test_credits_idle_refresh_updates_the_bar_while_idle(void)
{
    test_unsetenv("NM_NO_UNBIDDEN_FETCH");

    memset(&g_credit, 0, sizeof(g_credit));
    g_credit.purse = 7.71; /* what a launch fetch would have landed */
    NmTsServer *ts = credit_route_start();
    ASSERT_NOT_NULL(ts);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", nm_ts_port(ts));
    AppHarness *h = harness_new("openrouter", "test-model", base);

    /* The harness stamped the store "fetched at launch", so the refresh
     * is a full TTL away — and that deadline is the app's whole idle
     * cadence. The frozen clock makes it exact. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 300000);

    /* Nobody types. Ten minutes pass, and the wire's purse moves. */
    nm_test_clock_advance_ms(600 * 1000);
    g_credit.purse = 5.00;

    /* The deadline is due NOW: the loop wakes on it, and the tick
     * starts the fetch with no turn anywhere in sight. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 0);
    nm_chat_app_tick(h->app);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    /* The credits socket is in the wait set: the loop pumps what the
     * app declares. */
    ASSERT_TRUE(interest_has(
        h->app, nm_credits_fetch_source(NM_PROVIDER_OPENROUTER).handle));
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);

    /* The bar followed the wire — without one chat round. */
    ASSERT_EQ(g_credit.n_credits, 1);
    ASSERT_EQ(g_credit.n_key, 1);
    ASSERT_EQ(g_credit.n_chat, 0);
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "$5 "));
    /* The landed fetch re-arms the next window a full TTL out: a due
     * deadline never survives its own tick, so the loop cannot spin. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 300000);
    credit_route_stop(ts);
}

/* A failed idle attempt must not come back as a due-now deadline:
 * openrouter declares no rate floor, so a 404 leaves the credits store
 * exactly as it was — without the app's own backoff the idle tick would
 * return 0 ms forever and the loop would spin between the tick and the
 * refused fetch. One attempt per TTL window, started, landed or
 * failed. */
static void test_credits_idle_refresh_backs_off_a_failed_fetch(void)
{
    test_unsetenv("NM_NO_UNBIDDEN_FETCH"); /* idempotent: lifted above */

    memset(&g_credit, 0, sizeof(g_credit));
    g_credit.fail_credits = 1; /* the balance endpoint is not there today */
    NmTsServer *ts = credit_route_start();
    ASSERT_NOT_NULL(ts);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", nm_ts_port(ts));
    AppHarness *h = harness_new("openrouter", "test-model", base);
    /* The session whose startup warm never landed: never fetched means
     * due at once, so the idle refresh self-heals. */
    nm_credits_reset();

    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 0);
    nm_chat_app_tick(h->app);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);
    ASSERT_EQ(g_credit.n_credits, 1);
    ASSERT_EQ(g_credit.n_key, 0); /* the chain died at the failed first step */
    ASSERT_EQ(g_credit.n_chat, 0);

    /* The fetch failed and nothing in the store moved: the backoff is
     * the app's, armed by the attempt itself. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 300000);

    /* One window later it tries again — once. */
    nm_test_clock_advance_ms(300 * 1000);
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 0);
    nm_chat_app_tick(h->app);
    ASSERT_TRUE(nm_credits_fetch_in_flight(NM_PROVIDER_OPENROUTER));
    ASSERT_EQ(harness_pump_credits(h, 5000, NM_PROVIDER_OPENROUTER), 0);
    ASSERT_EQ(g_credit.n_credits, 2);
    ASSERT_EQ(g_credit.n_chat, 0);
    credit_route_stop(ts);
}

/* The composer owns the cursor's chrome offset: nacre's textinput reports
 * its OWN rows (it no longer counts a status row), so the view declares
 * the input's row PLUS the chrome row it painted. The placement is
 * measured from the frame's END, and the chrome row sits above the
 * cursor, so the offset cancels in the emitted bytes — what this guards
 * is that the composed frame still places the cursor on the INPUT's row:
 * with a two-row input and the cursor moved back to the first, the frame
 * moves up exactly ONE row. Two would mean the chrome row was counted
 * twice; zero would mean the cursor was declared on the chrome row
 * (which is what forgetting the offset would do). */
static void test_status_row_cursor_lands_on_the_input_row(void)
{
    AppHarness *h = harness_new("ollama:local", "gpt-oss:20b", NULL);

    harness_type(h, "one");
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    harness_type(h, "two");
    /* Up: the cursor leaves the second input row for the first, at the
     * end of "one". */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_UP, 0, 0));
    tui_runtime_flush(h->rt);

    /* The placement is what WE declare, read from our own view(): the
     * frame's rows are the status row, then the input's two; TuiCursor
     * is 1-BASED (nacre subtracts one to get the frame's content row),
     * so the first input row is row 2 and the "❯ " prompt (2 columns)
     * puts the end of "one" at column 3 + 2 + 1 = 6.
     *
     * Counting the chrome row is the bug this pins: the textinput
     * reports its own rows with the prompt on the first, and a composer
     * that forgets to add the status row declares the cursor one row
     * too high. The old assertion read the escape bytes for it (up N,
     * forward M) and never had to do the arithmetic. */
    DynamicBuffer *b = dynamic_buffer_create(4096);
    ASSERT_NOT_NULL(b);
    TuiView v = app_view(h, b);
    dynamic_buffer_destroy(b);
    ASSERT_TRUE(v.cursor.visible);
    ASSERT_EQ(v.cursor.row, 2);
    ASSERT_EQ(v.cursor.col, 6);

    /* And the message it needs to say: the cursor is on the row that
     * holds the FIRST line, not the last — the input reports two rows,
     * the first of them the one the cursor sits on. */
    ASSERT_EQ(tui_textinput_visible_rows(nm_chat_app_textinput(h->app)), 2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "one\ntwo");
}

/* While a turn is in flight the input row is still there and still
 * gathers input: keys edit the buffer (R1), Enter is a silent no-op
 * (Q3), and Ctrl+C remains the interrupt. */
static void test_busy_input_gathers_type_ahead(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalling round: STREAMING with no payload */
    sc.stall_at_end = 1;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "first");
    harness_single_step(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Keys edit the buffer mid-turn. */
    harness_type(h, "next");
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "next");
    /* The typed text is the input's own state, and the view paints it
     * (the composer's layer, not a frame scan). */
    {
        DynamicBuffer *b = dynamic_buffer_create(4096);
        ASSERT_NOT_NULL(b);
        (void)app_view(h, b);
        ASSERT_TRUE(strstr(dynamic_buffer_data(b), "next") != NULL);
        dynamic_buffer_destroy(b);
    }

    /* Enter is a silent no-op: no second turn starts, the text stays. */
    harness_enter(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "next");

    /* Ctrl+C stays the interrupt, and the typed-ahead text survives it. */
    tui_runtime_send(h->rt, tui_msg_interrupt());
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "next");
}

static void test_quit_command_quits(void)
{

    AppHarness *h = harness_new("ollama:cloud", "gpt-oss:20b", NULL);

    harness_submit(h, "/quit");

    ASSERT_TRUE(tui_runtime_should_quit(h->rt));
    /* The echoed command reached the transcript. */
    ASSERT_TRUE(strstr(harness_read(h), "/quit") != NULL);
}

static void test_cancel_midstream_returns_to_idle(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalls: no bytes, so we can interrupt */
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "stall please");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_TRUE(app_fd(h->app) >= 0);

    /* Ctrl+C arrives as an interrupt message: one dispatch, then the
     * loop's batch flush paints what it produced. */
    tui_runtime_send(h->rt, tui_msg_interrupt());
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_EQ(app_fd(h->app), -1);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "stall please") != NULL);
    /* The interrupt marker: a full-width emoji in the tool role. */
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_TOOL, "🛑 interrupted")) != NULL);

    /* Interrupt on empty IDLE input quits. */
    tui_runtime_send(h->rt, tui_msg_interrupt());
    ASSERT_TRUE(tui_runtime_should_quit(h->rt));
}

/* Escape interrupts the turn: the second interrupt key, next to
 * Ctrl+C. It cancels the round and NOTHING else — the stream closes,
 * the agent walks back to IDLE (so the next prompt can be typed), and
 * the interrupt marker is printed. The kitty tier reports Escape
 * unambiguously (CSI 27u), so it arrives as a plain key press. */
static void test_escape_cancels_the_streaming_turn(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalls: no bytes, so we can interrupt */
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "stall please");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_TRUE(app_fd(h->app) >= 0);

    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_EQ(app_fd(h->app), -1);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_TOOL, "🛑 interrupted")) != NULL);

    /* The cancel is a cancel of the TURN only: the app is still up and
     * the prompt is live again (the next message can be typed). */
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));
    harness_type(h, "next one");
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "next one");
}

/* Escape at the prompt is NOT an interrupt: it does not clear the
 * input and it does not quit — that ladder belongs to Ctrl+C alone.
 * The key still reaches the input (which spends it on clearing a
 * selection mark), so the text the user typed is intact. */
static void test_escape_at_the_prompt_keeps_the_text(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_type(h, "half a thought");
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "half a thought");
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));

    /* And a second Escape: still the prompt, still no quit. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "half a thought");
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));
}

/* One real turn driven to completion against a canned one-round server,
 * so a test can assert a PROMPT behavior in the state the user's next
 * prompt is actually in: a finished turn rests in NM_AGENT_DONE (only a
 * cancel walks back to IDLE). NULL = setup failed. The caller owns the
 * harness and joins/closes the server (one round: the thread ends by
 * itself). */
static AppHarness *turn_to_done(struct ServerScript *sc)
{
    memset(sc, 0, sizeof(*sc));
    sc->n_rounds = 1;
    sc->sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"in one\"}}]}\n\n"
        "data: [DONE]\n\n";
    if (!chat_server_start(sc))
        return NULL;

    AppHarness *h = harness_new_port("ollama:local", "test-model", sc->port);
    if (!h)
        return NULL;
    harness_submit(h, "hi there");
    if (harness_drive(h, 500) != 0)
        return NULL;
    return h;
}

/* Ctrl+D quits at the prompt — and KEEPS quitting after a turn has run.
 * The EOF branch tested the state for NM_AGENT_IDLE, which a finished
 * turn is not: Ctrl+D quit exactly once, on the very first prompt,
 * before any turn had ever moved the agent off its initial state. */
static void test_ctrl_d_quits_after_a_turn(void)
{
    struct ServerScript sc;
    AppHarness *h = turn_to_done(&sc);
    ASSERT_NOT_NULL(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The next prompt: empty input, finished turn. */
    tui_runtime_send(h->rt, tui_msg_eof());
    ASSERT_TRUE(tui_runtime_should_quit(h->rt));

    harness_free(h);
    chat_server_stop(&sc);

    /* And on a prompt that has never sent anything (the one case the
     * IDLE test did cover). */
    AppHarness *fresh = harness_new("ollama:cloud", "gpt-oss:20b", NULL);
    tui_runtime_send(fresh->rt, tui_msg_eof());
    ASSERT_TRUE(tui_runtime_should_quit(fresh->rt));
}

/* At a NON-empty prompt Ctrl+D deletes the character under the cursor,
 * never quits — after a turn just as before one. Same stale predicate,
 * same branch: it did nothing at all once the turn had run, so the key
 * was silently dead (never reached the textinput either). */
static void test_ctrl_d_deletes_at_a_nonempty_prompt_after_a_turn(void)
{
    struct ServerScript sc;
    AppHarness *h = turn_to_done(&sc);
    ASSERT_NOT_NULL(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    harness_type(h, "ab");
    /* Ctrl+D deletes UNDER the cursor, and typing leaves it at the end:
     * Home puts it on 'a' so the edit is observable. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_HOME, 0, 0));
    tui_runtime_send(h->rt, tui_msg_eof());

    ASSERT_FALSE(tui_runtime_should_quit(h->rt));
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "b");
}

/* P0 deadline seam in the TUI: a silent server never makes the stream
 * fd readable, so only the runtime's tick can fire the stream-
 * inactivity deadline. The tick interval is bounded by
 * nm_agent_next_timeout_ms and the tick drives the step when due. */
static void test_tick_fires_stream_inactivity_timeout(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalls: no bytes at all */
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* A short budget for a fast test: the store's `timeout` key, which
     * the live agent resolves at the point of use (no setter to push). */
    scratch_store_begin();
    store_set(NM_CFG_KEY_TIMEOUT, "200");
    ASSERT_EQ(nm_agent_timeout_ms(nm_chat_app_agent(h->app)), 200);

    harness_submit(h, "stall please");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* A start's first frame is due immediately; the cadence then bounds
     * the tick at 100 ms while busy. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), 0);
    nm_chat_app_tick(h->app);
    int ms = nm_chat_app_tick_ms(h->app);
    ASSERT_TRUE(ms > 0 && ms <= 100);

    /* The fd is silent; only the timer advances. Drive VIRTUAL time:
     * the tick moves the clock by the app's own cadence, which is what
     * nacre's loop does — except the deadline is crossed instantly
     * instead of in wall clock (a loaded runner can no longer decide
     * the outcome). */
    ASSERT_EQ(harness_drive_virtual(h, 200), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_ERROR);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "stall please") != NULL);
    ASSERT_NOT_NULL(strstr(out, "timed out"));

    /* Idle again: nothing to tick for. */
    ASSERT_EQ(nm_chat_app_tick_ms(h->app), -1);

    scratch_store_end();
}

static void test_connect_error_prints_and_returns_to_idle(void)
{
    /* Bind then close: a port nothing listens on (connect refused). */
    int port = 0;
    int fd = server_bind(&port);
    ASSERT_TRUE(fd >= 0);
    close(fd);

    AppHarness *h = harness_new_port("ollama:local", "test-model", port);

    harness_submit(h, "anyone there");

    /* The async transport seam: submit returns while the connect is
     * still in flight (STREAMING, connect pending); the failure
     * surfaces through steps, exactly as nacre's loop would. */
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_ERROR);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "anyone there") != NULL);
    /* An error line reached the transcript. */
    ASSERT_TRUE(strstr(out, "nevermore") != NULL);

    /* A fresh turn still works (ERROR does not wedge the app). */
    ASSERT_EQ(app_fd(h->app), -1);
}

/* The connect walk's notice reaches the transcript: a turn whose host
 * has more than one address — and no listener on ANY of them — prints a
 * system line naming the attempt it gave up on, instead of spinning
 * silently.
 *
 * No server here on purpose: the notice is the app's own line, and
 * whether the walk then LANDS on a live address is a host property
 * (which address answers, in what order the resolver returns them).
 * That half is pinned where the production clock lives, in test_wire's
 * test_connect_walk_notice_reports_the_next_address (a blocking walk
 * against a bound tail address). What this test owns is the app's half,
 * and it needs no I/O at all: the walk abandons the first address —
 * instantly on a refusal, or on its budget where a refusal is not
 * prompt — so the drive is virtual time and the outcome is the same on
 * every platform. */
static void test_connect_walk_notice_is_printed(void)
{
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    /* A port nothing listens on, plus the walk's precondition: a
     * single-address resolver has no hop to make, so the notice cannot
     * be exercised there (a healthy box, not a failure). */
    int port = 0;
    int probe = test_bind_last_localhost_addr(&port);
    if (probe < 0) {
        fprintf(stderr, "  note: 'localhost' has no second address to "
                        "walk to; notice line not exercised\n");
        return;
    }
    close(probe); /* the probe only proved there is a second address */

    /* Port 1 needs privileges to bind, so no runner service listens
     * there; using it instead of the probe's ephemeral port removes the
     * race where another process takes the just-freed port and the round
     * fails AFTER the walk — with no abandoned address and so no notice
     * to print. */
    char base[64];
    snprintf(base, sizeof(base), "http://localhost:1/v1");
    AppHarness *h = harness_new("ollama:local", "test-model", base);

    harness_submit(h, "hello");

    /* Drive the walk on virtual time to its end: move the clock past any
     * per-attempt budget, then STEP (a step drives the walk
     * unconditionally — the tick only does when the app reports a due
     * deadline, which is not something this test should depend on). With
     * no listener on any address the walk runs out and the turn fails. */
    for (int i = 0; i < 200; i++) {
        NmAgentState st = nm_chat_app_state(h->app);
        if (st == NM_AGENT_DONE || st == NM_AGENT_ERROR ||
            st == NM_AGENT_IDLE)
            break;
        nm_test_clock_advance_ms(300);
        nm_chat_app_step(h->app);
        tui_runtime_flush(h->rt);
    }

    /* The commit pass: a turn that errored inside the drive may have left
     * its notice in the transcript buffer with no flush after it. */
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    if (!strstr(out, "did not answer")) {
        size_t n = strlen(out);
        fprintf(stderr, "  note: no walk notice (state=%d): %s\n",
                (int)nm_chat_app_state(h->app),
                n > 400 ? out + (n - 400) : out);
    }
    /* The notice names the abandoned attempt and the walk length. */
    ASSERT_TRUE(strstr(out, "did not answer") != NULL);
    ASSERT_TRUE(strstr(out, "1/") != NULL);
    /* The walk ran out of addresses: the turn failed, loudly, rather
     * than hanging on the first one. */
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_ERROR);
}

/* The walk's budget needs a DRIVE on the event-driven path. A
 * black-holed address (RFC 5737's TEST-NET-1 range: reserved, routed
 * nowhere) produces NO socket event at all — never writable, never
 * exceptional, never readable — so an interest-only loop never steps
 * the walk, and the per-address budget, the walk's entire point, never
 * fires. nm_agent_next_timeout_ms must hand that budget to the tick.
 *
 * The endpoint is a bracketed IPv6 literal, the exact shape the
 * family-skip feature exists for: one address, unroutable here, so the
 * walk exhausts its single attempt and the turn reports within the
 * budget instead of hanging for the 300000 ms inactivity default. */
static void test_black_hole_connect_is_bounded_by_the_tick(void)
{
    scratch_store_begin();
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    knobs_set_timeout(250);

    AppHarness *h = harness_new("ollama:local", "test-model",
                                "http://[2001:db8:dead::1]:9/v1");

    harness_submit(h, "anyone there");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* The seam under test: while connecting, the agent must report the
     * budget as its next deadline. Without the fix this is the
     * 300000 ms inactivity value (or -1), and the tick below never
     * fires the walk's advance. */
    int to = nm_agent_next_timeout_ms(nm_chat_app_agent(h->app));
    ASSERT_TRUE(to >= 0 && to <= 250);

    /* Drive the loop the way nacre does, on VIRTUAL time: the tick moves
     * the clock by the app's own reported cadence, so the per-address
     * budget is crossed by the deadline itself. That is the point of
     * the test — the deadline, not the pass count, ends the walk (a
     * pass costs microseconds, so an iteration bound could be spent
     * before the budget elapsed: the ~40 % flake this replaced). The
     * drive is bounded by the tick count, so a walk that never
     * advances still fails loudly. */
    ASSERT_EQ(harness_drive_virtual(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_ERROR);

    tui_runtime_flush(h->rt);
    ASSERT_TRUE(strstr(harness_read(h), "nevermore") != NULL);

    harness_free(h);
    store_clear(NM_CFG_KEY_CONNECT_TIMEOUT);
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    scratch_store_end();
}

/* Reasoning deltas ride stream 1, ahead of the answer, on their own
 * lines; the answer rides stream 0. Phase order is the deliverable
 * (the dim is step 4). Wire shape: reasoning-only chunks
 * (content:"") then content, phase-sequential. */
static void test_reasoning_prints_before_answer(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\"weighing options\\n\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"the answer\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    row_log_reset();
    harness_submit(h, "think");
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "weighing options") != NULL);
    ASSERT_TRUE(strstr(out, "the answer") != NULL);
    /* Reasoning precedes the answer (phase-sequential). */
    const char *reason = strstr(out, "weighing options");
    const char *answer = strstr(out, "the answer");
    ASSERT_TRUE(reason < answer);
    /* Reasoning is DIM. The subject is the ASK — the app asked for
     * nm_attr_dim() on that row — read from the renderer's row log. What
     * nacre paints for dim is nacre's guarantee (its own test_markdown
     * holds it), so nothing here reads the SGR back. */
    ASSERT_TRUE(row_log_ok());
    int dim_row = nm_row_log_find(&g_row_log, "weighing options");
    ASSERT_TRUE(dim_row >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)dim_row,
                                    nm_attr_dim()));
    /* The answer's row is not: the dim is the stream's, not the app's
     * whole output. */
    int plain_row = nm_row_log_find(&g_row_log, "the answer");
    ASSERT_TRUE(plain_row >= 0);
    ASSERT_FALSE(nm_row_log_has_attr(&g_row_log, (size_t)plain_row,
                                     nm_attr_dim()));
    /* No staircasing. */
    for (const char *p = out; *p; p++)
        ASSERT_TRUE(*p != '\n' || (p > out && p[-1] == '\r'));
}

/* Regression: a route that injects newline characters between
 * reasoning token fragments (OpenCode Go's hy4 wire shape) must
 * display one continuous reasoning line. The raw trace stays for the
 * session echo (agent.c owns that half), while the transcript row and
 * record carry the rewrapped display text — no premature rows. */
static void test_reasoning_token_newlines_rewrap(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\"The\\n thom\\nasc1971\\n"
            " Codeberg\\n\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\" user\\n redirect\\n doesn't\\n"
            " exist\\n.\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"all clear\"}}]}"
            "\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));
    const char *want = "The thomasc1971 Codeberg user redirect doesn't exist.";

    row_log_reset();
    harness_submit(h, "think");
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* One reasoning row, whole, dim. */
    ASSERT_TRUE(row_log_ok());
    int dim_row = nm_row_log_find(&g_row_log, want);
    ASSERT_TRUE(dim_row >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)dim_row,
                                    nm_attr_dim()));
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, want));

    /* The answer still follows its separator. */
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "all clear") != NULL);
    for (const char *p = out; *p; p++)
        ASSERT_TRUE(*p != '\n' || (p > out && p[-1] == '\r'));
}

/* Regression: a provider error body that ends with a trailing
 * newline (wire framing) must NOT staircase the
 * transcript. The error line — message + any follow-on text — must
 * land as whole \r\n-terminated lines; a bare \n inside the captured
 * output is the bug (raw mode: the terminal does not translate). */
static void test_error_line_endings_are_crnl(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 401 Unauthorized\r\n"
            "Content-Type: application/json\r\n"
            "Connection: close\r\n\r\n"
            "{\"error\":\"missing authorization\"}\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("openrouter", "test-model", nm_ts_port(ts));
    /* No key: the agent's env-var hint rides the same error line. */

    harness_submit(h, "hello");
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_ERROR);

    const char *out = harness_read(h);
    /* The whole error reached the transcript. Long bodies wrap at the
     * terminal width (nacre's explicit wrap), so assert the fragments,
     * not one contiguous run. */
    ASSERT_TRUE(strstr(out, "chat failed: auth rejected (HTTP 401)") != NULL);
    ASSERT_TRUE(strstr(out, "missing authorizatio") != NULL);
    ASSERT_TRUE(strstr(out, "export OPENROUTER_API_KEY") != NULL);
    /* No bare LF anywhere the app wrote: every line break is \r\n
     * (the transcript is captured verbatim; a bare \n IS the
     * staircase in raw mode). */
    for (const char *p = out; *p; p++)
        ASSERT_TRUE(*p != '\n' || (p > out && p[-1] == '\r'));
    /* The hint follows the body in the error's own output block (both
     * come from the one sys_line), with no second error line between.
     * Searched FROM the body: the startup preflight note carries the
     * same env-var name earlier in the transcript. */
    const char *msg = strstr(out, "chat failed:");
    ASSERT_NOT_NULL(msg);
    const char *hint = strstr(msg, "export OPENROUTER_API_KEY");
    ASSERT_NOT_NULL(hint);
    ASSERT_TRUE(msg < hint);
}

static void test_separator_between_reasoning_and_answer(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\"weighing options\\n\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"final words\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    row_log_reset();
    harness_submit(h, "why");
    ASSERT_EQ(harness_drive(h, 500), 0);

    const char *out = harness_read(h);
    /* Reasoning, one blank, answer, one blank — never doubled. */
    ASSERT_TRUE(strstr(out, "final words\r\n\r\n") != NULL);
    ASSERT_TRUE(strstr(out, "final words\r\n\r\n\r\n") == NULL);

    /* D8: the dim is restored BEFORE the row ends, so it cannot bleed
     * into the next row or the input. That is an order of our own calls,
     * so the row log answers it directly — no SGR is read, in either
     * direction. */
    ASSERT_TRUE(row_log_ok());
    int dim = nm_row_log_find(&g_row_log, "weighing options");
    ASSERT_TRUE(dim >= 0);
    const NmRowLogRow *row = &g_row_log.row[dim];
    ASSERT_TRUE(row->n_runs > 0);
    const NmRowRun *last = &row->run[row->n_runs - 1];
    ASSERT_TRUE(last->len == 0); /* the reset carries no text */
    ASSERT_TRUE(nm_attr_equal(last->attr, nm_attr_plain()));
}

static void test_separator_collapses_trailing_blank_lines(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            /* Unlabeled (byte-emitted) fence, never closed. The trailing
             * blank lines arrive as their OWN all-newline delta — the
             * pathological "too many" source, and the split (content, then
             * pure newlines) that the hold-back must still collapse. */
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"```\\ncode\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\\n\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "code please");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The fence body committed, followed by exactly ONE blank row: the
     * two trailing blank lines the model emitted are collapsed, never
     * stacked onto the separator. */
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "```\r\ncode\r\n\r\n") != NULL);
    ASSERT_TRUE(strstr(out, "code\r\n\r\n\r\n") == NULL);
}

/* The "add one if missing" half: at the end of content streaming exactly
 * ONE blank line follows the answer. The model's own trailing newlines
 * (here two) collapse; the separator contributes the one. */
static void test_separator_blank_line_after_answer(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"Hello world\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "hi");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The interlock thread: the separator is its own committed row. */
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "Hello world\r\n\r\n") != NULL);
    ASSERT_TRUE(strstr(out, "Hello world\r\n\r\n\r\n") == NULL);
}

/* A blank line the MODEL wrote INSIDE a run is part of that run's
 * markdown: the paragraph break reaches the transcript as an empty row.
 * (nacre draws no row for a separator, so the classifier continues the
 * block instead of reporting the break as BLANK.) Both agent streams are
 * covered: the reasoning trace's paragraphs and the answer's. */
static void test_blank_line_inside_a_run_renders(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\"weighing options\\n\\nand another\\n\"}}]}"
            "\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"one paragraph\\n\\ntwo paragraph\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "think");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The rows a user sees: the empty row between the two reasoning
     * paragraphs is the trace's OWN break, one row before the run
     * separator's. The record keeps the run's bytes, so the model's own
     * interior blank is a fact about the RUN entry (the renderer draws no
     * row for a separator — that is nacre's, and it is not the claim). */
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "weighing options\n\nand another"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "one paragraph\n\ntwo paragraph"));
}

#ifndef _WIN32
/* A run_command tool round runs asynchronously: while the child runs the
 * agent sits in RUNNING_TOOL with the child's output pipe as its fd, so
 * nacre keeps ticking and the spinner paints the "executing" tier. */
static void test_tool_runs_async_and_spinner_ticks(void)
{
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_c\",\"type\":\"function\",\"function\":"
        "{\"name\":\"run_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep 0.3; echo hi-cmd\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"all done\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "run it");

    /* Step until the command is running (RUNNING_TOOL with a live fd). */
    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    ASSERT_TRUE(app_fd(h->app) >= 0);

    /* The status row while a child runs carries the STAR style's first
     * frame in the star set's yellow: the style is the whole "what is
     * it doing" readout (the dot streams, the stars execute), so no
     * label follows it. The gauge is still the row's landmark. */
    nm_chat_app_tick(h->app);
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "executing"));
    ASSERT_TRUE(status_has_in_exact(h, "\xc2\xb7 ", tui_color_ansi(11)));
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));

    /* And the turn completes, with the command output committed. The
     * panel is the record's: the plan rows first, then one TOOL_ROW per
     * output line — the elbow is the FIRST flag and the indent is the
     * renderer's, so no row's text carries either. */
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says(t, "hi-cmd"));
    ASSERT_TRUE(rec_says_role(t, NM_SGR_TOOL, "run_command"));
    ASSERT_TRUE(rec_says_role(t, NM_SGR_RESULT, "command: sleep 0.3; echo hi-cmd"));
    /* Every row's text starts in the same column: the first row is the
     * elbow's, and the status line — which the transcript used to leave
     * out — then the body under "Output:", indented by exactly the
     * elbow's width (an indent is the renderer's, so the record holds a
     * row, not spaces). */
    size_t elbow = rec_find(t, -1, "Process exited with code 0");
    ASSERT_TRUE(elbow != (size_t)-1);
    ASSERT_EQ(rec_at(t, elbow)->kind, NM_TR_TOOL_ROW);
    ASSERT_EQ(rec_at(t, elbow)->flags, (unsigned)NM_TRF_FIRST);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "Output:"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "hi-cmd"));
}
#endif /* !_WIN32 */

#ifndef _WIN32
/* Cancel while an async tool is mid-run: the announced plan never gets
 * its END, so the block never emitted its own blank line. The marker
 * must still start on a fresh row rather than gluing itself to the
 * plan (the open block is closed on the way out). The command sleeps
 * long enough that a blocking reap would be felt here. */
static void test_cancel_during_tool_closes_the_block(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_c\",\"type\":\"function\",\"function\":"
        "{\"name\":\"run_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep 5; echo never\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "run it");

    /* Step until the command is running (RUNNING_TOOL with a live fd). */
    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    ASSERT_TRUE(app_fd(h->app) >= 0);

    tui_runtime_send(h->rt, tui_msg_interrupt());
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);

    NmTranscript *t = rec(h);
    size_t plan = rec_find(t, -1, "command: sleep 5");
    size_t mark = rec_find(t, -1, "🛑 interrupted");
    ASSERT_TRUE(plan != (size_t)-1);
    ASSERT_TRUE(mark != (size_t)-1);
    ASSERT_TRUE(plan < mark);
    ASSERT_EQ(rec_blanks_between(t, plan, mark), 1); /* the block was closed */
}

/* Escape interrupts a RUNNING TOOL, not just a stream: the child is
 * killed and the agent walks back to IDLE, so the user is not stuck
 * behind a long command. The marker is the same one Ctrl+C prints. */
static void test_escape_cancels_the_running_tool(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_c\",\"type\":\"function\",\"function\":"
        "{\"name\":\"run_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep 5; echo never\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "run it");

    /* Step until the command is running (RUNNING_TOOL with a live fd). */
    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    ASSERT_TRUE(app_fd(h->app) >= 0);

    /* Escape, not the interrupt message: the key is the whole path. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));

    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says(t, "🛑 interrupted"));
}
#endif /* !_WIN32 */

/* The async-search fixture: several slices' worth of text, with the
 * needle past the first slice so a single step cannot finish it. */
static int search_fixture_write(void)
{
    FILE *f = fopen(SEARCH_FIXTURE_PATH, "wb");
    if (!f)
        return -1;
    for (int i = 0; i < 200000; i++)
        fputs("filler line\n", f); /* ~2.4 MiB */
    fputs("the NEEDLE here\n", f);
    fclose(f);
    return 0;
}

/* One chat round asking search_dir for the fixture. */
static void script_search_round(char *sse, size_t cap)
{
    snprintf(sse, cap,
             "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
             "\"id\":\"call_s\",\"type\":\"function\",\"function\":"
             "{\"name\":\"search_dir\",\"arguments\":"
             "\"{\\\"path\\\":\\\"%s\\\",\\\"needle\\\":\\\"NEEDLE\\\"}\"}}]}}]}\n\n"
             "data: [DONE]\n\n",
             SEARCH_FIXTURE_PATH);
}

/* search_dir runs its walk in a worker process; its response pipe is
 * the agent's real wait source. The runtime therefore keeps servicing
 * the spinner's own clock and the tty while the worker reads, and the
 * old in-process walk — which froze both for the length of the search —
 * is gone. */
static void test_search_tool_yields_to_the_loop(void)
{
    ASSERT_EQ(search_fixture_write(), 0);

    char sse[2048];
    script_search_round(sse, sizeof(sse));

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] = sse;
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"all done\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "find it");

    /* Step until the round's stream is done and the tool is announced:
     * the state settles in RUNNING_TOOL the moment begin returns, and
     * nm_chat_app_step hands the loop back instead of reading the whole
     * tree inside this call. */
    ASSERT_TRUE(tool_phase_up(h, 0));
    ASSERT_TRUE(app_fd(h->app) >= 0); /* the worker's response pipe */

    /* The spinner's executing frame is painted while the search worker
     * is still in flight; the tick does not step the agent (its worker
     * deadline is far away), it only animates. */
    nm_chat_app_tick(h->app);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_RUNNING_TOOL);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xc2\xb7 ", tui_color_ansi(11)));

    /* And the turn completes, with the hit in the tool result. */
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, ":200001:the NEEDLE here"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "all done"));
}

/* Escape arrives while the search worker is in flight: the runner kills
 * the worker's process group, the turn stops, and the walk never has to
 * finish before the user can stop it. */
static void test_search_tool_cancels_in_flight(void)
{
    ASSERT_EQ(search_fixture_write(), 0);

    char sse[2048];
    script_search_round(sse, sizeof(sse));

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = sse;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "find it");

    ASSERT_TRUE(tool_phase_up(h, 0));
    ASSERT_TRUE(app_fd(h->app) >= 0);

    /* The key is handled on the next loop turn, not after the walk. */
    nm_chat_app_tick(h->app);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_RUNNING_TOOL);
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));

    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says(t, "🛑 interrupted"));
    ASSERT_FALSE(rec_says(t, ":200001:the NEEDLE here"));
}

static void test_tool_round_prints_panels(void)
{
    FILE *f = fopen(FIXTURE_PATH, "wb");
    ASSERT_NOT_NULL(f);
    fputs("the quick brown fox\n", f);
    fclose(f);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_1\",\"type\":\"function\",\"function\":"
        "{\"name\":\"edit_file\",\"arguments\":\"{\\\"path\\\":\\\"" FIXTURE_PATH
        "\\\",\\\"old_string\\\":\\\"quick brown\\\",\\\"new_string\\\":"
        "\\\"slow red\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"edited the file\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "change quick to slow");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The tool plan and the result line are in the record. The plan
     * shows the tool name + EVERY argument (not a one-line slug), so the
     * edit's old/new strings are visible before the result. */
    NmTranscript *t = rec(h);
    /* The plan row leads with the tool's own emoji — part of the tool
     * definition (NmTool.emoji), in the tool (Comment) role — rather
     * than a shared bullet glyph. */
    ASSERT_TRUE(rec_says_role(t, NM_SGR_TOOL, "✏️ edit_file"));
    ASSERT_TRUE(rec_says_role(t, NM_SGR_RESULT, "path: "));
    ASSERT_TRUE(rec_says_role(t, NM_SGR_RESULT, "old_string: quick brown"));
    ASSERT_TRUE(rec_says_role(t, NM_SGR_RESULT, "new_string: slow red"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "edited the file"));

    /* Principle: the plan is committed BEFORE the tool runs (so it
     * precedes the result panel), the whole result body follows, and
     * the tool block ends with one blank line before the answer. */
    size_t plan_at = rec_find(t, NM_TR_SYS, "new_string: slow red");
    size_t res_at = (size_t)-1;
    for (size_t i = plan_at; i < nm_transcript_len(t); i++) {
        const NmTrEntry *e = rec_at(t, i);
        if (e->kind == NM_TR_TOOL_ROW && (e->flags & NM_TRF_FIRST)) {
            res_at = i;
            break;
        }
    }
    ASSERT_TRUE(plan_at != (size_t)-1);
    ASSERT_TRUE(res_at != (size_t)-1);
    ASSERT_TRUE(plan_at < res_at);
    /* The elbow sits in its own role (Cyan), not the panel's Comment
     * and not the body's Foreground: that is the FIRST row's flag. */
    ASSERT_EQ(rec_at(t, res_at)->role, (int)NM_SGR_RESULT);
    /* The result body is the full tool output, not a one-line slug. */
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "Edited") ||
                rec_says_kind(t, NM_TR_TOOL_ROW, "Output"));
    /* A blank row separates the tool block from the answer. */
    size_t run = rec_find(t, NM_TR_RUN, "edited the file");
    ASSERT_TRUE(run != (size_t)-1);
    ASSERT_EQ(rec_blanks_between(t, res_at, run), 1);
    /* Nothing was made up between the panel and the answer. */
    for (size_t i = res_at; i < run; i++)
        ASSERT_TRUE(rec_at(t, i)->kind == NM_TR_TOOL_ROW ||
                    rec_at(t, i)->kind == NM_TR_SYS);

    /* The file edit actually happened. */
    char content[128];
    f = fopen(FIXTURE_PATH, "rb");
    ASSERT_NOT_NULL(f);
    size_t n = fread(content, 1, sizeof(content) - 1, f);
    content[n] = '\0';
    fclose(f);
    ASSERT_STR_EQ(content, "the slow red fox\n");
    remove(FIXTURE_PATH);
}

/* ---------------------------------------------------------------- */
/* Reasoning echo-back: opt-in, OFF by default                       */
/* ---------------------------------------------------------------- */

/* Scripts one turn whose round 1 streams a reasoning trace and then a
 * tool call, so that a second request exists to inspect; round 2
 * answers. The canned server captures only the LAST request
 * (greq(sc.ts)) — round 2's, the one carrying round 1's assistant
 * message back. */
static void script_reasoning_tool_turn(struct ServerScript *sc)
{
    memset(sc, 0, sizeof(*sc));
    sc->n_rounds = 2;
    sc->sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"\","
        "\"reasoning_content\":\"let me think about the edit\","
        "\"reasoning_details\":[{\"type\":\"reasoning.text\","
        "\"signature\":\"sig-chat\",\"format\":\"google-gemini-v1\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_r\",\"type\":\"function\",\"function\":"
        "{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"" FIXTURE_PATH
        "\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc->sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"all done\"}}]}\n\n"
        "data: [DONE]\n\n";
}

/* Write the read_file fixture and start the scripted server; the
 * caller owns the returned harness (and must chat_server_stop). */
static AppHarness *run_reasoning_tool_turn(struct ServerScript *sc)
{
    FILE *f = fopen(FIXTURE_PATH, "wb");
    if (!f)
        return NULL;
    fputs("the quick brown fox\n", f);
    fclose(f);

    script_reasoning_tool_turn(sc);
    if (!chat_server_start(sc))
        return NULL;

    return harness_new_port("ollama:local", "test-model", sc->port);
}

/* The provider hears no reasoning when the user says so: the trace is
 * received, printed (dimmed, ahead of the answer) and kept in the
 * session, but round 2's request carries the assistant tool-call
 * message WITHOUT reasoning_content. */
static void test_reasoning_not_echoed_when_off(void)
{
    scratch_store_begin();
    struct ServerScript sc;
    AppHarness *h = run_reasoning_tool_turn(&sc);
    ASSERT_NOT_NULL(h);

    store_set(NM_CFG_KEY_REASONING_ECHO, "off");

    harness_submit(h, "read it");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* Receiving and showing are untouched. */
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "let me think about the edit"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "all done"));

    /* Not fed back. */
    ASSERT_TRUE(strstr(greq(sc.ts), "\"tool_calls\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "reasoning_content") == NULL);

    harness_free(h);
    chat_server_stop(&sc);
    remove(FIXTURE_PATH);
    scratch_store_end();
}

/* The DEFAULT sends the trace back: the same turn re-sends it as
 * reasoning_content on the request carrying the turn, with no key set
 * anywhere. `all` is the widest mode (every assistant message with a
 * trace) and the built-in default; `tools` would cover this request
 * too, since the assistant message carries the tool calls. */
static void test_reasoning_echoed_by_default(void)
{
    scratch_store_begin();
    struct ServerScript sc;
    AppHarness *h = run_reasoning_tool_turn(&sc);
    ASSERT_NOT_NULL(h);

    harness_submit(h, "read it");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    ASSERT_TRUE(strstr(greq(sc.ts), "\"tool_calls\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts),
                       "\"reasoning_content\":\"let me think about the edit\"") != NULL);

    harness_free(h);
    chat_server_stop(&sc);
    remove(FIXTURE_PATH);
    scratch_store_end();
}

/* The mode is FROZEN once a request has carried a trace: /config reports
 * the mode the NEXT request will use (the frozen one, not the store's),
 * and a change to the key says out loud that it applies to the next
 * chat — the prefix cannot change shape mid-conversation (prompt cache,
 * and the replay check the echo answers). */
static void test_config_reasoning_echo_freezes_for_the_chat(void)
{
    pin_cfg_paths("frozen-echo");
    struct ServerScript sc;
    AppHarness *h = run_reasoning_tool_turn(&sc);
    ASSERT_NOT_NULL(h);
    NmConfig *cfg = cfg_for(h);

    store_set(NM_CFG_KEY_REASONING_ECHO, "tools");
    harness_submit(h, "read it");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    /* The tool round's trace rode back, which is what freezes it. */
    ASSERT_TRUE(strstr(greq(sc.ts), "\"reasoning_content\"") != NULL);
    ASSERT_EQ(nm_agent_reasoning_echo_frozen(nm_chat_app_agent(h->app)), 1);

    /* The view answers "what will the next request send", not "what
     * does the store say". */
    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "reasoning_echo") != NULL);
    ASSERT_TRUE(strstr(out, "frozen this chat") != NULL);

    /* The change is still accepted and persisted (it is the next
     * chat's setting), and the app says so instead of looking inert. */
    harness_submit(h, "/config set reasoning_echo off");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "config: reasoning_echo = off") != NULL);
    ASSERT_TRUE(strstr(out, "the reasoning echo is frozen at 'tools'") !=
                NULL);
    ASSERT_STR_EQ(cfg_read_shadow(), "reasoning_echo = off\n");

    nm_config_free(cfg);
    harness_free(h);
    chat_server_stop(&sc);
    remove(FIXTURE_PATH);
}

/* The `signature_echo` row and its freeze line. This harness runs
 * `ollama:local`, which declares nothing, so /config shows the store's
 * value until a request actually carries the field, then the frozen one
 * — and a change says it applies to the next chat. (The PROVIDER-DEFAULT
 * branch — openrouter's `tools` — is pinned by
 * test_config_shows_provider_default_signature below.) */
static void test_config_signature_echo_row_and_freeze(void)
{
    pin_cfg_paths("signature-echo");
    struct ServerScript sc;
    AppHarness *h = run_reasoning_tool_turn(&sc);
    ASSERT_NOT_NULL(h);
    NmConfig *cfg = cfg_for(h);

    /* Before anything has been sent: the built-in default. */
    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(strstr(out, "signature_echo"));
    ASSERT_NOT_NULL(strstr(out, "signature_echo       all"));

    store_set(NM_CFG_KEY_SIGNATURE_ECHO, "tools");
    /* The trace echo is off here: this test is about the signature's
     * row and its freeze. */
    store_set(NM_CFG_KEY_REASONING_ECHO, "off");
    harness_submit(h, "read it");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    /* Round 1's array rode back (the tool message carries the array, and
     * nothing else: the trace echo was turned off). */
    ASSERT_TRUE(strstr(greq(sc.ts), "reasoning_details") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "reasoning_content") == NULL);
    ASSERT_EQ(nm_agent_signature_echo_frozen(nm_chat_app_agent(h->app)), 1);

    /* The row reports the FROZEN mode from here on. */
    harness_submit(h, "/config");
    out = harness_read(h);
    ASSERT_NOT_NULL(strstr(out, "signature_echo       tools"));
    ASSERT_NOT_NULL(strstr(out, "frozen this chat"));

    /* A change is accepted (next chat's setting) and called out. */
    harness_submit(h, "/config set signature_echo all");
    out = harness_read(h);
    ASSERT_NOT_NULL(strstr(out, "config: signature_echo = all"));
    ASSERT_NOT_NULL(strstr(out, "the signature echo is frozen at 'tools'"));
    ASSERT_STR_EQ(cfg_read_shadow(), "signature_echo = all\n");

    nm_config_free(cfg);
    harness_free(h);
    chat_server_stop(&sc);
    remove(FIXTURE_PATH);
}

/* Parallel tool calls arrive in ONE assistant message (several entries
 * in the wire tool_calls array) but nevermore runs them sequentially.
 * The transcript must say so: each call's plan is committed right
 * before that call's own result — plan1, result1, plan2, result2 —
 * instead of every plan in the round piling up first, which read as
 * "two tools started at once, results interleaved". */
static void test_parallel_tool_calls_pair_plan_with_result(void)
{
    FILE *f = fopen("nm-p1.txt", "wb");
    ASSERT_NOT_NULL(f);
    fputs("alpha body\n", f);
    fclose(f);
    f = fopen("nm-p2.txt", "wb");
    ASSERT_NOT_NULL(f);
    fputs("beta body\n", f);
    fclose(f);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_a\",\"type\":\"function\",\"function\":"
        "{\"name\":\"read_file\",\"arguments\":"
        "\"{\\\"path\\\":\\\"nm-p1.txt\\\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,"
        "\"id\":\"call_b\",\"type\":\"function\",\"function\":"
        "{\"name\":\"read_file\",\"arguments\":"
        "\"{\\\"path\\\":\\\"nm-p2.txt\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"read both\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "read both files");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    NmTranscript *t = rec(h);

    /* Distinct path + body per call, so each occurrence's position
     * identifies which call it belongs to. */
    size_t plan1 = rec_find(t, NM_TR_SYS, "path: nm-p1.txt");
    size_t res1 = rec_find(t, NM_TR_TOOL_ROW, "alpha body");
    size_t plan2 = rec_find(t, NM_TR_SYS, "path: nm-p2.txt");
    size_t res2 = rec_find(t, NM_TR_TOOL_ROW, "beta body");
    size_t ans = rec_find(t, NM_TR_RUN, "read both");
    ASSERT_TRUE(plan1 != (size_t)-1);
    ASSERT_TRUE(res1 != (size_t)-1);
    ASSERT_TRUE(plan2 != (size_t)-1);
    ASSERT_TRUE(res2 != (size_t)-1);
    ASSERT_TRUE(ans != (size_t)-1);
    ASSERT_TRUE(plan1 < res1); /* the plan precedes its own run */
    ASSERT_TRUE(res1 < plan2); /* and the next plan is not preloaded */
    ASSERT_TRUE(plan2 < res2);
    ASSERT_TRUE(res2 < ans);

    /* One blank line closes EACH tool block (principle 4): block 1's
     * blank sits immediately before block 2's plan header, block 2's
     * immediately before the answer — and no blank splits a plan from
     * its own result (a plan + its result are one block). */
    ASSERT_EQ(rec_blanks_between(t, res1, plan2), 1);
    ASSERT_EQ(rec_blanks_between(t, res2, ans), 1);
    ASSERT_EQ(rec_blanks_between(t, plan1, res1), 0);
    ASSERT_EQ(rec_blanks_between(t, plan2, res2), 0);

    /* Both results reach the wire in the ONE follow-up request, each as
     * its own tool message, in call order (greq(sc.ts) holds the last
     * round's request body). */
    const char *tc_a = strstr(greq(sc.ts), "\"tool_call_id\":\"call_a\"");
    const char *tc_b = strstr(greq(sc.ts), "\"tool_call_id\":\"call_b\"");
    ASSERT_NOT_NULL(tc_a);
    ASSERT_NOT_NULL(tc_b);
    ASSERT_TRUE(tc_a < tc_b);
    ASSERT_TRUE(strstr(greq(sc.ts), "alpha body") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "beta body") != NULL);

    remove("nm-p1.txt");
    remove("nm-p2.txt");
}

/* The real wire pattern behind the 2026-09-18 "eaten description"
 * report (dumps 094157/094235/094301): round 1 streams content whose
 * tail is an UNCLOSED ```json fence quoting the tool description, then
 * the tool call. The unclosed fence's body lives in the live region
 * until the tool round begins; the report read its transient frame
 * rows as "committed then deleted". The flash itself was a spinner OOB
 * read (test_spinner), not the transcript.
 *
 * This test pins the transcript half of that story so the two cannot be
 * confused again: the pending fence body DOES reach the transcript,
 * committed in order before the tool plan, and the transient live frame
 * carries it meanwhile. */
static void test_open_json_fence_before_tool_call_commits(void)
{
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Let me check.\\n\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"```json\\n\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"{\\n  \\\"description\\\": "
        "\\\"Run a shell command and capture its combined output and exit "
        "status\\\"\\n}\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_d\",\"type\":\"function\",\"function\":"
        "{\"name\":\"run_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep 0.2; echo done-check\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Done. The tool said "
        "hello.\"}}]}\n\n"
        "data: [DONE]\n\n";
    /* Rendezvous: one delta per step (the unclosed fence's body must be
     * seen growing in the live region, not delivered in one burst). */
    sc.paced = 1;
    ASSERT_TRUE(chat_server_start(&sc) != NULL);

    char base2[64];
    snprintf(base2, sizeof(base2), "http://127.0.0.1:%d/v1", sc.port);
    AppHarness *h = harness_new("ollama:local", "test-model", base2);

    harness_submit(h, "check it");

    /* Mid-stream: step until the fence body is on the live frame.
     * (The FLASH itself was the spinner's tier-switch OOB read, pinned
     * deterministically in test_spinner.c; here we pin the other half
     * of the story — those bytes are real transcript data, not a stray
     * rodata leak.) */
    for (int i = 0; i < 300; i++) {
        if (nm_chat_app_state(h->app) != NM_AGENT_STREAMING)
            break;
        harness_step_once(h);
        const char *out = harness_read(h);
        if (strstr(out, "Run a shell command"))
            break;
    }
    printf("  mid-stream: description visible=%s\n",
           strstr(harness_read(h), "Run a shell command") ? "yes" : "no");

    /* Drive to completion the way the loop would. */
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* ...and it must STAY: the unclosed fence's body commits at the
     * round boundary (stream_end finalizes it), before the tool plan.
     * Both are record entries: the fence body is the RUN's text, the
     * plan is a SYS row. */
    NmTranscript *t = rec(h);
    size_t desc = rec_find(t, NM_TR_RUN, "Run a shell command");
    size_t plan = rec_find(t, NM_TR_SYS, "run_command");
    ASSERT_TRUE(desc != (size_t)-1);
    ASSERT_TRUE(plan != (size_t)-1);
    ASSERT_TRUE(desc < plan);
    /* The turn's answer is also present. */
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "Done. The tool said hello."));
}

static void test_tab_on_slash_prefix_opens_commands_popup(void)
{
    AppHarness *h = harness_new("ollama:cloud", "gpt-oss:20b", NULL);

    /* Regression (TUI crash): Tab after "/m" matches several slash
     * commands, so the commands popup opens with the filter applied.
     * The old loop strncmp'd the array's NULL sentinel here. With
     * the one-command-per-noun set, "/" is the multi-match prefix
     * (/help /model /provider /quit) — the same code path. */
    harness_type(h, "/");
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_TAB, 0, 0));
    tui_runtime_flush(h->rt);

    /* The popup's declared items are the command set. */
    ASSERT_TRUE(popup_has(h, "/model"));
    ASSERT_TRUE(popup_has(h, "/provider"));
    /* The process-job commands are in the completion set too. */
    ASSERT_TRUE(popup_has(h, "/ps"));
    ASSERT_TRUE(popup_has(h, "/kill"));
    /* And the context gauge's on-demand breakdown. */
    ASSERT_TRUE(popup_has(h, "/context"));
    /* The input text is unchanged (several matches: popup, no insert). */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "/");

    /* Escape dismisses the popup. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    ASSERT_FALSE(tui_list_popup_is_visible(popup_model(h)));
}

static void test_tab_single_match_inserts_completion(void)
{
    AppHarness *h = harness_new("ollama:cloud", "gpt-oss:20b", NULL);

    /* "/he" matches exactly one command: Tab completes to "/help". */
    harness_type(h, "/he");
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_TAB, 0, 0));
    tui_runtime_flush(h->rt);

    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "/help");
    /* No popup for a unique match. */
    ASSERT_FALSE(tui_list_popup_is_visible(popup_model(h)));
}

static void test_tab_on_plain_word_is_a_noop(void)
{
    AppHarness *h = harness_new("ollama:cloud", "gpt-oss:20b", NULL);

    /* Regression (TUI crash): Tab after a NON-slash word emitted
     * TAB_COMPLETE and the app matched against garbage — ASan/UBSan:
     * "null pointer passed as argument 1" in strncmp. */
    harness_type(h, "he");
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_TAB, 0, 0));
    tui_runtime_flush(h->rt);

    /* No popup, text untouched, app still alive and idle. */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "he");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);

    /* Tab at empty input (prefix NULL): same no-op. */
    tui_textinput_clear(nm_chat_app_textinput(h->app));
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_TAB, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
}

/* ---------------------------------------------------------------- */
/* THE INTERLOCK THREAD                                             */
/* ---------------------------------------------------------------- */

/* Everything else in this file asserts a DECLARATION: the owned record,
 * the row log, the status line's pieces, the popup's view, the input's
 * text. None of that proves the halves are still wired together — nacre
 * could stop committing our rows (or commit a live one) and every model
 * assertion would still pass. nacre's own tmux suite never runs
 * nevermore's callbacks, so the seam needs a witness on this side.
 *
 * This is it: a handful of raw byte assertions on the harness's capture,
 * kept deliberately small and explicit. There is NO screen model here
 * and there must never be one (that is VT emulation, a plan non-goal);
 * a needle and a committed-row signature are the whole vocabulary.
 * The sites: this counter (the duplicate-free transcript, the single
 * echo, the fence line), the separator's own "\r\n" rows, the tail's
 * "not committed yet" bytes, and the mid-stream live paint. Everything
 * else reads a declaration. */

/* The one byte reader: it counts COMMITTED rows in the raw stream. It
 * knows only the commit pass's own framing: a committed row ends with
 * "\r\n" and the next byte is not a row-opening EL. */
static size_t count_transcript_line(const char *hay, const char *line)
{
    size_t n = 0;
    const char *p = hay;
    size_t ll = strlen(line);
    while ((p = strstr(p, line)) != NULL) {
        const char *eol = p + ll;
        while (*eol == '\x1b' && eol[1] == '[') {
            const char *q = eol + 2;
            while (*q && *q != 'm')
                q++;
            if (*q != 'm')
                break;
            eol = q + 1;
        }
        if (strncmp(eol, "\r\n", 2) == 0 &&
            strncmp(eol + 2, "\x1b[K", 3) != 0)
            n++;
        p = eol;
    }
    return n;
}

/* Regression: a delta batch that completes a line while the partial tail spans
 * multiple wrapped rows. The transcript seam must print each
 * completed line exactly once — no stale partial prefixes stranded
 * in the transcript. Two hard requirements from the review:
 *   - the width is FORCED (a multi-row live tail is the trigger; the
 *     app's default 80 would not wrap this fixture). Committed lines
 *     are no longer width-wrapped — the terminal owns wrapping — but
 *     the live region still lays out in explicit rows.
 *   - the assertion counts occurrences of the framed byte sequence
 *     (frame bytes legitimately contain the partial tail; only a
 *     count on the transcript's "\r\n"-framed form can see strays)
 * The interleaving hazard is exercised directly: two steps print
 * with no intervening runtime flush (the loop paints a dispatched
 * batch once, at its bottom). */
static void test_streaming_multiline_no_duplicate_transcript(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    /* Long completed line (committed as one run), then a
     * newline-bearing delta whose REMAINDER must stay in the live
     * tail, then more partial growth on the same line. */
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\""
        "First completed line long enough to wrap at the forced "
        "terminal width several times over for sure here\\n\\n\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\""
        "## The others\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\",\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" for "
        "contrast\\n- `history.c` is next\"}}]}\n\n"
        "data: [DONE]\n\n";
    /* One delta per step (rendezvous), so the mid-stream loop below
     * sees the partial tail grow instead of the whole round at once. */
    sc.paced = 1;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* Force the geometry: narrow enough that the partial tail and the
     * completed line both wrap. */
    tui_runtime_send(h->rt, tui_msg_window_size(30, 8));
    tui_runtime_flush(h->rt);

    harness_submit(h, "review");

    /* Drive a few steps MID-STREAM with no interleaved runtime flush
     * (the loop's one flush comes at the bottom of the batch): the
     * transcript print happens inside the step, so two steps can
     * print back-to-back before any flush. */
    for (int i = 0; i < 40; i++) {
        NmAgentState st = nm_chat_app_state(h->app);
        if (st != NM_AGENT_STREAMING && st != NM_AGENT_RUNNING_TOOL)
            break;
        int fd = app_fd(h->app);
        fd_set fds;
        struct timeval tv = { 0, 50 * 1000 };
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        select(fd + 1, &fds, NULL, NULL, &tv);
        harness_step_ack(h); /* prints internally, NO flush here */
    }
    tui_runtime_flush(h->rt);
    ASSERT_EQ(harness_drive(h, 500), 0);

    const char *out = harness_read(h);
    /* Each completed transcript line appears EXACTLY once in the
     * transcript sense (line-\r\n-terminated, not a frame row). The
     * long line is committed as ONE byte run: nacre no longer bakes a
     * width break into committed bytes (the terminal owns wrapping and
     * reflow), so there are no wrap fragments to count. */
    ASSERT_EQ(count_transcript_line(out, "## The others, for contrast"), 1u);
    /* The list item now carries inline spans (`history.c` is a code
     * span), so match its unstyled suffix. */
    ASSERT_EQ(count_transcript_line(out, " is next"), 1u);
    /* The whole logical line, once, intact across the forced width. */
    ASSERT_EQ(count_transcript_line(
                  out,
                  "First completed line long enough to wrap at the forced "
                  "terminal width several times over for sure here"),
              1u);
    /* No wrap fragment: the line's head is never its own row (with the
     * old width wrap it was, and "First completed line long enou" ended
     * a committed fragment). */
    ASSERT_EQ(count_transcript_line(out, "First completed line long enou"), 0u);
    /* No stale partial prefixes stranded as transcript lines: only
     * the completed full line exists, never an intermediate prefix
     * as its own \r\n-terminated line. */
    ASSERT_EQ(count_transcript_line(out, "## The others,"), 0u);
    ASSERT_EQ(count_transcript_line(out, "## The others"), 0u);
}

/* Regression (the 2026-09-16 report: "nacre/nevermore is making
 * linebreaks at terminal width"): reasoning streamed one SSE delta per
 * token, a fence body line split across deltas. Every line inside the
 * fence landed on its own transcript row, so
 *   nevermore -p opencode:go -m deepseek-v4.1-flash
 * printed as never/more/ /-/p/ open/code/: /go...
 *
 * Root cause: nm_chat_app_on_delta decided "the reasoning stream is
 * still live" with tui_transcript_stream_raw_len(...) > 0. A buffer
 * length is not a liveness signal — nacre's trim keeps the last
 * completed line (prev_off is part of the watermark), so the guard
 * stays true for the REST of the turn. Every content delta therefore
 * sent stream_end(reasoning), and stream_end on ANY stream runs
 * transcript_close_row — which closes the shared staging row. That is
 * invisible between rendered units (each unit already ends its own
 * row) but corrupts the byte-emitted path (an unlabeled fence's bytes
 * are staged incrementally and deliberately left row-open), so the
 * fence body broke at every delta:
 *   nevermore -p opencode:go -m deepseek-v4.1-flash
 * printed as never / more / " -" / p / open / code...
 *
 * The fix is an explicit per-turn flag (reasoning_open). The test
 * streams reasoning first (making the old guard true), then content
 * whose unlabeled fence body line is split across deltas, and asserts
 * the line survives as ONE row. */

static void test_fence_line_not_split_by_reasoning_stream_end(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    tui_runtime_send(h->rt, tui_msg_window_size(130, 30));
    tui_runtime_flush(h->rt);

    /* Reasoning must leave bytes RETAINED in its raw buffer, which is
     * what the old guard keyed on: the reference dump's reasoning ends
     * mid-line (the content phase starts before the line's newline
     * arrives), so the partial tail keeps raw_len > 0. */
    nm_chat_app_on_delta(NM_STREAM_REASONING,
                         "thinking about the Go toolchain", NULL, 0, NULL);
    tui_runtime_flush(h->rt);

    /* Content: the fence opener, then the body line split token by
     * token exactly as the reference dump's SSE does, then the
     * closer. Every one of these deltas is CONTENT while (under the
     * old logic) the reasoning stream still read as live. */
    const char *c[] = { "```\nnever", "more", " -", "p", " open",
                        "code", ":go -m deepseek", "-v4.1-flash",
                        "\n```\n" };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        nm_chat_app_on_delta(NM_STREAM_CONTENT, c[i], NULL, 0, NULL);
        tui_runtime_flush(h->rt);
    }

    /* The bug's signature: each fragment became its own committed ROW,
     * so the fence body read as never / more / " -" / p... The witness is
     * the committed bytes (the interlock reader): the whole line lands
     * ONCE, and no fragment lands as a line of its own. The record
     * coalesced the deltas into ONE content run carrying the fence: the
     * row never closed under it. */
    const char *out = harness_read(h);
    if (getenv("NM_DUMP_OUT")) {
        FILE *d = fopen(getenv("NM_DUMP_OUT"), "wb");
        if (d) {
            fwrite(out, 1, strlen(out), d);
            fclose(d);
        }
    }
    /* The bug's signature in the committed bytes: a fragment that ended
     * its own row. (This is one of the interlock reader's raw
     * assertions — the split is a fact about the rows nacre wrote, and
     * the record below states the same claim at the declaration level.) */
    ASSERT_TRUE(strstr(out, "```\r\nnever\r\nmore") == NULL);
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN,
                              "```\nnevermore -p opencode:go -m "
                              "deepseek-v4.1-flash\n```"));
}

/* The D10 echo guard: submit finalizes LIVE blocks and does NOT echo
 * the user line through the transcript, and finish_inline is the one
 * echo (a frame persist — the rendered input row is not CRLF-framed,
 * so it is not a transcript line). A second committed copy would be
 * exactly the 2026-09-13 double-print; count it zero. */
static void test_submit_echoes_once(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "unique-user-line");
    ASSERT_EQ(harness_drive(h, 500), 0);

    const char *out = harness_read(h);
    /* The line was echoed (frame-persisted) ... */
    ASSERT_TRUE(strstr(out, "unique-user-line") != NULL);
    /* ... but never as a committed transcript line (no double echo). */
    ASSERT_EQ(count_transcript_line(out, "unique-user-line"), 0u);
}

/* The status line is live chrome (spinner + gauge + separator rule), not
 * history: it must never be finalized into the transcript. The frame
 * finish_inline persists is the echoed prompt row ALONE — the chrome row
 * sits directly above it in the live frame, so finishing the whole frame
 * would strand a `--- -/- ---…` row in the transcript above every
 * submitted line. The tell is the bytes immediately before the echoed
 * row's prompt span: back-to-back erases (the composer's, then the
 * input's) with no spans between them — the chrome row is gone. Without
 * the fix the status row's spans stand between the two erases. */
static void test_submit_does_not_finalize_status_line(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "unique-user-line");
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* The status row is live chrome, not history: had finish_inline
     * persisted it, the gauge would stand in the RECORD above the echoed
     * line — one per submit. The record holds the echo and nothing that
     * came from the chrome, while the LIVE row still declares its gauge
     * (the frame's view composes the chrome after the transcript). */
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SUBMIT, "unique-user-line"));
    ASSERT_FALSE(rec_says(t, "-/- "));
    ASSERT_TRUE(status_has(h, "-/- "));
}

/* Regression: a /provider switch must resolve the NEW provider's key.
 * build_agent used to hand each agent app->api_key — the key resolved
 * once for the startup provider — so a switch carried the previous
 * provider's key (or, with no override, none at all) to the new
 * endpoint. */
static void test_provider_switch_resolves_new_provider_key(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    ASSERT_TRUE(chat_server_start(&sc) != NULL);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", sc.port);

    /* A keyed startup provider with its own key. */
    test_setenv("OPENROUTER_API_KEY", "sk-old-openrouter");
    AppHarness *h = harness_new("openrouter", "test-model", base);

    /* Switch to a different keyed provider carrying a different key. */
    test_setenv("OPENROUTER_API_KEY", "sk-new-or");
    harness_submit(h, "/provider openrouter");
    ASSERT_STR_EQ(nm_chat_app_provider(h->app), "openrouter");

    /* The next turn must authorize with the NEW provider's key. */
    harness_submit(h, "hi");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts),
                       "Authorization: Bearer sk-new-or") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "sk-old-openrouter") == NULL);

    harness_free(h);
    chat_server_stop(&sc);
    test_unsetenv("OPENROUTER_API_KEY");
    test_unsetenv("OPENROUTER_API_KEY");
}

/* The app installs its per-stream highlighter state as the
 * transcript's user_data, so a labeled fence body streamed through the
 * app's own delta path carries token colors (keyword Pink, number
 * Orange) — in the TIER the app resolved. Both are driven here: the
 * truecolor harness gets the spec's hexes, the 16-color one the spec's
 * palette slots, which is the property the render state's depth exists
 * for. */
static void test_fence_body_tokens_highlighted_through_app(void)
{
    AppHarness *h = harness_new_rgb("ollama:local", "test-model", NULL);
    tui_runtime_send(h->rt, tui_msg_window_size(130, 30));
    tui_runtime_flush(h->rt);

    row_log_reset();
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "```c\n", NULL, 0, NULL);
    tui_runtime_flush(h->rt);
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "int x = 42;\n", NULL, 0, NULL);
    tui_runtime_flush(h->rt);
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "```\n", NULL, 0, NULL);
    tui_runtime_flush(h->rt);

    harness_read(h); /* drain, so the next read is the 16-color turn's */
    /* The token's style is the ROLE the renderer declares (keyword Pink,
     * number Orange), resolved in the truecolor tier the harness pinned;
     * the sequence nacre emits for it is nacre's to spell. */
    ASSERT_TRUE(row_log_ok());
    int kw = nm_row_log_find(&g_row_log, "int");
    ASSERT_TRUE(kw >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)kw,
                                    nm_attr_hl_keyword(NM_COLOR_RGB)));
    int num = nm_row_log_find(&g_row_log, "42");
    ASSERT_TRUE(num >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)num,
                                    nm_attr_hl_number(NM_COLOR_RGB)));

    harness_free(h);

    /* The same stream on a 16-color terminal: the palette slots, and no
     * 24-bit sequence anywhere. */
    AppHarness *h16 = harness_new("ollama:local", "test-model", NULL);
    tui_runtime_send(h16->rt, tui_msg_window_size(130, 30));
    tui_runtime_flush(h16->rt);

    row_log_reset();
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "```c\n", NULL, 0, NULL);
    tui_runtime_flush(h16->rt);
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "int x = 42;\n", NULL, 0, NULL);
    tui_runtime_flush(h16->rt);
    nm_chat_app_on_delta(NM_STREAM_CONTENT, "```\n", NULL, 0, NULL);
    tui_runtime_flush(h16->rt);

    harness_read(h16);
    /* The same roles in the 16-color tier: the app resolved the tier, so
     * the colours it ASKED for are the palette's — an ANSI16 TuiColor,
     * never an RGB one. That is our decision, and it is what makes "a
     * 16-color terminal never sees 24-bit" true without asserting it
     * about nacre's encoder. */
    ASSERT_TRUE(row_log_ok());
    kw = nm_row_log_find(&g_row_log, "int");
    ASSERT_TRUE(kw >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)kw,
                                    nm_attr_hl_keyword(NM_COLOR_16)));
    num = nm_row_log_find(&g_row_log, "42");
    ASSERT_TRUE(num >= 0);
    ASSERT_TRUE(nm_row_log_has_attr(&g_row_log, (size_t)num,
                                    nm_attr_hl_number(NM_COLOR_16)));
    ASSERT_TRUE(nm_attr_hl_keyword(NM_COLOR_16).fg.type == TUI_COLOR_ANSI16);
    ASSERT_TRUE(nm_attr_hl_number(NM_COLOR_16).fg.type == TUI_COLOR_ANSI16);
}

/* Phase-sequential reasoning then content: both commit, in that order,
 * on their own streams. */
static void test_reasoning_and_content_commit_in_order(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"\","
            "\"reasoning_content\":\"first thought\\n\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"final words\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "order");
    ASSERT_EQ(harness_drive(h, 500), 0);

    const char *out = harness_read(h);
    const char *r = strstr(out, "first thought");
    const char *c = strstr(out, "final words");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(c);
    ASSERT_TRUE(r < c);
}

/* End-to-end: the blank line the model wrote after a table reaches the
 * transcript as its own row — the block carries the line and the box
 * renderer draws it (the separator is content, not a dropped verdict). */
static void test_table_blank_line_renders(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"| Region | 2025 |\\n| ------ | ---: |\\n| North | 1234 |\\n\\n"
            "After the table.\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "table please");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* The box and the paragraph are the RENDERER's rows (the row log):
     * the corner the box closes with, then the paragraph, with the
     * box's own blank between them. */
    int corner = nm_row_log_find(&g_row_log, "\xe2\x94\x98");
    int after = nm_row_log_find(&g_row_log, "After the table.");
    ASSERT_TRUE(row_log_ok());
    ASSERT_TRUE(corner >= 0);
    ASSERT_TRUE(after > corner);
    ASSERT_TRUE(row_log_blanks_between(corner, after) >= 1);
}

/* End-to-end: a standalone image line followed by a BLANK line and more
 * prose (the blank reaches the classifier — it is interior, only a
 * run's trailing newlines are held back). The blank rides the image
 * block (so it is a row) and the reference still parses out of the
 * block's whole text: the marker keeps its dims, never "no source". */
static void test_image_followed_by_a_blank_still_parses(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"Before it.\\n\\n"
            "![pic](data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAEAAAAAg)"
            "\\n\\nAfter it.\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "draw something");
    ASSERT_EQ(harness_drive(h, 500), 0);

    harness_probe(h, NULL);

    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "Before it.") != NULL);
    ASSERT_TRUE(strstr(out, "After it.") != NULL);
    /* the reference parsed: the marker names the alt, the format and
     * the size (had the block's blank line confused the parse, the
     * marker would read "no source") */
    ASSERT_TRUE(strstr(out, "pic") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "no source") == NULL);
    ASSERT_TRUE(strstr(out, "iVBORw0KGgo") == NULL);
    /* and the block's own blank line is a row: the marker's row is
     * followed by an empty one (the renderer's rows, not a byte scan) */
    int marker = nm_row_log_find(&g_row_log, "pic");
    ASSERT_TRUE(row_log_ok());
    ASSERT_TRUE(marker >= 0);
    ASSERT_TRUE(row_log_blank((size_t)marker + 1));
}

/* End-to-end: a table row immediately followed by a fence line (no blank
 * between — legal markdown). The container's open verdict is a block
 * boundary, so the box commits BEFORE the fence's lines: the transcript
 * order is the wire's order. (This pins the nacre revision too: an older
 * nacre froze only the pending line there, and the fence landed first.) */
static void test_table_then_fence_keeps_wire_order(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"| a | b |\\n| - | - |\\n| c | d |\\n```c\\ncode here\\n```\\n\\n"
            "after the fence\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "table then code");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    /* the table's box, then the fence, then the prose — never inverted,
     * and the fence's lines are not table cells. All three are the
     * renderer's declared rows (the row log). */
    int box = nm_row_log_find(&g_row_log, "\xe2\x94\x98"); /* the box */
    int fence = nm_row_log_find(&g_row_log, "```c");
    int after = nm_row_log_find(&g_row_log, "after the fence");
    ASSERT_TRUE(row_log_ok());
    ASSERT_TRUE(box >= 0);
    ASSERT_TRUE(fence > box);
    ASSERT_TRUE(after > fence);
}

/* End-to-end: an image data URI streamed from a canned SSE round
 * degrades to the marker through the full chat_app stack (the test
 * terminal answers no probe, so the profile resolves conservative) —
 * and the payload NEVER lands in the captured output. */
static void test_image_data_uri_degrades_to_marker(void)
{
    NmTsRound rr = {
        .close_after_reply = 1,
        .reply =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":"
            "\"![pic](data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAEAAAAAg)"
            "\\n\\n\"}}]}\n\n"
            "data: [DONE]\n\n"
    };
    NmTsServer *ts = pump_start(&rr, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "draw something");
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* The tmpfile terminal never answers the probe; the real loop's
     * tick would resolve it at the 250 ms deadline — do the verdict
     * by hand and flush once more, which is exactly what that tick
     * does (the held image batch then commits as the marker). */
    harness_probe(h, NULL);

    const char *out = harness_read(h);
    /* the marker: alt, format, dims, reason */
    ASSERT_TRUE(strstr(out, "pic") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "no graphics support") != NULL);
    /* the payload and the transport never appear (the probe's own
     * query is _Gi=..., not the transmit form) */
    ASSERT_TRUE(strstr(out, "iVBORw0KGgo") == NULL);
    ASSERT_TRUE(strstr(out, "\x1b_Ga=T") == NULL);
}

/* ---------------------------------------------------------------- */
/* Config write-back: the runtime shadow                          */
/* ---------------------------------------------------------------- */

/* A runtime change lands in the shadow file and reports where it went.
 * The user config file's bytes are never touched — the app writes
 * exactly one file. */
static void test_config_runtime_change_writes_shadow(void)
{
    pin_cfg_paths("write");
    write_file_at(g_cfg_user, "model.ollama:local = from-user\n");

    AppHarness *h = harness_new("ollama:local", "from-user", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config set rounds 7");
    ASSERT_TRUE(strstr(harness_read(h), "config: rounds = 7") != NULL);
    ASSERT_TRUE(strstr(harness_read(h), "saved to the session shadow") !=
                NULL);

    harness_submit(h, "/config set reasoning_echo on");
    /* `on` is the pre-granularity spelling of `all`, and the value is
     * reported (and persisted) canonically. */
    ASSERT_TRUE(strstr(harness_read(h), "config: reasoning_echo = all") != NULL);

    /* credits_ttl is a duration in ms like every time-valued key: a
     * real window round-trips, a sub-second one is refused (it is a
     * balance-fetch cadence — the app's failed-attempt backoff is the
     * window itself). */
    harness_submit(h, "/config set credits_ttl 2000");
    ASSERT_TRUE(strstr(harness_read(h), "config: credits_ttl = 2000") != NULL);
    harness_submit(h, "/config set credits_ttl 300");
    ASSERT_TRUE(strstr(harness_read(h),
                       "config: credits_ttl: invalid value '300'") != NULL);

    /* The shadow holds the normalized value (one canonical spelling per
     * key: `on` -> `all` here, `TRUE` -> `on` for a bool key). */
    ASSERT_STR_EQ(cfg_read_shadow(),
                  "rounds = 7\nreasoning_echo = all\ncredits_ttl = 2000\n");
    /* The user file is byte-identical: the app wrote exactly one file. */
    ASSERT_TRUE(cfg_file_present(g_cfg_user));
    ASSERT_STR_EQ(cfg_user_bytes(), "model.ollama:local = from-user\n");

    nm_config_free(cfg);
}

/* The turn mode through /config: the vendors' alias spellings report —
 * and persist — as the canon, like every other echo mode. */
static void test_config_reasoning_echo_turn_alias_persists_canon(void)
{
    pin_cfg_paths("echo-turn");
    write_file_at(g_cfg_user, "model.ollama:local = from-user\n");

    AppHarness *h = harness_new("ollama:local", "from-user", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config set reasoning_echo current-turn");
    ASSERT_TRUE(strstr(harness_read(h),
                       "config: reasoning_echo = turn") != NULL);
    /* The shadow holds the canon, not the alias the user typed. */
    ASSERT_STR_EQ(cfg_read_shadow(), "reasoning_echo = turn\n");
    /* The live agent resolves it (nothing frozen yet: no trace sent). */
    ASSERT_EQ(nm_agent_reasoning_echo(nm_chat_app_agent(h->app)),
              NM_REASONING_ECHO_TURN);
    ASSERT_EQ(nm_agent_reasoning_echo_frozen(nm_chat_app_agent(h->app)), 0);

    nm_config_free(cfg);
}

/* Environment pins the run: the change still lands in the shadow (that
 * is the file's meaning), and the report says it is inert. */
static void test_config_env_pin_is_reported(void)
{
    pin_cfg_paths("envpin");
    test_setenv("NEVERMORE_MAX_ROUNDS", "9");

    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_EQ(nm_agent_max_rounds(nm_chat_app_agent(h->app)), 9);

    harness_submit(h, "/config set rounds 3");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "NEVERMORE_MAX_ROUNDS pins this run") != NULL);
    /* Persisted anyway: the shadow is what the user typed. */
    ASSERT_STR_EQ(cfg_read_shadow(), "rounds = 3\n");
    /* The live agent still honors the environment (the env layer is
     * above the shadow, so the command's value is inert this run). */
    ASSERT_EQ(nm_agent_max_rounds(nm_chat_app_agent(h->app)), 9);

    nm_config_free(cfg);
    harness_free(h);
    test_unsetenv("NEVERMORE_MAX_ROUNDS");
}

/* /config reports provenance; /config reset drops shadow lines. */
static void test_config_command_reports_and_resets(void)
{
    pin_cfg_paths("report");
    write_file_at(g_cfg_user, "model.ollama:local = from-user\n");

    AppHarness *h = harness_new("ollama:local", "from-user", NULL);
    NmConfig *cfg = cfg_for(h);

    /* "! id" is the exact-set path (the id need not be in the catalog).
     * The model is persisted per provider: `model.<provider>`. */
    harness_submit(h, "/model ! from-user");
    ASSERT_STR_EQ(cfg_read_shadow(), "model.ollama:local = from-user\n");

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, g_cfg_user) != NULL);
    ASSERT_TRUE(strstr(out, g_cfg_shadow) != NULL);
    /* model resolves to the shadow (just set); rounds has no layer. */
    ASSERT_TRUE(strstr(out, "(session shadow)") != NULL);
    ASSERT_TRUE(strstr(out, "(built-in default)") != NULL);
    /* The duration keys show their built-in defaults too (the stream
     * inactivity and run_command budgets are ordinary keys now). The
     * leading spaces pin the `timeout` ROW (not a *_timeout key). */
    ASSERT_NOT_NULL(strstr(out, "  timeout "));
    ASSERT_NOT_NULL(strstr(out, "run_command_timeout"));

    harness_submit(h, "/config reset model.ollama:local");
    ASSERT_TRUE(strstr(harness_read(h),
                       "config: model.ollama:local reset") != NULL);
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    /* Resetting all removes the file. */
    harness_submit(h, "/model ! from-user");
    ASSERT_TRUE(cfg_file_present(g_cfg_shadow));
    harness_submit(h, "/config reset all");
    ASSERT_TRUE(strstr(harness_read(h), "config: all keys reset") != NULL);
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    nm_config_free(cfg);
}

/* The text from `needle` to the end of its line (a trailing CR
 * trimmed), or NULL. Every row is one line, so a row's layer is
 * asserted on its OWN line — a whole-transcript strstr could match
 * another row's. The bytes BEFORE the needle are not used: the TUI
 * repaints frames around a live row, so its line start is not the row's
 * start. Caller frees. */
static char *config_row_line(const char *text, const char *needle)
{
    const char *p = strstr(text, needle);
    if (!p)
        return NULL;
    const char *end = strchr(p, '\n');
    if (!end)
        end = p + strlen(p);
    while (end > p && (end[-1] == '\r' || end[-1] == '\n'))
        end--;
    size_t n = (size_t)(end - p);
    char *line = malloc(n + 1);
    if (!line)
        return NULL;
    memcpy(line, p, n);
    line[n] = '\0';
    return line;
}

/* The /config row for the ACTIVE provider's model is the SCOPED spelling
 * — there is no plain `model` row — and it names the run-level override
 * when one pins this provider. */
static void test_config_shows_the_pinned_model(void)
{
    pin_cfg_paths("pinned");
    write_file_at(g_cfg_user, "model.ollama:local = from-user\n");
    test_setenv("NEVERMORE_MODEL", "from-env");

    AppHarness *h = harness_new("ollama:local", "from-env", NULL);
    NmConfig *cfg = cfg_for(h);
    nm_config_bind_model(cfg, NULL);

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    char *row = config_row_line(out, "  model.ollama:local ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "from-env") != NULL);
    ASSERT_TRUE(strstr(row, "(env)") != NULL);
    free(row);
    /* The plain spelling is not a row (and not a key). */
    ASSERT_NULL(config_row_line(out, "  model "));

    test_unsetenv("NEVERMORE_MODEL");
    nm_config_free(cfg);
}

/* The /config table separates the two kinds of "no layer set it": a key
 * WITH a built-in default names that layer, and a key with NONE
 * (`temperature`, `max_tokens`, an unset `model`) reads `-` with
 * `unset`. One row spelling (config_row over an nm_config_view) means
 * the same fact cannot read two ways in two places. */
static void test_config_rows_separate_unset_from_a_default(void)
{
    pin_cfg_paths("rowunset");
    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config");
    const char *out = harness_read(h);

    /* `provider` HAS a built-in default: its row names the layer. */
    char *row = config_row_line(out, "  provider ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "ollama:local") != NULL);
    ASSERT_TRUE(strstr(row, "(built-in default)") != NULL);
    free(row);

    /* The sampling knobs have none: `-` and `unset`, never a claimed
     * compiled-in value. */
    row = config_row_line(out, "  temperature ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "(unset)") != NULL);
    ASSERT_NULL(strstr(row, "built-in default"));
    free(row);

    row = config_row_line(out, "  max_tokens ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "(unset)") != NULL);
    ASSERT_NULL(strstr(row, "built-in default"));
    free(row);

    /* The model memory is the same: no layer, no default, no id. Its
     * row is the scoped spelling — the only one there is. */
    row = config_row_line(out, "  model.ollama:local ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "(unset)") != NULL);
    free(row);

    nm_config_free(cfg);
}

/* The /config row for the reasoning echo: the STORE's value, and
 * nothing else — the built-in default (`all`) when no layer sets the
 * key, the user's own value when it does. (The override path is
 * covered by test_agent_reasoning_echo_user_overrides_the_default.) */
static void test_config_shows_the_store_value_for_the_reasoning_echo(void)
{
    pin_cfg_paths("storevalue");
    AppHarness *h = harness_new("opencode:go", "deepseek-v4.1-flash", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(strstr(out, "reasoning_echo"));
    ASSERT_NOT_NULL(strstr(out, "reasoning_echo       all"));
    /* No provider layer any more: the row is the store's value. */
    ASSERT_NULL(strstr(out, "(provider default)"));

    nm_config_free(cfg);
}

/* A model pick is remembered PER PROVIDER: /model writes
 * `model.<provider>`, a switch re-resolves for the new provider (no
 * memory = the ask, never the previous provider's id), and switching
 * back restores it. */
static void test_model_memory_is_per_provider(void)
{
    pin_cfg_paths("scopedmodel");
    write_file_at(g_cfg_user, "provider = ollama:local\n");

    AppHarness *h = harness_new("ollama:local", "m1", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "m1");

    /* The pick lands under the ACTIVE provider's scoped spelling. */
    harness_submit(h, "/model ! m2");
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "m2");
    ASSERT_STR_EQ(cfg_read_shadow(), "model.ollama:local = m2\n");

    /* A provider with no memory for this model: the switch lands on the
     * ask (no model), not the previous provider's id. */
    harness_submit(h, "/provider openrouter");
    ASSERT_STR_EQ(nm_chat_app_provider(h->app), "openrouter");
    ASSERT_NULL(nm_chat_app_model(h->app));
    ASSERT_TRUE(strstr(harness_read(h),
                       "no model for provider 'openrouter'") != NULL);

    /* Back to ollama:local: the memory restores the id. */
    harness_submit(h, "/provider ollama:local");
    ASSERT_STR_EQ(nm_chat_app_provider(h->app), "ollama:local");
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "m2");

    nm_config_free(cfg);
}

/* A send with no model for the provider is refused BEFORE the echo: the
 * line never looks delivered and the input is left for a retry after
 * /model. */
static void test_send_without_model_is_refused(void)
{
    AppHarness *h = harness_new("ollama:local", NULL, NULL);
    ASSERT_NULL(nm_chat_app_model(h->app));

    /* The startup notice says how to set one. */
    ASSERT_TRUE(strstr(harness_read(h),
                       "no model for provider 'ollama:local'") != NULL);

    /* A plain send is refused: the agent stays idle and the input is
     * NOT cleared (submit's echo/clear never ran). */
    harness_submit(h, "hello");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "hello");

    /* Slash commands still run: /model sets one (clear the refused
     * buffer first — the point of leaving it was the retry). */
    tui_textinput_clear(nm_chat_app_textinput(h->app));
    harness_submit(h, "/model ! m1");
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "m1");
}

/* A provider that needs a key and has none configured warns BEFORE the
 * turn — the post-401 hint's preflight twin. The test is the key seam
 * (nm_provider_api_key), so a ~/.authinfo entry counts as configured. */
static void test_missing_key_preflight_warns(void)
{
    test_unsetenv("OPENROUTER_API_KEY");
    test_unsetenv("OLLAMA_API_KEY");
    test_unsetenv("OPENROUTER_API_KEY");

    /* A keyless provider (the local daemon) never warns. */
    AppHarness *h0 = harness_new("ollama:local", "m", NULL);
    ASSERT_TRUE(strstr(harness_read(h0), "needs an API key") == NULL);

    /* Switching to a keyed provider with no key: the note names the env
     * var and the authinfo machine. */
    harness_submit(h0, "/provider openrouter");
    const char *out = harness_read(h0);
    ASSERT_TRUE(strstr(out, "needs an API key") != NULL);
    ASSERT_TRUE(strstr(out, "OPENROUTER_API_KEY") != NULL);
    ASSERT_TRUE(strstr(out, "openrouter.ai") != NULL);
    harness_free(h0);

    /* With the key configured, the same provider is quiet. */
    test_setenv("OPENROUTER_API_KEY", "sk-x");
    AppHarness *h1 = harness_new("openrouter", "m", NULL);
    ASSERT_TRUE(strstr(harness_read(h1), "needs an API key") == NULL);
    harness_free(h1);
    test_unsetenv("OPENROUTER_API_KEY");
}

/* The popup no longer blocks on a wire catalog: /model returns at once
 * with a note, the event loop drives the fetch, and the popup opens
 * when it lands — here with the static fallback, because the peer never
 * answers and the fetch's own deadline ends it. The point is the ORDER:
 * the note (and a live render) happen before any round trip. */
static void test_model_popup_does_not_block_on_a_wire_catalog(void)
{
    /* A listening socket that is never accepted: the connect completes
     * (the kernel's backlog), the request goes out, nothing comes back
     * — a guaranteed PENDING. */
    int port;
    int lfd = server_bind(&port);
    ASSERT_TRUE(lfd >= 0);

    AppHarness *h = harness_new_port("openrouter", "~openai/gpt-astra-latest", port);

    harness_submit(h, "/model");
    /* /model returned WITHOUT the popup: the fetch is in flight and the
     * UI is live (the note, not a frozen frame). */
    ASSERT_TRUE(rec_says(rec(h), "loading the openrouter"));
    ASSERT_FALSE(popup_has(h, "GPT Astra"));

    /* A few event-loop turns: the connect lands and the request goes
     * out. Still nothing to show. */
    for (int i = 0; i < 5 && app_waiting(h->app); i++)
        harness_event_once(h, 10);
    ASSERT_FALSE(popup_has(h, "GPT Astra"));

    /* The peer never answers: the fetch's own INACTIVITY budget (5 s
     * of silence on the fake clock) ends it, and the popup opens with
     * the built-in list. */
    nm_test_clock_advance_ms(5100);
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    ASSERT_EQ(harness_pump_catalog(h, 50), 0);
    ASSERT_TRUE(rec_says(rec(h),
                         "could not load the live openrouter catalog"));
    ASSERT_TRUE(popup_has(h, "aion-labs/aion-2.0"));

    harness_free(h);
    close(lfd);
}

/* A landing the LOOP drove is painted by the loop's own batch flush:
 * every dispatch (stdin, an fd, a tick, a verdict) is one update, and
 * the loop flushes the batch it dispatched — so no wake is owed. What
 * the app guarantees, and what the old /model bug failed, is that the
 * landing COMPLETES inside the dispatch: the model carries the note and
 * the view declares the picker before any flush, and one flush delivers
 * what the dispatch produced. nacre's own suite pins the loop's cadence
 * (an idle iteration delivers nothing); this pins the app half on both
 * platforms, where the old test could only read the POSIX self-pipe. */
static void test_model_popup_landing_is_one_dispatch_and_one_paint(void)
{
    /* The never-answering listener, as above: the connect lands in the
     * backlog, the request goes out, and only the fetch's own deadline
     * — the fake clock, not the wire — ends it. */
    int port;
    int lfd = server_bind(&port);
    ASSERT_TRUE(lfd >= 0);

    AppHarness *h =
        harness_new_port("openrouter", "~openai/gpt-astra-latest", port);

    harness_submit(h, "/model");
    ASSERT_TRUE(strstr(harness_read(h), "loading the openrouter") != NULL);
    for (int i = 0; i < 5 && app_waiting(h->app); i++)
        harness_event_once(h, 10);

    /* The landing, inside the tick dispatch, with NOTHING flushing: the
     * note is not on the terminal yet... */
    nm_test_clock_advance_ms(5100);
    nm_chat_app_tick(h->app);
    ASSERT_TRUE(strstr(harness_read(h), "could not load") == NULL);

    /* ... and the dispatch already finished the landing: the view
     * declares the picker, so the batch's one flush is all it takes.
     * A landing that woke instead of completing inside the dispatch
     * would fail this — the wake only schedules a later paint, it does
     * not make the model whole. */
    (void)render_frame(h);
    ASSERT_TRUE(popup_has(h, "aion-labs/aion-2.0"));

    tui_runtime_flush(h->rt);
    ASSERT_TRUE(rec_says(rec(h),
                         "could not load the live openrouter catalog"));
    (void)render_frame(h);
    ASSERT_TRUE(popup_has(h, "aion-labs/aion-2.0"));

    harness_free(h);
    close(lfd);
}

/* A canned catalog round's reply: 200 + JSON, computed Content-Length
 * (the client must read the body to its last byte — the canned server's
 * house rule). The buffer is file-scope: one catalog test runs at a
 * time, and the round borrows it for its life. */
static char g_catalog_reply[72 * 1024];

static void catalog_json(const char *body)
{
    snprintf(g_catalog_reply, sizeof(g_catalog_reply),
             "HTTP/1.1 200 OK\r\n"
             "Connection: close\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %zu\r\n"
             "\r\n"
             "%s",
             strlen(body), body);
}

/* /model <exact id> is a key handler too — the same UI thread the
 * /provider switch froze on (BUG 1, in the /model dress). The id is
 * validated against the CACHED catalog, never the blocking drive: an
 * id only a wire catalog carries is not refused, it opens the picker
 * with the text as the query and the fetch lands async. So the command
 * returns BEFORE any round trip and the active model is untouched —
 * while the blocking drive would have found the id (the canned server
 * answers with it) and set it inline. */
static void test_model_exact_id_never_fetches_on_the_ui_thread(void)
{
    /* The canned catalog: ONE id the shipped static table does not
     * carry. The 200 ms hold the thread needed is the pump's own
     * determinism now — the reply arms only on a pump pass, and this
     * test never pumps: the fetch is in flight because nothing has
     * answered it, not because a sleep says so. */
    catalog_json("{\"data\":[{\"id\":\"wire-only-model\"}]}");
    static const NmTsRound rs[] = {
        { .reply = g_catalog_reply, .close_after_reply = 1 },
    };
    NmTsServer *ts = pump_start(rs, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    harness_submit(h, "/model wire-only-model");

    /* Returned with the fetch still in flight: no inline set, and the
     * note says the picker is on its way. */
    ASSERT_STR_EQ(nm_chat_app_model(h->app), "test-model");
    ASSERT_TRUE(strstr(harness_read(h),
                       "loading the ollama:local model catalog") != NULL);
}

/* The TUI WARMS the active provider's catalog in the BACKGROUND
 * (main.c -> nm_chat_app_warm_catalog): the gauge's denominator is
 * catalog metadata resolved at the point of use from `models_cached`
 * (agent.c's model_entry), so it needs a warm — and the /model picker
 * cannot be the only warm site, because the model id is PERSISTED (the
 * config shadow), so a session that never opens the picker reads the
 * catalog cold. That was the reported bug's remaining half: after the
 * point-of-use fix, `11k/-` against the live row
 * still lasted the whole session — the static fallback is one row,
 * and nothing else had warmed the cache.
 *
 * The warm is silent and shows nothing (it is the gauge's, not the
 * user's): it fills the provider cache and the frame moves with it, no
 * push and no rebuild. The prompt's vision clause is NOT resolved here
 * — it is settled at the first turn, from the warm cache, before the
 * first request exists (agent.c's apply_vision_clause); this test's
 * subject is the gauge.
 *
 * REGISTERED LAST (see main): provider catalogs are process-global, so
 * the live commit this test makes is visible to every test after it —
 * it would replace the static fallback those tests pin. */
static void test_startup_warm_fills_the_gauge_without_a_popup(void)
{
    /* The warm is gated on the unbidden-fetch knob (it is traffic the
     * user did not ask for), so lift the suite's pin for this one test
     * — the production default. LAST test, so nothing
     * after it can read the unpinned state, and the pin's own tripwire
     * (test_offline_catalog_is_pinned) already ran first. */
    test_unsetenv("NM_NO_UNBIDDEN_FETCH");

    /* The canned ollama:cloud verbose catalog: ONE id the shipped
     * static table does not carry, in the "models" array (the verbose
     * parse reads that key for the window). */
    catalog_json("{\"object\":\"list\",\"data\":[{\"id\":"
                 "\"wire-only-model\"}],"
                 "\"models\":[{\"slug\":\"wire-only-model\","
                 "\"display_name\":\"Wire Only\","
                 "\"context_window\":1048576,"
                 "\"input_modalities\":[\"text\"]}]}");
    static const NmTsRound rs[] = {
        { .reply = g_catalog_reply, .close_after_reply = 1 },
    };
    NmTsServer *ts = pump_start(rs, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:cloud", "wire-only-model", nm_ts_port(ts));

    /* Cold: the static fallback does not carry the id, so the limit is
     * honestly unknown. */
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "-/- ", nm_color_gauge(NM_COLOR_16)));

    /* main.c's call, verbatim (the harness sets the endpoint after the
     * runtime, so the warm is explicit here as it is there). */
    nm_chat_app_warm_catalog(h->app);

    /* In flight and still silent: no popup, no line. */
    ASSERT_FALSE(popup_has(h, "Wire Only"));
    ASSERT_FALSE(rec_says(rec(h), "catalog"));

    /* It lands and fills the cache: the gauge resolves the new row on
     * the spot. */
    ASSERT_EQ(harness_pump_catalog(h, 50), 0);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "-/1M ", nm_color_gauge(NM_COLOR_16)));

    /* Still nothing said, and still no popup: the fetch is the gauge's. */
    ASSERT_FALSE(popup_has(h, "Wire Only"));
    ASSERT_FALSE(rec_says(rec(h), "catalog"));

    /* A second warm is a no-op (the catalog is cached; nothing
     * refetches). */
    nm_chat_app_warm_catalog(h->app);
    ASSERT_EQ(harness_pump_catalog(h, 50), 0);

    harness_free(h);
    pump_stop(ts);
    /* Restore the suite's pin (harmless — this is the last test — but
     * the process should leave the world as it found it). */
    test_pin_offline_catalog();
}

/* ---------------------------------------------------------------- */
/* The tool phase vs a catalog fetch in flight                        */
/* ---------------------------------------------------------------- */

/* A catalog fetch borrows the app's ONE primary source slot (the
 * agent's source when it has one, else the catalog's wait target). The
 * tool phase now has a source of its own (the worker's response pipe),
 * and between calls (the announce gap, a finished/failed exec) there is
 * none. A step loop that asked the APP for its source could read the
 * catalog's socket, take it for "the agent is waiting on I/O" and end
 * the loop before the tool ran.
 *
 * The stall was TOTAL, not a delay: with no source and no deadline,
 * nothing else ever stepped the agent again — the turn waited for the
 * catalog to land, and the landing did not resume it. The reported
 * shape ("a tool cannot run unless the catalog has been loaded") is
 * this: the warm's fetch is in flight for the first turns of a
 * session, and the turn that calls a tool in that window dies.
 *
 * The script below answers the CHAT and HOLDS the catalog request, so
 * the fetch stays in flight for the whole turn — the state the stall
 * needs (the fetch's own deadline is the fake clock's, which does not
 * move here). */
/* The chat's two canned rounds: the tool call, then the answer. */
static const char *const g_held_chat_sse[2] = {
    "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
    "\"id\":\"call_1\",\"type\":\"function\",\"function\":"
    "{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"" FIXTURE_PATH
    "\\\"}\"}}]}}]}\n\n"
    "data: [DONE]\n\n",
    "data: {\"choices\":[{\"delta\":{\"content\":\"all done\"}}]}\n\n"
    "data: [DONE]\n\n"
};

/* The tool runs while the catalog fetch is in flight. */
static void test_tool_runs_while_a_catalog_fetch_is_in_flight(void)
{
    /* The fixture the tool reads (removed first: a stale file from an
     * earlier run would be read instead). */
    remove(FIXTURE_PATH);
    FILE *f = fopen(FIXTURE_PATH, "wb");
    ASSERT_NOT_NULL(f);
    fputs("the quick brown fox\n", f);
    fclose(f);

    /* The script: the catalog's GET is HELD - read, then PARKED (no
     * reply, no close, the slot freed) - while the chat's POSTs get
     * their rounds. Round 0 is the GET's (the warm fires before the
     * turn), the last round repeats for a third chat request. */
    char *chat_tool = nm_ts_sse_chunked(g_held_chat_sse[0], 0);
    char *chat_done = nm_ts_sse_chunked(g_held_chat_sse[1], 0);
    ASSERT_NOT_NULL(chat_tool);
    ASSERT_NOT_NULL(chat_done);
    NmTsRound rs[3] = {
        { .action = NM_TS_HOLD },
        { .reply = chat_tool, .close_after_reply = 1 },
        { .reply = chat_done, .close_after_reply = 1 },
    };
    NmTsServer *ts = pump_start(rs, 3);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("ollama:local", "test-model", nm_ts_port(ts));

    /* main.c's warm, verbatim: the fetch is in flight while the turn
     * runs. The warm is gated on the unbidden-fetch knob, so lift the
     * suite's pin for it — and put the pin back BEFORE the first
     * assertion, so a failed assert cannot leave it off for the tests
     * after this one (they would then dial the real provider). */
    test_unsetenv("NM_NO_UNBIDDEN_FETCH");
    nm_chat_app_warm_catalog(h->app);
    /* PARK the catalog's GET before the turn dials: the pump's one
     * connection slot takes ONE accept per pass, so two connects
     * completing in the same dispatch (the fetch's and the agent's)
     * would displace each other — the displaced one closes over its
     * unread request, an RST the surviving side then eats. The thread
     * this replaces never had the window (the holder kept the GET in
     * its own thread while the accept loop kept taking connections);
     * the pump says it deterministically instead: drive until the GET
     * completed its round and parked, THEN submit. */
    for (int i = 0; i < 100 && nm_ts_requests(ts) < 1; i++) {
        if (app_waiting(h->app))
            harness_event_once(h, 10);
        tui_runtime_flush(h->rt);
    }
    ASSERT_EQ(nm_ts_requests(ts), 1);
    /* The fetch is in flight: its socket is the wait set's only entry
     * (the agent is idle, no job runs). */
    NmSource only[TUI_IO_SOURCE_MAX];
    int in_flight =
        nm_chat_app_interest(h->app, only, TUI_IO_SOURCE_MAX) == 1;

    harness_submit(h, "read it");
    /* The EVENT-LOOP drive, not the plain one: the plain drive steps
     * on every iteration, and a step is the only thing that can move
     * the tool phase (it has no deadline) — so the plain drive walks
     * straight past the stall this test is about. */
    int drove = harness_drive_events(h, 10000);
    test_pin_offline_catalog();

    ASSERT_TRUE(in_flight);
    /* The turn ran to its end: the tool ran, and the answer landed. */
    ASSERT_EQ(drove, 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, "all done"));

    harness_free(h); /* frees the fetch: its parked connection closes */
    pump_stop(ts);
    free(chat_tool);
    free(chat_done);
    remove(FIXTURE_PATH);
}

/* ---------------------------------------------------------------- */
/* The fetch's deadline bounds the RESPONSE, not the connect         */
/* ---------------------------------------------------------------- */

/* A BLACK-HOLED address (RFC 5737's TEST-NET-1: reserved, routed
 * nowhere): the connect is sent and never answered, so the fetch stays
 * in its CONNECT phase for as long as the transport's own budget says.
 * It is the one way to hold a fetch in that phase on EVERY platform —
 * a listener with a full accept queue is a Linux-shaped trick (the
 * queue's depth is the kernel's, and macOS accepts the next connect
 * instead of dropping it, which let the fetch's request go out and
 * ended the phase early).
 *
 * The address is unroutable, so nothing answers it and nothing is
 * left behind: no listener, no filler, no child. */
#define NM_BLACK_HOLE_HOST "192.0.2.1"

/* The catalog fetch's per-request deadline (openai_client.c) is the
 * RESPONSE bound — "a peer that answers the connection and then never
 * sends the response" — and it is armed the moment the request goes on
 * the wire. It used to be armed at nm_fetch_begin, which silently
 * overrode the transport's own budgets for the connect walk
 * (`connect_timeout`, per address) and the TLS handshake
 * (`handshake_timeout`): a 2 s constant over a 10 s handshake budget.
 * A cold connect — an address budget burned on a black-holed address,
 * a slow TLS handshake — then failed the fetch BEFORE the peer had
 * been asked anything, and the background warm has no retry, so the
 * gauge's denominator read `-` for the whole session (the reported
 * `11k/-`).
 *
 * Here the fetch is still CONNECTING when the fake clock crosses the
 * deadline: the connect is the walk's to bound (its budget is raised
 * so the walk itself does not abandon the address), so the fetch must
 * still be in flight — no failure note, no popup.
 *
 * The endpoint is an unroutable address (RFC 5737's TEST-NET-1), so
 * the connect is sent and never answered: the fetch's CONNECT phase
 * lasts as long as the transport's budget says. The earlier shape — a
 * listener with a full accept queue — was Linux-specific: macOS
 * accepts the next connect instead of dropping its SYN, so the
 * request went out, the fetch left its CONNECT phase, and the fetch's
 * own response deadline then fired — the test measured the walk's
 * queue, not the deadline. */
static void test_catalog_fetch_deadline_does_not_bound_the_connect(void)
{
    pin_cfg_paths("catdeadline");
    char base[64];
    snprintf(base, sizeof(base), "http://%s:9/v1", NM_BLACK_HOLE_HOST);
    /* ollama:cloud: its live cache is still clean here (the picker
     * tests pin it offline, and the warm test that commits a live one
     * runs LAST) — an already-cached catalog would answer READY and
     * never start the fetch this test is about. */
    AppHarness *h = harness_new("ollama:cloud", "gpt-oss:20b", base);
    NmConfig *cfg = cfg_for(h);
    /* The walk's own budget must outlast the fetch deadline, or the
     * walk abandons the address and the test measures the walk. */
    store_set(NM_CFG_KEY_CONNECT_TIMEOUT, "30000");

    /* /model starts the fetch. The connect is armed against an
     * unroutable address, so nothing is on the wire yet. */
    harness_submit(h, "/model");
    ASSERT_TRUE(strstr(harness_read(h), "loading the ollama:cloud") != NULL);

    /* The clock crosses the fetch's own INACTIVITY budget (5 s) while
     * the fetch is still CONNECTING. */
    nm_test_clock_advance_ms(5100);
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);

    /* Still in flight: the deadline did not fire (no note, no popup —
     * the note and the built-in list are what a FAILED fetch opens). */
    ASSERT_FALSE(rec_says(rec(h),
                          "could not load the live ollama:cloud catalog"));
    ASSERT_FALSE(popup_has(h, "GPT OSS 120b"));

    nm_config_free(cfg);
    harness_free(h);
    store_clear(NM_CFG_KEY_CONNECT_TIMEOUT);
}

/* ---------------------------------------------------------------- */
/* The fetch's budget is an IDLE one, not a total one                */
/* ---------------------------------------------------------------- */

/* The catalog's body arrives in TWO chunks with a virtual-clock gap
 * between them: the fetch's budget is the SILENCE between bytes, so a
 * body that keeps arriving is never cut, however long the transfer
 * takes.
 *
 * The budget used to be a TOTAL one (2 s from the request to the last
 * byte), which made a peer that was merely SLOW indistinguishable from
 * a peer that was HUNG: the OpenRouter catalog (~790 KB, 2.0-2.7 s on
 * the wire at the 2026-10-23 probe; the 2026-12-05 re-probe found the
 * edge caching it, ~907 KB in 0.2-0.4 s) landed exactly on that line,
 * and the live catalog degraded to the three-row static table in
 * 3 of 20 live runs — silently. The gap here is 3 s of virtual time:
 * over the old total budget, under the idle one. */
static const char slow_catalog_body[] =
    "{\"object\":\"list\",\"data\":[{\"id\":\"glm-5.3\",\"type\":\"chat\","
    "\"name\":\"GLM-5.3\",\"limit\":{\"context\":1000000},"
    "\"modalities\":{\"input\":[\"text\"],\"output\":[\"text\"]},"
    "\"capabilities\":{\"tools\":{\"supported\":true}}}]}";

static void test_catalog_fetch_budget_is_idle_not_total(void)
{
    pin_cfg_paths("catidle");
    /* The head + the FIRST half of the body, then the socket HOLDS (no
     * close): the pump's own mid-body pause, where the thread slept
     * until the test released its `go`. The second half is armed below
     * through nm_ts_reply_override, on the same held socket. */
    size_t bl = strlen(slow_catalog_body);
    size_t half = bl / 2;
    char first[512];
    snprintf(first, sizeof(first),
             "HTTP/1.1 200 OK\r\n"
             "Connection: close\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %zu\r\n\r\n"
             "%.*s",
             bl, (int)half, slow_catalog_body);
    NmTsRound rs[] = {
        { .reply = first, .close_after_reply = 0 },
    };
    NmTsServer *ts = pump_start(rs, 1);
    ASSERT_NOT_NULL(ts);

    char base[64];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/v1", nm_ts_port(ts));
    /* opencode:go: its live catalog slot is still clean here (the
     * tests before it read the shipped table, and the warm test that
     * commits a live one runs LAST). The active model is a STATIC row:
     * the live row ("glm-5.3") is the only thing that can put it
     * on the screen, so the assertion cannot pass on the static
     * fallback. */
    AppHarness *h = harness_new("opencode:go", "deepseek-v4.1-flash", base);

    harness_submit(h, "/model");
    ASSERT_TRUE(strstr(harness_read(h), "loading the opencode:go") != NULL);

    /* Pump until the request has completed and the half is out: the
     * pass that completes the request also flushes the head, the next
     * one flushes the half (one protocol piece per pass). */
    for (int i = 0; i < 500 && nm_ts_requests(ts) < 1; i++) {
        if (app_waiting(h->app))
            harness_event_once(h, 10);
        tui_runtime_flush(h->rt);
    }
    ASSERT_EQ(nm_ts_requests(ts), 1);
    harness_event_once(h, 10); /* the half lands, and the app reads it */

    /* The clock jumps PAST the old total budget while the body is
     * still arriving: a slow peer is not a hung peer. */
    nm_test_clock_advance_ms(3000);

    /* The test's release (the thread's `go`): the second half arms on
     * the held socket, and the fetch lands. */
    nm_ts_reply_override(ts, slow_catalog_body + half);
    ASSERT_EQ(harness_pump_catalog(h, 2000), 0);
    ASSERT_FALSE(rec_says(rec(h),
                          "could not load the live opencode:go"));
    ASSERT_TRUE(popup_has(h, "glm-5.3"));
}

/* /config lists the provider-scoped keys that are set, after the plain
 * ones — the per-provider model memory. */
static void test_config_lists_scoped_model_keys(void)
{
    pin_cfg_paths("scopedlist");
    write_file_at(g_cfg_user, "provider = ollama:local\nmodel.ollama:local = gpt-x\n");

    AppHarness *h = harness_new("ollama:local", "gpt-x", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "model.ollama:local") != NULL);
    ASSERT_TRUE(strstr(out, "gpt-x") != NULL);

    nm_config_free(cfg);
}

/* /config reports the terminal's COLOR answer for `auto` — the same
 * disclosure the kbd row gives: `auto` is a hint ("the terminal's own
 * answer"), and the row names the table the paint actually uses. A
 * forced mode is the user's write, so the store's own layer stands. */
static void test_config_reports_the_color_tier(void)
{
    pin_cfg_paths("colortier");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    /* The 16-color pin: the row names the tier, not the spelling. */
    harness_submit(h, "/config");
    const char *out = harness_read(h);
    char *row = config_row_line(out, "  color ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "auto") != NULL);
    ASSERT_TRUE(strstr(row, "terminal: 16 colors") != NULL);
    free(row);
    /* harness_read hands back the WHOLE transcript, so the beats after
     * a change anchor past everything already seen. */
    size_t seen = strlen(out);

    /* A forced mode is the user's write: no terminal layer on it. */
    store_set(NM_CFG_KEY_COLOR, "rgb");
    harness_submit(h, "/config");
    out = harness_read(h);
    row = config_row_line(out + seen, "  color ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "rgb") != NULL);
    ASSERT_TRUE(strstr(row, "(runtime)") != NULL);
    ASSERT_FALSE(strstr(row, "terminal:") != NULL);
    free(row);
    store_clear(NM_CFG_KEY_COLOR);

    nm_config_free(cfg);
    harness_free(h);

    /* The same store on a TRUECOLOR terminal: the row follows the
     * answer — the construction-time hint first, then the probe's own
     * verdict once it has resolved (the row must not move when it
     * does). Truecolor is ONE hint with one source (COLORTERM / a
     * -direct TERM), so a terminal settles the probe with no reply and
     * the row still reads truecolor: the tier is the env's, and the
     * probe report is the same answer. */
    h = harness_new_rgb("ollama:local", "test-model", NULL);
    cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);
    harness_submit(h, "/config");
    out = harness_read(h);
    row = config_row_line(out, "  color ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "terminal: truecolor") != NULL);
    free(row);
    seen = strlen(out);
    harness_probe(h, NULL);
    harness_submit(h, "/config");
    out = harness_read(h);
    row = config_row_line(out + seen, "  color ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "terminal: truecolor") != NULL);
    free(row);

    nm_config_free(cfg);
}

/* /config <key>: the detail card. The row is the overview's own
 * (config_row_effective — the terminal's kbd answer shows here
 * exactly as it does there), then the key table's desc + vals, then
 * the escape hatches. The card is a local-only reply: the shadow
 * stays absent, so the next request is exactly the one a session
 * without the card would make. */
static void test_config_card(void)
{
    pin_cfg_paths("card");
    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);

    /* A plain key: row + desc + grammar + escape hatches, all from the
     * key table's own words. */
    harness_submit(h, "/config rounds");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "rounds") != NULL);
    ASSERT_TRUE(strstr(out, "max tool rounds one request may spend") != NULL);
    ASSERT_TRUE(strstr(out, "accepted: whole number >= 1; 0 refused") != NULL);
    ASSERT_TRUE(strstr(out, "env: NEVERMORE_MAX_ROUNDS") != NULL);
    ASSERT_TRUE(strstr(out, "reset: /config reset rounds") != NULL);

    /* The row is the overview's own: kbd's `auto` reports the
     * terminal's answer, not the store's spelling. */
    harness_submit(h, "/config kbd");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "terminal: legacy encodings") != NULL);
    ASSERT_TRUE(strstr(out, "keyboard protocol tier") != NULL);

    /* The color card carries the tier the same way. */
    harness_submit(h, "/config color");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "terminal: 16 colors") != NULL);
    ASSERT_TRUE(strstr(out, "which color table to paint from") != NULL);

    /* A bare `model` is the active provider's scoped row. */
    harness_submit(h, "/config model");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "model.ollama:local") != NULL);
    ASSERT_TRUE(strstr(out, "the model remembered for this provider") != NULL);
    ASSERT_TRUE(strstr(out, "set with /model") != NULL);

    /* The scoped spelling by hand: the same row. */
    harness_submit(h, "/config model.ollama:local");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "model.ollama:local") != NULL);

    /* reasoning_effort is agent-owned, so its card is /effort's own
     * listing. */
    harness_submit(h, "/config reasoning_effort");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "reasoning_effort") != NULL);

    /* An unknown key keeps the refusal that names the offender. */
    harness_submit(h, "/config nosuchkey");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "config: unknown key 'nosuchkey'") != NULL);

    /* The refused write teaches: the same grammar the card prints. */
    harness_submit(h, "/config set rounds nope");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "invalid value 'nope' — accepted: "
                            "whole number >= 1; 0 refused") != NULL);

    /* The overview ends with the pointer; /help lists the form. */
    harness_submit(h, "/config");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "/config <key> explains one key") != NULL);
    harness_submit(h, "/help");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "/config <k>") != NULL);

    /* Transcript-only: the card wrote no setting anywhere. */
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    nm_config_free(cfg);
}

/* /config set: one plain key — validated, normalized, persisted — and
 * the machinery reads it back from the store at the point of use (no
 * proxied copy). /config shows a runtime (machinery-written) value's
 * layer, and reset clears that runtime value too. */
static void test_config_set_and_runtime_layer(void)
{
    pin_cfg_paths("cfgset");
    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config set rounds 4");
    ASSERT_TRUE(strstr(harness_read(h), "config: rounds = 4") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(), "rounds = 4\n");
    /* The agent resolves the store: the cap applies with no push. */
    ASSERT_EQ(nm_agent_max_rounds(nm_chat_app_agent(h->app)), 4);

    /* An invalid value is refused and leaves the shadow untouched. */
    harness_submit(h, "/config set rounds nope");
    ASSERT_TRUE(strstr(harness_read(h), "invalid value") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(), "rounds = 4\n");

    /* provider/model go through their own commands, never here. */
    harness_submit(h, "/config set model from-user");
    ASSERT_TRUE(strstr(harness_read(h), "is remembered per provider") !=
                NULL);
    harness_submit(h, "/config reset model");
    ASSERT_TRUE(strstr(harness_read(h), "is remembered per provider") !=
                NULL);

    /* The image window is a plain key like any other: validated,
     * normalized, persisted, and read by the agent at the point of use
     * (no push). */
    harness_submit(h, "/config set image_live 3");
    ASSERT_TRUE(strstr(harness_read(h), "config: image_live = 3") != NULL);
    ASSERT_EQ(nm_agent_image_live(nm_chat_app_agent(h->app)), 3ul);
    harness_submit(h, "/config set image_live off");
    ASSERT_TRUE(strstr(harness_read(h), "config: image_live = off") != NULL);
    ASSERT_EQ(nm_agent_image_live(nm_chat_app_agent(h->app)), 0ul);
    /* `0` is refused: an image that never rides is a broken image. */
    harness_submit(h, "/config set image_live 0");
    ASSERT_TRUE(strstr(harness_read(h), "invalid value") != NULL);
    ASSERT_EQ(nm_agent_image_live(nm_chat_app_agent(h->app)), 0ul);
    /* The refused write left the accepted one in place. */
    ASSERT_TRUE(strstr(cfg_read_shadow(), "image_live = off") != NULL);
    harness_submit(h, "/config reset image_live");
    ASSERT_EQ(nm_agent_image_live(nm_chat_app_agent(h->app)), 1ul);

    /* A machinery-written runtime value shows its own layer. */
    nm_config_runtime_set(nm_config_store(), NM_CFG_KEY_SEARXNG_ENABLED,
                          "off");
    harness_submit(h, "/config");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "searxng_enabled") != NULL);
    ASSERT_TRUE(strstr(out, "(runtime)") != NULL);

    /* reset clears the runtime layer as well as the shadow line. */
    harness_submit(h, "/config reset searxng_enabled");
    ASSERT_TRUE(strstr(harness_read(h), "config: searxng_enabled reset") !=
                NULL);
    ASSERT_EQ(nm_config_resolve_bool(nm_config_store(),
                                     NM_CFG_KEY_SEARXNG_ENABLED, 1),
              1);

    nm_config_free(cfg);
}

/* With no config handle the commands still work and nothing is
 * written anywhere (the hermetic default the other tests rely on). */
static void test_config_absent_is_no_persistence(void)
{
    pin_cfg_paths("absent");
    AppHarness *h = harness_new("ollama:local", "m", NULL);

    harness_submit(h, "/config set rounds 5");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "no config") != NULL);
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    harness_submit(h, "/config");
    ASSERT_TRUE(strstr(harness_read(h), "no config") != NULL);
}

/* The offline-catalog tripwire: the model tests below assert against
 * the STATIC ollama catalog, so a live fetch would replace it (see
 * test_net_helpers.h). */
TEST_OFFLINE_CATALOG_PIN_CHECK()

/* ---------------------------------------------------------------- */
/* The connect knobs through /config                              */
/* ---------------------------------------------------------------- */

/* /config set writes both knobs to the shadow; the transport resolves
 * them from the store at the point of use (no push, no app-side copy). */
static void test_connect_knobs_via_config_command(void)
{
    pin_cfg_paths("connectcmd");
    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);

    harness_submit(h, "/config set connect_timeout 1200");
    ASSERT_TRUE(strstr(harness_read(h),
                       "config: connect_timeout = 1200") != NULL);
    ASSERT_EQ(nm_connection_connect_timeout_ms(), 1200);

    harness_submit(h, "/config set family_skip on");
    ASSERT_TRUE(strstr(harness_read(h), "config: family_skip = on") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(),
                  "connect_timeout = 1200\nfamily_skip = on\n");

    /* The table view reports both effective values. */
    harness_submit(h, "/config");
    ASSERT_TRUE(strstr(harness_read(h), "1200") != NULL);
    ASSERT_TRUE(strstr(harness_read(h), "family_skip") != NULL);

    /* Garbage is refused; the current value stands. */
    harness_submit(h, "/config set connect_timeout nope");
    ASSERT_TRUE(strstr(harness_read(h), "invalid value") != NULL);
    ASSERT_EQ(nm_connection_connect_timeout_ms(), 1200);

    /* reset clears the shadow line and the live value (budget back to
     * the transport's default). */
    harness_submit(h, "/config reset connect_timeout");
    ASSERT_TRUE(strstr(harness_read(h), "config: connect_timeout reset") !=
                NULL);
    ASSERT_EQ(nm_connection_connect_timeout_ms(), NM_CONNECT_ATTEMPT_MS);
    ASSERT_STR_EQ(cfg_read_shadow(), "family_skip = on\n");

    /* The latch (skip_families) is its own key, and the POLICY gates the
     * EFFECT, not the stored value: with family_skip off the value is
     * still there (and /config says what it is doing — nothing), which
     * is what /config reset clears. */
    knobs_set_skip_families(NM_FAMILY_V6);
    ASSERT_TRUE(nm_connection_skipped_families() != 0);
    harness_submit(h, "/config set family_skip off");
    ASSERT_TRUE(strstr(harness_read(h), "config: family_skip = off") != NULL);
    ASSERT_TRUE(nm_connection_skipped_families() != 0);
    harness_submit(h, "/config");
    ASSERT_TRUE(strstr(harness_read(h), "inert: family_skip off") != NULL);
    harness_submit(h, "/config reset skip_families");
    ASSERT_EQ(nm_connection_skipped_families(), 0);

    nm_config_free(cfg);
    harness_free(h);
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    store_clear(NM_CFG_KEY_CONNECT_TIMEOUT);
}

/* A config file's connect knobs reach the transport when main.c's
 * wiring is reproduced (cfg_for does it): both land on the transport's
 * process-global slots. */
static void test_connect_knobs_from_config_reach_transport(void)
{
    pin_cfg_paths("connectcfg");
    write_file_at(g_cfg_user, "connect_timeout = 850\nfamily_skip = on\n");

    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);

    ASSERT_EQ(nm_connection_connect_timeout_ms(), 850);
    ASSERT_EQ(nm_connection_family_skip(), 1);

    /* family_skip is the ONE switch: with the POLICY off the latch
     * (skip_families) is INERT — the walk neither earns nor honours it
     * — so the value is a preference the user clears, not a veto. */
    knobs_set_skip_families(NM_FAMILY_V6);
    store_set(NM_CFG_KEY_FAMILY_SKIP, "off");
    ASSERT_EQ(nm_connection_family_skip(), 0);
    ASSERT_TRUE(nm_connection_skipped_families() != 0);
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    ASSERT_EQ(nm_connection_skipped_families(), 0);

    nm_config_free(cfg);
    harness_free(h);
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    store_clear(NM_CFG_KEY_CONNECT_TIMEOUT);
    store_clear(NM_CFG_KEY_FAMILY_SKIP);
}

/* Count non-overlapping occurrences of `needle` in `hay` (no regex —
 * a literal scan; the tests' own small helper). */
static int count_substr(const char *hay, const char *needle)
{
    int n = 0;
    size_t nl = strlen(needle);
    if (!nl)
        return 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl)
        n++;
    return n;
}

/* A latched family prints one line (the app notices the fresh bit) —
 * and only one: a later step with the same latch stays silent. */
static void test_family_skip_notice_prints_once(void)
{
    pin_cfg_paths("connectskip");
    AppHarness *h = harness_new("ollama:local", "m", NULL);
    NmConfig *cfg = cfg_for(h);
    harness_submit(h, "/config set family_skip on");

    /* Drive the app's step: the latch lands at connect completion, and
     * the step is where the app reports a fresh one. */
    knobs_set_skip_families(NM_FAMILY_V6);
    nm_chat_app_step(h->app);
    tui_runtime_flush(h->rt);
    const char *out = harness_read(h);
    ASSERT_EQ(count_substr(out, "skipping it for this session"), 1);
    ASSERT_TRUE(strstr(out, "IPv6") != NULL);

    /* The latch did not change: a second step adds no skip line. */
    nm_chat_app_step(h->app);
    tui_runtime_flush(h->rt);
    ASSERT_EQ(count_substr(harness_read(h), "skipping it for this session"),
              1);

    nm_config_free(cfg);
    harness_free(h);
    store_clear(NM_CFG_KEY_SKIP_FAMILIES);
    store_clear(NM_CFG_KEY_FAMILY_SKIP);
}

/* ---------------------------------------------------------------- */
/* P3: the multi-fd wait set + job teardown                      */
/*                                                                    */
/* Jobs cannot be started on Windows yet (proc_w32.c stub,   */
/* P5), so the tests that need a live job are POSIX-only; the     */
/* fd-budget arithmetic below is checked on every platform.           */
/* ---------------------------------------------------------------- */

/* The fd budget: nacre's pool must hold every job plus the agent's
 * own fd, or a job goes unsubscribed (and then undrained). The
 * compile-time typedef in chat_app.c pins it; this pins the arithmetic
 * at runtime too. */
static void test_job_cap_fits_the_fd_budget(void)
{
    ASSERT_TRUE((size_t)NM_PROC_MAX_JOBS + 3 <= TUI_IO_SOURCE_MAX);
#ifndef _WIN32
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    nm_proc_reset(); /* a clean cap + registry, whatever ran before */

    nm_proc_set_max_jobs(4);
    char err[128];
    for (int i = 0; i < 4; i++) {
        int id = -1;
        ASSERT_NOT_NULL(
            nm_proc_start("sleep 30", NULL, NULL, &id, err, sizeof(err)));
    }
    /* One past the cap fails loudly instead of spawning a child nobody
     * will ever drain. */
    int id = -1;
    ASSERT_NULL(nm_proc_start("sleep 30", NULL, NULL, &id, err, sizeof(err)));
    ASSERT_TRUE(strstr(err, "cap") != NULL);

    NmSource set[TUI_IO_SOURCE_MAX];
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 4);
    for (size_t i = 0; i < 4; i++) {
        ASSERT_TRUE(set[i].handle >= 0);
        for (size_t j = i + 1; j < 4; j++)
            ASSERT_TRUE(set[i].handle != set[j].handle);
    }

    harness_free(h);
    nm_proc_reset(); /* later tests get the default cap back */
    ASSERT_EQ(nm_proc_count(), 0);
#endif
}

#ifdef _WIN32
/* The Windows job kind.  A registered job's wait entry must declare
 * NM_SRC_HANDLE — a waitable event — and not a descriptor/socket: nacre
 * would otherwise hand a HANDLE to WSAEventSelect and fail to
 * subscribe it at all, so the job would never be drained and its child
 * would wedge on a full pipe.  The loop's dispatch must also resolve
 * the handle back to the job. */
static void test_windows_job_source_kind(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    NmSource set[TUI_IO_SOURCE_MAX];
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 0);

    char err[128];
    int id = -1;
    NmProc *p = nm_proc_start("ping -n 31 127.0.0.1 >nul", NULL, NULL, &id, err,
                              sizeof(err));
    ASSERT_NOT_NULL(p);
    ASSERT_TRUE(nm_proc_live(p) == 1); /* still running: a real job */

    size_t n = nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX);
    ASSERT_EQ(n, 1);
    ASSERT_EQ(set[0].handle, nm_proc_handle(p));
    ASSERT_EQ(set[0].flags, NM_INTEREST_READ);
    ASSERT_EQ(set[0].kind, NM_SRC_HANDLE);
    ASSERT_TRUE(nm_proc_by_handle(set[0].handle) == p);

    /* Routing: the handle resolves to the background job and drains it
     * (nothing is echoed, so this must not crash or step the agent). */
    nm_chat_app_external_ready(h->app, set[0].handle, TUI_IO_READ);

    nm_proc_close(p);
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 0);
}
#endif

#ifndef _WIN32
/* Every registered job rides the wait set (one READ entry each),
 * because a job left out of the set is never drained and its child
 * stalls on a full PTY. Order is agent-first, then registry order; a
 * closed job's fd drops out. */
static void test_interest_lists_every_job(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    NmSource set[TUI_IO_SOURCE_MAX];
    /* Idle app, no jobs: nothing to wait on. */
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 0);
    ASSERT_EQ(nm_chat_app_interest(h->app, set, 0), 0);

    char err[128];
    int id1 = -1, id2 = -1;
    NmProc *p1 = nm_proc_start("sleep 30", NULL, NULL, &id1, err, sizeof(err));
    ASSERT_NOT_NULL(p1);
    NmProc *p2 = nm_proc_start("sleep 30", NULL, NULL, &id2, err, sizeof(err));
    ASSERT_NOT_NULL(p2);

    size_t n = nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX);
    ASSERT_EQ(n, 2);
    ASSERT_EQ(set[0].handle, nm_proc_handle(p1));
    ASSERT_EQ(set[1].handle, nm_proc_handle(p2));
    ASSERT_EQ(set[0].flags, NM_INTEREST_READ);
    ASSERT_EQ(set[1].flags, NM_INTEREST_READ);
    ASSERT_TRUE(set[0].handle != set[1].handle);
    /* nm_proc_by_handle resolves what the loop is handed. */
    ASSERT_TRUE(nm_proc_by_handle(set[1].handle) == p2);

    /* A closed job stops being declared. */
    nm_proc_close(p1);
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 1);
    ASSERT_EQ(set[0].handle, nm_proc_handle(p2));

    /* A cap smaller than the set truncates (the caller's pool bound),
     * and the API never writes past it. */
    ASSERT_EQ(nm_chat_app_interest(h->app, set, 1), 1);
    ASSERT_EQ(set[0].handle, nm_proc_handle(p2));

    harness_free(h);
    ASSERT_EQ(nm_proc_count(), 0); /* teardown killed the survivor */
}

/* App teardown is where jobs die: they are process-global (a tool's
 * userdata is a workdir path string, so it cannot carry a manager) and
 * they outlive the turn that started them. Without the close-all a dev
 * server the model started keeps running after the user quits. */
static void test_app_teardown_kills_jobs(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    char err[128];
    int id = -1;
    ASSERT_NOT_NULL(nm_proc_start("sleep 30", NULL, NULL, &id, err, sizeof(err)));
    ASSERT_EQ(nm_proc_count(), 1);

    harness_free(h); /* runtime -> component free -> nm_chat_app_free */
    ASSERT_EQ(nm_proc_count(), 0);
}

/* A background job's output is drained by the loop (via
 * nm_chat_app_external_ready) into its bounded buffer, and NOT echoed
 * to the transcript: the model reads it later with write_stdin, and
 * /ps is the human's window. */
static void test_external_ready_drains_background_job(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    char err[128];
    int id = -1;
    NmProc *p = nm_proc_start("printf 'background output\\n'; sleep 30",
                              NULL, NULL, &id, err, sizeof(err));
    ASSERT_NOT_NULL(p);
    int fd = nm_proc_handle(p);
    ASSERT_TRUE(fd >= 0);

    /* An unknown fd (and the -1 "nothing" case) is a safe no-op. */
    nm_chat_app_external_ready(h->app, -1, TUI_IO_READ);
    nm_chat_app_external_ready(h->app, fd + 1000, TUI_IO_READ);
    ASSERT_EQ(nm_proc_buffered(p), 0u);

    int drained = 0;
    for (int i = 0; i < 100 && !drained; i++) {
        fd_set fds;
        struct timeval tv = { 0, 20 * 1000 };
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        select(fd + 1, &fds, NULL, NULL, &tv);
        nm_chat_app_external_ready(h->app, fd, TUI_IO_READ);
        drained = nm_proc_buffered(p) > 0;
    }
    ASSERT_TRUE(drained);
    ASSERT_NOT_NULL(strstr(nm_proc_take_output(p), "background output"));

    /* Nothing reached the transcript (no echo of background output). */
    ASSERT_EQ(nm_chat_app_tail_len(h->app), 0u);

    harness_free(h);
    ASSERT_EQ(nm_proc_count(), 0);
}

/* An active exec_command's fd IS its job's master, so the wait set
 * carries it ONCE (nacre treats a duplicated fd as undefined). After the
 * yield window closes and the call ends, the job is still live and
 * the set holds it on its own — which is the whole P3 point: the
 * job keeps draining after its tool call returned. */
static void test_interest_dedupes_active_exec_job(void)
{
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_x\",\"type\":\"function\",\"function\":"
        "{\"name\":\"exec_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"echo starting; sleep 30\\\","
        "\\\"yield_time_ms\\\":250}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"job up\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "start it");

    /* Step until the job is up (RUNNING_TOOL with a live fd). */
    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    int job_handle = app_fd(h->app);
    ASSERT_TRUE(job_handle >= 0);
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_EQ(job_handle, nm_proc_handle(nm_proc_at(0)));

    NmSource set[TUI_IO_SOURCE_MAX];
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 1);
    ASSERT_EQ(set[0].handle, job_handle);
    ASSERT_EQ(set[0].flags, NM_INTEREST_READ);

    /* Close the yield window — virtual time, so the exec's 250 ms
     * window costs nothing — then the call ends, the round finishes,
     * and the job survives on its own in the wait set. */
    nm_test_clock_advance_ms(1000);
    ASSERT_EQ(harness_drive(h, 2000), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_EQ(app_fd(h->app), -1);
    /* The job is still REGISTERED — it outlives the call that started
     * it, and the model polls it with write_stdin later.
     *
     * The count is the ONE thing here that the platform can decide: a
     * job is retired when it EXITS, and `echo starting; sleep 30` does
     * not exit — but on macOS the shell's exit can be observed before
     * the sleep is gone (the PTY's session leader is the shell; the
     * `sleep` is its child, and the shell's own exit is what the reap
     * sees once the master is drained). So the registry may hold a
     * job whose child has gone: the assertion is that the JOB (the
     * handle the model polls) is still there, not that a process is
     * still running. What the test really pins is the DEDUPE: the
     * wait set carries the job's handle ONCE, and it is the same
     * handle the tool phase was waiting on. */
    ASSERT_TRUE(nm_proc_count() >= 1);
    NmProc *survivor = nm_proc_at(0);
    ASSERT_NOT_NULL(survivor);
    ASSERT_EQ(nm_proc_handle(survivor), job_handle);
    ASSERT_TRUE(harness_read(h) != NULL);
    ASSERT_EQ(nm_chat_app_interest(h->app, set, TUI_IO_SOURCE_MAX), 1);
    ASSERT_EQ(set[0].handle, job_handle);
    ASSERT_EQ(set[0].flags, NM_INTEREST_READ);

    harness_free(h);
    ASSERT_EQ(nm_proc_count(), 0);
}
#endif /* !_WIN32 */

/* ---------------------------------------------------------------- */
/* P4: /ps, /kill, and the exec spinner tier                         */
/* ---------------------------------------------------------------- */

#ifndef _WIN32
/* 1 when every non-ASCII sequence in `s` is well-formed. A byte-count
 * cut through a multi-byte character leaves a lone continuation byte;
 * this is how the /ps command column's cluster-safe elision is checked
 * (a cut codepoint would be invalid UTF-8 on the terminal). */
static int utf8_well_formed(const char *s)
{
    for (size_t i = 0; s[i];) {
        unsigned char c = (unsigned char)s[i];
        int len = c < 0x80             ? 1
                  : (c & 0xE0) == 0xC0 ? 2
                  : (c & 0xF0) == 0xE0 ? 3
                  : (c & 0xF8) == 0xF0 ? 4
                                       : 0;
        if (len == 0)
            return 0; /* a stray continuation byte or invalid lead */
        for (int k = 1; k < len; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80)
                return 0;
        }
        i += (size_t)len;
    }
    return 1;
}
#endif

/* /skills with nothing discovered: the honest "none found" line — the
 * tier main() pins is an empty directory, so this is exactly what a
 * user on a machine without skills sees. */
static void test_skills_reports_none_found(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_submit(h, "/skills");
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_SYS, "skills: none found"));
}

/* /skills lists what discovery found, by name and description. The
 * user tier is re-pointed at a fixture directory THIS test creates,
 * then restored to the empty one main() pinned (the seam is
 * process-global, like every other path seam). */
static void test_skills_lists_found_skills(void)
{
    char fixture[512];
    snprintf(fixture, sizeof(fixture), "%s/skills-fixture",
             test_scratch_dir());
    char skill[700], md[800];
    snprintf(skill, sizeof(skill), "%s/pdf-processing", fixture);
    chat_mkdir(fixture);
    chat_mkdir(skill);
    snprintf(md, sizeof(md), "%s/SKILL.md", skill);
    FILE *f = fopen(md, "wb");
    ASSERT_NOT_NULL(f);
    if (f) {
        fputs("---\nname: pdf-processing\n"
              "description: Extract text from PDF files.\n---\n\n"
              "# PDF\n\nUse pypdf.\n",
              f);
        fclose(f);
    }
    nm_skills_set_global_dir(fixture);

    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_submit(h, "/skills");
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "skills: 1 found"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "pdf-processing"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "Extract text from PDF files."));

    harness_free(h);
    char none[512];
    snprintf(none, sizeof(none), "%s/no-skills", test_scratch_dir());
    nm_skills_set_global_dir(none);
}

#ifndef _WIN32
/* /ps lists every registered job with its id, state, command and
 * how much output is waiting; /kill <id> then removes exactly one. */
static void test_ps_lists_and_kill_removes(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    nm_proc_reset();

    char err[128];
    int id_run = -1, id_done = -1;
    NmProc *pr = nm_proc_start("echo hello; sleep 30", NULL, NULL, &id_run, err,
                               sizeof(err));
    ASSERT_NOT_NULL(pr);
    /* This one exits on its own: /ps must show BOTH states. */
    ASSERT_NOT_NULL(
        nm_proc_start("exit 3", NULL, NULL, &id_done, err, sizeof(err)));
    ASSERT_EQ(nm_proc_count(), 2);
    /* Wait for the second one to actually leave — on its own handle
     * (its exit is what makes the handle readable/EOF), not a sleep. */
    NmProc *d = NULL;
    for (int i = 0; i < 3000; i++) {
        d = nm_proc_find(id_done);
        if (d && nm_proc_exit(d) >= 0)
            break;
        if (d) {
            NmSource s = { nm_proc_handle(d), NM_INTEREST_READ,
                           nm_proc_source_kind() };
            app_wait_src(&s, 10);
        } else {
            usleep(1000);
        }
    }
    ASSERT_NOT_NULL(d);
    ASSERT_TRUE(nm_proc_exit(d) >= 0);

    harness_submit(h, "/ps");
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "2 process jobs:"));
    char idbuf[16];
    snprintf(idbuf, sizeof(idbuf), "%2d", id_run);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, idbuf));
    snprintf(idbuf, sizeof(idbuf), "%2d", id_done);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, idbuf));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "running"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "exited 3"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "echo hello; sleep 30"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "buffered)"));

    /* /kill <running id>: group-kill + report. */
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "/kill %d", id_run);
    harness_submit(h, cmd);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "killed job"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "echo hello; sleep 30"));
    ASSERT_NULL(nm_proc_find(id_run));
    ASSERT_EQ(nm_proc_count(), 1);

    /* /kill on the already-exited one: unregistered, reported as such. */
    snprintf(cmd, sizeof(cmd), "/kill %d", id_done);
    harness_submit(h, cmd);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "already exited"));
    ASSERT_EQ(nm_proc_count(), 0);

    /* A HIDDEN job (nevermore's own machinery — the context <env> git
     * stage, a Windows run_command) is drained like any other but never
     * listed: /ps is the window on jobs the USER started. */
    int id_hidden = -1;
    ASSERT_NOT_NULL(nm_proc_start("echo HIDDEN-MARKER; sleep 30", NULL, NULL,
                                  &id_hidden, err, sizeof(err)));
    ASSERT_EQ(nm_proc_count(), 1);
    NmProc *hid = nm_proc_find(id_hidden);
    ASSERT_NOT_NULL(hid);
    nm_proc_set_hidden(hid, 1);
    harness_submit(h, "/ps");
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "no process jobs"));
    ASSERT_FALSE(rec_says(t, "HIDDEN-MARKER"));
    nm_proc_close(hid);
    ASSERT_EQ(nm_proc_count(), 0);

    /* Back to the empty note. */
    harness_submit(h, "/ps");
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "no process jobs"));

    harness_free(h);
    nm_proc_reset();
}

/* /kill argument handling: no id, a non-numeric id, an over-long id and
 * an unknown id all refuse without touching the registry. */
static void test_kill_rejects_bad_ids(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    nm_proc_reset();

    char err[128];
    int id = -1;
    ASSERT_NOT_NULL(nm_proc_start("sleep 30", NULL, NULL, &id, err, sizeof(err)));

    harness_submit(h, "/kill");
    harness_submit(h, "/kill abc");
    harness_submit(h, "/kill 0");
    harness_submit(h, "/kill 12abc");
    harness_submit(h, "/kill 999999999999");
    harness_submit(h, "/kill 999");

    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "expected a job id"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "expected a positive job id"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "no job 999"));

    /* None of it touched the real job. */
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_NOT_NULL(nm_proc_find(id));

    harness_free(h);
    nm_proc_reset();
    ASSERT_EQ(nm_proc_count(), 0);
}

/* The /ps command column: whitespace runs collapse, an over-long command
 * elides with "…", and the cut never splits a multi-byte character. */
static void test_ps_command_column_elides_safely(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    nm_proc_reset();

    /* Runs of spaces/tabs and a newline collapse to single spaces. */
    char err[128];
    int id_a = -1, id_b = -1;
    ASSERT_NOT_NULL(nm_proc_start("sleep\t\t 30; echo   a\nb", NULL, NULL, &id_a,
                                  err, sizeof(err)));
    ASSERT_NOT_NULL(
        nm_proc_start("sleep 30", NULL, NULL, &id_b, err, sizeof(err)));

    harness_submit(h, "/ps");
    NmTranscript *t = rec(h);
    ASSERT_TRUE(rec_says_kind(t, NM_TR_SYS, "sleep 30; echo a b"));
    /* No collapsed run survives as a double space. */
    ASSERT_FALSE(rec_says(t, "sleep\t"));
    ASSERT_FALSE(rec_says(t, "echo  a"));

    /* An over-long ASCII command elides at the column budget. */
    char long_cmd[256];
    size_t o = 0;
    o += (size_t)snprintf(long_cmd + o, sizeof(long_cmd) - o, "echo");
    for (int i = 0; i < 40 && o + 5 < sizeof(long_cmd); i++)
        o += (size_t)snprintf(long_cmd + o, sizeof(long_cmd) - o, " word%d",
                              i);
    int id_c = -1;
    ASSERT_NOT_NULL(nm_proc_start(long_cmd, NULL, NULL, &id_c, err, sizeof(err)));
    harness_submit(h, "/ps");
    ASSERT_TRUE(rec_says(t, "\xE2\x80\xA6")); /* elided with "…" */
    {
        char *all = rec_all_text(t);
        ASSERT_TRUE(utf8_well_formed(all));
        free(all);
    }

    /* A wide character straddling the cut must not be halved: the
     * summary stays valid UTF-8 (each CJK glyph is 3 columns, so the
     * 46-column budget lands mid-run). */
    char wide[512];
    o = (size_t)snprintf(wide, sizeof(wide), "echo");
    for (int i = 0; i < 60; i++)
        o += (size_t)snprintf(wide + o, sizeof(wide) - o, " \xE6\xBC\xA2");
    int id_d = -1;
    ASSERT_NOT_NULL(nm_proc_start(wide, NULL, NULL, &id_d, err, sizeof(err)));
    harness_submit(h, "/ps");
    {
        char *all = rec_all_text(t);
        ASSERT_TRUE(utf8_well_formed(all));
        free(all);
    }
    ASSERT_TRUE(rec_says(t, "\xE2\x80\xA6"));

    harness_free(h);
    nm_proc_reset();
}

/* The exec spinner tier: while exec_command's yield window is open the
 * status row animates the STAR style — the same style run_command gets
 * (P4's spinner item), and now the only readout of it. */
static void test_exec_command_spinner_tier(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_s\",\"type\":\"function\",\"function\":"
        "{\"name\":\"exec_command\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep 30\\\",\\\"yield_time_ms\\\":5000}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    nm_proc_reset(); /* this test owns the registry */

    harness_submit(h, "start the server");

    ASSERT_TRUE(tool_phase_up(h, TOOL_PHASE_FD_LIVE));
    ASSERT_TRUE(app_fd(h->app) >= 0);

    /* The yield window is open (a silent child): the spinner still
     * animates, in the star style — a rotating glyph in the star set's
     * yellow, and no label beside it. */
    nm_chat_app_tick(h->app);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in_exact(h, "\xc2\xb7 ", tui_color_ansi(11)));
    ASSERT_FALSE(status_has(h, "executing"));

    /* The window stays open on a silent child; interrupting the turn
     * returns the UI to idle and LEAVES THE JOB ALIVE (P3's whole
     * point: a call's end frees its state, not the job). */
    tui_runtime_send(h->rt, tui_msg_interrupt());
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    ASSERT_EQ(nm_proc_count(), 1);

    harness_free(h);
    ASSERT_EQ(nm_proc_count(), 0); /* teardown reaps the survivor */
}
#endif /* !_WIN32 */

/* ---------------------------------------------------------------- */
/* Images: /image, the pending set, the echo                         */
/* ---------------------------------------------------------------- */

/* A REAL 64x32 RGBA PNG (four quadrants: red | green / blue | white),
 * 126 bytes. The display prep decodes it, so the attach/recv/imagegen
 * paths render a cell-box payload; the wire bytes stay these. */
static const unsigned char CHAT_PNG[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x20,
    0x08, 0x06, 0x00, 0x00, 0x00, 0xa2, 0x9d, 0x7e, 0x84, 0x00, 0x00, 0x00,
    0x45, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0xed, 0xd0, 0x01, 0x0d, 0x00,
    0x00, 0x08, 0x02, 0x30, 0xfa, 0x97, 0xd6, 0x18, 0xb8, 0x79, 0x18, 0x01,
    0x78, 0x26, 0x99, 0xe6, 0x0e, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x07, 0x50,
    0xfe, 0x5f, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x10, 0x60, 0x01, 0xd7, 0xb6,
    0xed, 0x1e, 0x38, 0xca, 0x7d, 0x99, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
};

/* Write the PNG header into the scratch cwd and hand back its path
 * (a static buffer: one fixture path per test). */
static const char *chat_png_fixture(const char *name)
{
    static char path[300];
    snprintf(path, sizeof(path), "%s/%s", test_scratch_dir(), name);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(CHAT_PNG, 1, sizeof(CHAT_PNG), f);
        fclose(f);
    }
    return path;
}

/* Submit one /image command for a path (the command takes the whole
 * remainder verbatim, spaces included). */
static void chat_img_cmd(AppHarness *h, const char *path)
{
    char cmd[320];
    snprintf(cmd, sizeof(cmd), "/image %s", path);
    harness_submit(h, cmd);
}

/* D2: the pending-attachment indicator joins the status row as ASCII
 * `+N img `, declared only when N > 0, right after the effort and
 * before the credit cells, FIXED and in the gauge-output colour. Its
 * width is in the credit-cell admission's fixed sum, so the cells still
 * fit at 80 and 40 columns and the row stays exactly the terminal width. */
static void test_status_row_pending_image_indicator(void)
{
    nm_credits_reset();
    AppHarness *h = harness_new("opencode:go", "vendor/some-model-identifier",
                                NULL);
    NmCredits *cr = nm_credits_get(NM_PROVIDER_OPENCODE);
    const NmCreditWindow win[3] = { NM_CREDIT_ROLLING_5H, NM_CREDIT_WEEK,
                                    NM_CREDIT_PERIOD };
    const double left[3] = { 100.0, 74.0, 37.0 };
    for (int i = 0; i < 3; i++) {
        cr->brackets[i].unit = NM_CREDIT_PERCENT;
        cr->brackets[i].window = win[i];
        cr->brackets[i].kind = NM_CREDIT_LEFT;
        cr->brackets[i].state = NM_CREDIT_KNOWN;
        cr->brackets[i].value = left[i];
        cr->brackets[i].limit = 100.0;
    }
    const char *path = chat_png_fixture("status-img.png");

    /* Zero pending: the indicator is not declared at all. */
    (void)render_frame(h);
    ASSERT_EQ(status_index(h, "img"), -1);
    ASSERT_FALSE(status_has(h, "+0 img "));
    ASSERT_TRUE(status_has(h, "5h"));
    ASSERT_EQ(status_cols(h), 80);

    /* Two pending: `+2 img ` lands after the effort and before the
     * credit cells, fixed and in the gauge-output colour. */
    chat_img_cmd(h, path);
    chat_img_cmd(h, path);
    (void)render_frame(h);
    TuiColor out_c = nm_color_gauge_output(NM_COLOR_16);
    ASSERT_TRUE(status_has_in(h, "+2 img ", out_c));
    ASSERT_FALSE(status_has(h, "+0 img "));
    int effort_at = status_index(h, "\xe2\x9c\xa7- ");
    int pending_at = status_index(h, "+2 img ");
    int credit_at = status_index(h, "5h");
    ASSERT_TRUE(effort_at >= 0);
    ASSERT_TRUE(pending_at > effort_at);
    ASSERT_TRUE(credit_at > pending_at);
    const TuiSegment *seg = status_seg_find(h, "+2 img ");
    ASSERT_NOT_NULL(seg);
    ASSERT_EQ(seg->priority, 0);
    ASSERT_EQ(seg->min_cols, 0);
    ASSERT_EQ(seg->pad_left, 0);
    ASSERT_EQ(status_cols(h), 80);

    /* 40 columns: the indicator's width is counted before admission, so
     * all three credit cells still fit and the row is exactly 40. */
    tui_runtime_send(h->rt, tui_msg_window_size(40, 24));
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "+2 img ", out_c));
    ASSERT_TRUE(status_has(h, "5h"));
    ASSERT_TRUE(status_has(h, "74%\xc2\xb7w"));
    ASSERT_TRUE(status_has(h, "37%\xc2\xb7mo"));
    ASSERT_EQ(status_cols(h), 40);

    /* Back to 80: still exact and complete. */
    tui_runtime_send(h->rt, tui_msg_window_size(80, 24));
    tui_runtime_flush(h->rt);
    (void)render_frame(h);
    ASSERT_TRUE(status_has_in(h, "+2 img ", out_c));
    ASSERT_TRUE(status_has(h, "5h"));
    ASSERT_EQ(status_cols(h), 80);

    harness_free(h);
    nm_credits_reset();
}

/* ---------------------------------------------------------------- */
/* The clipboard fetch (clip_ui.h + A5 triggers)                    */
/* ---------------------------------------------------------------- */

static const char *clip_tmpdir_begin(void)
{
    static char d[TEST_SCRATCH_DIR_MAX + 16];
    snprintf(d, sizeof(d), "%s/cliptmp", test_scratch_dir());
    if (!test_wipe_tree(d)) {
        fprintf(stderr, "  setup: cannot wipe %s\n", d);
        exit(1);
    }
    chat_mkdir(d);
    pin_tmpdir(d);
    return d;
}

static int clip_tmp_files(const char *dir)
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

#ifndef _WIN32

typedef enum
{
    CLIP_CTRL_V = 0,
    CLIP_ALT_V,
    CLIP_PASTE_CMD,
    CLIP_EMPTY_PASTE
} ClipTrigger;

static void clip_script_write(char *path, size_t cap, const char *name,
                              const char *body)
{
    snprintf(path, cap, "%s/%s", test_scratch_dir(), name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "  setup: cannot write %s\n", path);
        exit(1);
    }
    fputs("#!/bin/sh\n", f);
    fputs(body, f);
    fclose(f);
}

/* The install hint is host- and environment-specific (Wayland, X11,
 * macOS, WSL, Windows). The app prints what clip_image declares for the
 * real environment; tests/test_clip_image.c owns every leg's exact text,
 * so this family derives its needle from that declaration instead of
 * assuming a Linux desktop. */
static const char *clip_real_getenv(void *ud, const char *name)
{
    (void)ud;
    return getenv(name);
}

static NmConfig *clip_cfg(AppHarness *h, const char *script_path)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "sh '%s'", script_path);
    NmConfig *cfg = cfg_for(h);
    if (!cfg) {
        fprintf(stderr, "  setup: no config store\n");
        exit(1);
    }
    if (nm_config_runtime_set(cfg, NM_CFG_KEY_CLIPBOARD_IMAGE_CMD, cmd) != 0) {
        fprintf(stderr, "  setup: cannot set clipboard_image_cmd\n");
        nm_config_free(cfg);
        exit(1);
    }
    return cfg;
}

static void clip_fire(AppHarness *h, ClipTrigger how)
{
    switch (how) {
    case CLIP_CTRL_V:
        tui_runtime_send(h->rt,
                         tui_msg_key(TUI_KEY_NONE, 'v', TUI_MOD_CTRL));
        tui_runtime_flush(h->rt);
        break;
    case CLIP_ALT_V:
        tui_runtime_send(h->rt,
                         tui_msg_key(TUI_KEY_NONE, 'v', TUI_MOD_ALT));
        tui_runtime_flush(h->rt);
        break;
    case CLIP_PASTE_CMD:
        harness_submit(h, "/image paste");
        break;
    case CLIP_EMPTY_PASTE:
    {
        TuiMsg p = tui_msg_paste(strdup(""), 0);
        tui_runtime_send(h->rt, p);
        tui_msg_free(&p);
        tui_runtime_flush(h->rt);
        break;
    }
    }
}

/* Drive ONLY the process job(s) — the ready dispatch for a job handle,
 * without pumping a canned server, so the busy case can attach while the
 * stream is strictly mid-flight. Bounded by wall clock. */
static int clip_drive_only(AppHarness *h, int budget_ms)
{
    long long t0 = wall_ms();
    while (nm_proc_count() > 0) {
        if (wall_ms() - t0 > (long long)budget_ms)
            return -1;
        NmSource set[8];
        size_t n = nm_proc_interest(set, 8, -1);
        int ready = 0;
        if (n > 0 && nm_source_wait_any(set, n, 10) == 0) {
            for (size_t i = 0; i < n; i++)
                if (set[i].handle >= 0)
                    nm_chat_app_external_ready(h->app, set[i].handle,
                                               set[i].flags);
            ready = 1;
        }
        if (!ready) {
            nm_chat_app_tick(h->app);
            nm_test_clock_advance_ms(10);
        }
        tui_runtime_flush(h->rt);
    }
    tui_runtime_flush(h->rt);
    return 0;
}

static void test_clip_attach_all_triggers(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    const char *png = chat_png_fixture("clip-src.png");
    char body[512], script[400];
    snprintf(body, sizeof(body), "cat '%s' > \"$NM_CLIP_OUT\"\nexit 0\n",
             png);
    clip_script_write(script, sizeof(script), "clip-ok.sh", body);

    static const ClipTrigger ways[] = { CLIP_CTRL_V, CLIP_ALT_V,
                                        CLIP_PASTE_CMD, CLIP_EMPTY_PASTE };
    for (size_t i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        AppHarness *h = harness_new("ollama:local", "test-model", NULL);
        NmConfig *cfg = clip_cfg(h, script);
        clip_fire(h, ways[i]);
        ASSERT_EQ(clip_drive_only(h, 5000), 0);
        ASSERT_EQ(clip_tmp_files(tmpdir), 0);
        const char *out = harness_read(h);
        ASSERT_TRUE(strstr(out, "image: clipboard.png — PNG 64x32, 126 B") !=
                    NULL);
        ASSERT_TRUE(rec_says(rec(h), "image: clipboard.png"));
        (void)render_frame(h);
        ASSERT_TRUE(status_has_in(h, "+1 img ",
                                  nm_color_gauge_output(NM_COLOR_16)));

        /* /image -1 clears the pending set and the indicator. */
        harness_submit(h, "/image -1");
        ASSERT_TRUE(strstr(harness_read(h),
                           "image: clipboard.png — dropped (0 pending)") !=
                    NULL);
        (void)render_frame(h);
        ASSERT_FALSE(status_has(h, "+1 img "));
        harness_free(h);
        nm_config_free(cfg);
    }
}

static void test_clip_attach_rides_the_next_submit(void)
{
    clip_tmpdir_begin();
    const char *png = chat_png_fixture("clip-submit.png");
    char body[512], script[400];
    snprintf(body, sizeof(body), "cat '%s' > \"$NM_CLIP_OUT\"\nexit 0\n",
             png);
    clip_script_write(script, sizeof(script), "clip-submit.sh", body);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "+1 img "));
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), 0u);

    harness_submit(h, "what is this?");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts), "\"type\":\"image_url\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "data:image/png;base64,") != NULL);
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "+1 img "));
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    harness_free(h);
    nm_config_free(cfg);
    chat_server_stop(&sc);
}

static void test_clip_no_image(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-none.sh", "exit 3\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);

    int empty = 0, noimg = 0;
    static const ClipTrigger ways[] = { CLIP_CTRL_V, CLIP_ALT_V,
                                        CLIP_PASTE_CMD, CLIP_EMPTY_PASTE };
    for (size_t i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        clip_fire(h, ways[i]);
        ASSERT_EQ(clip_drive_only(h, 5000), 0);
        ASSERT_EQ(clip_tmp_files(tmpdir), 0);
        ASSERT_EQ(nm_proc_count(), 0);
        if (ways[i] == CLIP_CTRL_V || ways[i] == CLIP_ALT_V)
            empty++;
        else
            noimg++;
        const char *out = harness_read(h);
        ASSERT_EQ(count_substr(out, "clipboard: empty"), empty);
        ASSERT_EQ(count_substr(out, "clipboard: no image"), noimg);
    }
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_no_image_never_reaches_the_wire(void)
{
    clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-none-wire.sh",
                      "exit 3\n");

    /* Control: one turn, no clip trigger. */
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "one");
    ASSERT_EQ(harness_drive(h, 500), 0);
    const char *sep = strstr(greq(sc.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep);
    char *control = strdup(sep + 4);
    ASSERT_NOT_NULL(control);
    harness_free(h);
    chat_server_stop(&sc);

    struct ServerScript sc2;
    script_init(&sc2, 1);
    sc2.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h2 = script_harness(&sc2, "ollama:local", "test-model");
    NmConfig *cfg = clip_cfg(h2, script);
    clip_fire(h2, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h2, 5000), 0);
    harness_submit(h2, "one");
    ASSERT_EQ(harness_drive(h2, 500), 0);
    const char *sep2 = strstr(greq(sc2.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep2);
    ASSERT_TRUE(strcmp(control, sep2 + 4) == 0);
    ASSERT_TRUE(strstr(harness_read(h2), "clipboard: empty") != NULL);
    free(control);
    harness_free(h2);
    nm_config_free(cfg);
    chat_server_stop(&sc2);
}

static void test_clip_text_fallback(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-text-prose.sh",
                      "printf 'hello clipboard' > \"$NM_CLIP_OUT\"\nexit 4\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "hello clipboard");
    tui_runtime_send(h->rt,
                     tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);

    /* A path list becomes mentions through the same classifier. */
    char p1[400], p2[400];
    snprintf(p1, sizeof(p1), "%s", chat_png_fixture("clip-text-a.png"));
    snprintf(p2, sizeof(p2), "%s", chat_png_fixture("clip-text-b.png"));
    char body[1024];
    snprintf(body, sizeof(body),
             "cat > \"$NM_CLIP_OUT\" <<'NMEOF'\n'%s' '%s'\nNMEOF\n"
             "exit 4\n",
             p1, p2);
    char script2[400];
    clip_script_write(script2, sizeof(script2), "clip-text-path.sh", body);
    h = harness_new("ollama:local", "test-model", NULL);
    cfg = clip_cfg(h, script2);
    clip_fire(h, CLIP_ALT_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    char want[1024];
    snprintf(want, sizeof(want), "@%s @%s ", p1, p2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    tui_runtime_send(h->rt,
                     tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_text_not_for_image_only(void)
{
    clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-text-none.sh",
                      "printf 'hello' > \"$NM_CLIP_OUT\"\nexit 4\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_PASTE_CMD);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    clip_fire(h, CLIP_EMPTY_PASTE);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_EQ(count_substr(harness_read(h), "clipboard: no image"), 2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_missing_hint_once(void)
{
    clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-missing.sh",
                      "exit 127\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    const char *out = harness_read(h);
    NmClipEnv env = { clip_real_getenv, NULL };
    const char *hint = nm_clip_image_missing_hint(nm_clip_image_host(), &env);
    ASSERT_TRUE(strstr(out, "clipboard helper missing") != NULL);
    ASSERT_TRUE(strstr(out, hint) != NULL);
    ASSERT_EQ(count_substr(out, "helper missing"), 1);
    clip_fire(h, CLIP_PASTE_CMD);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    out = harness_read(h);
    ASSERT_EQ(count_substr(out, "helper missing"), 2);
    ASSERT_EQ(count_substr(out, "clipboard helper missing"), 1);
    ASSERT_EQ(count_substr(out, "clipboard: helper missing"), 1);
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_timeout(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-timeout.sh",
                      "sleep 30\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_EQ(clip_tmp_files(tmpdir), 1);
    nm_test_clock_advance_ms(6000);
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    ASSERT_TRUE(strstr(harness_read(h), "clipboard: timed out") != NULL);
    ASSERT_EQ(nm_proc_count(), 0);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_interrupt_ladder_and_already_running(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    char script[400];
    clip_script_write(script, sizeof(script), "clip-long.sh", "sleep 30\n");

    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_EQ(clip_tmp_files(tmpdir), 1);
    clip_fire(h, CLIP_ALT_V);
    ASSERT_TRUE(strstr(harness_read(h),
                       "clipboard: a fetch is already running") != NULL);
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_EQ(clip_tmp_files(tmpdir), 1);

    /* Esc at idle cancels the fetch, not the app. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_proc_count(), 0);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));

    /* Ctrl+C (TUI_MSG_INTERRUPT) takes the same rung. */
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(nm_proc_count(), 1);
    tui_runtime_send(h->rt, tui_msg_interrupt());
    tui_runtime_flush(h->rt);
    ASSERT_EQ(nm_proc_count(), 0);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));
    harness_free(h);
    nm_config_free(cfg);

    /* A second Esc, with a turn running, cancels the turn. */
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" two\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.delay_us = 1000;
    AppHarness *h2 = script_harness(&sc, "ollama:local", "test-model");
    NmConfig *cfg2 = clip_cfg(h2, script);
    harness_submit(h2, "hi");
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_STREAMING);
    clip_fire(h2, CLIP_CTRL_V);
    ASSERT_EQ(nm_proc_count(), 1);
    tui_runtime_send(h2->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h2->rt);
    ASSERT_EQ(nm_proc_count(), 0);
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_STREAMING);
    tui_runtime_send(h2->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h2->rt);
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_IDLE);
    ASSERT_TRUE(rec_says(rec(h2), "🛑 interrupted"));
    harness_free(h2);
    nm_config_free(cfg2);
    chat_server_stop(&sc);
}

static void test_clip_bad_outputs(void)
{
    const char *tmpdir = clip_tmpdir_begin();

    /* Non-image bytes: the attach refuses, not a crash. */
    char script[400];
    clip_script_write(script, sizeof(script), "clip-notimg.sh",
                      "printf 'not an image' > \"$NM_CLIP_OUT\"\nexit 0\n");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_TRUE(strstr(harness_read(h),
                       "image: clipboard.png — not attached: unknown "
                       "container") != NULL);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);

    /* 8 MiB + 1: too large. */
    clip_script_write(script, sizeof(script), "clip-big.sh",
                      "dd if=/dev/zero of=\"$NM_CLIP_OUT\" bs=1048576 "
                      "count=9 2>/dev/null\nexit 0\n");
    h = harness_new("ollama:local", "test-model", NULL);
    cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 10000), 0);
    ASSERT_TRUE(strstr(harness_read(h),
                       "image: clipboard.png — not attached: too large") !=
                NULL);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);

    /* A non-protocol exit: the last stderr line is shown. */
    clip_script_write(script, sizeof(script), "clip-failed.sh",
                      "echo boom >&2\nexit 1\n");
    h = harness_new("ollama:local", "test-model", NULL);
    cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_TRUE(strstr(harness_read(h), "clipboard: failed: boom") != NULL);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    harness_free(h);
    nm_config_free(cfg);
}

/* D5, the riskiest cell: the turn streams in chunks; Ctrl+V attaches a
 * pending image mid-stream. The naming line is a notice (closes the live
 * run), nothing is displayed, the answer is intact, the in-flight
 * request is untouched, Enter stays a no-op, and the next submit carries
 * the image once (the echo shows it once). */
static void test_clip_busy_attach(void)
{
    clip_tmpdir_begin();
    const char *png = chat_png_fixture("clip-busy.png");
    char body[512], script[400];
    snprintf(body, sizeof(body), "cat '%s' > \"$NM_CLIP_OUT\"\nexit 0\n",
             png);
    clip_script_write(script, sizeof(script), "clip-busy.sh", body);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.paced = 1;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"alpha \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"beta\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"got it\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    NmConfig *cfg = clip_cfg(h, script);

    harness_submit(h, "hi");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    for (int i = 0; i < 20; i++) {
        if (rec_says(rec(h), "alpha"))
            break;
        harness_serve_paced_once(h);
    }
    /* The attach must land BETWEEN the deltas: pin the seam the server's
     * rendezvous buys instead of letting the drive overshoot on a slow
     * runner and putting "beta" ahead of the notice. */
    ASSERT_FALSE(rec_says(rec(h), "beta"));
    NmTranscript *t = rec(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    size_t alpha_at = rec_find(t, NM_TR_RUN, "alpha");
    ASSERT_TRUE(alpha_at != (size_t)-1);
    char *inflight = strdup(greq(sc.ts));
    ASSERT_NOT_NULL(inflight);

    /* Mid-stream attach, serviced alone so the server does not advance. */
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_TRUE(rec_says(rec(h), "image: clipboard.png — PNG 64x32, 126 B"));
    ASSERT_TRUE(rec_says_role(rec(h), NM_SGR_TOOL,
                              "image: clipboard.png — PNG 64x32"));
    size_t note_at = rec_find(rec(h), NM_TR_SYS, "image: clipboard.png");
    ASSERT_TRUE(note_at != (size_t)-1);
    ASSERT_TRUE(alpha_at < note_at);
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), 0u); /* nothing displayed */
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "+1 img "));
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);
    ASSERT_TRUE(strcmp(greq(sc.ts), inflight) == 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Enter is the busy no-op; the input stays empty. */
    harness_enter(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);

    /* Finish the turn: both chunks intact, the answer not split by the
     * notice. */
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, "alpha"));
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, "beta"));
    size_t beta_at = rec_find(rec(h), NM_TR_RUN, "beta");
    ASSERT_TRUE(beta_at != (size_t)-1);
    ASSERT_TRUE(beta_at > note_at);

    /* The next submit (empty text, one pending image) carries it once. */
    harness_enter(h);
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_ts_requests(sc.ts), 2);
    ASSERT_EQ(count_substr(greq(sc.ts), "\"type\":\"image_url\""), 1);
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), 1u);
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "+1 img "));
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    free(inflight);
    harness_free(h);
    nm_config_free(cfg);
    chat_server_stop(&sc);
}

/* D7: a fetch that outlives its chat is dropped (temp unlinked, no
 * note, nothing attached). */
static void test_clip_stale_result_is_dropped(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    const char *png = chat_png_fixture("clip-stale.png");
    char body[512], script[400];
    snprintf(body, sizeof(body), "cat '%s' > \"$NM_CLIP_OUT\"\nexit 0\n",
             png);
    clip_script_write(script, sizeof(script), "clip-stale.sh", body);
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = clip_cfg(h, script);
    clip_fire(h, CLIP_CTRL_V);
    ASSERT_EQ(nm_proc_count(), 1);
    ASSERT_EQ(clip_tmp_files(tmpdir), 1);

    /* The new-chat boundary runs before the result is dispatched. */
    harness_submit(h, "/new");
    ASSERT_EQ(clip_drive_only(h, 5000), 0);
    ASSERT_EQ(nm_proc_count(), 0);
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    ASSERT_FALSE(rec_says(rec(h), "clipboard.png"));
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "+1 img "));
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    harness_free(h);
    nm_config_free(cfg);
}

static void test_clip_off_disables_every_trigger(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_CLIPBOARD_IMAGE_CMD,
                                    "off"),
              0);
    static const ClipTrigger ways[] = { CLIP_CTRL_V, CLIP_ALT_V,
                                        CLIP_PASTE_CMD, CLIP_EMPTY_PASTE };
    int n = 0;
    for (size_t i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        clip_fire(h, ways[i]);
        n++;
        const char *out = harness_read(h);
        ASSERT_EQ(count_substr(out, "clipboard: disabled "
                                    "(clipboard_image_cmd = off)"),
                  n);
        ASSERT_EQ(nm_proc_count(), 0);
        ASSERT_EQ(clip_tmp_files(tmpdir), 0);
        ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    }
    /* Ctrl+Shift+V is nacre's, not ours. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_NONE, 'v',
                                        TUI_MOD_CTRL | TUI_MOD_SHIFT));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(count_substr(harness_read(h),
                           "clipboard: disabled (clipboard_image_cmd = off)"),
              n);
    ASSERT_EQ(nm_proc_count(), 0);
    harness_free(h);
    nm_config_free(cfg);
}

#endif /* !_WIN32 */

/* ---------------------------------------------------------------- */
/* Terminal clipboard paste events (clip_term.h + OSC 5522 wiring)   */
/* ---------------------------------------------------------------- */

static int clipboard_events_declared(AppHarness *h)
{
    DynamicBuffer *b = dynamic_buffer_create(4096);
    if (!b)
        return -1;
    TuiView v = app_view(h, b);
    dynamic_buffer_destroy(b);
    return v.clipboard_events;
}

static TuiClipboardMsg clip_types_msg(const char *types, const char *pw,
                                      int primary)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_TYPES;
    m.data = strdup(types ? types : "");
    m.len = strlen(m.data);
    m.pw = pw ? strdup(pw) : NULL;
    m.primary = primary;
    return m;
}

static void clip_term_send(AppHarness *h, TuiClipboardMsg *m)
{
    TuiMsg msg = tui_msg_clipboard(m);
    tui_runtime_send(h->rt, msg);
    tui_msg_free(&msg);
    tui_runtime_flush(h->rt);
}

static void clip_term_types(AppHarness *h, const char *types, const char *pw,
                            int primary)
{
    TuiClipboardMsg m = clip_types_msg(types, pw, primary);
    clip_term_send(h, &m);
}

static void clip_term_data(AppHarness *h, const char *mime, const void *bytes,
                           size_t len)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_DATA;
    m.mime = strdup(mime);
    m.data = malloc(len + 1);
    if (len)
        memcpy(m.data, bytes, len);
    m.data[len] = '\0';
    m.len = len;
    clip_term_send(h, &m);
}

static void clip_term_error(AppHarness *h, const char *status)
{
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    m.kind = TUI_CLIP_ERROR;
    m.data = strdup(status);
    m.len = strlen(m.data);
    clip_term_send(h, &m);
}

static void test_clip_term_view_declaration(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    ASSERT_EQ(clipboard_events_declared(h), 0);
    harness_probe(h, TERM_REPLY_ALL);
    ASSERT_EQ(clipboard_events_declared(h), 0);
    harness_free(h);

    h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_TERMINAL_CLIPBOARD, "off"),
              0);
    harness_probe(h, TERM_REPLY_CLIP);
    ASSERT_EQ(clipboard_events_declared(h), 0);
    harness_free(h);
    nm_config_free(cfg);

    h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    ASSERT_EQ(clipboard_events_declared(h), 1);
    harness_free(h);
}

static void test_clip_term_types_requests_one_type(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    TuiClipboardMsg m = clip_types_msg("image/png text/plain", "P", 0);
    TuiMsg msg = tui_msg_clipboard(&m);
    TuiUpdateResult r = nm_chat_app_component(h->app)->update(
        (TuiModel *)h->app, msg);
    ASSERT_NOT_NULL(r.cmd);
    ASSERT_EQ(r.cmd->type, TUI_CMD_CLIPBOARD_READ);
    ASSERT_STR_EQ(r.cmd->payload.clip_read.mimes, "image/png");
    ASSERT_STR_EQ(r.cmd->payload.clip_read.password, "P");
    ASSERT_STR_EQ(r.cmd->payload.clip_read.name, "Paste event");
    ASSERT_EQ(r.cmd->payload.clip_read.primary, 0);
    tui_cmd_free(r.cmd);
    tui_msg_free(&msg);
    harness_free(h);
}

static void test_clip_term_image_attaches(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "image/png text/plain", "P", 0);
    clip_term_data(h, "image/png", CHAT_PNG, sizeof(CHAT_PNG));
    ASSERT_TRUE(rec_says(rec(h), "image: clipboard.png — PNG 64x32, 126 B"));
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "+1 img "));
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: 1 pending") != NULL);
    harness_free(h);
}

static void test_clip_term_uri_list_mentions_and_undo(void)
{
    clip_tmpdir_begin();
    char path[TEST_SCRATCH_DIR_MAX + 80], uri[TEST_SCRATCH_DIR_MAX + 120];
    snprintf(path, sizeof(path), "%s", chat_png_fixture("clip-term-uri.png"));
    snprintf(uri, sizeof(uri), "%s%s",
             path[0] == '/' ? "file://" : "file:///", path);
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "text/uri-list", "P", 0);
    clip_term_data(h, "text/uri-list", uri, strlen(uri));
    char want[512];
    snprintf(want, sizeof(want), "@%s ", path);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    harness_free(h);
}

static void test_clip_term_text_lands_in_the_prompt(void)
{
    clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "text/plain", "P", 0);
    clip_term_data(h, "text/plain", "hello", 5);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "hello");
    harness_free(h);
}

static void test_clip_term_error_is_notice_only(void)
{
    clip_tmpdir_begin();
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "one");
    ASSERT_EQ(harness_drive(h, 500), 0);
    const char *sep = strstr(greq(sc.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep);
    char *control = strdup(sep + 4);
    ASSERT_NOT_NULL(control);
    harness_free(h);
    chat_server_stop(&sc);

    struct ServerScript sc2;
    script_init(&sc2, 1);
    sc2.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h2 = script_harness(&sc2, "ollama:local", "test-model");
    clip_term_types(h2, "image/png", "P", 0);
    clip_term_error(h2, "EPERM");
    ASSERT_TRUE(rec_says(rec(h2),
                         "clipboard: the terminal refused the read"));
    harness_submit(h2, "one");
    ASSERT_EQ(harness_drive(h2, 500), 0);
    const char *sep2 = strstr(greq(sc2.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep2);
    ASSERT_TRUE(strcmp(control, sep2 + 4) == 0);
    free(control);
    harness_free(h2);
    chat_server_stop(&sc2);
}

static void test_clip_term_busy_delivery_is_a_notice(void)
{
    clip_tmpdir_begin();
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.paced = 1;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"alpha \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"beta\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"got it\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "hi");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    for (int i = 0; i < 20; i++) {
        if (rec_says(rec(h), "alpha"))
            break;
        harness_serve_paced_once(h);
    }
    /* The attach must land BETWEEN the deltas: pin the seam the server's
     * rendezvous buys instead of letting the drive overshoot on a slow
     * runner and putting "beta" ahead of the notice. */
    ASSERT_FALSE(rec_says(rec(h), "beta"));
    NmTranscript *t = rec(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    size_t alpha_at = rec_find(t, NM_TR_RUN, "alpha");
    ASSERT_TRUE(alpha_at != (size_t)-1);
    char *inflight = strdup(greq(sc.ts));
    ASSERT_NOT_NULL(inflight);

    clip_term_types(h, "image/png", "P", 0);
    clip_term_data(h, "image/png", CHAT_PNG, sizeof(CHAT_PNG));
    ASSERT_TRUE(rec_says(rec(h), "image: clipboard.png — PNG 64x32, 126 B"));
    ASSERT_TRUE(rec_says_role(rec(h), NM_SGR_TOOL,
                              "image: clipboard.png — PNG 64x32"));
    size_t note_at = rec_find(rec(h), NM_TR_SYS, "image: clipboard.png");
    ASSERT_TRUE(note_at != (size_t)-1);
    ASSERT_TRUE(alpha_at < note_at);
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), 0u);
    (void)render_frame(h);
    ASSERT_TRUE(status_has(h, "+1 img "));
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);
    ASSERT_TRUE(strcmp(greq(sc.ts), inflight) == 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    harness_enter(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);

    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, "alpha"));
    ASSERT_TRUE(rec_says_kind(rec(h), NM_TR_RUN, "beta"));
    size_t beta_at = rec_find(rec(h), NM_TR_RUN, "beta");
    ASSERT_TRUE(beta_at != (size_t)-1);
    ASSERT_TRUE(beta_at > note_at);

    harness_enter(h);
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_ts_requests(sc.ts), 2);
    ASSERT_EQ(count_substr(greq(sc.ts), "\"type\":\"image_url\""), 1);
    free(inflight);
    harness_free(h);
    chat_server_stop(&sc);
}

static void test_clip_term_stale_result_dropped(void)
{
    const char *tmpdir = clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "image/png", "P", 0);
    harness_submit(h, "/new");
    clip_term_data(h, "image/png", CHAT_PNG, sizeof(CHAT_PNG));
    ASSERT_FALSE(rec_says(rec(h), "clipboard.png"));
    ASSERT_EQ(clip_tmp_files(tmpdir), 0);
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, "+1 img "));
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    harness_free(h);
}

static void test_clip_term_escape_cancels_wait(void)
{
    clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "text/plain", "P", 0);
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    clip_term_data(h, "text/plain", "hello", 5);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));

    /* Ctrl+C takes the same rung. */
    clip_term_types(h, "text/plain", "P", 0);
    tui_runtime_send(h->rt, tui_msg_interrupt());
    tui_runtime_flush(h->rt);
    clip_term_data(h, "text/plain", "hello", 5);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
    ASSERT_FALSE(tui_runtime_should_quit(h->rt));
    harness_free(h);
}

static void test_clip_term_timeout(void)
{
    clip_tmpdir_begin();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_probe(h, TERM_REPLY_CLIP);
    clip_term_types(h, "image/png", "P", 0);
    nm_test_clock_advance_ms(6000);
    nm_chat_app_tick(h->app);
    tui_runtime_flush(h->rt);
    ASSERT_TRUE(rec_says(rec(h), "clipboard: timed out"));
    clip_term_data(h, "image/png", CHAT_PNG, sizeof(CHAT_PNG));
    ASSERT_FALSE(rec_says(rec(h), "clipboard.png"));
    harness_free(h);
}

static void test_image_command_attaches_lists_and_drops(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    const char *path = chat_png_fixture("chat-img.png");
    chat_img_cmd(h, path);
    const char *out = harness_read(h);
    /* the attach line: alt, format, dims, size */
    ASSERT_TRUE(strstr(out, "image: chat-img.png — PNG 64x32, 126 B") != NULL);

    /* bare /image lists the pending set, numbered (the -n argument) */
    harness_submit(h, "/image");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "images: 1 pending") != NULL);
    ASSERT_TRUE(strstr(out, "1  chat-img.png — PNG 64x32, 126 B") != NULL);

    /* /image -1 drops it (and says what went) */
    harness_submit(h, "/image -1");
    ASSERT_TRUE(strstr(harness_read(h),
                       "image: chat-img.png — dropped (0 pending)") != NULL);
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
}

static void test_image_command_refusals(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    /* unreadable: named, not attached */
    harness_submit(h, "/image /nonexistent-dir/nm-chat-img.png");
    ASSERT_TRUE(strstr(harness_read(h),
                       "not attached: source unreadable") != NULL);

    /* not a container we know */
    char txt[300];
    snprintf(txt, sizeof(txt), "%s/nm-chat-notimage.txt", test_scratch_dir());
    write_file_at(txt, "plain text, no image here");
    chat_img_cmd(h, txt);
    ASSERT_TRUE(strstr(harness_read(h),
                       "not attached: unknown container") != NULL);

    /* over the WIRE cap: refused locally, because those bytes would
     * ride every request */
    char big[300];
    snprintf(big, sizeof(big), "%s/nm-chat-big.png", test_scratch_dir());
    FILE *f = fopen(big, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(CHAT_PNG, 1, sizeof(CHAT_PNG), f);
    ASSERT_EQ(fseek(f, (long)NM_IMAGE_MAX_WIRE_BYTES, SEEK_SET), 0);
    fputc('x', f);
    fclose(f);
    chat_img_cmd(h, big);
    ASSERT_TRUE(strstr(harness_read(h), "not attached: too large") != NULL);

    /* dropping from an empty set is an error, not a crash */
    harness_submit(h, "/image -3");
    ASSERT_TRUE(strstr(harness_read(h), "is not a pending image") != NULL);

    /* nothing was ever attached */
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
}

/* The subcommands are matched as WHOLE words, so a path that merely
 * starts with one is still a path: /image save.png attaches a file
 * named save.png, it does not save anything. */
static void test_image_subcommands_are_whole_words(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    const char *path = chat_png_fixture("save.png");
    chat_img_cmd(h, path);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "image: save.png — PNG 64x32, 126 B") != NULL);
    /* It is PENDING (the attach side), not a save. */
    harness_submit(h, "/image");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "images: 1 pending") != NULL);
    ASSERT_TRUE(strstr(out, "1  save.png — PNG 64x32, 126 B") != NULL);
    ASSERT_TRUE(strstr(out, "saved image") == NULL);
}

/* The pending set is consumed by the next message, the wire carries the
 * parts array, and the transcript shows the CAPTURED bytes (the echo is
 * the same IMAGE markdown the model's own images arrive as). */
static void test_img_submit_sends_parts_and_echoes(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = "data: {\"choices\":[{\"delta\":{\"content\":\"a test "
                "image\"}}]}\n\n"
                "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    const char *path = chat_png_fixture("chat-img-send.png");
    chat_img_cmd(h, path);

    harness_submit(h, "what is this?");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* the wire: content is a parts array — the text part first, then
     * the frozen image part */
    ASSERT_TRUE(strstr(greq(sc.ts),
                       "\"content\":[{\"type\":\"text\",\"text\":\"what is "
                       "this?\"},{\"type\":\"image_url\",") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "\"type\":\"image_url\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "\"detail\"") == NULL);

    /* The tmpfile terminal never answers the profile probe; do the
     * verdict by hand and flush once more (exactly what the real
     * loop's tick does), so the held image batch commits as its
     * marker. The marker carries the alt, the format and the dims —
     * and never the payload. */
    harness_probe(h, NULL);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "chat-img-send.png") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "base64,") == NULL);

    /* the pending set was consumed by the turn */
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
}

/* Vision gating is a warning, never a refusal (the wire takes the
 * image and the model answers blind), and the
 * catalog flag is the only authority. opencode:go's static catalog
 * carries text-only ids; the offline pin keeps the lookup static. */
static void test_img_text_only_model_warns(void)
{
    /* glm-5.3: the shipped (models.dev) table says text-only. */
    AppHarness *h = harness_new("opencode:go", "glm-5.3", NULL);

    const char *path = chat_png_fixture("chat-img-warn.png");
    chat_img_cmd(h, path);
    const char *out = harness_read(h);
    /* attached all the same — the warning is a note, not a refusal */
    ASSERT_TRUE(strstr(out, "image: chat-img-warn.png — PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "note: glm-5.3 is text-only — the "
                            "provider strips image content") != NULL);

    /* the /model twin: the conversation already carries an image, and
     * the new model is text-only too */
    harness_submit(h, "/model deepseek-v4-pro");
    ASSERT_TRUE(strstr(harness_read(h),
                       "note: deepseek-v4-pro is text-only — the provider "
                       "strips the 1 image in this conversation") != NULL);
}

/* A provider switch rebuilds the agent — and the session owns the
 * attached images, so the pending set dies with it. That is reported,
 * never silent (an id into a dead store would be worse). */
static void test_img_pending_dropped_on_provider_switch(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    const char *path = chat_png_fixture("chat-img-switch.png");
    chat_img_cmd(h, path);
    ASSERT_TRUE(strstr(harness_read(h), "1 pending") == NULL ||
                strstr(harness_read(h), "image: chat-img-switch.png") != NULL);

    harness_submit(h, "/provider ollama:local");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "— provider: ollama:local (fresh session) —") != NULL);
    ASSERT_TRUE(strstr(out,
                       "image: 1 pending attachment dropped with the "
                       "session") != NULL);
    /* the set is empty afterwards */
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
}

/* A terminal that renders images shows the attached image AT THE ATTACH
 * ("if supported"), and the turn that carries it does not show it a
 * second time: one image, one transmission. The profile is the
 * runtime's — resolved by hand here, since the tmpfile terminal never
 * answers the probe.
 *
 * The count and the order are the RECORD's (transcript.h): the image is
 * an event the app posts, and the APC byte scan this used to make was
 * nacre's spelling of our decision — pinned once in nacre's own suite,
 * and here read from the record instead (the transport spec the commit
 * pass completed says the picture rendered, and says HOW). */
static void test_img_attach_shows_the_image_when_supported(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = "data: {\"choices\":[{\"delta\":{\"content\":\"a test "
                "image\"}}]}\n\n"
                "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* The terminal answered the kitty query: images are supported. */
    harness_probe(h, TERM_REPLY_KITTY);

    const char *path = chat_png_fixture("chat-img-attach.png");
    chat_img_cmd(h, path);
    const char *out = harness_read(h);
    /* the attach line, then the image itself — not its marker */
    ASSERT_NOT_NULL(strstr(out, "image: chat-img-attach.png — PNG 64x32"));
    ASSERT_TRUE(strstr(out, "no graphics support") == NULL);
    /* one image EVENT, recorded below the line that names it, with the
     * transport the commit pass decided */
    NmTranscript *t = rec(h);
    ASSERT_EQ(nm_transcript_len(t), (size_t)3);
    ASSERT_EQ(rec_at(t, 1)->kind, NM_TR_SYS);
    ASSERT_NOT_NULL(strstr(rec_txt(rec_at(t, 1)), "image: chat-img-attach.png"));
    ASSERT_EQ(rec_at(t, 2)->kind, NM_TR_IMAGE);
    ASSERT_EQ(rec_at(t, 2)->image_id, 1);
    ASSERT_EQ(rec_at(t, 2)->image_transport, (int)TUI_IMAGE_KITTY);

    /* A second /image opens its OWN block: the attach finalizes the first
     * (its blank is the classifier's prev line), so the second image
     * renders too instead of continuing the first as a paragraph. */
    const char *path2 = chat_png_fixture("chat-img-attach2.png");
    chat_img_cmd(h, path2);
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "image: chat-img-attach2.png — PNG 64x32") != NULL);
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), (size_t)2);

    /* Submit: the wire carries the parts, and neither image is re-shown
     * under the user's line (the attaches' transmissions are the only
     * ones). */
    harness_submit(h, "what is this?");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts),
                       "\"content\":[{\"type\":\"text\",\"text\":\"what is "
                       "this?\"},{\"type\":\"image_url\",") != NULL);
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "a test image") != NULL); /* the answer */
    /* and neither image is re-shown: the attaches' events are the
     * only two. */
    ASSERT_EQ(rec_count(h, NM_TR_IMAGE), (size_t)2);
}

/* The `read_file` image family: one canned turn whose tool call reads a
 * PNG, and what the app makes of the result. The differences between the
 * cases are the terminal's graphics gate and the model's vision — never
 * the tool — so a case is that state plus what the transcript must then
 * carry. */
typedef struct
{
    const char *file; /* the PNG fixture's name */
    const char *lead; /* content the model streams before the call */
    int resolve;      /* resolve the terminal profile at all */
    int kitty;        /* ... and say it takes kitty graphics */
    const char *provider, *model;
    int apc;                   /* kitty payloads expected (-1: do not count) */
    int wire_parts;            /* the fan-out put an image part on the wire */
    const char *answer;        /* the round's closing answer */
    const char *warn;          /* the note the app adds, if any */
    const char *const *absent; /* bytes the output must not carry */
} ToolImageCase;

static void tool_image_run(const ToolImageCase *c)
{
    const char *png = chat_png_fixture(c->file);

    /* The tool call, with the model's own text ahead of it when the case
     * streams some: a paragraph already in progress is what used to turn
     * the image into committed TEXT. */
    char lead[128];
    lead[0] = '\0';
    if (c->lead)
        snprintf(lead, sizeof(lead),
                 "data: {\"choices\":[{\"delta\":{\"content\":\"%s\"}}]}\n\n",
                 c->lead);
    char sse0[1400];
    snprintf(sse0, sizeof(sse0),
             "%s"
             "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
             "\"id\":\"call_img\",\"type\":\"function\",\"function\":"
             "{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"%s"
             "\\\"}\"}}]}}]}\n\n"
             "data: [DONE]\n\n",
             lead, png);
    char sse1[256];
    snprintf(sse1, sizeof(sse1),
             "data: {\"choices\":[{\"delta\":{\"content\":\"%s\"}}]}\n\n"
             "data: [DONE]\n\n",
             c->answer);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] = sse0;
    sc.sse[1] = sse1;
    AppHarness *h = script_harness(&sc, c->provider, c->model);
    /* The terminal's answer, when the case is about a resolved profile:
     * the kitty ack for a graphics terminal, nothing at all for one that
     * said nothing (an unresolved probe is the app's "no decision yet"
     * state and is exercised by its own case). */
    if (c->resolve)
        harness_probe(h, c->kitty ? TERM_REPLY_KITTY : NULL);

    harness_submit(h, "look at this");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    /* The panel names the image (alt · format · dims · size) whatever the
     * terminal can do with it: it is the record. */
    char panel[320];
    snprintf(panel, sizeof(panel), "[image] %s \xe2\x80\x94 PNG 64x32",
             c->file);
    const char *named = strstr(out, panel);
    ASSERT_NOT_NULL(named);
    if (c->apc >= 0) {
        /* The record's count, order and verdict (the image lands UNDER
         * its own panel, exactly once — the APC scan this used to make
         * was nacre's spelling of the same decision). */
        NmTranscript *t = rec(h);
        size_t images = 0, first_img = 0, named_at = 0, lead_at = 0;
        for (size_t i = 0; i < nm_transcript_len(t); i++) {
            const NmTrEntry *e = rec_at(t, i);
            if (e->kind == NM_TR_IMAGE) {
                if (!images++)
                    first_img = i;
                continue;
            }
            if (!named_at && strstr(rec_txt(e), panel))
                named_at = i;
            if (!lead_at && c->lead && e->kind == NM_TR_RUN &&
                strstr(rec_txt(e), c->lead))
                lead_at = i;
        }
        ASSERT_EQ(images, (size_t)c->apc);
        if (c->apc > 0) {
            ASSERT_TRUE(named_at < first_img);
            if (c->lead)
                ASSERT_TRUE(lead_at < first_img);
        }
    }
    if (c->wire_parts)
        ASSERT_TRUE(strstr(greq(sc.ts), "\"type\":\"image_url\"") != NULL);
    if (c->warn)
        ASSERT_TRUE(strstr(out, c->warn) != NULL);
    for (const char *const *a = c->absent; a && *a; a++)
        ASSERT_TRUE(strstr(out, *a) == NULL);
    ASSERT_TRUE(strstr(out, c->answer) != NULL);
}

static const char *const g_no_data_url[] = { "data:image/png;base64,", "![",
                                             NULL };

static const ToolImageCase tool_image_cases[] = {
    /* A graphics terminal: the image renders (kitty APC) at the panel,
     * the fan-out rode the wire as a parts array (the synthetic user
     * message), and the answer follows the block. */
    { .file = "nm-chat-tool-img.png",
      .resolve = 1,
      .kitty = 1,
      .provider = "ollama:local",
      .model = "test-model",
      .apc = 1,
      .wire_parts = 1,
      .answer = "i see it" },

    /* The draft §4 repro: the model streams content text, THEN calls
     * read_file on a PNG. The image must reach the terminal as its own
     * explicit unit — before the image-unit seam the image line was
     * posted as TEXT after a non-blank content line, so the classifier
     * saw a paragraph in progress and committed ~the whole base64
     * payload into the transcript as literal text. The kitty APC
     * legitimately carries base64, so the check is the data-URL text
     * form, not a bare base64 substring. */
    { .file = "nm-chat-tool-img-after-text.png",
      .lead = "Let me read that.",
      .resolve = 1,
      .kitty = 1,
      .provider = "ollama:local",
      .model = "test-model",
      .apc = 1,
      .answer = "i see it",
      .absent = g_no_data_url },

    /* A resolved profile with NO graphics support: nothing is posted,
     * the panel's result line IS the record, and there is no marker
     * duplicated under it (unlike /image, there is no later submit echo
     * to carry one). */
    { .file = "nm-chat-tool-img-dumb.png",
      .resolve = 1,
      .kitty = 0,
      .provider = "ollama:local",
      .model = "test-model",
      .apc = 0,
      .answer = "i see it",
      .absent = (const char *const[]){ "no graphics support", NULL } },

    /* A text-only model: the image is still attached and fanned out (the
     * wire takes it; the provider strips it), and the app says so.
     * deepseek-v4-pro is text-only in the offline catalog (the shipped
     * table is models.dev's snapshot — the model is picked from the ones
     * it carries today). */
    { .file = "nm-chat-tool-img-warn.png",
      .provider = "opencode:go",
      .model = "deepseek-v4-pro",
      .apc = -1,
      .answer = "blind answer",
      .warn = "note: deepseek-v4-pro is text-only \xe2\x80\x94 the provider "
              "strips the image read_file attached" },
};

static void test_tool_read_file_image(void)
{
    for (size_t i = 0;
         i < sizeof(tool_image_cases) / sizeof(tool_image_cases[0]); i++)
        tool_image_run(&tool_image_cases[i]);
}
/* ---------------------------------------------------------------- */
/* Imagegen: a model-generated image renders                           */
/* through the one IMAGE-block pipeline                                */
/* ---------------------------------------------------------------- */

/* The received image's data URL (the 64x32 PNG fixture, base64'd). */
static void chat_recv_image_url(char *out, size_t cap)
{
    size_t b64_len = 0;
    char *b64 = nm_image_b64_encode(CHAT_PNG, sizeof(CHAT_PNG), &b64_len);
    snprintf(out, cap, "data:image/png;base64,%s", b64 ? b64 : "");
    free(b64);
}

/* The whole image arrives as ONE delta.images event, posts the same
 * markdown block /image posts, and renders through the one profile
 * ladder (kitty APC here). The editing turn replays it message-level. */
static void test_recv_image_renders_through_image_block(void)
{
    char url[256];
    chat_recv_image_url(url, sizeof(url));
    char sse0[1200];
    snprintf(sse0, sizeof(sse0),
             "data: {\"choices\":[{\"delta\":{\"content\":\"\",\"images\":"
             "[{\"type\":\"image_url\",\"image_url\":{\"url\":\"%s\"}}]}}]}"
             "\n\n"
             "data: {\"choices\":[{\"delta\":{\"content\":\"made it\"}}]}"
             "\n\n"
             "data: [DONE]\n\n",
             url);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] = sse0;
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"now blue\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* A graphics terminal: the image renders (kitty APC). The reply
     * the harness feeds is the terminal's own ack. */
    harness_probe(h, TERM_REPLY_KITTY);

    harness_submit(h, "draw one");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    /* ONE image event (the block commits once), recorded before the
     * answer's run. */
    NmTranscript *t = rec(h);
    size_t images = 0, first_img = 0, answer_at = 0;
    for (size_t i = 0; i < nm_transcript_len(t); i++) {
        const NmTrEntry *e = rec_at(t, i);
        if (e->kind == NM_TR_IMAGE) {
            if (!images++)
                first_img = i;
        } else if (!answer_at && e->kind == NM_TR_RUN &&
                   strstr(rec_txt(e), "made it")) {
            answer_at = i;
        }
    }
    ASSERT_EQ(images, (size_t)1);
    ASSERT_EQ(rec_at(t, first_img)->image_id, 1);
    ASSERT_EQ(rec_at(t, first_img)->image_transport, (int)TUI_IMAGE_KITTY);
    ASSERT_TRUE(first_img < answer_at);
    /* The caption a rendered picture needs (a picture carries no text
     * of its own): the id /image save takes, and the facts. */
    ASSERT_TRUE(strstr(out, "image #1 — PNG 64x32, 126 B") != NULL);
    /* the payload is never the transcript's text */
    ASSERT_TRUE(strstr(out, "base64,") == NULL);

    /* The editing turn: the assistant message replays the image
     * message-level (the probed shape), verbatim. */
    harness_submit(h, "make it blue");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts),
                       "\"role\":\"assistant\",\"content\":\"made it\","
                       "\"images\":[{\"type\":\"image_url\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), url) != NULL);
}

/* The same round on a terminal without graphics: the block commits as
 * the one-line MARKER (alt · format · dims · size), never the
 * payload — there is no second showing to dedupe against, so the
 * marker IS the record. */
static void test_recv_image_marker_on_dumb_terminal(void)
{
    char url[256];
    chat_recv_image_url(url, sizeof(url));
    char sse0[1200];
    snprintf(sse0, sizeof(sse0),
             "data: {\"choices\":[{\"delta\":{\"content\":\"\",\"images\":"
             "[{\"type\":\"image_url\",\"image_url\":{\"url\":\"%s\"}}]}}]}"
             "\n\n"
             "data: {\"choices\":[{\"delta\":{\"content\":\"made it\"}}]}"
             "\n\n"
             "data: [DONE]\n\n",
             url);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = sse0;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* Resolved, no graphics: the terminal answered nothing. */
    harness_probe(h, NULL);

    harness_submit(h, "draw one");
    ASSERT_EQ(harness_drive(h, 500), 0);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    /* The caption names the image — the id /image save takes — and the
     * first
     * image of a chat spells the command out once. */
    ASSERT_TRUE(strstr(out, "image #1") != NULL);
    ASSERT_TRUE(strstr(out, "/image save") != NULL);
    /* The block's own marker: the alt, the format, the dims. */
    ASSERT_TRUE(strstr(out, "\xe2\x96\x92 image") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "base64,") == NULL); /* never the payload */
    ASSERT_TRUE(strstr(out, "made it") != NULL);
}

/* ---------------------------------------------------------------- */
/* /image save — the image that has no file of its own               */
/* ---------------------------------------------------------------- */

/* Read a whole file; its byte count, or -1. */
static long chat_slurp(const char *path, unsigned char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return (long)n;
}

/* A received image is persisted by the APP, byte for byte: /image save
 * takes the id its caption printed, writes the conversation's own bytes
 * (no re-encode), and /image save list reads a chat back by the same
 * number. */
static void test_image_save_writes_the_received_image(void)
{
    char url[256];
    chat_recv_image_url(url, sizeof(url));
    char sse0[1200];
    snprintf(sse0, sizeof(sse0),
             "data: {\"choices\":[{\"delta\":{\"content\":\"\",\"images\":"
             "[{\"type\":\"image_url\",\"image_url\":{\"url\":\"%s\"}}]}}]}"
             "\n\n"
             "data: {\"choices\":[{\"delta\":{\"content\":\"made it\"}}]}"
             "\n\n"
             "data: [DONE]\n\n",
             url);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = sse0;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* A terminal without graphics: the caption is the image's only
     * name — exactly the case /image save exists for. The harness
     * settles the probe with an empty verdict. */
    harness_probe(h, NULL);

    harness_submit(h, "draw one");
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* /image list: the chat read back, by the number the caption
     * gave. */
    harness_submit(h, "/image list");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "images: 1 in this conversation") != NULL);
    ASSERT_TRUE(strstr(out, "#1  image — PNG 64x32, 126 B") != NULL);

    /* Bare /image save writes the newest image under the deterministic
     * name (ask mode's shape) and says what it wrote. */
    harness_submit(h, "/image save");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "saved image #1 → nevermore-image-1.png") != NULL);
    unsigned char got[512];
    long n = chat_slurp("nevermore-image-1.png", got, sizeof(got));
    ASSERT_EQ(n, (long)sizeof(CHAT_PNG));
    ASSERT_TRUE(memcmp(got, CHAT_PNG, sizeof(CHAT_PNG)) == 0);

    /* An explicit path is taken verbatim (spaces included). */
    harness_submit(h, "/image save 1 nm-chat-saved.png");
    ASSERT_TRUE(strstr(harness_read(h),
                       "saved image #1 → nm-chat-saved.png") != NULL);
    n = chat_slurp("nm-chat-saved.png", got, sizeof(got));
    ASSERT_EQ(n, (long)sizeof(CHAT_PNG));
    ASSERT_TRUE(memcmp(got, CHAT_PNG, sizeof(CHAT_PNG)) == 0);

    /* An id that is not in this chat is refused by name, never by a
     * file. */
    harness_submit(h, "/image save 2");
    ASSERT_TRUE(strstr(harness_read(h),
                       "image: '2' is not an image in this chat") != NULL);
}

/* With nothing received (or attached), the save says so rather than
 * invent a file. */
static void test_image_save_without_images(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_submit(h, "/image save");
    ASSERT_TRUE(strstr(harness_read(h),
                       "image: no images in this conversation") != NULL);
    harness_submit(h, "/image list");
    ASSERT_TRUE(strstr(harness_read(h), "none in this conversation") != NULL);
}

/* ---------------------------------------------------------------- */
/* /session — the session itself                                     */
/* ---------------------------------------------------------------- */

/* A chat that has run a turn: /session reports the session's shape,
 * /session list numbers every message, and /session save writes the
 * markdown the agent would replay (session.c's writer). */
static void test_session_inspects_and_saves(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    /* The round streams a reasoning trace before its answer, so the
     * save's trace passage is pinned through the WHOLE path: the canned
     * wire -> the agent -> the session -> session.c's writer. */
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"let me "
        "think\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"hi there\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hello agent");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);

    /* Bare /session: the shape at a glance. Message 0 is the assembled
     * system prompt; the turn added one user and one assistant message.
     * No image line: this chat has none (the line is omitted, never a
     * zero count). */
    harness_submit(h, "/session");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "session: 3 messages — 1 user, 1 assistant, "
                            "0 tool, 1 system") != NULL);
    ASSERT_TRUE(strstr(out, "/session save [path] writes markdown") != NULL);
    ASSERT_TRUE(strstr(out, "in the store") == NULL);

    /* /session list: one numbered line per message, in session
     * order, with the content size. */
    harness_submit(h, "/session list");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "  #0   system") != NULL);
    ASSERT_TRUE(strstr(out, "  #1   user") != NULL);
    ASSERT_TRUE(strstr(out, "  #2   assistant") != NULL);
    ASSERT_TRUE(strstr(out, "11 B") != NULL); /* "hello agent" */
    /* The note the listing shows for a message the save now carries a
     * trace for: the two halves agree about what is in the session. */
    ASSERT_TRUE(strstr(out, "reasoning") != NULL);

    /* The save: an explicit path is taken verbatim (spaces included). */
    char path[300];
    snprintf(path, sizeof(path), "%s/nm-chat-session.md", test_scratch_dir());
    char cmd[340];
    snprintf(cmd, sizeof(cmd), "/session save %s", path);
    harness_submit(h, cmd);
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "saved session → ") != NULL);
    ASSERT_TRUE(strstr(out, "3 messages, markdown") != NULL);

    unsigned char got[8192];
    long n = chat_slurp(path, got, sizeof(got) - 1);
    ASSERT_TRUE(n > 0);
    got[n] = '\0';
    const char *md = (const char *)got;
    /* The metadata header, then one `## <role>` section per message —
     * the session the agent replays, roles and text intact. Prose
     * (user/assistant) is live markdown, the trace included; the system
     * prompt is ours, so it rides a fence. Each message carries the meta
     * line the loader reads. */
    ASSERT_TRUE(strstr(md, "<!-- nevermore session: 3 messages -->") != NULL);
    ASSERT_TRUE(strstr(md, "<!-- nevermore session-format: 3 -->") != NULL);
    ASSERT_TRUE(strstr(md, "## system\n<!-- meta: {\"role\":\"system\","
                           "\"parts\":[[\"content\",") != NULL);
    ASSERT_TRUE(strstr(md, "## system\n<!-- meta:") != NULL);
    ASSERT_TRUE(strstr(md, "```text\n") != NULL);
    ASSERT_TRUE(strstr(md, "## user\n<!-- meta: {\"role\":\"user\","
                           "\"parts\":[[\"content\",11]]} -->\n"
                           "\nhello agent") != NULL);
    /* The round's trace, persisted: the labelled passage and the answer
     * after it, both live markdown ("let me think" is 12 bytes, "hi
     * there" 8). */
    ASSERT_TRUE(strstr(md, "## assistant\n<!-- meta: {\"role\":\"assistant\","
                           "\"parts\":[[\"reasoning\",12],[\"content\",8]]}"
                           " -->\n"
                           "\n### reasoning\n"
                           "\nlet me think\n"
                           "\n### content\n"
                           "\nhi there\n") != NULL);
    remove(path);

    /* Bare: the deterministic name, the shape /image save's default
     * has. */
    harness_submit(h, "/session save");
    ASSERT_TRUE(strstr(harness_read(h),
                       "saved session → nevermore-session.md") != NULL);
    n = chat_slurp("nevermore-session.md", got, sizeof(got) - 1);
    ASSERT_TRUE(n > 0);
    remove("nevermore-session.md");

    /* An unknown subcommand is refused by name, never guessed at. */
    harness_submit(h, "/session bogus");
    ASSERT_TRUE(strstr(harness_read(h),
                       "session: expected nothing, 'list', 'save [path]', "
                       "or 'load [path]'") != NULL);
}

/* /session load — the save's other half, through the app. The saved
 * chat arrives as ONE interactive event: the boundary and the notice
 * naming the file and the count, never a projection of the loaded
 * conversation (no submit echoes, no answer streams — those
 * interactions never ran in this process). The honest visibility is
 * /session list, one keystroke away; the loaded messages themselves
 * ride the next request, which is the real-stack prefix proof. */
static void test_session_load_replaces_the_chat(void)
{
    /* A saved chat, built directly (the file, not the live wire): a
     * prompt of its own and one exchange. */
    NmSession *saved = nm_session_new("the saved chat's prompt");
    nm_session_append(saved, NM_ROLE_USER, "the saved question");
    nm_session_append(saved, NM_ROLE_ASSISTANT, "the saved answer");
    char path[300];
    snprintf(path, sizeof(path), "%s/nm-chat-load.md", test_scratch_dir());
    ASSERT_EQ(nm_session_save(saved, path), 0);
    nm_session_free(saved);

    /* A live chat first: one turn, so the chat being replaced is
     * real, and a second round for the turn after the load. */
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"live answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"kept going\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "live question");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);
    ASSERT_TRUE(strstr(harness_read(h), "live answer") != NULL);

    /* The load: adopted, and the notice is the boundary's whole
     * record — what arrived, how much, where to look. */
    char cmd[340];
    snprintf(cmd, sizeof(cmd), "/session load %s", path);
    harness_submit(h, cmd);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "loaded session ← ") != NULL);
    ASSERT_TRUE(strstr(out, "3 messages") != NULL);
    ASSERT_TRUE(strstr(out, "/session list shows it") != NULL);

    /* NO PROJECTION: the loaded conversation never appears as rows —
     * not its question, not its answer, not even its prompt. */
    ASSERT_TRUE(strstr(out, "the saved question") == NULL);
    ASSERT_TRUE(strstr(out, "the saved answer") == NULL);
    ASSERT_TRUE(strstr(out, "the saved chat's prompt") == NULL);

    /* The session IS the loaded one now, and /session list — the
     * honest visibility, never auto-run — prints its shape: facts,
     * never bodies. */
    const NmSession *sess = nm_agent_session(nm_chat_app_agent(h->app));
    ASSERT_EQ(nm_session_len(sess), 3u);
    harness_submit(h, "/session list");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "  #0   system") != NULL);
    ASSERT_TRUE(strstr(out, "  #1   user") != NULL);
    ASSERT_TRUE(strstr(out, "  #2   assistant") != NULL);
    ASSERT_TRUE(strstr(out, "the saved question") == NULL);

    /* The real-stack prefix proof: the next turn's request carries
     * every loaded message — the loaded prompt, the loaded exchange —
     * byte for byte, before the new user message. */
    harness_submit(h, "continue");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts), "the saved chat's prompt") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "the saved question") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "the saved answer") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "continue") != NULL);
    /* The replaced chat's rows never ride the wire either. */
    ASSERT_TRUE(strstr(greq(sc.ts), "live question") == NULL);

    remove(path);
}

/* While a turn is in flight, Enter is the silent type-ahead no-op: the
 * load line waits in the input and NOTHING swaps — no notice, the live
 * session stands. The cancel ends the turn, and the buffered line
 * submits then. */
static void test_session_load_waits_for_the_turn(void)
{
    NmSession *saved = nm_session_new("the loaded prompt");
    nm_session_append(saved, NM_ROLE_USER, "a question");
    char path[300];
    snprintf(path, sizeof(path), "%s/nm-chat-busy.md", test_scratch_dir());
    ASSERT_EQ(nm_session_save(saved, path), 0);
    nm_session_free(saved);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalls: no bytes, so the turn stays in flight */
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "stall please");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    const NmSession *live = nm_agent_session(nm_chat_app_agent(h->app));
    ASSERT_EQ(nm_session_len(live), 2u); /* the prompt + this turn */

    /* Typed during the turn: Enter is the no-op, the line stays. */
    char cmd[340];
    snprintf(cmd, sizeof(cmd), "/session load %s", path);
    harness_submit(h, cmd);
    ASSERT_TRUE(strstr(harness_read(h), "loaded session ← ") == NULL);
    ASSERT_EQ(nm_agent_session(nm_chat_app_agent(h->app)), live);

    /* The cancel ends the turn; the buffered line submits now. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    harness_enter(h);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "loaded session ← ") != NULL);
    ASSERT_TRUE(strstr(out, "2 messages") != NULL);
    ASSERT_EQ(nm_session_len(nm_agent_session(nm_chat_app_agent(h->app))), 2u);

    remove(path);
}

/* A file that is not a session is refused with the loader's own
 * reason, and the live chat is untouched. */
static void test_session_load_refuses_garbage(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char path[300];
    snprintf(path, sizeof(path), "%s/nm-chat-garbage.md", test_scratch_dir());
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("just some markdown, not a session\n", f);
    fclose(f);
    char cmd[340];
    snprintf(cmd, sizeof(cmd), "/session load %s", path);
    harness_submit(h, cmd);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "cannot load") != NULL);
    ASSERT_TRUE(strstr(out, "not a nevermore session") != NULL);
    ASSERT_TRUE(strstr(out, "loaded session ← ") == NULL);
    /* Nothing was written and nothing was adopted. */
    remove(path);
    harness_submit(h, "/session");
    ASSERT_TRUE(strstr(harness_read(h),
                       "session: nothing yet — no turn has run") != NULL);
}

/* /new — the fresh chat on the same provider and model. The boundary is
 * the command's whole record; the session becomes the minted one (one
 * message: the SAME assembled system prompt, not the ended conversation's
 * copy); and the real-stack proof is the next request's wire: the fresh
 * prefix plus the new user message, and nothing the old chat said. */
static void test_new_starts_a_fresh_chat(void)
{
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"live answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"kept going\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "live question");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    tui_runtime_flush(h->rt);
    ASSERT_TRUE(strstr(harness_read(h), "live answer") != NULL);

    /* The live session's shape before the boundary: prompt + exchange.
     * The prompt is COPIED: the adopt frees the old session, and the
     * borrowed pointer would dangle across the boundary. */
    const NmSession *sess = nm_agent_session(nm_chat_app_agent(h->app));
    ASSERT_EQ(nm_session_len(sess), 3u);
    char *prompt = strdup(nm_session_get(sess, 0)->content);
    ASSERT_NOT_NULL(prompt);

    harness_submit(h, "/new");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "— new chat (same provider and model;") != NULL);
    ASSERT_TRUE(strstr(out, "/session save <path> keeps one") != NULL);

    /* The session IS the minted one: one message, the system role, and
     * the agent's own current prompt byte-for-byte. */
    sess = nm_agent_session(nm_chat_app_agent(h->app));
    ASSERT_EQ(nm_session_len(sess), 1u);
    ASSERT_EQ(nm_session_get(sess, 0)->role, NM_ROLE_SYSTEM);
    ASSERT_TRUE(strcmp(nm_session_get(sess, 0)->content, prompt) == 0);
    free(prompt);

    /* The real-stack prefix proof: round two carries the fresh prefix
     * and its own message; the ended chat never rides the wire. */
    harness_submit(h, "continue");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_TRUE(strstr(greq(sc.ts), "\"model\":\"test-model\"") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "continue") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "live question") == NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "live answer") == NULL);
}

/* The pending attachments index the ended history, so they die with it —
 * reported like a provider switch's drop, never silent. */
static void test_new_drops_pending_attachments(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    const char *path = chat_png_fixture("chat-new.png");
    char cmd[320];
    snprintf(cmd, sizeof(cmd), "/image %s", path);
    harness_submit(h, cmd);
    ASSERT_TRUE(strstr(harness_read(h), "image: chat-new.png") != NULL);

    harness_submit(h, "/new");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "— new chat") != NULL);
    ASSERT_TRUE(strstr(out,
                       "image: 1 pending attachment dropped with the "
                       "session") != NULL);
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    remove(path);
}

/* /new takes no arguments: an argument is refused by name, and the chat
 * stands untouched. */
static void test_new_takes_no_arguments(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_submit(h, "/new now");
    ASSERT_TRUE(strstr(harness_read(h), "chat: /new takes no arguments") !=
                NULL);
    harness_submit(h, "/session");
    ASSERT_TRUE(strstr(harness_read(h), "nothing yet") != NULL);
}

/* While a turn is in flight the line waits in the input (the silent
 * type-ahead no-op) and NOTHING swaps — the live session stands until the
 * cancel ends the turn and the buffered line submits then. */
static void test_new_waits_for_the_turn(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = ""; /* stalls: no bytes, so the turn stays in flight */
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "stall please");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    const NmSession *live = nm_agent_session(nm_chat_app_agent(h->app));
    ASSERT_EQ(nm_session_len(live), 2u); /* the prompt + this turn */

    harness_submit(h, "/new");
    ASSERT_TRUE(strstr(harness_read(h), "— new chat") == NULL);
    ASSERT_EQ(nm_agent_session(nm_chat_app_agent(h->app)), live);

    /* The cancel ends the turn; the buffered line submits now. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_IDLE);
    harness_enter(h);
    ASSERT_TRUE(strstr(harness_read(h), "— new chat") != NULL);
    ASSERT_EQ(nm_session_len(nm_agent_session(nm_chat_app_agent(h->app))),
              1u);
}

/* Nothing has been said yet: the commands say so rather than invent a
 * session or write an empty file. */
static void test_session_commands_without_a_turn(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    harness_submit(h, "/session");
    ASSERT_TRUE(strstr(harness_read(h),
                       "session: nothing yet — no turn has run") != NULL);
    harness_submit(h, "/session list");
    ASSERT_TRUE(strstr(harness_read(h),
                       "session: nothing yet — no turn has run") != NULL);
    harness_submit(h, "/session save");
    ASSERT_TRUE(strstr(harness_read(h),
                       "session: nothing to save — no turn has run") != NULL);
    /* And nothing was written: the refusal is not a file. */
    unsigned char probe[64];
    ASSERT_TRUE(chat_slurp("nevermore-session.md", probe, sizeof(probe)) < 0);
}

/* /transcript: the record's inspection surface and its one writer. The
 * file's conventions are the serializer's own (tests/test_transcript.c
 * owns them); what this pins is the command — the summary, the path
 * rule, the refusal on an empty record, and the fact that the save is
 * itself an interactive event (it lands in the record like any reply).
 * The two events below never ride the wire: a slash reply and a local
 * notice, which is exactly what the session's own save cannot carry. */
static void test_transcript_command_saves_markdown(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    /* A record holding only the user's own lines refuses: the command's
     * own submit echo is already in it, and a transcript of nothing but
     * that is not worth a file. */
    harness_submit(h, "/transcript save");
    ASSERT_TRUE(rec_says(rec(h), "transcript: nothing to save"));
    unsigned char probe[64];
    ASSERT_TRUE(chat_slurp("nevermore-transcript.md", probe, sizeof(probe)) <
                0);

    /* A slash reply and a notice: local-only entries. */
    harness_submit(h, "/skills");
    nm_chat_app_on_notice("connect: loopback answered", NULL);
    tui_runtime_flush(h->rt);
    ASSERT_TRUE(rec_says(rec(h), "skills: none found"));

    /* The bare command is the inspection surface. */
    harness_submit(h, "/transcript");
    ASSERT_TRUE(rec_says(rec(h), "transcript: "));
    ASSERT_TRUE(rec_says(rec(h), "entries —"));
    ASSERT_TRUE(rec_says(rec(h), "the recording, not the chat"));

    /* The save takes its path from the one path rule (verbatim, spaces
     * and all), and says where. */
    char path[192], cmd[256];
    snprintf(path, sizeof(path), "nm test transcript %d.md", (int)getpid());
    snprintf(cmd, sizeof(cmd), "/transcript save %s", path);
    harness_submit(h, cmd);
    ASSERT_TRUE(rec_says(rec(h), "saved transcript"));

    FILE *f = fopen(path, "rb");
    ASSERT_NOT_NULL(f);
    static char got[16384];
    size_t n = fread(got, 1, sizeof(got) - 1, f);
    fclose(f);
    got[n] = '\0';
    /* The file is the record: the local-only lines are there (they are
     * what the session's save cannot carry), and so is the command that
     * wrote it. */
    ASSERT_NOT_NULL(strstr(got, "# nevermore transcript"));
    ASSERT_NOT_NULL(strstr(got, "skills: none found"));
    ASSERT_NOT_NULL(strstr(got, "connect: loopback answered"));
    ASSERT_NOT_NULL(strstr(got, "/transcript save"));
    remove(path);

    /* An unknown subcommand is a named refusal, never a silent save. */
    harness_submit(h, "/transcript bogus");
    ASSERT_TRUE(rec_says(rec(h), "transcript: expected nothing or 'save"));
}

/* The picker's static-catalog record: the capability column, the query
 * grammar, the registry popup and the command outcomes are ONE table
 * here — each row is the same gesture (`/model <query>` or `/provider
 * <name>`) whose behavior is a declaration, so the rows are the test
 * cases. A row names what the frame must show, what the POPUP list must
 * not show (the identity block still names the active model, so an
 * absence is asserted on the popup region), the transcript's note or
 * text, or the compose/submit pair; the runner performs each row in a
 * fresh harness. */
#define PICKER_ACTIVE "~openai/gpt-astra-latest"

typedef struct
{
    const char *provider;         /* harness provider (NULL = openrouter) */
    const char *model;            /* harness model (NULL = PICKER_ACTIVE) */
    const char *cmd;              /* NULL = /model, else e.g. /provider */
    const char *query;            /* the argument (NULL = bare) */
    const char *present[10];      /* whole-frame substrings */
    const char *absent[6];        /* whole-frame substrings */
    const char *popup_absent[2];  /* absent from the popup LIST only */
    const char *note;             /* the transcript note (a refusal) */
    const char *compose;          /* Enter composes this input */
    const char *compose_prefix;   /* ... or an input starting with this */
    const char *applied;          /* submit applies this model */
    const char *applied_provider; /* submit switches to this provider */
    const char *model_after;      /* the query sets the model directly */
    const char *provider_after;   /* the query switches directly */
    const char *transcript[10];   /* substrings the transcript carries */
    int compose_down;             /* Down before Enter */
    int escape;                   /* Escape after the frame checks */
    int apply_compose_provider;   /* submit the composed provider name */
} PickerCase;

static const PickerCase picker_cases[] = {
    /* The arg form sets an exact catalog id; a second submit does not
     * wedge. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "gemma4:31b",
      .model_after = "gemma4:31b",
      .transcript = { "gemma4:31b" } },
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "kimi-k3",
      .model_after = "kimi-k3" },

    /* Bare /model opens the picker with the ACTIVE model first and
     * pre-selected: Enter composes it (never applies it) and submit
     * re-applies it; Escape on a later /model leaves the model alone. */
    { .provider = "ollama:cloud",
      .model = "gemma4:31b",
      .present = { "gemma4:31b", "beam" },
      .compose = "/model gemma4:31b",
      .applied = "gemma4:31b" },
    { .provider = "ollama:cloud",
      .model = "gemma4:31b",
      .present = { "gemma4:31b", "beam" },
      .escape = 1 },

    /* Down to the next entry (the generated catalog's first row),
     * Enter composes and submit commits. */
    { .provider = "ollama:cloud",
      .model = "gemma4:31b",
      .compose_down = 1,
      .compose = "/model beam",
      .applied = "beam",
      .transcript = { "beam" } },

    /* /model with a query that is not an exact id opens the popup
     * PRE-FILTERED; Escape dismisses it and the model is untouched. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "gpt-oss:120",
      .present = { "gpt-oss:120b" },
      .absent = { "gemma4:31b" },
      .escape = 1 },

    /* The first match composes, then submit commits it. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "kimi",
      .compose = "/model kimi-k2.6",
      .applied = "kimi-k2.6",
      .transcript = { "kimi-k2.6" } },

    /* No match: no popup, a note instead, and the model is untouched.
     * The status row's identity block carries the active id, so the
     * absence is asserted on the POPUP region. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "zzz-no-such-model",
      .popup_absent = { "gpt-oss" },
      .note = "no models" },

    /* /provider with no arg opens the registry popup; Enter COMPOSES
     * "/provider <name>" and only submit commits (switching rebuilds
     * the agent and wipes the session, so a modal apply is a
     * fat-finger session killer). The ACTIVE provider is first. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .present = { "ollama:cloud", "ollama:local", "openrouter",
                   "opencode:zen" },
      .compose = "/provider ollama:cloud",
      .applied_provider = "ollama:cloud" },

    /* Down to the second entry: the composed name is whatever the
     * registry listed, and submit commits exactly that name. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .compose_down = 1,
      .compose_prefix = "/provider ",
      .apply_compose_provider = 1 },

    /* openr is an unknown provider NAME but a valid query: the popup
     * pre-filters the registry, and Enter composes openrouter. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .query = "openr",
      .present = { "openrouter" },
      .compose = "/provider openrouter",
      .applied_provider = "openrouter" },

    /* Not in the catalog: it is a QUERY, so the picker opens with no
     * match and prints a note; in the catalog, it sets. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "zzz-no-such",
      .note = "no models match 'zzz-no-such'" },
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "kimi-k3",
      .model_after = "kimi-k3" },

    /* The exact-set escape hatch: "! " sets any id without catalog
     * validation (a local daemon may run private models). */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .query = "! my-private-finetune",
      .model_after = "my-private-finetune",
      .transcript = { "my-private-finetune" } },

    /* The arg form switches the provider; a bare /provider opens the
     * same picker, and a query that matches nothing prints a note
     * without switching anything. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .query = "ollama:local",
      .provider_after = "ollama:local",
      .transcript = { "ollama:local" } },
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .present = { "ollama:cloud", "openrouter" },
      .escape = 1 },
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/provider",
      .query = "nope",
      .note = "no providers match 'nope'" },

    /* /help lists every command by name. */
    { .provider = "ollama:cloud",
      .model = "gpt-oss:20b",
      .cmd = "/help",
      .transcript = { "/model", "/provider", "/config", "/context", "/credits",
                      "/image", "/session", "/ps", "/kill", "/quit" } },

    /* The metadata column: the active image generator claims all three
     * badges; Down+Enter composes the next row's BARE id (the meta is
     * a separate column, never the value). */
    { .model = "google/gemini-3-pro-image",
      .query = "",
      .present = { "👀", "🖼️", "🔧️", "131k" },
      .compose = "/model aion-labs/aion-2.0",
      .applied = "aion-labs/aion-2.0",
      .compose_down = 1 },

    /* cap:image lists the image generators; the active vision model is
     * absent from the LIST (the identity block still names it). */
    { .query = "cap:image",
      .present = { "google/gemini-2.5-flash-image" },
      .popup_absent = { PICKER_ACTIVE },
      .compose = "/model google/gemini-2.5-flash-image" },

    /* cap:tools reads the same claim the 🔧 badge shows: the active
     * model claims no tools, so it is dropped from the list. */
    { .model = "aion-labs/aion-rp-llama-3.1-8b",
      .query = "cap:tools aion-labs",
      .present = { "aion-labs/aion-2.0", "🔧️" },
      .popup_absent = { "aion-labs/aion-rp-llama-3.1-8b" },
      .compose = "/model aion-labs/aion-2.0" },

    /* A catalog with no tool claim answers with its own note, never a
     * silent empty modal. */
    { .provider = "ollama:cloud",
      .model = "gemma4:31b",
      .query = "cap:tools",
      .note = "no tool-capable models" },

    /* The provider-level tool rule badges every row: openrouter's
     * one-row static catalog and opencode's models.dev table. */
    { .model = "openai/gpt-oss-120b", .present = { "🔧️" } },
    { .provider = "opencode:go",
      .model = "deepseek-v4.1-flash",
      .present = { "🔧️" } },

    /* cap:vision keeps the active vision model and drops a TEXT-ONLY
     * one. (The image generator is a vision model too — its 👀 badge
     * says so — and it therefore passes the filter; the old whole-frame
     * assertion only saw it as absent because the rendered popup shows a
     * window of rows.) */
    { .query = "cap:vision",
      .present = { PICKER_ACTIVE },
      .absent = { "meta-llama/llama-3.3-70b-instruct" } },

    /* An unknown capability is refused with the vocabulary, never a
     * silent id query. */
    { .query = "cap:bogus", .note = "unknown capability" },

    /* `@` is the prompt's file-mention sigil now: the old spelling
     * names the fix instead of filtering on something else, and an
     * unknown @word gets the vocabulary. */
    { .query = "@vision", .note = "model: '@vision' is now cap:vision" },
    { .query = "@bogus", .note = "cap:vision, cap:image, cap:tools" },

    /* Grammar v2: `tag:NAME` filters by the entry's tags (the tag is
     * stored lowercase); Enter composes the bare id. A text-only model
     * is what the tag drops (the image generator carries 👀, so it is a
     * vision model and stays). */
    { .query = "tag:VISION",
      .present = { PICKER_ACTIVE },
      .absent = { "meta-llama/llama-3.3-70b-instruct" },
      .compose = "/model ~openai/gpt-astra-latest" },

    /* `ctx:<op>N` bounds the context window (k/M suffix): >1M keeps
     * only the 1050000-ctx model; the 131072 one is under the bound and
     * the -1 (unknown) one never satisfies it. */
    { .query = "ctx:>1M",
      .present = { PICKER_ACTIVE },
      .absent = { "meta-llama/llama-3.3-70b-instruct",
                  "google/gemini-3.1-flash-lite-image" } },

    /* Repeated ctx: tokens intersect — >64k <1M is a range, so only the
     * 131072 model lands; the active model is out of the range (absent
     * from the list, still named by the identity block). */
    { .query = "ctx:>64k ctx:<1M meta-llama",
      .present = { "meta-llama/llama-3.3-70b-instruct" },
      .popup_absent = { PICKER_ACTIVE },
      .absent = { "google/gemini-3.1-flash-lite-image" } },

    /* Tokens combine — a tag, a ctx bound and free text AND together;
     * adding cap:image (which the one model does not claim) empties the
     * view with the generic note. */
    { .query = "tag:vision ctx:>128k",
      .present = { PICKER_ACTIVE },
      .absent = { "meta-llama/llama-3.3-70b-instruct" } },
    { .query = "tag:vision cap:image ctx:>2000000",
      .note = "no models match the filter" },

    /* A malformed token is a refusal (a named error), never a silent id
     * query — and the model is untouched. */
    { .query = "ctx:bogus", .note = "ctx: expects" },
    { .query = "tag:", .note = "tag: needs a name" },
};

static void test_model_picker_table(void)
{
    for (size_t i = 0; i < sizeof(picker_cases) / sizeof(picker_cases[0]);
         i++) {
        const PickerCase *c = &picker_cases[i];
        const char *model = c->model ? c->model : PICKER_ACTIVE;
        const char *provider = c->provider ? c->provider : "openrouter";
        const char *cmd = c->cmd ? c->cmd : "/model";
        const char *q = c->query ? c->query : "";
        AppHarness *h = harness_new(provider, model, NULL);

#define PICKER_CASE(cond, what)                                            \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "  FAIL: case %zu \"%s %s\": %s\n", i, cmd, q, \
                    what);                                                 \
            test_fail_count++;                                             \
            return;                                                        \
        }                                                                  \
    } while (0)

        PICKER_CASE(strcmp(nm_chat_app_model(h->app), model) == 0,
                    "the harness model");
        PICKER_CASE(strcmp(nm_chat_app_provider(h->app), provider) == 0,
                    "the harness provider");

        char line[256];
        snprintf(line, sizeof(line), "%s%s%s", cmd, q[0] ? " " : "", q);
        harness_submit(h, line);

        (void)render_frame(h);
        /* The picker's rows are the popup's DECLARED view: the item text
         * and the metadata column, filtered by the query we set. */
        if (c->present[0] || c->absent[0] || c->popup_absent[0]) {
            TuiListPopup *p = popup_model(h);
            /* A present row implies the popup; an absence-only case (a
             * note instead of a list) is satisfied by no popup at all. */
            PICKER_CASE(!c->present[0] ||
                            (p != NULL && tui_list_popup_is_visible(p)),
                        "the popup is not open");
            for (int j = 0; j < 10 && c->present[j]; j++)
                PICKER_CASE(popup_has(h, c->present[j]),
                            "present row missing");
            for (int j = 0; j < 6 && c->absent[j]; j++)
                PICKER_CASE(!popup_has(h, c->absent[j]),
                            "absent row present");
            for (int j = 0; j < 2 && c->popup_absent[j]; j++)
                PICKER_CASE(!popup_has(h, c->popup_absent[j]),
                            "active row leaked into the list");
        }
        if (c->note) {
            PICKER_CASE(rec_says(rec(h), c->note),
                        "refusal note missing");
            PICKER_CASE(strcmp(nm_chat_app_model(h->app), model) == 0,
                        "refusal moved the model");
            PICKER_CASE(strcmp(nm_chat_app_provider(h->app), provider) == 0,
                        "refusal moved the provider");
        }
        if (c->escape) {
            tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
            PICKER_CASE(strcmp(nm_chat_app_model(h->app), model) == 0,
                        "escape moved the model");
            PICKER_CASE(strcmp(nm_chat_app_provider(h->app), provider) == 0,
                        "escape moved the provider");
        }
        if (c->compose || c->compose_prefix) {
            if (c->compose_down)
                tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_DOWN, 0, 0));
            tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ENTER, 0, 0));
            const char *input =
                tui_textinput_text(nm_chat_app_textinput(h->app));
            PICKER_CASE(input != NULL, "the composed input");
            if (c->compose)
                PICKER_CASE(strcmp(input, c->compose) == 0,
                            "compose mismatch");
            if (c->compose_prefix)
                PICKER_CASE(strncmp(input, c->compose_prefix,
                                    strlen(c->compose_prefix)) == 0,
                            "compose prefix mismatch");
            /* Selection = composition: nothing is applied before
             * submit. */
            if (c->applied || c->apply_compose_provider)
                PICKER_CASE(strcmp(nm_chat_app_model(h->app), model) == 0,
                            "compose applied the model");
            if (c->applied_provider || c->apply_compose_provider)
                PICKER_CASE(strcmp(nm_chat_app_provider(h->app), provider) ==
                                0,
                            "compose applied the provider");
            if (c->applied) {
                harness_enter(h);
                PICKER_CASE(strcmp(nm_chat_app_model(h->app), c->applied) ==
                                0,
                            "apply mismatch");
            } else if (c->applied_provider) {
                harness_enter(h);
                PICKER_CASE(strcmp(nm_chat_app_provider(h->app),
                                   c->applied_provider) == 0,
                            "provider apply mismatch");
            } else if (c->apply_compose_provider) {
                const char *name = strchr(input, ' ');
                harness_enter(h);
                PICKER_CASE(name != NULL &&
                                strcmp(nm_chat_app_provider(h->app), name + 1) ==
                                    0,
                            "the composed provider was not applied");
                PICKER_CASE(nm_provider_by_name(name + 1) != NULL,
                            "the composed provider is not in the registry");
            }
        }
        if (c->model_after)
            PICKER_CASE(strcmp(nm_chat_app_model(h->app), c->model_after) == 0,
                        "the model was not set");
        if (c->provider_after)
            PICKER_CASE(strcmp(nm_chat_app_provider(h->app),
                               c->provider_after) == 0,
                        "the provider was not switched");
        for (int j = 0; j < 10 && c->transcript[j]; j++)
            PICKER_CASE(rec_says(rec(h), c->transcript[j]),
                        "transcript entry missing");
        PICKER_CASE(nm_chat_app_state(h->app) == NM_AGENT_IDLE,
                    "the command left the turn running");
        harness_free(h);
    }
#undef PICKER_CASE
}

/* Regression: the picker once capped its rows at 128, silently
 * truncating a live catalog — with OpenRouter's (464 entries,
 * Sep 2026) that surfaced as "only one image_gen model", the sole
 * one before the cut; the other ten sat past it. Serve a 200-entry
 * catalog whose ONLY image generator is the last entry: the picker
 * must see past the old cap, filtered or not. Registered AFTER the
 * static-fallback openrouter picker tests above: a canned fetch
 * populates the provider's process-global live cache. */
#define BIG_CATALOG_FILLERS 199
static char big_catalog_body[64 * 1024];

static void test_model_picker_sees_past_the_old_row_cap(void)
{
    /* The openrouter wire shape (OPENROUTER-API.md §2/§5.1): text-only
     * fillers, then ONE image generator beyond the old 128-row cap. */
    size_t off = 0;
    off += (size_t)snprintf(big_catalog_body + off,
                            sizeof(big_catalog_body) - off, "{\"data\":[");
    for (int i = 0; i < BIG_CATALOG_FILLERS; i++) {
        off += (size_t)snprintf(
            big_catalog_body + off, sizeof(big_catalog_body) - off,
            "{\"id\":\"filler-%03d\",\"name\":\"Filler %d\","
            "\"context_length\":8192,"
            "\"architecture\":{\"input_modalities\":[\"text\"],"
            "\"output_modalities\":[\"text\"]}},",
            i, i);
    }
    off += (size_t)snprintf(
        big_catalog_body + off, sizeof(big_catalog_body) - off,
        "{\"id\":\"vendor/deep-image\",\"name\":\"Deep Image\","
        "\"context_length\":65536,"
        "\"architecture\":{\"input_modalities\":[\"text\"],"
        "\"output_modalities\":[\"image\",\"text\"]}}]}");
    ASSERT_TRUE(off < sizeof(big_catalog_body));

    /* The canned catalog, one repeating round: the thread's 200 ms
     * hold is the pump's determinism now — the reply arms only on a
     * pump pass, so /model's async gap needs no sleep. */
    catalog_json(big_catalog_body);
    static const NmTsRound rs[] = {
        { .reply = g_catalog_reply, .close_after_reply = 1 },
    };
    NmTsServer *ts = pump_start(rs, 1);
    ASSERT_NOT_NULL(ts);

    AppHarness *h = harness_new_port("openrouter", "filler-000", nm_ts_port(ts));

    /* /model cap:image: the deep generator is the ONLY match — past the
     * cap it was invisible and the answer was "none in the catalog".
     * The active filler carries no image_gen, so nothing prepends.
     * The catalog is a WIRE catalog here (an explicit base): /model
     * starts the fetch and returns, so pump the event loop until the
     * popup lands. */
    harness_submit(h, "/model cap:image");
    ASSERT_TRUE(rec_says(rec(h), "loading the openrouter"));
    ASSERT_EQ(harness_pump_catalog(h, 2000), 0);
    (void)render_frame(h);
    /* The row is the popup's DECLARED view: its item text and its
     * metadata column (the image badge). */
    ASSERT_TRUE(popup_has(h, "vendor/deep-image"));
    ASSERT_TRUE(popup_has(h, "🖼️"));
    /* The active filler is named by the identity block, not listed. */
    ASSERT_FALSE(popup_has(h, "filler-000"));

    /* The unfiltered cut: a plain query must find a deep row too. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    harness_submit(h, "/model deep");
    ASSERT_EQ(harness_pump_catalog(h, 2000), 0);
    ASSERT_TRUE(popup_has(h, "vendor/deep-image"));
}

/* The image event may arrive with text already streaming (unobserved
 * but wire-possible): the content run must END first, or the posted
 * image line would continue the open paragraph and commit the data URL
 * as literal text. */
static void test_recv_image_after_text_opens_its_own_block(void)
{
    char url[256];
    chat_recv_image_url(url, sizeof(url));
    char sse0[1200];
    snprintf(sse0, sizeof(sse0),
             "data: {\"choices\":[{\"delta\":{\"content\":\"the "
             "picture:\"}}]}\n\n"
             "data: {\"choices\":[{\"delta\":{\"content\":\"\",\"images\":"
             "[{\"type\":\"image_url\",\"image_url\":{\"url\":\"%s\"}}]}}]}"
             "\n\n"
             "data: [DONE]\n\n",
             url);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = sse0;
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* The terminal answers nothing, so no graphics: the marker is the
     * record. */
    harness_probe(h, NULL);

    harness_submit(h, "draw");
    ASSERT_EQ(harness_drive(h, 500), 0);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "the picture:") != NULL); /* the text committed */
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);    /* as its own block */
    ASSERT_TRUE(strstr(out, "base64,") == NULL);      /* never literal text */
}

/* ---------------------------------------------------------------- */
/* Reminders in the UI (transparency)                                 */
/* ---------------------------------------------------------------- */

/* A nested reminder renders in the harness's own role, and the role
 * ENDS at the closing tag (the rest of the body is tool output again).
 * The bytes are the proof: a reminder must never read as tool output,
 * as the model's words, or as an error. */
static void test_reminder_panel_renders_in_its_own_role(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    char body[512];
    snprintf(body, sizeof(body),
             "STATUS\nOutput:\nreal output line\n"
             "\n" NM_REMINDER_TAG "\n"
             "This result was truncated by the tool's output cap.\n" NM_REMINDER_END "\n"
             "trailing tool output\n");
    NmToolResult res = { .status = NM_TOOL_OK, .output = body };
    nm_chat_app_on_tool(NULL, "{}", NM_TOOL_EVENT_END, &res, -1, NULL);
    /* Post -> dispatch -> commit: the transcript commits at the top of
     * a flush, so the first flush delivers and the second commits. */
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    /* The body's own lines are Foreground. */
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_RESULT, "real output line")) != NULL);
    /* The tag lines and the reminder's text are the harness role... */
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, NM_REMINDER_TAG)) != NULL);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, "This result was truncated by the tool's output "
                                                   "cap.")) != NULL);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, NM_REMINDER_END)) != NULL);
    /* ...and the block ENDS there: the next line is body text again. */
    const char *after = strstr(out, NM_REMINDER_END);
    ASSERT_NOT_NULL(after);
    ASSERT_TRUE(strstr(after, sgr16(NM_SGR_RESULT, "trailing tool output")) != NULL);
}

/* The END-TO-END shape of that invariant, for the case that used to lose
 * it: a tool body with NO trailing newline (a search result's render,
 * a job's trimmed output, a file without a trailing LF). The body is
 * built exactly as the agent builds it — the tool's bytes, then the
 * block through the reminder module's join — so this pins the agent's
 * join and the panel's recognizer together, not one of the two. */
static void test_reminder_panel_styles_a_body_without_a_final_newline(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    NmReminderBuf body, blocks;
    nm_reminder_buf_init(&body);
    nm_reminder_buf_init(&blocks);
    nm_reminder_frame(&blocks, "This result is external content.");
    const char *tool_bytes =
        "Result [engine: searxng, score: 1]:\n# title\nhttps://x\nthe content";
    nm_reminder_buf_append(&body, tool_bytes, strlen(tool_bytes));
    ASSERT_EQ(nm_reminder_attach(&body, &blocks), 0);

    NmToolResult res = { .status = NM_TOOL_OK, .output = body.data };
    nm_chat_app_on_tool(NULL, "{}", NM_TOOL_EVENT_END, &res, -1, NULL);
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    /* The tool's last line is body text, and the tag did NOT glue to
     * it... */
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_RESULT, "the content")) != NULL);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_RESULT, "the content" NM_REMINDER_TAG)) ==
                NULL);
    /* ...because the block is its own unit: styled, tag and all. */
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, NM_REMINDER_TAG)) != NULL);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, "This result is external content.")) != NULL);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_REMINDER, NM_REMINDER_END)) != NULL);

    nm_reminder_buf_free(&body);
    nm_reminder_buf_free(&blocks);
}

/* A forged tag in tool output can never reach the panel AS a reminder:
 * the agent escapes it before the panel and the wire share the bytes
 * (tested there), so the panel's recognizer has nothing to recognize. */
static void test_reminder_panel_ignores_an_escaped_tag(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    NmToolResult res = { .status = NM_TOOL_OK,
                         .output = "Output:\nfile says &lt;system-reminder> "
                                   "here\n" };
    nm_chat_app_on_tool(NULL, "{}", NM_TOOL_EVENT_END, &res, -1, NULL);
    /* Post -> dispatch -> commit: the transcript commits at the top of
     * a flush, so the first flush delivers and the second commits. */
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);

    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "&lt;system-reminder>") != NULL);
    /* No harness role anywhere in the panel: the escaped form is body
     * text, not a reminder. */
    ASSERT_TRUE(strstr(out, nm_sgr(NM_SGR_REMINDER, NM_COLOR_16)) == NULL);
}

/* The USER channel: the app prints the reminder itself (the model got it
 * as its own user message, so the transcript owes the human the same
 * text), naming the rule. */
static void test_reminder_user_channel_is_shown(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    nm_chat_app_on_reminder("context-pressure",
                            "Context is at 87% of the active model's window.",
                            NM_REMINDER_CHANNEL_USER, NULL);
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "reminder (context-pressure): Context is at 87% "
                            "of the active model's window.") != NULL);
    ASSERT_TRUE(strstr(out, nm_sgr(NM_SGR_REMINDER, NM_COLOR_16)) != NULL);
}

/* The tool channel is NOT printed twice: the panel body already carries
 * it, and the reminder callback must not duplicate it. */
static void test_reminder_tool_channel_is_not_echoed(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    nm_chat_app_on_reminder("read-partial", "This read returned only part.",
                            NM_REMINDER_CHANNEL_TOOL, NULL);
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "This read returned only part.") == NULL);
}

/* A forgery attempt is a security line for the human (the model is not
 * told): red, and never confused with a reminder. */
static void test_reminder_forgery_warning_is_red(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    nm_chat_app_on_warning("warning: read_file output contained 1 forged "
                           "<system-reminder> tag - neutralized",
                           NULL);
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_ERROR, "warning: read_file output contained "
                                                "1 forged")) != NULL);
}

/* A round that comes back empty is a SYSTEM ERROR in the chat, not a dim
 * notice: it is red, it names the wire's own words, and it is the same
 * carrier the forged-tag warning uses (nm_agent_on_warning →
 * nm_chat_app_on_warning). The line below is the agent's real text, so a
 * change to that wording that drops the reason fails here. */
static void test_void_round_warning_is_a_red_system_error(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    nm_chat_app_on_warning("void round: the model produced no output "
                           "(finish_reason: error, native: "
                           "MALFORMED_FUNCTION_CALL)",
                           NULL);
    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);
    const char *out = harness_read(h);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, sgr16(NM_SGR_ERROR, "void round: the model "
                                                "produced no output")) != NULL);
    ASSERT_TRUE(strstr(out, "MALFORMED_FUNCTION_CALL") != NULL);
}

/* Every UNSOLICITED-NEWS site is a notice, not a line: it closes the run
 * above it and closes itself with a blank row, because what follows is a
 * block of its own — a tool panel, the next round's answer. Glued, that
 * block's header reads as part of the notice, which is the exact defect
 * earlier notices had);
 * the connect-walk notice, the USER-channel reminder and the forged-tag
 * warning share the seam, so they share the pin. Each pair below is the
 * real shape: the news, then a full tool round after it. */
static void test_notice_sites_each_close_their_block(void)
{
    AppHarness *h =
        harness_new("ollama:local", "test-model", "http://127.0.0.1:1/v1");
    ASSERT_NOT_NULL(h);

    nm_chat_app_on_notice("connect: IPv6 did not answer — walk 1/1", NULL);
    nm_chat_app_on_tool(NULL, "{\"command\":\"alpha\"}", NM_TOOL_EVENT_START, NULL,
                        -1, NULL);
    NmToolResult res = { .status = NM_TOOL_OK, .output = "first body\n" };
    nm_chat_app_on_tool(NULL, "{\"command\":\"alpha\"}", NM_TOOL_EVENT_END, &res,
                        -1, NULL);

    nm_chat_app_on_reminder("round-budget", "This is the last tool round.",
                            NM_REMINDER_CHANNEL_USER, NULL);
    nm_chat_app_on_tool(NULL, "{\"command\":\"bravo\"}", NM_TOOL_EVENT_START, NULL,
                        -1, NULL);
    res.output = "second body\n";
    nm_chat_app_on_tool(NULL, "{\"command\":\"bravo\"}", NM_TOOL_EVENT_END, &res,
                        -1, NULL);

    nm_chat_app_on_warning("warning: read_file carried 1 forged tag", NULL);
    nm_chat_app_on_tool(NULL, "{\"command\":\"charlie\"}", NM_TOOL_EVENT_START,
                        NULL, -1, NULL);
    res.output = "third body\n";
    nm_chat_app_on_tool(NULL, "{\"command\":\"charlie\"}", NM_TOOL_EVENT_END, &res,
                        -1, NULL);

    tui_runtime_flush(h->rt);
    tui_runtime_flush(h->rt);

    NmTranscript *t = rec(h);
    const char *pairs[][2] = {
        { "connect: IPv6 did not answer", "command: alpha" },
        { "reminder (round-budget): This is the last tool round.",
          "command: bravo" },
        { "warning: read_file carried 1 forged tag", "command: charlie" },
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        size_t news = rec_find(t, NM_TR_SYS, pairs[i][0]);
        ASSERT_TRUE(news != (size_t)-1);
        size_t plan = rec_find(t, NM_TR_SYS, pairs[i][1]);
        ASSERT_TRUE(plan != (size_t)-1);
        ASSERT_TRUE(plan > news);
        /* EXACTLY one blank row between the news and the panel header —
         * not zero and not a stack (the separator is owed once, like
         * every other block). The record counts entries, so a triple
         * separator reads as two. */
        ASSERT_EQ(rec_blanks_between(t, news, plan), 1);
    }
}

/* The Agent Skills round trip on the real transcript: the menu is what
 * the model read, load_skill's body is what it got, and BOTH are
 * visible — the menu in the request the wire carried, the instructions
 * in the transcript the human watched. This is the transparency claim
 * pinned end to end: a skill's instructions arrive as a TOOL RESULT, so
 * they show like any other tool output, and the skill's own directory
 * rides the same result (the body's relative file references resolve
 * from there). The request side pins the other half of progressive
 * disclosure: the menu names the description and never carries a body. */
static void test_load_skill_round_shows_the_body(void)
{
    char fixture[512];
    snprintf(fixture, sizeof(fixture), "%s/skills-roundtrip",
             test_scratch_dir());
    char skill[700], md[800];
    snprintf(skill, sizeof(skill), "%s/reader", fixture);
    chat_mkdir(fixture);
    chat_mkdir(skill);
    snprintf(md, sizeof(md), "%s/SKILL.md", skill);
    FILE *f = fopen(md, "wb");
    ASSERT_NOT_NULL(f);
    if (f) {
        fputs("---\nname: reader\ndescription: Reads the fixture.\n---\n\n"
              "# Reader\n\nOpen the fixture file.\n",
              f);
        fclose(f);
    }
    nm_skills_set_global_dir(fixture);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_s\",\"type\":\"function\",\"function\":"
        "{\"name\":\"load_skill\",\"arguments\":"
        "\"{\\\"name\\\":\\\"reader\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"all done\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "use the reader skill");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    NmTranscript *t = rec(h);
    /* The plan row, then the result in the one shape every tool uses. */
    ASSERT_TRUE(rec_says_role(t, NM_SGR_TOOL, "load_skill"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "Loaded skill 'reader'"));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "Open the fixture file."));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_TOOL_ROW, "Skill directory:"));
    /* The frontmatter was stripped: the model reads instructions, and
     * the description it already saw in the menu is not repeated. */
    ASSERT_FALSE(rec_says(t, "description: Reads the fixture."));
    ASSERT_TRUE(rec_says_kind(t, NM_TR_RUN, "all done"));

    /* Progressive disclosure, pinned where it lives: the MENU carries
     * metadata only — a body never rides the prompt — while the body
     * rides the CONVERSATION from the round that loaded it (round 2's
     * request is what the canned server captured, and it holds the tool
     * result). */
    const char *menu = strstr(greq(sc.ts), "<skills>");
    ASSERT_NOT_NULL(menu);
    const char *menu_end = strstr(menu, "</skills>");
    ASSERT_NOT_NULL(menu_end);
    size_t mlen = (size_t)(menu_end - menu);
    char *block = malloc(mlen + 1);
    ASSERT_NOT_NULL(block);
    memcpy(block, menu, mlen);
    block[mlen] = '\0';
    ASSERT_NOT_NULL(strstr(block, "reader"));
    ASSERT_NULL(strstr(block, "Open the fixture file."));
    free(block);
    ASSERT_NOT_NULL(strstr(greq(sc.ts), "Open the fixture file."));
    ASSERT_NOT_NULL(strstr(greq(sc.ts), "\"load_skill\""));

    harness_free(h);
    chat_server_stop(&sc);
    remove(md);
    {
        char none[512];
        snprintf(none, sizeof(none), "%s/no-skills", test_scratch_dir());
        nm_skills_set_global_dir(none);
    }
}

/* ---------------------------------------------------------------- */
/* The pricing/routing commands (routing / tier / maxprice / preset) */
/* ---------------------------------------------------------------- */

/* The commands are the documented surface; the keys are the store's
 * memory. No argument prints the value and the accepted spellings, an
 * argument validates + persists to the shadow and reports the RESOLVED
 * value (so `/tier fast` reports `priority`). */
static void test_knob_commands_print_and_persist(void)
{
    pin_cfg_paths("knobs");
    AppHarness *h = harness_new("openrouter", "openai/gpt-5.2", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    harness_submit(h, "/routing");
    const char *out = harness_read(h);
    /* The row is the /config spelling (config_row over an
     * nm_config_view): the key, `-`, and the layer word `unset`. */
    char *row = config_row_line(out, "  routing.openrouter ");
    ASSERT_NOT_NULL(row);
    ASSERT_TRUE(strstr(row, "(unset)") != NULL);
    free(row);
    ASSERT_TRUE(strstr(out, "accepted: balanced|nitro|floor|exacto") != NULL);

    harness_submit(h, "/routing nitro");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "routing.openrouter = nitro — saved to the "
                            "session shadow") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(), "routing.openrouter = nitro\n");

    /* `fast` is the wire's alias: the store keeps the canon. */
    harness_submit(h, "/tier fast");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "tier.openrouter = priority — saved") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(),
                  "routing.openrouter = nitro\ntier.openrouter = priority\n");

    harness_submit(h, "/maxprice 3,15");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "max_price.openrouter = 3,15 — saved") != NULL);

    /* A refused spelling changes nothing. */
    harness_submit(h, "/tier standard");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "tier.openrouter: invalid value 'standard'") !=
                NULL);

    /* /config shows the three active-provider rows ONCE each: the
     * generic scoped loop skips them. */
    size_t seen = strlen(harness_read(h));
    harness_submit(h, "/config");
    out = harness_read(h) + seen;
    ASSERT_EQ(count_substr(out, "routing.openrouter"), 1);
    ASSERT_EQ(count_substr(out, "tier.openrouter"), 1);
    ASSERT_EQ(count_substr(out, "max_price.openrouter"), 1);

    /* And the row the TABLE prints is the row the COMMAND prints — one
     * renderer over one nm_config_view, byte for byte. */
    char *cfg_row = config_row_line(out, "  routing.openrouter ");
    ASSERT_NOT_NULL(cfg_row);
    ASSERT_TRUE(strstr(cfg_row, "nitro") != NULL);
    ASSERT_TRUE(strstr(cfg_row, "(session shadow)") != NULL);

    size_t seen2 = strlen(harness_read(h));
    harness_submit(h, "/routing");
    char *cmd_row =
        config_row_line(harness_read(h) + seen2, "  routing.openrouter ");
    ASSERT_NOT_NULL(cmd_row);
    ASSERT_STR_EQ(cfg_row, cmd_row);
    free(cfg_row);
    free(cmd_row);

    nm_config_free(cfg);
}

/* A preset names an INTENT and writes both levers in one shadow flush;
 * `balanced` drops both (the provider's own routing). Both halves are
 * visible in the file, never one. */
static void test_preset_writes_both_keys(void)
{
    pin_cfg_paths("presets");
    AppHarness *h = harness_new("openrouter", "openai/gpt-5.2", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    harness_submit(h, "/preset cheap");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "preset cheap: routing.openrouter = floor, "
                            "tier.openrouter = flex") != NULL);
    ASSERT_STR_EQ(cfg_read_shadow(),
                  "routing.openrouter = floor\ntier.openrouter = flex\n");

    harness_submit(h, "/preset fast");
    ASSERT_STR_EQ(cfg_read_shadow(),
                  "routing.openrouter = nitro\ntier.openrouter = priority\n");

    harness_submit(h, "/preset balanced");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "preset balanced: routing.openrouter = -") != NULL);
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    harness_submit(h, "/preset expensive");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "preset: expected 'cheap', 'fast' or "
                            "'balanced'") != NULL);

    nm_config_free(cfg);
}

/* The vocabulary is the provider's, so a provider without one refuses
 * through the hook — not with a hardcoded provider name, and not by
 * silently writing a key that would never reach a wire. */
static void test_knob_commands_refuse_a_provider_without_knobs(void)
{
    pin_cfg_paths("knobs");
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    harness_submit(h, "/routing nitro");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "routing: provider 'ollama:local' has no "
                            "'routing' key") != NULL);
    ASSERT_FALSE(cfg_file_present(g_cfg_shadow));

    harness_submit(h, "/preset cheap");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "preset: provider 'ollama:local' has no "
                            "routing/tier vocabulary") != NULL);

    nm_config_free(cfg);
}

/* ---------------------------------------------------------------- */
/* The served-by notice and the /context setting line               */
/* ---------------------------------------------------------------- */

/* A round that reports its upstream and tier gets a system line, and the
 * `served_notice` key silences the LINE alone: /context still answers
 * with the last round's facts (the served contract). The line joins
 * neither the conversation nor the saved session, so the request
 * prefix is untouched. */
static void test_served_notice_prints_and_the_key_gates_it(void)
{
    pin_cfg_paths("served-notice");

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}],"
        "\"provider\":\"Azure\",\"service_tier\":\"flex\"}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"again\"}}],"
        "\"provider\":\"Azure\",\"service_tier\":\"flex\"}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "openrouter", "openai/gpt-4o-mini");
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    harness_submit(h, "hi");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "openrouter: served by Azure (flex tier)") != NULL);

    /* The conversation is untouched: user, assistant, the system prompt. */
    harness_submit(h, "/session");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "session: 3 messages — 1 user, 1 assistant, "
                            "0 tool, 1 system") != NULL);

    /* The key off: the next (again non-default tier) round prints no line,
     * and /context still reports what served. */
    ASSERT_EQ(nm_config_shadow_set(cfg, NM_CFG_KEY_SERVED_NOTICE, "off"), 0);
    size_t seen = strlen(harness_read(h));
    harness_submit(h, "again");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    out = harness_read(h) + seen;
    ASSERT_TRUE(strstr(out, "served by Azure") == NULL);

    harness_submit(h, "/context");
    out = harness_read(h);
    ASSERT_TRUE(strstr(out, "context: last round served by Azure (flex tier)") !=
                NULL);

    nm_config_free(cfg);
}

/* /context states what the NEXT round will carry, before the user spends:
 * the active provider's knobs, with every unset part omitted (an unset
 * tier means "the provider's workspace, else its own", not `default`). */
static void test_context_states_the_active_knobs(void)
{
    pin_cfg_paths("context-knobs");
    AppHarness *h = harness_new("openrouter", "openai/gpt-4o-mini", NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_NOT_NULL(cfg);

    ASSERT_EQ(nm_config_shadow_set(cfg, "routing.openrouter", "nitro"), 0);
    ASSERT_EQ(nm_config_shadow_set(cfg, "tier.openrouter", "flex"), 0);
    ASSERT_EQ(nm_config_shadow_set(cfg, "max_price.openrouter", "3,15"), 0);

    harness_submit(h, "/context");
    const char *out = harness_read(h);
    ASSERT_TRUE(strstr(out, "context: routing nitro, tier flex, max price "
                            "3/15 $/Mtok") != NULL);

    /* Unset parts are omitted, not filled in. */
    ASSERT_EQ(nm_config_shadow_reset(cfg, "tier.openrouter"), 0);
    ASSERT_EQ(nm_config_shadow_reset(cfg, "max_price.openrouter"), 0);
    size_t seen = strlen(harness_read(h));
    harness_submit(h, "/context");
    out = harness_read(h) + seen;
    ASSERT_TRUE(strstr(out, "context: routing nitro") != NULL);
    ASSERT_TRUE(strstr(out, "tier ") == NULL);
    ASSERT_TRUE(strstr(out, "max price") == NULL);

    nm_config_free(cfg);
}

/* ---- `@path` file mentions (mention.h / mention_ui.h) ------------- */

/* The mention fixture: one directory with a small, known tree — a file
 * with a known size, a second name to filter against, and a directory
 * whose own name needs the quoted form. Rebuilt per test (the scratch
 * dir is PID-keyed, so a stale tree must not decide an assert). */
static char g_mfx[600];

static const char *mfx_build(void)
{
    snprintf(g_mfx, sizeof(g_mfx), "%s/mfx", test_scratch_dir());
    char cmd[768];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "rmdir /s /q \"%s\" 2>NUL", g_mfx);
#else
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' 2>/dev/null", g_mfx);
#endif
    if (system(cmd) != 0) {
        /* nothing to remove on the first run */
    }
    chat_mkdir(g_mfx);

    char p[700];
    snprintf(p, sizeof(p), "%s/alpha.c", g_mfx);
    write_file_at(p, "abcdef\n"); /* 7 bytes: the note's size column */
    snprintf(p, sizeof(p), "%s/beta.txt", g_mfx);
    write_file_at(p, "xyz\n");
    snprintf(p, sizeof(p), "%s/.hidden", g_mfx);
    write_file_at(p, "h\n");
    snprintf(p, sizeof(p), "%s/my dir", g_mfx);
    chat_mkdir(p);
    snprintf(p, sizeof(p), "%s/my dir/a b.txt", g_mfx);
    write_file_at(p, "hi\n");
    /* A directory with nothing in it: the "no matches" state, and the
     * tail that closes quietly. */
    snprintf(p, sizeof(p), "%s/dots", g_mfx);
    chat_mkdir(p);
    return g_mfx;
}

/* The text the prompt painted with the MENTION style: the run after the
 * first SGR that both underlines (parameter 4) and opens the '@', up to
 * the next SGR. Returns 0 when no mention is underlined.
 *
 * The subject is the style the app declares (mention_style:
 * tui_style_underline), read from its parameter list — how nacre
 * composes that into bytes (a bare `ESC[4m` today, a reset-prefixed one
 * tomorrow) is nacre's business. */
static int mention_underline_run(const char *frame, char *out, size_t cap)
{
    for (const char *p = frame; (p = strstr(p, "\033[")) != NULL; p += 2) {
        const char *e = p + 2;
        while (*e && *e != 'm')
            e++;
        if (*e != 'm' || e[1] != '@')
            continue;
        if (!sgr_param_in(p, e + 1, 4)) /* underline */
            continue;
        const char *at = e + 1;
        const char *end = strstr(at, "\033[");
        if (!end)
            return 0;
        size_t n = (size_t)(end - at);
        if (n >= cap)
            n = cap - 1;
        memcpy(out, at, n);
        out[n] = '\0';
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* The mention picker's step table                                    */
/* ---------------------------------------------------------------- */

/* The picker's behavior is a program over the composer: type a token,
 * accept it, dismiss it, move through it — and read the frame, the
 * underline and the composer after each move. Each case below is such
 * a program (`%s` is the fixture directory), and the runner performs it
 * in a fresh tree and harness. The note a submit sends on the wire is
 * its own test (it needs a canned round); this table owns the composer
 * and the picker. */
typedef enum
{
    M_END,    /* the program's terminator */
    M_TEXT,   /* type the formatted text */
    M_SUBMIT, /* type the formatted text, then Enter */
    M_ENTER,
    M_ESC,
    M_TAB,
    M_HOME,
    M_END_KEY,
    M_UNDO,         /* Ctrl+_ */
    M_INT,          /* Ctrl+C: abort the edit */
    M_FRAME,        /* the frame carries the formatted text */
    M_NO_FRAME,     /* ... or does not */
    M_INPUT,        /* the composer is exactly the formatted text */
    M_UNDERLINE,    /* the underline run is the formatted text */
    M_NO_UNDERLINE, /* no mention is underlined */
    M_IDLE          /* the turn is idle */
} MentionOp;

typedef struct
{
    MentionOp op;
    const char *arg;
} MentionStep;

typedef struct
{
    const MentionStep *steps;
    int mentions_off; /* pin the feature off before the program */
} MentionCase;

static const MentionCase mention_cases[] = {
    /* Typing `@` at a token boundary opens the picker on the workdir,
     * and every further byte narrows it — the whole browse mode, with
     * its one-line key hint. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/al" },
                                      { M_FRAME, "alpha.c" },
                                      { M_NO_FRAME, "beta.txt" },
                                      { M_FRAME, "pick" },
                                      { M_FRAME, "esc keep as typed" },
                                      { M_NO_FRAME, "no matches" },
                                      { M_END, NULL } } },

    /* Enter ACCEPTS a file; it never submits: the token becomes the
     * path, one space follows, the picker closes, the turn stays IDLE. */
    { .steps = (const MentionStep[]){ { M_TEXT, "read @%s/al" },
                                      { M_FRAME, "alpha.c" },
                                      { M_ENTER, NULL },
                                      { M_INPUT, "read @%s/alpha.c " },
                                      { M_IDLE, NULL },
                                      { M_NO_FRAME, "pick" },
                                      { M_END, NULL } } },

    /* A directory is a drill-down, not an exit: the token keeps growing
     * inside the same (quoted) mention, and a pick inside the quote
     * closes it. */
    { .steps =
          (const MentionStep[]){ { M_TEXT, "look @\"%s/my dir" },
                                 { M_FRAME, "my dir/" },
                                 { M_ENTER, NULL },
                                 { M_INPUT, "look @\"%s/my dir/" },
                                 { M_FRAME, "a b.txt" },
                                 { M_FRAME, "pick" },
                                 { M_ENTER, NULL },
                                 { M_INPUT, "look @\"%s/my dir/a b.txt\" " },
                                 { M_NO_FRAME, "pick" },
                                 { M_END, NULL } } },

    /* Esc means "I will type it myself": the text survives, movement
     * does not reopen the picker, and Tab is the explicit way back in. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/al" },
                                      { M_FRAME, "pick" },
                                      { M_ESC, NULL },
                                      { M_NO_FRAME, "pick" },
                                      { M_INPUT, "see @%s/al" },
                                      { M_HOME, NULL },
                                      { M_END_KEY, NULL },
                                      { M_NO_FRAME, "pick" },
                                      { M_TAB, NULL },
                                      { M_FRAME, "pick" },
                                      { M_END, NULL } } },

    /* The picker shares the app's ONE popup with the command list: the
     * mention footer must not survive into it. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/al" },
                                      { M_FRAME, "esc keep as typed" },
                                      { M_ESC, NULL },
                                      { M_INT, NULL },
                                      { M_TEXT, "/" },
                                      { M_TAB, NULL },
                                      { M_FRAME, "commands" },
                                      { M_NO_FRAME, "esc keep as typed" },
                                      { M_NO_FRAME, "no matches" },
                                      { M_END, NULL } } },

    /* Tab on a COMPLETE mention re-enters the directory with the file
     * itself selected; Enter re-confirms it (the same text, one space
     * added). */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/alpha.c" },
                                      { M_NO_FRAME, "pick" },
                                      { M_TAB, NULL },
                                      { M_FRAME, "pick" },
                                      { M_FRAME, "beta.txt" },
                                      { M_ENTER, NULL },
                                      { M_INPUT, "see @%s/alpha.c " },
                                      { M_NO_FRAME, "pick" },
                                      { M_END, NULL } } },

    /* An EDIT revives a dismissed token; merely looking at it does
     * not. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/a" },
                                      { M_FRAME, "pick" },
                                      { M_ESC, NULL },
                                      { M_NO_FRAME, "pick" },
                                      { M_TEXT, "l" },
                                      { M_FRAME, "alpha.c" },
                                      { M_END, NULL } } },

    /* A full stop after a path is prose: the underline stops before it,
     * the exact-file close has already shut the picker, and the tail
     * offers nothing more — so it closes quietly. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/alpha.c." },
                                      { M_UNDERLINE, "@%s/alpha.c" },
                                      { M_NO_FRAME, "pick" },
                                      { M_NO_FRAME, "no matches" },
                                      { M_INPUT, "see @%s/alpha.c." },
                                      { M_END, NULL } } },

    /* The dot is still a completion byte while the cursor sits in it:
     * `@.` lists the hidden names, and `.h` completes one. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/." },
                                      { M_FRAME, ".hidden" },
                                      { M_UNDERLINE, "@%s/" },
                                      { M_SUBMIT, "h" },
                                      { M_INPUT, "see @%s/.hidden " },
                                      { M_NO_FRAME, "pick" },
                                      { M_END, NULL } } },

    /* A tail with no candidate is prose, not a failed path: no "no
     * matches" row, no picker, and the path stays underlined. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/dots/" },
                                      { M_FRAME, "no matches" },
                                      { M_TEXT, "." },
                                      { M_NO_FRAME, "no matches" },
                                      { M_NO_FRAME, "pick" },
                                      { M_UNDERLINE, "@%s/dots/" },
                                      { M_INPUT, "see @%s/dots/." },
                                      { M_END, NULL } } },

    /* Accepting from a tail replaces the path only: the prose
     * punctuation survives and no space is added before it. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/." },
                                      { M_FRAME, ".hidden" },
                                      { M_ENTER, NULL },
                                      { M_INPUT, "see @%s/.hidden." },
                                      { M_NO_FRAME, "pick" },
                                      { M_END, NULL } } },

    /* The auto space is a removable suffix: punctuation eats it in ONE
     * edit, so one Undo puts the space back. */
    { .steps = (const MentionStep[]){ { M_TEXT, "read @%s/al" },
                                      { M_FRAME, "alpha.c" },
                                      { M_ENTER, NULL },
                                      { M_INPUT, "read @%s/alpha.c " },
                                      { M_TEXT, "," },
                                      { M_INPUT, "read @%s/alpha.c," },
                                      { M_UNDO, NULL },
                                      { M_INPUT, "read @%s/alpha.c " },
                                      { M_END, NULL } } },

    /* Any other key, or a cursor move, keeps the space. */
    { .steps = (const MentionStep[]){ { M_SUBMIT, "read @%s/al" },
                                      { M_TEXT, "x" },
                                      { M_INPUT, "read @%s/alpha.c x" },
                                      { M_INT, NULL },
                                      { M_SUBMIT, "read @%s/al" },
                                      { M_HOME, NULL },
                                      { M_END_KEY, NULL },
                                      { M_TEXT, "," },
                                      { M_INPUT, "read @%s/alpha.c ," },
                                      { M_END, NULL } } },

    /* Accepting a file is one edit: one Undo takes the label back to
     * the token the user typed. */
    { .steps = (const MentionStep[]){ { M_SUBMIT, "read @%s/al" },
                                      { M_UNDO, NULL },
                                      { M_INPUT, "read @%s/al" },
                                      { M_END, NULL } } },

    /* A resolved mention is underlined; one that does not resolve is
     * not, and the picker says so instead of vanishing. */
    { .steps = (const MentionStep[]){ { M_TEXT, "see @%s/alpha.c" },
                                      { M_UNDERLINE, "@%s/alpha.c" },
                                      { M_NO_FRAME, "pick" },
                                      { M_INPUT, "see @%s/alpha.c" },
                                      { M_INT, NULL },
                                      { M_TEXT, "see @%s/nothing.c" },
                                      { M_NO_UNDERLINE, NULL },
                                      { M_FRAME, "no matches" },
                                      { M_END, NULL } } },

    /* A `/`-line is a command, never a prompt: no mentions on it. */
    { .steps = (const MentionStep[]){ { M_TEXT, "/model @%s/al" },
                                      { M_NO_FRAME, "pick" },
                                      { M_NO_FRAME, "no matches" },
                                      { M_NO_UNDERLINE, NULL },
                                      { M_INPUT, "/model @%s/al" },
                                      { M_END, NULL } } },

    /* The `mentions` key turns the whole feature off: `@` is text. */
    { .mentions_off = 1,
      .steps = (const MentionStep[]){ { M_TEXT, "see @%s/alpha.c" },
                                      { M_NO_FRAME, "pick" },
                                      { M_NO_UNDERLINE, NULL },
                                      { M_INPUT, "see @%s/alpha.c" },
                                      { M_END, NULL } } },
};

/* Format a step's text with the fixture directory. */
static const char *mention_text(char *buf, size_t cap, const char *dir,
                                const char *fmt)
{
    snprintf(buf, cap, fmt, dir);
    return buf;
}

static void mention_key(AppHarness *h, int key)
{
    tui_runtime_send(h->rt, tui_msg_key(key, 0, 0));
    tui_runtime_flush(h->rt);
}

static int mention_run(size_t ci, const MentionCase *c)
{
#define MENTION_STEP(cond, what)                                             \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "  FAIL: case %zu step %d: %s\n", ci, si, what); \
            test_fail_count++;                                               \
            return 1;                                                        \
        }                                                                    \
    } while (0)

    const char *dir = mfx_build();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    NmConfig *cfg = NULL;
    int si = 0;
    if (c->mentions_off) {
        cfg = cfg_for(h);
        MENTION_STEP(nm_config_runtime_set(cfg, NM_CFG_KEY_MENTIONS, "off") == 0,
                     "the mentions key");
    }

    char fmt[1600];
    for (si = 0; c->steps[si].op != M_END; si++) {
        const MentionStep *st = &c->steps[si];
        switch (st->op) {
        case M_TEXT:
            harness_type(h, mention_text(fmt, sizeof(fmt), dir, st->arg));
            break;
        case M_SUBMIT:
            harness_type(h, mention_text(fmt, sizeof(fmt), dir, st->arg));
            harness_enter(h);
            break;
        case M_ENTER:
            harness_enter(h);
            break;
        case M_ESC:
            mention_key(h, TUI_KEY_ESCAPE);
            break;
        case M_TAB:
            mention_key(h, TUI_KEY_TAB);
            break;
        case M_HOME:
            mention_key(h, TUI_KEY_HOME);
            break;
        case M_END_KEY:
            mention_key(h, TUI_KEY_END);
            break;
        case M_UNDO:
            tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_NONE, '_',
                                                TUI_MOD_CTRL));
            tui_runtime_flush(h->rt);
            break;
        case M_INT:
            tui_runtime_send(h->rt, tui_msg_interrupt());
            tui_runtime_flush(h->rt);
            break;
        case M_FRAME:
            MENTION_STEP(popup_has(h, mention_text(fmt, sizeof(fmt), dir,
                                                   st->arg)),
                         "the popup is missing a substring");
            break;
        case M_NO_FRAME:
            MENTION_STEP(!popup_has(h, mention_text(fmt, sizeof(fmt), dir,
                                                    st->arg)),
                         "the popup carries a substring it must not");
            break;
        case M_INPUT:
            MENTION_STEP(strcmp(tui_textinput_text(
                                    nm_chat_app_textinput(h->app)),
                                mention_text(fmt, sizeof(fmt), dir, st->arg)) ==
                             0,
                         "the composer text");
            break;
        case M_UNDERLINE:
        {
            char run[1600];
            MENTION_STEP(mention_underline_run(tui_runtime_render(h->rt), run,
                                               sizeof(run)),
                         "no mention is underlined");
            MENTION_STEP(strcmp(run,
                                mention_text(fmt, sizeof(fmt), dir, st->arg)) ==
                             0,
                         "the underline run");
            break;
        }
        case M_NO_UNDERLINE:
        {
            char run[1600];
            MENTION_STEP(!mention_underline_run(tui_runtime_render(h->rt),
                                                run, sizeof(run)),
                         "a mention is underlined");
            break;
        }
        case M_IDLE:
            MENTION_STEP(nm_chat_app_state(h->app) == NM_AGENT_IDLE,
                         "the turn did not stay idle");
            break;
        default:
            MENTION_STEP(0, "unknown step");
        }
    }
    if (cfg) {
        MENTION_STEP(nm_config_resolve_bool(cfg, NM_CFG_KEY_MENTIONS, 1) == 0,
                     "the mentions key did not resolve off");
        nm_config_free(cfg);
    }
    harness_free(h);
    return 0;
#undef MENTION_STEP
}

static void test_mention_table(void)
{
    for (size_t i = 0; i < sizeof(mention_cases) / sizeof(mention_cases[0]);
         i++) {
        ASSERT_EQ(mention_run(i, &mention_cases[i]), 0);
    }
}

/* Submit: the user's line goes out verbatim and the mentions that
 * resolve ride a framed note right after it — the human sees what the
 * model was told (transparency), and the bytes come from a stat made at
 * submit, not from the picker's listing. */
static void test_mention_submit_sends_a_note(void)
{
    const char *dir = mfx_build();
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    char text[1600], head[800], tail[800];
    snprintf(head, sizeof(head),
             "compare @%s/alpha.c with @\"%s/my dir\"", dir, dir);
    snprintf(tail, sizeof(tail), " and @%s/.", dir);
    snprintf(text, sizeof(text), "%s%s", head, tail);
    harness_type(h, head);
    /* The picker is open on the last token so far. */
    ASSERT_TRUE(popup_has(h, "pick"));
    /* The tail dot keeps the dotfile listing; its path is the fixture
     * directory, which the note names. */
    harness_type(h, tail);
    ASSERT_TRUE(popup_has(h, ".hidden"));
    /* A user finishing a path dismisses the picker before sending. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    harness_enter(h);

    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    ASSERT_EQ(harness_drive(h, 500), 0);

    /* The user's own line rode the wire verbatim. */
    ASSERT_TRUE(strstr(greq(sc.ts), "compare @") != NULL);
    /* The note names all three: a file with its size, a directory as
     * one, and the tail-trimmed directory. */
    char want[800];
    snprintf(want, sizeof(want), "%s/alpha.c (file, 7 B)", dir);
    ASSERT_TRUE(strstr(greq(sc.ts), want) != NULL);
    snprintf(want, sizeof(want), "%s/my dir (directory)", dir);
    ASSERT_TRUE(strstr(greq(sc.ts), want) != NULL);
    snprintf(want, sizeof(want), "%s/ (directory)", dir);
    ASSERT_TRUE(strstr(greq(sc.ts), want) != NULL);
    /* It is harness speech, framed and reported (not silent). */
    ASSERT_TRUE(strstr(greq(sc.ts), "The user referenced: ") != NULL);
    ASSERT_TRUE(strstr(greq(sc.ts), "<system-reminder>") != NULL);
    ASSERT_TRUE(strstr(harness_read(h), "reminder (mentions)") != NULL);
    /* A send retires the picker. */
    ASSERT_FALSE(tui_list_popup_is_visible(popup_model(h)));

    /* History recall needs no mention state: the recalled line is text,
     * so its mentions resolve (underlined) and the picker re-opens on
     * the token the cursor lands in. */
    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_UP, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), text);
    /* The first resolved mention carries the style; the recalled line
     * may hold several, so the run is one of its tokens. */
    char run[256];
    ASSERT_TRUE(mention_underline_run(tui_runtime_render(h->rt), run, sizeof(run)));
    ASSERT_TRUE(run[0] == '@');
    ASSERT_NOT_NULL(strstr(text, run));
    ASSERT_TRUE(popup_has(h, "pick"));
}

/* ---- dropped files (src/drop.c through the paste path) ----------- */

/* The drop fixture: files and a directory with the shapes a terminal
 * quotes (a space, an apostrophe, non-ASCII), under the per-PID scratch
 * dir (wiped before writing so a stale tree cannot decide an assert). */
static char g_dfx[TEST_SCRATCH_DIR_MAX + 16];

static const char *dfx_build(void)
{
    snprintf(g_dfx, sizeof(g_dfx), "%s/dfx", test_scratch_dir());
    if (!test_wipe_tree(g_dfx)) {
        fprintf(stderr, "  setup: cannot wipe %s\n", g_dfx);
        return g_dfx;
    }
    chat_mkdir(g_dfx);

    char p[TEST_SCRATCH_DIR_MAX + 80];
    snprintf(p, sizeof(p), "%s/a.png", g_dfx);
    write_file_at(p, "png");
    snprintf(p, sizeof(p), "%s/my file.png", g_dfx);
    write_file_at(p, "png");
    snprintf(p, sizeof(p), "%s/it's.txt", g_dfx);
    write_file_at(p, "txt");
    snprintf(p, sizeof(p), "%s/caf\xc3\xa9.txt", g_dfx);
    write_file_at(p, "txt");
    snprintf(p, sizeof(p), "%s/adir", g_dfx);
    chat_mkdir(p);
    return g_dfx;
}

/* The platform's drop spelling for one path: portty's POSIX shell
 * quoting (`'...'` with `'\''`), or its Windows quoting (`"..."` with
 * `""`). */
static void dfx_word(char *out, size_t cap, const char *path)
{
    size_t o = 0;
    out[0] = '\0';
#ifdef _WIN32
    out[o++] = '"';
    for (const char *p = path; *p && o + 3 < cap; p++) {
        if (*p == '"')
            out[o++] = '"';
        out[o++] = *p;
    }
    out[o++] = '"';
#else
    out[o++] = '\'';
    for (const char *p = path; *p && o + 6 < cap; p++) {
        if (*p == '\'') {
            memcpy(out + o, "'\\''", 4);
            o += 4;
        } else {
            out[o++] = *p;
        }
    }
    out[o++] = '\'';
#endif
    out[o] = '\0';
}

/* Feed a bracketed paste's payload the way a terminal delivers it. */
static void drop_paste(AppHarness *h, const char *payload)
{
    TuiMsg paste = tui_msg_paste(strdup(payload), strlen(payload));
    tui_runtime_send(h->rt, paste);
    tui_msg_free(&paste);
    tui_runtime_flush(h->rt);
}

/* Abort the edit (Ctrl+C): the prompt is empty again for the next shape. */
static void drop_clear(AppHarness *h)
{
    tui_runtime_send(h->rt, tui_msg_interrupt());
    tui_runtime_flush(h->rt);
}

/* A chat-line drop becomes `@path` mentions: one file, a space in the
 * name (quoted), an apostrophe (the portty `'\''` shape), a directory
 * (trailing slash), two files and a non-ASCII name. The popup stays
 * closed: the trailing space ends the token. */
static void test_drop_chat_mentions(void)
{
    const char *dir = dfx_build();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char p1[TEST_SCRATCH_DIR_MAX + 80], p2[TEST_SCRATCH_DIR_MAX + 80];
    char w1[TEST_SCRATCH_DIR_MAX + 160], w2[TEST_SCRATCH_DIR_MAX + 160];
    char payload[4096], want[2048];
    snprintf(p1, sizeof(p1), "%s/a.png", dir);
    snprintf(p2, sizeof(p2), "%s/my file.png", dir);

    /* One file: the shell-quoted payload arrives and becomes a mention
     * with the file-picker's one trailing space. */
    dfx_word(w1, sizeof(w1), p1);
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "@%s ", p1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    ASSERT_FALSE(tui_list_popup_is_visible(popup_model(h)));
    drop_clear(h);

    /* A name with a space: the mention's quoted form. */
    dfx_word(w1, sizeof(w1), p2);
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "@\"%s\" ", p2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* An apostrophe: portty's `'\''` word resolves to the real path. */
    snprintf(p1, sizeof(p1), "%s/it's.txt", dir);
    dfx_word(w1, sizeof(w1), p1);
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "@%s ", p1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* A directory carries the trailing slash. */
    snprintf(p1, sizeof(p1), "%s/adir", dir);
    dfx_word(w1, sizeof(w1), p1);
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "@%s/ ", p1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* A non-ASCII name is a plain path, not a percent-encoded URL. */
    snprintf(p1, sizeof(p1), "%s/caf\xc3\xa9.txt", dir);
    dfx_word(w1, sizeof(w1), p1);
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "@%s ", p1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* Two files: mentions joined by one space. */
    snprintf(p1, sizeof(p1), "%s/a.png", dir);
    dfx_word(w1, sizeof(w1), p1);
    dfx_word(w2, sizeof(w2), p2);
    snprintf(payload, sizeof(payload), "%s %s", w1, w2);
    drop_paste(h, payload);
    snprintf(want, sizeof(want), "@%s @\"%s\" ", p1, p2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    ASSERT_FALSE(tui_list_popup_is_visible(popup_model(h)));
}

/* A drop after a word byte gets one leading space so its `@` opens a
 * token; after whitespace it adds none. One Undo restores the buffer
 * exactly: the drop is one edit. */
static void test_drop_boundary_and_undo(void)
{
    const char *dir = dfx_build();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char p[TEST_SCRATCH_DIR_MAX + 80], w[TEST_SCRATCH_DIR_MAX + 160];
    char want[512];
    snprintf(p, sizeof(p), "%s/a.png", dir);
    dfx_word(w, sizeof(w), p);
    snprintf(want, sizeof(want), "@%s ", p);

    harness_type(h, "look at ");
    drop_paste(h, w);
    char buf[1024];
    snprintf(buf, sizeof(buf), "look at %s", want);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), buf);
    drop_clear(h);

    /* Cursor on a word byte: the rendered mention carries its own
     * leading space. */
    harness_type(h, "look at");
    drop_paste(h, w);
    snprintf(buf, sizeof(buf), "look at %s", want);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), buf);
    drop_clear(h);

    /* One edit, one undo entry. */
    harness_type(h, "keep");
    drop_paste(h, w);
    snprintf(buf, sizeof(buf), "keep %s", want);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), buf);
    tui_runtime_send(h->rt,
                     tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    tui_runtime_flush(h->rt);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "keep");
}

/* `/image ` (a command line) takes exactly one ref as its bare path; two
 * refs leave the terminal's shell-quoted text untouched. */
static void test_drop_command_line_takes_one_path(void)
{
    const char *dir = dfx_build();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char p1[TEST_SCRATCH_DIR_MAX + 80], p2[TEST_SCRATCH_DIR_MAX + 80];
    char w1[TEST_SCRATCH_DIR_MAX + 160], w2[TEST_SCRATCH_DIR_MAX + 160];
    char payload[512], want[1024];
    snprintf(p1, sizeof(p1), "%s/a.png", dir);
    snprintf(p2, sizeof(p2), "%s/my file.png", dir);
    dfx_word(w1, sizeof(w1), p1);
    dfx_word(w2, sizeof(w2), p2);

    harness_type(h, "/image ");
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "/image %s", p1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* A space in the name is the path's own: bare, no quotes. */
    harness_type(h, "/image ");
    drop_paste(h, w2);
    snprintf(want, sizeof(want), "/image %s", p2);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    drop_clear(h);

    /* Two refs: a command takes one path, so the paste is left as sent. */
    snprintf(payload, sizeof(payload), "%s %s", w1, w2);
    harness_type(h, "/image ");
    drop_paste(h, payload);
    snprintf(want, sizeof(want), "/image %s", payload);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
}

/* `!` armed: the shell's own quoting is exactly what the line wants, so
 * the payload arrives byte-for-byte. */
static void test_drop_shell_mode_pastes_verbatim(void)
{
    const char *dir = dfx_build();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char p[TEST_SCRATCH_DIR_MAX + 80], w[TEST_SCRATCH_DIR_MAX + 160];
    char want[1024];
    snprintf(p, sizeof(p), "%s/a.png", dir);
    dfx_word(w, sizeof(w), p);

    harness_type(h, "!");
    drop_paste(h, w);
    snprintf(want, sizeof(want), "!%s", w);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
}

/* Everything that is not a whole list of existing absolute paths goes
 * through byte-identically: prose with a path inside, a missing file, a
 * relative path, multi-line code, more than sixteen refs. */
static void test_drop_non_drops_are_byte_identical(void)
{
    const char *dir = dfx_build();
    char p[TEST_SCRATCH_DIR_MAX + 80], w[TEST_SCRATCH_DIR_MAX + 160];
    char prose[1024], seventeen[4096];
    snprintf(p, sizeof(p), "%s/a.png", dir);
    dfx_word(w, sizeof(w), p);
    snprintf(prose, sizeof(prose), "look at %s please", p);

    /* Seventeen shell-quoted refs: one over the classifier's bound. */
    size_t o = 0;
    seventeen[0] = '\0';
    for (int i = 0; i < 17; i++) {
        int n = snprintf(seventeen + o, sizeof(seventeen) - o, "%s%s",
                         i ? " " : "", w);
        if (n < 0 || (size_t)n >= sizeof(seventeen) - o)
            break;
        o += (size_t)n;
    }

    char missing[512];
    snprintf(missing, sizeof(missing), "file://%s/missing.png", dir);

    const char *cases[] = { prose, missing, "relative/a.png",
                            "int x = 1;\nint y = 2;", seventeen };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        AppHarness *h = harness_new("ollama:local", "test-model", NULL);
        drop_paste(h, cases[i]);
        ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                      cases[i]);
        harness_free(h);
    }
}

/* Submit with a dropped path: the one mention note is queued, and the
 * request body is byte-identical to the same line typed by hand. */
static void test_drop_submit_matches_a_typed_mention(void)
{
    const char *dir = dfx_build();
    char p[TEST_SCRATCH_DIR_MAX + 80], w[TEST_SCRATCH_DIR_MAX + 160];
    char want[512];
    snprintf(p, sizeof(p), "%s/a.png", dir);
    dfx_word(w, sizeof(w), p);
    snprintf(want, sizeof(want), "@%s ", p);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    drop_paste(h, w);
    harness_enter(h);
    ASSERT_EQ(harness_drive(h, 500), 0);

    const char *sep = strstr(greq(sc.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep);
    char *drop_body = strdup(sep + 4);
    ASSERT_NOT_NULL(drop_body);
    ASSERT_EQ(count_substr(drop_body, "The user referenced: "), 1);
    char note[512];
    snprintf(note, sizeof(note), "%s (file, 3 B)", p);
    ASSERT_TRUE(strstr(drop_body, note) != NULL);
    harness_free(h);
    chat_server_stop(&sc);

    struct ServerScript sc2;
    script_init(&sc2, 1);
    sc2.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h2 = script_harness(&sc2, "ollama:local", "test-model");
    harness_type(h2, want);
    harness_enter(h2);
    ASSERT_EQ(harness_drive(h2, 500), 0);

    const char *sep2 = strstr(greq(sc2.ts), "\r\n\r\n");
    ASSERT_NOT_NULL(sep2);
    ASSERT_TRUE(strcmp(drop_body, sep2 + 4) == 0);
    free(drop_body);
}

/* Busy (D5): a drop only edits the prompt. Enter stays a no-op while the
 * turn streams, and the in-flight request is untouched. */
static void test_drop_while_busy_edits_only_the_prompt(void)
{
    const char *dir = dfx_build();
    char p[TEST_SCRATCH_DIR_MAX + 80], w[TEST_SCRATCH_DIR_MAX + 160];
    char want[512];
    snprintf(p, sizeof(p), "%s/a.png", dir);
    dfx_word(w, sizeof(w), p);
    snprintf(want, sizeof(want), "@%s ", p);

    struct ServerScript sc;
    script_init(&sc, 1);
    sc.delay_us = 1000;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" two\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "hi");
    harness_step_once(h);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);
    char *inflight = strdup(greq(sc.ts));
    ASSERT_NOT_NULL(inflight);

    drop_paste(h, w);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Enter is the silent busy no-op: the line stays, no second request
     * exists, and the one in flight is unchanged. */
    harness_enter(h);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);
    ASSERT_TRUE(strcmp(greq(sc.ts), inflight) == 0);
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_ts_requests(sc.ts), 1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), want);
    free(inflight);
}

/* Phase 1b: a chat-line drop whose every ref sniffs as an attachable
 * image prints one hint (the first path) after the mentions — a hint,
 * not an automatic attach; non-image and mixed drops print nothing.
 * Busy prints it as a mid-turn notice without corrupting the answer. */
static void test_drop_image_hint(void)
{
    const char *dir = dfx_build();
    char img1[400], img2[400];
    snprintf(img1, sizeof(img1), "%s", chat_png_fixture("drop-img.png"));
    snprintf(img2, sizeof(img2), "%s", chat_png_fixture("drop-img2.png"));
    char nonimg_path[TEST_SCRATCH_DIR_MAX + 80];
    snprintf(nonimg_path, sizeof(nonimg_path), "%s/a.png", dir);
    char w1[TEST_SCRATCH_DIR_MAX + 160], w2[TEST_SCRATCH_DIR_MAX + 160];
    char wn[TEST_SCRATCH_DIR_MAX + 160];
    dfx_word(w1, sizeof(w1), img1);
    dfx_word(w2, sizeof(w2), img2);
    dfx_word(wn, sizeof(wn), nonimg_path);

    AppHarness *h = harness_new("ollama:local", "test-model", NULL);
    char want[512], payload[1024];

    /* One image: one note naming the path. */
    drop_paste(h, w1);
    snprintf(want, sizeof(want), "note: /image %s attaches it as a picture",
             img1);
    ASSERT_TRUE(strstr(harness_read(h), want) != NULL);
    ASSERT_EQ(count_substr(harness_read(h), "attaches it as a picture"), 1);
    (void)render_frame(h);
    ASSERT_FALSE(status_has(h, " img ")); /* not an attach */
    drop_clear(h);

    /* A non-image ref: no hint. */
    drop_paste(h, wn);
    ASSERT_EQ(count_substr(harness_read(h), "attaches it as a picture"), 1);
    drop_clear(h);

    /* One image + one non-image: still no hint. */
    snprintf(payload, sizeof(payload), "%s %s", w1, wn);
    drop_paste(h, payload);
    ASSERT_EQ(count_substr(harness_read(h), "attaches it as a picture"), 1);
    drop_clear(h);

    /* Two images: one line per drop, naming the FIRST path. */
    snprintf(payload, sizeof(payload), "%s %s", w1, w2);
    drop_paste(h, payload);
    const char *out = harness_read(h);
    ASSERT_EQ(count_substr(out, "attaches it as a picture"), 2);
    ASSERT_TRUE(strstr(out, want) != NULL);
    char second[512];
    snprintf(second, sizeof(second),
             "note: /image %s attaches it as a picture", img2);
    ASSERT_TRUE(strstr(out, second) == NULL);
    drop_clear(h);

    /* Still no pending attachment; the hint never attached anything. */
    harness_submit(h, "/image");
    ASSERT_TRUE(strstr(harness_read(h), "images: none pending") != NULL);
    harness_free(h);

    /* Busy: the same line as a notice (NM_SGR_TOOL), answer intact. */
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.delay_us = 1000;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"alpha \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"beta\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h2 = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h2, "hi");
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_STREAMING);
    drop_paste(h2, w1);
    ASSERT_TRUE(rec_says_role(rec(h2), NM_SGR_TOOL, want));
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_STREAMING);
    ASSERT_EQ(harness_drive(h2, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h2->app), NM_AGENT_DONE);
    ASSERT_TRUE(rec_says_kind(rec(h2), NM_TR_RUN, "alpha"));
    ASSERT_TRUE(rec_says_kind(rec(h2), NM_TR_RUN, "beta"));
    harness_free(h2);
    chat_server_stop(&sc);
}

/* ---------------------------------------------------------------- */
/* The prompt's `!` shell mode (D1-D9), through the nacre model      */
/* ---------------------------------------------------------------- */

/* Every test here that SPAWNS calls pin_shell_env() first, so the run takes
 * the platform's default shell instead of whatever $SHELL happens to name
 * (see pin_shell_env for why the ambient value cannot ride these). */

/* A shell command that says one word, in the shell each platform's
 * default really is (cmd.exe on Windows, /bin/sh elsewhere), and one that
 * outlives any test. */
#ifdef _WIN32
#define SHELL_SAY(word) "echo " word
#define SHELL_LONG_CMD  "ping -n 31 127.0.0.1 >nul"
#else
#define SHELL_SAY(word) "printf '" word "\\n'"
#define SHELL_LONG_CMD  "sleep 30"
#endif

/* Drive the prompt's own command to its end the way the event loop
 * does: dispatch whatever the app declares ready, tick on a timeout.
 * Bounded by wall clock.
 *
 * The wait's 10 ms are also spent on the FAKE clock (this binary links
 * fake_clock.c): a run whose output has ended but whose process has not
 * been reaped yet is finished by the module's REAP POLL — a timer, and a
 * frozen clock never makes one due.  On POSIX the readable master hides
 * that (the last read dispatches); on Windows there is nothing left in
 * the wait set to dispatch, so a clock that never moves hangs the run. */
static int shell_drive(AppHarness *h, int budget_ms)
{
    long long t0 = wall_ms();
    while (nm_chat_app_shell_running(h->app)) {
        if (wall_ms() - t0 > (long long)budget_ms)
            return -1;
        harness_event_once(h, 10);
        nm_test_clock_advance_ms(10);
    }
    tui_runtime_flush(h->rt);
    return 0;
}

static int shell_count_substr(const char *hay, const char *needle)
{
    int n = 0;
    size_t len = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += len)
        n++;
    return n;
}

/* A `!` line runs with NO model set: it needs none (D2's branch is
 * before the refusal), the echo is the user's line, and the output
 * lands in the transcript. */
static void test_shell_line_runs_with_no_model(void)
{
    pin_shell_env();
    AppHarness *h = harness_new("ollama:local", NULL, NULL);
    const char *before = harness_read(h);
    int notices = shell_count_substr(before, "no model for provider");

    harness_type(h, "!" SHELL_SAY("shell-ok"));
    harness_enter(h);
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 1);
    ASSERT_EQ(shell_drive(h, 5000), 0);
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 0);

    const char *out = harness_read(h);
    /* Its output (the echo of the line is asserted byte-exactly in
     * test_shell_ui, where the `!`'s style span does not sit between the
     * bytes this string search would need). */
    ASSERT_NOT_NULL(strstr(out, "shell-ok"));
    /* And no "no model" refusal: a shell line is not a chat line. */
    ASSERT_EQ(shell_count_substr(out, "no model for provider"), notices);
    /* Nothing is left in the prompt (the echo cleared it). */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
}

/* A shell line submitted while a turn streams is the type-ahead no-op
 * (D6): the line stays in the prompt and nothing runs. */
static void test_shell_line_waits_for_a_running_turn(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.delay_us = 1000;
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" two\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "hi");
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_STREAMING);

    /* Type ahead: the line is kept and nothing is started. */
    harness_submit(h, "!echo typed-ahead");
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 0);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "!echo typed-ahead");

    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);
    /* The turn's end did not eat the typed-ahead line either. */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "!echo typed-ahead");
}

/* Esc stops a running command and nothing else (D7): the interrupt
 * marker lands, the prompt keeps what it had, and the app is alive. */
static void test_shell_escape_stops_the_command(void)
{
    pin_shell_env();
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    harness_type(h, "!" SHELL_LONG_CMD);
    harness_enter(h);
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 1);
    usleep(100 * 1000); /* let the shell exec the sleep */

    tui_runtime_send(h->rt, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    tui_runtime_flush(h->rt);
    ASSERT_EQ(shell_drive(h, 5000), 0);
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 0);

    const char *out = harness_read(h);
    ASSERT_NOT_NULL(strstr(out, "interrupted"));
    /* Esc never quits and never clears a line: a prompt is still here. */
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)), "");
}

/* `shell_mode off` makes `!` an ordinary character: the line is a CHAT
 * line, and with no model it is refused the way any other chat line is. */
static void test_shell_mode_off_makes_bang_a_chat_line(void)
{
    AppHarness *h = harness_new("ollama:local", NULL, NULL);
    NmConfig *cfg = cfg_for(h);
    ASSERT_EQ(nm_config_runtime_set(cfg, NM_CFG_KEY_SHELL_MODE, "off"), 0);
    const char *before = harness_read(h);
    int notices = shell_count_substr(before, "no model for provider");

    harness_type(h, "!" SHELL_SAY("shell-ok"));
    harness_enter(h);
    ASSERT_EQ(nm_chat_app_shell_running(h->app), 0);

    /* Refused as a chat line (the no-model notice), the line left in the
     * prompt for /model + re-submit. */
    const char *out = harness_read(h);
    ASSERT_EQ(shell_count_substr(out, "no model for provider"), notices + 1);
    ASSERT_STR_EQ(tui_textinput_text(nm_chat_app_textinput(h->app)),
                  "!" SHELL_SAY("shell-ok"));

    nm_config_free(cfg);
}

/* R2, on the real stack: a shell exchange never reaches the wire. Two
 * turns with a shell run between them produce a request BYTE-IDENTICAL
 * to the same two turns without one, and the command's output appears
 * nowhere in it. */
static void test_shell_exchange_never_reaches_the_wire(void)
{
    pin_shell_env();
    /* The control: two ordinary turns, no shell line. */
    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"first answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"second answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");
    harness_submit(h, "one");
    ASSERT_EQ(harness_drive(h, 500), 0);
    harness_submit(h, "two");
    ASSERT_EQ(harness_drive(h, 500), 0);
    char *control = strdup(greq(sc.ts));
    ASSERT_NOT_NULL(control);
    harness_free(h);
    chat_server_stop(&sc);

    /* The same two turns with a shell run in between. */
    struct ServerScript sc2;
    script_init(&sc2, 2);
    sc2.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"first answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    sc2.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"second answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    ASSERT_TRUE(chat_server_start(&sc2) != NULL);

    char base2[64];
    snprintf(base2, sizeof(base2), "http://127.0.0.1:%d/v1", sc2.port);
    AppHarness *h2 = harness_new("ollama:local", "test-model", base2);
    harness_submit(h2, "one");
    ASSERT_EQ(harness_drive(h2, 500), 0);

    harness_type(h2, "!" SHELL_SAY("SENTINEL"));
    harness_enter(h2);
    ASSERT_EQ(shell_drive(h2, 5000), 0);
    ASSERT_NOT_NULL(strstr(harness_read(h2), "SENTINEL"));

    harness_submit(h2, "two");
    ASSERT_EQ(harness_drive(h2, 500), 0);

    /* The request is the same one the control made, byte for byte: the
     * prefix cache and the session see nothing (D9/R2). */
    {
        /* The two runs bind different ephemeral ports, so the Host header
         * differs by construction; the BODY is what the session produced
         * and it must be identical byte for byte. */
        const char *sep_a = strstr(control, "\r\n\r\n");
        const char *sep_b = strstr(greq(sc2.ts), "\r\n\r\n");
        ASSERT_NOT_NULL(sep_a);
        ASSERT_NOT_NULL(sep_b);
        ASSERT_TRUE(strcmp(sep_a + 4, sep_b + 4) == 0);
    }
    ASSERT_TRUE(strstr(greq(sc2.ts), "SENTINEL") == NULL);
    free(control);
}

/* ------------------------------------------------------------------ */
/* The owned transcript record (transcript.h): what the app SAID, in */
/* the order nacre froze it in — the declaration-level assertions the */
/* byte readers cannot express. (Helpers above, beside the harness.)  */
/* ------------------------------------------------------------------ */

/* The whole drain a tool round is: the user's line, the run's speech
 * (the unclosed fence included, coalesced per stream), the separator
 * blank, the plan's declared rows, the panel's TOOL_ROWs, the block's
 * closing blank, the answer's run, the separator. This is the order
 * nacre commits in (post order = freeze order), read from the record
 * instead of replayed from escape bytes. */
static void test_record_orders_a_tool_round(void)
{
    FILE *f = fopen(FIXTURE_PATH, "wb");
    ASSERT_NOT_NULL(f);
    fputs("the quick brown fox\n", f);
    fclose(f);

    struct ServerScript sc;
    script_init(&sc, 2);
    sc.sse[0] =
        "data: {\"choices\":[{\"delta\":{\"content\":"
        "\"Let me check.\\n```json\\n{\\\"description\\\": "
        "\\\"Run a shell command\\\"}\\n\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"call_1\",\"type\":\"function\",\"function\":"
        "{\"name\":\"edit_file\",\"arguments\":\"{\\\"path\\\":\\\"" FIXTURE_PATH
        "\\\",\\\"old_string\\\":\\\"quick brown\\\",\\\"new_string\\\":"
        "\\\"slow red\\\"}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    sc.sse[1] =
        "data: {\"choices\":[{\"delta\":{\"content\":\"edited the file\"}}]}\n\n"
        "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    harness_submit(h, "change quick to slow");
    ASSERT_EQ(harness_drive(h, 500), 0);
    ASSERT_EQ(nm_chat_app_state(h->app), NM_AGENT_DONE);

    NmTranscript *t = rec(h);
    size_t n = nm_transcript_len(t);
    /* SUBMIT, RUN, blank, plan header, 3 argument rows, >=1 result row,
     * blank, RUN, blank — and nothing else. */
    ASSERT_TRUE(n >= 10);

    const NmTrEntry *e = rec_at(t, 0);
    ASSERT_EQ(e->kind, NM_TR_SUBMIT);
    ASSERT_STR_EQ(rec_txt(e), "change quick to slow");

    e = rec_at(t, 1);
    ASSERT_EQ(e->kind, NM_TR_RUN);
    ASSERT_EQ(e->stream, NM_STREAM_ID_CONTENT);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "Let me check."));
    ASSERT_NOT_NULL(strstr(rec_txt(e), "Run a shell command"));

    e = rec_at(t, 2);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text); /* the separator blank */

    e = rec_at(t, 3);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_TOOL);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "edit_file"));

    e = rec_at(t, 4);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_RESULT);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "path: "));
    e = rec_at(t, 5);
    ASSERT_EQ(e->role, NM_SGR_RESULT);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "old_string: quick brown"));
    e = rec_at(t, 6);
    ASSERT_EQ(e->role, NM_SGR_RESULT);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "new_string: slow red"));

    /* The panel: TOOL_ROWs to the blank before the answer, the first
     * carrying the elbow flag, none the failed one. */
    for (size_t i = 7; i + 3 < n; i++) {
        e = rec_at(t, i);
        ASSERT_EQ(e->kind, NM_TR_TOOL_ROW);
        if (i == 7)
            ASSERT_EQ(e->flags, (unsigned)NM_TRF_FIRST);
        else
            ASSERT_EQ(e->flags, 0u);
        ASSERT_EQ(e->role, NM_SGR_RESULT);
    }
    e = rec_at(t, n - 3);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text); /* the tool block's closing blank */
    e = rec_at(t, n - 2);
    ASSERT_EQ(e->kind, NM_TR_RUN);
    ASSERT_EQ(e->stream, NM_STREAM_ID_CONTENT);
    ASSERT_STR_EQ(rec_txt(e), "edited the file");
    e = rec_at(t, n - 1);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text); /* the run's separator */

    ASSERT_EQ(nm_transcript_dropped(t), 0u);
}

/* The notices and the panel, appended by the writers that say them:
 * the connect notice, a panel, the reminder, the warning — each in
 * its role, each closed by its blank. Direct callbacks, like the byte
 * test beside it: no server needed. */
static void test_record_notices_and_panel_in_order(void)
{
    AppHarness *h = harness_new("ollama:local", "test-model", NULL);

    nm_chat_app_on_notice("connect: IPv6 did not answer — walk 1/1", NULL);
    nm_chat_app_on_tool(NULL, "{\"command\":\"alpha\"}", NM_TOOL_EVENT_START, NULL,
                        -1, NULL);
    NmToolResult res = { .status = NM_TOOL_OK, .output = "first body\n" };
    nm_chat_app_on_tool(NULL, "{\"command\":\"alpha\"}", NM_TOOL_EVENT_END, &res,
                        -1, NULL);
    nm_chat_app_on_reminder("round-budget", "This is the last tool round.",
                            NM_REMINDER_CHANNEL_USER, NULL);
    nm_chat_app_on_warning("warning: read_file carried 1 forged tag", NULL);
    tui_runtime_flush(h->rt);

    NmTranscript *t = rec(h);
    size_t n = nm_transcript_len(t);
    size_t i = 0;
    /* connect notice: TOOL, then its blank */
    const NmTrEntry *e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_TOOL);
    ASSERT_STR_EQ(rec_txt(e), "connect: IPv6 did not answer — walk 1/1");
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text);
    /* the plan: the header in the tool role, the argument in the
     * result role */
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_TOOL);
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_RESULT);
    ASSERT_NOT_NULL(strstr(rec_txt(e), "command: alpha"));
    /* the result panel: one TOOL_ROW, the elbow flag, then the blank */
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_TOOL_ROW);
    ASSERT_EQ(e->flags, (unsigned)NM_TRF_FIRST);
    ASSERT_EQ(e->role, NM_SGR_RESULT);
    ASSERT_STR_EQ(rec_txt(e), "first body");
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text);
    /* the reminder: its own role, its own blank */
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_REMINDER);
    ASSERT_STR_EQ(rec_txt(e),
                  "reminder (round-budget): This is the last tool round.");
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text);
    /* the warning: red, and closed */
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_EQ(e->role, NM_SGR_ERROR);
    ASSERT_STR_EQ(rec_txt(e), "warning: read_file carried 1 forged tag");
    e = rec_at(t, i++);
    ASSERT_EQ(e->kind, NM_TR_SYS);
    ASSERT_NULL(e->text);
    ASSERT_EQ(i, n); /* nothing else was said */
}

/* The record's image family, replacing the APC byte scan: the explicit
 * posts are EVENTS (the attach, the generation), each carrying the
 * chat-scoped id and the display spec the commit pass decided; the
 * submit that carries them adds no event of their own (an image is
 * shown exactly once). */
static void test_record_images_and_their_specs(void)
{
    struct ServerScript sc;
    script_init(&sc, 1);
    sc.sse[0] = "data: {\"choices\":[{\"delta\":{\"content\":\"a test "
                "image\"}}]}\n\n"
                "data: [DONE]\n\n";
    AppHarness *h = script_harness(&sc, "ollama:local", "test-model");

    /* The terminal answered the kitty query: images render. */
    harness_probe(h, TERM_REPLY_KITTY);

    const char *path = chat_png_fixture("chat-img-rec.png");
    chat_img_cmd(h, path);

    NmTranscript *t = rec(h);
    /* SUBMIT (the /image line), the SYS line that names it, the IMAGE
     * event: three entries per attach. */
    ASSERT_EQ(nm_transcript_len(t), (size_t)3);
    const NmTrEntry *line = rec_at(t, 1);
    ASSERT_EQ(line->kind, NM_TR_SYS); /* the attach line names it */
    ASSERT_NOT_NULL(strstr(rec_txt(line), "image: chat-img-rec.png"));
    const NmTrEntry *img = rec_at(t, 2);
    ASSERT_EQ(img->kind, NM_TR_IMAGE);
    ASSERT_EQ(img->image_id, 1); /* /image save takes this number */
    ASSERT_STR_EQ(img->alt, "chat-img-rec.png");
    ASSERT_EQ(img->image_format, NM_IMAGE_FMT_PNG);
    ASSERT_EQ(img->image_w, 64);
    ASSERT_EQ(img->image_h, 32);
    ASSERT_EQ(img->image_transport, (int)TUI_IMAGE_KITTY);
    ASSERT_TRUE(img->image_cols > 0 && img->image_rows > 0);
    ASSERT_STR_EQ(img->image_reason, ""); /* rendered, not degraded */
    ASSERT_EQ(img->image_spec_done, 1);

    /* A second attach: its own event, id 2. */
    const char *path2 = chat_png_fixture("chat-img-rec2.png");
    chat_img_cmd(h, path2);
    ASSERT_EQ(nm_transcript_len(t), (size_t)6);
    const NmTrEntry *img2 = rec_at(t, 5);
    ASSERT_EQ(img2->kind, NM_TR_IMAGE);
    ASSERT_EQ(img2->image_id, 2);
    ASSERT_EQ(img2->image_transport, (int)TUI_IMAGE_KITTY);

    /* The submit that carries them re-shows neither: the turn adds its
     * SUBMIT and the answer's RUN, and no third IMAGE event. */
    harness_submit(h, "what is this?");
    ASSERT_EQ(harness_drive(h, 500), 0);
    size_t n = nm_transcript_len(t);
    size_t images = 0;
    for (size_t i = 0; i < n; i++)
        if (rec_at(t, i)->kind == NM_TR_IMAGE)
            images++;
    ASSERT_EQ(images, (size_t)2);
    ASSERT_EQ(rec_at(t, n - 1)->kind, NM_TR_SYS); /* the run's blank */

    /* A dumb terminal never sees the attach's picture: the attach posts
     * NO image event, and the submit that carries the image posts the
     * unit that degrades — its spec says WHY. */
    struct ServerScript sc2;
    script_init(&sc2, 1);
    sc2.sse[0] = "data: {\"choices\":[{\"delta\":{\"content\":\"no pic"
                 "tures here\"}}]}\n\n"
                 "data: [DONE]\n\n";
    AppHarness *h2 = script_harness(&sc2, "ollama:local", "test-model");
    harness_probe(h2, NULL);
    const char *path3 = chat_png_fixture("chat-img-rec3.png");
    chat_img_cmd(h2, path3);
    NmTranscript *t2 = rec(h2);
    size_t n2 = nm_transcript_len(t2);
    size_t images2 = 0;
    for (size_t i = 0; i < n2; i++)
        if (rec_at(t2, i)->kind == NM_TR_IMAGE)
            images2++;
    ASSERT_EQ(images2, (size_t)0); /* nothing posted at the attach */

    harness_submit(h2, "look");
    ASSERT_EQ(harness_drive(h2, 500), 0);
    n2 = nm_transcript_len(t2);
    images2 = 0;
    size_t img_at = 0;
    for (size_t i = 0; i < n2; i++) {
        if (rec_at(t2, i)->kind == NM_TR_IMAGE) {
            images2++;
            img_at = i;
        }
    }
    ASSERT_EQ(images2, (size_t)1); /* echoed once, under the line */
    const NmTrEntry *img3 = rec_at(t2, img_at);
    ASSERT_EQ(img3->image_id, 1);
    ASSERT_EQ(img3->image_transport, -1);
    ASSERT_STR_EQ(img3->image_reason, "no graphics support");
    ASSERT_EQ(img3->image_spec_done, 1);
}

/* The record remembers the shell line and its bytes: the SUBMIT keeps
 * the `!` the user typed, the child's output rides VERBATIM, and the
 * run's block closes with its blank row. The child's bytes are REQUIRED
 * on every platform: pin_shell_env() takes the ambient $SHELL out of the
 * spawn decision, so no route can silently drop them — one such route
 * (a $SHELL-named native exe under wine) is exactly how this test first
 * recorded the zero-take it now guards against. */
static void test_record_shell_line_and_output(void)
{
    pin_shell_env();
    AppHarness *h = harness_new("ollama:local", NULL, NULL);

    harness_type(h, "!" SHELL_SAY("shell-ok"));
    harness_enter(h);
    ASSERT_EQ(shell_drive(h, 5000), 0);

    NmTranscript *t = rec(h);
    size_t n = nm_transcript_len(t);
    /* The app was built with no model: the refusal line the shell test
     * itself relies on may be entry 0 (SYS, ERROR role). Find the
     * SUBMIT. */
    size_t s = 0;
    while (s < n && rec_at(t, s)->kind != NM_TR_SUBMIT)
        s++;
    ASSERT_TRUE(s < n);
    const NmTrEntry *e = rec_at(t, s);
    ASSERT_EQ(e->kind, NM_TR_SUBMIT);
    ASSERT_STR_EQ(rec_txt(e), "!" SHELL_SAY("shell-ok"));
    int saw_shell = 0; /* read by the assert at the end */
    int saw_blank = 0;
    for (size_t i = s + 1; i < n; i++) {
        e = rec_at(t, i);
        if (e->kind == NM_TR_SHELL) {
            /* the child's own bytes, verbatim — the PTY's own CRLF is
             * the terminal's, so the containment is on the word */
            ASSERT_NOT_NULL(strstr(rec_txt(e), "shell-ok"));
            saw_shell = 1;
        } else if (!e->text) {
            saw_blank = 1; /* the block's closing row */
        } else {
            ASSERT_EQ(e->kind, NM_TR_SYS); /* the run's own notes */
        }
    }
    ASSERT_TRUE(saw_blank); /* the block always closes */
    ASSERT_TRUE(saw_shell); /* the child's bytes arrived and were kept */
    ASSERT_EQ(nm_transcript_dropped(t), 0u);
}

/* The pin's tripwire: file scope (a static function, not a nested one). */
TEST_KEEPALIVE_PIN_CHECK();

int main(int argc, char **argv)
{
    (void)argc;
    /* Where THIS binary lives: the worker helper is beside it, and the
     * app tests chdir to scratch before their first tool. */
    test_set_prog_path(argc > 0 ? argv[0] : NULL);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); /* writes to closed sockets: EPIPE, not a signal */
    /* Process-table headroom: every non-job tool call spawns a worker, and a
     * burst of system activity can transiently exhaust the per-user process
     * ceiling — the fork fails, a whole round collapses into its terminal state
     * between two samples, and the test never sees the phase it came for.
     * Raising the soft limit to the hard one (never past it) gives short-lived
     * children room; a no-op when the limits are equal or unlimited. */
    {
        struct rlimit lim;
        if (getrlimit(RLIMIT_NPROC, &lim) == 0 && lim.rlim_cur < lim.rlim_max) {
            lim.rlim_cur = lim.rlim_max;
            (void)setrlimit(RLIMIT_NPROC, &lim);
        }
    }
#endif
    if (test_wsa_init() != 0) {
        fprintf(stderr, "  FAIL: WSAStartup\n");
        return 1;
    }
    /* Worker-backed tools spawn the helper built next to this binary.
     * Absolute: test_set_prog_path resolved the directory above. */
    {
        char wpath[4096];
        if (test_worker_path(wpath, sizeof(wpath)) == 0)
            test_setenv("NEVERMORE_TOOL_WORKER", wpath);
    }
    /* No default-base catalog probes: the model tests assert the
     * static catalog, and a live fetch would block and answer with
     * whatever the service serves today. */
    if (test_pin_offline_catalog() != 0) {
        fprintf(stderr, "  FAIL: offline catalog pin\n");
        return 1;
    }
    /* No context files in the test's cwd: agent construction reads
     * AGENTS.md from the working directory. */
    if (test_chdir_to_scratch() != 0) {
        fprintf(stderr, "  FAIL: scratch cwd\n");
        return 1;
    }
    /* The Agent Skills half of the same pin: the tier must not be the
     * dev box's real ~/.agents/skills, or its menu rides every captured
     * request this file asserts on. */
    {
        char noskills[512];
        snprintf(noskills, sizeof(noskills), "%s/no-skills",
                 test_scratch_dir());
        nm_skills_set_global_dir(noskills);
    }
    /* Pin ~/.authinfo away from the real file: the app resolves each
     * provider's key (env then authinfo) when it builds an agent, so a
     * dev box's real keys would otherwise leak into the canned-server
     * tests. Env keys the tests set still win. */
    nm_authinfo_set_path("/nonexistent/nm-chat-app-authinfo");
    /* Provider names in config files are validated through the registry
     * hook main.c installs (config.c links no registry of its own). */
    nm_config_set_provider_validator(chat_valid_provider);
    /* The provider-scoped value space is the provider's own data; the
     * real dispatcher is what main.c installs, so the knob commands are
     * driven against openrouter's actual vocabulary. */
    nm_config_set_scoped_validator(nm_provider_knob_canon);
    /* No config paths leak in from the real home directory: every
     * config test pins both, and the others never set one. */
    nm_config_set_paths("/nonexistent/nm-chat-app-config",
                        "/nonexistent/nm-chat-app-shadow");
    /* The pin's tripwire needs the pin DONE before the first test,
     * but this binary's process store is app-owned (cfg_for) or
     * scratch-owned (scratch_store_begin) — both pin at creation. So
     * main only proves the helper path: create, pin, free, never
     * installed (an uninstalled store would be orphaned the moment
     * the first harness replaced it). */
    NmConfig *pin_store = nm_config_new();
    if (!pin_store) {
        fprintf(stderr, "  FAIL: config store alloc\n");
        return 1;
    }
    test_net_pin_keepalive_off(pin_store);
    nm_config_free(pin_store);
    printf("test_chat_app:\n");
    RUN_TEST(test_keepalive_pin_is_set);
    RUN_TEST(test_offline_catalog_is_pinned);
    RUN_TEST(test_submit_echoes_and_prints_answer);
    RUN_TEST(test_separator_blank_line_after_answer);
    RUN_TEST(test_separator_collapses_trailing_blank_lines);
    RUN_TEST(test_blank_line_inside_a_run_renders);
    RUN_TEST(test_separator_between_reasoning_and_answer);
    RUN_TEST(test_delta_line_continuation_is_preserved);
    RUN_TEST(test_busy_frame_with_empty_tail_has_no_phantom_row);
    RUN_TEST(test_dot_pulses_on_a_truecolor_terminal);
    RUN_TEST(test_submit_paints_the_handoff_frame);
    RUN_TEST(test_dot_blinks_and_holds_its_column_on_16_colors);
    RUN_TEST(test_spinner_clears_when_round_completes);
    RUN_TEST(test_spinner_glyphs_are_one_cell);
    RUN_TEST(test_streaming_frame_shows_tail_and_spinner);
    RUN_TEST(test_output_marker_is_one_cell_under_every_model);
    RUN_TEST(test_context_gauge);
    RUN_TEST(test_multiline_input_continuation_aligns_under_prompt);
    RUN_TEST(test_long_prompt_soft_wraps_at_the_terminal_width);
    RUN_TEST(test_tall_paste_is_capped_to_the_screen);
    RUN_TEST(test_kbd_auto_follows_the_terminal);
    RUN_TEST(test_shift_enter_is_a_newline_under_the_full_tier);
    RUN_TEST(test_kbd_mode_overrides_the_probe);
    RUN_TEST(test_config_reports_the_kbd_tier);
    RUN_TEST(test_status_row_carries_the_effort);
    RUN_TEST(test_effort_command_sets_and_lists);
    RUN_TEST(test_effort_command_refused_without_levels);
    RUN_TEST(test_config_shows_and_sets_the_effort);
    RUN_TEST(test_paste_lands_as_text_with_newlines);
    RUN_TEST(test_output_marker_role_spellings);
    RUN_TEST(test_status_row_paints_no_background);
    RUN_TEST(test_status_row_identity_follows_model);
    RUN_TEST(test_status_row_identity_follows_provider);
    RUN_TEST(test_status_row_identity_no_model);
    RUN_TEST(test_status_row_identity_elides_on_narrow_terminal);
    RUN_TEST(test_status_row_identity_dropped_when_short);
    RUN_TEST(test_status_row_credit_ladders);
    RUN_TEST(test_status_row_credit_cells_shrink_in_rank_order);
    RUN_TEST(test_status_row_credit_nacre_shrink_order);
    RUN_TEST(test_credits_command_output);
    RUN_TEST(test_credits_status_refreshes_after_ttl);
    RUN_TEST(test_status_row_cursor_lands_on_the_input_row);
    RUN_TEST(test_busy_input_gathers_type_ahead);
    RUN_TEST(test_quit_command_quits);
    RUN_TEST(test_config_runtime_change_writes_shadow);
    RUN_TEST(test_config_reasoning_echo_turn_alias_persists_canon);
    RUN_TEST(test_config_reasoning_echo_freezes_for_the_chat);
    RUN_TEST(test_config_signature_echo_row_and_freeze);
    RUN_TEST(test_config_env_pin_is_reported);
    RUN_TEST(test_config_command_reports_and_resets);
    RUN_TEST(test_config_shows_the_pinned_model);
    RUN_TEST(test_config_rows_separate_unset_from_a_default);
    RUN_TEST(test_config_reports_the_color_tier);
    RUN_TEST(test_config_shows_the_store_value_for_the_reasoning_echo);
    RUN_TEST(test_config_set_and_runtime_layer);
    RUN_TEST(test_model_memory_is_per_provider);
    RUN_TEST(test_send_without_model_is_refused);
    RUN_TEST(test_missing_key_preflight_warns);
    RUN_TEST(test_model_popup_does_not_block_on_a_wire_catalog);
    RUN_TEST(test_model_popup_landing_is_one_dispatch_and_one_paint);
    RUN_TEST(test_model_exact_id_never_fetches_on_the_ui_thread);
    RUN_TEST(test_config_lists_scoped_model_keys);
    RUN_TEST(test_config_card);
    RUN_TEST(test_config_absent_is_no_persistence);
    RUN_TEST(test_connect_knobs_via_config_command);
    RUN_TEST(test_connect_knobs_from_config_reach_transport);
    RUN_TEST(test_family_skip_notice_prints_once);
    RUN_TEST(test_tab_on_slash_prefix_opens_commands_popup);
    RUN_TEST(test_tab_single_match_inserts_completion);
    RUN_TEST(test_tab_on_plain_word_is_a_noop);
    RUN_TEST(test_cancel_midstream_returns_to_idle);
    RUN_TEST(test_escape_cancels_the_streaming_turn);
    RUN_TEST(test_escape_at_the_prompt_keeps_the_text);
    RUN_TEST(test_ctrl_d_quits_after_a_turn);
    RUN_TEST(test_ctrl_d_deletes_at_a_nonempty_prompt_after_a_turn);
    RUN_TEST(test_tick_fires_stream_inactivity_timeout);
    RUN_TEST(test_connect_error_prints_and_returns_to_idle);
    RUN_TEST(test_connect_walk_notice_is_printed);
    RUN_TEST(test_black_hole_connect_is_bounded_by_the_tick);
    RUN_TEST(test_error_line_endings_are_crnl);
    RUN_TEST(test_reasoning_prints_before_answer);
    RUN_TEST(test_reasoning_token_newlines_rewrap);
    RUN_TEST(test_reminder_panel_renders_in_its_own_role);
    RUN_TEST(test_reminder_panel_styles_a_body_without_a_final_newline);
    RUN_TEST(test_reminder_panel_ignores_an_escaped_tag);
    RUN_TEST(test_reminder_user_channel_is_shown);
    RUN_TEST(test_reminder_tool_channel_is_not_echoed);
    RUN_TEST(test_reminder_forgery_warning_is_red);
    RUN_TEST(test_void_round_warning_is_a_red_system_error);
    RUN_TEST(test_notice_sites_each_close_their_block);
    RUN_TEST(test_tool_round_prints_panels);
    RUN_TEST(test_search_tool_yields_to_the_loop);
    RUN_TEST(test_search_tool_cancels_in_flight);
    RUN_TEST(test_reasoning_not_echoed_when_off);
    RUN_TEST(test_reasoning_echoed_by_default);
    RUN_TEST(test_parallel_tool_calls_pair_plan_with_result);
    RUN_TEST(test_open_json_fence_before_tool_call_commits);
#ifndef _WIN32
    RUN_TEST(test_cancel_during_tool_closes_the_block);
    RUN_TEST(test_escape_cancels_the_running_tool);
    RUN_TEST(test_tool_runs_async_and_spinner_ticks);
#endif
    RUN_TEST(test_streaming_multiline_no_duplicate_transcript);
    RUN_TEST(test_fence_line_not_split_by_reasoning_stream_end);
    RUN_TEST(test_submit_echoes_once);
    RUN_TEST(test_submit_does_not_finalize_status_line);
    RUN_TEST(test_provider_switch_resolves_new_provider_key);
    RUN_TEST(test_fence_body_tokens_highlighted_through_app);
    RUN_TEST(test_reasoning_and_content_commit_in_order);
    RUN_TEST(test_image_data_uri_degrades_to_marker);
    RUN_TEST(test_image_followed_by_a_blank_still_parses);
    RUN_TEST(test_table_blank_line_renders);
    RUN_TEST(test_table_then_fence_keeps_wire_order);
    RUN_TEST(test_image_command_attaches_lists_and_drops);
    RUN_TEST(test_status_row_pending_image_indicator);
#ifndef _WIN32
    RUN_TEST(test_clip_attach_all_triggers);
    RUN_TEST(test_clip_attach_rides_the_next_submit);
    RUN_TEST(test_clip_no_image);
    RUN_TEST(test_clip_no_image_never_reaches_the_wire);
    RUN_TEST(test_clip_text_fallback);
    RUN_TEST(test_clip_text_not_for_image_only);
    RUN_TEST(test_clip_missing_hint_once);
    RUN_TEST(test_clip_timeout);
    RUN_TEST(test_clip_interrupt_ladder_and_already_running);
    RUN_TEST(test_clip_bad_outputs);
    RUN_TEST(test_clip_busy_attach);
    RUN_TEST(test_clip_stale_result_is_dropped);
    RUN_TEST(test_clip_off_disables_every_trigger);
#endif
    RUN_TEST(test_clip_term_view_declaration);
    RUN_TEST(test_clip_term_types_requests_one_type);
    RUN_TEST(test_clip_term_image_attaches);
    RUN_TEST(test_clip_term_uri_list_mentions_and_undo);
    RUN_TEST(test_clip_term_text_lands_in_the_prompt);
    RUN_TEST(test_clip_term_error_is_notice_only);
    RUN_TEST(test_clip_term_busy_delivery_is_a_notice);
    RUN_TEST(test_clip_term_stale_result_dropped);
    RUN_TEST(test_clip_term_escape_cancels_wait);
    RUN_TEST(test_clip_term_timeout);
    RUN_TEST(test_image_command_refusals);
    RUN_TEST(test_image_subcommands_are_whole_words);
    RUN_TEST(test_img_submit_sends_parts_and_echoes);
    RUN_TEST(test_img_attach_shows_the_image_when_supported);
    RUN_TEST(test_recv_image_renders_through_image_block);
    RUN_TEST(test_recv_image_marker_on_dumb_terminal);
    RUN_TEST(test_image_save_writes_the_received_image);
    RUN_TEST(test_image_save_without_images);
    RUN_TEST(test_session_inspects_and_saves);
    RUN_TEST(test_session_load_replaces_the_chat);
    RUN_TEST(test_session_load_waits_for_the_turn);
    RUN_TEST(test_session_load_refuses_garbage);
    RUN_TEST(test_new_starts_a_fresh_chat);
    RUN_TEST(test_new_drops_pending_attachments);
    RUN_TEST(test_new_takes_no_arguments);
    RUN_TEST(test_new_waits_for_the_turn);
    RUN_TEST(test_session_commands_without_a_turn);
    RUN_TEST(test_transcript_command_saves_markdown);
    RUN_TEST(test_model_picker_table);
    RUN_TEST(test_model_picker_sees_past_the_old_row_cap);
    RUN_TEST(test_recv_image_after_text_opens_its_own_block);
    RUN_TEST(test_tool_read_file_image);
    RUN_TEST(test_img_text_only_model_warns);
    RUN_TEST(test_img_pending_dropped_on_provider_switch);
    RUN_TEST(test_job_cap_fits_the_fd_budget);
    RUN_TEST(test_skills_reports_none_found);
    RUN_TEST(test_skills_lists_found_skills);
    RUN_TEST(test_load_skill_round_shows_the_body);
    RUN_TEST(test_mention_table);
    RUN_TEST(test_mention_submit_sends_a_note);
    RUN_TEST(test_drop_chat_mentions);
    RUN_TEST(test_drop_boundary_and_undo);
    RUN_TEST(test_drop_command_line_takes_one_path);
    RUN_TEST(test_drop_shell_mode_pastes_verbatim);
    RUN_TEST(test_drop_non_drops_are_byte_identical);
    RUN_TEST(test_drop_submit_matches_a_typed_mention);
    RUN_TEST(test_drop_while_busy_edits_only_the_prompt);
    RUN_TEST(test_drop_image_hint);
    RUN_TEST(test_shell_line_runs_with_no_model);
    RUN_TEST(test_shell_line_waits_for_a_running_turn);
    RUN_TEST(test_shell_escape_stops_the_command);
    RUN_TEST(test_shell_mode_off_makes_bang_a_chat_line);
    RUN_TEST(test_shell_exchange_never_reaches_the_wire);
    RUN_TEST(test_record_orders_a_tool_round);
    RUN_TEST(test_record_notices_and_panel_in_order);
    RUN_TEST(test_record_images_and_their_specs);
    RUN_TEST(test_record_shell_line_and_output);
#ifdef _WIN32
    RUN_TEST(test_windows_job_source_kind);
#else
    RUN_TEST(test_interest_lists_every_job);
    RUN_TEST(test_app_teardown_kills_jobs);
    RUN_TEST(test_external_ready_drains_background_job);
    RUN_TEST(test_interest_dedupes_active_exec_job);
    RUN_TEST(test_ps_lists_and_kill_removes);
    RUN_TEST(test_kill_rejects_bad_ids);
    RUN_TEST(test_ps_command_column_elides_safely);
    RUN_TEST(test_exec_command_spinner_tier);
#endif
    RUN_TEST(test_catalog_fetch_deadline_does_not_bound_the_connect);
    RUN_TEST(test_catalog_fetch_budget_is_idle_not_total);
    RUN_TEST(test_tool_runs_while_a_catalog_fetch_is_in_flight);
    /* LAST on purpose: this one commits a live catalog, and the
     * provider catalogs are process-global — every test after it would
     * read the canned catalog instead of the static fallback it pins. */
    RUN_TEST(test_startup_warm_fills_the_gauge_without_a_popup);
    RUN_TEST(test_knob_commands_print_and_persist);
    RUN_TEST(test_preset_writes_both_keys);
    RUN_TEST(test_knob_commands_refuse_a_provider_without_knobs);
    RUN_TEST(test_served_notice_prints_and_the_key_gates_it);
    RUN_TEST(test_context_states_the_active_knobs);
    /* LAST on purpose, and AFTER the catalog-warm test's own "last":
     * these lift the suite's NM_NO_UNBIDDEN_FETCH pin (the idle balance
     * refresh is unbidden traffic, gated like the startup warm), and
     * the pin is process state — nothing after them may read the
     * lifted value. The pin's own tripwire ran first, so the lift is
     * loud, not silent. */
    RUN_TEST(test_credits_idle_refresh_updates_the_bar_while_idle);
#ifndef _WIN32
    RUN_TEST(test_credits_refresh_starts_mid_turn);
#endif
    RUN_TEST(test_credits_idle_refresh_backs_off_a_failed_fetch);
    TEST_SUMMARY();
}
