#!/bin/bash
# dump.sh [SEED [CHUNKS_OVERWORLD [CHUNKS_OTHER]]]: builds the host shared object (clang, zero diagnostics), compiles DumpTerrain with the gate it reuses
# (javac -Xlint:all,-restricted -Werror) and runs it under the machine lock (one JVM, -Xmx1g, from out/harness/cardterrain/run/), writing
# out/harness/cardterrain/terrain-cases.bin. A log of the run goes to the path in $LOG when it is set.
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
H=out/harness/cardterrain
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o "$H/libterrain_dump.so" \
    src/card/dp/terrain.c src/card/dp/aquifer.c src/card/dp/aquifer_host.c src/card/dp/blocks.c
flock out/harness/run.lock javac -Xlint:all,-restricted -Werror -cp "$cp" -sourcepath mod/src/main/java -d "$H/classes" \
    out/harness/terrain/Tags.java out/harness/terrain/TerrainGate.java out/harness/terrain/TerrainBench.java "$H/DumpTerrain.java"
cd "$H/run"
flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED --enable-final-field-mutation=ALL-UNNAMED \
  -cp "$R/$H/classes:$cp" DumpTerrain "$R/$H/libterrain_dump.so" "$R/$H/terrain-cases.bin" "$@" 2>&1 | grep -v '^WARNING'
ls -l "$R/$H/terrain-cases.bin"
