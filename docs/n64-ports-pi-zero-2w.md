# N64 native ports on a Pi Zero 2 W (GLES 2)

Notes as of 2026-12-08. Target: Raspberry Pi Zero 2 W, Debian Trixie, HDMI out, OpenGL ES 2.

Status: based on reading each project's documentation. Nothing here has been built or run on the device yet.

## Summary

- Super Mario 64 (sm64ex) already runs on OpenGL ES 2 and is close to a build-and-run job on the Zero 2 W.
- GoldenEye does not yet. It needs an ARM build and a renderer back-port from OpenGL 3.0 to GLES 2.
- Zero 2 W constraints: VideoCore IV GPU limited to OpenGL ES 2.0 (no Vulkan, no GLES 3), and 512 MB of RAM shared with the GPU.

## Background: decompile and recompile

GoldenEye's decompilation reached 100% in 2026 (project lead KholdFuzion). James Dansereau shipped a native PC port with 60 FPS support in September 2026. It targets Windows, Linux and Steam Deck, uses the reconstructed C (not a binary recompilation), and reads assets from your own ROM.

### What you gain from recompiling

- Game logic runs as native code with a modern optimizer, so the CPU cost is effectively zero. No emulated MIPS CPU, no timing sync.
- You are free of the N64's real bottlenecks: fill rate, slow RAM, tiny texture cache.
- Resolution, widescreen, draw distance and input latency become your choices.

### What recompiling alone does not give you

- **Rendering.** The game emits display lists for the N64's graphics coprocessor. A port has to translate those to OpenGL or Vulkan (Fast3D-style or RT64). That translation layer is where GPU performance and accuracy live.
- **The OS layer.** Everything from libultra (threads, audio, controllers, cartridge and save access) has to be reimplemented.
- **Tick-rate assumptions.** The logic was written for a low, variable frame rate. Running at 60 or more means interpolating frames or fixing every place where physics, animation or AI assumed the original timing.
- **Portability bugs.** The original code assumes big-endian and 32-bit pointers and reads data straight from ROM structures. All of that has to be fixed or byte-swapped on a 64-bit little-endian machine.

Static recompilation (N64Recomp) gets most of the same runtime benefit without a decomp, but the output C is machine-translated and not readable, so deep changes are harder.

## Background: the Pi graphics stack

HDMI out on the Pi is handled by the kernel's display layer (KMS/DRM, the `vc4` driver). OpenGL is only one way to put pixels into it.

