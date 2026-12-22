#!/bin/sh
# usage: tools/gamecode_ab.sh BUILD [OUT]  -- for an A/B of builds of the game code in one run (translator
# passes, compiler flags): links BUILD's game code objects (a CMake build folder whose GEN_DIR holds the other
# translation, e.g. build/rt_b with build/gen_b) into a bundle, OUT (default BUILD/gamecode_b.bundle), against
# build/rt/wwhd (WWHD_AB_EXE= another), which then runs both (two bundles, B and C: OUT1:OUT2):
#   WWHD_GAMECODE_AB=OUT build/rt/wwhd ...   or   open --env WWHD_GAMECODE_AB=OUT "/Applications/Breath of the Wild.app"
# Indirect branches then enter the executable's game code (A) or a bundle's, taking turns every 10 s of
# gameplay and from one loading screen to the next ([perf] and [load] lines name the copy;
# runtime/src/core.cpp, perf_log.cpp; tools/bench/gamecode_ab.py compares them). imports.c stays out: the
# bundle's imports bind to the executable's HLE functions. The bundle must come from the same game and the
# same function list as the executable (core.cpp refuses another).
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:?usage: tools/gamecode_ab.sh BUILD [OUT]}"
OUT="${2:-$BUILD/gamecode_b.bundle}"
EXE="${WWHD_AB_EXE:-$ROOT/build/rt/wwhd}"
OBJ="$BUILD/CMakeFiles/gamecode.dir"
[ -d "$OBJ" ] || { echo "no game code objects in $BUILD" >&2; exit 1; }
LIST="$(mktemp)"
find "$OBJ" -name '*.c.o' ! -name 'imports.c.o' | sort > "$LIST"
clang -bundle -o "$OUT" -Wl,-bundle_loader,"$EXE" -Wl,-filelist,"$LIST"
rm -f "$LIST"
echo "$OUT ($(wc -c < "$OUT" | tr -d ' ') bytes): WWHD_GAMECODE_AB=$OUT"
