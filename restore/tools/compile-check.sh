#!/usr/bin/env bash
# compile-check.sh: compiles every restored C source of the host side with the flags its own script or
# the recorded command used (outputs into restore/build/cc, never into the tree), and counts the
# compiler's diagnostic lines. Card-only sources (KNC builtins, the vector compiler absent) are listed.
set -u
HERE="$(cd "$(dirname "$0")/.." && pwd)"; R="$(cd "$HERE/.." && pwd)"; cd "$R"; O=restore/build/cc; mkdir -p "$O"   # relative: the root holds spaces
DP="src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c src/card/dp/spline.c"
CF="-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off"
pass=0; fail=0
run() { local name=$1; shift; local out; out=$("$@" 2>&1); local rc=$?; local n; n=$(printf '%s' "$out" | grep -c -P 'warning|error' || true)
  if [ $rc -eq 0 ] && [ "$n" -eq 0 ]; then pass=$((pass+1)); printf 'OK    %-34s rc 0, diagnostics 0\n' "$name"
  else fail=$((fail+1)); printf 'FAIL  %-34s rc %s, diagnostic lines %s\n' "$name" "$rc" "$n"; printf '%s\n' "$out" | head -5; fi; }
run libdp.so            clang $CF -mavx2 -mfma -fPIC -shared -Isrc/card/dp -Isrc/card -Isrc/host -o $O/libdp.so src/host/dp_api.c src/card/dpworker.c $DP src/card/dp/terrain.c src/card/dp/aquifer.c src/card/dp/blocks.c src/host/mcperlin_scalar.c -lm
run mcsoft              clang $CF -mavx2 -mfma -Isrc/card/dp -Isrc/card -Isrc/host -I wrapper/card/vpu -o $O/mcsoft src/host/mcsoft.c src/card/mcworker.c src/card/dpworker.c $DP src/card/dp/terrain.c src/card/dp/aquifer.c src/card/dp/blocks.c src/host/mcperlin_scalar.c -lm
# dpjobs: the recorded line (12:59Z) predates the terrain job in dpworker.c (13:08Z); since then it links only with the
# terrain sources, as dpsplit's recorded line has them
run dpjobs              clang $CF -mavx2 -mfma -Iwrapper/card/vpu -Isrc/card -Isrc/card/dp -Isrc/host -o $O/dpjobs src/host/dpjobs.c src/host/pvc.c src/card/dpworker.c $DP src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c -lm
run dpsplit             clang $CF -mavx2 -mfma -Iwrapper/card/vpu -Isrc/card -Isrc/card/dp -Isrc/host -o $O/dpsplit src/host/dpsplit.c src/host/pvc.c src/card/dpworker.c $DP src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c -lm
run terrjobs            clang $CF -pthread -Isrc/card/dp -Isrc/card -Isrc/host -Iwrapper/card/vpu -o $O/terrjobs src/host/terrjobs.c src/host/pvc.c src/card/dpworker.c $DP src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c -lm
run surface_replay      clang $CF -Isrc/card/dp -Isrc/card -o $O/surface_replay src/card/dp/surface_replay.c src/card/dp/surface.c -lm
run aquifer_host        clang $CF -fPIC -shared -Isrc/card/dp -Isrc/card -o $O/libaquifer_prep.so src/card/dp/aquifer.c src/card/dp/aquifer_host.c
run genlayout-aquifer  clang -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc/card/dp -Isrc/card -o $O/genlayout out/harness/aquifer/genlayout.c
run arith_checks        clang $CF -Isrc/card/dp -Isrc/card -o $O/arith_checks out/harness/arith/arith_checks.c src/card/dp/arith.c -lm
run arith_proof         clang $CF -Isrc/card/dp -Isrc/card -o $O/arith_proof out/harness/arith/arith_proof.c src/card/dp/arith.c -lm
run asan_test           clang -std=gnu11 -O1 -g -Wall -Wextra -Werror -ffp-contract=off -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/card/dp -Isrc/card -o $O/asan_test out/harness/blocks/asan_test.c src/card/dp/blocks.c
run replay_terrain      clang $CF -Isrc/card/dp -Isrc/card -Isrc/host -o $O/replay_terrain out/harness/cardterrain/replay_terrain.c src/card/dpworker.c $DP src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c -lm
run replay_density      clang $CF -mavx2 -mfma -Isrc/card/dp -Isrc/card -Isrc/host -o $O/replay_density out/harness/dpcard/replay_density.c $DP src/host/mcperlin_scalar.c -lm
run ftest               clang $CF -Isrc/card/dp -Isrc/card -o $O/ftest out/harness/flatten/ftest.c src/card/dp/flatten.c
run libinterp           clang $CF -fPIC -shared -Isrc/card/dp -Isrc/card -o $O/libinterp.so out/harness/interp/glue.c src/card/dp/interp.c
run sqrtbench           clang $CF -Isrc/card/dp -Isrc/card -o $O/sqrtbench out/harness/interp/sqrtbench.c src/card/dp/interp.c -lm
run sqrtgate            clang $CF -pthread -Isrc/card/dp -Isrc/card -o $O/sqrtgate out/harness/interp/sqrtgate.c src/card/dp/interp.c -lm
run libdplink           clang $CF -mavx2 -mfma -fPIC -shared -Isrc/card/dp -Isrc/card -Isrc/host -o $O/libdplink.so $DP src/host/mcperlin_scalar.c out/harness/link/glue.c
run libnoisegate        clang $CF -mfma -fPIC -shared -Isrc/card/dp -Isrc/card -Isrc/host -o $O/libnoisegate.so src/card/dp/noise.c src/host/mcperlin_scalar.c out/harness/noise/gateshim.c
for k in arith noise interp aquifer blocks; do
  case $k in arith) ks="src/card/dp/arith.c"; d=-DREPLAY_HOST ;; noise) ks="src/card/dp/noise.c src/host/mcperlin_scalar.c"; d= ;; interp) ks=src/card/dp/interp.c; d= ;;
    aquifer) ks=src/card/dp/aquifer.c; d= ;; blocks) ks="src/card/dp/blocks.c out/harness/replay/blocks/replay_blocks_glue.c"; d= ;; esac
  run replay_$k clang $CF $d -Isrc/card/dp -Isrc/card -Isrc/host -o $O/replay_$k out/harness/replay/$k/replay_$k.c $ks -lm
