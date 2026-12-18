/* agent.c - the agent loop
 *
 * prompt -> stream (via provider) -> tool calls -> tool results appended
 * -> repeat until the model answers without calling tools. Plain C
 * state machine; UI callbacks fire from inside the turn.
 *
 * Phase 3 runs the turn to completion (blocking, ask mode). The
 * structure is feed/emit shaped for phase 4: the streaming step is
 * one chat_step call driving on_delta, the tool step is
 * execute->append->re-request — nacre lifts each step into a
 * socket-readable callback without touching the seams.
 *
 * Memory model: the session owns the message store; per-turn strings
 * (tool-call arrays, tool results) are heap allocations with a single
 * owner at a time, freed at the point ownership ends (no leaks, no
 * steady-state churn: allocations happen per tool call, not per
 * token).
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "context.h"
#include "json.h"
#include "conf.h" /* the store the machinery reads (no proxies) */
#include "proc.h" /* the <env> git stage runs as a hidden job */
#include "session.h"
#include "skills.h" /* the registry the menu and load_skill share */
#include "transport.h"

/* Blocking-turn pump (nm_agent_turn): readiness waits. */
#ifdef _WIN32
#include <winsock2.h>
#define nm_usleep(us) Sleep((DWORD)((us) / 1000))
#else
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#define nm_usleep(us) usleep(us)
#endif

/* The one monotonic clock, for the deadline seam. Included AFTER
 * winsock2.h on Windows: clock.h pulls in <windows.h>, and
 * winsock2.h must come first (house rule). */
#include "clock.h"

#include "file_ledger.h"
#include "reminder.h"
#include "rewrap.h"
#include "size.h"

#include "provider_internal.h"

/* One image a round's tool phase collected: the session id to fan out,
 * and the producing tool's name for the synthetic message's text. The
 * agent owns the aggregation; the store owns the bytes. */
typedef struct NmToolImage
{
    size_t id;  /* session image id */
    char *tool; /* producing tool's name, or NULL */
} NmToolImage;

struct NmAgent
{
    const NmProvider *provider;
    char *model;
    NmToolset *tools;
    NmSession *session;
    /* System-prompt context (AGENTS.md discovery + assembly). Built
     * at new, owned here, rebuilt only when a new agent is (fresh
     * chat / provider switch). */
    NmContext *context;
    /* The Agent Skills registry whose menu rode that prompt: built with
     * the agent and freed with it (see skills.h — a shared table would
     * outlive the prompt its menu rode). The SAME pointer is in
     * tool_ctx below, so the names the model reads and the names
     * load_skill accepts cannot diverge, and /skills shows the human
     * exactly what the model was offered. NULL = discovery found
     * nothing, or could not allocate. */
    NmSkills *skills;
    /* The context's async <env> git stage (context.h). Spawned at new
     * (a hidden process job), driven by nm_agent_step and bounded by
     * env_deadline; awaiting_env is 1 while the first round waits for
     * it, so the system prompt is final before anything rides the wire
     * (a prefix that gains the git section mid-chat would throw the
     * provider's cache away). env_job is a JOB ID, never an NmProc * —
     * the job is process-global and can be closed under us (the
     * "job-pair" invariant). -1 = no stage. */
    int env_job;
    double env_deadline;
    int awaiting_env;
    /* The capability clause's gate: 1 while the clause has not been
     * resolved for a model whose prefix has been billed. Set at
     * construction (a wire catalog's read there can be cold) and at
     * every model change (the new model has never seen this
     * conversation); cleared by begin_round, when the request being
     * built carries the prefix to the provider. So apply_vision_clause
     * runs at every moment resolving is FREE — see it. */
    int clause_pending;
    NmAgentState state;
    char *last_error;
    /* The reasoning-effort level to send (nm_agent_set_effort), in
     * the current model's catalog spelling, or NULL = unset (send
     * nothing; the provider's default rules). Agent-owned runtime
     * state — never persisted (a durable key would survive exactly
     * the model change that must clear it, and the store's scoped
     * grammar cannot spell per-model keys). Reset in
     * nm_agent_set_model. NOT frozen like reasoning_echo: the
     * field rides top-level, outside the cached prefix. */
    char *effort;
    const char *base_url;      /* borrowed; NULL = provider default */
    char *api_key;             /* copied; NULL = none */
    NmStreamCallback on_delta; /* text chunks */
    NmToolCallback on_tool;    /* tool start/end */
    NmAgentStateFn on_state;   /* spinner state */
    NmAgentNoticeFn on_notice; /* transport notices (connect walk) */
    /* Provider response metadata, one fire per round that reported any
     * (see nm_agent_on_round_meta). */
    NmAgentRoundMetaFn on_round_meta;
    /* Credit fold hook: fired on each completed round and on credit refusal. */
    NmAgentCreditFoldFn on_credit_fold;
    /* Reminders (reminder.h): every injected reminder is handed to
     * the UI (transparency), and the user gets a warning of its own
     * when untrusted output tried to forge one. */
    NmAgentReminderFn on_reminder;
    NmAgentWarningFn on_warning;
    /* Turn counter (1-based) and the per-rule edge latch: the framework
     * is edge-triggered, so a state reminder fires once per state (the
     * latch holds the signature it fired at) and a per-result reminder
     * needs no latch at all. */
    unsigned turn;
    /* The session index of the ACTIVE turn's first message: the real
     * user message that started it, recorded in nm_agent_start
     * immediately BEFORE that message is appended — never derived from
     * roles (reminders, mention notes and tool-image fan-outs are
     * user-role messages that live INSIDE a turn). A message at or
     * after turn_first is in the active turn; the reasoning echo's
     * `turn` mode strips every older trace by this line, not by
     * scanning roles. Between turns the value is stale and never read:
     * nothing is composed outside a turn's rounds. */
    size_t turn_first;
    int reminder_latch[NM_REMINDER_MAX_RULES];
    /* The `@` mentions the user pointed at in THIS message, as the text
     * the harness will append right after the user's own (see
     * nm_agent_note_mentions). Consumed by nm_agent_start: one turn's
     * worth of memory, never a session fact. */
    char *mentions_note;
    /* This session's file ledger (file_ledger.h): what the
     * conversation has already read, so a re-read of an unchanged file
     * is a pointer instead of a duplicate copy, and a file that changed
     * on disk is reported as such. Per SESSION by construction — it
     * lives and dies with the agent, and a fresh chat (a provider
     * switch, an agent rebuild) starts empty, which is what makes "the
     * content is already in your context" true rather than remembered
     * from a conversation the model never had. tool_ctx is the
     * per-call context every tool receives: this ledger plus the
     * tools' working directory (NULL = the process cwd). */
    NmFileLedger *file_ledger;
    NmToolCtx tool_ctx;
    /* Rounds the output limit cut short (`finish_reason: "length"`),
     * cumulative: the fact the output-cut rule latches on (a new cut is
     * a new edge). */
    unsigned output_cuts;
    void *userdata;

    /* Stable per-conversation routing id, seeded once at new (never
     * per turn or per round): one agent == one conversation, so a
     * provider switch (fresh chat = agent rebuild) gets a fresh id
     * and a mid-session tier switch cannot inherit the old one.
     * Inline: no heap, no free in nm_agent_free. */
    char conversation_id[NM_CONVERSATION_ID_LEN];

    /* In-flight turn (step API). One stream open at a time; the
     * round buffer below is reused across rounds of the same turn
     * (memory-reuse principle: grown, not reallocated per delta). */
    NmChatStream *stream;
    int round; /* rounds started this turn */
    /* The output cap the round's request carried (-1 = none: the
     * provider's own limit applied). Recorded at compose time so a cut
     * names the budget that actually applied, even if /config changed
     * while the round was in flight. */
    long round_max_tokens;
    /* last_activity is the monotonic timestamp of the last wire byte (a
     * delta, a keep-alive comment, or the round's start); the deadline
     * seam compares it against the effective timeout. The stream-
     * inactivity budget is NOT a field: it is a config value the agent
     * resolves from the store at the point of use (nm_agent_timeout_ms,
     * the store's `timeout` key). (The tool-round cap is the same shape
     * — nm_agent_max_rounds. The reasoning echo IS a field, by
     * necessity: the store is read until a request actually carries a
     * trace, and the mode that was sent is then frozen for the
     * conversation — reasoning_echo_frozen / reasoning_echo_mode below.) */
    double last_activity;
    /* Reasoning echo mode (the store's `reasoning_echo` key until the first
     * request that carries a trace; the sent mode thereafter). A
     * prefix that gains or loses a reasoning_content field is a
     * different prefix, so the mode must not drift mid-conversation —
     * see nm_agent_reasoning_echo. */
    int reasoning_echo_frozen;
    NmReasoningEcho reasoning_echo_mode;
    /* Signature echo mode — the same latch shape, over the round's
     * reasoning_details array instead of its trace text. A SEPARATE
     * latch on purpose: a prefix that gains or loses either field is a
     * different prefix, and the two knobs must not yank each other (a
     * user turning the signature echo off must not unfreeze the trace
     * echo). See nm_agent_signature_echo. */
    int signature_echo_frozen;
    NmReasoningEcho signature_echo_mode;
    char *text; /* this round's accumulated answer text */
    size_t text_len;
    size_t text_cap;
    /* This round's accumulated reasoning text. Kept in the session with
     * the round's assistant message (display, and the echo-back source
     * when enabled). Reused across rounds; same growth rule. */
    char *reasoning;
    size_t reasoning_len;
    size_t reasoning_cap;
    /* Display-side rewrap for the reasoning channel (rewrap.h). The
     * session's `reasoning` above stays the raw wire trace (it is
     * echoed back), while on_delta receives the rewrapped text: some
     * OpenCode Go routes inject token-boundary newlines into the
     * reasoning stream. Reset per round. */
    NmRewrap rewrap;
    /* This round's accumulated reasoning_details array (the structured
     * carrier). One reused buffer for the agent's life, truncated at
     * round_reset; copied into the session at finish_round (the
     * session's copy is the frozen one). The wire client delivers the
     * round's whole array at the final callback — one memcpy per
     * round, never per element. */
    char *details;
    size_t details_len;
    size_t details_cap;
    NmToolCall *calls; /* delivered tool calls (owned between rounds) */
    size_t n_calls;
    /* Tool phase (state RUNNING_TOOL): the round's calls are executed one
     * per step, and each call is announced (START) the moment it is
     * about to run — never the whole round up front. The model may ask
     * for several calls in one message (parallel tool calls), but they
     * run sequentially, so the transcript reads plan -> its own result,
     * call after call. tool_announced guards the once-per-call announce
     * (an async tool re-enters the step while it drains). An async tool
     * (begin/step/source/end) runs across steps: exec is the live
     * handle, exec_tool its vtable. */
    size_t tool_exec_idx;
    int tool_announced; /* this call's plan already emitted */
    NmToolExec *exec;
    const NmTool *exec_tool;

    /* Images the round's calls captured (D6): each attached into the
     * session store (the id) with its producing tool's name. Aggregated
     * here and fanned out as ONE synthetic user message at the round's
     * tail — a tool message cannot carry an image, and the fan-out must
     * not interleave between tool results (the contiguity contract).
     * Reset in round_reset, freed with the agent; per-round allocation,
     * never per token. */
    NmToolImage *tool_images;
    size_t n_tool_images;
    size_t tool_images_cap;

    /* Images the MODEL generated this round:
     * NM_STREAM_IMAGE events, attached VERBATIM into the session store
     * as they arrive (the received data URL is the canonical part);
     * the ids ride the round's assistant message at finish_round, so
     * the round's content + reasoning + tool calls + images are one
     * append. Reset per round; grown geometrically, never per token. */
    size_t *round_images;
    size_t n_round_images;
    size_t round_images_cap;

    /* Provider-reported token usage: the LAST GOOD round's report
     * (sentinels -1 when a field was not reported) — the gauge reads
     * it, and it is published only by a round that actually produced
     * something (a VOID round's all-zero report is the error
     * envelope's, not a measurement, and must not move the gauge).
     * has_usage is the gate — a real prompt_tokens (>= 0) has arrived
     * at least once, in a round that counted.
     * The context window is NOT a field: like the model's vision and
     * tool-use claims it is a CATALOG fact, resolved at the point of use
     * (nm_agent_context_limit) from the cached read — a pushed copy went
     * stale the moment the /model popup's async fetch warmed the cache
     * (a wire-catalog model outside the static fallback showed `-` for
     * the whole session). */
    NmUsage last_usage;
    int has_usage;

    /* THIS round's usage report, in the round's own slot: the report
     * lands here while the round streams, and the round's completion
     * publishes it into last_usage (above) — or drops it, when the
     * round turned out to be void. Two slots, so "the round's report"
     * and "the session's last good report" can never be the same
     * number by accident.
     *
     * 1 while THIS round has carried a real usage report: cleared at
     * round_reset, set by round_on_usage. finish_round accumulates the
     * session ledger only when it is set — a round with no report must
     * not re-add the previous round's numbers. */
    NmUsage round_usage;
    int round_usage_seen;

    /* Session accounting: the provider-agnostic ledger behind the
     * session's cache-read rate (see NmUsage's contract). Accumulated
     * once per COMPLETED round (finish_round, status OK, a real report
     * seen) — an errored or cancelled round contributes nothing, and a
     * round with no usage report adds nothing (last_usage still holds
     * the previous round's numbers; the `"usage":null` trap).
     *
     * in/out grow with every reporting round. The cache pair is PAIRED:
     * read and base (the prompt_tokens of the rounds that reported a
     * cached count) move together, so a round that omits the fact is
     * excluded from the rate rather than counted as a miss — while a
     * round that reports 0 IS a miss (0 in the numerator, its input in
     * the base). write is accumulated as an absolute count only: the
     * write side is not rated or rendered beyond that yet.
     *
     * Each accumulator has its own `seen` latch, because a SUM cannot
     * carry the unknown: the totals start at 0, so without the latch a
     * ledger that has counted nothing is indistinguishable from one that
     * counted a reported 0. The accessors answer -1 off the latch — "no
     * round ever reported the fact" — which is what agent.h documents
     * and what a UI needs to omit a field rather than print a fabricated
     * 0. in/out are latched separately: a usage object may carry one
     * count and not the other. */
    long sess_in, sess_out;
    long sess_cache_read, sess_cache_write, sess_cache_base;
    int sess_rounds, sess_in_seen, sess_out_seen, sess_read_seen,
        sess_write_seen;

    /* The last COMPLETED round's provider response metadata (the
     * the served upstream + tier, §7.9). Zeroed at round start and
     * on a failed round; set at finish_round from the result. All-empty
     * = the provider reported none (the "direct" case). Read through
     * nm_agent_round_meta. */
    NmRoundMeta round_meta;
    /* The previous COMPLETED round's served upstream, for the notice's
     * fire rule (D6): a round whose upstream did not move and whose tier
     * is `default` is not worth a line. Empty until one is reported. */
    char prev_served_provider[NM_ROUND_META_STR_MAX];
};

static void set_state(NmAgent *a, NmAgentState st)
{
    a->state = st;
    if (a->on_state)
        a->on_state(st, a->userdata);
}

