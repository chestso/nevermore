/* request.c - the shared HTTP request header builder (see request.h). */

#include "request.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "identity.h" /* NM_USER_AGENT: the one identity string */

/* The composed length of a format whose only substitution is %s (the
 * auth value is the only format in play). */
static size_t fmt_sub_len(const char *fmt, const char *s)
{
    size_t n = 0;
    for (const char *p = fmt; *p; p++) {
        if (p[0] == '%' && p[1] == 's') {
            n += strlen(s);
            p++;
        } else {
            n++;
        }
    }
    return n;
}

/* Append provider extra headers to the array, in order. Skips name ==
 * NULL and value == NULL/empty (the contract: empty is not sent).
 * Clamps n_extra at NM_EXTRA_HEADERS_MAX (a programming error, not a
 * runtime condition: no allocation). */
static void append_extra_headers(NmRequestHeader *hdrs, size_t *nh,
                                 const NmRequestHeader *extra, size_t n_extra)
{
    if (!extra)
        return;
    if (n_extra > NM_EXTRA_HEADERS_MAX)
        n_extra = NM_EXTRA_HEADERS_MAX;
    for (size_t i = 0; i < n_extra; i++) {
        if (!extra[i].name || !extra[i].value || !*extra[i].value)
            continue;
        hdrs[*nh].name = extra[i].name;
        hdrs[*nh].value = extra[i].value;
        hdrs[*nh].secret = extra[i].secret;
        (*nh)++;
    }
}

int nm_request_headers_build(NmRequestHeaders *hs,
                             const NmRequestHeaderOpts *opts)
{
    if (!hs || !opts)
        return -1;
    hs->n = 0;
    hs->auth = NULL;
    if (opts->json_content_type) {
        hs->hdrs[hs->n].name = "Content-Type";
        hs->hdrs[hs->n].value = "application/json";
        hs->hdrs[hs->n].secret = 0;
        hs->n++;
    }
    if (opts->auth_header && opts->api_key && *opts->api_key) {
        size_t need = fmt_sub_len(opts->auth_header, opts->api_key);
        char *auth = malloc(need + 1);
        if (!auth)
            return -1;
        /* Exact size: the format cannot truncate. */
        snprintf(auth, need + 1, opts->auth_header, opts->api_key);
        hs->auth = auth;
        hs->hdrs[hs->n].name = "Authorization";
        hs->hdrs[hs->n].value = auth;
        hs->hdrs[hs->n].secret = 1;
        hs->n++;
    }
    append_extra_headers(hs->hdrs, &hs->n, opts->extra, opts->n_extra);
    hs->hdrs[hs->n].name = "User-Agent";
    hs->hdrs[hs->n].value =
        opts->user_agent ? opts->user_agent : NM_USER_AGENT;
    hs->hdrs[hs->n].secret = 0;
    hs->n++;
    return 0;
}

void nm_request_headers_free(NmRequestHeaders *hs)
{
    if (!hs)
        return;
    free(hs->auth);
    memset(hs, 0, sizeof(*hs));
}
