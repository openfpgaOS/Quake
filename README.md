# Quake for Analogue Pocket

A native port of id Software's **Quake** (1996) for the [Analogue Pocket](https://www.analogue.co/pocket), running as an openFPGA core. The engine is the original GPL Quake source, ported to the openfpgaOS runtime: the game logic runs on a VexiiRiscv RISC-V soft-CPU @ 95 MHz, and the GPU of the os30 core draws the picture, in 320x240 or 640x480.

- Full campaign, both official mission packs, and the X-Men: Ravages of Apocalypse total conversion
- 320x240 or 640x480, chosen in the Options menu
- Original CD soundtrack, streamed from disc rips and mixed in hardware
- 10 save slots and per-game settings, persisted to the SD card
- Twin-stick controls on analog controllers, classic d-pad scheme on the handheld
- Analogizer support: VGA picture and one PlayStation pad or a PS/2 keyboard and mouse

Game data (`.pak` files) is **not** included. Use the data from your own copy of Quake — the shareware episode is freely distributable if you don't own the full game.

## Installing the core

1. Download `quake-vX.Y.Z.zip` from [releases](releases/).
2. Unzip it onto the root of your Pocket's SD card (it merges into `Assets/`, `Cores/`, and `Platforms/`).
3. Add game data as described below.

The core appears on the Pocket under **openFPGA → Quake**.

## Installing the PAKs

All game data goes into **`/Assets/quake/common/`** on the SD card. Filenames and subdirectories are case-sensitive — use exactly the names below.

| Game (selected on the Pocket) | Required files in `Assets/quake/common/` |
|---|---|
| **Quake** (registered) | `pak0.pak`, `PAK1.PAK` |
| **Shareware** (episode 1) | `pak0.pak` (shareware v1.06) |
| **Hipnotic** — Scourge of Armagon | `pak0.pak`, `PAK1.PAK`, `HIPNOTIC/PAK0.PAK` |
| **Rogue** — Dissolution of Eternity | `pak0.pak`, `PAK1.PAK`, `ROGUE/PAK0.PAK` |
| **X-Men** — Ravages of Apocalypse | `pak0.pak`, `PAK1.PAK`, `XMEN/PAK0.PAK` … `XMEN/PAK3.PAK` |
| **Dimension of the Past** — MachineGames episode 5 | `pak0.pak`, `PAK1.PAK`, `DOPA/PAK0.PAK` |

Each entry is a separate "game" in the Pocket's library list — pick the one you want to launch. The registered `pak0.pak`/`PAK1.PAK` come from any classic Quake release (CD, Steam, GOG). Mission pack PAKs go into their own uppercase subdirectory as shown.

### Using the 2021 re-release ("Quake Enhanced") data

Each re-release folder holds one self-contained `pak0.pak`, so no `PAK1.PAK` is needed: copy `rerelease/id1/pak0.pak` → `pak0.pak`, `rerelease/hipnotic/pak0.pak` → `HIPNOTIC/PAK0.PAK`, `rerelease/rogue/pak0.pak` → `ROGUE/PAK0.PAK`, and `rerelease/dopa/pak0.pak` → `DOPA/PAK0.PAK`.

Dimension of the Past ships as **BSP2** maps — the 32-bit brush format with wider node, leaf, clipnode, face and edge records — which the engine now loads alongside classic BSP version 29.

The rest of that folder has no library entry. `rerelease/ctf/` (Threewave CTF) is deathmatch-only. `mg1` (Dimension of the Machine) and `mg3` are BSP2 too, but out of reach on the hardware: their maps run 16–35 MB each against a 24 MB engine heap.

## Adding the soundtrack

The Quake CD carries the game data on track 1 and Trent Reznor's soundtrack on audio tracks **2–11**. The core streams those audio tracks from raw CDDA files placed in **`/Assets/quake/common/cd/`**, named exactly:

```
Assets/quake/common/cd/Quake (USA) (Track 02).bin
Assets/quake/common/cd/Quake (USA) (Track 03).bin
   ...
Assets/quake/common/cd/Quake (USA) (Track 11).bin
```

