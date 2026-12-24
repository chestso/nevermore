/* test_json.c - JSON reader/writer tests. Runs offline. */

#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "json.h"
#include "test_helpers.h"

static void test_json_parse_object(void)
{
    const char *err = NULL;
    const char *s = "{\"a\":1,\"b\":\"x\"}";
    NmJson *v = nm_json_parse(s, strlen(s), &err);
    ASSERT_NOT_NULL(v);
    ASSERT_EQ(nm_json_type(v), NM_JSON_OBJECT);
    ASSERT_EQ(nm_json_len(v), 2);
    ASSERT_DBL_EQ(nm_json_num(nm_json_get(v, "a")), 1);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v, "b")), "x");
    nm_json_free(v);
}

static void test_json_parse_sse_delta_shape(void)
{
    /* The exact payload shape openai_client parses per streamed token. */
    const char *s =
        "{\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
        "\"assistant\",\"content\":\"he\\\"llo\\n\"},\"finish_reason\":null}]}";
    const char *err = NULL;
    NmJson *v = nm_json_parse(s, strlen(s), &err);
    ASSERT_NOT_NULL(v);
    NmJson *ch = nm_json_at(nm_json_get(v, "choices"), 0);
    ASSERT_NOT_NULL(ch);
    NmJson *delta = nm_json_get(ch, "delta");
    ASSERT_NOT_NULL(delta);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(delta, "role")), "assistant");
    ASSERT_STR_EQ(nm_json_str(nm_json_get(delta, "content")), "he\"llo\n");
    ASSERT_EQ(nm_json_type(nm_json_get(ch, "finish_reason")), NM_JSON_NULL);
    nm_json_free(v);
}

static void test_json_parse_escapes_and_unicode(void)
{
    const char *err = NULL;
    NmJson *v = nm_json_parse(
        "{\"esc\":\"a\\u0041\\n\\\\/\\t\",\"num\":[1,2.5,-3e2]}", strlen("{\"esc\":\"a\\u0041\\n\\\\/\\t\",\"num\":[1,2.5,-3e2]}"),
        &err);
    ASSERT_NOT_NULL(v);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v, "esc")), "aA\n\\/\t");
    NmJson *num = nm_json_get(v, "num");
    ASSERT_EQ(nm_json_len(num), 3);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(num, 1)), 2.5);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(num, 2)), -300);
    nm_json_free(v);
}

/* Non-BMP characters arrive on the wire escaped as a surrogate pair
 * (\ud83d\ude00): the halves must be recombined into the one codepoint
 * UTF-8 can encode. Encoding each half on its own wrote CESU-8
 * (ED A0 BD ED B8 80) — invalid UTF-8, which is how a model's emoji in
 * edit_file's new_string reached a file and made read_file refuse it
 * (2026-09-18). */
static void test_json_parse_surrogate_pairs(void)
{
    const char *err = NULL;
    const char *s = "{\"s\":\"hi \\ud83d\\ude00 there\"}";
    NmJson *v = nm_json_parse(s, strlen(s), &err);
    ASSERT_NOT_NULL(v);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v, "s")),
                  "hi \xf0\x9f\x98\x80 there");

    /* A pair immediately followed by another escape: the low half's
     * digits are consumed, not re-read as content. */
    const char *s2 = "{\"s\":\"\\ud83d\\ude00\\u00e9\"}";
    NmJson *v2 = nm_json_parse(s2, strlen(s2), &err);
    ASSERT_NOT_NULL(v2);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v2, "s")),
                  "\xf0\x9f\x98\x80\xc3\xa9");

    /* BMP escapes keep their 2- and 3-byte forms. */
    const char *s3 = "{\"s\":\"caf\\u00e9 \\u4e2d\"}";
    NmJson *v3 = nm_json_parse(s3, strlen(s3), &err);
    ASSERT_NOT_NULL(v3);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v3, "s")),
                  "caf\xc3\xa9 \xe4\xb8\xad");

    /* Dumping is the inverse: an astral string rides out as raw UTF-8
     * and re-parses to the same bytes. */
    char *d = nm_json_dump(v);
    ASSERT_NOT_NULL(d);
    NmJson *rt = nm_json_parse(d, strlen(d), &err);
    ASSERT_NOT_NULL(rt);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(rt, "s")),
                  nm_json_str(nm_json_get(v, "s")));

    nm_json_free(rt);
    free(d);
    nm_json_free(v3);
    nm_json_free(v2);
    nm_json_free(v);
}

/* A lone surrogate has no UTF-8 encoding at all: report the input as
 * malformed instead of emitting unpaired bytes or a silent U+FFFD. */
static void test_json_parse_rejects_lone_surrogates(void)
{
    const char *err = NULL;
    static const char *bad[] = {
        "{\"s\":\"\\ud83d\"}",        /* high, string ends */
        "{\"s\":\"\\ud83dx\"}",       /* high, then a plain char */
        "{\"s\":\"\\ud83d\\u0041\"}", /* high, then a non-low escape */
        "{\"s\":\"\\ud83d\\ud83d\"}", /* two highs */
        "{\"s\":\"\\ude00\"}",        /* bare low */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err = NULL;
        ASSERT_NULL(nm_json_parse(bad[i], strlen(bad[i]), &err));
        ASSERT_NOT_NULL(err);
    }
}

static void test_json_parse_rejects_garbage(void)
{
    const char *err = NULL;
    ASSERT_NULL(nm_json_parse("{not json", 9, &err));
    ASSERT_NOT_NULL(err);
    ASSERT_NULL(nm_json_parse("", 0, &err));
    ASSERT_NULL(nm_json_parse("{\"a\":1,}", 8, &err)); /* trailing comma */
}

