#!/usr/bin/env bash
# Build the MONO_WASM_JIT_OSR positive control (on-stack replacement: loop tier-ups).
#
#   wj bench/osr/build [--out DIR] [--install]
#
# Writes (default DIR = $WJ_STATE/arms/osr):
#   DIR/osrtest.jar    src/OsrTest.java (class files 52) + osrcs.dll (cs/, a C# library with a Main) as a resource.
#                      Main-Class OsrTest; its [bench] lines follow IkvmBenchmarkStarter's, so
#                        wj j2d/run ours <dir> --jar osrtest.jar --no-perf --no-attr --dumps --window-batches 1,13
#                      drives it. Every phase is a loop whose activation outlives a tier change: methods entered once
#                      (interpreter -> JIT at a tier-0 patchpoint), methods warmed to tier 1 and then called long (tier
#                      1 -> tier 2), loops inside try / catch / finally. The last phase writes osrcs.dll to the app's
#                      file system and runs it with AppDomain.ExecuteAssembly (IKVM's Java reflection over
#                      cli.System.Reflection.Assembly / cli.System.Type fails: publishing their members makes an array of
#                      a byref-like type), whose Main prints [osr-cs] RunN = <result> for generic C# loop shapes.
#   DIR/expected.txt   the reference: osrcs.dll's [osr-cs] lines on the host's CoreCLR and the jar's checksum on HotSpot.
#                      A run passes when its checksum and every [osr-cs] line equal these; read [wasm-jit osr] for the
#                      transfers (interp / tier-1 entered) and the refusals.
# --install copies osrtest.jar to $IKVMCRAFT/frontend/private/osrtest.jar.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/osr"; INSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    *) echo "usage: build.sh [--out DIR] [--install]" >&2; exit 1 ;;
  esac
done
JDK=$(need JAVA_HOME_21 "javac --release 8 builds the jar and HotSpot gives the reference checksum")
command -v dotnet >/dev/null || { echo "build.sh: no dotnet on PATH (the C# phase needs an SDK that targets net11.0)" >&2; exit 1; }
mkdir -p "$OUT"
TMP=$(mktemp -d "$WJ_RUNS/.tmp-osr-XXXXXX" 2>/dev/null || { mkdir -p "$WJ_RUNS"; mktemp -d "$WJ_RUNS/.tmp-osr-XXXXXX"; })
trap 'rm -rf "$TMP"' EXIT

# ---- osrcs.dll (cs/ carries empty Directory.Build.* so the runtime repo's settings do not apply)
cp -r "$HERE/cs" "$TMP/cs"
( cd "$TMP/cs" && dotnet build --disable-build-servers -c Release -o "$TMP/cs/out" >"$TMP/cs.log" 2>&1 ) || { tail -20 "$TMP/cs.log" >&2; exit 1; }

# ---- osrtest.jar
mkdir -p "$TMP/classes"
"$JDK/bin/javac" --release 8 -nowarn -encoding UTF-8 -d "$TMP/classes" "$HERE/src/OsrTest.java"
cp "$TMP/cs/out/osrcs.dll" "$TMP/classes/"
printf 'Main-Class: OsrTest\n' > "$TMP/manifest"
( cd "$TMP/classes" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK/bin/jar" cfm "$OUT/osrtest.jar" "$TMP/manifest" . )

# ---- the reference
{ dotnet "$TMP/cs/out/osrcs.dll"; "$JDK/bin/java" -jar "$OUT/osrtest.jar" | grep '^\[bench\] checksum'; } > "$OUT/expected.txt"
echo "osrtest.jar sha256 $(sha256sum "$OUT/osrtest.jar" | cut -d' ' -f1)"; cat "$OUT/expected.txt"
if [ $INSTALL = 1 ]; then
  APP=$(need IKVMCRAFT "--install copies the jar to the app's public/")
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/osrtest.jar" "$APP/frontend/private/osrtest.jar"
  echo "installed $APP/frontend/private/osrtest.jar"
fi
