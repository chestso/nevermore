/* chat_app.c - inline chat TUI component (modeled on ditty/cli/repl_app.c)
 *
 * The Elm component: a multiline textinput collects the prompt, agent
 * callbacks print the transcript, and the input's status line carries
 * the spinner + context gauge while the agent works. Inline mode in
 * the primary buffer — no alt screen, no mouse; the terminal keeps
 * the output history.
 *
 * Transcript protocol (nacre's streaming IR):
 *
 *   The component owns a TuiTranscript with two named streams —
 *   "content" (assistant answer) and "reasoning" (CoT) — plus nacre's
 *   system stream (-1) for every non-agent writer: tool panels,
 *   command replies, error bodies. All output goes through stream
 *   messages; the transcript stages units and the runtime's commit
 *   pass (at the top of tui_runtime_flush) writes every unit
 *   finalized within one event drain as ONE atomic
 *   transcript_write. This file never prints to the terminal itself
 *   and never touches cursor/framing bytes — nacre is the only caller
 *   of the seam.
 *
 *   nevermore also owns the RECORD of all of it (transcript.h): one
 *   ordered, declarative log of everything this app says and shows,
 *   fed by the funnels below at the moment they post (the append
 *   rule — post order is nacre's freeze order, so the record's order
 *   is the screen's). nacre's transcript paints; the record remembers.
 *   It never rides the wire.
 *
 *   nevermore supplies the grammar: src/markdown.c classifies each
 *   line (fence / table / heading / list / quote) and
 *   src/markdown_render.c draws the committed rows. The terminal
 *   receives only bytes whose rendering can no longer change; the
 *   live region (drawn by view()) holds the provisional tail.
 *
 *   Submitting: tui_msg_transcript_submit finalizes LIVE blocks and a
 *   flush commits them; tui_runtime_finish_inline is the ONE echo of
 *   the user's line (ditty's pattern).
 *
 * Callbacks: the agent fires on_delta/on_tool/on_state from inside
 * nm_agent_step; the step pump (nm_chat_app_step) is what the
 * runtime's external-fd callback invokes, and it flushes once so the
 * whole step's units commit together.
 *
 * One chat app per process: the agent delivers its callbacks with the
 * agent's userdata, and the tools get their own NmToolCtx — so the app
 * reaches itself through a singleton (s_app, the ditty g_app pattern)
 * instead of threading a pointer through the tools' path resolution.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nacre/ansi_sequences.h>
#include <nacre/components/list_popup.h>
#include <nacre/components/statusline.h>
#include <nacre/dynamic_buffer.h>
#include <nacre/stream.h>
#include <nacre/unicode.h>

#include "chat_app.h"
#include "conf.h"
#include "history.h"
#include "reminder.h"
#include "colors.h"
#include "columns.h"
#include "markdown.h"
#include "markdown_render.h"
#include "clip_term.h"
#include "clip_ui.h"
#include "drop.h"
#include "image.h"
#include "mention_source.h"
#include "mention_ui.h"
#include "shell_ui.h"
#include "size.h"
#include "source.h"
#include "sysout.h"
#include "transcript.h"
#include "transcript_md.h" /* the markdown serializer (/transcript save) */
#include "proc.h"
#include "spinner.h"
#include "credit.h"
#include "clock.h"
#include "provider_internal.h" /* nm_unbidden_fetch_enabled (the warm's gate) */

#define NM_CHAT_APP_TYPE_ID (TUI_COMPONENT_TYPE_BASE + 21)

/* Stream ids live in markdown_render.h: they are the renderer pair's
 * vocabulary now (the renderer reads blk->stream to decide the reasoning
 * dim), and this file consumes them from there. nacre dispatches
 * positionally; -1 is nacre's system stream. NM_STREAM_* stays a wire
 * concept. */

/* Output colors are semantic roles (src/colors.h, the Dracula palette):
 * NM_SGR_TOOL is the Comment accent for the panel/separator,
 * NM_SGR_RESULT the Foreground tool result line, NM_SGR_ERROR the Red
 * error body — and every one of them is resolved through nm_sgr() for
 * the terminal's color TIER, so a 16-color terminal is handed the
 * spec's palette slot instead of a 24-bit sequence it cannot show. */

/* The reasoning stream's live-region attr, declared once and borrowed
 * by the transcript spec (chat_app.c is its owner for the app's
 * lifetime). Constructors return by value and cannot be borrowed. */
static const TuiAttr NM_DIM = { .dim = 1 };

#define PROMPT "❯ "
/* Continuation marker for a multi-row input: spaces of the prompt's width,
 * so a wrapped or Shift+Enter'd row's text aligns exactly under the first
 * row's text (nacre space-pads to the same column when no marker is set;
 * this makes it explicit). The input's status line is its own row above,
 * so nothing about the chrome can move this column. */
#define CONTINUATION_PROMPT "  "

/* One system-stream line: the cap is the carrier's (sysout.h), so the
 * local buffers that hold a whole value (the /config reply, the notice
 * text) can never be smaller than what a writer will actually emit. */
#define SYS_LINE_BUF NM_SYSOUT_LINE_MAX

/* The terminal's color tier (defined with the rest of the tier plumbing
 * below, next to the spinner's use of it). sys_role needs it, and
 * sys_role sits with the other stream writers — before the tier helper
 * — so the declaration comes first. */
static NmColorDepth color_depth(const NmChatApp *app);

/* Popup flavors. */
typedef enum
{
    POPUP_NONE,
    POPUP_MODELS,    /* /model: Enter composes the command */
    POPUP_PROVIDERS, /* /provider: Enter composes the command */
    POPUP_COMMANDS,  /* Tab on a "/..." word: insert the completion */
    POPUP_MENTION    /* the prompt's `@path` picker (mention_ui.h) */
} PopupKind;

/* Capability query bits for the model picker (`/model cap:vision`,
 * `/model cap:image`, `/model cap:tools`): a catalog-side filter, distinct
 * from the popup's text filter over ids. */
#define NM_CAP_VISION 1u
#define NM_CAP_IMAGE  2u
#define NM_CAP_TOOLS  4u

/* The model picker's catalog filter: ONE parsed `/model` argument.
 * Grammar v2 — free text plus typed tokens, so a query can combine
 * ("/model gpt tag:vision ctx:>128k"):
 *
 *   <text>      id substring (the popup's own text filter)
 *   cap:NAME    a capability CLAIM: cap:vision / cap:image / cap:tools
 *   tag:NAME    the entry carries the tag (NmEntry.tags)
 *   ctx:<op>N   context window: >N >=N <N <=N =N (k/M suffix ok)
 *
 * `model_query_parse` is the one scanner; a malformed token is a
 * refusal (a named error), never a silent id query. A v1 argument
 * (bare text) parses to the same filter it always did. The capability
 * claim used to be spelled `@vision`; `@` is the prompt's file-mention
 * sigil now, so the claim moved into the same `key:value` family as
 * `tag:` and `ctx:` — and the old spelling is refused with the fix. */
typedef struct
{
    char text[128]; /* id substring, "" = none */
    unsigned cap;   /* NM_CAP_* bits */
    char tag[64];   /* the entry must carry this tag, "" = none */
    long ctx_min;   /* inclusive lower bound, 0 = none */
    long ctx_max;   /* inclusive upper bound, 0 = none */
} ModelQuery;

struct NmChatApp
{
    TuiModel base;
    TuiTextInput *input;
    TuiListPopup *popup;
    PopupKind popup_kind;

    /* The prompt's `@path` picker (mention_ui.h): derived state, the
     * popup it borrows, one bit of Esc memory. It knows nacre and the
     * filesystem; this file gives it the workdir seam, the config
     * switch and the popup-kind latch, and nothing else. */
    NmMentionUi *mention;

    /* The prompt's `!` shell mode (shell_ui.h): the armed bit, the run
     * state machine and the interrupt ladder. It knows nacre and proc;
     * this file gives it the post, the echo, the shell request and the
     * clock, and nothing that reaches the session (D9/R2). */
    NmShellUi *shell;

    /* The clipboard fetch (clip_ui.h): one hidden job, its temp file and
     * the result notices. The app gives it the workdir, the resolved
     * clipboard_image_cmd, the note sink and the attach/paste callbacks;
     * it is not part of app_busy (D6). */
    NmClipUi *clip;

    /* The terminal clipboard paste-event machine (clip_term.h) and the
     * one request it asks update() to turn into a command. */
    NmClipTerm *cterm;
    struct
    {
        char *mime;
        char *pw;
        int primary;
        int set;
    } cterm_req;

    /* The status row (spinner glyph + context gauge + separator rule +
     * the right-aligned identity block): nacre's statusline component,
     * DECLARED here (compose_status) and laid out by nacre against the
     * terminal width. It used to be a field of the text input. */
    TuiStatusLine *status;

    int term_w;
    int term_h;

    const NmProvider *provider; /* registry-owned */
    char *model;
    char *base_url; /* our copy; (re)applied to built agents */
    char *api_key;  /* explicit key override; NULL = resolve per provider */
    /* The bounded connect walk's observation, for the one-shot skip
     * notice only: the last NM_FAMILY_* latch the app has reported, so
     * the line prints once per family. The latch itself lives in the
     * config store (skip_families); this is UI dedup state, NOT a copy
     * of any config value. The tool-round cap, the reasoning echo, the
     * stream-inactivity timeout and both connect-knob settings are
     * config values the machinery resolves from the store at the point
     * of use — the app mirrors none of them. */
    int skipped_families;

    /* The resolved config (conf.h), borrowed; NULL = no
     * persistence. The app owns it as the process's config store (it
     * installs it via nm_config_set_store), and every setting is read
     * through it — the machinery included. */
    NmConfig *cfg;

    NmToolset *tools;
    NmAgent *agent;
    NmSpinner *spinner;
    NmSpinnerFrame spinner_frame; /* the last ticked frame, by value */
    int tool_running;             /* a tool call is in flight (START seen) */
    /* Reused across tool results: the styled multi-line result body
     * (one system message, memory-reuse principle). */
    DynamicBuffer *tool_body;

    /* The system-stream carrier (sysout.h): this app's sink posts one
     * finalized RAW unit per line to nacre's system stream, and closes
     * the agent's live runs before a notice lands among them. Wired at
     * construction; the sys_line/sys_text/sys_blank wrappers below are
     * its thin front. */
    NmSysOut sysout;

    TuiRuntime *rt; /* weak; set via nm_chat_app_set_runtime */

    /* nacre's streaming transcript (owned; created here, attached to
     * the runtime in set_runtime). All transcript output flows through
     * it: content/reasoning via stream deltas, everything else via the
     * system stream. */
    TuiTranscript *transcript;

    /* nevermore's OWN transcript record (transcript.h): the ordered,
     * declarative recording of everything this app says and shows,
     * fed at the funnels below (the append rule lives in the module's
     * header). nacre's transcript above is the streaming IR that
     * paints the terminal; this one remembers, so the record and the
     * screen share one owner and one order. Never rides the wire: a
     * local-only event (a slash reply, a notice, `!` output) writes
     * this and never the session. */
    NmTranscript *record;

    NmMarkdown markdown[NM_STREAM_COUNT];
    const TuiClassifier *classifiers[NM_STREAM_COUNT];
    TuiStreamSpec streams[NM_STREAM_COUNT];
    /* Renderer-side per-stream state (the fence token highlighter's
     * cross-line state), reached by the renderer pair through
     * TuiTranscriptConfig.user_data. */
    NmMarkdownRenderState render_state;

    /* Phase state: 1 while the reasoning stream has received deltas in
     * this turn and has not been finalized. The explicit flag is the
     * liveness signal a raw-buffer length cannot be: nacre's trim keeps
     * the last completed line (prev is part of the watermark), so
     * raw_len stays non-zero for the REST of the turn. A guard keyed
     * on it fired on every content delta, and stream_end on any stream
     * runs transcript_close_row — which ends the shared staging row
     * and breaks a byte-emitted fence body at every delta
     * (the 2026-09-16 per-token line-break report). */
    int reasoning_open;

    /* Per-stream trailing-newline hold-back (see stream_text): the
     * streamed text is normalized so it never ends in newline bytes. A
     * trailing run is held here and only forwarded once non-newline
     * content follows; at stream end it is discarded and replaced by
     * the one blank-line separator (sys_blank). Allocations are reused
     * across deltas (hold_len resets, hold_cap stays). */
    char *hold[NM_STREAM_COUNT];
    size_t hold_len[NM_STREAM_COUNT];
    size_t hold_cap[NM_STREAM_COUNT];

    /* 1 while agent text has been forwarded since the last separator:
     * the blank line is owed. Cleared when the separator is emitted, so
     * repeated stream ends in one turn cannot stack blank lines. */
    int pending_sep;

    /* 1 for the ONE frame submit finalizes. The status line is live
     * chrome (spinner/gauge/rule), not history, so it is dropped before
     * the frame finish_inline persists — otherwise the chrome row lands
     * in the transcript above the echoed prompt. Held across the flush
     * whose view would otherwise re-install the line. */
    int submitting;

    /* The color tier the chrome's colors were last applied under
     * (apply_chrome_colors). The prompt and popup styles are set at
     * construction — before the runtime, and so before the truecolor
     * probe can answer — so the view re-applies them the first time the
     * answer CHANGES. The guard matters: nacre's setters relayout, and
     * re-applying every frame would be per-frame churn. */
    NmColorDepth applied_depth;

    /* The environment's truecolor answer, captured ONCE at
     * construction. It is a STARTUP fact, like the width model nacre
     * resolves and pins for the same reason: the probe's own copy of it
     * is applied at the first flush, so the frames before that (and the
     * banner) would otherwise read a zeroed profile as 16-color. Read
     * once, never again — a later getenv would see whatever the process
     * environment has become, which is not the session's terminal. */
    NmColorDepth color_hint;

    /* Pending image attachments: ids into the agent's
     * session image store, consumed by the next submit. Turn-scoped,
     * NOT model-scoped: /model keeps them. A /provider switch rebuilds
     * the agent — and the session, images included — so it drops them
     * and says so (an id into a dead store is worse than a lost
     * attachment). Grown geometrically, reused across turns. The
     * parallel pending_displayed[] records whether the attach already
     * DISPLAYED each one in the transcript (the terminal could render
     * it), so an image is shown exactly once — at the attach, or (the
     * degraded case) as the marker under the message that carried it.
     * Two arrays, one growth step: the ids stay contiguous, which is
     * what makes the submit hand-off to nm_agent_start a plain pass. */
    size_t *pending_images;
    unsigned char *pending_displayed;
    size_t n_pending;
    size_t pending_cap;

    /* Received images (IMAGEGEN) are identified by their session-store
     * index + 1 — a CHAT-scoped number, printed as the block's caption
     * ("image #3") and taken by /image save. It needs no counter here:
     * the store is append-only for the chat's life and is wiped with the
     * transcript on a provider switch, so the id a caption shows is the
     * id /image save resolves. This flag is the one-time /image save
     * discoverability hint (the first image a chat receives names the
     * command once, and never again). */
    int image_hint_shown;

    /* The model-catalog fetch in flight. A catalog SOURCE
     * (src/source.h) owns the fetch: its begin/step/fd drive the
     * provider's async seam. TWO things want one, and they are the
     * same fetch: the /model popup (which opens when it lands, with
     * the remembered ModelQuery filter) and the BACKGROUND WARM
     * (nm_chat_app_warm_catalog — it exists to fill the provider's
     * cache, so it lands silently and shows nothing). catalog_popup
     * says which of the two is owed at the terminal step; a warm the
     * user interrupted with /model is upgraded in place, because a
     * second fetch cannot stack (models_begin refuses) and would
     * answer from the still-cold cache. */
    NmListSource *catalog_src;
    ModelQuery catalog_query;
    int catalog_popup;

    /* The idle balance refresh's own backoff: the monotonic instant
     * its next background attempt may be made (0 = none armed). The
     * purse's TTL deadline and the store's rate latch live in the
     * credits store; this one is the app's because a FAILED attempt
     * arms no store state of its own — and without it a provider that
     * declares no rate floor (openrouter) would leave the
     * refresh due every tick, a 0 ms cadence the loop spins on. One
     * attempt per TTL window, started or refused. Reset on a /provider
     * switch: the new provider's store owes nothing to the old one's
     * failed attempt. */
    double credits_retry_at;
};

/* The singleton (see file header). */
static NmChatApp *s_app;

/* nacre component slots (defined below). */
static TuiInitResult chat_app_init(void *config);
static TuiUpdateResult chat_app_update(TuiModel *model, TuiMsg msg);
static TuiView chat_app_view(const TuiModel *model, DynamicBuffer *out);
static void chat_app_free(TuiModel *model);

/* Image helpers defined in the images section below; on_tool (which
 * precedes them) needs the one render pipeline for a tool-captured
 * image. */
static int terminal_renders(const NmChatApp *app, const NmImage *img);
static void post_image_block(NmChatApp *app, const NmImage *img,
                             long chat_id);
static void post_image_line(NmChatApp *app, long chat_id, const NmImage *img,
                            const char *alt, const char *data_url,
                            size_t url_len);
static void show_received_image(NmChatApp *app, const NmImage *img, size_t id);
static int model_vision(const NmChatApp *app, const NmProvider *p);
/* The model-catalog fetch (defined with the popup below): the event
 * loop's fd-ready and tick drive it. */
static void catalog_step(NmChatApp *app);
static void credits_step(NmChatApp *app);
static void compose_status(NmChatApp *app);
static const char *endpoint_key(const NmChatApp *app, const NmProvider *p);
static void show_models_popup(NmChatApp *app, NmListSource *s,
                              const ModelQuery *q);

/* The submit sequence and the busy predicate: the shell mode's host
 * (shell_ui.h) needs both, and both are defined further down with the
 * submit path and the agent's state ladder. */
static void echo_and_clear(NmChatApp *app, const char *text);
static int app_busy(const NmChatApp *app);
/* The bracketed-paste entry: the runtime's paste message, or a plain
 * buffer from the clipboard text fallback. Defined with the paste
 * classifier below; the clip host's text callback calls it. */
static void paste_text(NmChatApp *app, const char *text, size_t len,
                       TuiMsg *orig);
static void clip_trigger(NmChatApp *app, NmClipMode mode);

/* ---------------------------------------------------------------- */
/* Transcript writers (nacre's streaming IR owns the committed rows;
 * the record — transcript.h — owns what they SAY)                 */
/* ---------------------------------------------------------------- */

/* Build a message, send it to the runtime (which dispatches it to
 * this app's update, where the transcript component handles stream
 * messages), and free it. A local TuiMsg built by hand must be freed
 * by the caller; the posted path frees its own payload after dispatch
 * (msg.h ownership contract). No flush here: the loop paints the batch
 * it dispatched, so all units finalized within one dispatch coalesce
 * into one transcript_write. */
static void send_msg(NmChatApp *app, TuiMsg msg)
{
    if (!app || !app->rt)
        return;
    tui_runtime_send(app->rt, msg);
    tui_msg_free(&msg);
}

/* The transcript carrier (the app's NmSysOut sink). One finalized line
 * is ONE RAW unit, CRLF framed INSIDE the payload because nacre's raw
 * mode wants the terminator in the bytes (it normalizes LF->CRLF and
 * drops framing bytes itself, so this is where the old pend_str
 * invariant now lives). The message copies the payload, so a stack
 * buffer is safe to post; the one memcpy is the price of sharing the
 * composition policy with ask mode's stderr, and it is per LINE —
 * streamed deltas never come through here (they go via stream_text).
 *
 * A payload too long for that buffer is not a line, it is a BODY
 * (sys_text: /help, an error's text — kilobytes). Framing a copy of it
 * would CLIP the help screen to the line cap, so the body rides as it
 * came (nacre normalizes LF->CRLF inside it) and only its terminator is
 * framed, as its own message — which is exactly the two posts the
 * pre-sink sys_text made. */
static void stream_end_all(NmChatApp *app); /* defined with the streams */

static void sysout_transcript_emit(void *userdata, const char *bytes,
                                   size_t len)
{
    NmChatApp *app = userdata;
    /* MAX payload bytes + CRLF + NUL: the bound below matches the
     * buffer, so the framing writes can never touch a byte they do not
     * own (UBSan reads the arithmetic even when no caller emits that
     * much). */
    char buf[NM_SYSOUT_LINE_MAX + 3];
    if (len <= sizeof(buf) - 3) {
        if (len)
            memcpy(buf, bytes, len);
        buf[len] = '\r';
        buf[len + 1] = '\n';
        buf[len + 2] = '\0';
        send_msg(app, tui_msg_stream_text(-1, buf, len + 2, TUI_STREAM_LINES));
        return;
    }
    send_msg(app, tui_msg_stream_text(-1, bytes, len, TUI_STREAM_LINES));
    send_msg(app, tui_msg_stream_text(-1, "\r\n", 2, TUI_STREAM_LINES));
}

/* A notice must not post into a live region (it would land in the middle
 * of the answer it annotates), so the carrier's "close the run" is the
 * app's own stream-end. */
static void sysout_transcript_close(void *userdata)
{
    stream_end_all((NmChatApp *)userdata);
}

/* The ONE declaration point for every system-stream line: record what
 * the app is about to say as (role, text), then post the composed
 * bytes. `role` is an NmSgrRole or -1 for a plain line (no SGR asked,
 * none emitted — byte-identical to the pre-record path). Composition
 * happens HERE, above the carrier, which is why the record can hold
 * the declaration instead of the composed bytes: sysout stays the
 * decoration-free carrier it is designed to be. */
static void sys_decl(NmChatApp *app, int role, const char *body)
{
    if (!app || !body || !*body)
        return; /* a half-line is not a line (sysout's empty rule) */
    nm_transcript_sys(app->record, role, body, strlen(body));
    if (role < 0) {
        nm_sysout_str(&app->sysout, body, strlen(body));
        return;
    }
    /* The role's SGR, the text, the reset — one composed line, capped
     * at the carrier's line cap (a long line cuts its tail exactly as
     * the pre-record composition did). */
    char buf[SYS_LINE_BUF];
    int n = snprintf(buf, sizeof(buf), "%s%s%s",
                     nm_sgr((NmSgrRole)role, color_depth(app)), body,
                     NM_SGR_RESET);
    if (n <= 0)
        return;
    size_t len = (size_t)n;
    if (len > sizeof(buf) - 1)
        len = sizeof(buf) - 1;
    nm_sysout_str(&app->sysout, buf, len);
}

/* System-stream writers: thin wrappers over the declaration point, so
 * the cap, the empty-line rule and the notice's ordering live in ONE
 * place (sysout.h) and both entry paths get the same policy. Routing
 * through the v-forms is deliberate: a va_list may not be passed to a
 * variadic function. */
static void sys_line(NmChatApp *app, const char *fmt, ...)
{
    if (!app)
        return;
    va_list ap;
    va_start(ap, fmt);
    char body[SYS_LINE_BUF];
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    sys_decl(app, -1, body);
}

/* One system line in a role's color: the shape almost every byte writer
 * wants (the role's SGR, the formatted text, the reset). The tier is
 * resolved in sys_decl, so no call site can forget it — which is the
 * whole reason this exists rather than a macro: a compile-time SGR
 * literal cannot know what the terminal can show. */
static void sys_role_v(NmChatApp *app, NmSgrRole role, const char *fmt,
                       va_list ap)
{
    if (!app)
        return;
    char body[SYS_LINE_BUF];
    vsnprintf(body, sizeof(body), fmt, ap);
    sys_decl(app, (int)role, body);
}

static void sys_role(NmChatApp *app, NmSgrRole role, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sys_role_v(app, role, fmt, ap);
    va_end(ap);
}

/* One blank transcript row: the separator that follows content/reasoning
 * streaming (the "blank line following" invariant). */
static void sys_blank(NmChatApp *app)
{
    if (!app)
        return;
    nm_transcript_sys(app->record, -1, NULL, 0);
    nm_sysout_blank(&app->sysout);
}

/* System-stream multi-line body (error text, help): the body as
 * written — ONE declaration, its newlines and all — then the blank row
 * that starts the next writer on a fresh line (the carrier's own
 * closing row, recorded with it). */
static void sys_text(NmChatApp *app, const char *s)
{
    if (!app || !s || !*s)
        return;
    nm_transcript_sys(app->record, -1, s, strlen(s));
    nm_sysout_str(&app->sysout, s, strlen(s));
    sys_blank(app);
}

/* A NOTICE: the carrier's three-call contract (close the run, print,
 * close the block), recorded as its two transcript events — the line,
 * then the blank row that closes it. Split across two carriers the
 * pairing drifts; recorded as composed bytes it cannot serialize. */
static void sys_notice(NmChatApp *app, NmSgrRole role, const char *body)
{
    if (!app || !body || !*body)
        return;
    nm_transcript_sys(app->record, (int)role, body, strlen(body));
    nm_transcript_sys(app->record, -1, NULL, 0);
    nm_sysout_notice(&app->sysout, "%s%s%s",
                     nm_sgr(role, color_depth(app)), body, NM_SGR_RESET);
}

/* The one line that says there is no model for this provider and how to
 * set one — the same text ask mode prints (nm_config_no_model_hint), so
 * the two entry paths cannot drift. */
static void no_model_notice(NmChatApp *app)
{
    if (!app)
        return;
    char hint[512];
    nm_config_no_model_hint(app->provider ? app->provider->name : NULL, hint,
                            sizeof(hint));
    sys_role(app, NM_SGR_ERROR, "%s", hint);
}

/* Separator, once per content/reasoning run. pending_sep is the "owed"
 * flag: it is set when agent text is forwarded and cleared here, so a
 * turn that ends several streams (reasoning then content, or a tool
 * boundary plus the final round) still gets exactly ONE blank line.
 * Nothing is emitted when the run carried no text. */
static void emit_separator(NmChatApp *app)
{
    if (!app || !app->pending_sep)
        return;
    app->pending_sep = 0;
    sys_blank(app);
}

/* Hold-back buffer (see stream_text): append a trailing newline run.
 * Grows geometrically, reused across deltas. */
static void hold_append(NmChatApp *app, int stream_id, const char *s,
                        size_t n)
{
    if (n == 0)
        return;
    size_t need = app->hold_len[stream_id] + n;
    if (need > app->hold_cap[stream_id]) {
        size_t ncap = app->hold_cap[stream_id] ? app->hold_cap[stream_id] : 16;
        while (ncap < need)
            ncap *= 2;
        char *nb = realloc(app->hold[stream_id], ncap);
        if (!nb)
            return;
        app->hold[stream_id] = nb;
        app->hold_cap[stream_id] = ncap;
    }
    memcpy(app->hold[stream_id] + app->hold_len[stream_id], s, n);
    app->hold_len[stream_id] += n;
}

/* One forwarded agent delta — the RUN funnel: record the bytes into the
 * open RUN of `stream` (transcript.h owns the coalescing rule), then
 * post them. The record sees exactly the bytes nacre stages, in the
 * order nacre freezes them; the held-back trailing newlines never
 * enter a run (they are discarded at stream end and replaced by the
 * one separator blank, which IS recorded). */
static void stream_delta_post(NmChatApp *app, int stream_id, const char *s,
                              size_t n)
{
    if (!app || !s || !n)
        return;
    nm_transcript_run(app->record, stream_id, s, n);
    send_msg(app, tui_msg_stream_delta(stream_id, s, n));
}

/* Forward a held newline run: interior now (non-newline bytes follow),
 * so it must reach the transcript before them. */
static void hold_flush(NmChatApp *app, int stream_id)
{
    if (app->hold_len[stream_id] == 0)
        return;
    stream_delta_post(app, stream_id, app->hold[stream_id],
                      app->hold_len[stream_id]);
    app->hold_len[stream_id] = 0;
}

/* Drop a held run (stream end). */
static void hold_discard(NmChatApp *app, int stream_id)
{
    app->hold_len[stream_id] = 0;
}

/* Agent-stream delta (content = stream 0, reasoning = stream 1),
 * normalized so the streamed text never ends a run in blank lines. A
 * delta is split as body + [one line terminator] + [held newline run]:
 * the terminator rides straight through (a single "\n" delta behaves
 * exactly as before — the stream's final line still commits with nacre's
 * one-line lookahead), while any further trailing newlines are held. An
 * all-newline delta is entirely trailing, so it is all held. A held run
 * is forwarded the instant interior content follows (so committed order
 * and byte content are unchanged); at stream end it is discarded and
 * replaced by the ONE blank-line separator (sys_blank). Without the
 * hold, a body ending in blank lines — an unterminated fence's trailing
 * blanks, which nacre stages verbatim — would commit those blank rows
 * and the separator would stack on top ("too many"). */
static void stream_text(NmChatApp *app, int stream_id, const char *s,
                        size_t n)
{
    if (!app || !s || n == 0)
        return;
    if (stream_id == NM_STREAM_ID_REASONING)
        app->reasoning_open = 1;
    size_t tail = 0;
    while (tail < n && (s[n - 1 - tail] == '\n' || s[n - 1 - tail] == '\r'))
        tail++;
    size_t body = n - tail;
    if (body == 0) {
        /* nothing but newlines: still trailing, hold every byte */
        hold_append(app, stream_id, s, n);
        return;
    }
    /* The first line break in the run is a terminator, not a blank
     * line: keep it with the body ("\r\n" counts as one break). */
    size_t term = 0;
    if (tail > 0)
        term = (tail >= 2 && s[body] == '\r' && s[body + 1] == '\n') ? 2 : 1;
    hold_flush(app, stream_id); /* interior now, not trailing */
    stream_delta_post(app, stream_id, s, body + term);
    app->pending_sep = 1;
    hold_append(app, stream_id, s + body + term, tail - term);
}

/* Close the reasoning stream at the content boundary (phase
 * transition; observed wire truth: reasoning then content, never
 * concurrent), so its order in the transcript reflects when it was
 * spoken. Idempotent: stream_end on an idle stream is a no-op, and the
 * explicit flag is the liveness signal (a raw-buffer length cannot be
 * one — nacre's trim keeps the last completed line, so raw_len stays
 * non-zero for the rest of the turn). */
static void close_reasoning_phase(NmChatApp *app)
{
    if (!app || !app->reasoning_open)
        return;
    app->reasoning_open = 0;
    send_msg(app, tui_msg_stream_end(NM_STREAM_ID_REASONING));
    nm_transcript_run_close(app->record);
    hold_discard(app, NM_STREAM_ID_REASONING);
    emit_separator(app);
}

/* Close every agent stream (turn / round boundary), then the one blank
 * line that follows the run. */
static void stream_end_all(NmChatApp *app)
{
    if (!app)
        return;
    app->reasoning_open = 0;
    send_msg(app, tui_msg_stream_end(NM_STREAM_ID_CONTENT));
    send_msg(app, tui_msg_stream_end(NM_STREAM_ID_REASONING));
    nm_transcript_run_close(app->record);
    hold_discard(app, NM_STREAM_ID_CONTENT);
    hold_discard(app, NM_STREAM_ID_REASONING);
    emit_separator(app);
}

/* ---------------------------------------------------------------- */
/* Agent callbacks (see chat_app.h for the signatures)              */
/* ---------------------------------------------------------------- */

void nm_chat_app_on_delta(NmStreamChannel channel, const char *text,
                          const NmToolCall *calls, size_t n_calls,
                          void *userdata)
{
    (void)calls;
    (void)n_calls;
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !text || !*text)
        return;

    /* A generated image (IMAGEGEN): the agent has already attached the
     * received data URL to the session store VERBATIM — the store's
     * last slot IS this image, and its index + 1 is the CHAT-scoped id
     * the caption prints and /image save takes. One pipeline from here
     * on: the block is the same explicit image unit /image posts, and
     * the
     * commit pass's profile ladder renders it or degrades it to the
     * marker. No "if supported" gate: there is no second showing to
     * dedupe against (unlike the attach), so the marker IS the record
     * on a terminal without graphics. Nacre's image-unit handler
     * finalizes any live text into its own block first, so the unit
     * opens its own block instead of continuing the open paragraph. */
    if (channel == NM_STREAM_IMAGE) {
        close_reasoning_phase(app); /* phase-sequential, like content */
        size_t n = nm_agent_image_count(app->agent);
        const NmImage *img = n ? nm_agent_image(app->agent, n - 1) : NULL;
        if (img)
            show_received_image(app, img, n); /* n == its id (index + 1) */
        else                                  /* the store did not take it: the raw block, no id */
            post_image_line(app, -1, NULL, "image", text, strlen(text));
        return;
    }

    /* Content rides stream 0, reasoning stream 1; the renderer dims
     * stream 1 (markdown_render.c reads blk->stream), so the phase
     * boundary below also fixes commit order. */
    int stream_id = channel == NM_STREAM_REASONING ? NM_STREAM_ID_REASONING
                                                   : NM_STREAM_ID_CONTENT;
    /* Phase transition: content starting finalizes the reasoning
     * stream first (see close_reasoning_phase). */
    if (stream_id == NM_STREAM_ID_CONTENT)
        close_reasoning_phase(app);
    stream_text(app, stream_id, text, strlen(text));
}

/* Render a tool call's plan (the tool name + every argument) into the
 * system stream, one styled row per plan line: the header row carries
 * the tool's own full-width emoji lead (Comment, the tool role) and
 * argument rows are indented (Foreground). The emoji is part of the
 * tool definition (NmTool.emoji) - presentation only, never sent on
 * the wire - so a new tool picks its glyph where it is registered.
 * Character-level, no regex. Per-tool-call alloc (one per tool event,
 * never per token). */
static void sys_tool_plan(NmChatApp *app, const NmTool *tool,
                          const char *args_json)
{
    const char *name = tool && tool->name ? tool->name : "?";
    const char *emoji = tool && tool->emoji && *tool->emoji
                            ? tool->emoji
                            : NM_TOOL_EMOJI_FALLBACK;
    char *plan = nm_tool_plan(name, args_json);
    if (!plan)
        return;
    const char *p = plan;
    int first = 1;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (first)
            sys_role(app, NM_SGR_TOOL, "%s %.*s", emoji, (int)len,
                     p);
        else
            sys_role(app, NM_SGR_RESULT, "%.*s", (int)len, p);
        first = 0;
        if (!nl)
            break;
        p = nl + 1;
    }
    free(plan);
}

