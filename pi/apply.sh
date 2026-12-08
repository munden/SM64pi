#!/usr/bin/env bash
# Add the pi-games bridge to an sm64ex checkout: usage pi/apply.sh /path/to/sm64ex
# Safe to run again (the checkout's two hooked files are reset first).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${1:?usage: $0 /path/to/sm64ex}
git -C "$SRC" checkout -- src/pc/controller/controller_entry_point.c src/pc/gfx/gfx_sdl2.c
git -C "$SRC" apply "$HERE/hooks.patch"
cp "$HERE/controller_pg.c" "$SRC/src/pc/controller/controller_pg.c"
