/* tools.c - toolset registry + JSON serialization
 *
 * Phase 3: real implementation. The registry is a growable array of
 * vtable pointers (geometric growth, reused across the app lifetime);
 * schema JSON is serialized once per toolset into a reused buffer.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "conf.h"   /* the store the run_command budget is read from */
#include "skills.h" /* the registry the skills tool is gated on */
#include "tools.h"

#include "tools_internal.h"
#include "drive.h" /* the blocking drive of the async seam */

struct NmToolset
{
    const NmTool **tools;
    size_t n;
    size_t cap;
    char *schema_json; /* serialized once per toolset; reused */
    /* The render hooks' text the cache was built from (see
     * nm_toolset_to_json): a changed key is a config edit that
     * reached a tool description, and rebuilds the cache. */
    char *render_key;
    size_t render_key_len;
};

NmToolset *nm_toolset_new(void)
{
    return calloc(1, sizeof(NmToolset));
}

void nm_toolset_free(NmToolset *ts)
{
    if (!ts)
        return;
    free(ts->tools);
    free(ts->schema_json);
    free(ts->render_key);
    free(ts);
}

void nm_toolset_add(NmToolset *ts, const NmTool *tool)
{
    if (!ts || !tool)
        return;
    if (ts->n == ts->cap) {
        size_t ncap = ts->cap ? ts->cap * 2 : 8;
        const NmTool **nt = realloc(ts->tools, ncap * sizeof(*nt));
        if (!nt)
            return;
        ts->tools = nt;
        ts->cap = ncap;
    }
    ts->tools[ts->n++] = tool;
    free(ts->schema_json);
    ts->schema_json = NULL; /* invalidate; re-serialized on demand */
}

size_t nm_toolset_len(const NmToolset *ts) { return ts ? ts->n : 0; }

const NmTool *nm_toolset_get(const NmToolset *ts, size_t i)
{
    return (ts && i < ts->n) ? ts->tools[i] : NULL;
}

const NmTool *nm_toolset_find(const NmToolset *ts, const char *name)
{
    if (!ts || !name)
        return NULL;
    for (size_t i = 0; i < ts->n; i++) {
        if (strcmp(ts->tools[i]->name, name) == 0)
            return ts->tools[i];
    }
    return NULL;
}

/* The blocking drive of a tool call (nm_drive_run's callbacks over the
 * same begin/step/source/wait_ms/end seam the agent drives). */
typedef struct
{
    const NmTool *tool;
    NmToolExec *exec;
    NmToolResult result;
} NmToolBlocking;

static int tool_blocking_step(void *vp)
{
    NmToolBlocking *b = vp;
    NmToolResult r = { 0 };
    NmToolStatus st = b->tool->step(b->exec, &r);
    if (st == NM_TOOL_RUNNING)
        return 1;
    b->result = r;
    return 0;
}

static size_t tool_blocking_fill(const void *vp, NmSource *out, size_t cap)
{
    const NmToolBlocking *b = vp;
    if (!cap || !b->tool->source)
        return 0;
    NmSource src = nm_source_none();
    if (!b->tool->source(b->exec, &src) || src.handle < 0 || !src.flags)
        return 0;
    out[0] = src;
    return 1;
}

static int tool_blocking_wait_ms(const void *vp)
{
    const NmToolBlocking *b = vp;
    return b->tool->wait_ms ? b->tool->wait_ms(b->exec) : -1;
}

NmToolResult nm_toolset_execute(const NmToolset *ts, const char *name,
                                const char *args_json, const NmToolCtx *ctx)
{
    const NmTool *t = nm_toolset_find(ts, name);
    if (!t) {
        /* A refusal, in the one refusal shape (the unknown-tool
         * result convention), never a silent no-op. */
        char msg[64 + 128];
        snprintf(msg, sizeof(msg), "unknown tool: %s", name ? name : "(null)");
        return nm_tool_result_error(msg);
    }
    if (!t->begin || !t->step)
        return nm_tool_result_error("tool has no executor");
    NmToolExec *e = t->begin(t, args_json ? args_json : "{}", ctx);
    if (!e)
        return nm_tool_result_error("tool: could not start the call");
    NmToolBlocking b = { t, e, { 0 } };
    NmDrive drive = { &b, tool_blocking_step, tool_blocking_fill,
                      tool_blocking_wait_ms, NULL };
    nm_drive_run(&drive);
    if (t->end)
        t->end(e);
    return b.result;
}

