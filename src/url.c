/* url.c - the pure http(s) reference resolver (see url.h). */

#include "url.h"

#include <string.h>

#include "idna.h"

/* Strict port text: digits only, <= 65535, ending at '/' or the string
 * end — "host:abc" and "host:99999999" are malformed, not port 0. */
static int url_port(const char *s)
{
    if (!s || *s < '0' || *s > '9')
        return 0;
    int v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (*s - '0');
        if (v > 65535)
            return 0;
    }
    return (*s == '\0' || *s == '/') ? v : 0;
}

int nm_url_split(const char *url, char *host, size_t host_cap, int *port,
                 NmTransportMode *mode, const char **path)
{
    *mode = NM_TRANSPORT_PLAIN;
    *port = 80;
    if (path)
        *path = NULL;
    if (!url)
        return -1;
    if (strncmp(url, "https://", 8) == 0) {
        *mode = NM_TRANSPORT_TLS;
        *port = 443;
        url += 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        url += 7;
    } else {
        return -1;
    }
    const char *slash = strchr(url, '/');
    size_t hlen = slash ? (size_t)(slash - url) : strlen(url);
    /* The path is the part after the authority: borrowed into url. */
    if (path)
        *path = slash ? slash : url + strlen(url);
    /* Bracketed IPv6 literal ("[::1]:8080"): the colons inside the
     * literal are not the port delimiter, so the split must skip to the
     * closing bracket and only a colon AFTER it is the port. Without
     * this a v6 endpoint was silently impossible: "[::1]:8080" split at
     * the first colon, leaving the host as "[". */
    if (hlen > 0 && url[0] == '[') {
        const char *close = memchr(url, ']', hlen);
        if (!close)
            return -1; /* malformed: no closing bracket */
        size_t lit_len = (size_t)(close - url - 1);
        if (lit_len == 0 || lit_len >= host_cap)
            return -1;
        memcpy(host, url + 1, lit_len);
        host[lit_len] = '\0';
        if (close + 1 < url + hlen) {
            if (close[1] != ':')
                return -1; /* host:port — anything else is malformed */
            *port = url_port(close + 2);
            if (*port == 0)
                return -1;
        }
        return 0;
    }
    const char *colon = memchr(url, ':', hlen);
    if (colon) {
        hlen = (size_t)(colon - url);
        *port = url_port(colon + 1);
        if (*port == 0)
            return -1;
    }
    if (hlen == 0 || hlen >= host_cap)
        return -1;
    int high = 0;
    for (size_t i = 0; i < hlen; i++)
        if ((unsigned char)url[i] >= 0x80)
            high = 1;
    if (high) {
        /* A non-ASCII host goes out as its A-labels, the same encoding
         * the URL resolver gives a link's host. */
        if (nm_idna_host(url, hlen, host, host_cap) != 0)
            return -1;
        return 0;
    }
    memcpy(host, url, hlen);
    host[hlen] = '\0';
    return 0;
}

const char *nm_url_path_prefix(const char *url)
{
    if (!url)
        return "";
    const char *p = strstr(url, "://");
    if (!p)
        return "";
    p = strchr(p + 3, '/');
    return p ? p : "";
}

int nm_url_http_scheme(const char *url)
{
    if (!url)
        return 0;
    const char *sep = strstr(url, "://");
    if (!sep)
        return 0;
    size_t n = (size_t)(sep - url);
    if (n != 4 && n != 5)
        return 0;
    static const char http[] = "http";
    for (size_t i = 0; i < 4; i++) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != http[i])
            return 0;
    }
    if (n == 4)
        return 1;
    char c = url[4];
    if (c >= 'A' && c <= 'Z')
        c = (char)(c - 'A' + 'a');
    return c == 's';
}

/* Append "host[:port]" with a non-ASCII host encoded to its A-labels
 * (idna.h). A bracketed IPv6 literal is copied verbatim and an all-ASCII
 * host keeps its bytes and case; -1 when the host cannot be encoded. */
