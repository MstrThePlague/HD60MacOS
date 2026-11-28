#!/bin/zsh
# Builds HD60Probe.app unsigned, then signs the dext and app with the local
# Apple Development identity and the entitlements in Driver/ and App/.
# Without Apple-issued DriverKit profiles this only loads with SIP and AMFI
# relaxed (see SETUP.md).
set -euo pipefail
cd "$(dirname "$0")"

IDENTITY="${IDENTITY:-Apple Development}"
CONFIG="${CONFIG:-Release}"
# Outside ~/Documents: iCloud's File Provider re-tags bundles there with
# FinderInfo xattrs, which codesign refuses.
DD="$HOME/Library/Developer/HD60Probe"
APP="$DD/Build/Products/$CONFIG/HD60Probe.app"
DEXT="$APP/Contents/Library/SystemExtensions/io.github.mstrtheplague.HD60Probe.Driver.dext"

xcodegen generate --quiet
rm -rf "$APP"      # never sign a stale product from an earlier build
LOGF=$(mktemp)
if ! xcodebuild -project HD60Probe.xcodeproj -scheme HD60Probe -configuration "$CONFIG" \
  -derivedDataPath "$DD" CODE_SIGNING_ALLOWED=NO ENABLE_DEBUG_DYLIB=NO build >"$LOGF" 2>&1; then
  grep -E "error:" "$LOGF" | sort -u
  echo "BUILD FAILED"; exit 1
fi
grep -E "warning:" "$LOGF" | grep -E "\.(cpp|iig|swift):" | sort -u || true
echo "BUILD SUCCEEDED"

[[ -d "$DEXT" ]] || { echo "build failed: $DEXT missing"; exit 1; }

# codesign rejects Finder/provenance xattrs ("detritus not allowed").
xattr -cr "$APP"

codesign --force --sign "$IDENTITY" --entitlements Driver/Driver.entitlements \
  --timestamp=none "$DEXT"
codesign --force --sign "$IDENTITY" --entitlements App/App.entitlements \
  --options runtime --timestamp=none "$APP"

codesign --verify --deep --strict "$APP" && echo "signed: $APP"

# Viewer tool (command line): builds next to the app and is signed with the user-client entitlement.
TOOL="$DD/hd60view"
swiftc -O Tool/hd60view.swift -o "$TOOL" -framework IOKit \
  || { echo "TOOL BUILD FAILED"; exit 1; }
xattr -cr "$TOOL"
codesign --force --sign "$IDENTITY" --entitlements Tool/Tool.entitlements --timestamp=none "$TOOL"
echo "tool: $TOOL"

PLAYER="$DD/hd60player"
swiftc -O -swift-version 5 Tool/hd60player.swift -o "$PLAYER" -framework AppKit -framework AVFoundation \
  -framework CoreMedia -framework IOKit || { echo "PLAYER BUILD FAILED"; exit 1; }
xattr -cr "$PLAYER"
codesign --force --sign "$IDENTITY" --entitlements Tool/Tool.entitlements --timestamp=none "$PLAYER"
echo "player: $PLAYER"

# Double-clickable player app
PAPP="$DD/HD60 Player.app"
rm -rf "$PAPP"; mkdir -p "$PAPP/Contents/MacOS" "$PAPP/Contents/Resources"
cp "$PLAYER" "$PAPP/Contents/MacOS/hd60player"
cp Icons/HD60Player.icns "$PAPP/Contents/Resources/HD60Player.icns"
cat > "$PAPP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>hd60player</string>
<key>CFBundleIdentifier</key><string>io.github.mstrtheplague.HD60Player</string>
<key>CFBundleName</key><string>HD60 Player</string>
<key>CFBundleIconFile</key><string>HD60Player</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.1</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSMinimumSystemVersion</key><string>26.0</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
PLIST
xattr -cr "$PAPP"
codesign --force --sign "$IDENTITY" --entitlements Tool/Tool.entitlements --timestamp=none "$PAPP"
echo "app: $PAPP"