/* The refusal shape (tools.h): the message IS the status line, and
 * there is no body — a call that never ran has no output to section
 * off. Every failure in every tool is born here. */
NmToolResult nm_tool_result_error(const char *message)
{
    NmToolResult r = { 0 };
    r.status = NM_TOOL_ERR;
    r.output = strdup(message ? message : "error");
    return r;
}

/* Largest prefix length of s[0..n) that is at most `max` bytes and
 * ends on a UTF-8 boundary: walk back over the continuation bytes the
 * cut landed in. The one clamp every mid-string cut goes through —
 * plan rows, search hit lines, tool-body truncation. A split sequence
 * is invalid UTF-8, and a tool that emits one hands the transcript
 * mojibake (a search hit clamped at 200 bytes cut a 2-byte letter
 * down to a lone 0xC3). */
size_t nm_utf8_clamp_len(const char *s, size_t n, size_t max)
{
    if (n <= max)
        return n;
    size_t cut = max;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80)
        cut--;
    return cut;
}

/* Keep the head of `body` and append `marker`, the whole thing capped
 * at `max` bytes. The one truncation primitive: read_file appends a
 * resumable notice, generic tool output a plain one. */
char *nm_truncate_tail(const char *body, size_t max, const char *marker)
{
    if (!body)
        body = "";
    if (!marker)
        marker = "";
    size_t len = strlen(body);
    size_t mlen = strlen(marker);
    size_t keep = (max > mlen) ? max - mlen : 0;
    if (keep > len)
        keep = len;
    /* The cut is a byte offset but the body is text: back off to a
     * character boundary so the kept head never ends mid-sequence. */
    keep = nm_utf8_clamp_len(body, len, keep);
    char *out = malloc(keep + mlen + 1);
    if (!out)
        return NULL;
    if (keep)
        memcpy(out, body, keep);
    if (mlen)
        memcpy(out + keep, marker, mlen);
    out[keep + mlen] = '\0';
    return out;
}

/* Head-only clamp of a rendered tool body at `max` bytes, with a
 * byte-count omission notice (no head/tail split). */
char *nm_clamp_output_max(const char *text, size_t max)
{
    if (!text)
        text = "";
    size_t len = strlen(text);
    if (len <= max)
        return strdup(text);
    /* Build the notice, then recompute its byte count so the number
     * matches what the marker's length leaves room for. */
    char marker[64];
    size_t mlen = (size_t)snprintf(marker, sizeof(marker),
                                   "\n... %zu bytes omitted ...\n", len - max);
    size_t kept = max - (mlen < max ? mlen : 0);
    snprintf(marker, sizeof(marker), "\n... %zu bytes omitted ...\n",
             len - kept);
    return nm_truncate_tail(text, max, marker);
}

/* Head-only clamp of a rendered tool body at NM_TOOL_MAX_OUTPUT. */
char *nm_clamp_output(const char *text)
{
    return nm_clamp_output_max(text, NM_TOOL_MAX_OUTPUT);
}

/* Job-output clamp (tools_internal.h): trim trailing whitespace,
 * then keep a 70/30 head/tail split of the budget with an omission
 * marker between the halves. A finished build's failures, a test
 * summary and a crash dump all live in the last lines, so the head-only
 * cut the other tools use would drop exactly the part being asked for.
 * the same 70/30 split. */
char *nm_clamp_job_output(const char *text)
{
    if (!text)
        return NULL;
    size_t len = strlen(text);
    while (len > 0) {
        char c = text[len - 1];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
        len--;
    }
    if (len == 0)
        return NULL; /* nothing but whitespace: structural "(empty)" */

    if (len <= NM_TOOL_MAX_OUTPUT) {
        char *out = malloc(len + 1);
        if (!out)
            return NULL;
        memcpy(out, text, len);
        out[len] = '\0';
        return out;
    }

    size_t head = (size_t)NM_TOOL_MAX_OUTPUT * 7 / 10;
    size_t tail = NM_TOOL_MAX_OUTPUT - head;
    size_t omitted = len - NM_TOOL_MAX_OUTPUT;
    /* Both cuts are byte offsets into text: back off to a character
     * boundary on each side so neither half ends mid-sequence. */
    head = nm_utf8_clamp_len(text, len, head);
    size_t tstart = len - tail;
    while (tstart < len && ((unsigned char)text[tstart] & 0xC0) == 0x80)
        tstart++;

    char marker[64];
    size_t mlen = (size_t)snprintf(marker, sizeof(marker),
                                   "\n... %zu bytes omitted ...\n", omitted);
    size_t body_tail = len - tstart;
    char *out = malloc(head + mlen + body_tail + 1);
    if (!out)
        return NULL;
    memcpy(out, text, head);
    memcpy(out + head, marker, mlen);
    memcpy(out + head + mlen, text + tstart, body_tail);
    out[head + mlen + body_tail] = '\0';
    return out;
}

