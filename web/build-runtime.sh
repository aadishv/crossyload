#!/bin/bash
# Compile the runtime (fake Android layer + bionic) into a static arm64 ELF at a fixed address.
set -e
cd "$(dirname "$0")/.."
R=$PWD; B=$R/deps/emsdk/upstream/bin; O=$R/work/obj; mkdir -p $O $R/work/sys
S=$(echo $R/deps/ndk/android-ndk-*/toolchains/llvm/prebuilt/*); A=$S/sysroot/usr/lib/aarch64-linux-android; CR=$(echo $S/lib/clang/*/lib/linux)
if [ ! -f work/sys/libunwind.a ]; then for f in $A/libc.a $A/libm.a $A/libc++_static.a $A/libc++abi.a $A/30/crtbegin_static.o $A/30/crtend_android.o $CR/libclang_rt.builtins-aarch64-android.a $CR/aarch64/libunwind.a; do $B/llvm-objcopy --strip-debug $f work/sys/$(basename $f); done; fi
[ -e work/ld.lld ] || ln -sf $B/lld work/ld.lld
F="--target=aarch64-linux-android30 --sysroot=$S/sysroot -O2 -fno-pic -ffixed-x18 -fno-stack-protector -mno-outline-atomics -march=armv8-a+nosimd+simd -funwind-tables -ffunction-sections -DCROSSY_WEB -w"
CXX="$F -include web/runtime/include/compat.h -std=c++17 -stdlib=libc++ -fno-delete-null-pointer-checks -fignore-exceptions -Iweb/runtime -Iweb/runtime/include -Iloader -Ideps/libjnivm/include -Ideps/libjnivm/src -Ideps/zlib -DEnableJNIVMGC -DJNI_DEBUG -DJNIVM_FAKE_JNI_SYNTAX=0"
# keep every libc symbol the game imports
$B/llvm-nm -D --undefined-only work/lib/*.so 2>/dev/null | awk '/@LIBC/{sub(/@.*/,"",$NF); print "-u " $NF}' | sort -u > $O/keep.rsp
if command -v ccache >/dev/null; then CC="ccache "; export CCACHE_BASEDIR=$R CCACHE_NOHASHDIR=1; [ -z "$CROSSYLOAD_SHARED" ] || export CCACHE_DIR=$CROSSYLOAD_SHARED/cache/ccache; fi
cat > $O/build.ninja <<N
builddir = work/obj
rule cc
  command = $CC$B/clang $F -MMD -MF \$out.d -Ideps/zlib -Iweb/runtime -DHAVE_UNISTD_H -c \$in -o \$out
  depfile = \$out.d
rule cxx
  command = $CC$B/clang++ $CXX -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
rule link
  command = work/ld.lld -static -z muldefs --eh-frame-hdr --image-base=0x400000 -z max-page-size=4096 @work/obj/keep.rsp -u __android_log_write -u ptrace -o \$out work/sys/crtbegin_static.o \$in --start-group work/sys/libc++_static.a work/sys/libc++abi.a work/sys/libunwind.a work/sys/libc.a work/sys/libm.a work/sys/libclang_rt.builtins-aarch64-android.a --end-group work/sys/crtend_android.o
N
objs=
add() { o=work/obj/$(echo $2 | tr / _).o; echo "build $o: $1 $2" >> $O/build.ninja; objs="$objs $o"; }
add cc web/runtime/replace.S; add cc web/runtime/pages.c
for f in sys linker main_web gl_web audio_web http_web misc eh; do add cxx web/runtime/$f.cpp; done
for f in jni_unity jni_android jni_runtime android_libs audio il2cpp_patches remote_config zip; do add cxx loader/$f.cpp; done
for f in internal/array internal/bytebuffer internal/field internal/method internal/string internal/stringUtil internal/findclass internal/jValuesfromValist internal/skipJNIType env method vm object internal/codegen/class internal/codegen/field internal/codegen/method internal/codegen/namespace internal/codegen/parseJNIType internal/codegen/vm; do add cxx deps/libjnivm/src/jnivm/$f.cpp; done
for f in adler32 crc32 inflate inffast inftrees zutil deflate trees; do add cc deps/zlib/$f.c; done
echo "build work/runtime.elf: link $objs" >> $O/build.ninja
ninja -f $O/build.ninja work/runtime.elf
