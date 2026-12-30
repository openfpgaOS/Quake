# Quake on the os30 core (test version, not released)

Build: `make -C src/quake <repository>/.obj/quake/app.elf`. In a fresh checkout, first copy the three ignored files `crt1.o`, `crti.o` and `crtn.o` into `src/sdk/musl/lib/` from another checkout of this repository. The build does not notice changed headers: remove `.obj` after changing one. The program runs on the os30 core image of Quake II 1.2.0 (core 1.2.0).

`card/` holds the scripts that made the test core `thinkelastic.quakeos30` for the SD card. `pack.py` needs `quakeos30.elf` (the program built here) and, in `src/`, the released `quake-v1.1.3.zip` and `quake2-v1.2.0.zip`. `install.sh` makes a first installation, `update.sh` replaces only the program.

Tested files (SHA-256). A new build differs from them only in the build time that the program prints:
- first test version, the commit before this file: `ca0828f7f7d8ca59884cab99c72344321ebb6121a06dae1884aec991053b93f7`
- all effects: `f28b23dad4836b6b5654ab2a53d99adb7ace6ca2b8962b7a35ed000ef74ec464`
