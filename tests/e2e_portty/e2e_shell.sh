#!/bin/sh
# e2e_shell.sh — scenario 2: boot, one `!` shell run, quit. See ../e2e-driver.sh.
set -u
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec "$dir/e2e-driver.sh" shell table-fence
