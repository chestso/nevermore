#!/bin/sh
# e2e_drop.sh — scenario 3: dropped file lists become `@path` mentions.
# See ../e2e-driver.sh.
set -u
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec "$dir/e2e-driver.sh" drop table-fence
