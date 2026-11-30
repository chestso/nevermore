/* tool_runner.c - the one parent-side tool executor
 *
 * A tool call is a worker process. The parent builds the request,
 * spawns the worker, reads OUT/IMG/META frames from its stdout until
 * EOF, assembles NmToolResult, and reaps. The worker owns all tool logic
 * and may block freely; the parent only polls a real fd/handle and
 * enforces the budget.
 */

#include "tool_runner.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "conf.h"
#include "json.h"
#include "tool_proc.h"
#include "tool_protocol.h"
#include "transport.h"

/* The parent's hard output cap. The worker clamps to NM_TOOL_MAX_OUTPUT;
 * this is the protocol's protection against a broken worker, not the
 * model-facing budget. */
#define TOOL_OUT_CAP (1024u * 1024u)

struct NmToolExec
{
    NmToolProc *proc;
    NmToolFrameParser parser;
    NmFileLedger *ledger; /* borrowed from the agent's ctx (may be NULL) */
    char *out;
    size_t out_len;
    size_t out_cap;
    unsigned char *image;
    size_t image_len;
    char image_alt[64];
    int got_meta;
    int done;
    NmToolResult result; /* status/flags from META; output/image assembled */
    int timeout_ms;
    void (*on_timeout)(void);
    double deadline; /* 0 = no budget */
};

static char g_worker_path[4096];
static int g_worker_path_set;

#if defined(_WIN32)
#include <windows.h>
static const char *tool_worker_path(void)
{
    const char *env = getenv("NEVERMORE_TOOL_WORKER");
    if (env && *env)
        return env;
    if (g_worker_path_set)
        return g_worker_path[0] ? g_worker_path : NULL;
    g_worker_path_set = 1;
    wchar_t wbuf[4096];
    DWORD n = GetModuleFileNameW(NULL, wbuf, 4096);
    if (n == 0 || n >= 4096)
        return NULL;
    int u = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, g_worker_path,
                                (int)sizeof(g_worker_path), NULL, NULL);
    if (u <= 0)
        g_worker_path[0] = '\0';
    return g_worker_path[0] ? g_worker_path : NULL;
}
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
static const char *tool_worker_path(void)
{
    const char *env = getenv("NEVERMORE_TOOL_WORKER");
    if (env && *env)
        return env;
    if (g_worker_path_set)
        return g_worker_path[0] ? g_worker_path : NULL;
    g_worker_path_set = 1;
    uint32_t cap = (uint32_t)sizeof(g_worker_path);
    if (_NSGetExecutablePath(g_worker_path, &cap) != 0)
        g_worker_path[0] = '\0';
    return g_worker_path[0] ? g_worker_path : NULL;
}
#else
#include <unistd.h>
static const char *tool_worker_path(void)
{
    const char *env = getenv("NEVERMORE_TOOL_WORKER");
    if (env && *env)
        return env;
    if (g_worker_path_set)
        return g_worker_path[0] ? g_worker_path : NULL;
    g_worker_path_set = 1;
    ssize_t n = readlink("/proc/self/exe", g_worker_path,
                         sizeof(g_worker_path) - 1);
    if (n > 0 && (size_t)n < sizeof(g_worker_path))
        g_worker_path[n] = '\0';
    else
        g_worker_path[0] = '\0';
    return g_worker_path[0] ? g_worker_path : NULL;
}
#endif

static char *tool_ctx_json(const NmTool *tool, const NmToolCtx *ctx)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    if (ctx && ctx->workdir && *ctx->workdir) {
        NmJson *s = nm_json_new_string(ctx->workdir);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "workdir", s);
    }
    if (ctx && ctx->ledger && (tool->ctx_flags & NM_TOOL_CTX_LEDGER)) {
        char *ledger = nm_file_ledger_export(ctx->ledger);
        if (!ledger) {
            nm_json_free(o);
            return NULL;
        }
        NmJson *s = nm_json_new_string(ledger);
        free(ledger);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "ledger", s);
    }
    if (ctx && ctx->skills && (tool->ctx_flags & NM_TOOL_CTX_SKILLS)) {
        char *skills = nm_skills_export(ctx->skills);
        if (!skills) {
            nm_json_free(o);
            return NULL;
        }
        NmJson *s = nm_json_new_string(skills);
        free(skills);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "skills", s);
    }
    {
        char *config = nm_config_export_values(nm_config_store());
        if (!config) {
            nm_json_free(o);
            return NULL;
        }
        NmJson *s = nm_json_new_string(config);
        free(config);
        if (!s) {
            nm_json_free(o);
            return NULL;
        }
        nm_json_set(o, "config", s);
    }
    char *s = nm_json_dump(o);
    nm_json_free(o);
    return s;
}

