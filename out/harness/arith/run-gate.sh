#!/bin/bash
# the arith host gate: the game's samplers against libarith.so; usage: run-gate.sh <scale> <log>
set -u
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R" || exit 2
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes:$R/out/harness/arith/classes"
{
  echo "# arith gate (ArithGate.java): the game's DensitySampler classes, children stubbed, against src/card/dp/arith.c (host build, libarith.so)"
  echo "# libarith.so: clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mfma -mavx2 -fPIC -shared src/card/dp/arith.c -lm"
  echo "# command: flock out/harness/run.lock java -Xmx1g --enable-native-access=ALL-UNNAMED -cp <game jar + libs + boot + arith classes> ArithGate libarith.so $1"
  date '+# %Y-%m-%d %H:%M:%S'
  ( cd out/harness/arith/run && flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$cp" ArithGate "$R/out/harness/arith/libarith.so" "$1" 2>&1 | grep -v '^WARNING' )
  echo "# exit status ${PIPESTATUS[0]}"
  date '+# end %Y-%m-%d %H:%M:%S'
} > "$2" 2>&1