/* Render a tool result body under the `╰─` elbow: every line of the
 * output, indented, each row reset before its end. The first row
 * carries the elbow in its own role (Cyan, never the panel's Comment
 * or the body's Foreground - see colors.h) then the body in the result
 * role, plus an "error: " prefix when the call failed; later rows
 * indent by the elbow's display width (5 columns) so every row's text
 * starts in the same column. Built into the app's reused buffer and
 * sent as ONE system message (nacre normalizes LF->CRLF). Per-tool-call
 * reuse, never per token. */
static void sys_tool_result(NmChatApp *app, const char *output,
                            NmToolStatus status)
{
    if (!app || !app->tool_body)
        return;
    DynamicBuffer *b = app->tool_body;
    dynamic_buffer_clear(b);

    const char *p = output ? output : "";
    int first = 1;
    /* A nested reminder (the harness's own speech, injected into the
     * result) is rendered in its own role — the tag lines and the text
     * between them — so the panel never lets a reminder read as tool
     * output. The sanitizer guarantees the ONLY tags in this body are
     * the harness's (a forged one is escaped), so this scan cannot be
     * fooled by file content. */
    int in_reminder = 0;
    while (*p || first) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && p[len - 1] == '\r')
            len--; /* drop a CR before the LF */
        int is_open = len == strlen(NM_REMINDER_TAG) &&
                      strncmp(p, NM_REMINDER_TAG, len) == 0;
        int is_close = len == strlen(NM_REMINDER_END) &&
                       strncmp(p, NM_REMINDER_END, len) == 0;
        if (is_open)
            in_reminder = 1;
        /* The row's declaration, recorded as it is composed (the append
         * rule: this whole panel is one post, so the rows append here,
         * in order, on our side of it). The declared text is the row's
         * own; the elbow and the "error: " lead are flags, so a
         * declaration survives a palette change and serializes. */
        nm_transcript_tool_row(
            app->record, in_reminder ? NM_SGR_REMINDER : NM_SGR_RESULT,
            (first ? NM_TRF_FIRST : 0u) |
                (first && status != NM_TOOL_OK ? NM_TRF_FAILED : 0u),
            p, len);
        const char *role = nm_sgr(in_reminder ? NM_SGR_REMINDER
                                              : NM_SGR_RESULT,
                                  color_depth(app));
        /* "  ╰─ " and "     " are both 5 display columns. */
        if (first) {
            /* Two appends: a function call is not a string literal, so
             * the elbow's SGR cannot be concatenated onto the glyphs. */
            dynamic_buffer_append_str(
                b, nm_sgr(NM_SGR_TOOL_ELBOW, color_depth(app)));
            dynamic_buffer_append_str(b, "  ╰─ " NM_SGR_RESET);
        } else
            dynamic_buffer_append_str(b, "     ");
        dynamic_buffer_append_str(b, role);
        if (first && status != NM_TOOL_OK)
            dynamic_buffer_append_str(b, "error: ");
        dynamic_buffer_append(b, p, len);
        dynamic_buffer_append_str(b, NM_SGR_RESET "\r\n");
        if (is_close)
            in_reminder = 0;
        first = 0;
        if (!nl)
            break;
        p = nl + 1;
        if (!*p)
            break; /* no phantom row for the output's final newline */
    }
    if (dynamic_buffer_len(b))
        send_msg(app, tui_msg_stream_text(-1, dynamic_buffer_data(b),
                                          dynamic_buffer_len(b),
                                          TUI_STREAM_LINES));
}

void nm_chat_app_on_tool(const NmTool *tool, const char *args_json,
                         NmToolEvent event, const NmToolResult *result,
                         long image_id, void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app)
        return;

    if (event == NM_TOOL_EVENT_START) {
        /* A tool round boundary ends the streams (replaces flush_tail):
         * the panel prints between the tool-call round and the answer
         * round, in commit order. */
        stream_end_all(app);
        sys_tool_plan(app, tool, args_json);
        app->tool_running = 1;
    } else {
        sys_tool_result(app, result ? result->output : "",
                        result ? result->status : NM_TOOL_ERR);
        /* A tool-captured image renders through the SAME pipeline as
         * /image's attach (D9): the one explicit image unit, the one
         * profile ladder, the same nm_image_supported front door.
         * When the terminal cannot render it nothing is posted — the
         * panel's result line already names the image (alt · format ·
         * dims · size) and IS the record, with no marker duplication
         * (there is no later submit echo here, and there need not
         * be). */
        int posted = 0;
        if (image_id >= 0) {
            const NmImage *img = nm_agent_image(app->agent, (size_t)image_id);
            if (img && terminal_renders(app, img)) {
                post_image_block(app, img, image_id + 1);
                posted = 1;
            }
        }
        app->tool_running = 0;
        /* One blank line closes THIS tool block (principle 4), so a
         * round's consecutive calls are visually separated and the
         * answer is never glued to the last result. Emitted per call,
         * not per round: the calls are sequential, so each one is its
         * own block. The image post already owed a separator, so that
         * IS the closing blank — never two. */
        if (posted)
            emit_separator(app);
        else
            sys_blank(app);
        /* The image is attached either way (the wire takes it and a
         * text-only provider strips it — gating is UX, not validity):
         * say so when the ACTIVE model cannot see it. The catalog-live
         * lookup, not the agent's construction-time flag — /model does
         * not rebuild the agent. */
        if (image_id >= 0 && model_vision(app, app->provider) == 0)
            sys_line(app, "note: %s is text-only — the provider strips the "
                          "image read_file attached",
                     nm_chat_app_model_label(app));
    }
}

/* The terminal's color tier — which of Dracula's two published tables
 * the app paints from. The `color` key decides it: `16` and `rgb` force
 * one, and `auto` (the default) takes the terminal's own answer — the
 * probe's env-derived truecolor hint once the runtime exists, and the
 * SAME answer resolved from the environment before that (the profile's
 * env hints are applied at the first flush, and the chrome is painted
 * before it — see nm_color_env_hint). Read at the point of use, like
 * the keyboard tier: there is nothing to cache.
 *
 * The hint is the de-facto signal and NOT a verdict — a capable terminal
 * that never sets COLORTERM reads as 16-color here, which is the safe
 * direction to be wrong in and exactly what `color = rgb` is for. */
static NmColorDepth color_depth(const NmChatApp *app)
{
    NmColorMode mode = app->cfg ? nm_config_color_mode(app->cfg)
                                : NM_COLOR_MODE_AUTO;
    /* The construction-time snapshot of the environment's answer — the
     * profile's truecolor is the SAME fact (nacre applies the same env
     * hints at the probe's start), so this is the value until the probe
     * has actually resolved, and the profile's after that. Reading the
     * environment HERE instead would make the tier depend on whatever
     * the process environment has become since startup. */
    NmColorDepth hint = app->color_hint;
    if (app->rt) {
        const TuiTerminalProfile *p = tui_runtime_terminal_profile(app->rt);
        if (p && p->resolved)
            hint = p->truecolor ? NM_COLOR_RGB : NM_COLOR_16;
    }
    return nm_color_resolve(mode, hint);
}

/* Apply the tier-dependent chrome colors: the input's accent prompt and
 * the popup's whole palette. Called once at construction (the 16-color
 * floor, since there is no runtime to ask yet) and again from the view
 * whenever color_depth() CHANGES — which is the one moment a truecolor
 * terminal's hexes can replace the floor. Records the tier it applied
 * so the view's guard costs a compare per frame, not a relayout. */
static void apply_chrome_colors(NmChatApp *app)
{
    if (!app)
        return;
    NmColorDepth depth = color_depth(app);
    if (app->input) {
        /* Accent prompt (the D5 role): a TuiStyle on the textinput, not
         * an SGR literal — the input is a nacre frame element. */
        tui_textinput_set_focused_prompt_style(
            app->input,
            tui_style_foreground(tui_style_new(), nm_color_prompt(depth)));
        tui_textinput_set_blurred_prompt_style(
            app->input,
            tui_style_foreground(tui_style_new(), nm_color_prompt(depth)));
    }
    if (app->popup) {
        tui_list_popup_set_colors(
            app->popup, nm_color_popup_border(depth), /* border */
            nm_color_popup_title(depth),              /* title */
            nm_color_popup_selected_bg(depth),        /* sel bg */
            nm_color_popup_selected_fg(depth),        /* sel fg */
            nm_color_popup_marker(depth),             /* marker */
            nm_color_popup_item(depth));              /* item */
        tui_list_popup_set_meta_color(app->popup, nm_color_popup_meta(depth));
        /* At 16 colors the selected row is REVERSE VIDEO instead of a
         * Selection background: the spec gives Selection no ANSI slot
         * (see nm_color_popup_selected_bg), and reverse is the highlight
         * a 16-color terminal already has. */
        tui_list_popup_set_selected_reverse(app->popup,
                                            nm_popup_selected_reverse(depth));
    }
    /* The renderer's roles resolve in the same tier, so it follows the
     * chrome: a transcript committed after this point paints in the
     * tier the terminal actually has. */
    app->render_state.depth = depth;
    app->applied_depth = depth;
}

/* The agent's state, as the spinner sees it: streaming and tool-running
 * animate, each with its own style, and everything else stops. WHICH
 * style is the app's policy (the model animates what it is told to, and
 * knows nothing of agent states); re-asserting the state an animation
 * already runs is a no-op inside the model, so a repeated callback
 * cannot freeze the phase. */
static void spinner_follow_state(NmChatApp *app, NmAgentState state)
{
    switch (state) {
    case NM_AGENT_STREAMING:
        nm_spinner_set_style(app->spinner, NM_SPINNER_PULSE_DOT);
        nm_spinner_set_running(app->spinner, 1);
        break;
    case NM_AGENT_RUNNING_TOOL:
        nm_spinner_set_style(app->spinner, NM_SPINNER_STARS);
        nm_spinner_set_running(app->spinner, 1);
        break;
    default:
        nm_spinner_set_running(app->spinner, 0);
        /* A stopped spinner's tick returns a NULL glyph, but the idle
         * cadence (nm_chat_app_tick_ms) is -1 once the turn ends, so the
         * loop never ticks again to refresh the cached frame — the last
         * animated glyph would linger in the status row until the next
         * turn starts. Clear it here so the row goes glyphless the
         * moment the round completes, matching the invariant
         * compose_status assumes (glyphless when nothing runs). */
        app->spinner_frame = (NmSpinnerFrame){ 0 };
        break;
    }
}

/* credits_ttl in SECONDS. The key itself is milliseconds like every
 * time-valued config key, while the credits store's clock
 * (observed_at / fetched_at / credits_retry_at) is monotonic seconds —
 * this is the one place the two clocks meet, so no caller has to know
 * either unit. 0 = `off`: no background refresh. */
static double credits_ttl_sec(const NmChatApp *app)
{
    return (double)nm_config_resolve_credits_ttl_ms(app->cfg) / 1000.0;
}

void nm_chat_app_on_state(NmAgentState state, void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app)
        return;
    spinner_follow_state(app, state);

    /* A completed tool block already emitted its own blank line (the
     * END event in on_tool). A block whose END never arrives — a fatal
     * error or a cancel while the announced call was running — still
     * needs one, or the error/interrupt line glues itself to the plan.
     * tool_running is the signal: set at START, cleared at END. */
    if (state == NM_AGENT_ERROR || state == NM_AGENT_IDLE) {
        if (app->tool_running)
            sys_blank(app);
    }

    switch (state) {
    case NM_AGENT_DONE:
        /* Close both streams, then the one blank line that separates the
         * answer from whatever follows. */
        stream_end_all(app);
        if (app->provider) {
            double ttl = credits_ttl_sec(app);
            if (ttl > 0) {
                NmCredits *cr = nm_credits_get(app->provider->id);
                long now = (long)nm_monotonic_seconds();
                /* fetched_at, never observed_at: the round's own fold
                 * restamps observed_at (the store's newest fact), and
                 * for a provider whose rounds carry no balance that
                 * would keep this gate shut for the whole session. */
                if (cr->fetched_at == 0 || now - cr->fetched_at >= ttl) {
                    const char *key = endpoint_key(app, app->provider);
                    nm_credits_fetch_begin(app->provider->id, app->base_url, key);
                }
            }
        }
        break;
    case NM_AGENT_ERROR:
        stream_end_all(app);
        sys_role(app, NM_SGR_ERROR, "nevermore: %s",
                 nm_agent_last_error(app->agent) ? nm_agent_last_error(app->agent)
                                                 : "turn failed");
        break;
    case NM_AGENT_IDLE:
        /* Cancel path: a partial answer still commits (it was spoken). */
        stream_end_all(app);
        sys_role(app, NM_SGR_TOOL, "🛑 interrupted");
        break;
    default: /* STREAMING / RUNNING_TOOL: no transcript output */
        break;
    }

    app->tool_running = 0;
}

/* Transport notice (the connect walk abandoning an address that went
 * silent for the per-address budget) — the definition lives below,
 * next to the family-skip reporter; chat_app.h declares it for
 * build_agent's registration. */

/* The one PATH rule, shared by every command that takes one (/image,
 * /session save): the whole remainder is the path — a file name may
 * contain spaces — and trailing whitespace is the user's stray, not the
 * name. */
static void trim_path(const char *arg, char *path, size_t cap)
{
    snprintf(path, cap, "%s", arg);
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t'))
        path[--len] = '\0';
}

/* ---------------------------------------------------------------- */
/* Images: /image, the pending set, the echo                         */
/* ---------------------------------------------------------------- */

/* The active model's vision flag, from the provider catalog (the one
 * authority): 1 accepts image parts, 0 is text-only, -1 unknown. The
 * CACHED read — never a wire fetch from the UI thread (the agent's own
 * lookup in agent.c is the same shape). The agent resolves the same flag
 * itself at construction (the system prompt's capability clause), and it
 * cannot be the source here: /model changes the model without rebuilding
 * the agent, and this warning must follow the CURRENT model. */
static int model_vision(const NmChatApp *app, const NmProvider *p)
{
    if (!p || !app->model)
        return -1;
    size_t n = 0;
    /* The CACHED read (never a UI-thread fetch). */
    const NmModel *models = p->models_cached(p, &n);
    if (!models)
        return -1;
    for (size_t i = 0; i < n; i++) {
        if (models[i].id && strcmp(models[i].id, app->model) == 0)
            return models[i].vision;
    }
    return -1;
}

/* Vision gating is a WARNING, never a refusal: the wire takes the
 * image and the model answers blind (no 4xx, the image is stripped),
 * so the catalog flag is UX, not validity. */
static void warn_text_only(NmChatApp *app)
{
    if (model_vision(app, app->provider) != 0)
        return;
    sys_line(app, "note: %s is text-only — the provider strips image "
                  "content (pick a vision model with /model)",
             nm_chat_app_model_label(app));
}

/* The same note for a /model switch on a conversation that already
 * carries images. */
static void warn_images_on_text_only(NmChatApp *app)
{
    size_t n = nm_agent_image_count(app->agent);
    if (n == 0 || model_vision(app, app->provider) != 0)
        return;
    sys_line(app, "note: %s is text-only — the provider strips the %zu "
                  "image%s in this conversation",
             nm_chat_app_model_label(app), n, n == 1 ? "" : "s");
}

static int pending_push(NmChatApp *app, size_t id)
{
    if (app->n_pending == app->pending_cap) {
        size_t ncap = app->pending_cap ? app->pending_cap * 2 : 4;
        size_t *ni = realloc(app->pending_images, ncap * sizeof(*ni));
        if (!ni)
            return -1;
        app->pending_images = ni;
        /* The flags grow with the ids. A failure here leaves the id
         * array larger than cap, which is harmless: n_pending never
         * passes cap, so the flag array is never indexed out of
         * bounds. */
        unsigned char *nd = realloc(app->pending_displayed, ncap);
        if (!nd)
            return -1;
        app->pending_displayed = nd;
        app->pending_cap = ncap;
    }
    app->pending_images[app->n_pending] = id;
    app->pending_displayed[app->n_pending] = 0;
    app->n_pending++;
    return 0;
}

/* Drop one pending attachment (0-based). */
static void pending_drop(NmChatApp *app, size_t idx)
{
    if (idx >= app->n_pending)
        return;
    memmove(&app->pending_images[idx], &app->pending_images[idx + 1],
            (app->n_pending - idx - 1) * sizeof(*app->pending_images));
    memmove(&app->pending_displayed[idx], &app->pending_displayed[idx + 1],
            app->n_pending - idx - 1);
    app->n_pending--;
}

static void pending_clear(NmChatApp *app)
{
    app->n_pending = 0; /* the array is the reuse */
}

/* The pending attachments, as the numbered list a bare /image prints. */
static void print_pending(NmChatApp *app)
{
    if (app->n_pending == 0) {
        sys_line(app, "images: none pending — /image <path> attaches one");
        return;
    }
    sys_line(app, "images: %zu pending (consumed by the next message)",
             app->n_pending);
    for (size_t i = 0; i < app->n_pending; i++) {
        const NmImage *img = nm_agent_image(app->agent, app->pending_images[i]);
        if (!img)
            continue;
        char desc[NM_IMAGE_DESC_MAX];
        nm_image_describe(nm_image_format_name(img->format), img->w, img->h,
                          img->bytes, desc, sizeof(desc));
        sys_line(app, "  %zu  %s — %s", i + 1, img->alt, desc);
    }
}

/* The explicit image unit for one image: the SAME bytes the model's own
 * images arrive as ("![alt](data_url)"), so the measure/render and marker
 * ladder work through one path. The DATA URL is posted, never a file
 * path: the transcript must show the captured bytes (the file may
 * already be gone). This is the IMAGE funnel: the record's entry goes
 * here, at the post — the display spec is completed later, at the
 * commit pass's measure seam (transcript.h). `chat_id` is the
 * chat-scoped number /image save takes (-1 for a raw post the store
 * did not take); `img` supplies the declaration's facts when the image
 * is in the store. */
static void post_image_line(NmChatApp *app, long chat_id, const NmImage *img,
                            const char *alt, const char *data_url,
                            size_t url_len)
{
    size_t line_len = strlen(alt) + url_len + 6;
    char *line = malloc(line_len + 1);
    if (!line)
        return;
    int n = snprintf(line, line_len + 1, "![%s](%s)", alt, data_url);
    /* Append BEFORE the post: nacre stages the unit inside the dispatch
     * and may run the measure seam synchronously (the defer gate needs
     * the row count), so the entry must already be in the record when
     * the commit pass comes looking for it. */
    nm_transcript_image(app->record, chat_id, alt, data_url, url_len,
                        img ? img->format : NM_IMAGE_FMT_UNKNOWN,
                        img ? img->w : 0, img ? img->h : 0,
                        img ? img->bytes : 0);
    send_msg(app, tui_msg_stream_image(NM_STREAM_ID_CONTENT, line, (size_t)n));
    free(line);
}

static void post_image_block(NmChatApp *app, const NmImage *img,
                             long chat_id)
{
    post_image_line(app, chat_id, img, img->alt, img->data_url,
                    img->data_url_len);
}

/* The keyboard protocol tier, resolved at the point of use (the view is
 * built every frame, so a probe answer that lands after the first flush
 * moves the declaration and the runtime reconciles it: pop + push).
 *
 * The FULL tier — the protocol's flags 1|8|16. Flag 1 makes Esc,
 * alt+key and ctrl+key unambiguous; flag 8 is what makes Shift+Enter
 * (CSI 13;2u) tellable from Enter, so the newline gets a key of its
 * own; flag 16 is what keeps a capital arriving as a capital, since
 * flag 8 alone sends a text key as its UNSHIFTED code (shift+a is
 * CSI 97;2u) — nacre decodes the associated text (CSI 97;2;65u), and a
 * terminal that reports keys without it still gets its shifted ASCII
 * letters recovered. The price of flag 8 is that the modifier keys are
 * reported as key events of their own (a Shift press is CSI 57441;2u):
 * they are FUNCTIONAL keys, not text, and the parser drops them, so
 * reaching for a capital never types an invisible character. Ctrl+J
 * remains the newline key for a terminal that does not speak the
 * protocol at all.
 *
 * `auto` waits for the terminal's own answer: before the probe resolves
 * there is no answer, and nothing is declared — which changes nothing,
 * since a terminal sends the legacy encodings until we push. */
static TuiKeyboardEnhancements kbd_declaration(const NmChatApp *app)
{
    NmKbdMode mode = app->cfg ? nm_config_kbd_mode(app->cfg) : NM_KBD_AUTO;
    if (mode == NM_KBD_OFF)
        return TUI_KBD_NONE;
    const TuiKeyboardEnhancements full = TUI_KBD_KITTY |
                                         TUI_KBD_KITTY_ALL_KEYS |
                                         TUI_KBD_KITTY_TEXT;
    if (mode == NM_KBD_ON)
        return full;
    if (!app->rt)
        return TUI_KBD_NONE;
    const TuiTerminalProfile *p = tui_runtime_terminal_profile(app->rt);
    return (p && p->resolved && p->kbd_protocol) ? full : TUI_KBD_NONE;
}

/* Whether the terminal clipboard paste events are declared: the probe
 * must have resolved with support, and the terminal_clipboard key must
 * not be off. `auto` (the default) follows the probe answer. */
static int clipboard_events_wanted(const NmChatApp *app)
{
    if (!app || !app->rt)
        return 0;
    const TuiTerminalProfile *p = tui_runtime_terminal_profile(app->rt);
    if (!p || !p->resolved || !p->clipboard_events)
        return 0;
    const char *mode = app->cfg ? nm_config_resolve(
                                      app->cfg, NM_CFG_KEY_TERMINAL_CLIPBOARD,
                                      NULL)
                                : NULL;
    return !(mode && strcmp(mode, "off") == 0);
}

/* Does the terminal render this image? The "if supported" gate: the
 * runtime's profile (resolved by the startup probe) through
 * image.c's tier table, so the answer is exactly what the commit
 * pass will do. No runtime, an unresolved probe, a terminal without
 * graphics, or a container the terminal cannot take all answer 0, and
 * the image is left to the submit-time echo. */
static int terminal_renders(const NmChatApp *app, const NmImage *img)
{
    if (!app->rt || !img)
        return 0;
    return nm_image_supported(tui_runtime_terminal_profile(app->rt),
                              img->format);
}

/* Display a just-attached image in the transcript, right below its
 * /image line — the attach is where the user wants to see it. The image
 * is an explicit unit, so it opens its own block and the separator
 * closes the run. Returns 1 when the image was posted. */
static int display_attached_image(NmChatApp *app, const NmImage *img,
                                  long chat_id)
{
    if (!terminal_renders(app, img))
        return 0;
    post_image_block(app, img, chat_id);
    emit_separator(app);
    return 1;
}

/* One model-generated image reaches the transcript: its caption first,
 * then the block through the one image pipeline. The caption is what
 * makes the picture ADDRESSABLE — a rendered image carries no text of
 * its own. `id` is the image's CHAT-scoped number (its session-store
 * index + 1): appended in the order the pictures arrived, and exactly
 * what /image save takes. Where the terminal cannot draw the image,
 * block's own marker already names the container, the size and the
 * reason, so the caption adds only the id; where it can, the caption
 * IS that record (there is no marker to read). The first image of a
 * chat spells the command out once; later ones just carry the id. */
static void show_received_image(NmChatApp *app, const NmImage *img, size_t id)
{
    if (terminal_renders(app, img)) {
        char desc[NM_IMAGE_DESC_MAX];
        nm_image_describe(nm_image_format_name(img->format), img->w, img->h,
                          img->bytes, desc, sizeof(desc));
        sys_line(app, "image #%zu — %s", id, desc);
    } else {
        sys_line(app, "image #%zu", id);
    }
    post_image_block(app, img, (long)id);
    if (!app->image_hint_shown) {
        sys_line(app, "note: /image save writes an image to a file — "
                      "/image list names them all");
        app->image_hint_shown = 1;
    }
}

/* The tail of every attach: arm the pending list, name the image and
 * (idle) show it right below that line when the terminal can draw it.
 * Busy (D5): the naming line is a NOTICE over the live run and the
 * picture is left for the submit-time echo (`echo_pending_images`). */
static void attach_done(NmChatApp *app, long id, const char *fallback_label,
                        int busy)
{
    if (pending_push(app, (size_t)id) != 0) {
        sys_role(app, NM_SGR_ERROR, "image: out of memory");
        return;
    }
    const NmImage *img = nm_agent_image(app->agent, (size_t)id);
    char desc[NM_IMAGE_DESC_MAX];
    nm_image_describe(nm_image_format_name(img ? img->format
                                               : NM_IMAGE_FMT_UNKNOWN),
                      img ? img->w : 0, img ? img->h : 0,
                      img ? img->bytes : 0, desc, sizeof(desc));
    const char *label = img ? img->alt : fallback_label;
    if (busy) {
        char body[SYS_LINE_BUF];
        snprintf(body, sizeof(body), "image: %s — %s", label, desc);
        sys_notice(app, NM_SGR_TOOL, body);
    } else {
        sys_line(app, "image: %s — %s", label, desc);
        /* Show it, if the terminal can: the image lands in the
         * conversation right under the line that names it. */
        if (display_attached_image(app, img, id + 1))
            app->pending_displayed[app->n_pending - 1] = 1;
    }
    warn_text_only(app);
}

/* /image <path>: attach a file to the next message. The bytes are read
 * ONCE (the session freezes them), and the attach shows the picture
 * right below the line that names it when the terminal can draw it. */
static void image_attach(NmChatApp *app, const char *arg)
{
    char path[1024];
    trim_path(arg, path, sizeof(path));
    if (!path[0]) {
        print_pending(app);
        return;
    }
    char reason[64];
    long id = nm_agent_attach_image(app->agent, path, reason, sizeof(reason));
    if (id < 0) {
        sys_role(app, NM_SGR_ERROR, "image: %s — not attached: %s",
                 path, reason);
        return;
    }
    attach_done(app, id, path, 0);
}

/* ---- the clipboard fetch (clip_ui.h) ----------------------------- */

/* The clipboard_image_cmd key, resolved at the point of use so /config
 * changes the next trigger's behaviour. */
static const char *clip_override_cmd(void *ud)
{
    NmChatApp *app = ud;
    if (!app || !app->cfg)
        return NULL;
    return nm_config_resolve(app->cfg, NM_CFG_KEY_CLIPBOARD_IMAGE_CMD, NULL);
}

/* A clip note: a notice when the turn is busy (closes the live run),
 * a role line at idle; error-ish kinds are red. */
static void clip_note_cb(void *ud, int kind, const char *fmt, ...)
{
    NmChatApp *app = ud;
    if (!app)
        return;
    char body[SYS_LINE_BUF];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    NmSgrRole role = kind == NM_CLIP_NOTE_ERROR ? NM_SGR_ERROR : NM_SGR_TOOL;
    if (app_busy(app))
        sys_notice(app, role, body);
    else
        sys_role(app, role, "%s", body);
}

static const char *clip_workdir(void *ud)
{
    (void)ud;
    return NULL;
}

/* The fetched image is attached under the fixed display name
 * "clipboard.png" (the temp path is meaningless to the model and is
 * unlinked right after the callback returns). Busy attaches arm the
 * next message and name themselves with a notice (D5). Both clipboard
 * paths (the helper job and the terminal paste event) land here. */
static void clip_attach_image(NmChatApp *app, const char *path)
{
    if (!app || !path)
        return;
    char reason[64];
    long id = nm_agent_attach_image_named(app->agent, path, "clipboard.png",
                                          reason, sizeof(reason));
    if (id < 0) {
        char body[SYS_LINE_BUF];
        snprintf(body, sizeof(body),
                 "image: clipboard.png — not attached: %s", reason);
        if (app_busy(app))
            sys_notice(app, NM_SGR_ERROR, body);
        else
            sys_role(app, NM_SGR_ERROR, "%s", body);
        return;
    }
    attach_done(app, id, "clipboard.png", app_busy(app));
}

static void clip_image_cb(void *ud, const char *path)
{
    clip_attach_image(ud, path);
}

/* The fetched text feeds the same paste path as a terminal paste (D1):
 * classifier first, then one edit. The mention/shell declarations are
 * re-derived here because this event did not come through update(). */
static void clip_deliver_text(NmChatApp *app, char *bytes, size_t len)
{
    if (!app) {
        free(bytes);
        return;
    }
    paste_text(app, bytes, len, NULL);
    nm_mention_ui_sync(app->mention);
    nm_shell_ui_sync(app->shell);
    free(bytes);
}

static void clip_text_cb(void *ud, char *bytes, size_t len)
{
    clip_deliver_text(ud, bytes, len);
}

/* The terminal paste-event machine's host callbacks. `request` records
 * the one type to ask for; update() turns it into a command at its tail
 * (the event handler runs inside update). */
static void clip_term_req_clear(NmChatApp *app)
{
    free(app->cterm_req.mime);
    free(app->cterm_req.pw);
    memset(&app->cterm_req, 0, sizeof(app->cterm_req));
}

static char *clip_dup(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (!p)
        return NULL;
    memcpy(p, s, n + 1);
    return p;
}

static void clip_term_request_cb(void *ud, const char *mime,
                                 const char *password, int primary)
{
    NmChatApp *app = ud;
    if (!app)
        return;
    clip_term_req_clear(app);
    app->cterm_req.mime = clip_dup(mime);
    app->cterm_req.pw = clip_dup(password);
    app->cterm_req.primary = primary;
    if ((mime && !app->cterm_req.mime) || (password && !app->cterm_req.pw)) {
        clip_term_req_clear(app);
        clip_note_cb(app, NM_CLIP_NOTE_ERROR, "clipboard: failed: no memory");
        return;
    }
    app->cterm_req.set = 1;
}

static void clip_trigger(NmChatApp *app, NmClipMode mode)
{
    if (!app || !app->clip)
        return;
    const char *cmd = clip_override_cmd(app);
    if (cmd && strcmp(cmd, "off") == 0) {
        clip_note_cb(app, NM_CLIP_NOTE_DIM,
                     "clipboard: disabled (clipboard_image_cmd = off)");
        return;
    }
    nm_clip_ui_start(app->clip, mode);
}

/* /image -<n>: drop pending attachment n — the number bare /image
 * prints. */
static void image_drop(NmChatApp *app, const char *arg)
{
    char *end = NULL;
    long n = strtol(arg + 1, &end, 10);
    if (end == arg + 1 || (end && *end != '\0') || n < 1 ||
        (size_t)n > app->n_pending) {
        sys_role(app, NM_SGR_ERROR, "image: '-%s' is not a pending image "
                                    "(1..%zu; bare /image lists them)",
                 arg + 1, app->n_pending);
        return;
    }
    const NmImage *img = nm_agent_image(app->agent, app->pending_images[n - 1]);
    char name[64];
    snprintf(name, sizeof(name), "%s", img ? img->alt : "image");
    pending_drop(app, (size_t)n - 1);
    sys_line(app, "image: %s — dropped (%zu pending)", name, app->n_pending);
}

/* /image list: every image in the CONVERSATION, in the order they
 * arrived — the pending set above is only the next message's, while
 * these are the ones the chat already holds (a picture the model made
 * exists nowhere else). The number is the session-store index + 1, the
 * same one the received-image captions print, and what /image save
 * takes. */
static void image_list(NmChatApp *app)
{
    size_t n = nm_agent_image_count(app->agent);
    if (n == 0) {
        sys_line(app, "images: none in this conversation yet");
        return;
    }
    sys_line(app, "images: %zu in this conversation — /image save <n> writes "
                  "one to a file here",
             n);
    for (size_t i = 0; i < n; i++) {
        const NmImage *img = nm_agent_image(app->agent, i);
        if (!img)
            continue;
        char desc[NM_IMAGE_DESC_MAX];
        nm_image_describe(nm_image_format_name(img->format), img->w, img->h,
                          img->bytes, desc, sizeof(desc));
        sys_line(app, "  #%zu  %s — %s", i + 1, img->alt, desc);
    }
}

/* /image save [n] [path]: write an image's bytes to a file EXACTLY as
 * the conversation holds them — a re-encode would hand back a different
 * file than the one the model produced (and the one the wire replays).
 * With no <n>, the newest image; with <n>, the image /image list
 * numbered. The default name is deterministic —
 * nevermore-image-<n>.<ext>, the shape ask mode drops (a same-named file
 * is overwritten, as there); an explicit path is taken verbatim, spaces
 * included, trailing blanks trimmed (the one path rule). */
static void image_save(NmChatApp *app, const char *arg)
{
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    size_t count = nm_agent_image_count(app->agent);
    if (count == 0) {
        sys_role(app, NM_SGR_ERROR, "image: no images in this conversation");
        return;
    }
    size_t id = count; /* bare: the newest image */
    if (*p >= '0' && *p <= '9') {
        size_t v = 0;
        const char *q = p;
        while (*q >= '0' && *q <= '9' && v <= 1000000) {
            v = v * 10 + (size_t)(*q - '0');
            q++;
        }
        if (v < 1 || v > count) {
            sys_role(app, NM_SGR_ERROR, "image: '%.*s' is not an image in this "
                                        "chat (1..%zu; /image list names them)",
                     (int)(q - p), p, count);
            return;
        }
        id = v;
        p = q;
        while (*p == ' ' || *p == '\t')
            p++;
    }
    const NmImage *img = nm_agent_image(app->agent, id - 1);
    if (!img) {
        sys_role(app, NM_SGR_ERROR, "image: no image #%zu", id);
        return;
    }
    char path[1024];
    if (*p)
        trim_path(p, path, sizeof(path));
    else
        snprintf(path, sizeof(path), "nevermore-image-%zu.%s", id,
                 nm_image_format_ext(img->format));
    char err[48];
    if (nm_image_write_data_url(img->data_url, img->data_url_len, path, err,
                                sizeof(err)) < 0) {
        sys_role(app, NM_SGR_ERROR, "image: %s — %s", path, err);
        return;
    }
    sys_line(app, "saved image #%zu → %s", id, path);
}

