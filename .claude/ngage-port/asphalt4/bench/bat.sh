#!/bin/bash
# bat.sh <exe> <tag>: the battery's play runs, round 89's set rebuilt -- hc: Instant Play (night Paris, the owner's
# save) 240 s, C pressed at 60 / 120 / 180 s (the marks); pr: Instant Play 160 s, the pause menu (F1) at 40 / 80 / 120 s,
# RESUME RACE 3 s later; gs: CAREER -> CHOOSE YOUR RIDE, the garage scrolled (Right every 4 s, 12 cars); rv: LA,
# '5' 70 s, then '6' held 20 s (the car stopped), let go 1 s and held again 60 s: the game reverses on a fresh press
# of the brake once the car has stopped ('6', the game's CONTROLS page; round 89's A4_BENCH_REVERSE: a press is K[1] &
# ~K[0], so a held brake only stops the car -- b132b_rv -- and taps never stop it -- b132c_rv); C at 110 / 130 / 150 s,
# in the reverse view: marks of the front windshield, judged at full size. ONLY=hc|pr|gs|rv runs one. Each from a fresh boot; screenshots in <tag>_<run>/, marks in <tag>_<run>.marks.
. "$(dirname "$0")/env.sh"
EXE=$1; B=$2
key() { xdotool keydown --window "$WID" $1; timeout ${2:-0.5} tail -f /dev/null; xdotool keyup --window "$WID" $1; }
shot() { import -window root -crop 900x620+0+0 -resize 50% "$SP/$T/$1.png" 2>/dev/null; }
instant() {   # main menu -> INSTANT PLAY -> the race's start
  key Return; timeout 14 tail -f /dev/null; key Return; timeout 12 tail -f /dev/null
}
end() {
  echo "$T: faults=$(grep -a -c -i 'access violation\|KERN-EXEC\|panic' $SP/$T.log) fs=$(grep -a -c Framestat $SP/$T.log)" | tee -a $SP/$T.marks
  pkill -9 -x eka2l1_qt; timeout 2 tail -f /dev/null
  mkdir -p $SP/$T/tel; cp $DRV/c/a4tel*.dat $SP/$T/tel/ 2>/dev/null; cp $DRV/c/a4mark*.dat $SP/$T/ 2>/dev/null
}
[ -z "$ONLY" -o "$ONLY" = hc ] && {
T=${B}_hc; rm -rf "${SP:?}/$T"; MAINONLY=1 "$BENCH/hclive.sh" "$EXE" $T >/dev/null; WID=$(xdotool search --name EKA2L1 | tail -1)
instant; xdotool keydown --window "$WID" 5
for t in $(seq 10 10 240); do timeout 10 tail -f /dev/null; shot g$t; case " 60 120 180 " in *" $t "*) key BackSpace 0.25;; esac; done
xdotool keyup --window "$WID" 5; end; }
[ -z "$ONLY" -o "$ONLY" = pr ] && {
T=${B}_pr; rm -rf "${SP:?}/$T"; MAINONLY=1 "$BENCH/hclive.sh" "$EXE" $T >/dev/null; WID=$(xdotool search --name EKA2L1 | tail -1)
instant; xdotool keydown --window "$WID" 5
for t in $(seq 10 10 160); do timeout 10 tail -f /dev/null; shot g$t
  case " 40 80 120 " in *" $t "*) xdotool keyup --window "$WID" 5; key F1 0.3; timeout 3 tail -f /dev/null; shot p$t; key Return 0.3; timeout 3 tail -f /dev/null; shot r$t; xdotool keydown --window "$WID" 5;; esac; done
xdotool keyup --window "$WID" 5; end; }
[ -z "$ONLY" -o "$ONLY" = gs ] && {
T=${B}_gs; rm -rf "${SP:?}/$T"; MAINONLY=1 "$BENCH/hclive.sh" "$EXE" $T >/dev/null; WID=$(xdotool search --name EKA2L1 | tail -1)
key Down; timeout 3 tail -f /dev/null; key Return; timeout 6 tail -f /dev/null; key Return; timeout 8 tail -f /dev/null; shot c0
for i in $(seq 1 12); do key Right 0.3; timeout 4 tail -f /dev/null; shot c$i; done
end; }
[ -z "$ONLY" -o "$ONLY" = rv ] && {
T=${B}_rv; rm -rf "${SP:?}/$T"; "$BENCH/hclive.sh" "$EXE" $T >/dev/null; WID=$(xdotool search --name EKA2L1 | tail -1)
GAP=5 "$BENCH/k2.sh" $T d Return; GAP=8 "$BENCH/k2.sh" $T e Return
timeout 6 tail -f /dev/null; key Return; timeout 12 tail -f /dev/null; xdotool keydown --window "$WID" 5
for t in $(seq 10 10 70); do timeout 10 tail -f /dev/null; shot g$t; done
xdotool keyup --window "$WID" 5; xdotool keydown --window "$WID" 6
for t in 80 90; do timeout 10 tail -f /dev/null; shot g$t; done
xdotool keyup --window "$WID" 6; timeout 1 tail -f /dev/null; xdotool keydown --window "$WID" 6
for t in $(seq 100 10 160); do timeout 10 tail -f /dev/null; shot g$t; case " 110 130 150 " in *" $t "*) key BackSpace 0.25;; esac; done
xdotool keyup --window "$WID" 6; end; }
echo bat-done
