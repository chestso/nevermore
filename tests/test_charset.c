/* test_charset.c - pure charset resolution and UTF-8 normalization.
 * No network, no config: canned strings only. */

#include "charset.h"
#include "strbuf.h"

#include <stdlib.h>
#include <string.h>

#include "test_helpers.h"

static char *dec(const char *src, size_t len, const char *label)
{
    NmStrBuf o = { 0 };
    if (nm_charset_decode(src, len, label, &o) != 0) {
        nm_strbuf_free(&o);
        return NULL;
    }
    char *r = o.p ? strdup(o.p) : strdup("");
    nm_strbuf_free(&o);
    return r;
}

static void test_charset_content_type_parser(void)
{
    char lab[32];
    ASSERT_EQ(nm_charset_from_content_type("text/html; charset=ISO-8859-1",
                                           lab, sizeof(lab)),
              1);
    ASSERT_STR_EQ(lab, "iso-8859-1");
    ASSERT_EQ(nm_charset_from_content_type("text/html; Charset = \"UTF-8\"",
                                           lab, sizeof(lab)),
              1);
    ASSERT_STR_EQ(lab, "utf-8");
    ASSERT_EQ(nm_charset_from_content_type(
                  "text/html; foo=bar; charset=windows-1252; x=1", lab,
                  sizeof(lab)),
              1);
    ASSERT_STR_EQ(lab, "windows-1252");
    ASSERT_EQ(nm_charset_from_content_type("text/html; charset=", lab,
                                           sizeof(lab)),
              0);
    ASSERT_EQ(nm_charset_from_content_type("text/html; xcharset=utf-8", lab,
                                           sizeof(lab)),
              0);
    ASSERT_EQ(nm_charset_from_content_type("text/html", lab, sizeof(lab)),
              0);
    ASSERT_EQ(nm_charset_from_content_type(NULL, lab, sizeof(lab)), 0);
}

