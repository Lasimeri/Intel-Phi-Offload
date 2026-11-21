#!/bin/bash
# card proof: every source of the shared object compiled for the card to assembly (never run); x87 count and calls per file.
# log: logs/gate/<stamp>-link-card-asm.txt
set -u
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R" || exit 2
CC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
SYSROOT="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot"
CF=(--target=x86_64-unknown-linux-musl -march=knc --sysroot="$SYSROOT" -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -ffreestanding
    -fno-stack-protector -fno-builtin -DKNCV_CARD -Isrc/card/dp -Isrc/card)
LOG="$R/logs/gate/$(date +%Y%m%d-%H%M%S)-link-card-asm.txt"
mkdir -p out/harness/link/asm
{
  echo "date $(date '+%Y-%m-%d %H:%M:%S')  command per file: $CC ${CF[*]} -S -o out/harness/link/asm/<file>-card.s <source>"
  tx=0
  for src in src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c src/card/dp/spline.c src/card/mcperlin.c; do
    b=$(basename "$src" .c)
    if "$CC" "${CF[@]}" -S -o "out/harness/link/asm/$b-card.s" "$src" 2>"out/harness/link/asm/$b.diag"; then rc=0; else rc=$?; fi
    diag=$(wc -l < "out/harness/link/asm/$b.diag")
    x87=$(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale)' "out/harness/link/asm/$b-card.s")
    echo "== $src: compiler exit $rc, diagnostic lines $diag, assembly lines $(wc -l < "out/harness/link/asm/$b-card.s"), x87 instructions $x87"
    echo "   calls:"
    grep -o -P '^\tcall\S*\s+\S+' "out/harness/link/asm/$b-card.s" | sort | uniq -c | sed 's/^/     /'
    echo "   vector instructions: $(grep -c -P '^\tv' "out/harness/link/asm/$b-card.s")"
    tx=$((tx + x87))
  done
  echo "TOTAL x87 instructions: $tx"
} > "$LOG" 2>&1
echo "$LOG"; cat "$LOG"
