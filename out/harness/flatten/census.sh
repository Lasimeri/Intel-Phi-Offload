#!/bin/bash
# The census: docs/fronts/flatten-census.txt from the game's compiled sampler trees (7 presets x 8 router functions + aquifer samplers).
set -u
source "/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload/out/harness/flatten/env.sh"
cd "$R" || exit 2
jbuild mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/SamplerTree.java out/harness/flatten/Census.java || exit 2
jrun -Dcensus.out="$R/docs/fronts/flatten-census.txt" Census 2>&1 | grep -v '^WARNING'
