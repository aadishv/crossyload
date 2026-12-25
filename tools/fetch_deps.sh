#!/bin/bash
# Clone pinned dependencies into deps/ and apply our patches.
set -e
cd "$(dirname "$0")/.."
mkdir -p deps
clone() { # name url commit [submodules]
    [ -d "deps/$1/.git" ] && return
    rm -rf deps/clone.tmp; git clone -q "$2" deps/clone.tmp
    git -C deps/clone.tmp checkout -q "$3"
    [ -z "$4" ] || git -C deps/clone.tmp submodule update --init --depth 1 -q
    mv deps/clone.tmp "deps/$1" # only complete ones count as there
}
clone mcpelauncher-linker https://github.com/minecraft-linux/mcpelauncher-linker 1ac3ea6c1cf4f73a84d73f0bff510fba94a7d0f2 sub
clone libc-shim https://github.com/minecraft-linux/libc-shim 72cb73d04def8b030ca5ca11f7916a6bc14a7286
clone libjnivm https://github.com/ChristopherHX/libjnivm f24b98c198fcc5c59a68d1efadd3f5791eb01c2e
clone logger https://github.com/minecraft-linux/logger 6cd91de7228bb41f29efa6b0da0ec60ccb56397a
clone epoll-shim https://github.com/minecraft-linux/epoll-shim 88650b21c97a6fffdffdc88545c178a2e690466f
clone osx-elf-header https://github.com/minecraft-linux/osx-elf-header c08b775e59f84f6dec0afc143cac70d1b454116c
clone minecraft-imported-symbols https://github.com/minecraft-linux/minecraft-imported-symbols 05e670dd609195a9bb3f150aaf1a065b84787316
clone mcpelauncher-mac-bin https://github.com/minecraft-linux/mcpelauncher-mac-bin 24794e34aaf11130022e915d0986e6116877cac4
if ! cmp -s patches/libjnivm.patch deps/libjnivm/.git/crossyload.patch; then # new clone, or our patch has changed
    git -C deps/libjnivm checkout -q -- .
    git -C deps/libjnivm apply < patches/libjnivm.patch
    cp patches/libjnivm.patch deps/libjnivm/.git/crossyload.patch
fi
echo "deps ready"
