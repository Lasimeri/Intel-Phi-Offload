#!/bin/bash
# proof.sh KERNEL: the host proof and the float-free proof of one replay program, each logged under logs/gate/.
#   1. clang builds replay_KERNEL (the flags of the task: -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off) with the kernel sources
#      (and src/host/mcperlin_scalar.c for noise, the glue for blocks), runs it on cases.bin, logs the output.
#   2. replay_KERNEL.c alone is compiled to assembly for the card by the vector compiler (INDEX 1.8 flags without -ffreestanding and
#      -fno-builtin, without -DKNCV_CARD) and the x87, scalar SSE and vector instructions of the main are counted.
set -uo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
k="${1:?usage: proof.sh arith|noise|interp|aquifer|blocks}"
H=out/harness/replay/$k
ts() { date +%Y%m%d-%H%M%S; }
case "$k" in
  arith)   ksrc=(src/card/dp/arith.c); defs=(-DREPLAY_HOST) ;;
  noise)   ksrc=(src/card/dp/noise.c src/host/mcperlin_scalar.c); defs=() ;;
  interp)  ksrc=(src/card/dp/interp.c); defs=() ;;
  aquifer) ksrc=(src/card/dp/aquifer.c); defs=() ;;
  blocks)  ksrc=(src/card/dp/blocks.c "$H/replay_blocks_glue.c"); defs=() ;;
  *) echo "unknown kernel $k" >&2; exit 2 ;;
esac
CF=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off "${defs[@]}" -Isrc/card/dp -Isrc/card -Isrc/host)
L="logs/gate/$(ts)-replay-$k-host.txt"
{
  echo "# replay_$k on the host, $(date '+%Y-%m-%d %H:%M:%S')"
  echo "# \$ clang ${CF[*]} -o $H/replay_$k $H/replay_$k.c ${ksrc[*]} -lm"
  clang "${CF[@]}" -o "$H/replay_$k" "$H/replay_$k.c" "${ksrc[@]}" -lm; echo "# clang exit $? (0 = zero diagnostics)"
  echo "# cases file: $(stat -c '%s bytes' "$H/cases.bin"), sha256 $(sha256sum "$H/cases.bin" | cut -d' ' -f1)"
  echo "# \$ $H/replay_$k $H/cases.bin"
  "$H/replay_$k" "$H/cases.bin"; echo "# exit status $?"
} > "$L" 2>&1
echo "host log: $L"; tail -n 3 "$L"
VCC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
SYS="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot"
A="$H/replay_$k-main-card.s"
L2="logs/gate/$(ts)-replay-$k-main-float-free.txt"
{
  echo "# the main of replay_$k.c for the card, assembly only (never run), $(date '+%Y-%m-%d %H:%M:%S')"
  echo "# \$ clang --target=x86_64-unknown-linux-musl -march=knc --sysroot=... -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -fno-stack-protector -Isrc/card/dp -Isrc/card -S -o $A $H/replay_$k.c"
  "$VCC" --target=x86_64-unknown-linux-musl -march=knc --sysroot="$SYS" -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 \
      -fPIE -fno-stack-protector -Isrc/card/dp -Isrc/card -S -o "$A" "$H/replay_$k.c"; echo "# compiler exit $? (0 = zero diagnostics)"
  echo "assembly lines: $(wc -l < "$A")"
  echo "x87 instructions (grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)'): $(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)' "$A")"
  echo "scalar SSE float instructions (movss addss subss mulss divss sqrtss ucomiss comiss cvt* movsd addsd mulsd): $(grep -c -P '^\t(movss|addss|subss|mulss|divss|sqrtss|ucomiss|comiss|cvt\S+|movsd|addsd|subsd|mulsd|divsd)' "$A")"
  echo "vector instructions (v-prefixed): $(grep -c -P '^\tv' "$A")"
  echo "calls:"; grep -o -P '^\tcall\S*\s+\S+' "$A" | sort | uniq -c
} > "$L2" 2>&1
echo "main log: $L2"; grep -a 'x87\|scalar SSE\|vector instr\|exit' "$L2"
