#!/bin/bash
# builds out/harness/link/libdplink.so (host, clang): flatten.c, link.c, the four kernel sources, the scalar lattice fill, the gate glue
set -eu
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
cd "$R"
CF=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mavx2 -mfma -fPIC -shared -Isrc/card/dp -Isrc/card -Isrc/host)
echo "clang ${CF[*]} -o out/harness/link/libdplink.so src/card/dp/{flatten,link,arith,interp,noise,spline}.c src/host/mcperlin_scalar.c out/harness/link/glue.c"
clang "${CF[@]}" -o out/harness/link/libdplink.so src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c \
  src/card/dp/spline.c src/host/mcperlin_scalar.c out/harness/link/glue.c
