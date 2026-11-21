#!/bin/bash
# build-card.sh KERNEL (arith|noise|interp|aquifer|blocks): compiles the kernel sources for the card with the vector compiler into objects
# (out/harness/replay/KERNEL/obj/*.o, plus the assembly *.s beside them, whose x87 count must be 0), builds the gather object, and PRINTS
# (does not run) the link line of the replay program for the card. Runs nothing on the card, never calls knc-cc.
# The vector compiler line of an object is INDEX section 1.8 with -c -o in place of -S -o; the .text alignment is set to 1 afterwards, as
# src/card/build-worker.sh does (the linker would otherwise pad between objects with a multi-byte NOP the card does not execute).
# noise needs mc_perlin_fill: src/card/mcperlin.c, built the way build-worker.sh builds it (-DMC_BUILTINS).
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
k="${1:?usage: build-card.sh arith|noise|interp|aquifer|blocks}"
H=out/harness/replay/$k
O=$H/obj
VCC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
SYS="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot"
case "$k" in
  arith)   srcs=(src/card/dp/arith.c) ;;
  noise)   srcs=(src/card/dp/noise.c src/card/mcperlin.c) ;;
  interp)  srcs=(src/card/dp/interp.c) ;;
  aquifer) srcs=(src/card/dp/aquifer.c) ;;
  blocks)  srcs=(src/card/dp/blocks.c "$H/replay_blocks_glue.c") ;;
  *) echo "unknown kernel $k" >&2; exit 2 ;;
esac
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
echo "bash -c '. \"/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh\" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o $H/replay_${k}_card $H/replay_$k.c ${objs[*]} $O/mcgather.o'"