- **Display (KMS/DRM):** owns the HDMI port, modes and page flips. It shows whatever buffer it is handed.
- **CPU-drawn:** drawing into a plain framebuffer (fbdev, a DRM dumb buffer, SDL's software renderer) involves no OpenGL. The GPU only scans the image out.
- **GPU-drawn:** an EGL context on GBM/KMS (or SDL2's KMSDRM backend) uses Mesa's `vc4` 3D driver, and that is OpenGL.

Check the renderer in use with `eglinfo` or `es2_info` (package `mesa-utils`). If it says `llvmpipe`, OpenGL is being emulated on the CPU, which is very slow on a Zero.

Zero 2 W limits (VideoCore IV, same as the Pi 3):

- OpenGL ES 2.0 (and desktop GL 2.1) through Mesa.
- No Vulkan. The Pi Vulkan driver only covers the Pi 4 and 5 GPUs.
- No GLES 3.

Consequences for N64 ports:

- RT64 needs Vulkan or D3D12, so it is out.
- Fast3D-style GL backends often want GL 3.x, but GLES 2 versions exist (sm64ex).

## Super Mario 64 (sm64ex)

The Raspberry Pi target is built into sm64ex, and the Zero 2 W is the same GPU class as the Pi 3 it was written for.

These commands are untested on Trixie.

### 1. Check the system

```bash
uname -m                      # aarch64 or armv7l, either works
free -h                       # how much RAM and swap you have
grep vc4 /boot/firmware/config.txt   # want: dtoverlay=vc4-kms-v3d
```

### 2. Install dependencies

```bash
sudo apt update
sudo apt install -y build-essential git python3 libsdl2-dev \
  libgles2-mesa-dev libaudiofile-dev bsdextrautils mesa-utils
```

A missing GLES dev package produces the common `cannot find -lGLESv2` link error.

### 3. Get the source

```bash
cd ~
git clone --single-branch --branch nightly https://github.com/sm64pc/sm64ex.git
cd sm64ex
```

### 4. Copy the ROM in

From your own machine, not the Pi:

```bash
scp /path/to/your/sm64.z64 USER@PI_ADDRESS:~/sm64ex/baserom.us.z64
```

Back on the Pi, confirm it is the US ROM:

```bash
sha1sum baserom.us.z64
# expected: 9bef1128717f958171a4afac3ed78ee2bb4e86ce
```

### 5. Build

```bash
make VERSION=us TARGET_RPI=1 -j2 2>&1 | tee build.log
```

This takes a while on the Zero. If it gets killed for memory, rerun with `-j1`, or build on a Pi 4 with the same OS and architecture and copy the binary over.

### 6. Run

```bash
SDL_VIDEODRIVER=kmsdrm ./build/us_pc/sm64.us.f3dex2e.arm
```

SDL should use its KMSDRM backend, so no X server is needed. Expect to lower the internal resolution to hold frame rate.

### Likely problems

- **Compiler errors in step 5.** Trixie ships GCC 14, which turns some old C warnings (implicit declarations, pointer type mismatches) into errors. sm64ex predates that, so the build may stop there and need a flag added to the Makefile.
- **No picture in step 6.** KMSDRM needs your user in the `video` and `render` groups (`groups` shows them), and nothing else can be holding the display.
- **SDL without KMSDRM.** Older guides compile SDL2 by hand to get KMSDRM. Trixie's package probably includes it already, but that is unconfirmed.

## GoldenEye (jkdansereau port)

Three separate gaps stand between the current port and the Zero 2 W.

| Gap | Where the port stands | What the Zero 2 W needs |
| --- | --- | --- |
| Architecture | Only 64-bit x86 Linux is supported; ARM Linux is on the roadmap | An aarch64 build |
| Renderer | A software RSP adapted from the Perfect Dark port emits OpenGL and requires OpenGL 3.0 drivers | A GLES 2 path |
| Memory | No RAM requirement is documented | To fit in 512 MB, untested |

The Perfect Dark port the renderer comes from needs OpenGL 3.0 or ES 3.0, so nothing in that lineage has a GLES 2 path.

### Upstream build facts

- Prerequisites: CMake 3.16 or newer, a C/C++ toolchain, SDL2, zlib, OpenGL, Python 3.
- Asset extraction also needs MIPS binutils (`binutils-mips-linux-gnu`), make and git. No IDO/IRIX toolchain.
- US ROM goes at the repo root as `baserom.u.z64`.
- Build: `./build-pc.sh ntsc-final`. Output: `build-pc/ge007.x86_64`.
- Renderer source lives in `port/fast3d/`, with a vendored glad loader in `port/fast3d/glad/`.

### Renderer back-port

The renderer is the real work. This list is what a GL 3 to GLES 2 conversion usually involves. It is not taken from reading the port's source.

- **Context:** request an ES 2.0 context from SDL and regenerate the vendored glad loader for GLES 2.
- **Shaders:** rewrite the shader generator for GLSL ES 1.00 (`attribute`/`varying`, `gl_FragColor`, precision qualifiers, no integer operations or `texelFetch`).
- **Vertex arrays:** remove them or use the OES extension.
- **Framebuffers:** ES 2 has no framebuffer blit or multisampled renderbuffers, and depth textures exist only as an extension, so any offscreen or anti-aliasing path needs a fallback.
- **Textures:** non-power-of-two textures cannot repeat or mipmap, and sized formats such as `RGBA8` are missing.

sm64ex's OpenGL backend comes from the same Fast3D family and already targets GLES 2, so it is a working reference for the shader generator.

### Existing ARM fork

A separate fork runs natively as an AArch64 Linux, SDL2 and OpenGL ES application on R36S-class handhelds (ARM64 work credited to bitflipunix and Tomobobo710). It shows the 64-bit ARM side is solvable, and it needs a Debian Trixie base for its C libraries. It probably does not solve the GLES 2 problem as it stands:

- It is an alpha that quits after the Dam level.
- The write-up links a tarball, not source.
- The R36S GPU supports GLES 3, so the fork likely still uses ES 3. The write-up does not say.

## Suggested order

1. Build SM64 first. It proves the KMSDRM, GLES 2, audio and controller stack with a known-good renderer.
2. Get GoldenEye compiling for aarch64 on a Pi 4, where Mesa provides GLES 3.1, so ARM bugs can be separated from renderer bugs.
3. Do the GLES 2 back-port and move to the Zero 2 W.

Open next step: inventory every GL 3-only call in the GoldenEye port's `port/fast3d/` directory to turn the renderer list above into a concrete worklist.

## Sources

Pages read in full:

- [GoldenEye 007 PC Port README](https://raw.githubusercontent.com/jkdansereau/goldeneye-pc-port/main/README.md): renderer, system requirements, roadmap
- [GoldenEye 007 PC Port build guide](https://raw.githubusercontent.com/jkdansereau/goldeneye-pc-port/main/docs/building.md): build options and asset extraction
- [Perfect Dark port (fgsfdsfgs)](https://github.com/fgsfdsfgs/perfect_dark): OpenGL 3.0 / ES 3.0 requirement
- [How to Play GoldenEye 007 Natively on Your R36S](https://retrohandhelds.gg/how-to-play-goldeneye-007-natively-on-your-r36s/): the AArch64 fork

Seen as search-result excerpts only:

- [RetroPie forum guide to sm64ex on the Pi](https://retropie.org.uk/forum/post/283080): clone, ROM placement and `TARGET_RPI=1` build steps
- [sm64ex Pi setup script (fork copy)](https://www.github.com/beyondmeat/sm64ex-alo/blob/master/pisetup.sh): the `vc4-kms-v3d` check and KMSDRM note
- [GoldenEye decompilation (n64decomp/007)](https://github.com/n64decomp/007)
- [N64Recomp](https://github.com/N64Recomp/N64Recomp)
- [Notebookcheck: GoldenEye 007 receives an unofficial PC port](https://www.notebookcheck.net/N64-classic-GoldenEye-007-receives-an-unofficial-PC-port.1404022.0.html)
- [Time Extension: GoldenEye 007 is now 100% decompiled](https://www.timeextension.com/news/2026/08/after-9-years-of-work-goldeneye-007-n64-is-now-100percent-decompiled)
