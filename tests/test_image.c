/* test_image.c - the transcript IMAGE tier's policy half.
 *
 * Unit tests for src/image.c (source parsing, base64 decode,
 * header sniffing, tier selection, display math, the one-slot reuse)
 * plus integration through nacre's transcript: a data-URI image line
 * in a content stream commits as a kitty APC (golden bytes) on a
 * kitty profile, degrades to the marker on a dumb profile, and the
 * live region shows the one-row placeholder while the payload
 * streams. The classifier verdict itself is test_markdown's.
 *
 * No ptys: a real TuiRuntime over tmpfile output, hand-fed messages
 * (same harness shape as test_markdown).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <nacre/runtime.h>
#include <nacre/stream.h>

#include "test_helpers.h"

#include "colors.h"
#include "image.h"
#include "image_codec.h"
#include "markdown.h"
#include "markdown_render.h"

/* ---------------------------------------------------------------- */
/* Fixtures: minimal container headers (the sniffer reads headers
 * only). 64x32 in every format. The PNG/JPEG/GIF STUBS below satisfy
 * the sniffer but NOT the decoder — they exercise the "undecodable
 * source" rung. FIX_PNG_REAL / FIX_JPEG_REAL are real blobs the
 * decoder reads, for the display-prep paths.                          */
/* ---------------------------------------------------------------- */

/* PNG stub: signature + IHDR chunk header + 32-bit w/h (no IDAT). */
static const unsigned char FIX_PNG[] = {
    0x89,
    'P',
    'N',
    'G',
    0x0d,
    0x0a,
    0x1a,
    0x0a, /* signature      */
    0x00,
    0x00,
    0x00,
    0x0d, /* IHDR length    */
    'I',
    'H',
    'D',
    'R', /* chunk type     */
    0x00,
    0x00,
    0x00,
    0x40, /* width  = 64    */
    0x00,
    0x00,
    0x00,
    0x20, /* height = 32    */
};
#define FIX_PNG_B64 "iVBORw0KGgoAAAANSUhEUgAAAEAAAAAg"
#define FIX_PNG_URI "data:image/png;base64," FIX_PNG_B64

/* A REAL 64x32 RGBA PNG, four quadrants: red | green / blue | white,
 * fully opaque. The decoder reads it, so the display prep (decode →
 * fit-pad → encode) can be exercised for real and the placed pixels
 * checked against these quadrants. */
static const unsigned char FIX_PNG_REAL[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x20,
    0x08, 0x06, 0x00, 0x00, 0x00, 0xa2, 0x9d, 0x7e, 0x84, 0x00, 0x00, 0x00,
    0x45, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0xed, 0xd0, 0x01, 0x0d, 0x00,
    0x00, 0x08, 0x02, 0x30, 0xfa, 0x97, 0xd6, 0x18, 0xb8, 0x79, 0x18, 0x01,
    0x78, 0x26, 0x99, 0xe6, 0x0e, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x07, 0x50,
    0xfe, 0x5f, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x10, 0x60, 0x01, 0xd7, 0xb6,
    0xed, 0x1e, 0x38, 0xca, 0x7d, 0x99, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
};
#define FIX_PNG_REAL_B64                                                           \
    "iVBORw0KGgoAAAANSUhEUgAAAEAAAAAgCAYAAACinX6EAAAARUlEQVR42u3QAQ0AAAgCMPqX1hi4" \
    "eRgBeCaZ5g4UAAAAAAAAAAAAAAAAAAAAeAdQ/l8PAAAAAAAAAAAAAAAAAAAA8BBgAde27R44"     \
    "yn2ZAAAAAElFTkSuQmCC"
#define FIX_PNG_REAL_URI "data:image/png;base64," FIX_PNG_REAL_B64

/* JPEG: SOI + SOF0 (len, precision, height, width). */
static const unsigned char FIX_JPEG[] = {
    0xff,
    0xd8, /* SOI                                   */
    0xff,
    0xc0, /* SOF0                                  */
    0x00,
    0x11, /* segment length                        */
    0x08, /* sample precision                      */
    0x00,
    0x20, /* height = 32                           */
    0x00,
    0x40, /* width = 64                            */
};
#define FIX_JPEG_B64 "/9j/wAARCAAgAEA="
#define FIX_JPEG_URI "data:image/jpeg;base64," FIX_JPEG_B64

/* A REAL 16x16 baseline JPEG (four quadrants: red | blue / green |
 * near-white). The stub headers above satisfy the sniffer; this one
 * also satisfies the DECODER, so the transcode lane can be exercised
 * for real (the same blob test_image_codec decodes). */
#define FIX_JPEG_REAL_B64                                                              \
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAIBAQEBAQIBAQECAgICAgQDAgICAgUEBAMEBgUGBgYF"     \
    "BgYGBwkIBgcJBwYGCAsICQoKCgoKBggLDAsKDAkKCgr/2wBDAQICAgICAgUDAwUKBwYHCgoKCgoK"     \
    "CgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgr/wAARCAAQABADAREA" \
    "AhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQA"     \
    "AAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3"     \
    "ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWm"     \
    "p6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEA"     \
    "AwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSEx"     \
    "BhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElK"     \
    "U1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3"     \
    "uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD5br+f"     \
    "z/Xw+c6/38P8Rz9OK/5oz+Hz9kK/uA/0cP/Z"
#define FIX_JPEG_REAL_URI "data:image/jpeg;base64," FIX_JPEG_REAL_B64
/* The PNG header (mime + 8-byte signature), for asserting a transcoded
 * payload in the committed bytes. */
#define PNG_MAGIC "\x89PNG\r\n\x1a\n"

/* GIF: header + little-endian logical screen size. */
static const unsigned char FIX_GIF[] = {
    'G',
    'I',
    'F',
    '8',
    '9',
    'a',
    0x40,
    0x00, /* width = 64 (LE)                       */
    0x20,
    0x00, /* height = 32 (LE)                      */
};
#define FIX_GIF_B64 "R0lGODlhQAAgAA=="
#define FIX_GIF_URI "data:image/gif;base64," FIX_GIF_B64

/* A REAL 64x32 GIF, the same four quadrants (palette-indexed). The
 * decoder reads it, so GIF rides every raster lane through the prep
 * (the former kitty GIF deferral is lifted: decode → PNG carries it). */
#define FIX_GIF_REAL_B64                                                            \
    "R0lGODdhQAAgAIEAAP///wD/AP8AAAAA/ywAAAAAQAAgAEAIxAAFCBxIsKDBgwQDKFzIsKHDhwwRS" \
    "pxYEKLFiw0HaNzIsaPHjxwBiBxJsqTJkyRBqlzZEaXLlyUpypSIsabFmTgr2tzJkKVPlTCDuvxJt"  \
    "KXQoyRzKhXAs2mApTmd8oSKU+pOqjOt2izKdQDSrwC6FgWLVCxRskfN/kQrFKtMrTXdUoSLUe5Eu"  \
    "hft0sQLUS9Cvn39GgT8UPBgwg0N60S8UK1PtkEds4QMU/JKyi8tA8WMUjNIzp09ewR9UvRo0iVNG"  \
    "0U9MiAAOw=="
#define FIX_GIF_REAL_URI "data:image/gif;base64," FIX_GIF_REAL_B64

/* WebP: RIFF + "WEBP" form + the first chunk's canvas size. Three
 * header shapes, all 64x32 — VP8X (extended), VP8 (lossy), VP8L
 * (lossless). A container nevermore RECOGNISES but the wire does not
 * take (the recognition/capability split). */
static const unsigned char FIX_WEBP[] = {
    'R', 'I', 'F', 'F',
    22, 0, 0, 0, /* file size - 8 (not sniffed) */
    'W', 'E', 'B', 'P',
    'V', 'P', '8', 'X',
    10, 0, 0, 0,      /* chunk size */
    0x00,             /* flags */
    0x00, 0x00, 0x00, /* reserved */
    0x3f, 0x00, 0x00, /* canvas width  - 1 = 63 */
    0x1f, 0x00, 0x00  /* canvas height - 1 = 31 */
};
static const unsigned char FIX_WEBP_VP8[] = {
    'R', 'I', 'F', 'F', 22, 0, 0, 0, 'W', 'E', 'B', 'P',
    'V', 'P', '8', ' ',
    10, 0, 0, 0,      /* chunk size */
    0x00, 0x00, 0x00, /* frame tag */
    0x9d, 0x01, 0x2a, /* key-frame start code */
    0x40, 0x00,       /* width  = 64 */
    0x20, 0x00        /* height = 32 */
};
static const unsigned char FIX_WEBP_VP8L[] = {
    'R', 'I', 'F', 'F', 22, 0, 0, 0, 'W', 'E', 'B', 'P',
    'V', 'P', '8', 'L',
    5, 0, 0, 0,            /* chunk size */
    0x2f,                  /* lossless signature */
    0x3f, 0xc0, 0x07, 0x00 /* width-1 = 63, height-1 = 31 (14 bits each) */
};

