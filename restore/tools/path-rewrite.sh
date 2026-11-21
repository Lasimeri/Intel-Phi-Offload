#!/usr/bin/env bash
# path-rewrite.sh [--undo]: the one step that changes restored content: in the harness scripts that
# run something from the recorded project root, that root becomes the restore root, so the host
# gates run here. The restored originals are kept in restore/attic/pre-rewrite/ (byte-faithful);
# --undo puts them back. Logs, docs, INDEX.md, mkindex.sh (its root line is stated text) and the
# last-log bookkeeping files (records of recorded paths) are never touched.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"; R="$(cd "$HERE/.." && pwd)"
OLD="/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
FILES=(out/harness/aquifer/run-gate.sh out/harness/arith/run-gate.sh out/harness/flatten/census.sh
  out/harness/flatten/env.sh out/harness/flatten/gate.sh out/harness/interp/card.sh out/harness/interp/gate-asan.sh
  out/harness/interp/gate.sh out/harness/link/build-so.sh out/harness/link/card.sh out/harness/link/env.sh
  out/harness/link/gate.sh out/harness/replay/sensitivity.sh out/harness/surface/env.sh out/harness/surface/genlayout.sh
  out/harness/terrain/bench.sh out/harness/terrain/run-gate.sh)
A="$HERE/attic/pre-rewrite"
for f in "${FILES[@]}"; do
  if [ "${1:-}" = --undo ]; then cp -p "$A/$f" "$R/$f"; echo "restored $f"; continue; fi
  mkdir -p "$A/$(dirname "$f")"; [ -e "$A/$f" ] || cp -p "$R/$f" "$A/$f"
  n=$(grep -c -F "$OLD" "$R/$f" || true)
  sed -i "s#$OLD#$R#g" "$R/$f"
  printf '%s\t%s line(s)\t%s -> %s\n' "$f" "$n" "$(sha256sum < "$A/$f" | cut -c1-16)" "$(sha256sum < "$R/$f" | cut -c1-16)"
done
