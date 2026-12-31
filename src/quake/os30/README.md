# Renderer for the os30 core

The Pocket version of Quake draws with the GPU of the os30 core. MiSTer builds do not use this folder.

- `r30.c`: walls, light, sky, liquids, models, sprites, particles, dynamic lights
- `draw30.c`: 2D pictures and text
- `vid30.c`: start, palette, change between 320x240 and 640x480 (`vid_480p`; `-of_mode 0|1` on the command line wins)
- `shim30.c`, `q30_shim.h`: what the GL layer expects from its game
- everything else: the GL layer of Quake II for openfpgaOS, with small changes

In a fresh checkout, first copy the three ignored files `crt1.o`, `crti.o` and `crtn.o` into `src/sdk/musl/lib/` from another checkout of this repository. The build does not notice changed headers: remove `.obj` after changing one.
