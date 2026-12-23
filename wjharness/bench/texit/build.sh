#!/usr/bin/env bash
# Build the thread-exit stress (src/TExit.java's header has what to read).
#
#   wj bench/texit/build [--out DIR] [--install]
#
# Writes DIR/texit.jar (default DIR = $WJ_STATE/arms/texit; class files 55, Java 11). Run it on ours with
#   wj j2d/run ours <dir> --jar texit.jar --no-perf --no-attr --window-batches 1,10 --timeout 900
# and on HotSpot with `java -jar texit.jar`: the log must hold no `Cannot transition thread` line, and the checksum must equal HotSpot's.
# --install copies the jar to $IKVMCRAFT/frontend/private/texit.jar.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/texit"; INSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    *) echo "usage: build.sh [--out DIR] [--install]" >&2; exit 1 ;;
  esac
done
JDK=$(need JAVA_HOME_21 "javac --release 11 builds the jar")
mkdir -p "$OUT"
TMP=$(mktemp -d "$WJ_RUNS/.tmp-texit-XXXXXX" 2>/dev/null || { mkdir -p "$WJ_RUNS"; mktemp -d "$WJ_RUNS/.tmp-texit-XXXXXX"; })
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/classes"
"$JDK/bin/javac" --release 11 -nowarn -encoding UTF-8 -d "$TMP/classes" "$HERE/src/TExit.java"
printf 'Main-Class: TExit\n' > "$TMP/manifest"
( cd "$TMP/classes" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK/bin/jar" cfm "$OUT/texit.jar" "$TMP/manifest" . )
echo "texit.jar sha256 $(sha256sum "$OUT/texit.jar" | cut -d' ' -f1)"
if [ $INSTALL = 1 ]; then
  APP=$(need IKVMCRAFT "--install copies the jar to the app's public/")
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/texit.jar" "$APP/frontend/private/texit.jar"
  echo "installed $APP/frontend/private/texit.jar"
fi