/* Raw (unescaped) bytes inside a string must form well-formed UTF-8.
 * RFC 8259 requires the text itself to be UTF-8, and a CESU-8 pair is
 * exactly what a model's escaped emoji used to become on the way out.
 * The reader names the input malformed instead of letting the bytes
 * ride through the tool layer into a file. */
static void test_json_parse_rejects_invalid_utf8(void)
{
    const char *err = NULL;
    static const char *bad[] = {
        "{\"s\":\"\x80\"}",             /* stray continuation */
        "{\"s\":\"\xff\"}",             /* invalid lead byte */
        "{\"s\":\"\xc3\"}",             /* truncated 2-byte */
        "{\"s\":\"\xc3\x28\"}",         /* bad continuation */
        "{\"s\":\"\xc0\xaf\"}",         /* overlong 2-byte */
        "{\"s\":\"\xe0\x80\xaf\"}",     /* overlong 3-byte */
        "{\"s\":\"\xed\xa0\xbd\"}",     /* CESU-8 surrogate half */
        "{\"s\":\"\xf0\x80\x80\x80\"}", /* overlong 4-byte */
        "{\"s\":\"\xf4\x90\x80\x80\"}", /* above U+10FFFF */
        "{\"s\":\"\xf5\x80\x80\x80\"}", /* lead above U+10FFFF */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err = NULL;
        ASSERT_NULL(nm_json_parse(bad[i], strlen(bad[i]), &err));
        ASSERT_NOT_NULL(err);
    }
}

/* RFC 8259 allows only %x20-21 / %x23-5B / %x5D-10FFFF unescaped:
 * a bare control character in a string is malformed, not content. */
static void test_json_parse_rejects_raw_control(void)
{
    const char *err = NULL;
    static const char lf[] = "{\"s\":\"a\nb\"}";  /* literal LF */
    static const char tab[] = "{\"s\":\"a\tb\"}"; /* literal TAB */
    static const char nul[] = "{\"s\":\"a\0b\"}"; /* embedded NUL */
    err = NULL;
    ASSERT_NULL(nm_json_parse(lf, sizeof(lf) - 1, &err));
    ASSERT_NOT_NULL(err);
    err = NULL;
    ASSERT_NULL(nm_json_parse(tab, sizeof(tab) - 1, &err));
    ASSERT_NOT_NULL(err);
    err = NULL;
    ASSERT_NULL(nm_json_parse(nul, sizeof(nul) - 1, &err));
    ASSERT_NOT_NULL(err);
}

/* The check must not be a blanket ASCII gate: 2-, 3- and 4-byte
 * sequences all ride through and survive a dump/re-parse round trip. */
static void test_json_parse_accepts_valid_multibyte(void)
{
    const char *err = NULL;
    const char *s = "{\"s\":\"\xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80\"}";
    NmJson *v = nm_json_parse(s, strlen(s), &err);
    ASSERT_NOT_NULL(v);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(v, "s")),
                  "\xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80");
    char *d = nm_json_dump(v);
    ASSERT_NOT_NULL(d);
    NmJson *rt = nm_json_parse(d, strlen(d), &err);
    ASSERT_NOT_NULL(rt);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(rt, "s")),
                  nm_json_str(nm_json_get(v, "s")));
    nm_json_free(rt);
    free(d);
    nm_json_free(v);
}

/* A JSON text is one value; only whitespace may trail it. Without the
 * check, "0x1" parses as 0 and the rest is silently dropped. */
static void test_json_parse_rejects_trailing(void)
{
    const char *err = NULL;
    NmJson *ok = nm_json_parse("{\"a\":1}\n\t ", 10, &err);
    ASSERT_NOT_NULL(ok);
    nm_json_free(ok);
    err = NULL;
    ASSERT_NULL(nm_json_parse("{\"a\":1}x", 8, &err));
    ASSERT_NOT_NULL(err);
    err = NULL;
    ASSERT_NULL(nm_json_parse("1 2", 3, &err));
    ASSERT_NOT_NULL(err);
    err = NULL;
    ASSERT_NULL(nm_json_parse("null junk", 9, &err));
    ASSERT_NOT_NULL(err);
}

/* RFC 8259 number grammar: no leading '+', no leading zeros, a
 * fraction needs digits on both sides of the point, an exponent needs
 * digits after its optional sign, and the token ends where the
 * grammar says — "1.2.3" / "0x1" cannot slip through as a prefix. */
static void test_json_parse_rejects_bad_numbers(void)
{
    const char *err = NULL;
    static const char *bad[] = {
        "[01]",    /* leading zero */
        "[-01]",   /* leading zero, negative */
        "[+1]",    /* leading plus */
        "[.]",     /* bare point */
        "[1.]",    /* trailing point */
        "[.5]",    /* leading point */
        "[1e]",    /* empty exponent */
        "[1e+]",   /* exponent sign, no digits */
        "[--1]",   /* double sign */
        "[1.2.3]", /* second point */
        "[0x1]",   /* hex prefix */
        "[1-2]",   /* embedded sign */
        "[Infinity]",
        "[NaN]",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err = NULL;
        ASSERT_NULL(nm_json_parse(bad[i], strlen(bad[i]), &err));
        ASSERT_NOT_NULL(err);
    }
}

/* A literal past the double range overflows to ±infinity, which no
 * JSON value can hold and which a cast to an integer type makes
 * undefined. The reader names it instead of smuggling it in. */