static void set_error(NmAgent *a, const char *msg)
{
    free(a->last_error);
    a->last_error = strdup(msg ? msg : "unknown error");
    set_state(a, NM_AGENT_ERROR);
}

/* The active model's row in the provider catalog — the ONE lookup behind
 * the vision claim, the tool-use claim and the context window. Resolved
 * with the CACHED catalog read, never the blocking drive: every call site
 * runs on the UI thread (nm_agent_new from a /provider switch or from
 * startup, begin_round from a turn's first step, nm_agent_context_limit
 * from every frame that composes the gauge), where a live fetch is a
 * freeze — the rule is that on the UI thread the catalog is read with
 * models_cached, never fetching. A cold cache therefore
 * answers the static fallback, and a model that is not in it stays
 * unknown (-1): exactly the degradation an unknown model always had, and
 * what the /model popup's async fetch is for. Because every reader
 * resolves HERE, the answer follows the cache with no event and no push:
 * the window used to be a copy pushed at construction, so a fetch that
 * landed later could not move it. The drive fills `n` BEFORE the lookup
 * reads it — in one expression the read could be sequenced before the
 * call (argument evaluation order is unspecified), which silently looked
 * up zero entries. */
static const NmModel *model_entry(const NmProvider *p, const char *model)
{
    if (!p || !p->models_cached || !model || !*model)
        return NULL;
    /* The catalog id the provider resolves `model` to (D4): a routing
     * variant is not an entry, so a hand-typed `vendor/model:nitro`
     * still answers with the base row's window, badges and tool claim,
     * while a catalog variant (`:free`) resolves to itself. With no
     * hook the lookup is an exact match, which is every other provider.
     */
    char resolved[NM_MODEL_ID_MAX];
    const char *want = model;
    if (p->catalog_model)
        want = p->catalog_model(p, model, resolved, sizeof(resolved));
    size_t n = 0;
    const NmModel *models = p->models_cached(p, &n);
    for (size_t i = 0; i < n; i++) {
        if (models[i].id && strcmp(models[i].id, want) == 0)
            return &models[i];
    }
    return NULL;
}

/* The active model's vision flag: 1 accepts image content parts, 0 is
 * text-only, -1 unknown. Resolved here, at construction, because the
 * assembled system prompt has to declare the capability (context.c's
 * vision_clause) — a coding-agent identity with file tools otherwise
 * makes an attached image read as a file to go read. The clause sits
 * inside the cached prefix on purpose, so this one is a per-chat read;
 * the UI resolves the same flag for its text-only warning (chat_app.c),
 * which must follow the CURRENT model. */
static int model_vision(const NmProvider *p, const char *model)
{
    const NmModel *m = model_entry(p, model);
    return m ? m->vision : -1;
}

/* Resolve the capability clause against the NOW-current catalog, and
 * republish the session's system prompt when it changed. The one
 * moment this may run is while the active model's cached prefix is
 * cold, because a clause that landed under a warm prefix would throw
 * the provider's cache away (the same reason the <env> git stage makes
 * the first round WAIT). Two moments qualify: the chat's first request
 * (nothing has been cached yet) and every model change (the new model
 * has never seen this conversation, so its prefix is cold whatever we
 * send — the switch has already re-billed the session).
 *
 * clause_pending is the gate, so this is per-model, never per-turn: a
 * catalog that warms mid-chat for the SAME model must not churn. The
 * read is the CACHED one (model_vision) — this runs on the UI thread,
 * where a live fetch is the /provider freeze BUG 1 measured. */
static void apply_vision_clause(NmAgent *a)
{
    if (!a->clause_pending)
        return;
    if (nm_context_set_vision(a->context,
                              model_vision(a->provider, a->model)) > 0 &&
        a->session)
        nm_session_set_system(a->session,
                              nm_context_system_prompt(a->context));
}

/* The active model's tool-use claim, from the provider catalog (the
 * one authority): NmModel.tools — 1 claimed, 0 the catalog says
 * nothing, -1 the catalog lists the parameters and does NOT claim
 * "tools". A provider that cannot answer (no catalog, the model not
 * in it) says NOTHING, which keeps the toolset: an unknown model must
 * not silently lose its tools. Resolved at the point of use
 * (begin_round), not at construction, because /model switches the
 * model on a live agent without rebuilding it — the same reason the
 * round cap, the echo mode and the context window are lookups, not
 * pushed copies.
 * The CACHED read, for the same reason model_vision takes it: this
 * runs inside the first step of a turn, on the UI thread, where the
 * blocking drive would re-pay a dead peer's fetch deadline EVERY
 * round (an empty catalog is never negatively cached) — and emit a
 * spurious connect notice with it. An uncached catalog says nothing
 * (0), which keeps the toolset. */
static int model_tools(const NmProvider *p, const char *model)
{
    const NmModel *m = model_entry(p, model);
    return m ? m->tools : 0;
}

/* A usage slot with nothing in it: every field unknown (-1), never a
 * fabricated 0. The gauge's own rule — a REPORTED 0 is a fact, an
 * absent report is an unknown — and the sentinels are what make the
 * two tell apart (a slot that starts at 0 would report a cache write
 * of zero before the provider ever said a word about writes). */
static void usage_reset(NmUsage *u)
{
    u->prompt_tokens = -1;
    u->completion_tokens = -1;
    u->total_tokens = -1;
    u->cached_tokens = -1;
    u->cache_write_tokens = -1;
    u->cost_usd = -1.0;
    u->opencode_list_cost = -1.0;
    u->opencode_allowance = -1.0;
}

NmAgent *nm_agent_new(const NmProvider *provider, const char *model,
                      NmToolset *tools, void *userdata)
{
    NmAgent *a = calloc(1, sizeof(NmAgent));
    if (!a)
        return NULL;
    a->provider = provider;
    a->model = model ? strdup(model) : NULL;
    a->tools = tools;
    a->userdata = userdata;
    a->state = NM_AGENT_IDLE;
    /* Usage gauge starts unknown: sentinels until the provider reports. */
    usage_reset(&a->last_usage);
    usage_reset(&a->round_usage);
    /* Context assembly is construction-time I/O (one walk + a couple
     * of bounded reads). Failure degrades to the base prompt, never
     * to a failed agent. The model's vision flag is part of the
     * prompt (the capability clause), so it is resolved here — from
     * the CACHED catalog read: this runs on the UI thread (a
     * /provider switch, startup), where a live fetch is the freeze
     * BUG 1 measured. A cold cache claims nothing (context.c adds no
     * clause for -1); the /model popup's async fetch warms it. */
    a->context = nm_context_new(NULL, model_vision(provider, model));
    /* The Agent Skills registry, owned by THIS agent for its whole life:
     * one build feeds both halves — the prompt's menu here and the
     * load_skill lookup in tool_ctx below — so a name the model reads is
     * a name the tool accepts. Rebuilt with the agent (a /provider switch
     * re-discovers, which is also when a re-set `skills` key lands). */
    a->skills = nm_skills_new(NULL);
    nm_context_set_skills(a->context, a->skills);
    /* That read can be cold (a wire provider's warm lands later), so the
     * clause is not final: the first turn resolves it again, before its
     * request is built. */
    a->clause_pending = 1;
    /* The <env> git section is the one part that must not run on this
     * thread: `git status` on a monorepo can hang for seconds. Start it
     * as a hidden process job (drained by the app's event loop) and let
     * the first round wait for it — nm_agent_start/step below. A
     * non-git cwd starts nothing and the prompt is already final. */
    a->env_job = -1;
    if (nm_context_env_git_pending(a->context)) {
        char err[128];
        int id = -1;
        NmProc *p = nm_proc_start(nm_context_env_git_command(),
                                  nm_context_env_cwd(a->context), NULL, &id, err,
                                  sizeof(err));
        if (p) {
            nm_proc_set_hidden(p, 1); /* not the user's job: /ps skips it */
            a->env_job = id;
            a->env_deadline = nm_monotonic_seconds() +
                              (double)NM_CONTEXT_GIT_TIMEOUT_MS / 1000.0;
        }
        /* A failed spawn (job cap, no shell) degrades to the gitless
         * prompt: the <env> block's repo flag still says "yes", the
         * section is simply absent. */
    }
    nm_conversation_id_new(a->conversation_id);
    /* The session's file ledger (file_ledger.h). A ledger allocation
     * failure is not an agent failure: every read simply reads, which
     * is exactly the behavior without one. */
    a->file_ledger = nm_file_ledger_new();
    a->tool_ctx.workdir = NULL; /* relative paths resolve against the cwd */
    a->tool_ctx.ledger = a->file_ledger;
    a->tool_ctx.skills = a->skills; /* the menu's own table */
    return a;
}

void nm_agent_free(NmAgent *a)
{
    if (!a)
        return;
    nm_agent_on_notice(a, NULL); /* release the transport notice slot */
    /* The <env> git stage, if it is still running: kill and unregister
     * it (the agent is going away; nothing will drain it). */
    if (a->env_job > 0) {
        NmProc *p = nm_proc_find(a->env_job);
        if (p)
            nm_proc_close(p);
        a->env_job = -1;
    }
    if (a->stream && a->provider->chat_end)
        a->provider->chat_end(a->stream);
    if (a->exec && a->exec_tool && a->exec_tool->end)
        a->exec_tool->end(a->exec); /* reap a live async tool */
    free(a->model);
    free(a->effort);
    free(a->api_key);
    free(a->last_error);
    free(a->text); /* reused round buffer; released with the agent */
    free(a->reasoning);
    nm_rewrap_free(&a->rewrap);
    free(a->details);
    for (size_t i = 0; i < a->n_tool_images; i++)
        free(a->tool_images[i].tool);
    free(a->tool_images);
    nm_tool_calls_free(a->calls, a->n_calls);
    nm_context_free(a->context);
    nm_skills_free(a->skills); /* the table the context's menu came from */
    nm_session_free(a->session);
    nm_file_ledger_free(a->file_ledger);
    free(a->round_images);
    free(a->mentions_note);
    free(a);
}

/* The transport's connect-walk notice arrives through a separate
 * process-global channel (a wire tap slot cannot be shared: the debug
 * recorder owns it when armed), reaches the notice callback on
 * whichever agent opened the round. One process-global agent pointer —
 * one chat app per process (the same reason chat_app.c has s_app). */
static NmAgent *g_notice_agent;

static void agent_notice_tap(void *ud, const char *host, int port, int idx,
                             int n_addrs, int family)
{
    (void)ud;
    (void)port;
    NmAgent *a = g_notice_agent;
    if (!a || !a->on_notice)
        return;
    char msg[256];
    /* The family rides ON the event (the walk's NM_FAMILY_* bit), and
     * nm_family_name is the one spelling — the walk's diagnostics and
     * the app's skip notice read it too, so the line names IPv4/IPv6,
     * not an opaque index. */
    snprintf(msg, sizeof(msg),
             "connect: %s %d/%d (%s) did not answer — trying the next address",
             host && *host ? host : "host", idx + 1, n_addrs,
             nm_family_name(family));
    a->on_notice(msg, a->userdata);
}

void nm_agent_on_delta(NmAgent *a, NmStreamCallback cb) { a->on_delta = cb; }
void nm_agent_on_tool(NmAgent *a, NmToolCallback cb) { a->on_tool = cb; }
void nm_agent_on_state(NmAgent *a, NmAgentStateFn cb) { a->on_state = cb; }
void nm_agent_on_notice(NmAgent *a, NmAgentNoticeFn cb)
{
    if (!a)
        return;
    a->on_notice = cb;
    /* The transport's notice channel is process-global (one chat app
     * per process — chat_app.c's s_app singleton is the same fact).
     * Registering claims it for this agent; clearing (cb NULL) or
     * freeing the agent releases it so no dangling pointer survives. */
    if (cb) {
        g_notice_agent = a;
        nm_transport_set_connect_notice(agent_notice_tap, NULL);
    } else if (g_notice_agent == a) {
        g_notice_agent = NULL;
        nm_transport_set_connect_notice(NULL, NULL);
    }
}

void nm_agent_on_reminder(NmAgent *a, NmAgentReminderFn cb)
{
    if (a)
        a->on_reminder = cb;
}

void nm_agent_on_round_meta(NmAgent *a, NmAgentRoundMetaFn cb)
{
    if (a)
        a->on_round_meta = cb;
}

void nm_agent_on_credit_fold(NmAgent *a, NmAgentCreditFoldFn cb)
{
    if (a)
        a->on_credit_fold = cb;
}

void nm_agent_last_usage(const NmAgent *a, NmUsage *out)
{
    if (!out)
        return;
    if (a && a->has_usage)
        *out = a->last_usage;
    else
        usage_reset(out);
}

void nm_agent_on_warning(NmAgent *a, NmAgentWarningFn cb)
{
    if (a)
        a->on_warning = cb;
}

/* The gauge's tier — the ONE threshold policy (see agent.h). */
int nm_agent_context_tier(const NmAgent *a)
{
    long used = nm_agent_context_used_tokens(a);
    long limit = nm_agent_context_limit(a);
    if (used < 0 || limit <= 0)
        return 0;
    double pct = (double)used * 100.0 / (double)limit;
    if (pct >= 95.0)
        return 2;
    if (pct >= 85.0)
        return 1;
    return 0;
}

int nm_agent_reminders(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_bool(c, NM_CFG_KEY_REMINDERS, 1) : 1;
}

/* The facts the rules read: every one of them is state the agent
 * already owns, filled at the firing point (no rule reaches into the
 * agent, and nothing here does I/O). */
static void reminder_facts(NmAgent *a, NmReminderFacts *f)
{
    memset(f, 0, sizeof(*f));
    f->turn = a->turn;
    f->ctx_used = nm_agent_context_used_tokens(a);
    f->ctx_limit = nm_agent_context_limit(a);
    f->ctx_tier = nm_agent_context_tier(a);
    f->round = a->round;
    f->round_cap = nm_agent_max_rounds(a);
    f->output_cuts = a->output_cuts;
    /* The process registry: the jobs the MODEL started. nevermore's own
     * machinery (the context <env> git stage) is hidden and is not the
     * model's business — a reminder naming it would be noise the model
     * cannot act on. */
    int n = nm_proc_count();
    for (int i = 0; i < n && f->n_jobs < NM_REMINDER_MAX_JOBS; i++) {
        NmProc *p = nm_proc_at(i);
        if (!p || !nm_proc_live(p) || nm_proc_hidden(p))
            continue;
        f->job_ids[f->n_jobs++] = nm_proc_id(p);
        if (nm_proc_buffered(p) > 0)
            f->jobs_waiting = 1;
    }
}

/* Evaluate one firing point and, when something fires, hand every
 * reminder to the UI (transparency). The buffers are the caller's; the
 * agent decides where the bytes go (a tool result's content, or one
 * synthetic user message). */
static void reminders_at(NmAgent *a, NmReminderPoint point, NmReminderFacts *f,
                         NmReminderOut *out)
{
    nm_reminder_out_init(out);
    if (!nm_agent_reminders(a))
        return;
    nm_reminder_eval(point, f, a->reminder_latch, out);
    for (size_t i = 0; i < out->n_fired; i++) {
        if (a->on_reminder)
            a->on_reminder(out->fired[i].name, out->fired[i].text,
                           out->fired[i].channel, a->userdata);
    }
}

