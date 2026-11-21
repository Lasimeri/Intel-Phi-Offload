#!/usr/bin/env bash
# gate.sh: builds the blocks kernel (host, clang), compiles the gate and BulkSections, runs the gate and the
# AddressSanitizer test, logs to logs/gate/<ts>-blocks-gate.txt and -blocks-asan.txt. Run from anywhere.
# gate.sh card-asm   also compiles the kernel to card assembly (proof only, never run) and prints its numbers.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$(dirname "$(dirname "$here")")")"
cd "$root"
ts=$(date +%Y%m%d-%H%M%S)
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared -Isrc/card/dp -Isrc/card -o out/harness/blocks/libblocks.so src/card/dp/blocks.c
clang -std=gnu11 -O1 -g -Wall -Wextra -Werror -ffp-contract=off -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/card/dp -Isrc/card \
    -o out/harness/blocks/asan_test out/harness/blocks/asan_test.c src/card/dp/blocks.c
out/harness/blocks/asan_test > "logs/gate/$ts-blocks-asan.txt" 2>&1
tail -n 1 "logs/gate/$ts-blocks-asan.txt"
cp="$(paste -sd: out/harness/classpath.txt):$HOME/.minecraft/versions/26.3/26.3.jar:$root/out/harness/boot/classes"
flock out/harness/run.lock javac -Xlint:all -Werror -cp "$cp" -d out/harness/blocks/classes out/harness/blocks/GateBlocks.java out/harness/terrain/Tags.java \
    mod/src/main/java/io/github/lasimeri/phioffload/dp/blocks/BulkSections.java
( cd out/harness/blocks/run && flock "$root/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED \
    --enable-final-field-mutation=ALL-UNNAMED -Dblocks.lib="$root/out/harness/blocks/libblocks.so" \
    -cp "$cp:$root/out/harness/blocks/classes" GateBlocks ) > "logs/gate/$ts-blocks-gate.txt" 2>&1 || true
grep -v '^WARNING\|MISMATCH' "logs/gate/$ts-blocks-gate.txt"
if [ "${1:-}" = card-asm ]; then
    "$HOME/.cache/intel-phi-llvm-build/llvm/bin/clang" --target=x86_64-unknown-linux-musl -march=knc \
        --sysroot="$HOME/.cache/intel-phi-7120a-build/toolchain/sysroot" -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off \
        -fno-jump-tables -falign-loops=1 -fPIE -ffreestanding -fno-stack-protector -fno-builtin -DKNCV_CARD -Isrc/card/dp -Isrc/card \
        -S -o out/harness/blocks/blocks-card.s src/card/dp/blocks.c
    f=out/harness/blocks/blocks-card.s
    echo "x87 instructions: $(grep -c -P '^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale)' $f || true)"
    grep -o -P '^\tcall\S*\s+\S+' $f | sort | uniq -c
    echo "vector instructions: $(grep -c -P '^\tv' $f)"
fi
