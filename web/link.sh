#!/bin/bash
cd "$(dirname "$0")/.."
exec web/xlate/target/release/xlate link --runtime work/runtime.elf --out work/out --warm web/warm.txt "$@" work/lib/libmain.so@1400000 work/lib/libunitycoherencenative.so@1500000 work/plib/libunity.so@2000000 work/lib/libil2cpp.so@4000000
