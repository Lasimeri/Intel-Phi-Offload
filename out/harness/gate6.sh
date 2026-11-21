#!/usr/bin/env bash
# gate6.sh: compiles and runs out/harness/gate6src/OffloadGate6.java against the mod's jar and libdp.so.
#   gate6.sh soft          the software worker (out/soft/mcsoft) on a window file of its own (SOFT_WINDOW)
#   gate6.sh soft-late     the worker appears 9 s after the script starts (6 s in 0.6.0; the gate's own start-up takes up to 5 s of it, and it must wait 3 s or more): with the fallback off the host must wait for it
#   gate6.sh card          the card (/dev/shm/phi-hostmem); refuses while a game is running. THE COORDINATOR'S ALONE.
# javac and java run through flock on out/harness/run.lock (so do not wrap this script in that flock) with -Xmx1g, from
# out/harness/modglue/run. Extra arguments go to the JVM (for example -Dgate.threads=12). The log is written to
# logs/gate/<yyyymmdd-hhmmss>-modglue2-gate6-<what>.txt as well as printed.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$(dirname "$here")")"
what=${1:?soft, soft-late or card}
shift
jar=$(ls -t "$root"/mod/build/libs/phioffload-*.jar | head -n 1)
cp="$(paste -sd: "$here/classpath.txt"):$HOME/.minecraft/versions/26.3/26.3.jar:$jar:$here/boot/classes"
mkdir -p "$here/gate6" "$here/modglue/run" "$root/logs/gate"
log="$root/logs/gate/$(date +%Y%m%d-%H%M%S)-modglue2-gate6-$what.txt"
flock "$here/run.lock" javac -Xlint:all -Werror -cp "$cp" -d "$here/gate6" "$here/gate6src/OffloadGate6.java"
flags=(-Xmx1g --enable-native-access=ALL-UNNAMED "-Dphioffload.lib=$root/out/host/libpvc.so" "-Dphioffload.dplib=$root/out/host/libdp.so")
case "$what" in
soft)
    win="${SOFT_WINDOW:?set SOFT_WINDOW to the window file}"
    "$root/out/soft/mcsoft" "$win" 900 &
    soft=$!
    trap 'kill "$soft" 2>/dev/null || true' EXIT
    sleep 0.3
    flags+=("-Dphioffload.window=$win")
    ;;
soft-late)
    win="${SOFT_WINDOW:?set SOFT_WINDOW to the window file}"
    "$root/out/soft/mcsoft" "$win" 1
    ( sleep 9; exec "$root/out/soft/mcsoft" "$win" 900 ) &
    soft=$!
    trap 'kill "$soft" 2>/dev/null || true; pkill -P "$soft" 2>/dev/null || true' EXIT
    flags+=("-Dphioffload.window=$win" -Dphioffload.callSeconds=1 -Dgate.late=true -Dgate.threads=4 -Dgate.chunks=12)
    ;;
card)
    if ps -C java -o args= ww | grep -q 'java-runtime-epsilon'; then
        echo "gate6.sh: a game is running; the card gate would corrupt its requests. Refused." >&2
        exit 3
    fi
    ;;
*) echo "gate6.sh: soft, soft-late or card" >&2; exit 2 ;;
esac
{
    echo "# gate6 $what, jar $(basename "$jar") sha256 $(sha256sum "$jar" | cut -c1-16), libdp sha256 $(sha256sum "$root/out/host/libdp.so" | cut -c1-16), $(date '+%F %T')"
    cd "$here/modglue/run"
    flock "$here/run.lock" java "${flags[@]}" "$@" -cp "$here/gate6:$cp" OffloadGate6
} 2>&1 | tee "$log"
exit "${PIPESTATUS[0]}"
