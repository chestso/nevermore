#!/bin/sh
# e2e_clip_term.sh — scenario 4: terminal paste events attach/paste.
# See ../e2e-driver.sh.
set -u
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec "$dir/e2e-driver.sh" clip_term table-fence \
	--clipboard "image/png=@SANDBOX@/clip.png" \
	--clipboard-primary "text/plain=@SANDBOX@/clip.txt"
