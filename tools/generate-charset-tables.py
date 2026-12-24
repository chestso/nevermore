#!/usr/bin/env python3
"""generate-charset-tables.py - the generated charset tables.

WHAT IT IS
    src/charset_tables.h holds the byte-to-Unicode maps charset.c decodes:
    every single-byte encoding, the Shift_JIS pair table, the EUC-JP
    (JIS X 0208 + JIS X 0212) pair tables, the Big5 table, the EUC-KR
    table and the gb18030 two-byte and ranges tables. The tables are RESOLVED
    from Python's codec tables (the Unicode mapping data shipped with the
    interpreter), never hand-written; regenerate with `make charset-tables`
    - a release-time step that `make` and `make check` never run, like the
    catalog generator.

    Each single-byte table maps bytes 0x80..0xFF (0x00..0x7F is ASCII and
    is never looked up). An undefined slot (windows-1250's 0x81, say) maps
    to its C1 codepoint - the HTML decoding's direct-index behavior - and
    the iso-8859-x family's own 0x80..0x9F are C1 already. `iso-8859-1` is
    deliberately absent: the HTML standard decodes it as windows-1252, so
    charset.c points that label at the windows-1252 table.

Usage:
    tools/generate-charset-tables.py [--out DIR] [--check]

      --out DIR    where to write the tables (default: the repo root)
      --check      build the tables and compare against the committed
                   header instead of writing; nonzero exit when stale
"""

import argparse
import os
import sys

# (canonical label, Python codec name). The label is the one
# charset.c's alias table resolves to (LABEL_ALIASES); the codec is the
# Python spelling.
TABLES = [
    ("windows-1252", "cp1252"),
    ("windows-1250", "cp1250"),
    ("windows-1251", "cp1251"),
    ("windows-1254", "cp1254"),
    ("iso-8859-2", "iso8859_2"),
    ("iso-8859-5", "iso8859_5"),
    ("iso-8859-7", "iso8859_7"),
    ("iso-8859-15", "iso8859_15"),
    ("koi8-r", "koi8_r"),
    ("koi8-u", "koi8_u"),
]


def table_for(label, codec):
    """The 128 codepoints for bytes 0x80..0xFF."""
    out = []
    for b in range(0x80, 0x100):
        try:
            cp = ord(bytes([b]).decode(codec))
        except UnicodeDecodeError:
            cp = b  # undefined slot: its C1 codepoint
        if cp > 0xFFFF:
            raise SystemExit(
                "generate-charset-tables: %s 0x%02X -> U+%04X does not fit a "
                "single-byte table" % (label, b, cp)
            )
        out.append(cp)
    return out


# Shift_JIS pair space: leads 0x81..0x9F and 0xE0..0xFC (60), 188 trails
# each (0x40..0x7E, 0x80..0xFC) -> 11280 pointers, the WHATWG layout.
SJIS_LEADS = list(range(0x81, 0xA0)) + list(range(0xE0, 0xFD))
SJIS_TRAILS = list(range(0x40, 0x7F)) + list(range(0x80, 0xFD))
SJIS_POINTERS = len(SJIS_LEADS) * len(SJIS_TRAILS)


def shift_jis_table():
    """The 11280 double-byte codepoints (0 = unmapped).

    The mapping is Windows-932 (Python's cp932 codec): the superset of
    JIS X 0208 that browsers' Shift_JIS decoder reads (NEC and IBM
    extensions included). Single bytes — ASCII, 0x80, the half-width
    katakana range and the error bytes — are the decoder's own business
    and never looked up here."""
    t = [0] * SJIS_POINTERS
    for lead in SJIS_LEADS:
        row = (lead - 0x81) if lead < 0xA0 else (lead - 0xC1)
        for trail in SJIS_TRAILS:
            ptr = row * 188 + (trail - (0x40 if trail < 0x7F else 0x41))
            try:
                s = bytes([lead, trail]).decode("cp932")
            except UnicodeDecodeError:
                continue
            if len(s) != 1:
                continue
            cp = ord(s)
            if 0 < cp <= 0xFFFF and ptr < SJIS_POINTERS:
                t[ptr] = cp
    return t


# EUC-JP pair space: leads and trails 0xA1..0xFE (94 each) -> 8836
# pointers, the WHATWG pointer formula (lead - 0xA1) * 94 + trail - 0xA1.
# The JIS X 0212 table is the same layout for the 0x8F 3-byte form.
EUCJP_LEADS = list(range(0xA1, 0xFF))
EUCJP_TRAILS = list(range(0xA1, 0xFF))
EUCJP_POINTERS = len(EUCJP_LEADS) * len(EUCJP_TRAILS)