/* SOI + a COM segment and NO SOF anywhere: recognised, unsizable. */
static const unsigned char FIX_JPEG_NOSOF[] = {
    0xff, 0xd8, 0xff, 0xfe, 0x00, 0x06, 'c', 'c', 'c', 'c'
};

/* Build a JPEG whose SOF sits PAST a 64-byte head probe (78 bytes of
 * COM segment in front of it). This is what every real camera JPEG
 * looks like — EXIF/APP segments precede SOF — so recognition has to
 * come from the SOI and the dimensions from a deeper read. Returns the
 * length written, or 0 when cap is too small. */
static size_t make_jpeg_far(unsigned char *buf, size_t cap)
{
    if (cap < 93)
        return 0;
    size_t o = 0;
    buf[o++] = 0xff;
    buf[o++] = 0xd8; /* SOI */
    buf[o++] = 0xff;
    buf[o++] = 0xfe; /* COM */
    buf[o++] = 0x00;
    buf[o++] = 0x50; /* segment length 80 */
    memset(buf + o, 'c', 78);
    o += 78;
    buf[o++] = 0xff;
    buf[o++] = 0xc0; /* SOF0 */
    buf[o++] = 0x00;
    buf[o++] = 0x11; /* length 17 */
    buf[o++] = 0x08; /* precision */
    buf[o++] = 0x00;
    buf[o++] = 0x20; /* height 32 */
    buf[o++] = 0x00;
    buf[o++] = 0x40; /* width 64 */
    return o;        /* 93 bytes: SOF0 lands at 84, past a 64-byte head */
}

/* ---------------------------------------------------------------- */
/* Image-ref parsing (markdown's scanner, pure)                   */
/* ---------------------------------------------------------------- */

/* strlen-driven (a hand-counted literal length is how the nacre
 * tests over-read a global once already). */
#define REF_OK(s) nm_markdown_image_ref(s, strlen(s), &r)
#define REF_NO(s) !nm_markdown_image_ref(s, strlen(s), &r)

static void test_image_ref_parses(void)
{
    NmImageRef r;

    ASSERT_TRUE(REF_OK("![alt](data:image/png;base64,AA)"));
    ASSERT_EQ(r.alt_off, 2u);
    ASSERT_EQ(r.alt_len, 3u);
    ASSERT_EQ(r.src_off, 7u);
    ASSERT_EQ(r.src_len, 24u);

    /* indent (<= 3 spaces), trailing spaces, one trailing newline */
    ASSERT_TRUE(REF_OK("   ![a](b)  \n"));
    ASSERT_EQ(r.alt_len, 1u);
    ASSERT_EQ(r.src_off, 8u);
    ASSERT_EQ(r.src_len, 1u);

    /* empty alt is fine; src with parens uses the last ')' */
    ASSERT_TRUE(REF_OK("![](https://x/y_(a).png)"));
    ASSERT_EQ(r.alt_len, 0u);
    ASSERT_EQ(r.src_len, 19u);

    /* failures: text after, empty src, no close, plain prose */
    ASSERT_TRUE(REF_NO("![a](b) and more"));
    ASSERT_TRUE(REF_NO("![]()"));
    ASSERT_TRUE(REF_NO("![a](b"));
    ASSERT_TRUE(REF_NO("hello world"));
    ASSERT_TRUE(REF_NO(""));
}

/* ---------------------------------------------------------------- */
/* Measure: policy through a synthetic render state + profile        */
/* ---------------------------------------------------------------- */

typedef struct
{
    NmMarkdownRenderState rs;
    TuiBlock blk;
    TuiTerminalProfile profile;
    int rows;
} M;

/* One harness per TEST (not per case): the render state owns the
 * slot's reused buffer, so re-profiling must not wipe it. */
static void m_init(M *m)
{
    memset(m, 0, sizeof(*m));
    nm_markdown_render_state_init(&m->rs);
    m->rs.width = 80;
    m->blk.kind = TUI_BLOCK_IMAGE;
    m->blk.state = TUI_BLOCK_FINAL;
    m->blk.image_id = 1;
    m->blk.stream = 0;
}

static void m_profile(M *m, int kitty, int iterm2, int cw, int ch)
{
    memset(&m->profile, 0, sizeof(m->profile));
    m->profile.resolved = 1;
    m->profile.kitty_graphics = kitty;
    m->profile.iterm2_images = iterm2;
    m->profile.cell_w_px = cw;
    m->profile.cell_h_px = ch;
    m->rows = 0;
}

/* Build the image line for a source, measure it, return the verdict.
 * Heap-sized: the oversize case's line is megabytes. */
static int measure_src(M *m, const char *src)
{
    size_t cap = strlen(src) + 32;
    char *line = malloc(cap);
    if (!line)
        return 0;
    snprintf(line, cap, "![pic](%s)\n", src);
    int ok = nm_image_measure(&m->blk, line, strlen(line), &m->profile,
                              &m->rows, &m->rs);
    free(line);
    return ok;
}

static void test_measure_data_uri_png_kitty(void)
{
    M m;
    m_init(&m);
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    ASSERT_EQ(m.rs.img.len, sizeof(FIX_PNG_REAL));
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_PNG);
    ASSERT_EQ(m.rs.img.w, 64);
    ASSERT_EQ(m.rs.img.h, 32);
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);
    /* cells 10x20: cols = ceil(64/10) = 7, rows = ceil(32/20) = 2 — the
     * image's OWN extent in cells, not the aspect of the ceiled width */
    ASSERT_EQ(m.rs.img.disp_cols, 7);
    ASSERT_EQ(m.rs.img.disp_rows, 2);
    ASSERT_EQ(m.rows, 2);
    ASSERT_STR_EQ(m.rs.img.reason, "");

    /* the display payload is a PNG at the EXACT cell box (70x40), the
     * source fit 1:1 at the top-left, the sliver transparent — so the
     * terminal's scale-to-cells is an identity (the chafa rule) */
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);
    ASSERT_EQ(m.rs.img.pix_w, 70);
    ASSERT_EQ(m.rs.img.pix_h, 40);
    ASSERT_TRUE(m.rs.img.enc_len > 0);
    int dw = 0, dh = 0;
    unsigned char *rgba = NULL;
    ASSERT_EQ(nm_image_decode_rgba(m.rs.img.enc, m.rs.img.enc_len, &dw, &dh,
                                   &rgba),
              NM_CODEC_OK);
    ASSERT_EQ(dw, 70);
    ASSERT_EQ(dh, 40);
    /* the four quadrants land 1:1 (red | green / blue | white) */
    ASSERT_EQ(rgba[(0 * 70 + 0) * 4 + 0], 255);   /* red */
    ASSERT_EQ(rgba[(0 * 70 + 40) * 4 + 1], 255);  /* green */
    ASSERT_EQ(rgba[(20 * 70 + 0) * 4 + 2], 255);  /* blue */
    ASSERT_EQ(rgba[(20 * 70 + 40) * 4 + 0], 255); /* white */
    ASSERT_EQ(rgba[(20 * 70 + 40) * 4 + 1], 255);
    /* the right sliver (x>=64) and bottom sliver (y>=32) are transparent */
    ASSERT_EQ(rgba[(0 * 70 + 64) * 4 + 3], 0);
    ASSERT_EQ(rgba[(32 * 70 + 0) * 4 + 3], 0);
    ASSERT_EQ(rgba[(39 * 70 + 69) * 4 + 3], 0);
    free(rgba);
    nm_markdown_render_state_free(&m.rs);
}

static void test_measure_format_tier_matrix(void)
{
    M m;
    m_init(&m);

    /* kitty alone + JPEG: kitty's f=100 is PNG-only, so the tier picks
     * the kitty transport and TRANSCODES — and the stub JPEG (a header
     * with no scan data) then fails the decode, which is the honest
     * "undecodable source" rung (the tier took the container, these
     * bytes did not decode) */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, FIX_JPEG_URI));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");
    ASSERT_EQ(m.rs.img.w, 64); /* the header still sniffed, for the marker */

    /* kitty alone + a REAL JPEG: transcoded to PNG and rendered */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_JPEG);       /* the SOURCE */
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG); /* what nacre gets */
    ASSERT_TRUE(m.rs.img.enc_len > 0);
    ASSERT_TRUE(strncmp((const char *)m.rs.img.enc, PNG_MAGIC, 8) == 0);
    ASSERT_EQ(m.rs.img.w, 16);
    ASSERT_EQ(m.rs.img.h, 16);

    /* kitty + JPEG + iTerm2 (WezTerm): kitty wins the capability
     * priority, and the prep decodes the JPEG to the cell-box PNG like
     * any other lane (the transport choice is no longer container-led) */
    m_profile(&m, 1, 1, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);
    ASSERT_TRUE(m.rs.img.enc_len > 0);

    /* iTerm2 + PNG (no kitty): the prep builds the cell-box PNG */
    m_profile(&m, 0, 1, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_ITERM2);
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);
    ASSERT_TRUE(m.rs.img.enc_len > 0);

    /* iTerm2 + GIF: decodes through the same prep */
    m_profile(&m, 0, 1, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_GIF_REAL_URI));
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_GIF);
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_ITERM2);
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);

    /* kitty + GIF: the former deferral is lifted — decode → PNG
     * carries it, so it renders like any wire container */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_GIF_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);
    ASSERT_STR_EQ(m.rs.img.reason, "");

    /* no graphics at all */
    m_profile(&m, 0, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, FIX_PNG_URI));
    ASSERT_STR_EQ(m.rs.img.reason, "no graphics support");

    /* sixel-only + PNG: the source is PNG but the stub header does not
     * DECODE (the sixel lane needs pixels), so it degrades at the pixel
     * prep — the same "undecodable source" rung a corrupt container
     * gets. The header still sniffed, for the marker. */
    m_profile(&m, 0, 0, 10, 20);
    m.profile.sixel = 1;
    ASSERT_FALSE(measure_src(&m, FIX_PNG_URI));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");
    ASSERT_EQ(m.rs.img.w, 64); /* the header still sniffed */
    nm_markdown_render_state_free(&m.rs);
}

