# Emulator patches and instruments

Every switch below is an **environment variable, read once at start, and off
when unset** — so a normal build behaves exactly as upstream and nothing here
ships "on". To activate one, set the variable before launching `eka2l1_qt`; to
deactivate, unset it. This is the registry to consult before reaching for a new
probe: check whether one already answers the question.

Two kinds are listed. **Diagnostics** only observe (logging, tracing) and never
change what the guest sees. **Behaviour switches** change emulator behaviour when
on; they are experiments, kept off by default, and want deliberate use.

The N-Gage port work (`.claude/ngage-port/`) leans on several of these; the
column "added" says which were built for that investigation versus shipped with
the emulator.

## Behaviour switches

| Variable | Default | What it does when set | Where | Added |
|---|---|---|---|---|
| `EKA2L1_CYCLETICK=<ips>` | off (wall clock) | The guest tick SVCs (`User::TickCount`, `NTickCount`, the fast counter) read a monotonic count of **emulated guest instructions** divided by `<ips>` (instructions per microsecond) instead of host wall time, so guest-visible time advances with emulated work, not host load. The host event scheduler keeps its own wall clock. **dyncom only** — the counter is fed from the dyncom core; under dynarmic it stays zero and time would freeze, so do not set it there. | counter + rate in `common/{include/common/time.h,src/time.cpp}`, fed in `cpu/src/dyncom/arm_dyncom.cpp`, read in `kernel/src/svc.cpp` (`tick_count`/`ntick_count`/`fast_counter`) | ngage-port r143 |
| `EKA2L1_CPUCAP=<ips>` | off (the host's speed) | A **CPU speed cap**: the CPU core never executes guest code faster than `<ips>` instructions per microsecond. After each run it compares the host time the run took with what the modelled CPU would have taken and sleeps off the difference, in sleeps of at least 1 ms (the measured sleep is what is paid off, so overshoot cancels). Only time inside the core counts: idle waits and host-side services (the HLE window server, file server) neither bank credit nor use it up. Timers and the clock stay on host time, so a game paced by `CPeriodic` and `TTime` sees phone-like proportions. **dyncom only** (the instruction count comes from it). Checked: at 50 the guest measured 50.0 instructions per CPU-µs; uncapped, this container's interpreter runs 130-160. Asphalt 4: about 115 matches an N95 by eye (see `.claude/ngage-port/asphalt4/NOTES.md`). | `common/src/time.cpp` (`cpu_cap_throttle`), called from `cpu/src/dyncom/arm_dyncom.cpp` (`run`) | ngage-port, Asphalt 4 |
| `EKA2L1_CPUMODEL=<cpi_x100>:<rmiss>:<wmiss>[:<mul>:<lmul>[:<arm_cpi_x100>]]` | off (the cap counts instructions) | A **cycle model of the N95's ARM1136** for `CPUCAP` and `CYCLETICK`, which then count modelled cycles instead of instructions: a CPI for Thumb-state instructions and one for ARM-state instructions (×100, interlocks, mispredicts and I-cache folded in; the second defaults to the first), the cycles a multiply (MUL/MLA/SMMUL) and a long multiply (SMULL family) spend beyond one issue, load/store multiples at two registers a cycle, and a 32 KB 4-way level-one data cache with 32-byte lines, round-robin replacement and read-allocate (a read miss pays `<rmiss>`, a write miss goes to the write buffer for `<wmiss>`). The loop accelerator's bulk copies are charged line by line. A stats line every ~5 s (instructions and how many in ARM state, reads, misses, extra cycles). See "A modelled N95 for the bench" below. **dyncom only.** | `cpu/{include,src}/dyncom/cpumodel.*`, hooks in `armstate.h` (memory accessors) and `arm_dyncom_interpreter.cpp` (MUL/LDM/STM, loop accelerator), counted in `arm_dyncom.cpp` (`run`) | ngage-port, Asphalt 4 r45 |
| `EKA2L1_GPUMODEL=<call_us>,<draw_us>,<vert_ns>,<bind_us>,<fill_us>,<tri_ns>,<rb_ns_byte>,<tex_ns_byte>,<post_us>` | off (host GL is free to the guest) | What the phone's **PowerVR MBX driver and GPU** cost the calling thread, charged at the HLE GLES/EGL dispatch (ordinals 0x1100-0x11FF) and the guest's direct-screen post (dispatcher function 1): every call, a draw (plus per vertex), a texture bind, a texture upload (per byte of the pixels given -- a `glTexImage2D` without pixels only allocates and is not charged, Asphalt 4 round 88), and the first read of a frame after drawing (`glReadPixels`, `glFinish`, `eglSwapBuffers`) waits for the tile render (a frame cost plus per triangle) and copies (per byte). Each call is **stretched where the guest made it**: under `CPUCAP` the call lasts its modelled cost (scaled by `TIMESCALE`) less the host time it already took, and that host time is left out of the core's slice; under `CYCLETICK` the cost is added as cycles. A stats line every ~5 s (calls, draws, vertices, binds, reads and the microseconds charged, a frame). | `common/{include/common,src}/gpumodel.*`, `dispatch/src/dispatcher.cpp` (`resolve`), `common/src/time.cpp` (`cpu_cap_pay_service`) | ngage-port, Asphalt 4 r45 |
| `EKA2L1_GLES_KEEPDSTALPHA=1` | off (blended draws write alpha by their alpha factors) | A blended draw leaves the destination's **alpha as it was** (the alpha blend factors become ZERO, ONE); draws with blending off and clears write alpha as before. A model of what the N95's PowerVR MBX was measured to do, not of its hardware: the Asphalt 4 port's shadow stamps each darkened pixel by leaving alpha 3/4 there (DST_COLOR / ONE_MINUS_DST_ALPHA, src 3/4), and on the phone a second layer still darkened (road 232, one layer 176, two 128 in a capture) while the clear's alpha 0 under its sentinel held. With it the bench shows the phone's two-shade shadow; without it llvmpipe honours the stamp and never does. | `dispatch/src/libraries/gles_shared/gles_shared.cpp` (`keep_dst_alpha_on_blend`, both `blend_formula` calls) | ngage-port, Asphalt 4 r89 |
| `EKA2L1_TIMESCALE=<D>` | 1 (off) | **Every guest clock runs D times slower than the host** (the kernel timer base behind UniversalTime, HomeTime, the tick calls and every timer), and `CPUCAP`'s sleeps and `GPUMODEL`'s charges are paid in host time ×D: a bench in slow motion whose proportions are the modelled phone's, for a host too slow to emulate it in real time. `CYCLETICK` alone cannot do this for a game paced by `CPeriodic` and `TTime` (host-timed). Scripts that drive the bench with host sleeps must scale them by D. | `common/src/time.cpp` (`timescale`, `basic_teletimer_micro`, `cpu_cap_throttle`) | ngage-port, Asphalt 4 r45 |
| `EKA2L1_CPUCAP_STATS=1` | off | With `CPUCAP`: a line every ~5 s with the share of host time the cap slept and the host time by which the host fell behind the model (a bench that falls behind is host-bound: raise `TIMESCALE`). | `common/src/time.cpp` (`cpu_cap_stats`) | ngage-port, Asphalt 4 r45 |
| `EKA2L1_DETTICK=<us>` | off (wall clock) | Swaps the host wall clock behind the tick for a virtual clock that advances a fixed `<us>` (default 50) **per read**. Cruder than `CYCLETICK`: it distorts pacing and stalls boot at small steps. Kept as the clean before/after against `CYCLETICK`. | `common/src/time.cpp` (`deterministic_teletimer`) | ngage-port r143 |
| `EKA2L1_FULLPOST=1` | off (the posted rectangles only) | A direct-screen client's `CFbsScreenDevice::Update(const TRegion&)` refreshes the panel inside the rectangles it posts and nowhere else, as a panel does: the DSA texture is fed from a copy that only those rectangles update, so a client that posts a region smaller than the screen leaves the rest showing what it showed before (an N95 with its slide open, ngage-port round 192: the loader kept posting its 240x320 region on a 320x240 screen and the right 80 columns stayed stale). Set, the whole framebuffer is uploaded on every post, as before. | `dispatch/src/screen.cpp` (`update_screen`), `services/include/services/window/screen.h` (`dsa_shown`) | ngage-port r192 |
| `EKA2L1_DSBHOLD=1` | off (a DSB post is drawn over the screen once; the next redraw covers it) | A **model** of a panel that shows only an open `CDirectScreenBitmap`'s buffers: from the emulator's DSB stub's `Create` to its `Close` or destruction, every window-server redraw ends with the last direct-screen post drawn over the window tree, so neither windows nor EGL window surfaces show while a DSB is open. Unconfirmed on any device (the N95's scdv opens a display-driver session at `Create` and ends it at `Close`; what its panel shows meanwhile is not known) -- for testing code that must cope with a phone that does. The stub calls nothing at those points, so the host watches the guest addresses: `common::g_pc_hook`, checked at every dyncom block entry (one load when unset), installed when `scdv` loads, with the stub's offsets checked against its code and vtable (a rebuilt stub that moves them is refused with a log line); a stub loaded at two addresses is watched at both. Each hold and release is logged (`DSBHOLD:`). **dyncom only.** Not reached by the N-Gage 2.0 runtime, which never creates its DSB (ngage-port round 55). | `common/include/common/pchook.h`, `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`DISPATCH`), `dispatch/src/dispatcher.cpp` (`dsb_hold_install`, `dsb_hold_hook`), `services/src/window/screen.cpp` (`redraw`), `services/include/services/window/screen.h` (`dsb_hold_`) | ngage-port, Asphalt 4 r55 |
| `EKA2L1_PHYSINFO=1` | off (the current screen mode's size) | `UserSvr::ScreenInfo` reports the size of the screen mode the window server is in, as an N95 does: 320x240 with the slide open, 240x320 shut, while HAL's `EDisplayXPixels`/`YPixels` keep the panel's physical size. Set, ScreenInfo reports the physical mode's size whatever the mode, as before. | `system/src/hal.cpp` (`get_screen_info_from_scr_object`) | ngage-port r192 |
| `EKA2L1_GLDUMP=<n>` | off | Every 50th GLES 1 draw of `<n>` vertices or more is logged (`GLDUMP`) with what the draw will use: its first index and count, the vertex array (address, stride, type, size) and its first vertex (`GL_SHORT` only), the vertex, fragment and non-shader state words, the depth function, and the modelview and projection matrices. For comparing one draw where it renders with the same draw where it does not. | `dispatch/src/libraries/gles1/gles1.cpp` (`egl_context_es1::prepare_for_draw`) | ngage-port, Asphalt 4 r84 |
| `EKA2L1_STRICTHANDLE=1\|2` | off (lenient) | `1` logs every rejected handle with guest PC/LR; `2` panics the thread **KERN-EXEC 0** as a device would, instead of returning an error code or nothing. | `kernel/src/kernel.cpp` (`get_kernel_obj_raw`) | emulator |
| `EKA2L1_STMNEWBASE=1` | off (the original base is stored, as an ARM9 does) | An STM with writeback whose base register is in its list, and is not the list's lowest, stores the **written-back** base. ARM leaves the stored value UNPREDICTABLE; this is the N95's ARM11 as measured (ngage-port round 178: `push {r4-r12, sp, lr}` ... `pop {r4-r12, sp, lr}` returned SP one frame low). Each such STM is logged once by PC. Off, code written for an ARM9 that stores SP in a push runs here and dies on an ARM11 phone. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`STM_INST`) | ngage-port |
| `EKA2L1_KERNREQ=1` | off (the emulator clears `ERequestPending`) | A request's completion writes the status word only, as EKA2's `DThread::RequestComplete` does (`sizeof(TInt)`); the `iFlags` word is left for the active scheduler. Off, the emulator also clears the pending bit on completion, which a device never does, so an EKA1 one-word `TRequestStatus` followed by a field of the program's own works here and not on a phone. | `utils/include/utils/reqsts.h` (`request_status::set`), `utils/src/reqsts.cpp` | emulator |
| `EKA2L1_BTSPLIT=<n>` | off (a receive takes everything available) | A Bluetooth-over-IP stream receive that takes what is available (`RecvOneOrMore`) is handed **at most `<n>` bytes**, the rest kept for the next receive. RFCOMM is a byte stream that a phone's radio delivers in pieces; loopback TCP almost always hands a whole write over at once, so guest code that assumes one message per receive passes here and fails between phones. | `services/src/internet/protocols/socket.cpp` (`bt_split_cap`) | ngage-port |
| `EKA2L1_BTSTRICT=1` | off (only the inquiry's name bit is read) | A Bluetooth host-resolver inquiry is refused by os/bt's `CBTHostResolver::GetByAddress` rules (`btstack/linkmgr/hostresolver.cpp`): a cache-only request for an all-zero address `KErrNotFound`, neither inquiry nor name `KErrArgument`, an IAC other than `KGIAC`/`KLIAC` `KErrNotSupported`. That source is later than any S60 3.x phone, so these are its rules, not measured ones. Each request's raw address is logged. `duo.sh` turns it on. | `services/src/bluetooth/protocols/btlink/resolver_inet.cpp` (`get_by_address`) | ngage-port |
| `EKA2L1_BTSERVICE=<hex>` | 0x200 (telephony) | The major service classes every found device advertises. `0x2D0` is what an S60 3.x camera phone sets (networking, capturing, object transfer, telephony); an N-Gage title that filters hosts on that field's low byte drops it, as on phones (round 173). `duo.sh` defaults to it. | `services/src/bluetooth/protocols/btlink/resolver_inet.cpp` (`search_next_friend_and_report_to_client`) | ngage-port |
| `EKA2L1_BTOFF=1` | off (the radio is on) | The Bluetooth radio is switched off: host-resolver searches and name lookups, and outgoing Bluetooth connects, complete `KErrHardwareNotAvailable`, as os/bt's host resolver answers with its hardware off (`btstack/linkmgr/hostresolver.cpp`). | `services/src/bluetooth/protocols/btlink/resolver_inet.cpp` (`bt_radio_off`), `base_inet.cpp` (`connect`) | ngage-port |
| `EKA2L1_BTOFF_ANSWER=1` | off (the player says no) | How the player answers S60's Bluetooth power notifier (`KPowerModeSettingNotifierUid` 0x100059E2, now a built-in notifier) while the radio is off: 1 switches it on and answers ETrue; anything else answers EFalse. With the radio on it answers ETrue at once. | `services/src/notifier/bluetooth.cpp` (`bluetooth_power_mode_plugin`) | ngage-port |
| `EKA2L1_EXCLFAULT=1` | off (an unmapped exclusive load reads back zero) | An exclusive load (`LDREX`/`LDREXB`/`LDREXH`/`LDREXD`) whose target is unmapped raises the guest access violation, which the kernel turns into **KERN-EXEC 3** on the faulting thread — as an ARMv6 device's data abort does. Off, the monitor reads the unmapped address back as 0 and lets the following `STREX` spin-fail forever, so a guest that dereferences a null pointer through an atomic hangs instead of dying (Asphalt 4 on the N95 ROM: the N-Gage `ngilightserver`, unwinding a failed init, calls a virtual `RHeap::Reset` on a null allocator → `RFastLock::Wait` on `[0x34]`, an infinite `ldrex`/`strex` that starved the game's worker). No-op on any access that succeeds, so a bench that does not hit a bad atomic is unaffected. dyncom core (uses the r12l1 monitor). | `cpu/src/12l1r/exclusive_monitor.cpp` (`fault_read`, `exclusive_read*`) | ngage-port, Asphalt 4 |
| `EKA2L1_TEXPROJ=1` | off (the texcoord q component is ignored) | The GL ES 1.1 fragment shader samples a 2D texture at **(s/q, t/q)** as GL specifies, instead of `texture(tex, coord.xy)`. A 2-wide texcoord expands to (s,t,0,1) so q=1 and this is a no-op for ordinary content; a client that supplies projective coords (u/w, v/w, 1/w) then gets perspective-correct texturing. Needed to texture pre-projected 2D screen-space triangles perspective-correctly (the Asphalt 4 GPU road, affine -> wobbly without it). | `dispatch/src/libraries/gles1/shadergen.cpp` | ngage-port, Asphalt 4 |

