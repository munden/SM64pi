#!/usr/bin/env bash
# Add the pi-games bridge and online play to an sm64ex checkout: usage pi/apply.sh /path/to/sm64ex
# Safe to run again (the checkout's hooked files are reset first).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${1:?usage: $0 /path/to/sm64ex}
for p in hooks.patch multiplayer.patch; do
    git -C "$SRC" apply --numstat "$HERE/$p" | cut -f3 | while read -r f; do git -C "$SRC" checkout -- "$f"; done
done
git -C "$SRC" apply "$HERE/hooks.patch"
git -C "$SRC" apply "$HERE/multiplayer.patch"
cp "$HERE/controller_pg.c" "$SRC/src/pc/controller/controller_pg.c"
cp "$HERE/mp.c" "$HERE/mp.h" "$HERE/mp_net.c" "$HERE/mp_net.h" "$SRC/src/pc/"