def euc_jp_table(prefix=b""):
    """The 8836 double-byte codepoints (0 = unmapped) of EUC-JP.

    With no prefix this is JIS X 0208 (Python's euc_jp); with the 0x8F
    prefix it is JIS X 0212. Single bytes and the 0x8E half-width
    katakana form are the decoder's own business."""
    t = [0] * EUCJP_POINTERS
    for lead in EUCJP_LEADS:
        for trail in EUCJP_TRAILS:
            ptr = (lead - 0xA1) * 94 + (trail - 0xA1)
            try:
                s = (prefix + bytes([lead, trail])).decode("euc_jp")
            except UnicodeDecodeError:
                continue
            if len(s) != 1:
                continue
            cp = ord(s)
            if 0 < cp <= 0xFFFF and ptr < EUCJP_POINTERS:
                t[ptr] = cp
    return t


# Big5 pair space (WHATWG layout): leads 0x81..0xFE (126), trails
# 0x40..0x7E and 0xA1..0xFE (63 + 94 = 157) -> 19782 pointers, the
# pointer formula (lead - 0x81) * 157 + (trail - offset), offset 0x40
# below 0x7F and 0x62 above. The HKSCS mapping reaches the astral plane,
# so the table is 32-bit.
BIG5_LEADS = list(range(0x81, 0xFF))
BIG5_TRAILS = list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF))
BIG5_POINTERS = len(BIG5_LEADS) * len(BIG5_TRAILS)


def big5_table():
    """The 19782 Big5 pointers (0 = unmapped), resolved from Python's
    big5hkscs codec. The four WHATWG pointers that expand to two code
    points decode to a two-character string here and are left 0; the
    decoder maps them explicitly."""
    t = [0] * BIG5_POINTERS
    for lead in BIG5_LEADS:
        for trail in BIG5_TRAILS:
            off = 0x40 if trail < 0x7F else 0x62
            ptr = (lead - 0x81) * 157 + (trail - off)
            try:
                s = bytes([lead, trail]).decode("big5hkscs")
            except UnicodeDecodeError:
                continue
            if len(s) != 1:
                continue
            cp = ord(s)
            if 0 < cp <= 0x10FFFF and ptr < BIG5_POINTERS:
                t[ptr] = cp
    return t


# EUC-KR pair space (WHATWG layout): leads 0x81..0xFE (126), trails
# 0x41..0xFE (190) -> 23940 pointers, the pointer formula
# (lead - 0x81) * 190 + (trail - 0x41). Resolved from Python's cp949,
# the Unified Hangul Code superset browsers decode as EUC-KR.
EUCKR_LEADS = list(range(0x81, 0xFF))
EUCKR_TRAILS = list(range(0x41, 0xFF))
EUCKR_POINTERS = len(EUCKR_LEADS) * len(EUCKR_TRAILS)


def euc_kr_table():
    """The 23940 EUC-KR pointers (0 = unmapped)."""
    t = [0] * EUCKR_POINTERS
    for lead in EUCKR_LEADS:
        for trail in EUCKR_TRAILS:
            ptr = (lead - 0x81) * 190 + (trail - 0x41)
            try:
                s = bytes([lead, trail]).decode("cp949")
            except UnicodeDecodeError:
                continue
            if len(s) != 1:
                continue
            cp = ord(s)
            if 0 < cp <= 0xFFFF and ptr < EUCKR_POINTERS:
                t[ptr] = cp
    return t


# gb18030 two-byte space (WHATWG layout): leads 0x81..0xFE (126), trails
# 0x40..0x7E and 0x80..0xFE (63 + 127 = 190) -> 23940 pointers, the
# pointer formula (lead - 0x81) * 190 + (trail - offset), offset 0x40
# below 0x7F and 0x41 above. The four-byte side is the ranges table,
# scanned from the same codec over the two valid pointer spans.
GB18030_LEADS = list(range(0x81, 0xFF))
GB18030_TRAILS = list(range(0x40, 0x7F)) + list(range(0x80, 0xFF))
GB18030_POINTERS = len(GB18030_LEADS) * len(GB18030_TRAILS)


