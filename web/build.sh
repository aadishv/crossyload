#!/bin/bash
# Build the web version from your own APKs in crossyroad/. Everything generated stays in deps/ and work/ (gitignored).
# usage: build.sh [brotli quality, 0 = don't compress: enough for localhost]
# Needs: git, curl, unzip, python3, ninja, node, cargo. Works on arm64/x86-64 Linux and macOS.
set -e -o pipefail
cd "$(dirname "$0")/.."; . web/env.sh
web/setup.sh
grep -q "$(sha work/lib/libil2cpp.so)" web/patches.txt || { echo "web/patches.txt was made for another game version. On arm64 Linux run web/all.sh to regenerate it."; exit 1; }
web/build-runtime.sh
web/translate.sh
python3 web/firebase_conf.py crossyroad/base.apk > work/www-data/firebase.conf
node web/pack.mjs "${1:-9}"
echo "done. run: node web/serve.mjs   then open http://localhost:8080"
