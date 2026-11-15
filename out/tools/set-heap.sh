#!/usr/bin/env bash
# set-heap.sh: the Fabric 26.3 launcher profile's JVM arguments = the game version's own default
# group (versions/26.3/26.3.json, arguments.default-user-jvm, Linux) with the maximum heap changed.
# Idempotent; keeps one backup of the file as it was before the first change; refuses a result that
# does not parse or does not hold the profile.   set-heap.sh [HEAP, default 12G]
set -euo pipefail
heap=${1:-12G}
f="$HOME/.minecraft/launcher_profiles.json"
profile="fabric-loader-26.3"
want="-Xms2G -Xmx$heap -XX:+UseCompactObjectHeaders -XX:+AlwaysPreTouch -XX:+UseStringDeduplication -XX:+UseZGC"
backup="$(dirname "${BASH_SOURCE[0]}")/../launcher_profiles.before-heap.json"
jq -e --arg p "$profile" '.profiles[$p]' "$f" > /dev/null || { echo "set-heap.sh: no profile $profile in $f" >&2; exit 1; }
have=$(jq -r --arg p "$profile" '.profiles[$p].javaArgs // ""' "$f")
if [ "$have" = "$want" ]; then echo "set-heap.sh: already set: $have"; exit 0; fi
[ -e "$backup" ] || cp "$f" "$backup"
tmp=$(mktemp "$f.XXXXXX")
jq --indent 2 --arg p "$profile" --arg a "$want" '.profiles[$p].javaArgs = $a' "$f" > "$tmp"
jq -e --arg p "$profile" --arg a "$want" '.profiles[$p].javaArgs == $a and (.profiles | length) >= 1' "$tmp" > /dev/null
before=$(jq -S 'del(.profiles["fabric-loader-26.3"].javaArgs)' "$f" | sha256sum)
after=$(jq -S 'del(.profiles["fabric-loader-26.3"].javaArgs)' "$tmp" | sha256sum)
[ "$before" = "$after" ] || { echo "set-heap.sh: the edit would change more than javaArgs: refused" >&2; exit 1; }
mv "$tmp" "$f"
echo "set-heap.sh: $profile javaArgs = $(jq -r --arg p "$profile" '.profiles[$p].javaArgs' "$f")"
