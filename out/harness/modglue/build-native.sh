#!/usr/bin/env bash
# build-native.sh: the two host objects of the modglue front, with clang, zero diagnostics.
#   out/host/libdp.so   the density program for the mod's Java side (src/host/dp_api.c)
#   out/soft/mcsoft     the software worker, kinds 48 and 49 (src/host/mcsoft.c)
# Each is linked under a name of its own and then moved over the old one, so a worker that is running keeps its file.
# The source set of the density worker is dpworker.c and what it calls: when dpworker.c gains a source, this list gains it.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$(dirname "$(dirname "$here")")")"
cd "$root"
DP=(src/card/dpworker.c src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c src/card/dp/spline.c
    src/card/dp/terrain.c src/card/dp/aquifer.c src/card/dp/blocks.c src/host/mcperlin_scalar.c)
CF=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mavx2 -mfma -Isrc/card/dp -Isrc/card -Isrc/host)
echo "clang ${CF[*]} -fPIC -shared -o out/host/libdp.so src/host/dp_api.c ${DP[*]} -lm"
clang "${CF[@]}" -fPIC -shared -o out/host/libdp.so.new src/host/dp_api.c "${DP[@]}" -lm
mv out/host/libdp.so.new out/host/libdp.so
echo "clang ${CF[*]} -I wrapper/card/vpu -o out/soft/mcsoft src/host/mcsoft.c src/card/mcworker.c ${DP[*]} -lm"
clang "${CF[@]}" -I wrapper/card/vpu -o out/soft/mcsoft.new src/host/mcsoft.c src/card/mcworker.c "${DP[@]}" -lm
mv out/soft/mcsoft.new out/soft/mcsoft
ls -l out/host/libdp.so out/soft/mcsoft
