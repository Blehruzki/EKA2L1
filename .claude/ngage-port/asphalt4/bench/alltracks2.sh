#!/bin/bash
# alltracks2.sh: alltracks.sh with k2.sh's 0.3 s hold (the EXIT GAME slip at the ~6 fps pause menu)
KS="$(dirname "$0")/k2.sh" exec "$(dirname "$0")/alltracks.sh" "$@"
