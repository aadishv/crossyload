#!/bin/bash
# dump.sh addr[,addr] : print the wasm generated for functions (guest addresses, hex)
cd "$(dirname "$0")/../.."
web/link.sh --patches web/patches.txt --dump $1 | grep ': func' | tee ${CR_TMP:-/tmp}/dump.idx
deps/emsdk/upstream/bin/wasm-dis --all-features work/out/dump.wasm -o ${CR_TMP:-/tmp}/dump.wat
python3 - "${CR_TMP:-/tmp}" <<'P'
import re,sys
idx=[str(int(re.search(r'func (\d+)',l).group(1))-2) for l in open(sys.argv[1]+'/dump.idx')]
on=False
for l in open(sys.argv[1]+'/dump.wat'):
    if l.startswith(' (func '): on=any(re.match(r' \(func \$%s[ )]'%i,l) for i in idx)
    if on: print(l,end='')
P
