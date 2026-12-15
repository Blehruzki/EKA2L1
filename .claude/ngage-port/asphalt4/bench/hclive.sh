#!/bin/bash
# hclive.sh <exe> <tag>: boot.sh, then Return every ~12 s (the sound prompt's YES, the intro, the title) until the
# screen is the main menu (like.py against ref/mainmenu.png), then MENUKEYS (default: CAREER, START RACE) to the
# destination screen (checked against ref/destination.png); MAINONLY=1 stops at the main menu. Marks: "main menu after N looks", "destinations ok|?".
. "$(dirname "$0")/env.sh"
EXE=$1; T=$2
"$BENCH/boot.sh" "$EXE" "$T" || exit 1
WID=$(xdotool search --name EKA2L1 | tail -1)
n=0; last=0
for i in $(seq 1 ${MENUWAIT:-60}); do
  sleep 5; n=$i
  import -window root -crop 900x620+0+0 -resize 50% "$SP/$T/look.png" 2>/dev/null
  [ "$(python3 -I "$BENCH/like.py" "$SP/$T/look.png" "$BENCH/ref/mainmenu.png")" -lt 20 ] && break
  if [ $((i - last)) -ge 2 ] && [ $i -ge 8 ]; then
    xdotool keydown --window "$WID" Return; timeout 0.5 tail -f /dev/null; xdotool keyup --window "$WID" Return; last=$i
  fi
done
echo "main menu after $n looks" >> "$SP/$T.marks"
sleep 3
[ -n "$MAINONLY" ] && exit 0        # MAINONLY=1: stop at the main menu (INSTANT PLAY highlighted)
GAP=3 "$BENCH/k.sh" "$T" m1 Down Return; sleep 3
GAP=1.5 "$BENCH/k.sh" "$T" m2 Down Down Down Down Down
GAP=5 "$BENCH/k.sh" "$T" m3 Return; sleep 3
import -window root -crop 900x620+0+0 -resize 50% "$SP/$T/look.png" 2>/dev/null
d=$(python3 -I "$BENCH/like.py" "$SP/$T/look.png" "$BENCH/ref/destination.png")
[ "$d" -lt 20 ] && echo "destinations ok" >> "$SP/$T.marks" || echo "destinations ? ($d)" >> "$SP/$T.marks"
tail -2 "$SP/$T.marks"