static void test_json_parse_rejects_number_overflow(void)
{
    const char *err = NULL;
    ASSERT_NULL(nm_json_parse("[1e999]", 7, &err));
    ASSERT_NOT_NULL(err);
    err = NULL;
    ASSERT_NULL(nm_json_parse("[-1e999]", 8, &err));
    ASSERT_NOT_NULL(err);
    /* Underflow to zero is representable and stays accepted. */
    NmJson *v = nm_json_parse("[1e-999]", 8, &err);
    ASSERT_NOT_NULL(v);
    ASSERT_TRUE(nm_json_num(nm_json_at(v, 0)) < 1e-300);
    nm_json_free(v);
}

static void test_json_parse_accepts_valid_numbers(void)
{
    const char *err = NULL;
    const char *s = "[0,-0,42,-17,3.5,-0.25,1e10,1E10,2e+3,2e-3,"
                    "0.0001,1.5e-10]";
    NmJson *v = nm_json_parse(s, strlen(s), &err);
    ASSERT_NOT_NULL(v);
    ASSERT_EQ(nm_json_len(v), 12);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 0)), 0);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 1)), 0);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 2)), 42);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 3)), -17);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 4)), 3.5);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 5)), -0.25);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 6)), 1e10);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 7)), 1e10);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 8)), 2000);
    ASSERT_DBL_EQ(nm_json_num(nm_json_at(v, 9)), 0.002);
    nm_json_free(v);
}

static void test_json_roundtrip(void)
{
    NmJson *o = nm_json_new_object();
    ASSERT_NOT_NULL(o);
    nm_json_set(o, "model", nm_json_new_string("qwen3-coder"));
    nm_json_set(o, "stream", nm_json_new_bool(1));
    char *s = nm_json_dump(o);
    ASSERT_NOT_NULL(s);
    ASSERT_TRUE(strstr(s, "qwen3-coder") != NULL);
    free(s);
    nm_json_free(o);
}

static void test_json_build_messages_array(void)
{
    /* The exact request shape openai_client composes. */
    NmJson *body = nm_json_new_object();
    nm_json_set(body, "model", nm_json_new_string("llama3.2"));
    nm_json_set(body, "stream", nm_json_new_bool(1));
    NmJson *messages = nm_json_new_array();
    NmJson *m = nm_json_new_object();
    nm_json_set(m, "role", nm_json_new_string("user"));
    nm_json_set(m, "content", nm_json_new_string("hi"));
    nm_json_push(messages, m);
    nm_json_set(body, "messages", messages);
    char *s = nm_json_dump(body);
    ASSERT_NOT_NULL(s);
    ASSERT_STR_EQ(s, "{\"model\":\"llama3.2\",\"stream\":true,"
                     "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}");
    free(s);
    nm_json_free(body);
}

/* Dump one string node and hand back the quoted literal. */
static char *dump_one_string(const char *s)
{
    NmJson *v = nm_json_new_string(s);
    char *d = nm_json_dump(v);
    nm_json_free(v);
    return d;
}

/* The writer holds the reader's contract from the other side: a byte
 * that is not valid UTF-8 (a tool's file read, a server's error body)
 * must not ride out raw, or nevermore emits JSON its own strict reader
 * would reject. Each ill-formed maximal subpart becomes one U+FFFD. */
static void test_json_dump_replaces_invalid_utf8(void)
{
    NmJson *o = nm_json_new_object();
    nm_json_set(o, "s", nm_json_new_string("a\x80"
                                           "b")); /* stray cont */
    char *d = nm_json_dump(o);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "{\"s\":\"a\xEF\xBF\xBD"
                     "b\"}");
    /* The repaired text is self-consistent: it re-parses. */
    const char *err = NULL;
    NmJson *rt = nm_json_parse(d, strlen(d), &err);
    ASSERT_NOT_NULL(rt);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(rt, "s")), "a\xEF\xBF\xBD"
                                                     "b");
    nm_json_free(rt);
    free(d);
    nm_json_free(o);
}

/* The replacement is per ill-formed maximal subpart (Unicode 15
 * §3.9): the bytes that still formed a valid prefix collapse to one
 * U+FFFD, and every following stray byte is its own. */
