#!/bin/bash
# Run the translated program's inputs natively on arm64 Linux (GL stubbed): fast way to debug the runtime.
cd "$(dirname "$0")/.."; mkdir -p work/nsave
exec ${DBG} ./work/runtime.elf native work/native.img $PWD/work/ngame $PWD/work/nsave
