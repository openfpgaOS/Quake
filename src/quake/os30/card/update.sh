#!/bin/bash
# update.sh [CARD] : replaces only quakeos30.elf on the card (0.0.1 -> new). Saves, settings and all other files stay as they are.
set -euo pipefail; cd "$(dirname "$0")"; C=${1:-/Volumes/POCKETDEV}; F=Assets/quake/common/quakeos30.elf; h() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ -f "$C/$F" ] || { echo "not on the card: $F"; exit 1; }
[ "$(h "$C/$F")" = "$(h old/quakeos30-0.0.1.elf)" ] || { echo "the card has another version, nothing copied"; exit 1; }
L() { (cd "$C" && find Assets/quake Saves/quake Cores/thinkelastic.quakeos30 Cores/ThinkElastic.quake -type f ! -name '._*' ! -path "./$F" ! -name quakeos30.elf -print0 | sort -z | xargs -0 shasum -a 256); }
L > u-before.txt
COPYFILE_DISABLE=1 cp -X new/quakeos30.elf "$C/$F.new"; sync; [ "$(h "$C/$F.new")" = "$(h new/quakeos30.elf)" ] || { rm "$C/$F.new"; echo "copy differs"; exit 1; }
mv -f "$C/$F.new" "$C/$F"; rm -f "$C/Assets/quake/common/._quakeos30.elf" "$C/Assets/quake/common/._quakeos30.elf.new"; sync
[ "$(h "$C/$F")" = "$(h new/quakeos30.elf)" ] || { echo "read back differs"; exit 1; }
L > u-after.txt; cmp u-before.txt u-after.txt && echo "updated and read back OK; $(wc -l < u-after.txt) other files unchanged"