static void test_json_dump_replacement_subparts(void)
{
    static const struct
    {
        const char *in;
        const char *want;
    } cases[] = {
        /* truncated 3-byte: E1 80 is a valid prefix -> one */
        { "\xE1\x80", "\xEF\xBF\xBD" },
        /* truncated 2-byte lead alone */
        { "\xC2", "\xEF\xBF\xBD" },
        /* overlong E0 80: E0 is not a prefix, 80/AF are strays */
        { "\xE0\x80\xAF", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD" },
        /* CESU-8 surrogate ED A0: ED cannot take A0, then two strays */
        { "\xED\xA0\xBD", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD" },
        /* lead past U+10FFFF: four strays */
        { "\xF5\x80\x80\x80",
          "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD" },
        /* bad continuation stops the subpart; the ASCII byte survives */
        { "\xE1\x41", "\xEF\xBF\xBD\x41" },
        /* valid bytes around a bad byte stay byte-exact */
        { "ok\x80"
          "ok",
          "ok\xEF\xBF\xBD"
          "ok" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *d = dump_one_string(cases[i].in);
        ASSERT_NOT_NULL(d);
        size_t n = strlen(d);
        ASSERT_TRUE(n >= 2 && d[0] == '"' && d[n - 1] == '"');
        /* Whatever came out is valid UTF-8 by construction: parse the
         * repaired text before the assert below mutates it. */
        const char *err = NULL;
        NmJson *rt = nm_json_parse(d, n, &err);
        ASSERT_NOT_NULL(rt);
        nm_json_free(rt);
        d[n - 1] = '\0'; /* strip the closing quote; body is unescaped */
        ASSERT_STR_EQ(d + 1, cases[i].want);
        free(d);
    }
}

/* Well-formed bytes are the value, not something to repair: 2-, 3-
 * and 4-byte sequences ride through byte-exact. */
static void test_json_dump_keeps_valid_utf8(void)
{
    const char *in = "caf\xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80";
    char *d = dump_one_string(in);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d,
                  "\"caf\xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80\"");
    free(d);
}

/* An object key goes through the same escaping as a value, so a bad
 * key cannot poison the document either. */
static void test_json_dump_replaces_invalid_key(void)
{
    NmJson *o = nm_json_new_object();
    nm_json_set(o, "k\x80", nm_json_new_number(1));
    char *d = nm_json_dump(o);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "{\"k\xEF\xBF\xBD\":1}");
    free(d);
    nm_json_free(o);
}

/* NaN and ±infinity have no JSON spelling; the writer substitutes
 * null (as cJSON and JSON.stringify do) so the text stays parseable. */
static void test_json_dump_nonfinite_is_null(void)
{
    NmJson *arr = nm_json_new_array();
    nm_json_push(arr, nm_json_new_number(INFINITY));
    nm_json_push(arr, nm_json_new_number(-INFINITY));
    nm_json_push(arr, nm_json_new_number(NAN));
    char *d = nm_json_dump(arr);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "[null,null,null]");
    free(d);
    nm_json_free(arr);
}

/* A double past the long long range must not be cast to long long
 * (undefined; UBSan traps) and must still serialize as a number. */
static void test_json_dump_large_number_is_valid_json(void)
{
    NmJson *v = nm_json_new_number(1e19);
    char *d = nm_json_dump(v);
    ASSERT_NOT_NULL(d);
    const char *err = NULL;
    NmJson *rt = nm_json_parse(d, strlen(d), &err);
    ASSERT_NOT_NULL(rt);
    ASSERT_DBL_EQ(nm_json_num(rt), 1e19);
    nm_json_free(rt);
    free(d);
    nm_json_free(v);

    /* Inside the range the integer spelling is kept (2^53). */
    NmJson *w = nm_json_new_number(9007199254740992.0);
    char *dw = nm_json_dump(w);
    ASSERT_STR_EQ(dw, "9007199254740992");
    free(dw);
    nm_json_free(w);
}

/* Maximum value fidelity: whatever a double is handed, the text must
 * parse back to the bit-identical double (strtod round trip). The
 * shortest %g precision is kept, so 0.1 stays "0.1" and only a value
 * that needs it grows to 17 digits. */
static void test_json_dump_number_roundtrip_fidelity(void)
{
    static const double nums[] = {
        0.1,
        1.0 / 3.0,
        2.0 / 3.0,
        1.0 / 7.0,
        0.30000000000000004,
        3.141592653589793,
        2.718281828459045,
        123456789.123456789,
        1e20,
        -1e20,
        1e19,
        -1e19,
        1e-300,
        -1e-300,
        9007199254740992.0,
        9007199254740993.0,
        DBL_MAX,
        -DBL_MAX,
        DBL_MIN,
        2.2250738585072014e-308,
        4.9406564584124654e-324, /* the smallest denormal */
    };
    for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++) {
        NmJson *v = nm_json_new_number(nums[i]);
        char *d = nm_json_dump(v);
        ASSERT_NOT_NULL(d);
        const char *err = NULL;
        NmJson *rt = nm_json_parse(d, strlen(d), &err);
        ASSERT_NOT_NULL(rt);
        double back = nm_json_num(rt);
        ASSERT_TRUE(memcmp(&back, &nums[i], sizeof(double)) == 0);
        nm_json_free(rt);
        free(d);
        nm_json_free(v);
    }
}

/* The readable spellings are chosen deliberately, not by accident of
 * %g: no trailing ".0" on a whole number, "-0" keeps its sign (a
 * valid RFC 8259 number), and %.15g..%.17g keep the shortest form. */
static void test_json_dump_number_text(void)
{
    static const struct
    {
        double in;
        const char *want;
    } cases[] = {
        { 0.0, "0" },
        { -0.0, "-0" },
        { 1.0, "1" },
        { 1.5, "1.5" },
        { 0.1, "0.1" },
        { 1.0 / 3.0, "0.3333333333333333" },
        { 1e20, "1e+20" },
        { 1e-300, "1e-300" },
        { 9007199254740992.0, "9007199254740992" },
        { DBL_MAX, "1.7976931348623157e+308" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        NmJson *v = nm_json_new_number(cases[i].in);
        char *d = nm_json_dump(v);
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d, cases[i].want);
        free(d);
        nm_json_free(v);
    }
}

/* Doubles arrive from the wire (temperature, timestamps) and leave
 * through a request body; the two directions must agree, so a dump
 * must survive the strict reader and come back bit-exact. */
