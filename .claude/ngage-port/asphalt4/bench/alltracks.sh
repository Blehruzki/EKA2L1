#!/bin/bash
# alltracks.sh <exe> <tag> [secs]: one session, a race on every destination in turn (LA, New York, Paris, Monte Carlo,
# Dubai, Shanghai) from hclive.sh's destination screen: the destination -> its first event (RACE) -> the start, '5'
# held <secs> (default 45) with C (BackSpace) pressed at MARKS s (default 20 35) and a screenshot every SHOTSTEP s,
# then PAUSE (F1) -> 8 Downs -> MAIN MENU -> YES, and CAREER -> START RACE for the next; faults counted after each;
# telemetry and marks kept. START / NTRACK pick the destinations; KS the key script (k.sh; alltracks2.sh: k2.sh).
# Rebuilt from round 89's text (the scratchpad's, lost with the container), its first step (F2 back from LA's
# events) dropped: hclive.sh now ends on the destination screen.
. "$(dirname "$0")/env.sh"
EXE=$1; T=$2; S=${3:-45}; KS=${KS:-$BENCH/k.sh}
NAMES=(la ny paris monaco dubai shanghai)
mkdir -p "$SP/$T/tel"
MENUKEYS= "$BENCH/hclive.sh" "$EXE" "$T" >/dev/null
WID=$(xdotool search --name EKA2L1 | tail -1)
echo "race $(date +%s.%N)" >> "$SP/$T.marks"; echo "live $T" >> "$SP/$T.marks"
for k in $(seq ${START:-0} $((${NTRACK:-6} - 1))); do
  n=${NAMES[$k]}
  if [ $k -gt ${START:-0} ]; then                                   # from the main menu (CAREER selected) to the destinations
    GAP=5 $KS $T ${n}_c1 Return
    GAP=1.5 $KS $T ${n}_c2 Down Down Down Down Down
    GAP=5 $KS $T ${n}_c3 Return
  fi
  for i in $(seq $k); do GAP=1.2 $KS $T ${n}_r$i Right; done
  GAP=5 $KS $T ${n}_d Return
  GAP=8 $KS $T ${n}_e Return
  timeout 6 tail -f /dev/null; xdotool keydown --window "$WID" Return; timeout 0.5 tail -f /dev/null; xdotool keyup --window "$WID" Return
  timeout 12 tail -f /dev/null; xdotool keydown --window "$WID" 5
  for t in $(seq ${SHOTSTEP:-5} ${SHOTSTEP:-5} $S); do
    timeout 5 tail -f /dev/null; import -window root -crop 900x620+0+0 -resize 50% $SP/$T/${n}_g$t.png
    if [[ " ${MARKS:-20 35} " == *" $t "* ]]; then xdotool keydown --window "$WID" BackSpace; timeout 0.25 tail -f /dev/null; xdotool keyup --window "$WID" BackSpace; fi
  done
  xdotool keyup --window "$WID" 5
  echo "$n: faults=$(grep -a -c -i 'access violation\|KERN-EXEC\|panic' $SP/$T.log) fs=$(grep -a -c Framestat $SP/$T.log) alive=$(pgrep -x eka2l1_qt | wc -l)" >> $SP/$T.marks
  GAP=3 $KS $T ${n}_p1 F1
  GAP=1.2 $KS $T ${n}_p2 Down Down Down Down Down Down Down Down
  GAP=3 $KS $T ${n}_p3 Return
  GAP=8 $KS $T ${n}_p4 Up Return
done
pkill -9 -x eka2l1_qt; timeout 2 tail -f /dev/null
cp $DRV/c/a4tel*.dat $SP/$T/tel/ 2>/dev/null; cp $DRV/c/a4mark*.dat $SP/$T/ 2>/dev/null
echo "$T: framestat=$(grep -a -c Framestat $SP/$T.log) faults=$(grep -a -c -i 'access violation\|KERN-EXEC\|panic' $SP/$T.log)"
echo alltracks-done