static void test_charset_bom_and_sniff(void)
{
    char lab[32];
    ASSERT_EQ(nm_charset_bom("\xEF\xBB\xBFx", 4, lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "utf-8");
    ASSERT_EQ(nm_charset_bom("\xFF\xFEx", 3, lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "utf-16le");
    ASSERT_EQ(nm_charset_bom("\xFE\xFFx", 3, lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "utf-16be");
    ASSERT_EQ(nm_charset_bom("plain", 5, lab, sizeof(lab)), 0);

    const char *m1 = "<html><head><meta charset=\"ISO-8859-1\"></head>";
    ASSERT_EQ(nm_charset_sniff_html(m1, strlen(m1), lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "iso-8859-1");

    const char *m2 = "<meta http-equiv=\"Content-Type\" "
                     "content=\"text/html; charset=windows-1252\">";
    ASSERT_EQ(nm_charset_sniff_html(m2, strlen(m2), lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "windows-1252");

    const char *m3 = "<meta name=\"x\" content=\"nope\"><meta charset=utf-8>";
    ASSERT_EQ(nm_charset_sniff_html(m3, strlen(m3), lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "utf-8");

    const char *m4 = "<metadata charset=\"bad\">";
    ASSERT_EQ(nm_charset_sniff_html(m4, strlen(m4), lab, sizeof(lab)), 0);

    /* Past the 1024-byte sniff window. */
    char big[2048];
    memset(big, ' ', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    memcpy(big + 1500, "<meta charset=\"windows-1252\">", 29);
    ASSERT_EQ(nm_charset_sniff_html(big, 1600, lab, sizeof(lab)), 0);
}

static void test_charset_precedence(void)
{
    char lab[32];
    const char *bom = "\xEF\xBB\xBF<meta charset=windows-1252>";
    nm_charset_for_body("text/html; charset=iso-8859-1", 1, bom, strlen(bom),
                        lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");

    const char *meta = "<meta charset=windows-1252>";
    nm_charset_for_body("text/html; charset=iso-8859-1", 1, meta,
                        strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "iso-8859-1");

    nm_charset_for_body(NULL, 1, meta, strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "windows-1252");

    nm_charset_for_body(NULL, 0, meta, strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");
}

static void test_charset_decode_utf8(void)
{
    char *s = dec("h\xC3\xA9", 3, "utf-8");
    ASSERT_STR_EQ(s, "h\xC3\xA9");
    free(s);

    /* BOM stripped; valid bytes kept. */
    s = dec("\xEF\xBB\xBFok", 5, "utf-8");
    ASSERT_STR_EQ(s, "ok");
    free(s);

    /* Malformed input becomes U+FFFD. */
    s = dec("a\xFF"
            "b",
            3, "utf-8");
    ASSERT_STR_EQ(s, "a\xEF\xBF\xBD"
                     "b");
    free(s);

    s = dec("\xE2\x82", 2, "utf-8");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);

    /* Unknown labels fall back to UTF-8 sanitization. */
    s = dec("a\xE9", 2, "x-made-up");
    ASSERT_STR_EQ(s, "a\xEF\xBF\xBD");
    free(s);
}

static void test_charset_decode_legacy(void)
{
    char *s = dec("caf\xE9 \x80 \x99", 8, "windows-1252");
    ASSERT_STR_EQ(s, "caf\xC3\xA9 \xE2\x82\xAC \xE2\x84\xA2");
    free(s);

    /* ISO-8859-1 uses the HTML C1 mapping (windows-1252). */
    s = dec("\xE9\x80", 2, "iso-8859-1");
    ASSERT_STR_EQ(s, "\xC3\xA9\xE2\x82\xAC");
    free(s);

    /* Undefined windows-1252 slots map to their C1 codepoint. */
    s = dec("\x81", 1, "windows-1252");
    ASSERT_STR_EQ(s, "\xC2\x81");
    free(s);

    s = dec("a\xE9", 2, "us-ascii");
    ASSERT_STR_EQ(s, "a\xEF\xBF\xBD");
    free(s);
}

static void test_charset_decode_utf16(void)
{
    const char le[] = "\xFF\xFEh\0i\0";
    char *s = dec(le, sizeof(le) - 1, "utf-16le");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    const char be[] = "\xFE\xFF\0h\0i";
    s = dec(be, sizeof(be) - 1, "utf-16be");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* Label utf-16 follows the BOM; a surrogate pair decodes. */
    const char pair[] = "\xFE\xFF\xD8\x3D\xDE\x00";
    s = dec(pair, sizeof(pair) - 1, "utf-16");
    ASSERT_STR_EQ(s, "\xF0\x9F\x98\x80");
    free(s);

    /* Unpaired surrogate and odd trailing byte -> U+FFFD. */
    const char bad[] = "\xFF\xFE\x00\xD8x";
    s = dec(bad, sizeof(bad) - 1, "utf-16le");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\xEF\xBF\xBD");
    free(s);

    s = dec("", 0, "utf-8");
    ASSERT_STR_EQ(s, "");
    free(s);
}

/* Pages spell the same charset many ways. The alias table resolves the
 * common ones before the decoder or the support predicate looks, so
 * "latin1" and "ISO_8859-1" are one label, and a Shift_JIS alias lands
 * on the one shift_jis spelling the "unsupported" note can name. */
static void test_charset_label_aliases(void)
{
    char *s = dec("caf\xE9", 4, "latin1");
    ASSERT_STR_EQ(s, "caf\xC3\xA9");
    free(s);

    s = dec("caf\xE9", 4, "CP1252");
    ASSERT_STR_EQ(s, "caf\xC3\xA9");
    free(s);

    s = dec("caf\xE9", 4, "ISO_8859-1");
    ASSERT_STR_EQ(s, "caf\xC3\xA9");
    free(s);

    /* UTF-16 aliases decode as UTF-16, BOM or not. */
    const char le[] = "\xFF\xFEh\0i\0";
    s = dec(le, sizeof(le) - 1, "ucs-2");
    ASSERT_STR_EQ(s, "hi");
    free(s);
    s = dec(le, sizeof(le) - 1, "UTF16LE");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* Unsupported aliases resolve to their unsupported charset: the
     * bytes are UTF-8-sanitized, and the predicate still says no. */
    s = dec("a\xE9", 2, "gbk");
    ASSERT_STR_EQ(s, "a\xEF\xBF\xBD");
    free(s);
    ASSERT_EQ(nm_charset_supported("gbk"), 0);
    ASSERT_EQ(nm_charset_supported("SJIS"), 0);
    ASSERT_EQ(nm_charset_supported("SHIFT-JIS"), 0);
    ASSERT_EQ(nm_charset_supported("MS932"), 0);
    ASSERT_EQ(nm_charset_supported("cp932"), 0);
    ASSERT_EQ(nm_charset_supported("euc-jp"), 0);
    ASSERT_EQ(nm_charset_supported("koi8r"), 0);

    /* Supported aliases answer yes. */
    ASSERT_EQ(nm_charset_supported("latin1"), 1);
    ASSERT_EQ(nm_charset_supported("LATIN-1"), 1);
    ASSERT_EQ(nm_charset_supported("cp1252"), 1);
    ASSERT_EQ(nm_charset_supported("iso_8859-1"), 1);
    ASSERT_EQ(nm_charset_supported("UCS-2"), 1);
    ASSERT_EQ(nm_charset_supported("ascii"), 1);

    /* An unknown label passes through untranslated. */
    ASSERT_EQ(nm_charset_supported("x-made-up"), 0);
}

/* Which labels the decoder actually speaks, so a caller can tell a
 * reader the page declared something it cannot read. The predicate and
 * the decoder normalize the label the same way. */
static void test_charset_supported(void)
{
    ASSERT_EQ(nm_charset_supported("utf-8"), 1);
    ASSERT_EQ(nm_charset_supported("UTF-8"), 1);
    ASSERT_EQ(nm_charset_supported("  utf8 "), 1);
    ASSERT_EQ(nm_charset_supported("utf-16"), 1);
    ASSERT_EQ(nm_charset_supported("utf-16le"), 1);
    ASSERT_EQ(nm_charset_supported("utf-16be"), 1);
    ASSERT_EQ(nm_charset_supported("windows-1252"), 1);
    ASSERT_EQ(nm_charset_supported("iso-8859-1"), 1);
    ASSERT_EQ(nm_charset_supported("latin1"), 1);
    ASSERT_EQ(nm_charset_supported("us-ascii"), 1);
    /* A NULL or empty label is the utf-8 default. */
    ASSERT_EQ(nm_charset_supported(NULL), 1);
    ASSERT_EQ(nm_charset_supported(""), 1);
    /* Everything else is UTF-8-sanitized, not decoded. */
    ASSERT_EQ(nm_charset_supported("shift_jis"), 0);
    ASSERT_EQ(nm_charset_supported("euc-jp"), 0);
    ASSERT_EQ(nm_charset_supported("gbk"), 0);
    ASSERT_EQ(nm_charset_supported("koi8-r"), 0);
    ASSERT_EQ(nm_charset_supported("x-made-up"), 0);
}

int main(void)
{
    printf("test_charset:\n");
    RUN_TEST(test_charset_content_type_parser);
    RUN_TEST(test_charset_bom_and_sniff);
    RUN_TEST(test_charset_precedence);
    RUN_TEST(test_charset_decode_utf8);
    RUN_TEST(test_charset_decode_legacy);
    RUN_TEST(test_charset_decode_utf16);
    RUN_TEST(test_charset_supported);
    RUN_TEST(test_charset_label_aliases);
    TEST_SUMMARY();
}
