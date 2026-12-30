#!/bin/bash
# install.sh [CARD] : copies the test core onto the card, with a copy of the normal Quake saves and settings. Refuses to overwrite anything that is already there.
set -euo pipefail; cd "$(dirname "$0")"; C=${1:-/Volumes/POCKETDEV}; [ -d "$C/Cores" ] || { echo "no card at $C"; exit 1; }
for f in pak0.pak PAK1.PAK; do [ -e "$C/Assets/quake/common/$f" ] || { echo "missing on the card: Assets/quake/common/$f"; exit 1; }; done
python3 pack.py; S=card/Saves/quake/thinkelastic.quakeos30; mkdir -p "$S"
[ -d "$C/Saves/quake/common" ] && (cd "$C/Saves/quake/common" && find . -type f ! -name '._*' ! -name .DS_Store -print0) | while IFS= read -r -d '' f; do mkdir -p "$S/$(dirname "$f")"; cp "$C/Saves/quake/common/$f" "$S/$f"; done
(cd card && find . -type f ! -name .DS_Store -print0 | sort -z | xargs -0 shasum -a 256) > SHA256SUMS
n=0; while IFS= read -r f; do [ -e "$C/$f" ] && { echo "exists: $f"; n=1; }; done < <(cd card && find . -type f); [ $n = 0 ] || { echo "nothing copied"; exit 1; }
COPYFILE_DISABLE=1 rsync -rt --no-perms card/ "$C/"; sync
sums=$PWD/SHA256SUMS; (cd "$C" && shasum -a 256 -c "$sums" --quiet) || { echo "copy differs"; exit 1; }; echo "copied and read back OK: $(wc -l < SHA256SUMS) files"
