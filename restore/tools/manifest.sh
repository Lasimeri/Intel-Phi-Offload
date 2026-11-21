#!/usr/bin/env bash
# manifest.sh: writes restore/MANIFEST.tsv, one row a restored project file:
#   path  bytes  sha256  last_event (transcript seq timestamp kind)  verification  note
# verification, strongest that applies:
#   oracle-identical     built into the installed phioffload-0.6.1.jar, which the restored sources rebuild
#                        byte for byte (the 79 jar entries incl. libdp.so, libpvc.so), or byte-identical to
#                        the Intel-Phi-LLVM 81471a8 copy (tests/s6)
#   checkpoint-verified  a full-content checkpoint of the recording (file-history backup, Edit or Write
#                        originalFile, full Read) equals the restored state at or after the last write
#   gate-passed          a host gate (or generator) run on the restored tree used it and reproduced the
#                        recorded numbers
#   compiled             compiles with zero diagnostics (restore/stream/compile-check.txt, java-compile-check.txt)
#   regenerated          produced by the restored generator; recorded fragments, sizes or counts match
#   restored-log         log text taken whole from a recorded result (tools/logspec.tsv)
#   unverified           replayed only (docs, scripts no gate ran)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"; R="$(cd "$HERE/.." && pwd)"; S="$HERE/stream"
cd "$R"
{ git diff --name-only; git ls-files -o --exclude-standard | grep -v '^restore/'; echo out/harness/classpath.txt; } | LC_ALL=C sort -u > "$S/manifest-files.txt"
# full checkpoints with their time: fhN -> line N of fhcheck.tsv
awk -F'\t' 'FNR==NR {fh["fh" FNR]=$1; next} $4=="match" && $2 !~ /^read-part/ {print $3 "\t" $1 "\t" $2 "\t" (($1 in fh) ? fh[$1] : "")}' "$S/fhcheck.tsv" "$S/checkpoints.tsv" > "$S/full-checkpoints-ts.tsv"
ORACLE='^mod/|^src/host/dp_api\.c$|^src/card/dpworker\.[ch]$|^src/card/dp/(flatten|link|arith|interp|noise|spline|terrain|aquifer|blocks)\.c$|^src/card/dp/(kncv|mcdensity|flatten|link|arith|arith_knc|interp|noise|noise_knc|spline|terrain|aquifer|blocks)\.h$|^out/harness/modglue/build-native\.sh$|^src/card/dp/probe/(kncprobe|genprobe|vops|vops_make|vops_card)\.c$|^src/card/dp/probe/vops\.h$'
GATE='^out/harness/spline/(run-gate\.sh|divtest\.c|splinegate\.c|SplineGate\.java)$|^out/harness/blocks/(gate\.sh|GateBlocks\.java|asan_test\.c)$|^out/harness/terrain/(Tags|TerrainGate|TerrainBench)\.java$|^out/harness/aquifer/(run-gate\.sh|Gate\.java|genlayout\.c)$|^src/card/dp/aquifer_host\.c$|^out/harness/arith/(run-gate\.sh|ArithGate\.java)$|^out/harness/interp/(gate\.sh|InterpGate\.java|glue\.c)$|^out/harness/flatten/(gate\.sh|env\.sh|Gate\.java|Stub\.java|ftest\.c|census\.sh|Census\.java)$|^out/harness/link/(gate\.sh|env\.sh|build-so\.sh|LinkGate\.java|LinkBench\.java|glue\.c)$|^out/harness/terrain/run-gate\.sh$|^out/harness/cardterrain/(dump\.sh|proof\.sh|DumpTerrain\.java|replay_terrain\.c)$|^out/harness/gate6\.sh$|^out/harness/gate6src/|^src/host/mcsoft\.c$|^out/harness/boot/Boot\.java$|^out/harness/surface/(env\.sh|genlayout\.sh|src/Census\.java)$|^src/card/patch-wrapper-kind49\.sh$|^patches/wrapper-kinds-48-49\.patch$|^docs/(mkindex\.sh|index-decl\.awk)$|^src/card/build-worker\.sh$'
COMPILED='\.(c|h|java)$'
printf 'path\tbytes\tsha256\tlast_event\tverification\tnote\n' > "$HERE/MANIFEST.tsv"
while IFS= read -r f; do
  [ -f "$f" ] || { printf '%s\t-\t-\t-\tmissing\tlisted but absent\n' "$f" >> "$HERE/MANIFEST.tsv"; continue; }
  b=$(stat -c %s "$f"); h=$(sha256sum < "$f" | cut -c1-64)
  lw=$(awk -F'\t' -v p="$f" '$1==p {print $3 "\t" $2 "\t" $4 "\t" $5}' "$S/last-writer.tsv")
  ev="-"; lseq=""; lts=""
  if [ -n "$lw" ]; then IFS=$'\t' read -r lts lseq lsrc lkind <<<"$lw"; ev="$lsrc $lseq $lts $lkind"; fi
  note=""; ver="unverified"
  case "$f" in
    .gitignore) ev="restore 2026-11-21 append"; note="large-data, derived-data and restore-state rules appended by the restore (not from the recording)" ;;
    out/harness/classpath.txt) ev="main 2026-11-14T23:54:10Z (recipe re-run)"; ver="regenerated"; note="ignored file; the recorded recipe re-run on 26.3.json gives 55 paths, as recorded" ;;
    docs/fronts/flatten-census.txt) ev="flatten 686 2026-11-15T12:16:18Z out/harness/flatten/census.sh"; ver="regenerated"; note="176,809 B, 1,986 non-empty lines, classes 34, nodes 953 = recorded; recorded prints of lines 1-60 and the chunkSurfaceLevel block identical" ;;
    docs/fronts/surface-census.txt) ev="surface 321 2026-11-15T11:54:31Z (census of 319)"; ver="regenerated"; note="64,492 B = recorded listing; census.raw 990 lines = recorded; 4 recorded prints (342, 379, 681, 683) identical" ;;
    out/llvm/X86InstrKNCGeneric.td.0018) ev="main 59 2026-11-15T11:28:42Z cp (derived)"; ver="unverified"; note="derived from the new-file hunk of out/llvm/0018-x86-knc-generic-float32-vector-arithmetic.patch (the LLVM tree it was copied from is gone)" ;;
    logs/*) s=$(awk -F'\t' -v p="$f" '$1==p {print $2}' "$HERE/tools/logspec.tsv" | tr '\n' '+' | sed 's/+$//'); ev="log of event $s"; ver="restored-log"; note="whole text of the recorded result (tools/logspec.tsv)" ;;
  esac
  if [ "$ver" = unverified ]; then
    if grep -q -P "$ORACLE" <<<"$f"; then ver="oracle-identical"
      case "$f" in src/card/dp/probe/*) note="byte-identical to Intel-Phi-LLVM 81471a8 tests/s6" ;;
        mod/*) note="phioffload-0.6.1.jar rebuilt byte-identical (sha256 a5720daa...4ba1a1)" ;;
        *) note="libdp.so rebuilt byte-identical (169,352 B); proves code, not comments" ;; esac
    fi
  fi
  # a full checkpoint at or after the last write
  ck=$(awk -F'\t' -v p="$f" -v ls="$lseq" -v lt="$lts" '$1==p { if ($2==ls || ($4!="" && $4>=lt) || ($2 ~ /^[0-9]+$/ && ls ~ /^[0-9]+$/ && $2+0>=ls+0)) print $2 ":" $3 }' "$S/full-checkpoints-ts.tsv" | tail -1)
  if [ -n "$ck" ]; then
    if [ "$ver" = oracle-identical ]; then ver="oracle-identical"; note="$note; full checkpoint $ck"; elif [ "$ver" = unverified ]; then ver="checkpoint-verified"; note="full checkpoint $ck"; fi
  fi
  if [ "$ver" = unverified ] && grep -q -P "$GATE" <<<"$f"; then ver="gate-passed"; note="used by a host gate or generator run on this tree (REPORT.md, gates)"; fi
  if [ "$ver" = unverified ] && grep -q -P "$COMPILED" <<<"$f"; then ver="compiled"; note="zero diagnostics (compile sweep)"; fi
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$f" "$b" "$h" "$ev" "$ver" "$note" >> "$HERE/MANIFEST.tsv"
done < "$S/manifest-files.txt"
echo "rows $(( $(wc -l < "$HERE/MANIFEST.tsv") - 1 ))"
cut -f5 "$HERE/MANIFEST.tsv" | tail -n +2 | sort | uniq -c
# hand-checked notes (tools/manifest-notes.tsv) override the automatic class
awk -F'\t' 'FNR==NR { if ($0 !~ /^#/) { v[$1]=$2; n[$1]=$3 }; next } FNR==1 { print; next } ($1 in v) { $5=v[$1]; $6=n[$1] } { print }' OFS='\t' "$HERE/tools/manifest-notes.tsv" "$HERE/MANIFEST.tsv" > "$HERE/MANIFEST.tsv.new" && mv "$HERE/MANIFEST.tsv.new" "$HERE/MANIFEST.tsv"
echo "after notes:"; cut -f5 "$HERE/MANIFEST.tsv" | tail -n +2 | sort | uniq -c