/* The sixel lane: a real container decodes, fit-pads to the
 * cell-aligned pixel rect (1:1 top-left, transparent sliver), and
 * quantizes to INDEXED8 + a palette. */
static void test_measure_sixel_pads_to_cell_rect(void)
{
    M m;
    m_init(&m);
    m_profile(&m, 0, 0, 10, 20);
    m.profile.sixel = 1;

    /* a REAL 16x16 JPEG: 2 cols at 10x20 cells → 20x18 px (the largest
     * multiple of 6 that fits one 20px row); the 16x16 image sits 1:1
     * at the top-left, the 4px right / 2px bottom sliver transparent */
    ASSERT_TRUE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_SIXEL);
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_JPEG); /* the SOURCE */
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_INDEXED8);
    ASSERT_EQ(m.rs.img.disp_cols, 2);
    ASSERT_EQ(m.rs.img.disp_rows, 1);
    ASSERT_EQ(m.rs.img.pix_w, 20);
    ASSERT_EQ(m.rs.img.pix_h, 18);
    /* one index per pixel, and the palette is in the spec's range */
    ASSERT_EQ(m.rs.img.enc_len, (size_t)20 * 18);
    ASSERT_TRUE(m.rs.img.ncolors >= 1 &&
                m.rs.img.ncolors <= NM_IMAGE_SIXEL_MAX_COLORS);
    for (size_t i = 0; i < m.rs.img.enc_len; i++)
        ASSERT_TRUE(m.rs.img.enc[i] == NM_IMAGE_TRANSPARENT_INDEX ||
                    m.rs.img.enc[i] < m.rs.img.ncolors);
    for (int i = 0; i < m.rs.img.ncolors * 3; i++)
        ASSERT_TRUE(m.rs.img.palette[i] <= 100);
    /* the sliver (x>=16 or y>=16) is transparent; the placed image is
     * opaque (the JPEG quadrants carry alpha 255) */
    for (int y = 0; y < 18; y++)
        for (int x = 0; x < 20; x++) {
            unsigned char idx = m.rs.img.enc[y * 20 + x];
            if (x >= 16 || y >= 16)
                ASSERT_EQ(idx, NM_IMAGE_TRANSPARENT_INDEX);
            else
                ASSERT_TRUE(idx < m.rs.img.ncolors);
        }
    ASSERT_TRUE(m.rows >= 1);

    /* a sixel image whose cell height is unknown cannot be aligned, so
     * the tier degrades (the row count would be the terminal's guess) */
    m_profile(&m, 0, 0, 10, 0);
    m.profile.sixel = 1;
    ASSERT_FALSE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_STR_EQ(m.rs.img.reason, "cell size unknown");

    /* a cell under 6px breaks the band alignment the same way */
    m_profile(&m, 0, 0, 10, 5);
    m.profile.sixel = 1;
    ASSERT_FALSE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_STR_EQ(m.rs.img.reason, "cell size unknown");

    /* kitty + sixel: kitty wins the capability priority — a JPEG on
     * kitty takes the PNG prep lane, never the sixel lane */
    m_profile(&m, 1, 0, 10, 20);
    m.profile.sixel = 1;
    ASSERT_TRUE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);
    ASSERT_EQ(m.rs.img.render_format, NM_IMAGE_FMT_PNG);
    ASSERT_TRUE(m.rs.img.ncolors == 0);
    ASSERT_TRUE(strncmp((const char *)m.rs.img.enc, PNG_MAGIC, 8) == 0);

    nm_markdown_render_state_free(&m.rs);
}

/* The "if supported" front door (nm_image_supported) must answer
 * exactly what measure does: it is the same tier table, asked before
 * any bytes exist. */
static void test_supported_matches_the_tier_table(void)
{
    M m;
    m_init(&m);

    m_profile(&m, 1, 0, 10, 20); /* kitty: every wire container */
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_JPEG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_GIF));
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_UNKNOWN));

    m_profile(&m, 0, 1, 10, 20); /* iTerm2: every container */
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_JPEG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_GIF));
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_UNKNOWN));

    m_profile(&m, 0, 0, 10, 20); /* no kitty, no iTerm2 */
    m.profile.sixel = 1;         /* sixel takes every wire container */
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_JPEG));
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_GIF));
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_UNKNOWN));

    m_profile(&m, 0, 0, 10, 20); /* sixel but no usable cell size */
    m.profile.sixel = 1;
    m.profile.cell_h_px = 0;
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));

    m_profile(&m, 0, 0, 10, 20); /* sixel loses to kitty */
    m.profile.sixel = 1;
    m.profile.kitty_graphics = 1;
    ASSERT_TRUE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));

    m_profile(&m, 0, 0, 10, 20); /* no graphics at all */
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));

    /* An unresolved verdict answers no: the UI then leaves the image to
     * the submit echo, and nacre's gate holds the unit until it lands. */
    m_profile(&m, 1, 0, 10, 20);
    m.profile.resolved = 0;
    ASSERT_FALSE(nm_image_supported(&m.profile, NM_IMAGE_FMT_PNG));

    ASSERT_FALSE(nm_image_supported(NULL, NM_IMAGE_FMT_PNG));
    nm_markdown_render_state_free(&m.rs);
}

static void test_measure_display_math(void)
{
    M m;
    m_init(&m);

    /* unknown cell size: 1:1 aspect fallback (10x10); cols =
     * ceil(64/10) = 7, rows = ceil(32/10) = 4 */
    m_profile(&m, 1, 0, 0, 0);
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    ASSERT_EQ(m.rs.img.disp_cols, 7);
    ASSERT_EQ(m.rs.img.disp_rows, 4);

    /* width clamp: a 4-column budget shrinks the reservation; the
     * height follows the fit width (32*40/64 = 20 → one 20px row) */
    m_profile(&m, 1, 0, 10, 20);
    m.rs.width = 4;
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    ASSERT_EQ(m.rs.img.disp_cols, 4);
    ASSERT_EQ(m.rs.img.disp_rows, 1);

    /* rows are the image's OWN height in cells, not the aspect of the
     * ceiled width: 64x32 at 9x16 cells is 8 cols (72px) but still 2
     * rows (32/16), where the old width-aspect formula ceil'd to 3 */
    m_profile(&m, 1, 0, 9, 16);
    m.rs.width = 80;
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    ASSERT_EQ(m.rs.img.disp_cols, 8);
    ASSERT_EQ(m.rs.img.disp_rows, 2);
    ASSERT_EQ(m.rs.img.pix_w, 72);
    ASSERT_EQ(m.rs.img.pix_h, 32);
    nm_markdown_render_state_free(&m.rs);
}

static void test_measure_remote_and_malformed(void)
{
    M m;
    m_init(&m);

    /* remote URL: not fetched by design */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "https://example.com/cat.png"));
    ASSERT_STR_EQ(m.rs.img.reason, "remote - not fetched");

    /* malformed base64: garbage character */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "data:image/png;base64,iVB?"));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");

    /* malformed base64: length not a multiple of 4 */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "data:image/png;base64,iVBO"));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");

    /* unknown container: decodes, but no dims */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "data:image/png;base64,QUFBQUFBQUFB"));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");

    /* not an image mime at all */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "data:text/plain;base64,QUFB"));
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");
    nm_markdown_render_state_free(&m.rs);
}

/* A payload over the former display cap is NOT refused for its SIZE:
 * the bytes are already in the conversation (the attach cap is what
 * let them in), so the loader keeps the WHOLE payload and the slot's
 * size is the payload's own. This blob is a real PNG
 * header plus padding, so it sniffs 64x32 but does not DECODE — it
 * degrades at the prep's "undecodable" rung, never at a size gate, and
 * the marker still names the full payload size. */