/* The USER channel: reminders about the conversation's state ride ONE
 * synthetic user message (harness speech, in the channel models
 * actually attend to — tool output is read as data). Appended at the
 * current position and never touched again, so the prefix before it is
 * untouched and the provider's cache survives; the text says it is the
 * harness talking (see the system-prompt clause).
 *
 * Returns 1 when a message was appended, 0 when there was nothing to
 * say. */
static int append_user_reminders(NmAgent *a, NmReminderPoint point)
{
    if (!a->session)
        return 0;
    NmReminderFacts f;
    reminder_facts(a, &f);
    NmReminderOut out;
    reminders_at(a, point, &f, &out);
    int appended = 0;
    if (out.user.data && *out.user.data) {
        nm_session_append(a->session, NM_ROLE_USER, out.user.data);
        appended = 1;
    }
    nm_reminder_out_free(&out);
    return appended;
}

/* ---- the `@` mention note (mention.h, chat_app.c) ---------------- */

/* One mention as the note spells it: the path, its kind, and a file's
 * size. "src/chat_app.c (file, 212 KB)" / "src/ (directory)". */
static int mention_phrase(NmReminderBuf *b, const NmMentionRef *r)
{
    char size[32];
    size[0] = '\0';
    if (!r->is_dir && r->size >= 0)
        nm_size_text((size_t)r->size, size, sizeof(size));
    char line[512];
    int n;
    if (r->is_dir)
        n = snprintf(line, sizeof(line), "%s (directory)", r->path);
    else if (size[0])
        n = snprintf(line, sizeof(line), "%s (file, %s)", r->path, size);
    else
        n = snprintf(line, sizeof(line), "%s (file)", r->path);
    if (n < 0)
        return -1;
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    return nm_reminder_buf_append(b, line, len);
}

int nm_agent_note_mentions(NmAgent *a, const NmMentionRef *refs, size_t n)
{
    if (!a)
        return -1;
    free(a->mentions_note);
    a->mentions_note = NULL;
    if (!refs || n == 0)
        return 0;

    NmReminderBuf b;
    if (nm_reminder_buf_init(&b) != 0)
        return -1;
    if (nm_reminder_buf_append(&b, "The user referenced: ", 21) != 0)
        goto oom;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && nm_reminder_buf_append(&b, ", ", 2) != 0)
            goto oom;
        if (mention_phrase(&b, &refs[i]) != 0)
            goto oom;
    }
    if (nm_reminder_buf_append(&b,
                               ". Use read_file (or the list tools) to read "
                               "what you need.",
                               sizeof(". Use read_file (or the list tools) to "
                                      "read what you need.") -
                                   1) != 0)
        goto oom;
    a->mentions_note = b.data; /* ownership moves; b is not freed */
    return 0;

oom:
    nm_reminder_buf_free(&b);
    return -1;
}

/* Append the queued mention note as ONE synthetic user message, right
 * after the user's own and before the turn's state reminders: the
 * prefix before it is untouched, so the provider's cached prefix
 * survives, and the human sees the bytes the model saw (on_reminder).
 * Unlike the rule table this is not edge-latched and not gated by the
 * `reminders` key — a mention is the user's own explicit act on this
 * message, and it is bounded by the number of mentions instead. */
static void append_mention_note(NmAgent *a)
{
    if (!a->mentions_note || !*a->mentions_note || !a->session)
        return;
    NmReminderBuf framed;
    if (nm_reminder_buf_init(&framed) != 0) {
        free(a->mentions_note);
        a->mentions_note = NULL;
        return;
    }
    nm_reminder_frame(&framed, a->mentions_note);
    if (framed.data && *framed.data) {
        nm_session_append(a->session, NM_ROLE_USER, framed.data);
        if (a->on_reminder)
            a->on_reminder("mentions", a->mentions_note,
                           NM_REMINDER_CHANNEL_USER, a->userdata);
    }
    nm_reminder_buf_free(&framed);
    free(a->mentions_note);
    a->mentions_note = NULL;
}

void nm_agent_set_endpoint(NmAgent *a, const char *base_url, const char *api_key)
{
    if (!a)
        return;
    a->base_url = base_url;
    free(a->api_key);
    a->api_key = api_key ? strdup(api_key) : NULL;
}

/* Change the model id on a live agent: subsequent rounds (and turns)
 * ride the new id; the session survives. Used by the TUI's /model. */
void nm_agent_set_model(NmAgent *a, const char *model)
{
    if (!a || !model || !*model)
        return;
    /* A re-set is not a change: only a NEW id makes a new model's cached
     * prefix cold (apply_vision_clause), so re-setting the current one
     * must not re-resolve and churn a warm prefix. (It also keeps a
     * caller that passes the agent's own string from freeing it under
     * itself.) */
    if (a->model && strcmp(a->model, model) == 0)
        return;
    free(a->model);
    a->model = strdup(model);
    /* Effort is a per-model fact: the new model's catalog may not
     * even list the old level, so every model change resets to
     * unset (the provider's default rules). Switching away and
     * back does not restore it — reset on EVERY change, not
     * memory per model. */
    free(a->effort);
    a->effort = NULL;
    /* The new model has never seen this conversation, so its prefix is
     * cold whatever we send — the switch has already re-billed the
     * session, and there is no cache left to protect. Resolve the
     * capability clause now (the prompt is right before the next turn)
     * and again at that turn's start, where the cached read is fresher;
     * begin_round closes the window. */
    a->clause_pending = 1;
    apply_vision_clause(a);
}

/* Case-insensitive ASCII equality, character-level (no strcasecmp,
 * no locale — the transport / chat_app precedent). */
static int effort_ieq(const char *a, const char *b)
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

/*---- reasoning effort ----*/

/* The current model's catalog row (model_entry), for the effort
 * vocabulary. NULL when the catalog knows no row for it. */
static const NmModel *effort_model(const NmAgent *a)
{
    return (a && a->provider) ? model_entry(a->provider, a->model) : NULL;
}

/* The effort level the next request will send, in the catalog's own
 * spelling, or NULL when unset (the provider's default rules). The
 * status row and /config read this; begin_round fills the request
 * from it. Borrowed — valid while the agent lives. */
const char *nm_agent_effort(const NmAgent *a)
{
    return a ? a->effort : NULL;
}

/* The current model's catalog effort vocab ("low|medium|high") and
 * its catalog default, for the /effort listing and refusals.
 * Borrowed from the catalog row; NULL when the model names no
 * levels (no knob). */
const char *nm_agent_effort_levels(const NmAgent *a)
{
    const NmModel *m = effort_model(a);
    return (m && m->effort_levels && *m->effort_levels)
               ? m->effort_levels
               : NULL;
}

const char *nm_agent_effort_default(const NmAgent *a)
{
    const NmModel *m = effort_model(a);
    return (m && m->effort_default && *m->effort_default)
               ? m->effort_default
               : NULL;
}

/* Set (or clear) the reasoning effort. `level` NULL/"" clears to
 * unset. Otherwise the level is validated against the CURRENT
 * model's catalog list — case-insensitive, stored/reported in
 * catalog spelling — and refused (0, state unchanged) when the
 * model names no levels or the level is not listed. Refuse, never
 * clamp: the wire's own enum is wider than some catalogs and
 * silently ignores an unlisted value, so the catalog is
 * the only honest guard. A change applies to the very next round
 * (top-level field, never frozen). */
int nm_agent_set_effort(NmAgent *a, const char *level)
{
    if (!a)
        return 0;
    if (!level || !*level) {
        free(a->effort);
        a->effort = NULL;
        return 1;
    }
    const char *levels = nm_agent_effort_levels(a);
    if (!levels)
        return 0;
    /* Walk the "|"-joined list; the catalog spelling wins. */
    const char *p = levels;
    while (*p) {
        const char *sep = strchr(p, '|');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        char cand[64];
        if (len >= sizeof(cand))
            len = sizeof(cand) - 1;
        memcpy(cand, p, len);
        cand[len] = '\0';
        if (effort_ieq(cand, level)) {
            char *copy = strdup(cand);
            if (!copy)
                return 0;
            free(a->effort);
            a->effort = copy;
            return 1;
        }
        if (!sep)
            break;
        p = sep + 1;
    }
    return 0;
}

/* The tool-round cap is the config store's `rounds` key, resolved at
 * the point of use (the agent keeps no copy — a setter that pushed one
 * was the proxy this design deletes). No store installed (a unit test
 * with no config) = the built-in default. */
int nm_agent_max_rounds(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_int(c, NM_CFG_KEY_ROUNDS,
                                     NM_AGENT_DEFAULT_MAX_ROUNDS)
             : NM_AGENT_DEFAULT_MAX_ROUNDS;
}

/* ---- context-usage gauge (provider-reported) ---- */

int nm_agent_context_has_usage(const NmAgent *a)
{
    return a ? a->has_usage : 0;
}

long nm_agent_context_used_tokens(const NmAgent *a)
{
    return a ? a->last_usage.prompt_tokens : -1;
}

long nm_agent_context_cached_tokens(const NmAgent *a)
{
    return a ? a->last_usage.cached_tokens : -1;
}

void nm_agent_round_meta(const NmAgent *a, NmRoundMeta *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (a)
        *out = a->round_meta;
}

/* Bounded append for the composed notice line: advances `off` by what
 * actually landed, never past the buffer's last byte, so a truncated
 * notice loses its tail and nothing else. */
