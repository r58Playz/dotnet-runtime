#!/usr/bin/env bash
# A check of what the wasm JIT makes of C#: checked arithmetic, stackalloc, structs by value, addresses of arguments, finally (cs/Conform.cs).
#
#   wj bench/conform/build
#
# Builds it, runs it on this machine's .NET and then on the runtime ikvmcraft serves, in Node, with no page. Its answers must be the same, every
# round of it (interpreted, compiled and compiled again) must agree, and each method under test must have been compiled. ~20 s.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../lib/env.sh"
APP=$(need IKVMCRAFT); OUT="$WJ_STATE/arms/conform"; mkdir -p "$OUT"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cp -r "$HERE/cs" "$TMP/cs"
(cd "$TMP/cs" && dotnet build --disable-build-servers -c Release -o "$TMP/out" > "$TMP/log" 2>&1) || { tail -20 "$TMP/log" >&2; exit 1; }
cp "$TMP/out/conform.dll" "$OUT/"
(cd "$TMP" && dotnet out/conform.dll) > "$OUT/expected.txt"
"$APP/statics/emsdk/node/bin/node" --experimental-wasm-exnref --stack-size=4000 "$HERE/run.mjs" "$APP/frontend/public" "$OUT/conform.dll" "$APP" MONO_WASM_JIT_VERBOSE=1 "$@" > "$OUT/ours.log" 2>&1 || true
grep -a '^\[conform\]' "$OUT/ours.log" | diff "$OUT/expected.txt" - || { echo "conform: the answers differ (< .NET, > ours); $OUT/ours.log" >&2; exit 1; }
grep -a -o 'REGISTERED [^(]* Conform[^(]*' "$OUT/ours.log" | sed 's/.*Conform[^:]*://; s/ *$//' | sort -u > "$TMP/made"
missing=$(grep -o 'NoInline)\] static [^(]*' "$HERE/cs/Conform.cs" | awk '{print $NF}' | sort -u | comm -23 - "$TMP/made" | tr '\n' ' ')
[ -z "$missing" ] || { echo "conform: not compiled: $missing" >&2; exit 1; }
echo "conform: $(wc -l < "$OUT/expected.txt") answers as .NET's, every method compiled"
