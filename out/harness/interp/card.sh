#!/usr/bin/env bash
# compiles src/card/dp/interp.c for the card to assembly and prints the proof numbers (INDEX 1.8)
set -euo pipefail
cd "/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
"$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang" --target=x86_64-unknown-linux-musl -march=knc \
    --sysroot="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot" -O2 -std=gnu11 -Wall -Wextra -Werror \
    -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -ffreestanding -fno-stack-protector -fno-builtin \
    -DKNCV_CARD -Isrc/card/dp -Isrc/card -S -o out/harness/interp/interp-card.s src/card/dp/interp.c
s=out/harness/interp/interp-card.s
echo "x87 instructions: $(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale)' $s || true)"
echo "calls:"; grep -o -P '^\tcall\S*\s+\S+' $s | sort | uniq -c || true
echo "lines: $(wc -l < $s)"
echo "vector instructions by mnemonic:"
grep -o -P '^\t(v[a-z0-9]+)' $s | tr -d '\t' | sort | uniq -c | sort -rn