static void test_json_dump_number_wire_roundtrip(void)
{
    NmJson *o = nm_json_new_object();
    nm_json_set(o, "temperature", nm_json_new_number(0.7));
    nm_json_set(o, "top_p", nm_json_new_number(0.95));
    nm_json_set(o, "t", nm_json_new_number(1726092000.123456));
    char *d = nm_json_dump(o);
    ASSERT_NOT_NULL(d);
    const char *err = NULL;
    NmJson *rt = nm_json_parse(d, strlen(d), &err);
    ASSERT_NOT_NULL(rt);
    double temp = nm_json_num(nm_json_get(rt, "temperature"));
    double top_p = nm_json_num(nm_json_get(rt, "top_p"));
    double t = nm_json_num(nm_json_get(rt, "t"));
    double temp0 = 0.7, top_p0 = 0.95, t0 = 1726092000.123456;
    ASSERT_TRUE(memcmp(&temp, &temp0, sizeof(double)) == 0);
    ASSERT_TRUE(memcmp(&top_p, &top_p0, sizeof(double)) == 0);
    ASSERT_TRUE(memcmp(&t, &t0, sizeof(double)) == 0);
    nm_json_free(rt);
    free(d);
    nm_json_free(o);
}

/* Dump one number and copy the text into a fixed buffer (so the test
 * owns nothing to leak when an ASSERT returns early). */
static void dump_number_into(char *buf, size_t cap, double d)
{
    NmJson *v = nm_json_new_number(d);
    char *s = nm_json_dump(v);
    snprintf(buf, cap, "%s", s ? s : "(null)");
    free(s);
    nm_json_free(v);
}

/* nevermore may be localized later (gettext calls setlocale(LC_ALL,
 * "") at startup), and any locale but the C one is free to use ','
 * as the decimal point: strtod("0.1") then stops at the '.' and
 * returns 0, while snprintf writes "0,1", which is not JSON at all.
 * The wire must not move because of LC_NUMERIC — the reader keeps
 * reading C-locale JSON and the writer keeps emitting it.
 *
 * Skips when the box has no locale that redefines the decimal point
 * (Windows CI): the property under test needs one, and a silent pass
 * would be worse than a named skip. */
static void test_json_number_locale_independent(void)
{
    static const char *cands[] = {
        /* POSIX names (glibc, macOS) */
        "de_DE.utf8",
        "de_DE.UTF-8",
        "de_DE",
        "fr_FR.utf8",
        "fr_FR",
        /* Windows (UCRT / Wine) */
        "de-DE",
        "fr-FR",
        "German_Germany.1252",
    };
    char dp[16] = "";
    int switched = 0;
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (!setlocale(LC_NUMERIC, cands[i]))
            continue;
        const char *p = localeconv()->decimal_point;
        if (p && *p && !(p[0] == '.' && p[1] == '\0')) {
            snprintf(dp, sizeof(dp), "%s", p);
            switched = 1;
            break;
        }
        setlocale(LC_NUMERIC, "C"); /* a C-like locale: try the next */
    }
    if (!switched) {
        printf("  SKIP: no locale with a non-'.' decimal point\n");
        return;
    }

    /* Capture every result under the foreign locale, then restore
     * before the ASSERTs (they return early and would otherwise leak
     * the locale into the other tests). */
    char loc01[64], loc13[64], locexp[64], locneg0[64];
    dump_number_into(loc01, sizeof(loc01), 0.1);
    dump_number_into(loc13, sizeof(loc13), 1.0 / 3.0);
    dump_number_into(locexp, sizeof(locexp), 1e20);
    dump_number_into(locneg0, sizeof(locneg0), -0.0);

    const char *str = "{\"a\":0.1,\"b\":1e20,\"c\":-0.0}";
    const char *err = NULL;
    NmJson *doc = nm_json_parse(str, strlen(str), &err);
    int parsed = 0, a_ok = 0, b_ok = 0, c_ok = 0;
    if (doc) {
        double want_a = 0.1, want_b = 1e20;
        double a = nm_json_num(nm_json_get(doc, "a"));
        double b = nm_json_num(nm_json_get(doc, "b"));
        double c = nm_json_num(nm_json_get(doc, "c"));
        a_ok = memcmp(&a, &want_a, sizeof(double)) == 0;
        b_ok = memcmp(&b, &want_b, sizeof(double)) == 0;
        c_ok = signbit(c) && c == 0.0; /* -0 keeps its sign */
        parsed = 1;
    }

    setlocale(LC_NUMERIC, "C"); /* restore before any ASSERT */
    char c01[64];
    dump_number_into(c01, sizeof(c01), 0.1);

    /* The chosen locale really is a different one. */
    ASSERT_TRUE(dp[0] != '.' || dp[1] != '\0');
    ASSERT_TRUE(parsed);
    ASSERT_TRUE(a_ok);
    ASSERT_TRUE(b_ok);
    ASSERT_TRUE(c_ok);
    /* Dumped text: C-locale JSON, not the locale's spelling. */
    ASSERT_STR_EQ(loc01, "0.1");
    ASSERT_STR_EQ(loc13, "0.3333333333333333");
    ASSERT_STR_EQ(locexp, "1e+20");
    ASSERT_STR_EQ(locneg0, "-0");
    /* ...and byte-identical to the C locale's output: the wire does not
     * move with LC_NUMERIC. */
    ASSERT_STR_EQ(c01, loc01);
    nm_json_free(doc);
}

/* The raw node: pre-serialized JSON embedded VERBATIM at dump time,
 * with BORROWED bytes — the seam that keeps a multi-megabyte image
 * content part from being copied (and re-escaped) per round. The
 * contract is the caller's: base64 is JSON-escape-free by alphabet,
 * which is why verbatim is safe for the image part. */
