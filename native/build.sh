#!/bin/sh
# Build DTS Skinner native as one Cosmopolitan executable: o/skinner.exe
#   sh build.sh                      # downloads cosmocc 3.9.2 into .cosmocc/ on first use (needs curl, unzip, sha256sum)
#   COSMOCC=/path/to/cosmocc sh build.sh   # or use an existing toolchain, e.g. the fork's .cosmocc/3.9.2
# Run from a POSIX shell (Git Bash on Windows). (cosmocc's own make cannot spawn mkdir/cp here, so no Makefile.)
set -e
[ -z "$COSMOCC" ] || COSMOCC=$(cd "$COSMOCC" && pwd)
cd "$(dirname "$0")"
COSMOCC=${COSMOCC:-.cosmocc/3.9.2}
[ -x "$COSMOCC/bin/cosmocc" ] || sh scripts/download-cosmocc.sh "$COSMOCC" 3.9.2 f4ff13af65fcd309f3f1cfd04275996fb7f72a4897726628a8c9cf732e850193
FLAGS="-O2 -g -Wall -Wno-unused-function -Ithird_party"
mkdir -p o
rm -f o/main.o o/dts.o o/glb.o o/plat_win.o
# The "Custom map buildings" family: the interiors named in static/t1-buildings receipts (add_t1_buildings.py writes
# them with json.dumps(indent=2, sort_keys=True), so each source is a 4-space key inside the 2-space "sources" key, and
# its 6-space "model" the name it is listed under: a merged team pair, be_rig and ds_rig, both say "rig").
# One line per source: lowercase stem, tab, model.
awk '/^  "/ { inside = $1 == "\"sources\":" }
     inside && /^    "/ { s = $0; sub(/^    "/, "", s); sub(/": \{$/, "", s); s = tolower(s) }
     inside && /^      "model": "/ { m = $0; sub(/^      "model": "/, "", m); sub(/",?$/, "", m); print s "\t" m }' \
  ../static/t1-buildings/*.json | sort -u > o/t1-buildings.txt
pids=
for f in main dts glb; do "$COSMOCC/bin/cosmoc++" $FLAGS -std=gnu++20 -fexceptions -c -o o/$f.o src/$f.cc & pids="$pids $!"; done
"$COSMOCC/bin/cosmocc" $FLAGS -std=gnu11 -c -o o/plat_win.o src/plat_win.c & pids="$pids $!"
for p in $pids; do wait $p; done  # set -e stops on the first failed compile
# cosmocc 3.9.2 can exit 0 after a compile error and leave no object, so check for each one.
for f in main dts glb plat_win; do [ -f o/$f.o ] || { echo "compile failed: src/$f" >&2; exit 1; }; done
"$COSMOCC/bin/cosmoc++" -o o/skinner o/main.o o/dts.o o/glb.o o/plat_win.o
sh scripts/pe-stack.sh o/skinner
cp -f o/skinner o/skinner.exe
echo "built $(pwd)/o/skinner.exe"
