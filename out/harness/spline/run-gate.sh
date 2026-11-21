#!/usr/bin/env bash
# run-gate.sh: the whole spline gate, one stage after the other, each stage logged under logs/gate/.
#   1. divtest   the kernel's division against the machine's (2 * 10^9 operand pairs)
#   2. java      SplineFlattener + SplineGate against the game: writes out/harness/spline/cases.bin
#   3. splinegate  the host build of dp_spline_eval over every case, bits compared with the game
#   4. card      spline.c compiled to card assembly: x87 count, calls, vector instructions
# Usage: out/harness/spline/run-gate.sh [synthetic multiplier, default 4]
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
mult=${1:-4}
ts() { date +%Y%m%d-%H%M%S; }
CF=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mfma -Isrc/card/dp -Isrc/card)
H=out/harness/spline
mkdir -p "$H/classes" "$H/run"

clang "${CF[@]}" -o "$H/divtest" "$H/divtest.c" -lm
{ echo "# \$ clang ${CF[*]} -o $H/divtest $H/divtest.c -lm   (0 diagnostics)"; echo "\$ $H/divtest 125000000"; "$H/divtest" 125000000; echo "exit $?"
  echo "\$ $H/divtest 1000 control (one result perturbed by 1 ulp, must be reported)"; "$H/divtest" 1000 c || true; } > "logs/gate/$(ts)-spline-divtest.txt" 2>&1

cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all -Werror -cp "$cp" -d "$H/classes" mod/src/main/java/io/github/lasimeri/phioffload/dp/spline/SplineFlattener.java "$H/SplineGate.java"
{ echo "\$ javac -Xlint:all -Werror ... SplineFlattener.java SplineGate.java   (0 diagnostics)"; echo "\$ java -Xmx1g SplineGate $H/cases.bin $mult"
  ( cd "$H/run" && flock "$R/out/harness/run.lock" java -Xmx1g -cp "$cp:$R/$H/classes" SplineGate "$R/$H/cases.bin" "$mult" 2>&1 | grep -v '^WARNING' ); } > "logs/gate/$(ts)-spline-gate-java.txt"

clang "${CF[@]}" -o "$H/splinegate" "$H/splinegate.c"
{ echo "\$ clang ${CF[*]} -o $H/splinegate $H/splinegate.c   (0 diagnostics)"; echo "\$ $H/splinegate $H/cases.bin v"
  "$H/splinegate" "$H/cases.bin" v | grep -av '^nan-only'; } > "logs/gate/$(ts)-spline-gate-host.txt" 2>&1 || true

CC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
"$CC" --target=x86_64-unknown-linux-musl -march=knc --sysroot="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot" -O2 -std=gnu11 -Wall -Wextra -Werror \
    -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -ffreestanding -fno-stack-protector -fno-builtin -DKNCV_CARD -Isrc/card/dp -Isrc/card -S -o "$H/spline-card.s" src/card/dp/spline.c
A="$H/spline-card.s"
{ echo "# spline.c for the card (assembly only, never run): $A, $(wc -l < "$A") lines"
  echo "x87 instructions: $(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale)' "$A" || true)"
  echo "scalar SSE float instructions: $(grep -c -P '^\t(movss|addss|subss|mulss|divss|sqrtss|ucomiss|comiss|cvt\S+)' "$A" || true)"
  echo "calls:"; grep -o -P '^\tcall\S*\s+\S+' "$A" | sort | uniq -c
  echo "vector instructions (v-prefixed mnemonics, count):"; grep -o -P '^\tv\S+' "$A" | tr -d '\t' | sort | uniq -c | sort -rn
  echo "mask moves (kmov): $(grep -c -P '^\tkmov' "$A" || true)"; } > "logs/gate/$(ts)-spline-card-asm.txt"
echo "logs written:"; ls -t logs/gate/*-spline-* | head -4