## Diagnostics (observe only)

| Variable | What it logs | Where | Added |
|---|---|---|---|
| `EKA2L1_LEAVESTACK=1` | With every `User::Leave` (already logged with its code, and now its LR), the stack words above it that look like code, so the leaving caller can be named against a ROM's export table. | `kernel/src/svc.cpp` (`leave_start`) | ngage-port r158 |
| `EKA2L1_SCHEDDIAG=1` | On every reschedule where the picked thread changes, also logs the **outgoing** thread's name, state (`thread_state`), wait-object and PC — so a two-thread wait/spin livelock reads directly (which thread blocks on what, which one spins and where). Found the Asphalt 4 N95 `ngilightserver` spin. | `kernel/src/scheduler.cpp` (`reschedule`) | ngage-port, Asphalt 4 |
| `EKA2L1_NODSA=1` | Skips drawing the direct-screen-access framebuffer over the screen, so only the window-server composite is shown. EKA2L1 otherwise draws the whole DSA framebuffer on every post regardless of windows in front of the DSA owner (a device aborts/clips the DSA to the visible region). Used to see a window that the DSA would cover -- e.g. the Asphalt 4 GPU present window, whose phase-1 output (GPU 3D + sentinel-magenta sky, no software HUD) is only visible with the DSA out of the way. | `dispatch/src/screen.cpp` (`update_screen`) | ngage-port, Asphalt 4 |
| `EKA2L1_PANICSTACK=1` | A thread that panics itself (`User::Panic`, via `Exec::ThreadKill`) logs its PC and LR and every stack word that lands inside a loaded image, each as `image+offset`. Stack scanning finds stale words too: a real return address follows a `BL`/`BLX`. Built to find the N-Gage 2.0 PlayServer's USER 8, which was the install bug below. | `kernel/src/svc.cpp` (`thread_kill`) | ngage-port, Asphalt 4 |
| `EKA2L1_FRAMESTAT=<n>` | Every `n` direct-screen posts (`update_screen`, one per frame for a DSA client), logs the post count and, per post: guest instructions (dyncom only), guest CPU time (host µs inside the core plus `CPUCAP` sleeps) and host time. A frame's cost as emulated work rather than host speed. | `dispatch/src/screen.cpp` (`update_screen`) | ngage-port, Asphalt 4 |
| `EKA2L1_POSTDUMP=path[:first[:count]]` | Every direct-screen post (`update_screen`) from post `first` (default 0), at most `count` of them (default 4000), appended to `path` as a 32-byte header (`'DTSP'`, post number, host ms, width, height, pitch, bits per pixel, caller) and the framebuffer exactly as posted; `caller` is the guest LR, or with `EKA2L1_POSTDUMP_CODE=lo:hi` (hex) the first odd word on the guest stack inside that image range (a Thumb return address naming the image's call that posted -- stale stack words can answer too, so a hint, not a count) -- what reaches the panel, one entry per post, where a timed `EKA2L1_MEMSNAP` of guest memory can catch a frame half drawn. ~300 KB a post at 320x240x32. `.claude/ngage-port/asphalt4` round 37 found its empty frame among the posts with it. | `dispatch/src/screen.cpp` | ngage-port, Asphalt 4 |
| `EKA2L1_PCPROF=path` | An **exact** instruction profile, not a sample: at each block entry the instructions executed since the previous entry (the bulk-loop step included) are credited to the block that ran them, by its first PC. Starts after `EKA2L1_PCPROF_SKIP` instructions, written as `pc count` lines once `EKA2L1_PCPROF_LEN` have been credited (the process must live that long; nothing is written on a kill). The instructions after a run's last block entry go uncredited. `.claude/ngage-port/asphalt4/tools/profreport.py` names the images, `proffunc.py` the functions. dyncom only. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_prof`) | ngage-port, Asphalt 4 |
| `EKA2L1_GPUMODEL_CALLS=1` | off | With `EKA2L1_GPUMODEL`: a second line in each ~5 s stats line's place, the GL calls a frame by ordinal and how many of each **set what was already set** -- a bind of the bound texture, an enable of an enabled capability, the same colour, blend function, alpha function, depth function or mask, matrix mode, texture-environment value or array pointer: the calls a client-side state cache would not make. State starts unknown (a first set is never counted) and a texture delete forgets the binding. Also the **reverted** sets: a state (a capability, the bound texture, colour, blend, depth function or mask, a texture-environment value) changed and changed back with no draw between -- both calls counted, the ones a lazy state would drop. Observes only; the charges are unchanged. | `common/src/gpumodel.cpp` (`census_call`, `census_report`) | ngage-port, Asphalt 4 r50 |
| `EKA2L1_GLTEXCEN=1` | off | A census of how many of a frame's textured draws could share one texture sheet: each draw's unit-0 coordinates over its vertex range (client arrays: byte, short, fixed or float), through the texture matrix, all inside [0, 1] or not; consecutive inside draws counted as runs (what one sheet could merge, other state aside); a frame ends at the first draw after a `glReadPixels`. A stats line every ~5 s, per frame: textured draws, inside draws, runs, untextured draws, textures bound (and of inside draws), vertices, draws it cannot read. Observes only. | `dispatch/src/libraries/gles1/gles1.cpp` (`gles_texcen_draw`), `gles2.cpp` (`gl_read_pixels_emu`) | ngage-port, Asphalt 4 r88 |
| `EKA2L1_PCPROF_CYCLES=1` | off (instructions) | With `EKA2L1_PCPROF` and `EKA2L1_CPUMODEL`: each block is credited the **model's cycles** instead of its instructions -- every instruction at its state's CPI (Thumb `base_cpi`, ARM `arm_cpi`) plus the cycles the model adds for multiplies, load/store multiples and cache misses -- so the profile ranks code by modelled phone time, not by length. SKIP and LEN still count instructions; the file's counts are cycles x 100 (its header says so). GPUMODEL's charges are not CPU cycles and are not in it. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_prof`) | ngage-port, Asphalt 4 r50 |
| `EKA2L1_PCPROF_ON=pc[,pc...]`, `EKA2L1_PCPROF_OFF=pc[,pc...]` | off (ungated) | With `EKA2L1_PCPROF`: a gate. Only blocks run while it is open are credited (SKIP and LEN count those alone). It starts closed, opens at a block entry on an ON pc (hex) and closes at one on an OFF pc: a profile of one stretch of a frame between two known points -- every thread's blocks inside the stretch included, as they took the CPU from it. The header gives how many times it opened. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_prof`) | ngage-port, Asphalt 4 r52 |
| (with `EKA2L1_PCPROF_ON` and `EKA2L1_GPUMODEL`) | -- | While the profile gate is open the GPU model's charges are also summed apart, and each stats line is followed by a `gate open` line (calls, draws, binds, reads, posts and the microseconds charged by kind, a frame): how much of a gated stretch's time is modelled GL and post time, which credits no guest cycles to the profile. The gate stops toggling once the profile is written, so for this tally give a `EKA2L1_PCPROF_LEN` past the run. Every stats line is also followed by the host time a frame the emulated core spent with **no guest thread ready** (the scheduler's idle; with the gate, its own share too): the guest's waits, which credit no cycles either. | `common/src/gpumodel.cpp` (`set_gate_open`, `gate_add`, `add_idle_ns`), `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_prof::hit`), `kernel/src/scheduler.cpp` (`switch_context`) | ngage-port, Asphalt 4 round 89 |
| `EKA2L1_SVCTIME=1` (with `EKA2L1_GPUMODEL` and `EKA2L1_PCPROF_ON`) | off | Each guest system call's host time, by call number, summed while the profile gate is open; the top 12 (calls and microseconds a frame) are listed under each stats line: what services a gated stretch spends its host time in, which credits no guest cycles. | `kernel/src/libmanager.cpp` (`call_svc`), `common/src/gpumodel.cpp` (`add_svc_ns`) | ngage-port, Asphalt 4 round 89 |
| `EKA2L1_PCTRACE=lo:hi:path` | Every basic-block entry whose PC is in `[lo,hi)` as `(pc, sp)` word pairs; armed from the first entry at `EKA2L1_PCTRACE_START`, capped at `EKA2L1_PCTRACE_MAX`. With `EKA2L1_PCTRACE_REGS=pc,pc,...` (up to 48 PCs) also dumps `r0`–`r15` at those PCs to `<path>.regs` (at most `EKA2L1_PCTRACE_REGSMAX` entries, default 200k), wherever the PC is and after the cap, so a range that traces nothing (`0:4`) watches a whole run. `EKA2L1_PCTRACE_FLUSH=n` writes the buffer every `n` entries (1 to 4096, default 4096), so a run ended by SIGKILL keeps its tail. For finding where two runs of the same guest code part. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` | ngage-port r143 |
| `EKA2L1_BTRECVLOG=path` | Every step of a Bluetooth-over-IP stream receive, with host milliseconds: the guest's request (and the bytes already buffered), an immediate completion, the network thread's read start, a delivery, a completion, a cancel. For telling a receive the emulator never completes from one the guest never asks for. | `services/src/internet/protocols/socket.cpp` (`bt_recv_log`) | ngage-port |
| `EKA2L1_PCTRACE_REGRING=n` + `EKA2L1_PCTRACE_DUMPAT=pc` | With `EKA2L1_PCTRACE_REGS`: the register entries go round a ring of the last `n` in memory, written to `<path>.regs` (oldest first) when a block at `DUMPAT` is entered -- the moments before an event whose time is not known in advance. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_trace`) | ngage-port |
| `EKA2L1_PCTRACE_RING=n` + `EKA2L1_PCTRACE_DUMPAT=pc` | The `(pc, sp)` trace itself goes round a ring of the last `n` entries in `[lo,hi)` in memory instead of to the file, and is written, oldest first, then the trigger's own entry, when a block at `DUMPAT` is entered; once, after which nothing more is traced. The code path just before an event whose time is not known in advance. | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_trace`) | ngage-port, Asphalt 4 |
| `EKA2L1_MEMSNAP=addr:len:ms:path` (+ `_PC=lo:hi`, `_MAX=n`) | Every `ms` of host time, guest `[addr,addr+len)` to `path.NNNNN`, taken only while the PC is in `[lo,hi)` (the right process's address space); at most `n` (1000). For finding a game's state by comparing snapshots with its screen. `EKA2L1_MEMSNAP_AT=pc` instead takes them at the entry of the block at exactly `pc` (at most one every `ms`): a snapshot at a known moment, a frame's present (ngage-port, Asphalt 4 round 35). | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` | emulator |
| `EKA2L1_PCMEM=path` + `EKA2L1_PCMEM_AT=pc:reg:len,...` | At a block entry on one of the PCs (hex), the `len` bytes (hex, <=64 KB) at the address in `r<reg>` (decimal) are appended to `path` as (pc, address, len) words then the bytes. For reading a struct/argument a routine is entered with -- a render context, a surface base. At most 100k records. `pc:reg:len:off` (off hex) dumps at the pointer stored at `r<reg>+off` instead (a member array, a matrix a context points to), and `pc:reg:len:+off` at `r<reg>+off` (a table deep inside a large struct). With `EKA2L1_PCMEM_ARM=pc` (hex) nothing is recorded until a block at that PC is first entered (Asphalt 4: the race minimap +26E28, so a census is of race frames). | `cpu/src/dyncom/arm_dyncom_interpreter.cpp` (`pc_mem`) | ngage-port |
| `EKA2L1_BTDUMP=path` | Every Bluetooth-over-IP socket payload (`btinet_socket` send and completed receive), one line each: milliseconds, socket, `S`/`R`, length, hex. For reading what two instances say to each other. | `services/src/bluetooth/protocols/base_inet.cpp` | ngage-port r172 |
| `EKA2L1_WATCH=addr[:end]` | Guest writes into `[addr,end)` with value, PC and LR (capped ~400). | `cpu/src/dyncom/armstate.cpp` | emulator |
| `EKA2L1_WATCHVAL=v` | Narrows `EKA2L1_WATCH` to writes of value `v`. | same | emulator |
| `EKA2L1_WATCHPC=lo:hi` | Narrows `EKA2L1_WATCH` to writes from PC in `[lo,hi)`. | same | emulator |
| `EKA2L1_WATCHONCE=1` | off | With `EKA2L1_WATCH`, each writing PC is reported once (the first 64) instead of the first 400 stores: what code writes into a block at all -- a game's back buffer, say (ngage-port E1444: Asphalt 2's 63 writers). | `cpu/src/dyncom/armstate.cpp` (`ReportWatch`) | ngage-port |
| `EKA2L1_WATCHPTR=cell:off` | off | The write watch follows a pointer: each store of a new value to the word at `cell` (hex) moves the watched word to that value + `off` (hex), logged as `WATCHPTR: now ...`. For a heap object's field whose address differs run to run, named by a word the guest keeps (ngage-port, Asphalt 4 round 74: a wrecked car's heading +678, the takedown recorder keeping the wreck's address). Combine with `EKA2L1_WATCHONCE=1` for its writers. | `cpu/src/dyncom/armstate.cpp` (`RetargetWatch`) | ngage-port |
| `EKA2L1_WATCHPTRLEN=len` | 4 | With `EKA2L1_WATCHPTR`, the watch moved to each new pointer is a range of `len` bytes (hex) instead of a word: a buffer the guest reallocates, named by the word that keeps its address (ngage-port, Asphalt 4 round 89: the game's 565 frame, whose address differs from session to session, followed through the word the port keeps it in, 0x400700). | `cpu/src/dyncom/armstate.cpp` (`RetargetWatch`) | ngage-port |
| `EKA2L1_GPUMODEL_ASYNC=1` | off | With `EKA2L1_GPUMODEL`: a `glFlush` starts the tile render of what was drawn, which then runs beside the CPU (busy until its modelled time has passed, in host time at `EKA2L1_TIMESCALE`); a later `glReadPixels` / `glFinish` / swap pays only what is left, and draws made after the kick are owed at the read as before. A build that reads without a `glFlush` in between is charged as without the switch. For a renderer that reads back the previous frame's image (ngage-port, Asphalt 4 round 89 step 8: the 3D one render late). | `common/src/gpumodel.cpp` | ngage-port |
| `EKA2L1_WATCHARM=lo:hi` | off | With `EKA2L1_WATCH`, nothing is reported until a store into the watched range comes from a PC in `[lo,hi)` (checked before `WATCHVAL`/`WATCHPC`, so the arming store need not pass them): the writers after a known event rather than those of a boot or a menu (ngage-port, Asphalt 4 round 12: the race-time writers of the back buffer, armed by a span only the race track runs). | `cpu/src/dyncom/armstate.cpp` (`ReportWatch`) | ngage-port |
| `EKA2L1_WATCHGATE=addr` | off | A gate word inside the `EKA2L1_WATCH` range: a store of non-zero opens it, of zero closes it (logged). While open, each word of the watched range written is reported once with the PC, LR and SP of its first writer (`EKA2L1_WATCHMAX` caps the words, default 200000) -- every place a bracketed stretch of guest code writes, for a leak check of code that saves and restores state. With an `EKA2L1_RWATCH` range, reads are reported only while the gate is open, each (PC, word) pair once (the first 512). The gate can be the only word watched, and may lie outside the range. With `EKA2L1_WATCHONCE=1`, each writing PC is reported once while the gate is open (the first 256) instead of each word. (ngage-port, Asphalt 4 round 31: what the speculative half-step writes outside what it saves; which camera words the render reads; round 88: what writes the sky's rows between the first triangle and the composite.) | `cpu/src/dyncom/armstate.cpp` (`ReportWatch`, `ReportRead`) | ngage-port |
| `EKA2L1_RWATCH=addr` or `lo:hi` | Reads of the word at `addr` -- by LDR, LDRB/LDRH of any of its bytes, or an LDM that covers it -- first few, then only on change, with PC/LR. A range `lo:hi` reports each reading PC once (the first 64). `EKA2L1_RWATCH_PC=lo:hi` keeps only reads made by code in that range, one line each time it enters another 4 KB page: the extent and order of a checksum's window (ngage-port E1382, E1393). | same | emulator |
| `EKA2L1_INACTIVITY=1` | Counts guest `User::ResetInactivityTime` calls at the bridged SVC. | `kernel/src/svc.cpp` (`clear_inactivity_time`) | emulator |
| `EKA2L1_SCREEN` | Window-server screen instrument. | `services/src/window/window.cpp` | emulator |
| `EKA2L1_AUDIO_CAPTURE_DIR=dir` | Dumps played audio to `dir`. | `drivers/src/audio/audio.cpp` | emulator |
| `EKA2L1_AUDIO_NULL=1` | A headless run's audio pulled at a device's pace (on the guest clock, `EKA2L1_TIMESCALE` included) and discarded, so a guest that mixes or decodes its own sound does that work, as on a phone, instead of losing its stream to a missing device. | `drivers/src/audio/audio.cpp`, `drivers/src/audio/backend/wavcap/audio_wavcap.cpp` | ngage-port |

## Notes

- All of the above are also summarised in `CLAUDE.md` under "Known gaps"; this
  file is the activatable index. When the two disagree, the source is truth.
- `EKA2L1_CYCLETICK` was built to settle the N-Gage port's round-143 fight
  glitch (the game's archive loader branches on `User::TickCount`, which the
  emulator otherwise serves from jittery host wall time). See
  `.claude/ngage-port/BUGBOOK.md` §12.w: it made the bench deterministic (50 instr/us
  reliably live, 200 reliably dead), which is how the game's tick-seeded PRNG was
  found; the phone fix itself is in the port (`GAME_TICK_SEED_*`, KNOBS.md).
- Not a switch: the kernel's "Access violation reading/writing address" log line
  now also gives the guest's pc, lr and sp at the fault
  (`kernel_system::cpu_exception_handler`, `src/emu/kernel/src/kernel.cpp`). It
  named the faulting instruction of the N-Gage port's lifted car draw in one run
  (asphalt4 round 77).

## Patch maps

`src/patch/mediaclientaudiostream/group/mediaclientaudiostream.dll.map` gained
an `[epoc91]` section (ngage-port r158): without it an S60 3.0 firmware ran the
ROM's own audio-stream DLL instead of the emulator's stand-in, and an app's
`CMdaAudioOutputStream::NewL` resolved to an unrelocated `0x817f`. The N80
(RM-92) DLL exports the same 17 entries as 3.2's, and audio ran with the 3.1
order applied. A rebuild copies the maps into `build/bin/patch`, so edit the
source copy.

## A modelled N95 for the bench

`EKA2L1_CPUMODEL`, `EKA2L1_GPUMODEL` and `EKA2L1_TIMESCALE` (ngage-port, Asphalt 4 round 45)
together make the bench run at a modelled N95's proportions. The settings, recalibrated in round 50
against the phone's per-phase telemetry of one build (Asphalt 4 r50c: 5,346 race renders, every
phase of the render timed, and an in-race A/B of two pixel loops):

    EKA2L1_TIMESCALE=4 EKA2L1_CPUCAP=330 EKA2L1_CPUMODEL=175:85:21:4:5:135 \
    EKA2L1_GPUMODEL=3,20,150,8,2500,400,5,30,2300

That is a 330 MHz ARM1136 with Thumb code at 1.75 cycles an instruction and ARM code at 1.35
(the game is Thumb; the port, built `-marm -mtune=arm1136j-s -O2`, and most of the ROM are ARM),
an 85-cycle line fill and 21 cycles for a store that misses the cache; an MBX driver at 3 us a
call, 20 us a draw plus 150 ns a vertex, 8 us a texture bind; a frame's tile render 2.5 ms plus
400 ns a triangle (3DMark Mobile06 on an OMAP2420: 2.36 Mtris/s), the copy back 5 ns a byte, and
2.3 ms for the display post. How they were found: one parameter moved a run, the per-phase change
read off as the phase's count of Thumb instructions, ARM instructions, read misses and missed
stores, and the four fitted to the phone's phases by least squares. With them the bench's race
averages 72.5 ms a render against the phone's 72.7, and each phase is within 2-10% of the
phone's (3D, the readback, the composite's loop, the 2D overlay, and the rest). The 21-cycle
missed store stands in for the memory's write bandwidth (the model has no write-buffer drain) and
absorbs what the bench lacks; with the old 2 cycles, store-heavy streams (screen fills, the
display convert) cost almost nothing and instruction counts ruled them, which the phone did not
bear out (an ARMv6 convert with 2.5x fewer instructions saved ~0-1 ms on the phone, the old
model said 3). The round-45 settings, 300:30:2:4:5:160 and a 12 ns copy, matched the phone's
render call and frame interval but not its phases. Time is dilated 4x because this container's
interpreter cannot run the model in real time; `EKA2L1_CPUCAP_STATS=1` shows the host asleep
~70% of the time and behind the model by under 0.5%. Not modelled: an I-cache, the TLB,
per-instruction interlocks (the CPIs stand in for them), a write buffer, and the phone's audio
mixing (no audio device in a headless container).

