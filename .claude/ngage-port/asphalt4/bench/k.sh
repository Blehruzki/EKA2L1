#!/bin/bash
# k.sh <tag> <name> <keys...>: press each key (HOLD, default 0.5 s: menu keys must be held at the N95 model, not
# tapped -- round 74), GAP (default 3) s apart, then a half-size screenshot <tag>/k_<name>.png
. "$(dirname "$0")/env.sh"
T=$1; N=$2; shift 2
WID=$(xdotool search --name EKA2L1 | tail -1)
for k in "$@"; do xdotool keydown --window "$WID" $k; timeout ${HOLD:-0.5} tail -f /dev/null; xdotool keyup --window "$WID" $k; timeout ${GAP:-3} tail -f /dev/null; done
mkdir -p "$SP/$T"; import -window root -crop 900x620+0+0 -resize 50% "$SP/$T/k_$N.png" 2>/dev/null
