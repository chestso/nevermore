/* The one-pass HTML to markdown-ish converter (src/html_text.c). No
 * network, no nacre, no config: canned strings only. The pure URL
 * module has its own binary (test_url.c). */

#include "html_text.h"

#include <stdio.h>
#include <stdlib.h>

#include "test_helpers.h"

static char *conv_keep(const char *html, const char *base, size_t max_out,
                       int keep_landmarks, int *trunc)
{
    NmStrBuf out = { 0 };
    NmHtmlTextOpts o = { .base_url = base,
                         .max_out = max_out,
                         .keep_landmarks = keep_landmarks };
    int t = nm_html_text(html, strlen(html), &o, &out);
    if (trunc)
        *trunc = t;
    char *r = out.p ? strdup(out.p) : strdup("");
    nm_strbuf_free(&out);
    return r;
}

/* conv_keep plus the link-farm switch, for the last-resort pass. */
static char *conv_farms(const char *html, const char *base, size_t max_out,
                        int keep_landmarks, int keep_linkfarms, int *trunc)
{
    NmStrBuf out = { 0 };
    NmHtmlTextOpts o = { .base_url = base,
                         .max_out = max_out,
                         .keep_landmarks = keep_landmarks,
                         .keep_linkfarms = keep_linkfarms };
    int t = nm_html_text(html, strlen(html), &o, &out);
    if (trunc)
        *trunc = t;
    char *r = out.p ? strdup(out.p) : strdup("");
    nm_strbuf_free(&out);
    return r;
}

/* Converter with the table switch and its stats, for the table rule. */
static char *conv_tables(const char *html, const char *base, int keep_tables,
                         size_t *dropped, int *trunc)
{
    NmStrBuf out = { 0 };
    NmHtmlTextStats st = { 0 };
    NmHtmlTextOpts o = { .base_url = base,
                         .max_out = 0,
                         .keep_landmarks = 0,
                         .keep_linkfarms = 0,
                         .keep_tables = keep_tables,
                         .stats = &st };
    int t = nm_html_text(html, strlen(html), &o, &out);
    if (trunc)
        *trunc = t;
    if (dropped)
        *dropped = st.tables_dropped;
    char *r = out.p ? strdup(out.p) : strdup("");
    nm_strbuf_free(&out);
    return r;
}

static char *conv(const char *html, const char *base, size_t max_out,
                  int *trunc)
{
    return conv_keep(html, base, max_out, 0, trunc);
}

