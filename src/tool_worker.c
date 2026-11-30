/* tool_worker.c - the hidden `nevermore __tool` filter process
 *
 * Reads one request from stdin, runs the named tool synchronously (it may
 * block), and writes OUT/IMG/META frames to stdout. No event loop, no
 * timers, no nonblocking I/O: this is a process whose whole job is one
 * tool call. The parent owns timeouts and cancellation by killing it.
 */

#include "tool_worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conf.h"
#include "json.h"
#include "tool_protocol.h"
#include "tools.h"
#include "tools_internal.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifdef NM_TEST_WORKER
/* Fixture modes for the runner tests. Compiled only into the test
 * worker; production never sees them. They exercise the protocol's
 * streaming, crash, hang/timeout, oversized-output and malformed-frame
 * paths without a real tool. */
static int fixture_run(const char *name)
{
    if (strcmp(name, "__test_stream") == 0) {
        NmToolResult r = { .status = NM_TOOL_OK };
        if (nm_tool_frame_write(stdout, NM_TOOL_FRAME_OUT, "one", 3) != 0 ||
            nm_tool_frame_write(stdout, NM_TOOL_FRAME_OUT, "two", 3) != 0)
            return 1;
        char *meta = nm_tool_meta_encode(&r, NULL, NULL);
        if (!meta)
            return 1;
        int rc = nm_tool_frame_write(stdout, NM_TOOL_FRAME_META, meta,
                                     strlen(meta));
        free(meta);
        return rc == 0 ? 0 : 1;
    }
    if (strcmp(name, "__test_crash") == 0)
        exit(3);
    if (strcmp(name, "__test_hang") == 0) {
#ifdef _WIN32
        Sleep(30000);
#else
        sleep(30);
#endif
        return 0;
    }
    if (strcmp(name, "__test_big") == 0) {
        size_t n = 2u * 1024u * 1024u;
        unsigned char *b = malloc(n);
        if (!b)
            return 1;
        memset(b, 'x', n);
        NmToolResult r = { .status = NM_TOOL_OK };
        if (nm_tool_frame_write(stdout, NM_TOOL_FRAME_OUT, b, n) != 0) {
            free(b);
            return 1;
        }
        free(b);
        char *meta = nm_tool_meta_encode(&r, NULL, NULL);
        if (!meta)
            return 1;
        int rc = nm_tool_frame_write(stdout, NM_TOOL_FRAME_META, meta,
                                     strlen(meta));
        free(meta);
        return rc == 0 ? 0 : 1;
    }
    if (strcmp(name, "__test_badproto") == 0) {
        fwrite("garbage", 1, 7, stdout);
        fflush(stdout);
        return 0;
    }
    return 1;
}
#endif

static void set_binary(FILE *f, int fd)
{
    (void)f;
#ifdef _WIN32
    _setmode(fd, _O_BINARY);
#else
    (void)fd;
#endif
}

static unsigned char *read_request(size_t *len_out)
{
    size_t cap = 4096;
    size_t len = 0;
    unsigned char *buf = malloc(cap);
    if (!buf)
        return NULL;
    for (;;) {
        if (len == cap) {
            if (cap >= NM_TOOL_REQUEST_MAX)
                goto fail;
            size_t ncap = cap * 2;
            if (ncap > NM_TOOL_REQUEST_MAX)
                ncap = NM_TOOL_REQUEST_MAX;
            unsigned char *nb = realloc(buf, ncap);
            if (!nb)
                goto fail;
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len, stdin);
        len += n;
        if (n == 0) {
            if (ferror(stdin))
                goto fail;
            break;
        }
    }
    *len_out = len;
    return buf;
fail:
    free(buf);
    return NULL;
}

/* Parse the context JSON into the worker's NmToolCtx: workdir, the file
 * ledger, the parent's skill winners and the resolved config snapshot.
 * The tool-state map was not needed (web_search's endpoint memory is a
 * parent-side prepare hook), so it is deliberately absent. */
static int read_ctx(const char *json, NmToolCtx *ctx, char **workdir_out,
                    NmFileLedger **ledger_out, NmConfig **cfg_out,
                    NmSkills **skills_out)
{
    memset(ctx, 0, sizeof(*ctx));
    *workdir_out = NULL;
    *ledger_out = NULL;
    *cfg_out = NULL;
    *skills_out = NULL;
    if (!json || !*json)
        return 0;
    const char *err = NULL;
    NmJson *o = nm_json_parse(json, strlen(json), &err);
    if (!o || nm_json_type(o) != NM_JSON_OBJECT) {
        nm_json_free(o);
        return -1;
    }
    const char *w = nm_json_str(nm_json_get(o, "workdir"));
    if (w && *w) {
        *workdir_out = strdup(w);
        if (!*workdir_out) {
            nm_json_free(o);
            return -1;
        }
    }
    const char *ledger = nm_json_str(nm_json_get(o, "ledger"));
    if (ledger && *ledger) {
        *ledger_out = nm_file_ledger_import(ledger);
        if (!*ledger_out)
            goto fail;
    }
    const char *skills = nm_json_str(nm_json_get(o, "skills"));
    if (skills && *skills) {
        *skills_out = nm_skills_import(skills);
        if (!*skills_out)
            goto fail;
    }
    const char *config = nm_json_str(nm_json_get(o, "config"));
    if (config && *config) {
        *cfg_out = nm_config_import_values(config);
        if (!*cfg_out)
            goto fail;
        nm_config_set_store(*cfg_out);
    }
    nm_json_free(o);
    ctx->workdir = *workdir_out;
    ctx->ledger = *ledger_out;
    ctx->skills = *skills_out;
    return 0;

fail:
    nm_json_free(o);
    free(*workdir_out);
    nm_file_ledger_free(*ledger_out);
    nm_skills_free(*skills_out);
    nm_config_free(*cfg_out);
    *workdir_out = NULL;
    *ledger_out = NULL;
    *skills_out = NULL;
    *cfg_out = NULL;
    return -1;
}

