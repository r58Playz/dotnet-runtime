#!/usr/bin/env bash
# Build the volatile store-buffer litmus (src/Vsb.java's header has the tests).
#
#   wj bench/vsb/build [--out DIR] [--install]
#
# Writes DIR/vsb.jar (default DIR = $WJ_STATE/arms/vsb; class files 55, Java 11: VarHandle). Run it on ours with
#   wj j2d/run ours <dir> --jar vsb.jar --no-perf --no-attr --window-batches 1,10 --timeout 900
# and on HotSpot with `java -jar vsb.jar`: `[vsb] total` must read 0 forbidden for both tests, and the checksum is 0.
# --install copies the jar to $IKVMCRAFT/frontend/private/vsb.jar.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/vsb"; INSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    *) echo "usage: build.sh [--out DIR] [--install]" >&2; exit 1 ;;
  esac
done
JDK=$(need JAVA_HOME_21 "javac --release 11 builds the jar")
mkdir -p "$OUT"
TMP=$(mktemp -d "$WJ_RUNS/.tmp-vsb-XXXXXX" 2>/dev/null || { mkdir -p "$WJ_RUNS"; mktemp -d "$WJ_RUNS/.tmp-vsb-XXXXXX"; })
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/classes"
"$JDK/bin/javac" --release 11 -nowarn -encoding UTF-8 -d "$TMP/classes" "$HERE/src/Vsb.java"
printf 'Main-Class: Vsb\n' > "$TMP/manifest"
( cd "$TMP/classes" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK/bin/jar" cfm "$OUT/vsb.jar" "$TMP/manifest" . )
echo "vsb.jar sha256 $(sha256sum "$OUT/vsb.jar" | cut -d' ' -f1)"
if [ $INSTALL = 1 ]; then
  APP=$(need IKVMCRAFT "--install copies the jar to the app's public/")
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/vsb.jar" "$APP/frontend/private/vsb.jar"
  echo "installed $APP/frontend/private/vsb.jar"
fi
