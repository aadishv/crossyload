#!/bin/bash
# Build and assemble dist/Crossyload.app (self-contained except for your APKs inside it).
set -e
cd "$(dirname "$0")/.."
tools/fetch_deps.sh # skips what is there; web/build.sh fetches only some of them
stat -f '%N %z %m' crossyroad/*.apk | cmp -s - game/.prepared || tools/prepare_game.sh # other APKs, or it did not finish last time
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DJNIVM_ENABLE_TRACE=OFF >/dev/null
ninja -C build >/dev/null

APP=dist/Crossyload.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks" "$APP/Contents/Resources/game/apk"
cp build/crossyloader "$APP/Contents/MacOS/"
cp -R game/lib game/compat game/angle "$APP/Contents/Resources/game/"
[ -d game/shadercache ] && cp -R game/shadercache "$APP/Contents/Resources/game/"
cp game/firebase.conf "$APP/Contents/Resources/game/" 2>/dev/null || true
for f in game/apk/*.apk; do cp -L "$f" "$APP/Contents/Resources/game/apk/"; done

# bundle SDL3
sdl=$(otool -L build/crossyloader | awk '/libSDL3/{print $1}')
cp -L "$sdl" "$APP/Contents/Frameworks/libSDL3.0.dylib"
chmod u+w "$APP/Contents/Frameworks/libSDL3.0.dylib"
install_name_tool -id @rpath/libSDL3.0.dylib "$APP/Contents/Frameworks/libSDL3.0.dylib"
install_name_tool -change "$sdl" @rpath/libSDL3.0.dylib "$APP/Contents/MacOS/crossyloader"
install_name_tool -add_rpath @executable_path/../Frameworks "$APP/Contents/MacOS/crossyloader" 2>/dev/null || true

# icon from the APK
tmp=$(mktemp -d)
unzip -q -o -j crossyroad/base.apk res/mipmap-xxxhdpi-v4/app_icon.png -d "$tmp"
mkdir "$tmp/AppIcon.iconset"
for s in 16 32 64 128 256 512; do
    sips -s format png -z $s $s "$tmp/app_icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}.png" >/dev/null
    d=$((s * 2)); sips -s format png -z $d $d "$tmp/app_icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$tmp/AppIcon.iconset" -o "$APP/Contents/Resources/AppIcon.icns"
rm -rf "$tmp"

cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>Crossyload</string>
  <key>CFBundleDisplayName</key><string>Crossy Road</string>
  <key>CFBundleIdentifier</key><string>dev.aadish.crossyload</string>
  <key>CFBundleExecutable</key><string>crossyloader</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$(git rev-parse --short HEAD 2>/dev/null || echo dev)</string>
  <key>CFBundleVersion</key><string>$(git rev-list --count HEAD 2>/dev/null || echo 0)</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>LSApplicationCategoryType</key><string>public.app-category.arcade-games</string>
</dict></plist>
PLIST
codesign -s - --force --deep "$APP" 2>/dev/null
echo "built $APP"
