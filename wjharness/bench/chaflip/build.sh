#!/usr/bin/env bash
# Build the late-flip litmus for CHA (src/ChaFlip.java.in's header).
#
#   wj bench/chaflip/build [--rounds N] [--shape static|poll] [--out DIR] [--install]
#
# Writes DIR/chaflip.jar (default DIR = $WJ_STATE/arms/chaflip; N rounds, default 8; class files 55, Java 11). Run it
# on ours with
#   wj j2d/run ours <dir> --jar chaflip.jar --no-perf --no-attr --window-batches 1,N --timeout 900
# and on HotSpot with `java -jar chaflip.jar`: the checksum must be N on both, and must be 0 with
# MONO_WASM_JIT_CHA_TRUST=1 (the positive control). --install copies the jar to $IKVMCRAFT/frontend/private/chaflip.jar.
# --shape poll writes chaflip-poll.jar (src/round-poll.in): the spinner's only flip point is its loop's poll, so a
# guard-free body checks the dependency word only in the poll's slow path, and MONO_WASM_JIT_CHA_DEP=3 (no flip wait)
# can fail it where the default shape (a class-init check before every site) cannot.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
OUT="$WJ_STATE/arms/chaflip"; INSTALL=0; ROUNDS=8; SHAPE=static
while [ $# -gt 0 ]; do
  case "$1" in
    --rounds) ROUNDS=$2; shift 2 ;;
    --shape) SHAPE=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --install) INSTALL=1; shift ;;
    *) echo "usage: build.sh [--rounds N] [--shape static|poll] [--out DIR] [--install]" >&2; exit 1 ;;
  esac
done
case "$ROUNDS" in ''|*[!0-9]*|0) echo "--rounds wants a positive integer" >&2; exit 1 ;; esac
case "$SHAPE" in static) RIN=round.in; JAR=chaflip.jar ;; poll) RIN=round-poll.in; JAR=chaflip-poll.jar ;;
  *) echo "--shape wants static or poll" >&2; exit 1 ;; esac
JDK=$(need JAVA_HOME_21 "javac --release 11 builds the jar")
mkdir -p "$OUT"
TMP=$(mktemp -d "$WJ_RUNS/.tmp-chaflip-XXXXXX" 2>/dev/null || { mkdir -p "$WJ_RUNS"; mktemp -d "$WJ_RUNS/.tmp-chaflip-XXXXXX"; })
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/src" "$TMP/classes"
python3 - "$HERE/src" "$TMP/src" "$ROUNDS" "$RIN" <<'PY'
import sys
src, dst, n, rin = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
main = open(f"{src}/ChaFlip.java.in").read()
rnd = open(f"{src}/{rin}").read()
box = open(f"{src}/box.in").read()
rounds = "".join(rnd.replace("%R%", str(r)) for r in range(n))
table = "".join(f"            new Round() {{ public long[] spin() {{ return spin{r}(); }} public void flip() throws Exception {{ flip{r}(); }} }},\n"
                for r in range(n))
assert main.count("//@ROUNDS@\n") == 1 and main.count("//@TABLE@\n") == 1
open(f"{dst}/ChaFlip.java", "w").write(main.replace("//@ROUNDS@\n", rounds).replace("//@TABLE@\n", table))
for r in range(n):
    open(f"{dst}/ChaFlipBox{r}.java", "w").write(box.replace("%R%", str(r)))
PY
"$JDK/bin/javac" --release 11 -nowarn -encoding UTF-8 -d "$TMP/classes" "$TMP"/src/*.java
printf 'Main-Class: ChaFlip\n' > "$TMP/manifest"
( cd "$TMP/classes" && find . -exec touch -d '1980-02-01 00:00:00' {} + && "$JDK/bin/jar" cfm "$OUT/$JAR" "$TMP/manifest" . )
echo "$JAR ($ROUNDS rounds, $SHAPE) sha256 $(sha256sum "$OUT/$JAR" | cut -d' ' -f1)"
if [ $INSTALL = 1 ]; then
  APP=$(need IKVMCRAFT "--install copies the jar to the app's public/")
  mkdir -p "${APP:-$(need IKVMCRAFT)}/frontend/private"
  cp "$OUT/$JAR" "$APP/frontend/private/$JAR"
  echo "installed $APP/frontend/private/$JAR"
fi
