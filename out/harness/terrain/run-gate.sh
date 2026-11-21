#!/bin/bash
# usage: run-gate.sh <min chunks per preset> <ABSOLUTE log path> [seed]
# Builds the host shared object (clang, zero diagnostics), compiles the gate and the mod classes it uses (javac, -Xlint:all -Werror),
# runs TerrainGate under the machine lock (one JVM, -Xmx1g, from out/harness/terrain/run/).
set -u
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R" || exit 1
LIB="${TERRAIN_LIB:-out/harness/terrain/libterrain.so}"   # TERRAIN_CFLAGS="-O3 -march=native" TERRAIN_LIB=out/harness/terrain/libterrain-native.so builds and gates the other variant
clang -std=gnu11 ${TERRAIN_CFLAGS:--O2} -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o "$LIB" \
    src/card/dp/terrain.c src/card/dp/aquifer.c src/card/dp/aquifer_host.c src/card/dp/blocks.c || exit 2
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all,-restricted -Werror -cp "$cp" -d out/harness/terrain/classes \
    mod/src/main/java/io/github/lasimeri/phioffload/dp/aquifer/*.java mod/src/main/java/io/github/lasimeri/phioffload/dp/blocks/*.java \
    mod/src/main/java/io/github/lasimeri/phioffload/dp/terrain/*.java out/harness/terrain/Tags.java out/harness/terrain/TerrainGate.java out/harness/terrain/TerrainBench.java || exit 3
cd out/harness/terrain/run || exit 4
{
  echo "command: run-gate.sh $1 ; java -Xmx1g TerrainGate $LIB $1 ${3:-20261115}"
  date '+date: %Y-%m-%d %H:%M:%S'
  flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED --enable-final-field-mutation=ALL-UNNAMED \
      -cp "$R/out/harness/terrain/classes:$cp" TerrainGate "$R/$LIB" "$1" "${3:-20261115}" 2>&1 | grep -v '^WARNING'
  echo "exit status of the pipeline: ${PIPESTATUS[0]}"
} > "$2" 2>&1
tail -n 40 "$2"
