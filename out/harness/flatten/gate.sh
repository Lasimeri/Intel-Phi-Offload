#!/bin/bash
# The flatten gate: build, run the Java gate (every preset x router function) into blocks/, then the C gate on those blocks.
# Logs: logs/gate/<stamp>-flatten-java.txt and logs/gate/<stamp>-flatten-c.txt
set -u
source "/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload/out/harness/flatten/env.sh"
cd "$R" || exit 2
stamp=$(date +%Y%m%d-%H%M%S)
LJ="$R/logs/gate/$stamp-flatten-java.txt"
LC="$R/logs/gate/$stamp-flatten-c.txt"
jbuild mod/src/main/java/io/github/lasimeri/phioffload/dp/noise/NoiseBlock.java mod/src/main/java/io/github/lasimeri/phioffload/dp/link/NoiseReader.java mod/src/main/java/io/github/lasimeri/phioffload/dp/spline/SplineFlattener.java mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/SamplerTree.java mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/Flattener.java \
  out/harness/flatten/Stub.java out/harness/flatten/Gate.java || exit 2
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -Isrc/card/dp -Isrc/card -o out/harness/flatten/ftest out/harness/flatten/ftest.c src/card/dp/flatten.c || exit 2
{
  echo "date $(date '+%Y-%m-%d %H:%M:%S')  command: out/harness/flatten/gate.sh  (java -Xmx1g Gate blocks)"
  jrun Gate "$R/out/harness/flatten/run/blocks" 2>&1 | grep -v '^WARNING'
  echo "exit ${PIPESTATUS[0]}"
} > "$LJ"
{
  echo "date $(date '+%Y-%m-%d %H:%M:%S')  command: out/harness/flatten/ftest out/harness/flatten/run/blocks"
  "$R/out/harness/flatten/ftest" "$R/out/harness/flatten/run/blocks"
  echo "exit $?"
} > "$LC" 2>&1
echo "$LJ"; echo "$LC"
tail -3 "$LJ"; tail -8 "$LC"