static void test_measure_large_data_uri_loads_full(void)
{
    M m;
    m_init(&m);
    m_profile(&m, 1, 0, 10, 20);
    /* the real PNG header first (so the head sniff yields dims), then
     * padding well past the old 1 MiB display cap */
    size_t pad = 2 * 1024 * 1024; /* base64 chars -> 1.5 MiB decoded */
    size_t total = strlen("data:image/png;base64,") + strlen(FIX_PNG_B64) +
                   pad;
    char *src = malloc(total + 1);
    ASSERT_NOT_NULL(src);
    strcpy(src, "data:image/png;base64,");
    strcat(src, FIX_PNG_B64);
    memset(src + strlen(src), 'A', pad);
    src[total] = '\0';

    int ok = measure_src(&m, src);
    size_t b64_len = strlen(FIX_PNG_B64) + pad;
    size_t decoded = b64_len / 4 * 3;
    free(src);

    ASSERT_FALSE(ok); /* undecodable, NOT oversize */
    ASSERT_STR_EQ(m.rs.img.reason, "undecodable source");
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_PNG);
    ASSERT_EQ(m.rs.img.w, 64);
    ASSERT_EQ(m.rs.img.h, 32);
    /* the WHOLE payload decoded: the slot's len — and so the marker's
     * size — is the payload's, never a probe head's */
    ASSERT_EQ(m.rs.img.len, decoded);
    ASSERT_EQ(m.rs.img.src_bytes, decoded);
    ASSERT_TRUE(m.rs.img.src_bytes > 1024 * 1024);
    nm_markdown_render_state_free(&m.rs);
}

/* A local path is read bounded by the WIRE cap (the attach's own
 * bound), and a file over it degrades to a marker whose SIZE is the
 * FILE's: the probe held only a 64-byte head, and printing that as the
 * size is exactly the "48 B — too large" bug. */
static void test_measure_local_file_over_wire_cap_marker(void)
{
    M m;
    m_init(&m);
    char cwd[256];
    if (!getcwd(cwd, sizeof(cwd)))
        strcpy(cwd, ".");
    char path[512];
    snprintf(path, sizeof(path), "%s/nm_img_big_%ld.png", cwd,
             (long)getpid());
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(FIX_PNG, 1, sizeof(FIX_PNG), f);
    ASSERT_EQ(fseek(f, (long)NM_IMAGE_MAX_WIRE_BYTES, SEEK_SET), 0);
    fputc('x', f); /* file_bytes == cap + 1 */
    fclose(f);

    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, path));
    ASSERT_STR_EQ(m.rs.img.reason, "too large");
    /* format and dims come from the probe's head... */
    ASSERT_EQ(m.rs.img.format, NM_IMAGE_FMT_PNG);
    ASSERT_EQ(m.rs.img.w, 64);
    ASSERT_EQ(m.rs.img.h, 32);
    /* ...the size is the FILE's... */
    ASSERT_EQ(m.rs.img.src_bytes, NM_IMAGE_MAX_WIRE_BYTES + 1);
    /* ...and the head itself was never kept (nothing to render) */
    ASSERT_EQ(m.rs.img.len, 0u);

    unlink(path);
    nm_markdown_render_state_free(&m.rs);
}

static void test_measure_local_file(void)
{
    M m;
    m_init(&m);
    char cwd[256];
    if (!getcwd(cwd, sizeof(cwd)))
        strcpy(cwd, ".");
    char path[512];
    snprintf(path, sizeof(path), "%s/nm_img_test_%ld.png", cwd,
             (long)getpid());
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(FIX_PNG_REAL, 1, sizeof(FIX_PNG_REAL), f);
    fclose(f);

    m_profile(&m, 1, 0, 10, 20);
    ASSERT_TRUE(measure_src(&m, path));
    ASSERT_EQ(m.rs.img.w, 64);
    ASSERT_EQ(m.rs.img.transport, TUI_IMAGE_KITTY);

    /* unreadable path: degrade with a reason */
    m_profile(&m, 1, 0, 10, 20);
    ASSERT_FALSE(measure_src(&m, "/nonexistent-dir-will-not-exist/x.png"));
    ASSERT_STR_EQ(m.rs.img.reason, "source unreadable");

    unlink(path);
    nm_markdown_render_state_free(&m.rs);
}

static void test_slot_reuse_grows_once(void)
{
    M m;
    m_init(&m);
    m_profile(&m, 0, 1, 10, 20);
    ASSERT_TRUE(measure_src(&m, FIX_PNG_REAL_URI));
    size_t cap1 = m.rs.img.cap;
    unsigned char *p1 = m.rs.img.data;
    ASSERT_TRUE(cap1 > 0);
    ASSERT_TRUE(p1 != NULL);

    /* a second image on the SAME render state (the slot is the app's,
     * not the unit's): same cap, same pointer */
    m.blk.image_id = 2;
    ASSERT_TRUE(measure_src(&m, FIX_JPEG_REAL_URI));
    ASSERT_EQ(m.rs.img.cap, cap1);
    ASSERT_TRUE(m.rs.img.data == p1);
    ASSERT_EQ(m.rs.img.image_id, 2);
    nm_markdown_render_state_free(&m.rs);
}

/* ---------------------------------------------------------------- */
/* Integration: real transcript + runtime + the real renderer pair   */
/* ---------------------------------------------------------------- */

#define OUT_CAP (256 * 1024)

typedef struct
{
    TuiTranscript *t;
    TuiRuntime *rt;
    FILE *out;
    char *text;
    NmMarkdown m0, m1;
    TuiStreamSpec streams[2];
    const TuiClassifier *classifiers[2];
    NmMarkdownRenderState rs;
    DynamicBuffer *view;
} IH;

static const char *ih_read(IH *h)
{
    fflush(h->out);
    long pos = ftell(h->out);
    rewind(h->out);
    size_t n = fread(h->text, 1, OUT_CAP - 1, h->out);
    h->text[n] = '\0';
    fseek(h->out, pos, SEEK_SET);
    return h->text;
}

static const char *ih_view(IH *h)
{
    dynamic_buffer_clear(h->view);
    tui_transcript_view(h->t, h->view, 60, 10);
    return h->view->data;
}

static IH *ih_new_prof(int kitty, int iterm2)
{
    IH *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->view = dynamic_buffer_create(4096);

    nm_markdown_init(&h->m0);
    nm_markdown_init(&h->m1);
    h->streams[0].name = "content";
    h->streams[1].name = "reasoning";
    h->classifiers[0] = nm_markdown_classifier(&h->m0);
    h->classifiers[1] = nm_markdown_classifier(&h->m1);
    nm_markdown_render_state_init(&h->rs);
    h->rs.width = 60;

    TuiTranscriptConfig cfg = {
        .render_block = nm_markdown_render_block,
        .render_live = nm_markdown_render_live,
        .measure_image = nm_image_measure,
        .render_image = nm_image_render,
        .streams = h->streams,
        .classifiers = h->classifiers,
        .n_streams = 2,
        .user_data = &h->rs,
    };
    h->t = tui_transcript_create(&cfg);
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt = tui_runtime_create((TuiComponent *)tui_transcript_component(h->t),
                               h->t, &rcfg);
    if (!h->text || !h->out || !h->t || !h->rt || !h->view) {
        if (h->rt)
            tui_runtime_free(h->rt); /* frees the transcript */
        else if (h->t)
            tui_transcript_free(h->t);
        if (h->out)
            fclose(h->out);
        free(h->text);
        free(h);
        return NULL;
    }
    tui_runtime_set_transcript(h->rt, h->t);
    tui_runtime_send(h->rt, tui_msg_window_size(60, 10));

    /* a resolved profile: kitty and/or iTerm2 */
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;
    h->rt->profile.cell_w_px = 10;
    h->rt->profile.cell_h_px = 20;
    h->rt->profile.kitty_graphics = kitty;
    h->rt->profile.iterm2_images = iterm2;
    return h;
}

static IH *ih_new(int kitty) { return ih_new_prof(kitty, 0); }

/* A sixel-only terminal: no kitty graphics, no iTerm2 images. */
static IH *ih_new_sixel(void)
{
    IH *h = ih_new_prof(0, 0);
    if (!h)
        return NULL;
    h->rt->profile.sixel = 1;
    return h;
}

static void ih_free(IH *h)
{
    if (h->rt)
        tui_runtime_free(h->rt);
    if (h->out)
        fclose(h->out);
    nm_markdown_render_state_free(&h->rs);
    free(h->text);
    dynamic_buffer_destroy(h->view);
    free(h);
}

static void ih_send(IH *h, TuiMsg msg)
{
    tui_runtime_send(h->rt, msg);
    tui_msg_free(&msg);
}

static void ih_flush(IH *h) { tui_runtime_flush(h->rt); }

/* End the stream: a block-granular unit that carried the model's blank
 * line finalizes here (the blank rides the block, it no longer ends
 * it). */
static void ih_end(IH *h)
{
    ih_send(h, tui_msg_stream_end(0));
    ih_flush(h);
}

