#!/bin/bash
# dump.sh KERNEL [args of the Dump class after the output path]: compiles Dump<Kernel>.java with the gate it reuses and runs it (one JVM at a
# time through the machine lock, -Xmx1g, from out/harness/replay/run/), writing out/harness/replay/KERNEL/cases.bin.
#   arith   [lane multiplier, default 1]
#   noise   [samplers a class a preset, default 3] [points, default 512]
#   interp  [volumes a cell pair, default 12]
#   aquifer [chunks examined a preset, default 40] [chunks kept a preset, default 4] [seed]
#   blocks  [random cases, default 44] [real chunks a dimension, default 5]
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
k="${1:?usage: dump.sh arith|noise|interp|aquifer|blocks [args]}"
shift
H=out/harness/replay
M=mod/src/main/java/io/github/lasimeri/phioffload/dp
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
mkdir -p "$H/$k/classes" "$H/run"
out="$R/$H/$k/cases.bin"
case "$k" in
  arith)   src=(out/harness/arith/ArithGate.java); cls=DumpArith; extra=("$@") ;;
  noise)   src=(out/harness/noise/NoiseGate.java $M/noise/NoiseBlock.java); cls=DumpNoise; extra=("$@") ;;
  interp)  src=(out/harness/interp/InterpGate.java)
           clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o "$H/interp/libinterp_plan.so" src/card/dp/interp.c out/harness/interp/glue.c
           cls=DumpInterp; extra=("$R/$H/interp/libinterp_plan.so" "$@") ;;
  aquifer) src=(out/harness/aquifer/Gate.java $M/aquifer/AquiferLayout.java $M/aquifer/AquiferTables.java)
           clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o "$H/aquifer/libaquifer_prep.so" src/card/dp/aquifer.c src/card/dp/aquifer_host.c
           cls=DumpAquifer; extra=("$R/$H/aquifer/libaquifer_prep.so" "$@") ;;
  blocks)  src=(out/harness/blocks/GateBlocks.java out/harness/terrain/Tags.java $M/blocks/BulkSections.java)
           clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o "$H/blocks/libblocks_dump.so" src/card/dp/blocks.c
           cls=DumpBlocks; extra=("$R/$H/blocks/libblocks_dump.so" "$@") ;;
  *) echo "unknown kernel $k" >&2; exit 2 ;;
esac
Cap=$(echo "${k:0:1}" | tr a-z A-Z)${k:1}
flock out/harness/run.lock javac -Xlint:all,-restricted -Werror -cp "$cp" -d "$H/$k/classes" "$H/ReplayFile.java" "$H/$k/Dump$Cap.java" "${src[@]}"
cd "$H/run"
flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED --enable-final-field-mutation=ALL-UNNAMED \
  -cp "$cp:$R/$H/$k/classes" "$cls" "$out" "${extra[@]}" 2>&1 | grep -v '^WARNING'
ls -l "$out"
