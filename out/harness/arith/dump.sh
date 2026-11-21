#!/bin/bash
J=$HOME/.minecraft/versions/26.3/26.3.jar
D=out/harness/arith/dump
while read -r c; do
  f=$D/$(echo "$c" | sed 's/.*\.//; s/\$/_/g').txt
  javap -p -c -constants -cp "$J" "$c" | awk '/^  [a-z]/{keep=($0 ~ /sampleVolume|sampleValue|private final|static/)} keep' \
   | sed -e 's#net/minecraft/world/level/levelgen/densityfunction/##g' -e 's#net\.minecraft\.world\.level\.levelgen\.densityfunction\.##g' \
         -e 's#net/minecraft/world/level/levelgen/##g' > "$f"
done < $D/list.txt