static void test_integration_kitty_commits_apc(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    char line[512];
    snprintf(line, sizeof(line), "![pic](%s)\n\n", FIX_PNG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    ih_flush(h);

    ASSERT_EQ(tui_transcript_commit_count(h->t), 1u);
    const char *out = ih_read(h);
    /* the golden transport head: kitty APC (a=T transmit-and-display),
     * the CELL BOX 7 cols x 2 rows at 10x20 cells = 70x40 px, id 1 */
    ASSERT_TRUE(strstr(out,
                       "\x1b_Ga=T,f=100,s=70,v=40,c=7,r=2,i=1,q=2,C=1;") !=
                NULL);
    /* the payload is the DERIVED cell-box PNG, never the source bytes */
    ASSERT_TRUE(strstr(out, FIX_PNG_REAL_B64) == NULL);

    /* decode the committed payload: 70x40, the source 1:1 at top-left,
     * the sliver transparent — the terminal's scale-to-cells is then an
     * identity (the chafa rule, end to end through nacre's framing) */
    const char *semi = strchr(strstr(out, "\x1b_Ga=T,f=100"), ';');
    const char *st = strstr(semi, "\x1b\\");
    ASSERT_NOT_NULL(semi);
    ASSERT_NOT_NULL(st);
    size_t b64_len = (size_t)(st - semi - 1);
    unsigned char *png = malloc(b64_len + 1);
    ASSERT_NOT_NULL(png);
    long n = nm_image_b64_decode(semi + 1, b64_len, png, b64_len + 1);
    ASSERT_TRUE(n > 0);
    int dw = 0, dh = 0;
    unsigned char *rgba = NULL;
    ASSERT_EQ(nm_image_decode_rgba(png, (size_t)n, &dw, &dh, &rgba),
              NM_CODEC_OK);
    free(png);
    ASSERT_EQ(dw, 70);
    ASSERT_EQ(dh, 40);
    ASSERT_EQ(rgba[(0 * 70 + 0) * 4 + 0], 255); /* red quadrant, 1:1 */
    ASSERT_EQ(rgba[(0 * 70 + 64) * 4 + 3], 0);  /* right sliver */
    ASSERT_EQ(rgba[(32 * 70 + 0) * 4 + 3], 0);  /* bottom sliver */
    free(rgba);

    /* the following unit lands below the image's rows */
    const char *img = strstr(out, "\x1b_G");
    const char *after = strstr(out, "after");
    ASSERT_TRUE(img && after && after > img);

    ih_free(h);
}

/* A model-authored image line followed IMMEDIATELY by a non-blank line
 * (no blank between): the image block owns one line, so the classifier
 * ends it there and the picture still renders — the APC is committed,
 * and the model's sentence is a row of its own below the image's rows.
 * The swallowed version committed no APC at all (the block's text held
 * two lines, so the measure failed: marker + the sentence lost). */
static void test_integration_image_then_text_still_renders(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line),
             "![pic](%s)\nthe sentence the model wrote\n", FIX_PNG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);
    ih_end(h);

    const char *out = ih_read(h);
    const char *apc = strstr(out, "\x1b_Ga=T,f=100");
    ASSERT_NOT_NULL(apc);
    /* no marker row (U+259A): the picture rendered, it did not degrade */
    ASSERT_TRUE(strstr(out, "\xe2\x96\x92") == NULL);
    /* and the sentence follows the image's rows */
    const char *sentence = strstr(out, "the sentence the model wrote\r\n");
    ASSERT_NOT_NULL(sentence);
    ASSERT_TRUE(sentence > apc);

    ih_free(h);
}

/* A JPEG on a kitty-only terminal commits as a kitty APC whose payload
 * is a DERIVED PNG — never the source JPEG bytes, and never a marker.
 * The transcode is display-local; the wire bytes are untouched. */
static void test_integration_kitty_transcodes_jpeg(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line), "![pic](%s)\n\n", FIX_JPEG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);
    ih_end(h);

    ASSERT_EQ(tui_transcript_commit_count(h->t), 1u);
    const char *out = ih_read(h);
    /* a kitty f=100 APC... */
    ASSERT_TRUE(strstr(out, "\x1b_Ga=T,f=100,") != NULL);
    /* ...carrying PNG magic (the base64 of "\x89PNG\r\n" leads the
     * payload) — the DERIVED container, not the source JPEG */
    ASSERT_TRUE(strstr(out, "iVBORw0K") != NULL);
    /* never the JPEG source, and never a marker */
    ASSERT_TRUE(strstr(out, FIX_JPEG_REAL_B64) == NULL);
    ASSERT_TRUE(strstr(out, "undecodable") == NULL);
    ASSERT_TRUE(strstr(out, "format not supported") == NULL);

    ih_free(h);
}

/* sixel: the commit carries one DCS (nacre framing the app's quantized
 * payload) and NO row terminator of its own: the terminal lands the
 * text cursor BELOW the picture, so the row closes without a break (one
 * would leave a blank line under the image). The ONE CRLF that follows
 * the ST is the blank row the block carried. */
static void test_integration_sixel_commits_dcs(void)
{
    IH *h = ih_new_sixel();
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line), "![pic](%s)\n\n", FIX_JPEG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    ih_flush(h);

    ASSERT_EQ(tui_transcript_commit_count(h->t), 1u);
    const char *out = ih_read(h);
    /* the DCS head: P1=0/P2=1/P3=0, square pixels, the cell-aligned
     * rect (16x16 fit to 2 cols at 10x20 cells → 20x18 px) */
    ASSERT_TRUE(strstr(out, "\x1bP0;1;0q\"1;1;20;18") != NULL);
    /* a palette definition in the spec's 0-100 range */
    ASSERT_TRUE(strstr(out, ";2;") != NULL);
    /* the ST, then the blank row the block carried — ONE CRLF, never
     * two: the image's own row closed without a terminator */
    const char *st = strstr(out, "\x1b\\");
    ASSERT_NOT_NULL(st);
    ASSERT_TRUE(strncmp(st + 2, "\r\n", 2) == 0);
    ASSERT_TRUE(strncmp(st + 2, "\r\n\r\n", 4) != 0);
    const char *after = strstr(out, "after");
    ASSERT_TRUE(after && after > st);
    /* never the source payload, never a marker */
    ASSERT_TRUE(strstr(out, FIX_JPEG_REAL_B64) == NULL);
    ASSERT_TRUE(strstr(out, "undecodable") == NULL);

    ih_free(h);
}

/* The image row closes WITHOUT a terminator on the transports whose
 * terminal lands the cursor below the picture (sixel, iTerm2): the next
 * unit's bytes follow the image's own terminator right away — a break
 * would leave a blank line under the image. The block here carries NO
 * trailing blank, so the ONE CRLF the old framing wrote would be the
 * image's, and its absence is the whole difference. */
static void test_integration_sixel_row_closes_without_terminator(void)
{
    IH *h = ih_new_sixel();
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line), "![pic](%s)\n", FIX_JPEG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    ih_flush(h);

    const char *out = ih_read(h);
    const char *st = strstr(out, "\x1b\\");
    ASSERT_NOT_NULL(st);
    /* the next unit's bytes come right after the ST — no CRLF */
    ASSERT_TRUE(strncmp(st + 2, "\r\n", 2) != 0);
    const char *after = strstr(out, "after");
    ASSERT_TRUE(after && after > st);

    ih_free(h);
}

/* The same rule on the iTerm2 lane: the BEL that ends the 1337 payload
 * is followed by the next unit's bytes, with no terminator between. */
static void test_integration_iterm2_row_closes_without_terminator(void)
{
    IH *h = ih_new_prof(0, 1);
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line), "![pic](%s)\n", FIX_JPEG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    ih_flush(h);

    const char *out = ih_read(h);
    const char *bel = strstr(out, "\x07");
    ASSERT_NOT_NULL(bel);
    ASSERT_TRUE(strncmp(bel + 1, "\r\n", 2) != 0);
    const char *after = strstr(out, "after");
    ASSERT_TRUE(after && after > bel);

    ih_free(h);
}

/* On iTerm2 the display payload is the DERIVED cell-box PNG (the prep
 * every raster lane runs), never the source JPEG bytes: the 1337
 * payload leads with the PNG magic's base64. */
static void test_integration_iterm2_carries_derived_png(void)
{
    IH *h = ih_new_prof(0, 1);
    ASSERT_NOT_NULL(h);

    char line[2048];
    snprintf(line, sizeof(line), "![pic](%s)\n\n", FIX_JPEG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);
    ih_end(h);

    const char *out = ih_read(h);
    ASSERT_TRUE(strstr(out, "1337;File=inline=1") != NULL);
    ASSERT_TRUE(strstr(out, "iVBORw0K") != NULL);        /* the derived PNG */
    ASSERT_TRUE(strstr(out, FIX_JPEG_REAL_B64) == NULL); /* not the source */
    ASSERT_TRUE(strstr(out, "\x1b_G") == NULL);

    ih_free(h);
}