## S60 3.0 direct screen access

Not a switch: always on, and only reached by an S60 3.0 (epoc91) firmware.
The emulator swaps in its own `scdv.dll` on 3.1 and up, but its patch map has
no `[epoc91]` section, so a 3.0 firmware runs the ROM's screen driver -- which
talks to the phone's LCD driver, `GenericLcd_Lcd.ldd`, through an
RBusLogicalChannel (ngage-port r159):

- **Kernel calls.** `0x82` ChannelCreate and `0x0A` ChannelRequest on the
  9.1/9.3 table (`svc_register_funcs_v93`), with `0x80`/`0x81`
  DeviceLoad/DeviceFree. The 9.x slow numbering is two lower than the ^3 list
  from 0x7D up. ChannelRequest follows us_exec.cpp: a positive function is
  DoControl(fn, a1, a2), a negative one DoRequest(~fn, status, args[0],
  args[1]), and KMaxTInt a cancel (stubbed). `kernel/src/svc.cpp`.
- **The LCD channel.** `ldd/src/lcd/lcd.cpp` (factory "Lcd", registered as
  `lcd` and `genericlcd`) answers what scdv asks, read off the N80 ROM's
  own LDD (its control dispatcher at 0xf80b7780): 0x1001 the frame buffer (the
  window server's screen chunk), 0x2001 the update session (a shared
  0x2000-byte chunk holding 0x1A0 dirty rectangles and their count at 0x1A00,
  the mode asked for, a mask of one bit per TDisplayMode, a flag and four
  orientation words; a mode outside the mask is KErrNotSupported), 0x2003
  flush, 0x2005 the mode, 0x2006 whether a mode is supported, 0x2008
  orientation 0, 0x200B scale 1. A flush (0x2003) and every request put the
  frame buffer on screen through `dispatch::update_screen`, the call the
  emulator's own scdv makes, then complete at once. Anything else is logged
  as `Unhandled Lcd control` (class `Ldd.Lcd`).