static int append_authority(NmStrBuf *out, const char *auth, size_t n)
{
    if (n > 0 && auth[0] == '[') {
        nm_strbuf_add(out, auth, n);
        return nm_strbuf_ok(out) ? 0 : -1;
    }
    size_t hlen = 0;
    while (hlen < n && auth[hlen] != ':')
        hlen++;
    int high = 0;
    for (size_t i = 0; i < hlen; i++)
        if ((unsigned char)auth[i] >= 0x80)
            high = 1;
    if (!high) {
        nm_strbuf_add(out, auth, n);
        return nm_strbuf_ok(out) ? 0 : -1;
    }
    char enc[384];
    if (nm_idna_host(auth, hlen, enc, sizeof(enc)) != 0)
        return -1;
    nm_strbuf_puts(out, enc);
    nm_strbuf_add(out, auth + hlen, n - hlen);
    return nm_strbuf_ok(out) ? 0 : -1;
}

/* Percent-encode every byte above 0x7F in out->p[from..len) — the path
 * and query region — so an IRI becomes the ASCII URI a request line can
 * carry. The authority is never touched. -1 on OOM. */
static int percent_encode_iri(NmStrBuf *out, size_t from)
{
    int high = 0;
    for (size_t i = from; i < out->len; i++)
        if ((unsigned char)out->p[i] >= 0x80) {
            high = 1;
            break;
        }
    if (!high)
        return 0;
    static const char HEX[] = "0123456789ABCDEF";
    NmStrBuf esc = { 0 };
    for (size_t i = from; i < out->len; i++) {
        unsigned char c = (unsigned char)out->p[i];
        if (c < 0x80) {
            nm_strbuf_putc(&esc, (char)c);
        } else {
            nm_strbuf_putc(&esc, '%');
            nm_strbuf_putc(&esc, HEX[c >> 4]);
            nm_strbuf_putc(&esc, HEX[c & 0x0F]);
        }
    }
    if (!nm_strbuf_ok(&esc)) {
        nm_strbuf_free(&esc);
        return -1;
    }
    out->len = from;
    if (out->p)
        out->p[out->len] = '\0';
    if (esc.len > 0)
        nm_strbuf_add(out, esc.p ? esc.p : "", esc.len);
    nm_strbuf_free(&esc);
    return nm_strbuf_ok(out) ? 0 : -1;
}

static int has_bad_bytes(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f)
            return 1;
    }
    return 0;
}

/* Length up to the first '#' (the fragment is never sent). */
static size_t without_fragment(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n && s[i] != '#')
        i++;
    return i;
}

static int scheme_is(const char *s, size_t n, const char *want)
{
    size_t wl = strlen(want);
    if (n != wl)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != want[i])
            return 0;
    }
    return 1;
}

/* Parse an absolute http(s) URL "scheme://authority[rest]": the scheme
 * bounds, the authority bounds and the rest. Returns 0 on success. */
typedef struct
{
    size_t scheme_len; /* bytes before "://" (4 = http, 5 = https) */
    size_t auth_off;   /* first byte of the authority */
    size_t auth_len;
    size_t rest_off; /* first byte after the authority (path/query/end) */
} UrlParts;

static int parse_absolute(const char *s, size_t n, UrlParts *p)
{
    size_t sep = 0;
    int have_sep = 0;
    for (size_t i = 0; i + 2 < n; i++) {
        if (s[i] == ':' && s[i + 1] == '/' && s[i + 2] == '/') {
            sep = i;
            have_sep = 1;
            break;
        }
        if (s[i] == '/' || s[i] == '?' || s[i] == '#')
            return -1;
    }
    if (!have_sep || sep == 0)
        return -1;
    if (!scheme_is(s, sep, "http") && !scheme_is(s, sep, "https"))
        return -1;
    p->scheme_len = sep;
    p->auth_off = sep + 3;
    size_t end = p->auth_off;
    while (end < n && s[end] != '/' && s[end] != '?')
        end++;
    p->auth_len = end - p->auth_off;
    if (p->auth_len == 0)
        return -1;
    for (size_t i = p->auth_off; i < end; i++) {
        if (s[i] == '@')
            return -1; /* credentials are never accepted */
    }
    p->rest_off = end;
    return 0;
}