static void test_integration_dumb_terminal_gets_marker(void)
{
    IH *h = ih_new(0);
    ASSERT_NOT_NULL(h);

    char line[256];
    snprintf(line, sizeof(line), "![pic](%s)\n\n", FIX_PNG_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);
    ih_end(h);

    ASSERT_EQ(tui_transcript_commit_count(h->t), 1u);
    const char *out = ih_read(h);
    /* the marker carries alt, format, dims, and the reason */
    ASSERT_TRUE(strstr(out, "pic") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "no graphics support") != NULL);
    /* and never the payload */
    ASSERT_TRUE(strstr(out, FIX_PNG_B64) == NULL);
    ASSERT_TRUE(strstr(out, "\x1b_G") == NULL);

    ih_free(h);
}

static void test_integration_remote_url_marker(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    ih_send(h, tui_msg_stream_delta(0, "![cat](https://x/y.png)\n\n", 26));
    ih_flush(h);
    ih_end(h);
    const char *out = ih_read(h);
    ASSERT_TRUE(strstr(out, "cat") != NULL);
    ASSERT_TRUE(strstr(out, "remote - not fetched") != NULL);
    ASSERT_TRUE(strstr(out, "\x1b_G") == NULL);

    ih_free(h);
}

/* The marker's size is the SOURCE's byte count, not the probe head's:
 * an over-the-cap local file (the probe holds 64 bytes) must report the
 * file's size, never "64 B" — the shape of the "48 B — too large"
 * report a 2.3 MiB attachment produced. */
static void test_integration_marker_size_is_the_source_size(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    char cwd[256];
    if (!getcwd(cwd, sizeof(cwd)))
        strcpy(cwd, ".");
    char path[512];
    snprintf(path, sizeof(path), "%s/nm_img_marker_%ld.png", cwd,
             (long)getpid());
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fwrite(FIX_PNG, 1, sizeof(FIX_PNG), f);
    ASSERT_EQ(fseek(f, (long)NM_IMAGE_MAX_WIRE_BYTES, SEEK_SET), 0);
    fputc('x', f); /* file_bytes == cap + 1 */
    fclose(f);

    char line[600];
    snprintf(line, sizeof(line), "![big](%s)\n\n", path);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);
    ih_end(h);

    const char *out = ih_read(h);
    ASSERT_TRUE(strstr(out, "big") != NULL);
    ASSERT_TRUE(strstr(out, "PNG 64x32") != NULL);
    ASSERT_TRUE(strstr(out, "8.0 MiB") != NULL); /* the FILE's size */
    ASSERT_TRUE(strstr(out, "too large") != NULL);
    ASSERT_TRUE(strstr(out, "64 B") == NULL); /* never the head's */
    ASSERT_TRUE(strstr(out, "\x1b_G") == NULL);

    unlink(path);
    ih_free(h);
}

static void test_integration_live_placeholder_not_payload(void)
{
    IH *h = ih_new(1);
    ASSERT_NOT_NULL(h);

    /* the image line completes but its blank terminator has not
     * arrived: the block is LIVE and the region is the one-row
     * placeholder, never the payload */
    char line[512];
    snprintf(line, sizeof(line), "![pic](%s)\n", FIX_PNG_REAL_URI);
    ih_send(h, tui_msg_stream_delta(0, line, strlen(line)));
    ih_flush(h);

    const char *v = ih_view(h);
    ASSERT_TRUE(strstr(v, "pic") != NULL);
    ASSERT_TRUE(strstr(v, "so far") != NULL);
    ASSERT_TRUE(strstr(v, FIX_PNG_REAL_B64) == NULL);

    /* the blank line arrives — the block carries it and stays live —
     * and stream end commits the image (the profile is kitty) */
    ih_send(h, tui_msg_stream_delta(0, "\n", 1));
    ih_flush(h);
    ih_end(h);
    ASSERT_TRUE(strstr(ih_read(h), "\x1b_Ga=T,f=100") != NULL);

    ih_free(h);
}

/* ---------------------------------------------------------------- */
/* The byte half (src/image_bytes.c): base64, data URLs, sniffing, */
/* the file probe. Pure C — no nacre on this path, which is the point  */
/* (session.c links it too).                                          */
/* ---------------------------------------------------------------- */

static void test_bytes_sniff_formats(void)
{
    int w = 0, h = 0;

    ASSERT_EQ(nm_image_sniff(FIX_PNG, sizeof(FIX_PNG), &w, &h),
              NM_IMAGE_FMT_PNG);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);

    ASSERT_EQ(nm_image_sniff(FIX_JPEG, sizeof(FIX_JPEG), &w, &h),
              NM_IMAGE_FMT_JPEG);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);

    ASSERT_EQ(nm_image_sniff(FIX_GIF, sizeof(FIX_GIF), &w, &h),
              NM_IMAGE_FMT_GIF);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);

    /* not a container we know: unknown, dims untouched */
    static const unsigned char junk[] = "plain text, not an image at all";
    w = 7;
    h = 9;
    ASSERT_EQ(nm_image_sniff_kind(junk, sizeof(junk) - 1, &w, &h),
              NM_IMAGE_KIND_UNKNOWN);
    ASSERT_EQ(w, 7);
    ASSERT_EQ(h, 9);

    /* WebP: recognised, with dims from all three chunk shapes... */
    ASSERT_EQ(nm_image_sniff_kind(FIX_WEBP, sizeof(FIX_WEBP), &w, &h),
              NM_IMAGE_KIND_WEBP);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);
    ASSERT_EQ(nm_image_sniff_kind(FIX_WEBP_VP8, sizeof(FIX_WEBP_VP8), &w, &h),
              NM_IMAGE_KIND_WEBP);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);
    ASSERT_EQ(nm_image_sniff_kind(FIX_WEBP_VP8L, sizeof(FIX_WEBP_VP8L), &w, &h),
              NM_IMAGE_KIND_WEBP);
    ASSERT_EQ(w, 64);
    ASSERT_EQ(h, 32);

    /* ...and recognised is NOT capability: the wire answer for it is
     * UNKNOWN, which is what keeps it off the attach path */
    ASSERT_EQ(nm_image_sniff(FIX_WEBP, sizeof(FIX_WEBP), &w, &h),
              NM_IMAGE_FMT_UNKNOWN);

    /* a truncated RIFF (no room for the canvas) is not a container */
    ASSERT_EQ(nm_image_sniff_kind(FIX_WEBP, 16, &w, &h),
              NM_IMAGE_KIND_UNKNOWN);
}

static void test_bytes_format_names_and_mime(void)
{
    ASSERT_STR_EQ(nm_image_format_name(NM_IMAGE_FMT_PNG), "PNG");
    ASSERT_STR_EQ(nm_image_format_name(NM_IMAGE_FMT_JPEG), "JPEG");
    ASSERT_STR_EQ(nm_image_format_name(NM_IMAGE_FMT_GIF), "GIF");
    ASSERT_STR_EQ(nm_image_format_name(NM_IMAGE_FMT_UNKNOWN), "image");

    ASSERT_STR_EQ(nm_image_format_mime(NM_IMAGE_FMT_PNG), "image/png");
    ASSERT_STR_EQ(nm_image_format_mime(NM_IMAGE_FMT_JPEG), "image/jpeg");
    ASSERT_STR_EQ(nm_image_format_mime(NM_IMAGE_FMT_GIF), "image/gif");
    ASSERT_NULL(nm_image_format_mime(NM_IMAGE_FMT_UNKNOWN));

    ASSERT_EQ(nm_image_format_from_mime("image/png", 9), NM_IMAGE_FMT_PNG);
    ASSERT_EQ(nm_image_format_from_mime("image/jpeg", 10), NM_IMAGE_FMT_JPEG);
    ASSERT_EQ(nm_image_format_from_mime("image/gif", 9), NM_IMAGE_FMT_GIF);
    ASSERT_EQ(nm_image_format_from_mime("text/plain", 10),
              NM_IMAGE_FMT_UNKNOWN);
    /* the length is part of the match: a prefix is not the type */
    ASSERT_EQ(nm_image_format_from_mime("image/png;charset=x", 9),
              NM_IMAGE_FMT_PNG);
    ASSERT_EQ(nm_image_format_from_mime("image/pn", 8), NM_IMAGE_FMT_UNKNOWN);

    /* The recognition vocabulary is wider than the wire's, and the ONE
     * kind → format conversion is where "may it be sent?" is answered:
     * WebP is named but never attachable. */
    ASSERT_STR_EQ(nm_image_kind_name(NM_IMAGE_KIND_PNG), "PNG");
    ASSERT_STR_EQ(nm_image_kind_name(NM_IMAGE_KIND_JPEG), "JPEG");
    ASSERT_STR_EQ(nm_image_kind_name(NM_IMAGE_KIND_GIF), "GIF");
    ASSERT_STR_EQ(nm_image_kind_name(NM_IMAGE_KIND_WEBP), "WebP");
    ASSERT_STR_EQ(nm_image_kind_name(NM_IMAGE_KIND_UNKNOWN), "image");
    ASSERT_EQ(nm_image_format_from_kind(NM_IMAGE_KIND_PNG), NM_IMAGE_FMT_PNG);
    ASSERT_EQ(nm_image_format_from_kind(NM_IMAGE_KIND_JPEG), NM_IMAGE_FMT_JPEG);
    ASSERT_EQ(nm_image_format_from_kind(NM_IMAGE_KIND_GIF), NM_IMAGE_FMT_GIF);
    ASSERT_EQ(nm_image_format_from_kind(NM_IMAGE_KIND_WEBP),
              NM_IMAGE_FMT_UNKNOWN);
    ASSERT_EQ(nm_image_format_from_kind(NM_IMAGE_KIND_UNKNOWN),
              NM_IMAGE_FMT_UNKNOWN);
    /* a container the wire takes always HAS a MIME type (the data URL
     * builder's contract); a recognised-but-unattachable one has none */
    ASSERT_NOT_NULL(nm_image_format_mime(NM_IMAGE_FMT_PNG));
    ASSERT_NULL(nm_image_format_mime(
        nm_image_format_from_kind(NM_IMAGE_KIND_WEBP)));
}

