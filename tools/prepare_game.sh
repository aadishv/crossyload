#!/bin/bash
# Extract native libs from the APK splits, patch TPIDR_EL0 reads, set up game/ layout.
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
unzip -q -o crossyroad/split_config.arm64_v8a.apk 'lib/arm64-v8a/*' -d "$tmp"
mkdir -p game/lib/arm64-v8a game/compat game/apk
args=()
# Firebase's C++ SDK needs its embedded Java helpers; leave it out so the C# side sees DllNotFound
rm -f "$tmp"/lib/arm64-v8a/libFirebase*.so
for f in "$tmp"/lib/arm64-v8a/*.so; do args+=("$f" "game/lib/arm64-v8a/$(basename "$f")"); done
M=deps/mcpelauncher-mac-bin/lib/arm64-v8a
for f in libc.so liblog.so libjnivmsupport.so; do args+=("$M/$f" "game/compat/$f"); done
python3 tools/patch_tpidr.py "${args[@]}"
python3 tools/patch_x18.py game/lib/arm64-v8a/libunity.so game/lib/arm64-v8a/libunity.so
for f in crossyroad/*.apk; do ln -sf "../../$f" game/apk/; done
# ANGLE (EGL/GLES on Metal): borrow the copy shipped with any Electron/Chromium app
mkdir -p game/angle
if [ ! -f game/angle/libGLESv2.dylib ]; then
    src=$(fd -HI -t f '^libGLESv2.dylib$' /Applications 2>/dev/null | head -1)
    [ -z "$src" ] && { echo "no ANGLE found in /Applications (need an Electron/Chromium app)"; exit 1; }
    cp "$(dirname "$src")/libEGL.dylib" "$(dirname "$src")/libGLESv2.dylib" game/angle/
fi
rm -rf "$tmp"