static void test_json_raw_node_verbatim(void)
{
    /* The exact image content part the composer embeds. */
    static const char part[] =
        "{\"type\":\"image_url\",\"image_url\":{\"url\":"
        "\"data:image/png;base64,iVBORw0KGgo=\"}}";

    /* Standalone: the dump IS the bytes. */
    NmJson *r = nm_json_new_raw(part, sizeof(part) - 1);
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(nm_json_type(r), NM_JSON_RAW);
    char *d = nm_json_dump(r);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, part);
    free(d);
    nm_json_free(r);

    /* Inside a larger document (the content-parts array): the bytes are
     * embedded as-is, and the whole text re-parses to the same value. */
    NmJson *arr = nm_json_new_array();
    nm_json_push(arr, nm_json_new_raw(part, sizeof(part) - 1));
    char *da = nm_json_dump(arr);
    ASSERT_NOT_NULL(da);
    ASSERT_STR_EQ(da, "[{\"type\":\"image_url\",\"image_url\":{\"url\":"
                      "\"data:image/png;base64,iVBORw0KGgo=\"}}]");
    const char *err = NULL;
    NmJson *rt = nm_json_parse(da, strlen(da), &err);
    ASSERT_NOT_NULL(rt);
    ASSERT_STR_EQ(nm_json_str(nm_json_get(nm_json_get(nm_json_at(rt, 0),
                                                      "image_url"),
                                          "url")),
                  "data:image/png;base64,iVBORw0KGgo=");
    nm_json_free(rt);
    free(da);
    nm_json_free(arr);
}

/* Verbatim means verbatim: a string node escapes, a raw node does not.
 * The builder vouches for the text, so a '"' inside a raw node rides
 * out raw (and would be the caller's bug, not the writer's). */
static void test_json_raw_node_is_not_escaped(void)
{
    NmJson *o = nm_json_new_object();
    nm_json_set(o, "content", nm_json_new_string("a\"b"));
    char *escaped = nm_json_dump(o);
    ASSERT_NOT_NULL(escaped);
    ASSERT_STR_EQ(escaped, "{\"content\":\"a\\\"b\"}");
    free(escaped);
    nm_json_free(o);

    /* A raw node replaces the value slot wholesale: the caller's bytes
     * are the value's serialization. */
    NmJson *o2 = nm_json_new_object();
    nm_json_set(o2, "content", nm_json_new_raw("\"a\\\"b\"", 6));
    char *raw = nm_json_dump(o2);
    ASSERT_NOT_NULL(raw);
    ASSERT_STR_EQ(raw, "{\"content\":\"a\\\"b\"}");
    free(raw);
    nm_json_free(o2);
}

/* Zero-length raw text is a legal (if useless) node: it dumps as
 * nothing, never as a NULL dereference. */
static void test_json_raw_node_empty(void)
{
    NmJson *arr = nm_json_new_array();
    nm_json_push(arr, nm_json_new_raw("", 0));
    nm_json_push(arr, nm_json_new_raw(NULL, 0));
    char *d = nm_json_dump(arr);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "[,]");
    free(d);
    nm_json_free(arr);
}

/* A raw node grafted into a built tree keeps its BORROWED text: the
 * graft is by pointer (a heap-owned node is not cloned), so the
 * document reads the caller's bytes at dump time — a copy would make
 * the mutation below invisible. */
static void test_json_raw_node_borrows_the_bytes(void)
{
    char json[16];
    snprintf(json, sizeof(json), "{\"n\":1}");
    NmJson *doc = nm_json_new_object();
    nm_json_set(doc, "part", nm_json_new_raw(json, strlen(json)));
    json[2] = 'm'; /* the caller's buffer is still the one dumped */
    char *d = nm_json_dump(doc);
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d, "{\"part\":{\"m\":1}}");
    free(d);
    nm_json_free(doc);
}

/* The KEPT parse: only the named members are built, the rest is
 * scanned and dropped. The model catalog document is the reason: 230
 * providers, two of them ours. */
static void test_json_kept_parse_keeps_only_the_named_members(void)
{
    const char *err = NULL;
    const char *s = "{\"ours\":{\"models\":{\"m1\":{\"limit\":{\"context\":10}}}},"
                    "\"theirs\":{\"models\":{\"m2\":{\"limit\":{\"context\":20}}}}}";
    const char *keys[] = { "ours" };
    NmJson *v = nm_json_parse_kept(s, strlen(s), keys, 1, &err);
    ASSERT_NOT_NULL(v);
    ASSERT_EQ(nm_json_type(v), NM_JSON_OBJECT);
    /* One member, not two. */
    ASSERT_EQ(nm_json_len(v), 1);
    ASSERT_NOT_NULL(nm_json_get(v, "ours"));
    ASSERT_NULL(nm_json_get(v, "theirs"));
    /* The kept member is a full tree, not a stub. */
    NmJson *m = nm_json_get(nm_json_get(v, "ours"), "models");
    ASSERT_NOT_NULL(m);
    ASSERT_DBL_EQ(nm_json_num(nm_json_get(nm_json_get(nm_json_get(m, "m1"),
                                                      "limit"),
                                          "context")),
                  10);
    nm_json_free(v);
}

/* The skipped member's bulk is scanned, not built: a document whose
 * unwanted half is a megabyte of text must not become a tree (the
 * catalog document is 5.9 MB, and building it whole is ~50 MB). */
static void test_json_kept_parse_skips_the_bulk(void)
{
    size_t cap = 200000;
    char *s = malloc(cap);
    ASSERT_NOT_NULL(s);
    const char *head = "{\"ours\":{\"v\":1},\"bulk\":\"";
    const char *tail = "\"}";
    size_t n = strlen(head);
    memcpy(s, head, n);
    size_t bulk = cap - n - strlen(tail) - 1;
    memset(s + n, 'x', bulk);
    n += bulk;
    memcpy(s + n, tail, strlen(tail));
    n += strlen(tail);
    s[n] = 0;
    const char *err = NULL;
    const char *keys[] = { "ours" };
    NmJson *v = nm_json_parse_kept(s, n, keys, 1, &err);
    ASSERT_NOT_NULL(v);
    ASSERT_EQ(nm_json_len(v), 1);
    ASSERT_DBL_EQ(nm_json_num(nm_json_get(nm_json_get(v, "ours"), "v")), 1);
    ASSERT_NULL(nm_json_get(v, "bulk"));
    nm_json_free(v);
    free(s);
}

