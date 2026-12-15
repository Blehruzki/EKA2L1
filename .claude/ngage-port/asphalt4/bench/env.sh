# bench/env.sh -- where the bench's pieces live; sourced by the bench scripts. SP: a scratch directory for runs and
# builds (default: this session's scratchpad); HANDOFF: the owner's handoff, unzipped (baseline/, source/).
SP=${SP:-/tmp/claude-0/s/472802304529/scratchpad}
HANDOFF=${HANDOFF:-$SP/dl_handoff/x}
EMU=${EMU:-/home/user/EKA2L1/build/bin}
DRV=~/.local/share/EKA2L1/data/drives
BENCH=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
export DISPLAY=:99
# the N95 profile (round 89): the ARM1136 model, the MBX's costs, guest clocks four times slower than the host
N95="EKA2L1_TIMESCALE=4 EKA2L1_CPUCAP=330 EKA2L1_CPUCAP_STATS=1 EKA2L1_CPUMODEL=175:85:4:4:5:135 EKA2L1_GPUMODEL=3,20,150,8,2500,400,5,30,2300 EKA2L1_AUDIO_NULL=1"
