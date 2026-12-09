#!/usr/bin/env bash
# Cross-compile sm64ex (GLES 2, TARGET_RPI) for a Raspberry Pi Zero 2 W
# from an x86_64 Ubuntu 24.04 host. Output: dist/sm64.us.arm64 and dist/sm64.us.armhf
#
# Usage: scripts/build-cross.sh /path/to/baserom.us.z64
# One-time host setup (as root) is in scripts/host-setup.sh.
set -euo pipefail

ROM=${1:?usage: $0 /path/to/baserom.us.z64}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/work/sm64ex
US_SHA1=9bef1128717f958171a4afac3ed78ee2bb4e86ce

echo "$US_SHA1  $ROM" | sha1sum -c - >/dev/null || { echo "ROM is not the US version" >&2; exit 1; }

mkdir -p "$ROOT/work" "$ROOT/dist"
[ -d "$SRC" ] || git clone --single-branch --branch nightly https://github.com/sm64pc/sm64ex.git "$SRC"
cp "$ROM" "$SRC/baserom.us.z64"
"$ROOT/pi/apply.sh" "$SRC"      # pi-games bridge: corner-hold exit, web remote, every controller (see pi/controller_pg.c)
cd "$SRC"

# Asset tools must run on the host, so build them with the host compiler first.
make -C tools -j"${JOBS:-$(nproc)}"

build() { # triplet, uname -m value, output name
  # machine/model select the Makefile's Cortex-A53 flags (the Zero 2 W has the Pi 3's CPU).
  make VERSION=us TARGET_RPI=1 CROSS="$1-" CC="$1-gcc" CXX="$1-g++" \
    SDLCONFIG="$1-pkg-config sdl2" machine="$2" model="Raspberry Pi 3" \
    BUILD_DIR="build/us_pc_$3" -j"${JOBS:-$(nproc)}"
  cp "build/us_pc_$3/sm64.us.f3dex2e.arm" "$ROOT/dist/sm64.us.$3"
  "$1-strip" "$ROOT/dist/sm64.us.$3"
}

build aarch64-linux-gnu aarch64 arm64
build arm-linux-gnueabihf armv7l armhf
ls -l "$ROOT/dist"
