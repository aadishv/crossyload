#!/bin/bash
# dump.sh addr[,addr] : print the wasm generated for functions (guest addresses, hex)
cd "$(dirname "$0")/../.."
web/link.sh --patches web/patches.txt --dump $1 | grep ': func' | tee /tmp/dump.idx
deps/emsdk/upstream/bin/wasm-dis --all-features work/out/dump.wasm -o /tmp/dump.wat
python3 - <<'P'
import re
idx=[str(int(re.search(r'func (\d+)',l).group(1))-2) for l in open('/tmp/dump.idx')]
on=False
for l in open('/tmp/dump.wat'):
    if l.startswith(' (func '): on=any(re.match(r' \(func \$%s[ )]'%i,l) for i in idx)
    if on: print(l,end='')
P