/* The one result shape every textual tool emits: "STATUS\n" followed by
 * the "Output:" section. A NULL body is the structural "(empty)" marker
 * (never fake text a reader could mistake for output); a real body
 * follows the "Output:" line. */
char *nm_tool_result_body(const char *status, const char *clamped)
{
    const char *st = status ? status : "";
    size_t need = strlen(st) + 64 + (clamped ? strlen(clamped) : 0);
    char *out = malloc(need);
    if (!out)
        return NULL;
    if (clamped)
        snprintf(out, need, "%s\nOutput:\n%s", st, clamped);
    else
        snprintf(out, need, "%s\nOutput: (empty)\n", st);
    return out;
}

/* ---------------------------------------------------------------- */
/* run_command inactivity budget (tools.h)                           */
/* ---------------------------------------------------------------- */

/* The budget is the config store's `run_command_timeout` key, resolved
 * at the point of use (the tool keeps no copy): >0 = ms, 0 = `off` (no
 * deadline), the built-in default when unset, and the default again
 * when no store is installed (headless/test). Lives here, not in a
 * platform spawn file, because tools_spawn_posix.c and
 * tools_spawn_w32.c are mutually exclusive — this TU is the one both
 * link. */
int nm_tool_run_command_timeout_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_duration_ms(
                   c, NM_CFG_KEY_RUN_COMMAND_TIMEOUT,
                   NM_RUN_COMMAND_TIMEOUT_MS_DEFAULT)
             : NM_RUN_COMMAND_TIMEOUT_MS_DEFAULT;
}

/* The generic worker budget (tools.h): the store's `tool_timeout` key,
 * resolved at the point of use; 0 = `off`. */
int nm_tool_timeout_ms(void)
{
    NmConfig *c = nm_config_store();
    return c ? nm_config_resolve_duration_ms(
                   c, NM_CFG_KEY_TOOL_TIMEOUT, NM_TOOL_TIMEOUT_MS_DEFAULT)
             : NM_TOOL_TIMEOUT_MS_DEFAULT;
}

NmToolset *nm_toolset_new_defaults(void)
{
    NmToolset *ts = nm_toolset_new();
    if (!ts)
        return NULL;
    nm_toolset_add(ts, &nm_tool_read_file);
    nm_toolset_add(ts, &nm_tool_write_file);
    nm_toolset_add(ts, &nm_tool_edit_file);
    nm_toolset_add(ts, &nm_tool_list_dir);
    nm_toolset_add(ts, &nm_tool_search_dir);
    nm_toolset_add(ts, &nm_tool_run_command);
    nm_toolset_add(ts, &nm_tool_exec_command);
    nm_toolset_add(ts, &nm_tool_write_stdin);
    nm_toolset_add(ts, &nm_tool_kill_job);
    nm_toolset_add(ts, &nm_tool_web_search);
    nm_toolset_add(ts, &nm_tool_web_fetch);
    return ts;
}

/* The skills tool joins a toolset only when this session's registry has
 * entries (see tools.h): the prompt carries no <skills> menu in the
 * other case, so a registered load_skill would be a tool whose every
 * call is a refusal. Idempotent, because a /provider switch rebuilds
 * the agent while this toolset lives. */
void nm_toolset_add_skills(NmToolset *ts, const NmSkills *skills)
{
    if (!ts || nm_skills_count(skills) == 0)
        return;
    if (nm_toolset_find(ts, "load_skill"))
        return;
    nm_toolset_add(ts, &nm_tool_load_skill);
}

/* The two assembled shapes (tools_internal.h): the caller's status
 * line, then the body under "Output:" — clamped by the family's own
 * rule — or the structural "(empty)" marker. `ok` is the caller's read
 * of the status line it just wrote. OOM yields the refusal instead of a
 * result with a NULL body (the always-set output contract). */
NmToolResult nm_tool_result_head_budget(const char *status, int ok,
                                        const char *body, size_t max)
{
    char *clamped = body ? nm_clamp_output_max(body, max) : NULL;
    char *out = nm_tool_result_body(status, clamped);
    free(clamped);
    if (!out)
        return nm_tool_result_error("out of memory");
    NmToolResult r = { .status = ok ? NM_TOOL_OK : NM_TOOL_ERR,
                       .output = out };
    return r;
}

