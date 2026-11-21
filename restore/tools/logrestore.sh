#!/usr/bin/env bash
# logrestore.sh: writes the logs whose complete text a recorded result shows (tools/logspec.tsv) into
# restore/logs-restored/<path>. A row with first = last = -1 appends the last line of that event's
# result (a one-line append whose result showed it with tail). Every log ends with one newline.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"; S="$HERE/stream"; OUT="$HERE/logs-restored"
mkdir -p "$OUT"
seen=""
grep -v '^#' "$HERE/tools/logspec.tsv" | while IFS=$'\t' read -r p seq a b; do
  r=$(jq -r --argjson s "$seq" 'select(.seq==$s)|.result' "$S/events.jsonl")
  mkdir -p "$(dirname "$OUT/$p")"
  if [ "$a" = -1 ]; then printf '%s\n' "$r" | tail -n 1 >> "$OUT/$p"
  else
    case " $seen " in *" $p "*) ;; *) : > "$OUT/$p" ;; esac
    printf '%s\n' "$r" | sed -n "${a},${b}p" >> "$OUT/$p"
  fi
  seen="$seen $p"
  printf '%s\t%s lines\t%s bytes\n' "$p" "$(wc -l < "$OUT/$p")" "$(stat -c %s "$OUT/$p")"
done
