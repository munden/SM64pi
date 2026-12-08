# SM64pi

Super Mario 64 (sm64ex, OpenGL ES 2) for a Raspberry Pi Zero 2 W on Debian Trixie.

The game is cross-compiled on an x86_64 machine, so the Pi never has to build anything. No ROM, and nothing built from one, is stored in this repository: you supply your own US ROM.

## Build (x86_64 Ubuntu 24.04)

```bash
sudo scripts/host-setup.sh
```

```bash
scripts/build-cross.sh /path/to/baserom.us.z64
```

This produces `dist/sm64.us.arm64` (64-bit OS) and `dist/sm64.us.armhf` (32-bit OS). Game assets are embedded, so each is a single self-contained file.

## Install and run on the Pi

Copy the binaries and the launcher over:

```bash
scp dist/sm64.us.arm64 dist/sm64.us.armhf scripts/pi-run.sh USER@PI_ADDRESS:~/sm64/
```

Then on the Pi:

```bash
~/sm64/pi-run.sh
```

The launcher installs the runtime libraries (`libsdl2-2.0-0`, `libgles2`) if missing, picks the binary for the OS architecture, and uses SDL's KMSDRM backend when started from the console. Extra arguments are passed to the game (`--skip-intro`, `--fullscreen`, `--windowed`).

Settings and saves live in `~/.local/share/sm64ex/`.

## Status

- Both binaries build cleanly from sm64ex `nightly` (d7ca2c0).
- The arm64 binary was run under QEMU user emulation with Mesa's software renderer and reaches the title screen through the GLES 2 path.
- Neither has been run on a real Zero 2 W yet, so KMSDRM output, audio, controller input and frame rate on the device are unverified.

Background notes on N64 ports and the Pi graphics stack: [docs/n64-ports-pi-zero-2w.md](docs/n64-ports-pi-zero-2w.md).
