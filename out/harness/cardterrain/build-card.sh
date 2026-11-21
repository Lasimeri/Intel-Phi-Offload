#!/bin/bash
# build-card.sh: compiles the kernel objects of replay_terrain for the card with the vector compiler (out/harness/cardterrain/obj/*.o, assembly *.s beside
# them, whose x87 count must be 0), builds the gather and the perlin objects, and PRINTS (does not run) the link line of the replay program for the card.
# Runs nothing on the card, never calls knc-cc. Same method as out/harness/replay/build-card.sh (the .text alignment is set to 1 afterwards).
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
H=out/harness/cardterrain
O=$H/obj
VCC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
SYS="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot"
srcs=(src/card/dpworker.c src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c src/card/dp/spline.c
      src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/card/mcperlin.c)
mkdir -p "$O"
objs=()
x87=0
for s in "${srcs[@]}"; do
  b="$(basename "$s" .c)"
  extra=(-DKNCV_CARD)
  [ "$b" = mcperlin ] && extra=(-DMC_BUILTINS)
  flags=(--target=x86_64-unknown-linux-musl -march=knc --sysroot="$SYS" -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables
         -falign-loops=1 -fPIE -ffreestanding -fno-stack-protector -fno-builtin "${extra[@]}" -Isrc/card/dp -Isrc/card)
  "$VCC" "${flags[@]}" -S -o "$O/$b.s" "$s"
  "$VCC" "${flags[@]}" -c -o "$O/$b.o" "$s"
  objcopy --set-section-alignment .text=1 "$O/$b.o"
  n=$(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)' "$O/$b.s" || true)
  echo "$s: compiled, 0 diagnostics (-Werror), $n x87 instructions in $O/$b.s" >&2
  x87=$((x87 + n))
  objs+=("$O/$b.o")
done
[ "$x87" -eq 0 ] || { echo "build-card.sh: x87 instructions in the kernel objects: refused" >&2; exit 1; }
"$VCC" --target=x86_64-unknown-linux-musl -march=knc -fPIE -c -o "$O/mcgather.o" src/card/mcgather.S
echo "src/card/mcgather.S: compiled into $O/mcgather.o" >&2
echo "link line (NOT run; the coordinator runs it from the project root):"
echo "bash -c '. \"/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh\" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o $H/replay_terrain_card $H/replay_terrain.c ${objs[*]} $O/mcgather.o'"
