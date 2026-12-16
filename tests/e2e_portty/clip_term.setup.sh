#!/bin/sh
# clip_term.setup.sh — fixtures for the terminal clipboard scenario.
#
# Usage: clip_term.setup.sh SANDBOX
#
# Builds a real 64x32 RGBA PNG (the same 126-byte fixture the unit
# tests attach) and a small text file for the primary selection.
set -eu

tmp=${1:?usage: clip_term.setup.sh SANDBOX}
python3 - "$tmp/clip.png" <<'EOF'
import sys

data = bytes.fromhex(
    "89504e470d0a1a0a0000000d4948445200000040000000200806000000a29d7e84"
    "000000454944415478daedd0010d0000080230fa97d618b8791801782699e60e14"
    "000000000000000000000000000000780750fe5f0f000000000000000000000000"
    "000000f0106001d7b6ed1e38ca7d990000000049454e44ae426082"
)
with open(sys.argv[1], "wb") as f:
    f.write(data)
EOF
printf 'hello from clipboard' >"$tmp/clip.txt"
