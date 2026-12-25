#!/bin/bash
# Compare translated code with this CPU: real instructions from the game's libraries, then whole functions. Needs arm64 Linux, gcc and a build
# (web/all.sh). usage: run.sh [seed] ; PER=<n> samples per instruction shape, TRIALS and STRIDE (every n-th function) for the second half.
set -e -o pipefail
cd "$(dirname "$0")/../../.."; . web/env.sh; W=work/xt; mkdir -p $W; S=${1:-1}
gcc -O1 -w -static -Wl,-Ttext-segment=0x40000000 -o $W/native web/xlate/test/native.c
# far above what base + 32-bit index * 4 reaches: tested functions must not write into this program
gcc -O1 -w -static-pie -fPIE -o $W/fn_native web/xlate/test/fn_native.c
python3 web/xlate/test/gen.py $S $W/t.txt work/lib/libil2cpp.so work/lib/libunity.so
web/xlate/target/release/xlate difftest $W/t.txt $W/t.wasm
$W/native $W/t.txt $W/t.bin 6
node web/xlate/test/cmp.mjs $W/t.wasm $W/t.bin $W/t.txt.names 6
web/link.sh --patches /dev/null --native work/native.img > /dev/null
mkdir -p $W/out; web/link.sh --patches /dev/null --out $W/out --testing 1 --pure $W/pure.txt > $W/link.log
$W/fn_native work/native.img work/runtime.elf $W/pure.txt $W/fn.bin ${TRIALS:-4} $S ${STRIDE:-3}
node web/xlate/test/fn_cmp.mjs $W/out/test.wasm $W/out/test.img $W/fn.bin
