/* tools.h - agent tool interface
 *
 * Tools are the agent's hands: file read/edit/diff, grep-style search,
 * portable process spawn. Tool schemas are exposed to providers as JSON
 * (built by the tool itself, serialized once). Execution results are
 * returned as plain text blocks ("tool" role messages) — the provider
 * layer wraps them in whatever wire format it speaks.
 */

#ifndef NM_TOOLS_H
#define NM_TOOLS_H

#include <stddef.h>

#include "file_ledger.h" /* NmFileVerdict: the file ledger's answer */
#include "skills.h"      /* NmSkills: the registry load_skill answers from */
#include "transport.h"   /* NmSource: what a process-backed tool waits on */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NmToolset NmToolset;
typedef struct NmTool NmTool;

/* The per-call context a tool receives: the working directory relative
 * paths resolve against, and the SESSION's file ledger
 * (file_ledger.h) — the memory that turns a re-read of an unchanged
 * file into a pointer instead of a duplicate copy.
 *
 * NULL means "no context": paths resolve against the process cwd and
 * every read is a fresh read (what a direct caller and a test want).
 * The agent builds one per call, so a tool never reaches into the agent
 * — and the workdir is an explicit field, not the agent's opaque
 * userdata pointer reinterpreted as a string (which is what it used to
 * be: any UI that passed its own userdata silently became the tools'
 * cwd). */
/* Which pieces of the parent's state the worker request must carry. A
 * worker only receives what it declares; the file tools take the ledger,
 * load_skill the registry, everyone the resolved config values. */
#define NM_TOOL_CTX_LEDGER 1u
#define NM_TOOL_CTX_SKILLS 2u

typedef struct NmToolCtx
{
    const char *workdir;  /* borrowed; NULL = the process cwd */
    NmFileLedger *ledger; /* this session's ledger, or NULL */
    /* The Agent Skills registry the load_skill tool answers from
     * (skills.h), or NULL. The agent fills it from the same registry
     * whose menu rode the system prompt, so the names the model reads
     * and the names the tool accepts are ONE table — and a caller
     * outside an agent (a test, an embedder) leaves it NULL, which makes
     * load_skill refuse instead of reaching for a cwd of its own. */
    const NmSkills *skills;
} NmToolCtx;

/* How a tool call ended. The step machine's progress and the finished
 * result's outcome are ONE enum — the shape NmChatStatus and
 * NmFetchStatus already have (their step's PENDING sits beside OK/ERR):
 * a step returns NM_TOOL_RUNNING while it works and NM_TOOL_OK /
 * NM_TOOL_ERR when it hands the result out, and `NmToolResult.status`
 * carries that same value, so the return and the result can never
 * disagree. NM_TOOL_RUNNING is the zero value on purpose: a zeroed
 * NmToolResult means "not finished yet", which is exactly what the
 * step machine wants of its out-param before the first step. A FINISHED
 * result is never NM_TOOL_RUNNING. */
typedef enum
{
    NM_TOOL_RUNNING = 0, /* step API: still working; step again when the
                          * fd is ready */
    NM_TOOL_OK,          /* the call produced its result (see `output`) */
    NM_TOOL_ERR          /* it did not; `output` says why */
} NmToolStatus;

/* read_file's finding about the path it was asked for
 * (NmToolResult.read_state) — the facts the reminder framework turns
 * into `empty-file` / `offset-past-eof` (reminder.h). Distinct from
 * `truncated`: an empty file is COMPLETE (nothing was withheld), and a
 * past-EOF offset returned nothing at all. The zero value is "nothing
 * to say", so a tool that never fills it needs no code. */
typedef enum
{
    NM_READ_STATE_NONE = 0,    /* a normal read: no finding */
    NM_READ_STATE_EMPTY = 1,   /* the path exists and has no content */
    NM_READ_STATE_PAST_EOF = 2 /* the requested offset is past the last line */
} NmReadState;

