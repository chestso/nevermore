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
    nm_charset_for_body("text/html; charset=iso-8859-1", 1, 0, bom, strlen(bom),
                        lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");

    const char *meta = "<meta charset=windows-1252>";
    nm_charset_for_body("text/html; charset=iso-8859-1", 1, 0, meta,
                        strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "iso-8859-1");

    nm_charset_for_body(NULL, 1, 0, meta, strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "windows-1252");

    nm_charset_for_body(NULL, 0, 0, meta, strlen(meta), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");

    /* An XML declaration is the markup's own word: sniffed for an XML
     * type, ignored for HTML (a stray PI in text/html), and beaten by
     * the HTTP charset (RFC 7303). */
    const char *xml = "<?xml version=\"1.0\" encoding=\"ISO-8859-2\"?><x/>";
    nm_charset_for_body("application/xml", 0, 1, xml, strlen(xml), lab,
                        sizeof(lab));
    ASSERT_STR_EQ(lab, "iso-8859-2");
    nm_charset_for_body("application/xml; charset=utf-8", 0, 1, xml,
                        strlen(xml), lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");
    nm_charset_for_body("text/html", 1, 0, xml, strlen(xml), lab,
                        sizeof(lab));
    ASSERT_STR_EQ(lab, "utf-8");
    /* XHTML: the declaration wins over a <meta> that contradicts it. */
    const char *xhtml =
        "<?xml version=\"1.0\" encoding=\"windows-1250\"?><meta charset=utf-8>";
    nm_charset_for_body("application/xhtml+xml", 1, 1, xhtml, strlen(xhtml),
                        lab, sizeof(lab));
    ASSERT_STR_EQ(lab, "windows-1250");
}

/* The XML declaration: quoted forms, the version-only declaration, a
 * declaration past the sniff window, and non-declarations. */
static void test_charset_sniff_xml(void)
{
    char lab[32];
    ASSERT_EQ(nm_charset_sniff_xml(
                  "<?xml version=\"1.0\" encoding=\"Shift_JIS\"?><a/>",
                  strlen("<?xml version=\"1.0\" encoding=\"Shift_JIS\"?><a/>"),
                  lab, sizeof(lab)),
              1);
    ASSERT_STR_EQ(lab, "shift_jis");

    const char *one = "<?xml version='1.0' encoding='ISO-8859-15'?>";
    ASSERT_EQ(nm_charset_sniff_xml(one, strlen(one), lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "iso-8859-15");

    /* encoding before version, and an unrelated pseudo-attribute. */
    const char *rev = "<?xml encoding=\"utf-8\" version=\"1.0\"?>";
    ASSERT_EQ(nm_charset_sniff_xml(rev, strlen(rev), lab, sizeof(lab)), 1);
    ASSERT_STR_EQ(lab, "utf-8");

    const char *plain = "<?xml version=\"1.0\"?><a/>";
    ASSERT_EQ(nm_charset_sniff_xml(plain, strlen(plain), lab, sizeof(lab)), 0);

    const char *none = "<a>no declaration</a>";
    ASSERT_EQ(nm_charset_sniff_xml(none, strlen(none), lab, sizeof(lab)), 0);

    const char *late = "<?xml version=\"1.0\" encoding=\"latin1\"?>";
    ASSERT_EQ(nm_charset_sniff_xml(late, 4, lab, sizeof(lab)), 0);

    /* Past the 1024-byte window. */
    char big[2048];
    memset(big, ' ', sizeof(big));
    memcpy(big + 1500, late, strlen(late));
    ASSERT_EQ(nm_charset_sniff_xml(big, sizeof(big), lab, sizeof(lab)), 0);

    /* A processing instruction that is not the XML declaration. */
    const char *pi = "<?xml-stylesheet href=\"x.css\"?>";
    ASSERT_EQ(nm_charset_sniff_xml(pi, strlen(pi), lab, sizeof(lab)), 0);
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
    s = dec("a\xE9", 2, "iso-2022-jp");
    ASSERT_STR_EQ(s, "a\xEF\xBF\xBD");
    free(s);
    ASSERT_EQ(nm_charset_supported("iso-2022-jp"), 0);

    /* The GBK/GB2312 spellings reach the one gb18030 decoder. */
    ASSERT_EQ(nm_charset_supported("gbk"), 1);
    ASSERT_EQ(nm_charset_supported("gb2312"), 1);
    s = dec("\xD6\xD0", 2, "gb2312");
    ASSERT_STR_EQ(s, "\xE4\xB8\xAD");
    free(s);

    /* EUC-JP spellings reach the one euc-jp decoder. */
    ASSERT_EQ(nm_charset_supported("EUC-JP"), 1);
    ASSERT_EQ(nm_charset_supported("ujis"), 1);
    s = dec("\xA4\xA2", 2, "EUCJP");
    ASSERT_STR_EQ(s, "\xE3\x81\x82");
    free(s);

    /* The Shift_JIS spellings all reach the one shift_jis decoder. */
    ASSERT_EQ(nm_charset_supported("SJIS"), 1);
    ASSERT_EQ(nm_charset_supported("SHIFT-JIS"), 1);
    ASSERT_EQ(nm_charset_supported("MS932"), 1);
    ASSERT_EQ(nm_charset_supported("cp932"), 1);

    /* Supported aliases answer yes — including the single-byte
     * spellings that resolve onto a generated table. */
    ASSERT_EQ(nm_charset_supported("latin1"), 1);
    ASSERT_EQ(nm_charset_supported("LATIN-1"), 1);
    ASSERT_EQ(nm_charset_supported("cp1252"), 1);
    ASSERT_EQ(nm_charset_supported("iso_8859-1"), 1);
    ASSERT_EQ(nm_charset_supported("UCS-2"), 1);
    ASSERT_EQ(nm_charset_supported("ascii"), 1);
    ASSERT_EQ(nm_charset_supported("koi8r"), 1);
    ASSERT_EQ(nm_charset_supported("latin2"), 1);
    ASSERT_EQ(nm_charset_supported("cyrillic"), 1);
    ASSERT_EQ(nm_charset_supported("greek"), 1);
    ASSERT_EQ(nm_charset_supported("latin9"), 1);
    ASSERT_EQ(nm_charset_supported("cp1250"), 1);
    ASSERT_EQ(nm_charset_supported("cp1251"), 1);
    ASSERT_EQ(nm_charset_supported("cp1254"), 1);

    /* An unknown label passes through untranslated. */
    ASSERT_EQ(nm_charset_supported("x-made-up"), 0);
}

/* The single-byte tables (charset_singlebyte.h, generated): one spot
 * value per encoding, the alias path onto each table, and the C1
 * fallback for an undefined Windows slot. */
static void test_charset_decode_singlebyte_tables(void)
{
    /* iso-8859-2 (Latin-2): Aogonek, aogonek, e-acute. */
    char *s = dec("\xA1\xB1\xE9", 3, "iso-8859-2");
    ASSERT_STR_EQ(s, "\xC4\x84\xC4\x85\xC3\xA9");
    free(s);
    s = dec("\xA1", 1, "LATIN2");
    ASSERT_STR_EQ(s, "\xC4\x84");
    free(s);

    /* iso-8859-5 (Cyrillic): А, р. */
    s = dec("\xB0\xE0", 2, "iso-8859-5");
    ASSERT_STR_EQ(s, "\xD0\x90\xD1\x80");
    free(s);
    s = dec("\xB0", 1, "cyrillic");
    ASSERT_STR_EQ(s, "\xD0\x90");
    free(s);

    /* iso-8859-7 (Greek): Α, α. */
    s = dec("\xC1\xE1", 2, "iso-8859-7");
    ASSERT_STR_EQ(s, "\xCE\x91\xCE\xB1");
    free(s);
    s = dec("\xE1", 1, "greek");
    ASSERT_STR_EQ(s, "\xCE\xB1");
    free(s);

    /* iso-8859-15 (Latin-9): the euro sign. */
    s = dec("\xA4", 1, "iso-8859-15");
    ASSERT_STR_EQ(s, "\xE2\x82\xAC");
    free(s);
    s = dec("\xA4", 1, "latin9");
    ASSERT_STR_EQ(s, "\xE2\x82\xAC");
    free(s);

    /* windows-1250: Š, ž, and an undefined slot as its C1 codepoint. */
    s = dec("\x81\x8A\x9E", 3, "windows-1250");
    ASSERT_STR_EQ(s, "\xC2\x81\xC5\xA0\xC5\xBE");
    free(s);
    s = dec("\x8A", 1, "cp1250");
    ASSERT_STR_EQ(s, "\xC5\xA0");
    free(s);

    /* windows-1251 (Cyrillic): А, я. */
    s = dec("\xC0\xFF", 2, "windows-1251");
    ASSERT_STR_EQ(s, "\xD0\x90\xD1\x8F");
    free(s);
    s = dec("\xFF", 1, "cp1251");
    ASSERT_STR_EQ(s, "\xD1\x8F");
    free(s);

    /* windows-1254 (Turkish): dotless i, s-cedilla. */
    s = dec("\xFD\xFE", 2, "windows-1254");
    ASSERT_STR_EQ(s, "\xC4\xB1\xC5\x9F");
    free(s);
    s = dec("\xFD", 1, "cp1254");
    ASSERT_STR_EQ(s, "\xC4\xB1");
    free(s);

    /* koi8-r: а, А. */
    s = dec("\xC1\xE1", 2, "koi8-r");
    ASSERT_STR_EQ(s, "\xD0\xB0\xD0\x90");
    free(s);
    s = dec("\xC1", 1, "koi8r");
    ASSERT_STR_EQ(s, "\xD0\xB0");
    free(s);

    /* koi8-u: Ukrainian ye, i. */
    s = dec("\xA4\xA6", 2, "koi8-u");
    ASSERT_STR_EQ(s, "\xD1\x94\xD1\x96");
    free(s);
    s = dec("\xA4", 1, "koi8u");
    ASSERT_STR_EQ(s, "\xD1\x94");
    free(s);

    /* ASCII below 0x80 rides through every table unchanged. */
    s = dec("hi\xA1", 3, "iso-8859-2");
    ASSERT_STR_EQ(s, "hi\xC4\x84");
    free(s);
}

/* Shift_JIS: the pair table, half-width katakana as its own single
 * bytes, and the error shapes (0xA0/0xFD, a trail-less lead, an invalid
 * trail that leads the next character). */
static void test_charset_decode_shift_jis(void)
{
    /* あ (0x82 0xA0) and い (0x82 0xA2). */
    char *s = dec("\x82\xA0\x82\xA2", 4, "shift_jis");
    ASSERT_STR_EQ(s, "\xE3\x81\x82\xE3\x81\x84");
    free(s);

    /* ア (katakana A), Ａ (fullwidth A), ≒. */
    s = dec("\x83\x41\x82\x60\x87\x90", 6, "cp932");
    ASSERT_STR_EQ(s, "\xE3\x82\xA2\xEF\xBC\xA1\xE2\x89\x92");
    free(s);

    /* Half-width katakana is single-byte: ｱ (0xB1) is U+FF71. */
    s = dec("\xB1\xB2", 2, "shift_jis");
    ASSERT_STR_EQ(s, "\xEF\xBD\xB1\xEF\xBD\xB2");
    free(s);

    /* ASCII rides through, and 0x80 is U+0080 (the WHATWG rule). */
    s = dec("hi\x80", 3, "MS932");
    ASSERT_STR_EQ(s, "hi\xC2\x80");
    free(s);

    /* Bytes that start nothing: 0xA0 and 0xFD..0xFF. */
    s = dec("\xA0\xFD\xFF", 3, "shift_jis");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
    free(s);

    /* Lead at EOF, and a lead whose next byte is not a trail (0x20 is
     * neither 0x40..0x7E nor 0x80..0xFC): the non-trail is the next
     * character, not swallowed. */
    s = dec("\x82", 1, "shift_jis");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\x82 ", 2, "shift_jis");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD ");
    free(s);

    /* An unmapped pair inside the valid space is U+FFFD. */
    s = dec("\x81\x7F", 2, "shift_jis");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\x7F");
    free(s);
}

static void test_charset_decode_euc_jp(void)
{
    /* あ (0xA4 0xA2) from JIS X 0208. */
    char *s = dec("\xA4\xA2", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xE3\x81\x82");
    free(s);

    /* Half-width katakana is the 0x8E form: ｱ (0x8E 0xB1) is U+FF71. */
    s = dec("\x8E\xB1", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBD\xB1");
    free(s);

    /* The 0x8F form reads JIS X 0212: 0x8F 0xA2 0xAF is U+02D8 ˘. */
    s = dec("\x8F\xA2\xAF", 3, "euc-jp");
    ASSERT_STR_EQ(s, "\xCB\x98");
    free(s);

    /* ASCII rides through. */
    s = dec("hi", 2, "ujis");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* An unmapped valid pair (0xA2 0xAF) is U+FFFD. */
    s = dec("\xA2\xAF", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);

    /* A lead at EOF, and a lead whose next byte is ASCII: the ASCII is
     * the next character, not swallowed. */
    s = dec("\xA4", 1, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\xA4x", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBDx");
    free(s);

    /* 0x8E with a non-katakana ASCII byte hands the ASCII back; 0x8F
     * with a bad second byte errors the same way. */
    s = dec("\x8Ex", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBDx");
    free(s);
    s = dec("\x8F\xA2x", 3, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBDx");
    free(s);

    /* Bytes that start nothing: 0x80, 0xFF. */
    s = dec("\x80\xFF", 2, "euc-jp");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\xEF\xBF\xBD");
    free(s);
}

static void test_charset_decode_big5(void)
{
    /* 一 (0xA4 0x40). */
    char *s = dec("\xA4\x40", 2, "big5");
    ASSERT_STR_EQ(s, "\xE4\xB8\x80");
    free(s);

    /* HKSCS 0x87 0x40 is U+43F0 䏰. */
    s = dec("\x87\x40", 2, "big5-hkscs");
    ASSERT_STR_EQ(s, "\xE4\x8F\xB0");
    free(s);

    /* HKSCS reaches the astral plane: 0x87 0x45 is U+27267. */
    s = dec("\x87\x45", 2, "big5");
    ASSERT_STR_EQ(s, "\xF0\xA7\x89\xA7");
    free(s);

    /* The four WHATWG two-codepoint pointers. */
    s = dec("\x88\x62", 2, "big5");
    ASSERT_STR_EQ(s, "\xC3\x8A\xCC\x84"); /* Ê + U+0304 */
    free(s);
    s = dec("\x88\x64", 2, "big5");
    ASSERT_STR_EQ(s, "\xC3\x8A\xCC\x8C"); /* Ê + U+030C */
    free(s);
    s = dec("\x88\xA3", 2, "big5");
    ASSERT_STR_EQ(s, "\xC3\xAA\xCC\x84"); /* ê + U+0304 */
    free(s);
    s = dec("\x88\xA5", 2, "big5");
    ASSERT_STR_EQ(s, "\xC3\xAA\xCC\x8C"); /* ê + U+030C */
    free(s);

    /* ASCII rides through. */
    s = dec("hi", 2, "cn-big5");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* An unmapped valid pair (0x81 0x40) is U+FFFD. */
    s = dec("\x81\x40", 2, "big5");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);

    /* A lead at EOF, and a lead whose trail is outside the two trail
     * ranges (space is ASCII: handed back, not swallowed). */
    s = dec("\xA4", 1, "big5");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\xA4 ", 2, "big5");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD ");
    free(s);

    /* Bytes that start nothing: 0x80, 0xFF. */
    s = dec("\x80\xFF", 2, "big5");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\xEF\xBF\xBD");
    free(s);
}

static void test_charset_decode_euc_kr(void)
{
    /* 가 (0xB0 0xA1). */
    char *s = dec("\xB0\xA1", 2, "euc-kr");
    ASSERT_STR_EQ(s, "\xEA\xB0\x80");
    free(s);

    /* A UHC-only syllable: 갂 (0x81 0x41) is U+AC02. */
    s = dec("\x81\x41", 2, "cp949");
    ASSERT_STR_EQ(s, "\xEA\xB0\x82");
    free(s);

    /* ASCII rides through. */
    s = dec("hi", 2, "korean");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* An unmapped pair inside the lead/trail space (0x81 0x5B) is
     * U+FFFD and the trail is consumed with it. */
    s = dec("\x81\x5B", 2, "euc-kr");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);

    /* A lead at EOF, and a lead whose next byte is ASCII outside the
     * trail range (space is handed back, not swallowed). */
    s = dec("\x81", 1, "euc-kr");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\x81 ", 2, "euc-kr");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD ");
    free(s);

    /* Bytes that start nothing: 0x80, 0xFF. */
    s = dec("\x80\xFF", 2, "euc-kr");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD\xEF\xBF\xBD");
    free(s);
}

static void test_charset_decode_gb18030(void)
{
    /* 中 (0xD6 0xD0) from the two-byte table. */
    char *s = dec("\xD6\xD0", 2, "gb18030");
    ASSERT_STR_EQ(s, "\xE4\xB8\xAD");
    free(s);

    /* 0x80 is the euro sign, as is the two-byte form. */
    s = dec("\x80", 1, "gbk");
    ASSERT_STR_EQ(s, "\xE2\x82\xAC");
    free(s);
    s = dec("\xA2\xE3", 2, "gb18030");
    ASSERT_STR_EQ(s, "\xE2\x82\xAC");
    free(s);

    /* Four-byte BMP code points: 0x81 0x30 0x81 0x30 (pointer 0) is
     * U+0080, and U+10000 starts the astral span at pointer 189000. */
    s = dec("\x81\x30\x81\x30", 4, "gb18030");
    ASSERT_STR_EQ(s, "\xC2\x80");
    free(s);
    s = dec("\x90\x30\x81\x30", 4, "gb18030");
    ASSERT_STR_EQ(s, "\xF0\x90\x80\x80"); /* U+10000 */
    free(s);

    /* Astral plane: 😀 (0x94 0x39 0xFC 0x36) is U+1F600. */
    s = dec("\x94\x39\xFC\x36", 4, "gb18030");
    ASSERT_STR_EQ(s, "\xF0\x9F\x98\x80");
    free(s);

    /* WHATWG's pointer-7457 override: 0x81 0x35 0xF4 0x37 is U+E7C7,
     * not the codec's U+1E3F. */
    s = dec("\x81\x35\xF4\x37", 4, "gb18030");
    ASSERT_STR_EQ(s, "\xEE\x9F\x87");
    free(s);

    /* A pointer in the invalid gap (39420: 0x84 0x31 0xA5 0x30) is
     * U+FFFD. */
    s = dec("\x84\x31\xA5\x30", 4, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);

    /* ASCII rides through. */
    s = dec("hi", 2, "gb18030");
    ASSERT_STR_EQ(s, "hi");
    free(s);

    /* A lead at EOF, a truncated four-byte form, and a lead whose next
     * byte is ASCII (handed back, not swallowed). */
    s = dec("\x81", 1, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\x81\x30", 2, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
    s = dec("\x81 ", 2, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD ");
    free(s);

    /* A digit second byte whose third byte is not a lead restores the
     * second byte (and the byte after it) to the queue. */
    s = dec("\x81\x30x", 3, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD"
                     "0x");
    free(s);

    /* 0xFF starts nothing. */
    s = dec("\xFF", 1, "gb18030");
    ASSERT_STR_EQ(s, "\xEF\xBF\xBD");
    free(s);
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
    /* The single-byte tables answer yes too. */
    ASSERT_EQ(nm_charset_supported("koi8-r"), 1);
    ASSERT_EQ(nm_charset_supported("koi8-u"), 1);
    ASSERT_EQ(nm_charset_supported("iso-8859-2"), 1);
    ASSERT_EQ(nm_charset_supported("iso-8859-5"), 1);
    ASSERT_EQ(nm_charset_supported("iso-8859-7"), 1);
    ASSERT_EQ(nm_charset_supported("iso-8859-15"), 1);
    ASSERT_EQ(nm_charset_supported("windows-1250"), 1);
    ASSERT_EQ(nm_charset_supported("windows-1251"), 1);
    ASSERT_EQ(nm_charset_supported("windows-1254"), 1);
    /* Shift_JIS has its own pair table. */
    ASSERT_EQ(nm_charset_supported("shift_jis"), 1);
    /* EUC-JP has its JIS X 0208/0212 pair tables. */
    ASSERT_EQ(nm_charset_supported("euc-jp"), 1);
    /* Big5 has its own pair table. */
    ASSERT_EQ(nm_charset_supported("big5"), 1);
    ASSERT_EQ(nm_charset_supported("big5-hkscs"), 1);
    ASSERT_EQ(nm_charset_supported("cn-big5"), 1);
    /* EUC-KR has its pair table (the UHC superset). */
    ASSERT_EQ(nm_charset_supported("euc-kr"), 1);
    ASSERT_EQ(nm_charset_supported("cp949"), 1);
    ASSERT_EQ(nm_charset_supported("ks_c_5601-1987"), 1);
    /* gb18030 has its two-byte and four-byte tables. */
    ASSERT_EQ(nm_charset_supported("gb18030"), 1);
    ASSERT_EQ(nm_charset_supported("gbk"), 1);
    ASSERT_EQ(nm_charset_supported("gb2312"), 1);
    /* Everything else is UTF-8-sanitized, not decoded. */
    ASSERT_EQ(nm_charset_supported("iso-2022-jp"), 0);
    ASSERT_EQ(nm_charset_supported("x-made-up"), 0);
}

int main(void)
{
    printf("test_charset:\n");
    RUN_TEST(test_charset_content_type_parser);
    RUN_TEST(test_charset_bom_and_sniff);
    RUN_TEST(test_charset_precedence);
    RUN_TEST(test_charset_sniff_xml);
    RUN_TEST(test_charset_decode_utf8);
    RUN_TEST(test_charset_decode_legacy);
    RUN_TEST(test_charset_decode_utf16);
    RUN_TEST(test_charset_supported);
    RUN_TEST(test_charset_label_aliases);
    RUN_TEST(test_charset_decode_singlebyte_tables);
    RUN_TEST(test_charset_decode_shift_jis);
    RUN_TEST(test_charset_decode_euc_jp);
    RUN_TEST(test_charset_decode_big5);
    RUN_TEST(test_charset_decode_euc_kr);
    RUN_TEST(test_charset_decode_gb18030);
    TEST_SUMMARY();
}
