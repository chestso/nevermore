#!/usr/bin/env python3
"""gen-inflate-fixtures.py - generate tests/test_inflate_fixtures.h.

Every positive fixture is verified against the SYSTEM gzip (`gzip -dc`)
reproducing its exact plaintext before it is embedded; the script fails
loudly otherwise. The header records this command pair as the attribution:

  curl -s -o /tmp/doc_full.json https://models.opencode.ai/api.json
  head -c 24000 /tmp/doc_full.json > /tmp/doc_slice.bin
  python3 scripts/gen-inflate-fixtures.py \
      tests/test_inflate_fixtures.h /tmp/doc_slice.bin

(The range request is deliberately NOT trusted: the origin answered a full
body to `-r 0-23999` during the 2026-12-12 run, so the slice is cut
locally.)
"""

import os
import struct
import subprocess
import sys
import zlib

OUT = sys.argv[1]
SLICE = sys.argv[2] if len(sys.argv) > 2 else None


def gz(
    payload, *, level=6, flg=0, name=None, xlen_field=None, mtime=0, os_byte=0xFF, xfl=0
):
    """Hand-assembled gzip member (RFC 1952): full control of flags."""
    hdr = bytearray()
    hdr += b"\x1f\x8b\x08"  # magic, CM=8
    f = flg
    if name is not None:
        f |= 0x08  # FNAME
    if xlen_field is not None:
        f |= 0x04  # FEXTRA
    hdr += bytes([f])
    hdr += struct.pack("<I", mtime)
    hdr += bytes([xfl, os_byte])
    head_bytes = bytes(hdr)
    rest = bytearray()
    if xlen_field is not None:
        rest += struct.pack("<H", len(xlen_field)) + xlen_field
    if name is not None:
        rest += name + b"\x00"
    if flg & 0x02:  # FHCRC present
        co = zlib.crc32(head_bytes + bytes(rest)) & 0xFFFF
        rest += struct.pack("<H", co)
    c = zlib.compressobj(level, zlib.DEFLATED, -zlib.MAX_WBITS)
    body = bytes(rest) + c.compress(payload) + c.flush()
    return (
        bytes(hdr)
        + body
        + struct.pack(
            "<II", zlib.crc32(payload) & 0xFFFFFFFF, len(payload) & 0xFFFFFFFF
        )
    )


# ------------------------------------------------------------------ texts
TEXT_A = b"The quick brown fox jumps over the lazy dog. " * 40
TEXT_B = (
    b'{"id":"anthropic/claude-sonnet-4.5","name":"Claude Sonnet 4.5",'
    b'"family":"claude","context_length":200000}\n'
) * 30
JSONISH = (
    b'{"providers":{"openrouter":{"name":"OpenRouter","models":{'
    b'"claude-sonnet-4-5":{"name":"Claude Sonnet 4.5","cost":{'
    b'"prompt":0.000003,"completion":0.000015}},"gpt-4o":{'
    b'"name":"GPT-4o","cost":{"prompt":0.0000025}}}}}}\n'
) * 20

FIX = []  # (name, blob, expected plaintext)
NEG = []  # (name, blob)


def add(name, blob, payload):
    FIX.append((name, blob, payload))


def addneg(name, blob):
    NEG.append((name, blob))


add("gz_empty", gz(b""), b"")
add("gz_stored", gz(TEXT_A[:120], level=0), TEXT_A[:120])
add("gz_text_a", gz(TEXT_A, level=1), TEXT_A)
add("gz_text_b", gz(TEXT_B, level=6), TEXT_B)
add("gz_jsonish", gz(JSONISH, level=9), JSONISH)
add("gz_named", gz(TEXT_B, level=6, name=b"models.json"), TEXT_B)
add("gz_extra", gz(TEXT_B, level=6, xlen_field=b"AN\x04timexxx"), TEXT_B)
add("gz_hcrc", gz(TEXT_B, level=6, flg=0x02), TEXT_B)
add(
    "gz_multi",
    gz(TEXT_A[:200], level=6) + gz(TEXT_B[:200], level=9),
    TEXT_A[:200] + TEXT_B[:200],
)
add("gz_zeros_64k", gz(bytes(65536), level=9), bytes(65536))