static NmToolExec *failed_exec(const char *msg)
{
    NmToolExec *e = calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    e->done = 1;
    e->result = nm_tool_result_error(msg);
    return e;
}

static int out_reserve(NmToolExec *e, size_t extra)
{
    if (e->out_len + extra + 1 <= e->out_cap)
        return 0;
    size_t cap = e->out_cap ? e->out_cap : 4096;
    while (cap < e->out_len + extra + 1) {
        if (cap > TOOL_OUT_CAP)
            return -1;
        cap *= 2;
    }
    char *nb = realloc(e->out, cap);
    if (!nb)
        return -1;
    e->out = nb;
    e->out_cap = cap;
    return 0;
}

static uint32_t frame_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int runner_frame(void *user, unsigned type, const unsigned char *payload,
                        size_t len)
{
    NmToolExec *e = user;
    switch (type) {
    case NM_TOOL_FRAME_OUT:
        if (e->out_len + len > TOOL_OUT_CAP || out_reserve(e, len) != 0)
            return -1;
        if (len) {
            memcpy(e->out + e->out_len, payload, len);
            e->out_len += len;
        }
        e->out[e->out_len] = '\0';
        return 0;
    case NM_TOOL_FRAME_IMG:
    {
        if (e->image || len < 4)
            return -1;
        uint32_t alt_len = frame_u32(payload);
        if (alt_len >= sizeof(e->image_alt) || 4 + (size_t)alt_len > len)
            return -1;
        size_t img_len = len - 4 - alt_len;
        if (img_len == 0)
            return -1;
        unsigned char *img = malloc(img_len);
        if (!img)
            return -1;
        memcpy(img, payload + 4 + alt_len, img_len);
        e->image = img;
        e->image_len = img_len;
        memcpy(e->image_alt, payload + 4, alt_len);
        e->image_alt[alt_len] = '\0';
        return 0;
    }
    case NM_TOOL_FRAME_META:
    {
        if (e->got_meta)
            return -1;
        char *json = malloc(len + 1);
        if (!json)
            return -1;
        if (len)
            memcpy(json, payload, len);
        json[len] = '\0';
        char *ledger_json = NULL;
        char *runtime_json = NULL;
        int rc = nm_tool_meta_decode(json, &e->result, &ledger_json,
                                     &runtime_json);
        free(json);
        if (rc != 0)
            return -1;
        if (runtime_json) {
            NmConfig *store = nm_config_store();
            if (store)
                nm_config_runtime_apply(store, runtime_json);
            free(runtime_json);
        }
        if (ledger_json) {
            if (e->ledger) {
                NmFileLedger *imported = nm_file_ledger_import(ledger_json);
                if (!imported ||
                    nm_file_ledger_assign(e->ledger, imported) != 0) {
                    nm_file_ledger_free(imported);
                    free(ledger_json);
                    return -1;
                }
                nm_file_ledger_free(imported);
            }
            free(ledger_json);
        }
        e->got_meta = 1;
        return 0;
    }
    default:
        return -1;
    }
}

static NmToolStatus runner_take(NmToolExec *e, NmToolResult *out)
{
    *out = e->result;
    e->result = (NmToolResult){ 0 };
    return out->status;
}

static void runner_fail(NmToolExec *e, const char *msg)
{
    if (e->proc)
        nm_tool_proc_kill(e->proc);
    nm_tool_result_free(&e->result);
    e->result = nm_tool_result_error(msg);
    e->done = 1;
}

static void runner_finish(NmToolExec *e)
{
    if (!e->got_meta) {
        char msg[128] = "tool worker ended without a result";
        if (e->proc && nm_tool_proc_wait(e->proc)) {
            int code = nm_tool_proc_exit(e->proc);
            snprintf(msg, sizeof(msg),
                     "tool worker ended without a result (exit %d)", code);
        }
        runner_fail(e, msg);
        return;
    }
    if (e->result.status != NM_TOOL_OK && e->result.status != NM_TOOL_ERR) {
        runner_fail(e, "tool worker returned no status");
        return;
    }
    if (e->out) {
        e->result.output = e->out;
        e->out = NULL;
        e->out_len = 0;
        e->out_cap = 0;
    } else {
        e->result.output = strdup("");
        if (!e->result.output) {
            runner_fail(e, "out of memory");
            return;
        }
    }
    if (e->image) {
        e->result.image = e->image;
        e->result.image_len = e->image_len;
        memcpy(e->result.image_alt, e->image_alt, sizeof(e->result.image_alt));
        e->image = NULL;
        e->image_len = 0;
    }
    e->done = 1;
}