/* Split "/path?query" at the first '?': path length and query offset. */
static void split_path_query(const char *s, size_t off, size_t end,
                             size_t *path_len, size_t *query_off)
{
    size_t q = off;
    while (q < end && s[q] != '?')
        q++;
    *path_len = q - off;
    *query_off = q; /* == end when there is no query */
}

/* In-place RFC 3986 dot-segment removal for the path region
 * out->p[path_off .. query_off) (the path starts with '/' and the tail
 * from query_off to len is copied after the shortened path). */
static void remove_dot_segments(NmStrBuf *out, size_t path_off,
                                size_t query_off)
{
    char *p = out->p;
    size_t src = path_off;
    size_t dst = path_off;
    int trailing_slash = 0;
    int saw_segment = 0;

    /* The path begins with '/'; walk the segments between separators. */
    if (src < query_off && p[src] == '/')
        src++;
    while (src <= query_off) {
        if (src == query_off) {
            if (saw_segment && p[query_off - 1] == '/')
                trailing_slash = 1;
            break;
        }
        size_t s = src;
        while (src < query_off && p[src] != '/')
            src++;
        size_t seglen = src - s;
        int last = src == query_off;
        if (last && seglen == 0) {
            trailing_slash = 1;
            break;
        }
        if (seglen == 1 && p[s] == '.') {
            if (last)
                trailing_slash = 1;
        } else if (seglen == 2 && p[s] == '.' && p[s + 1] == '.') {
            while (dst > path_off && p[dst - 1] != '/')
                dst--;
            if (dst > path_off)
                dst--; /* the separator before the popped segment */
            if (last)
                trailing_slash = 1;
        } else {
            p[dst++] = '/';
            memmove(p + dst, p + s, seglen);
            dst += seglen;
            saw_segment = 1;
            if (last && p[src - 1] == '/')
                trailing_slash = 1;
        }
        if (src < query_off && p[src] == '/')
            src++;
    }
    if (dst == path_off)
        p[dst++] = '/';
    else if (trailing_slash && p[dst - 1] != '/')
        p[dst++] = '/';
    if (dst != query_off)
        memmove(p + dst, p + query_off, out->len - query_off);
    out->len = dst + (out->len - query_off);
    p[out->len] = '\0';
}