if SLICE and SLICE != "-" and os.path.exists(SLICE):
    raw = open(SLICE, "rb").read()
    add("gz_real_slice", gz(raw, level=6), raw)
    REAL_LEN = len(raw)
else:
    REAL_LEN = 0

# --------------------------------------------------- deflate fixtures
# `Content-Encoding: deflate` streams: RFC 1950 zlib framing and raw
# RFC 1951, the two shapes the decoder sniffs between (inflate.h). The
# payload is short so the expected plaintext stays a small array.
DFL_TEXT = TEXT_A[:180]
DFL_Z = zlib.compress(DFL_TEXT)
_co = zlib.compressobj(6, zlib.DEFLATED, -zlib.MAX_WBITS)
DFL_RAW = _co.compress(DFL_TEXT) + _co.flush()
add("dfl_zlib", DFL_Z, DFL_TEXT)
add("dfl_raw", DFL_RAW, DFL_TEXT)

# The FDICT flag (RFC 1950 bit 5 of FLG): a valid header claiming a
# preset dictionary, which no decoder without the dictionary can honour.
FDICT_HDR = next(
    bytes([0x78, flg]) for flg in range(256) if (0x7800 | flg) % 31 == 0 and flg & 0x20
)

# ------------------------------------------------------------ negatives
blob_of = {n: b for n, b, _ in FIX}
base = blob_of["gz_text_b"]

magic_bad = bytearray(base)
magic_bad[0] ^= 0xFF
addneg("neg_magic", bytes(magic_bad))

cm_bad = bytearray(base)
cm_bad[2] = 9
addneg("neg_cm", bytes(cm_bad))

# Reserved block type: bfinal=0, btype=3 -> first stream bits 0,1,1 (LSB
# first within the byte) -> 0x06, then junk that nothing reads.
resv = b"\x1f\x8b\x08\x00" + b"\x00" * 4 + b"\x00\xff"
resv += b"\x06" + b"\x00" * 8
addneg("neg_reserved_btype", resv)

# Stored block with a lying NLEN.
lying = b"\x1f\x8b\x08\x00" + b"\x00" * 4 + b"\x00\xff"
lying += b"\x01"  # bfinal=1, btype=00, pad
lying += struct.pack("<HH", 5, 0x1111)  # LEN=5, NLEN != ~LEN
lying += b"hello"
addneg("neg_len_mismatch", lying)

mid = len(base) // 2
addneg("neg_trunc_mid", base[:mid])
addneg("neg_trunc_trailer", base[:-3])

crc = bytearray(base)
crc[-8] ^= 0x01
addneg("neg_crc_flip", bytes(crc))
isz = bytearray(base)
isz[-1] ^= 0x01
addneg("neg_isize_flip", bytes(isz))
addneg("neg_tail_garbage", base + b"\x9d\x9c\x9e")
addneg("neg_tail_one", base + b"\x1f")

# Corrupt the deflate payload past the 10-byte member header: high chance
# of an invalid-code/distance verdict. Deterministic against THIS decoder
# (the bytes are embedded static); the test row asserts a named error, so a
# clean decode would fail loudly rather than pass quiet.
corp = bytearray(base)
corp[26] ^= 0xFF
addneg("neg_payload_bitflip", bytes(corp))

# Deflate negatives: the four verdicts the zlib framing adds on top of the
# block machine (checksum, truncation, trailing bytes, preset dictionary).
adler_bad = bytearray(DFL_Z)
adler_bad[-1] ^= 0x01
addneg("neg_dfl_adler", bytes(adler_bad))
addneg("neg_dfl_trunc", DFL_Z[:-3])
addneg("neg_dfl_tail", DFL_Z + b"\x00")
addneg("neg_dfl_fdict", FDICT_HDR + b"\x03\x00")