static size_t round_meta_append(char *out, size_t cap, size_t off,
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

/* The SERVED line (D6), one spelling for both carriers. See agent.h for
 * the shapes and the fire rule's home (the agent, not here). */
int nm_agent_round_meta_served_text(const NmRoundMeta *meta, char *out,
                                    size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = '\0';
    if (!meta || (!meta->served_provider[0] && !meta->service_tier[0]))
        return 0;
    size_t off = 0;
    if (meta->source[0])
        off = round_meta_append(out, cap, off, "%s: ", meta->source);
    if (meta->served_provider[0]) {
        off = round_meta_append(out, cap, off, "served by %s",
                                meta->served_provider);
        /* A tier the wire never named is UNKNOWN, not `default`: a
         * workspace default fills the field in server-side, so absent
         * means "the provider did not say". */
        if (meta->service_tier[0])
            off = round_meta_append(out, cap, off, " (%s tier)",
                                    meta->service_tier);
        else
            off = round_meta_append(out, cap, off, " (tier unknown)");
    } else {
        off = round_meta_append(out, cap, off, "served at the %s tier",
                                meta->service_tier);
    }
    return (int)off;
}

/* The active model's window, from the provider catalog (the one
 * authority), resolved at the point of use — the same cached lookup as
 * the vision and tool-use claims, so the answer follows a cache the
 * /model popup's async fetch warmed. -1 = unknown (an ids-only live
 * catalog, or a model the static fallback does not carry). */
long nm_agent_context_limit(const NmAgent *a)
{
    const NmModel *m = a ? model_entry(a->provider, a->model) : NULL;
    return m ? m->context_length : -1;
}

NmSkills *nm_agent_skills(const NmAgent *a)
{
    return a ? a->skills : NULL;
}

/* ---- session accounting (provider-agnostic; see NmUsage) ---- */

long nm_agent_session_rounds(const NmAgent *a)
{
    return a ? a->sess_rounds : 0;
}

long nm_agent_session_input_tokens(const NmAgent *a)
{
    if (!a || !a->sess_in_seen)
        return -1;
    return a->sess_in;
}

long nm_agent_session_output_tokens(const NmAgent *a)
{
    if (!a || !a->sess_out_seen)
        return -1;
    return a->sess_out;
}

long nm_agent_session_cache_read_tokens(const NmAgent *a)
{
    if (!a || !a->sess_read_seen)
        return -1;
    return a->sess_cache_read;
}

long nm_agent_session_cache_write_tokens(const NmAgent *a)
{
    if (!a || !a->sess_write_seen)
        return -1;
    return a->sess_cache_write;
}

long nm_agent_session_cache_base_tokens(const NmAgent *a)
{
    if (!a || !a->sess_read_seen)
        return -1;
    return a->sess_cache_base;
}

/* The stream-inactivity budget is the config store's `timeout` key,
 * resolved at the point of use (the agent keeps no copy — a setter that
 * pushed one was the proxy this design deletes). >0 = milliseconds,
 * 0 = `off` (the deadline disabled — a purely readiness-driven stream);
 * no store installed (a unit test with no config) = the built-in
 * default. */
int nm_agent_timeout_ms(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_duration_ms(c, NM_CFG_KEY_TIMEOUT,
                                             NM_AGENT_DEFAULT_TIMEOUT_MS)
             : NM_AGENT_DEFAULT_TIMEOUT_MS;
}

/* The image window: how many REQUESTS an image rides before its
 * marker stands in for it (the store's `image_live` key, resolved at
 * the point of use — 0 = `off` = every request carries the image).
 * The agent keeps no copy: the store is read when a request is
 * composed, so `/config set image_live 2` reaches the next request
 * without a restart. */
unsigned long nm_agent_image_live(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    if (!c)
        return 1; /* the built-in default */
    int n = nm_config_resolve_image_live(c);
    return n > 0 ? (unsigned long)n : 0;
}

/* Has a millisecond budget that started at `since` elapsed?  The ONE
 * due-ness test for the stream-inactivity deadline: both the reported
 * wait (nm_agent_next_timeout_ms's 0) and the step's enforcement call
 * it, so "0 = step now" is literally true.  Testing them separately (a
 * truncated remaining-millis reading against an exact comparison) let
 * the deadline read as due up to a millisecond early, and a tick that
 * woke on that 0 stepped into a stream that still had time left. */
static int budget_spent(double since, int budget_ms)
{
    return budget_ms > 0 &&
           (nm_monotonic_seconds() - since) * 1000.0 >= (double)budget_ms;
}

int nm_agent_next_timeout_ms(const NmAgent *a)
{
    if (!a)
        return -1;

    /* Only the busy states wait: streaming (the inactivity deadline)
     * and a live async tool (its own deadline). */
    int busy = a->state == NM_AGENT_STREAMING ||
               a->state == NM_AGENT_RUNNING_TOOL;
    if (!busy)
        return -1;

    /* The <env> git stage owns the wait while the first round waits for
     * it: the deadline, or 0 when the output stream is exhausted and the
     * next step should reap + finish. */
    if (a->awaiting_env) {
        NmProc *p = a->env_job > 0 ? nm_proc_find(a->env_job) : NULL;
        if (!p || nm_proc_handle(p) < 0)
            return 0; /* resolved / exhausted: step now to finish */
        return nm_until_ms(a->env_deadline);
    }

    int best = -1;

    /* A live async tool that declares a deadline (web_search's request
     * timeout, exec_command/write_stdin's job yield window). */
    if (a->exec && a->exec_tool && a->exec_tool->deadline_ms) {
        int t = a->exec_tool->deadline_ms(a->exec);
        if (t >= 0)
            best = t;
    }

    /* The open stream's own deadline (the connect walk's per-address
     * budget). A black-holed address produces NO socket event — never
     * writable, never exceptional — so an interest-only wait would
     * never step the walk and the budget would never fire; this is
     * what gives the walk its drive on the event-driven path. */
    if (a->stream && a->provider->chat_stream_wait_ms) {
        int t = a->provider->chat_stream_wait_ms(a->stream);
        if (t >= 0 && (best < 0 || t < best))
            best = t;
    }

    /* The stream-inactivity budget (only while a stream is open — the
     * tool phase has no stream and uses the tool's own deadline). */
    int to = nm_agent_timeout_ms(a);
    if (a->stream && to > 0) {
        int t;
        if (budget_spent(a->last_activity, to)) {
            t = 0; /* due now: the step enforces the same test */
        } else {
            t = nm_until_ms(a->last_activity + (double)to / 1000.0);
            if (t == 0)
                t = 1; /* under a millisecond left: not due, wake again */
        }
        if (best < 0 || t < best)
            best = t;
    }

    return best;
}

/* The echo mode in force. It is the store's `reasoning_echo` key,
 * resolved at the point of use (`all` by default: the copies ride back
 * unless the user says otherwise; the trace is received and displayed
 * either way); from the first request that actually carried a trace it
 * is the mode frozen at that moment, whatever the store says now. See
 * agent.h for why the freeze is not optional (a prefix that gains or
 * loses the field is a different prefix: prompt cache + the replay
 * check the echo answers) and docs/OPENCODE-API.md §3 for the observed
 * failure behind `tools`.
 *
 * There is no provider layer: the knobs are the whole control, and a
 * provider's wire is served by the widest mode the copy can take (the
 * strict echo-back means a model that never sends `reasoning_details`
 * never receives the field, whatever the mode says). */
NmReasoningEcho nm_agent_reasoning_echo_next(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    return c ? nm_config_reasoning_echo_mode(c) : NM_REASONING_ECHO_ALL;
}

NmReasoningEcho nm_agent_reasoning_echo(const NmAgent *a)
{
    if (a && a->reasoning_echo_frozen)
        return a->reasoning_echo_mode;
    return nm_agent_reasoning_echo_next(a);
}

int nm_agent_reasoning_echo_frozen(const NmAgent *a)
{
    return a ? a->reasoning_echo_frozen : 0;
}

/* The signature echo mode in force. Same shape as its trace twin: the
 * store's `signature_echo` key, resolved at the point of use (`all` by
 * default), no provider layer. Resolution is at the point of use until
 * a request actually carries the field, which freezes the mode for the
 * conversation (a prefix that gains or loses it is a different prefix).
 * See agent.h for the full contract. */
NmReasoningEcho nm_agent_signature_echo_next(const NmAgent *a)
{
    (void)a;
    NmConfig *c = nm_config_store();
    return c ? nm_config_signature_echo_mode(c) : NM_REASONING_ECHO_ALL;
}

NmReasoningEcho nm_agent_signature_echo(const NmAgent *a)
{
    if (a && a->signature_echo_frozen)
        return a->signature_echo_mode;
    return nm_agent_signature_echo_next(a);
}

int nm_agent_signature_echo_frozen(const NmAgent *a)
{
    return a ? a->signature_echo_frozen : 0;
}

NmAgentState nm_agent_state(const NmAgent *a)
{
    return a ? a->state : NM_AGENT_IDLE;
}

const char *nm_agent_last_error(const NmAgent *a)
{
    return a ? a->last_error : NULL;
}

/* ---------------------------------------------------------------- */
/* Turn internals                                                    */
/* ---------------------------------------------------------------- */

/* Reasoning display callback: the rewrap pass produces display bytes;
 * forward them as the reasoning channel. */
static void reason_display_emit(void *userdata, const char *text, size_t len)
{
    NmAgent *a = userdata;
    if (a && a->on_delta && text && len)
        a->on_delta(NM_STREAM_REASONING, text, NULL, 0, a->userdata);
}

/* Flush the reasoning display pass (phase boundary, tool call, round
 * end). Idempotent; the raw trace in a->reasoning is untouched. */
static void reason_display_finish(NmAgent *a)
{
    if (!a)
        return;
    nm_rewrap_finish(&a->rewrap, reason_display_emit, a);
}

/* Streaming collector: content text accumulates into the agent's
 * reused round buffer; reasoning text accumulates into a second
 * reused buffer (recorded with the round's assistant message —
 * displayed, and re-sent as reasoning_content only when the echo-back
 * is enabled). The final NULL-content call delivers the assembled tool
 * calls (ownership moves in here, moves out at the end of the
 * round). Agent-internal, installed as the request's on_delta for
 * every round. */
static void round_on_delta(NmStreamChannel channel, const char *delta_text,
                           const NmToolCall *calls, size_t n_calls,
                           void *userdata)
{
    NmAgent *a = userdata;
    /* Any delta is progress: the inactivity deadline resets on the wire
     * activity that produced it (a live answer is never cut). */
    a->last_activity = nm_monotonic_seconds();

    /* Any other channel ends the reasoning display phase (reasoning and
     * content/image are phase-sequential; a tool-call completion also
     * arrives below with delta_text NULL). Flush held reasoning display
     * bytes before the next phase can reach the UI. */
    if (channel != NM_STREAM_REASONING &&
        channel != NM_STREAM_REASONING_DETAILS)
        reason_display_finish(a);

    /* A generated image: the WHOLE data URL in one event. The received
     * bytes are attached VERBATIM into the session
     * store (they are the canonical part — a re-encode would break the
     * replay prefix) and ride the round's assistant message at
     * finish_round. A bare http(s) URL is not fetched by design (the
     * FETCH tier is deferred): it degrades to a notice, never a turn
     * failure. */
    if (channel == NM_STREAM_IMAGE && delta_text && *delta_text) {
        if (strncmp(delta_text, "data:", 5) != 0) {
            if (a->on_notice) {
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "image: the model sent a remote URL — not fetched "
                         "(%.80s%s)",
                         delta_text, strlen(delta_text) > 80 ? "…" : "");
                a->on_notice(msg, a->userdata);
            }
            return;
        }
        /* The store's name for the image is a plain noun. The number a
         * person references it by is CHAT-scoped (the store index + 1)
         * and belongs to the UI, which prints it as the block's
         * caption; a round-relative name here would collide with
         * itself in every later round's marker. */
        char reason[64];
        long id = nm_session_attach_image_url(a->session, delta_text,
                                              strlen(delta_text), reason,
                                              sizeof(reason));
        if (id < 0) {
            /* OOM-class or a payload that does not decode: the image is
             * not in the conversation — say so, never silently. */
            if (a->on_notice) {
                char msg[160];
                snprintf(msg, sizeof(msg), "image: dropped: %s", reason);
                a->on_notice(msg, a->userdata);
            }
            return;
        }
        if (a->n_round_images == a->round_images_cap) {
            size_t ncap = a->round_images_cap ? a->round_images_cap * 2 : 4;
            size_t *ni = realloc(a->round_images, ncap * sizeof(*ni));
            if (!ni)
                return; /* attached but unrecorded: the cancel case's
                         * harmless leftover (the store still holds it) */
            a->round_images = ni;
            a->round_images_cap = ncap;
        }
        a->round_images[a->n_round_images++] = (size_t)id;
        if (a->on_delta)
            a->on_delta(NM_STREAM_IMAGE, delta_text, NULL, 0, a->userdata);
        return;
    }

    if (delta_text && *delta_text) {
        if (channel == NM_STREAM_REASONING_DETAILS) {
            /* Copy the round's assembled array into the reused buffer
             * (the client's copy dies with its stream). Not forwarded to
             * the UI: an encrypted carrier is not the model's speech —
             * the trace text is, and it already rides NM_STREAM_REASONING.
             * The wire dump is the human's window on this. */
            size_t dlen = strlen(delta_text);
            if (a->details_len + dlen + 1 > a->details_cap) {
                size_t ncap = a->details_cap ? a->details_cap : 256;
                while (ncap < a->details_len + dlen + 1)
                    ncap *= 2;
                char *nb = realloc(a->details, ncap);
                if (!nb)
                    return; /* OOM: drop rather than die */
                a->details = nb;
                a->details_cap = ncap;
            }
            memcpy(a->details, delta_text, dlen);
            a->details_len = dlen;
            a->details[dlen] = '\0';
            return;
        }
        if (channel == NM_STREAM_REASONING) {
            /* Keep it with the round's assistant message (display now,
             * echo-back later if enabled); forward for display. */
            size_t dlen = strlen(delta_text);
            if (a->reasoning_len + dlen + 1 > a->reasoning_cap) {
                size_t ncap = a->reasoning_cap ? a->reasoning_cap : 256;
                while (ncap < a->reasoning_len + dlen + 1)
                    ncap *= 2;
                char *nb = realloc(a->reasoning, ncap);
                if (!nb)
                    return; /* OOM: drop rather than die */
                a->reasoning = nb;
                a->reasoning_cap = ncap;
            }
            memcpy(a->reasoning + a->reasoning_len, delta_text, dlen);
            a->reasoning_len += dlen;
            a->reasoning[a->reasoning_len] = '\0';
            /* Display only: rewrap token-boundary newline artifacts;
             * the session keeps the raw wire trace above. */
            if (a->on_delta)
                nm_rewrap_feed(&a->rewrap, delta_text, dlen,
                               reason_display_emit, a);
            return;
        }
        size_t dlen = strlen(delta_text);
        if (a->text_len + dlen + 1 > a->text_cap) {
            size_t ncap = a->text_cap ? a->text_cap : 256;
            while (ncap < a->text_len + dlen + 1)
                ncap *= 2;
            char *nb = realloc(a->text, ncap);
            if (!nb)
                return; /* OOM: drop the delta rather than die */
            a->text = nb;
            a->text_cap = ncap;
        }
        memcpy(a->text + a->text_len, delta_text, dlen);
        a->text_len += dlen;
        a->text[a->text_len] = '\0';
        if (a->on_delta)
            a->on_delta(NM_STREAM_CONTENT, delta_text, NULL, 0, a->userdata);
    }
    if (!delta_text && calls) {
        /* Final call: tool calls delivered; ownership of the array
         * moves to us. We free with nm_tool_calls_free at round end
         * (after the session has copied what it keeps). */
        reason_display_finish(a);
        a->calls = (NmToolCall *)calls;
        a->n_calls = n_calls;
    }
}

/* Agent-internal usage receiver: records THIS round's usage report
 * (multiple fires possible — see NmUsageFn) in the round's own slot.
 * The slot is published into the session's last-good report when the
 * round completes as a round that produced something; a round that
 * comes back void (nothing in it) publishes nothing, so the error
 * envelope's all-zero report never moves the gauge. */
static void round_on_usage(const NmUsage *usage, void *userdata)
{
    NmAgent *a = userdata;
    if (!usage)
        return;
    a->round_usage = *usage;
    a->round_usage_seen = 1;
}

/* Serialize the round's tool calls as the wire tool_calls array
 * (OpenAI shape), for the session's assistant message. */
static char *calls_to_json(const NmToolCall *calls, size_t n)
{
    NmJson *arr = nm_json_new_array();
    for (size_t i = 0; i < n; i++) {
        NmJson *tc = nm_json_new_object();
        nm_json_set(tc, "id", nm_json_new_string(calls[i].id));
        nm_json_set(tc, "type", nm_json_new_string("function"));
        NmJson *fn = nm_json_new_object();
        nm_json_set(fn, "name", nm_json_new_string(calls[i].name));
        nm_json_set(fn, "arguments",
                    nm_json_new_string(calls[i].args_json
                                           ? calls[i].args_json
                                           : ""));
        nm_json_set(tc, "function", fn);
        nm_json_push(arr, tc);
    }
    char *s = nm_json_dump(arr);
    nm_json_free(arr);
    return s;
}

/* Ensure the session exists, seeded with the assembled system prompt
 * (base text + the <project_context> block from AGENTS.md discovery;
 * see context.h). The session keeps message 0 across turns, and the
 * whole session rides every request — the context files can never be
 * dropped. */
static int ensure_session(NmAgent *a)
{
    if (a->session)
        return 0;
    a->session = nm_session_new(nm_context_system_prompt(a->context));
    return a->session ? 0 : -1;
}

long nm_agent_attach_image_named(NmAgent *a, const char *path,
                                 const char *name, char *reason,
                                 size_t reason_cap)
{
    if (!a) {
        if (reason && reason_cap)
            snprintf(reason, reason_cap, "no agent");
        return -1;
    }
    /* Attaching is the first thing a chat can do (the TUI's /image runs
     * before any submit), so the session — which owns the image store —
     * is built on demand here exactly as it is on the first turn. */
    if (ensure_session(a) != 0) {
        if (reason && reason_cap)
            snprintf(reason, reason_cap, "out of memory");
        return -1;
    }
    return nm_session_attach_image_named(a->session, path, name, reason,
                                         reason_cap);
}

long nm_agent_attach_image(NmAgent *a, const char *path, char *reason,
                           size_t reason_cap)
{
    return nm_agent_attach_image_named(a, path, NULL, reason, reason_cap);
}

const NmImage *nm_agent_image(const NmAgent *a, size_t id)
{
    return a ? nm_session_image(a->session, id) : NULL;
}

size_t nm_agent_image_count(const NmAgent *a)
{
    return a ? nm_session_image_count(a->session) : 0;
}

const NmSession *nm_agent_session(const NmAgent *a)
{
    return a ? a->session : NULL;
}

/* Adopt a WHOLE session as this agent's own: the one non-const door
 * beside the const borrow, and it swaps — never edits. Refused (-1, the
 * caller keeps the session) while a turn is in flight, because the
 * in-flight request was composed from the old session and the round's
 * appends would land in a chat nobody is looking at. On success (0) the
 * agent owns `s` and frees the old.
 *
 * What the swap settles: the <env> git stage is killed and the
 * capability clause's gate is closed — a loaded message 0 is final by
 * construction, and re-deriving the prompt (a spliced git section, a
 * re-resolved clause) would change the prefix the loaded chat already
 * paid for. The one re-arm that stands is /model's, on its own
 * cold-prefix argument.
 *
 * What the swap resets: everything a fresh agent starts empty — the
 * usage ledger (the loaded chat's rounds are not this process's bill),
 * the reminder edge latches, the output-cut count, the last error, and
 * the echo latches (the store's live value answers the next request,
 * as it would for a fresh chat). turn / turn_first are stale-by-design
 * between turns and stay. The file ledger is process memory, not
 * session bytes: untouched, so a re-read after a load bills once — the
 * same honest duplicate a long chat already produces. */
