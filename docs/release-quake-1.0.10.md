# Quake 1.0.10 for Analogue Pocket

2026-12-08. Pocket only; the MiSTer package is unchanged.

## Changes

- New os25/os30 cores and kernel from openfpgaOS core 0.9.6 (SDK 0.9.9). The core runs the
  CPU, GPU and memory at 95 MHz instead of 100 MHz, where it meets timing.
  Some Pockets have less timing margin than others, and on those the
  overclocked 100 MHz core could corrupt memory and crash with a red "CPU
  trap" screen (openfpgaOS/Doom#16). Game speed, timers and music follow the
  clock the core reports; frame rate can be up to 5% lower.
- The first two columns of every line are no longer black, and the last two
  columns are no longer cut off.
- The kernel keeps saves and background file reads from using the save memory
  at the same time, and lets the GPU finish before resetting it.
- When a map's world textures do not all fit in the fast texture memory, the
  whole map now uses main memory for its textures, instead of some textures
  being read from the wrong place.

The executable is rebuilt from the current source and is new in this release.
The new `os.bin` belongs to these cores: its boot code is baked into them.

## Timing

os25 closes timing at 95 MHz: seed 9, setup slack +0.065 ns, worst hold +0.061 ns. os30 closes timing at 95 MHz: seed 7, setup slack +0.180 ns, worst hold +0.095 ns.

## Verification

Static timing analysis and simulation only. This package has not yet been
played on a Pocket. If it is less stable than 1.0.9 on your Pocket,
reinstall 1.0.9 and report it.

## Install

Extract the ZIP at the SD-card root and merge its folders. Keep your game data in `Assets/quake/common/`. Install the
whole ZIP: `quake.elf`, `os25.rbf_r` and `os.bin` belong together.

## Executable and runtime identity

| Artifact | SHA-256 |
| --- | --- |
| quake.elf | `1cf63a920934c980d89b1cc781153f23c060e79ef494d9ccb30b620f3bd60dca` |
| os25.rbf_r | `880bcb64b88e99123be07565e0cda9a1bec8c8ccb66e0658770591a92a393c80` |
| os30.rbf_r | `80c1a845218bb531f2d8aed583761944c6f93373e3319c7cc667dc90d231d762` |
| os.bin | `56ba596b877cc28a249e41cacb3f5ee01a637217ea8a0c6e1fc3394916c94dd7` |
