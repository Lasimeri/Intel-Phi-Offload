#!/bin/bash
# The link gate: build libdplink.so and the classes, run LinkGate (every preset x router function x fold variant through dp_density against the game).
# Usage: gate.sh [preset ("" for all) [seed base]]   log: logs/gate/<stamp>-link-gate.txt
set -u
source "/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload/out/harness/link/env.sh"
cd "$R" || exit 2
stamp=$(date +%Y%m%d-%H%M%S)
LOG="$R/logs/gate/$stamp-link-gate${1:+-$1}${2:+-seed$2}.txt"
build_all || exit 2
{
  echo "date $(date '+%Y-%m-%d %H:%M:%S')  command: out/harness/link/gate.sh $*  (java -Xmx1g LinkGate libdplink.so $*)"
  echo "libdplink.so: $(bash out/harness/link/build-so.sh 2>&1 | head -1)"
  jrun LinkGate "$R/out/harness/link/libdplink.so" "${1:-}" ${2:+"$2"} 2>&1 | grep -v "^WARNING"
  echo "exit ${PIPESTATUS[0]}"
} > "$LOG"
echo "$LOG"; tail -6 "$LOG"