/* The skipper holds the STRUCTURE: a truncated document is refused,
 * not half-read. A malformed value inside a skipped member stops the
 * parse like any other. */
static void test_json_kept_parse_rejects_malformed(void)
{
    const char *err = NULL;
    const char *keys[] = { "ours" };
    const char *truncated = "{\"ours\":{\"v\":1},\"bulk\":{\"a\":[1,2,";
    ASSERT_NULL(nm_json_parse_kept(truncated, strlen(truncated), keys, 1,
                                   &err));
    ASSERT_NOT_NULL(err);
    const char *bad_escape = "{\"ours\":{\"v\":1},\"bulk\":\"a\\q\"}";
    ASSERT_NULL(nm_json_parse_kept(bad_escape, strlen(bad_escape), keys, 1,
                                   &err));
    ASSERT_NOT_NULL(err);
    /* A trailing garbage tail is refused too (the whole parse does). */
    const char *trailing = "{\"ours\":{\"v\":1}} x";
    ASSERT_NULL(nm_json_parse_kept(trailing, strlen(trailing), keys, 1,
                                   &err));
    ASSERT_NOT_NULL(err);
}

/* No keep set = keep everything: that is the whole parse. */
static void test_json_kept_parse_without_keys_keeps_everything(void)
{
    const char *err = NULL;
    const char *s = "{\"a\":1,\"b\":2}";
    NmJson *v = nm_json_parse_kept(s, strlen(s), NULL, 0, &err);
    ASSERT_NOT_NULL(v);
    ASSERT_EQ(nm_json_len(v), 2);
    ASSERT_DBL_EQ(nm_json_num(nm_json_get(v, "b")), 2);
    nm_json_free(v);
}

/* The append seam: one caller-owned buffer across dumps — the same
 * bytes three fresh nm_json_dump calls would produce, glued, with the
 * allocation grown geometrically and never shrunk (reuse, not a dump
 * per element). */
static void test_json_dump_append_accumulates_and_reuses(void)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;

    NmJson *o = nm_json_new_object();
    nm_json_set(o, "type", nm_json_new_string("reasoning.encrypted"));
    NmJson *str = nm_json_new_string("sig");
    NmJson *arr = nm_json_new_array();
    nm_json_push(arr, nm_json_new_number(1));
    nm_json_push(arr, nm_json_new_number(2));

    char *d_o = nm_json_dump(o);
    char *d_str = nm_json_dump(str);
    char *d_arr = nm_json_dump(arr);
    ASSERT_NOT_NULL(d_o);
    ASSERT_NOT_NULL(d_str);
    ASSERT_NOT_NULL(d_arr);

    ASSERT_TRUE(nm_json_dump_append(o, &buf, &len, &cap));
    size_t cap_after_first = cap;
    ASSERT_TRUE(cap_after_first > 0);
    ASSERT_EQ(len, strlen(d_o));
    ASSERT_STR_EQ(buf, d_o);

    ASSERT_TRUE(nm_json_dump_append(str, &buf, &len, &cap));
    ASSERT_TRUE(cap >= cap_after_first); /* reuse: the cap never shrinks */
    size_t cap_after_second = cap;
    ASSERT_TRUE(nm_json_dump_append(arr, &buf, &len, &cap));
    ASSERT_TRUE(cap >= cap_after_second);

    size_t glued_cap = strlen(d_o) + strlen(d_str) + strlen(d_arr) + 1;
    char *glued = malloc(glued_cap);
    ASSERT_NOT_NULL(glued);
    snprintf(glued, glued_cap, "%s%s%s", d_o, d_str, d_arr);
    ASSERT_STR_EQ(buf, glued);
    ASSERT_EQ(len, strlen(glued));

    /* A second append after a big one still works on the same buffer. */
    NmJson *big = nm_json_new_string("");
    char *big_bytes = malloc(4096);
    ASSERT_NOT_NULL(big_bytes);
    memset(big_bytes, 'x', 4000);
    big_bytes[4000] = 0;
    nm_json_free(big);
    big = nm_json_new_string(big_bytes);
    ASSERT_TRUE(nm_json_dump_append(big, &buf, &len, &cap));
    ASSERT_EQ(len, strlen(glued) + 4002);
    ASSERT_TRUE(strncmp(buf, glued, strlen(glued)) == 0);
    ASSERT_EQ(buf[len], '\0');
    ASSERT_TRUE(strstr(buf, "xxxx") != NULL);

    free(big_bytes);
    free(glued);
    free(d_o);
    free(d_str);
    free(d_arr);
    nm_json_free(o);
    nm_json_free(str);
    nm_json_free(arr);
    nm_json_free(big);
    free(buf);
}

/* nm_json_pretty: the reader-facing reflow. No parse, no validation. */
static char *pretty(const char *s, size_t max_out, size_t *plen, int *trunc)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;
    int t = nm_json_pretty(s, strlen(s), max_out, &buf, &len, &cap);
    if (trunc)
        *trunc = t;
    char *r = strdup(buf ? buf : "");
    if (plen)
        *plen = len;
    free(buf);
    return r;
}