# ------------------------------------------------------- external proof
# Every positive must survive the reference decoder and reproduce its
# plaintext: gzip members through the system gzip, the deflate streams
# through zlib (the framing's own reference, wbits -15 for the raw one).
os.makedirs("/tmp/nmfx", exist_ok=True)
for name, blob, payload in FIX:
    if name.startswith("dfl_"):
        try:
            got = zlib.decompress(
                blob, zlib.MAX_WBITS if name == "dfl_zlib" else -zlib.MAX_WBITS
            )
        except zlib.error as exc:
            sys.exit("FAIL: zlib rejected %s: %s" % (name, exc))
        if got != payload:
            sys.exit("FAIL: %s zlib round trip differs" % name)
        continue
    p = "/tmp/nmfx/%s.gz" % name
    with open(p, "wb") as fh:
        fh.write(blob)
    out = subprocess.run(["gzip", "-dc", p], capture_output=True)
    if out.returncode != 0:
        sys.exit("FAIL: gunzip rejected %s: %s" % (name, out.stderr.decode()))
    if out.stdout != payload:
        sys.exit(
            "FAIL: %s round trip differs (%d vs %d bytes)"
            % (name, len(out.stdout), len(payload))
        )
print("external proof: all %d positives verified by gzip/zlib" % len(FIX))


# ------------------------------------------------------------- emit
def arr(name, blob):
    s = "static const uint8_t %s[] = {\n" % name
    for i in range(0, len(blob), 16):
        s += "    " + "".join("0x%02x," % b for b in blob[i : i + 16]) + "\n"
    return s + "};\n#define %s_LEN ((sizeof(%s) / sizeof(%s)[0]))\n" % (
        name,
        name,
        name,
    )


# The expected plaintexts ride along for the round-trip rows — except the
# 64 KiB zero run, which the test asserts as a pattern (an embedded array
# of 65536 zeros would triple the header for nothing).
EXP_PATTERN_ONLY = {"gz_zeros_64k"}

with open(OUT, "w") as f:
    f.write("""/* test_inflate_fixtures.h - GENERATED; regenerate with:
 *
 *   curl -s -o /tmp/doc_full.json https://models.opencode.ai/api.json
 *   head -c 24000 /tmp/doc_full.json > /tmp/doc_slice.bin
 *   python3 scripts/gen-inflate-fixtures.py \\
 *       tests/test_inflate_fixtures.h /tmp/doc_slice.bin
 *
 * Every member below was verified against the SYSTEM gzip (`gzip -dc`)
 * reproducing its exact plaintext before embedding (the generator refuses
 * to write otherwise). Each positive carries its EXPECTED plaintext as an
 * EXP_ array (the 64 KiB zero run excepted: only its length is defined,
 * and the test asserts the pattern). Shapes covered: empty input, stored
 * blocks (level 0), the three zlib strategies' outputs (levels 1/6/9),
 * FNAME and FEXTRA headers, a spec-correct FHCRC, a two-member
 * concatenation, a 64 KiB zero run (the cap/bomb shape), and a 24 KB
 * slice of the real catalog document%s.
 * The dfl_* rows are the `Content-Encoding: deflate` framings: an RFC
 * 1950 zlib stream and a raw RFC 1951 stream (verified against zlib's own
 * decoder). Their neg_* rows are the framing's verdicts: a flipped Adler
 * bit, a truncation, a trailing byte and an FDICT header.
 * The neg_* rows are mutations of the positives: bad magic, unsupported
 * CM, a reserved block type, a lying stored length, mid-stream and
 * trailer truncations, flipped CRC32/ISIZE bits, appended garbage tails,
 * and a payload bit flip. They assert a NAMED error, never a decode.
 */

#ifndef TEST_INFLATE_FIXTURES_H
#define TEST_INFLATE_FIXTURES_H

#include <stdint.h>

""" % ("" if REAL_LEN else " (absent)"))
    for n, b, p in FIX:
        f.write("\n/* %d bytes */\n" % len(b))
        f.write(arr(n, b))
        if n in EXP_PATTERN_ONLY or len(p) == 0:
            note = " /* asserted as a zero pattern */" if n in EXP_PATTERN_ONLY else ""
            f.write("\n#define EXP_%s_LEN %d%s\n" % (n, len(p), note))
        else:
            f.write("\n/* expected plaintext: %d bytes */\n" % len(p))
            f.write(arr("EXP_" + n, p))
    for n, b in NEG:
        f.write("\n/* negative: %d bytes */\n" % len(b))
        f.write(arr(n, b))
    f.write("\n#endif /* TEST_INFLATE_FIXTURES_H */\n")

print("fixtures:", ", ".join(n for n, _, _ in FIX))
print("negatives:", ", ".join(n for n, _ in NEG))
print("wrote", OUT, os.path.getsize(OUT), "bytes")
