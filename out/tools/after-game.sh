#!/usr/bin/env bash
# after-game.sh: waits until no game runs, gates the newest mod jar on the card (the harness of
# out/harness/gate5.sh, 15 threads as the game has), and installs it only when the gate passes and
# still no game runs. The jar it replaces moves to out/installed-archive; nothing is deleted.
set -u
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
mods="$HOME/.minecraft/mods"
jar=$(ls -t "$root"/mod/build/libs/phioffload-*.jar | head -n 1)
game() { ps -C java -o args= ww | grep -q 'java-runtime-epsilon'; }
while game; do sleep 2; done
echo "no game running at $(date '+%T')"
sleep 3
log="$root/logs/gate/$(date +%Y%m%d-%H%M%S)-$(basename "$jar" .jar)-gate5-card.txt"
bash "$root/out/harness/gate5.sh" card -Dgate.threads=15 -Dgate.chunks=40 > "$log" 2>&1
rc=$?
cut -c1-600 "$log" | tail -n 16
echo "card gate rc $rc, log $log"
if [ "$rc" -ne 0 ]; then echo "NOT INSTALLED: the card gate did not pass"; exit 1; fi
if game; then echo "NOT INSTALLED: a game started during the gate"; exit 1; fi
for old in "$mods"/phioffload-*.jar; do
    [ -e "$old" ] || continue
    [ "$(basename "$old")" = "$(basename "$jar")" ] && continue
    mv -n "$old" "$root/out/installed-archive/"
done
cp -n "$jar" "$mods/" 2>/dev/null
if cmp -s "$jar" "$mods/$(basename "$jar")"; then
    echo "INSTALLED $(basename "$jar") ($(stat -c %s "$jar") B, sha256 $(sha256sum "$jar" | cut -c1-16)) at $(date '+%T'); mods folder: $(ls "$mods" | grep -i phioffload | tr '\n' ' ')"
else
    echo "NOT INSTALLED: the copy in the mods folder differs from the build"; exit 1
fi