/* /image: the ONE command for the conversation's images — in (attach a
 * file to the next message), out (write one of the conversation's own
 * images to a file), and the two listings between them. It replaced the
 * separate /img and /save: one noun, one command, and `list`/`save`
 * spelled exactly as /session's subcommands are. */
static void image_command(NmChatApp *app, const char *arg)
{
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        print_pending(app);
        return;
    }
    /* The subcommands match as WHOLE words, so a file named save.png is
     * a path (only a bare `save`/`list` word is the subcommand). */
    if (strncmp(p, "list", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        image_list(app);
        return;
    }
    if (strncmp(p, "save", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        image_save(app, p + 4);
        return;
    }
    if (strncmp(p, "paste", 5) == 0 &&
        (p[5] == '\0' || p[5] == ' ' || p[5] == '\t')) {
        clip_trigger(app, NM_CLIP_IMAGE_ONLY);
        return;
    }
    if (*p == '-') {
        image_drop(app, p);
        return;
    }
    image_attach(app, p);
}

/* Echo the images the attach could NOT display (a terminal that renders
 * nothing, or a probe still pending) under the user's line: the message
 * record, as the block's marker. Each image is displayed exactly once —
 * one shown at attach is skipped here, so its payload never rides the
 * terminal twice. */
static void echo_pending_images(NmChatApp *app)
{
    int any = 0;
    for (size_t i = 0; i < app->n_pending; i++) {
        if (app->pending_displayed[i])
            continue;
        const NmImage *img = nm_agent_image(app->agent, app->pending_images[i]);
        if (!img)
            continue;
        post_image_block(app, img, (long)app->pending_images[i] + 1);
        any = 1;
    }
    /* The run is closed here: the images are their own speech, and the
     * answer that follows gets its own paragraph. */
    if (any)
        emit_separator(app);
}

/* ---------------------------------------------------------------- */
/* Construction / destruction                                       */
/* ---------------------------------------------------------------- */

/* The API key for provider `p`: the app-level override when one is set
 * (tests / callers that know better), else resolved from the provider
 * itself (env then ~/.authinfo). Resolution is per provider and never
 * cached on the app — a /provider switch must not carry the previous
 * provider's key to the new endpoint. */
static const char *endpoint_key(const NmChatApp *app, const NmProvider *p)
{
    if (app->api_key)
        return app->api_key;
    return nm_provider_api_key(p);
}

/* A provider that needs a key and has none configured: say so BEFORE
 * the turn, not after a wasted 401 — the preflight twin of agent.c's
 * post-mortem hint ("no API key set — export X"). The test is the key
 * SEAM (nm_provider_api_key, via endpoint_key), never getenv, so a
 * ~/.authinfo entry counts as configured. */
static void warn_missing_key(NmChatApp *app, const NmProvider *p)
{
    if (!p || !p->needs_auth || !p->needs_auth(p, app->base_url))
        return;
    if (endpoint_key(app, p))
        return;
    const char *ek = p->env_key ? p->env_key(p) : NULL;
    if (ek && p->authinfo_machine)
        sys_line(app, "note: %s needs an API key and none is configured — "
                      "export %s, or add a '%s' line to ~/.authinfo",
                 p->name, ek, p->authinfo_machine);
    else if (ek)
        sys_line(app, "note: %s needs an API key and none is configured — "
                      "export %s",
                 p->name, ek);
    else
        sys_line(app, "note: %s needs an API key and none is configured",
                 p->name);
}

/* Build (or rebuild) the agent over the given provider. Callbacks are
 * the app's own; userdata stays NULL (the callbacks find the app via
 * s_app), and the tools get the agent's own NmToolCtx — no workdir
 * (relative paths resolve against the process cwd) plus the session's
 * file ledger. */
static void nm_chat_app_on_credit_fold(const NmUsage *usage,
                                       const NmRoundMeta *meta,
                                       int http_status,
                                       const char *error_msg,
                                       void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !app->provider)
        return;

    nm_credit_fold_round(app->provider->id, usage, meta, http_status,
                         error_msg);

    if (http_status == 402) {
        /* Credit refusal: trigger one out-of-band refresh (5.2.3) */
        const char *key = endpoint_key(app, app->provider);
        nm_credits_fetch_begin(app->provider->id, app->base_url, key);
    }
}

static int build_agent(NmChatApp *app, const NmProvider *p)
{
    NmAgent *a = nm_agent_new(p, app->model, app->tools, NULL);
    if (!a)
        return -1;
    /* The skills tool follows the agent's own registry (tools.h): the
     * menu the model reads and the tool it calls are the same table's
     * two halves. Idempotent, so a /provider switch into a tree with no
     * skills leaves the warm toolset as it is. */
    nm_toolset_add_skills(app->tools, nm_agent_skills(a));
    nm_agent_on_delta(a, nm_chat_app_on_delta);
    nm_agent_on_tool(a, nm_chat_app_on_tool);
    nm_agent_on_state(a, nm_chat_app_on_state);
    nm_agent_on_notice(a, nm_chat_app_on_notice);
    nm_agent_on_round_meta(a, nm_chat_app_on_round_meta);
    nm_agent_on_credit_fold(a, nm_chat_app_on_credit_fold);
    nm_agent_on_reminder(a, nm_chat_app_on_reminder);
    nm_agent_on_warning(a, nm_chat_app_on_warning);
    nm_agent_set_endpoint(a, app->base_url, endpoint_key(app, p));
    /* The tool-round cap, the reasoning echo, the stream-inactivity
     * timeout and the active model's context window are NOT pushed: the
     * agent resolves them at the point of use (nm_agent_max_rounds /
     * nm_agent_reasoning_echo / nm_agent_timeout_ms /
     * nm_agent_context_limit, the last from the provider's cached
     * catalog read). */
    if (app->agent)
        nm_agent_free(app->agent); /* session goes with it (fresh chat) */
    app->agent = a;
    app->provider = p;
    return 0;
}

/* ---- the prompt's `@path` picker (mention_ui.h) ------------------ */

/* The base a relative mention resolves against: the process working
 * directory. The tools' own NmToolCtx.workdir is NULL for the same
 * reason (agent.c), so a mention and a read_file of the same relative
 * path name the same file. */
static const char *mention_workdir(void *ud)
{
    (void)ud;
    return NULL;
}

/* Is the feature on? The store's `mentions` key, resolved at the point
 * of use — so /config takes effect on the next keystroke. A `!` line
 * owns its grammar while it is armed, so the picker stands down for it
 * through this one answer (the scan, the popup and Tab re-entry all read
 * it). */
static int mention_enabled(void *ud)
{
    NmChatApp *app = ud;
    if (!app || !app->cfg)
        return 1;
    if (nm_shell_ui_armed(app->shell))
        return 0;
    return nm_config_resolve_bool(app->cfg, NM_CFG_KEY_MENTIONS, 1);
}

/* A resolved mention is UNDERLINED and nothing else: the meaning must
 * survive a 16-colour terminal and a colour-blind reader, and the
 * prompt is the user's own text, not a status row to colour. */
static TuiStyle mention_style(void *ud)
{
    (void)ud;
    return tui_style_underline(tui_style_new(), 1);
}

/* The popup-kind latch: exactly the bit that routes keys here. */
static void mention_notify(void *ud, int open)
{
    NmChatApp *app = ud;
    if (!app)
        return;
    app->popup_kind = open ? POPUP_MENTION : POPUP_NONE;
}

/* ---- the prompt's `!` shell mode (shell_ui.h) -------------------- */

/* The `shell_mode` key, resolved at the point of use (offs makes `!` an
 * ordinary character again). */
static int shell_enabled(void *ud)
{
    NmChatApp *app = ud;
    if (!app || !app->cfg)
        return 1;
    return nm_config_resolve_bool(app->cfg, NM_CFG_KEY_SHELL_MODE, 1);
}

/* The same base the tools and the mentions use: the process working
 * directory (their NmToolCtx.workdir is NULL for the same reason). */
static const char *shell_workdir(void *ud)
{
    (void)ud;
    return NULL;
}

/* Which shell a person's line runs under: their own ($SHELL) when the
 * environment names one, the platform default otherwise — and the same
 * `login_shell` policy the model's commands obey. The model's
 * determinism argument (a fixed /bin/sh) does not apply to a line the
 * user typed, and their aliases live in their own shell. */
static void shell_request(void *ud, NmProcShell *out)
{
    NmChatApp *app = ud;
    if (!out)
        return;
    const char *user = getenv("SHELL");
    out->path = (user && *user) ? user : NULL; /* NULL = the default */
    out->login = 0;
    if (app && app->cfg)
        out->login =
            nm_config_resolve_bool(app->cfg, NM_CFG_KEY_LOGIN_SHELL, 0);
}

/* Is a MODEL turn in flight? The shell run is not this predicate's
 * business (the module knows its own state; app_busy adds it). */
static int shell_host_busy(void *ud)
{
    NmChatApp *app = ud;
    if (!app || !app->agent)
        return 0;
    NmAgentState st = nm_agent_state(app->agent);
    return st == NM_AGENT_STREAMING || st == NM_AGENT_RUNNING_TOOL;
}

/* The output path (D5): the child's bytes go to the system stream with
 * the CR reading, because they are a terminal's bytes. No rendering, no
 * holding, no second stream: nacre drops framing, expands tabs, keeps
 * SGR contained and commits the partial row at once, and the sink's one
 * remaining duty (ending the last row) is shell_ui's. */
static void shell_post(void *ud, const char *bytes, size_t n)
{
    NmChatApp *app = ud;
    if (!app || !bytes || n == 0)
        return;
    /* The SHELL funnel: a terminal's own bytes are the record —
     * VERBATIM, SGR included (transcript.h), coalesced into the open
     * shell entry like a run. */
    nm_transcript_shell(app->record, bytes, n);
    send_msg(app,
             tui_msg_stream_text(-1, bytes, n, TUI_STREAM_TERMINAL));
}

/* A shell note line, in the role its kind means: a refused start is an
 * error, an interrupt is the cancel marker's own role, a status line is
 * muted chrome. */
static void shell_note(void *ud, int kind, const char *fmt, ...)
{
    NmChatApp *app = ud;
    if (!app)
        return;
    NmSgrRole role = NM_SGR_TOOL;
    if (kind == NM_SHELL_NOTE_ERROR)
        role = NM_SGR_ERROR;
    va_list ap;
    va_start(ap, fmt);
    sys_role_v(app, role, fmt, ap);
    va_end(ap);
}

static void shell_blank(void *ud)
{
    NmChatApp *app = ud;
    if (app)
        sys_blank(app);
}

/* The user's line: recorded (with its `!`, so history round-trips),
 * echoed once, and the prompt cleared — which disarms through the
 * armed-bit invariant. Shared with the app's own submit path (one
 * echo, one order). */
static void shell_echo_line(void *ud, const char *text)
{
    NmChatApp *app = ud;
    if (app)
        echo_and_clear(app, text);
}

/* The run's spinner: the stars, like any other long-running job of the
 * app's (a tool call uses them too). Stopping restores the idle frame;
 * the agent's own next state change re-chooses its style. */
static void shell_spinner(void *ud, int running)
{
    NmChatApp *app = ud;
    if (!app || !app->spinner)
        return;
    if (running) {
        nm_spinner_set_style(app->spinner, NM_SPINNER_STARS);
        nm_spinner_set_running(app->spinner, 1);
        app->spinner_frame = nm_spinner_frame(app->spinner, color_depth(app));
    } else {
        nm_spinner_set_running(app->spinner, 0);
        app->spinner_frame = (NmSpinnerFrame){ 0 };
    }
}

/* The child's PTY is the size of the app's terminal, so a command that
 * asks how wide the screen is gets the answer a person would see. */
static void shell_term_size(void *ud, unsigned short *cols,
                            unsigned short *rows)
{
    NmChatApp *app = ud;
    if (!app || !cols || !rows)
        return;
    int w = app->term_w > 0 ? app->term_w : 80;
    int h = app->term_h > 0 ? app->term_h : 24;
    *cols = (unsigned short)(w > 65535 ? 65535 : w);
    *rows = (unsigned short)(h > 65535 ? 65535 : h);
}

/* The `!` mark in the prompt: Cyan, the same role the status row uses
 * for a marker (nm_color_gauge_output), tier-resolved here like every
 * other colour. */
static TuiStyle shell_mark_style(void *ud)
{
    NmChatApp *app = ud;
    TuiColor c = nm_color_gauge_output(app ? color_depth(app) : NM_COLOR_16);
    return tui_style_foreground(tui_style_new(), c);
}

/* The input's geometry: soft-wrapped at the terminal width, INLINE
 * placement (nevermore composes the frame, so the input carries no screen
 * row of its own), and capped to the rows an INLINE frame may paint.
 * nacre requires H <= the screen for an inline component — it counts the
 * frame's newlines — so without the cap a paste taller than the terminal
 * would strand rows above the frame; capped, it scrolls inside the prompt
 * and the cursor is always one of the rows painted.
 *
 * The cap mirrors the transcript budget in chat_app_view (term_h minus
 * the input's rows, the status row and one slack row): the largest prompt
 * the budget leaves room for is term_h - 2, which is still a frame that
 * fits exactly when the transcript falls back to its one-row floor.
 *
 * The struct is read back and edited, never rebuilt from zero: create()
 * seeds scrolloff, and set_geometry() copies literally, so a fresh struct
 * would drop the cursor's context row. */
static void apply_input_geometry(NmChatApp *app)
{
    TuiTextInputGeometry g = tui_textinput_geometry(app->input);
    g.sizing = TUI_TEXTINPUT_NATURAL;
    g.place = TUI_TEXTINPUT_INLINE;
    g.width = app->term_w > 0 ? app->term_w : 80;
    g.rows = app->term_h - 2;
    if (g.rows < 1)
        g.rows = 1;
    tui_textinput_set_geometry(app->input, &g);
}

NmChatApp *nm_chat_app_new(const char *provider_name, const char *model)
{
    const NmProvider *provider = nm_provider_by_name(provider_name);
    if (!provider)
        return NULL;

    NmChatApp *app = calloc(1, sizeof(NmChatApp));
    if (!app)
        return NULL;
    app->base.type = NM_CHAT_APP_TYPE_ID;

    /* The system-stream carrier (see the writers above): every notice,
     * command reply and error line this app prints goes through it, so
     * the line policy is one implementation shared with ask mode. */
    app->sysout.emit = sysout_transcript_emit;
    app->sysout.close_run = sysout_transcript_close;
    app->sysout.userdata = app;

    /* The owned transcript record (transcript.h): the funnels below
     * feed it as they post. */
    app->record = nm_transcript_new();
    if (!app->record)
        goto oom;

    /* The model is the CALLER's resolved value (main.c resolves it from
     * the store, provider-scoped). No catalog-first-entry fallback: a
     * model id belongs to ONE provider, so guessing from a different
     * provider's catalog is the wrong-default bug. NULL = no model for
     * this provider — the app says so and refuses the send until /model
     * sets one. */
    if (model && *model)
        app->model = strdup(model);

    app->term_w = 80;
    app->term_h = 24;
    app->popup_kind = POPUP_NONE;
    /* The color tier's startup input, snapshotted here because the
     * chrome is painted before the runtime (and so before the probe)
     * exists — see the field's comment. */
    app->color_hint = nm_color_env_hint();

    app->tools = nm_toolset_new_defaults();
    app->spinner = nm_spinner_new(NM_SPINNER_PULSE_DOT);
    app->tool_body = dynamic_buffer_create(256);
    if (!app->tools || !app->spinner || !app->tool_body)
        goto oom;

    /* The streaming transcript: content + reasoning streams, nevermore's
     * markdown classifier per stream, the styled renderer pair. Attached
     * to the runtime in nm_chat_app_set_runtime (the runtime handle does
     * not exist yet at construction). */
    for (int i = 0; i < NM_STREAM_COUNT; i++) {
        nm_markdown_init(&app->markdown[i]);
        app->classifiers[i] = nm_markdown_classifier(&app->markdown[i]);
    }
    nm_markdown_render_state_init(&app->render_state);
    /* The image measure seam completes the record's IMAGE entries
     * (transcript.h): hand it the record through the render state. */
    app->render_state.rec = app->record;
    /* The image tier's display math reads the layout width from the
     * render state (the measure seam carries no width), and the
     * renderer's color roles read the TIER from it — both are inputs
     * the state preserves across a transcript clear, and both are
     * re-asserted whenever they change (the resize path, and
     * apply_chrome_colors for the tier). */
    app->render_state.width = app->term_w;
    app->render_state.depth = color_depth(app);
    app->streams[0].name = "content";
    app->streams[1].name = "reasoning";
    /* The reasoning stream dims in the live region too: nacre paints
     * the line-granular live rows itself, so the app declares the attr
     * (TuiStreamSpec.live_attr) and nacre applies it (D2). The value is
     * a static const — the spec borrows the pointer for the
     * transcript's lifetime. */
    app->streams[1].live_attr = &NM_DIM;
    TuiTranscriptConfig tcfg = {
        .render_block = nm_markdown_render_block,
        .render_live = nm_markdown_render_live,
        .measure_image = nm_image_measure,
        .render_image = nm_image_render,
        .streams = app->streams,
        .classifiers = app->classifiers,
        .n_streams = NM_STREAM_COUNT,
        .user_data = &app->render_state,
    };
    app->transcript = tui_transcript_create(&tcfg);
    if (!app->transcript)
        goto oom;

    /* Textinput: multiline (Shift+Enter inserts), soft wrap, history
     * navigation, slash-command word chars. The sizing (wrap width,
     * inline placement, row cap) is one geometry struct, applied by
     * apply_input_geometry() once term_w/term_h are in force. */
    TuiTextInputConfig ti_cfg = {
        .multiline = 1,
        .wrap = TUI_TEXTINPUT_WRAP,
    };
    app->input = tui_textinput_create(&ti_cfg);
    if (!app->input)
        goto oom;
    tui_textinput_set_prompt(app->input, PROMPT);
    tui_textinput_set_continuation_prompt(app->input, CONTINUATION_PROMPT);
    apply_input_geometry(app);
    /* The ring's cap and the durable copy's cap are the same number on
     * purpose: Up/Down must walk exactly the entries nm_history_save()
     * writes, or a reload would reorder what the user just navigated. */
    tui_textinput_set_history_size(app->input, NM_HISTORY_MAX);
    tui_textinput_set_word_chars(
        app->input,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-/:");

    app->popup = tui_list_popup_create();
    if (!app->popup)
        goto oom;
    tui_list_popup_set_terminal_size(app->popup, app->term_w, app->term_h);

    /* The prompt's `@path` picker, over the same input and popup the
     * other completions use (one widget, one key vocabulary). */
    NmMentionHost mention_host = {
        .workdir = mention_workdir,
        .enabled = mention_enabled,
        .style = mention_style,
        .notify = mention_notify,
        .ud = app,
    };
    app->mention = nm_mention_ui_new(app->input, app->popup, &mention_host);
    if (!app->mention)
        goto oom;

    /* The prompt's `!` shell mode, over the same input (the armed bit is
     * a property of the line being typed). The host gives it the app's
     * one transcript seam, the factored echo, the shell request and the
     * clock — no session handle, by construction (D8, D9/R2). */
    NmShellUiHost shell_host = {
        .input = app->input,
        .enabled = shell_enabled,
        .workdir = shell_workdir,
        .shell_request = shell_request,
        .busy = shell_host_busy,
        .post = shell_post,
        .note = shell_note,
        .blank = shell_blank,
        .echo_line = shell_echo_line,
        .spinner = shell_spinner,
        .term_size = shell_term_size,
        .mark_style = shell_mark_style,
        .ud = app,
    };
    app->shell = nm_shell_ui_new(&shell_host);
    if (!app->shell)
        goto oom;

    /* The clipboard fetch, next to the shell run: its host is the
     * workdir, the resolved key, the note sink and the attach/paste
     * callbacks — no session handle, no transcript writer. */
    NmClipUiHost clip_host = {
        .workdir = clip_workdir,
        .override_cmd = clip_override_cmd,
        .note = clip_note_cb,
        .image = clip_image_cb,
        .text = clip_text_cb,
        .ud = app,
    };
    app->clip = nm_clip_ui_new(&clip_host);
    if (!app->clip)
        goto oom;
    NmClipTermHost cterm_host = {
        .request = clip_term_request_cb,
        .image = clip_image_cb,
        .text = clip_text_cb,
        .note = clip_note_cb,
        .ud = app,
    };
    app->cterm = nm_clip_term_new(&cterm_host);
    if (!app->cterm)
        goto oom;
    /* The tier-dependent colors: applied here for the first paint and
     * RE-applied by apply_chrome_colors once the probe answers. The
     * runtime does not exist yet at construction, so color_depth() reads
     * the 16-color floor — a truecolor terminal gets its hexes on the
     * first frame, not here. */
    apply_chrome_colors(app);

    /* The status row: nacre's component, declared from the app's live
     * state on every frame (compose_status) and laid out by nacre against
     * the terminal width. */
    app->status = tui_statusline_create();
    if (!app->status)
        goto oom;
    tui_statusline_set_terminal_width(app->status, app->term_w);

    if (build_agent(app, provider) != 0)
        goto oom;

    s_app = app;
    return app;

oom:
    nm_chat_app_free(app);
    return NULL;
}

void nm_chat_app_free(NmChatApp *app)
{
    if (!app)
        return;
    if (s_app == app)
        s_app = NULL;
    /* Drop the process-global store if it is ours (the app installed
     * it in nm_chat_app_set_config); the config object itself is owned
     * by the caller (main.c / the test). */
    if (app->cfg && nm_config_store() == app->cfg)
        nm_config_set_store(NULL);
    /* The mention UI goes first: it borrows the input and the popup. */
    nm_mention_ui_free(app->mention);
    /* The shell mode borrows the input too, and owns a process group: it
     * dies here, before the input it reads (and before nm_proc_close_all
     * below, which would free the job under it). */
    nm_shell_ui_free(app->shell);
    nm_clip_term_free(app->cterm);
    clip_term_req_clear(app);
    nm_clip_ui_free(app->clip);
    tui_textinput_free(app->input);
    tui_list_popup_free(app->popup);
    tui_statusline_free(app->status);
    nm_source_free(app->catalog_src); /* an in-flight fetch goes with it */
    if (app->provider)
        nm_credits_fetch_end(app->provider->id);
    nm_markdown_render_state_free(&app->render_state); /* image slot */
    if (app->agent)
        nm_agent_free(app->agent); /* owns the session */
    /* Jobs are process-global (the tools' per-call context carries the
     * workdir and the file ledger, not a manager), and they outlive the
     * turn that started them — so app teardown is where they die.
     * Without this, a dev server the model started keeps running (and
     * writing into a PTY nobody drains) after the user quits. */
    nm_proc_close_all();
    nm_toolset_free(app->tools);
    nm_spinner_free(app->spinner);
    dynamic_buffer_destroy(app->tool_body);
    free(app->model);
    free(app->base_url);
    free(app->api_key);
    free(app->pending_images);
    free(app->pending_displayed);
    for (int i = 0; i < NM_STREAM_COUNT; i++)
        free(app->hold[i]);
    if (app->transcript)
        tui_transcript_free(app->transcript);
    nm_transcript_free(app->record);
    free(app);
}

const TuiComponent *nm_chat_app_component(NmChatApp *app)
{
    (void)app;
    static const TuiComponent comp = {
        .init = chat_app_init,
        .update = chat_app_update,
        .view = chat_app_view,
        .free = chat_app_free,
    };
    return &comp;
}

/* ---------------------------------------------------------------- */
/* nacre component slots                                             */
/* ---------------------------------------------------------------- */

/* The app doubles as the model: tui_runtime_create is passed the app
 * pointer as component config; init hands the same object back. */
static TuiInitResult chat_app_init(void *config)
{
    NmChatApp *app = (NmChatApp *)config;
    if (!app)
        return tui_init_result_none(NULL);
    return tui_init_result_none((TuiModel *)app);
}

static void chat_app_free(TuiModel *model)
{
    nm_chat_app_free((NmChatApp *)model);
}

/* ---------------------------------------------------------------- */
/* nacre wiring                                                      */
/* ---------------------------------------------------------------- */

void nm_chat_app_set_runtime(NmChatApp *app, TuiRuntime *rt)
{
    if (!app)
        return;
    app->rt = rt;
    /* Attach the transcript: the runtime then runs its commit pass at
     * the top of every flush. The runtime does NOT own the transcript
     * (tui_runtime_set_transcript is explicit); the app frees it. */
    if (rt && app->transcript)
        tui_runtime_set_transcript(rt, app->transcript);
    /* No model for this provider: say so once, now that the transcript
     * can be written. The send path refuses until /model sets one. */
    if (rt && app->provider)
        warn_missing_key(app, app->provider);
    if (rt && !app->model)
        no_model_notice(app);
}

void nm_chat_app_set_endpoint(NmChatApp *app, const char *base_url,
                              const char *api_key)
{
    if (!app)
        return;
    free(app->base_url);
    app->base_url = base_url && *base_url ? strdup(base_url) : NULL;
    free(app->api_key);
    app->api_key = api_key && *api_key ? strdup(api_key) : NULL;
    if (app->agent)
        nm_agent_set_endpoint(app->agent, app->base_url,
                              endpoint_key(app, app->provider));
}

void nm_chat_app_set_config(NmChatApp *app, NmConfig *cfg)
{
    if (!app)
        return;
    app->cfg = cfg;
    /* The app is the process's config owner: installing the config
     * installs the one store the machinery (the connect walk, the
     * web_search probe, the agent's round cap + reasoning echo) reads
     * at the point of use. */
    nm_config_set_store(cfg);
}

/* Report a family the walk has newly latched (once per family), so the
 * user learns why later connects skip it — the connect error text is
 * the transport's, but this line is the app's (system stream). The
 * latch is read from the store (skip_families); skipped_families is
 * only the app's "already announced" marker. */
static void report_family_skips(NmChatApp *app)
{
    int now = nm_connection_skipped_families();
    int fresh = now & ~app->skipped_families;
    app->skipped_families = now;
    if (!fresh)
        return;
    /* Deliberately a bare sys_line, NOT nm_sysout_notice: this reporter
     * runs after every step (a latch can land from any connect in the
     * process — the catalog fetch's walk, a web_search retry), and a
     * step is what streams the answer. The notice's close_run would then
     * end the content stream mid-run and split one paragraph into two
     * blocks (the ARCHITECTURE warning about a stream_end on a live
     * run), and the closing blank row would post into that live region
     * too. The walk's OWN notice (nm_chat_app_on_notice, agent.c at
     * connect time, before any byte of the round streams) has no such
     * hazard and is a notice. */
    sys_role(app, NM_SGR_TOOL, "connect: %s did not answer — skipping it for this session "
                               "(skip_families)",
             nm_family_name(fresh));
}

/* The agent's connect-walk notice (nm_agent_on_notice): the seam that
 * turns an abandoned address into a system-stream LINE — a notice, so it
 * closes the run above it and itself with a blank row below. It fires at
 * connect time, before any byte of the round streams (which is what
 * makes the close safe here; the LATCH reporter, which runs after every
 * step, is not — see report_family_skips). Called from inside
 * nm_agent_step; the step's flush commits it with the rest of the step's
 * units. The skip LATCH is reported by nm_chat_app_step (it lands later,
 * when a connect completes). */
void nm_chat_app_on_notice(const char *msg, void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !msg || !*msg)
        return;
    sys_notice(app, NM_SGR_TOOL, msg);
}

/* A round's provider response metadata (nm_agent_on_round_meta): the
 * served-by line, printed on the SYSTEM stream — the same seam the
 * connect notice uses. Terminal-only by construction: it joins neither
 * the conversation (so it cannot shift the request prefix or the
 * provider's cached prefix) nor the saved session. `served_notice`
 * gates the LINE only, never the capture (`/context` still reports it
 * with the key off).
 *
 * Called from inside nm_agent_step at the round's finish, which is
 * BEFORE the round's own text is committed — so a notice closes the
 * agent's streams first (what nm_sysout_notice's close_run is,
 * idempotent, the same thing on_tool's START does before it draws a
 * panel): a RAW line posted into a live region lands in the middle of
 * the answer it is supposed to sit under. And it closes ITSELF with a
 * blank row, because a tool round's own panel is flushed right after
 * the notice, in the same step — glued to it, the panel header reads as
 * part of the notice. Both halves are the notice's contract, not this
 * call site's memory (sysout.h). The step's flush then commits the lot
 * with the rest of that step's units.
 *
 * The agent has already applied the served line's FIRE RULE (a
 * non-default tier, or an upstream that moved): a same-upstream `default`
 * round composes nothing here. */
static void notice_print(NmChatApp *app, const char *line)
{
    if (!line || !*line)
        return;
    sys_notice(app, NM_SGR_TOOL, line);
}

void nm_chat_app_on_round_meta(const NmRoundMeta *meta, void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !meta)
        return;

    char line[SYS_LINE_BUF];
    /* The served upstream and tier (docs/OPENROUTER-API.md §7.9). */
    if (!app->cfg ||
        nm_config_resolve_bool(app->cfg, NM_CFG_KEY_SERVED_NOTICE, 1)) {
        if (nm_agent_round_meta_served_text(meta, line, sizeof(line)))
            notice_print(app, line);
    }
}

/* A reminder the harness injected (reminder.h). TRANSPARENCY: the
 * human sees the harness's own speech — the rule's name and the exact
 * text the model received. The TOOL channel is already on screen (it
 * rides the result's body, styled by sys_tool_result), so only the
 * USER channel needs a line of its own; printing it twice would be its
 * own kind of lie. A line of its OWN in the block sense too: it fires
 * while the next round's request is being built, so the next thing on
 * screen is that round's answer (or a tool panel) — glued, the harness's
 * speech reads as the first line of what it introduces. */
void nm_chat_app_on_reminder(const char *name, const char *text, int channel,
                             void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !text || !*text)
        return;
    if (channel != NM_REMINDER_CHANNEL_USER)
        return;
    /* One spelling for the carrier and the record: the harness's own
     * speech is declared exactly as it is shown. */
    char body[SYS_LINE_BUF];
    snprintf(body, sizeof(body), "reminder (%s): %s", name ? name : "?",
             text);
    sys_notice(app, NM_SGR_REMINDER, body);
}

/* A warning for the USER (the model is not told): today, untrusted
 * output tried to forge a reminder tag and the trust boundary
 * neutralized it. Red, and its OWN block — this is not progress news,
 * and it is not a panel row either: it fires between a tool's plan rows
 * and its result body (agent.c sanitizes before on_tool's END), so with
 * no closing row it reads as one more argument line of the very output
 * it is warning about. The body keeps its elbow. */
void nm_chat_app_on_warning(const char *msg, void *userdata)
{
    (void)userdata;
    NmChatApp *app = s_app;
    if (!app || !msg || !*msg)
        return;
    sys_notice(app, NM_SGR_ERROR, msg);
}

/* The app's own sources besides the jobs: the agent's stream/exec
 * source, a catalog fetch, a balance fetch. */
#define NM_APP_OWN_SOURCES 3

/* nacre's I/O-source pool must hold every job PLUS the app's own
 * sources: a job left out of the set is never drained, so its child
 * stalls on a full pipe (see NM_PROC_MAX_JOBS in proc.h). */
typedef char nm_proc_source_budget_fits
    [(TUI_IO_SOURCE_MAX >= NM_PROC_MAX_JOBS + NM_APP_OWN_SOURCES) ? 1 : -1];

/* The app's aggregate wait interest: the live agent source (handle +
 * flags + kind) first, then an in-flight catalog fetch's and balance
 * fetch's own sockets (each waited on directly — nothing is polled),
 * then one READ entry per registered process job.
 *
 * A job outlives the tool call that started it, so its handle must stay
 * subscribed or the child blocks writing; the agent's own stream/exec
 * source takes priority so a small cap degrades to "background jobs
 * drain a cycle later", never to "the turn stalls".  An active
 * exec_command's handle is its job's handle — emitted once (nacre's
 * contract: a duplicated handle across slots is undefined).  Each entry
 * carries its kind, so the loop knows how to wait (a socket via
 * WSAEventSelect, a job's event via WaitForMultipleObjects). */
size_t nm_chat_app_interest(NmChatApp *app, NmSource *out, size_t cap)
{
    if (!app || !out || cap == 0)
        return 0;

    size_t n = 0;
    NmSource agent = nm_agent_source(app->agent);
    if (agent.handle >= 0 && agent.flags) {
        out[n++] = agent;
    }
    NmSource cat = nm_source_fd(app->catalog_src);
    if (n < cap && cat.handle >= 0 && cat.flags)
        out[n++] = cat;
    if (n < cap && app->provider &&
        nm_credits_fetch_in_flight(app->provider->id)) {
        NmSource cr = nm_credits_fetch_source(app->provider->id);
        if (cr.handle >= 0 && cr.flags)
            out[n++] = cr;
    }
    /* The job tail comes from the process registry's ONE enumeration
     * (nm_proc_interest), skipping the agent's own handle — an active
     * exec_command's handle IS its job's handle, and a duplicated
     * handle across slots is undefined (a Windows wait set refuses
     * duplicates outright). */
    if (n < cap)
        n += nm_proc_interest(out + n, cap - n, agent.handle);
    return n;
}

/* One source became ready.  The agent's source drives a step (whose
 * tool step drains and reaps); any other source is a background job,
 * drained into its bounded buffer so the child never blocks on a full
 * pipe.  The model reads that output later through write_stdin; nothing
 * here is echoed to the transcript — /ps is the human's window. */
void nm_chat_app_external_ready(NmChatApp *app, intptr_t handle,
                                unsigned ready)
{
    (void)ready;
    if (!app)
        return;
    /* The fetches first: each owns its own slot in the wait set
     * (nm_chat_app_interest), so no handle is shared with the agent's. */
    if (app->catalog_src &&
        handle == nm_source_fd(app->catalog_src).handle) {
        catalog_step(app);
        return;
    }
    if (app->provider && nm_credits_fetch_in_flight(app->provider->id) &&
        handle == nm_credits_fetch_source(app->provider->id).handle) {
        credits_step(app);
        return;
    }
    if (app->agent && handle == nm_agent_source(app->agent).handle) {
        nm_chat_app_step(app);
        return;
    }
    /* The prompt's own command: it has a private state machine and a
     * reader that is not the model's (raw bytes, no rendered take), so
     * it is answered before the background-job drain below. */
    if (nm_shell_ui_owns_handle(app->shell, handle)) {
        nm_shell_ui_ready(app->shell);
        return;
    }
    if (nm_clip_ui_owns_handle(app->clip, handle)) {
        nm_clip_ui_ready(app->clip);
        return;
    }
    NmProc *p = nm_proc_by_handle(handle);
    if (p)
        nm_proc_drain(p);
}

