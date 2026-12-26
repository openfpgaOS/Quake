Execution profile of Quake

pgo/quake-profile/ holds GCC 13.2 counter files (.gcda), one per source file. The build compiles every file with its
counters: GCC then knows which branches are taken, which functions are hot and which code hardly ever runs. The files
contain execution counts, no game data and no executable code.

Training: the app simulator (qsim) plays demo2, demo3 and a live game with 30 steps per second (pgo/live30.cfg). Test:
demo1 and the simulator's own live game play1, which the training did not use. Effect:
3.4 to 5.4% less CPU time (simulated). All pictures are the same.

d_edge.c, r_main.c and cl_main.c are left out (PGO_SKIP in the Makefile): with their counters GCC adds floats in another
order, which -ffast-math allows, and a few pictures differ in single pixels. Compare the pictures again after a new
training.

The training build has no link-time optimization, because the linker has to wrap Con_Printf to print the counters.

The object names in the counter files start with /quake-profile/, a made-up path. GCC mixes the object name into the
profile IDs of static functions; training and use both pass this name with -dumpdir, so a build gives the same code in
any folder. No such folder is needed.

After a change of the source: a changed function is compiled without its counters and GCC warns about it
(-Wcoverage-mismatch). The code stays correct, only this function loses the gain. Train again after larger changes or
with another compiler version:

  bash tools/pgo/train.sh QSIM APP_DIR DATA_DIR

It builds with PGO_TRAIN=1 into .obj/quake-train (engine/pgo_train.c prints the counters at the end), plays the runs,
merges the counters and prints the new folder. "make PGO=0" builds without the profile.
