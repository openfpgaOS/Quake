# Quake engine optimization round — 2026-09

The patches produced by the September 2026 optimization pass on
`src/quake/engine`, kept here as provenance. Each one is a `git diff` against
the baseline tree (baseline app ELF sha256
`0d7bd13e1721e62c78a3d5e03792d81d115006de8584234849b0197c6894b546`) and
applies with `git apply`.

| patch | what it is | applied? |
|---|---|---|
| `combined-r2.patch` | rounds 1 + 2 of the **bit-exact** optimizations: about **30% less CPU work** with byte-identical rendering (41 files) | yes — this is the round that shipped |
| `float-trig.patch` | float-only trigonometry in `mathlib.c` / `view.c`: replaces the double-precision `sin`/`cos` path that the profile showed costing several percent of all cycles | yes — **not bit-exact**; it changes rendering, deliberately |
| `race-fixes.patch` | fixes three pre-existing CPU/GPU timing races (`d_scan.c` water warp, `d_part.c`, `d_surf.c`, `r_main.c`, `vid_of.c`) | **no** — not applied |
| `applied-working-tree.patch` | the complete working tree as it stood at the end of the round: `combined-r2` + `float-trig` | — (the sum of the two applied patches) |

`race-fixes.patch` is worth reading before the next round. The races it
addresses are real but latent: they need the GPU to lag behind the CPU in
ways the shipped bitstream normally does not. The most concrete one is the
water warp — `R_RenderView_` puts the 320x200 warp buffer on the **stack**,
the GPU rasterizes into it, and `D_WarpScreen` then reads it back through the
**cached** alias with no `of_cache_inval_range`. `r_waterwarp` is 0 by
default, so no shipped configuration hits it.

## How these were verified

With **qsim**, which lives in the openfpgaOS SDK at `tools/qsim/` (it used to
sit in this repository under `tools/qsim/`). qsim boots the production app ELF
under an emulated os25 Pocket — VexiiRiscv CPU with a cache/timing model,
kernel services and ECALLs, and a GPU raster model validated byte-for-byte
against the `gpu_core` RTL — and produces a per-function profile plus
per-frame pixel/z/palette hashes.

`combined-r2.patch` is "bit-exact" in the precise sense that
`tools/qsim/gate.sh baseline.elf combined-r2.elf` compares equal on every
frame of five workloads (three timedemos, a live single-player game, and a
run with the default-off render paths turned on) in five GPU-schedule and
memory-coherency modes — the only differences being six `fx2` frames that the
baseline itself renders differently under its own schedules.

`noise-elfs/` holds the build artifacts that round produced and that belong to
this repository rather than to the tool: seven functionally identical layout
variants of the baseline (link padding and `-falign-*`, used to measure the
model's ±0.6% `est_cycles` noise floor), `g.elf` (the same build with `-g`,
which `tools/qsim/coverage.py` needs to map PCs to source functions) and
`uninit.elf` (a validation build that reads never-initialized memory, which
only the gate's seeded-memory mode catches). They are gitignored (`*.elf`) and
rebuildable with `tools/qsim/apps/quake/noise/build_variant.sh`.

The measurement reports for this round moved to the SDK alongside the tool:
`tools/qsim/apps/quake/BASELINE_PROFILE.md`, `PROFILE_R1B.md` and `GATE_R1.md`,
with `tools/qsim/apps/quake/README.md` describing how to reproduce any of it.

`reports/` holds the per-cluster implementation and review records from both
rounds and the follow-ups (`r1_results.json`, `r2_results.json`,
`fu_results.json`) and the round-1 gate report (`GATE_R1.md`).
