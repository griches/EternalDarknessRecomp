#!/bin/sh
# Play the Mac build: ./play.sh [disc image] (default: the disc chosen last, else
# dump/GEDP01.iso). Any of the four discs (European GEDP01, USA GEDE01,
# Japanese GEDJ01, Korean GEDW01): each has its game of its own, generated/ and
# build-mac/ for the European disc, generated-<id>/ and build-mac-<id>/ for the
# others, made from the disc the first time (a few minutes). The launcher lists
# every disc in dump/; choosing another region's comes back here with it.
# Keyboard: arrows = d-pad, J = A, K = B, U = X, I = Y, Q = Z, E/R = L/R,
# Enter = Start, 2 = quick save, 1 = quick load (build/runs/quick.state, or
# build/runs/<id>/ for the other discs); kill -USR1 <pid> also quick-saves.
# A connected controller works too. Close the window to quit.
cd "$(dirname "$0")" || exit 1
here=$(pwd)
last=$(sed -n "s/^disc = //p" "${ED_SETTINGS:-settings.ini}" 2>/dev/null)
iso=${1:-${last:-dump/GEDP01.iso}}
[ -f "$iso" ] || iso=dump/GEDP01.iso
id=$(head -c 6 "$iso" 2>/dev/null)
case "$id" in
GEDP01) gen=generated; build=build-mac ;;
GEDE01 | GEDJ01 | GEDW01)
    lower=$(echo "$id" | tr 'A-Z' 'a-z')
    gen=generated-$lower; build=build-mac-$lower ;;
*) echo "play.sh: $iso is not an Eternal Darkness disc (GEDP01, GEDE01, GEDJ01 or GEDW01)" >&2; exit 1 ;;
esac
if [ ! -f "$gen/game_data.h" ]; then
    echo "play.sh: translating $iso ($id) into $gen/ (the first time only)"
    python3 tools/generate.py "$iso" --out "$gen" || exit 1
fi
if [ ! -f "$build/build.ninja" ]; then
    cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DED_GENERATED_DIR="$here/$gen" || exit 1
fi
ninja -C "$build" EternalDarkness > /dev/null || { echo "play.sh: building $build failed" >&2; exit 1; }
# The launcher hands another region's disc back to this script.
export ED_SWITCH="$here/play.sh"
exec "./$build/EternalDarkness" "$gen/main.dol" --iso "$iso" --max-blocks 1000000000000000