void nm_chat_app_step(NmChatApp *app)
{
    if (!app || !app->agent)
        return;
    /* A family the walk latched is reported HERE, not at the notice:
     * the latch lands when a connect COMPLETES (the step that sees the
     * winner), several steps after the notice about the address that
     * burned the budget. Before the flush, so the line coalesces with
     * the step's other units. */
    report_family_skips(app);
    /* Drive the agent's steps, flushing between them. A step that
     * leaves the agent waiting on I/O (its stream fd, a worker's
     * response pipe, or a job handle) ends the loop; the runtime then
     * services the spinner's own clock and the tty until that source
     * fires. A finished tool result or a failed worker with no source
     * is stepped again here, back-to-back, so its result row commits
     * with the step that produced it. */
    for (;;) {
        NmAgentState st = nm_agent_state(app->agent);
        if (st != NM_AGENT_STREAMING && st != NM_AGENT_RUNNING_TOOL)
            return;
        nm_agent_step(app->agent); /* 0 / -1; -1 printed via on_state(ERROR) */
        report_family_skips(app);
        tui_runtime_flush(app->rt);
        /* The AGENT's own source decides, never a fetch's: a worker's
         * response pipe or a job handle is the agent's to wait on, and
         * a fetch's socket is not — reading it as such would end the
         * loop before the tool ran, with nothing left to resume the
         * turn. */
        NmSource src = nm_agent_source(app->agent);
        if (src.handle >= 0 && src.flags)
            return; /* waiting on the stream; the loop will call us back */
        st = nm_agent_state(app->agent);
        if (st != NM_AGENT_STREAMING && st != NM_AGENT_RUNNING_TOOL)
            return;
    }
}

/* The balance refresh: when may its next background attempt be made?
 * The LATEST of three gates wins — the purse's own TTL deadline
 * (fetched_at + credits_ttl, and never-fetched means NOW, so a session
 * whose startup warm never landed self-heals), the store's rate latch
 * (Retry-After, a provider's refresh floor), and the app's own
 * failed-attempt backoff (credits_retry_at). Returns 0 when no attempt
 * can ever be made: no provider, no balance endpoint, the TTL `off` —
 * or the no-unbidden-traffic knob set, the same gate the startup warm
 * uses. That last one is deliberate: this refresh fires with NO user
 * action at all, which is exactly the traffic the knob suppresses. The
 * post-turn gate is NOT so gated — it fires only after the user has
 * been talking to that provider — and /credits is bidden outright. */
static int credits_due(const NmChatApp *app, double *due)
{
    if (!app || !app->provider)
        return 0;
    if (!nm_unbidden_fetch_enabled())
        return 0;
    const NmProvider *p = app->provider;
    if (!p->credits || !p->credits->endpoint)
        return 0;
    double ttl = credits_ttl_sec(app);
    if (ttl <= 0)
        return 0;
    NmCredits *cr = nm_credits_get(p->id);
    double at = app->credits_retry_at;
    if (at < cr->next_fetch_allowed_at)
        at = cr->next_fetch_allowed_at;
    if (cr->fetched_at > 0) {
        double fresh_until = (double)cr->fetched_at + ttl;
        if (at < fresh_until)
            at = fresh_until;
    }
    *due = at;
    return 1;
}

/* The app's timer events. The event loop is single-threaded and owns
 * ONE wait; everything that wants the loop to wake without an fd — a
 * silent peer's deadline, a fetch's deadline, the balance refresh, the
 * spinner's next frame — is an entry here. The five app timers never
 * look at the agent's state: whether a turn is streaming, running a
 * tool or idle decides nothing about when the purse refreshes or a
 * catalog fetch is stepped. The spinner's entry is presentation only,
 * and it is the animation's OWN clock: a frame is due one style period
 * after the previous frame, so another timer's deadline — or a key, an
 * fd, the ESC deadline — can never step it or delay it.
 * next_ms is the time until the entry wants to run (-1 never, 0 now);
 * an entry runs when its next_ms reaches 0 and re-arms itself in fire.
 * Nothing is polled: a fetch is woken by its socket
 * (nm_chat_app_interest) or by its own deadline here, never by a fixed
 * cadence. nm_chat_app_tick_ms is the minimum over the table,
 * nm_chat_app_tick runs what is due: one source of truth for both. */
typedef struct
{
    int (*next_ms)(NmChatApp *app);
    void (*fire)(NmChatApp *app);
} NmAppTimer;

/* The agent's own deadline (a silent stream, a tool's clock): drive a
 * step exactly as an fd-ready event would. -1 when idle or purely
 * readiness-driven. */
static int timer_agent_ms(NmChatApp *app)
{
    return app->agent ? nm_agent_next_timeout_ms(app->agent) : -1;
}

static void timer_agent_fire(NmChatApp *app)
{
    nm_chat_app_step(app);
}

/* A catalog fetch in flight: its deadline fires even when the fd never
 * becomes readable (an accepted-but-silent peer). */
static int timer_catalog_ms(NmChatApp *app)
{
    return nm_source_wait_ms(app->catalog_src);
}

static void timer_catalog_fire(NmChatApp *app)
{
    catalog_step(app);
}

static int timer_credits_fetch_ms(NmChatApp *app)
{
    return app->provider && nm_credits_fetch_in_flight(app->provider->id)
               ? nm_credits_fetch_wait_ms(app->provider->id)
               : -1;
}

static void timer_credits_fetch_fire(NmChatApp *app)
{
    credits_step(app);
}

/* The refresh deadline. 0 means due now: the fire arms the next window
 * FIRST, whatever nm_credits_fetch_begin then says — a refused begin
 * (the rate latch, an allocation failure) must not come back as a 0 ms
 * cadence on the next tick, or the loop spins. A started fetch is
 * stepped by the fetch timer like any other, and its landing advances
 * fetched_at — so the next deadline falls a full TTL out either way:
 * one attempt per window, success or not. A fetch already in flight
 * has no deadline (the fetch timer owns it). */
static int timer_credits_refresh_ms(NmChatApp *app)
{
    double due;
    if (!credits_due(app, &due) || nm_credits_fetch_in_flight(app->provider->id))
        return -1;
    return nm_until_ms(due);
}

static void timer_credits_refresh_fire(NmChatApp *app)
{
    app->credits_retry_at = nm_monotonic_seconds() + credits_ttl_sec(app);
    const char *key = endpoint_key(app, app->provider);
    nm_credits_fetch_begin(app->provider->id, app->base_url, key);
}

/* The shell's stop grace (D7): the tick that kills a child which ignored
 * the polite interrupt. The deadline is the module's (it owns the run);
 * this is only the clock arithmetic — the module counts milliseconds on
 * the same monotonic origin, so the ETA is its remainder in seconds. */
static int timer_shell_ms(NmChatApp *app)
{
    uint64_t deadline = nm_shell_ui_deadline(app->shell);
    if (!deadline)
        return -1;
    return nm_until_ms((double)deadline / 1000.0);
}

static void timer_shell_fire(NmChatApp *app)
{
    nm_shell_ui_tick(app->shell);
}

/* The clipboard fetch's 5 s timeout (and its reap poll), on the same
 * monotonic origin as the module's own clock. */
static int timer_clip_ms(NmChatApp *app)
{
    uint64_t deadline = nm_clip_ui_deadline(app->clip);
    if (!deadline)
        return -1;
    return nm_until_ms((double)deadline / 1000.0);
}

static void timer_clip_fire(NmChatApp *app)
{
    nm_clip_ui_tick(app->clip);
}

/* The terminal paste-event wait's 5 s timeout, on the same monotonic
 * origin as the module's own clock. */
static int timer_cterm_ms(NmChatApp *app)
{
    uint64_t deadline = nm_clip_term_deadline(app->cterm);
    if (!deadline)
        return -1;
    return nm_until_ms((double)deadline / 1000.0);
}

static void timer_cterm_fire(NmChatApp *app)
{
    nm_clip_term_tick(app->cterm);
}

/* The spinner's own frame clock: one frame per style period, measured
 * from the frame that was actually shown. A tick fired for another
 * entry (or an early wake) leaves it alone. */
static int timer_spinner_ms(NmChatApp *app)
{
    return nm_spinner_next_ms(app->spinner, nm_monotonic_seconds());
}

static void timer_spinner_fire(NmChatApp *app)
{
    app->spinner_frame = nm_spinner_tick(app->spinner, color_depth(app));
    nm_spinner_note_frame(app->spinner, nm_monotonic_seconds());
}

static const NmAppTimer k_app_timers[] = {
    { timer_agent_ms, timer_agent_fire },
    { timer_catalog_ms, timer_catalog_fire },
    { timer_credits_fetch_ms, timer_credits_fetch_fire },
    { timer_credits_refresh_ms, timer_credits_refresh_fire },
    { timer_shell_ms, timer_shell_fire },
    { timer_clip_ms, timer_clip_fire },
    { timer_cterm_ms, timer_cterm_fire },
    { timer_spinner_ms, timer_spinner_fire },
};

void nm_chat_app_tick(NmChatApp *app)
{
    if (!app)
        return;
    for (size_t i = 0; i < sizeof(k_app_timers) / sizeof(k_app_timers[0]);
         i++) {
        const NmAppTimer *t = &k_app_timers[i];
        int ms = t->next_ms(app);
        if (ms == 0)
            t->fire(app);
    }
}

int nm_chat_app_tick_ms(NmChatApp *app)
{
    if (!app)
        return -1;
    int best = -1;
    for (size_t i = 0; i < sizeof(k_app_timers) / sizeof(k_app_timers[0]);
         i++) {
        int ms = k_app_timers[i].next_ms(app);
        if (ms >= 0 && (best < 0 || ms < best))
            best = ms;
    }
    return best;
}

NmAgentState nm_chat_app_state(const NmChatApp *app)
{
    return app ? nm_agent_state(app->agent) : NM_AGENT_IDLE;
}

int nm_chat_app_shell_running(const NmChatApp *app)
{
    return app ? nm_shell_ui_running(app->shell) : 0;
}

const char *nm_chat_app_model(const NmChatApp *app)
{
    return app ? app->model : NULL;
}

const char *nm_chat_app_provider(const NmChatApp *app)
{
    return app && app->provider ? app->provider->name : NULL;
}

/* The ONE "(no model)" spelling: a model that is unset is named, never
 * rendered as an empty string. */
#define NM_NO_MODEL_LABEL "(no model)"

const char *nm_chat_app_model_label(const NmChatApp *app)
{
    return (app && app->model && *app->model) ? app->model : NM_NO_MODEL_LABEL;
}

/* The app's identity, `<provider> · <label>` — the ONE spelling of the
 * pair, consumed by the status row's right-aligned block and by the
 * startup banner. U+00B7 MIDDLE DOT is the banner's join; a `/` would be
 * a second spelling of the same tuple (and openrouter ids contain
 * slashes), `:` collides with the tier-explicit provider names
 * (ollama:local, opencode:zen). */
void nm_chat_app_identity(const NmChatApp *app, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return;
    const char *provider = nm_chat_app_provider(app);
    snprintf(buf, cap, "%s · %s", provider ? provider : "?",
             nm_chat_app_model_label(app));
}

NmAgent *nm_chat_app_agent(const NmChatApp *app)
{
    return app ? app->agent : NULL;
}

/* The tier resolution, for callers that paint or report outside the
 * frame (main.c's banner). Never NULL-safe-by-accident: a NULL app
 * answers the 16-color floor, the same answer a state nobody
 * configured gives. */
NmColorDepth nm_chat_app_color_depth(const NmChatApp *app)
{
    return app ? color_depth(app) : NM_COLOR_16;
}

/* The prompt's textinput — for main.c's history load/save wiring. */
TuiTextInput *nm_chat_app_textinput(NmChatApp *app)
{
    return app ? app->input : NULL;
}

/* The input's status row: the DECLARATION seam (see chat_app.h). The
 * segments are composed by compose_status, on every frame's view(). */
TuiStatusLine *nm_chat_app_status(NmChatApp *app)
{
    return app ? app->status : NULL;
}

/* The completion popup: the DECLARATION seam (see chat_app.h). */
TuiListPopup *nm_chat_app_popup(NmChatApp *app)
{
    return app ? app->popup : NULL;
}

TuiTranscript *nm_chat_app_transcript(NmChatApp *app)
{
    return app ? app->transcript : NULL;
}

/* Bytes buffered in the content stream's raw buffer (uncommitted
 * live-region content: lookahead + partial tail). Test/introspection
 * seam. */
size_t nm_chat_app_tail_len(const NmChatApp *app)
{
    return app && app->transcript
               ? tui_transcript_stream_raw_len(app->transcript,
                                               NM_STREAM_ID_CONTENT)
               : 0;
}

NmMarkdownRenderState *nm_chat_app_render_state(NmChatApp *app)
{
    return app ? &app->render_state : NULL;
}

NmTranscript *nm_chat_app_transcript_record(NmChatApp *app)
{
    return app ? app->record : NULL;
}

/* ---------------------------------------------------------------- */
/* Context gauge (P2): provider-reported usage only                 */
/* ---------------------------------------------------------------- */

/* Compact token count for the input's status line: one decimal at k/M,
 * TRUNCATED (a gauge must never claim more than the provider
 * reported), with a zero fraction dropped ("128k", not "128.0k").
 * -1 (unknown) prints "-". */
static void format_tokens(long n, char *dst, size_t cap)
{
    if (n < 0) {
        snprintf(dst, cap, "-");
        return;
    }
    if (n < 1000) {
        snprintf(dst, cap, "%ld", n);
        return;
    }
    long div = n < 1000000 ? 100 : 100000;
    const char *unit = n < 1000000 ? "k" : "M";
    long tenths = n / div; /* truncation lives here, not in the format */
    long whole = tenths / 10;
    long frac = tenths % 10;
    if (frac == 0)
        snprintf(dst, cap, "%ld%s", whole, unit);
    else
        snprintf(dst, cap, "%ld.%ld%s", whole, frac, unit);
}

/* The /context breakdown's spelled-out form: the exact integer with
 * thousands separators. -1 (unknown) prints "-". */
static void format_tokens_exact(long n, char *dst, size_t cap)
{
    if (n < 0) {
        snprintf(dst, cap, "-");
        return;
    }
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%ld", n);
    size_t len = strlen(tmp);
    size_t o = 0;
    for (size_t i = 0; i < len && o + 2 < cap; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            dst[o++] = ',';
        dst[o++] = tmp[i];
    }
    dst[o] = '\0';
}

/* ---------------------------------------------------------------- */
/* Commands (character-level scans, no regex)                       */
/* ---------------------------------------------------------------- */

/* ---------------------------------------------------------------- */
/* The active provider's pricing/routing knobs                      */
/* ---------------------------------------------------------------- */

/* The active provider's spelling table for a scoped base, or NULL when
 * the provider has no such key. The table IS the vocabulary: a command
 * that printed `nitro|floor` for every provider would be lying for
 * every provider but one. */
static const NmKnobName *app_knob_names(const NmChatApp *app, const char *base)
{
    if (!app->provider || !app->provider->knobs)
        return NULL;
    if (strcmp(base, NM_CFG_KEY_ROUTING) == 0)
        return app->provider->knobs->modes;
    if (strcmp(base, NM_CFG_KEY_TIER) == 0)
        return app->provider->knobs->tiers;
    return NULL;
}

/* Does the active provider declare this knob key at all? */
static int app_knob_declared(const NmChatApp *app, const char *base)
{
    if (!app->provider || !app->provider->knobs)
        return 0;
    if (strcmp(base, NM_CFG_KEY_ROUTING) == 0)
        return app->provider->knobs->modes != NULL;
    if (strcmp(base, NM_CFG_KEY_TIER) == 0)
        return app->provider->knobs->tiers != NULL;
    if (strcmp(base, NM_CFG_KEY_MAX_PRICE) == 0)
        return app->provider->knobs->max_price != 0;
    return 0;
}

/* The three scoped knob bases, in report order. */
static const char *const APP_KNOB_BASES[] = {
    NM_CFG_KEY_ROUTING, NM_CFG_KEY_TIER, NM_CFG_KEY_MAX_PRICE, NULL
};

/* The scoped spelling for the active provider: `routing.openrouter`. */
static void app_knob_key(const NmChatApp *app, const char *base, char *out,
                         size_t cap)
{
    const char *p = app->provider ? app->provider->name : "?";
    size_t bl = strlen(base), pl = strlen(p);
    if (bl + 1 + pl >= cap) {
        out[0] = '\0'; /* cannot happen: the bases and names are short */
        return;
    }
    memcpy(out, base, bl);
    out[bl] = '.';
    memcpy(out + bl + 1, p, pl + 1);
}

/* Is `key` one of the three knob spellings for the ACTIVE provider? */
static int app_knob_key_is_this_provider(const NmChatApp *app,
                                         const char *key)
{
    if (!app->provider || !key)
        return 0;
    for (size_t i = 0; APP_KNOB_BASES[i]; i++) {
        char k[NM_CFG_SCOPED_KEY];
        app_knob_key(app, APP_KNOB_BASES[i], k, sizeof(k));
        if (strcmp(k, key) == 0)
            return 1;
    }
    return 0;
}

/* A value space as one line, for the commands' reports and refusals:
 * the spelling table joined by '|', or the max_price shape. */
static void knob_value_space(const NmChatApp *app, const char *base, char *out,
                             size_t cap)
{
    out[0] = '\0';
    if (strcmp(base, NM_CFG_KEY_MAX_PRICE) == 0) {
        snprintf(out, cap,
                 "<prompt>,<completion> in $/Mtokens (e.g. 3,15)");
        return;
    }
    const NmKnobName *tab = app_knob_names(app, base);
    size_t off = 0;
    for (size_t i = 0; tab && tab[i].spelling; i++) {
        int n = snprintf(out + off, off < cap ? cap - off : 0, "%s%s",
                         i ? "|" : "", tab[i].spelling);
        if (n > 0)
            off += (size_t)n;
        if (off + 1 >= cap)
            break;
    }
}

/* The active provider's effective value for a scoped base (`-` when
 * the key is unset, which is a real state: the provider's own routing /
 * its workspace's tier / no ceiling). */
static const char *app_knob_value(const NmChatApp *app, const char *base,
                                  NmCfgSource *src)
{
    if (!app->cfg || !app->provider)
        return NULL;
    return nm_config_scoped_for(app->cfg, base, app->provider->name, src);
}

/* Bounded append for the /context setting line: advances `off` by what
 * actually landed, so a long value loses its tail and nothing else. */
static size_t context_append(char *out, size_t cap, size_t off,
                             const char *fmt, ...)
{
    if (off + 1 >= cap)
        return off;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0)
        return off;
    size_t adv = (size_t)n;
    if (adv > cap - off - 1)
        adv = cap - off - 1;
    return off + adv;
}

static void print_help(NmChatApp *app)
{
    sys_text(app, "commands:\n"
                  "  /help              this list\n"
                  "  /model [id|query]  show, set, or pick a model (! id = exact;\n"
                  "                     remembered per provider)\n"
                  "  /model cap:vision  pick among vision models (cap:image =\n"
                  "                     image-gen, cap:tools = tool use; combine\n"
                  "                     with text, tag:NAME and ctx:>128k, e.g.\n"
                  "                     /model gpt tag:vision ctx:>128k)\n"
                  "  /provider [name|q] show, switch, or pick a provider\n"
                  "                     (fresh session)\n"
                  "  /config            every setting, its value + source\n"
                  "  /config <k>        one setting: what it does, accepted\n"
                  "                     values, how to reset it\n"
                  "  /config set <k> <v>  write one key to the session shadow\n"
                  "  /config reset [k|all]  drop a shadow line + runtime value\n"
                  "  /routing [mode]    the routing variant (:nitro/:floor/:exacto)\n"
                  "  /tier [name]       the service tier (flex/priority/...)\n"
                  "  /maxprice [p,c]    a price ceiling in $/Mtokens\n"
                  "  /preset <intent>   cheap (:floor+flex), fast (:nitro+priority)\n"
                  "                     or balanced (neither)\n"
                  "  /effort [level]    the reasoning effort (bare lists the\n"
                  "                     current model's levels; off clears)\n"
                  "  /context           context-window usage (provider-reported)\n"
                  "  /credits           provider credit and balance breakdown\n"
                  "  /skills            discovered Agent Skills (and any\n"
                  "                     refusals); load_skill reads one\n"
                  "  /image <path>      attach an image to the next message\n"
                  "                     (shown here when the terminal can)\n"
                  "  /image             list pending attachments\n"
                  "  /image -<n>        drop pending attachment n\n"
                  "  /image list        every image in this conversation\n"
                  "  /image save [n] [path]\n"
                  "                     write image n (default: the newest)\n"
                  "                     to a file (default: nevermore-image-<n>)\n"
                  "  /image paste       attach the clipboard's image\n"
                  "  /new               a fresh chat on the same provider and\n"
                  "                     model (the transcript starts over;\n"
                  "                     /session save keeps the old one)\n"
                  "  /session           the session: message counts, images\n"
                  "  /session list      every message, numbered\n"
                  "  /session save [p]  write the session as markdown\n"
                  "                     (default: nevermore-session.md)\n"
                  "  /session load [p]  replace the chat with a saved one\n"
                  "                     (same default; the transcript\n"
                  "                     starts over with the load)\n"
                  "  /transcript        what this chat has said and shown\n"
                  "  /transcript save [p]\n"
                  "                     write it as markdown (default:\n"
                  "                     nevermore-transcript.md)\n"
                  "  /ps                process jobs run by exec_command\n"
                  "  /kill <id>         stop one (group-kill)\n"
                  "  /quit              leave (Ctrl+C twice works too)\n"
                  "\n"
                  "prompt:\n"
                  "  !<command>         run a shell command here (Esc stops it);\n"
                  "                     needs no model, and never reaches the chat\n"
                  "  @<path>            mention a file for the model to read\n"
                  "                     punctuation after a path is prose; quote\n"
                  "                     the path to keep a name that ends in it\n"
                  "  /...               a command, never a chat line");
}

/* /context: the authoritative window breakdown. Every number is
 * provider-reported or catalog metadata — no estimates, and an unknown
 * state says so plainly instead of inventing one. */
static void print_context(NmChatApp *app)
{
    if (!app->agent) {
        sys_line(app, "context: no agent");
        return;
    }
    long limit = nm_agent_context_limit(app->agent);
    long used = nm_agent_context_used_tokens(app->agent);
    long cached = nm_agent_context_cached_tokens(app->agent);

    char l[32];
    format_tokens_exact(limit, l, sizeof(l));
    if (limit > 0)
        sys_line(app, "context: limit %s tokens (model %s)", l,
                 app->model ? app->model : "?");
    else
        sys_line(app, "context: limit unknown (the catalog reports none "
                      "for this model)");

    /* The served upstream and tier (docs/OPENROUTER-API.md §7.9): the
     * always-available record, printed whatever `served_notice` says —
     * the key gates the live line, not the capture. The source prefix
     * is dropped here because the sentence names the round ("last round
     * served by ..."), not the vocabulary. */
    NmRoundMeta meta;
    nm_agent_round_meta(app->agent, &meta);

    if (meta.served_provider[0] || meta.service_tier[0]) {
        NmRoundMeta served = meta;
        served.source[0] = '\0';
        char line[SYS_LINE_BUF];
        if (nm_agent_round_meta_served_text(&served, line, sizeof(line)))
            sys_line(app, "context: last round %s", line);
    }

    /* What the NEXT round will carry, before the user spends: the active
     * provider's pricing/routing knobs, with every unset part omitted
     * (an unset key has a real meaning of its own — the provider's own
     * routing, its workspace's tier, no ceiling — so it is not printed as
     * "default"). */
    if (app->provider && app->provider->knobs) {
        char line[256];
        size_t off = 0;
        line[0] = '\0';
        const char *v = app_knob_value(app, NM_CFG_KEY_ROUTING, NULL);
        if (v && *v)
            off = context_append(line, sizeof(line), off, "%srouting %s",
                                 off ? ", " : "", v);
        v = app_knob_value(app, NM_CFG_KEY_TIER, NULL);
        if (v && *v)
            off = context_append(line, sizeof(line), off, "%stier %s",
                                 off ? ", " : "", v);
        v = app_knob_value(app, NM_CFG_KEY_MAX_PRICE, NULL);
        if (v && *v) {
            /* The store's spelling is `prompt,completion` (the comma is
             * the field's delimiter); the display form is `prompt/
             * completion $/Mtok`, the unit the wire uses. */
            char shown[64];
            snprintf(shown, sizeof(shown), "%s", v);
            for (char *p = shown; *p; p++)
                if (*p == ',')
                    *p = '/';
            off = context_append(line, sizeof(line), off,
                                 "%smax price %s $/Mtok", off ? ", " : "",
                                 shown);
        }
        if (off)
            sys_line(app, "context: %s", line);
    }

    if (!nm_agent_context_has_usage(app->agent) || used < 0) {
        sys_line(app, "context: no usage reported by the provider yet");
        return;
    }

    char u[32], c[32];
    format_tokens_exact(used, u, sizeof(u));
    if (limit > 0)
        sys_line(app, "context: %s / %s tokens used (%.1f%%)", u, l,
                 (double)used * 100.0 / (double)limit);
    else
        sys_line(app, "context: %s tokens used", u);

    if (cached >= 0) {
        format_tokens_exact(cached, c, sizeof(c));
        sys_line(app, "context: %s tokens cached (%.1f%% of the prompt)", c,
                 used > 0 ? (double)cached * 100.0 / (double)used : 0.0);
    }

    /* Session accounting: the accumulated picture across the whole
     * conversation (every completed round that reported usage). The
     * rate is cache_read / cache_base — reads over the input of the
     * rounds that reported a read count — never output (it is not
     * cacheable) and never the write count. */
    long rounds = nm_agent_session_rounds(app->agent);
    if (rounds <= 0) {
        sys_line(app, "context: session accounting: no round has reported "
                      "usage yet");
        return;
    }
    long in = nm_agent_session_input_tokens(app->agent);
    long out = nm_agent_session_output_tokens(app->agent);
    char si[32], so[32];
    format_tokens_exact(in, si, sizeof(si));
    format_tokens_exact(out, so, sizeof(so));
    sys_line(app, "context: session %ld round%s, %s input / %s output tokens",
             rounds, rounds == 1 ? "" : "s", si, so);

    long read = nm_agent_session_cache_read_tokens(app->agent);
    long base = nm_agent_session_cache_base_tokens(app->agent);
    if (read < 0 || base <= 0) {
        sys_line(app, "context: session cache: not reported by this "
                      "provider");
    } else {
        char sr[32], sb[32];
        format_tokens_exact(read, sr, sizeof(sr));
        format_tokens_exact(base, sb, sizeof(sb));
        sys_line(app, "context: session cache read %s tokens (%.1f%% of the "
                      "%s input)",
                 sr, (double)read * 100.0 / (double)base,
                 sb);
    }
    /* Cache WRITE: tracked as an absolute count only (the write side has
     * its own billing and no rate yet — see NmUsage). Reported by only
     * some providers; omitted when none has. */
    long write = nm_agent_session_cache_write_tokens(app->agent);
    if (write >= 0) {
        char sw[32];
        format_tokens_exact(write, sw, sizeof(sw));
        sys_line(app, "context: session cache write %s tokens", sw);
    }
}

/* /credits: provider credit and balance meters breakdown. */
static void print_credits(NmChatApp *app)
{
    const NmProvider *p = app->provider;
    if (!p) {
        sys_line(app, "credits: no provider");
        return;
    }
    NmCredits *cr = nm_credits_get(p->id);
    char buf[2048];
    nm_credit_format_ladder(cr, p->name, buf, sizeof(buf));
    char *saveptr = NULL;
    char *line = strtok_r(buf, "\n", &saveptr);
    while (line) {
        sys_line(app, "%s", line);
        line = strtok_r(NULL, "\n", &saveptr);
    }

    double ttl = credits_ttl_sec(app);
    long now = (long)nm_monotonic_seconds();
    /* fetched_at: a /credits whose purse came from a startup fetch is
     * stale, however recently a round restamped observed_at. */
    int is_stale = (cr->fetched_at == 0) ||
                   (ttl > 0 && (now - cr->fetched_at) >= ttl);
    if (is_stale && p->credits && p->credits->endpoint) {
        const char *key = endpoint_key(app, p);
        nm_credits_fetch_begin(p->id, app->base_url, key);
    }
}

/* /skills: what discovery found, where each one came from, and what it
 * refused. The transparency half of the feature — the model was offered
 * a menu at construction, and this is that same list plus the
 * provenance a menu line leaves out (scope, path, validation finding)
 * and the entries the spec's rules refused. */
static void print_skills(NmChatApp *app)
{
    if (!app->agent) {
        sys_line(app, "skills: no agent");
        return;
    }
    if (!nm_skills_enabled()) {
        sys_line(app, "skills: discovery is off — /config set skills on "
                      "(or NEVERMORE_SKILLS=on)");
        return;
    }
    const NmSkills *sk = nm_agent_skills(app->agent);
    size_t n = nm_skills_count(sk);
    if (n == 0) {
        sys_line(app, "skills: none found in ~/.agents/skills or the "
                      "project's .agents/skills");
    } else {
        sys_line(app, "skills: %zu found", n);
        for (size_t i = 0; i < n; i++) {
            const NmSkill *s = nm_skills_at(sk, i);
            sys_line(app, "  %s — %s [%s]", s->name,
                     s->desc[0] ? s->desc : "(no description)",
                     s->user ? "user" : s->label);
            if (s->note[0])
                sys_line(app, "    %s", s->note);
        }
    }
    /* Refusals read like the entries they are: named, with the reason
     * the spec's rules gave. Nothing the user cannot see. */
    size_t nr = nm_skills_refusals(sk);
    for (size_t i = 0; i < nr; i++) {
        const NmSkillRefusal *r = nm_skills_refusal_at(sk, i);
        sys_line(app, "  refused: %s — %s", r->path, r->reason);
    }
    if (nm_skills_refusals_dropped(sk))
        sys_line(app, "  (%zu further refusals beyond the report cap)",
                 nm_skills_refusals_dropped(sk));
    if (nm_skills_dropped(sk))
        sys_line(app, "  (%zu skills beyond the registry cap of %d)",
                 nm_skills_dropped(sk), NM_SKILLS_MAX);
}

/* Show a picker whose first entry is the currently active one: the
 * parent passes the active value (and its metadata) so the popup can
 * prepend it when the catalog omits it (a user-set id, or a query
 * that filters it out). nacre's show() resets selection to the first
 * item, so the active entry is selected whenever the (prepended) list
 * starts with it. `metas`, when non-NULL, is parallel to `items` and
 * builds the popup's right-aligned metadata column (the model
 * picker's capability badges + context window); NULL keeps the plain
 * single-column list (commands, providers).
 * Returns 1 when shown, 0 when the filtered view was empty. */
static int popup_show_with_active(NmChatApp *app, PopupKind kind,
                                  const char *title, const char *active,
                                  const char *active_meta,
                                  const char *const *items,
                                  const char *const *metas, int n_items,
                                  const char *query)
{
    /* The prepend needs one contiguous pointer pair, sized by the
     * source (+1 for the active entry): a fixed bound silently
     * truncates a live catalog the same way the caller's row cap did.
     * nacre copies every string at set_items, so the scratch block dies
     * on return (a popup open is a user action, never a hot path). */
    size_t slots = (size_t)n_items + 1;
    const char **seen;
    const char **seen_meta;
    char *block = malloc(slots * 2 * sizeof *seen);
    if (!block) {
        sys_role(app, NM_SGR_ERROR, "out of memory");
        return 1; /* reported; the caller has nothing to add */
    }
    seen = (const char **)block;
    seen_meta = seen + slots;
    int n = 0;
    if (active && *active) {
        seen[n] = active; /* active first: its absence is the reason */
        seen_meta[n] = active_meta;
        n++;
    }
    for (int i = 0; i < n_items; i++) {
        const char *it = items[i];
        if (!it || !*it)
            continue;
        int dup = 0;
        for (int j = 0; j < n; j++) {
            if (strcmp(seen[j], it) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            seen[n] = it;
            seen_meta[n] = metas ? metas[i] : NULL;
            n++;
        }
    }
    if (metas)
        tui_list_popup_set_items_meta(app->popup, seen, seen_meta, n);
    else
        tui_list_popup_set_items(app->popup, seen, n);
    free(block); /* nacre strdups at set_items: the scratch is dead */
    tui_list_popup_set_title(app->popup, title);
    tui_list_popup_set_filter(app->popup, query);
    if (tui_list_popup_filtered_count(app->popup) == 0) {
        /* No match: never show an empty modal — the caller prints a
         * note. */
        tui_list_popup_hide(app->popup);
        return 0;
    }
    tui_list_popup_show(app->popup, 0);
    app->popup_kind = kind;
    return 1;
}

/* Parse the text after a picker `@` (the capability token). A known
 * token maps to a bit; 0 when unknown. */
static unsigned capability_token(const char *tok)
{
    if (strcmp(tok, "vision") == 0)
        return NM_CAP_VISION;
    if (strcmp(tok, "image") == 0)
        return NM_CAP_IMAGE;
    if (strcmp(tok, "tools") == 0)
        return NM_CAP_TOOLS;
    return 0;
}

/* Case-insensitive ASCII equality. Character-level (no strcasecmp, no
 * locale): tags are lowercase, but a person may not be. */
static int ascii_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb + 32);
        if (ca != cb)
            return 0;
    }
    return *a == *b;
}