static void test_html_blocks_and_entities(void)
{
    char *s = conv("<html><head><title>T</title><style>p{}</style></head>"
                   "<body><h1>Hello</h1><p>World &amp; friends</p></body>"
                   "</html>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "# Hello\n\nWorld & friends");
    free(s);

    s = conv("<p>a  b\n\tc</p><p>d</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "a b c\n\nd");
    free(s);

    s = conv("<h2>Two</h2><ul><li>one</li><li>two</li></ul>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "## Two\n\n- one\n\n- two");
    free(s);

    s = conv("<p>&lt;x&gt; &nbsp; &#65;&#x42; &bogus;</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "<x> AB &bogus;");
    free(s);

    s = conv("<p>&#x1F600;</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "\xF0\x9F\x98\x80");
    free(s);
}

static void test_html_drops_invisible_content(void)
{
    char *s = conv("<p>keep</p><script>var x='<b>no</b>';</script>"
                   "<style>body{}</style><noscript>no</noscript>"
                   "<template>no</template><svg><text>no</text></svg>"
                   "<!-- no --><p hidden>no</p>"
                   "<p aria-hidden=\"true\">no</p><p>end</p>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "keep\n\nend");
    free(s);
}

static void test_html_links_and_images(void)
{
    const char *base = "https://example.com/a/b/page.html";
    char *s = conv("<p>See <a href=\"/docs/intro\">the intro</a>.</p>",
                   base, 0, NULL);
    ASSERT_STR_EQ(s, "See [the intro](https://example.com/docs/intro).");
    free(s);

    /* A relative link with no base cannot be resolved: text only. */
    s = conv("<p><a href=\"/rel\">plain</a></p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "plain");
    free(s);

    /* An absolute link works without a base; a javascript: one does not. */
    s = conv("<a href=\"https://other/x\">abs</a> "
             "<a href=\"javascript:alert(1)\">bad</a>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "[abs](https://other/x) bad");
    free(s);

    /* An image contributes its alt text only: no markdown shell, no URL
     * (the model never sees pixels). An image with no alt is nothing. */
    s = conv("<p><img src=\"pic.png\" alt=\"a pic\"></p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "a pic");
    free(s);

    s = conv("<p><img alt=\"only alt\"></p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "only alt");
    free(s);

    s = conv("<p><img src=\"x.png\"></p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "");
    free(s);

    s = conv("<p>a<img src=\"x.png\">b</p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "ab");
    free(s);

    /* A link whose href carries non-ASCII resolves to the ASCII URI a
     * request line carries. */
    s = conv("<a href=\"https://en.wikipedia.org/wiki/Café\">Café</a>",
             base, 0, NULL);
    ASSERT_STR_EQ(
        s, "[Café](https://en.wikipedia.org/wiki/Caf%C3%A9)");
    free(s);
}

static void test_html_entities_wide(void)
{
    char *s = conv("<p>&eacute; &euro; &rarr; &NotEqualTilde; &alpha;</p>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s,
                  "\xC3\xA9 \xE2\x82\xAC \xE2\x86\x92 \xE2\x89\x82\xCC\xB8 "
                  "\xCE\xB1");
    free(s);

    /* Decoded once: &amp;lt; is the text "&lt;", not "<". */
    s = conv("<p>&amp;lt;</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "&lt;");
    free(s);

    /* Unknown and invalid numeric references stay literal. */
    s = conv("<p>&bogus; &#0; &#xD800; &#x110000;</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "&bogus; &#0; &#xD800; &#x110000;");
    free(s);
}

static void test_html_attribute_entities(void)
{
    char *s = conv("<p><a href=\"/x?a=1&amp;b=2&amp;c=3\">link</a></p>",
                   "https://example.com/page", 0, NULL);
    ASSERT_STR_EQ(s, "[link](https://example.com/x?a=1&b=2&c=3)");
    free(s);

    s = conv("<p><img alt=\"a &quot;quote&quot; &#39;s&#x27; &amp; more\" "
             "src=\"/i.png?a=1&amp;b=2\"></p>",
             "https://example.com/a", 0, NULL);
    ASSERT_STR_EQ(s, "a \"quote\" 's' & more");
    free(s);

    /* Alt truncation is whole-entity: 127 two-byte entities fit the 255-byte
     * value cap; the 128th is dropped rather than split. */
    char html[2 * 1024];
    size_t off = (size_t)snprintf(html, sizeof(html), "<img alt=\"");
    for (int i = 0; i < 128; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off, "&eacute;");
    snprintf(html + off, sizeof(html) - off, "\">");
    s = conv(html, NULL, 0, NULL);
    ASSERT_EQ(strlen(s), 127 * 2);
    free(s);
}

static void test_html_inline_markup(void)
{
    char *s = conv("<p><strong>bold</strong> <em>it</em> <code>x&lt;y</code>"
                   "<br>next</p>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "**bold** *it* `x<y`\nnext");
    free(s);
}

static void test_html_pre_and_table(void)
{
    char *s = conv("<pre>a  b\n&lt;c&gt;</pre>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "```\na  b\n<c>\n```");
    free(s);

    s = conv("<table><tr><th>a</th><th>b</th></tr>"
             "<tr><td>1</td><td>2</td></tr></table>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "| a | b |\n| --- | --- |\n| 1 | 2 |");
    free(s);

    /* A one-cell row is a layout table, not a markdown table: plain text,
     * no pipes, no separator. */
    s = conv("<table><tr><td>only</td></tr></table><p>after</p>", NULL, 0,
             NULL);
    ASSERT_STR_EQ(s, "only\n\nafter");
    free(s);

    /* An empty first row does not consume the header slot. */
    s = conv("<table><tr></tr><tr><td>x</td><td>y</td></tr></table>", NULL, 0,
             NULL);
    ASSERT_STR_EQ(s, "| x | y |\n| --- | --- |");
    free(s);
}

/* A table row is one line: a break inside a cell is a space, and the
 * line-level markup (list bullet, pre fence, a nested table's pipes) is
 * suppressed inside a cell. */
static void test_html_table_cell_keeps_the_row(void)
{
    char *s = conv("<table><tr><th>Request has<br>payload body</th>"
                   "<th>b</th></tr>"
                   "<tr><td><p>one</p><p>two</p></td>"
                   "<td><ul><li>x</li><li>y</li></ul></td></tr></table>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "| Request has payload body | b |\n| --- | --- |\n"
                     "| one two | \xc2\xb7 x \xc2\xb7 y |");
    free(s);

    /* A <pre> in a cell collapses like any other text. */
    s = conv("<table><tr><td><pre>a\nb</pre></td><td>c</td></tr></table>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "| a b | c |\n| --- | --- |");
    free(s);

    /* A nested table inside a data cell contributes its text, not pipes
     * and not newlines: its cells are space-separated in the row. */
    s = conv("<table><tr><th>a</th><th>b</th></tr>"
             "<tr><td><table><tr><td>n</td><td>m</td></tr></table></td>"
             "<td>b2</td></tr></table>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "| a | b |\n| --- | --- |\n| n m | b2 |");
    free(s);

    /* An <hr> in a cell is dropped. */
    s = conv("<table><tr><td><hr>x</td><td>y</td></tr></table>", NULL, 0,
             NULL);
    ASSERT_STR_EQ(s, "| x | y |\n| --- | --- |");
    free(s);
}

/* A table whose first non-empty row has one cell is a layout wrapper:
 * no pipes, one row per line, and a nested table keeps its own markdown
 * rows (HN's whole page is one such table around the header, story and
 * footer tables). */
static void test_html_layout_table_reads_as_lines(void)
{
    char *s = conv("<table>"
                   "<tr><td><table><tr><th>A</th><th>B</th></tr>"
                   "<tr><td>1</td><td>2</td></tr></table></td></tr>"
                   "<tr><td>footer text</td></tr>"
                   "</table>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "| A | B |\n| --- | --- |\n| 1 | 2 |\n\nfooter text");
    free(s);

    /* A layout row with two cells keeps them on one line, space
     * separated (the row itself is the line, not the cell). */
    s = conv("<table><tr><td>title</td></tr>"
             "<tr><td>one</td><td>two</td></tr></table>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "title\none two");
    free(s);
}

/* A link label is one line too: a block element inside the label is a
 * space, not a newline, and leaves no leading or trailing space. */
static void test_html_link_label_on_one_line(void)
{
    char *s = conv("<p><a href=\"https://x/y\"><div>two</div>"
                   "<div>words</div></a></p>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "[two words](https://x/y)");
    free(s);

    s = conv("<p><a href=\"https://x/y\">a<br>b</a></p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "[a b](https://x/y)");
    free(s);
}

/* A link whose label produced no bytes (an icon, an image with no alt,
 * a stray <div>) is dropped whole — no "[](url)" shell, and it does not
 * count as a link for the header rule. */
static void test_html_empty_link_dropped(void)
{
    const char *base = "https://example.com/";
    char *s = conv("<p><a href=\"/v\"><div class=\"arrow\"></div></a>"
                   "After</p>",
                   base, 0, NULL);
    ASSERT_STR_EQ(s, "After");
    free(s);

    s = conv("<p>x<a href=\"/v\"></a>y</p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "xy");
    free(s);

    s = conv("<p>x<a href=\"/v\"> </a>y</p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "xy");
    free(s);

    /* A source space around a dropped link stays one space. */
    s = conv("<p>x <a href=\"/v\"></a>y</p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "x y");
    free(s);

    s = conv("<p><a href=\"/v\"><img src=\"a.png\"></a></p>", base, 0, NULL);
    ASSERT_STR_EQ(s, "");
    free(s);

    s = conv("<p><a href=\"/v\"><img src=\"a.png\" alt=\"pic\"></a></p>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "[pic](https://example.com/v)");
    free(s);

    /* The dropped link is not counted for the header link-farm rule: one
     * real link under the 80-byte floor keeps the header. */
    s = conv("<header><a href=\"/a\">A</a><a href=\"/b\"></a></header>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "[A](https://example.com/a)");
    free(s);
}

static void test_html_malformed_input(void)
{
    /* A literal '<' that does not start a tag is text. */
    char *s = conv("<p>a < b</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "a < b");
    free(s);

    /* Unclosed script swallows the rest; an unclosed comment does too. */
    s = conv("<p>before</p><script>rest", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "before");
    free(s);
    s = conv("<p>a</p><!-- never closed", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "a");
    free(s);

    /* Unclosed inline tag still emits its markers; no crash. */
    s = conv("<b>open", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "**open");
    free(s);
}

static void test_html_max_out_truncates(void)
{
    char big[4096];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    int trunc = 0;
    char *s = conv(big, NULL, 100, &trunc);
    ASSERT_EQ(trunc, 1);
    ASSERT_TRUE(strlen(s) >= 100);
    ASSERT_TRUE(strlen(s) < 200);
    free(s);

    trunc = 0;
    s = conv("short", NULL, 100, &trunc);
    ASSERT_EQ(trunc, 0);
    ASSERT_STR_EQ(s, "short");
    free(s);
}

static void test_html_boilerplate_landmarks(void)
{
    char *s = conv("<nav><a href=\"/a\">Menu</a><ul><li>One</li></ul></nav>"
                   "<main><p>Body</p></main><aside>Side</aside>"
                   "<footer>Foot</footer>",
                   "https://example.com/", 0, NULL);
    ASSERT_STR_EQ(s, "Body");
    free(s);

    /* Nested nav: depth counting keeps the whole skip closed. */
    s = conv("<nav><nav>inner</nav>still nav</nav><p>after</p>", NULL, 0,
             NULL);
    ASSERT_STR_EQ(s, "after");
    free(s);

    /* header is kept: page titles live there. */
    s = conv("<header><h1>Title</h1></header><p>Body</p>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "# Title\n\nBody");
    free(s);

    /* ARIA landmark roles drop their whole subtree (nested divs too). */
    s = conv("<div role=\"navigation\"><div>inner</div>menu</div>"
             "<div role=\"main\"><p>Body</p></div>",
             NULL, 0, NULL);
    ASSERT_STR_EQ(s, "Body");
    free(s);
}

/* keep_landmarks: the retry a caller runs when the page's whole visible
 * text lived inside dropped landmark markup. It turns off the landmark
 * drop ONLY — the raw-text tags and the link-farm heuristic still apply,
 * so a menu-only page is still empty. */
static void test_html_keep_landmarks(void)
{
    const char *page = "<header><h1>Site</h1></header>"
                       "<nav><a href=\"/a\">Menu</a><ul><li>One</li></ul></nav>"
                       "<aside><h2>Other resources</h2><p>Table</p></aside>"
                       "<footer>Foot</footer>";
    /* 0 (the default): boilerplate gone, nothing content-shaped left. */
    char *s = conv(page, "https://example.com/", 0, NULL);
    ASSERT_STR_EQ(s, "# Site");
    free(s);

    /* 1: the landmarks come back, links resolved. */
    s = conv_keep(page, "https://example.com/", 0, 1, NULL);
    ASSERT_NOT_NULL(strstr(s, "## Other resources"));
    ASSERT_NOT_NULL(strstr(s, "Table"));
    ASSERT_NOT_NULL(strstr(s, "[Menu](https://example.com/a)"));
    ASSERT_NOT_NULL(strstr(s, "Foot"));
    free(s);

    /* ARIA landmark roles follow the same switch. */
    s = conv_keep("<div role=\"navigation\">menu</div><p>Body</p>", NULL, 0,
                  1, NULL);
    ASSERT_NOT_NULL(strstr(s, "menu"));
    ASSERT_NOT_NULL(strstr(s, "Body"));
    free(s);

    /* The raw-text tags are never content, switch or no switch. */
    s = conv_keep("<aside><script>alert(1)</script><p>kept</p></aside>",
                  NULL, 0, 1, NULL);
    ASSERT_STR_EQ(s, "kept");
    free(s);

    /* A menu-only page is still dropped by the link-farm rule. */
    char menu[2048];
    size_t off = (size_t)snprintf(menu, sizeof(menu), "<nav><ul>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(menu + off, sizeof(menu) - off,
                                "<li><a href=\"/l%d\">Language %d</a></li>", i,
                                i);
    snprintf(menu + off, sizeof(menu) - off, "</ul></nav>");
    s = conv_keep(menu, "https://example.com/", 0, 1, NULL);
    ASSERT_STR_EQ(s, "");
    free(s);
}

/* keep_linkfarms: the last-resort switch a caller sets when every other
 * pass came back empty. It turns off the link-farm drop ONLY — the
 * landmark switch keeps its own meaning, and the raw-text tags stay
 * dropped either way. */
static void test_html_keep_linkfarms(void)
{
    const char *base = "https://example.com/";
    char menu[2048];
    size_t off = (size_t)snprintf(menu, sizeof(menu), "<nav><ul>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(menu + off, sizeof(menu) - off,
                                "<li><a href=\"/l%d\">Language %d</a></li>", i,
                                i);
    snprintf(menu + off, sizeof(menu) - off, "</ul></nav>");

    /* keep_landmarks alone leaves the rule on: the menu is still empty. */
    char *s = conv_farms(menu, base, 0, 1, 0, NULL);
    ASSERT_STR_EQ(s, "");
    free(s);

    /* The switch returns the links (the caller sets both, so the nav's
     * landmark drop is off too). */
    s = conv_farms(menu, base, 0, 1, 1, NULL);
    ASSERT_NOT_NULL(strstr(s, "[Language 0](https://example.com/l0)"));
    ASSERT_NOT_NULL(strstr(s, "[Language 19](https://example.com/l19)"));
    free(s);

    /* Script text is not content, switch or no switch. */
    char page[2400];
    off = (size_t)snprintf(page, sizeof(page),
                           "<div><script>alert(1)</script>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(page + off, sizeof(page) - off,
                                "<a href=\"/l%d\">Language %d</a>", i, i);
    snprintf(page + off, sizeof(page) - off, "</div>");
    s = conv_farms(page, base, 0, 0, 1, NULL);
    ASSERT_NOT_NULL(strstr(s, "Language 0"));
    ASSERT_NOT_NULL(strstr(s, "Language 19"));
    ASSERT_NULL(strstr(s, "alert(1)"));
    free(s);
}

/* A link-only <header> is a site masthead, not content: the link-farm rule
 * drops it like any other link container, while a header carrying a
 * heading or prose stays. */
static void test_html_header_linkfarm_dropped(void)
{
    const char *base = "https://example.com/";
    char html[4096];
    size_t off = (size_t)snprintf(html, sizeof(html), "<header>");
    for (int i = 0; i < 12; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off,
                                "<a href=\"/s%d\">Section %d</a> ", i, i);
    snprintf(html + off, sizeof(html) - off, "</header><p>Body prose.</p>");
    char *s = conv(html, base, 0, NULL);
    ASSERT_STR_EQ(s, "Body prose.");
    free(s);

    /* A real masthead's link text is short (a logo alt, "Search", a
     * language link): two or more links drop the header even under the
     * 80-byte floor. */
    s = conv("<header><a href=\"/\"><img alt=\"Site\"></a>"
             "<a href=\"/search\">Search</a></header><p>Body.</p>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "Body.");
    free(s);

    /* One linked title is not a masthead: the header stays. */
    s = conv("<header><a href=\"/post\">The Article Title</a></header>"
             "<p>Body.</p>",
             base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "[The Article Title](https://example.com/post)"));
    free(s);

    /* Its own heading vetoes the drop: the header is content. */
    s = conv("<header><h1>Site</h1><a href=\"/s\">Home</a></header>"
             "<p>Body.</p>",
             base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "# Site"));
    ASSERT_NOT_NULL(strstr(s, "[Home](https://example.com/s)"));
    free(s);

    /* A tagline is prose: the floor keeps the header. */
    s = conv("<header><p>Tagline prose for this site</p>"
             "<a href=\"/s\">Section</a></header><p>Body.</p>",
             base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "Tagline prose"));
    ASSERT_NOT_NULL(strstr(s, "[Section](https://example.com/s)"));
    free(s);
}

static void test_html_boilerplate_link_farms(void)
{
    const char *base = "https://example.com/";
    char html[4096];
    size_t off;

    /* An all-links list is a link farm: dropped whole. */
    off = (size_t)snprintf(html, sizeof(html), "<ul>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off,
                                "<li><a href=\"/l%d\">Language %d</a></li>",
                                i, i);
    snprintf(html + off, sizeof(html) - off, "</ul><p>Article text.</p>");
    char *s = conv(html, base, 0, NULL);
    ASSERT_STR_EQ(s, "Article text.");
    free(s);

    /* Prose with a link is content. */
    s = conv("<div><p>Some real prose with a <a href=\"/x\">link</a> in it, "
             "long enough to be meaningful and not a link farm at all, "
             "because prose is the majority of the text emitted here.</p>"
             "</div>",
             base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "Some real prose"));
    ASSERT_NOT_NULL(strstr(s, "[link](https://example.com/x)"));
    free(s);

    /* A heading vetoes the discard of its own candidate container. */
    off = (size_t)snprintf(html, sizeof(html), "<div><h2>See also</h2>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off,
                                "<a href=\"/s%d\">See %d</a> ", i, i);
    snprintf(html + off, sizeof(html) - off, "</div>");
    s = conv(html, base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "## See also"));
    ASSERT_NOT_NULL(strstr(s, "See 19"));
    free(s);

    /* A nested link-farm list is still dropped under a heading; the
     * heading itself stays. */
    off = (size_t)snprintf(html, sizeof(html),
                           "<div><h2>See also</h2><ul>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off,
                                "<li><a href=\"/s%d\">See %d</a></li>", i,
                                i);
    snprintf(html + off, sizeof(html) - off, "</ul></div>");
    s = conv(html, base, 0, NULL);
    ASSERT_STR_EQ(s, "## See also");
    free(s);

    /* <pre> vetoes the discard too. */
    off = (size_t)snprintf(html, sizeof(html), "<div><pre>");
    for (int i = 0; i < 20; i++)
        off += (size_t)snprintf(html + off, sizeof(html) - off,
                                "<a href=\"/p%d\">P%d</a>", i, i);
    snprintf(html + off, sizeof(html) - off, "</pre></div>");
    s = conv(html, base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "```"));
    ASSERT_NOT_NULL(strstr(s, "P19"));
    free(s);

    /* Below the 80-byte minimum a tiny link list stays. */
    s = conv("<ul><li><a href=\"/one\">One</a></li></ul>", base, 0, NULL);
    ASSERT_STR_EQ(s, "- [One](https://example.com/one)");
    free(s);
}

/* The link-farm ratio measures the document's own text, never the markdown
 * a link emits: a wrapper container over cards with long URLs and a
 * paragraph of prose is a page, not a link farm, however much URL bytes
 * the cards would print. */
static void test_html_linkfarm_urls_are_not_text(void)
{
    const char *base = "https://example.com/";
    char html[8192];
    size_t off = (size_t)snprintf(html, sizeof(html), "<div>");
    for (int i = 0; i < 30; i++)
        off += (size_t)snprintf(
            html + off, sizeof(html) - off,
            "<a href=\"https://cdn.example.com/assets/2026/12/24/"
            "very-long-resource-path-%02d/image-thumbnail.webp\">Item %d</a>",
            i, i);
    snprintf(html + off, sizeof(html) - off,
             "<p>The editorial team publishes a new briefing every morning, "
             "and this paragraph is the page's own prose: it carries the "
             "arguments the cards only point at, in sentences long enough "
             "that a reader who sees nothing else still learns what happened "
             "and why it matters to them.</p></div>");
    char *s = conv(html, base, 0, NULL);
    ASSERT_NOT_NULL(strstr(s, "editorial team publishes"));
    ASSERT_NOT_NULL(
        strstr(s, "[Item 0](https://cdn.example.com/assets/2026/12/24/"));
    ASSERT_NOT_NULL(strstr(s, "[Item 29]("));
    free(s);
}

/* A link-heavy container that carries a real paragraph is content: the
 * prose floor keeps it even when the link ratio alone would drop it. */
/* A container with two or more links and nothing else (no heading, no
 * prose byte) is navigation whatever its size; one prose byte keeps it
 * under the 80-byte floor. */
static void test_html_linkfarm_pure_link_container_dropped(void)
{
    const char *base = "https://example.com/";
    char *s = conv("<div><a href=\"/a\">Home</a> <a href=\"/b\">Docs</a>"
                   "</div><p>Body.</p>",
                   base, 0, NULL);
    ASSERT_STR_EQ(s, "Body.");
    free(s);

    s = conv("<ul><li><a href=\"/a\">One</a></li>"
             "<li><a href=\"/b\">Two</a></li></ul><p>Body.</p>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "Body.");
    free(s);

    /* An image's alt text is link text: a logo link plus a search link is
     * a pure-link strip too. */
    s = conv("<div><a href=\"/\"><img alt=\"Logo\"></a>"
             "<a href=\"/s\">Search</a></div><p>Body.</p>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "Body.");
    free(s);

    /* One link is not a link farm (a single linked title stays). */
    s = conv("<div><a href=\"/a\">Solo</a></div>", base, 0, NULL);
    ASSERT_STR_EQ(s, "[Solo](https://example.com/a)");
    free(s);

    /* A prose byte keeps a short container: the rule never drops words. */
    s = conv("<div><a href=\"/a\">A</a> <a href=\"/b\">B</a> real prose"
             "</div>",
             base, 0, NULL);
    ASSERT_STR_EQ(s, "[A](https://example.com/a) [B](https://example.com/b) "
                     "real prose");
    free(s);

    /* A separator is prose text, so a separator-joined menu stays. */
    s = conv("<div><a href=\"/a\">A</a> | <a href=\"/b\">B</a></div>", base,
             0, NULL);
    ASSERT_STR_EQ(s, "[A](https://example.com/a) | "
                     "[B](https://example.com/b)");
    free(s);
}

static void test_html_linkfarm_prose_floor(void)
{
    const char *base = "https://example.com/";
    static char html[24000];
    static const char *para =
        "This paragraph is the page's own prose and it says what happened, "
        "in enough words that a reader who sees nothing else still learns "
        "the story: the briefing runs every morning, carries the numbers "
        "behind the headlines, names the people who decided, and closes "
        "with the dates the next decision is due. ";
    for (int pass = 0; pass < 2; pass++) {
        /* 300 short-text links: 3,600 visible bytes of link text. */
        size_t off = (size_t)snprintf(html, sizeof(html), "<div>");
        for (int i = 0; i < 300; i++)
            off += (size_t)snprintf(html + off, sizeof(html) - off,
                                    "<a href=\"/l%d\">Language %03d</a>", i,
                                    i);
        size_t n = pass == 0 ? 600 : 100;
        size_t plen = strlen(para);
        off += (size_t)snprintf(html + off, sizeof(html) - off, "<p>");
        for (size_t i = 0; i < n && off < sizeof(html) - 32; i++)
            html[off++] = para[i % plen];
        snprintf(html + off, sizeof(html) - off, "</p></div>");

        char *s = conv(html, base, 0, NULL);
        if (pass == 0) {
            /* 3,600 link bytes against 600 prose bytes: 86% link, and the
             * prose floor (600 >= 400) keeps the div. */
            ASSERT_NOT_NULL(strstr(s, "Language 299"));
            ASSERT_NOT_NULL(strstr(s, "This paragraph is the page's own"));
        } else {
            /* 3,600 link bytes against 100 prose bytes: the floor is not
             * met and the ratio is past 85%, so the div is a link farm. */
            ASSERT_STR_EQ(s, "");
        }
        free(s);
    }
}

static void test_html_linkfarm_capture_bounded(void)
{
    char big[2200];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    char html[2300];
    snprintf(html, sizeof(html), "<div>%s</div>", big);
    int trunc = 0;
    char *s = conv(html, NULL, 100, &trunc);
    ASSERT_EQ(trunc, 1);
    ASSERT_TRUE(strlen(s) >= 100);
    ASSERT_TRUE(strlen(s) <= 130);
    free(s);

    /* An unclosed candidate at EOF still delivers its buffered output. */
    s = conv("<p>a</p><div>tail", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "a\n\ntail");
    free(s);
}

/* A repo file listing's data table: every row repeats the same href
 * twice (icon link + name link). It is boilerplate and drops whole; the
 * prose around it survives, and keep_tables restores it. */
static void test_html_duplicate_row_table_dropped(void)
{
    char html[4096];
    size_t o = (size_t)snprintf(html, sizeof(html),
                                "<div><p>before the table</p><table><tr>"
                                "<th>Name</th><th>Name</th>"
                                "<th>Last commit message</th><th>Date</th>"
                                "</tr>");
    for (int i = 0; i < 6; i++)
        o += (size_t)snprintf(html + o, sizeof(html) - o,
                              "<tr><td><a href=\"/f/file-%d.txt\">"
                              "file-%d.txt</a></td>"
                              "<td><a href=\"/f/file-%d.txt\">"
                              "file-%d.txt</a></td>"
                              "<td>initial commit</td><td>2026-12-25</td>"
                              "</tr>",
                              i, i, i, i);
    snprintf(html + o, sizeof(html) - o,
             "</table><p>after the table</p></div>");
    size_t dropped = 99;
    char *s = conv_tables(html, "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 1u);
    ASSERT_TRUE(strstr(s, "before the table") != NULL);
    ASSERT_TRUE(strstr(s, "after the table") != NULL);
    ASSERT_NULL(strstr(s, "file-0.txt"));
    free(s);

    s = conv_tables(html, "https://example.test/", 1, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "file-0.txt") != NULL);
    ASSERT_TRUE(strstr(s, "before the table") != NULL);
    free(s);
}

/* A link-only content table (distinct links, high link ratio, little
 * prose — a software list or a comparison) is kept: only the duplicate
 * signature marks boilerplate. */
static void test_html_link_table_kept(void)
{
    char html[4096];
    size_t o = (size_t)snprintf(html, sizeof(html), "<table>");
    for (int i = 0; i < 8; i++)
        o += (size_t)snprintf(
            html + o, sizeof(html) - o,
            "<tr><td><a href=\"/item/%d\">Item %d</a></td>"
            "<td><a href=\"/other/%d\">Other %d</a></td></tr>",
            i, i, i, i);
    snprintf(html + o, sizeof(html) - o, "</table>");
    size_t dropped = 99;
    char *s = conv_tables(html, "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "Item 0") != NULL);
    ASSERT_TRUE(strstr(s, "Other 7") != NULL);
    free(s);
}

/* The duplicate-link table rules out its drop cases: a heading inside,
 * >= 400 bytes of non-link prose, or fewer than 8 links. */
static void test_html_duplicate_table_guards(void)
{
    char rows[2048];
    size_t o = 0;
    for (int i = 0; i < 6; i++)
        o += (size_t)snprintf(rows + o, sizeof(rows) - o,
                              "<tr><td><a href=\"/f/%d\">file-%d</a></td>"
                              "<td><a href=\"/f/%d\">file-%d</a></td>"
                              "<td>msg</td></tr>",
                              i, i, i, i);
    char html[4096];
    size_t dropped = 99;

    snprintf(html, sizeof(html), "<table><tr><td><h2>Files</h2></td></tr>%s"
                                 "</table>",
             rows);
    char *s = conv_tables(html, "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "Files") != NULL);
    free(s);

    char prose[512];
    memset(prose, 'p', sizeof(prose) - 1);
    prose[sizeof(prose) - 1] = '\0';
    snprintf(html, sizeof(html), "<table>%s<tr><td>%s</td></tr></table>", rows,
             prose);
    s = conv_tables(html, "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "file-0") != NULL);
    free(s);

    char few[1024];
    o = 0;
    for (int i = 0; i < 3; i++)
        o += (size_t)snprintf(few + o, sizeof(few) - o,
                              "<tr><td><a href=\"/f/%d\">file-%d</a></td>"
                              "<td><a href=\"/f/%d\">file-%d</a></td></tr>",
                              i, i, i, i);
    snprintf(html, sizeof(html), "<table>%s</table>", few);
    s = conv_tables(html, "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "file-0") != NULL);
    free(s);
}

/* Nested tables do not start a second candidate frame; the outer table's
 * conversion still carries the nested data table's rows. */
static void test_html_nested_table_single_candidate(void)
{
    size_t dropped = 99;
    char *s = conv_tables("<table><tr><td>outer</td>"
                          "<td><table><tr><td>inner</td><td>x</td></tr>"
                          "</table></td></tr></table>",
                          "https://example.test/", 0, &dropped, NULL);
    ASSERT_EQ(dropped, 0u);
    ASSERT_TRUE(strstr(s, "outer") != NULL);
    ASSERT_TRUE(strstr(s, "inner") != NULL);
    free(s);
}

/* The tool's result is text a model reads: a heading repeated verbatim
 * right after itself (a desktop and a mobile banner both carrying the
 * page title) collapses into one, while the same heading after other
 * content, a different level, or anything inside a fenced pre block
 * stays. */
static void test_html_repeated_heading_collapses(void)
{
    char *s = conv("<header><h1>Title</h1></header><h1>Title</h1>"
                   "<p>Body</p>",
                   NULL, 0, NULL);
    ASSERT_STR_EQ(s, "# Title\n\nBody");
    free(s);

    s = conv("<h2>Same</h2><h2>Same</h2><h2>Same</h2>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "## Same");
    free(s);

    /* Content in between resets the comparison. */
    s = conv("<h1>T</h1><p>x</p><h1>T</h1>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "# T\n\nx\n\n# T");
    free(s);

    /* A different level is a different heading. */
    s = conv("<h1>T</h1><h2>T</h2>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "# T\n\n## T");
    free(s);

    /* Fenced pre blocks are verbatim: no collapsing inside them. */
    s = conv("<pre># a\n# a</pre>", NULL, 0, NULL);
    ASSERT_STR_EQ(s, "```\n# a\n# a\n```");
    free(s);
}

int main(void)
{
    printf("test_html_text:\n");
    RUN_TEST(test_html_blocks_and_entities);
    RUN_TEST(test_html_drops_invisible_content);
    RUN_TEST(test_html_links_and_images);
    RUN_TEST(test_html_entities_wide);
    RUN_TEST(test_html_attribute_entities);
    RUN_TEST(test_html_inline_markup);
    RUN_TEST(test_html_pre_and_table);
    RUN_TEST(test_html_table_cell_keeps_the_row);
    RUN_TEST(test_html_layout_table_reads_as_lines);
    RUN_TEST(test_html_link_label_on_one_line);
    RUN_TEST(test_html_empty_link_dropped);
    RUN_TEST(test_html_malformed_input);
    RUN_TEST(test_html_max_out_truncates);
    RUN_TEST(test_html_boilerplate_landmarks);
    RUN_TEST(test_html_keep_landmarks);
    RUN_TEST(test_html_repeated_heading_collapses);
    RUN_TEST(test_html_keep_linkfarms);
    RUN_TEST(test_html_boilerplate_link_farms);
    RUN_TEST(test_html_header_linkfarm_dropped);
    RUN_TEST(test_html_linkfarm_urls_are_not_text);
    RUN_TEST(test_html_linkfarm_pure_link_container_dropped);
    RUN_TEST(test_html_linkfarm_prose_floor);
    RUN_TEST(test_html_linkfarm_capture_bounded);
    RUN_TEST(test_html_duplicate_row_table_dropped);
    RUN_TEST(test_html_link_table_kept);
    RUN_TEST(test_html_duplicate_table_guards);
    RUN_TEST(test_html_nested_table_single_candidate);
    TEST_SUMMARY();
}
