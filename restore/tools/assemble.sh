#!/usr/bin/env bash
# assemble.sh: puts the replayed state (restore/vtree) into the restore root R, plus the files the
# replay cannot make by itself: the two regenerated census files (restore/build/tree), the logs
# whose whole text a result shows (restore/logs-restored), the derived 0018 tablegen backup, the
# game's library list. Excluded from R: log stand-ins, javap dumps of game classes (dump/, ref/,
# *.javap), binaries and data (never produced by the replay). Prints one line a file it wrote.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"; R="$(cd "$HERE/.." && pwd)"; VT="$HERE/vtree"
cd "$VT"
{ git diff --name-only; git ls-files -o --exclude-standard; } | LC_ALL=C sort -u \
  | grep -v -P '^logs/|^out/harness/[^/]+/(dump|ref)/|\.javap$' > "$HERE/stream/assembled-from-vtree.txt"
while IFS= read -r f; do mkdir -p "$R/$(dirname "$f")"; cp -p -- "$f" "$R/$f"; echo "vtree $f"; done < "$HERE/stream/assembled-from-vtree.txt"
for f in docs/fronts/flatten-census.txt docs/fronts/surface-census.txt; do cp -p -- "$HERE/build/tree/$f" "$R/$f"; echo "regenerated $f"; done
( cd "$HERE/logs-restored" && find . -type f -printf '%P\n' | LC_ALL=C sort ) | while IFS= read -r f; do mkdir -p "$R/$(dirname "$f")"; cp -p -- "$HERE/logs-restored/$f" "$R/$f"; echo "log $f"; done
# out/llvm/X86InstrKNCGeneric.td.0018 = the file as patch 0018 (the float32 generic step, tracked in
# out/llvm/) creates it: the built tree held exactly that file when the recording copied it (11:28:42Z)
awk '/^\+\+\+ b\/llvm\/lib\/Target\/X86\/X86InstrKNCGeneric.td$/ {f=1; next} f && /^@@/ {next} f && /^\+/ {print substr($0,2)} f && /^(diff|---) / {f=0}' \
  "$R/out/llvm/0018-x86-knc-generic-float32-vector-arithmetic.patch" > "$R/out/llvm/X86InstrKNCGeneric.td.0018"
echo "derived out/llvm/X86InstrKNCGeneric.td.0018 ($(wc -l < "$R/out/llvm/X86InstrKNCGeneric.td.0018") lines)"
mkdir -p "$R/out/harness"; cp -- "$HERE/classpath.txt.regen" "$R/out/harness/classpath.txt"; echo "regenerated out/harness/classpath.txt (ignored)"
[ -e "$R/out/harness/run.lock" ] || : > "$R/out/harness/run.lock"; echo "empty out/harness/run.lock (created by flock in the recording)"
