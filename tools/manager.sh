#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Liberoxs Manager (app/Manager.swift): build/Liberoxs Manager.app. It starts tools/liberoxs of this folder, wherever it is moved itself.
set -e
cd "$(dirname "$0")/.."
here=$(pwd)
[ -d build/liberoxs.app ] || tools/viewer.sh
new="build/manager.$$.app"
mkdir -p "$new/Contents/MacOS" "$new/Contents/Resources"
trap 'rm -rf "$new"' EXIT
swiftc -O -swift-version 5 -parse-as-library -target arm64-apple-macos14.0 -o "$new/Contents/MacOS/manager" app/Manager.swift
cp build/liberoxs.app/Contents/Resources/liberoxs.icns "$new/Contents/Resources/"
cat > "$new/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
	<key>NSMicrophoneUsageDescription</key><string>Windows programs that record are given what the Mac’s microphone hears.</string>
	<key>CFBundleName</key><string>Liberoxs Manager</string>
	<key>CFBundleIdentifier</key><string>io.github.haydencheers.liberoxs.manager</string>
	<key>CFBundleExecutable</key><string>manager</string>
	<key>CFBundleIconFile</key><string>liberoxs</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleShortVersionString</key><string>0.1</string>
	<key>LSMinimumSystemVersion</key><string>14.0</string>
	<key>NSHumanReadableCopyright</key><string>GPL-3.0-or-later. Runs LiberNT; not affiliated with it.</string>
	<key>NSHighResolutionCapable</key><true/>
</dict></plist>
P
plutil -insert LiberoxsStarter -string "$here/tools/liberoxs" "$new/Contents/Info.plist"
codesign --sign - --force "$new" 2>/dev/null
rm -rf "build/Liberoxs Manager.app"
mv "$new" "build/Liberoxs Manager.app"
