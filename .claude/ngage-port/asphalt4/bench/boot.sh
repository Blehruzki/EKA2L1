#!/bin/bash
# boot.sh <exe> <tag>: the exe and the handoff's patched factory DLL on E:\sys\bin, baked for the bench (the owner's
# make_loader_hashes.py; local bench runs only -- phone builds go out unbaked), the telemetry and marks of the last run
# cleared, and the game started under the N95 profile (+ XENV); returns once the game is posting frames (Framestat),
# the emulator left running. Log: <SP>/<tag>.log; marks: <SP>/<tag>.marks.
. "$(dirname "$0")/env.sh"
EXE=$1; T=$2
E=$DRV/e/sys/bin; C=$DRV/c/sys/hash; CROOT=$DRV/c
mkdir -p "$C" "$SP/$T"
pkill -9 -x eka2l1_qt 2>/dev/null; sleep 2
"$BENCH/xup.sh" >/dev/null || exit 1
cp "$EXE" "$E/asphalt4_ngi.exe"; cp "$HANDOFF/baseline/ngifilemanagerfactory_2001092b.dll" "$E/"
rm -rf "$SP/h_$T"
python3 -I "$HANDOFF/source/asphalt4/tools/make_loader_hashes.py" "$E/asphalt4_ngi.exe" "$E/ngifilemanagerfactory_2001092b.dll" "$SP/h_$T" >/dev/null 2>&1 || { echo HASHFAIL; exit 1; }
cp "$SP/h_$T/asphalt4_ngi.exe" "$C/"; cp "$SP/h_$T/ngifilemanagerfactory_2001092b.dll" "$C/"
rm -f "$CROOT"/a4tel*.dat "$CROOT"/a4mark*.dat
LOG="$SP/$T.log"; :>"$LOG"; :>"$SP/$T.marks"
( cd "$EMU" && env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe QT_QPA_PLATFORM=xcb EKA2L1_FRAMESTAT=1 EKA2L1_EXCLFAULT=1 $N95 $XENV \
    setsid ./eka2l1_qt --device RM-320 --run "${RUNPATH:-E:\sys\bin\asphalt4_ngi.exe}" > "$LOG" 2>&1 </dev/null & )
for i in $(seq 1 ${BOOTWAIT:-240}); do [ "$(grep -ac Framestat "$LOG")" -ge 1 ] && break; sleep 1; done
echo "boot $T: framestat=$(grep -ac Framestat "$LOG") faults=$(grep -a -c -i 'access violation\|KERN-EXEC\|panic' "$LOG")" | tee -a "$SP/$T.marks"
