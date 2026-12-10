/* chat_app.h - inline chat TUI component (modeled on ditty/cli/repl_app.h)
 *
 * Inline mode in the primary terminal buffer: the transcript goes to
 * the terminal, a textinput collects the prompt, and the spinner +
 * context gauge live in the input's status line while the agent
 * streams. No alt-screen — nevermore behaves like a chat in your
 * shell, not like an editor.
 *
 * Transcript protocol (nacre's streaming IR):
 *
 *   The component owns a TuiTranscript with two nevermore streams
 *   ("content" = the assistant answer, "reasoning" = CoT) plus nacre's
 *   system stream (-1) for every non-agent writer (tool panels,
 *   command replies, error bodies). All output is posted as stream
 *   messages; nacre stages the units and the runtime's commit pass
 *   writes everything finalized within one event drain as ONE atomic
 *   transcript_write. The app never prints to the terminal itself,
 *   and never touches framing or cursor bytes — nacre is the only
 *   caller of the seam.
 *
 *   nevermore supplies the grammar: markdown.c classifies each line
 *   and markdown_render.c draws the committed rows; only bytes whose
 *   rendering can no longer change reach the terminal. The live
 *   region (streaming tail / provisional table) is drawn by view().
 *
 *   nevermore also owns the RECORD of everything said and shown
 *   (transcript.h, fed at this component's funnels as they post):
 *   the transcript that serializes, the tests that assert what was
 *   declared, and the eventual `/transcript save`. It never rides the
 *   wire and is never restored.
 *
 *   Submitting finalizes LIVE blocks (tui_msg_transcript_submit) and
 *   tui_runtime_finish_inline is the one echo of the user's line.
 *   Agent content deltas ride stream 0, reasoning stream 1.
 */

#ifndef NM_CHAT_APP_H
#define NM_CHAT_APP_H

#include <stdio.h>

#include <nacre/component.h>
#include <nacre/components/list_popup.h>
#include <nacre/components/statusline.h>
#include <nacre/components/textinput.h>
#include <nacre/runtime.h>

#include "agent.h"
#include "colors.h"          /* NmColorDepth — the tier the app resolves */
#include "markdown_render.h" /* NmMarkdownRenderState (the row log) */
#include "provider.h"
#include "tools.h"
#include "transcript.h" /* NmTranscript — the owned record (test seam) */
#include "transport.h"

typedef struct NmChatApp NmChatApp;
typedef struct NmConfig NmConfig;

/* Create the app: resolves the provider by name, builds the toolset
 * and the agent (wired to the app's own delta/tool/state callbacks).
 * Default model is used when NULL. NULL when the provider is unknown
 * or on OOM. The app doubles as the nacre model: pass it as the
 * component config to tui_runtime_create(nm_chat_app_component(app),
 * app, ...) — the runtime then owns it (component->free frees it). */
NmChatApp *nm_chat_app_new(const char *provider_name, const char *model);

/* Explicit free — only when no runtime owns the app (runtime creation
 * failed, or standalone use). NULL-safe. */
void nm_chat_app_free(NmChatApp *app);

/* nacre component interface (init/update/view/free). */
const TuiComponent *nm_chat_app_component(NmChatApp *app);

/* Attach the runtime handle after tui_runtime_create. Required for all
 * transcript output; also attaches the app's TuiTranscript to the
 * runtime (the runtime does not own it — the app does). */
void nm_chat_app_set_runtime(NmChatApp *app, TuiRuntime *rt);

/* Endpoint override: base_url (NULL = provider default) and an
 * explicit API key (NULL = let the app resolve it from the provider —
 * env then ~/.authinfo). The base URL and an explicit key are copied
 * and re-applied to every agent the app builds; a NULL key is
 * re-resolved per provider, so a /provider switch never reuses the
 * previous provider's key. */
void nm_chat_app_set_endpoint(NmChatApp *app, const char *base_url,
                              const char *api_key);

