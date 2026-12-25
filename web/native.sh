#!/bin/bash
# Run the translated program's inputs natively on arm64 Linux (GL stubbed): fast way to debug the runtime.
# Needs work/runtime.elf and work/native.img (web/all.sh makes both). CR_SAVE=<dir> is the save folder, CR_FRAMES=<n> stops after n frames.
cd "$(dirname "$0")/.."; mkdir -p work/ngame/apk "${CR_SAVE:=$PWD/work/nsave}"
ln -sf $PWD/crossyroad/*.apk work/ngame/apk/
exec ${DBG} ./work/runtime.elf native work/native.img $PWD/work/ngame "$(realpath "$CR_SAVE")"