NmToolResult nm_tool_result_head(const char *status, int ok, const char *body)
{
    return nm_tool_result_head_budget(status, ok, body, NM_TOOL_MAX_OUTPUT);
}

NmToolResult nm_tool_result_job(const char *status, int ok, const char *body)
{
    char *clamped = body ? nm_clamp_job_output(body) : NULL;
    char *out = nm_tool_result_body(status, clamped);
    free(clamped);
    if (!out)
        return nm_tool_result_error("out of memory");
    NmToolResult r = { .status = ok ? NM_TOOL_OK : NM_TOOL_ERR,
                       .output = out };
    return r;
}

/* A one-shot process's report (tools_internal.h). `note` non-empty is
 * the tool's own doing (the inactivity stop) and becomes the status
 * line, because then the exit status is the tool's kill, not the
 * command's own. */
NmToolResult nm_tool_result_run(int code, const char *note, const char *body)
{
    char status[192];
    if (note && *note)
        snprintf(status, sizeof(status), "%s", note);
    else
        snprintf(status, sizeof(status), "Process exited with code %d", code);
    return nm_tool_result_head(status, code == 0 && !(note && *note),
                               (body && *body) ? body : NULL);
}

/* The shared result shaper (tools_internal.h): the "Process exited with
 * code N" status line — the convention for a tool that spawns nothing —
 * over the head-clamped body. */
NmToolResult nm_tool_format_result(const char *body, int exit_code)
{
    char status[64];
    snprintf(status, sizeof(status), "Process exited with code %d", exit_code);
    return nm_tool_result_head(status, exit_code == 0, body);
}

/* "300000 ms (300 s)": the one spelling every rendered timeout uses —
 * the wire unit first (the config's own, ms everywhere), the seconds
 * reading in parentheses when it is whole. */
void nm_tool_fmt_ms(char *out, size_t cap, int ms)
{
    if (ms > 0 && ms % 1000 == 0)
        snprintf(out, cap, "%d ms (%d s)", ms, ms / 1000);
    else
        snprintf(out, cap, "%d ms", ms);
}

/* The command-tool argument aliases (tools_internal.h): the schema
 * advertises exactly one spelling ("command"); the parser forgives this
 * small set, "command" first. Presence — not truthiness — decides the
 * key: a present "command" wins even when its value is empty or
 * non-string, so an alias is consulted only when "command" is absent.
 * The list lives only here. */
static const char *const NM_COMMAND_ALIASES[] = { "command", "cmd",
                                                  "cmdline" };

const char *nm_tool_command_arg(const NmJson *args)
{
    if (!args)
        return NULL;
    size_t n = sizeof(NM_COMMAND_ALIASES) / sizeof(NM_COMMAND_ALIASES[0]);
    for (size_t i = 0; i < n; i++) {
        NmJson *v = nm_json_get(args, NM_COMMAND_ALIASES[i]);
        if (v)
            return nm_json_str(v); /* present key wins, whatever it holds */
    }
    return NULL;
}

const char *nm_tool_workdir_arg(const NmJson *args, const NmToolCtx *ctx)
{
    const char *cwd = args ? nm_json_str(nm_json_get(args, "workdir")) : NULL;
    if (!cwd || !*cwd)
        cwd = ctx ? ctx->workdir : NULL;
    return (cwd && *cwd) ? cwd : NULL;
}

char *nm_tool_arg_keys(const NmJson *args)
{
    size_t nk = nm_json_len(args);
    if (nk == 0)
        return NULL;
    size_t cap = nk * 16 + 1;
    char *out = malloc(cap);
    if (!out)
        return NULL;
    size_t len = 0;
    for (size_t i = 0; i < nk; i++) {
        const char *key = nm_json_key(args, i);
        if (!key)
            continue;
        size_t klen = strlen(key);
        size_t need = len + (len ? 2 : 0) + klen + 4; /* sep + "key" + NUL */
        if (need > cap) {
            while (cap < need)
                cap *= 2;
            char *nb = realloc(out, cap);
            if (!nb) {
                free(out);
                return NULL;
            }
            out = nb;
        }
        if (len) {
            memcpy(out + len, ", ", 2);
            len += 2;
        }
        out[len++] = '"';
        memcpy(out + len, key, klen);
        len += klen;
        out[len++] = '"';
    }
    out[len] = '\0';
    if (len == 0) {
        free(out);
        return NULL;
    }
    return out;
}

