#!/bin/bash
# k2.sh: k.sh with a 0.3 s hold (a 0.5 s Down counted twice at the ~6 fps pause menu: the EXIT GAME slip, at_c127f2;
# tried first in ck129: MAIN MENU at every pause)
HOLD=${HOLD:-0.3} exec "$(dirname "$0")/k.sh" "$@"