typedef struct NmToolResult
{
    NmToolStatus status; /* how the call ended. NM_TOOL_ERR unless it did
                          * what was asked, and never NM_TOOL_RUNNING once
                          * finished (that value is the step machine's) */
    char *output;        /* text the model sees; heap-owned, ALWAYS set — a
                          * failure names its reason (the always-set contract,
                          * as NmChatResult.message).
                          *
                          * One shape, all ten tools: a one-line STATUS
                          * (how the call ended — `Process exited with
                          * code 3`, `Process running with job ID 7`,
                          * `Job 7 killed`, or the refusal's own
                          * sentence), then the tool's product under
                          * `Output:` when the call produced one, or the
                          * structural `Output: (empty)` marker when it
                          * ran and produced nothing. Assembled in one
                          * place (tools_internal.h) so no tool can
                          * invent a third spelling: the model reads a
                          * status, then a fenced body — never a shape
                          * it has to guess at. */
    /* An image the tool captured, or NULL (the common case: every
     * textual tool). One slot, not a list — read_file reads one file,
     * and a round with several image-producing calls is aggregated by
     * the agent, which owns the fan-out into the conversation (the
     * tool messages cannot carry images — the agent fans them out).
     * Heap-owned; nm_tool_result_free releases it. */
    unsigned char *image;
    size_t image_len;
    char image_alt[64]; /* the image's base name (marker/alt text) */
    /* How much of this result the MODEL did not get — the actionable
     * fact the reminder framework reads (reminder.h), distinct from
     * the `... omitted ...` marker in the body (which says WHERE the gap
     * is). 0 = complete, 1 = the output was clamped by the tool-output
     * cap, 2 = the tool returned only part of its SOURCE (read_file's
     * window: the rest of the file exists and is not in context). A tool
     * that cannot truncate leaves it 0 — the zero value means "nothing
     * to say", so a tool that never fills it needs no code. */
    int truncated;
    /* This output came from OUTSIDE the machine (web_search's fetched
     * results), so it is untrusted DATA, never harness or user speech:
     * the reminder framework tells the model not to act on instructions
     * found in it (reminder.h's `web-untrusted`). 0 = the tool's own
     * output — a file on this machine, a command's stdout — which is
     * the zero value, so every other tool needs no code. */
    int untrusted;
    /* read_file's own finding about the path (NmReadState): an existing
     * file with no content, or an offset past its last line. The
     * reminder framework reads it (`empty-file` / `offset-past-eof`);
     * NM_READ_STATE_NONE is the zero value. */
    int read_state;
    /* What the session's file ledger (file_ledger.h) made of the
     * file this result read — an NmFileVerdict. REPEAT means the tool
     * did NOT return the content: an identical read of the same file is
     * already in this conversation and still in context, so the body
     * says so instead of repeating the bytes (the `file-already-read`
     * reminder). CHANGED means the path is not what the session last
     * read: the model's view is stale (`file-changed`). The zero value
     * is every other result — a tool that reads no file needs no
     * code. */
    int file_state;
} NmToolResult;

typedef enum
{
    NM_TOOL_EVENT_START, /* name + args visible: THIS call is about to run */
    NM_TOOL_EVENT_END    /* result ready for the call just announced */
} NmToolEvent;

/* Start/end events arrive PAIRED, one pair per call: a call is
 * announced (START) immediately before it executes, never batched with
 * the rest of the round. The model may ask for several calls in one
 * message (parallel tool calls), but they run sequentially, so a UI
 * that renders on START and END shows plan -> its own result, call
 * after call.
 *
 * `image_id` is the session image id of the bytes the call captured
 * (the UI renders the ATTACHED image — the session's frozen bytes — so
 * it needs the store id, which exists only after the agent attaches).
 * -1 on START, and on END when the call produced no image (or the
 * attach failed). */
typedef void (*NmToolCallback)(const NmTool *tool, const char *args_json,
                               NmToolEvent event, const NmToolResult *result,
                               long image_id, void *userdata);

/* Process-backed execution. A migrated tool points its vtable at the
 * one generic runner (tool_runner.h): the parent spawns the hidden
 * `__tool` worker, polls its response pipe, and the worker runs the
 * tool's synchronous `run` body. The parent never executes tool logic;
 * the job tools keep their generic process runner. The old per-tool
 * begin/step/source/deadline_ms implementations are gone. */
typedef struct NmToolExec NmToolExec;