int nm_agent_adopt_session(NmAgent *a, NmSession *s)
{
    if (!a || !s)
        return -1;
    if (a->session == s)
        return 0; /* already adopted: a whole-session swap is a no-op */
    if (a->state == NM_AGENT_STREAMING || a->state == NM_AGENT_RUNNING_TOOL)
        return -1; /* a turn in flight: the caller keeps the session */
    /* The <env> git stage, if it is still running: kill it. Its section
     * would splice into a prompt the loaded chat already owns, and a
     * prefix that gains the section is a different prefix. */
    if (a->env_job > 0) {
        NmProc *p = nm_proc_find(a->env_job);
        if (p)
            nm_proc_close(p);
        a->env_job = -1;
    }
    a->awaiting_env = 0;
    a->clause_pending = 0;
    usage_reset(&a->last_usage);
    usage_reset(&a->round_usage);
    a->has_usage = 0;
    a->round_usage_seen = 0;
    a->sess_in = 0;
    a->sess_out = 0;
    a->sess_cache_read = 0;
    a->sess_cache_write = 0;
    a->sess_cache_base = 0;
    a->sess_rounds = 0;
    a->sess_in_seen = 0;
    a->sess_out_seen = 0;
    a->sess_read_seen = 0;
    a->sess_write_seen = 0;
    memset(&a->round_meta, 0, sizeof(a->round_meta));
    memset(a->prev_served_provider, 0, sizeof(a->prev_served_provider));
    memset(a->reminder_latch, 0, sizeof(a->reminder_latch));
    a->output_cuts = 0;
    a->reasoning_echo_frozen = 0;
    a->signature_echo_frozen = 0;
    free(a->last_error);
    a->last_error = NULL;
    /* One agent == one conversation: the routing id follows the
     * conversation, not the process. */
    nm_conversation_id_new(a->conversation_id);
    /* The swap itself: the agent owns the new session and frees the
     * old (which may never have existed — no turn, nothing attached). */
    nm_session_free(a->session);
    a->session = s;
    return 0;
}

/* The prompt a fresh session of THIS agent is minted with: the context's
 * assembled text (borrowed, valid for the agent's lifetime). `/new` mints
 * through it, so the fresh chat's wire prefix is the same prompt the next
 * boot would carry — never the ended conversation's possibly-stale copy
 * (an adopted file's message 0 included). */
const char *nm_agent_system_prompt(const NmAgent *a)
{
    if (!a || !a->context)
        return NULL;
    return nm_context_system_prompt(a->context);
}

/* Reset the per-round accumulation (start of each round). */
static void round_reset(NmAgent *a)
{
    a->text_len = 0;
    if (a->text)
        a->text[0] = '\0';
    a->reasoning_len = 0;
    if (a->reasoning)
        a->reasoning[0] = '\0';
    nm_rewrap_reset(&a->rewrap);
    /* The round's reasoning_details array dies with the round — a VOID
     * round's partial accumulation included (the retry starts empty:
     * the signature is not the answer, and a stale one must never ride
     * the retry). */
    a->details_len = 0;
    if (a->details)
        a->details[0] = '\0';
    nm_tool_calls_free(a->calls, a->n_calls);
    a->calls = NULL;
    a->n_calls = 0;
    /* Tool phase bookkeeping: a cancelled mid-round turn must not leave
     * the next round believing its first call was already announced. */
    a->tool_exec_idx = 0;
    a->tool_announced = 0;
    /* The round's collected images go with the round: a cancel drops the
     * pending fan-out (D8 — the turn is dead, and an unreferenced store
     * entry is harmless), and a fresh round starts collecting anew. */
    for (size_t i = 0; i < a->n_tool_images; i++)
        free(a->tool_images[i].tool);
    a->n_tool_images = 0;
    /* Same for images the model generated this round: the store keeps
     * the bytes (harmless), the round's id list goes with the round. */
    a->n_round_images = 0;
    /* A fresh round has not reported usage yet: the session ledger must
     * not re-add the previous round's last_usage (see finish_round),
     * and the round's own slot starts empty (a report the round never
     * made must not read as a report of zero). */
    a->round_usage_seen = 0;
    usage_reset(&a->round_usage);
    /* The previous round's provider metadata goes with the previous
     * round: a fresh round reports its own (or none). */
    memset(&a->round_meta, 0, sizeof(a->round_meta));
}

/* Compose the user-facing error from a failed chat round. The
 * result's message is always set (NmChatResult contract); this adds
 * the context the result can't know: which provider and, for auth
 * failures against a keyed provider with no key configured, the env
 * variable that would fix it.
 *
 * An upstream refusal gets its LABEL before the envelope: the
 * provider's display name, its error code, and whether the round
 * billed the router's key or the user's own. The label reads the
 * client's folded fields only — the raw body was parsed ONCE, at
 * capture, and still rides the message untouched
 * (docs/OPENROUTER-API.md §11). A router-level error carries no
 * metadata, so its label is empty and the message is the plain
 * `HTTP %d: <body>` it always was. */
static void chat_failure(NmAgent *a, const NmChatResult *r, char *out,
                         size_t cap)
{
    char label[192];
    size_t ln = 0;
    label[0] = '\0';
    if (r->meta.refusal_provider[0] || r->meta.refusal_code[0]) {
        ln += (size_t)snprintf(label + ln, sizeof(label) - ln,
                               "upstream %s refused",
                               r->meta.refusal_provider[0]
                                   ? r->meta.refusal_provider
                                   : "provider");
        if (r->meta.refusal_code[0] && r->meta.refusal_byok >= 0)
            ln += (size_t)snprintf(label + ln, sizeof(label) - ln,
                                   " (%s, %s)", r->meta.refusal_code,
                                   r->meta.refusal_byok
                                       ? "your own key"
                                       : "the router's key");
        else if (r->meta.refusal_code[0])
            ln += (size_t)snprintf(label + ln, sizeof(label) - ln, " (%s)",
                                   r->meta.refusal_code);
        else if (r->meta.refusal_byok >= 0)
            ln += (size_t)snprintf(label + ln, sizeof(label) - ln, " (%s)",
                                   r->meta.refusal_byok ? "your own key"
                                                        : "the router's key");
        snprintf(label + ln, sizeof(label) - ln, ": ");
    }

    size_t n = (size_t)snprintf(out, cap, "chat failed: %s%s", label,
                                r->message[0] ? r->message : "unknown error");
    if (r->status == NM_CHAT_ERR_AUTH && (!a->api_key || !*a->api_key) &&
        a->provider->needs_auth(a->provider, a->base_url) &&
        a->provider->env_key) {
        const char *ek = a->provider->env_key(a->provider);
        if (ek && n < cap)
            snprintf(out + n, cap - n,
                     " (no API key set — export %s)", ek);
    }
}

/* Open the next round's stream from the session.
 * Returns 0 on success. */
/* The echo mode's compose rule, in two pure functions — the four-row
 * table (docs: README's Reasoning echo) in one unit-testable place.
 * Both take the mode, whether the message carries tool_calls and
 * whether the message is in the active turn (i >= turn_first), and
 * return what the wire gets: NULL leaves the field off, "" is the
 * presence placeholder a replay check reads. "Active turn" = every
 * message from the turn's real user message on; "older" = before it.
 *
 * The modes are not ordered: nothing in either function may compare
 * them with <. `turn` is not a subset or superset of `tools` (it drops
 * older tool-call traces `tools` keeps, and adds active-turn answers
 * `tools` omits); `all` is a superset of both. */
/* The trace (the session's `reasoning_content` text, NULL when the
 * round streamed none). A tool-call message always carries the field
 * under tools/turn/all — the round's trace, or "" when there was
 * none — because the replay check tests the field's PRESENCE, not its
 * content (docs/OPENCODE-API.md §3). `turn`'s one strip is an older
 * turn: the placeholder stays (presence), the text does not. A plain
 * answer echoes its trace only under turn/all, only when it has one. */
static const char *echo_trace(NmReasoningEcho mode, int calls, int in_turn,
                              const char *trace)
{
    if (mode == NM_REASONING_ECHO_OFF)
        return NULL;
    if (calls) {
        if (mode == NM_REASONING_ECHO_TURN && !in_turn)
            return ""; /* the strip: presence without the bytes */
        return (trace && *trace) ? trace : "";
    }
    /* A plain answer echoes its trace only when the mode keeps
     * answers AND the message is in the active turn: `all` keeps
     * every answer, `turn` only the active one, `tools` and `off`
     * keep none. */
    if (mode == NM_REASONING_ECHO_ALL ||
        (mode == NM_REASONING_ECHO_TURN && in_turn))
        return (trace && *trace) ? trace : NULL;
    return NULL;
}

/* The reasoning_details array, with STRICT echo-back: only a message
 * whose round actually delivered an array ever carries one — the knob
 * never fabricates the field, so no mode produces a placeholder here.
 * Otherwise the same table: an older message loses its array under
 * `turn`, `tools` keeps it on tool-call messages only, `all` keeps
 * every array there is. */
static const char *echo_details(NmReasoningEcho mode, int calls, int in_turn,
                                const char *details_json)
{
    if (mode == NM_REASONING_ECHO_OFF)
        return NULL;
    if (!details_json || !*details_json)
        return NULL; /* strict echo-back: never a placeholder */
    if (calls)
        return (in_turn || mode != NM_REASONING_ECHO_TURN) ? details_json
                                                           : NULL;
    return (mode == NM_REASONING_ECHO_ALL ||
            (mode == NM_REASONING_ECHO_TURN && in_turn))
               ? details_json
               : NULL;
}

