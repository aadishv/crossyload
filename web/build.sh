#!/bin/bash
# Build the web version from your own APKs in crossyroad/. Everything generated stays in deps/ and work/ (gitignored).
# Needs: git, curl, unzip, python3, ninja, node, cargo. Works on arm64/x86-64 Linux and macOS.
set -e
cd "$(dirname "$0")/.."
[ -f crossyroad/base.apk ] && [ -f crossyroad/split_config.arm64_v8a.apk ] || { echo "put base.apk and split_config.arm64_v8a.apk into crossyroad/ first"; exit 1; }
mkdir -p deps work/lib work/plib work/out
if [ ! -x deps/emsdk/upstream/bin/clang ]; then # only its clang/lld are used
    [ -d deps/emsdk ] || git clone -q --depth 1 https://github.com/emscripten-core/emsdk deps/emsdk
    deps/emsdk/emsdk install 7.0.5
fi
if ! ls -d deps/ndk/android-ndk-* >/dev/null 2>&1; then # only the arm64 sysroot and runtime archives are used
    curl -L -o deps/ndk.zip https://dl.google.com/android/repository/android-ndk-r27d-linux.zip
    unzip -q -o deps/ndk.zip 'android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/sysroot/*' 'android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/lib/clang/*' -d deps/ndk; rm deps/ndk.zip
fi
[ -d deps/zlib ] || git clone -q --depth 1 --branch v1.3.1 https://github.com/madler/zlib deps/zlib
if [ ! -d deps/libjnivm ]; then
    git clone -q https://github.com/ChristopherHX/libjnivm deps/libjnivm
    git -C deps/libjnivm checkout -q f24b98c198fcc5c59a68d1efadd3f5791eb01c2e
    git -C deps/libjnivm apply ../../patches/libjnivm.patch
fi
for l in libil2cpp libunity libmain libunitycoherencenative; do unzip -q -o -j crossyroad/split_config.arm64_v8a.apk lib/arm64-v8a/$l.so -d work/lib; done
sum=$( (sha256sum work/lib/libil2cpp.so 2>/dev/null || shasum -a 256 work/lib/libil2cpp.so) | cut -c1-64)
grep -q "$sum" web/patches.txt || { echo "web/patches.txt was made for another game version. On arm64 Linux run web/all.sh to regenerate it."; exit 1; }
python3 web/patch_lib.py work/lib/libunity.so work/plib/libunity.so
python3 web/runtime/gen_gl.py
(cd web/xlate && cargo build --release -q)
web/build-runtime.sh
web/link.sh --patches web/patches.txt | grep -E 'translated|wrote|ahead'
mkdir -p work/www-data; python3 web/firebase_conf.py crossyroad/base.apk > work/www-data/firebase.conf
node web/pack.mjs "${1:-9}"
echo "done. run: node web/serve.mjs   then open http://localhost:8080"