/* The one spelling of an image's facts (the attach lines, read_file's
 * summary and its refusals, ask mode) and the attachable set as prose
 * (derived, so a refusal line cannot drift from the wire's answer). */
static void test_bytes_describe_and_attachable_list(void)
{
    char buf[NM_IMAGE_DESC_MAX];

    nm_image_describe("PNG", 64, 32, 24, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "PNG 64x32, 24 B");
    nm_image_describe("WebP", 1427, 1848, 401672, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "WebP 1427x1848, 392.3 KiB");
    /* dims unknown: named and sized, never a "0x0" */
    nm_image_describe("JPEG", 0, 0, 30, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "JPEG, 30 B");
    /* a NULL or empty name still reads */
    nm_image_describe(NULL, 0, 0, 0, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "image, 0 B");
    nm_image_describe("", 8, 8, 1024, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "image 8x8, 1.0 KiB");

    char list[NM_IMAGE_DESC_MAX];
    ASSERT_EQ(nm_image_attachable_list(list, sizeof(list)), strlen(list));
    ASSERT_STR_EQ(list, "PNG/JPEG/GIF");
    /* derived from the MIME contract, not spelled: every wire format is
     * in it, and the recognition-only one is not */
    ASSERT_NOT_NULL(strstr(list, nm_image_format_name(NM_IMAGE_FMT_PNG)));
    ASSERT_NOT_NULL(strstr(list, nm_image_format_name(NM_IMAGE_FMT_JPEG)));
    ASSERT_NOT_NULL(strstr(list, nm_image_format_name(NM_IMAGE_FMT_GIF)));
    ASSERT_TRUE(strstr(list, nm_image_kind_name(NM_IMAGE_KIND_WEBP)) == NULL);
    /* a cap too small truncates rather than overflowing */
    char tiny[5];
    nm_image_attachable_list(tiny, sizeof(tiny));
    ASSERT_TRUE(strlen(tiny) < sizeof(tiny));
}

/* Encode → decode is the identity, and the encoder's output is the
 * standard alphabet with '=' padding (the data-URL contract). */
static void test_bytes_b64_roundtrip(void)
{
    static const struct
    {
        const char *in;
        const char *want;
    } cases[] = {
        { "", "" },
        { "f", "Zg==" },
        { "fo", "Zm8=" },
        { "foo", "Zm9v" },
        { "foob", "Zm9vYg==" },
        { "fooba", "Zm9vYmE=" },
        { "foobar", "Zm9vYmFy" },
        /* every alphabet edge: '+', '/', and the 62/63 values */
        { "\xfb\xff\xfe", "+//+" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t n = strlen(cases[i].in);
        size_t enc_len = 0;
        char *enc = nm_image_b64_encode((const unsigned char *)cases[i].in, n,
                                        &enc_len);
        ASSERT_NOT_NULL(enc);
        ASSERT_STR_EQ(enc, cases[i].want);
        ASSERT_EQ(enc_len, strlen(cases[i].want));

        unsigned char back[32];
        long dn = nm_image_b64_decode(enc, enc_len, back, sizeof(back));
        ASSERT_EQ((size_t)dn, n);
        ASSERT_TRUE(memcmp(back, cases[i].in, n) == 0);
        free(enc);
    }

    /* the encoder handles bytes a string literal cannot carry */
    static const unsigned char raw[] = { 0x00, 0x01, 0xFF, 0x80 };
    size_t enc_len = 0;
    char *enc = nm_image_b64_encode(raw, sizeof(raw), &enc_len);
    ASSERT_NOT_NULL(enc);
    ASSERT_STR_EQ(enc, "AAH/gA==");
    free(enc);

    /* malformed input is refused, never half-decoded */
    unsigned char dst[16];
    ASSERT_EQ(nm_image_b64_decode("iVB", 3, dst, sizeof(dst)), -1);  /* len%4 */
    ASSERT_EQ(nm_image_b64_decode("iVB?", 4, dst, sizeof(dst)), -1); /* alpha */
    ASSERT_EQ(nm_image_b64_decode("iV=O", 4, dst, sizeof(dst)), -1); /* pad */
    ASSERT_EQ(nm_image_b64_decode("AAAA====", 8, dst, sizeof(dst)), -1);
    /* too small a destination is refused, not overflowed */
    ASSERT_EQ(nm_image_b64_decode("Zm9vYmFy", 8, dst, 2), -1);
}

static void test_bytes_data_url(void)
{
    size_t url_len = 0;
    char *url = nm_image_data_url(NM_IMAGE_FMT_PNG, FIX_PNG, sizeof(FIX_PNG),
                                  &url_len);
    ASSERT_NOT_NULL(url);
    ASSERT_EQ(url_len, strlen(url));
    ASSERT_TRUE(strncmp(url, "data:image/png;base64,", 22) == 0);
    /* the payload round-trips back to the exact bytes: the data URL IS
     * the canonical image representation (attach stores this string) */
    const char *payload = url + 22;
    unsigned char back[64];
    long n = nm_image_b64_decode(payload, strlen(payload), back, sizeof(back));
    ASSERT_EQ((long)sizeof(FIX_PNG), n);
    ASSERT_TRUE(memcmp(back, FIX_PNG, sizeof(FIX_PNG)) == 0);
    free(url);

    /* an unknown container has no MIME type, so it has no data URL */
    ASSERT_NULL(nm_image_data_url(NM_IMAGE_FMT_UNKNOWN, FIX_PNG,
                                  sizeof(FIX_PNG), NULL));
}

/* Write a byte blob to a scratch file in the cwd (the suite's usual
 * temp-file shape: build/tests is the working directory). */
static void probe_write_file(const char *name, const void *bytes, size_t len)
{
    FILE *f = fopen(name, "wb");
    if (!f)
        return;
    if (len)
        fwrite(bytes, 1, len, f);
    fclose(f);
}

static void test_bytes_file_probe(void)
{
    /* NOT named `far': MinGW's legacy windows.h spells that an empty
     * macro (the old 16-bit near/far pointer qualifiers), so
     * `unlink(far)' compiles to `unlink()' and the Windows job fails
     * on a name, not on a bug. */
    char png[128], jpg[128], gif[128], webp[128], farjpg[128], nosof[128];
    char txt[128], empty[128];
    snprintf(png, sizeof(png), "nm_probe_%ld.png", (long)getpid());
    snprintf(jpg, sizeof(jpg), "nm_probe_%ld.jpg", (long)getpid());
    snprintf(gif, sizeof(gif), "nm_probe_%ld.gif", (long)getpid());
    snprintf(webp, sizeof(webp), "nm_probe_%ld.webp", (long)getpid());
    snprintf(farjpg, sizeof(farjpg), "nm_probe_%ld_far.jpg", (long)getpid());
    snprintf(nosof, sizeof(nosof), "nm_probe_%ld_nosof.jpg", (long)getpid());
    snprintf(txt, sizeof(txt), "nm_probe_%ld.txt", (long)getpid());
    snprintf(empty, sizeof(empty), "nm_probe_%ld.empty", (long)getpid());
    probe_write_file(png, FIX_PNG, sizeof(FIX_PNG));
    probe_write_file(jpg, FIX_JPEG, sizeof(FIX_JPEG));
    probe_write_file(gif, FIX_GIF, sizeof(FIX_GIF));
    probe_write_file(webp, FIX_WEBP, sizeof(FIX_WEBP));
    probe_write_file(txt, "not an image", 12);
    probe_write_file(empty, NULL, 0);

    NmImageProbe p;

    /* a readable container: bytes + kind + dims, under the cap */
    ASSERT_EQ(nm_image_file_probe(png, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_OK);
    ASSERT_EQ(p.len, sizeof(FIX_PNG));
    ASSERT_EQ(p.file_bytes, sizeof(FIX_PNG));
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_PNG);
    ASSERT_EQ(p.w, 64);
    ASSERT_EQ(p.h, 32);
    ASSERT_TRUE(memcmp(p.bytes, FIX_PNG, sizeof(FIX_PNG)) == 0);
    nm_image_probe_free(&p);
    ASSERT_NULL(p.bytes);

    ASSERT_EQ(nm_image_file_probe(jpg, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_OK);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_JPEG);
    ASSERT_EQ(p.w, 64);
    ASSERT_EQ(p.h, 32);
    nm_image_probe_free(&p);

    ASSERT_EQ(nm_image_file_probe(gif, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_OK);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_GIF);
    nm_image_probe_free(&p);

    /* a container we RECOGNISE but the wire does not take: ERR_UNKNOWN
     * (no wire format), with the kind, dims and size all named — this
     * is what read_file's third answer is built from */
    ASSERT_EQ(nm_image_file_probe(webp, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_ERR_UNKNOWN);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_WEBP);
    ASSERT_EQ(nm_image_format_from_kind(p.kind), NM_IMAGE_FMT_UNKNOWN);
    ASSERT_EQ(p.w, 64);
    ASSERT_EQ(p.h, 32);
    ASSERT_EQ(p.file_bytes, sizeof(FIX_WEBP));
    nm_image_probe_free(&p);
    /* not a container at all: the bytes were read, the kind is unknown */
    ASSERT_EQ(nm_image_file_probe(txt, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_ERR_UNKNOWN);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_UNKNOWN);
    ASSERT_EQ(p.len, 12u);
    nm_image_probe_free(&p);

    /* an empty file has no bytes at all */
    ASSERT_EQ(nm_image_file_probe(empty, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_ERR_EMPTY);
    nm_image_probe_free(&p);

    /* missing file: unreadable, no bytes */
    ASSERT_EQ(nm_image_file_probe("/nonexistent-dir/nm_probe.png",
                                  NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_ERR_UNREADABLE);
    ASSERT_NULL(p.bytes);
    nm_image_probe_free(&p);

    /* over the caller's cap: the HEAD is still held, so the marker can
     * name the container and dims; file_bytes carries the FILE's size
     * (the marker's size comes from there, never from the head) */
    ASSERT_EQ(nm_image_file_probe(png, 16, &p), NM_IMAGE_ERR_OVERSIZE);
    ASSERT_EQ(p.file_bytes, sizeof(FIX_PNG));
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_PNG);
    ASSERT_EQ(p.w, 64);
    ASSERT_EQ(p.h, 32);
    nm_image_probe_free(&p);

    /* ...and an over-cap container the wire does not take is still
     * RECOGNISED (OVERSIZE wins the status; the kind rides along) */
    ASSERT_EQ(nm_image_file_probe(webp, 16, &p), NM_IMAGE_ERR_OVERSIZE);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_WEBP);
    nm_image_probe_free(&p);

    /* A JPEG whose SOF sits PAST the head probe — every real camera
     * JPEG (EXIF segments precede SOF). The head still answers WHAT it
     * is (which is what sends read_file to the full probe), and only
     * the deeper read can answer how big. */
    unsigned char far_buf[128];
    size_t far_len = make_jpeg_far(far_buf, sizeof(far_buf));
    ASSERT_TRUE(far_len > 64);
    probe_write_file(farjpg, far_buf, far_len);

    ASSERT_EQ(nm_image_file_probe(farjpg, 64, &p), NM_IMAGE_ERR_OVERSIZE);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_JPEG);
    ASSERT_EQ(p.w, 0); /* not in the head we read */
    ASSERT_EQ(p.h, 0);
    nm_image_probe_free(&p);

    ASSERT_EQ(nm_image_file_probe(farjpg, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_OK);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_JPEG);
    ASSERT_EQ(p.w, 64);
    ASSERT_EQ(p.h, 32);
    nm_image_probe_free(&p);

    /* a truncated JPEG: recognised by its SOI, unsizable anywhere */
    probe_write_file(nosof, FIX_JPEG_NOSOF, sizeof(FIX_JPEG_NOSOF));
    ASSERT_EQ(nm_image_file_probe(nosof, NM_IMAGE_MAX_WIRE_BYTES, &p),
              NM_IMAGE_ERR_UNKNOWN);
    ASSERT_EQ(p.kind, NM_IMAGE_KIND_JPEG);
    ASSERT_EQ(p.w, 0);
    ASSERT_EQ(p.h, 0);
    nm_image_probe_free(&p);

    unlink(png);
    unlink(jpg);
    unlink(gif);
    unlink(webp);
    unlink(farjpg);
    unlink(nosof);
    unlink(txt);
    unlink(empty);
}

