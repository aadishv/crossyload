#!/bin/bash
# Translate into work/out with web/patches.txt. With CROSSYLOAD_SHARED, the result of an earlier translation of the same inputs is copied instead.
set -e -o pipefail
cd "$(dirname "$0")/.."; . web/env.sh
link() { web/link.sh --patches web/patches.txt "$@" | grep -E 'translated|wrote|ahead'; }
[ -n "$CROSSYLOAD_SHARED" ] || { link "$@"; exit; }
key=$( (cat web/link.sh web/patches.txt web/warm.txt; echo "$@"; sha web/xlate/target/release/xlate work/runtime.elf work/lib/*.so work/plib/*.so) | sha -); c=$CROSSYLOAD_SHARED/cache/out-$key
if [ ! -d $c ]; then
    link "$@"
    mkdir -p $c.$$; cp work/out/{game.wasm,image.bin,irreducible.txt,meta.json,symbols.txt,unimplemented.txt,warm.bin} $c.$$/; mv -T $c.$$ $c 2>/dev/null || rm -rf $c.$$
elif ! cmp -s <(echo $key) work/out/key; then cp $c/* work/out/; echo "translated before: copied"; fi
touch $c; echo $key > work/out/key
