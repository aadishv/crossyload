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
# Firebase project identifiers (used for the remote config REST fetch)
if [ ! -f game/firebase.conf ]; then
    [ -d deps/jadx ] || { mkdir -p deps/jadx && curl -sL https://github.com/skylot/jadx/releases/download/v1.5.7/jadx-1.5.7.zip -o deps/jadx.zip && unzip -q deps/jadx.zip -d deps/jadx; }
    res=$(mktemp -d)
    deps/jadx/bin/jadx -q --no-src -d "$res" crossyroad/base.apk >/dev/null 2>&1 || true
    python3 - "$res/resources/res/values/strings.xml" > game/firebase.conf <<'PY'
import re, sys
s = open(sys.argv[1]).read()
for k in ["google_api_key", "google_app_id", "project_id", "gcm_defaultSenderId"]:
    m = re.search(r'<string name="%s">([^<]+)</string>' % k, s)
    if m: print(f"{k}={m.group(1)}")
PY
    rm -rf "$res"
fi
# ANGLE (EGL/GLES on Metal): borrow the copy shipped with any Electron/Chromium app
mkdir -p game/angle
if [ ! -f game/angle/libGLESv2.dylib ]; then
    src=$(fd -HI -t f '^libGLESv2.dylib$' /Applications 2>/dev/null | head -1)
    [ -z "$src" ] && { echo "no ANGLE found in /Applications (need an Electron/Chromium app)"; exit 1; }
    cp "$(dirname "$src")/libEGL.dylib" "$(dirname "$src")/libGLESv2.dylib" game/angle/
fi
rm -rf "$tmp"
stat -f '%N %z %m' crossyroad/*.apk > game/.prepared # done, for these APKs (package.sh compares)
