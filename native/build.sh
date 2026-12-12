#!/bin/sh
# Build DTS Skinner native as one Cosmopolitan executable: o/skinner.exe
#   sh build.sh                      # downloads cosmocc 3.9.2 into .cosmocc/ on first use (needs curl, unzip, sha256sum)
#   COSMOCC=/path/to/cosmocc sh build.sh   # or use an existing toolchain, e.g. the fork's .cosmocc/3.9.2
#   COSMO_SRC=/path/to/cosmopolitan          # the Cosmopolitan source tree (default: two levels above COSMOCC)
# Image reading and writing, OGG sound decoding and Linux's font files use Cosmopolitan's own stb (third_party/stb:
# stb_image, stb_image_write, stb_vorbis, stb_truetype with the stb_rect_pack it calls; plus dsp/core/dct.c for its
# JPEG writer),
# compiled from COSMO_SRC; cosmocc does not ship it. Its other needs (zlib, xmalloc, logging) are in cosmocc's libcosmo.
# Run from a POSIX shell (Git Bash on Windows). (cosmocc's own make cannot spawn mkdir/cp here, so no Makefile.)
set -e
[ -z "$COSMOCC" ] || COSMOCC=$(cd "$COSMOCC" && pwd)
[ -z "$COSMO_SRC" ] || COSMO_SRC=$(cd "$COSMO_SRC" && pwd)
cd "$(dirname "$0")"
COSMOCC=${COSMOCC:-.cosmocc/3.9.2}
[ -x "$COSMOCC/bin/cosmocc" ] || sh scripts/download-cosmocc.sh "$COSMOCC" 3.9.2 f4ff13af65fcd309f3f1cfd04275996fb7f72a4897726628a8c9cf732e850193
COSMO_SRC=${COSMO_SRC:-$(cd "$COSMOCC/../.." && pwd)}
[ -f "$COSMO_SRC/third_party/stb/stb_image.c" ] || { echo "set COSMO_SRC to a Cosmopolitan source tree (no third_party/stb in $COSMO_SRC)" >&2; exit 1; }
# cosmocc's headers come first; the source tree only fills in what cosmocc lacks (stb's own headers, dsp/core).
FLAGS="-O2 -g -Wall -Wno-unused-function -idirafter$COSMO_SRC"
mkdir -p o
rm -f o/main.o o/dts.o o/glb.o o/plat.o o/plat_win.o o/plat_linux.o o/softgl.o o/stb_image.o o/stb_image_write.o o/stb_vorbis.o o/stb_truetype.o o/stb_rect_pack.o o/dct.o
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
for f in plat plat_win plat_linux softgl; do "$COSMOCC/bin/cosmocc" $FLAGS -std=gnu11 -c -o o/$f.o src/$f.c & pids="$pids $!"; done
for f in third_party/stb/stb_image third_party/stb/stb_image_write third_party/stb/stb_vorbis third_party/stb/stb_truetype \
         third_party/stb/stb_rect_pack dsp/core/dct; do  # as Cosmopolitan builds them: C23
  "$COSMOCC/bin/cosmocc" -O2 -g -std=gnu23 -D_COSMO_SOURCE -idirafter"$COSMO_SRC" -c -o o/${f##*/}.o "$COSMO_SRC/$f.c" & pids="$pids $!"
done
for p in $pids; do wait $p; done  # set -e stops on the first failed compile
# cosmocc 3.9.2 can exit 0 after a compile error and leave no object, so check for each one.
for f in main dts glb plat plat_win plat_linux softgl stb_image stb_image_write stb_vorbis stb_truetype stb_rect_pack dct; do [ -f o/$f.o ] || { echo "compile failed: $f" >&2; exit 1; }; done
"$COSMOCC/bin/cosmoc++" -o o/skinner o/main.o o/dts.o o/glb.o o/plat.o o/plat_win.o o/plat_linux.o o/softgl.o o/stb_image.o o/stb_image_write.o o/stb_vorbis.o o/stb_truetype.o o/stb_rect_pack.o o/dct.o
sh scripts/pe-stack.sh o/skinner
cp -f o/skinner o/skinner.exe
echo "built $(pwd)/o/skinner.exe"
