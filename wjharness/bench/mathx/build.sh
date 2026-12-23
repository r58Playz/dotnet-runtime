#!/usr/bin/env bash
# Build the edge-value check for IKVM_MATH_INTRINSICS (src/Mathx.java's header).
#
#   wj bench/mathx/build [--out DIR] [--install]
#
# Writes DIR/mathx.jar (default DIR = $WJ_STATE/arms/mathx; class files 55, Java 11). Run it on ours with
#   wj j2d/run ours <dir> --jar mathx.jar --no-perf --no-attr --window-batches 1,20 --timeout 900
# and on HotSpot with `java -jar mathx.jar`: the checksum must equal HotSpot's, and `[mathx] ... differing from the first: 0`.
# --install copies the jar to $IKVMCRAFT/frontend/private/mathx.jar.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/mathx"; INSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    *) echo "usage: build.sh [--out DIR] [--install]" >&2; exit 1 ;;
  esac
done
JDK=$(need JAVA_HOME_21 "javac --release 11 builds the jar")
mkdir -p "$OUT"
TMP=$(mktemp -d "$WJ_RUNS/.tmp-mathx-XXXXXX" 2>/dev/null || { mkdir -p "$WJ_RUNS"; mktemp -d "$WJ_RUNS/.tmp-mathx-XXXXXX"; })
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/classes"
"$JDK/bin/javac" --release 11 -nowarn -encoding UTF-8 -d "$TMP/classes" "$HERE/src/Mathx.java"
printf 'Main-Class: Mathx\n' > "$TMP/manifest"
( cd "$TMP/classes" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK/bin/jar" cfm "$OUT/mathx.jar" "$TMP/manifest" . )
echo "mathx.jar sha256 $(sha256sum "$OUT/mathx.jar" | cut -d' ' -f1)"
if [ $INSTALL = 1 ]; then
  APP=$(need IKVMCRAFT "--install copies the jar to the app's public/")
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/mathx.jar" "$APP/frontend/private/mathx.jar"
  echo "installed $APP/frontend/private/mathx.jar"
fi