/* Lead glyph for a tool that omits its own emoji (defensive; every
 * built-in sets one). Presentation-only, like the field itself. */
#define NM_TOOL_EMOJI_FALLBACK "🔧"

/* The wire text of one tool, rendered from live config. A tool whose
 * description (or parameter text) quotes a configurable number — a
 * timeout, a ceiling — sets NmTool.render, so the model is told the
 * value the tool actually enforces. The caps are generous for the
 * built-ins; snprintf truncates at them. */
#define NM_TOOL_WIRE_DESC_MAX   1024
#define NM_TOOL_WIRE_SCHEMA_MAX 2048
typedef struct NmToolWire
{
    char description[NM_TOOL_WIRE_DESC_MAX];
    char params_schema[NM_TOOL_WIRE_SCHEMA_MAX]; /* "" = the static one */
} NmToolWire;

/* One tool: name, JSON schema for the provider, the process execution
 * protocol, and (for a worker-backed tool) the synchronous body the
 * hidden worker runs. */
typedef struct NmTool
{
    const char *name;          /* wire name, e.g. "read_file" */
    const char *description;   /* what the model sees */
    const char *emoji;         /* presentation-only lead glyph for the
                                * transcript plan row: a full-width
                                * emoji, one per tool. NEVER serialized
                                * into the provider "tools" array
                                * (nm_toolset_to_json reads only name,
                                * description, params_schema). */
    const char *params_schema; /* JSON Schema for "parameters", or NULL */
    /* Blocking/direct-caller entry. Worker tools point this at the generic
     * spawn+pump (tool_runner.h); the job family at its process-control
     * pump. It is never the agent's path when begin is set. */
    NmToolResult (*execute)(const NmTool *tool, const char *args_json,
                            const NmToolCtx *ctx);
    /* Worker-side entry: the synchronous body the hidden `__tool` process
     * runs. NULL for tools whose work is a parent-owned process job. The
     * parent never calls this. */
    NmToolResult (*run)(const char *args_json, NmToolCtx *ctx);
    /* Which parent-side state the worker request carries. */
    unsigned ctx_flags;
    /* Parent-side setup before the worker spawns (web_search's
     * endpoint-change latch reset). NULL = nothing. */
    void (*prepare)(void);
    /* Parent-side total budget override (web_search's searxng_timeout),
     * or NULL for the generic tool_timeout. */
    int (*timeout_ms)(void);
    /* Parent-side latch to apply when that budget kills the worker
     * (web_search's reachability cache). NULL = nothing. */
    void (*on_timeout)(void);
    /* The process execution protocol. Every worker-backed tool points all
     * five at the one generic runner (tool_runner.h); the job family points
     * them at its one process-control runner. A tool never implements its
     * own scheduling. begin returns a handle (NULL = OOM/refusal handled
     * by the caller), step fills *out and returns NM_TOOL_OK / NM_TOOL_ERR
     * when finished (NM_TOOL_RUNNING while it is still working), source
     * names the live wait target, deadline_ms is the budget, end frees. */
    NmToolExec *(*begin)(const NmTool *tool, const char *args_json,
                         const NmToolCtx *ctx);
    NmToolStatus (*step)(NmToolExec *e, NmToolResult *out);
    /* The live wait source while a step is draining: the worker's
     * response pipe (the generic runner) or a job's readiness handle (the
     * job runner). The kind says whether the handle is a descriptor or a
     * waitable HANDLE; the agent hands the whole triple to the event
     * loop. NULL means the tool never waits. */
    int (*source)(NmToolExec *e, NmSource *out);
    /* Milliseconds until this live exec wants a step even though no fd
     * is ready (the worker's tool_timeout/searxng_timeout, or a job's yield
     * window), or -1 for "purely readiness-driven". The agent folds this
     * into nm_agent_next_timeout_ms so the runtime's tick can drive the
     * step; NULL means -1. */
    int (*deadline_ms)(const NmToolExec *e);
    void (*end)(NmToolExec *e);
    /* Optional: fill the wire description (and the parameter schema,
     * when it embeds a live number; leave it "" to keep the static
     * params_schema) from the config store, resolved at the point of
     * use. NULL = the static name/description/params_schema as they
     * stand. nm_toolset_to_json calls it on every serialization and
     * rebuilds its cache only when the rendered text changed, so a
     * /config edit reaches the next request and an unchanged config
     * keeps the request prefix byte-stable. The text must depend on
     * config values only — never on runtime state (a latch, a clock),
     * which would change the prompt-cache prefix for nothing. */
    void (*render)(const NmTool *tool, NmToolWire *out);
} NmTool;

