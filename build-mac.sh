#!/bin/bash
# Build and sign AnyWin.app; with --install, put it in ~/Applications. --install HOST also adds a server.
# --release makes the one for others: for both kinds of Mac, in build/AnyWin-mac.zip.
set -euo pipefail
cd "$(dirname "$0")"
app=build/AnyWin.app mine=~/Applications/AnyWin.app id=
archs=(arm64) sign="Apple Development"
[[ ${1:-} == --release ]] && archs=(arm64 x86_64) sign="Developer ID Application"
rm -rf "$app" && mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
sed "s/VERSION/$(cat VERSION)/" mac/Info.plist > "$app/Contents/Info.plist"
# Permissions and settings belong to the id: an app that is already installed keeps its own.
if [[ ${1:-} != --release && -d $mine ]]; then
  id=$(plutil -extract CFBundleIdentifier raw "$mine/Contents/Info.plist") && plutil -replace CFBundleIdentifier -string "$id" "$app/Contents/Info.plist"
fi
for a in "${archs[@]}"; do (
  xcrun --sdk macosx clang -O2 -Wall -Wextra -target "$a-apple-macosx14.2" -c shared/net.c -o "build/net-$a.o"
  xcrun --sdk macosx swiftc -swift-version 5 -O -target "$a-apple-macosx14.2" -module-name anywin -import-objc-header shared/net.h -lz \
    -o "build/anywin-$a" mac/*.swift "build/net-$a.o"
) & done
for j in $(jobs -p); do wait "$j"; done
lipo -create "${archs[@]/#/build/anywin-}" -output "$app/Contents/MacOS/anywin"
key=$(security find-identity -v -p codesigning | awk -v k="$sign" '$0 ~ k {print $2; exit}')
codesign -f --options runtime --entitlements mac/anywin.entitlements -s "${key:--}" "$app"
if [[ ${1:-} == --release ]]; then
  rm -f build/AnyWin-mac.zip && ditto -c -k --keepParent "$app" build/AnyWin-mac.zip
  rm -rf "$app"                              # or Spotlight finds two
elif [[ ${1:-} == --install ]]; then
  mkdir -p ~/Applications
  pkill -x anywin && sleep 0.5 || true       # its windows come back when it opens again
  rm -rf "$mine" && cp -R "$app" ~/Applications/
  if [[ -n ${2:-} ]]; then defaults write "$(plutil -extract CFBundleIdentifier raw "$mine/Contents/Info.plist")" host "$2"; fi
  rm -rf "$app"                              # or Spotlight finds two
  echo "Installed."
fi
