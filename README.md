# MGSTTS-nx

Unofficial Nintendo Switch homebrew port of **Metal Gear Solid: The Twin Snakes** (GameCube), European (`GGSPA4`) and US (`GGSEA4`) versions.

> **Which version should I use? The European (PAL) one.** It is the version I played from start to finish and tuned, and it slows down less often in heavy scenes. The US version works too, but its slowdowns are bigger and it has been tested much less. Each version needs your own discs of the same region.
>
> - European (PAL), **recommended**: folder `MGSTTS`, file `MGSTTS.nro`
> - US: folder `MGSTTS-USA`, file `MGSTTS-USA.nro`

It is not an emulator. DolRecomp statically recompiles the game's PowerPC code to ARM64, the msg-twinsnakes-recomp runtime replaces the GameCube SDK, and everything is drawn natively with Deko3D.

**[Download the latest release](https://github.com/ramonDias07/MGSTTS-nx/releases/latest)** · [Issues](https://github.com/ramonDias07/MGSTTS-nx/issues) · [Build guide](docs/build.md)

| | |
| --- | --- |
| ![Title screen](docs/screenshots/title.jpg) | ![Snake by the containers, European version](docs/screenshots/containers.jpg) |
| ![Tank hangar](docs/screenshots/hangar.jpg) | ![Snake reflected in a mirror](docs/screenshots/mirror.jpg) |

![The port menu](docs/screenshots/menu.jpg)

*Captured on a real Switch.*

## Status

The European version was played from start to finish on a real Switch. The US version runs too, with less testing. Most of the game runs at full speed with the CPU boost; the heaviest scenes still drop. See [Known issues](#known-issues).

## Install

1. Copy the `switch` folder from `mgstts-nx-v1.0.0.zip` to the root of your SD card. It has both versions; use `MGSTTS` (European, **recommended**) and delete the folder of the one you don't use (`MGSTTS-USA` = US).
2. On a Windows PC, run `MGSTTS-Setup.exe` from `mgstts-nx-installer-v1.0.0.zip` and choose your own disc 1 and disc 2 images (ISO/GCM, RVZ, NKit or CISO; not zipped). It finds out by itself whether they are European (`GGSPA4`) or US (`GGSEA4`).
3. Wait for **"DONE! You can close this window."** A bar shows the step, the percentage and the time. It took about 1 minute on our PC.
4. Copy the generated `switch` folder to the SD card too, merging it with the first one.
5. Start the game in application mode (hold `R` while opening a game to get the Homebrew Menu, or use a forwarder). Applet mode does not have enough memory.

## Memory cards and auto update

- The game sees two virtual memory cards, slot A and slot B, kept in the `saves` folder on the SD card.
- When the game is opened with internet, it looks for a new version and asks before installing it. It can be turned off in the menu (**Auto update**).

## Moving your saves between the two versions

The European and the US version keep separate saves, in different formats. To continue your game on the other version, use the save converter (Windows): `mgstts-nx-save-converter-v1.0.0.zip`.

1. Copy your save file from the SD card to the PC, or put the SD card in the PC. European: `switch/MGSTTS/saves/slot_a.raw`. US: `switch/MGSTTS-USA/saves/slot_a_usa.raw`.
2. Open `MGSTTS-SaveConverter.exe` and select that file (or drag the file onto the program). It finds out by itself which version the saves are from.
3. It writes the file for the other version, with the right name and folder, and tells you where. Your original file is not changed.

It works in both directions. The play time is kept.

## Controls

| Switch | Game |
| --- | --- |
| `A` `B` `X` `Y` | `A` `B` `X` `Y` |
| `+` | Start (pause, skip cutscenes) |
| `−` | Codec |
| `R` | `Z` (first person) |
| `ZL` / `ZR` | `L` / `R` |
| `L` / `L3` | `L` / `R` pressed lightly |
| D-pad and sticks | D-pad and sticks |
| `+` and `−` together | Port menu |

Every button can be changed in the menu, tab CONTROLS.

### Mini video window

Some scenes open a small video window during gameplay. It is set to **GIF** by default. To change it, open the port menu (`+` and `−` together), tab **GRAPHICS**, **Mini video window**:

- **GIF** (default): records a short clip when the window opens and plays it in a loop. It is the lightest way to keep the window.
- **LOW**: draws the window 1 frame in 6 and repeats it.
- **ON**: the window as in the original game. It draws the scene a second time every frame, so it is slow.
- **OFF**: hides the window.

The change applies at once.

### Psycho Mantis fight: use controller port 4 (small spoiler)

In the Psycho Mantis fight you need to change the controller port, as on the GameCube. Here you do it in the port menu: press `+` and `−` together, tab **SETTINGS**, and set **Controller port** to **4**. Set it back to **1** after the fight.

## Which version should I play? I recommend the European one

- **European (PAL):** the version I tested from start to finish on a real Switch, and the one I tuned the optimizations on. It needs 50 steps per second, so it slows down less often in heavy scenes.
- **US:** it should work well too and gets the same optimizations, but it needs 60 steps per second, so its slowdowns are bigger. It has also been tested much less.

**What about 50 Hz on a 60 Hz screen?** In my own play, the mismatch was practically impossible to notice.

## ⚡ Want more performance? Use the auto boost

Press `+` and `−` together to open the port menu. The boosts only turn on when the game is heavy, then turn off by themselves.

| Option | Default | Up to |
| --- | --- | --- |
| CPU BOOST | 1785 MHz | 1785 MHz |
| GPU BOOST | 614 MHz | 768 MHz |

This game depends on the CPU boost: at the base clock, heavy scenes run in slow motion. I want it to depend less on high clocks and I will keep trying to optimize it, but I can't promise that: there is still some room, but in my measurements what is left to gain is much less than the heavy scenes would need to run at the base clock.

## Resolution, clocks and power

- **Resolution:** the game draws its scene at 512x448, as on the GameCube. There is no dynamic resolution. The output is 528 lines in handheld and 480 docked, with FSR1; both can be changed in the menu.
- **Clocks:** the port does not lock the system's clocks. In handheld, OFFICIAL GPU BOOST and BOOST WITH RAM 1600 (both on by default) use the console's official GPU 460 MHz + RAM 1600 MHz mode; docked they do nothing.
- **CPU BOOST:** turns on when the game's steps start running late or a core is full, and turns off when the normal clock is enough again. In heavy scenes it stays on most of the time.
- **GPU BOOST:** turns on only when the GPU load reaches about 85 %.
- **Power draw (my own tests, handheld):** about 2.9 to 3.7 W, even with the CPU boost on most of the time. This may not hold for the whole game.

## Why lowering the ceiling to 30 fps didn't work

This was the first thing I tried, more than once. The short answer: in this game it does not save any work.

**The game has no clock of its own.** Most later games measure how much time passed and move everything by that amount, so 30 or 60 images per second play at the same speed. The Twin Snakes doesn't: it moves one fixed step at a time, and everything (animation, enemies, collisions, controls, timers) was written for one step per frame. Full speed is 50 steps per second on the European version and 60 on the US one. That is also the ceiling: more steps would just make the game run too fast.

| What I tried | What happened |
| --- | --- |
| Plain 30 fps limit | Slow motion: about 60 % speed on the European version and 50 % on the US one. Some CPU time is left over, but the game cannot use it (see below). |
| "30 full speed": 2 game steps for each image | Correct speed, and it is still in the menu. But in heavy scenes it costs the same as unlocked. |
| Skipping more images than the game does | With the CPU limited to 1224 MHz, the scenery dropped to about 11 images per second and the game still ran at 85-88 % speed. Removed. |
| Telling the game the console is faster than it is | Not possible: the game never asks. |

**Why "30 full speed" saves nothing in heavy scenes:** the game already has its own frame skip. When a step runs late, it does not redraw the 3D scene for the next image. So in a heavy scene it is already doing 2 steps and 1 drawing, which is exactly what a 30 fps mode would do. This is also why the FPS counter can show 50 while the scenery itself is only being redrawn 25 times per second.

**Why the game doesn't use the CPU time left over by a 30 fps limit:** after each step, the game goes to sleep until the next image is due. It doesn't check whether it is behind, and it doesn't work ahead, because the next step needs the buttons you press at that moment. The only way to use that time is to run a second step for each image. That is what "30 full speed" does, and in heavy scenes the second step uses up the time that was saved.

**Why the limit works in cutscenes but not while playing:** cutscenes were made for it. During them the game itself switches to one step for every two screen refreshes, so 25 per second on the European version and 30 on the US one is their normal speed. Gameplay was made for one step per refresh. With the same limit, Snake, the guards and the timers get only half the steps they need each second on the US version, and 60 % on the European one.

**Why not just change the game so it isn't built this way?** Because there is no source code to change. The disc only has the finished program, made for the GameCube's processor. This port translates that program, instruction by instruction, into native Switch code ahead of time, and replaces the console parts around it (graphics, sound, controls, disc) with native versions. So the Switch runs it natively, but it is still the original logic, with the original rules. The "one step per frame" rule isn't a setting in one place: it is spread over a program with more than 20,000 functions, in every speed, timer, animation and collision that assumes it. Changing it means finding and rewriting each of those by hand, without the original names or notes, and one missed spot can break a door, a boss or a cutscene. Single pieces can be rewritten, and that is how the optimizations here were made, but not the whole game's timing. With the source code it would be more feasible, but still a lot of work.

**What actually limits the game** is mostly the CPU. The heaviest part is one thread running the original game code, but in some places, such as the containers at the start of the US version, the thread that prepares the drawing is close to its limit too. The original code mixes game logic and drawing commands so tightly that splitting them between cores only helped in part, and giving the GPU more work made things slower. What did help was rewriting the expensive pieces as native code one at a time (snow, skinning, curved surfaces, particles) and caching the drawing lists.

**When the console can't keep up, two things happen.** First the game redraws the 3D scene less often. If that isn't enough, the game itself slows down. Each step costs about the same on both versions, but the European one needs only 50 per second: at 45 fps it runs at 90 % speed, while the US version runs at 75 %. The US version looks smoother when it holds 60; the European one stays closer to full speed in heavy scenes.

## Known issues

- For one frame, the screen can show a plain green color when you enter the Underground Base. It is harmless; I haven't fixed it yet.
- Heavy scenes still drop below full speed: chaff grenades with several soldiers close by, some explosions, and a few cutscenes with many effects (the ravens in the Raven fight, for example).
- Heavy scenes need the CPU boost (on by default). At the base clock they run in slow motion.
- The US version has less room to spare, because it needs 60 steps per second instead of 50. It has also been tested much less than the European one.
- **Return to title** (port menu) can sometimes break: the game may freeze or stay on a black or gray screen, right away or later, when you change areas. Save before using it. If it happens, close the game and open it again.
- Rarely, a surface can blink for a moment.
- One of the mirrors in the Psycho Mantis room does not reflect correctly.
- The Japanese version is not supported.

## Found a bug?

Bugs are expected in a first release. If you find one, please open an [issue](https://github.com/ramonDias07/MGSTTS-nx/issues):

1. Open the port menu (`+` and `−` together), tab **LOGS AND DIAGNOSTICS**, and turn the log on. Restart the game.
2. Make the problem happen again. If it is a visual problem, also turn the frame capture on in the same tab and press `L3 + R3` when it is on screen.
3. Attach the newest file from `log/`, your `config/MGSTTS.toml` and, if there is one, the console's crash report from `/atmosphere/crash_reports/`. Say which version you use (European or US) and where in the game it happened.
4. Turn the log off again: it costs some performance.

## What is in the code

| Folder | Contents |
| --- | --- |
| `app/switch/` | CMake project of the NRO and the Horizon side: Deko3D GPU backend, shader generator, port menu, clocks, audio, input and video. |
| `app/gxruntime/` | The CPU runtime file changed for this port. |
| `patches/` | Changes over pinned versions of msg-twinsnakes-recomp, DolRecomp (LLVM backend) and LMNX-Deko3D. |
| `tools/` | Fetch the dependencies, extract the discs, generate the game code, convert the port to the US version and build. |
| `installer/` | The Windows installer. |
| `docs/` | Build guide and references. |

## Credits

- **[msg-twinsnakes-recomp](https://github.com/alphanu1/msg-twinsnakes-recomp)** by Ben Templeman (alphanu1): the base of this port. Symbols, the runtime that replaces the GameCube SDK, and the host.
- **[DolRecomp](https://github.com/ExpansionPak/DolRecomp)** and **[ModernGekko](https://github.com/ExpansionPak/ModernGekko)** by ExpansionPak and contributors: the static recompiler and its CPU headers.
- **[RecompCore](https://github.com/aharonahdoot/RecompCore)** by aharonahdoot, derived from **[Dolphin](https://github.com/dolphin-emu/dolphin)**: the CPU runtime.
- **[lm-nx](https://github.com/StevensND/lm-nx)** by StevensND and contributors: the LMNX-Deko3D backend and a reference for GX on Deko3D. It includes plume, uam, parts of Mesa and xxHash.
- **[SaltyNX](https://github.com/masagrator/SaltyNX)**, **Status Monitor Overlay** and **ReverseNX-RT** by masagrator: references for reporting FPS and resolution to the console overlays.
- **[devkitPro](https://devkitpro.org)**: devkitA64, libnx and deko3d. **[zstd](https://github.com/facebook/zstd)**: used by the installer to read RVZ images.
- Icon art by **SirYodaJedi** on [SteamGridDB](https://www.steamgriddb.com/grid/137009).

See [References](docs/references.md) and [Contributors](CONTRIBUTORS.md).

## Support

If you enjoy my work and want to support me:

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/houndbrramon)

## Legal notice

*Metal Gear Solid: The Twin Snakes* was developed by **Silicon Knights** with **Konami Computer Entertainment Japan** and published by **Konami**. *Metal Gear* was created by **Hideo Kojima** and belongs to **Konami Digital Entertainment**. This is a non-commercial fan project, **not affiliated with or endorsed by** Konami, Silicon Knights or Nintendo. No disc image, game data, texture, audio or video is distributed here, and nothing derives from leaked source code. You need your own original discs. Rights holders with a concern can open an issue, and the material will be reviewed or removed promptly.

Please don't ask for or share disc images.

## Licenses

The code of this port is GPL-3.0. Dependencies keep their own licenses: DolRecomp and ModernGekko (GPL-3.0), RecompCore/Dolphin (GPL-2.0-or-later and others, per file), LM-NX (MIT, copy in [`licenses/`](licenses/)), plume (MIT), uam (zlib), Mesa (MIT), xxHash and zstd (BSD). msg-twinsnakes-recomp declares GPL-3.0 in its `THIRD_PARTY.md`; see [References](docs/references.md#licenses). The GPL-3.0 covers only the code of this repository, not the original game or data extracted from it.