static void test_json_pretty_shapes(void)
{
    char *s = pretty("{\"a\":1}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": 1\n}");
    free(s);

    s = pretty("{\"a\":[1,2,{}],\"b\":\"x, y\\n\"}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n"
                     "  \"a\": [\n"
                     "    1,\n"
                     "    2,\n"
                     "    {}\n"
                     "  ],\n"
                     "  \"b\": \"x, y\\n\"\n"
                     "}");
    free(s);

    s = pretty("[]", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "[]");
    free(s);

    s = pretty("{}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{}");
    free(s);

    s = pretty("  {  \"a\" : 1 }  ", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": 1\n}");
    free(s);

    /* Idempotent: reflowing the reflow is byte-identical. */
    s = pretty("{\n  \"a\": 1\n}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": 1\n}");
    free(s);

    /* A quote inside a string is content, not structure; escapes are
     * copied byte-exact. */
    s = pretty("{\"a\":\"b\\\"c\"}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": \"b\\\"c\"\n}");
    free(s);

    /* Not JSON: non-structure bytes are copied as they come and
     * whitespace outside strings is dropped, with no failure. */
    s = pretty("not json", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "notjson");
    free(s);

    s = pretty("{\"a\":tru}", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": tru\n}");
    free(s);

    /* Truncated input: structural only, no crash. */
    s = pretty("{\"a\":", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "{\n  \"a\": ");
    free(s);

    /* Empty input is no output. */
    s = pretty("", 0, NULL, NULL);
    ASSERT_STR_EQ(s, "");
    free(s);
}

static void test_json_pretty_caps_and_append(void)
{
    char src[1024];
    size_t off = 0;
    off += (size_t)snprintf(src + off, sizeof(src) - off, "[");
    for (int i = 0; i < 40; i++)
        off += (size_t)snprintf(src + off, sizeof(src) - off, "%s%d",
                                i ? "," : "", i);
    snprintf(src + off, sizeof(src) - off, "]");

    size_t len = 0;
    int trunc = 0;
    char *full = pretty(src, 0, &len, &trunc);
    ASSERT_EQ(trunc, 0);
    ASSERT_EQ(len, strlen(full));
    ASSERT_EQ(strncmp(full, "[\n  0,\n  1,\n  2,", 15), 0);
    free(full);

    /* A cap stops mid-stream and says so; the bytes are a prefix of the
     * uncapped reflow. */
    char *part = pretty(src, 20, &len, &trunc);
    ASSERT_EQ(trunc, 1);
    ASSERT_EQ(len, 20);
    full = pretty(src, 0, NULL, NULL);
    ASSERT_EQ(strncmp(part, full, 20), 0);
    free(part);
    free(full);

    /* Appends onto a caller-owned buffer that already holds bytes. */
    char *buf = malloc(8);
    ASSERT_NOT_NULL(buf);
    buf[0] = 'X';
    buf[1] = '\0';
    size_t blen = 1, bcap = 8;
    ASSERT_EQ(nm_json_pretty("{}", 2, 0, &buf, &blen, &bcap), 0);
    ASSERT_EQ(blen, 3);
    ASSERT_STR_EQ(buf, "X{}");
    free(buf);
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    printf("test_json:\n");
    RUN_TEST(test_json_parse_object);
    RUN_TEST(test_json_parse_sse_delta_shape);
    RUN_TEST(test_json_parse_escapes_and_unicode);
    RUN_TEST(test_json_parse_surrogate_pairs);
    RUN_TEST(test_json_parse_rejects_lone_surrogates);
    RUN_TEST(test_json_parse_rejects_garbage);
    RUN_TEST(test_json_parse_rejects_invalid_utf8);
    RUN_TEST(test_json_parse_rejects_raw_control);
    RUN_TEST(test_json_parse_accepts_valid_multibyte);
    RUN_TEST(test_json_parse_rejects_trailing);
    RUN_TEST(test_json_parse_rejects_bad_numbers);
    RUN_TEST(test_json_parse_rejects_number_overflow);
    RUN_TEST(test_json_parse_accepts_valid_numbers);
    RUN_TEST(test_json_roundtrip);
    RUN_TEST(test_json_build_messages_array);
    RUN_TEST(test_json_dump_replaces_invalid_utf8);
    RUN_TEST(test_json_dump_replacement_subparts);
    RUN_TEST(test_json_dump_keeps_valid_utf8);
    RUN_TEST(test_json_dump_replaces_invalid_key);
    RUN_TEST(test_json_dump_nonfinite_is_null);
    RUN_TEST(test_json_dump_large_number_is_valid_json);
    RUN_TEST(test_json_dump_number_roundtrip_fidelity);
    RUN_TEST(test_json_dump_number_text);
    RUN_TEST(test_json_dump_number_wire_roundtrip);
    RUN_TEST(test_json_number_locale_independent);
    RUN_TEST(test_json_raw_node_verbatim);
    RUN_TEST(test_json_raw_node_is_not_escaped);
    RUN_TEST(test_json_raw_node_empty);
    RUN_TEST(test_json_raw_node_borrows_the_bytes);
    RUN_TEST(test_json_kept_parse_keeps_only_the_named_members);
    RUN_TEST(test_json_kept_parse_skips_the_bulk);
    RUN_TEST(test_json_kept_parse_rejects_malformed);
    RUN_TEST(test_json_kept_parse_without_keys_keeps_everything);
    RUN_TEST(test_json_dump_append_accumulates_and_reuses);
    RUN_TEST(test_json_pretty_shapes);
    RUN_TEST(test_json_pretty_caps_and_append);
    TEST_SUMMARY();
}