NmToolExec *nm_tool_process_begin(const NmTool *tool, const char *args_json,
                                  const NmToolCtx *ctx)
{
    if (!tool || !tool->name)
        return failed_exec("tool worker: no tool name");

    if (tool->prepare)
        tool->prepare();
    char *ctx_json = tool_ctx_json(tool, ctx);
    if (!ctx_json)
        return failed_exec("tool worker: out of memory");
    unsigned char *req = NULL;
    size_t req_len = 0;
    int rc = nm_tool_request_build(tool->name, args_json ? args_json : "{}",
                                   ctx_json, &req, &req_len);
    free(ctx_json);
    if (rc != 0)
        return failed_exec("tool worker: cannot build request");

    const char *exe = tool_worker_path();
    if (!exe) {
        free(req);
        return failed_exec("tool worker: cannot resolve the nevermore binary");
    }

    char err[256];
    NmToolProc *proc = nm_tool_proc_spawn(exe, req, req_len, err, sizeof(err));
    free(req);
    if (!proc) {
        char msg[320];
        snprintf(msg, sizeof(msg), "tool worker: %s",
                 err[0] ? err : "cannot start process");
        return failed_exec(msg);
    }

    NmToolExec *e = calloc(1, sizeof(*e));
    if (!e) {
        nm_tool_proc_end(proc);
        return failed_exec("tool worker: out of memory");
    }
    e->proc = proc;
    nm_tool_frame_parser_init(&e->parser);
    e->ledger = ctx ? ctx->ledger : NULL;
    e->timeout_ms =
        tool->timeout_ms ? tool->timeout_ms() : nm_tool_timeout_ms();
    e->on_timeout = tool->on_timeout;
    if (e->timeout_ms > 0)
        e->deadline =
            nm_monotonic_seconds() + (double)e->timeout_ms / 1000.0;
    e->result.output = NULL;
    return e;
}

NmToolStatus nm_tool_process_step(NmToolExec *e, NmToolResult *out)
{
    if (!e) {
        *out = nm_tool_result_error("tool worker: null exec");
        return NM_TOOL_ERR;
    }
    if (e->done)
        return runner_take(e, out);

    if (e->deadline > 0.0 && nm_monotonic_seconds() >= e->deadline) {
        if (e->on_timeout)
            e->on_timeout();
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "tool timed out after %d ms (raise tool_timeout or set it "
                 "off)",
                 e->timeout_ms);
        runner_fail(e, msg);
        return runner_take(e, out);
    }

    unsigned char buf[8192];
    int eof = 0;
    for (;;) {
        int n = nm_tool_proc_read(e->proc, buf, sizeof(buf));
        if (n > 0) {
            if (nm_tool_frame_parser_feed(&e->parser, buf, (size_t)n,
                                          runner_frame, e) != 0) {
                runner_fail(e, "tool worker protocol error");
                return runner_take(e, out);
            }
            continue;
        }
        if (n < 0) {
            eof = 1;
            break;
        }
        break; /* would block */
    }

    if (eof) {
        runner_finish(e);
        if (e->done)
            return runner_take(e, out);
    }
    return NM_TOOL_RUNNING;
}

int nm_tool_process_source(NmToolExec *e, NmSource *out)
{
    if (!e || e->done || !e->proc)
        return 0;
    intptr_t h = nm_tool_proc_handle(e->proc);
    if (h < 0)
        return 0;
    out->handle = h;
    out->flags = NM_INTEREST_READ;
    out->kind = nm_tool_proc_source_kind();
    return 1;
}

int nm_tool_process_deadline_ms(const NmToolExec *e)
{
    if (!e)
        return -1;
    if (e->done)
        return 0;
    if (e->deadline <= 0.0)
        return -1;
    return nm_until_ms(e->deadline);
}

void nm_tool_process_end(NmToolExec *e)
{
    if (!e)
        return;
    if (e->proc)
        nm_tool_proc_end(e->proc);
    nm_tool_frame_parser_free(&e->parser);
    free(e->out);
    free(e->image);
    nm_tool_result_free(&e->result);
    free(e);
}

NmToolResult nm_tool_process_exec(const NmTool *tool, const char *args_json,
                                  const NmToolCtx *ctx)
{
    NmToolExec *e = nm_tool_process_begin(tool, args_json, ctx);
    if (!e)
        return nm_tool_result_error("tool worker: out of memory");
    for (;;) {
        NmToolResult r = { 0 };
        NmToolStatus st = nm_tool_process_step(e, &r);
        if (st != NM_TOOL_RUNNING) {
            nm_tool_process_end(e);
            return r;
        }
        NmSource src = { -1, 0, NM_SRC_FD };
        if (nm_tool_process_source(e, &src) && src.handle >= 0)
            nm_source_wait_any(&src, 1, 1000);
    }
}