Each file is headerless 16-bit / 44.1 kHz stereo PCM (standard CD audio). Depending on what you have, getting there looks like:

- **Redump-style rip (one `.bin` per track + `.cue`)** — you're done: copy the ten audio-track `.bin` files into `cd/`. The required names match the redump convention for *Quake (USA)*; if your rip is another region/edition, just rename the files to the names above (the names matter, the region doesn't).
- **Single-file image (`image.bin` + `image.cue`)** — split it into per-track files first, e.g. with [binmerge](https://github.com/putnam/binmerge) (`--split`) or any cue tool, then copy/rename the audio tracks as above.
- **Audio files (FLAC/WAV/MP3, e.g. your own CD rip or the OST)** — convert each track to raw PCM with ffmpeg:

  ```bash
  ffmpeg -i "02 - Quake Theme.flac" -f s16le -ar 44100 -ac 2 "Quake (USA) (Track 02).bin"
  ```

Sanity checks: the files must be raw — about 10.1 MB per minute of audio; if playback is loud static, the source wasn't decoded (e.g. a renamed `.flac`). Track numbering starts at **02** (track 1 is the data track, there is no music for it).

Music is optional — the game runs silently without the `cd/` directory. It works for the registered **Quake** game, **Dimension of the Past** (the same files) and the two mission packs: their tracks go into `cd/hipnotic/` and `cd/rogue/` as `track02.bin` … `track09.bin`. Music volume is in the in-game Options menu. Playback costs almost no CPU: tracks stream via DMA into a ring buffer and the FPGA mixer resamples them to 48 kHz in hardware.

## Saves and settings

- **10 save slots** per game, stored as `s0.sav` … `s9.sav` in `Saves/quake/common/` — saved through the normal Quake menu.
- Settings are persisted per game (`quake.cfg`, `shareware.cfg`, `hipnotic.cfg`, `rogue.cfg`, `xmen.cfg`).
- Settings are written when you leave the Options menu.
- **Options → Resolution** switches between 320x240 (faster) and 640x480 (sharper), also during a game.
- Advanced launch options live in the matching `.ini` (e.g. `quake.ini`) — command-line arguments, config name, and the UART render trace (`HOST_SPEEDS=1`) for debugging.

## Controls

### Handheld / digital pads

| Input | Action |
|---|---|
| D-pad ↑ / ↓ | move forward / back |
| D-pad ← / → | turn left / right |
| L1 + D-pad ← / → | strafe left / right |
| A | fire |
| B (tap) | open / use |
| B (hold) | run |
| X | jump |
| Y | crouch / swim down |
| R1 + A / B | look up / down |
| R1 + X / Y | next / previous weapon |
| L2 | run |
| R2 | fire |
| Start | menu |
| Select | scores / status |

### Analog controllers (dock, Bluetooth pads, PSX-Analog over SNAC)

| Input | Action |
|---|---|
| Left stick | move forward / back + strafe left / right |
| Right stick | look (yaw + pitch) |
| R2 | fire |

Buttons behave as in the digital table. In menus: d-pad to navigate, A/B to select, Start for back/escape.

Dock/Bluetooth pads use a reduced look sensitivity (`joy_docklook` console cvar, 0–1, default 0.8) and a softened movement-stick response near the centre (full deflection still gives full speed). A SNAC DualShock (PSX Analog) runs 1:1 on both sticks.

### Xbox controller through a ChisLink

With a ChisLink in the link port, one Xbox Wireless Controller
works as player 1, without the dock. It connects by itself after the start, which
can take 30 seconds. The first time, hold its pair button until the light blinks
fast. View is Select and Menu is Start.

### Mouse

A USB mouse on the Analogue Dock aims while the pad keeps doing everything else. Unplugged, nothing changes.

| Input | Action |
|---|---|
| Move left / right | turn (sidestep while `+strafe` is held) |
| Move up / down | look up / down |
| Left button | fire |
| Right button | walk forward |
| Middle button | mouse look (`+mlook`) |

The buttons are the stock `MOUSE1`–`MOUSE3` binds, so **Options → Customize controls** rebinds them like any other key, and **Options → Mouse Speed** / the `sensitivity` cvar sets the rate. Aiming is free-look by default (`freelook 1`); set `freelook 0` in the console for the vanilla scheme, where the mouse walks forward/back unless the middle button is held. `m_pitch`, `m_yaw`, `m_forward`, `m_side` and `lookstrafe` behave as in stock Quake.

## Online play

Choose **Multiplayer → Join a Game** to look for servers, or **New Game** there to
host one. **Play over** says what is in the link port. It starts on what was found there:

| What is in the link port | Players | |
| --- | --- | --- |
| ChisLink | up to the limit of the host | over Wi-Fi, also with a PC |
| Game Boy Advance link cable | 2 | between two Pockets |
| Game Boy Advance Wireless Adapter | 2 to 4 | one on every Pocket |

All Pockets need the same version of the game. Plug the cable or adapter in before
you connect. If it comes loose during a game, plug it back in: the others
wait 60 seconds for you. The Xbox controller needs the ChisLink, so it does not work
together with a cable or an adapter.

With the ChisLink, the `net_server1` to `net_server4` console variables add servers
in other networks.

Uneven packets are evened out with a delay of at most 0.12 seconds, and your own
movement is shown at once instead of after the way to the server and back.
`cl_smooth 0` and `cl_predict 0` switch this off. `cl_showsmooth 2` shows
how the connection does: pictures per second, delay, round trip and the longest gap.

A PC server must send packets of at most 1400 bytes. Unchanged QuakeSpasm servers
send larger ones, so they cannot be joined: the game stops after "connection accepted".

The ChisLink must already know your Wi-Fi. To keep the Wi-Fi and the controller
connected at the same time, it needs our own firmware, *pocketlink*: see the
[core release](https://github.com/openfpgaOS/openfpgaCore/releases/tag/openfpgaos-pocket-v1.3.0). With the maker's firmware, use one of the two.

## Analogizer

The core supports the [Analogizer](https://github.com/RndMnkIII/Analogizer) adapter. Everything is configured from the Pocket menu under **Core Settings → Interact**:

- **Enable Analogizer** — Off / On, for a VGA picture
- **SNAC Adapter** — None, PSX, PSX Fast, PS/2 Keyboard+Mouse
- **SNAC Controller Assignment** — SNAC→P1 or SNAC→P2

Settings persist across sessions. RGBS, RGsB, YPbPr and Y/C video and the picture offsets need Quake 1.2.0 or older.

## Building from source

Requires a `riscv64-elf-gcc` toolchain (the build auto-detects `riscv64-unknown-elf-gcc` too).

```bash
cd src/quake
make            # build → build/quake/ (ELF + complete core layout)
make copy       # copy onto a mounted Pocket SD card
make package    # create releases/quake-vX.Y.Z.zip
```

The engine sources live in `src/quake/engine/` — stock id Software files plus the openfpgaOS drivers (`sys_of.c`, `vid_of.c`, `snd_of.c`, `cd_of.c`, `in_of.c`). The renderer of the Pocket version is in `src/quake/os30/`: the GPU of the core draws walls, models, sprites, particles and the 2D pictures. MiSTer builds (`TARGET=mister`) keep Quake's software renderer in `engine/`.

## Acknowledgements

- **id Software** — Quake, and for releasing the source under the GPL. Quake® is a registered trademark of id Software LLC.
- **Hipnotic Interactive** and **Rogue Entertainment** — the official mission packs.
- **Zero Gravity Entertainment** — X-Men: Ravages of Apocalypse.
- **Analogue** — the Pocket and the openFPGA framework.
- **RndMnkIII** — the Analogizer project that this core's analog video and SNAC support builds on.
- **ThinkElastic / openfpgaOS** — the RISC-V SoC, GPU gateware, kernel and SDK this port runs on.
- **musl libc** — the C library statically linked into the core.

## License

The Quake engine code (`src/quake/engine/`) is licensed under the **GNU GPL v2**, following id Software's source release. The openfpgaOS SDK components carry their own license (Apache-2.0, see SPDX headers). Game data is copyrighted by id Software and is not distributed with this core.
