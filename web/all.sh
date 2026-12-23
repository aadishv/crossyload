#!/bin/bash
# Rebuild everything after a runtime or translator change: runtime ELF -> native run (yields the patch addresses) -> wasm.
set -e
cd "$(dirname "$0")/.."
web/build-runtime.sh 2>&1 | grep -E 'error|undefined' && exit 1
web/link.sh --native work/native.img --patches /dev/null > /dev/null
CR_FRAMES=30 timeout 120 web/native.sh > work/native.log 2>&1 || { tail -5 work/native.log; exit 1; }
web/patches.sh work/native.log
web/link.sh --patches web/patches.txt "$@" | grep -E 'translated|wrote'
