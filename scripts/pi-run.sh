#!/usr/bin/env bash
# Run on the Pi (Debian Trixie), from the directory holding the sm64.us.* binaries.
# Installs the two runtime libraries if missing, picks the binary matching
# the OS architecture, and starts the game on HDMI through KMSDRM (no desktop needed).
set -euo pipefail
cd "$(dirname "$0")"

case "$(dpkg --print-architecture)" in
  arm64) BIN=./sm64.us.arm64 ;;
  armhf) BIN=./sm64.us.armhf ;;
  *) echo "unsupported architecture: $(dpkg --print-architecture)" >&2; exit 1 ;;
esac
[ -f "$BIN" ] || { echo "$BIN not found next to this script" >&2; exit 1; }
chmod +x "$BIN"

dpkg -s libsdl2-2.0-0 libgles2 >/dev/null 2>&1 ||
  sudo apt install -y libsdl2-2.0-0 libgles2

for g in video render input; do
  id -nG | grep -qw "$g" || echo "warning: user not in '$g' group (sudo usermod -aG $g $USER, then log in again)" >&2
done

# With a desktop session running, let SDL use it; from the console, use KMSDRM.
if [ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
  export SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-kmsdrm}
fi
exec "$BIN" "$@"
