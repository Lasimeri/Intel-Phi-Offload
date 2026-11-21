#!/usr/bin/env bash
# the same gate with the kernel library built under AddressSanitizer + UndefinedBehaviorSanitizer and exact-size registers
# (no slack after a padded register), so any read or write outside [0, npad) of a register aborts the run
set -euo pipefail
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R"
clang -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -DEXACT -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o out/harness/interp/libinterp-asan.so out/harness/interp/glue.c src/card/dp/interp.c
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all -Werror -cp "$cp" -d out/harness/interp/classes out/harness/interp/InterpGate.java
abs=$(echo "$cp" | tr ':' '\n' | sed "s|^out|$R/out|" | paste -sd:)
asan=$(clang -print-file-name=libclang_rt.asan-x86_64.so)
log="logs/gate/$(date +%Y%m%d-%H%M%S)-interp-asan.txt"
set +e
( cd out/harness/interp/run && LD_PRELOAD="$asan" ASAN_OPTIONS=detect_leaks=0:verify_asan_link_order=0:abort_on_error=0 flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$R/out/harness/interp/classes:$abs" InterpGate "$R/out/harness/interp/libinterp-asan.so" ) > "$log" 2>&1
rc=$?
echo "$log (exit $rc)"
grep -v '^WARNING' "$log" | cut -c1-300 | tail -30
