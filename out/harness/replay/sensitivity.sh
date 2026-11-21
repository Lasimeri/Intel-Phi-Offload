#!/bin/bash
# sens.sh KERNEL: copies cases.bin, flips one bit inside the expected output of case 0 (found from the case head), runs replay: must FAIL with exactly 1 different
k=$1; R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"; cd "$R"; H=out/harness/replay/$k; T=$2
cp "$H/cases.bin" "$T"
w() { od -An -t u4 -j $(( $1 )) -N4 "$T" | tr -d ' '; }
h=64
vol=$(w $((h+24))); par=$(w $((h+28))); nin=$(w $((h+16))); nout=$(w $((h+20)))
p64() { echo $(( ($1 + 63) / 64 * 64 )); }
off=$(( h + 192 + $(p64 $vol) + $(p64 $par) ))
for i in $(seq 0 $((nin-1))); do off=$(( off + $(p64 $(w $((h+64+4*i)))) )); done
echo "case 0: vol $vol params $par nin $nin nout $nout expected output 0 at file offset $off"
b=$(od -An -t u1 -j $off -N1 "$T" | tr -d ' ')
printf "$(printf '\\%03o' $(( b ^ 1 )))" | dd of="$T" bs=1 seek=$off conv=notrunc 2>/dev/null
"$H/replay_$k" "$T" | grep -a 'TOTAL\|PASS\|FAIL'
echo "exit ${PIPESTATUS[0]}"