/* Does the entry carry `tag`? (NmEntry.tags, case-insensitive.) */
static int entry_has_tag(const NmEntry *m, const char *tag)
{
    for (size_t i = 0; i < m->n_tags; i++) {
        if (m->tags && m->tags[i] && ascii_ieq(m->tags[i], tag))
            return 1;
    }
    return 0;
}

/* Parse a token count with an optional k/M suffix ("128k", "1M",
 * "200000"). The suffix is 1000/1000000 — the SAME base the picker's
 * `format_tokens` renders the column with, so `ctx:>128k` reads a
 * "128k" row the way the user sees it. 0 on success, -1 on a malformed
 * or overflowing number. */
static int parse_token_count(const char *s, long *out)
{
    if (!*s)
        return -1;
    long v = 0;
    const char *p = s;
    for (; *p >= '0' && *p <= '9'; p++) {
        if (v > 100000000L) /* bound before the *10 overflows */
            return -1;
        v = v * 10 + (*p - '0');
    }
    long mult = 1;
    if (*p == 'k' || *p == 'K')
        mult = 1000, p++;
    else if (*p == 'M' || *p == 'm')
        mult = 1000000, p++;
    if (*p != '\0' || v > 100000000L / mult)
        return -1;
    *out = v * mult;
    return 0;
}

/* Apply one `ctx:` token (the text after "ctx:"): a comparison against
 * the entry's context window — >N >=N <N <=N =N (a bare N means "at
 * least N"), N a k/M-suffixed count. Bounds are inclusive; repeated
 * tokens intersect (`ctx:>64k ctx:<128k` is a range). 0 on success, -1
 * with a refusal in `err`. */
static int apply_ctx_token(ModelQuery *q, const char *spec, char *err,
                           size_t errcap)
{
    enum
    {
        OP_GE, /* >=N, and a bare N ("at least") */
        OP_GT, /* >N  */
        OP_LE, /* <=N */
        OP_LT, /* <N  */
        OP_EQ  /* =N  */
    } op = OP_GE;
    const char *n = spec;
    if (spec[0] == '>' && spec[1] == '=')
        n = spec + 2;
    else if (spec[0] == '>')
        op = OP_GT, n = spec + 1;
    else if (spec[0] == '<' && spec[1] == '=')
        op = OP_LE, n = spec + 2;
    else if (spec[0] == '<')
        op = OP_LT, n = spec + 1;
    else if (spec[0] == '=')
        op = OP_EQ, n = spec + 1;

    long v;
    if (parse_token_count(n, &v) != 0 || v <= 0) {
        snprintf(err, errcap,
                 "model: ctx: expects >N, >=N, <N, <=N or =N (e.g. ctx:>128k)");
        return -1;
    }
    long lo = 0, hi = 0; /* 0 = no bound */
    switch (op) {
    case OP_GE:
        lo = v;
        break;
    case OP_GT:
        lo = v + 1;
        break;
    case OP_LE:
        hi = v;
        break;
    case OP_LT:
        hi = v - 1;
        break;
    case OP_EQ:
        lo = hi = v;
        break;
    }
    if (lo && lo > q->ctx_min)
        q->ctx_min = lo;
    if (hi && (q->ctx_max == 0 || hi < q->ctx_max))
        q->ctx_max = hi;
    return 0;
}

/* Parse a `/model` argument into `q` (which the caller zeroes). One
 * scanner for the whole grammar: `cap:NAME`, `tag:NAME`, `ctx:<op>N`,
 * and free text (accumulated space-joined into q->text). 0 on success,
 * -1 with a refusal in `err` on a malformed token — never a silent
 * fallthrough to an id query. */
static int model_query_parse(const char *arg, ModelQuery *q, char *err,
                             size_t errcap)
{
    const char *p = arg;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        size_t len = (size_t)(p - tok);

        if (tok[0] == '@') {
            /* One release of the old spelling, refused with the fix:
             * `@` is the prompt's file-mention sigil now, and a user
             * who types the old token would otherwise get a filter
             * that silently means something else. */
            char cap[32];
            snprintf(cap, sizeof(cap), "%.*s", (int)(len - 1), tok + 1);
            if (capability_token(cap))
                snprintf(err, errcap, "model: '@%s' is now cap:%s", cap, cap);
            else
                snprintf(err, errcap,
                         "model: '@%s' is not a filter — capability tokens "
                         "are cap:vision, cap:image, cap:tools",
                         cap);
            return -1;
        } else if (len >= 4 && strncmp(tok, "cap:", 4) == 0) {
            char cap[32];
            snprintf(cap, sizeof(cap), "%.*s", (int)(len - 4), tok + 4);
            unsigned bit = capability_token(cap);
            if (!bit) {
                snprintf(err, errcap,
                         "model: unknown capability '%s' — one of cap:vision, "
                         "cap:image, cap:tools",
                         cap);
                return -1;
            }
            q->cap |= bit;
        } else if (len >= 4 && strncmp(tok, "tag:", 4) == 0) {
            if (len == 4) {
                snprintf(err, errcap, "model: tag: needs a name (tag:vision)");
                return -1;
            }
            if (q->tag[0]) {
                snprintf(err, errcap, "model: one tag: filter at a time");
                return -1;
            }
            size_t tlen = len - 4;
            if (tlen >= sizeof(q->tag))
                tlen = sizeof(q->tag) - 1;
            memcpy(q->tag, tok + 4, tlen);
            q->tag[tlen] = '\0';
        } else if (len >= 4 && strncmp(tok, "ctx:", 4) == 0) {
            char spec[32];
            snprintf(spec, sizeof(spec), "%.*s", (int)(len - 4), tok + 4);
            if (apply_ctx_token(q, spec, err, errcap) != 0)
                return -1;
        } else {
            /* Free text: accumulate, space-separated. */
            size_t used = strlen(q->text);
            if (used && used < sizeof(q->text) - 1) {
                q->text[used++] = ' ';
                q->text[used] = '\0';
            }
            if (used < sizeof(q->text) - 1) {
                size_t room = sizeof(q->text) - 1 - used;
                if (len > room)
                    len = room;
                memcpy(q->text + used, tok, len);
                q->text[used + len] = '\0';
            }
        }
    }
    return 0;
}

/* Is the query a plain text filter (no typed token)? The exact-id
 * escape hatch and the picker's pre-filter path apply only then. */
static int model_query_is_plain(const ModelQuery *q)
{
    return q->cap == 0 && !q->tag[0] && q->ctx_min == 0 && q->ctx_max == 0;
}

/* Append `s` to a meta column buffer, space-separated. */
static void meta_append(char *buf, size_t cap, size_t *off, const char *s)
{
    if (*off >= cap)
        return;
    int r = snprintf(buf + *off, cap - *off, "%s%s", *off ? " " : "", s);
    if (r > 0)
        *off += (size_t)r;
}

/* Right-column metadata for a model-picker row: the context window
 * (compact), then the capability badges — `ctx 👀 🖼 🔧`. Every field
 * is a POSITIVE claim only: vision/image_gen are 0 when the catalog
 * says nothing (an ids-only live catalog, an uncurated model) and that
 * is NOT "known absent", so no badge is shown for either; an unknown
 * context window (-1) is omitted too. Tools is tri-state (the
 * actionable wire truth the agent gates on — see NmModel), but the
 * badge reads the same way: 🔧 shows only for the positive claim
 * (tools == 1), never for 0 ("the catalog says nothing") nor -1 ("a
 * definite no" — a badge must never assert the negative). Text only —
 * the popup styles the whole column (nm_color_popup_meta). */
static void format_model_meta(const NmEntry *m, char *buf, size_t cap)
{
    if (cap == 0)
        return;
    buf[0] = '\0';
    size_t off = 0;
    if (m->context_length > 0) {
        /* Sized for the worst a long can print (19 digits + '.' +
         * fraction + unit + NUL = 23), like the status row's gauge: a
         * 16-byte buffer truncated a count past ~10^14 silently, which
         * -Wformat-truncation names at the snprintf. */
        char ctx[24];
        format_tokens(m->context_length, ctx, sizeof(ctx));
        meta_append(buf, cap, &off, ctx);
    }
    /* Badge width: 👀 (U+1F440) and 🔧 (U+1F527) are EAW=Wide, so
     * nacre's table already measures them two cells and the terminal
     * agrees — no selector needed. 🖼️ (U+1F5BC) is EAW=Neutral: bare,
     * the table sizes it ONE cell while the terminal presents the
     * emoji two, so its VS16 is LOAD-BEARING (without it the
     * right-aligned column is a cell off on every image_gen row,
     * exactly like the tool badges' U+270F/U+25B6). 🔧️ carries the
     * same selector as 🖼️ — belt and braces for a terminal whose text
     * default wins (the table is already right either way). */
    if (m->vision)
        meta_append(buf, cap, &off, "👀");
    if (m->image_gen)
        meta_append(buf, cap, &off, "🖼️");
    if (m->tools == 1)
        meta_append(buf, cap, &off, "🔧️");
}

/* The three outcomes of starting a catalog fetch (catalog_fetch_begin). */
typedef enum
{
    NM_CAT_FAIL = 0, /* no provider seam, or the begin failed */
    NM_CAT_FETCHING, /* in flight; *out is the source, the caller's */
    NM_CAT_READY     /* nothing to fetch; *out holds the cached answer */
} NmCatFetch;

/* Begin a catalog fetch for the ACTIVE provider over its async seam
 * (src/source.h's catalog source). ONE begin for both drivers — the
 * popup and the background warm — because they are one fetch: the
 * provider's models_begin refuses to stack, so a second one would
 * answer from the still-cold cache. A provider with no live seam (or
 * one gated off, or already cached) answers READY at once, which is
 * how the sync providers keep working through the same call. */
static NmCatFetch catalog_fetch_begin(NmChatApp *app, NmListSource **out)
{
    *out = NULL;
    if (!app->provider)
        return NM_CAT_FAIL;
    NmListSource *s = nm_source_catalog_create(app->provider, app->base_url,
                                               endpoint_key(app, app->provider));
    if (!s)
        return NM_CAT_FAIL;
    if (nm_source_fetch_begin(s, NULL) != 0) {
        nm_source_free(s);
        return NM_CAT_FAIL;
    }
    *out = s;
    return nm_source_step(s) == NM_FETCH_PENDING ? NM_CAT_FETCHING
                                                 : NM_CAT_READY;
}

/* Open the models popup over the catalog SOURCE (src/source.h), which
 * drives the provider's async catalog seam — a wire catalog is fetched
 * without ever blocking the event loop: the popup opens when it lands
 * (catalog_step), with the note below for the gap. `q` is the parsed
 * catalog filter (ModelQuery: free text, capabilities, tag, context
 * bounds); a zeroed one is "every model". Popups are modal: one fetch
 * in flight; a second /model while one runs says so rather than
 * stacking. */
static void open_models_popup(NmChatApp *app, const ModelQuery *q)
{
    if (app->catalog_src) {
        const char *name = app->provider ? app->provider->name : "model";
        if (app->catalog_popup) {
            /* One popup fetch at a time: a second /model says so rather
             * than stacking (or restacking) a fetch. */
            sys_line(app, "still loading the %s model catalog…", name);
            return;
        }
        /* A background warm is in flight: adopt it — its landing opens
         * the picker with THIS query instead of nothing. */
        app->catalog_popup = 1;
        app->catalog_query = *q;
        sys_line(app, "loading the %s model catalog…", name);
        return;
    }
    NmListSource *s = NULL;
    switch (catalog_fetch_begin(app, &s)) {
    case NM_CAT_FETCHING:
        /* A wire catalog: the fetch is in flight. The popup opens when
         * it lands (nm_chat_app_external_ready / tick -> catalog_step),
         * so the UI thread is never blocked on the round trip. */
        app->catalog_src = s;
        app->catalog_popup = 1;
        app->catalog_query = *q;
        sys_line(app, "loading the %s model catalog…", app->provider->name);
        return;
    case NM_CAT_READY:
        show_models_popup(app, s, q);
        nm_source_free(s);
        return;
    default:
        sys_line(app, "no models in the catalog");
        return;
    }
}

/* Warm the ACTIVE provider's catalog in the BACKGROUND: one fetch, no
 * popup, no line. The picker was the only warm site, so a session that
 * never opened it — the common case, since the model id is persisted
 * in the config shadow — read the catalog COLD all session: a
 * wire-catalog model outside the provider's static fallback showed
 * `11k/-` in the status row for the whole chat (and the tier, the
 * `context-pressure` reminder and the first round's tool-use claim
 * resolved cold with it). Every one of those readers resolves at the
 * point of use from `models_cached` (agent.c's model_entry), so the
 * fix is a warm, not a push.
 *
 * The prompt's vision clause is NOT part of this: it is a fact about
 * the model assembled ONCE at construction, inside the provider's
 * cached prefix (the recorded decision — no async pre-flight on the
 * agent), so a warm that lands later moves the gauge and the claims
 * that are read at their point of use, never the prefix.
 *
 * Gated on the unbidden-fetch knob (nm_unbidden_fetch_enabled): a warm
 * is traffic the user did NOT ask for, which is exactly what
 * `NM_NO_UNBIDDEN_FETCH` suppresses — the picker's fetch is bidden,
 * this one is not. That keeps `make check` and the wire-replay tool
 * (both of which set the knob, the latter because its server holds
 * only chat completions) free of surprise /models GETs. */
void nm_chat_app_warm_catalog(NmChatApp *app)
{
    if (!app || app->catalog_src)
        return; /* a fetch is already in flight (a warm, or the picker) */
    if (!nm_unbidden_fetch_enabled())
        return;
    NmListSource *s = NULL;
    if (catalog_fetch_begin(app, &s) != NM_CAT_FETCHING) {
        /* Nothing is in flight: READY (already cached, or a provider
         * with no live seam) and FAIL both leave the source the begin
         * handed back to the CALLER (open_models_popup's READY arm
         * frees it the same way). Dropping it here leaked one
         * NmListSource per warm — a sync provider, or a catalog a
         * picker visit already cached (found by the ASan gate). */
        nm_source_free(s);
        return;
    }
    app->catalog_src = s;
    app->catalog_popup = 0;
    memset(&app->catalog_query, 0, sizeof(app->catalog_query));
}

/* Drive the in-flight catalog fetch (the event loop's fd-ready, and the
 * tick's deadline). On a terminal status the popup opens with the
 * remembered query — the source already holds the live catalog, or the
 * static fallback when the fetch failed. A background warm ends here
 * too, silently either way: the user asked for nothing, and a failure
 * leaves exactly the cold-cache degradation it was trying to improve
 * (the picker is still the place that reports a fetch failure). */
static void catalog_step(NmChatApp *app)
{
    if (!app || !app->catalog_src)
        return;
    NmFetchStatus st = nm_source_step(app->catalog_src);
    if (st == NM_FETCH_PENDING)
        return;
    NmListSource *s = app->catalog_src;
    int popup = app->catalog_popup;
    app->catalog_src = NULL;
    app->catalog_popup = 0;
    if (popup) {
        if (st != NM_FETCH_OK)
            sys_line(app, "note: could not load the live %s catalog — showing "
                          "the built-in list",
                     app->provider ? app->provider->name : "model");
        show_models_popup(app, s, &app->catalog_query);
    }
    /* Either landing changed the frame — the popup arm posted the note
     * and opened the picker; the warm arm moved the gauge and the tier
     * colour (the cache it filled). No wake is owed: every path here
     * runs inside a dispatch (an fd-ready, a tick), and the loop paints
     * the batch it dispatched. */
    nm_source_free(s);
}

void nm_chat_app_warm_credits(NmChatApp *app)
{
    if (!app || !app->provider)
        return;
    if (!nm_unbidden_fetch_enabled())
        return;
    const char *key = endpoint_key(app, app->provider);
    nm_credits_fetch_begin(app->provider->id, app->base_url, key);
}

static void credits_step(NmChatApp *app)
{
    if (!app || !app->provider)
        return;
    NmCatalogStatus st = nm_credits_fetch_step(app->provider->id);
    if (st == NM_CATALOG_PENDING)
        return;
    compose_status(app);
}

/* Does the entry pass the parsed filter? Capabilities, tag and context
 * bounds all AND together; an unknown context window (-1) never
 * satisfies a bound (the catalog did not claim one). */
static int model_query_match(const ModelQuery *q, const NmEntry *m)
{
    if ((q->cap & NM_CAP_VISION) && !m->vision)
        return 0;
    if ((q->cap & NM_CAP_IMAGE) && !m->image_gen)
        return 0;
    /* The tool filter matches the 🔧 badge's own claim (tools == 1), so
     * the view, the badge and the wire gate agree: 0 ("says nothing")
     * and -1 ("listed without tools") both fail it — a query answers
     * with models that CLAIM the capability. */
    if ((q->cap & NM_CAP_TOOLS) && m->tools != 1)
        return 0;
    if (q->tag[0] && !entry_has_tag(m, q->tag))
        return 0;
    if (q->ctx_min || q->ctx_max) {
        if (m->context_length < 0)
            return 0;
        if (q->ctx_min && m->context_length < q->ctx_min)
            return 0;
        if (q->ctx_max && m->context_length > q->ctx_max)
            return 0;
    }
    return 1;
}

/* The note for a filtered view that matched nothing — a capability-only
 * query keeps its named answer; anything combined is generic. */
static void report_no_models(NmChatApp *app, const ModelQuery *q)
{
    int cap_only = !q->tag[0] && !q->ctx_min && !q->ctx_max;
    if (q->text[0])
        sys_line(app, "no models match '%s'", q->text);
    else if (cap_only && q->cap == NM_CAP_VISION)
        sys_line(app, "no vision models in the catalog");
    else if (cap_only && q->cap == NM_CAP_IMAGE)
        sys_line(app, "no image-generating models in the catalog");
    else if (cap_only && q->cap == NM_CAP_TOOLS)
        sys_line(app, "no tool-capable models in the catalog");
    else
        sys_line(app, "no models match the filter");
}

/* Build and show the popup from a source whose fetch has completed.
 * Popups are modal: each row carries a right-aligned metadata column
 * (format_model_meta) — the id is the item's value, the metadata is
 * display-only, so compose never sees it and nothing needs stripping. */
static void show_models_popup(NmChatApp *app, NmListSource *s,
                              const ModelQuery *q)
{
    size_t n = 0;
    const NmEntry *models = nm_source_items(s, &n);
    if (!models || n == 0) {
        sys_line(app, "no models in the catalog");
        return;
    }
    /* Rows point at the source's own ids (nacre copies every string at
     * set_items, so no row storage is needed); only the formatted meta
     * column is fresh. Everything is sized by the catalog — a fixed
     * bound silently truncates a live one (OpenRouter's ran to 464
     * entries, Sep 2026; a 128-row cap hid every model past the cut,
     * which surfaced as "only one image_gen model": the other ten sat
     * beyond it). One block per popup open, freed on return. */
    const char **rows;
    const char **merows;
    char (*metas)[40];
    char *block = malloc(n * (2 * sizeof *rows + sizeof *metas));
    if (!block) {
        sys_role(app, NM_SGR_ERROR, "out of memory");
        return;
    }
    rows = (const char **)block;
    merows = rows + n;
    metas = (char (*)[40])(merows + n);
    const char *active = NULL;
    const char *active_meta = NULL;
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        const NmEntry *m = &models[i];
        if (!model_query_match(q, m))
            continue;
        rows[count] = m->id;
        format_model_meta(m, metas[count], sizeof(metas[count]));
        merows[count] = metas[count];
        /* The active entry is the caller's prepend; the item VALUE is
         * the bare id (the metadata is a separate column, so there is
         * nothing to strip and no row-vs-id dedup mismatch). A filtered
         * view omits the active model when it does not pass the filter
         * (the answer is about the filter). */
        if (app->model && strcmp(m->id, app->model) == 0) {
            active = rows[count];
            active_meta = merows[count];
        }
        count++;
    }
    if (count == 0) {
        free(block);
        report_no_models(app, q);
        return;
    }
    const char *text = q->text[0] ? q->text : NULL;
    if (!popup_show_with_active(app, POPUP_MODELS, "models", active,
                                active_meta, rows, merows, count, text)) {
        report_no_models(app, q);
    }
    free(block);
}

/* Open the providers popup over the registry source (the same
 * truth the router reads), pre-filtered by `query`. */
static void open_providers_popup(NmChatApp *app, const char *query)
{
    const NmProvider *providers[NM_PROVIDER_MAX];
    size_t n = 0;
    nm_provider_list(providers, &n);
    if (n > NM_PROVIDER_MAX)
        n = NM_PROVIDER_MAX;

    const char *ids[NM_PROVIDER_MAX];
    for (size_t i = 0; i < n; i++)
        ids[i] = providers[i]->name;
    if (!popup_show_with_active(app, POPUP_PROVIDERS, "providers",
                                app->provider ? app->provider->name : NULL,
                                NULL, ids, NULL, (int)n, query)) {
        sys_line(app, "no providers match '%s'", query);
    }
}

/* Returns 1 when the switch happened, 0 when the name is unknown. */
/* ---------------------------------------------------------------- */
/* The fresh-chat boundary                                           */
/* ---------------------------------------------------------------- */

/* Every place that ends a conversation and starts another — the
 * /provider switch, /session load and /new — crosses ONE boundary, and
 * the boundary is this function: the reset those sites used to carry
 * verbatim, in one place. The pending set dies with the history it
 * indexed (an id into a dead store is worse than a lost attachment),
 * the hint is chat-scoped like the ids, the record resets BEFORE any
 * notice line the caller prints (they are the fresh transcript's first
 * events), and the stream hold-backs and the owed separator reset with
 * the transcript. Returns the dropped count so each site reports it in
 * its own order (chat_boundary_report_drops); what a site drops BESIDES
 * the boundary — the provider switch's catalog teardown and agent
 * rebuild — stays at the site. */
static size_t chat_boundary(NmChatApp *app)
{
    size_t dropped = app->n_pending;
    pending_clear(app);
    nm_clip_ui_cancel_stale(app->clip);
    nm_clip_term_cancel_stale(app->cterm);
    app->image_hint_shown = 0; /* the hint is chat-scoped, like the ids */
    nm_transcript_reset(app->record);
    send_msg(app, tui_msg_transcript_clear());
    hold_discard(app, NM_STREAM_ID_CONTENT);
    hold_discard(app, NM_STREAM_ID_REASONING);
    app->pending_sep = 0;
    app->reasoning_open = 0;
    return dropped;
}

/* The boundary's attachment report — one sentence, every site, never
 * silent. */
static void chat_boundary_report_drops(NmChatApp *app, size_t dropped)
{
    if (!dropped)
        return;
    sys_line(app, "image: %zu pending attachment%s dropped with the "
                  "session",
             dropped, dropped == 1 ? "" : "s");
}

static int switch_provider(NmChatApp *app, const char *name)
{
    const NmProvider *p = nm_provider_by_name(name);
    if (!p) {
        /* The error carries the vocabulary: list the valid names. */
        const NmProvider *providers[NM_PROVIDER_MAX];
        size_t n = 0;
        nm_provider_list(providers, &n);
        char buf[512];
        int off = snprintf(buf, sizeof(buf),
                           "%s"
                           "nevermore: unknown provider '%s' — one of:",
                           nm_sgr(NM_SGR_ERROR, color_depth(app)), name);
        for (size_t i = 0; i < n && i < NM_PROVIDER_MAX && off > 0 &&
                           (size_t)off < sizeof(buf);
             i++) {
            int m = snprintf(buf + off, sizeof(buf) - (size_t)off, " %s",
                             providers[i]->name);
            if (m < 0)
                break;
            off += m;
        }
        sys_line(app, "%s", buf);
        return 0;
    }
    /* New chat: the shared boundary (chat_boundary — the pending set,
     * the hint, the record, the hold-backs and the owed separator),
     * then the parts only a provider switch carries. */
    size_t dropped = chat_boundary(app);
    /* A catalog fetch for the OLD provider is dropped with the session
     * (a popup would otherwise open on a catalog nobody asked for, and
     * a warm would fill the wrong provider's cache). */
    nm_source_free(app->catalog_src);
    app->catalog_src = NULL;
    app->catalog_popup = 0;
    /* The store is the per-provider model memory: re-resolve the model
     * for the NEW provider, so a switch to one with no memory lands on
     * the ask instead of carrying the previous provider's id (the "no
     * implicit model" bug in its other dress). With no store there is
     * no memory to consult, so the model the app was given stands. */
    char *next_model = NULL;
    if (app->cfg) {
        const char *m = nm_config_model_for(app->cfg, p->name, NULL);
        if (m && *m)
            next_model = strdup(m);
    } else if (app->model) {
        next_model = strdup(app->model);
    }
    free(app->model);
    app->model = next_model;
    build_agent(app, p);
    sys_line(app, "— provider: %s (fresh session) —", p->name);
    warn_missing_key(app, p);
    /* The new provider's balance store is a different one: the old
     * provider's failed-attempt backoff must not delay its idle
     * refresh. */
    app->credits_retry_at = 0;
    /* The new provider's catalog is a different cache: warm it in the
     * background, exactly as startup does — otherwise the gauge (and
     * the claims) read the new provider cold until a picker visit. */
    nm_chat_app_warm_catalog(app);
    nm_chat_app_warm_credits(app);
    if (!app->model)
        no_model_notice(app);
    chat_boundary_report_drops(app, dropped);
    return 1;
}

/* ---------------------------------------------------------------- */
/* Config write-back (the shadow layer)                             */
/* ---------------------------------------------------------------- */

/* Persist one setting on the shadow layer and clear the machinery's
 * runtime layer for it (that layer outranks the shadow, so a valid write
 * must supersede it for the machinery to see the new value). Returns 0
 * on success, -1 when the key or the value was refused, or the file
 * could not be written — the caller owns the refusal's own words (a
 * validation message, a file failure). */
static int config_persist(NmChatApp *app, const char *key, const char *value)
{
    if (nm_config_shadow_set(app->cfg, key, value) != 0)
        return -1;
    nm_config_runtime_clear(app->cfg, key);
    return 0;
}

/* The tail of every write report: where the change landed, and whether a
 * higher layer (the environment, or the command line) pins this run —
 * ONE sentence behind every command that changes a setting. `head` is
 * the caller's own spelling of the fact ("config: rounds = 4",
 * "model: m1"). */
static const char *app_config_resolve(const NmChatApp *app, const char *key,
                                      NmCfgSource *src);
static void report_write(NmChatApp *app, const char *key, const char *head)
{
    NmCfgSource upper = NM_CFG_DEFAULT;
    app_config_resolve(app, key, &upper);
    if (upper == NM_CFG_ENV || upper == NM_CFG_CLI) {
        const char *pin;
        if (upper == NM_CFG_CLI)
            pin = "the command line";
        else if (strcmp(key, NM_CFG_KEY_MODEL) == 0)
            pin = NM_ENV_MODEL; /* the model has no key's env name */
        else
            pin = nm_config_env_name(key);
        sys_line(app, "%s — saved to the session shadow, but %s pins this "
                      "run (unset it to make the choice effective)",
                 head, pin ? pin : "a higher layer");
    } else {
        sys_line(app, "%s — saved to the session shadow", head);
    }
}

/* Persist a runtime change and report it. The shadow records exactly
 * what the user typed (that is the file's whole meaning); the report
 * line then says where the change lands — and, when a higher layer
 * (environment or the command line) pins this run, that it is inert
 * until that layer is unset. Without a config handle nothing is
 * persisted and `line` prints bare (tests, embedded use). */
static void persist_and_report(NmChatApp *app, const char *key,
                               const char *value, const char *line)
{
    if (!app->cfg) {
        sys_line(app, "%s", line);
        return;
    }
    /* A model is persisted per provider (`model.<provider>`): a model id
     * belongs to ONE provider, so the scoped spelling is the memory.
     * The report still keys off `model`, whose resolution sees the
     * run-level pin (-m / $NEVERMORE_MODEL are not memory, and they
     * belong to the provider they were bound to). */
    char scoped[NM_CFG_SCOPED_KEY];
    const char *write_key = key;
    if (strcmp(key, NM_CFG_KEY_MODEL) == 0 && app->provider) {
        snprintf(scoped, sizeof(scoped), "%s.%s", key, app->provider->name);
        write_key = scoped;
    }
    if (config_persist(app, write_key, value) != 0) {
        sys_line(app, "%s — not saved (shadow file unavailable)", line);
        return;
    }
    report_write(app, key, line);
}

/* Resolve a config key the way THIS app sees it. Two families differ
 * from the store's plain resolution: `model` is scoped by the app's
 * ACTIVE provider (a /provider switch, or a pinned run, can move that
 * away from the store's own `provider`), and the three pricing/routing
 * knob bases are scoped the same way. /config and the commands then
 * show the value the next request will actually use — never a stale
 * scoped one. */
static const char *app_config_resolve(const NmChatApp *app, const char *key,
                                      NmCfgSource *src)
{
    if (app->provider && strcmp(key, NM_CFG_KEY_MODEL) == 0)
        return nm_config_model_for(app->cfg, app->provider->name, src);
    return nm_config_resolve(app->cfg, key, src);
}

/* One config row — the ONE spelling /config and the knob commands
 * print: the key, the value, and the layer that dictates it. The layer
 * is the view's own; a surface that knows better than the store (a
 * frozen echo, an inert latch, the terminal's own answer) passes its
 * own words.
 *
 * Columns are padded by DISPLAY WIDTH (columns.h), never by printf's
 * byte field width: a value carrying a wide or combining character
 * would otherwise push the layer column right on exactly the rows that
 * have one. */
static void config_row(NmChatApp *app, const char *key, NmCfgView view,
                       const char *layer)
{
    sys_line(app, "  %s%*s %s%*s (%s)", key, nm_columns_needed(key, 20), "",
             view.value, nm_columns_needed(view.value, 14), "",
             layer ? layer : view.layer);
}

/* The overview row's EFFECTIVE value and layer for ONE plain key: the
 * store's resolution, corrected by the surfaces that know better than
 * the store (a frozen echo, an inert family latch, the terminal's own
 * kbd answer). ONE helper behind /config's listing and the /config
 * <key> card, so the card can never disagree with the overview. */
static NmCfgView config_row_effective(NmChatApp *app, const char *k,
                                      const char **layer)
{
    NmCfgSource src = NM_CFG_DEFAULT;
    const char *v = app_config_resolve(app, k, &src);
    NmCfgView view = nm_config_view(v, src);
    /* NULL = the view's own layer; a surface that knows better than the
     * store names its own below. */
    const char *l = NULL;
    /* The reasoning echo can be FROZEN for this conversation: once
     * a request has carried a trace, the mode sent then holds (a
     * prefix that gains or loses the field is a different prefix —
     * prompt cache). Show what the NEXT request will use, not what
     * the store says. */
    if (strcmp(k, NM_CFG_KEY_REASONING_ECHO) == 0 && app->agent) {
        NmReasoningEcho eff = nm_agent_reasoning_echo(app->agent);
        if (nm_agent_reasoning_echo_frozen(app->agent)) {
            view.value = nm_config_reasoning_echo_name(eff);
            l = "frozen this chat";
        }
    }
    /* The signature echo freezes on its OWN latch — so it shows the
     * frozen mode when latched, and the store's value otherwise. */
    if (strcmp(k, NM_CFG_KEY_SIGNATURE_ECHO) == 0 && app->agent) {
        NmReasoningEcho eff = nm_agent_signature_echo(app->agent);
        if (nm_agent_signature_echo_frozen(app->agent)) {
            view.value = nm_config_reasoning_echo_name(eff);
            l = "frozen this chat";
        }
    }
    /* A latched family is INERT while the policy is off: the walk
     * neither earns nor honours it (family_skip is the one switch
     * the user owns). The value stays visible — /config reset is
     * what clears it — so say what it is doing: nothing. */
    if (strcmp(k, NM_CFG_KEY_SKIP_FAMILIES) == 0 &&
        !nm_connection_family_skip() && v && strcmp(v, "none") != 0)
        l = "inert: family_skip off";
    /* The keyboard protocol tier is the TERMINAL's answer, not the
     * store's value: `auto` means "if the terminal answers", so say
     * what it answered. */
    if (strcmp(k, NM_CFG_KEY_KBD) == 0 && v && strcmp(v, "auto") == 0 &&
        app->rt) {
        const TuiTerminalProfile *p = tui_runtime_terminal_profile(app->rt);
        l = (p && p->resolved && p->kbd_protocol) ? "terminal: kitty protocol"
                                                  : "terminal: legacy encodings";
    }
    /* The color tier is the TERMINAL's answer too, when `auto` means
     * "the terminal's own answer": name the table the paint actually
     * uses — the same disclosure the kbd row gives. The fact is
     * color_depth()'s own resolution (the probe's truecolor once the
     * runtime resolved, the construction-time env hint before that), so
     * the row can never disagree with what is on screen. */
    if (strcmp(k, NM_CFG_KEY_COLOR) == 0 && v && strcmp(v, "auto") == 0)
        l = (color_depth(app) == NM_COLOR_RGB) ? "terminal: truecolor"
                                               : "terminal: 16 colors";
    if (layer)
        *layer = l;
    return view;
}

/* /config: the store's current state. The paths first (that is the
 * question the command answers), then one row per key — the EFFECTIVE
 * value (including a machinery-written runtime latch) and the layer
 * that dictates it. Every row goes through config_row over an
 * nm_config_view, so a key with no built-in default reads `- (unset)`
 * here exactly as it does from its own command. */
