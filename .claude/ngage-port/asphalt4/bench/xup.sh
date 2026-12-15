#!/bin/bash
# xup.sh: Xvfb on :99, started when not running (a stale lock from a dead one removed)
pgrep -x Xvfb >/dev/null && { echo xvfb-up; exit 0; }
rm -f /tmp/.X99-lock
setsid Xvfb :99 -screen 0 1280x900x24 -noreset >/dev/null 2>&1 </dev/null &
sleep 3; pgrep -x Xvfb >/dev/null && echo xvfb-up || { echo xvfb-failed; exit 1; }