/* The saved-image extension and the one writer: the bytes that land on
 * disk are the payload's own, byte for byte (never a re-encode), and
 * nothing that is not a base64 data URL names a file at all. */
static void test_bytes_ext_and_write(void)
{
    ASSERT_STR_EQ(nm_image_format_ext(NM_IMAGE_FMT_PNG), "png");
    ASSERT_STR_EQ(nm_image_format_ext(NM_IMAGE_FMT_JPEG), "jpg");
    ASSERT_STR_EQ(nm_image_format_ext(NM_IMAGE_FMT_GIF), "gif");
    ASSERT_STR_EQ(nm_image_format_ext(NM_IMAGE_FMT_UNKNOWN), "img");

    size_t url_len = 0;
    char *url = nm_image_data_url(NM_IMAGE_FMT_PNG, FIX_PNG, sizeof(FIX_PNG),
                                  &url_len);
    ASSERT_NOT_NULL(url);
    char path[128];
    snprintf(path, sizeof(path), "nm_write_%ld.png", (long)getpid());
    char err[48];
    long n = nm_image_write_data_url(url, url_len, path, err, sizeof(err));
    ASSERT_EQ(n, (long)sizeof(FIX_PNG));
    ASSERT_STR_EQ(err, "");

    unsigned char back[128];
    FILE *f = fopen(path, "rb");
    ASSERT_NOT_NULL(f);
    size_t got = fread(back, 1, sizeof(back), f);
    fclose(f);
    ASSERT_EQ(got, sizeof(FIX_PNG));
    ASSERT_TRUE(memcmp(back, FIX_PNG, sizeof(FIX_PNG)) == 0);
    unlink(path);

    /* Refusals, each naming its own reason — and none of them writes. */
    const char *not_url = "https://x/y.png";
    ASSERT_EQ(nm_image_write_data_url(not_url, strlen(not_url), path, err,
                                      sizeof(err)),
              -1);
    ASSERT_STR_EQ(err, "not a base64 data URL");
    const char *bad = "data:image/png;base64,!!!";
    ASSERT_EQ(nm_image_write_data_url(bad, strlen(bad), path, err,
                                      sizeof(err)),
              -1);
    ASSERT_STR_EQ(err, "undecodable payload");
    ASSERT_EQ(nm_image_write_data_url(url, url_len, "/nonexistent-dir/nm_x.png",
                                      err, sizeof(err)),
              -1);
    ASSERT_STR_EQ(err, "could not write");
    FILE *absent = fopen(path, "rb");
    ASSERT_NULL(absent); /* the refused writes left nothing behind */
    free(url);
}

/* ---------------------------------------------------------------- */
/* main                                                              */
/* ---------------------------------------------------------------- */

int main(void)
{
    RUN_TEST(test_image_ref_parses);
    RUN_TEST(test_measure_data_uri_png_kitty);
    RUN_TEST(test_measure_format_tier_matrix);
    RUN_TEST(test_measure_sixel_pads_to_cell_rect);
    RUN_TEST(test_supported_matches_the_tier_table);
    RUN_TEST(test_measure_display_math);
    RUN_TEST(test_measure_remote_and_malformed);
    RUN_TEST(test_measure_large_data_uri_loads_full);
    RUN_TEST(test_measure_local_file);
    RUN_TEST(test_measure_local_file_over_wire_cap_marker);
    RUN_TEST(test_slot_reuse_grows_once);
    RUN_TEST(test_bytes_sniff_formats);
    RUN_TEST(test_bytes_format_names_and_mime);
    RUN_TEST(test_bytes_describe_and_attachable_list);
    RUN_TEST(test_bytes_b64_roundtrip);
    RUN_TEST(test_bytes_data_url);
    RUN_TEST(test_bytes_file_probe);
    RUN_TEST(test_bytes_ext_and_write);
    RUN_TEST(test_integration_kitty_commits_apc);
    RUN_TEST(test_integration_image_then_text_still_renders);
    RUN_TEST(test_integration_kitty_transcodes_jpeg);
    RUN_TEST(test_integration_iterm2_carries_derived_png);
    RUN_TEST(test_integration_sixel_commits_dcs);
    RUN_TEST(test_integration_sixel_row_closes_without_terminator);
    RUN_TEST(test_integration_iterm2_row_closes_without_terminator);
    RUN_TEST(test_integration_dumb_terminal_gets_marker);
    RUN_TEST(test_integration_remote_url_marker);
    RUN_TEST(test_integration_marker_size_is_the_source_size);
    RUN_TEST(test_integration_live_placeholder_not_payload);
    TEST_SUMMARY();
}