done
run divtest             clang $CF -mfma -Isrc/card/dp -Isrc/card -o $O/divtest out/harness/spline/divtest.c -lm
run splinegate          clang $CF -mfma -Isrc/card/dp -Isrc/card -o $O/splinegate out/harness/spline/splinegate.c
run stats-tcc            tcc -Wall -Werror -Isrc/card/dp -o $O/stats out/harness/surface/stats.c
run worldsize-tcc        tcc -Wall -Werror -o $O/worldsize out/tools/worldsize.c -lz
run kncprobe-tcc         tcc -Wall -Werror -o $O/kncprobe src/card/dp/probe/kncprobe.c
run kncprobe-gcc         gcc -O2 -Wall -Wextra -Werror -o $O/kncprobe-gcc src/card/dp/probe/kncprobe.c
run vops_make           gcc -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -mfma -o $O/vops_make src/card/dp/probe/vops_make.c -lm
run kncv-header       clang $CF -fsyntax-only -Isrc/card/dp -Isrc/card -x c src/card/dp/kncv.h
run shfilter-restore     tcc -Wall -Werror -o $O/shfilter restore/tools/shfilter.c
run strrepl-restore      tcc -Wall -Werror -o $O/strrepl restore/tools/strrepl.c
echo "card-only (KNC builtins or the card's libc; the vector compiler ~/.cache/intel-phi-llvm-build/llvm/bin/clang is absent): src/card/dp/probe/genprobe.c src/card/dp/probe/vops.c src/card/dp/probe/vops_card.c"
echo "TOTAL ok $pass, failed $fail"