static int emit_result(const NmToolResult *r, const char *ledger_json,
                       const char *runtime_json)
{
    if (r->output && r->output[0]) {
        if (nm_tool_frame_write(stdout, NM_TOOL_FRAME_OUT, r->output,
                                strlen(r->output)) != 0)
            return -1;
    }
    if (r->image && r->image_len) {
        size_t alt = strlen(r->image_alt);
        if (alt > 0xffffffffu || r->image_len > 0xffffffffu)
            return -1;
        size_t payload_len = 4 + alt + r->image_len;
        if (payload_len > NM_TOOL_FRAME_MAX)
            return -1;
        unsigned char *payload = malloc(payload_len);
        if (!payload)
            return -1;
        payload[0] = (unsigned char)(alt & 0xff);
        payload[1] = (unsigned char)((alt >> 8) & 0xff);
        payload[2] = (unsigned char)((alt >> 16) & 0xff);
        payload[3] = (unsigned char)((alt >> 24) & 0xff);
        if (alt)
            memcpy(payload + 4, r->image_alt, alt);
        memcpy(payload + 4 + alt, r->image, r->image_len);
        int rc = nm_tool_frame_write(stdout, NM_TOOL_FRAME_IMG, payload,
                                     payload_len);
        free(payload);
        if (rc != 0)
            return -1;
    }
    char *meta = nm_tool_meta_encode(r, ledger_json, runtime_json);
    if (!meta)
        return -1;
    int rc = nm_tool_frame_write(stdout, NM_TOOL_FRAME_META, meta,
                                 strlen(meta));
    free(meta);
    return rc;
}

int nm_tool_worker_main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "__tool") != 0)
        return -1;

    set_binary(stdin, 0);
    set_binary(stdout, 1);
    setvbuf(stdout, NULL, _IONBF, 0);

    size_t req_len = 0;
    unsigned char *req_buf = read_request(&req_len);
    if (!req_buf)
        return 1;

    NmToolRequest req;
    if (nm_tool_request_parse(req_buf, req_len, &req) != 0) {
        free(req_buf);
        return 1;
    }
    free(req_buf);

    char *workdir = NULL;
    NmFileLedger *ledger = NULL;
    NmConfig *cfg = NULL;
    NmSkills *skills = NULL;
    NmToolCtx ctx;
    if (read_ctx(req.ctx, &ctx, &workdir, &ledger, &cfg, &skills) != 0) {
        nm_tool_request_free(&req);
        free(workdir);
        nm_file_ledger_free(ledger);
        nm_config_free(cfg);
        nm_skills_free(skills);
        return 1;
    }

#ifdef NM_TEST_WORKER
    if (strncmp(req.name, "__test_", 7) == 0) {
        int rc = fixture_run(req.name);
        nm_tool_request_free(&req);
        free(workdir);
        nm_file_ledger_free(ledger);
        nm_config_set_store(NULL);
        nm_config_free(cfg);
        nm_skills_free(skills);
        return rc;
    }
#endif

    NmToolset *ts = nm_toolset_new_defaults();
    if (ts)
        nm_toolset_add(ts, &nm_tool_load_skill); /* the menu is the parent's */
    const NmTool *tool = ts ? nm_toolset_find(ts, req.name) : NULL;
    NmToolResult r;
    if (!tool || !tool->run) {
        char msg[128];
        snprintf(msg, sizeof(msg), "tool worker: no such tool: %s",
                 req.name);
        r = nm_tool_result_error(msg);
    } else {
        r = tool->run(req.args, &ctx);
    }

    char *ledger_json = ledger ? nm_file_ledger_export(ledger) : NULL;
    char *runtime_json = cfg ? nm_config_runtime_export(cfg) : NULL;
    int rc = emit_result(&r, ledger_json, runtime_json) == 0 ? 0 : 1;

    free(runtime_json);
    free(ledger_json);
    nm_file_ledger_free(ledger);
    nm_config_set_store(NULL);
    nm_config_free(cfg);
    nm_skills_free(skills);
    nm_tool_result_free(&r);
    nm_toolset_free(ts);
    nm_tool_request_free(&req);
    free(workdir);
    return rc;
}
