#!/bin/bash
# usage: run-gate.sh <chunks per preset> <log>   (from anywhere; one JVM at a time through the machine lock)
set -u
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R" || exit 1
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o out/harness/aquifer/libaquifer.so src/card/dp/aquifer.c src/card/dp/aquifer_host.c || exit 2
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all,-restricted -Werror -cp "$cp" -d out/harness/aquifer/classes mod/src/main/java/io/github/lasimeri/phioffload/dp/aquifer/*.java out/harness/aquifer/Gate.java || exit 3
cd out/harness/aquifer/run || exit 4
{
  echo "command: run-gate.sh $1 ; java -Xmx1g Gate libaquifer.so $1 ${3:-20261115}"
  date '+date: %Y-%m-%d %H:%M:%S'
  flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$R/out/harness/aquifer/classes:$cp" Gate "$R/out/harness/aquifer/libaquifer.so" "$1" "${3:-20261115}" 2>&1 | grep -v '^WARNING'
  echo "exit status of the pipeline: ${PIPESTATUS[0]}"
} > "$2" 2>&1
tail -n 40 "$2"