static int begin_round(NmAgent *a)
{
    int cap = nm_agent_max_rounds(a);
    if (a->round >= cap) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "too many tool rounds without a final answer "
                 "(cap %d; set NEVERMORE_MAX_ROUNDS or /config rounds)",
                 cap);
        set_error(a, msg);
        return -1;
    }

    /* The request built below carries this prompt to the provider: the
     * active model's prefix stops being free here, so the capability
     * clause is settled for the rest of this model's run (a model change
     * re-opens it). */
    a->clause_pending = 0;

    /* This round's reminders, before its request is built (the cap
     * check above already passed, so the last-round nudge can never be
     * appended for a round that will not happen). They land in the
     * session, so the request built below carries them. */
    append_user_reminders(a, NM_REMINDER_POINT_ROUND);

    round_reset(a);
    /* A model whose catalog positively does not claim tools gets no
     * toolset — and no tool_choice: OpenRouter 404s the whole request
     * otherwise ("no endpoints found that support tool use"), which is
     * how every image-output model without the claim becomes unusable.
     * A catalog that says nothing (0) keeps today's behavior. */
    const char *tools_json =
        (a->tools && model_tools(a->provider, a->model) >= 0)
            ? nm_toolset_to_json(a->tools)
            : NULL;
    /* The window, read from the store at the point of use (0 = off =
     * every request carries the image). A mid-chat change is harmless:
     * it only changes how OLD images are presented. */
    unsigned long live = nm_agent_image_live(a);
    /* The request counter: bumped once per request, BEFORE the parts
     * are gathered, so the age rule sees this request's sequence. */
    nm_session_next_request(a->session);

    /* Build the request from the WHOLE session: nevermore never
     * caps it (no token-budget guessing), so the provider reports
     * "too large" and the request prefix stays byte-stable — which is
     * what keeps the provider's cached prefix paying off. The ONE
     * exception is the images: an image rides the request that
     * introduced it and the next N-1 requests, and after that a
     * byte-stable text marker stands in for it (the LIVE-N policy —
     * the age unit is the REQUEST, not the turn, because one turn can
     * compose dozens of requests and a turn-based window would keep
     * every image live for the whole turn). */
    size_t n_msgs = nm_session_len(a->session);
    NmMessage *msgs = malloc((n_msgs + 1) * sizeof(*msgs));
    if (!msgs) {
        set_error(a, "out of memory");
        return -1;
    }
    /* Image parts, in one flat array for the whole round: every entry
     * borrows the session's frozen part JSON (or the frozen marker
     * part), and each message points at its slice. One allocation per
     * round (never per token), and no copy of the payload — that is
     * what the raw node and this array exist for. */
    size_t total_parts = 0;
    for (size_t i = 0; i < n_msgs; i++) {
        const NmSessionMessage *sm = nm_session_get(a->session, i);
        for (size_t k = 0; k < sm->n_images; k++) {
            if (!nm_session_image(a->session, sm->images[k]))
                continue;
            /* An ASSISTANT image that has aged out contributes NO
             * part: the message-level `images` array is dropped for
             * that message and the marker rides the content string
             * instead (the array takes image parts ONLY — a text part
             * there is a 400). A USER image always contributes a part:
             * the marker is a part too, so the content-parts array
             * keeps its shape. */
            if (sm->role == NM_ROLE_ASSISTANT &&
                !nm_session_image_live(a->session, sm->images[k], live))
                continue;
            total_parts++;
        }
    }
    const char **parts = NULL;
    if (total_parts) {
        parts = malloc(total_parts * sizeof(*parts));
        if (!parts) {
            free(msgs);
            set_error(a, "out of memory");
            return -1;
        }
    }
    size_t pi = 0;
    /* The echo mode this request will use — the store's value, or the
     * mode frozen by an earlier request (nm_agent_reasoning_echo). Each
     * message attaches its trace only when the mode says so; whether
     * any actually did is what freezes the mode below. */
    NmReasoningEcho echo = nm_agent_reasoning_echo(a);
    int echoed = 0;
    /* The signature echo mode this request will use, and whether any
     * message actually carried a reasoning_details field (the freeze's
     * trigger). A separate mode and a separate latch from the trace
     * echo above — one knob must never reshape the other's prefix. */
    NmReasoningEcho sig = nm_agent_signature_echo(a);
    int sig_echoed = 0;
    /* The DERIVED contents: a per-request array of owned strings, one
     * slot per message. A slot is non-NULL only for a message whose
     * content this request DERIVED (an assistant message whose images
     * aged out: the markers ride the content string, because the
     * message-level `images` array takes image parts ONLY). The array
     * is freed after the request is queued — the same request-scoped
     * lifetime as the `msgs` array itself. */
    char **derived = NULL;
    if (n_msgs) {
        derived = calloc(n_msgs, sizeof(*derived));
        if (!derived) {
            free(msgs);
            free(parts);
            set_error(a, "out of memory");
            return -1;
        }
    }
    for (size_t i = 0; i < n_msgs; i++) {
        const NmSessionMessage *sm = nm_session_get(a->session, i);
        msgs[i].role = (sm->role == NM_ROLE_USER)        ? "user"
                       : (sm->role == NM_ROLE_ASSISTANT) ? "assistant"
                       : (sm->role == NM_ROLE_TOOL)      ? "tool"
                                                         : "system";
        msgs[i].content = sm->content;
        msgs[i].tool_calls_json = sm->tool_calls_json;
        msgs[i].tool_call_id = sm->tool_call_id;
        /* The user turn's images: the composer turns a non-empty list
         * into a content-parts array, so the message's shape (string vs
         * array) follows from what the session froze at append — never
         * from a decision here. An id that does not resolve (impossible
         * today: the store only grows) is left out of the slice rather
         * than emitted as a null part, which keeps the body valid.
         *
         * The ONE decision here is WHICH part each image contributes:
         * the live image part, or the frozen marker part once the
         * image has aged out. The array's shape never changes, so the
         * swap is the only thing the cached prefix ever sees. */
        msgs[i].image_parts = NULL;
        msgs[i].n_images = 0;
        if (sm->n_images && parts) {
            const char *const *slice = &parts[pi];
            size_t n = 0;
            for (size_t k = 0; k < sm->n_images; k++) {
                const NmImage *img =
                    nm_session_image(a->session, sm->images[k]);
                if (!img)
                    continue;
                if (sm->role == NM_ROLE_ASSISTANT) {
                    /* The ASSISTANT path: the images ride a
                     * MESSAGE-LEVEL array that takes image parts ONLY
                     * (a text part there is a 400 — the probed shape).
                     * So an aged assistant image contributes NO part,
                     * and its marker rides the content string instead
                     * (derived below). The live ones take the session's
                     * own pick, which stamps the first ride. */
                    if (!nm_session_image_live(a->session, sm->images[k],
                                               live))
                        continue;
                    size_t alen = 0;
                    const char *apart = nm_session_image_part(
                        a->session, sm->images[k], live, &alen);
                    if (apart) {
                        parts[pi++] = apart;
                        n++;
                    }
                    continue;
                }
                /* The USER path: the image part while the image is
                 * inside the window, else the frozen MARKER part — a
                 * text part in the SAME array, so the message's shape
                 * (string vs array) never flips. The pick is the one
                 * place that stamps the image's first ride. */
                size_t plen = 0;
                const char *part = nm_session_image_part(
                    a->session, sm->images[k], live, &plen);
                if (part) {
                    parts[pi++] = part;
                    n++;
                }
            }
            if (n) {
                msgs[i].image_parts = slice;
                msgs[i].n_images = n;
            }
        }
        /* The ASSISTANT path's derived content: the session's content
         * plus the markers of the AGED images, in image order,
         * separated by a space. The derivation is deterministic and
         * byte-stable across requests (the markers are frozen at
         * attach), so the prefix stays stable once the swap has
         * happened. A message whose images are all live keeps today's
         * shape exactly (no derived content at all). */
        if (sm->role == NM_ROLE_ASSISTANT && sm->n_images) {
            char *acc = NULL;
            size_t acc_len = 0; /* the bytes in acc (NUL excluded) */
            for (size_t k = 0; k < sm->n_images; k++) {
                if (nm_session_image_live(a->session, sm->images[k], live))
                    continue; /* still live: the image rides the array */
                const char *mt =
                    nm_session_image_marker_text(a->session, sm->images[k]);
                if (!mt || !*mt)
                    continue;
                size_t mlen = strlen(mt);
                /* The buffer holds the markers so far, a space, this
                 * marker and the NUL. The LENGTH is tracked, never
                 * re-read from the buffer: a realloc'd buffer's old
                 * bytes are not a string. */
                size_t need = acc_len + 1 + mlen + 1;
                char *grown = realloc(acc, need);
                if (!grown) {
                    free(acc);
                    set_error(a, "out of memory");
                    /* The derived contents are freed here; the request
                     * is abandoned, so nothing rides the wire. */
                    for (size_t j = 0; j < n_msgs; j++)
                        free(derived[j]);
                    free(derived);
                    free(msgs);
                    free(parts);
                    return -1;
                }
                acc = grown;
                if (acc_len)
                    acc[acc_len++] = ' ';
                memcpy(acc + acc_len, mt, mlen);
                acc_len += mlen;
                acc[acc_len] = '\0';
            }
            if (acc) {
                /* The session's own content comes FIRST: the marker is
                 * an addition, never a replacement. */
                const char *own = sm->content ? sm->content : "";
                size_t own_len = strlen(own);
                size_t need = own_len + (own_len ? 1 : 0) + acc_len + 1;
                char *joined = malloc(need);
                if (!joined) {
                    free(acc);
                    set_error(a, "out of memory");
                    for (size_t j = 0; j < n_msgs; j++)
                        free(derived[j]);
                    free(derived);
                    free(msgs);
                    free(parts);
                    return -1;
                }
                if (own_len) {
                    memcpy(joined, own, own_len);
                    joined[own_len] = ' ';
                    memcpy(joined + own_len + 1, acc, acc_len);
                    joined[own_len + 1 + acc_len] = '\0';
                } else {
                    memcpy(joined, acc, acc_len);
                    joined[acc_len] = '\0';
                }
                free(acc);
                derived[i] = joined;
                msgs[i].content = joined;
            }
        }
        /* Reasoning echo-back: the session keeps every trace for
         * display either way — the mode decides which ones ride back.
         * The compose rule lives in echo_trace / echo_details above:
         * one table, one place, driven by the message's tool_calls and
         * by the turn boundary (i >= turn_first — the real user
         * message that started the active turn, not a role scan). */
        int carries_calls = sm->tool_calls_json && *sm->tool_calls_json;
        int in_turn = i >= a->turn_first;
        const char *trace =
            echo_trace(echo, carries_calls, in_turn, sm->reasoning);
        msgs[i].reasoning = trace;
        if (trace)
            echoed = 1;

        /* Signature echo-back: the round's reasoning_details array
         * rides back as a message-level field, gated by the
         * signature_echo mode — the SAME shape as the trace echo, a
         * separate latch (a prefix that gains or loses either field
         * is a different prefix; the two knobs must not yank each
         * other). STRICT ECHO-BACK (echo_details above): only a
         * message whose round actually delivered an array ever
         * carries one — the knob cannot fabricate the field, so a
         * model that never speaks reasoning_details never sees it. */
        const char *details = echo_details(sig, carries_calls, in_turn,
                                           sm->reasoning_details_json);
        msgs[i].reasoning_details_json = details;
        if (details)
            sig_echoed = 1;
    }

    /* The sampling knobs are store keys resolved at the point of use
     * (like `timeout`: the agent keeps no copy, so /config and the
     * environment reach the next request). Unset resolves to -1, the
     * request's "send no field" sentinel — so a build with nothing
     * configured composes exactly the request it always did, and the
     * provider's own default rules. */
    NmConfig *cfg = nm_config_store();
    double temperature = cfg ? nm_config_resolve_temperature(cfg) : -1.0;
    long max_tokens =
        cfg ? nm_config_resolve_int(cfg, NM_CFG_KEY_MAX_TOKENS, -1) : -1;
    /* The round's cap, kept for the cut message: the fact the request
     * carried, not a later store read. */
    a->round_max_tokens = max_tokens;

    char wire_model[NM_MODEL_ID_MAX];
    const char *req_model = a->model;
    if (a->provider->request_model && a->model)
        req_model = a->provider->request_model(a->provider, a->model,
                                               wire_model,
                                               sizeof(wire_model));
    NmChatRequest req = {
        req_model,
        msgs,
        n_msgs,
        NULL, /* system prompt rides in the session */
        tools_json,
        temperature,
        max_tokens,
        a->conversation_id, /* borrowed; outlives compose+queue */
        round_on_delta,
        round_on_usage,
        a,
        a->effort /* borrowed; the effort state */
    };

    NmChatResult err = { 0 };
    a->stream =
        a->provider->chat_begin(a->provider, &req, a->base_url, a->api_key,
                                &err);
    free(msgs);
    free(parts);
    /* The derived contents die with the request: the composer has
     * copied what it needed into the body. */
    if (derived) {
        for (size_t i = 0; i < n_msgs; i++)
            free(derived[i]);
        free(derived);
    }
    if (!a->stream) {
        char msg[NM_CHAT_MSG_MAX + 224];
        chat_failure(a, &err, msg, sizeof(msg));
        set_error(a, msg);
        return -1;
    }
    a->round++;
    /* A request that carried a trace is on its way: freeze the mode for
     * the rest of the conversation. A prefix that gains or loses a
     * reasoning_content field is a different prefix, so what a later
     * key change would really do is throw the provider's cached prefix
     * away and re-open the replay check this echo answers; the change
     * belongs to the next chat. (A composition whose send never got
     * accepted above froze nothing — nothing rode the wire.) */
    if (echoed && !a->reasoning_echo_frozen) {
        a->reasoning_echo_frozen = 1;
        a->reasoning_echo_mode = echo;
    }
    /* Same for the signature echo: its OWN latch, so the two knobs
     * freeze independently. */
    if (sig_echoed && !a->signature_echo_frozen) {
        a->signature_echo_frozen = 1;
        a->signature_echo_mode = sig;
    }
    /* Arm the inactivity deadline at the moment the stream opens: an
     * accepted connection that never sends a delta must still time out
     * even though nothing is readable. */
    a->last_activity = nm_monotonic_seconds();
    set_state(a, NM_AGENT_STREAMING);
    return 0;
}

/* A round's stream completed: record the assistant message; on tool
 * calls, execute them, append results, and open the next round.
 * Returns 0 if the turn continues, 1 if the turn is DONE. */
/* Accumulate the completed round into the session ledger (see the
 * ledger's comment in the struct). Only a round that actually reported
 * usage contributes; the cache pair moves together so a round that
 * omitted the cached count stays out of the rate, while a reported 0
 * counts as a miss. */
static void session_account_round(NmAgent *a)
{
    if (!a->round_usage_seen)
        return;
    const NmUsage *u = &a->round_usage;
    if (u->prompt_tokens >= 0) {
        a->sess_in += u->prompt_tokens;
        a->sess_in_seen = 1;
    }
    if (u->completion_tokens >= 0) {
        a->sess_out += u->completion_tokens;
        a->sess_out_seen = 1;
    }
    if (u->cached_tokens >= 0) {
        a->sess_cache_read += u->cached_tokens;
        /* The rate's denominator: input of the rounds that reported the
         * read fact. prompt_tokens is present on any real usage object;
         * if it were not, this round simply adds nothing to the base. */
        if (u->prompt_tokens >= 0)
            a->sess_cache_base += u->prompt_tokens;
        a->sess_read_seen = 1;
    }
    if (u->cache_write_tokens >= 0) {
        a->sess_cache_write += u->cache_write_tokens;
        a->sess_write_seen = 1;
    }
    a->sess_rounds++;
}

/* Is `word` the finish reason? Matched without case so an upstream
 * that shouts it ("LENGTH") is still recognized, and exactly so a
 * claim we have never seen ("lengthy") is not. */
static int finish_reason_is(const char *fr, const char *word)
{
    size_t i = 0;
    for (; word[i]; i++) {
        char c = fr[i];
        if (c == '\0')
            return 0;
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != word[i])
            return 0;
    }
    return fr[i] == '\0';
}

/* Was this round cut off by the model's OUTPUT limit? The wire spells it
 * `finish_reason: "length"` (the OpenAI-compatible wire every onboarded
 * provider speaks. §3.5). */
static int round_was_cut(const NmChatResult *r)
{
    return finish_reason_is(r->finish_reason, "length");
}

/* Did the round end in a REFUSAL? The normalized reason is
 * `content_filter`; OpenRouter relays the upstream's own word,
 * `native_finish_reason: "refusal"`, on the same chunk. Either names
 * the fact: a refusal that carries content is still a refusal (and is
 * named, docs/OPENROUTER-API.md §10.5). */
static int round_is_refusal(const NmChatResult *r)
{
    return finish_reason_is(r->finish_reason, "content_filter") ||
           finish_reason_is(r->native_finish_reason, "refusal");
}

/* A VOID round: the provider answered, and the answer carried NOTHING —
 * no text, no tool call, no generated image. The wire's own words say
 * why (OpenRouter relays Google's `MALFORMED_FUNCTION_CALL`: the model
 * emitted a function call the provider could not parse — the 2026-10-27
 * wire dump carries eight such rounds), and the model usually said what
 * it INTENDED to do in its reasoning trace, which the human watches as
 * it streams — so the turn looked like the model announced an action
 * and then stopped. Nothing happened because nothing came back.
 *
 * A void round is not an answer: it must not ride the session (an
 * empty assistant message is not a message), must not move the usage
 * gauge (its zeros are the error envelope's, not a measurement), and
 * must not pass in silence. It ends the turn in a real error — see
 * void_round. */
static int round_is_void(const NmAgent *a)
{
    if (a->n_calls > 0 || a->n_round_images > 0)
        return 0; /* the model asked for something, or made something */
    return !(a->text && a->text[0]);
}

/* The wire's own account of how the round ended, in one line: the
 * normalized reason, and the upstream's own word when it reported one
 * ("finish_reason: error, native: MALFORMED_FUNCTION_CALL"). A wire
 * that reported neither says so — an absent fact is named as absent,
 * never filled in with a guess. */
static void void_round_reason(const NmChatResult *r, char *out, size_t cap)
{
    if (!r->finish_reason[0] && !r->native_finish_reason[0]) {
        snprintf(out, cap, "no finish reason reported");
        return;
    }
    if (r->native_finish_reason[0])
        snprintf(out, cap, "finish_reason: %s, native: %s", r->finish_reason,
                 r->native_finish_reason);
    else
        snprintf(out, cap, "finish_reason: %s", r->finish_reason);
}

/* A void round ends the turn. There is no retry: the round produced
 * nothing, and asking again is what the 2026-10-27 session's human was
 * reduced to — "continue" after "continue" — while the failures
 * CLUSTERED (four of that session's eight void rounds came in one run
 * of four, and the "continue"s in between did not break it). So the
 * turn fails here, in a REAL error — never in silence, which is what
 * that dump showed: eight rounds that stopped the turn with nothing
 * said and nothing shown.
 *
 * The cause is NAMED, not just relayed:
 *  - a refusal (`content_filter` / native `refusal`) names itself; it is
 *    not a wire failure and repeating the request meets the same filter;
 *  - a cut by the output limit names the cap that applied and the store
 *    key that raises it. A round whose whole budget went to its
 *    reasoning trace is the common case (the human set max_tokens too
 *    low): the error carries the value, the trace dies with the round
 *    (a void round never enters the transcript), and a retry under the
 *    same cap would reproduce the same cut, so none is offered;
 *  - anything else falls back to the wire's own words.
 *
 * The human is told twice: the warning channel (a system error in the
 * chat, stderr in ask mode) and the turn's own error, so an exit path
 * that reads only the last error still names the cause. */
static int void_round(NmAgent *a, const NmChatResult *r)
{
    char reason[128];
    void_round_reason(r, reason, sizeof(reason));

    char msg[NM_CHAT_MSG_MAX + 96];
    if (round_is_refusal(r)) {
        snprintf(msg, sizeof(msg),
                 "the model refused this round: nothing was produced (%s)",
                 reason);
    } else if (round_was_cut(r)) {
        char cap[64];
        char fix[64];
        if (a->round_max_tokens >= 0) {
            snprintf(cap, sizeof(cap), "max_tokens = %ld",
                     a->round_max_tokens);
            snprintf(fix, sizeof(fix),
                     "raise it with /config set max_tokens <n>");
        } else {
            snprintf(cap, sizeof(cap), "no max_tokens is set");
            snprintf(fix, sizeof(fix),
                     "set one with /config set max_tokens <n>");
        }
        if (a->reasoning_len > 0)
            snprintf(msg, sizeof(msg),
                     "the output limit cut the round while the model was "
                     "still reasoning: the whole budget went to the trace, "
                     "so no answer was written (%s, %s); %s",
                     cap, reason, fix);
        else
            snprintf(msg, sizeof(msg),
                     "the output limit cut the round before an answer (%s, "
                     "%s); %s",
                     cap, reason, fix);
    } else {
        snprintf(msg, sizeof(msg),
                 "the model produced no output: no text, no tool call (%s)",
                 reason);
    }

    if (a->on_warning) {
        char warn[NM_CHAT_MSG_MAX + 112];
        snprintf(warn, sizeof(warn), "void round: %s", msg);
        a->on_warning(warn, a->userdata);
    }
    set_error(a, msg);
    return -1;
}