/* run_command's wire description: the static base plus the budget the
 * tool will actually enforce (the `run_command_timeout` key). The
 * timeout is an INACTIVITY one and has no per-call override, which is
 * exactly what the model needs to plan around. */
void nm_tool_render_run_command(const NmTool *tool, NmToolWire *out)
{
    int ms = nm_tool_run_command_timeout_ms();
    if (ms > 0) {
        char dur[48];
        nm_tool_fmt_ms(dur, sizeof(dur), ms);
        snprintf(out->description, sizeof(out->description),
                 "%s. Inactivity timeout: %s: a command that prints nothing "
                 "for that long is killed and its partial output returned, "
                 "while a command that keeps printing is never cut off. The "
                 "timeout cannot be set per call.",
                 tool->description, dur);
    } else {
        snprintf(out->description, sizeof(out->description),
                 "%s. No timeout is configured: a command that never exits "
                 "blocks the turn. A timeout cannot be set per call.",
                 tool->description);
    }
}

const char *nm_toolset_to_json(const NmToolset *ts)
{
    if (!ts)
        return NULL;
    NmToolset *mut = (NmToolset *)ts; /* schema cache is scratch */

    /* Render the hooked tools from live config (the timeouts a
     * description quotes) and fold their text into a key. Same key as
     * the cache was built from = the same bytes, so the same pointer
     * and a byte-stable request prefix; a different key is a config
     * edit and rebuilds once. A toolset with no hooked tool takes the
     * old path: serialized once. */
    size_t nhook = 0;
    for (size_t i = 0; i < ts->n; i++)
        if (ts->tools[i]->render)
            nhook++;
    if (nhook == 0 && ts->schema_json)
        return ts->schema_json; /* borrowed; serialized once */

    NmToolWire *wire = nhook ? calloc(ts->n, sizeof(*wire)) : NULL;
    if (wire) {
        size_t klen = 0;
        for (size_t i = 0; i < ts->n; i++) {
            if (!ts->tools[i]->render)
                continue;
            ts->tools[i]->render(ts->tools[i], &wire[i]);
            klen += strlen(wire[i].description) +
                    strlen(wire[i].params_schema) + 2;
        }
        char *key = malloc(klen + 1);
        if (key) {
            size_t k = 0;
            for (size_t i = 0; i < ts->n; i++) {
                if (!ts->tools[i]->render)
                    continue;
                /* klen is the exact sum above, so the room left is
                 * never short; snprintf is still what bounds it. */
                size_t left = klen + 1 - k;
                int n = snprintf(key + k, left, "%s\x01%s\x02",
                                 wire[i].description, wire[i].params_schema);
                if (n < 0)
                    break;
                size_t used = (size_t)n < left ? (size_t)n : left - 1;
                k += used;
            }
            if (ts->schema_json && ts->render_key_len == k &&
                memcmp(ts->render_key, key, k) == 0) {
                free(key);
                free(wire);
                return ts->schema_json; /* unchanged: the cache stands */
            }
            free(mut->render_key);
            mut->render_key = key;
            mut->render_key_len = k;
            free(mut->schema_json);
            mut->schema_json = NULL;
        }
    } else if (ts->schema_json) {
        return ts->schema_json; /* OOM rendering: keep what we have */
    }

    /* Each tool schema is parsed from its params_schema JSON (or an
     * empty object) and embedded in the OpenAI "tools" shape:
     *   [{"type":"function","function":{name,description,parameters}}] */
    /* Serialization order: tools without a render hook first, hooked
     * ones last, each group in registration order (a stable partition).
     * The tools lead the provider's cache order, so an edit that moves
     * a hooked tool's text keeps every static tool's tokens before it
     * on an implicit cache. A rule here, not a registration order,
     * because load_skill joins after the defaults and a future hooked
     * tool must land last without anyone remembering. */
    size_t *order = malloc((ts->n ? ts->n : 1) * sizeof(*order));
    if (order) {
        size_t k = 0;
        for (size_t i = 0; i < ts->n; i++)
            if (!ts->tools[i]->render)
                order[k++] = i;
        for (size_t i = 0; i < ts->n; i++)
            if (ts->tools[i]->render)
                order[k++] = i;
    }

    NmJson *arr = nm_json_new_array();
    for (size_t pos = 0; pos < ts->n; pos++) {
        size_t i = order ? order[pos] : pos; /* OOM: registration order */
        const NmTool *t = ts->tools[i];
        const char *desc = t->description;
        const char *schema = t->params_schema;
        if (wire && t->render) {
            if (wire[i].description[0])
                desc = wire[i].description;
            if (wire[i].params_schema[0])
                schema = wire[i].params_schema;
        }
        NmJson *fn = nm_json_new_object();
        nm_json_set(fn, "name", nm_json_new_string(t->name));
        nm_json_set(fn, "description", nm_json_new_string(desc));
        if (schema && *schema) {
            const char *err = NULL;
            NmJson *params = nm_json_parse(schema, strlen(schema), &err);
            nm_json_set(fn, "parameters",
                        params ? params : nm_json_new_object());
            /* set() deep-copies parsed (arena) nodes into the built
             * tree, so the parsed tree frees cleanly on its own. */
            nm_json_free(params);
        } else {
            nm_json_set(fn, "parameters", nm_json_new_object());
        }
        NmJson *entry = nm_json_new_object();
        nm_json_set(entry, "type", nm_json_new_string("function"));
        nm_json_set(entry, "function", fn);
        nm_json_push(arr, entry);
    }
    free(order);
    free(wire);
    mut->schema_json = nm_json_dump(arr);
    nm_json_free(arr);
    return ts->schema_json;
}