**LockedInc and LockedDec (fast execs 0x0A and 0x0B on 9.1).** S60 3.0's
euser, built for ARMv5, has RCriticalSection::Wait and ::Signal ask the
kernel for these (S60 3.1 and later use ldrex/strex). EKA2L1 had them in
its EKA1 tables only, so on a 3.0 firmware the first contended Wait blocked
for good (ngage-port: Glimmerati's black screen, BUGBOOK 14.i). Now on the
9.x table (`svc.cpp`, `locked_inc_32` / `locked_dec_32`). The
"Unimplement system call" message now carries the caller's pc, lr, r0 and
r1 (`lib_manager::call_svc`). Found while doing this and fixed with it:
slow exec 0x53 is User::InactivityTime on 9.1 and 9.3 alike (euser export 601
calls its stub on the RM-92 and the RM-409; 634, ResetInactivityTime --
measured -- calls the 0x54 beside it), unregistered until now, so the guest
read r0's leftover for the seconds idle; and `safe_inc_32` / `safe_dec_32`
(fast execs 0x15/0x16) moved the pointer, not the value, so a SafeInc never
counted. With both, a Glimmerati race on either firmware makes no
unimplemented kernel call at all.

## A window's new extent settles its direct screen access

Not a switch: always on (ngage-port r192). A window resized or moved while it
has a direct-screen client running has its visible region worked out at once
(`canvas_base::set_extent`, `services/src/window/classes/winuser.cpp`), so a
changed region aborts the client (`ETerminateRegion`) and it restarts on the
new one, as wserv's `CWsClientWindow::SetExtentL` does through
`CWsWindow::AbortDsaIfRequired` (nonnga `WINDOW.CPP` 391-421). Before, the
region was settled only at the next server redraw, which a window drawn
entirely by its DSA never asks for: an N95 slide's `SetExtentToWholeScreen`
left the client drawing in its old 240x240 grant here, where the phone aborts
and grants 320x240.

## A drawing command on an inactive window gc

Not a switch: always on. A graphics-context command other than Activate,
Deactivate or Free on a gc with no window attached now panics the client
**WSERV 9** (`EWservPanicGcNotActive`), as the S60 3.x window server does
(`CWsGc::CommandL` -> `DoDrawing0L`, `nonnga/SERVER/gc.cpp`). Every handler in
`services/src/window/classes/gctx.cpp` dereferences the window, so such a
command used to crash the emulator itself -- an EKA1 title calling the gc
through a GCC 2.x vtable slot reached `Clear()` before any `Activate`
(ngage-port E920). The check is in `graphic_context::execute_command` and
logs the opcode and the thread before the panic.

## A peer with no SDP responder up answers as an empty database

Not a switch: always on (`services/src/bluetooth/protocols/sdp/sdp_inet.cpp`).
A Bluetooth-over-IP friend whose midman answers but on whose SDP port nothing
listens -- here the ROM's `SdpServer`, which starts only with a guest's first
`RSdp::Connect`, so any instance not yet registering a service -- used to fail
the guest's SDP connect with `KErrCouldNotConnect`. A phone's Bluetooth stack
always answers SDP, with no records when it has none, so a TCP refusal
(`UV_ECONNREFUSED`) on that port now completes the connect, a service search
returns zero records, and an attribute request gets an SDP error. A joiner
that picked a friend not hosting yet went down an error path a phone never
takes and died there (ngage-port E1136-E1137).

## The inquiry address at the phones' offsets

`inquiry_info` (`services/include/services/bluetooth/protocols/common.h`) had
the IAC at user data +14 and the action at +18. S60 3.x phones' own
`bluetooth.dll` (RM-92, RM-409) read the major service class at +10, the major
device class at +12, the IAC at +16 and the action at +20 (the TSockAddr's +0x1a,
+0x1c, +0x20, +0x24), 6.1's layout; the struct is that now, held by a
`static_assert`. (For one commit it followed the later os/bt source's layout,
which no S60 3.x phone has.) ngage-port, round 173.

## A Bluetooth stream Write completes once it is queued

Not a switch: always on for Bluetooth-over-IP sockets (`btinet_socket::send`
sets `inet_socket::set_send_buffered`, `services/src/internet/protocols/
socket.cpp`). A phone's RFCOMM takes a Write into the mux's queue and ESock
completes the request once all of it is taken (`TRfcommStateOpen::Send`,
os/bt `rfcommstates.cpp`), so a short Write is complete before the writer
runs again. The emulator completed it only when its libuv thread had written
it to the host socket, so a guest that wrote twice in a row raced that thread:
Colin McRae's engine treats a send while the last Write still reads pending as
a lost link, and the host's Start (two messages back to back) went through or
dropped the session by chance (ngage-port E1161-E1163). The data is now copied,
the request completed at once, and the write queued to the libuv thread with
its own buffer; a later failure surfaces as the link's next receive error, as
on a device. (That ESock completes on queueing is read from the RFCOMM SAP's
contract; ESock's own source was not available.)

## A listen that succeeded read as failed

Not a switch: a bug fix (`inet_socket::set_listen_event`, `services/src/
internet/protocols/socket.cpp`). The libuv thread signalled the waiting
`listen()` before it stored the result, and the result field was never
initialised, so the guest thread could wake first and read garbage: an
intermittent `KErrGeneral` from `RSocket::Listen` on a socket that was
listening. Colin McRae's host left with -2 at "Host a Game" and sat behind
its wrapper's window for good about one run in five (ngage-port E1148-E1186).
The result is now stored first and starts at 0.

## A socket task that runs after the socket closed

Not a switch: a bug fix (`services/src/internet/protocols/socket.cpp`). A
receive cancel, a read delivery, a receive start or a send posted to the
libuv thread can run after the guest closed the socket, when `close_down()`
has already let the handle go; `uv_read_stop(NULL)` then crashed the whole
emulator (ngage-port E1194, mid-race). Each async step now checks the handle
and still completes the guest's request.

## Bluetooth over IP on a host without IPv6

Not a switch: always on. The Bluetooth emulation (`services/src/bluetooth/
protocols`) carried RFCOMM, L2CAP and SDP over IPv6 sockets only, so on a host
with no IPv6 -- a container, where every AF_INET6 socket fails EAFNOSUPPORT --
the first `RSocket::Bind` on a Bluetooth socket crashed the emulator
(`btinet_socket::bind` on an inet socket that was never created; ngage-port
E1100). `epoc::internet::host_supports_ipv6()` probes once; without IPv6 the
RFCOMM and L2CAP factories, the bind address, the discovery, SDP and asker
sockets use IPv4, and friend addresses stay IPv4 instead of being mapped -- both the ones learnt from a stranger's call and, since ngage-port E1121, the ones in the config's `internet-bluetooth-friends`, which `update_friend_list` used to prefix with `::ffff:` (so a direct-IP friend could never be asked for its device address and inquiry found nobody). And
`inet_socket::open` now reports libuv's own error on a failed init (it printed
`errno`) and frees the handle it never initialised, which used to reach
`uv_close` later.

- `EKA2L1_WATCHMAX=<n>`: the cap on reported writes of a plain `EKA2L1_WATCH` (400 by default; a word rewritten every frame filled it before its other writers showed, ngage-port E1471). `src/emu/cpu/src/dyncom/armstate.cpp`.

## A package that spells one new directory two ways

Not a switch: a fix, always on. The SIS installer resolved every file's host
path before it extracted any of them (`ss_interpreter::interpret`, through
`io_system::get_raw_path`). Resolution is case-insensitive against what is on
disk, but at that point nothing was. A package that names the same new
directory in two spellings therefore got two host directories. The N-Gage 2.0
app 1.40 does this (`!:\private\20007b39\backup_registration.xml` beside
`!:\Private\20007B39\Arena\config.xml`), and so does Asphalt 4
(`2001092b` and `2001092B`). On a case-sensitive host the two directories
hide each other: every later lookup resolves to one and never sees the
other's files. The PlayServer looked for `Arena\config.xml`, was sent to the
twin without it, and panicked **USER 8** (`TDes16::Replace(0, 1, "C")` on the
empty path it got back). No N-Gage 2.0 game started.

Each target is now resolved again at extraction, after the files before it are
on disk (`ss_interpreter::extract_target_info::virtual_path_`, resolved in the
extraction loop of `sis_script_interpreter.cpp`). A device with packages
already installed under the old code keeps its twin directories; reinstall
them. To find any: `find <drives> -type d | awk '{print tolower($0)}' | sort | uniq -d`.

## glReadPixels from a GL ES 1.1 context

`gl_read_pixels_emu` (`src/emu/dispatch/src/libraries/gles2/gles2.cpp`) resolved
the active context with `get_es2_active_context`, which returns null for any
context that is not GLES2. So `glReadPixels` from a GL ES 1.1 context silently
returned nothing -- the caller's buffer was left untouched. ES 1.1 has no user
framebuffer objects, so its read is in fact the simpler case: always the bound
surface. It now resolves the context with `get_es_shared_active_context` and
takes the FBO path only for a GLES2 context; an ES1.1 context reads its bound
surface (the pbuffer/window bitmap) as the no-FBO branch already did. ES2
behaviour is unchanged. Found building the Asphalt 4 MBX edition, whose ES1.1
pbuffer spike needs readback to verify on the bench; a real device's
libGLES_CM reads ES1.1 pixels too, so this is bench/device parity, not a hack.

## A backed-up window composites its attached (EGL) surface

A window-server client can create an **EGL window surface** on any client window;
EKA2L1 attaches the surface's presented bitmap to the canvas as
`background_surface_` (`canvas_base::attach_surface`), and `eglSwapBuffers`
publishes each GPU frame into it. `redraw_msg_canvas::draw` composited that
attachment (via `draw_surface`), but `bitmap_backed_canvas::draw` drew only its
own backing bitmap (`driver_win_id`) and, worse, bailed at the top when there was
no backing bitmap (`if (!driver_win_id ...) return false;`). So a GPU client that
presented purely through `eglSwapBuffers` on a **backed-up** window -- never
sending a bitmap handle, so `driver_win_id` stays 0 -- showed nothing: the
attached surface was never drawn.

`bitmap_backed_canvas::draw` now proceeds when either a backing bitmap or an
attached surface exists, draws the backing bitmap only if present, and then
composites `background_surface_` with `draw_surface` (a no-op when nothing is
attached). This mirrors the redraw canvas and is the path a DSA/N-Gage title with
no `CCoeControl` must use: a backed-up window takes no redraw events, so cone's
redrawer never touches its client handle (a redraw window's does, which on this
shared session corrupts the app at the first orientation -- see
`.claude/ngage-port/asphalt4/MBX.md`). Verified on RM-320: the Asphalt 4 GPU 3D
pass presents through a backed-up window across a full race including orientation
changes, no CONE/WSERV panic. `src/emu/services/src/window/classes/winuser.cpp`.

## The GL transfer-buffer pusher past 255 buffers (a hang)

`graphics_buffer_pusher` (`src/emu/dispatch/src/libraries/buffer_pusher.cpp`)
stages client-side vertex/index arrays for the GL ES emulation. Each `flush()`
uploads the staged buffers, then moves on to a fresh one (`current_buffer_++`,
adding a buffer of `size_per_buffer_` -- 4 MB for vertices) because the old ones
may still be in use; only `done_frame()`, called on a **swap** flush, starts over
at buffer 0. Both `current_buffer_` and `flush()`'s loop index were `uint8_t`. A
client that renders into a pbuffer and reads it back with `glReadPixels` -- which
flushes -- without ever calling `eglSwapBuffers` reaches 255: the index wraps,
`i <= current_buffer_` stays true, `i` can never equal `buffers_.size()`, and
`flush()` loops forever inside the HLE call holding the kernel lock. The guest
froze with the emulator UI still running. Found with gdb on a hung Asphalt 4 MBX
bench run (guest thread in `graphics_buffer_pusher::flush` <- `flush_to_driver`
<- `gl_read_pixels_emu`; the graphics thread idle in `request_queue::pop`). That
renderer reads back ~14 strips a frame, so it hung after ~18 GPU frames -- which
had been mistaken for the bench race simply being short.

Both are now `size_t`, and `gl_read_pixels_emu` recycles the pushers
(`egl_context_es_shared::recycle_transfer_buffers`, i.e. `done_frame()`) after a
successful read: the read is synchronous, so every draw that used the transfer
buffers has executed -- without that such a client would still allocate another
4 MB buffer on every flush, without bound. Verified on RM-320: the run that froze
at ~380 posts every time now climbs steadily (643 -> 2198 posts over 120 s) and
reaches lap 2 through the tunnel. A client that never swaps and never reads back
(no sync point at all) still grows the pushers; none is known. Files:
`buffer_pusher.{h,cpp}`, `gles_shared/def.h`, `gles2/gles2.cpp`.

## glReadPixels' second format pair (OES_read_format)

GL ES 1.1 (and 2.0) guarantees `glReadPixels` with `GL_RGBA`/`GL_UNSIGNED_BYTE` plus
one more format/type pair that the implementation names through
`GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES` / `GL_IMPLEMENTATION_COLOR_READ_TYPE_OES`.
EKA2L1 answered neither query (`GL_INVALID_ENUM`) and refused every surface read but
RGBA/UNSIGNED_BYTE (`GL_INVALID_OPERATION`), so a client that reads in the device's own
16-bit format could not run on the bench at all. The queries now answer
`GL_BGRA`/`GL_UNSIGNED_BYTE` -- what a Nokia N95 (PowerVR MBX) answers, measured on the
device (Asphalt 4 MBX round 10; an earlier version of this patch answered RGB/565, a
guess) -- in `get_data_impl` (`src/emu/dispatch/src/libraries/gles_shared/gles_shared.cpp`).
A surface read (window or pbuffer, no FBO) accepts RGBA/UNSIGNED_BYTE, BGRA/UNSIGNED_BYTE
(read as RGBA, then R and B swapped on the host) and RGB/UNSIGNED_SHORT_5_6_5 (the
driver's existing 16 bpp `read_bitmap`), in `gl_read_pixels_emu`
(`src/emu/dispatch/src/libraries/gles2/gles2.cpp`). Any other pair is still
`GL_INVALID_OPERATION`, as the spec has it. The guest is expected to ask, as the Asphalt 4
MBX renderer does. FBO reads are unchanged.
Verified on RM-320 (565 version): the renderer's probe read `GL_RGB`/`GL_UNSIGNED_SHORT_5_6_5`,
and its capture windows that read 565 composited the same picture as the RGBA ones (no
error, the scene correct and upright). BGRA version verified the same way: the probe reads
`GL_BGRA`/`GL_UNSIGNED_BYTE` and the windows that read BGRA composite the same picture as
the RGBA ones (Asphalt 4 MBX round 11 battery).

## The screen draws inherit a GLES context's state

Not a switch: a fix, always on. The emulated GLES contexts and the screen's own draws (the
direct-screen post over the screen texture, and `update_screen`'s posted framebuffer) share one
host GL context, and a guest context's flush leaves its state on it. The screen draws turned
clipping off and nothing else, so they drew with the guest's depth test, culling, stencil,
blend and colour mask. Once a game's last draw of a frame left the depth test on, every later
post failed it: the window stopped changing while the game, its menus and its posts ran on.
A device never lets a GLES context touch the screen's composition. Now both draws set each of
those states themselves (`screen_draw_state`, `src/emu/dispatch/src/screen.cpp`); the GLES
layer already sets its whole state again at the start of each of its command lists
(`init_context_state`), so the guest loses nothing. Found by the Asphalt 4 port's round 50: a
build that sets its GL capabilities lazily (only at a draw or clear) left the depth test on at
a frame's end and froze the bench window at the countdown; the game's own framebuffer, captured
in-run, showed the race going on. Verified: that build's menu run on the fixed emulator draws
the countdown, the race, the pause menu and every row, the confirm dialog, the main menu and
the garage.

## A headless bench's audio, and its pace under a timescale

A container with no sound device fails every cubeb stream ("Error trying to initialize cubeb
stream!"), and a guest whose audio library mixes in software -- the N-Gage runtime's ngiaudio --
then never mixes: a bench of such a title lacks the phone's audio work entirely (the Asphalt 4
port's N95 model, round 51: the phone's time outside the render's phases ran ~5 ms a render over
the model's, and a fit had to fold the gap into the store cost). `EKA2L1_AUDIO_NULL=1` gives each
stream the capture driver's pump with no file behind it. The pump (`wavcap`) also now waits one
interval (20 ms of the guest's audio) times `EKA2L1_TIMESCALE`, so the guest is asked for sound at
its own sample rate in its own time; before, a timescaled capture pulled D times too fast. The
stream's played position counts frames whether or not a file is written.

