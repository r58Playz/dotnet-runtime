#!/usr/bin/env bash
# Build the mcgen (Minecraft 26.2 world generation) arms: mctick's sources plus wjharness/bench/mcgen/.
#
#   wj bench/mcgen/build [--out DIR] [--stage NAME] [--install] [--no-teavm] [--collect-libs DIR | --libs-dir DIR]
#
# Writes (default DIR = $WJ_STATE/arms/mcgen), as bench/mctick/build.sh does for mctick:
#   DIR/classes/      mctick's src + src-jvm + src-launch and mcgen's src + src-jvm (GenPool: the background executor
#                     on the bench thread)
#   DIR/cp-jvm.txt    DIR/classes ahead of client.jar and the vanilla libraries (HotSpot / CoreCLR arms)
#   DIR/mcgen.jar     ours: the same classes, Main-Class wjbench.mctick.Launch, wjbench/mctick/main.txt naming Mcgen
#   DIR/teavm-full/   TeaVM FULL over mctick's src + src-teavm + mcgen's src + src-teavm (there every executor is
#                     already the one queue) with mctick's PatchClasses; unless --no-teavm
# --install copies mcgen.jar to $IKVMCRAFT/frontend/private/ (what ?bench&jar=mcgen.jar serves).
# --collect-libs DIR copies the stage's vanilla library jars into DIR (flat) and stops; --libs-dir DIR builds the JVM
# class path from the jars in DIR instead of the paths the stage's cp.txt names (needs --no-teavm). For a machine whose
# stage names another user's home (the N100 proxy box, findings M94): collect on a machine that can read them, copy DIR
# over, build there with --libs-dir.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
MCT="$HERE/../mctick"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/mcgen"; STAGE=sa262n; INSTALL=0; TEAVM=1; COLLECT=""; LIBSDIR=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$(wj_abspath "$2"); shift 2 ;;
    --stage) STAGE=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    --no-teavm) TEAVM=0; shift ;;
    --collect-libs) COLLECT=$(wj_abspath "$2"); shift 2 ;;
    --libs-dir) LIBSDIR=$(wj_abspath "$2"); shift 2 ;;
    *) echo "usage: build.sh [--out DIR] [--stage NAME] [--install] [--no-teavm] [--collect-libs DIR | --libs-dir DIR]" >&2; exit 1 ;;
  esac
done
JDK25=$(need JAVA_HOME_25 "Minecraft 26.2's class files are Java 25")
ST="$WJ_STATE/native/$STAGE"
[ -f "$ST/cp.txt" ] && [ -f "$ST/client.jar" ] || { echo "no stage $ST: run wj native/mcstage" >&2; exit 1; }
[ -n "$LIBSDIR" ] && [ $TEAVM = 1 ] && { echo "--libs-dir builds the JVM arms only: add --no-teavm" >&2; exit 1; }
mkdir -p "$OUT"

LIBS=(); REL=()
while IFS= read -r j; do
  case "$j" in
    *"/client.jar"|*/org/lwjgl/*|*-natives-*|*/net/fabricmc/*|*/org/ow2/asm/*) continue ;;
  esac
  REL+=("${j#*/libraries/}")
  [ -n "$LIBSDIR" ] && j="$LIBSDIR/$(basename "$j")"
  [ -f "$j" ] || { echo "class path names a missing jar: $j" >&2; exit 1; }
  LIBS+=("$j")
done < <(tr ':' '\n' < "$ST/cp.txt")
if [ -n "$COLLECT" ]; then
  mkdir -p "$COLLECT"; for j in "${LIBS[@]}"; do cp "$j" "$COLLECT/"; done
  echo "collected ${#LIBS[@]} jars into $COLLECT"; exit 0
fi

# ---- compile
rm -rf "$OUT/classes"; mkdir -p "$OUT/classes"
CP="$ST/client.jar:$(IFS=:; echo "${LIBS[*]}")"
"$JDK25/bin/javac" -g -nowarn -encoding UTF-8 -cp "$CP" -d "$OUT/classes" \
  $(find "$MCT/src" "$MCT/src-jvm" "$MCT/src-launch" "$HERE/src" "$HERE/src-jvm" -name '*.java')
echo "$OUT/classes:$CP" > "$OUT/cp-jvm.txt"

# ---- mcgen.jar (ours)
TMP=$(mktemp -d "$WJ_RUNS/.tmp-mcgen-XXXXXX"); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/jar"
cp -r "$OUT/classes/." "$TMP/jar/"
printf '# 26.2 vanilla server libraries, relative to <ikvmcraft root>/libraries (wjharness/bench/mcgen/build.sh)\n' > "$TMP/jar/wjbench/mctick/classpath.txt"
printf '%s\n' "${REL[@]}" >> "$TMP/jar/wjbench/mctick/classpath.txt"
printf 'wjbench.mctick.Mcgen\n' > "$TMP/jar/wjbench/mctick/main.txt"
printf 'Main-Class: wjbench.mctick.Launch\n' > "$TMP/manifest"
( cd "$TMP/jar" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK25/bin/jar" cfm "$OUT/mcgen.jar" "$TMP/manifest" . )

# ---- TeaVM
if [ $TEAVM = 1 ]; then
  bash "$MCT/build-teavm.sh" --out "$OUT" --stage "$STAGE" --main wjbench.mctick.Mcgen --extra-src "$HERE/src" \
    --extra-src "$HERE/src-teavm"
fi

{
  echo "mcgen built $(isodate) from wjharness/bench/mcgen + bench/mctick ($(git -C "$WJ_HARNESS" rev-parse --short HEAD 2>/dev/null || echo '?'))"
  echo "stage $STAGE: $(grep '^client.jar' "$ST/STAGE.txt" 2>/dev/null || echo "client.jar sha1 $(sha1sum "$ST/client.jar" | cut -d' ' -f1)")"
  echo "mcgen.jar sha256 $(sha256sum "$OUT/mcgen.jar" | cut -d' ' -f1)"
  [ -f "$OUT/teavm-full/wasm/mctick.wasm" ] && echo "teavm-full/wasm/mctick.wasm $(fsize "$OUT/teavm-full/wasm/mctick.wasm") B"
  true
} | tee "$OUT/BUILD.txt"

if [ $INSTALL = 1 ]; then
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/mcgen.jar" "$(need IKVMCRAFT)/frontend/private/mcgen.jar" && echo "installed $IKVMCRAFT/frontend/private/mcgen.jar"
fi
