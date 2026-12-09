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

## pi-games bridge

The build adds `pi/controller_pg.c` to sm64ex (`pi/apply.sh`, two small hooks in `pi/hooks.patch`) so the game behaves like the programs the [pi-games](https://github.com/munden/pi-games) menu starts:

- Leave by holding both top corners of the touch screen for 2 s, or Start + Back on a controller for 2 s.
- Every connected controller plays (USB or Bluetooth, plugged in at any time, including pads SDL has no mapping for).
- The pi-games web remote works: its on-screen controller, its picture of the screen and its "Exit game" button.
- Optional lower render resolution, scaled up to the screen: set `PG_SM64_RES` to a number of lines (`240`, `360`, `480`, `540`, `720`: widescreen, fills the screen; `240` is 427x240 on a 16:9 screen) or to an exact size (`320x240`, `640x480`: 4:3 keeps its shape, with black bars at the sides). `PG_SM64_FILTER=nearest` gives hard pixels. Unset: the screen's own resolution. The pi-games launcher sets these from `extras/sm64/run.sh --res MODE`.
- Layout: A = A, X or B = B, LT / LB = Z, RT / RB = R, right stick and d-pad = C buttons, Start = Start.

Checked under QEMU only (web picture, exit by the remote and by Start + Back, render scale in both fill and keep-shape modes). Touch corners and real controllers are unverified on the device.

## Online play

Up to four players in the same game, each on their own Pi, everyone as Mario.

- **Start:** in the game press Start (pause), then R (options): **ONLINE PLAY** is the first entry. Pick *Host a game* or *Join a game*; in the lobby guests press A when ready and the host presses A to start. Everything happens inside the game, there is no separate launcher.
- **Lobby server:** players find each other through `pi.munden.org` (port 27007, the [pi-lobby](https://github.com/munden/piden) service) and nowhere else. It also carries the game traffic, so nobody has to open ports.
- **The game:** it is played on the host's save file (the one the host had loaded) and starts in front of the castle. Coins, stars, keys and lives are shared; every Mario has his own health. A warp to another level or area takes everybody; a warp inside an area moves only the player who took it. A Mario who dies costs one of the shared lives and comes back next to another player. When the lives run out, everyone is sent out of the level as in the normal game, with a fresh set of lives.
- **Mario against Mario:** a punch, kick, dive or slide kick knocks another Mario over, and landing on his head flattens him for a moment (the jumper bounces off). Neither costs health; the one hit cannot be hit again for a second and a half.
- **During a game:** L (Back / Select on a controller) opens the online menu: back to the game, leave, or (host) end the game for everyone. Any player can pause; a pause stops the game for all, and any player can end it. The star-select screen of a course and the save question after a star are on everyone's screen and anyone may answer. A sign or a talking character shows its text only to the player who read it. The other players and their health are listed at the left edge.
- **Save files:** only the host's file is written. A guest's own save files are left alone.

How it works: lock-step. Every machine runs the whole game and only button presses travel over the network, three frames ahead of when they are used. Each game step waits until every player's input for it has arrived, so a slow connection slows the game down for all instead of letting it drift apart. The machines compare a checksum of the game every 8 frames and stop with "OUT OF SYNC" if they ever differ. For this to hold, **all players must run the very same binary** (the lobby refuses a different build: arm64 and armhf do not mix), and at the start of a match every machine restarts the game program with the same seed and save file.

The code is `pi/mp.c` (game side), `pi/mp_net.c` (lobby client) and the hooks in `pi/multiplayer.patch`; `pi/apply.sh` adds them to the sm64ex checkout. The design notes are at the top of `pi/mp.c`.

Testing switches (environment): `SM64_MP_SERVER=host:port` (another lobby server), `SM64_MP_NAME`, `SM64_MP_AUTO=host:N` / `join` (go through the lobby unattended), `SM64_MP_BOT=seed` (random input), `SM64_MP_LEVEL=n` (start level), `SM64_MP_TESTSTAR=frame` (a star drops onto the first player), `SM64_MP_LOG=file` and `SM64_MP_TRACE=from:to` (per-frame checksums / full state).

What was checked, and what was not:

- Checked on x86_64 (native build, software renderer, a pi-lobby server on the same machine): the whole path in the game's own menus (pause, options, ONLINE PLAY, host / join, ready, start) with one player on the keyboard and one on the web remote's controller; matches of 2 and 4 players driven by random input in 22 levels (castle grounds, inside and courtyard, the first area of each of the 15 main courses, the secret slide, a cap level, Bowser in the Dark World and the first Bowser fight), about 1,200 to 2,000 game steps each, with every machine's checksum equal on every step; a star collected by one player (both leave the course, both counts go up, the guest answers the save screen, only the host's file changes); shared coins and lives, a Mario dying and coming back, everyone thrown out when the lives run out; pause by one player; a player leaving; Marios hitting each other (a kick and a jump on the head, from random input: knocked over for about a second, no health lost, machines still in step).
- The arm64 and armhf binaries build with online play in them. They were **not run**: nothing here was tried on a real Zero 2 W, so speed with several Marios and the feel over a real network are unknown.
- **Not checked against the real `pi.munden.org`.** From the build machine a connection to port 27007 opened through its proxy but the lobby never answered, and it could not be told whether the proxy or the server was the reason. Try `SM64_MP_SERVER` against your own pi-lobby first if it fails.
- Not exercised: Bowser 2 and 3, the ending, keys and key doors, cap switches, cannons, races (Koopa the Quick, the penguin), boss fights other than Bowser 1, more than about a minute per level. Random input does not finish courses, so anything that needs skill to reach has only been run where a test put it there. If two machines ever disagree the game says "OUT OF SYNC" and stops instead of going wrong quietly.
- Known limits: everyone must have the same build; there is no joining a game that has started; a guest who becomes the oldest player after the host leaves cannot end the game for all; while one player reads a sign the game is paused for everybody (as in the normal game), but only that player sees the text.

## Status

- Both binaries build cleanly from sm64ex `nightly` (d7ca2c0).
- The arm64 binary was run under QEMU user emulation with Mesa's software renderer and reaches the title screen through the GLES 2 path.
- Neither has been run on a real Zero 2 W yet, so KMSDRM output, audio, controller input and frame rate on the device are unverified.

Background notes on N64 ports and the Pi graphics stack: [docs/n64-ports-pi-zero-2w.md](docs/n64-ports-pi-zero-2w.md).
