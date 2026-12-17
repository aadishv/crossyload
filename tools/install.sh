#!/bin/bash
# Package and install to ~/Applications/Crossyload.app (swap atomically).
set -e
cd "$(dirname "$0")/.."
# one install at a time (the post-commit hook may race a manual run)
lock=/tmp/crossyload-install.lock
until mkdir "$lock" 2>/dev/null; do sleep 1; done
trap 'rmdir "$lock"' EXIT
tools/package.sh
mkdir -p ~/Applications
rm -rf ~/Applications/.Crossyload.app.new
cp -R dist/Crossyload.app ~/Applications/.Crossyload.app.new
rm -rf ~/Applications/Crossyload.app
mv ~/Applications/.Crossyload.app.new ~/Applications/Crossyload.app
echo "installed ~/Applications/Crossyload.app ($(git rev-parse --short HEAD 2>/dev/null))"