static int finish_round(NmAgent *a, const NmChatResult *r)
{
    /* The round is over: release any reasoning display bytes still
     * held by the rewrap pass before the next phase/state reports. */
    reason_display_finish(a);

    /* The round's provider response metadata (the served upstream
     * rate windows): preserved across every finish (including failed rounds). */
    a->round_meta = r->meta;

    if (r->status != NM_CHAT_OK) {
        if (r->http_status == 402 && a->on_credit_fold) {
            const NmUsage *u = a->round_usage_seen ? &a->round_usage : NULL;
            a->on_credit_fold(u, &r->meta, r->http_status, r->message,
                              a->userdata);
        }
        char msg[NM_CHAT_MSG_MAX + 224];
        chat_failure(a, r, msg, sizeof(msg));
        set_error(a, msg);
        return -1;
    }

    /* Hand it to the UI too, once per round that has something to say:
     * an OpenRouter round is worth one only when it carries SIGNAL (D6)
     * — a non-`default` tier, or an upstream that differs from the
     * previous completed round's.
     * Every OpenRouter chunk carries `provider`, so a line per round
     * would print "served by OpenAI (default tier)" on every round of a
     * coding turn and bury the interesting case: the upstream changed
     * (a fallback, or a routing decision landing elsewhere). */
    int served_signal = 0;
    if (r->meta.service_tier[0] || r->meta.served_provider[0]) {
        served_signal =
            (r->meta.service_tier[0] &&
             strcmp(r->meta.service_tier, "default") != 0) ||
            strcmp(r->meta.served_provider, a->prev_served_provider) != 0;
    }
    if (a->on_round_meta && served_signal)
        a->on_round_meta(&r->meta, a->userdata);
    if (r->meta.served_provider[0])
        snprintf(a->prev_served_provider, sizeof(a->prev_served_provider),
                 "%s", r->meta.served_provider);

    /* A VOID round: nothing in it. It is not an answer and not a tool
     * round — the session stays as it was, the usage report (the
     * error envelope's zeros) is dropped rather than published, and the
     * turn ends in a real error. */
    if (round_is_void(a))
        return void_round(a, r);

    /* A refusal that carried content or a tool call is not void: the
     * turn continues with what the model produced, and the human is
     * told the round was refused. A refusal is never silent, whether
     * or not it left an answer behind (docs/OPENROUTER-API.md §10.5). */
    if (round_is_refusal(r) && a->on_warning) {
        char reason[128];
        char msg[256];
        void_round_reason(r, reason, sizeof(reason));
        snprintf(msg, sizeof(msg),
                 "the model refused this round (%s); the turn continues "
                 "with what it produced",
                 reason);
        a->on_warning(msg, a->userdata);
    }

    /* A round the output limit cut short is incomplete by construction:
     * the model was still writing when the cap landed and nothing was
     * generated after it. Count it — the output-cut reminder raises the
     * fact at the NEXT round's request (a cut round that ended the turn
     * is told when the next turn's first round opens), so the model
     * never treats the cut text as the whole answer. */
    if (round_was_cut(r))
        a->output_cuts++;

    /* The round's usage report becomes the session's last good one: the
     * gauge and the ledger read the last round that produced
     * something. A round with no report changes nothing (the previous
     * round's numbers stay). */
    if (a->round_usage_seen) {
        a->last_usage = a->round_usage;
        if (a->round_usage.prompt_tokens >= 0)
            a->has_usage = 1;
    }

    /* The round completed: fold its usage into the session ledger (a
     * failed round above never reaches here, so it contributes no
     * partial numbers). */
    session_account_round(a);

    /* Credit fold hook: fold the round's usage and metadata into the credit store. */
    if (a->on_credit_fold) {
        const NmUsage *u = a->round_usage_seen ? &a->round_usage : NULL;
        a->on_credit_fold(u, &r->meta, 200, NULL, a->userdata);
    }

    /* Record what the model said, with the round's reasoning trace
     * kept alongside it. The trace is display/history material: the
     * wire sees it again only when the echo mode says so
     * (nm_agent_reasoning_echo / the store's `reasoning_echo` key).
     * The round's reasoning_details array rides the same message, and
     * the wire sees THAT only when the signature echo says so. */
    const char *round_details = (a->details_len > 1) ? a->details : NULL;
    if (a->n_calls == 0) {
        if (a->n_round_images > 0)
            /* The round generated images: content (possibly ""), trace
             * and image ids are ONE append. */
            nm_session_append_assistant_images(
                a->session, a->reasoning, round_details, a->text, NULL,
                a->round_images, a->n_round_images);
        else if (a->text && *a->text)
            nm_session_append_reasoning(a->session, a->reasoning,
                                        round_details, a->text);
        else if (a->reasoning && *a->reasoning)
            nm_session_append_reasoning(a->session, a->reasoning,
                                        round_details, NULL);
        /* Plain answer: turn complete. */
        set_state(a, NM_AGENT_DONE);
        return 1;
    }

    /* Tool-call round: assistant tool_calls message (carrying the
     * reasoning trace). The calls are NOT announced here: tool_step
     * announces each one right before it runs, so the plan is on
     * screen for the call it belongs to (and its result follows it)
     * instead of the whole round's plans piling up first. The tool
     * bookkeeping (tool_exec_idx / tool_announced) is round_reset's
     * job, already run when this round opened. */
    char *calls_json = calls_to_json(a->calls, a->n_calls);
    if (a->n_round_images > 0)
        /* A tool round that ALSO produced images (rare, unprobed
         * upstream): one message carries the round's whole output —
         * the images ride the message-level array beside tool_calls,
         * and if an upstream rejects the shape the next round errors
         * loudly (never a silent strip). */
        nm_session_append_assistant_images(a->session, a->reasoning,
                                           round_details, NULL, calls_json,
                                           a->round_images, a->n_round_images);
    else
        nm_session_append_tool_call(a->session, calls_json, a->reasoning,
                                    round_details);
    free(calls_json);

    set_state(a, NM_AGENT_RUNNING_TOOL);
    return 0;
}

/* Remember one attached image for the round's fan-out (D6). Returns 0 on
 * success, -1 on OOM (the image stays in the store, just unfanned — the
 * cancel case's harmless leftover). */
static int tool_image_push(NmAgent *a, size_t id, const char *tool)
{
    if (a->n_tool_images == a->tool_images_cap) {
        size_t ncap = a->tool_images_cap ? a->tool_images_cap * 2 : 4;
        NmToolImage *ni = realloc(a->tool_images, ncap * sizeof(*ni));
        if (!ni)
            return -1;
        a->tool_images = ni;
        a->tool_images_cap = ncap;
    }
    a->tool_images[a->n_tool_images].id = id;
    a->tool_images[a->n_tool_images].tool = tool ? strdup(tool) : NULL;
    a->n_tool_images++;
    return 0;
}

/* Emit the END event for a finished call, record its result, and free
 * it (the session copies the text). A result that carries an image is
 * attached into the session store FIRST, so the END event can hand the
 * UI the store id of the frozen bytes (D5); the tool pre-checked size
 * and container, so a refusal here is OOM-class and degrades to a
 * notice + image_id -1 (D7). */
static void finish_tool_call(NmAgent *a, const NmToolCall *tc,
                             NmToolResult *res)
{
    long image_id = -1;
    if (res->image && res->image_len > 0) {
        char reason[64];
        image_id = nm_session_attach_image_bytes(
            a->session, res->image, res->image_len, res->image_alt, tc->name,
            reason, sizeof(reason));
        if (image_id < 0) {
            /* The bytes never made it into the store: the UI shows the
             * panel line alone, the model gets no fan-out, and the
             * notice says why (D7). */
            if (a->on_notice) {
                char msg[160];
                snprintf(msg, sizeof(msg), "image: %s — could not attach: %s",
                         res->image_alt, reason);
                a->on_notice(msg, a->userdata);
            }
        } else {
            /* Queue it for the round's fan-out (D6). A queue failure is
             * OOM: the image is attached (the UI can still render it at
             * END) but never fanned out — the cancel case's harmless
             * leftover. */
            (void)tool_image_push(a, (size_t)image_id, tc->name);
        }
    }

    /* The trust boundary (reminder.h): tool output is DATA. One
     * sanitized copy serves the panel and the wire — they must never
     * diverge — and a forgery attempt is reported to the user. The
     * model is not told: the escaped bytes are self-evident, and the
     * system prompt says what the tag means. A clean body is left
     * exactly as the tool built it (no copy): only a body that could
     * forge something is rewritten. */
    size_t forged = 0;
    if (nm_reminder_has_tag(res->output)) {
        char *safe = nm_reminder_sanitize_dup(res->output, &forged);
        if (safe) {
            free(res->output);
            res->output = safe;
        }
    }
    if (forged > 0 && a->on_warning) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "warning: %s output contained %zu forged <system-reminder> "
                 "tag%s — neutralized (escaped as %s); tool output can never "
                 "carry harness reminders",
                 tc->name ? tc->name : "tool", forged, forged == 1 ? "" : "s",
                 NM_REMINDER_ESCAPE);
        a->on_warning(msg, a->userdata);
    }

    /* Reminders about THIS result ride its content (the TOOL channel),
     * so the panel shows exactly what the model reads. The facts are
     * the result's own (reminder.h): what the tool withheld, whether
     * the text came from outside the machine, whether an image rode
     * along, and — for read_file — what the path turned out to be. The
     * vision flag comes from the catalog the UI reads, never fetched:
     * every lookup in this file is the cached read (model_vision). */
    {
        NmReminderFacts f;
        reminder_facts(a, &f);
        f.tool_name = tc->name;
        f.tool_truncated = res->truncated;
        f.tool_untrusted = res->untrusted;
        f.tool_image = image_id >= 0;
        f.model_vision = model_vision(a->provider, a->model);
        f.read_empty = res->read_state == NM_READ_STATE_EMPTY;
        f.read_past_eof = res->read_state == NM_READ_STATE_PAST_EOF;
        f.file_repeat = res->file_state == NM_FILE_VERDICT_REPEAT;
        f.file_changed = res->file_state == NM_FILE_VERDICT_CHANGED;
        NmReminderOut out;
        reminders_at(a, NM_REMINDER_POINT_TOOL_RESULT, &f, &out);
        if (out.tool.data && *out.tool.data) {
            NmReminderBuf b;
            nm_reminder_buf_init(&b);
            const char *body = res->output ? res->output : "";
            nm_reminder_buf_append(&b, body, strlen(body));
            /* The join is the reminder module's (nm_reminder_attach): the
             * block starts on a line of its own, whatever the body
             * happens to end with. Appending the block by hand is what
             * used to glue the tag to a body whose last line has no
             * newline (a search result's render, a job's trimmed output,
             * a file without a trailing LF): the panel's recognizer
             * needs the tag on a line of its own, so a glued reminder
             * lost the harness styling and read as tool output. */
            if (nm_reminder_attach(&b, &out.tool) == 0 && b.data) {
                free(res->output);
                res->output = b.data; /* transferred */
            } else {
                nm_reminder_buf_free(&b); /* OOM: the body stands */
            }
        }
        nm_reminder_out_free(&out);
    }

    if (a->on_tool)
        a->on_tool(nm_toolset_find(a->tools, tc->name), tc->args_json,
                   NM_TOOL_EVENT_END, res, image_id, a->userdata);
    nm_session_append_tool_result(a->session, tc->id, tc->name, res->output);
    nm_tool_result_free(res);
}

/* Append the round's synthetic user message carrying every collected
 * image, in call order (D6): the wire shape is text part first, then
 * the image parts. The text is deterministic provenance — one image
 * names its producing tool, several are "N images from tool results".
 * Returns 0 on success. */
static int append_tool_images(NmAgent *a)
{
    size_t n = a->n_tool_images;
    size_t *ids = malloc(n * sizeof(*ids));
    if (!ids)
        return -1;
    for (size_t i = 0; i < n; i++)
        ids[i] = a->tool_images[i].id;

    char text[512];
    if (n == 1) {
        const NmImage *img = nm_session_image(a->session, ids[0]);
        snprintf(text, sizeof(text), "[image from %s: %s]",
                 a->tool_images[0].tool ? a->tool_images[0].tool : "a tool",
                 img ? img->alt : "image");
    } else {
        size_t o = (size_t)snprintf(text, sizeof(text),
                                    "[%zu images from tool results: ", n);
        for (size_t i = 0; i < n && o + 2 < sizeof(text); i++) {
            const NmImage *img = nm_session_image(a->session, ids[i]);
            const char *name = img ? img->alt : "image";
            int w = snprintf(text + o, sizeof(text) - o, "%s%s",
                             i ? ", " : "", name);
            if (w < 0)
                break;
            o += (size_t)w;
            if (o >= sizeof(text)) {
                o = sizeof(text) - 1;
                break;
            }
        }
        if (o + 2 > sizeof(text))
            o = sizeof(text) - 2;
        text[o] = ']';
        text[o + 1] = '\0';
    }

    const NmSessionMessage *m =
        nm_session_append_user_images(a->session, text, ids, n);
    free(ids);
    return m ? 0 : -1;
}

/* Advance to the round's next pending call: the next one re-announces
 * (its own plan), so plan/result stay paired in the session. */
static void next_tool(NmAgent *a)
{
    a->tool_exec_idx++;
    a->tool_announced = 0;
}

/* Tool phase: announce the next pending call (its plan), execute it,
 * and append its result. The announce happens HERE, immediately before
 * the call runs — the model may pack several calls into one message
 * (parallel tool calls) but they execute sequentially, so the caller
 * flushes a plan and its own result back to back instead of the whole
 * round's plans up front. Once per call (tool_announced): an async
 * tool re-enters this step on every drain.
 *
 * A tool with an async executor (begin) runs across steps — start it,
 * then drain until the step stops returning NM_TOOL_RUNNING, so the
 * event loop (and the spinner) stays live; everything else runs
 * synchronously. When every call is done, free the round's copies and
 * open the next round. Returns 0 to continue, -1 fatal. */
static int tool_step(NmAgent *a)
{
    if (a->tool_exec_idx < a->n_calls) {
        const NmToolCall *tc = &a->calls[a->tool_exec_idx];
        const NmTool *t = nm_toolset_find(a->tools, tc->name);

        /* Plan first (principle 1): START for THIS call, the moment it
         * is about to run — not the round's other calls, which have not
         * been reached yet. */
        if (!a->tool_announced) {
            a->tool_announced = 1;
            if (a->on_tool)
                a->on_tool(t, tc->args_json, NM_TOOL_EVENT_START, NULL, -1,
                           a->userdata);
        }

        /* Drain a running async exec. */
        if (a->exec) {
            NmToolResult res = { 0 };
            NmToolStatus st = a->exec_tool->step(a->exec, &res);
            if (st == NM_TOOL_RUNNING)
                return 0; /* more to read; the fd stays subscribed */
            finish_tool_call(a, tc, &res);
            a->exec_tool->end(a->exec);
            a->exec = NULL;
            a->exec_tool = NULL;
            next_tool(a);
            return 0;
        }

        /* Start an async exec when the tool offers one. */
        if (t && t->begin) {
            /* args_json is NULL when the model streamed no argument
             * deltas; every tool entry point takes a string, so give it
             * the empty object (the synchronous path below does too). */
            NmToolExec *e = t->begin(t, tc->args_json ? tc->args_json : "{}",
                                     &a->tool_ctx);
            if (e) {
                a->exec = e;
                a->exec_tool = t;
                return 0; /* drain on the next step (fd subscribed) */
            }
            /* begin declined (bad args / spawn failure): run the
             * synchronous execute, which reports the error. */
        }

        NmToolResult tres =
            nm_toolset_execute(a->tools, tc->name,
                               tc->args_json ? tc->args_json : "{}",
                               &a->tool_ctx /* workdir + file ledger */);
        finish_tool_call(a, tc, &tres);
        next_tool(a);
        return 0;
    }

    /* Tool strings are copied by the session now; free the round's
     * copies (round_reset on begin_round re-clears too). */
    nm_tool_calls_free(a->calls, a->n_calls);
    a->calls = NULL;
    a->n_calls = 0;
    a->tool_exec_idx = 0;
    a->tool_announced = 0;

    /* Fan the round's collected images out as ONE synthetic user
     * message, after the round's LAST tool result and before the next
     * round (D6): the wire contract keeps tool messages contiguous, so
     * the user message cannot be interleaved between results, and one
     * message carries every part in call order. The model's tool result
     * and its image are therefore one round apart, never a turn apart. */
    if (a->n_tool_images > 0 && append_tool_images(a) != 0) {
        set_error(a, "out of memory");
        return -1;
    }
    return begin_round(a) == 0 ? 0 : -1;
}

