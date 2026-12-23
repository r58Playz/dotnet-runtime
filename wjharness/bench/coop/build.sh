#!/usr/bin/env bash
# Threads, collections, exceptions, files, fork and messages between parent and child (cs/), in a page, on the runtime ikvmcraft is built against.
#
#   wj bench/coop/build [--threads] [--out DIR]      publishes it; default DIR = $WJ_STATE/arms/coop
#   wj bench/coop/run [DIR] [config ...]             runs it in the browser, see run.mjs
#
# The coop runtime (WasmCoopThreads=true ./build-dotnet.sh, statics/dotnet-coop); --threads takes the ordinary one (statics/dotnet), where the fork
# checks are left out. PACK=<dir> takes a runtime pack from somewhere else.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
APP=$(need IKVMCRAFT); NAME=coop; FLAVOR=dotnet-coop; OUT=
while [ $# -gt 0 ]; do
  case "$1" in
    --threads) NAME=coop-threads; FLAVOR=dotnet; shift ;;
    --out) OUT=$2; shift 2 ;;
    *) echo "usage: build.sh [--threads] [--out DIR]" >&2; exit 1 ;;
  esac
done
OUT=${OUT:-$WJ_STATE/arms/$NAME}; PACK=${PACK:-$APP/statics/$FLAVOR}
[ -d "$PACK/runtimes/browser-wasm" ] || { echo "build.sh: no runtime pack in $PACK" >&2; exit 1; }
mkdir -p "$WJ_RUNS"; TMP=$(mktemp -d "$WJ_RUNS/.tmp-coop-XXXXXX"); trap 'rm -rf "$TMP"' EXIT
cp -r "$HERE/cs/." "$TMP/"; cp "$APP/loader/Directory.Build.targets" "$TMP/"
(cd "$TMP" && dotnet publish --disable-build-servers -c Release -o "$TMP/out" -p:PackDir="$PACK" -p:EmsdkRoot="${EMSDK:-$APP/statics/emsdk}" > log 2>&1) || { grep -E 'error|undefined' "$TMP/log" | head -20 >&2; exit 1; }
sed -i 's/this.appendULeb(32768)/this.appendULeb(65535)/' "$TMP"/out/wwwroot/_framework/dotnet.runtime.*.js   # as ikvmcraft's Makefile does
rm -rf "$OUT"; mkdir -p "$(dirname "$OUT")"; mv "$TMP/out/wwwroot" "$OUT"
echo "$OUT"