def gb18030_table():
    """The 23940 gb18030 two-byte pointers (0 = unmapped)."""
    t = [0] * GB18030_POINTERS
    for lead in GB18030_LEADS:
        for trail in GB18030_TRAILS:
            off = 0x40 if trail < 0x7F else 0x41
            ptr = (lead - 0x81) * 190 + (trail - off)
            try:
                s = bytes([lead, trail]).decode("gb18030")
            except UnicodeDecodeError:
                continue
            if len(s) != 1:
                continue
            cp = ord(s)
            if 0 < cp <= 0xFFFF and ptr < GB18030_POINTERS:
                t[ptr] = cp
    return t


def gb18030_bytes(ptr):
    """The four bytes for a gb18030 4-byte pointer."""
    b4 = ptr % 10
    ptr //= 10
    b3 = ptr % 126
    ptr //= 126
    b2 = ptr % 10
    ptr //= 10
    return bytes([ptr + 0x81, b2 + 0x30, b3 + 0x81, b4 + 0x30])


def gb18030_ranges():
    """The four-byte pointer->code point ranges (WHATWG index format:
    linear runs, so a lookup adds the pointer delta to the run's code
    point). Scanned from the codec over the two valid pointer spans:
    0..39419 (BMP) and 189000..1237575 (astral)."""
    ranges = []

    def scan(lo, hi):
        prev_ptr = None
        prev_cp = None
        for p in range(lo, hi + 1):
            try:
                s = gb18030_bytes(p).decode("gb18030")
            except UnicodeDecodeError:
                prev_ptr = None
                prev_cp = None
                continue
            if len(s) != 1:
                prev_ptr = None
                prev_cp = None
                continue
            cp = ord(s)
            if prev_ptr is None or p != prev_ptr + 1 or cp != prev_cp + 1:
                ranges.append((p, cp))
            prev_ptr = p
            prev_cp = cp

    scan(0, 39419)
    scan(189000, 1237575)
    return ranges