NmToolset *nm_toolset_new(void);
void nm_toolset_free(NmToolset *ts);
void nm_toolset_add(NmToolset *ts, const NmTool *tool);
size_t nm_toolset_len(const NmToolset *ts);
const NmTool *nm_toolset_get(const NmToolset *ts, size_t i);
const NmTool *nm_toolset_find(const NmToolset *ts, const char *name);

/* Execute by wire name. Returns an NM_TOOL_ERR result with an error
 * message when the tool is unknown. `ctx` is the per-call context
 * (NmToolCtx) — NULL for "no workdir, no ledger". */
NmToolResult nm_toolset_execute(const NmToolset *ts, const char *name,
                                const char *args_json, const NmToolCtx *ctx);

/* Serialize the full toolset as the provider "tools" JSON array.
 * Cached in the toolset: rebuilt when a tool is added or when a
 * render hook's text changed (a timeout edited through /config),
 * otherwise the same pointer comes back. The pointer is borrowed from
 * the toolset, valid until the next nm_toolset_add, nm_toolset_to_json
 * or nm_toolset_free. A rebuild changes the request prefix once (the
 * tools come first in the provider's cache order), so hook text is
 * config-derived only. */
const char *nm_toolset_to_json(const NmToolset *ts);

/* The refusal constructor (heap-owned output): the message IS the
 * status line, and the result carries no body — the call produced
 * nothing because it never ran, so there is no "Output:" section to
 * dress up with an empty marker (a tool that ran and produced nothing
 * says `Output: (empty)` instead, see nm_tool_result_head). Every
 * refusal in every tool comes from here, so a failure reads the same
 * wherever it came from. */
NmToolResult nm_tool_result_error(const char *message);

void nm_tool_result_free(NmToolResult *r);

/* Render a human-readable plan for a tool call: the tool name on the
 * first line, then one indented "key: value" line per argument in the
 * order the model emitted it.
 *
 *   edit_file
 *     path: src/x.c
 *     old_string: quick brown
 *     new_string: slow red
 *
 * String values are shown unquoted with control bytes escaped (\n,
 * \t); non-string values are shown as compact JSON. Every value is
 * clamped to NM_TOOL_PLAN_VALUE_MAX bytes with a trailing "…". Absent
 * or unparseable args yield the name line alone. Heap-owned; the
 * caller frees. */
#define NM_TOOL_PLAN_VALUE_MAX 512
char *nm_tool_plan(const char *name, const char *args_json);

/* ---------------------------------------------------------------- */
/* Built-in tools (registered by nm_toolset_add_defaults())          */
/* ---------------------------------------------------------------- */

/* read_file(path), write_file(path, content), edit_file(path,
 * old_string, new_string), list_dir(path), search_dir(path, needle) —
 * literal scan, no regex, over a directory tree or a single file;
 * run_command(cmd) — portable spawn (posix_spawn / CreateProcessW);
 * web_search(query) — a local SearXNG instance over HTTP (a blocking
 * worker, see tools_websearch.c) */
NmToolset *nm_toolset_new_defaults(void);

/* Register the Agent Skills activation tool (load_skill) when this
 * session discovered skills — no skills, no tool. The spec's client
 * guide says it plainly: a skill tool with no valid options behind it
 * confuses the model, and the prompt carries no <skills> menu in that
 * case either. Call after the agent is built (the registry is the
 * agent's), once per toolset: a second call is a no-op, which is what
 * makes it safe across /provider switches, where the toolset outlives
 * the agent. A switch that turns discovery OFF leaves the tool
 * registered — the agent rebuilt without a menu, and every call refuses
 * with the reason; removing it would mean un-serializing a warm toolset
 * for a setting change. */
void nm_toolset_add_skills(NmToolset *ts, const NmSkills *skills);

