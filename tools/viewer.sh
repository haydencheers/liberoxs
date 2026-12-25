#!/bin/sh
# The Mac window of Windows' screen (host/lxview.m), as an app: the Dock and the menu bar
# show its name and icon. build/liberoxs.app; kstart starts what is in it.
set -e
cd "$(dirname "$0")/.."
new=build/liberoxs.app.$$
mkdir -p "$new/Contents/MacOS" "$new/Contents/Resources"
cc -O2 -Wall -fobjc-arc -o "$new/Contents/MacOS/liberoxs" host/lxview.m -framework Cocoa -framework QuartzCore -framework Carbon -framework ImageIO
cat > "$new/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
	<key>NSMicrophoneUsageDescription</key><string>Windows programs that record are given what the Mac’s microphone hears.</string>
	<key>CFBundleName</key><string>liberoxs</string>
	<key>CFBundleIdentifier</key><string>io.github.haydencheers.liberoxs.screen</string>
	<key>CFBundleExecutable</key><string>liberoxs</string>
	<key>CFBundleIconFile</key><string>liberoxs</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleShortVersionString</key><string>0.1</string>
	<key>NSHumanReadableCopyright</key><string>GPL-3.0-or-later. Runs LiberNT; not affiliated with it.</string>
	<key>NSHighResolutionCapable</key><true/>
	<key>LSUIElement</key><false/>
	<key>CFBundleDocumentTypes</key><array><dict>
		<key>CFBundleTypeName</key><string>File</string>
		<key>CFBundleTypeRole</key><string>Editor</string>
		<key>LSHandlerRank</key><string>None</string>
		<key>LSItemContentTypes</key><array><string>public.data</string><string>public.folder</string></array>
	</dict></array>
</dict></plist>
P
mkdir "$new/liberoxs.iconset"
"$new/Contents/MacOS/liberoxs" icon "$new/liberoxs.iconset"
iconutil -c icns -o "$new/Contents/Resources/liberoxs.icns" "$new/liberoxs.iconset"
rm -r "$new/liberoxs.iconset"
codesign --sign - --force "$new" 2>/dev/null
# the programs' apps are copies of it. Those the user can start may be in the Dock: they stay, with the new program in them
for app in "${LIBEROXS_HOME:-$HOME/.liberoxs}"/programs/*/*.app; do
	[ -d "$app" ] || continue
	if grep -q LiberoxsStarter "$app/Contents/Info.plist" 2>/dev/null; then
		cp "$new/Contents/MacOS/liberoxs" "$app/Contents/MacOS/new"
		mv "$app/Contents/MacOS/new" "$app/Contents/MacOS/liberoxs"
		# macOS asks for the microphone only for an app that says why it wants it
		plutil -replace NSMicrophoneUsageDescription -string "$(plutil -extract NSMicrophoneUsageDescription raw "$new/Contents/Info.plist")" "$app/Contents/Info.plist"
		codesign --sign - --force "$app" 2>/dev/null
	else rm -rf "$(dirname "$app")"; fi
done
rm -rf build/liberoxs.app
mv "$new" build/liberoxs.app
