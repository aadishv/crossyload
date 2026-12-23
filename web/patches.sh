#!/bin/bash
# Turn the PATCH lines logged by a native run into web/patches.txt (addresses are specific to this libil2cpp.so build).
cd "$(dirname "$0")/.."
( echo "# libil2cpp.so sha256 $(sha256sum work/lib/libil2cpp.so | cut -c1-64)"
grep -h 'PATCH' "$1" | sed 's/.*PATCH //' | while read k a t; do
  if [ $k = ret ] || [ $k = insn ]; then echo "$k $a $t"; else sym=$(deps/emsdk/upstream/bin/llvm-nm work/runtime.elf | grep -iE "^0*${t#0x} " | awk '{print $3}' | head -1); [ -n "$sym" ] || { echo "no symbol at $t: log is from another runtime build" >&2; exit 1; }; echo "$k $a $sym"; fi
done # exceptions: raise / resume become wasm throws, stack walking for backtraces is cut off (no return addresses)
cat <<'P'
cold 0x62c4c88
cold 0x62c4e04
cold 0x62c4c4c
throw 0x63b36f0
throw 0x63b391c
ret 0x63b767c 5
throw 0x1574ff0
throw 0x1575220
P
) > web/patches.txt
