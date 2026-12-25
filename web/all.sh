#!/bin/bash
# Rebuild everything after a runtime or translator change: runtime ELF -> native run (yields the patch addresses) -> wasm.
set -e -o pipefail
cd "$(dirname "$0")/.."; . web/env.sh
web/setup.sh
web/build-runtime.sh
web/link.sh --native work/native.img --patches /dev/null > /dev/null
CR_FRAMES=30 timeout 300 web/native.sh > work/native.log 2>&1 || { tail -5 work/native.log; exit 1; }
web/patches.sh work/native.log
web/translate.sh "$@"