def header_text():
    out = [
        "/* charset_tables.h - GENERATED charset tables.",
        " *",
        " * Produced by tools/generate-charset-tables.py; regenerate with",
        " * `make charset-tables` (a release-time step, never run by `make` or",
        " * `make check`). Do not edit by hand.",
        " *",
        " * Every single-byte table maps bytes 0x80..0xFF to Unicode; 0x00..0x7F",
        " * is ASCII and never looked up. The data is the Unicode mapping data",
        " * shipped with Python's codecs; an undefined slot (windows-1250's",
        " * 0x81, say) maps to its C1 codepoint, the HTML decoding's",
        " * direct-index behavior. `iso-8859-1` has no table of its own: the",
        " * HTML standard decodes it as windows-1252, which is that table.",
        " *",
        " * nm_shiftjis_table is the double-byte space (WHATWG layout: leads",
        " * 0x81..0x9F and 0xE0..0xFC, 188 trails each, 11280 pointers; 0 =",
        " * unmapped), resolved from the Windows-932 mapping (cp932).",
        " *",
        " * nm_eucjp_table and nm_jis0212_table are the EUC-JP double-byte",
        " * spaces (WHATWG pointer layout: leads and trails 0xA1..0xFE, 94x94",
        " * = 8836 pointers; 0 = unmapped), resolved from euc_jp (JIS X 0208",
        " * and, with the 0x8F prefix, JIS X 0212).",
        " *",
        " * nm_big5_table is the Big5 double-byte space (WHATWG pointer",
        " * layout: leads 0x81..0xFE, trails 0x40..0x7E and 0xA1..0xFE, 19782",
        " * pointers; 0 = unmapped), resolved from big5hkscs. It is 32-bit",
        " * because HKSCS reaches the astral plane; the four WHATWG",
        " * two-codepoint pointers (1133, 1135, 1164, 1166) stay 0 here and",
        " * are mapped by the decoder.",
        " *",
        " * nm_euckr_table is the EUC-KR double-byte space (WHATWG pointer",
        " * layout: leads 0x81..0xFE, trails 0x41..0xFE, 23940 pointers; 0 =",
        " * unmapped), resolved from cp949 (the Unified Hangul Code superset",
        " * browsers decode as EUC-KR).",
        " *",
        " * nm_gb18030_table is the gb18030 two-byte space (WHATWG pointer",
        " * layout: leads 0x81..0xFE, trails 0x40..0x7E and 0x80..0xFE, 23940",
        " * pointers; 0 = unmapped), resolved from gb18030.",
        " * nm_gb18030_ranges is the four-byte linear range table (pointer ->",
        " * code point, astral plane included), scanned from the same codec.",
        " * The WHATWG override for pointer 7457 (U+E7C7) is the decoder's.",
        " */",
        "",
        "#ifndef NM_CHARSET_TABLES_H",
        "#define NM_CHARSET_TABLES_H",
        "",
        "typedef struct",
        "{",
        "    const char *name;",
        "    const unsigned short map[128]; /* bytes 0x80..0xFF */",
        "} NmSingleByteTable;",
        "",
        "static const NmSingleByteTable nm_singlebyte_tables[] = {",
        "    /* clang-format off */",
    ]
    for label, codec in TABLES:
        cps = table_for(label, codec)
        out.append('    { "%s", {' % label)
        for i in range(0, 128, 8):
            row = ", ".join("0x%04X" % cp for cp in cps[i : i + 8])
            out.append("        %s," % row)
        out.append("    } },")
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    out.append("#define NM_SHIFTJIS_POINTERS %d" % SJIS_POINTERS)
    out.append("")
    out.append(
        "static const unsigned short nm_shiftjis_table[NM_SHIFTJIS_POINTERS] = {"
    )
    out.append("    /* clang-format off */")
    sjs = shift_jis_table()
    for i in range(0, SJIS_POINTERS, 8):
        row = ", ".join("0x%04X" % cp for cp in sjs[i : i + 8])
        out.append("    %s," % row)
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    out.append("#define NM_EUCJP_POINTERS %d" % EUCJP_POINTERS)
    out.append("")
    for name, prefix in (("nm_eucjp_table", b""), ("nm_jis0212_table", b"\x8f")):
        out.append("static const unsigned short %s[NM_EUCJP_POINTERS] = {" % name)
        out.append("    /* clang-format off */")
        tab = euc_jp_table(prefix)
        for i in range(0, EUCJP_POINTERS, 8):
            row = ", ".join("0x%04X" % cp for cp in tab[i : i + 8])
            out.append("    %s," % row)
        out.append("    /* clang-format on */")
        out.append("};")
        out.append("")
    out.append("#define NM_BIG5_POINTERS %d" % BIG5_POINTERS)
    out.append("")
    out.append("static const unsigned long nm_big5_table[NM_BIG5_POINTERS] = {")
    out.append("    /* clang-format off */")
    b5 = big5_table()
    for i in range(0, BIG5_POINTERS, 8):
        row = ", ".join("0x%04X" % cp for cp in b5[i : i + 8])
        out.append("    %s," % row)
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    out.append("#define NM_EUCKR_POINTERS %d" % EUCKR_POINTERS)
    out.append("")
    out.append("static const unsigned short nm_euckr_table[NM_EUCKR_POINTERS] = {")
    out.append("    /* clang-format off */")
    kr = euc_kr_table()
    for i in range(0, EUCKR_POINTERS, 8):
        row = ", ".join("0x%04X" % cp for cp in kr[i : i + 8])
        out.append("    %s," % row)
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    out.append("#define NM_GB18030_POINTERS %d" % GB18030_POINTERS)
    out.append("")
    out.append("static const unsigned short nm_gb18030_table[NM_GB18030_POINTERS] = {")
    out.append("    /* clang-format off */")
    gb = gb18030_table()
    for i in range(0, GB18030_POINTERS, 8):
        row = ", ".join("0x%04X" % cp for cp in gb[i : i + 8])
        out.append("    %s," % row)
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    ranges = gb18030_ranges()
    out.append("typedef struct")
    out.append("{")
    out.append("    unsigned long pointer;")
    out.append("    unsigned long cp;")
    out.append("} NmGb18030Range;")
    out.append("")
    out.append("#define NM_GB18030_RANGE_COUNT %d" % len(ranges))
    out.append("")
    out.append(
        "static const NmGb18030Range nm_gb18030_ranges[NM_GB18030_RANGE_COUNT] " "= {"
    )
    out.append("    /* clang-format off */")
    for pointer, cp in ranges:
        out.append("    { %d, 0x%04X }," % (pointer, cp))
    out.append("    /* clang-format on */")
    out.append("};")
    out.append("")
    out.append("#endif /* NM_CHARSET_TABLES_H */")
    out.append("")
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    )
    ap.add_argument("--check", action="store_true", help="compare, do not write")
    args = ap.parse_args()

    path = os.path.join(os.path.abspath(args.out), "src", "charset_tables.h")
    text = header_text()
    current = open(path, encoding="utf-8").read() if os.path.exists(path) else ""
    if args.check:
        if current != text:
            print(
                "generate-charset-tables: the committed tables are STALE",
                file=sys.stderr,
            )
            return 1
        print("generate-charset-tables: the committed tables are current")
        return 0
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    print("generate-charset-tables: wrote %s" % path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
