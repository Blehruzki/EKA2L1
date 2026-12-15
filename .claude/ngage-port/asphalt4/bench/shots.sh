#!/bin/bash
# shots.sh <tag> <seconds> [step]: a half-size screenshot every step (default 5) s, <tag>/s<t>.png
. "$(dirname "$0")/env.sh"
T=$1; S=$2; ST=${3:-5}; mkdir -p "$SP/$T"
for t in $(seq $ST $ST $S); do sleep $ST; import -window root -crop 900x620+0+0 -resize 50% "$SP/$T/s$t.png" 2>/dev/null; done