/* Warm the ACTIVE provider's model catalog in the BACKGROUND: one async
 * fetch over the provider's catalog seam, no popup and no line. The
 * gauge's denominator, the gauge tier, the `context-pressure` reminder
 * and the first round's capability claims all resolve at their point of
 * use from the provider's CACHED catalog (agent.c's model_entry), so
 * something has to fill that cache — and the /model picker cannot be
 * the only thing that does: the model id is persisted (the config
 * shadow), so a session that never opens the picker reads the catalog
 * cold, and a wire-catalog model outside the provider's static fallback
 * shows `11k/-` for the whole chat.
 *
 * Called by main.c once the endpoint is resolved (never from the
 * constructor: the endpoint is not known yet, and a unit test's app must
 * not fetch), and by a /provider switch for the new provider. A no-op
 * when a fetch is already in flight or the provider has nothing to
 * fetch (already cached, or no live seam) — so it is safe to call
 * unconditionally. */
void nm_chat_app_warm_catalog(NmChatApp *app);

/* Background warm for the provider's credit balance. Gated on the
 * unbidden-fetch knob (nm_unbidden_fetch_enabled) — it runs with no
 * user action at all — and rate-limited. */
void nm_chat_app_warm_credits(NmChatApp *app);

/* Tool-call round cap, reasoning echo mode and stream-inactivity
 * timeout are NOT app state: they are config values (the store's
 * `rounds`, `reasoning_echo` and `timeout` keys) that the agent
 * resolves at the point of use (nm_agent_max_rounds /
 * nm_agent_reasoning_echo / nm_agent_timeout_ms). Setting them goes
 * through the store (/config set rounds …, /config set reasoning_echo
 * off|tools|all, /config set timeout 60000|off), which main.c installs
 * as the process store via nm_chat_app_set_config. The echo mode,
 * unlike the others, is frozen for the conversation once a request has
 * carried a trace — see nm_agent_reasoning_echo_frozen. */

/* The resolved config (conf.h), BORROWED: the app writes runtime
 * changes (/config set, /model, /provider, …) to its shadow file AND
 * installs the config as the process-wide store (nm_config_set_store)
 * the machinery resolves from. NULL (the default, and what tests get)
 * means no persistence and no store: the commands still work in-process
 * and print plain lines, and the machinery uses built-in defaults. */
void nm_chat_app_set_config(NmChatApp *app, NmConfig *cfg);

/* nacre event-loop integration — main.c wires these into
 * TuiRuntimeConfig (event_data = the app):
 *   fill_io_sources     -> nm_chat_app_interest (translated in main.c)
 *   on_io_ready         -> nm_chat_app_external_ready
 *   on_tick             -> nm_chat_app_tick
 *   get_tick_timeout_ms -> nm_chat_app_tick_ms (an ETA: -1 none, 0 due now)
 */

/* The app's whole wait set, filled in priority order: the agent's live
 * stream/exec source first (when it has one), then one READ entry per
 * registered process job.  An active exec_command's handle IS its
 * job's handle, so it is emitted once — nacre treats a duplicated
 * handle as undefined.  Every entry carries its NmSource kind, so the
 * loop knows how to wait on it.  Returns the number of entries written
 * (<= cap), which is what main.c's TuiFillIoSources hands back.  A cap
 * too small for the set drops trailing jobs (they cannot be drained
 * while unsubscribed), which is why NM_PROC_MAX_JOBS leaves the app's own slots
 * (the agent, a catalog fetch, a balance fetch). */
size_t nm_chat_app_interest(NmChatApp *app, NmSource *out, size_t cap);

/* Dispatch one source's readiness.  The agent's own source steps the
 * agent (whose step drains via the live tool); any other is a
 * background job, drained into its buffer for a later write_stdin
 * take — so a chatty server keeps running instead of blocking on a full
 * PTY. */
void nm_chat_app_external_ready(NmChatApp *app, intptr_t handle,
                                unsigned ready);

void nm_chat_app_step(NmChatApp *app);
void nm_chat_app_tick(NmChatApp *app);
int nm_chat_app_tick_ms(NmChatApp *app);

/* Feed agent callbacks back into the view (fired from inside agent
 * steps; same-thread). Registered on the agent by nm_chat_app_new. */
void nm_chat_app_on_delta(NmStreamChannel channel, const char *text,
                          const NmToolCall *calls, size_t n_calls,
                          void *userdata);
void nm_chat_app_on_tool(const NmTool *tool, const char *args_json,
                         NmToolEvent event, const NmToolResult *result,
                         long image_id, void *userdata);