static void print_config(NmChatApp *app)
{
    if (!app->cfg) {
        sys_line(app, "no config: this session does not persist settings");
        return;
    }
    sys_line(app, "user    %s%s", nm_config_user_path(),
             nm_config_user_present(app->cfg) ? "" : " (absent)");
    int n = nm_config_shadow_count(app->cfg);
    sys_line(app, "shadow  %s (%d key%s)", nm_config_shadow_path(), n,
             n == 1 ? "" : "s");
    for (size_t i = 0; nm_config_key_at(i); i++) {
        const char *k = nm_config_key_at(i);
        const char *layer = NULL;
        NmCfgView view = config_row_effective(app, k, &layer);
        config_row(app, k, view, layer);
    }
    /* The ACTIVE provider's pricing/routing knobs: the canonical place
     * for them (the value the next request will carry, `-` when unset),
     * so the generic scoped loop below skips these three bases for this
     * provider — one fact, one row. A provider with no vocabulary has no
     * such rows at all: three "no such key" lines on every profile would
     * be noise. */
    if (app->provider && app->provider->knobs) {
        for (size_t b = 0; APP_KNOB_BASES[b]; b++) {
            const char *base = APP_KNOB_BASES[b];
            if (!app_knob_declared(app, base))
                continue;
            char k[NM_CFG_SCOPED_KEY];
            app_knob_key(app, base, k, sizeof(k));
            NmCfgSource src = NM_CFG_DEFAULT;
            const char *v = app_knob_value(app, base, &src);
            config_row(app, k, nm_config_view(v, src), NULL);
        }
    }
    /* The ACTIVE provider's model — the value the next request will use,
     * with the layer that dictates it (a `-m` / $NEVERMORE_MODEL pin
     * included). It is the ONLY row for this provider's model: the
     * scoped loop below skips it, and other providers' memories still
     * list as facts. */
    if (app->provider) {
        char k[NM_CFG_SCOPED_KEY];
        snprintf(k, sizeof(k), "%s.%s", NM_CFG_KEY_MODEL,
                 app->provider->name);
        NmCfgSource src = NM_CFG_DEFAULT;
        const char *v =
            nm_config_model_for(app->cfg, app->provider->name, &src);
        config_row(app, k, nm_config_view(v, src), NULL);
    }
    /* The reasoning effort: agent-owned runtime state (never a store
     * key), shown for every provider — unset is a fact, and an
     * unsupported model says so on the accepted line. The layer is
     * "this chat" when set, `unset` when not (the view's own). */
    if (app->agent) {
        const char *eff = nm_agent_effort(app->agent);
        config_row(app, "reasoning_effort",
                   nm_config_view(eff, NM_CFG_DEFAULT),
                   eff ? "this chat" : NULL);
        const char *levels = nm_agent_effort_levels(app->agent);
        if (levels)
            sys_line(app, "  accepted: %s", levels);
    }
    /* The provider-scoped keys actually set, after the plain ones: the
     * per-provider model memory and the other providers' knobs. This
     * provider's own rows (its model above, its three knobs above) are
     * skipped here — one fact, one row. */
    char own_model[NM_CFG_SCOPED_KEY];
    own_model[0] = '\0';
    if (app->provider)
        snprintf(own_model, sizeof(own_model), "%s.%s", NM_CFG_KEY_MODEL,
                 app->provider->name);
    for (size_t i = 0;; i++) {
        const char *k = nm_config_scoped_key_at(app->cfg, i);
        if (!k)
            break;
        if (app->provider && strcmp(k, own_model) == 0)
            continue;
        if (app->provider && app_knob_key_is_this_provider(app, k))
            continue;
        NmCfgSource src = NM_CFG_DEFAULT;
        const char *v = nm_config_resolve(app->cfg, k, &src);
        config_row(app, k, nm_config_view(v, src), NULL);
    }
    /* The one-line pointer to the detail card: the overview stays a
     * dense dump (progressive disclosure — the explanation is a
     * keystroke away, not printed thirty times over). */
    sys_line(app, "/config <key> explains one key");
}

/* One line of truth when an echo change cannot take effect yet: the mode
 * is frozen for this conversation, because a request has already carried
 * the field (the prefix — and with it the provider's cached prefix — must
 * not change shape mid-conversation; see
 * nm_agent_reasoning_echo_frozen / nm_agent_signature_echo_frozen).
 * Silence when the change matches the frozen mode: nothing is being
 * overridden. The two knobs freeze independently, so each key asks its
 * own latch. */
static void note_frozen_echo(NmChatApp *app, const char *key)
{
    if (!app->agent || !app->cfg || !key)
        return;
    int reasoning = strcmp(key, NM_CFG_KEY_REASONING_ECHO) == 0;
    int signature = strcmp(key, NM_CFG_KEY_SIGNATURE_ECHO) == 0;
    if (!reasoning && !signature)
        return;
    int frozen_flag = reasoning ? nm_agent_reasoning_echo_frozen(app->agent)
                                : nm_agent_signature_echo_frozen(app->agent);
    if (!frozen_flag)
        return;
    NmReasoningEcho frozen = reasoning ? nm_agent_reasoning_echo(app->agent)
                                       : nm_agent_signature_echo(app->agent);
    /* What the change WOULD do (the store's key; there is no provider
     * layer) — the agent's own resolution with the freeze
     * ignored, so a reset back to the built-in default (which leaves
     * the effective mode unchanged) is correctly silent. */
    NmReasoningEcho after = reasoning
                                ? nm_agent_reasoning_echo_next(app->agent)
                                : nm_agent_signature_echo_next(app->agent);
    if (after == frozen)
        return;
    if (reasoning)
        sys_line(app, "config: the reasoning echo is frozen at '%s' for "
                      "this conversation (a request already carried a "
                      "trace) — the change applies to the next chat",
                 nm_config_reasoning_echo_name(frozen));
    else
        sys_line(app, "config: the signature echo is frozen at '%s' for "
                      "this conversation (a request already carried a "
                      "reasoning_details field) — the change applies to "
                      "the next chat",
                 nm_config_reasoning_echo_name(frozen));
}

/* The effort write path (defined with /effort below): /config set
 * and reset route reasoning_effort through it. */
static int effort_apply(NmChatApp *app, const char *arg,
                        const char **resolved);

/* Apply one key from the store: clears the machinery's runtime layer
 * for it (if any) so the persisted layer below shows through, then
 * drops the shadow line so the user config / built-in default applies.
 * The machinery re-reads the store at its next point of use, so there
 * is nothing to push. Returns 1 if the files were written (or there
 * was no shadow to write), 0 on a write failure. */
static int config_apply_reset(NmChatApp *app, const char *key)
{
    nm_config_runtime_clear(app->cfg, key);
    if (nm_config_shadow_reset(app->cfg, key) != 0)
        return 0;
    /* A cleared family latch must be re-earned (and re-announced). */
    if (!key || strcmp(key, NM_CFG_KEY_SKIP_FAMILIES) == 0)
        app->skipped_families = 0;
    /* The effort is runtime state, so a reset — all, or this key —
     * clears it with everything else. */
    if ((!key || strcmp(key, "reasoning_effort") == 0) && app->agent)
        nm_agent_set_effort(app->agent, NULL);
    return 1;
}

/* /config reset [key|all]: drop the shadow line AND any runtime layer
 * so the layer below applies again. `key` NULL = every key. */
static void config_reset(NmChatApp *app, const char *key)
{
    /* The effort needs no cfg: a session without one still clears. */
    if (key && strcmp(key, "reasoning_effort") == 0) {
        if (app->agent)
            nm_agent_set_effort(app->agent, NULL);
        sys_line(app, "config: reasoning_effort reset");
        return;
    }
    if (!app->cfg) {
        sys_line(app, "no config: this session does not persist settings");
        return;
    }
    if (key && strcmp(key, NM_CFG_KEY_MODEL) == 0) {
        sys_role(app, NM_SGR_ERROR,
                 "config: 'model' is remembered per provider — reset "
                 "'model.<provider>'");
        return;
    }
    if (key && strcmp(key, "reasoning_effort") != 0 &&
        !nm_config_env_name(key) && !nm_config_scoped_key_ok(key)) {
        sys_role(app, NM_SGR_ERROR, "config: unknown key '%s'",
                 key);
        return;
    }
    if (!config_apply_reset(app, key)) {
        sys_role(app, NM_SGR_ERROR, "config: could not write the shadow file");
        return;
    }
    if (key)
        sys_line(app, "config: %s reset", key);
    else
        sys_line(app, "config: all keys reset");
    note_frozen_echo(app, key);
}

/* The accepted-value grammar for the invalid-value refusal — the SAME
 * words the /config card prints, so the refusal and the card cannot
 * disagree: the key table's `vals` for a plain key, the provider's own
 * vocabulary for a scoped base (a model id for the memory), the
 * current model's levels for the reasoning effort. Empty when nothing
 * better than "invalid" is known. */
static void config_value_space(NmChatApp *app, const char *key, char *out,
                               size_t cap)
{
    out[0] = '\0';
    if (strcmp(key, "reasoning_effort") == 0) {
        const char *levels =
            app->agent ? nm_agent_effort_levels(app->agent) : NULL;
        snprintf(out, cap, "%s", levels ? levels : "");
        return;
    }
    if (nm_config_scoped_key_ok(key)) {
        char base[NM_CFG_SCOPED_KEY];
        const char *dot = strchr(key, '.');
        size_t blen = (size_t)(dot - key);
        if (blen >= sizeof(base))
            blen = sizeof(base) - 1;
        memcpy(base, key, blen);
        base[blen] = '\0';
        if (strcmp(base, NM_CFG_KEY_MODEL) == 0) {
            snprintf(out, cap, "a model id; set with /model");
            return;
        }
        knob_value_space(app, base, out, cap);
        return;
    }
    const char *vals = nm_config_key_values(key);
    if (vals)
        snprintf(out, cap, "%s", vals);
}

/* /config set <key> <value>: validate + normalize + persist one plain
 * key on the shadow layer, clearing its runtime layer first (so the
 * user's write is what the machinery sees). provider/model are set by
 * their own commands (the picker), never here. */
static void config_set(NmChatApp *app, const char *key, const char *value)
{
    /* `reasoning_effort` is not a store key: it is agent-owned
     * runtime state, so this is the /effort setter by another name
     * (one write path, nothing persisted). It needs no cfg. */
    if (strcmp(key, "reasoning_effort") == 0) {
        if (!app->agent) {
            sys_role(app, NM_SGR_ERROR, "config: no agent");
            return;
        }
        const char *resolved = NULL;
        if (effort_apply(app, value, &resolved))
            sys_line(app, "config: reasoning_effort = %s",
                     resolved ? resolved : "-");
        return;
    }
    if (!app->cfg) {
        sys_line(app, "no config: this session does not persist settings");
        return;
    }
    /* `model` is not a key: it is remembered per provider, so the only
     * write paths are /model and the scoped spelling. */
    if (strcmp(key, NM_CFG_KEY_MODEL) == 0) {
        sys_role(app, NM_SGR_ERROR,
                 "config: 'model' is remembered per provider — use /model, "
                 "or 'model.<provider>'");
        return;
    }
    /* A scoped key (`<base>.<provider>`) is a key in its own right: the
     * model memory and the active provider's three pricing/routing
     * knobs are all written this way. */
    int scoped = nm_config_scoped_key_ok(key);
    if (!scoped && !nm_config_env_name(key)) {
        sys_role(app, NM_SGR_ERROR, "config: unknown key '%s'",
                 key);
        return;
    }
    if (!scoped && strcmp(key, NM_CFG_KEY_PROVIDER) == 0) {
        sys_role(app, NM_SGR_ERROR, "config: use /provider for '%s'",
                 key);
        return;
    }
    if (!*value) {
        sys_role(app, NM_SGR_ERROR, "config: set %s needs a value",
                 key);
        return;
    }
    /* Validate + persist first: an invalid value must not disturb the
     * runtime layer (the machinery's value stands). The refusal names
     * the accepted grammar (config_value_space — the same words the
     * card prints) so the user never has to go hunting for a legal
     * spelling. */
    if (config_persist(app, key, value) != 0) {
        char space[256];
        config_value_space(app, key, space, sizeof(space));
        if (*space)
            sys_role(app, NM_SGR_ERROR,
                     "config: %s: invalid value '%s' — accepted: %s",
                     key, value, space);
        else
            sys_role(app, NM_SGR_ERROR, "config: %s: invalid value '%s'",
                     key, value);
        return;
    }
    /* Read back after the write: the value shown is the normalized
     * one, and the layer that actually decides it is the one the report
     * names (the env/CLI pin is reported as inert, like every other
     * write). */
    const char *eff = nm_config_resolve(app->cfg, key, NULL);
    char line[SYS_LINE_BUF];
    snprintf(line, sizeof(line), "config: %s = %s", key, eff ? eff : value);
    report_write(app, key, line);
    note_frozen_echo(app, key);
}

/* ---------------------------------------------------------------- */
/* /routing, /tier, /maxprice and /preset (the friendly surface)     */
/* ---------------------------------------------------------------- */

/* One refusal for a provider with no such vocabulary: the words are the
 * provider's OWN, so a provider with no vocabulary has no routing
 * mode to name — the
 * refusal comes from the vocabulary hook, never from a hardcoded
 * provider name. */
static void knob_refuse_unknown(NmChatApp *app, const char *base)
{
    sys_role(app, NM_SGR_ERROR,
             "%s: provider '%s' has no '%s' key — the pricing and routing "
             "knobs are the provider's own vocabulary",
             base, app->provider ? app->provider->name : "?", base);
}

/* One knob, the thin surface D12 of the routing plan asks for: with no
 * argument, print the row (config_row over an nm_config_view — the same
 * spelling /config prints) and the accepted spellings; with one,
 * validate it, persist it through config_persist (the same write path
 * /config uses) and report the resolved value. The store owns the value
 * and the layering; the command owns the spelling list and the head of
 * its own report. */
static void knob_command(NmChatApp *app, const char *base, const char *arg)
{
    if (!app->provider || !app_knob_declared(app, base)) {
        knob_refuse_unknown(app, base);
        return;
    }
    char key[NM_CFG_SCOPED_KEY], space[256];
    app_knob_key(app, base, key, sizeof(key));
    knob_value_space(app, base, space, sizeof(space));

    if (!*arg) {
        NmCfgSource src = NM_CFG_DEFAULT;
        const char *v = app_knob_value(app, base, &src);
        config_row(app, key, nm_config_view(v, src), NULL);
        sys_line(app, "  accepted: %s", space);
        return;
    }
    if (!app->cfg) {
        sys_line(app, "%s: %s (this session does not persist settings)", key,
                 arg);
        return;
    }
    if (config_persist(app, key, arg) != 0) {
        /* The ultrafast gate is a cross-key rule, so its refusal says
         * which other key it wants (D8): a bare "invalid value" would
         * send the user hunting for a spelling that does exist. */
        if (strcmp(base, NM_CFG_KEY_TIER) == 0 &&
            strcmp(arg, "ultrafast") == 0)
            sys_role(app, NM_SGR_ERROR,
                     "%s: 'ultrafast' needs an output cap — set "
                     "'max_tokens' first (without one the round silently "
                     "serves priority)",
                     key);
        else
            sys_role(app, NM_SGR_ERROR,
                     "%s: invalid value '%s' — accepted: %s", key, arg, space);
        return;
    }
    /* The report shows the RESOLVED value (`/tier fast` says
     * `priority`), read back after the write. */
    const char *eff = app_knob_value(app, base, NULL);
    char head[SYS_LINE_BUF];
    snprintf(head, sizeof(head), "%s = %s", key, eff ? eff : arg);
    report_write(app, key, head);
}

/* The presets: one intent, two levers. `cheap` = `:floor` + `flex`,
 * `fast` = `:nitro` + `priority`, `balanced` = neither (the provider's
 * own routing and its workspace's tier). Both keys go in ONE shadow
 * flush — a half-written preset is a different intent. */
static void preset_command(NmChatApp *app, const char *arg)
{
    if (!app->provider || !app_knob_declared(app, NM_CFG_KEY_ROUTING) ||
        !app_knob_declared(app, NM_CFG_KEY_TIER)) {
        sys_role(app, NM_SGR_ERROR,
                 "preset: provider '%s' has no routing/tier vocabulary",
                 app->provider ? app->provider->name : "?");
        return;
    }
    const char *mode = NULL, *tier = NULL;
    if (strcmp(arg, "cheap") == 0) {
        mode = "floor";
        tier = "flex";
    } else if (strcmp(arg, "fast") == 0) {
        mode = "nitro";
        tier = "priority";
    } else if (strcmp(arg, "balanced") == 0) {
        mode = NULL; /* both keys dropped: the provider's own routing */
        tier = NULL;
    } else {
        sys_role(app, NM_SGR_ERROR,
                 "preset: expected 'cheap', 'fast' or 'balanced'");
        return;
    }
    char kr[NM_CFG_SCOPED_KEY], kt[NM_CFG_SCOPED_KEY];
    app_knob_key(app, NM_CFG_KEY_ROUTING, kr, sizeof(kr));
    app_knob_key(app, NM_CFG_KEY_TIER, kt, sizeof(kt));
    if (!app->cfg) {
        sys_line(app, "preset %s: %s = %s, %s = %s (this session does not "
                      "persist settings)",
                 arg, kr, mode ? mode : "-", kt, tier ? tier : "-");
        return;
    }
    const char *keys[2] = { kr, kt };
    const char *vals[2] = { mode, tier };
    if (nm_config_shadow_set_many(app->cfg, keys, vals, 2) != 0) {
        sys_role(app, NM_SGR_ERROR,
                 "preset %s: could not save the session shadow", arg);
        return;
    }
    const char *r = app_knob_value(app, NM_CFG_KEY_ROUTING, NULL);
    const char *t = app_knob_value(app, NM_CFG_KEY_TIER, NULL);
    char head[SYS_LINE_BUF];
    snprintf(head, sizeof(head),
             "preset %s: %s = %s, %s = %s", arg, kr, r ? r : "-", kt,
             t ? t : "-");
    report_write(app, kr, head);
}

/* The effort token for the status row: the level clipped to its
 * table spelling. `none` keeps its full word (the disable state must
 * never be cryptic); a future catalog value prints in full (correct
 * beats short for a value nobody has probed). Display-only — the
 * wire and the store always carry the full catalog spelling. */
static const char *effort_row_token(const char *level)
{
    static const char *const tokens[][2] = {
        { "none", "none" },
        { "minimal", "min" },
        { "low", "lo" },
        { "medium", "med" },
        { "high", "hi" },
        { "xhigh", "xhi" },
        { "max", "max" },
        { "ultra", "ult" },
        { NULL, NULL },
    };
    for (size_t i = 0; tokens[i][0]; i++)
        if (ascii_ieq(level, tokens[i][0]))
            return tokens[i][1];
    return level;
}

/* The effective effort the status row carries: the level set by
 * /effort when one is set, else the catalog default the request
 * will run at, else NULL. `*is_set` (when given) says which —
 * provenance is part of the display, so the bar can tell a
 * user-chosen level from an inherited default. */
static const char *effort_effective(const NmAgent *agent, int *is_set)
{
    const char *set = nm_agent_effort(agent);
    if (is_set)
        *is_set = set && *set;
    if (set && *set)
        return set;
    return nm_agent_effort_default(agent);
}

/* ---------------------------------------------------------------- */
/* Reasoning effort: /effort (the dedicated surface)                   */
/* ---------------------------------------------------------------- */

/* One write path for the effort, shared by /effort and
 * `/config set reasoning_effort`: `off`/`default` clear to unset,
 * anything else validates against the current model's catalog list
 * (the agent owns the check and the stored spelling). Returns 1 on
 * success (with the resolved level in `resolved`, or NULL when
 * cleared); 0 on refusal, having said why. Nothing is persisted —
 * the effort is agent-owned runtime state (agent.h). */
static int effort_apply(NmChatApp *app, const char *arg, const char **resolved)
{
    if (resolved)
        *resolved = NULL;
    if (ascii_ieq(arg, "off") || ascii_ieq(arg, "default")) {
        if (!nm_agent_set_effort(app->agent, NULL)) {
            sys_role(app, NM_SGR_ERROR, "reasoning_effort: no agent");
            return 0;
        }
        return 1;
    }
    const char *levels = nm_agent_effort_levels(app->agent);
    if (!levels) {
        sys_role(app, NM_SGR_ERROR,
                 "reasoning_effort: model '%s' on '%s' has no selectable "
                 "reasoning effort (reasoning is implicit or fixed)",
                 app->model ? app->model : "(no model)",
                 app->provider ? app->provider->name : "?");
        return 0;
    }
    if (!nm_agent_set_effort(app->agent, arg)) {
        sys_role(app, NM_SGR_ERROR,
                 "reasoning_effort: invalid value '%s' — accepted: %s",
                 arg, levels);
        return 0;
    }
    if (resolved)
        *resolved = nm_agent_effort(app->agent);
    return 1;
}

/* /effort [level]: bare prints the row (config_row over an
 * nm_config_view — the same spelling /config prints) plus the
 * accepted list and, when set, the status row's spelling; with an
 * argument, validate + set through effort_apply and report the
 * resolved value. */
static void effort_command(NmChatApp *app, const char *arg)
{
    if (!app->agent) {
        sys_role(app, NM_SGR_ERROR, "reasoning_effort: no agent");
        return;
    }
    if (!*arg) {
        const char *eff = nm_agent_effort(app->agent);
        config_row(app, "reasoning_effort",
                   nm_config_view(eff, NM_CFG_DEFAULT),
                   eff ? "this chat" : NULL);
        const char *levels = nm_agent_effort_levels(app->agent);
        if (levels) {
            sys_line(app, "  accepted: %s", levels);
            const char *def = nm_agent_effort_default(app->agent);
            if (def)
                sys_line(app, "  (default: %s)", def);
        }
        /* The row spelling the status bar carries, with its
         * provenance spelled out: ✦ when /effort set it, ✧ when it
         * is the model's default (or `-` when neither names one). */
        int is_set;
        const char *effective = effort_effective(app->agent, &is_set);
        {
            char row_text[32];
            snprintf(row_text, sizeof(row_text), "%s%s ",
                     is_set ? "\xe2\x9c\xa6" : "\xe2\x9c\xa7",
                     (effective && *effective) ? effort_row_token(effective)
                                               : "-");
            sys_line(app, "  row: %s(%s)", row_text,
                     is_set ? "set" : (effective ? "default" : "unset"));
        }
        return;
    }
    const char *resolved = NULL;
    if (!effort_apply(app, arg, &resolved))
        return;
    sys_line(app, "reasoning_effort = %s", resolved ? resolved : "-");
}

/* ---------------------------------------------------------------- */
/* /config <key>: the detail card                                     */
/* ---------------------------------------------------------------- */

/* The scoped bases' one-line descs. They carry no KEYS[] row (the key
 * is `base.<provider>`), so this is their declaration site — beside
 * the card, the only surface that prints them. NULL for a base the
 * dispatcher should not reach (scoped_key_ok has already vetted it). */
static const char *scoped_base_desc(const char *base)
{
    if (strcmp(base, NM_CFG_KEY_MODEL) == 0)
        return "the model remembered for this provider";
    if (strcmp(base, NM_CFG_KEY_ROUTING) == 0)
        return "the routing variant this provider serves";
    if (strcmp(base, NM_CFG_KEY_TIER) == 0)
        return "the service tier this provider serves";
    if (strcmp(base, NM_CFG_KEY_MAX_PRICE) == 0)
        return "a price ceiling for this provider's models";
    return NULL;
}

/* /config <key>: the detail card. The row first — the same EFFECTIVE
 * value and layer the overview prints (config_row_effective, so a
 * frozen echo or a runtime latch shows here exactly as it does there)
 * — then what the knob does, which values it accepts (the key table's
 * own words: one declaration, no drift), then the escape hatches.
 * A bare `model` names the active provider's scoped row; a scoped key
 * resolves the same way the overview's loop does; `reasoning_effort`
 * is agent-owned runtime state, so its card is the /effort bare
 * form's own listing (the current model's levels — nothing here could
 * word them better). Local-only: writes the transcript, never the
 * session. */
static void config_card(NmChatApp *app, const char *key)
{
    if (strcmp(key, "reasoning_effort") == 0) {
        if (!app->agent) {
            sys_role(app, NM_SGR_ERROR, "config: no agent");
            return;
        }
        effort_command(app, "");
        return;
    }
    if (!app->cfg) {
        sys_line(app, "no config: this session does not persist settings");
        return;
    }
    const char *k = key;
    char own[NM_CFG_SCOPED_KEY];
    if (strcmp(key, NM_CFG_KEY_MODEL) == 0) {
        /* `model` is remembered per provider, so a bare card is this
         * provider's row — the same pointer the write refusal gives,
         * answered instead of scolded. No provider to name: the /model
         * words stand. */
        /* `model` is remembered per provider, so a bare card is this
         * provider's row — the same pointer the write refusal gives,
         * answered instead of scolded. No provider to name (or a name
         * too long for the scoped spelling): the /model words stand. */
        app_knob_key(app, NM_CFG_KEY_MODEL, own, sizeof(own));
        if (!own[0]) {
            sys_role(app, NM_SGR_ERROR,
                     "config: 'model' is remembered per provider — use "
                     "/model, or 'model.<provider>'");
            return;
        }
        k = own;
    }
    char base[NM_CFG_SCOPED_KEY];
    int is_scoped = 0;
    if (nm_config_scoped_key_ok(k)) {
        is_scoped = 1;
        const char *dot = strchr(k, '.');
        size_t blen = (size_t)(dot - k);
        if (blen >= sizeof(base))
            blen = sizeof(base) - 1;
        memcpy(base, k, blen);
        base[blen] = '\0';
    } else if (!nm_config_env_name(k)) {
        sys_role(app, NM_SGR_ERROR, "config: unknown key '%s'", key);
        return;
    }
    const char *layer = NULL;
    NmCfgView view = config_row_effective(app, k, &layer);
    config_row(app, k, view, layer);
    if (is_scoped) {
        const char *desc = scoped_base_desc(base);
        if (desc)
            sys_line(app, "  %s", desc);
        char space[256];
        if (strcmp(base, NM_CFG_KEY_MODEL) == 0)
            /* The model's grammar is an id; the setter worth naming is
             * /model (the scoped spelling is the memory, not the UX). */
            snprintf(space, sizeof(space), "a model id; set with /model");
        else
            knob_value_space(app, base, space, sizeof(space));
        if (*space)
            sys_line(app, "  accepted: %s", space);
        /* No env spelling to name: the model's run-level override is
         * NM_ENV_MODEL (never this key's), and the pricing knobs have
         * none at all. */
        sys_line(app, "  reset: /config reset %s", k);
        return;
    }
    const char *desc = nm_config_key_desc(k);
    if (desc)
        sys_line(app, "  %s", desc);
    const char *vals = nm_config_key_values(k);
    if (vals)
        sys_line(app, "  accepted: %s", vals);
    const char *env = nm_config_env_name(k);
    if (env)
        sys_line(app, "  env: %s    reset: /config reset %s", env, k);
    else
        sys_line(app, "  reset: /config reset %s", k);
}

/* ---------------------------------------------------------------- */
/* Process jobs: /ps and /kill (the human's window)                  */
/* ---------------------------------------------------------------- */

/* Display budget for a /ps command column; the id/state columns and the
 * byte count fit beside it in a normal terminal. */
#define NM_PS_CMD_COLS 46
#define NM_PS_CMD_CAP  256

/* One /ps command cell: whitespace runs collapse to a single space and
 * the text is elided at NM_PS_CMD_COLS columns with a trailing "…".
 *
 * Cluster-safe, measured the way the renderer measures: a wide or
 * combining character is never cut in half (byte-count clamping is what
 * produces mojibake in a terminal). `cmd` may be NULL (an ordering edge
 * in the registry); the result is then empty. */
static void ps_command_summary(char *dst, size_t cap, const char *cmd)
{
    if (!dst || cap == 0)
        return;
    dst[0] = '\0';
    if (!cmd || !*cmd)
        return;

    size_t len = strlen(cmd);
    size_t i = 0, o = 0;
    int cols = 0, truncated = 0, prev_space = 0;
    while (i < len) {
        size_t nb = 0;
        int w = tui_next_cluster(cmd + i, len - i, &nb);
        if (nb == 0)
            break; /* invalid/truncated tail: stop, never spin */
        if (w < 0)
            w = 0;
        int space = (nb == 1 && (cmd[i] == ' ' || cmd[i] == '\t' ||
                                 cmd[i] == '\n' || cmd[i] == '\r'));
        if (space) {
            if (o > 0 && !prev_space) {
                if (cols + 1 > NM_PS_CMD_COLS) {
                    truncated = 1;
                    break;
                }
                dst[o++] = ' ';
                cols++;
                prev_space = 1;
            }
            i += nb;
            continue;
        }
        if (cols + w > NM_PS_CMD_COLS || o + nb + 1 > cap) {
            truncated = 1;
            break;
        }
        memcpy(dst + o, cmd + i, nb);
        o += nb;
        cols += w;
        prev_space = 0;
        i += nb;
    }
    while (o > 0 && dst[o - 1] == ' ')
        o--; /* never end on the collapsed blank */
    if (truncated && o + 4 <= cap) {
        dst[o++] = (char)0xE2; /* "…" U+2026 */
        dst[o++] = (char)0x80;
        dst[o++] = (char)0xA6;
    }
    dst[o] = '\0';
}

/* The command column, shared by /ps and /kill's report. */
static void ps_join_command(char *dst, size_t cap, const char *cmd)
{
    ps_command_summary(dst, cap, cmd);
    if (!dst[0])
        snprintf(dst, cap, "(unknown)");
}

/* /ps: the human's window on process jobs. Background output is the
 * MODEL's to poll (write_stdin) and is deliberately never streamed into
 * the transcript, so this is how a person sees what is running, what it
 * exited with, and how much output is waiting. Hidden jobs (nevermore's
 * own construction-time stages — the context <env> git stage) are
 * skipped: they are not processes the user started or can usefully
 * kill. */
static void print_jobs(NmChatApp *app)
{
    int n = 0;
    int total = nm_proc_count();
    for (int i = 0; i < total; i++) {
        NmProc *p = nm_proc_at(i);
        if (p && !nm_proc_hidden(p))
            n++;
    }
    if (n <= 0) {
        sys_line(app, "no process jobs (exec_command starts one)");
        return;
    }
    sys_line(app, "%d process job%s:", n, n == 1 ? "" : "s");
    for (int i = 0; i < total; i++) {
        NmProc *p = nm_proc_at(i);
        if (!p || nm_proc_hidden(p))
            continue;
        char cmd[NM_PS_CMD_CAP];
        char size[24];
        char state[24];
        int code = nm_proc_exit(p); /* -1 while running (reaps if it just did) */
        ps_join_command(cmd, sizeof(cmd), nm_proc_command(p));
        nm_size_text(nm_proc_buffered(p), size, sizeof(size));
        if (code >= 0)
            snprintf(state, sizeof(state), "exited %d", code);
        else
            snprintf(state, sizeof(state), "running");
        /* The state carries the color (activity yellow while running,
         * muted Comment once exited); the id and command stay plain. */
        sys_line(app, "%2d  %s%-9s" NM_SGR_RESET " %s  (%s buffered)",
                 nm_proc_id(p),
                 nm_sgr(code >= 0 ? NM_SGR_TOOL : NM_SGR_ACTIVITY,
                        color_depth(app)),
                 state, cmd, size);
    }
}

/* /kill <id>: close a job by id — the number /ps prints and
 * exec_command hands back. A live job is group-killed (its shell and
 * every descendant); an already-exited one is just unregistered. The
 * MODEL's own cancel path is nm_agent_cancel; this is the user's. */
static void kill_job_command(NmChatApp *app, const char *arg)
{
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p < '0' || *p > '9') {
        sys_role(app, NM_SGR_ERROR, "kill: expected a job id (see /ps)");
        return;
    }
    int id = 0;
    while (*p >= '0' && *p <= '9') {
        id = id * 10 + (*p - '0');
        if (id > 100000000) {
            id = -1;
            break;
        }
        p++;
    }
    while (*p == ' ' || *p == '\t')
        p++;
    if (id <= 0 || *p) {
        sys_role(app, NM_SGR_ERROR, "kill: expected a positive job id (see /ps)");
        return;
    }

    NmProc *s = nm_proc_find(id);
    if (!s) {
        sys_role(app, NM_SGR_ERROR, "kill: no job %d — /ps lists them", id);
        return;
    }
    char cmd[NM_PS_CMD_CAP];
    ps_join_command(cmd, sizeof(cmd), nm_proc_command(s));
    int live = nm_proc_live(s);
    nm_proc_close(s);
    if (live)
        sys_line(app, "killed job %d (%s)", id, cmd);
    else
        sys_line(app, "closed job %d (%s, already exited)", id, cmd);
}

/* ---------------------------------------------------------------- */
/* /session — the session itself: inspect it, or write it out        */
/* ---------------------------------------------------------------- */

/* The session belongs to the agent, and this command only ever READS
 * it: through the const borrow, and on to session.c's markdown writer.
 * Nothing here mutates the session — the append-only rule has no
 * door in the UI. A save mid-turn is fine (appends land at round
 * boundaries, on this same thread), so the file is the session as of
 * the last completed round, never a torn one. */

/* The deterministic save name, the shape /image save's default has
 * (nevermore-image-<n>.<ext>): a bare `/session save` drops it in the
 * cwd and says where. */
static const char session_default_path[] = "nevermore-session.md";

static const char *session_role_tag(NmRole r)
{
    switch (r) {
    case NM_ROLE_SYSTEM:
        return "system";
    case NM_ROLE_USER:
        return "user";
    case NM_ROLE_ASSISTANT:
        return "assistant";
    case NM_ROLE_TOOL:
        return "tool";
    }
    return "?";
}

/* The message facts a reader cannot see from the size alone. */
static void session_notes(const NmSessionMessage *m, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
#define NOTE(s)                                               \
    do {                                                      \
        if (len < cap) {                                      \
            int r = snprintf(buf + len, cap - len, "%s%s",    \
                             len ? ", " : "", (s));           \
            if (r > 0)                                        \
                len += (size_t)r;                             \
            if (len > cap)                                    \
                len = cap; /* truncated: nothing more fits */ \
        }                                                     \
    } while (0)
    if (m->tool_calls_json)
        NOTE("tool_calls");
    if (m->reasoning && *m->reasoning)
        NOTE("reasoning");
    if (m->n_images)
        NOTE("images");
    if (m->content && !*m->content)
        NOTE("empty");
#undef NOTE
}

/* Bare /session: the shape of the conversation at a glance. The counts
 * are the session's own (message 0 is the system prompt when the
 * session has one), and the images are named because they are the ONE
 * thing a markdown save does not carry. */
