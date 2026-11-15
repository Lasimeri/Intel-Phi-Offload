#!/usr/bin/env bash
# gate5.sh: compiles and runs out/harness/gate5src/OffloadGate5.java against the mod's jar.
#   gate5.sh soft          the software worker (out/soft/mcsoft) on a window file of its own
#   gate5.sh card          the card (/dev/shm/phi-hostmem); refuses while a game is running, since a
#                          game with a build before 0.5.0 stages its data without the window's lock
# Extra arguments are passed to the JVM (for example -Dgate.threads=12).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$(dirname "$here")")"
what=${1:?soft or card}
shift
jar=$(ls -t "$root"/mod/build/libs/phioffload-*.jar | head -n 1)
cp="$(paste -sd: "$here/classpath.txt"):$HOME/.minecraft/versions/26.3/26.3.jar:$jar"
javac -Xlint:all -Werror -cp "$cp" -d "$here/gate5" "$here/gate5src/OffloadGate5.java"
flags=(--enable-native-access=ALL-UNNAMED "-Dphioffload.lib=$root/out/host/libpvc.so")
case "$what" in
soft)
    win="${SOFT_WINDOW:?set SOFT_WINDOW to the window file}"
    "$root/out/soft/mcsoft" "$win" 600 &
    soft=$!
    trap 'kill "$soft" 2>/dev/null || true' EXIT
    sleep 0.3
    flags+=("-Dphioffload.window=$win")
    ;;
card)
    if ps -C java -o args= ww | grep -q 'java-runtime-epsilon'; then
        echo "gate5.sh: a game is running; the card gate would corrupt its requests. Refused." >&2
        exit 3
    fi
    ;;
soft-late)
    # the worker is away when the gate starts and comes back 6 s later: with the fallback off the host must wait
    win="${SOFT_WINDOW:?set SOFT_WINDOW to the window file}"
    "$root/out/soft/mcsoft" "$win" 1
    ( sleep 6; exec "$root/out/soft/mcsoft" "$win" 600 ) &
    soft=$!
    trap 'kill "$soft" 2>/dev/null || true; pkill -P "$soft" 2>/dev/null || true' EXIT
    flags+=("-Dphioffload.window=$win" -Dphioffload.callSeconds=1 -Dgate.late=true -Dgate.threads=4 -Dgate.chunks=12)
    ;;
*) echo "gate5.sh: soft, soft-late or card" >&2; exit 2 ;;
esac
echo "# gate5 $what, jar $(basename "$jar") sha256 $(sha256sum "$jar" | cut -c1-16), $(date '+%F %T')"
java "${flags[@]}" "$@" -cp "$here/gate5:$cp" OffloadGate5
