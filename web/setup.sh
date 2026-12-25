#!/bin/bash
# What a build needs besides the code: toolchain and sources in deps/, the game's libraries in work/. Quick when it is all there.
set -e
cd "$(dirname "$0")/.."; . web/env.sh
for t in git curl unzip python3 ninja node cargo; do command -v $t >/dev/null || { echo "$t is needed and missing"; exit 1; }; done
[ -f crossyroad/base.apk ] && [ -f crossyroad/split_config.arm64_v8a.apk ] || { echo "put base.apk and split_config.arm64_v8a.apk into crossyroad/ first"; exit 1; }
deps() {
    set -e; mkdir -p deps
    if [ ! -x deps/emsdk/upstream/bin/clang ]; then # only its clang/lld are used
        [ -d deps/emsdk ] || git clone -q --depth 1 https://github.com/emscripten-core/emsdk deps/emsdk
        deps/emsdk/emsdk install 7.0.5
    fi
    if ! ls -d deps/ndk/android-ndk-* >/dev/null 2>&1; then # only the arm64 sysroot and runtime archives are used
        curl -sS -L -o deps/ndk.zip https://dl.google.com/android/repository/android-ndk-r27d-linux.zip
        rm -rf deps/ndk.tmp; unzip -q -o deps/ndk.zip 'android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/sysroot/*' 'android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/lib/clang/*' -d deps/ndk.tmp; mv deps/ndk.tmp deps/ndk; rm deps/ndk.zip
    fi
    [ -d deps/zlib ] || { rm -rf deps/zlib.tmp; git clone -q --depth 1 --branch v1.3.1 https://github.com/madler/zlib deps/zlib.tmp; mv deps/zlib.tmp deps/zlib; }
    if [ ! -d deps/libjnivm ]; then
        rm -rf deps/libjnivm.tmp; git clone -q https://github.com/ChristopherHX/libjnivm deps/libjnivm.tmp
        git -C deps/libjnivm.tmp checkout -q f24b98c198fcc5c59a68d1efadd3f5791eb01c2e
        mv deps/libjnivm.tmp deps/libjnivm
    fi
    if ! cmp -s patches/libjnivm.patch deps/libjnivm/.git/crossyload.patch; then # new clone, or our patch has changed
        git -C deps/libjnivm checkout -q -- .
        git -C deps/libjnivm apply < patches/libjnivm.patch
        cp patches/libjnivm.patch deps/libjnivm/.git/crossyload.patch
    fi
}
locked deps deps
mkdir -p work/lib work/plib work/out work/www-data
for l in libil2cpp libunity libmain libunitycoherencenative; do [ work/lib/$l.so -nt crossyroad/split_config.arm64_v8a.apk ] || { unzip -q -o -j crossyroad/split_config.arm64_v8a.apk lib/arm64-v8a/$l.so -d work/lib; touch work/lib/$l.so; }; done
[ work/plib/libunity.so -nt web/patch_lib.py ] && [ work/plib/libunity.so -nt work/lib/libunity.so ] || python3 web/patch_lib.py work/lib/libunity.so work/plib/libunity.so
python3 web/runtime/gen_gl.py
# the translator
if [ -n "$CROSSYLOAD_SHARED" ]; then
    x=$CROSSYLOAD_SHARED/cache/xlate-$(cat web/xlate/Cargo.* web/xlate/src/*.rs | sha -)
    [ -x $x ] || { (cd web/xlate && cargo build --release -q); cp web/xlate/target/release/xlate $x.$$; mv $x.$$ $x; }
    mkdir -p web/xlate/target/release; cmp -s $x web/xlate/target/release/xlate || cp $x web/xlate/target/release/xlate
else (cd web/xlate && cargo build --release -q); fi
