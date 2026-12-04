#!/usr/bin/env bash
# Start the Xeon Phi 7120A Minecraft card worker:
#   Default (full-card): 1 x phi-vpu-worker-mc across all 60 compute cores (240 threads, DMA ch 7, -W 0),
#                        with 6,400 x 2 MiB hugepages (12.50 GiB) backing the 12 GiB GDDR5 WorldStore cache.
#   Optional (--dual):   2 x 118+1 disjoint partitions (phi-vpu-worker-mc cores 0..29 + phi-vpu-worker-gfx cores 30..59).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
worker="$root/out/card/mc/phi-vpu-worker-mc"
force=0
dual=0
for arg in "$@"; do
    case "$arg" in
        --force) force=1 ;;
        --dual)  dual=1 ;;
        *) echo "Usage: $0 [--force] [--dual]" >&2; exit 2 ;;
    esac
done
[[ -r "$worker" ]] || { echo "Minecraft card worker not found: $worker" >&2; exit 1; }

run_card() {
    if command -v phi >/dev/null 2>&1; then
        phi -c 0 run /bin/sh -c "$1"
    else
        ssh -o BatchMode=yes -o ConnectTimeout=5 phi "$1"
    fi
}

put_card() {
    if command -v phictl >/dev/null 2>&1; then
        phictl --card 0 put "$1" "$2"
    else
        ssh -o BatchMode=yes -o ConnectTimeout=5 phi "cat > '$2'" < "$1"
    fi
}

state=$(run_card 'for p in /proc/[0-9]*/exe; do readlink "$p" 2>/dev/null || :; done' |
    awk '/\/phi-vpu-worker-mc$/ {mc=1} /\/phi-vpu-worker-gfx$/ {gfx=1} /\/phi-vpu-worker$/ {other=1}
         END {if (other) print "other"; else if (mc && gfx) print "both"; else if (mc) print "mc"; else if (gfx) print "gfx"; else print "none"}')
case "$state" in
    mc)
        if [[ "$dual" -eq 0 && "$force" -eq 0 ]]; then
            echo "Full-card phi-vpu-worker-mc is already running (pass --force to replace)."
            exit 0
        fi
        ;;
    both)
        if [[ "$dual" -eq 1 && "$force" -eq 0 ]]; then
            echo "Both phi-vpu-worker-mc (118+1) and phi-vpu-worker-gfx (118+1) are already running (pass --force to replace)."
            exit 0
        fi
        ;;
    other) echo "Another phi-vpu-worker is running. Stop it before starting the Minecraft worker." >&2; exit 1 ;;
esac

if [[ "$state" != "none" ]]; then
    run_card 'for p in /proc/[0-9]*/exe; do
        exe=$(readlink "$p" 2>/dev/null || :)
        if [ "$exe" = /opt/phi/vpu/phi-vpu-worker-mc ] || [ "$exe" = /opt/phi/vpu/phi-vpu-worker-gfx ]; then
            pid=${p#/proc/}; kill "${pid%/exe}" 2>/dev/null || :
        fi
    done; sleep 1'
fi

run_card 'mkdir -p /opt/phi/vpu'
put_card "$worker" /opt/phi/vpu/phi-vpu-worker-mc.tmp

if [[ "$dual" -eq 1 ]]; then
    run_card 'set -e
chmod 755 /opt/phi/vpu/phi-vpu-worker-mc.tmp
mv /opt/phi/vpu/phi-vpu-worker-mc.tmp /opt/phi/vpu/phi-vpu-worker-mc
cp -f /opt/phi/vpu/phi-vpu-worker-mc /opt/phi/vpu/phi-vpu-worker-gfx
chmod 755 /opt/phi/vpu/phi-vpu-worker-gfx
want=${PHI_HUGEPAGES:-768}
echo "$want" > /proc/sys/vm/nr_hugepages
n=$(cat /proc/sys/vm/nr_hugepages)
[ "$n" -ge 512 ] || { echo "Could not reserve huge pages (got $n)." >&2; exit 1; }
cd /opt/phi/vpu
nohup ./phi-vpu-worker-mc  -v -e 0 -S 0 -R 0 -s 1000 -d 1 -W 0     -B 0  -M 30 -D 0   119 </dev/null >worker-mc.log  2>&1 &
nohup ./phi-vpu-worker-gfx -v -e 0 -S 0 -R 0 -s 1000 -d 0 -W 16384 -B 30 -M 30 -D 241 119 </dev/null >worker-gfx.log 2>&1 &
sleep 1
mc_pid=""; gfx_pid=""
for p in /proc/[0-9]*/exe; do
    exe=$(readlink "$p" 2>/dev/null || :)
    pid=${p#/proc/}; pid=${pid%/exe}
    [ "$exe" = /opt/phi/vpu/phi-vpu-worker-mc ] && mc_pid=$pid
    [ "$exe" = /opt/phi/vpu/phi-vpu-worker-gfx ] && gfx_pid=$pid
done
if [ -n "$mc_pid" ] && [ -n "$gfx_pid" ]; then
    echo "DUAL_WORKERS_UP: mc_pid=$mc_pid (118+1, cores 0..29, CPU 0, -W 0) | gfx_pid=$gfx_pid (118+1, cores 30..59, CPU 241, -W 16384) | hugepages=$n"
    exit 0
fi
echo "--- worker-mc.log ---" >&2; cat worker-mc.log >&2 || true
echo "--- worker-gfx.log ---" >&2; cat worker-gfx.log >&2 || true
exit 1'
else
    run_card 'set -e
chmod 755 /opt/phi/vpu/phi-vpu-worker-mc.tmp
mv /opt/phi/vpu/phi-vpu-worker-mc.tmp /opt/phi/vpu/phi-vpu-worker-mc
rm -f /opt/phi/vpu/phi-vpu-worker-gfx
want=${PHI_HUGEPAGES:-6400}
echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
echo "$want" > /proc/sys/vm/nr_hugepages
n=$(cat /proc/sys/vm/nr_hugepages)
[ "$n" -ge 6144 ] || { echo "Could not reserve 12 GiB huge pages (got $n, want >= 6144)." >&2; exit 1; }
cd /opt/phi/vpu
nohup ./phi-vpu-worker-mc -v -e 0 -S 0 -R 0 -s 1000 -d 1 -W 0 240 </dev/null >worker-mc.log 2>&1 &
sleep 1
mc_pid=""
for p in /proc/[0-9]*/exe; do
    exe=$(readlink "$p" 2>/dev/null || :)
    pid=${p#/proc/}; pid=${pid%/exe}
    [ "$exe" = /opt/phi/vpu/phi-vpu-worker-mc ] && mc_pid=$pid
done
if [ -n "$mc_pid" ]; then
    thr=$(awk "/^Threads:/ {print \$2}" "/proc/$mc_pid/status" 2>/dev/null || echo "?")
    echo "FULL_CARD_WORKER_UP: mc_pid=$mc_pid threads=$thr (60 cores, 240 pool, DMA ch 7, -W 0) | hugepages=$n ($((n * 2)) MiB)"
    exit 0
fi
echo "--- worker-mc.log ---" >&2; cat worker-mc.log >&2 || true
exit 1'
fi
