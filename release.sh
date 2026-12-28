#!/bin/bash
# Build what install.sh and the web page download, into build/release. Upload it with the gh command it ends with.
set -euo pipefail
cd "$(dirname "$0")"
v=$(cat VERSION) out=build/release
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home} ANDROID_HOME=${ANDROID_HOME:-/opt/homebrew/share/android-commandlinetools}
rm -rf "$out" && mkdir -p "$out"
./build-mac.sh --release & mac=$!
(cd android && ./gradlew -q assembleRelease -PoldPrefs= -PappId=io.github.alanfortlink.anywin --project-cache-dir "$PWD/../build/gradle") & phone=$!
wait $mac; wait $phone
cp build/AnyWin-mac.zip "$out/"
cp android/app/build/outputs/apk/release/app-release.apk "$out/AnyWin.apk"
COPYFILE_DISABLE=1 tar --uid 0 --gid 0 --uname "" --gname "" --exclude build --exclude .DS_Store --no-xattrs -s ',^,anywin/,' -czf "$out/anywin-linux.tar.gz" linux server shared LICENSE VERSION
(cd "$out" && shasum -a 256 * > SHA256SUMS)
ls -lh "$out"
echo "gh release create v$v --title 'AnyWin $v' $out/*"
