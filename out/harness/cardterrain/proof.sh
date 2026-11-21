#!/bin/bash
# proof.sh: the host proof of replay_terrain (clang, zero diagnostics, the worker's own dpworker.c and the kernels) on terrain-cases.bin with two
# output fills (0xa5 and 0x00), and the float-free proof (replay_terrain.c alone compiled for the card by the vector compiler, assembly only,
# x87 count). Logs under logs/gate/. Runs nothing on the card.
set -uo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
H=out/harness/cardterrain
ts() { date +%Y%m%d-%H%M%S; }
SRC=(src/card/dpworker.c src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c src/card/dp/spline.c
     src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c)
CF=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -Isrc/card/dp -Isrc/card -Isrc/host)
L="logs/gate/$(ts)-cardterrain-replay-host.txt"
{
  echo "# replay_terrain on the host, $(date '+%F %T')"
  echo "# \$ clang ${CF[*]} -o $H/replay_terrain $H/replay_terrain.c ${SRC[*]} -lm"
  clang "${CF[@]}" -o "$H/replay_terrain" "$H/replay_terrain.c" "${SRC[@]}" -lm; echo "# clang exit $? (0 = zero diagnostics)"
  echo "# cases: $(stat -c '%s bytes' "$H/terrain-cases.bin"), sha256 $(sha256sum "$H/terrain-cases.bin" | cut -d' ' -f1)"
  for fill in 0xa5 0x00; do
    echo "# \$ $H/replay_terrain $H/terrain-cases.bin $fill"
    "$H/replay_terrain" "$H/terrain-cases.bin" $fill; echo "# exit status $?"
  done
} > "$L" 2>&1
echo "host log: $L"; grep -a 'TOTAL\|control\|PASS\|FAIL\|clang exit' "$L"
VCC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
SYS="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot"
A="$H/replay_terrain-main-card.s"
L2="logs/gate/$(ts)-cardterrain-replay-main-float-free.txt"
{
  echo "# the main of replay_terrain.c for the card, assembly only (never run), $(date '+%F %T')"
  echo "# \$ clang --target=x86_64-unknown-linux-musl -march=knc --sysroot=... -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -fno-stack-protector -Isrc/card/dp -Isrc/card -S -o $A $H/replay_terrain.c"
  "$VCC" --target=x86_64-unknown-linux-musl -march=knc --sysroot="$SYS" -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 \
      -fPIE -fno-stack-protector -Isrc/card/dp -Isrc/card -S -o "$A" "$H/replay_terrain.c"; echo "# compiler exit $? (0 = zero diagnostics)"
  echo "assembly lines: $(wc -l < "$A")"
  echo "x87 instructions (grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)'): $(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)' "$A")"
  echo "scalar SSE float instructions (movss addss subss mulss divss sqrtss ucomiss comiss cvt* movsd addsd mulsd): $(grep -c -P '^\t(movss|addss|subss|mulss|divss|sqrtss|ucomiss|comiss|cvt\S+|movsd|addsd|subsd|mulsd|divsd)' "$A")"
  echo "vector instructions (v-prefixed): $(grep -c -P '^\tv' "$A")"
  echo "calls:"; grep -o -P '^\tcall\S*\s+\S+' "$A" | sort | uniq -c
} > "$L2" 2>&1
echo "main log: $L2"; grep -a 'x87\|scalar SSE\|vector instr\|exit' "$L2"