int nm_url_resolve(const char *base, const char *ref, NmStrBuf *out)
{
    if (!out)
        return -1;
    nm_strbuf_reset(out);
    if (!ref)
        ref = "";
    size_t ref_n = without_fragment(ref, strlen(ref));
    if (has_bad_bytes(ref, ref_n))
        return -1;

    UrlParts rp;
    int ref_abs = parse_absolute(ref, ref_n, &rp) == 0;
    int ref_scheme_rel = 0;
    size_t ref_auth_off = 0, ref_auth_len = 0, ref_rest_off = 0;
    if (!ref_abs && ref_n >= 2 && ref[0] == '/' && ref[1] == '/') {
        ref_scheme_rel = 1;
        ref_auth_off = 2;
        size_t end = ref_auth_off;
        while (end < ref_n && ref[end] != '/' && ref[end] != '?')
            end++;
        ref_auth_len = end - ref_auth_off;
        if (ref_auth_len == 0)
            return -1;
        for (size_t i = ref_auth_off; i < end; i++)
            if (ref[i] == '@')
                return -1;
        ref_rest_off = end;
    }
    if (!ref_abs && !ref_scheme_rel) {
        /* A scheme that is not an absolute http(s) URL (javascript:,
         * mailto:, data:, ...) is never a fetchable reference. */
        for (size_t i = 0; i < ref_n; i++) {
            if (ref[i] == '/' || ref[i] == '?')
                break;
            if (ref[i] == ':')
                return -1;
        }
    }

    UrlParts bp;
    int have_base = base && *base;
    if (!have_base && !ref_abs)
        return -1;
    if (have_base) {
        size_t base_n = without_fragment(base, strlen(base));
        if (has_bad_bytes(base, base_n))
            return -1;
        if (parse_absolute(base, base_n, &bp) != 0)
            return -1;
    }

    const char *scheme = "http";
    if (ref_abs)
        scheme = rp.scheme_len == 5 ? "https" : "http";
    else if (have_base)
        scheme = bp.scheme_len == 5 ? "https" : "http";
    nm_strbuf_puts(out, scheme);
    nm_strbuf_puts(out, "://");

    int auth_ok;
    if (ref_abs)
        auth_ok = append_authority(out, ref + rp.auth_off, rp.auth_len);
    else if (ref_scheme_rel)
        auth_ok = append_authority(out, ref + ref_auth_off, ref_auth_len);
    else
        auth_ok = append_authority(out, base + bp.auth_off, bp.auth_len);
    if (auth_ok != 0) {
        nm_strbuf_reset(out);
        return -1;
    }

    /* The path+query portion, built onto the authority. */
    if (ref_abs) {
        size_t rest = ref_n - rp.rest_off;
        const char *rs = ref + rp.rest_off;
        if (rest == 0 || rs[0] == '?')
            nm_strbuf_putc(out, '/');
        nm_strbuf_add(out, rs, rest);
    } else if (ref_scheme_rel) {
        size_t rest = ref_n - ref_rest_off;
        const char *rs = ref + ref_rest_off;
        if (rest == 0 || rs[0] == '?')
            nm_strbuf_putc(out, '/');
        nm_strbuf_add(out, rs, rest);
    } else if (ref_n > 0 && ref[0] == '/') {
        nm_strbuf_add(out, ref, ref_n);
    } else {
        /* Relative to the base: keep the base path (not its query) as
         * the directory, then append the reference. */
        const char *bs = base;
        size_t base_n = without_fragment(base, strlen(base));
        size_t bpath_len = 0, bquery_off = 0;
        split_path_query(bs, bp.rest_off, base_n, &bpath_len, &bquery_off);
        const char *bpath = bs + bp.rest_off;
        if (ref_n > 0 && ref[0] == '?') {
            if (bpath_len == 0)
                nm_strbuf_putc(out, '/');
            else
                nm_strbuf_add(out, bpath, bpath_len);
            nm_strbuf_add(out, ref, ref_n);
        } else if (ref_n == 0) {
            if (bpath_len == 0)
                nm_strbuf_putc(out, '/');
            else
                nm_strbuf_add(out, bpath, bpath_len);
            if (bquery_off < base_n)
                nm_strbuf_add(out, bs + bquery_off, base_n - bquery_off);
        } else {
            /* The base directory ends at its last '/', or is "/". */
            size_t dir_len = bpath_len;
            while (dir_len > 0 && bpath[dir_len - 1] != '/')
                dir_len--;
            if (dir_len == 0)
                nm_strbuf_putc(out, '/');
            else
                nm_strbuf_add(out, bpath, dir_len);
            nm_strbuf_add(out, ref, ref_n);
        }
    }
    if (!nm_strbuf_ok(out)) {
        nm_strbuf_reset(out);
        return -1;
    }

    /* Normalize the path region in place (after "scheme://authority"). */
    size_t auth_start = out->p[4] == ':' ? 7 : 8; /* "http://" / "https://" */
    size_t path_off = auth_start;
    while (path_off < out->len && out->p[path_off] != '/' &&
           out->p[path_off] != '?')
        path_off++;
    if (path_off == out->len || out->p[path_off] == '?') {
        /* No path: insert the '/' the request target needs. */
        if (nm_strbuf_grow(out, 1) != 0) {
            nm_strbuf_reset(out);
            return -1;
        }
        memmove(out->p + path_off + 1, out->p + path_off,
                out->len - path_off);
        out->p[path_off] = '/';
        out->len++;
        out->p[out->len] = '\0';
    }
    size_t path_len = 0, query_off = 0;
    split_path_query(out->p, path_off, out->len, &path_len, &query_off);
    (void)path_len;
    remove_dot_segments(out, path_off, query_off);
    if (percent_encode_iri(out, path_off) != 0) {
        nm_strbuf_reset(out);
        return -1;
    }
    return 0;
}
