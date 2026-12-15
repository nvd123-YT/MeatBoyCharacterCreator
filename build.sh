#!/bin/sh
# Build MeatBoyCharacterCreator.app (macOS). Needs SDL2 (brew install sdl2,
# or SDL2_PREFIX=/path/to/sdl2-install) and zlib (part of the macOS SDK).
set -e
cd "$(dirname "$0")"
SDL2_PREFIX=${SDL2_PREFIX:-$HOME/Tools/SDL2-install}
[ -d "$SDL2_PREFIX/lib" ] || SDL2_PREFIX=$(brew --prefix sdl2 2>/dev/null || echo /usr/local)
CC=${CC:-clang}
echo "SDL2: $SDL2_PREFIX"
$CC -O2 -Wall -I"$SDL2_PREFIX/include/SDL2" -I. creator.c -o MeatBoyCharacterCreator \
  -L"$SDL2_PREFIX/lib" -lSDL2 -lz \
  -Wl,-rpath,@executable_path/../Frameworks
APP=MeatBoyCharacterCreator.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks"
cp MeatBoyCharacterCreator "$APP/Contents/MacOS/"
cp -L "$SDL2_PREFIX/lib/libSDL2-2.0.0.dylib" "$APP/Contents/Frameworks/" 2>/dev/null \
  || cp -L "$SDL2_PREFIX/lib/libSDL2.dylib" "$APP/Contents/Frameworks/libSDL2-2.0.0.dylib"
cat > "$APP/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key><string>MeatBoyCharacterCreator</string>
	<key>CFBundleDisplayName</key><string>MeatBoyCharacterCreator</string>
	<key>CFBundleIdentifier</key><string>com.remeat.charactercreator</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleExecutable</key><string>MeatBoyCharacterCreator</string>
	<key>LSMinimumSystemVersion</key><string>11.0</string>
	<key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF
# bundle the extractor (setup.py + hactool + zstd) so the creator can
# extract the user's dump itself when no extracted game is found
mkdir -p "$APP/Contents/Resources/tools"
cp tools/setup.py "$APP/Contents/Resources/tools/" 2>/dev/null || echo "warning: tools/setup.py missing (extraction unavailable)"
for t in hactool zstd; do
  if [ -x "tools/$t" ]; then cp "tools/$t" "$APP/Contents/Resources/tools/";
  elif [ -x "$HOME/Projects/ReMeat/tools/$t" ]; then cp "$HOME/Projects/ReMeat/tools/$t" "$APP/Contents/Resources/tools/";
  else echo "warning: $t not bundled (extraction will need it in PATH)"; fi
done
codesign --force --deep -s - "$APP" >/dev/null 2>&1 || true
echo "built: $APP"