static void session_summary(NmChatApp *app)
{
    const NmSession *s = nm_agent_session(app->agent);
    size_t n = s ? nm_session_len(s) : 0;
    if (n == 0) {
        sys_line(app, "session: nothing yet — no turn has run in this chat");
        return;
    }
    size_t n_user = 0, n_assistant = 0, n_tool = 0, n_system = 0, bytes = 0;
    for (size_t i = 0; i < n; i++) {
        const NmSessionMessage *m = nm_session_get(s, i);
        if (!m)
            continue;
        switch (m->role) {
        case NM_ROLE_SYSTEM:
            n_system++;
            break;
        case NM_ROLE_USER:
            n_user++;
            break;
        case NM_ROLE_ASSISTANT:
            n_assistant++;
            break;
        case NM_ROLE_TOOL:
            n_tool++;
            break;
        }
        if (m->content)
            bytes += strlen(m->content);
    }
    char size[24];
    nm_size_text(bytes, size, sizeof(size));
    sys_line(app, "session: %zu messages — %zu user, %zu assistant, %zu tool, "
                  "%zu system (the prompt), %s of content",
             n, n_user, n_assistant, n_tool, n_system, size);
    size_t images = nm_agent_image_count(app->agent);
    if (images > 0)
        sys_line(app, "session: %zu image%s in the store — /image save <n> "
                      "writes one to a file (/session save writes none)",
                 images, images == 1 ? "" : "s");
    sys_line(app, "session: /session list names every message; "
                  "/session save [path] writes markdown (default %s)",
             session_default_path);
}

/* /session list: one line per message, numbered in session order —
 * the order the save writes its `## <role>` sections in, so a file read
 * back lines up with the listing. */
static void session_list(NmChatApp *app)
{
    const NmSession *s = nm_agent_session(app->agent);
    size_t n = s ? nm_session_len(s) : 0;
    if (n == 0) {
        sys_line(app, "session: nothing yet — no turn has run in this chat");
        return;
    }
    sys_line(app, "session: %zu messages — /session save writes them as "
                  "markdown",
             n);
    for (size_t i = 0; i < n; i++) {
        const NmSessionMessage *m = nm_session_get(s, i);
        if (!m)
            continue;
        char size[24];
        nm_size_text(m->content ? strlen(m->content) : 0, size, sizeof(size));
        char notes[64];
        session_notes(m, notes, sizeof(notes));
        /* The tool name is the model's own text, so the column it fills
         * is measured in DISPLAY columns (columns.h), not bytes. */
        const char *tool = m->tool_name ? m->tool_name : "-";
        int tool_pad = nm_columns_needed(tool, 14);
        if (notes[0])
            sys_line(app, "  #%-3zu %-9s %s%*s %9s  %s", i,
                     session_role_tag(m->role), tool, tool_pad, "", size,
                     notes);
        else
            sys_line(app, "  #%-3zu %-9s %s%*s %9s", i,
                     session_role_tag(m->role), tool, tool_pad, "", size);
    }
}

/* /session save [path]: the markdown session (session.c's writer).
 * An explicit path is taken verbatim, spaces included, trailing blanks
 * trimmed (the one path rule); bare, the deterministic name above. */
static void session_save(NmChatApp *app, const char *arg)
{
    const NmSession *s = nm_agent_session(app->agent);
    if (!s || nm_session_len(s) == 0) {
        sys_role(app, NM_SGR_ERROR, "session: nothing to save — no turn has "
                                    "run in this chat");
        return;
    }
    char path[1024];
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p) {
        snprintf(path, sizeof(path), "%s", p);
        size_t len = strlen(path);
        while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t'))
            path[--len] = '\0';
    } else {
        snprintf(path, sizeof(path), "%s", session_default_path);
    }
    if (nm_session_save(s, path) != 0) {
        sys_role(app, NM_SGR_ERROR, "session: cannot write %s",
                 path);
        return;
    }
    sys_line(app, "saved session → %s (%zu messages, markdown)", path,
             nm_session_len(s));
}

/* /session load [path]: replace the live chat with a saved session.
 * The same path rule as the save (verbatim, trailing blanks trimmed,
 * bare = the deterministic default). The load happens into a
 * TEMPORARY session and is ADOPTED only on success, so a refused file
 * leaves the live chat untouched; a turn or shell command in flight
 * refuses outright (the in-flight request was composed from the old
 * session, and no state swaps while anything is live).
 *
 * NO PROJECTION — the load is ONE interactive event. The boundary
 * clears the transcript and the notice names the file and the count;
 * the loaded messages are never replayed as rows. A recording records
 * what happened HERE, and a restored conversation did not happen here:
 * its rows would mime submit echoes and answer streams for
 * interactions that never ran in this process. The honest visibility
 * is one keystroke away (/session list, never auto-run), and the
 * loaded chat's own wire prefix is the session's, byte-stable from the
 * first request. */
static void session_load(NmChatApp *app, const char *arg)
{
    if (app_busy(app)) {
        sys_role(app, NM_SGR_ERROR, "session: a turn or command is "
                                    "running — load after it finishes");
        return;
    }
    char path[1024];
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    trim_path(p, path, sizeof(path));
    if (!*path)
        snprintf(path, sizeof(path), "%s", session_default_path);
    char reason[64];
    NmSession *s = nm_session_load(path, reason, sizeof(reason));
    if (!s) {
        sys_role(app, NM_SGR_ERROR, "session: cannot load %s — %s", path,
                 *reason ? reason : "unreadable");
        return;
    }
    if (nm_agent_adopt_session(app->agent, s) != 0) {
        /* Unreachable past the app_busy refusal; kept so the seam owns
         * its own failure, not the caller's ordering. */
        nm_session_free(s);
        sys_role(app, NM_SGR_ERROR, "session: a turn is in flight — load "
                                    "after it finishes");
        return;
    }
    /* The new chat's boundary: the shared mechanics (chat_boundary),
     * with the load's own rule on top — the restored chat starts a NEW
     * transcript whose first events are the boundary and the notice
     * below, never a projection of the loaded conversation
     * (transcript.h). */
    size_t dropped = chat_boundary(app);
    sys_line(app, "loaded session ← %s (%zu messages) — /session list "
                  "shows it",
             path, nm_session_len(nm_agent_session(app->agent)));
    chat_boundary_report_drops(app, dropped);
}

/* /new — the fresh chat on the SAME provider and model: the shared
 * boundary (chat_boundary) over a freshly minted empty session in
 * place of the file. This is the way out reminder.c's hot tier already
 * promises ("a new chat (/new) is needed to continue").
 *
 * What STANDS where a /provider switch would drop it: the provider, the
 * model, the catalog state and the credits store — they are facts about
 * the KEY and the machine, not about the conversation. The balance's
 * folded history happened; un-folding it would lie. What GOES: the wire
 * history (the old session, freed by the adopt), the transcript's rows
 * (the record starts over with this boundary as its first events — the
 * command itself is in the transcript, every user action is), and the
 * pending attachments (an id into the dead history is worse than a lost
 * attachment, so the drop is reported like a provider switch's). The old
 * chat is NOT saved anywhere: an auto-write would clobber a prior save
 * silently, and refusing until saved is a modal nag — the notice names
 * the remedy instead. */
static void new_command(NmChatApp *app, const char *arg)
{
    if (*arg) {
        sys_role(app, NM_SGR_ERROR, "chat: /new takes no arguments");
        return;
    }
    if (app_busy(app)) {
        sys_role(app, NM_SGR_ERROR, "chat: a turn or command is running — "
                                    "/new after it finishes");
        return;
    }
    NmSession *s = nm_session_new(nm_agent_system_prompt(app->agent));
    if (!s) {
        sys_role(app, NM_SGR_ERROR, "chat: cannot start a new chat — out "
                                    "of memory");
        return;
    }
    if (nm_agent_adopt_session(app->agent, s) != 0) {
        /* Unreachable past the app_busy refusal; kept so the seam owns
         * its own failure, not the caller's ordering (session_load's
         * same rule). */
        nm_session_free(s);
        sys_role(app, NM_SGR_ERROR, "chat: a turn is in flight — /new after "
                                    "it finishes");
        return;
    }
    /* The shared boundary (chat_boundary): the same mechanics as
     * /session load's, over a minted empty session instead of a file's
     * — the record resets BEFORE the notice below, so the boundary is
     * the fresh transcript's first event. */
    size_t dropped = chat_boundary(app);
    sys_line(app, "— new chat (same provider and model; the previous "
                  "conversation ended — /session save <path> keeps one) —");
    chat_boundary_report_drops(app, dropped);
}