/* ---------------------------------------------------------------- */
/* The <env> git stage (context.h)                                   */
/* ---------------------------------------------------------------- */

/* Drive the git stage one notch. Returns 1 when it is resolved — the
 * child exited, the deadline passed, or there was no stage — and 0
 * while it is still running. A resolved stage has applied its git
 * section (or deliberately not: a timeout or a garbled output degrades
 * to the gitless prompt). */
static int env_stage_step(NmAgent *a)
{
    if (a->env_job <= 0) {
        a->awaiting_env = 0;
        return 1;
    }
    NmProc *p = nm_proc_find(a->env_job);
    if (!p) {
        a->env_job = -1; /* closed under us (teardown, /kill): gitless */
        a->awaiting_env = 0;
        return 1;
    }
    nm_proc_drain(p);
    if (nm_proc_live(p)) {
        if (nm_monotonic_seconds() < a->env_deadline)
            return 0; /* still running: the loop comes back */
        /* Hung past the budget: abandon the stage and go gitless. */
        nm_proc_close(p);
        a->env_job = -1;
        a->awaiting_env = 0;
        return 1;
    }
    /* The child is gone: take its output and splice the section in. */
    const char *out = nm_proc_take_output(p);
    if (out && *out)
        nm_context_env_apply_git(a->context, out);
    nm_proc_close(p);
    a->env_job = -1;
    a->awaiting_env = 0;
    return 1;
}

/* The stage has resolved: the system prompt is final now. Swap it into
 * the session — seeded earlier with the gitless prompt — and open the
 * first round. This is the ONE safe moment for the swap: no request has
 * been built yet, so the provider's cached prefix cannot disagree. */
static int env_finish(NmAgent *a)
{
    if (a->session)
        nm_session_set_system(a->session,
                              nm_context_system_prompt(a->context));
    return begin_round(a) == 0 ? 0 : -1;
}

/* ---------------------------------------------------------------- */
/* Step API                                                          */
/* ---------------------------------------------------------------- */

int nm_agent_start(NmAgent *a, const char *user_input,
                   const size_t *image_ids, size_t n_images)
{
    if (!a || !a->provider || !user_input)
        return -1;
    if (a->state == NM_AGENT_STREAMING || a->state == NM_AGENT_RUNNING_TOOL)
        return -1; /* a turn is already in flight */

    if (ensure_session(a) != 0) {
        set_error(a, "out of memory");
        return -1;
    }

    /* The cached prefix is finalized here, before any request exists:
     * the capability clause is the prompt's one catalog fact, and this
     * is the last moment resolving it is free. Unconditional on the
     * first turn — the non-git path never reaches env_finish, whose
     * swap carries the git section only. */
    apply_vision_clause(a);

    /* The user message owns this turn's images (ids into the session's
     * store; the bytes stay there for the rest of the conversation). The
     * session builds the deterministic text part when the input is empty
     * but images are pending — the wire shape is frozen either way. */
    /* The turn boundary is the REAL user message, recorded before it
     * rides the session — in both branches, so one site for the
     * nm_agent_turn and TUI paths alike. */
    a->turn_first = nm_session_len(a->session);
    if (n_images > 0) {
        if (!nm_session_append_user_images(a->session, user_input, image_ids,
                                           n_images)) {
            set_error(a, "could not attach the turn's images");
            return -1;
        }
    } else {
        nm_session_append(a->session, NM_ROLE_USER, user_input);
    }
    a->round = 0;
    /* A new turn: state reminders (context pressure, jobs still running)
     * ride their own user message right after the user's own, before the
     * first round is built — the prefix before this point is untouched,
     * so the provider's cached prefix survives. */
    /* The user's own `@` mentions come first: they are part of the
     * message they were typed into. */
    append_mention_note(a);
    a->turn++;
    append_user_reminders(a, NM_REMINDER_POINT_TURN);
    /* The <env> git stage: the system prompt is not final until it
     * resolves, so the first round waits for it. Drive it once here (the
     * event loop may already have drained it), then either finish or
     * park in the busy state for nm_agent_step. */
    if (a->env_job > 0) {
        a->awaiting_env = 1;
        if (env_stage_step(a))
            return env_finish(a);
        set_state(a, NM_AGENT_STREAMING);
        return 0;
    }
    return begin_round(a);
}

/* A stream whose CONTENT is complete ([DONE] seen) owes only the
 * framing tail — the chunked terminator + trailer section, on the
 * tail budget chat_stream_finishing/chat_stream_wait_ms own. The
 * inactivity deadline stands down then: a silence clock must not fail
 * a turn whose answer already rendered, and the tail ends the round
 * inside its own bound (the loop's tick wakes at the deadline through
 * nm_agent_next_timeout_ms). The walk phase keeps its own budget and
 * is NOT this: there the silence clock keeps its authority. */
static int stream_finishing(NmAgent *a)
{
    return a->stream && a->provider->chat_stream_finishing &&
           a->provider->chat_stream_finishing(a->stream);
}

int nm_agent_step(NmAgent *a)
{
    if (!a)
        return -1;

    /* The <env> git stage: while the first round waits for it, a step
     * drives the stage (its fd readiness, or the deadline) and opens the
     * round when it resolves. */
    if (a->awaiting_env) {
        if (env_stage_step(a))
            return env_finish(a);
        return 0;
    }

    /* Tool phase: announce the next call (its plan) and run it — the
     * caller flushes between steps, so that call's plan is on screen
     * before it executes, and its result commits right after. */
    if (a->state == NM_AGENT_RUNNING_TOOL)
        return tool_step(a);

    if (!a->stream)
        return -1;

    /* Inactivity deadline: the event loop drove us here (or a plain
     * poll) but no wire bytes have arrived for too long — the peer
     * accepted the connection and went silent, or stalled mid-body.
     * Error the turn instead of waiting forever. Deltas reset it (via
     * round_on_delta) and so does raw traffic (a keep-alive comment:
     * NmChatResult.traffic, folded in below).
     * nm_agent_next_timeout_ms is what tells the loop when to make
     * this call. A stream whose content is complete (stream_finishing)
     * stands the check down: the framing tail's own budget ends the
     * round. */
    int to = nm_agent_timeout_ms(a);
    if (budget_spent(a->last_activity, to) && !stream_finishing(a)) {
        a->provider->chat_end(a->stream);
        a->stream = NULL;
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "timed out: no response for %d ms (raise "
                 "NEVERMORE_TIMEOUT_MS for a slower model)",
                 to);
        set_error(a, msg);
        return -1;
    }

    NmChatResult r = { 0 };
    NmChatStatus s = a->provider->chat_step(a->stream, &r);
    if (s == NM_CHAT_PENDING) {
        /* Wire bytes moved (a keep-alive comment bridging a generation
         * gap counts — NmChatResult.traffic): the inactivity deadline
         * resets, so a live-but-eventless stream is never cut. */
        if (r.traffic)
            a->last_activity = nm_monotonic_seconds();
        return 0; /* more bytes later; fd stays live */
    }

    /* Stream over (complete or fatal): the handle's connection is
     * already torn down inside chat_step; drop our reference. */
    a->provider->chat_end(a->stream);
    a->stream = NULL;

    int fr = finish_round(a, &r);
    return fr >= 0 ? 0 : -1;
}

/* The stream's handle names a socket — a Windows SOCKET (the loop binds
 * it with WSAEventSelect) or a POSIX descriptor.  An async tool supplies
 * its own kind instead (see NmTool.source): only the tool knows whether
 * it is waiting on a descriptor, a socket or a process job's event. */
NmSource nm_agent_source(NmAgent *a)
{
    NmSource s = { -1, 0, NM_SRC_FD };
    if (!a)
        return s;
    /* The <env> git stage: the job's readiness handle while the first
     * round waits for it (a PTY master on POSIX, an event on Windows).
     * The app's interest loop dedupes it against the job registry, so
     * the stage is subscribed exactly once. */
    if (a->awaiting_env) {
        NmProc *p = a->env_job > 0 ? nm_proc_find(a->env_job) : NULL;
        if (p) {
            intptr_t h = nm_proc_handle(p);
            if (h >= 0) {
                s.handle = h;
                s.flags = NM_INTEREST_READ;
                s.kind = nm_proc_source_kind();
                return s;
            }
        }
        return s; /* handle -1: the tick finishes the stage */
    }
    /* The active async tool's source takes precedence during the tool
     * phase (the stream is closed then). */
    if (a->exec) {
        if (a->exec_tool && a->exec_tool->source &&
            a->exec_tool->source(a->exec, &s))
            return s;
        s.handle = -1;
        s.flags = 0;
        s.kind = NM_SRC_FD;
        return s;
    }
    if (!a->stream || !a->provider->chat_stream_fd ||
        !a->provider->chat_stream_interest)
        return s;
    s.handle = (intptr_t)a->provider->chat_stream_fd(a->stream);
    s.flags = a->provider->chat_stream_interest(a->stream);
    s.kind = nm_socket_source_kind();
    if (s.handle < 0)
        s.flags = 0;
    return s;
}

/* Drop (and reap) a live async tool exec. */
static void clear_exec(NmAgent *a)
{
    if (a->exec) {
        if (a->exec_tool && a->exec_tool->end)
            a->exec_tool->end(a->exec);
        a->exec = NULL;
        a->exec_tool = NULL;
    }
}

void nm_agent_cancel(NmAgent *a)
{
    if (!a)
        return;
    /* Waiting on the <env> git stage: nothing has been sent, so there is
     * no stream or tool to unwind — just abandon the stage and go idle.
     * The user message stays in the session (a later turn sends it with
     * the final prompt, gitless). */
    if (a->awaiting_env) {
        if (a->env_job > 0) {
            NmProc *p = nm_proc_find(a->env_job);
            if (p)
                nm_proc_close(p);
            a->env_job = -1;
        }
        a->awaiting_env = 0;
        set_state(a, NM_AGENT_IDLE);
        return;
    }
    if (a->stream) {
        a->provider->chat_end(a->stream);
        a->stream = NULL;
    }
    clear_exec(a);
    /* Close the round's tool-call group before the reset drops its
     * bookkeeping: the assistant tool_calls message is already in the
     * session, and a call that never produced a reply leaves the
     * session malformed — every later request then 400s ("an
     * assistant message with 'tool_calls' must be followed by tool
     * messages responding to each 'tool_call_id'"). Results exist for
     * the calls before tool_exec_idx; the rest (including the one that
     * was running) get a synthetic cancellation reply. */
    if (a->state == NM_AGENT_RUNNING_TOOL && a->session) {
        for (size_t i = a->tool_exec_idx; i < a->n_calls; i++)
            nm_session_append_tool_result(
                a->session, a->calls[i].id, a->calls[i].name,
                "cancelled: the turn was interrupted before this tool "
                "produced a result");
    }
    round_reset(a);
    a->round = 0;
    set_state(a, NM_AGENT_IDLE);
}

/* ---------------------------------------------------------------- */
/* Blocking turn (ask mode): start + pump                            */
/* ---------------------------------------------------------------- */

/* The ask pump's wait set: the agent's own stream/tool source plus every
 * registered job (nm_proc_interest) — the same "every job must stay
 * subscribed" rule the app's fill callback states, in blocking form. */
#define NM_AGENT_WAIT_MAX (NM_PROC_MAX_JOBS + 1)

int nm_agent_turn(NmAgent *a, const char *user_input,
                  const size_t *image_ids, size_t n_images)
{
    if (nm_agent_start(a, user_input, image_ids, n_images) != 0)
        return -1;

    /* Pump: step until the turn leaves the busy states. PENDING steps
     * wait on the stream's CURRENT interest bits (connect/send phases
     * wait writability, the response phase waits readability — the
     * same bits nacre's fill callback declares), on the source the pause
     * belongs to (the agent's stream, an async tool, the <env> stage),
     * AND on every registered job.
     *
     * The wait is the deadline seam (nm_agent_next_timeout_ms), not a
     * fixed poll: a tool with a job yield window (exec_command's
     * silent child) or a stream-inactivity budget must be re-stepped
     * when it comes due even though nothing is readable, and a
     * readiness-only wait (an async tool's pipe) keeps a short poll so
     * the loop stays live. */
    for (;;) {
        NmAgentState st = a->state;
        if (st != NM_AGENT_STREAMING && st != NM_AGENT_RUNNING_TOOL)
            break;

        /* The SET: the pause's own source first (the agent's stream, an
         * async tool, the <env> stage), then every registered job.  A
         * job a live tool call is driving is already in here as that
         * call's source, so nm_proc_interest skips the handle — a
         * duplicated handle across wait slots is undefined. */
        NmSource own = nm_agent_source(a);
        NmSource set[NM_AGENT_WAIT_MAX];
        size_t n = 0;
        if (own.handle >= 0 && own.flags)
            set[n++] = own;
        n += nm_proc_interest(set + n, NM_AGENT_WAIT_MAX - n, own.handle);

        int wait_ms = nm_agent_next_timeout_ms(a);
        if (wait_ms < 0)
            wait_ms = 10; /* purely readiness-driven: short poll */
        else if (wait_ms > 1000)
            wait_ms = 1000; /* the deadline is the bound; stay live */

        if (n == 0)
            nm_usleep(10 * 1000); /* nothing to wait on: brief */
        else if (nm_source_wait_any(set, n, wait_ms) < 0)
            nm_usleep(10 * 1000); /* no waitable source / wait failed */

        /* Drain EVERY registered job, not just the one that woke us: a
         * drain is a non-blocking read that returns on EAGAIN, the
         * registry is capped at 31, and the pump keeps no per-source
         * dispatch table.  It is also this drive's ONE reap point — an
         * exited background child flips to not-live here instead of
         * waiting for teardown. */
        for (int i = 0, jobs = nm_proc_count(); i < jobs; i++)
            nm_proc_drain(nm_proc_at(i));

        if (nm_agent_step(a) != 0)
            return -1;
    }
    return a->state == NM_AGENT_DONE ? 0 : -1;
}
