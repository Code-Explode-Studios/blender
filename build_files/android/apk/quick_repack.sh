#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Reassemble a verified Lite APK without compiling its native engine.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
# APK-only builds do not need the NDK or the host C/C++ toolchain.
export ANDROID_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
export JAVA_HOME="${JAVA_HOME:-/usr/lib/jvm/java-17-openjdk-amd64}"
export ANDROID_API="${ANDROID_API:-31}"
export ANDROID_TARGET_API="${ANDROID_TARGET_API:-34}"
BASE_APK="$(realpath "$1")"
BUILD_BASE="$(realpath -m "$2")"
STAGE="$BUILD_BASE/quick-stage"
JNI="$STAGE/lib/arm64-v8a"
ASSETS="$STAGE/assets"
OUT="$STAGE/blender-lite.apk"
BT="$ANDROID_HOME/build-tools/35.0.1"
ANDROID_JAR="$ANDROID_HOME/platforms/android-35/android.jar"
test -f "$BASE_APK"
test -x "$BT/aapt2"
test -x "$BT/d8"
test -x "$BT/zipalign"
test -x "$BT/apksigner"
test -x "$JAVA_HOME/bin/javac"
test -f "$ANDROID_JAR"
# Refuse a stale staging directory rather than reusing obsolete dex/resources.
if [ -e "$STAGE" ]; then
  echo "[quick] staging already exists: $STAGE" >&2
  exit 1
fi
mkdir -p "$STAGE"
"$BT/apksigner" verify "$BASE_APK"
# Only copy the existing native libraries and assets, never its old dex or signature.
python3 - "$BASE_APK" "$STAGE" <<'PY'
import sys, zipfile, pathlib, shutil
with zipfile.ZipFile(sys.argv[1]) as apk:
    seen = set()
    for entry in apk.infolist():
        name = entry.filename
        if entry.is_dir() or not name.startswith(("lib/arm64-v8a/", "assets/")):
            continue
        if name in seen or ".." in pathlib.PurePosixPath(name).parts or chr(92) in name:
            raise SystemExit("unsafe or duplicate APK member: " + name)
        seen.add(name)
        dest = pathlib.Path(sys.argv[2]) / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        with apk.open(entry) as src, dest.open("wb") as dst:
            shutil.copyfileobj(src, dst)
    for required in ("lib/arm64-v8a/libblender.so", "lib/arm64-v8a/libc++_shared.so", "assets/blender_runtime.zip"):
        if required not in seen:
            raise SystemExit("Missing required member: " + required)
PY
# Share the existing full-build Java/resource/signing implementation.
# This marker is the boundary after native staging in package.sh; fail closed
# if upstream moves it. No native staging or compilation is executed here.
test "$(grep -Fxc 'echo "[apk] compiling BlenderActivity"' "$SCRIPT_DIR/package.sh")" = 1
sed -n '/^echo "\[apk\] compiling BlenderActivity"$/,$p' "$SCRIPT_DIR/package.sh" > "$STAGE/assemble.sh"
test -s "$STAGE/assemble.sh"
bash -n "$STAGE/assemble.sh"
source "$STAGE/assemble.sh"
# Require byte-identical native libraries and runtime data, independent of ZIP
# compression and timestamps. Never publish an accidentally incomplete APK.
python3 - "$BASE_APK" "$OUT" <<'PY'
import sys, zipfile, hashlib
def payload(path):
    with zipfile.ZipFile(path) as apk:
        result = {}
        for entry in apk.infolist():
            if entry.is_dir() or not entry.filename.startswith(("lib/", "assets/")):
                continue
            if entry.filename in result:
                raise SystemExit("Duplicate payload member: " + entry.filename)
            with apk.open(entry) as f:
                result[entry.filename] = hashlib.file_digest(f, "sha256").hexdigest()
        return result
if payload(sys.argv[1]) != payload(sys.argv[2]):
    raise SystemExit("Quick build changed native libraries or runtime assets")
print("Verified: all native libraries and runtime assets unchanged")
PY
"$BT/apksigner" verify "$OUT"
