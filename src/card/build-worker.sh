#!/usr/bin/env bash
# build-worker.sh: the card worker with the mod's request kind (K_MC_PERLIN). The wrapper's own
# sources (the project's copy, wrapper/card/vpu) are assembled and linked exactly as its build.sh
# does, plus three objects of this project: the kernel (mcperlin.c), the slice runner and request
# check (mcworker.c) and the gather (mcgather.S), compiled by the Intel-Phi-LLVM vector clang.
#   MC_GENERIC=1 builds the kernel with the plain vector operators instead of the KNC builtins.
#   VCC=/path/to/clang picks the vector compiler (default: the installed one).
# A gate inside: the kernel's and the runner's assembly must hold no x87 instruction.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
vpu="$root/wrapper/card/vpu"
out="$root/out/card/mc"
obj="$out/obj-worker"
if [ -z "${VCC:-}" ]; then
    if [ -x "$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang" ]; then
        VCC="$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang"
    else
        VCC=$(command -v phiclang || echo "$HOME/.local/bin/phiclang")
    fi
fi
SYS=${PHI_SYSROOT_7120A:-$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot}
flags=(--target=x86_64-unknown-linux-musl -march=knc --sysroot="$SYS" -O2 -std=gnu11 -Wall -Wextra -Werror
    -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE -ffreestanding -fno-stack-protector -fno-builtin -I"$here")
[ -n "${KV32_STRICT_FP32:-}" ] && flags+=(-DKV32_STRICT_FP32)
mode=(-DMC_BUILTINS)
[ -n "${MC_GENERIC:-}" ] && mode=()
mkdir -p "$obj"
for s in worker sched fexec resident text exec matmul rows kernels cdma; do
    as --64 -I "$vpu" -o "$obj/$s.o" "$vpu/$s.S" 2>/dev/null
done
sed 's#[[:space:]]*//.*$##' "$vpu/../examples/avx512_poly.S" > "$obj/avx512_poly.S"
as --64 -o "$obj/avx512_poly.o" "$obj/avx512_poly.S"
x87=0
for c in mcperlin mcworker; do
    "$VCC" "${flags[@]}" "${mode[@]}" -S -o "$obj/$c.s" "$here/$c.c"
    n=$(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)' "$obj/$c.s" || true)
    echo "$c: $n x87 instructions, $(grep -c -P '^\tv(mulps|addps|subps)' "$obj/$c.s" || true) vector float arithmetic"
    x87=$((x87 + n))
    "$VCC" "${flags[@]}" "${mode[@]}" -c -o "$obj/$c.o" "$here/$c.c"
    # The compiler declares .text 16-byte aligned; the linker would pad the gap before it with a
    # multi-byte NOP, which the card does not execute. The code is position-relative: no alignment needed.
    objcopy --set-section-alignment .text=1 "$obj/$c.o"
done
# Request kind 49 (K_MC_DP, dpworker.h): the density program's interpreter, kernel table and kernels
# (src/card/dp, written on kncv.h) and the request's check and slice runner. Needs the worker source
# patched by patch-wrapper-kind49.sh. The same refusal of x87 code applies.
if grep -q 'K_MC_DP' "$vpu/worker.S"; then
    for c in dp/flatten dp/link dp/arith dp/interp dp/noise dp/spline dp/aquifer dp/blocks dp/terrain dp/surface dp/carve dp/dp_features worldstore dpworker pipeline sim_entity sim_mob sim_path sim_fluid sim_econ sim_f16stream gameplay gfx_world gfx_atmo gfx_unified gfx_flow gfx_mvex; do
        b=$(basename "$c")
        "$VCC" "${flags[@]}" -DKNCV_CARD -I"$here/dp" -S -o "$obj/$b.s" "$here/$c.c"
        n=$(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)' "$obj/$b.s" || true)
        echo "$b: $n x87 instructions, $(grep -c -P '^\tv' "$obj/$b.s" || true) vector instructions"
        x87=$((x87 + n))
        "$VCC" "${flags[@]}" -DKNCV_CARD -I"$here/dp" -c -o "$obj/$b.o" "$here/$c.c"
        objcopy --set-section-alignment .text=1 "$obj/$b.o"
    done
    if [ -x "$root/out/tools/mvex_audit" ]; then
        "$root/out/tools/mvex_audit" "$obj"/*.s
    fi
fi
"$VCC" --target=x86_64-unknown-linux-musl -march=knc -fPIE -c -o "$obj/mcgather.o" "$here/mcgather.S"
objcopy --set-section-alignment .text=1 "$obj/mcgather.o"
if [ -f "$here/mvex_fp16.S" ]; then
    "$VCC" --target=x86_64-unknown-linux-musl -march=knc -fPIE -c -o "$obj/mvex_fp16.o" "$here/mvex_fp16.S"
    objcopy --set-section-alignment .text=1 "$obj/mvex_fp16.o"
fi
[ "$x87" -eq 0 ] || { echo "build-worker.sh: x87 instructions in the mod's objects: refused" >&2; exit 1; }
ld -static -nostdlib -e _start -z noexecstack -o "$out/phi-vpu-worker-mc" "$obj"/*.o
if command -v phi-isa-audit >/dev/null 2>&1; then
    phi-isa-audit "$out/phi-vpu-worker-mc"
fi
ls -l "$out/phi-vpu-worker-mc" | awk '{print $5, $9}'
md5sum "$out/phi-vpu-worker-mc" | cut -c1-32
