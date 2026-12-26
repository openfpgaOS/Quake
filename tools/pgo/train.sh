#!/bin/bash
# tools/pgo/train.sh QSIM APP_DIR DATA_DIR : make the counter files in src/quake/pgo again (see README.txt there).
#   QSIM      app simulator (openfpgaSDK/tools/qsim with additions, see README.txt)
#   APP_DIR   the simulator's profile of Quake (openfpgaSDK/tools/qsim/apps/quake)
#   DATA_DIR  folder with pak0.pak and pak1.pak
set -euo pipefail
QSIM=$(realpath "$1") APP=$(realpath "$2") DATA=$(realpath "$3")
cd "$(dirname "$0")/../.."
OUT=$PWD/.obj/quake-train NEW=$PWD/.obj/quake-profile.$$ JOBS=${JOBS:-4}
RUNS=${RUNS:-"demo2 demo3 live30"}

make -C src/quake -j"$JOBS" PGO_TRAIN=1 "$OUT/app.elf"
play() {
    mkdir -p "$OUT/run-$1"
    if [ "$1" = live30 ]; then
        set -- "$1" --file "live30.cfg=src/quake/pgo/live30.cfg" --args "+exec live30.cfg" --end-on QSIM_END
    else
        set -- "$1" --args "+timedemo $1 +host_framerate 0.1"
    fi
    "$QSIM" "$OUT/app.elf" --app "$APP/quake.app" --data-dir "$DATA" --out "$OUT/run-$1" --label "$1" --quiet "${@:2}" \
        > "$OUT/run-$1.txt" 2>&1
    python3 tools/pgo/gcda.py stream "$OUT/run-$1/console.log" "$OUT/$1.stream" "$NEW" > "$OUT/$1.units"
}
export -f play; export QSIM APP DATA OUT NEW
printf '%s\n' $RUNS | xargs -P "$JOBS" -I{} bash -c 'play {}'
for r in $RUNS; do
    bash tools/sdk-container.sh riscv64-unknown-elf-gcov-tool merge-stream "$OUT/$r.stream"
done
read -r units < "$OUT/${RUNS%% *}.units"
python3 tools/pgo/gcda.py finish "$NEW" "$(wc -w <<< "$RUNS")" "$units"
echo "New counter files: $NEW"
echo "Replace src/quake/pgo/quake-profile by this folder, then: make -C src/quake"
