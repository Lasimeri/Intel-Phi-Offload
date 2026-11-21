#!/usr/bin/env bash
# builds libinterp.so (host, clang) and the gate classes, runs the gate, logs to logs/gate/<ts>-interp-<what>.txt
set -euo pipefail
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R"
what=${1:-gate}
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o out/harness/interp/libinterp.so out/harness/interp/glue.c src/card/dp/interp.c
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all -Werror -cp "$cp" -d out/harness/interp/classes out/harness/interp/InterpGate.java
abs=$(echo "$cp" | tr ':' '\n' | sed "s|^out|$R/out|" | paste -sd:)
log="logs/gate/$(date +%Y%m%d-%H%M%S)-interp-$what.txt"
set +e
( cd out/harness/interp/run && flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$R/out/harness/interp/classes:$abs" InterpGate "$R/out/harness/interp/libinterp.so" ) > "$log" 2>&1
rc=$?
echo "$log (exit $rc)"
grep -v '^WARNING' "$log" | cut -c1-420
