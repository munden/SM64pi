#!/usr/bin/env bash
# One-time setup of an x86_64 Ubuntu 24.04 build host (run as root).
# Adds the arm64/armhf package architectures and installs cross compilers
# plus ARM builds of SDL2 and GLES.
set -euo pipefail

# Keep the existing sources amd64-only so apt does not look for ARM packages there.
grep -q '^Architectures:' /etc/apt/sources.list.d/ubuntu.sources ||
  sed -i 's/^Types: deb$/Types: deb\nArchitectures: amd64/' /etc/apt/sources.list.d/ubuntu.sources

cat > /etc/apt/sources.list.d/ports.sources <<'SRC'
Types: deb
Architectures: arm64 armhf
URIs: http://ports.ubuntu.com/ubuntu-ports
Suites: noble noble-updates noble-security
Components: main universe
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
SRC

dpkg --add-architecture arm64
dpkg --add-architecture armhf
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  build-essential git python3 pkg-config bsdextrautils libaudiofile-dev \
  gcc-aarch64-linux-gnu g++-aarch64-linux-gnu \
  gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf \
  libsdl2-dev:arm64 libgles-dev:arm64 libsdl2-dev:armhf libgles-dev:armhf
