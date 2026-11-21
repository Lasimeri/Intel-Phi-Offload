#!/bin/bash
# build-terrjobs.sh: builds out/host/terrjobs (clang, zero diagnostics): the client, the worker's own dpworker.c and every kernel, for the host.
set -euo pipefail
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$R"
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -pthread -Isrc/card/dp -Isrc/card -Isrc/host -Iwrapper/card/vpu -o out/host/terrjobs \
  src/host/terrjobs.c src/host/pvc.c src/card/dpworker.c src/card/dp/flatten.c src/card/dp/link.c src/card/dp/arith.c src/card/dp/interp.c src/card/dp/noise.c \
  src/card/dp/spline.c src/card/dp/aquifer.c src/card/dp/blocks.c src/card/dp/terrain.c src/host/mcperlin_scalar.c -lm
echo "built out/host/terrjobs"