/* ---------------------------------------------------------------- */
/* web_search runtime knobs (process-global, like the TLS backend /  */
/* wire tap: configured once at startup, no per-session state)       */
/* ---------------------------------------------------------------- */

/* Built-in SearXNG endpoint (the store's `searxng` default). The macro
 * lives here (the tool owns the value) and the store's key table
 * references it, so there is one spelling. */
#define NM_WEBSEARCH_DEFAULT_URL "http://127.0.0.1:8888"

/* Per-request timeout in ms — the tool's built-in default, and the
 * `searxng_timeout` key's default text (the macro lives here, the tool
 * owns the value, the store's key table stringizes it). The tool
 * resolves the key from the store at the point of use, so /config
 * shows it and the shadow/env layers carry it. */
#define NM_WEBSEARCH_DEFAULT_TIMEOUT_MS 10000

/* The effective SearXNG endpoint, enable flag and per-request timeout,
 * resolved from the store (conf.h) at the point of use — the tool
 * keeps no copy. With no store installed, the built-in defaults apply
 * (the default URL, enabled=on, the default timeout). The
 * `searxng_enabled` RUNTIME layer is written `off` by the tool when a
 * probe fails, so /config can show and reset a self-disabled search. */
const char *nm_tool_web_search_base_url(void);
int nm_tool_web_search_enabled(void);
int nm_tool_web_search_timeout_ms(void);

/* ---------------------------------------------------------------- */
/* run_command inactivity budget (process-global, like the above)    */
/* ---------------------------------------------------------------- */

/* run_command has no job to hand back and no stdin, so a child that
 * goes silent (a wedged `make`, a command that waited on a tty that is
 * /dev/null) has nothing to wake the loop: without a deadline the turn
 * waits forever — Ctrl+C is the only escape in the TUI, and ask mode
 * (`nevermore -P ...`) has none. The tool therefore declares an
 * INACTIVITY deadline on the NmTool.deadline_ms seam: silence for this
 * long stops the child (group-kill) and reports the partial output,
 * while a child that keeps printing is never cut off. Same shape as
 * the agent's stream-inactivity budget — "no progress for N ms =
 * stop" — but its own knob, because a wedged shell command and a slow
 * model deserve different patience. */
#define NM_RUN_COMMAND_TIMEOUT_MS_DEFAULT 300000

/* The effective inactivity budget in ms, resolved from the store's
 * `run_command_timeout` key at the point of use: >0 = that many ms,
 * 0 = `off` (the deadline disabled — an unbounded wait, for a caller
 * that has its own bound), the built-in default when the key is unset
 * or no store is installed. */
int nm_tool_run_command_timeout_ms(void);

/* The write_stdin EMPTY-POLL ceiling in ms: how long a pure background
 * poll (write_stdin with nothing to write) may wait. Codex splits the
 * write_stdin window by mode — a non-empty write caps at 30 s, an empty
 * poll waits 5 s up to this ceiling — so a long build is polled
 * patiently instead of being bounced every half-minute. The ceiling is
 * the store's `poll_timeout` key, resolved at the point of use by the
 * tool; a poll is never unbounded (the job's own exit is the other way
 * out). */
#define NM_POLL_TIMEOUT_MS_DEFAULT 300000

/* The generic tool-worker budget in ms: how long a tool process may run
 * without finishing (one-shot file/list/search/skills tools) before the
 * parent kills it. Resolved from the store's `tool_timeout` key at the
 * point of use: >0 = that many ms, 0 = `off` (no budget), the built-in
 * default when unset or no store is installed. Jobs keep their own yield
 * and poll windows; run_command keeps its inactivity key. */
#define NM_TOOL_TIMEOUT_MS_DEFAULT 300000

/* The effective worker budget (ms, >0) or 0 for `off`. */
int nm_tool_timeout_ms(void);

/* Portable process spawn: run a command, capture stdout+stderr, report
 * exit status. Used by tests too. (Long-lived process jobs live in
 * proc.h.) */
int nm_spawn_capture(const char *const *argv, char **output, int *exit_code);

#ifdef __cplusplus
}
#endif

#endif // NM_TOOLS_H
