#!/bin/bash
# usage: bench.sh <ABSOLUTE log path> [chunks] [rounds] [seed]   (run-gate.sh builds the classes first)
set -u
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R/out/harness/terrain/run" || exit 4
cp="$(paste -sd: "$R/out/harness/classpath.txt"):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
{
  echo "command: bench.sh ; java -Xmx1g TerrainBench ${TERRAIN_LIB:-libterrain.so} ${2:-200} ${3:-5} ${4:-20261115}"
  date '+date: %Y-%m-%d %H:%M:%S'
  flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED --enable-final-field-mutation=ALL-UNNAMED \
      -cp "$R/out/harness/terrain/classes:$cp" TerrainBench "$R/${TERRAIN_LIB:-out/harness/terrain/libterrain.so}" "${2:-200}" "${3:-5}" "${4:-20261115}" 2>&1 | grep -v '^WARNING'
  echo "exit status of the pipeline: ${PIPESTATUS[0]}"
} > "$1" 2>&1
tail -n 25 "$1"