void nm_tool_result_free(NmToolResult *r)
{
    if (!r)
        return;
    free(r->output);
    free(r->image);
    r->output = NULL;
    r->image = NULL;
    r->image_len = 0;
}

/* ---------------------------------------------------------------- */
/* Tool-call plan rendering (the "show what we plan to do" seam)     */
/* ---------------------------------------------------------------- */

/* Minimal growable byte buffer. A plan is built once per tool event
 * (never per token), so a small local builder is enough; it is freed
 * with the plan. */
typedef struct PlanBuf
{
    char *p;
    size_t len, cap;
} PlanBuf;

static int plan_reserve(PlanBuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap)
        return 0;
    size_t ncap = b->cap ? b->cap : 128;
    while (ncap < b->len + extra + 1)
        ncap *= 2;
    char *np = realloc(b->p, ncap);
    if (!np)
        return -1;
    b->p = np;
    b->cap = ncap;
    return 0;
}

static void plan_append(PlanBuf *b, const char *s, size_t n)
{
    if (n == 0 || plan_reserve(b, n) != 0)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void plan_puts(PlanBuf *b, const char *s)
{
    plan_append(b, s, strlen(s));
}

static void plan_value(PlanBuf *b, const NmJson *v)
{
    char *dump = v ? nm_json_dump(v) : NULL;
    if (!dump)
        return;
    const char *s = dump;
    size_t n = strlen(dump);
    /* Strings show unquoted (JSON escaping already kept them one
     * line: \n, \t, ... arrive escaped). */
    if (nm_json_type(v) == NM_JSON_STRING && n >= 2 && s[0] == '"' &&
        s[n - 1] == '"') {
        s++;
        n -= 2;
    }
    size_t cut = nm_utf8_clamp_len(s, n, NM_TOOL_PLAN_VALUE_MAX);
    plan_append(b, s, cut);
    if (cut < n)
        plan_puts(b, "…");
    free(dump);
}

char *nm_tool_plan(const char *name, const char *args_json)
{
    PlanBuf b = { NULL, 0, 0 };
    plan_puts(&b, name ? name : "?");

    NmJson *args = NULL;
    if (args_json && *args_json) {
        const char *err = NULL;
        args = nm_json_parse(args_json, strlen(args_json), &err);
    }
    if (args && nm_json_type(args) == NM_JSON_OBJECT) {
        size_t nk = nm_json_len(args);
        for (size_t i = 0; i < nk; i++) {
            const char *key = nm_json_key(args, i);
            if (!key)
                continue;
            plan_puts(&b, "\n  ");
            plan_puts(&b, key);
            plan_puts(&b, ": ");
            plan_value(&b, nm_json_get(args, key));
        }
    }
    nm_json_free(args);

    if (!b.p)
        return strdup(name ? name : "?"); /* OOM: name-only fallback */
    return b.p;
}

int nm_spawn_capture(const char *const *argv, char **output, int *exit_code)
{
    /* Implemented per-OS: tools_spawn_posix.c / tools_spawn_w32.c. */
    return nm_spawn_capture_os(argv, output, exit_code);
}
