#!/usr/bin/env bash
# extract.sh: build one time-ordered event stream from the coordinator transcript
# and the agent transcripts of 2026-11-15.
# Output: restore/stream/events.jsonl, one object a line:
#   {seq, src, ts, id, name, input, result, is_error, tur}
#   src    = "main" or the agent front name
#   result = the tool_result text (array items joined), is_error = bool
#   tur    = the transcript's structured toolUseResult (Edit/Write originalFile,
#            Read file.content, Bash stdout/stderr/persistedOutputPath)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$HERE/stream"
T=$HOME/.claude/projects/-home-lasimeri
MAIN="$T/03028c86-70f7-4905-b825-3b0e3198e84a.jsonl"
SUB="$T/03028c86-70f7-4905-b825-3b0e3198e84a/subagents"
T0="${T0:-2026-11-15T05:54:37Z}"
T1="${T1:-2026-11-15T16:00:00Z}"
mkdir -p "$OUT/parts"
declare -A FRONT=(
  [ad662e23c0ebd572e]=arith [a5a601169f3d57ebc]=spline [ab39ec996372ac852]=interp
  [a63cd97bcce1126e4]=noise [abb460cc61178014f]=flatten [a1125051e9b088e4c]=aquifer
  [acd6eafa480c34011]=surface [a8ac478e9a08b6244]=blocks [a3cf98e6f4fac339e]=link
  [a2db780aae8aeda94]=terrain [a03b9b77151712b58]=replay [ada451c4a6d90e6bb]=modglue
  [a215c8a7047edb6be]=cardterrain [a030d3716e82ce749]=modglue2 )
one() { # $1 transcript  $2 src name
  jq -c --arg src "$2" --arg t0 "$T0" --arg t1 "$T1" -n '
    [inputs] | to_entries as $L
    | ( [ $L[] | .value as $v | select($v.type=="user" and ($v.message.content|type)=="array")
          | $v.message.content[] | select(.type=="tool_result")
          | {key: .tool_use_id,
             value: {is_error: (.is_error // false),
                     result: (if (.content|type)=="string" then .content
                              else ([.content[]? | select(.type=="text") | .text] | join("\n")) end),
                     tur: ($v.toolUseResult // null)}} ] | from_entries ) as $R
    | $L[] | .key as $ln | .value as $v
    | select($v.type=="assistant" and ($v.timestamp // "") >= $t0 and ($v.timestamp // "") < $t1)
    | $v.message.content[] | select(.type=="tool_use")
    | {src: $src, ln: $ln, ts: $v.timestamp, id: .id, name: .name, input: .input}
      + ($R[.id] // {is_error: null, result: null, tur: null})
  ' "$1" > "$OUT/parts/$2.jsonl"
  printf '%-12s %6d events\n' "$2" "$(wc -l < "$OUT/parts/$2.jsonl")"
}
one "$MAIN" main
for id in "${!FRONT[@]}"; do one "$SUB/agent-$id.jsonl" "${FRONT[$id]}"; done
cat "$OUT"/parts/*.jsonl | jq -c -s 'sort_by(.ts, .src, .ln) | to_entries[] | .value + {seq: .key}' > "$OUT/events.jsonl"
printf 'total        %6d events  -> %s\n' "$(wc -l < "$OUT/events.jsonl")" "$OUT/events.jsonl"
jq -r '.name' "$OUT/events.jsonl" | sort | uniq -c | sort -rn
