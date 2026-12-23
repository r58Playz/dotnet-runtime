#!/bin/bash
# gameimage.sh <seed> <jar>... -- what ikvmcraft keeps of a game with its mods, recorded from headless starts of a seed (ikvmcraft images/, and
# frontend/private/images, which goes into no build):
#   1. a start that prints the classes it defines -> game-<seed>.dll (build-game-image.py; the jars are the game's and the mods')
#      and one that prints what it compiles, for the list of ikvmcraft's own build (prebuild/methods.txt): with an image the game is not translated, and
#      IKVM's translator, which every start without one runs, would not be in it
#   2. a start with that image, which prints what it compiles -> game-<seed>.methods, whose code build-code.py makes without a browser, and the
#      key that lets a start take the image's classes unread
#   3. a start with them unread, which prints the methods it called -> methods-<seed>, for the next to prepare (interp-prepare.inc)
# FROM=2 or 3 begins there. An image is of one build of IKVM; the names of the methods outlive it. ~7 min.
set -u
. "$(dirname "${BASH_SOURCE[0]}")/../lib/env.sh"
SEED=${1:?seed}; shift; APP=$(need IKVMCRAFT); G=game-$SEED; O=$WJ_RUNS/$(date +%F)-gameimage/$SEED; mkdir -p "$O" "$APP/images" "$APP/frontend/private/images"
export WJ_BOOT_TIMEOUT=${WJ_BOOT_TIMEOUT:-300}
start () { # start NAME ARGS -- one start; its console is $O/NAME.log
  rm -rf "${O:?}/$1"; wj abboot "$O/$1" 1 "$SEED" "s|$2" > /dev/null; ln -sf "$1/ab-s-1.log" "$O/$1.log"
  grep -q PASS "$O/$1/boots.tsv" || { echo "$1: $(tail -1 "$O/$1/boots.tsv"); see $O/$1" >&2; exit 1; }
}
NAMES="--knob MONO_WASM_JIT_CODE_IMAGE=5 --knob MONO_WASM_JIT_THRESHOLD=${THRESHOLD:-64} --hold-s 5"
tool () { python3 "$WJ_HARNESS/ledger/codeimage.py" "$@" || exit 1; }

if [ "${FROM:-1}" -le 1 ]; then
  start classes "--knob IKVM_CLASS_IMAGE_PRINT=1 --hold-s 240 --hold-until classes.mods.change.the.session"
  python3 "$APP/build-game-image.py" "$G" "$O/classes.log" "$@" || exit 1
  start own "$NAMES"
  tool names "$APP/prebuild/methods.txt" "^(?!.*\\bgame-)" "$O/own.log"
fi
I="--knob IKVM_GAME_IMAGE=$G.dll"
if [ "${FROM:-1}" -le 2 ]; then
  start names "$I $NAMES"
  tool names "$APP/prebuild/methods.txt" "^(?!.*\\bgame-)" "$O/names.log"
  tool names "$APP/images/$G.methods" "\\b$G\\b" "$O/names.log"
  (cd "$APP" && python3 build-code.py && python3 build-code.py "$G") || exit 1
fi
KEY=$(LC_ALL=C grep -a -o 'each class is compared ([0-9a-f]*)' "$O/names.log" | grep -o '[0-9a-f]\{16\}' | head -1)
[ -n "$KEY" ] || { echo "$O/names.log has no key" >&2; exit 1; }
start methods "$I --knob IKVM_CLASS_IMAGES_TRUSTED=$KEY --knob IKVM_PREPARE_METHODS=print --hold-s 150 --hold-until methods..printed"
tool prepared "$O/methods.log" "$APP/frontend/private/images/methods-$SEED"
echo "$G: IKVM_GAME_IMAGE=$G.dll IKVM_CLASS_IMAGES_TRUSTED=$KEY"; echo "$KEY" > "$O/key"
