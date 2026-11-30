/* test_tool_worker.c - the tool worker helper and its protocol self-test
 *
 * Two roles:
 *   test_tool_worker __tool   (stdin=request, stdout=frames): the worker
 *                             the runner tests and app tests spawn.
 *   test_tool_worker          run a small protocol round-trip so the
 *                             binary is a real check program too.
 *
 * The fixture modes (__test_stream/crash/hang/big/badproto) live in
 * tool_worker.c behind NM_TEST_WORKER, which this binary defines.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tool_protocol.h"
#include "tool_worker.h"

static int frame_ok(void *user, unsigned type, const unsigned char *payload,
                    size_t len)
{
    (void)type;
    char *seen = user;
    size_t used = strlen(seen);
    if (payload && len && used + len + 1 < 64) {
        memcpy(seen + used, payload, len);
        seen[used + len] = '\0';
    }
    return 0;
}

static int self_test(void)
{
    unsigned char *req = NULL;
    size_t req_len = 0;
    if (nm_tool_request_build("list_dir", "{\"path\":\".\"}", "{}", &req,
                              &req_len) != 0)
        return 1;
    NmToolRequest parsed;
    if (nm_tool_request_parse(req, req_len, &parsed) != 0) {
        free(req);
        return 1;
    }
    free(req);
    if (strcmp(parsed.name, "list_dir") != 0 ||
        strcmp(parsed.args, "{\"path\":\".\"}") != 0 ||
        strcmp(parsed.ctx, "{}") != 0) {
        nm_tool_request_free(&parsed);
        return 1;
    }
    nm_tool_request_free(&parsed);

    /* One OUT frame, fed one byte at a time through the streaming parser. */
    unsigned char frame[8] = { NM_TOOL_FRAME_OUT, 3, 0, 0, 0, 'a', 'b', 'c' };
    NmToolFrameParser p;
    nm_tool_frame_parser_init(&p);
    char seen[64] = "";
    for (size_t i = 0; i < sizeof(frame); i++) {
        if (nm_tool_frame_parser_feed(&p, frame + i, 1, frame_ok, seen) != 0) {
            nm_tool_frame_parser_free(&p);
            return 1;
        }
    }
    nm_tool_frame_parser_free(&p);
    if (strcmp(seen, "abc") != 0)
        return 1;

    fprintf(stderr, "PASS: tool worker protocol self-test\n");
    return 0;
}

int main(int argc, char **argv)
{
    int rc = nm_tool_worker_main(argc, argv);
    if (rc >= 0)
        return rc;
    return self_test();
}