static void session_command(NmChatApp *app, const char *arg)
{
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        session_summary(app);
        return;
    }
    if (strncmp(p, "list", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        session_list(app);
        return;
    }
    if (strncmp(p, "save", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        session_save(app, p + 4);
        return;
    }
    if (strncmp(p, "load", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        session_load(app, p + 4);
        return;
    }
    sys_role(app, NM_SGR_ERROR, "session: expected nothing, 'list', "
                                "'save [path]', or 'load [path]'");
}

/* ---------------------------------------------------------------- */
/* /transcript — the owned record's surface and its one writer      */
/* ---------------------------------------------------------------- */

/* The record (transcript.h) is NOT the session: it holds what the app
 * said and showed, local-only events included (a slash reply, a notice,
 * `!` output) — every one of which never rides the wire. The file it
 * writes is therefore the human's recording, not a restorable chat:
 * `/session load` is the only reader in the program, and it reads a
 * SESSION. */

/* The deterministic save name, the same shape /session save's default
 * has: a bare `/transcript save` drops it in the cwd and says where. */
static const char transcript_default_path[] = "nevermore-transcript.md";

/* Is there anything in the record beyond the user's own lines? A slash
 * command is itself recorded (the submit echo), so "the record is
 * non-empty" is true for the very command asking — the question the
 * save refuses on is whether the app has SAID anything. */
static int transcript_has_content(const NmTranscript *t)
{
    size_t n = nm_transcript_len(t);
    for (size_t i = 0; i < n; i++) {
        const NmTrEntry *e = nm_transcript_get(t, i);
        if (e->kind != NM_TR_SUBMIT)
            return 1;
    }
    return 0;
}

/* The record at a glance: how much of it is the model's, how much is
 * the app's chrome, and how many pictures. */
static void transcript_summary(NmChatApp *app)
{
    NmTranscript *t = app->record;
    size_t n = nm_transcript_len(t);
    size_t said = 0, shown = 0, images = 0, dropped = 0;
    for (size_t i = 0; i < n; i++) {
        const NmTrEntry *e = nm_transcript_get(t, i);
        switch (e->kind) {
        case NM_TR_SUBMIT:
        case NM_TR_RUN:
            said++;
            break;
        case NM_TR_IMAGE:
            images++;
            break;
        default:
            shown++;
            break;
        }
    }
    dropped = nm_transcript_dropped(t);
    if (!transcript_has_content(t)) {
        sys_line(app, "transcript: nothing said yet — /transcript save [path] "
                      "writes markdown (default %s)",
                 transcript_default_path);
        return;
    }
    char note[64];
    note[0] = '\0';
    if (dropped)
        snprintf(note, sizeof(note), " (%zu entries dropped)", dropped);
    sys_line(app, "transcript: %zu entries — %zu said, %zu shown, %zu image%s"
                  "%s",
             n, said, shown, images, images == 1 ? "" : "s", note);
    /* The one rule a reader of the file needs to know it is not the
     * session. */
    sys_line(app, "transcript: the recording, not the chat — /session save "
                  "writes the wire conversation");
    sys_line(app, "transcript: /transcript save [path] writes markdown "
                  "(default %s)",
             transcript_default_path);
}

/* /transcript save [path]: the markdown serializer (transcript_md.c).
 * The path rule is /session save's, verbatim: an explicit path is taken
 * as written (spaces included) with its trailing blanks trimmed; bare,
 * the deterministic name. */
static void transcript_save(NmChatApp *app, const char *arg)
{
    if (!transcript_has_content(app->record)) {
        sys_role(app, NM_SGR_ERROR, "transcript: nothing to save — this chat "
                                    "has not said anything yet");
        return;
    }
    char path[1024];
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p) {
        snprintf(path, sizeof(path), "%s", p);
        size_t len = strlen(path);
        while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t'))
            path[--len] = '\0';
    } else {
        snprintf(path, sizeof(path), "%s", transcript_default_path);
    }
    char err[512];
    if (nm_transcript_write_markdown(app->record, path, err, sizeof(err)) !=
        0) {
        sys_role(app, NM_SGR_ERROR, "%s",
                 err[0] ? err : "transcript: cannot write");
        return;
    }
    sys_line(app, "saved transcript → %s (%zu entries, markdown)", path,
             nm_transcript_len(app->record));
}

static void transcript_command(NmChatApp *app, const char *arg)
{
    const char *p = arg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        transcript_summary(app);
        return;
    }
    if (strncmp(p, "save", 4) == 0 &&
        (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        transcript_save(app, p + 4);
        return;
    }
    sys_role(app, NM_SGR_ERROR,
             "transcript: expected nothing or 'save [path]'");
}

static void run_command(NmChatApp *app, const char *text, TuiCmd **cmd_out)
{
    const char *rest = text + 1; /* past '/' */
    const char *arg = rest;
    while (*arg && *arg != ' ' && *arg != '\t')
        arg++;
    size_t name_len = (size_t)(arg - rest);
    while (*arg == ' ' || *arg == '\t')
        arg++;

#define NAME_IS(s) (name_len == strlen(s) && strncmp(rest, (s), name_len) == 0)

    if (NAME_IS("quit") || NAME_IS("q")) {
        if (cmd_out)
            *cmd_out = tui_cmd_quit();
        return;
    }
    if (NAME_IS("help")) {
        print_help(app);
        return;
    }
    if (NAME_IS("model")) {
        if (!*arg) {
            /* Bare /model: the picker (catalog source, active first). */
            ModelQuery q = { 0 };
            open_models_popup(app, &q);
            return;
        }
        /* Exact-set escape hatch: "! <id>" sets any id without catalog
         * validation (a local daemon may run private models the
         * static catalog doesn't know). Checked before the grammar, so
         * an id carrying ':' or '@' is never mistaken for a token. */
        const char *id = arg;
        if (id[0] == '!') {
            id++;
            while (*id == ' ' || *id == '\t')
                id++;
            nm_agent_set_model(app->agent, id);
            free(app->model);
            app->model = strdup(id);
            char line[256];
            snprintf(line, sizeof(line), "model: %s (exact)", app->model);
            persist_and_report(app, NM_CFG_KEY_MODEL, app->model, line);
            warn_images_on_text_only(app);
            return;
        }
        /* Grammar v2 (ModelQuery): free text plus typed tokens —
         * "cap:vision" / "tag:vision" / "ctx:>128k" — combine into one
         * catalog filter. A malformed token is a refusal, never a
         * silent id query. */
        ModelQuery q = { 0 };
        char err[128];
        if (model_query_parse(arg, &q, err, sizeof(err)) != 0) {
            sys_role(app, NM_SGR_ERROR, "%s", err);
            return;
        }
        /* A plain text argument that names an exact catalog id still
         * sets it (refuse an unknown id instead of a silent 404 on the
         * next turn); anything with a typed token opens the picker.
         * The CACHED read: this is a key handler on the UI thread, and
         * the blocking drive would freeze it for a wire catalog's whole
         * fetch (the /provider freeze, in the /model dress). An id the
         * cache cannot confirm is not refused — it opens the picker
         * with the text as the query, and the picker's async fetch is
         * what turns it into a row to select. */
        if (model_query_is_plain(&q)) {
            size_t n = 0;
            const NmModel *models = app->provider->models_cached
                                        ? app->provider->models_cached(
                                              app->provider, &n)
                                        : NULL;
            int found = 0;
            for (size_t i = 0; i < n; i++) {
                if (strcmp(models[i].id, q.text) == 0) {
                    found = 1;
                    break;
                }
            }
            if (found) {
                nm_agent_set_model(app->agent, q.text);
                free(app->model);
                app->model = strdup(q.text);
                char line[256];
                snprintf(line, sizeof(line), "model: %s", app->model);
                persist_and_report(app, NM_CFG_KEY_MODEL, app->model, line);
                warn_images_on_text_only(app);
                return;
            }
        }
        /* Not an exact id: a query into the picker (pre-filtered view);
         * a typo can never silently switch anything. */
        open_models_popup(app, &q);
        return;
    }
    if (NAME_IS("provider")) {
        if (!*arg) {
            /* Bare /provider: the picker (registry source). */
            open_providers_popup(app, NULL);
            return;
        }
        const NmProvider *p = nm_provider_by_name(arg);
        if (p) {
            if (switch_provider(app, arg)) {
                char line[256];
                snprintf(line, sizeof(line), "provider: %s", arg);
                persist_and_report(app, NM_CFG_KEY_PROVIDER, arg, line);
            }
            return;
        }
        /* Not an exact name: treat as a query into the picker. */
        open_providers_popup(app, arg);
        return;
    }
    if (NAME_IS("config")) {
        if (!*arg) {
            print_config(app);
            return;
        }
        const char *what = arg;
        const char *kw = what;
        while (*kw && *kw != ' ' && *kw != '\t')
            kw++;
        size_t kwlen = (size_t)(kw - what);
        while (*kw == ' ' || *kw == '\t')
            kw++;
        if (kwlen == 5 && strncmp(what, "reset", 5) == 0) {
            if (!*kw || strcmp(kw, "all") == 0)
                config_reset(app, NULL);
            else
                config_reset(app, kw);
            return;
        }
        if (kwlen == 3 && strncmp(what, "set", 3) == 0) {
            /* set <key> <value...>: value is the whole remainder, so a
             * URL may contain spaces? No — keys' values have no spaces
             * (URLs, ids, numbers, bools, family sets), but take the
             * rest verbatim and trim the trailing whitespace. */
            const char *key = kw;
            const char *sp = key;
            while (*sp && *sp != ' ' && *sp != '\t')
                sp++;
            if (!*sp) {
                sys_role(app, NM_SGR_ERROR, "config: set expects '<key> <value>'");
                return;
            }
            char kbuf[32];
            size_t klen = (size_t)(sp - key);
            if (klen >= sizeof(kbuf))
                klen = sizeof(kbuf) - 1;
            memcpy(kbuf, key, klen);
            kbuf[klen] = '\0';
            while (*sp == ' ' || *sp == '\t')
                sp++;
            char vbuf[1024];
            snprintf(vbuf, sizeof(vbuf), "%s", sp);
            /* Trim trailing whitespace. */
            size_t vlen = strlen(vbuf);
            while (vlen > 0 && (vbuf[vlen - 1] == ' ' || vbuf[vlen - 1] == '\t'))
                vbuf[--vlen] = '\0';
            config_set(app, kbuf, vbuf);
            return;
        }
        /* Anything else is a key name: the detail card. The old
         * fall-through was a syntax error — the one moment the user
         * asked for help with a key and got scolded instead. Extra
         * words after the key are ignored (the card is not a parser). */
        {
            char ckey[NM_CFG_SCOPED_KEY];
            size_t clen = kwlen;
            if (clen >= sizeof(ckey))
                clen = sizeof(ckey) - 1;
            memcpy(ckey, what, clen);
            ckey[clen] = '\0';
            config_card(app, ckey);
        }
        return;
    }
    if (NAME_IS("routing")) {
        knob_command(app, NM_CFG_KEY_ROUTING, arg);
        return;
    }
    if (NAME_IS("tier")) {
        knob_command(app, NM_CFG_KEY_TIER, arg);
        return;
    }
    if (NAME_IS("maxprice")) {
        knob_command(app, NM_CFG_KEY_MAX_PRICE, arg);
        return;
    }
    if (NAME_IS("preset")) {
        preset_command(app, arg);
        return;
    }
    if (NAME_IS("effort")) {
        effort_command(app, arg);
        return;
    }
    if (NAME_IS("context")) {
        print_context(app);
        return;
    }
    if (NAME_IS("credits")) {
        print_credits(app);
        return;
    }
    if (NAME_IS("skills")) {
        print_skills(app);
        return;
    }
    if (NAME_IS("image")) {
        image_command(app, arg);
        return;
    }
    if (NAME_IS("new")) {
        new_command(app, arg);
        return;
    }
    if (NAME_IS("session")) {
        session_command(app, arg);
        return;
    }
    if (NAME_IS("transcript")) {
        transcript_command(app, arg);
        return;
    }
    if (NAME_IS("ps")) {
        print_jobs(app);
        return;
    }
    if (NAME_IS("kill")) {
        kill_job_command(app, arg);
        return;
    }
    sys_role(app, NM_SGR_ERROR, "unknown command '%.*s' — /help lists "
                                "commands",
             (int)name_len, rest);
#undef NAME_IS
}

/* ---------------------------------------------------------------- */
/* Submit                                                           */
/* ---------------------------------------------------------------- */

/* The echo contract (D10), factored out because a `!` line uses it too:
 * FINALIZE every LIVE block across all streams (submit does not echo); a
 * flush commits those blocks above the prompt; finish_inline is the ONE
 * echo of the user's line (ditty's pattern — the rendered input line
 * persists into the terminal's committed rows). The input must still be
 * rendered when finish_inline runs, so clearing happens after. Splitting
 * the echo would double-print the user's line.
 *
 * Chrome is live, not history: the status row (spinner/gauge/rule/
 * identity) sits ABOVE the prompt in the frame, so finishing the frame
 * would strand that row above the echoed line. The flag is the whole
 * mechanism: the composer declares no row for the frames it covers, so
 * there is nothing to strand — and the next frame declares the row
 * again.
 *
 * The line is recorded in prompt history FIRST, with whatever it is
 * (a `!cmd` keeps its sigil, so Up/Down recalls the same line the user
 * typed). */
static void echo_and_clear(NmChatApp *app, const char *text)
{
    if (text && *text)
        nm_history_record(app->input, text);

    /* The SUBMIT funnel: the user's line is an event, recorded before
     * it is echoed (the `!` sigil included — it is the line the user
     * typed). */
    nm_transcript_submit(app->record, text ? text : "");

    app->submitting = 1;

    send_msg(app, tui_msg_transcript_submit(text ? text : "",
                                            text ? strlen(text) : 0));
    tui_runtime_flush(app->rt);
    tui_runtime_finish_inline(app->rt);
    app->submitting = 0;
    tui_textinput_clear(app->input);
}

static void submit(NmChatApp *app, TuiCmd **cmd_out)
{
    const char *text = tui_textinput_text(app->input);
    /* An image-only send is legal: the pending attachments carry the
     * turn, and the session supplies the deterministic text part. */
    if (!text)
        text = "";
    if (!*text && app->n_pending == 0)
        return;

    /* A send retires the picker: the popup must not outlive the line it
     * was completing. */
    nm_mention_ui_close(app->mention);

    /* The `!` shell line (D2), BEFORE the no-model refusal: a person's
     * own command needs no model. The mode owns the branch entirely —
     * its own echo, its own process, no session, no agent (D9/R2). */
    if (nm_shell_ui_submit(app->shell, text))
        return;

    /* A send with no model is refused BEFORE anything is echoed: the
     * line would otherwise look delivered. The input is left intact so
     * the user can /model and re-submit. Slash commands still run —
     * that is how /model sets one. */
    if (text[0] != '/' && !app->model) {
        no_model_notice(app);
        return;
    }

    char *saved = strdup(text);
    if (!saved)
        return;
    echo_and_clear(app, saved);

    /* The handoff frame. Everything between here and the turn's first
     * tick can block for as long as the machine's name service takes —
     * starting a turn resolves the provider's host on THIS thread (the
     * transport's connect walk asks getaddrinfo for the address list
     * before it arms the non-blocking connect), and a resolver that is
     * slow costs a few hundred milliseconds in which the composer still
     * shows the line that was just sent. So the composer's empty row and
     * the status row's first thinking frame are painted HERE, before the
     * send does any work: what the user sees at the moment they press
     * Enter is decided by the paint, not by the network.
     *
     * A slash command is excluded: it has no turn to announce, and the
     * command's own output is the handoff.
     *
     * The busy declaration is the app's own policy (spinner_follow_state
     * is how an agent state becomes an animation) and the frame is READ,
     * not ticked: the phase's owner stays the event loop's tick, so the
     * handoff paint cannot steal the animation's first beat — the turn's
     * first tick hands back the same frame this one painted. The agent's
     * own on_state(STREAMING) re-asserts the style a moment later, which
     * the spinner model treats as a no-op; a send that fails before it
     * opens a stream goes through on_state(ERROR), which stops it. */
    if (saved[0] != '/') {
        spinner_follow_state(app, NM_AGENT_STREAMING);
        app->spinner_frame = nm_spinner_frame(app->spinner, color_depth(app));
    }
    tui_runtime_flush(app->rt);

    if (saved[0] == '/') {
        run_command(app, saved, cmd_out);
    } else {
        /* The images the attach could not show are echoed here (right
         * under the user's line), then the turn is handed to the agent
         * — which copies the ids into the session message, so the
         * pending set is consumed whatever the send does next. */
        echo_pending_images(app);
        size_t n_images = app->n_pending;
        const size_t *ids = app->pending_images;
        /* The user's `@` mentions: sent as a note, never as bytes —
         * collected against the filesystem NOW (a path that vanished
         * since it was typed is simply not annotated). The input is
         * already cleared, so the text to scan is the one saved above. */
        NmMentionRef refs[NM_MENTION_MAX_REFS];
        size_t n_refs = nm_mention_ui_collect(app->mention, saved, refs,
                                              NM_MENTION_MAX_REFS);
        nm_agent_note_mentions(app->agent, refs, n_refs);
        /* Failure prints via on_state(ERROR); the session keeps the
         * user message for the retry. */
        nm_agent_start(app->agent, saved, ids, n_images);
        nm_mention_refs_free(refs, n_refs);
        pending_clear(app);
    }
    free(saved);
}

/* ---------------------------------------------------------------- */
/* Keys / popup                                                     */
/* ---------------------------------------------------------------- */

/* Slash-command completion: filter the command list by the word at
 * the cursor; one match inserts directly, several open the popup.
 * Tab on a non-slash word (nacre emits TAB_COMPLETE for every word)
 * or with no prefix at all is a no-op. */
static void complete_commands(NmChatApp *app, const char *prefix, int word_start)
{
    (void)word_start;
    static const char *const commands[] = {
        "/help", "/model", "/provider", "/config", "/context", "/credits",
        "/skills", "/image", "/new", "/session", "/transcript", "/ps",
        "/kill", "/quit",
        "/routing", "/tier", "/maxprice", "/preset", "/effort", NULL
    };
    const char *matches[20];
    size_t n_matches = 0;
    if (!prefix || prefix[0] != '/')
        return;
    size_t plen = strlen(prefix);
    /* commands[] is NULL-terminated: iterate the sentinel, never
     * sizeof/sizeof (that counts the NULL and strncmp's it). */
    for (int i = 0; commands[i] && n_matches < 20; i++) {
        if (strncmp(commands[i], prefix, plen) == 0)
            matches[n_matches++] = commands[i];
    }

    if (n_matches == 0)
        return;
    if (n_matches == 1) {
        tui_textinput_insert_completion(app->input, word_start, matches[0]);
        return;
    }
    tui_list_popup_set_items(app->popup, matches, (int)n_matches);
    tui_list_popup_set_title(app->popup, "commands");
    /* The command set is short and fixed by design: show every match
     * (nacre's default viewport is 8 rows, which would hide the tail —
     * a completion popup that cannot show a command it matched is a
     * lie). Models/providers keep the scrolling default. */
    tui_list_popup_set_size(app->popup, 0, (int)n_matches);
    tui_list_popup_set_filter(app->popup, prefix);
    tui_list_popup_show(app->popup, word_start);
    app->popup_kind = POPUP_COMMANDS;
}

/* Enter in the models or providers picker: COMPOSE the full command
 * into the input; submit commits. One rule, two nouns — a provider
 * switch rebuilds the agent and wipes the session, so a modal
 * Enter-on-picker would be a fat-finger session killer; the model
 * picker follows the same rule so the two behave identically (and
 * the edit stays reviewable before commit). */
static void popup_compose_command(NmChatApp *app, const char *noun)
{
    const char *sel = tui_list_popup_selected_text(app->popup);
    if (sel && *sel) {
        /* The row may carry a display suffix (an image generator's
         * " 🖼" marker): the id is the row's first word — model ids
         * and provider names never contain a space. */
        size_t idlen = 0;
        while (sel[idlen] && sel[idlen] != ' ')
            idlen++;
        char composed[128];
        snprintf(composed, sizeof(composed), "/%s %.*s", noun, (int)idlen,
                 sel);
        tui_textinput_clear(app->input);
        tui_textinput_set_text(app->input, composed);
    }
    tui_list_popup_hide(app->popup);
    app->popup_kind = POPUP_NONE;
}

/* The key event as the input wants it: the parser's text field travels
 * with the key, so a grapheme (a dead key plus its base, an IME result)
 * arrives whole rather than as its first codepoint. A key that produced
 * no text carries none, and the input falls back to the rune. */
static TuiMsg input_key_msg(const TuiKeyMsg *key)
{
    TuiMsg m = tui_msg_key(key->key, key->rune, key->mods);
    if (key->text_len > 0) {
        memcpy(m.data.key.text, key->text, (size_t)key->text_len);
        m.data.key.text_len = key->text_len;
    }
    return m;
}

static void popup_key(NmChatApp *app, const TuiKeyMsg *key, TuiCmd **cmd_out)
{
    int key_code = key->key;
    int mods = key->mods;

    /* The mention picker owns its keys outright: typing must REFILTER
     * it, not dismiss it (which is what the generic tail below does for
     * every other popup). */
    if (app->popup_kind == POPUP_MENTION) {
        nm_mention_ui_key(app->mention, key, cmd_out);
        return;
    }

    if (key_code == TUI_KEY_TAB && !(mods & TUI_MOD_SHIFT)) {
        tui_list_popup_move_down(app->popup);
        return;
    }
    if (key_code == TUI_KEY_TAB && (mods & TUI_MOD_SHIFT)) {
        tui_list_popup_move_up(app->popup);
        return;
    }
    if (key_code == TUI_KEY_ESCAPE ||
        (key_code == TUI_KEY_NONE && key->rune == 'g' && (mods & TUI_MOD_CTRL))) {
        tui_list_popup_hide(app->popup);
        app->popup_kind = POPUP_NONE;
        return;
    }
    if (key_code == TUI_KEY_UP) {
        tui_list_popup_move_up(app->popup);
        return;
    }
    if (key_code == TUI_KEY_DOWN) {
        tui_list_popup_move_down(app->popup);
        return;
    }
    if (key_code == TUI_KEY_PAGE_UP) {
        tui_list_popup_move_page_up(app->popup);
        return;
    }
    if (key_code == TUI_KEY_PAGE_DOWN) {
        tui_list_popup_move_page_down(app->popup);
        return;
    }
    if (key_code == TUI_KEY_HOME) {
        tui_list_popup_move_top(app->popup);
        return;
    }
    if (key_code == TUI_KEY_END) {
        tui_list_popup_move_bottom(app->popup);
        return;
    }
    if (key_code == TUI_KEY_ENTER && !(mods & TUI_MOD_SHIFT)) {
        if (app->popup_kind == POPUP_MODELS)
            popup_compose_command(app, "model");
        else if (app->popup_kind == POPUP_PROVIDERS)
            popup_compose_command(app, "provider");
        else {
            /* Commands: insert the selection at the remembered word. */
            const char *sel = tui_list_popup_selected_text(app->popup);
            int ws = tui_list_popup_word_start(app->popup);
            if (sel && ws >= 0)
                tui_textinput_insert_completion(app->input, ws, sel);
            tui_list_popup_hide(app->popup);
            app->popup_kind = POPUP_NONE;
        }
        return;
    }

    /* Any other key dismisses and falls through to the input. */
    tui_list_popup_hide(app->popup);
    app->popup_kind = POPUP_NONE;
    TuiUpdateResult r = tui_textinput_update(app->input, input_key_msg(key));
    if (r.cmd)
        *cmd_out = r.cmd;
}

/* The ONE busy predicate: a model turn in flight, or a shell command
 * running. Enter during either is the silent type-ahead no-op (D6), and
 * Escape / Ctrl+C route by which one it is (D7). */
static int app_busy(const NmChatApp *app)
{
    if (!app)
        return 0;
    if (nm_shell_ui_running(app->shell))
        return 1;
    NmAgentState st = nm_agent_state(app->agent);
    return st == NM_AGENT_STREAMING || st == NM_AGENT_RUNNING_TOOL;
}

/* Interrupt (Ctrl+C): a shell command, then a clipboard fetch, then
 * busy -> cancel the turn; idle with text -> abort the edit; idle empty
 * -> quit. */
static TuiCmd *chat_interrupt(NmChatApp *app)
{
    /* The shell comes FIRST (D7): it is the thing the user is looking
     * at, and Ctrl+C while a command runs must never quit. */
    if (nm_shell_ui_running(app->shell)) {
        nm_shell_ui_interrupt(app->shell);
        return NULL;
    }
    if (nm_clip_ui_running(app->clip) || nm_clip_term_waiting(app->cterm)) {
        nm_clip_ui_interrupt(app->clip);
        nm_clip_term_interrupt(app->cterm);
        return NULL;
    }
    NmAgentState st = nm_agent_state(app->agent);
    if (st == NM_AGENT_STREAMING || st == NM_AGENT_RUNNING_TOOL) {
        nm_agent_cancel(app->agent); /* on_state(IDLE) prints the marker */
        return NULL;
    }
    if (tui_list_popup_is_visible(app->popup)) {
        nm_mention_ui_close(app->mention);
        tui_list_popup_hide(app->popup);
        app->popup_kind = POPUP_NONE;
        return NULL;
    }
    if (tui_textinput_len(app->input) > 0) {
        tui_textinput_clear(app->input);
        return NULL;
    }
    return tui_cmd_quit();
}

static void handle_key(NmChatApp *app, const TuiKeyMsg *key, TuiCmd **cmd_out)
{
    if (tui_list_popup_is_visible(app->popup)) {
        popup_key(app, key, cmd_out);
        return;
    }

    /* The space an accepted file left behind is a one-shot suffix: a
     * punctuation key typed right after it eats it (one edit, one
     * undo). It runs before the ladder below because the key is
     * consumed here, and before nacre because nacre would insert it as a
     * second edit. */
    if (nm_mention_ui_pre_key(app->mention, key))
        return;

    int busy = app_busy(app);

    /* Escape interrupts — the second interrupt key, next to Ctrl+C — and
     * NOTHING else: it stops the shell command (D7), then a clipboard
     * fetch (D6, at idle too), or cancels the round (the stream, or the
     * running tool, so the agent walks back to IDLE and the next prompt
     * can be typed), but never aborts the edit and never quits. At an
     * idle prompt with nothing running it is inert: the line stays.
     * The popup above keeps its own Escape (close the popup), and a
     * release is not a press: a kitty terminal that reports event types
     * would otherwise cancel on the key's release. */
    if (key->key == TUI_KEY_ESCAPE && key->action == TUI_KEY_ACTION_PRESS) {
        if (nm_shell_ui_running(app->shell)) {
            nm_shell_ui_interrupt(app->shell);
            return;
        }
        if (nm_clip_ui_running(app->clip) ||
            nm_clip_term_waiting(app->cterm)) {
            nm_clip_ui_interrupt(app->clip);
            nm_clip_term_interrupt(app->cterm);
            return;
        }
        if (busy) {
            nm_agent_cancel(app->agent); /* on_state(IDLE) prints the marker */
            return;
        }
    }

    if (key->key == TUI_KEY_ENTER && !(key->mods & TUI_MOD_SHIFT)) {
        /* Enter submits when idle; while a turn or a shell command is in
         * flight it is a silent no-op — type ahead and the send happens
         * when the work ends (Q3, D6). Every OTHER key still edits the
         * buffer while busy, so the input row is a live prompt, not a
         * dead one. */
        if (busy)
            return;
        submit(app, cmd_out);
        return;
    }

    /* Tab is the APP's before nacre's: nacre only emits a completion
     * request when the byte before the cursor is a word character, which
     * `@a.` and `@"x"` are not — exactly the tokens a re-entry is for.
     * A mention token wins (a '/'-line never has one, so command and
     * model completion are untouched). */
    if (key->key == TUI_KEY_TAB && !(key->mods & TUI_MOD_SHIFT)) {
        if (nm_mention_ui_reenter(app->mention))
            return;
    }

    /* Ctrl+V / Alt+V are the APP's before nacre's: nacre binds
     * Ctrl+Shift+V, Cmd+V and Shift+Insert to CLIP_PASTE_REQUEST, never
     * plain Ctrl+V or Alt+V. A press only (a kitty terminal reports the
     * release too) and no other modifier. */
    if (key->key == TUI_KEY_NONE && key->action == TUI_KEY_ACTION_PRESS &&
        (key->rune == 'v' || key->rune == 'V') &&
        (key->mods == TUI_MOD_CTRL || key->mods == TUI_MOD_ALT)) {
        clip_trigger(app, NM_CLIP_IMAGE_OR_TEXT);
        return;
    }

    /* The shell mode's one keystroke reading (`!` on an empty buffer, an
     * Up/Down recall): recorded BEFORE the input sees the key, applied by
     * the sync at the end of this update. It never consumes the key — the
     * input inserts and navigates exactly as it always does. */
    nm_shell_ui_key(app->shell, key);

    TuiUpdateResult r = tui_textinput_update(app->input, input_key_msg(key));
    if (r.cmd) {
        if (r.cmd->type == TUI_CMD_TAB_COMPLETE) {
            char *prefix = r.cmd->payload.tab_complete.prefix;
            int ws = r.cmd->payload.tab_complete.word_start;
            /* prefix is a borrowed pointer: complete_commands runs
             * first, then the free — never the other way around. */
            if (prefix)
                complete_commands(app, prefix, ws);
            tui_cmd_free(r.cmd);
            return;
        }
        *cmd_out = r.cmd; /* clipboard copy and friends bubble */
    }
}

/* ---------------------------------------------------------------- */
/* Paste: a dropped file list becomes `@path` mentions               */
/* ---------------------------------------------------------------- */

#ifdef _WIN32
#define DROP_PLATFORM NM_DROP_WINDOWS
#else
#define DROP_PLATFORM NM_DROP_POSIX
#endif

/* The classifier's injected stat: the same portable probe mention
 * styling and submit use (mention_source.h), never a second shim. */
static int drop_stat(void *ud, const char *path, int *is_dir)
{
    (void)ud;
    int kind = nm_mention_kind(NULL, path, NULL);
    if (kind == 0)
        return -1;
    if (is_dir)
        *is_dir = (kind == 2);
    return 0;
}

/* A mention token starts at the buffer start, whitespace, or one of
 * `( [ { , ;`; a drop rendered against a word byte asks for the leading
 * space so the new `@` is its own token. */
static int drop_lead_space(const TuiTextInput *input)
{
    const char *text = tui_textinput_text(input);
    size_t cur = tui_textinput_cursor(input);
    if (!text || cur == 0)
        return 0;
    unsigned char c = (unsigned char)text[cur - 1];
    if (isspace(c))
        return 0;
    return c != '(' && c != '[' && c != '{' && c != ',' && c != ';';
}

/* Phase 1b: does `path` sniff as an attachable image from the head
 * only? nm_image_file_probe reads up to `max` bytes when the file is
 * that small; max = 0 takes its oversize path (the 64-byte head, no
 * full read) and still fills file_bytes/kind. Attachable = the wire
 * takes the container and the file is inside the wire cap. */
static int drop_is_attachable_image(const char *path)
{
    NmImageProbe p;
    (void)nm_image_file_probe(path, 0, &p);
    int ok = p.file_bytes > 0 && p.file_bytes <= NM_IMAGE_MAX_WIRE_BYTES &&
             nm_image_format_from_kind(p.kind) != NM_IMAGE_FMT_UNKNOWN;
    nm_image_probe_free(&p);
    return ok;
}

/* One bracketed paste, from the terminal or a clipboard's text fallback.
 * `orig` is the runtime's message when there is one (the caller frees
 * it); NULL builds an equivalent message from `text`/`len`.
 *
 * A whole payload of existing absolute paths becomes `@path` mentions
 * (NM_DROP_CHAT) or one bare path (NM_DROP_COMMAND). Anything else is
 * forwarded byte-for-byte as today. Never a submit, never a transcript
 * write: it is only an input edit, and the mention sync at the end of
 * the update sees its result. */
static void paste_text(NmChatApp *app, const char *text, size_t len,
                       TuiMsg *orig)
{
    TuiMsg built;
    int built_owned = 0;
    int real_paste = orig != NULL;

    if (!text)
        len = 0;
    /* An empty bracketed paste is only ever an image attempt (D1): the
     * terminal already pasted any text it had. The clipboard text
     * fallback calls with orig == NULL, so its own empty result is not
     * mistaken for one. */
    if (len == 0 && real_paste) {
        clip_trigger(app, NM_CLIP_IMAGE_ONLY);
        return;
    }
    if (!orig) {
        char *copy = malloc(len + 1);
        if (!copy)
            return;
        if (len && text)
            memcpy(copy, text, len);
        copy[len] = '\0';
        built = tui_msg_paste(copy, len);
        orig = &built;
        built_owned = 1;
    }

    NmDropFs fs = { drop_stat, NULL };
    NmDropRef refs[NM_DROP_MAX_REFS];
    size_t n = 0;
    if (text && len > 0 && !nm_shell_ui_armed(app->shell))
        n = nm_drop_parse(text, len, DROP_PLATFORM, &fs, refs);

    if (n > 0) {
        const char *buf = tui_textinput_text(app->input);
        NmDropContext ctx =
            (buf && buf[0] == '/') ? NM_DROP_COMMAND : NM_DROP_CHAT;
        int lead = ctx == NM_DROP_CHAT ? drop_lead_space(app->input) : 0;
        char *rendered = nm_drop_render(refs, n, ctx, lead);
        /* Phase 1b: a chat-line drop whose every ref is an attachable
         * image gets one hint (the first path), after the mentions. It
         * is a hint, not an automatic attach. */
        int image_hint = rendered && ctx == NM_DROP_CHAT;
        for (size_t i = 0; image_hint && i < n; i++)
            if (!drop_is_attachable_image(refs[i].path))
                image_hint = 0;
        if (image_hint) {
            char hint[SYS_LINE_BUF];
            snprintf(hint, sizeof(hint),
                     "note: /image %s attaches it as a picture",
                     refs[0].path);
            nm_drop_refs_free(refs, n);
            TuiMsg msg = tui_msg_paste(rendered, strlen(rendered));
            tui_textinput_update(app->input, msg);
            tui_msg_free(&msg);
            if (app_busy(app))
                sys_notice(app, NM_SGR_TOOL, hint);
            else
                sys_line(app, "%s", hint);
            if (built_owned)
                tui_msg_free(&built);
            return;
        }
        nm_drop_refs_free(refs, n);
        if (rendered) {
            TuiMsg msg = tui_msg_paste(rendered, strlen(rendered));
            tui_textinput_update(app->input, msg);
            tui_msg_free(&msg);
            if (built_owned)
                tui_msg_free(&built);
            return;
        }
    }

    tui_textinput_update(app->input, *orig);
    if (built_owned)
        tui_msg_free(&built);
}

/* ---------------------------------------------------------------- */
/* Update                                                           */
/* ---------------------------------------------------------------- */

static TuiUpdateResult chat_app_update(TuiModel *model, TuiMsg msg)
{
    NmChatApp *app = (NmChatApp *)model;
    if (!app)
        return tui_update_result_none();

    TuiCmd *cmd = NULL;

    switch (msg.type) {
    case TUI_MSG_WINDOW_SIZE:
        app->term_w = msg.data.size.width;
        app->term_h = msg.data.size.height;
        apply_input_geometry(app);
        tui_list_popup_set_terminal_size(app->popup, app->term_w, app->term_h);
        tui_statusline_set_terminal_width(app->status, app->term_w);
        app->render_state.width = app->term_w;      /* image display math */
        app->render_state.depth = color_depth(app); /* renderer roles */
        tui_transcript_update(app->transcript, msg);
        return tui_update_result_none();

    /* Transcript messages are dispatched here (the app is the runtime's
     * component); forward them to the transcript. NO flush: the unit
     * staged here coalesces into the batch's single flush (the loop's,
     * the step pump's, or submit's deliberate echo flush) — flushing
     * per delta would put a transcript_write inside the agent's
     * per-SSE-batch callback. */
    case TUI_MSG_STREAM_DELTA:
    case TUI_MSG_STREAM_TEXT:
    case TUI_MSG_STREAM_IMAGE:
    case TUI_MSG_STREAM_END:
    case TUI_MSG_TRANSCRIPT_SUBMIT:
        tui_transcript_update(app->transcript, msg);
        return tui_update_result_none();

    case TUI_MSG_TRANSCRIPT_CLEAR:
        /* nacre resets its per-stream state (buffers, blocks, and the
         * classifiers' reset hook); the highlighter state is app-owned,
         * so a clear must reset it here too — a new chat's first fence
         * must not inherit an open block comment from the last one.
         * The re-init zeroes the whole state, so the RECORD pointer is
         * restored by hand: it is borrowed app state, not stream
         * state. */
        nm_markdown_render_state_init(&app->render_state);
        app->render_state.rec = app->record;
        tui_transcript_update(app->transcript, msg);
        return tui_update_result_none();

    case TUI_MSG_FOCUS:
    case TUI_MSG_BLUR:
        tui_textinput_update(app->input, msg);
        return tui_update_result_none();

    case TUI_MSG_PASTE:
        /* Bracketed paste is an input edit: one undo entry, never a
         * submit. A dropped file list is normalised to mentions first;
         * every other payload goes through byte-for-byte. The payload is
         * borrowed for the call; the new message built for a rewrite is
         * ours to free. */
        paste_text(app, msg.data.paste.text, msg.data.paste.len, &msg);
        break;

    case TUI_MSG_INTERRUPT:
        cmd = chat_interrupt(app);
        break;

    case TUI_MSG_EOF:
    {
        /* "Idle" is NOT NM_AGENT_IDLE and never has been at the prompt:
         * a completed turn rests in NM_AGENT_DONE (a failed one in
         * NM_AGENT_ERROR), and only nm_agent_cancel walks back to IDLE.
         * So the test is the same busy predicate handle_key,
         * chat_interrupt and nm_chat_app_tick_ms use — testing the enum
         * for IDLE made Ctrl+D quit exactly once: on the very first
         * prompt, before any turn had ever run. */
        NmAgentState st = nm_agent_state(app->agent);
        int busy = (st == NM_AGENT_STREAMING || st == NM_AGENT_RUNNING_TOOL);
        if (tui_list_popup_is_visible(app->popup)) {
            nm_mention_ui_close(app->mention);
            tui_list_popup_hide(app->popup);
            app->popup_kind = POPUP_NONE;
        } else if (!busy && tui_textinput_len(app->input) == 0) {
            cmd = tui_cmd_quit();
        } else if (!busy) {
            /* Non-empty: Ctrl+D deletes the char under the cursor. */
            tui_textinput_update(
                app->input, tui_msg_key(TUI_KEY_NONE, 'd', TUI_MOD_CTRL));
        }
        break;
    }

    case TUI_MSG_KEY_PRESS:
        handle_key(app, &msg.data.key, &cmd);
        break;

    case TUI_MSG_CLIPBOARD:
        nm_clip_term_event(app->cterm, &msg.data.clip);
        break;

    default:
        return tui_update_result_none();
    }

    /* The prompt's declarations follow the update: the mention UI first,
     * then the shell's — both declare the prompt's style spans, a span
     * set is replaced whole, and while a `!` line is armed the mention
     * UI has already stood down and cleared its own. No flush here: the
     * loop paints the batch it dispatched, and this update is one
     * dispatch (an effect's own flush points stay where the ordering is
     * the effect's). */
    nm_mention_ui_sync(app->mention);
    nm_shell_ui_sync(app->shell);
    if (app->cterm_req.set) {
        cmd = tui_cmd_batch2(
            cmd, tui_cmd_clipboard_read(app->cterm_req.mime,
                                        app->cterm_req.pw, "Paste event",
                                        app->cterm_req.primary));
        clip_term_req_clear(app);
    }
    return cmd ? tui_update_result(cmd) : tui_update_result_none();
}

/* ---------------------------------------------------------------- */
/* Status row (P2): spinner + gauge + separator rule + identity      */
/* ---------------------------------------------------------------- */

/* The gauge's three fields, ONE SEGMENT EACH so each can carry its own
 * color: the counts (the tier's color), the session's output count (the
 * ↓ field, its own role) and the cache-read rate (the tier's color
 * again). An empty field is a segment the row does not declare at all.
 *
 * Every field carries its own trailing space — the spacing between the
 * row's left segments is CONTENT (the app owns the text), and the last
 * field's space is what separates the chrome from the rule — so the
 * bytes are identical whether or not a field is present.
 *
 * A field is written WHOLE. Each is a priority-0 (FIXED) segment, which
 * nacre never shrinks and never drops; that is what guarantees a marker
 * is never cut, and it matters: a truncated ⚡ cluster loses the VS15
 * selector that makes it one cell. The rate's buffer is sized for the
 * worst a `%.1f` of a double can print, not the ≤26 the rate can
 * actually reach — the same rule that makes u/l 24 and not 16, and what
 * -Wformat-truncation exists to catch. */
typedef struct
{
    char counts[64]; /* `<used>/<limit> ` — always present */
    char out[32];    /* `↓<out> ` — empty until a round reports output */
    char rate[336];  /* `⚡<pct> ` — empty until a round reports a read */
} NmGaugeFields;

/* Fill the gauge's fields. The counts are provider-reported (used) over
 * catalog metadata (limit); "-" is an honest unknown, never an estimate.
 *
 * The ↓ count is Σ completion_tokens over the completed rounds that
 * reported usage (nm_agent_session_output_tokens) — the same accessor
 * /context's "session N rounds, X input / Y output tokens" line reads, so
 * the compact form and the spelled-out one cannot disagree. It is omitted
 * until a round reports output, never a fabricated 0; a REPORTED 0 prints
 * "↓0", because a real report is not an unknown. U+2193 is one cell under
 * every width model (grid, wcwidth, uts51, kitty — test_chat_app pins it),
 * so it needs no presentation selector: it has no base to select from,
 * and adding one would change nothing under any of the rules and would be
 * a second spelling of the same marker.
 *
 * The ⚡ rate is cache_read / cache_base (see nm_agent_session_*): reads
 * over the input of the rounds that reported a read count, so a round that
 * omitted the fact is not counted as a miss. It is omitted entirely when
 * no round ever reported one — never a fabricated 0 % — and the write
 * count never enters it (a distinct, differently-billed fact).
 *
 * The rate marker is the SMALL ⚡: U+26A1 followed by VS15 (U+FE0E), the
 * text-presentation request (UTS #51) for the one-cell text glyph instead
 * of the two-cell colour emoji the bare codepoint presents. The selector
 * is load-bearing and must not be "cleaned up": without it the terminal
 * is asked for the emoji presentation.
 *
 * The WIDTH of the cluster is the TERMINAL's rule, not a constant —
 * nacre's width model, which the startup banner names. Under UTS #51
 * (portty) the cluster is the one-cell text glyph; under the grid rule
 * (xterm) the selector picks the glyph but not the cell count, and the
 * base's two cells stand. Kitty's own rule (KITTY, selected under
 * TERM=xterm-kitty) also narrows the cluster to one cell, by the Emoji
 * property rather than UTS #51's fixed list. Every rule agrees with what
 * its terminal draws, so the row reserves exactly the columns the
 * terminal draws — as long as the model is the terminal's, which is why
 * the banner states it. */
static void compose_gauge(const NmChatApp *app, NmGaugeFields *f)
{
    /* Sized for the worst a long can print (19 digits + '.' +
     * fraction + unit + NUL = 23), not the 16 it took before: a
     * provider-reported count past ~10^14 was silently cut. The
     * compact form is 6 glyphs for any count a real model reports, so
     * the extra bytes cost nothing. */
    char u[24], l[24];
    format_tokens(nm_agent_context_used_tokens(app->agent), u, sizeof(u));
    format_tokens(nm_agent_context_limit(app->agent), l, sizeof(l));
    snprintf(f->counts, sizeof(f->counts), "%s/%s ", u, l);

    f->out[0] = '\0';
    long out = nm_agent_session_output_tokens(app->agent);
    if (out >= 0) {
        char o[24];
        format_tokens(out, o, sizeof(o));
        snprintf(f->out, sizeof(f->out), "\xe2\x86\x93%s ", o); /* ↓ */
    }

    f->rate[0] = '\0';
    long read = nm_agent_session_cache_read_tokens(app->agent);
    long base = nm_agent_session_cache_base_tokens(app->agent);
    if (read >= 0 && base > 0)
        snprintf(f->rate, sizeof(f->rate), "\xe2\x9a\xa1\xef\xb8\x8e%.1f%% ",
                 (double)read * 100.0 / (double)base);
}

/* The gauge's tier (nm_agent_context_tier): Comment at rest, Orange
 * past ~85 % of a KNOWN limit, Red past ~95 %. The thresholds live in
 * the agent — the SAME tier the `context-pressure` reminder fires on,
 * so the nudge and the colour change together. */
static TuiColor gauge_color(const NmChatApp *app)
{
    NmColorDepth depth = color_depth(app);
    switch (nm_agent_context_tier(app->agent)) {
    case 2:
        return nm_color_gauge_warn_hot(depth);
    case 1:
        return nm_color_gauge_warn(depth);
    default:
        return nm_color_gauge(depth);
    }
}

/* One declared segment, spelled once so the six below read as the row
 * they compose. */
static TuiSegment status_segment(const char *text, TuiSegmentAlign align,
                                 int priority, int min_cols, int pad_left,
                                 TuiColor color)
{
    TuiSegment s;
    memset(&s, 0, sizeof(s));
    s.text = text;
    s.align = align;
    s.priority = priority;
    s.min_cols = min_cols;
    s.pad_left = pad_left;
    s.style = tui_style_foreground(tui_style_new(), color);
    return s;
}

/* DECLARE the status row from the app's live state, before every
 * tui_textinput_view. The row, in declaration order: [spinner glyph]
 * [shell] [context gauge] [effort] [pending images] [credit cells]
 * [separator rule] [identity].
 *
 * nacre owns the columns and the app owns the content, so the "what gives
 * when the row is narrow" ladder is a DECLARATION, not app arithmetic:
 * the glyph and the gauge are LEFT and FIXED (priority 0 — the row's
 * chrome is never cut), the rule is a FILL with priority 1, and the
 * identity is RIGHT with priority 2, a one-column floor and a one-column
 * pad. So the identity elides before the rule gives, the rule gives
 * before the chrome, and the row still reads as the separator between
 * the transcript and the input. nacre also change-detects the declaration
 * set, so an unchanged row costs no copy and no relayout — what the
 * app's own status_last/strcmp pair used to buy.
 *
 * WHAT the turn is doing is the spinner's STYLE, not a text label: the
 * pulsing dot animates while the model streams, the rotating stars
 * while a tool runs (spinner_follow_state) — so the glyph alone says
 * "thinking" or "executing", with no word beside it to go stale
 * between states. */
static void compose_status(NmChatApp *app)
{
    if (!app || !app->status || !app->agent)
        return;
    /* The submit frame carries no chrome: the status row is live, and
     * finalizing it would commit it (see submit). An
     * empty declaration IS no row — nacre's height goes to 0 and its view
     * paints nothing — so the frame submit finalizes has no chrome row
     * to strand, and the composer's cursor offset follows from the same
     * height. */
    if (app->submitting) {
        tui_statusline_set_segments(app->status, NULL, 0);
        return;
    }

    /* A stopped animation hands back a NULL glyph (the tick stores it),
     * so the row is glyphless exactly when nothing is running — no
     * separate busy check that could disagree with the animation. */
    const NmSpinnerFrame *frame = &app->spinner_frame;

    /* The gauge's fields (each already carrying its own trailing space —
     * see compose_gauge). */
    NmGaugeFields g;
    compose_gauge(app, &g);

    char identity[256];
    nm_chat_app_identity(app, identity, sizeof(identity));

    /* The cells' storage outlives the block that fills them: nacre's
     * segment setter copies the text only when it is CALLED, and a
     * segment holds a POINTER, so a cell array scoped to the `if` below
     * would dangle by the time the row is declared. */
    NmCreditCell cells[NM_CREDIT_CELLS_MAX];

    /* glyph + shell + 3 gauge fields + effort + pending images + 3
     * credit cells + rule + identity = 12, with one spare */
    TuiSegment segs[13];
    size_t n = 0;
    char glyph_text[16];
    char shell_text[8];
    char effort_text[32];
    char pending_text[32];
    shell_text[0] = '\0';
    pending_text[0] = '\0';
    if (frame->glyph) {
        /* The dark phase of a blink keeps the column: the segment is
         * declared as spaces rather than dropped, or the gauge behind it
         * would jitter one column twice a second. */
        if (frame->lit)
            snprintf(glyph_text, sizeof(glyph_text), "%s ", frame->glyph);
        else
            snprintf(glyph_text, sizeof(glyph_text), "  ");
        NmColorDepth depth = color_depth(app);
        TuiColor color = depth == NM_COLOR_RGB
                             ? tui_color_rgb(frame->r, frame->g, frame->b)
                             : tui_color_ansi(frame->ansi16);
        segs[n++] = status_segment(glyph_text, TUI_SEGMENT_LEFT, 0, 0, 0, color);
    }

    /* The `!` mode's declaration: while a line is armed, or a command
     * runs, the prompt is a shell — the spinner beside this segment says
     * whether it is running, and the glyph's ABSENCE with `shell` still
     * shown is "armed, waiting for Enter". Fixed chrome (priority 0),
     * cyan like the `!` mark itself. */
    if (nm_shell_ui_armed(app->shell) || nm_shell_ui_running(app->shell)) {
        snprintf(shell_text, sizeof(shell_text), "shell ");
        segs[n++] = status_segment(shell_text, TUI_SEGMENT_LEFT, 0, 0, 0,
                                   nm_color_gauge_output(color_depth(app)));
    }
    /* One segment per gauge field, so the output count can carry a color
     * of its own: the counts and the rate are the TIER's color (how full
     * the window is), while the output count is not a window fact at all
     * and must not change color with the window's pressure. All three are
     * priority 0 — the row's chrome, never shrunk and never dropped. */
    TuiColor tier = gauge_color(app);
    segs[n++] = status_segment(g.counts, TUI_SEGMENT_LEFT, 0, 0, 0, tier);
    if (g.out[0])
        segs[n++] = status_segment(g.out, TUI_SEGMENT_LEFT, 0, 0, 0,
                                   nm_color_gauge_output(color_depth(app)));
    if (g.rate[0])
        segs[n++] = status_segment(g.rate, TUI_SEGMENT_LEFT, 0, 0, 0, tier);

    /* The reasoning effort, always: a four-pointed star + the clipped
     * token. The token is the effective effort — the set level, else the
     * catalog default the request will run at, else `-` when neither
     * names one — so an unset effort still shows what it will do.
     * Provenance rides the mark AND its color, because the token
     * alone cannot say it: a level set by /effort is the filled
     * ✦ (U+2726) in the identity's Foreground (a hard user fact),
     * an unset one — the model's default, or `-` — is the hollow
     * ✧ (U+2727) in the gauge's Comment (muted chrome, not a
     * choice). Both stars are one column under every width
     * model — no VS15, the ↓ precedent. Priority 0 like the rest
     * of the chrome, never a window-pressure color. */
    int effort_set;
    const char *effort = effort_effective(app->agent, &effort_set);
    snprintf(effort_text, sizeof(effort_text), "%s%s ",
             effort_set ? "\xe2\x9c\xa6" : "\xe2\x9c\xa7",
             (effort && *effort) ? effort_row_token(effort) : "-");
    segs[n++] = status_segment(
        effort_text, TUI_SEGMENT_LEFT, 0, 0, 0,
        effort_set ? nm_color_status_identity(color_depth(app))
                   : nm_color_gauge(color_depth(app)));

    /* The pending-attachment indicator: ASCII `+N img `, declared only
     * when something is armed, right after the effort and before the
     * credit cells. Fixed chrome (priority 0), in the gauge-output
     * colour (the armed state is the user's own, like the output count). */
    if (app->n_pending > 0) {
        snprintf(pending_text, sizeof(pending_text), "+%zu img ",
                 app->n_pending);
        segs[n++] = status_segment(
            pending_text, TUI_SEGMENT_LEFT, 0, 0, 0,
            nm_color_gauge_output(color_depth(app)));
    }

    /* The credit cluster is ONE SEGMENT PER CELL, so each cell carries
     * its own pressure colour. The cells are ADMITTED here, by rank,
     * against the columns that are left, and declared FIXED (priority 0):
     * nacre elides what it must shrink, and half a cell ("74%·…") says
     * nothing, so the cluster decides for itself what fits and the
     * identity — its floor is one column — is what gives way. The rank
     * is semantic (see credit.h): the budget is admitted first, so the
     * paid period is the last datum to leave the row. */
    const NmProvider *p = app->provider;
    if (p) {
        NmCredits *cr = nm_credits_get(p->id);
        size_t n_cells = nm_credit_status_cells(cr, cells,
                                                NM_CREDIT_CELLS_MAX,
                                                color_depth(app));

        /* identity pad_left + identity's one-column floor + the rule's
         * one-column reserve: the row fits however far nacre has to
         * elide the identity, which is the only thing left to shrink. */
        int fixed = 3;
        if (frame->glyph)
            fixed += tui_utf8_display_width(glyph_text);
        if (shell_text[0])
            fixed += tui_utf8_display_width(shell_text);
        fixed += tui_utf8_display_width(g.counts);
        if (g.out[0])
            fixed += tui_utf8_display_width(g.out);
        if (g.rate[0])
            fixed += tui_utf8_display_width(g.rate);
        fixed += tui_utf8_display_width(effort_text);
        if (pending_text[0])
            fixed += tui_utf8_display_width(pending_text);
        int avail = (app->term_w > 0 ? app->term_w : 80) - fixed;

        /* Admission runs in RANK order and STOPS at the first cell that
         * does not fit: if the budget has no room, no smaller cell takes
         * its place — the cluster shows its most important number or
         * nothing, and the leftmost cell never changes identity. */
        int order[NM_CREDIT_CELLS_MAX] = { -1, -1, -1 };
        for (size_t i = 0; i < n_cells; i++) {
            if (cells[i].rank >= 1 && cells[i].rank <= NM_CREDIT_CELLS_MAX)
                order[cells[i].rank - 1] = (int)i;
        }

        int admitted[NM_CREDIT_CELLS_MAX] = { 0 };
        int used = 0;
        for (size_t k = 0; k < NM_CREDIT_CELLS_MAX; k++) {
            int i = order[k];
            if (i < 0)
                continue;
            int cols = tui_utf8_display_width(cells[i].text);
            if (used + cols > avail)
                break;
            admitted[i] = 1;
            used += cols;
        }
        for (size_t i = 0; i < n_cells; i++) {
            if (!admitted[i])
                continue;
            segs[n++] = status_segment(cells[i].text, TUI_SEGMENT_LEFT, 0, 0,
                                       0, cells[i].color);
        }
    }

    segs[n++] =
        status_segment("\xe2\x94\x80", TUI_SEGMENT_FILL, 1, 1, 0, /* ─ */
                       nm_color_status_rule(color_depth(app)));
    segs[n++] = status_segment(identity, TUI_SEGMENT_RIGHT, 2, 1, 1,
                               nm_color_status_identity(color_depth(app)));

    tui_statusline_set_segments(app->status, segs, n);
}

/* ---------------------------------------------------------------- */
/* View (live region only — never the transcript)                   */
/* ---------------------------------------------------------------- */

/* Input rendered row count: nacre's visible rows for the input — wrapped
 * rows and the inline row cap included, so it is exactly what the
 * component will paint this frame. Shared by the view and the transcript
 * budget so the two cannot drift. */
static int nm_chat_app_input_rows(const NmChatApp *app)
{
    int rows = tui_textinput_visible_rows(app->input);
    return rows > 0 ? rows : 1;
}

static TuiView chat_app_view(const TuiModel *model, DynamicBuffer *out)
{
    /* The view refreshes the input's status line from the app's live state
     * before painting the input; nacre's component API hands the model in
     * const, so the cast is deliberate (the app is mutable frame state). */
    NmChatApp *app = (NmChatApp *)model;
    if (!app || !out)
        return tui_view_default(out);

    /* The chrome's colors are tier-dependent, and the tier is not known
     * at construction (the runtime — and so the probe — does not exist
     * yet). Re-apply them the first frame the answer CHANGES, which is
     * the one moment a truecolor terminal's hexes replace the 16-color
     * floor. The guard is a compare per frame: nacre's setters relayout,
     * so re-applying unconditionally would be per-frame churn. */
    if (color_depth(app) != app->applied_depth)
        apply_chrome_colors(app);

    /* Live-region budget (D8): the transcript takes the terminal height
     * minus the input's rows (status line + input rows) and one slack row;
     * floored at 1. The transcript's own planner clips to the tail, so
     * passing the full budget is safe. The input area is ALWAYS rendered
     * (busy or not) — it is where the next prompt is gathered (R1). */
    int input_rows = nm_chat_app_input_rows(app);
    int budget = app->term_h - input_rows - 2; /* + status row + slack */
    if (budget < 1)
        budget = 1;
    int width = app->term_w > 0 ? app->term_w : 80;

    /* The transcript is always drawn (live blocks can outlive a busy
     * state), then the input area (status row + prompt) and the popup.
     * A live region ENDS at its last row, so this layer has to break the
     * row; an empty one breaks nothing and the EL lands on the frame's
     * first row, which is what keeps a phantom row out of the paint. No
     * layer opens with a carriage return: the frame's row-0 column
     * return is the runtime plan's (nacre 0.14.1 moved it there). */
    int rows = tui_transcript_live_rows(app->transcript, width, budget);
    tui_transcript_view(app->transcript, out, width, budget);
    if (rows > 0)
        dynamic_buffer_append_str(out, "\r\n");
    dynamic_buffer_append_str(out, EL_TO_END);

    /* The status row: DECLARED here (nacre lays it out) and painted where
     * the cursor is — the transcript's rows, then the chrome row, then
     * the input, which opens its first row with its own EL. The composer
     * owns the separator between those rows and the cursor offset: the
     * component is placement-agnostic and knows no frame row of its
     * own. */
    compose_status(app);
    int chrome = tui_statusline_get_height(app->status);
    if (chrome > 0) {
        tui_statusline_view(app->status, out);
        dynamic_buffer_append_str(out, "\r\n");
    }
    tui_textinput_view(app->input, out);
    if (tui_list_popup_is_visible(app->popup)) {
        dynamic_buffer_append_str(out, "\r\n");
        tui_list_popup_view(app->popup, out);
    }

    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE;
    v.bracketed_paste = 1;
    v.clipboard_events = clipboard_events_wanted(app);
    /* The keyboard protocol tier (see kbd_declaration): flag 1 when the
     * terminal grants it, nothing otherwise. Declared per frame, so a
     * probe answer that lands after startup moves it. */
    v.kbd_enhancements = kbd_declaration(app);
    /* Declared so the terminal profile probe runs at startup: the
     * IMAGE tier's transport choice (kitty/iTerm2 marker) needs the
     * verdict, and the commit gate holds image batches for it. A
     * terminal that answers nothing resolves conservatively (markers)
     * within the probe's 250 ms deadline. */
    v.probe_terminal = 1;
    /* The cursor is the textinput's — which returns the INPUT's own rows
     * (it no longer carries chrome) — offset by the transcript's live
     * rows and the status row the composer painted this frame. Never
     * hidden (the input always gathers the next prompt). */
    TuiCursor c = tui_textinput_cursor_pos(app->input);
    v.cursor = tui_cursor_at(c.row + chrome + rows, c.col);
    return v;
}