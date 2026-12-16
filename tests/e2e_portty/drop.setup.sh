#!/bin/sh
# drop.setup.sh — fixtures for the drop scenario, built in the sandbox.
#
# Usage: drop.setup.sh SANDBOX
#
# The paths the scenario drops are absolute and include a space, an
# apostrophe, non-ASCII and a directory: the terminal shapes the drop
# classifier must normalise.
set -eu

tmp=${1:?usage: drop.setup.sh SANDBOX}
fx=$tmp/dropfx
mkdir -p "$fx/adir" "$fx/my dir"
printf 'png' >"$fx/a.png"
printf 'png' >"$fx/my file.png"
printf 'txt' >"$fx/it's.txt"
printf 'txt' >"$fx/café.txt"
printf 'txt' >"$fx/z.txt"