void nm_chat_app_on_state(NmAgentState state, void *userdata);
void nm_chat_app_on_notice(const char *msg, void *userdata);
/* The harness's own speech (reminder.h): every injected reminder is
 * shown (transparency — everything the model received is in the
 * transcript), and a forged-tag attempt in untrusted output is
 * warned about in red. */
void nm_chat_app_on_reminder(const char *name, const char *text, int channel,
                             void *userdata);
void nm_chat_app_on_warning(const char *msg, void *userdata);
/* A round whose provider reported response metadata
 * (nm_agent_on_round_meta): the terminal-only notice the
 * `served_notice` key gates. One spelling with ask mode's stderr line
 * (nm_agent_round_meta_served_text). */
void nm_chat_app_on_round_meta(const NmRoundMeta *meta, void *userdata);

/* Introspection / test seams. */
NmAgentState nm_chat_app_state(const NmChatApp *app);

/* Is the prompt's own `!` command running? The agent state says nothing
 * about it — a shell line runs beside the conversation, never inside it —
 * so this is the second half of the app's busy state (Enter is a no-op
 * while either is true, and Esc/Ctrl+C stop whichever is). */
int nm_chat_app_shell_running(const NmChatApp *app);

const char *nm_chat_app_model(const NmChatApp *app);
const char *nm_chat_app_provider(const NmChatApp *app);
NmAgent *nm_chat_app_agent(const NmChatApp *app);

/* The model's display label: the id, or the ONE "(no model)" spelling
 * (never an empty string). The status row and the notices share it. */
const char *nm_chat_app_model_label(const NmChatApp *app);

/* The app's identity, `<provider> · <label>` (U+00B7): the status row's
 * right-aligned block and the startup banner's one spelling of the same
 * tuple. Truncated at `cap` rather than overflowed. */
void nm_chat_app_identity(const NmChatApp *app, char *buf, size_t cap);

/* The color tier the app resolves: the `color` key over the probe's
 * env-derived truecolor hint. The ONE place that resolution lives — the
 * frame paints from it (every role, the popup's selected row, the
 * markdown renderer's attrs) and the banner NAMES it, so a user who
 * cannot see the difference between the spec's two tables can read
 * which one is in force. */
NmColorDepth nm_chat_app_color_depth(const NmChatApp *app);

/* The prompt's textinput (main.c wires history load/save to it). */
TuiTextInput *nm_chat_app_textinput(NmChatApp *app);

/* The input's status row (nacre's model, composed by the app's
 * compose_status every frame). The DECLARATION seam: a test reads the
 * row's laid-out pieces instead of scanning the frame's bytes — the
 * segments are our declaration, nacre's layout is nacre's. Introspection
 * seam; borrowed, NULL-safe. */
TuiStatusLine *nm_chat_app_status(NmChatApp *app);

/* The completion popup (nacre's list model, filled from the app's
 * catalog/command sets). The same DECLARATION seam: a test reads the
 * popup's items and its filtered view instead of scanning the frame's
 * popup region. Introspection seam; borrowed, NULL-safe. */
TuiListPopup *nm_chat_app_popup(NmChatApp *app);

/* The app's streaming transcript (nacre's IR). Introspection/test seam;
 * borrowed, valid while the app lives. */
typedef struct TuiTranscript TuiTranscript;
TuiTranscript *nm_chat_app_transcript(NmChatApp *app);

/* Bytes currently buffered in the streaming tail (live-region
 * content, not yet complete lines). Test/introspection seam. */
size_t nm_chat_app_tail_len(const NmChatApp *app);

/* The markdown renderer's state — and through it the row LOG, the record
 * of what the renderer asked nacre to draw. A test switches `log` on to
 * assert the DECLARATION ("the reasoning row carries dim") instead of
 * reading back the SGR nacre produced for it, which is nacre's guarantee
 * and nacre's tests. Borrowed; NULL-safe. */
NmMarkdownRenderState *nm_chat_app_render_state(NmChatApp *app);

/* The app's owned transcript record (transcript.h): the ordered,
 * declarative recording of everything the app said and showed — every
 * funnel posts and appends in the same breath. Introspection/test
 * seam; borrowed, valid while the app lives, NULL-safe. */
NmTranscript *nm_chat_app_transcript_record(NmChatApp *app);

#endif // NM_CHAT_APP_H
