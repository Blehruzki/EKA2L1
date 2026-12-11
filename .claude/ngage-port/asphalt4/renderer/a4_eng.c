/* a4_eng.c -- round 50: the game's engine in C. Each function here replaces the game's own (a veneer
 * at its entry, tools/injector.py: every symbol a4_engv_XXXXX), first as tools/lift.py drafts it --
 * exact, so a lockstep race against the game's own code must match it word for word -- and only then
 * changed (the step at 3x). Nothing here is compiled without A4_ENGINE. */
#ifdef A4_ENGINE
#include "a4_eng.h"
#if defined(A4_ENG3) && (defined(A4_HALFPHYS) || defined(A4_HALFSPEC))
#error "the 3x engine and the half-step machinery share scratch and cannot be built together"
#endif
#ifdef A4_STKPOISON
/* bench (phone round 68): every lifted function's frame filled with junk at its entry, as the phone's stack
 * holds what its GL driver and kernel calls left there (the bench's GL is the emulator's, off the guest stack):
 * a read of a slot this call never wrote then reads junk here too. Never a phone build. */
__attribute__((noinline)) void a4_stkpoison(uint32_t *p, uint32_t n)
{
    uint32_t x = ENG->dbg[7] | 1u;                   /* its state in the engine's block (the image has no data) */
    for (uint32_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; ((volatile uint32_t *)p)[i] = x; }
    ENG->dbg[7] = x;
}
#endif
#if defined(A4_CAMPROBE) || defined(A4_KEYPROBE) || defined(A4_VELPROBE) || defined(A4_CARSUB) || defined(A4_HELIREC) || defined(A4_TRAFDUMP) || defined(A4_SEGREC) || defined(A4_KICKREC) || defined(A4_TKREC) || defined(A4_HCREC)
__attribute__((noinline)) void a4_camp_emit(const void *r) { __asm__ volatile("" : : "r"(r) : "memory"); }
#endif
#ifdef A4_ENG3
/* the step loop's key handler (+25E8, bl at +167AE in +1670E): read before a whole step only -- a press
 * the handler latched on a substep would be gone by the step that acts on it */
extern const int32_t a4_hc_25e8;
#define GAMEFN_PH(ph) ((uint32_t)(uintptr_t)&(ph) + (uint32_t)(ph))
uint64_t a4_eng_keys(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3)
{
    uint32_t r23[2], stk[8] = { 0 };
    if (ENG->magic == ENG_MAGIC && ENG->cnt != 0u && ENG->sub + 1u < ENG->n) return 0;   /* the next step a substep */
#ifdef A4_LIVEKEYS
    ENG->kobj = r0; ENG->kmask = r1; ENG->kok = 1;   /* for the substeps' copy (eng_keys_peek) */
#endif
    return a4_eng_call(GAMEFN_PH(a4_hc_25e8), r0, r1, r2, r3, (uint32_t)(uintptr_t)stk, r23);
}
#endif
#if defined(A4_ENG6) && defined(A4_ENG3)
/* Round 73: the race update's step count (+15B1C, after it ran) in the game's slow motion. The game counts its steps
 * with the period scale x 7111 >> 8 -- at 512 a substep every 56.9 ms, the real steps between filled with +1300C (the
 * effects' frame counters, the camera). While the engine's steps are sixths (the step running is, or the next substep
 * begins one, which the scale makes a sixths step) every real step is a substep: n = m. And one +1300C a whole step,
 * as stock makes one a slowed step: m one more than n when these substeps include a sixths step's substep 3 -- its
 * middle, so the camera's two ticks a step fall three substeps apart (eng_cam_script). */
void a4_eng6_count(uint32_t race, int32_t *m, int32_t *n)
{
    uint32_t s, nn, k, ends = 0;
    if (ENG->magic != ENG_MAGIC || ENG->race != race || *m <= 0) return;
    if (*(volatile uint32_t *)(race + 0x84Cu) != 512u) return;
    if (ENG->cnt != 0u && ENG->n != 6u && ENG->sub + 1u < ENG->n) return;   /* a step of thirds still running */
    *n = *m;
    s = ENG->cnt == 0u ? 5u : ENG->sub; nn = ENG->cnt == 0u ? 6u : ENG->n;
    for (k = 0; k < (uint32_t)*n; k++) {
        if (s + 1u >= nn) { s = 0u; nn = 6u; } else s++;
        if (nn == 6u && s == 3u) ends++;
    }
    if (ends) *m = *n + 1;
}
#endif
#if defined(A4_ENG6) && defined(A4_ENG3)
/* Round 73: around +1300C (a4_gl.c a4_step_fill): the chase pose the game's own before it, its camera the next
 * target after it (eng_cam_mid) */
void a4_eng6_fill_pre(void) { if (ENG->magic == ENG_MAGIC && ENG->n == 6u) eng_cam_unblend(); }
void a4_eng6_fill_post(void) { if (ENG->magic == ENG_MAGIC && ENG->n == 6u) eng_cam_mid(); }
#endif
#if defined(A4_BENCH_SEEK) && defined(A4_ENG3)
/* bench (round 73, the seek driver): the traffic array +FB12 was last given (0 before the race's first traffic step) */
uint32_t a4_eng_traffic(void) { return ENG->magic == ENG_MAGIC && ENG->targ ? ENG->targ + GAME32(0xFEB4) : 0u; }
#endif
#if defined(A4_FRC3) && defined(A4_ENG3)
/* Phone round 76 (the owner after round 75: "whatever violent movement the car as an object does around its own axis
 * feels choppy", "the car snaps back in a clean turn"): FRC3's car words for this render, before it draws (a4_gl.c
 * A4_GL_FREC3 has the layout). The player car's angles as stored, its turn term +9F8, the matrix's forward axis +704
 * and side axis's height +714 as the render drew it (a4_eng_frc3_post), its velocity, keys and steering rate; then one other car: the car the camera placement follows (ENG->cam[2]) when that is not the
 * player's, else the wreck (+034 1 .. 1023, a wreck path running) nearest the camera, else the nearest race car --
 * its slot, place, angles and both axes. */
static inline uint32_t frc3_h(int32_t v) { return (uint32_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v) & 0xFFFFu; }
void a4_eng_frc3(uint32_t race, volatile uint32_t *e)
{
    const uint32_t pl = MEM32(race + 0x390u), pi = pl ? MEM32(pl + 0xCu) : 16u;
    const uint32_t pc = pi < 16u ? MEM32(race + 0x394u + 4u * pi) : 0u;
    const uint32_t fc = ENG->magic == ENG_MAGIC && ENG->camv ? ENG->cam[2] : 0u;
    const uint32_t ctx = MEM32(race + 0x38u), K = ctx ? MEM32(ctx + 0x1114u) : 0u;
    const int32_t cx = (int32_t)MEM32(race + 0x48u + 0x10u), cz = (int32_t)MEM32(race + 0x48u + 0x18u);
    uint32_t oc = 0u, os = 31u, fl = 0u, k;
    e[1] = ENG->cnt;
    e[2] = (ENG->sub & 15u) | (ENG->n & 15u) << 4 | (MEM32(race + 0x94u) & 0xFFu) << 8 | MEM32(race + 0x84Cu) << 16;
    for (k = 3u; k < 16u; k++) e[k] = 0u;
    if (pc) {
        e[3] = (MEM32(pc + 0x678u) & 0xFFFFu) | MEM32(pc + 0x9F8u) << 16;
        e[4] = (MEM32(pc + 0x674u) & 0xFFFFu) | MEM32(pc + 0x67Cu) << 16;
        e[7] = frc3_h((int32_t)MEM32(pc + 0x10u)) | frc3_h((int32_t)MEM32(pc + 0x18u)) << 16;
        e[8] = (K ? MEM32(K + 4u) & 0xFFFFu : 0u) | MEM32(pc + 0xA1Cu) << 16;
        /* the player's own wreck path (a crash): its frame, path, ease words, flags, segment */
        e[32] = (MEM32(pc + 0x34u) & 0xFFFFu) | MEM32(pc + 0x3Cu) << 16;
        e[33] = (MEM32(pc + 0x44u) & 0xFFFFu) | MEM32(pc + 0x48u) << 16;
        e[34] = (MEM32(pc + 0xB28u) & 0xFFFFu) | MEM32(pc + 0x1Cu) << 16;
    }
    e[30] = pc;                                      /* the player car, for a4_h_a434 during the render */
    if (fc && fc != pc) {
        for (k = 0; k < 16u; k++) if (MEM32(race + 0x394u + 4u * k) == fc) break;
        oc = fc; os = k < 16u ? k : 30u; fl = 1u;
    } else {
        int64_t bw = 0x7FFFFFFFFFFFLL, bn = 0x7FFFFFFFFFFFLL; uint32_t wc = 0u, ws = 31u, nc = 0u, ns = 31u;
        for (k = 0; k < 16u; k++) {
            const uint32_t c = MEM32(race + 0x394u + 4u * k), s = c ? MEM32(c + 0x34u) : 0xFFFFFFFFu;
            if (!c || c == pc || (s >= 1024u && s != 0xFFFFFFFFu)) continue;   /* +034 a pointer: not a car (-1: no path) */
            const int64_t dx = (int64_t)(int32_t)MEM32(c + 4u) - cx, dz = (int64_t)(int32_t)MEM32(c + 0xCu) - cz;
            const int64_t d = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
            if (s >= 1u && s < 1024u && d < bw) { bw = d; wc = c; ws = k; }
            if (d < bn) { bn = d; nc = c; ns = k; }
        }
        if (wc) { oc = wc; os = ws; fl = 2u; } else if (nc) { oc = nc; os = ns; }
    }
    if (oc) {
        const uint32_t s = MEM32(oc + 0x34u);
        e[9] = os | fl << 5 | (s > 511u ? 511u : s) << 7 | MEM32(oc + 0x678u) << 16;
        e[10] = (MEM32(oc + 0x674u) & 0xFFFFu) | MEM32(oc + 0x67Cu) << 16;
        e[11] = MEM32(oc + 4u); e[12] = MEM32(oc + 0xCu);
        /* the wreck's draw (+DD2A, +DEFE): its path frame +034, ease words +044 / +048, flags +B28, path +03C */
        e[13] = (MEM32(oc + 8u) & 0xFFFFu) | MEM32(oc + 0x34u) << 16;
        e[14] = (MEM32(oc + 0x44u) & 0xFFFFu) | MEM32(oc + 0x48u) << 16;
        e[15] = (MEM32(oc + 0xB28u) & 0xFFFFu) | MEM32(oc + 0x3Cu) << 16;
        e[35] = oc;                                  /* the car, for a4_h_a434 during the render */
#if defined(A4_WRECKPROBE) && defined(A4_WRECKFRAC)
        /* bench (round 77): the time the draw poses this wreck at (eng_wt8 of +048, x 256), in [34]'s high half */
        e[34] = (e[34] & 0xFFFFu) | (eng_wt8(oc, 0x48u) & 0xFFFFu) << 16;
#endif
    } else e[9] = 31u;
}
/* After the render: the player's step axes (+704 forward, +714 the side's height: +1971E's, two substeps behind the
 * heading -- the render does not draw from them, round 31 rone8) and the camera's pitch and roll */
void a4_eng_frc3_post(uint32_t race, volatile uint32_t *e)
{
    const uint32_t pl = MEM32(race + 0x390u), pi = pl ? MEM32(pl + 0xCu) : 16u;
    const uint32_t pc = pi < 16u ? MEM32(race + 0x394u + 4u * pi) : 0u;
    e[30] = (MEM32(race + 0x64u) & 0xFFFFu) | MEM32(race + 0x6Cu) << 16;   /* the camera's pitch, roll */
    if (pc) {
        e[5] = frc3_h((int32_t)MEM32(pc + 0x704u)) | frc3_h((int32_t)MEM32(pc + 0x70Cu)) << 16;
        e[6] = frc3_h((int32_t)MEM32(pc + 0x708u)) | frc3_h((int32_t)MEM32(pc + 0x714u)) << 16;
    }
}
#endif
#if defined(A4_FRC3) && defined(A4_ENG3)
/* The angles the render draws a car at: +A434 (car, &a, &b, &c, offset[3]) -- from the car draws +DBE0 and +E88C
 * (tools/injector.py) -- reads +678, adds the turn term +9F8 when the car slides (+818 / +824), the lean from +A04 ..
 * +A24 (and moves +A14 as it draws), and gives three angles and a position offset. Its outputs for the player car and
 * FRC3's other car go into this render's entry (a4_gl.c A4_GL_FREC3 [24..31]), the first call of the render each. */
uint32_t a4_h_a434_at(uint32_t car, int32_t *a, int32_t *b, int32_t *c, int32_t *o, uint32_t site)
{
    const uint32_t r = ((uint32_t (*)(uint32_t, int32_t *, int32_t *, int32_t *, int32_t *))GAMEFN(0xA434u))(car, a, b, c, o);
    volatile uint32_t *F3 = (volatile uint32_t *)A4_GL_FREC3;
    if (F3[0] != 0x33435246u) return r;
    volatile uint32_t *e = F3 + 4u + (F3[1] % A4_FREC3_N) * A4_FREC3_W;
    const uint32_t pc = e[30], oc = (e[9] & 31u) != 31u ? e[35] : 0u;
    uint32_t n = e[31];
    if (car && car == pc) {
        if ((n & 0xFFu) == 0u) {
            e[24] = frc3_h(*b) | frc3_h(*a) << 16; e[25] = frc3_h(*c) | frc3_h(o[0]) << 16;
            e[26] = frc3_h(o[1]) | frc3_h(o[2]) << 16;
            if (site) n |= 1u << 24;
        }
        if ((n & 0xFFu) < 255u) n++;
    }
    if (car && car == oc) {
        if (((n >> 8) & 0xFFu) == 0u) {
            e[27] = frc3_h(*b) | frc3_h(*a) << 16; e[28] = frc3_h(*c) | frc3_h(o[0]) << 16;
            e[29] = frc3_h(o[1]) | frc3_h(o[2]) << 16;
            if (site) n |= 1u << 25;
        }
        if (((n >> 8) & 0xFFu) < 255u) n += 1u << 8;
    }
    if (((n >> 16) & 0xFFu) < 255u) n += 1u << 16;
    e[31] = n;
    return r;
}
/* the hooks themselves, a4_h_a434_dbe0 / _e88c, are in a4_gl.c: the lifted car draw (+D3BA, round 77, included here)
 * declares its hooks as void (void) */
#endif
#if defined(A4_TELMARK) && defined(A4_ENG3)
/* Phone round 76: the owner's mark. The game's key-down (+1EE0) translates the runtime's key (+1D80: a bit of its key
 * word) to its own code; C, the clear key (0x4000, ck1 on the bench), has none and is dropped there, so the game never
 * sees it. Hooked at +1EE0's bl +1D80 (tools/injector.py): a press of C asks a4_tel.c for a mark capture. */
extern uint32_t a4_ntick(void);                      /* a4_gl.s: User::NTickCount */
uint32_t a4_key_down(uint32_t kobj, uint32_t key)
{
    if (key == 0x4000u) {                            /* a press of C, and when (a4_tel.c drops one a second old) */
        ((volatile uint32_t *)A4_MARK_STATE)[16] = a4_ntick();
        (*(volatile uint32_t *)A4_MARK_STATE)++;
    }
    return ((uint32_t (*)(uint32_t, uint32_t))GAMEFN(0x1D80u))(kobj, key);
}
#endif
#if defined(A4_TKREC) && defined(A4_ENG3)
/* bench (round 73, phone round 73's "stop motion in the takedown cams"): every render -- the frame, the engine's
 * count, substep | n << 8 | the scale (race+0x84C) << 16, the camera mode (race+0x94), the camera x and z (race+0x48's
 * +0x10, +0x18), the followed car's x and z (the camera placement's car, ENG->cam[2]), its heading +678 | its address's
 * low 16 bits << 16; then (round 74) its pitch, roll, height, the camera's height, and the first wrecked race car's
 * place, angles and matrix -- 32 words, a ring of 64 at 0x5A2000 (A4_SCRATCH_SIZE >= 0x1A6000) handed to a4_camp_emit */
void a4_eng_tkrec(uint32_t race, uint32_t frames)
{
    extern void a4_camp_emit(const void *);
#if defined(A4_TRAFDUMP) || defined(A4_SPRCEN) || defined(A4_SPINREC) || defined(A4_KICKREC)
    volatile uint32_t *rg = (volatile uint32_t *)0x005A8000u;   /* past the traffic dump's / sprite census's ring (A4_SCRATCH_SIZE >= 0x1AA000) */
#else
    volatile uint32_t *rg = (volatile uint32_t *)0x005A2000u;
#endif
    const uint32_t i = rg[0] & 63u, fc = ENG->camv ? ENG->cam[2] : 0u;
    volatile uint32_t *e = rg + 4u + 32u * i;
    uint32_t wc = 0u, k;
    e[0] = frames; e[1] = ENG->cnt; e[2] = ENG->sub | ENG->n << 8 | MEM32(race + 0x84Cu) << 16; e[3] = MEM32(race + 0x94u);
    e[4] = MEM32(race + 0x48u + 0x10u); e[5] = MEM32(race + 0x48u + 0x18u);
    e[6] = fc ? (MEM32(fc + 4u) & 0xFFFFu) | MEM32(fc + 0xCu) << 16 : 0u;
    e[7] = fc ? (MEM32(fc + 0x678u) & 0xFFFFu) | fc << 16 : 0u;
    /* round 74: the followed car's pitch +674, roll +67C, height, the camera's height; then the first wrecked race car
     * (+034 not -1) other than it: its address, x y z, pitch, heading, roll, its matrix +6D4's first four words, +034 */
    e[8] = fc ? MEM32(fc + 0x674u) : 0u; e[9] = fc ? MEM32(fc + 0x67Cu) : 0u; e[10] = fc ? MEM32(fc + 8u) : 0u;
    e[11] = MEM32(race + 0x48u + 0x14u);
    for (k = 0; k < 16u && !wc; k++) {
        const uint32_t c = MEM32(race + 0x394u + 4u * k);
        if (c && c != fc && MEM32(c + 0x34u) < 1024u) wc = c;                   /* a wreck path's frame (not a pointer) */
    }
#ifdef A4_TKREC_SELF
    /* bench (round 74): for EKA2L1_WATCHPTR on a wreck's heading -- any car, the followed one included (the player's
     * own crash: its camera 0x18 is a takedown's), whose wreck path is running (+034 1 .. 1023: tw2 found cars at 0
     * that were parked, not wrecked) */
    for (k = 0, wc = 0u; k < 16u && !wc; k++) {
        const uint32_t c = MEM32(race + 0x394u + 4u * k);
        if (c && MEM32(c + 0x34u) - 1u < 1023u) wc = c;
    }
#endif
    for (k = 12u; k < 32u; k++) e[k] = 0u;
    if (wc) {
        e[12] = wc; e[13] = MEM32(wc + 4u); e[14] = MEM32(wc + 8u); e[15] = MEM32(wc + 0xCu);
        e[16] = MEM32(wc + 0x674u); e[17] = MEM32(wc + 0x678u); e[18] = MEM32(wc + 0x67Cu);
        for (k = 0; k < 4u; k++) e[19u + k] = MEM32(wc + 0x6D4u + 4u * k);
        e[23] = MEM32(wc + 0x34u);
    }
    rg[2] = wc;                                  /* round 74: the wreck A4_SPINREC's entry probes watch */
    rg[0] = i + 1u;
    if (((i + 1u) & 63u) == 0u) {
        a4_camp_emit((const void *)(rg + 4u));
#ifdef A4_SPINREC
        a4_camp_emit((const void *)0x005A2010u);  /* the heading probes' ring as it stands (it fills slowly) */
#endif
    }
}
#endif
#define ENGV(x) uint64_t a4_engv_##x(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2, \
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7) \
    { return engr_##x(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, (uint32_t)(uintptr_t)__builtin_return_address(0)); }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wparentheses-equality"
#pragma clang diagnostic ignored "-Wself-assign"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wunused-label"
#if defined(A4_PAINTCHECK) || defined(A4_PAINTFAST)
#define a4_engv_29736 a4_paint_lifted_entry   /* the lifter's entry renamed: the painter's entry is below */
#endif
#if defined(A4_PAINTFAST) && !(defined(A4_ENG_29736) || defined(A4_ENG_ALL))
#error "A4_PAINTFAST replaces the lifted painter: build it with A4_ENG_29736 (or A4_ENG_ALL)"
#endif
#ifdef A4_LIFTCHECK
#if defined(A4_ALPHAHIST) || defined(A4_LEANCHECK) || defined(A4_DEFERCHECK) || defined(A4_REOCHECK) || defined(A4_BLITCHECK) || defined(A4_STRIPCHECK)
#error "A4_LIFTCHECK counts in census words 100-114, which that check uses too"
#endif
#ifndef A4_MESH
#error "A4_LIFTCHECK lists the mesh routine's inserts at a4_mesh_insert (A4_MESH)"
#endif
#if !defined(A4_NODIRECT_349F8) || ((defined(A4_ENG_349B0) || defined(A4_ENG_ALL)) && !defined(A4_NODIRECT_349B0))
#error "A4_LIFTCHECK checks at the veneers: build it with A4_NODIRECT_349F8 and, if the insert is lifted, A4_NODIRECT_349B0 (lifted callers, +CE8C's among them, then call through them)"
#endif
#define a4_engv_349F8 a4_lck_l349F8
#if defined(A4_ENG_349B0) || defined(A4_ENG_ALL)
#define a4_engv_349B0 a4_lck_l349B0
#endif
#endif
#ifdef A4_ABCYCLE13
#define a4_engv_349F8 a4_ab_l349F8      /* the lifter's entry renamed: the per-window switch is below */
#endif
#if defined(A4_INSFAST) || defined(A4_INSAB) || defined(A4_INSCHK)
#if !(defined(A4_ENG_349B0) || defined(A4_ENG_ALL)) || defined(A4_LIFTCHECK) || defined(A4_ABCYCLE13) || defined(A4_SPINREC)
#error "A4_INSFAST replaces the lifted insert's entry (A4_ENG_349B0 or A4_ENG_ALL; not with A4_LIFTCHECK's or A4_ABCYCLE13's renames, nor A4_SPINREC's entry probe)"
#endif
#if (defined(A4_INSAB) || defined(A4_INSCHK)) && !defined(A4_INSFAST)
#error "A4_INSAB and A4_INSCHK are A4_INSFAST's bench"
#endif
#if defined(A4_INSAB) && defined(A4_INSCHK)
#error "A4_INSCHK compares every call; A4_INSAB alternates them"
#endif
#if defined(A4_INSCHK) && (defined(A4_GCDCHK) || defined(A4_LISTCHK))
#error "A4_INSCHK's words at 0x4216E0 are A4_GCDCHK's and A4_LISTCHK's"
#endif
#define a4_engv_349B0 a4_ins_lifted_entry   /* the lifter's entry renamed: the hand insert's entry is below */
#endif
#ifdef A4_FASTXF
/* +345E4 by hand (round 50): the mesh routine's vertex transform and outcodes. For each 40-byte vertex from
 * r1 to r2: z = (m2 x + m5 y + m8 z) >> 14 + m11 (the matrix at cam+0x3C; model x y z at +0x18), outcode
 * 0x20 when z > lit (+349A4) or z <= lit (+349A8) -- then only z is stored -- else x and y (rows 0 and 1),
 * 0x10 when z > -64, and the four planes (cam+0xC/+0x10 and +0x18/+0x1C on y, +0x20/+0x28 and +0x2C/+0x34
 * on x, each with z) over 2^18 give 1, 2, 4, 8; stored: x +0xC, y +0x10, z +0x14, the outcode +0x24, +8
 * cleared; cam[0] = 0xFF and every outcode; r0 the OR of them. The game's code reads the matrix and planes
 * again for every vertex (its stores might reach them); here they are read once, when the vertices reach
 * neither (else the lifted one runs). Products wrap as MULS does. Checked by A4_LIFTCHECK (the mesh routine
 * whole against the game's). */
static uint64_t engi_345E4(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, uint32_t);
static uint64_t eng_h_345e4(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t sp, uint32_t *r23)
{
    const uint32_t cam = r0, vb = r1, ve = r2, m = L32(cam + 0x3Cu);
    if (vb > ve || !((ve <= cam || vb >= cam + 0x38u) && (ve <= m || vb >= m + 0x30u)) || ((vb | m | cam) & 3u))
        return engi_345E4(r0, r1, r2, r3, L32(sp), L32(sp + 4u), L32(sp + 8u), L32(sp + 12u), L32(sp + 16u), L32(sp + 20u),
                          L32(sp + 24u), L32(sp + 28u), r23, GAMEFN(0x34A10u));
    const int32_t m0 = (int32_t)L32(m), m1 = (int32_t)L32(m + 4u), m2 = (int32_t)L32(m + 8u), m3 = (int32_t)L32(m + 0xCu),
                  m4 = (int32_t)L32(m + 0x10u), m5 = (int32_t)L32(m + 0x14u), m6 = (int32_t)L32(m + 0x18u), m7 = (int32_t)L32(m + 0x1Cu),
                  m8 = (int32_t)L32(m + 0x20u), m9 = (int32_t)L32(m + 0x24u), m10 = (int32_t)L32(m + 0x28u), m11 = (int32_t)L32(m + 0x2Cu);
    const uint32_t a1 = L32(cam + 0xCu), b1 = L32(cam + 0x10u), a2 = L32(cam + 0x18u), b2 = L32(cam + 0x1Cu),
                   a3 = L32(cam + 0x20u), b3 = L32(cam + 0x28u), a4 = L32(cam + 0x2Cu), b4 = L32(cam + 0x34u);
    const int32_t zfar = (int32_t)GAMEW(0x349A4u), znear = (int32_t)GAMEW(0x349A8u);
    uint32_t any = 0, all = 0xFFu;
    uint32_t o1 = vb, o2 = ve, o3 = r3;             /* r1-r3 as the game's leaves them (the routine returns them when
                                                     * every vertex shares an outcode bit: liftfuzz.py caught a 0) */
    for (uint32_t v = vb; v != ve; v += 0x28u) {
        const uint32_t vx = L32(v + 0x18u), vy = L32(v + 0x1Cu), vz = L32(v + 0x20u);
        const uint32_t zp = (uint32_t)m2 * vx + (uint32_t)m5 * vy;
        const int32_t z = ((int32_t)(zp + (uint32_t)m8 * vz) >> 14) + m11;
        uint32_t oc;
        if (z > zfar || z <= znear) { oc = 0x20u; o1 = (uint32_t)zfar; o2 = (uint32_t)m8; o3 = zp; }
        else {
            const int32_t x = ((int32_t)((uint32_t)m0 * vx + (uint32_t)m3 * vy + (uint32_t)m6 * vz) >> 14) + m9;
            const int32_t y = ((int32_t)((uint32_t)m1 * vx + (uint32_t)m4 * vy + (uint32_t)m7 * vz) >> 14) + m10;
            oc = z > -64 ? 0x10u : 0u;
            if ((int32_t)(a1 * (uint32_t)y + b1 * (uint32_t)z) > 0x40000) oc |= 1u;
            if ((int32_t)(a2 * (uint32_t)y + b2 * (uint32_t)z) > 0x40000) oc |= 2u;
            if ((int32_t)(a3 * (uint32_t)x + b3 * (uint32_t)z) > 0x40000) oc |= 4u;
            const uint32_t p4 = a4 * (uint32_t)x + b4 * (uint32_t)z;
            if ((int32_t)p4 > 0x40000) oc |= 8u;
            o1 = (int32_t)p4 > 0x40000 ? 8u : p4; o2 = (uint32_t)x; o3 = 0x40000u;
            L32(v + 0xCu) = (uint32_t)x; L32(v + 0x10u) = (uint32_t)y;
        }
        any |= oc; all &= oc;
        L32(v + 0x24u) = oc; L32(v + 0x14u) = (uint32_t)z; L32(v + 8u) = 0;
    }
    L32(cam) = all;
    r23[0] = o2; r23[1] = o3;
    return ((uint64_t)o1 << 32) | any;
}
#endif
/* Round 89 step 9 (A4_STKMARGIN; mcr128: the race's __aeabi_memclr8, 0.85% of the frame, is the lifted functions' stack
 * arrays, which round 68's -ftrivial-auto-var-init=zero clears at every call). A lifted function's stk[N] is the eight
 * argument words at its top, the frame below them (the first eight instructions' push and sub sp), and a margin below
 * the frame (lift.py's 64 bytes). ENG_STKZ(lo, N - 8) names the margin's top: lo is 0 when sp goes lower after the
 * first eight instructions; in every function lifted so far it does not, so sp never goes below the frame and no stack
 * offset (Thumb's are >= 0) reaches the margin. With A4_STKMARGIN the array is left out of the zero-init and the frame
 * zeroed explicitly: every word the function can address holds what it held, the margin's clear is gone (engi_349B0's
 * whole one: its frame is its push, written before it is read). Without it the macros are empty: the build as before.
 * A4_STKMARGINCHK (bench): every access the lifted code makes through its accessors is tested against the function's
 * margin -- 'STK1' at 0x4216A0: [1] lifted calls, [2] accesses in a margin, [3] the last one's byte offset in stk, [4]
 * its function's return address; A4_STKMARGINMUT moves the margin's top up a word (the frame's lowest, which a push
 * writes), the check's own test. */
#if defined(A4_STKMARGINCHK) && (!defined(A4_STKMARGIN) || defined(A4_CRKCHK) || defined(A4_MIXCHK) || defined(A4_BBROWCEN))
#error "A4_STKMARGINCHK checks A4_STKMARGIN, in 'STK1' at 0x4216A0 (A4_CRKCHK's, A4_MIXCHK's and A4_BBROWCEN's words)"
#endif
#if defined(A4_STKMARGIN) && defined(A4_STKPOISON)
#error "A4_STKMARGIN zeroes the frame itself; A4_STKPOISON's junk is the other bench"
#endif
#if defined(A4_STKMARGINMUT) && !defined(A4_STKMARGINCHK)
#error "A4_STKMARGINMUT is A4_STKMARGINCHK's mutant"
#endif
#ifdef A4_STKMARGIN
#define ENG_STKNI __attribute__((uninitialized))
#ifdef A4_STKMARGINCHK
#ifdef A4_STKMARGINMUT
#define STKM_MUT 1u
#else
#define STKM_MUT 0u
#endif
static void a4_stkm_entry(void)
{
    volatile uint32_t *K = (volatile uint32_t *)0x004216A0u;
    if (K[0] != 0x314B5453u) { for (uint32_t k = 1; k < 8u; k++) K[k] = 0; K[0] = 0x314B5453u; }   /* 'STK1' */
    K[1]++;
}
static inline uintptr_t a4_stkm_chk(uintptr_t a, const uint32_t *stk, uintptr_t hi, uint32_t lr)
{
    if (a - (uintptr_t)stk < hi - (uintptr_t)stk) {
        volatile uint32_t *K = (volatile uint32_t *)0x004216A0u;
        K[2]++; K[3] = (uint32_t)(a - (uintptr_t)stk); K[4] = lr;
    }
    return a;
}
#define ENG_STKZ(lo, hi) const uintptr_t stkm_hi_ = (uintptr_t)&stk[(lo) + STKM_MUT]; a4_stkm_entry(); \
    for (uint32_t k_ = (lo); k_ < (hi); k_++) stk[k_] = 0
#define STKM_A(a) a4_stkm_chk((uintptr_t)(a), stk, stkm_hi_, lr0)
#undef MEM32
#undef MEM16
#undef MEM8
#undef MEMS16
#undef MEMS8
#undef L32
#undef L16
#undef L8
#undef LS16
#undef LS8
#undef S32
#undef S16
#undef S8
#undef SS16
#undef SS8
#define MEM32(a)  (*(volatile uint32_t *)STKM_A(a))
#define MEM16(a)  (*(volatile uint16_t *)STKM_A(a))
#define MEM8(a)   (*(volatile uint8_t *)STKM_A(a))
#define MEMS16(a) (*(volatile int16_t *)STKM_A(a))
#define MEMS8(a)  (*(volatile int8_t *)STKM_A(a))
#define L32(a)  (*(a4_u32a *)STKM_A(a))
#define L16(a)  (*(a4_u16a *)STKM_A(a))
#define L8(a)   (*(a4_u8a *)STKM_A(a))
#define LS16(a) (*(a4_s16a *)STKM_A(a))
#define LS8(a)  (*(a4_s8a *)STKM_A(a))
#define S32(o)  (*(a4_u32a *)STKM_A(spp + (o)))
#define S16(o)  (*(a4_u16a *)STKM_A(spp + (o)))
#define S8(o)   (*(a4_u8a *)STKM_A(spp + (o)))
#define SS16(o) (*(a4_s16a *)STKM_A(spp + (o)))
#define SS8(o)  (*(a4_s8a *)STKM_A(spp + (o)))
#else
#define ENG_STKZ(lo, hi) do { for (uint32_t k_ = (lo); k_ < (hi); k_++) stk[k_] = 0; } while (0)
#endif
#else
#define ENG_STKNI
#define ENG_STKZ(lo, hi) do { } while (0)
#endif
#define sp ((uint32_t)(uintptr_t)spp)     /* the lifted code's stack pointer as a value (lift.py: spp the pointer) */
#include "eng/lifted.c"
#ifdef A4_ENG7
/* round 89 step 5 (the owner: "lift the game's own code"): a second lift (renderer/eng/funcs7.txt, tools/lift.py -k
 * eng/lifted.c, no build flags: no edit or hook is inside these), its calls to the first lift's functions direct;
 * a build without A4_ENG7 is the first lift alone, byte for byte */
#if !defined(A4_ENG_ALL)
#error "A4_ENG7 lifts on top of A4_ENG_ALL's functions (it calls them directly)"
#endif
#include "eng/lifted7.c"
#endif
#undef sp
#ifdef A4_STKMARGINCHK
/* the checked accessors were the lifted code's (they name its stk): the plain ones again, as a4_eng.h has them */
#undef MEM32
#undef MEM16
#undef MEM8
#undef MEMS16
#undef MEMS8
#undef L32
#undef L16
#undef L8
#undef LS16
#undef LS8
#undef S32
#undef S16
#undef S8
#undef SS16
#undef SS8
#define MEM32(a)  (*(volatile uint32_t *)(uintptr_t)(a))
#define MEM16(a)  (*(volatile uint16_t *)(uintptr_t)(a))
#define MEM8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define MEMS16(a) (*(volatile int16_t *)(uintptr_t)(a))
#define MEMS8(a)  (*(volatile int8_t *)(uintptr_t)(a))
#define L32(a)  (*(a4_u32a *)(uintptr_t)(a))
#define L16(a)  (*(a4_u16a *)(uintptr_t)(a))
#define L8(a)   (*(a4_u8a *)(uintptr_t)(a))
#define LS16(a) (*(a4_s16a *)(uintptr_t)(a))
#define LS8(a)  (*(a4_s8a *)(uintptr_t)(a))
#define S32(o)  (*(a4_u32a *)(spp + (o)))
#define S16(o)  (*(a4_u16a *)(spp + (o)))
#define S8(o)   (*(a4_u8a *)(spp + (o)))
#define SS16(o) (*(a4_s16a *)(spp + (o)))
#define SS8(o)  (*(a4_s8a *)(spp + (o)))
#endif
#if defined(A4_INSFAST)
#undef a4_engv_349B0
/* Round 89 step 9 (A4_INSFAST; pfd128: engi_349B0, the ordering table's insert, 0.95% of the frame and the race's most
 * frequent clear, ~345 calls a render). +349B0 by hand, for a face whose depth key (its vtable's first word) is the
 * game's +3121E -- the only one the lift calls directly (DEVIRT); any other goes to the lifted function as before.
 * +3121E: the three corners' view z (corner words +0xC, +0x18, +0x24, each z at +0x14), r0 = -(the least), signed.
 * +349B0: k = r0 >> 3 (arithmetic); the face's flags (+4) bit 16 takes 16 off k, else bit 17 adds 16; k < 0 is 0;
 * k >= 4096 returns there (r0 k, r1 4096); else the face goes on bucket k's list (ctx +0x5C + 4k: the face's +8 the
 * old head, the head the face) and the byte at ctx + (k >> 6) + the word at +34DD0, +0x1C, is set to 1 (r0 that
 * address - 0x1C, r1 1). Only r0:r1 reach the game's caller through the veneer (the lifted entry's r2, r3 are the
 * C code's). The same loads, the same stores in the same order. A4_INSCHK: the prediction (no store) against the
 * lifted insert on every call -- 'INS1' at 0x4216E0: [1] calls taken, [2] r0:r1 differing, [3] the list or the byte
 * not as predicted, [4] the last differing k; A4_INSCHKMUT its own test (every 1024th prediction a bucket off).
 * A4_INSAB: the lifted on even renders, the hand one on odd (A4_PERF[PF_RENDERS]). */
#define INS_KEYFN(f) (L32(L32(f)) == GAMEFN(0x3121Eu))
static inline __attribute__((always_inline)) int32_t ins_key(uint32_t face, uint32_t *pr1)
{
    const int32_t a = (int32_t)L32(L32(face + 0xCu) + 0x14u), b = (int32_t)L32(L32(face + 0x18u) + 0x14u),
                  c = (int32_t)L32(L32(face + 0x24u) + 0x14u);
    int32_t m = a;
    if (b < m) m = b;
    if (c < m) m = c;
    int32_t k = (int32_t)(0u - (uint32_t)m) >> 3;
    const uint32_t f1 = L32(face + 4u);
    if (f1 & 0x10000u) k = (int32_t)((uint32_t)k - 16u);
    else if (f1 & 0x20000u) k = (int32_t)((uint32_t)k + 16u);
    *pr1 = 4096u;
    if (k < 0) k = 0;
    return k;
}
#ifndef A4_INSCHK
__attribute__((noinline)) static uint64_t ins_fast(uint32_t ctx, uint32_t face)
{
    uint32_t r1;
    const int32_t k = ins_key(face, &r1);
    if (k >= 4096) return ((uint64_t)r1 << 32) | (uint32_t)k;
    const uint32_t slot = (uint32_t)k * 4u + ctx;
    L32(face + 8u) = L32(slot + 0x5Cu);
    L32(slot + 0x5Cu) = face;
    const uint32_t r0 = (uint32_t)(k >> 6) + ctx + GAMEW(0x34DD0u);
    L8(r0 + 0x1Cu) = 1u;
    return ((uint64_t)1u << 32) | r0;
}
#endif
/* the lifted insert, apart: the eight stack words are then copied on its way only (in one function the compiler loaded
 * them all before the test) */
__attribute__((noinline)) static uint64_t ins_lifted(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0,
    uint32_t s1, uint32_t s2, uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7, uint32_t ra)
{
    return engr_349B0(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, ra);
}
uint64_t a4_engv_349B0(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    const uint32_t ra = (uint32_t)(uintptr_t)__builtin_return_address(0);
#if defined(A4_INSAB)
    if (!((*(volatile uint32_t *)0x00412C04u) & 1u)) return ins_lifted(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, ra);
#endif
#ifndef A4_INSCHK
    if (INS_KEYFN(r1)) return ins_fast(r0, r1);
    return ins_lifted(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, ra);
#else
    if (!INS_KEYFN(r1)) return ins_lifted(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, ra);
    {   volatile uint32_t *K = (volatile uint32_t *)0x004216E0u;
        if (K[0] != 0x31534E49u) { for (uint32_t k = 1; k < 8u; k++) K[k] = 0; K[0] = 0x31534E49u; }   /* 'INS1' */
        uint32_t p1;
        int32_t k = ins_key(r1, &p1);
#ifdef A4_INSCHKMUT
        if ((K[1] & 1023u) == 0u) k++;
#endif
        uint64_t pr = ((uint64_t)p1 << 32) | (uint32_t)k;
        uint32_t head = 0, bpos = 0;
        if (k < 4096) {
            head = L32((uint32_t)k * 4u + r0 + 0x5Cu);
            bpos = (uint32_t)(k >> 6) + r0 + GAMEW(0x34DD0u);
            pr = ((uint64_t)1u << 32) | bpos;
        }
        const uint64_t rl = ins_lifted(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7, ra);
        K[1]++;
        if (rl != pr) { K[2]++; K[4] = (uint32_t)k; }
        if (k < 4096 && (L32((uint32_t)k * 4u + r0 + 0x5Cu) != r1 || L32(r1 + 8u) != head || L8(bpos + 0x1Cu) != 1u)) {
            K[3]++; K[4] = (uint32_t)k;
        }
        return rl;
    }
#endif
}
#endif
#pragma clang diagnostic pop
#ifdef A4_ABCYCLE13
#undef a4_engv_349F8
/* Round 53: the lifted mesh routine against the game's own, a telemetry window each (a4_tel.c steps AB_FRONT,
 * 32768, and AB_MEMO, 65536, in the mode word, A4_PERF[PF_MODE] at 0x412C00): +349F8 lifted to ARM with the hand
 * transform (A4_FASTXF, which leaves out the game's projection helpers +523E6/A2/C4), or the game's Thumb replayed
 * past its veneer (a4_eng.s a4_orig_349F8, as A4_LIFTCHECK runs it) -- the same calls, the same results (lc53:
 * 30,857 calls compared, 0 differing). The insert +349B0 is the game's in both (round 53's first draft lifted
 * it too: its veneer and switch cost both window types ~0.35 ms on the model). AB_MEMO adds the corner memo
 * (a4_gl.c MEMO_ON) in the lifted windows: a phone's cost of the game's Thumb and its table reads against our
 * ARM, and the memo's own, inside one race. */
extern void a4_orig_349F8(void);
#define FRONT_ON() ((*(volatile uint32_t *)0x00412C00u & 32768u) != 0u)
uint64_t a4_engv_349F8(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    if (FRONT_ON()) return eng_349F8(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
    uint32_t stk[8] = { s0, s1, s2, s3, s4, s5, s6, s7 }, r23[2];
    return a4_eng_call((uint32_t)(uintptr_t)&a4_orig_349F8, r0, r1, r2, r3, (uint32_t)(uintptr_t)stk, r23);
}
#endif
#ifdef A4_CECHECK
#if defined(A4_LIFTCHECK) || defined(A4_BBCHECK) || defined(A4_MEMOCHECK)
#error "A4_CECHECK shares the census words 100-104 and 0x460000 with that check"
#endif
/* bench (round 50): +CE8C's loops by hand against the lifted ones (a4_eng.h ce_verts, ce_faces) */
static void ce_check(int which)
{
    volatile uint32_t *k = (volatile uint32_t *)0x00460000u, *ck = (volatile uint32_t *)0x00412D00u;
    if (k[0] != 1u + (uint32_t)which) return;
    k[0] = 0;
    uint32_t lo = k[1], n = k[2], d = 0;
    for (uint32_t i = 0; i < n / 4u; i++) d += L32(lo + 4u * i) != ((uint32_t *)0x00473F00u)[i];
#ifdef A4_CECHECK_MUTANT
    d++;
#endif
    ck[100 + 2 * which]++;
    if (d) ck[101 + 2 * which]++;
}
#endif
#ifdef A4_BBCHECK
/* bench (round 50): bb_row2 (a4_eng.h) against the lifted game walk, row for row -- census words [100] rows
 * compared, [101] not (over 1,024 pixels), [102] rows that differed, [103] pixels, [104] rows whose u
 * accumulator, x or end pixel differed */
#ifdef A4_LIFTCHECK
#error "A4_BBCHECK and A4_LIFTCHECK share the census words 100-104 and 0x460000"
#endif
static void bb_row2_check(uint32_t r0, uint32_t r12, uint8_t *spp)
{
    volatile uint32_t *bk = (volatile uint32_t *)0x00460000u, *ck = (volatile uint32_t *)0x00412D00u;
    if (!bk[0]) return;
    bk[0] = 0;
    const uint16_t *bB = (const uint16_t *)0x00460840u;
    uint32_t d0 = bk[1], n = bk[2], dd = 0;
    for (uint32_t k = 0; k < n; k++) dd += L16(d0 + 2u * k) != bB[k];
    ck[100]++;
    if (dd) { ck[102]++; ck[103] += dd; }
    if (L32(spp + 0x24u) != bk[3] || r12 != bk[4] || r0 != bk[5]) ck[104]++;
}
#endif
#ifdef A4_LIFTCHECK
#undef a4_engv_349F8
#undef a4_engv_349B0
/* Bench (round 50): the lifted 3D front end against the game's own, call for call, on the same input, as
 * A4_PAINTCHECK does the painter. Build with A4_SCRATCH_SIZE=0x7F000: the check's buffers are 0x460000-
 * 0x480000 -- [0] the insert list's mode (1 the game's run, 2 the lifted run: a4_mesh_insert lists
 * instead of inserting), [1] [2] each run's inserts, the two lists at 0x460010 and 0x464010 (2,048
 * each), the snapshots at 0x468100 and 0x473F00.
 * The mesh routine +349F8 (r0 the camera, r1 the vertices, r2 their count, r3 the faces, s0 their
 * count; with it +345E4, +523A2/C4/E6 and +3118E, inline in the lifted one) writes the camera's first
 * word, the vertices' projected words and outcodes (+345E4), the faces' flags (+4) and inserts each face
 * it keeps (+34ADC). All three saved, the game's run, its result kept, everything put back, the lifted
 * run, compared; then the lifted run's inserts made. Census words: [100] calls compared, [101] not
 * (too large, or inside another check), [102] calls whose memory differed, [103] bytes that differed,
 * [104] calls whose inserts differed, [105] calls whose r0 differed (no caller reads it: only noted).
 * The insert +349B0 (r0 the camera, r1 the face; the face's depth key, its vtable's first entry, inline
 * when it is +3121E) links the face into one of 4,096 slots (camera+0x5C) and marks one of 64 bytes
 * (camera+0x405C): run once, the slot found by the face it now holds, put back, the lifted run, compared.
 * One call in 16 (the slot search reads the whole table, three times): [106] calls compared, [107] not
 * (the face already in the table, or inside the mesh check), [108] calls that differed, [110] calls
 * neither run inserted (the key past the table), [111] calls left to the lifted one alone (the 15 in
 * 16). [3] counts the calls. */
#define LCK_SNAP 0xBE00u
static uint32_t lck_copy(uint8_t *dst, uint32_t a, uint32_t n, int out)   /* n a multiple of 4, a word-aligned */
{
    uint32_t *p = (uint32_t *)(uintptr_t)a, *q = (uint32_t *)dst;
    if (out) { for (uint32_t i = 0; i < n / 4u; i++) q[i] = p[i]; }
    else { for (uint32_t i = 0; i < n / 4u; i++) p[i] = q[i]; }
    return n;
}
static uint32_t lck_diff(const uint8_t *ref, uint32_t a, uint32_t n)       /* bytes that differ */
{
    const uint32_t *p = (const uint32_t *)(uintptr_t)a, *q = (const uint32_t *)ref; uint32_t d = 0;
    for (uint32_t i = 0; i < n / 4u; i++) {
        uint32_t x = p[i] ^ q[i];
        if (x) d += ((x & 0xFFu) != 0) + ((x & 0xFF00u) != 0) + ((x & 0xFF0000u) != 0) + ((x >> 24) != 0);
    }
    return d;
}
extern void a4_orig_349F8(void), a4_orig_349B0(void);
uint64_t a4_engv_349F8(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u, *lk = (volatile uint32_t *)0x00460000u;
    uint32_t vb = r2 * 0x28u, fb = s0 * 0x34u;
    if (lk[0] || r2 > 0x1000u || s0 > 0x1000u || 4u + vb + fb > LCK_SNAP || ((r0 | r1 | r3) & 3u)) {
        ck[101]++;
        return eng_349F8(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
    }
    uint8_t *A = (uint8_t *)0x00468100u, *B = (uint8_t *)0x00473F00u;
    uint32_t stk[8] = { s0, s1, s2, s3, s4, s5, s6, s7 }, r23[2];
    lck_copy(A, r0, 4u, 1); lck_copy(A + 4u, r1, vb, 1); lck_copy(A + 4u + vb, r3, fb, 1);
    lk[1] = 0; lk[0] = 1u;
    uint64_t ro = a4_eng_call((uint32_t)(uintptr_t)&a4_orig_349F8, r0, r1, r2, r3, (uint32_t)(uintptr_t)stk, r23);
    lk[0] = 0;
    lck_copy(B, r0, 4u, 1); lck_copy(B + 4u, r1, vb, 1); lck_copy(B + 4u + vb, r3, fb, 1);
    lck_copy(A, r0, 4u, 0); lck_copy(A + 4u, r1, vb, 0); lck_copy(A + 4u + vb, r3, fb, 0);
    lk[2] = 0; lk[0] = 2u;
    uint64_t rl = eng_349F8(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
    lk[0] = 0;
#ifdef A4_LIFTCHECK_MUTANT
    if (vb) MEM8(r1 + 0x10u) ^= 1u;                 /* the check's own test: one bit wrong a call */
#endif
    uint32_t d = lck_diff(B, r0, 4u) + lck_diff(B + 4u, r1, vb) + lck_diff(B + 4u + vb, r3, fb);
    uint32_t na = lk[1], nb = lk[2], bad = na != nb;
    volatile uint32_t *LA = (volatile uint32_t *)0x00460010u, *LB = (volatile uint32_t *)0x00464010u;
    for (uint32_t i = 0; !bad && i < nb && i < 2048u; i++) bad = LA[2u * i] != LB[2u * i] || LA[2u * i + 1u] != LB[2u * i + 1u];
    ck[100]++;
    if (d) { ck[102]++; ck[103] += d; }
    if (bad) ck[104]++;
    if ((uint32_t)ro != (uint32_t)rl) ck[105]++;
    for (uint32_t i = 0; i < nb && i < 2048u; i++)
        a4_mesh_insert((uint32_t *)(uintptr_t)LB[2u * i], (uint32_t *)(uintptr_t)LB[2u * i + 1u]);
    return rl;
}
#if defined(A4_ENG_349B0) || defined(A4_ENG_ALL)    /* round 53: the insert checked only where it is lifted */
static int32_t lck_slot(uint32_t cam, uint32_t face)
{
    int32_t k = -1;
    for (uint32_t i = 0; i < 4096u; i++)
        if (MEM32(cam + 0x5Cu + 4u * i) == face) { if (k >= 0) return -2; k = (int32_t)i; }
    return k;
}
uint64_t a4_engv_349B0(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u, *lk = (volatile uint32_t *)0x00460000u;
    if ((++lk[3] & 15u) != 0) { ck[111]++; return eng_349B0(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7); }
    if (lk[0] || ((r0 | r1) & 3u) || lck_slot(r0, r1) != -1) { ck[107]++; return eng_349B0(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7); }
    uint8_t f0[64], fa[64];
    uint32_t stk[8] = { s0, s1, s2, s3, s4, s5, s6, s7 }, r23[2];
    uint32_t l0 = MEM32(r1 + 8u);
    lck_copy(f0, r0 + 0x405Cu, 64u, 1);
    (void)a4_eng_call((uint32_t)(uintptr_t)&a4_orig_349B0, r0, r1, r2, r3, (uint32_t)(uintptr_t)stk, r23);
    int32_t ka = lck_slot(r0, r1);
    uint32_t la = MEM32(r1 + 8u);
    lck_copy(fa, r0 + 0x405Cu, 64u, 1);
    if (ka >= 0) MEM32(r0 + 0x5Cu + 4u * (uint32_t)ka) = la;
    MEM32(r1 + 8u) = l0; lck_copy(f0, r0 + 0x405Cu, 64u, 0);
    uint64_t rl = eng_349B0(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
#ifdef A4_LIFTCHECK_MUTANT
    MEM8(r0 + 0x405Cu) ^= 0x80u;
#endif
    int32_t kb = lck_slot(r0, r1);
    ck[106]++;
    if (ka != kb || MEM32(r1 + 8u) != la || lck_diff(fa, r0 + 0x405Cu, 64u)) ck[108]++;
    if (ka == -1 && kb == -1) ck[110]++;
    return rl;
}
#endif   /* the insert's check */
#endif
#if defined(A4_PAINTCHECK) || defined(A4_PAINTFAST)
#undef a4_engv_29736
#endif
#ifdef A4_PAINTFAST
/* The HUD sprite painter +29736 by hand (round 50), the lifted one's behaviour exactly -- clip, the flips,
 * the walk, every pixel's colour, alpha and store -- with what the game's code works out again for every
 * pixel worked out once a call: the sprite's format flags, its palette (the palette bank's entry, its
 * colour key, its colour table), the global alpha's scale of each of the 16 alpha levels, the effect mode,
 * the blend's masks; and for a paletted sprite of enough pixels each index's colour (565, the mode's effect
 * on it) in a table. Mode 2 (each channel through three divisions) is left to the lifted painter whole.
 * Checked against the game's own painter call for call by A4_PAINTCHECK. */
static inline uint32_t pf_mode(uint32_t c, uint32_t mode, uint32_t lit4)
{
    if (mode == 1u) {                                   /* +2996E: a grey from the three channels */
        uint32_t r = ((c << 16) >> 27) * 0x26u >> 7, g = ((c << 21) >> 27) * 0x4Cu >> 7, b = ((c << 27) >> 27) * 14u >> 7;
        uint32_t v = r + g + b;
        c = (v << 11) | ((v << 27) >> 21) | ((v << 27) >> 27);
        return (uint32_t)(int32_t)(int16_t)c;
    }
    if (mode == 3u) {                                   /* +29A4A: the channels inverted */
        uint32_t a = ~(c >> 11), b = ~(c >> 6), d = ~c;
        c = (a << 11) | ((b << 27) >> 21) | ((d << 27) >> 27);
        return (uint32_t)(int32_t)(int16_t)c;
    }
    if (mode == 4u) return lit4;                        /* +29960: one colour */
    return c;
}
struct pfw {
    uint32_t sx0, sx1, sy0, sy1, xdir, ydir, rowoff, dst, dstepb, rowskipb, sw;
    uint32_t isrc, csrc, asrc, key, ct, mode, lit4, m1, m3;
    const int32_t *AT;
};
/* the walk for one sprite format: PAL paletted, NIB 4-bit indices, APL an alpha plane, MODE the effect
 * applied (a paletted colour gets it when its index is first met) -- each a constant where it is called,
 * so each format is one loop with nothing in it the format does not need. The colours of a paletted
 * sprite in a table filled as the walk meets each index (the colour table read only where the game's
 * loop reads it); 16-bit entries and a bit an index, ~560 bytes of the thread's 20 KB stack (0x5000). */
/* Step 9 (A4_LUTNOINIT): a4_eng.c is built with every local zeroed (-ftrivial-auto-var-init=zero, phone round 68's
 * icy cars), and that cleared this 512-byte table on every painter call -- pf_walk's and pf_pal8_fwd's (mc128: 62% of
 * the bytes __aeabi_memclr8 clears, itself 0.8% of pfd126's frame). Neither reads an entry its bitset (lutv, cleared
 * explicitly) has not marked made, so the table is left as the stack holds it. */
#ifdef A4_LUTNOINIT
#define PF_NOINIT __attribute__((uninitialized))
#else
#define PF_NOINIT
#endif
static inline __attribute__((always_inline)) void pf_walk(const struct pfw *p, const int PAL, const int NIB, const int APL, const int MODE)
{
    uint16_t lut[256] PF_NOINIT;
    uint32_t lutv[8];
    if (PAL) for (uint32_t k = 0; k < (NIB ? 1u : 8u); k++) lutv[k] = 0;
    const uint32_t sx1 = p->sx1, xdir = p->xdir, dstepb = p->dstepb, key = p->key, ct = p->ct;
    const uint32_t isrc = p->isrc, csrc = p->csrc, asrc = p->asrc, mode = p->mode, lit4 = p->lit4, m1 = p->m1, m3 = p->m3;
    const int32_t *AT = p->AT;
    const int32_t a15 = AT[15];
    uint32_t sy = p->sy0, rowoff = p->rowoff, dst = p->dst;
    do {
        uint32_t sx = p->sx0;
        while (sx != sx1) {
            const uint32_t i = rowoff + sx;
            uint32_t c;
            int32_t al;
            if (PAL) {
                const uint32_t idx = NIB ? (L8(isrc + (uint32_t)((int32_t)i >> 1)) >> ((1u & ~i) << 2)) & 15u : L8(isrc + i);
                if ((lutv[idx >> 5] >> (idx & 31u)) & 1u) c = mode == 4u ? lit4 : (uint32_t)(int32_t)(int16_t)lut[idx];
                else {
                    c = pf_mode((uint32_t)(int32_t)(int16_t)(((L8(ct + 3u * idx + 2u) >> 3) << 11) | ((L8(ct + 3u * idx + 1u) >> 2) << 5) | (L8(ct + 3u * idx) >> 3)), mode, lit4);
                    lut[idx] = (uint16_t)c; lutv[idx >> 5] |= 1u << (idx & 31u);
                }
                al = idx == key ? 0 : a15;
            } else {
                c = (uint32_t)(int32_t)LS16(csrc + 2u * i);
                if (MODE) c = pf_mode(c, mode, lit4);
                al = a15;
            }
            if (APL) al = AT[(L8(asrc + (uint32_t)((int32_t)i >> 1)) >> ((1u & ~i) << 2)) & 15u];
            if (al == 15) L16(dst) = (uint16_t)c;
            else if (al != 0) {
                const uint32_t dv = L16(dst);
                const uint32_t c1 = (c & m1) | ((c & 0x7E0u) << 16), d1 = (dv & m1) | ((dv & 0x7E0u) << 16);
                const uint32_t t = (c1 - d1) * (uint32_t)al + (d1 << 4);
                L16(dst) = (uint16_t)(((t & m3) >> 4) | ((t & 0x7E000000u) >> 20));
            }
            dst += dstepb; sx += xdir;
        }
        dst += p->rowskipb;
        rowoff += p->sw * p->ydir;
        sy += p->ydir;
    } while (sy != p->sy1);
}
#ifdef A4_PAINTFWD
/* Round 88 (the 2D phase by cycles, New York, p2dny4: the painter's walk 36% of it, its two formats the HUD's and the
 * snow's): pf_walk's loop for a row walked forward into the screen (xdir 1, dstep 1 -- no flip across, no turn) kept
 * the walk's whole state live, and the compiler reloaded seven or nine words from the stack every pixel. These two
 * are the same per-pixel arithmetic with only what a forward row needs: source and screen pointers, the alpha
 * plane's byte and nibble. The game's masks 0xF81F and 0xF81F0 (+29E14, +29E18; the one colour +29A34 is 0x39C7)
 * read only a colour's low 16 bits, so the colour is read as an unsigned halfword. Checked against the game's own
 * painter call for call by A4_PAINTCHECK. */
static inline uint32_t pf_blend(uint32_t c, uint32_t dv, uint32_t al, uint32_t m1, uint32_t m3)
{
    const uint32_t c1 = (c & m1) | ((c & 0x7E0u) << 16), d1 = (dv & m1) | ((dv & 0x7E0u) << 16);
    const uint32_t t = (c1 - d1) * al + (d1 << 4);
    return ((t & m3) >> 4) | ((t & 0x7E000000u) >> 20);
}
/* colours with an alpha plane (PAL 0, APL 1, the colour as the source has it) */
static void __attribute__((unused)) pf_apl_fwd(const struct pfw *p)
{
    const uint32_t csrc = p->csrc, asrc = p->asrc, m1 = p->m1, m3 = p->m3;
    const int32_t *const AT = p->AT;
    const uint32_t n = p->sx1 - p->sx0, step = p->sw * p->ydir, skip = p->rowskipb;
    uint32_t sy = p->sy0, i0 = p->rowoff + p->sx0, dst = p->dst;
    do {
        const uint16_t *cp = (const uint16_t *)(uintptr_t)(csrc + 2u * i0);
        uint16_t *dp = (uint16_t *)(uintptr_t)dst;
        uint16_t *const de = dp + n;
        uint32_t i = i0;
        do {
            const int32_t al = AT[(L8(asrc + (uint32_t)((int32_t)i >> 1)) >> ((1u & ~i) << 2)) & 15u];
            if (al == 15) *dp = *cp;
            else if (al != 0) *dp = (uint16_t)pf_blend(*cp, *dp, (uint32_t)al, m1, m3);
            cp++; dp++; i++;
        } while (dp != de);
        dst += 2u * n + skip;
        i0 += step;
        sy += p->ydir;
    } while (sy != p->sy1);
}
/* 8-bit paletted, no alpha plane: the colour of each index made when the walk first meets it (as pf_walk), the
 * colour key's index skipped (al 0: nothing drawn, and its colour never needed) */
static void pf_pal8_fwd(const struct pfw *p)
{
    const int32_t a15 = p->AT[15];
    if (a15 == 0) return;                           /* every pixel's al 0 */
    uint16_t lut[256] PF_NOINIT;
    uint32_t lutv[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint32_t isrc = p->isrc, key = p->key, ct = p->ct, mode = p->mode, lit4 = p->lit4, m1 = p->m1, m3 = p->m3;
    const uint32_t n = p->sx1 - p->sx0, step = p->sw * p->ydir, skip = p->rowskipb;
    uint32_t sy = p->sy0, i0 = p->rowoff + p->sx0, dst = p->dst;
    do {
        const uint8_t *ip = (const uint8_t *)(uintptr_t)(isrc + i0);
        uint16_t *dp = (uint16_t *)(uintptr_t)dst;
        uint16_t *const de = dp + n;
        do {
            const uint32_t idx = *ip++;
            if (idx != key) {
                uint32_t c;
                if ((lutv[idx >> 5] >> (idx & 31u)) & 1u) c = lut[idx];
                else {
                    c = pf_mode((uint32_t)(int32_t)(int16_t)(((L8(ct + 3u * idx + 2u) >> 3) << 11) | ((L8(ct + 3u * idx + 1u) >> 2) << 5)
                                                             | (L8(ct + 3u * idx) >> 3)), mode, lit4);
                    lut[idx] = (uint16_t)c; lutv[idx >> 5] |= 1u << (idx & 31u);
                }
                if (a15 == 15) *dp = (uint16_t)c;
                else *dp = (uint16_t)pf_blend(c, *dp, (uint32_t)a15, m1, m3);
            }
            dp++;
        } while (dp != de);
        dst += 2u * n + skip;
        i0 += step;
        sy += p->ydir;
    } while (sy != p->sy1);
}
#ifdef A4_PAINTFWD2
/* Round 89 step 9 (pfd126: the two forward loops 4.9% of the frame on the six destinations): the same arithmetic with
 * less live. pf_apl_fwd's row loop kept the whole walk's state live and the compiler reloaded the colour mask from the
 * stack and rebuilt its constants every blended pixel; here a row is its own function holding only the row's state,
 * and the alpha plane is read a byte -- two pixels, high nibble first -- at a time (a pixel at an odd index first
 * or last done alone). pf_pal8_fwd's colours sit in one 32-bit table whose bit 16 says made (the bitset's word and the
 * halfword were two loads a pixel), and the alpha a sprite has (AT[15], one for every pixel) chooses the loop once.
 * Checked call for call against the game's own painter by A4_PAINTCHECK. */
static void __attribute__((noinline)) pf_apl_row(const uint16_t *cp, uint16_t *dp, uint32_t n, const uint8_t *ap,
    uint32_t odd, const int32_t *AT, uint32_t m1, uint32_t m3)
{
    if (odd) {                                      /* an odd first index: its low nibble alone */
        const int32_t al = AT[*ap++ & 15u];
        if (al == 15) *dp = *cp;
        else if (al != 0) *dp = (uint16_t)pf_blend(*cp, *dp, (uint32_t)al, m1, m3);
        cp++; dp++; n--;
    }
    for (; n >= 2u; n -= 2u) {
        const uint32_t b = *ap++;
        const int32_t a0 = AT[b >> 4], a1 = AT[b & 15u];
        if (a0 == 15) dp[0] = cp[0];
        else if (a0 != 0) dp[0] = (uint16_t)pf_blend(cp[0], dp[0], (uint32_t)a0, m1, m3);
        if (a1 == 15) dp[1] = cp[1];
        else if (a1 != 0) dp[1] = (uint16_t)pf_blend(cp[1], dp[1], (uint32_t)a1, m1, m3);
        cp += 2; dp += 2;
    }
    if (n) {                                        /* an even last index: its high nibble alone */
        const int32_t al = AT[*ap >> 4];
        if (al == 15) *dp = *cp;
        else if (al != 0) *dp = (uint16_t)pf_blend(*cp, *dp, (uint32_t)al, m1, m3);
    }
}
static void pf_apl_fwd2(const struct pfw *p)
{
    const uint32_t csrc = p->csrc, asrc = p->asrc, m1 = p->m1, m3 = p->m3;
    const int32_t *const AT = p->AT;
    const uint32_t n = p->sx1 - p->sx0, step = p->sw * p->ydir, skip = p->rowskipb;
    uint32_t sy = p->sy0, i0 = p->rowoff + p->sx0, dst = p->dst;
    do {
        pf_apl_row((const uint16_t *)(uintptr_t)(csrc + 2u * i0), (uint16_t *)(uintptr_t)dst, n,
                   (const uint8_t *)(uintptr_t)(asrc + (uint32_t)((int32_t)i0 >> 1)), i0 & 1u, AT, m1, m3);
        dst += 2u * n + skip;
        i0 += step;
        sy += p->ydir;
    } while (sy != p->sy1);
}
static void pf_pal8_fwd2(const struct pfw *p)
{
    const int32_t a15 = p->AT[15];
    if (a15 == 0) return;                           /* every pixel's al 0 */
    {   /* a small sprite (the snow's flakes) costs less in the bitset's loop than the table's clearing */
        const uint32_t rows = (uint32_t)((int32_t)(p->sy1 - p->sy0) * (int32_t)p->ydir);
        if (rows * (p->sx1 - p->sx0) < 512u) { pf_pal8_fwd(p); return; }
    }
    uint32_t lut[256];                              /* bit 16: made (1 KB of the thread's 20 KB stack) */
    for (uint32_t k = 0; k < 256u; k++) lut[k] = 0;
    const uint32_t isrc = p->isrc, key = p->key, ct = p->ct, mode = p->mode, lit4 = p->lit4, m1 = p->m1, m3 = p->m3;
    const uint32_t n = p->sx1 - p->sx0, step = p->sw * p->ydir, skip = p->rowskipb;
    uint32_t sy = p->sy0, i0 = p->rowoff + p->sx0, dst = p->dst;
    do {
        const uint8_t *ip = (const uint8_t *)(uintptr_t)(isrc + i0);
        uint16_t *dp = (uint16_t *)(uintptr_t)dst;
        uint16_t *const de = dp + n;
        if (a15 == 15) {
            do {
                const uint32_t idx = *ip++;
                if (idx != key) {
                    uint32_t c = lut[idx];
                    if (!(c & 0x10000u)) {
                        c = 0x10000u | (pf_mode((uint32_t)(int32_t)(int16_t)(((L8(ct + 3u * idx + 2u) >> 3) << 11)
                            | ((L8(ct + 3u * idx + 1u) >> 2) << 5) | (L8(ct + 3u * idx) >> 3)), mode, lit4) & 0xFFFFu);
                        lut[idx] = c;
                    }
                    *dp = (uint16_t)c;
                }
                dp++;
            } while (dp != de);
        } else {
            do {
                const uint32_t idx = *ip++;
                if (idx != key) {
                    uint32_t c = lut[idx];
                    if (!(c & 0x10000u)) {
                        c = 0x10000u | (pf_mode((uint32_t)(int32_t)(int16_t)(((L8(ct + 3u * idx + 2u) >> 3) << 11)
                            | ((L8(ct + 3u * idx + 1u) >> 2) << 5) | (L8(ct + 3u * idx) >> 3)), mode, lit4) & 0xFFFFu);
                        lut[idx] = c;
                    }
                    *dp = (uint16_t)pf_blend(c & 0xFFFFu, *dp, (uint32_t)a15, m1, m3);
                }
                dp++;
            } while (dp != de);
        }
        dst += 2u * n + skip;
        i0 += step;
        sy += p->ydir;
    } while (sy != p->sy1);
}
#ifdef A4_PAINTAB
/* bench (round 89 step 9): the old loops on even renders and the new on odd (A4_PERF[PF_RENDERS], 0x412C04, ticks at
 * the merge, before the HUD), each under its own name for the profile: the old pal8 loop copied as pf_pal8_old */
/* 8-bit paletted, no alpha plane: the colour of each index made when the walk first meets it (as pf_walk), the
 * colour key's index skipped (al 0: nothing drawn, and its colour never needed) */
static void __attribute__((noinline)) pf_pal8_old(const struct pfw *p)
{
    const int32_t a15 = p->AT[15];
    if (a15 == 0) return;                           /* every pixel's al 0 */
    uint16_t lut[256];
    uint32_t lutv[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint32_t isrc = p->isrc, key = p->key, ct = p->ct, mode = p->mode, lit4 = p->lit4, m1 = p->m1, m3 = p->m3;
    const uint32_t n = p->sx1 - p->sx0, step = p->sw * p->ydir, skip = p->rowskipb;
    uint32_t sy = p->sy0, i0 = p->rowoff + p->sx0, dst = p->dst;
    do {
        const uint8_t *ip = (const uint8_t *)(uintptr_t)(isrc + i0);
        uint16_t *dp = (uint16_t *)(uintptr_t)dst;
        uint16_t *const de = dp + n;
        do {
            const uint32_t idx = *ip++;
            if (idx != key) {
                uint32_t c;
                if ((lutv[idx >> 5] >> (idx & 31u)) & 1u) c = lut[idx];
                else {
                    c = pf_mode((uint32_t)(int32_t)(int16_t)(((L8(ct + 3u * idx + 2u) >> 3) << 11) | ((L8(ct + 3u * idx + 1u) >> 2) << 5)
                                                             | (L8(ct + 3u * idx) >> 3)), mode, lit4);
                    lut[idx] = (uint16_t)c; lutv[idx >> 5] |= 1u << (idx & 31u);
                }
                if (a15 == 15) *dp = (uint16_t)c;
                else *dp = (uint16_t)pf_blend(c, *dp, (uint32_t)a15, m1, m3);
            }
            dp++;
        } while (dp != de);
        dst += 2u * n + skip;
        i0 += step;
        sy += p->ydir;
    } while (sy != p->sy1);
}
#define PF_NEW() ((*(volatile uint32_t *)0x00412C04u) & 1u)
#else
#define pf_apl_fwd pf_apl_fwd2
#define pf_pal8_fwd pf_pal8_fwd2
#endif
#endif
#endif
static uint64_t a4_paint_fast(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    const uint32_t o = r0, surf = r1, d = s0, fl = s1;
#ifdef A4_SNOWREC
    {   /* bench: the painter's calls while a run is recorded (0x618C40: [0] which run, then 2 lists of 1,000 x 3) */
        volatile uint32_t *R = (volatile uint32_t *)0x00618C40u;
        if (R[0] == 1u || R[0] == 2u) {
            volatile uint32_t *L = R + 2u + (R[0] - 1u) * 3001u;
            if (L[0] < 1000u) { volatile uint32_t *e = L + 1u + 3u * L[0]; e[0] = r2; e[1] = r3; e[2] = d ^ (fl << 24) ^ L16(o + 0x38u); }
            L[0]++;
        }
    }
#endif
    a4_gl_hud();                                        /* edits.py ALWAYS at +2973A */
    int32_t sx0 = 0, sy0 = 0, w = LS16(d + 4u), h = LS16(d + 6u), sx1 = w, sy1 = h;
    const uint32_t px = L32(surf + 4u), W = L16(surf + 8u), H = L16(surf + 0xAu);
    if (LS16(surf + 0x38u) == -1) { L16(surf + 0x38u) = 0; L16(surf + 0x3Au) = 0; L16(surf + 0x3Cu) = (uint16_t)W; L16(surf + 0x3Eu) = (uint16_t)H; }
    const int32_t cx0 = LS16(surf + 0x38u), cx1 = (int32_t)((uint32_t)cx0 + (uint32_t)(int32_t)LS16(surf + 0x3Cu));
    const int32_t cy0 = LS16(surf + 0x3Au), cy1 = (int32_t)((uint32_t)cy0 + (uint32_t)(int32_t)LS16(surf + 0x3Eu));
    int32_t x = (int32_t)r2, y = (int32_t)r3;
    uint32_t rr1 = (uint32_t)cy1;
    if (x < cx0) { sx0 = (int32_t)((uint32_t)cx0 - (uint32_t)x); w = (int32_t)((uint32_t)w - (uint32_t)sx0); x = cx0; }
    if (y < cy0) { sy0 = (int32_t)((uint32_t)cy0 - (uint32_t)y); h = (int32_t)((uint32_t)h - (uint32_t)sy0); y = cy0; }
    {   int32_t e = (int32_t)((uint32_t)x + (uint32_t)w);
        if (e > cx1) { e = (int32_t)((uint32_t)e - (uint32_t)cx1); w = (int32_t)((uint32_t)w - (uint32_t)e); sx1 = (int32_t)((uint32_t)sx1 - (uint32_t)e); } }
    {   int32_t e = (int32_t)((uint32_t)y + (uint32_t)h);
        if (e > cy1) { e = (int32_t)((uint32_t)e - (uint32_t)cy1); h = (int32_t)((uint32_t)h - (uint32_t)e); sy1 = (int32_t)((uint32_t)sy1 - (uint32_t)e); rr1 = (uint32_t)sy1; } }
    if (w <= 0 || h <= 0) return ((uint64_t)rr1 << 32) | (uint32_t)sy0;
    uint32_t dstep = 1u, rowskip = W - (uint32_t)w;
    if (fl & 1u) { uint32_t t = (uint32_t)(int32_t)LS16(d + 4u) - (uint32_t)sx0; sx1 = (int32_t)(int16_t)(t - (uint32_t)w) - 1; sx0 = (int32_t)(t - 1u); }
    if (fl & 2u) { uint32_t t = (uint32_t)(int32_t)LS16(d + 6u) - (uint32_t)sy0; sy1 = (int32_t)(int16_t)(t - (uint32_t)h) - 1; sy0 = (int32_t)(t - 1u); }
    if (fl & 4u) {
        uint32_t t = (uint32_t)(int32_t)LS16(d + 6u) - (uint32_t)sy0; sy1 = (int32_t)(int16_t)(t - (uint32_t)h) - 1; sy0 = (int32_t)(t - 1u);
        dstep = W; rowskip = 1u - W * (uint32_t)w;
    }
    const int32_t xdir = sx0 < sx1 ? 1 : -1, ydir = sy0 < sy1 ? 1 : -1;
    uint32_t rowoff = (uint32_t)(int32_t)LS16(d + 4u) * (uint32_t)sy0;
    uint32_t dst = px + 2u * (W * (uint32_t)y + (uint32_t)x);
    if (sy0 == sy1) return ((uint64_t)1u << 32) | (uint32_t)sy0;
    /* from here the game's loop paints at least a pixel (w > 0: a row's walk is never empty); what it
     * reads again for every pixel is read once -- and only what it reads (liftfuzz.py: a draft that read
     * the object's mode before the clip faulted where the game, clipped away, reads nothing) */
    const uint32_t mode = L32(o + 0x34u);
    if (mode == 2u) return eng_29736(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
    const uint32_t pal8 = L8(d + 9u), nib = pal8 ? L8(d + 0xAu) : 0u, apl = L8(d + 8u);
    const uint32_t isrc = pal8 ? L32(d + 0x10u) : 0u, csrc = pal8 ? 0u : L32(d + 0xCu), asrc = apl ? L32(d + 0x14u) : 0u;
    const uint32_t m1 = GAMEW(0x29E14u), m3 = GAMEW(0x29E18u), lit4 = GAMEW(0x29A34u);
    const int32_t g = LS16(o + 0x38u);
    int32_t AT[16];
    for (uint32_t k = 0; k < 16u; k++) AT[k] = g == 15 ? (int32_t)k : (int32_t)((uint32_t)k * (uint32_t)g << 12) >> 16;
    uint32_t key = 0x10000u, ct = 0;                    /* key: past any index when not paletted */
    if (pal8) {
        uint32_t pal = L32(L32(o + 0x14u) + 4u * ((uint32_t)L8(o + 0xCu) * (uint32_t)L8(d + 0xBu) + (uint32_t)(int32_t)LS16(o + 0x24u)));
        key = (uint32_t)(int32_t)LS16(pal + 0xCu); ct = L32(pal + 8u);
    }
#ifdef A4_PAINTCEN
    {   /* bench (round 88, New York's snow): TIM2 [26+v] pixels and [32+v] calls by the walk's format -- v 0 4-bit
         * paletted with an alpha plane, 1 4-bit paletted, 2 8-bit paletted with an alpha plane, 3 8-bit paletted, 4
         * colours with an alpha plane, 5 colours; [38] the last call's w | h << 16 of format 4, [39] of format 3 */
        volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
        const uint32_t v = pal8 ? (nib ? (apl ? 0u : 1u) : (apl ? 2u : 3u)) : (apl ? 4u : 5u);
        if (T_[0] == 0x324D4954u) {
            T_[26u + v] += (uint32_t)w * (uint32_t)h; T_[32u + v]++;
            if (v == 4u) T_[38] = (uint32_t)w | (uint32_t)h << 16;
            if (v == 3u) T_[39] = (uint32_t)w | (uint32_t)h << 16;
        }
    }
#endif
    struct pfw P;
    P.sx0 = (uint32_t)sx0; P.sx1 = (uint32_t)sx1; P.sy0 = (uint32_t)sy0; P.sy1 = (uint32_t)sy1;
    P.xdir = (uint32_t)xdir; P.ydir = (uint32_t)ydir; P.rowoff = rowoff; P.dst = dst;
    P.dstepb = 2u * dstep; P.rowskipb = 2u * rowskip; P.sw = (uint32_t)(int32_t)LS16(d + 4u);
    P.isrc = isrc; P.csrc = csrc; P.asrc = asrc; P.key = key; P.ct = ct; P.mode = mode; P.lit4 = lit4;
    P.m1 = m1; P.m3 = m3; P.AT = AT;
#ifdef A4_PAINTFWD
    const int fwd = xdir == 1 && dstep == 1u;       /* a forward row into the screen: the two loops above */
#if defined(A4_PAINTCHECK) && defined(A4_PHTIMERS)
    {   /* bench: TIM2 [55] calls by pf_pal8_fwd, [56] by pf_apl_fwd, [57] painted by any other loop */
        volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
        if (T_[0] == 0x324D4954u) {
            if (fwd && pal8 && !nib && !apl) T_[55]++;
            else if (fwd && !pal8 && apl && mode != 1u && mode != 3u && mode != 4u) T_[56]++;
            else T_[57]++;
        }
    }
#endif
    if (pal8) { if (nib) { if (apl) pf_walk(&P, 1, 1, 1, 1); else pf_walk(&P, 1, 1, 0, 1); }
#ifdef A4_PAINTAB
                else { if (apl) pf_walk(&P, 1, 0, 1, 1); else if (fwd) { if (PF_NEW()) pf_pal8_fwd2(&P); else pf_pal8_old(&P); } else pf_walk(&P, 1, 0, 0, 1); } }
    else { int m0 = mode != 1u && mode != 3u && mode != 4u;     /* the colour as the source has it */
           if (apl) { if (m0) { if (fwd) { if (PF_NEW()) pf_apl_fwd2(&P); else pf_apl_fwd(&P); } else pf_walk(&P, 0, 0, 1, 0); } else pf_walk(&P, 0, 0, 1, 1); }
#else
                else { if (apl) pf_walk(&P, 1, 0, 1, 1); else if (fwd) pf_pal8_fwd(&P); else pf_walk(&P, 1, 0, 0, 1); } }
    else { int m0 = mode != 1u && mode != 3u && mode != 4u;     /* the colour as the source has it */
           if (apl) { if (m0) { if (fwd) pf_apl_fwd(&P); else pf_walk(&P, 0, 0, 1, 0); } else pf_walk(&P, 0, 0, 1, 1); }
#endif
           else { if (m0) pf_walk(&P, 0, 0, 0, 0); else pf_walk(&P, 0, 0, 0, 1); } }
#else
    if (pal8) { if (nib) { if (apl) pf_walk(&P, 1, 1, 1, 1); else pf_walk(&P, 1, 1, 0, 1); }
                else { if (apl) pf_walk(&P, 1, 0, 1, 1); else pf_walk(&P, 1, 0, 0, 1); } }
    else { int m0 = mode != 1u && mode != 3u && mode != 4u;     /* the colour as the source has it */
           if (apl) { if (m0) pf_walk(&P, 0, 0, 1, 0); else pf_walk(&P, 0, 0, 1, 1); }
           else { if (m0) pf_walk(&P, 0, 0, 0, 0); else pf_walk(&P, 0, 0, 0, 1); } }
#endif
    return ((uint64_t)(uint32_t)sy1 << 32) | (uint32_t)sy1;
}
#define PAINT_UT a4_paint_fast
#ifndef A4_PAINTCHECK
uint64_t a4_engv_29736(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{ return a4_paint_fast(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7); }
#endif
#else
#define PAINT_UT eng_29736
#endif
#ifdef A4_PAINTCHECK
/* Bench (round 50): the lifted HUD painter against the game's own, call for call, on the same input. The
 * frame is composited first (a4_gl_hud; the lifted painter's own call is then a no-op), the rows and
 * columns the sprite can reach (its rectangle on the surface) and the clip words it may set saved, the
 * game's painter run and its result kept, everything put back, the lifted one run, and the two results
 * compared. 0x412D00 (the census a capture carries): [115] calls compared, [116] calls not compared (the
 * rectangle past the buffers: 20 KB at the readback strip, 36 KB at the reorder's arrays -- both free
 * between a frame's composite and its next 3D pass), [117] calls that differed, [120] pixels that
 * differed, [121] calls whose clip words differed. */
extern void a4_paint_orig(void);
uint64_t a4_engv_29736(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7)
{
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
    uint32_t px = MEM32(r1 + 4u), W = MEM16(r1 + 8u), H = MEM16(r1 + 0xAu);
    int32_t x = (int32_t)r2, y = (int32_t)r3, w = (int16_t)MEM16(s0 + 4u), h = (int16_t)MEM16(s0 + 6u);
    int32_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w > (int32_t)W ? (int32_t)W : x + w, y1 = y + h > (int32_t)H ? (int32_t)H : y + h;
    a4_gl_hud();
#ifdef A4_PAINTCHECK_BIG
    /* round 51: a whole 320x240 surface's two copies past the phone layout's scratch (0x460000 up; build
     * with A4_SCRATCH_SIZE=0xAB000), so the calls the 20 KB buffers turned away are compared too */
#define PCK_MAX 153600u
    uint16_t *S = (uint16_t *)0x00460000u, *G = (uint16_t *)0x00486000u;
#else
#define PCK_MAX 20480u
    uint16_t *S = (uint16_t *)0x00403000u, *G = (uint16_t *)0x00415000u;
#endif
    if (x1 <= x0 || y1 <= y0 || !px || (uint32_t)((x1 - x0) * (y1 - y0) * 2) > PCK_MAX) {
        ck[116]++;
#ifdef A4_PHTIMERS
        if (((volatile uint32_t *)0x005C0F10u)[0] == 0x324D4954u) ((volatile uint32_t *)0x005C0F10u)[54]++;
#endif
        return PAINT_UT(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
    }
    volatile uint16_t *fb = (volatile uint16_t *)(uintptr_t)px;
    uint32_t rw = (uint32_t)(x1 - x0), n = 0, i;
    for (int32_t yy = y0; yy < y1; yy++) for (uint32_t k = 0; k < rw; k++) S[n++] = fb[(uint32_t)yy * W + (uint32_t)x0 + k];
    uint32_t c0 = MEM32(r1 + 0x38u), c1 = MEM32(r1 + 0x3Cu);
    uint32_t stk[8] = { s0, s1, s2, s3, s4, s5, s6, s7 }, r23[2];
    (void)a4_eng_call((uint32_t)(uintptr_t)&a4_paint_orig, r0, r1, r2, r3, (uint32_t)(uintptr_t)stk, r23);
    n = 0;
    for (int32_t yy = y0; yy < y1; yy++) for (uint32_t k = 0; k < rw; k++) G[n++] = fb[(uint32_t)yy * W + (uint32_t)x0 + k];
    uint32_t g0 = MEM32(r1 + 0x38u), g1 = MEM32(r1 + 0x3Cu);
    n = 0;
    for (int32_t yy = y0; yy < y1; yy++) for (uint32_t k = 0; k < rw; k++) fb[(uint32_t)yy * W + (uint32_t)x0 + k] = S[n++];
    MEM32(r1 + 0x38u) = c0; MEM32(r1 + 0x3Cu) = c1;
    uint64_t rr = PAINT_UT(r0, r1, r2, r3, s0, s1, s2, s3, s4, s5, s6, s7);
#ifdef A4_PAINTCHECK_MUTANT
    fb[(uint32_t)y0 * W + (uint32_t)x0] ^= 1u;      /* the check's own test: one pixel wrong a call */
#endif
    uint32_t d = 0;
    n = 0;
    for (int32_t yy = y0; yy < y1; yy++) for (uint32_t k = 0; k < rw; k++) { if (fb[(uint32_t)yy * W + (uint32_t)x0 + k] != G[n]) d++; n++; }
    ck[115]++;
    if (d) { ck[117]++; ck[120] += d; }
    if (MEM32(r1 + 0x38u) != g0 || MEM32(r1 + 0x3Cu) != g1) ck[121]++;
#ifdef A4_PHTIMERS
    {   /* round 88: the same counts in TIM2 [50..54] -- A4_BBPROBE's sprite table runs over census words 10-117 */
        volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
        if (T_[0] == 0x324D4954u) {
            T_[50]++; if (d) { T_[51]++; T_[52] += d; }
            if (MEM32(r1 + 0x38u) != g0 || MEM32(r1 + 0x3Cu) != g1) T_[53]++;
        }
    }
#endif
    (void)i;
    return rr;
}
#endif
#endif
#ifdef A4_SNOWFAST
/* Round 88 (phone round r90b, New York: the 2D phase ~5 ms longer every render, "the snow"; p2dny4, the 2D phase by
 * cycles: +286A4 15%, the runtime's divide 7-10%, +29ADA 4%, and the painter's per-call work): +286A4, called once a
 * render by +12992 (+129C8, before the blur), moves New York's 1,000 snowflakes and draws each through +29ADA (the
 * sprite's pieces of the flake's size, each through the painter +29736): ~115 of the 1,000 land on the screen. Here
 * the same routine, line for line -- the same values from the same game words, the game's own divide (+50E8C) for
 * the projection and its respawn (+285B8) -- and each piece drawn by the painter's entry only when the painter's own
 * clip (a4_paint_fast's first lines, the same arithmetic) leaves it pixels: a piece clipped away cost the whole call
 * chain and drew nothing. The composite and the clip rectangle's first setting, which the painter's first call
 * made, are made at the same point. +525A0 (a value over 100 by its reciprocal) is the same each flake of a render
 * and is done once. Checked against the game's routine on the same state every render by A4_SNOWCHECK. */
#ifndef A4_PAINTFAST
#error "A4_SNOWFAST draws through the painter's entry (A4_PAINTFAST)"
#endif
uint64_t a4_engv_29736(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t s1, uint32_t s2,
    uint32_t s3, uint32_t s4, uint32_t s5, uint32_t s6, uint32_t s7);
typedef int32_t (*snow_div_fn)(int32_t, int32_t);
typedef uint32_t (*snow_get_fn)(uint32_t, uint32_t);
typedef void (*snow_resp_fn)(uint32_t, uint32_t, uint32_t);
static int snow_paints(uint32_t surf, uint32_t d, int32_t x, int32_t y)   /* a4_paint_fast's clip: pixels left? */
{
    int32_t w = LS16(d + 4u), h = LS16(d + 6u);
    const int32_t cx0 = LS16(surf + 0x38u), cx1 = (int32_t)((uint32_t)cx0 + (uint32_t)(int32_t)LS16(surf + 0x3Cu));
    const int32_t cy0 = LS16(surf + 0x3Au), cy1 = (int32_t)((uint32_t)cy0 + (uint32_t)(int32_t)LS16(surf + 0x3Eu));
    if (x < cx0) { w = (int32_t)((uint32_t)w - ((uint32_t)cx0 - (uint32_t)x)); x = cx0; }
    if (y < cy0) { h = (int32_t)((uint32_t)h - ((uint32_t)cy0 - (uint32_t)y)); y = cy0; }
    { int32_t e = (int32_t)((uint32_t)x + (uint32_t)w); if (e > cx1) w = (int32_t)((uint32_t)w - ((uint32_t)e - (uint32_t)cx1)); }
    { int32_t e = (int32_t)((uint32_t)y + (uint32_t)h); if (e > cy1) h = (int32_t)((uint32_t)h - ((uint32_t)e - (uint32_t)cy1)); }
    return w > 0 && h > 0;
}
#ifdef A4_SNOWCHECK
#define SNOW_RESPAWN(self, k) snow_respawn_check((self), (k))
static void snow_respawn_check(uint32_t self, uint32_t k);
#else
#define SNOW_RESPAWN(self, k) ((snow_resp_fn)(uintptr_t)GAMEFN(0x285B8u))((self), (k), 0u)
#endif
static void snow_run(uint32_t self, uint32_t ctx)
{
    const uint32_t S = ((snow_get_fn)(uintptr_t)GAMEFN(0x19212u))(self, ctx);   /* +19212, as called (r0, r1) */
    const uint32_t G = L32(L32(S + 4u));
    const uint32_t X = L32(G + 0xF80u + 0x2Cu);
    const uint32_t C = L32(4u * L32(L32(X + 0x380u + 0x10u) + 0xCu) + X + 0x380u + 0x14u);   /* the player's car */
    const int32_t wind = (int32_t)L32(C + 0xB4u);
    const snow_div_fn idiv = (snow_div_fn)(uintptr_t)GAMEARM(0x50E8Cu);
    const int32_t n100 = (int32_t)((uint32_t)idiv((int32_t)((uint32_t)wind * 100u), (int32_t)L32(C + 0x7C0u + 0x28u)) << 7);
    /* +525A0's quotient: the high word of n * 0x51EB851F, >> 5, less n >> 31 */
    const int32_t q100 = (int32_t)(((int64_t)n100 * (int64_t)0x51EB851F) >> 32 >> 5) - (n100 >> 31);
    const uint32_t slot = self + 0x4E00u, tab = GAMEW(0x28808u), bx = GAMEW(0x2880Cu), by = GAMEW(0x28810u);
    int first = 1;
    for (uint32_t k = 0; k < 1000u; k++) {
        const uint32_t p = self + 20u * k;
        const int32_t z = (int32_t)L32(p + 0xCu);
        const int32_t fr = z < 512 ? (int32_t)((uint32_t)z * 6u) >> 9 : 0;
        {   const int32_t t = (int32_t)((uint32_t)z << 3);
            L16(L32(slot + 0x24u) + 0x38u) = (uint16_t)(14 - ((int32_t)((uint32_t)t + ((uint32_t)(t >> 31) >> 22)) >> 10)); }
        const int32_t W = (int32_t)L32(L32(ctx + 0x4Cu));
        const int32_t sx = (int32_t)((uint32_t)idiv((int32_t)(L32(p + 4u) * (uint32_t)W), z) + (uint32_t)(W >> 1));
        const int32_t H = (int32_t)L32(L32(ctx + 0x50u));
        const int32_t sy = (int32_t)((uint32_t)idiv((int32_t)(L32(p + 8u) * (uint32_t)H), z) + (uint32_t)(H >> 1));
        {   /* +29ADA(sprite, ctx, sx, sy, fr): the frame's pieces, each to the painter */
            const uint32_t spr = L32(slot + 0x24u);
            const uint32_t pl = L32(L32(spr + 0x1Cu) + 4u * (uint32_t)fr);
            for (int32_t q = 0; q < LS16(pl); q++) {
                const uint32_t pc = L32(L32(pl + 4u) + 4u * (uint32_t)q);
                const uint32_t fl = (uint32_t)(int32_t)LS16(pc + 4u), d = L32(pc + 8u);
                const int32_t x = (int32_t)((uint32_t)(int32_t)LS16(pc) + (uint32_t)sx);
                const int32_t y = (int32_t)((uint32_t)(int32_t)LS16(pc + 2u) + (uint32_t)sy);
                if (first) {                        /* what the painter's first call did before its clip */
                    first = 0;
                    a4_gl_hud();
                    if (LS16(ctx + 0x38u) == -1) {
                        L16(ctx + 0x38u) = 0; L16(ctx + 0x3Au) = 0; L16(ctx + 0x3Cu) = L16(ctx + 8u); L16(ctx + 0x3Eu) = L16(ctx + 0xAu);
                    }
                }
#ifdef A4_SNOWCHECK
                {   volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
#if defined(A4_SNOWMUTANT)
                    if (snow_paints(ctx, d, x, y)) {   /* bench: the check's own test -- the run's first visible piece left out */
                        if (T_[28] != 0x4D55544Eu) T_[28] = 0x4D55544Eu;
                        else { T_[57]++; a4_engv_29736(spr, ctx, (uint32_t)x, (uint32_t)y, d, fl, 0, 0, 0, 0, 0, 0); }
                    } else T_[58]++;
#else
                    if (snow_paints(ctx, d, x, y)) { T_[57]++; a4_engv_29736(spr, ctx, (uint32_t)x, (uint32_t)y, d, fl, 0, 0, 0, 0, 0, 0); }
                    else T_[58]++;
#endif
                }
#else
                if (snow_paints(ctx, d, x, y)) a4_engv_29736(spr, ctx, (uint32_t)x, (uint32_t)y, d, fl, 0, 0, 0, 0, 0, 0);
#endif
            }
        }
        const uint32_t a = L32(p + 0x10u), spd = L32(p + 0x14u);
        const int32_t nx = (int32_t)((uint32_t)((int32_t)((uint32_t)(int32_t)(int16_t)L32(tab + (((a + 0x200u) << 21) >> 19)) * spd) >> 14) + L32(p + 4u));
        L32(p + 4u) = (uint32_t)nx;
        const int32_t ny = (int32_t)((uint32_t)((int32_t)((uint32_t)(int32_t)(int16_t)L32(tab + ((a << 21) >> 19)) * spd) >> 14) + L32(p + 8u));
        L32(p + 8u) = (uint32_t)ny;
        if (wind) L32(p + 0xCu) = L32(p + 0xCu) - (uint32_t)q100;
        if ((uint32_t)nx + 0x200u >= bx || (uint32_t)ny + 0x200u >= by || (int32_t)L32(p + 0xCu) <= 0) SNOW_RESPAWN(self, k);
    }
}
#ifdef A4_SNOWCHECK
/* bench: the game's +286A4 and ours on the same state, every render. Saved first: the 1,000 flakes (20,000 bytes),
 * the screen, the flake sprite's alpha; the game's run, its results kept; all put back; ours run with each respawn
 * taking the game's respawned flake (rand is drawn once, by the game's run); then compared. TIM2 [50] renders
 * checked, [51] flake bytes differing, [52] renders with any, [53] screen pixels differing, [54] renders with any,
 * [55] our respawns, [56] flakes whose respawn ours and the game's disagree on, [57] pieces painted, [58] pieces
 * skipped (clipped), [59] the alpha differing. Copies at 0x5C4000-0x618C40 (A4_SCRATCH_SIZE 0x220000). */
#define SNC_P0 ((uint32_t *)0x005C4000u)            /* the flakes before (5,000 words) */
#define SNC_P1 ((uint32_t *)0x005C8E20u)            /* after the game's run */
#define SNC_S0 ((uint16_t *)0x005CDC40u)            /* the screen before (76,800 halfwords) */
#define SNC_S1 ((uint16_t *)0x005F3440u)            /* after the game's run (ends 0x618C40) */
static void snow_respawn_check(uint32_t self, uint32_t k)
{
    volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
    uint32_t same = 1;                              /* the game's flake as our move left it: the game did not respawn it */
    for (uint32_t q = 0; q < 5u; q++) same &= L32(self + 20u * k + 4u * q) == SNC_P1[5u * k + q];
    T_[56] += same;
    for (uint32_t q = 0; q < 5u; q++) L32(self + 20u * k + 4u * q) = SNC_P1[5u * k + q];
    T_[55]++;
}
void a4_snow(uint32_t self, uint32_t ctx)
{
    volatile uint32_t *T_ = (volatile uint32_t *)0x005C0F10u;
    const uint32_t px = L32(ctx + 4u), n = (uint32_t)L16(ctx + 8u) * (uint32_t)L16(ctx + 0xAu);
    if (T_[0] != 0x324D4954u || !px || n > 76800u) { snow_run(self, ctx); return; }
    const uint32_t spr = L32(self + 0x4E00u + 0x24u);
    a4_gl_hud();                                    /* the composite first: both runs draw over the same picture */
    for (uint32_t q = 0; q < 5000u; q++) SNC_P0[q] = L32(self + 4u * q);
    for (uint32_t q = 0; q < n; q++) SNC_S0[q] = L16(px + 2u * q);
    const uint32_t a0 = L16(spr + 0x38u);
#ifdef A4_SNOWGATE
    MEM32(0x005C30F0u) = 1u;                        /* bench: EKA2L1_WATCHGATE open over the game's run alone */
#endif
#ifdef A4_SNOWREC
    volatile uint32_t *R_ = (volatile uint32_t *)0x00618C40u;
    R_[2] = 0; R_[2u + 3001u] = 0; R_[0] = 1u;
#endif
    ((void (*)(uint32_t, uint32_t))(uintptr_t)GAMEFN(0x286A4u))(self, ctx);
#ifdef A4_SNOWGATE
    MEM32(0x005C30F0u) = 0u;
#endif
    const uint32_t a1 = L16(spr + 0x38u);
    for (uint32_t q = 0; q < 5000u; q++) SNC_P1[q] = L32(self + 4u * q);
    for (uint32_t q = 0; q < n; q++) SNC_S1[q] = L16(px + 2u * q);
    for (uint32_t q = 0; q < 5000u; q++) L32(self + 4u * q) = SNC_P0[q];
    for (uint32_t q = 0; q < n; q++) L16(px + 2u * q) = SNC_S0[q];
    L16(spr + 0x38u) = (uint16_t)a0;
#ifdef A4_SNOWREC
    R_[0] = 2u;
#endif
#ifdef A4_SNOWMUTANT
    T_[28] = 0;                                     /* bench: the first visible piece of this run is left out */
#endif
    snow_run(self, ctx);                            /* a flake the game respawned and ours did not differs below */
#ifdef A4_SNOWMUTANT
    L32(self + 4u) += 1u;                           /* bench: flake 0's x one off */
#endif
#ifdef A4_SNOWREC
    R_[0] = 0;
    {   /* [30] calls the game's run made, [31] ours, [32] the first index differing, [33..35] the game's entry there,
         * [36..38] ours; [29] renders whose lists differ */
        volatile uint32_t *A = R_ + 2u, *B = R_ + 2u + 3001u;
        uint32_t i = 0, m = A[0] < B[0] ? A[0] : B[0];
        if (m > 1000u) m = 1000u;
        while (i < m && A[1u + 3u * i] == B[1u + 3u * i] && A[2u + 3u * i] == B[2u + 3u * i] && A[3u + 3u * i] == B[3u + 3u * i]) i++;
        if (i < m || A[0] != B[0]) {
            T_[29]++; T_[30] = A[0]; T_[31] = B[0]; T_[32] = i;
            if (i < 1000u) { T_[33] = A[1u + 3u * i]; T_[34] = A[2u + 3u * i]; T_[35] = A[3u + 3u * i];
                             T_[36] = B[1u + 3u * i]; T_[37] = B[2u + 3u * i]; T_[38] = B[3u + 3u * i]; }
        }
    }
#endif
    uint32_t db = 0, dp = 0;
    for (uint32_t q = 0; q < 5000u; q++) db += L32(self + 4u * q) != SNC_P1[q];
    for (uint32_t q = 0; q < n; q++) dp += L16(px + 2u * q) != SNC_S1[q];
    if (dp) {   /* the differing pixels: [40] the first's index, [41] the game's | ours << 16, [42] before, [43] ours as
                 * before (we drew none there), [44] the game's as before (it drew none), [45] lowest | highest row << 16 */
        uint32_t f = 0xFFFFFFFFu, nb = 0, gb = 0, ylo = 0xFFFFu, yhi = 0;
        const uint32_t Wd = L16(ctx + 8u);
        for (uint32_t q = 0; q < n; q++) {
            const uint32_t o = L16(px + 2u * q);
            if (o == SNC_S1[q]) continue;
            if (f == 0xFFFFFFFFu) f = q;
            nb += o == SNC_S0[q]; gb += SNC_S1[q] == SNC_S0[q];
            uint32_t yy = 0, r = q; while (r >= Wd) { r -= Wd; yy++; }
            if (yy < ylo) ylo = yy;
            if (yy > yhi) yhi = yy;
        }
        T_[40] = f; T_[41] = SNC_S1[f] | (uint32_t)L16(px + 2u * f) << 16; T_[42] = SNC_S0[f];
        T_[43] += nb; T_[44] += gb; T_[45] = ylo | yhi << 16;
    }
    T_[50]++; T_[51] += db; T_[52] += db != 0; T_[53] += dp; T_[54] += dp != 0; T_[59] += L16(spr + 0x38u) != a1;
    T_[39] = px;                                    /* diagnosis: the screen's address */
}
#else
void a4_snow(uint32_t self, uint32_t ctx) { snow_run(self, ctx); }
#endif
#endif
#if defined(A4_MIXFAST) || defined(A4_MIXAB) || defined(A4_MIXCHK)
#include <stdint.h>
#if defined(A4_MIXCHK) && defined(A4_MIXAB)
#error "A4_MIXCHK compares every call; A4_MIXAB alternates them"
#endif
/* Round 89 step 9 (A4_MIXFAST): the game's sound mixer +49480, its per-sample loop (+4957E..+49660; pfd126: 2.2% of
 * the frame, on the audio worker) in our code. The game's loop takes each output sample in turn and, for it, each of
 * its <= 7 channels -- every channel field read from memory and written back a sample at a time, ~40 Thumb
 * instructions a channel and sample. A channel (its record: +0x08 volume, +0x0C length, +0x14 8-bit samples, +0x1C
 * fade-in step, +0x20 fade-out step, +0x24 loop, +0x28 position in 24.8, +0x2C state; its step at frame +0xC4) is
 * touched by no other channel, and a sample's sum is the channels' products added in 32 bits, the same in any order.
 * So here each channel runs over a block of samples with its fields in registers, adding into the block's sums, and
 * the block is then written as the game writes a sample (a4_mix_out). Each step of a channel is the game's own, in
 * the game's order; a channel that has ended (its position past its length) writes state 5 and fade 0 on every later
 * sample there and nothing else, so it stops at once. Two channel records closer than 0x30 bytes (one channel listed
 * twice) would see each other's writes within a sample: such a call takes mix_ref, the game's order word for word.
 * (A field another thread writes while the loop runs is seen by the game at some sample and here at a block's
 * start: the game's own timing of such a write is no more fixed.) Checked by A4_MIXCHK against the game's own loop. */
#define MIX_B 64u
#define MIXW(c, o) (((volatile uint32_t *)(c))[(o) / 4u])
static inline uint16_t mix_out(uint32_t acc, uint32_t gain)   /* +4963A: the sum's magnitude, low 16 bits halved, signed by gain */
{
    uint32_t g = gain;
    if ((int32_t)acc < 0) { g = 0u - gain; acc = 0u - acc; }
    return (uint16_t)(g * ((acc << 16) >> 17));
}
/* the game's order: each sample, each channel, every field through memory (aliased channel records) */
__attribute__((noinline)) static void mix_ref(uint32_t gsp, uint32_t nch, uint32_t ns, uint16_t *out)
{
    const uint32_t *chp = (const uint32_t *)(gsp + 0x14Cu), *stp = (const uint32_t *)(gsp + 0xC4u);
    const uint32_t gain = *(const uint32_t *)(gsp + 0x88u);
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t acc = 0;
        for (uint32_t j = 0; j < nch; j++) {
            const uint32_t c = chp[j];
            uint32_t ip = MIXW(c, 0x28) >> 8;
            if (MIXW(c, 0x0C) <= ip) { MIXW(c, 0x2C) = 5u; MIXW(c, 0x20) = 0u; continue; }
            uint32_t v = MIXW(c, 0x08), fading = 0;
            const uint32_t fo = MIXW(c, 0x20);
            if (fo) { v = (v * fo) >> 6; MIXW(c, 0x20) = fo - 1u; fading = 1u; }
            else { const uint32_t fi = MIXW(c, 0x1C); if (fi < 64u) { v = (v * fi) >> 6; MIXW(c, 0x1C) = fi + 1u; } }
            acc += v * (uint32_t)((int32_t)*(const uint8_t *)(MIXW(c, 0x14) + ip) - 128);
            const uint32_t pos = MIXW(c, 0x28) + stp[j];
            MIXW(c, 0x28) = pos; ip = pos >> 8;
            const uint32_t loop = MIXW(c, 0x24);
            if (!loop && MIXW(c, 0x0C) <= ip + 64u && !fading) { MIXW(c, 0x20) = 64u; MIXW(c, 0x2C) = 5u; }
            const uint32_t len = MIXW(c, 0x0C);
            if (len <= ip) {
                if (loop == 1u) MIXW(c, 0x28) = pos - (len << 8);
                else { MIXW(c, 0x2C) = 5u; MIXW(c, 0x20) = 0u; }
            }
        }
        out[i] = mix_out(acc, gain);
    }
}
/* one channel over n samples of a block, its fields in registers. A sample in the common state -- no fade-out
 * running (fade 0), the fade-in done (fin >= 64), the position before the end (pos < len << 8: the game's first test)
 * and the next one below where the game would begin the fade-out or end the sound (for loop 0, (len - 64) << 8: its
 * test len <= ip + 64; otherwise len << 8) -- changes nothing but the sum and the position: the volume is the
 * channel's, and neither test after the step holds. Those samples take the short loop (a position that wraps past
 * 2^32 compares below the limit, as the game's ip does); every other sample the game's steps in full. */
__attribute__((noinline)) static void mix_chan(uint32_t c, uint32_t step, uint32_t *acc, uint32_t n)
{
    uint32_t pos = MIXW(c, 0x28), fin = MIXW(c, 0x1C), fade = MIXW(c, 0x20), state = MIXW(c, 0x2C);
    const uint32_t vol = MIXW(c, 0x08), len = MIXW(c, 0x0C), loop = MIXW(c, 0x24);
    const uint8_t *const data = (const uint8_t *)MIXW(c, 0x14);
    const uint32_t plim = len < 0x01000000u ? len << 8 : 0u;          /* 0: the short loop never taken */
    const uint32_t lim = loop ? plim : len > 64u ? plim - (64u << 8) : 0u;
    uint32_t k = 0;
    while (k < n) {
        if (!fade && fin >= 64u && pos < plim) {
            while (k < n) {
                const uint32_t np = pos + step;
                if (np >= lim) break;
                acc[k] += vol * (uint32_t)((int32_t)data[pos >> 8] - 128);
#ifdef A4_MIXCHK_MUTANT
                if (k == 0) acc[k] += 2u;               /* the check's own test: a block's first sum off by two */
#endif
                pos = np; k++;
            }
            if (k == n) break;
        }
        uint32_t ip = pos >> 8;
        if (len <= ip) { state = 5u; fade = 0u; break; }   /* ended: the same two stores on every later sample */
        uint32_t v = vol, fading = 0;
        if (fade) { v = (v * fade) >> 6; fade--; fading = 1u; }
        else if (fin < 64u) { v = (v * fin) >> 6; fin++; }
        acc[k] += v * (uint32_t)((int32_t)data[ip] - 128);
#ifdef A4_MIXCHK_MUTANT
        if (k == 0) acc[k] += 2u;
#endif
        pos += step; ip = pos >> 8;
        if (!loop && len <= ip + 64u && !fading) { fade = 64u; state = 5u; }
        if (len <= ip) {
            if (loop == 1u) pos -= len << 8;
            else { state = 5u; fade = 0u; }
        }
        k++;
    }
    MIXW(c, 0x28) = pos; MIXW(c, 0x1C) = fin; MIXW(c, 0x20) = fade; MIXW(c, 0x2C) = state;
}
/* the loop's work for the frame at gsp (the game's sp at +4957E) and nch channels, into out */
static void mix_run(uint32_t gsp, uint32_t nch, uint32_t ns, uint16_t *out)
{
    const uint32_t *chp = (const uint32_t *)(gsp + 0x14Cu), *stp = (const uint32_t *)(gsp + 0xC4u);
    for (uint32_t j = 0; j < nch; j++)
        for (uint32_t k = j + 1u; k < nch; k++)
            if (chp[j] - chp[k] + 0x2Fu < 0x5Fu) { mix_ref(gsp, nch, ns, out); return; }   /* |a - b| < 0x30 */
    const uint32_t gain = *(const uint32_t *)(gsp + 0x88u);
    uint32_t acc[MIX_B];
    for (uint32_t i0 = 0; i0 < ns; i0 += MIX_B) {
        const uint32_t n = ns - i0 < MIX_B ? ns - i0 : MIX_B;
        for (uint32_t k = 0; k < n; k++) acc[k] = 0;
        for (uint32_t j = 0; j < nch; j++) mix_chan(chp[j], stp[j], acc, n);
        for (uint32_t k = 0; k < n; k++) out[i0 + k] = mix_out(acc[k], gain);
    }
}
static uint32_t mix_ns(uint32_t gsp)               /* +4957E: the samples, (*[sp + 0x1E8]) asr 1, compared unsigned */
{
    return (uint32_t)(*(const int32_t *)*(const uint32_t *)(gsp + 0x1E8u) >> 1);
}
#ifndef A4_MIXCHK
/* a4_tramp.s a4_mix_tramp: the game's whole loop, then +49514's epilogue */
void a4_mix(uint32_t gsp, uint32_t nch)
{
    const uint32_t ns = mix_ns(gsp);
    if (ns) mix_run(gsp, nch, ns, (uint16_t *)*(const uint32_t *)(gsp + 0x8Cu));
}
#else
/* bench: our loop first, into MX_OUT, the channels' fields kept and put back; the game's loop then runs and its end
 * (+49660, a4_mix_post) compares -- 'MXC1' at 0x4216A0 (A4_BBROWCEN's and A4_CRKCHK's place): [1] calls compared, [2]
 * samples, [3] calls whose output differs, [4] samples differing, [5] calls whose channels' fields differ, [6] calls
 * by the reference order, [7] calls too long to compare, [8] the first differing call's ns | its first sample << 16 */
#if defined(A4_BBROWCEN) || defined(A4_CRKCHK)
#error "A4_MIXCHK's words at 0x4216A0 are A4_BBROWCEN's and A4_CRKCHK's"
#endif
#define MXC    ((volatile uint32_t *)0x004216A0u)
#define MX_ST  ((volatile uint32_t *)0x005CC000u)   /* [0] armed [1] ns [2] nch [3] out; [8 + 5j] ch, pos, fin, fade, state */
#define MX_OUT ((uint16_t *)0x005CC100u)
#define MX_MAXS 3456u                                /* to 0x5CDC00 (A4_SNOWCHECK's screen starts at 0x5CDC40) */
void a4_mix_chk_pre(uint32_t gsp, uint32_t nch)
{
    if (MXC[0] != 0x3143584Du) { for (uint32_t k = 1; k < 9u; k++) MXC[k] = 0; MXC[0] = 0x3143584Du; }   /* 'MXC1' */
    MX_ST[0] = 0;
    const uint32_t ns = mix_ns(gsp);
    if (!ns) return;                                /* the game's loop is not entered either */
    if (ns > MX_MAXS || nch > 7u) { MXC[7]++; return; }
    const uint32_t *chp = (const uint32_t *)(gsp + 0x14Cu);
    uint32_t sv[7][4];
    for (uint32_t j = 0; j < nch; j++) {
        sv[j][0] = MIXW(chp[j], 0x28); sv[j][1] = MIXW(chp[j], 0x1C); sv[j][2] = MIXW(chp[j], 0x20); sv[j][3] = MIXW(chp[j], 0x2C);
    }
    for (uint32_t j = 0; j < nch; j++)
        for (uint32_t k = j + 1u; k < nch; k++) if (chp[j] - chp[k] + 0x2Fu < 0x5Fu) { MXC[6]++; j = k = 99u; }
    mix_run(gsp, nch, ns, MX_OUT);
    for (uint32_t j = 0; j < nch; j++) {
        volatile uint32_t *e = MX_ST + 8u + 5u * j;
        e[0] = chp[j]; e[1] = MIXW(chp[j], 0x28); e[2] = MIXW(chp[j], 0x1C); e[3] = MIXW(chp[j], 0x20); e[4] = MIXW(chp[j], 0x2C);
    }
    for (uint32_t j = nch; j-- > 0;) {
        MIXW(chp[j], 0x28) = sv[j][0]; MIXW(chp[j], 0x1C) = sv[j][1]; MIXW(chp[j], 0x20) = sv[j][2]; MIXW(chp[j], 0x2C) = sv[j][3];
    }
    MX_ST[1] = ns; MX_ST[2] = nch; MX_ST[3] = *(const uint32_t *)(gsp + 0x8Cu); MX_ST[0] = 1u;
}
void a4_mix_chk_post(uint32_t gsp)
{
    (void)gsp;
    if (!MX_ST[0]) return;
    MX_ST[0] = 0;
    const uint32_t ns = MX_ST[1], nch = MX_ST[2];
    const uint16_t *o = (const uint16_t *)MX_ST[3];
    uint32_t d = 0, first = 0xFFFFu;
    for (uint32_t k = 0; k < ns; k++) if (o[k] != MX_OUT[k]) { if (!d) first = k; d++; }
    uint32_t df = 0;
    for (uint32_t j = 0; j < nch; j++) {
        const volatile uint32_t *e = MX_ST + 8u + 5u * j;
        df += (MIXW(e[0], 0x28) != e[1]) + (MIXW(e[0], 0x1C) != e[2]) + (MIXW(e[0], 0x20) != e[3]) + (MIXW(e[0], 0x2C) != e[4]);
    }
    MXC[1]++; MXC[2] += ns;
    if (d) { if (!MXC[3]) MXC[8] = ns | first << 16; MXC[3]++; MXC[4] += d; }
    if (df) MXC[5]++;
}
#endif
#endif
#if defined(A4_LISTNEXT) || defined(A4_LISTAB) || defined(A4_LISTCHK)
#include <stdint.h>
#if (defined(A4_LISTCHK) && defined(A4_LISTAB)) || (defined(A4_LISTCHK) && defined(A4_GCDCHK))
#error "A4_LISTCHK: not with A4_LISTAB (it compares every call) nor A4_GCDCHK (GCK1's words at 0x4216E0)"
#endif
/* Round 89 step 9 (A4_LISTNEXT): the game's list iterator's next, +52D0C (the iterator: +4 the first node, +8 the
 * index; a node: +4 its item, +0xC the next node). The game's increments the index, counts the list from its head
 * (+52F98), and then walks from the head again to the node at the index (+52FB6): two walks a call, so a loop over n
 * items walks n^2 nodes (pfd126: the two walks' loops 0.75% of the frame; first / next are called from 21 sites, all
 * in +491B0..+4A10A, the mixer's channel scan among them). Here one walk counts the list and keeps the
 * node at the index and the head; the result, the index's writes and the nodes read are the game's (a list another
 * thread changes during a walk is the same race either way). An entry veneer at +52D0C (a4_engv_). */
#define LW(a) (*(volatile uint32_t *)(uintptr_t)(a))
static uint32_t list_next(uint32_t it, uint32_t wrap)
{
    const uint32_t idx = LW(it + 8u) + 1u;
    LW(it + 8u) = idx;
    const uint32_t head = LW(it + 4u);
    uint32_t n = 0, at = 0;
    for (uint32_t p = head; p; p = LW(p + 0xCu)) { if (n == idx) at = p; n++; }
    if (n == idx) {                                 /* past the last: wrap to the head, or step back and end */
        if (!wrap) { LW(it + 8u) = idx - 1u; return 0; }
        LW(it + 8u) = 0;
        return head ? LW(head + 4u) : 0u;
    }
    return at ? LW(at + 4u) : 0u;                   /* +52FB6: 0 when the index is past the list */
}
#if defined(A4_LISTCHK) || defined(A4_LISTAB)
uint32_t a4_list_orig(uint32_t it, uint32_t wrap);   /* a4_tramp.s: the game's own +52D0C */
#endif
#ifdef A4_LISTDIAG
/* bench (lk128's differences): the list as it stands -- its head, length and node addresses summed -- and a call that
 * does nothing, whose registers EKA2L1_PCTRACE_REGS records at its entry: a differing call's caller and both passes */
#ifndef A4_LISTCHK
#error "A4_LISTDIAG notes A4_LISTCHK's differences"
#endif
static uint32_t list_sig(uint32_t it, uint32_t *n)
{
    uint32_t s = LW(it + 4u) * 0x9E3779B1u, k = 0;
    for (uint32_t p = LW(it + 4u); p; p = LW(p + 0xCu)) { s += p ^ (k << 20); k++; }
    *n = k;
    return s;
}
__attribute__((noinline)) void a4_list_note(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    __asm__ volatile("" :: "r"(a), "r"(b), "r"(c), "r"(d) : "memory");
}
#endif
uint32_t a4_engv_52D0C(uint32_t it, uint32_t wrap)
{
#if defined(A4_LISTCHK)
    /* bench: ours, then the game's on the same index -- 'LSC1' at 0x4216E0 (GCK1's place): [1] calls, [2] results
     * differing, [3] indices differing, [4] nodes counted, [5] the longest list */
    volatile uint32_t *K = (volatile uint32_t *)0x004216E0u;
    if (K[0] != 0x3143534Cu) { for (uint32_t k = 1; k < 8u; k++) K[k] = 0; K[0] = 0x3143534Cu; }   /* 'LSC1' */
    const uint32_t i0 = LW(it + 8u);
#ifdef A4_LISTDIAG
    uint32_t n0, n1;
    const uint32_t s0 = list_sig(it, &n0);
#endif
    uint32_t rn = list_next(it, wrap);
#ifdef A4_LISTCHK_MUTANT
    rn ^= 4u;                                       /* the check's own test */
#endif
    const uint32_t in = LW(it + 8u);
    LW(it + 8u) = i0;
    const uint32_t ro = a4_list_orig(it, wrap), io = LW(it + 8u);
    uint32_t n = 0;
    for (uint32_t p = LW(it + 4u); p; p = LW(p + 0xCu)) n++;
    K[1]++; K[4] += n; if (n > K[5]) K[5] = n;
    if (rn != ro) K[2]++;
    if (in != io) K[3]++;
#ifdef A4_LISTDIAG
    if (rn != ro || in != io) {                     /* [6] with the list changed between the passes, [7] unchanged */
        const uint32_t s1 = list_sig(it, &n1);
        const uint32_t same = s0 == s1 && n0 == n1;
        K[same ? 7 : 6]++;
        a4_list_note((uint32_t)(uintptr_t)__builtin_return_address(0), i0, rn, ro);
        a4_list_note(in, io, n0 | n1 << 8 | (wrap ? 1u : 0u) << 16 | same << 17, it);
    }
#endif
    return ro;
#elif defined(A4_LISTAB)
    return ((*(volatile uint32_t *)0x00412C04u) & 1u) ? list_next(it, wrap) : a4_list_orig(it, wrap);
#else
    return list_next(it, wrap);
#endif
}
#endif
#if defined(A4_MMFADE) || defined(A4_MMFAB) || defined(A4_MMFCHK)
#include <stdint.h>
#if (defined(A4_MMFCHK) && defined(A4_MMFAB)) || (defined(A4_MMFCHK) && (defined(A4_MIXCHK) || defined(A4_SPANDCHK)))
#error "A4_MMFCHK: not with A4_MMFAB, nor A4_MIXCHK (0x5CC000) or A4_SPANDCHK (SPD1's words at 0x4216C0)"
#endif
/* Round 89 step 9 (A4_MMFADE): +26E28's 42 x 42 fade (pfd126: its loop +26E48 0.52% of the frame; +26E28 is the
 * minimap's family, called once from +120A8): each 565 pixel a of the block, rows [r5 + 4] pixels apart, becomes
 * (a + K - ((a ^ K) & 0x820)) >> 1 with K = 0x03CF (the literal at +27150) -- that is (a & K) + (((a ^ K) & 0xF7DE)
 * >> 1), since a + K = (a ^ K) + 2 (a & K) and bit 0 shifts out: no carry leaves a channel, nor a pixel, so two
 * pixels go through one word (an odd first pixel and an odd last one alone). Rows in the game's order, each left to
 * right, so rows nearer than 42 pixels (they never are) would see the same updates in the same order. */
#define MMF_K 0x03CFu
static inline uint32_t mmf1(uint32_t a) { return (a & MMF_K) + (((a ^ MMF_K) & 0xF7DEu) >> 1); }
void a4_mm_fade(uint32_t p, uint32_t stride)
{
#ifdef A4_MMFCHK_MUTANT
    const uint32_t p0 = p;
#endif
    for (uint32_t r = 0; r < 42u; r++, p += 2u * stride) {
        uint32_t q = p;
        const uint32_t e = p + 84u;
        if (q & 2u) { *(volatile uint16_t *)q = (uint16_t)mmf1(*(volatile uint16_t *)q); q += 2u; }
        for (; q + 4u <= e; q += 4u) {
            const uint32_t w = *(volatile uint32_t *)q;
            *(volatile uint32_t *)q = (w & (MMF_K * 0x10001u)) + (((w ^ (MMF_K * 0x10001u)) & 0xF7DEF7DEu) >> 1);
        }
        if (q < e) *(volatile uint16_t *)q = (uint16_t)mmf1(*(volatile uint16_t *)q);
    }
#ifdef A4_MMFCHK_MUTANT
    *(volatile uint16_t *)p0 ^= 1u;                 /* the check's own test: the block's first pixel off by one */
#endif
}
#ifdef A4_MMFCHK
/* bench: ours on a copy (0x5CC000, A4_MIXCHK's place), the game's loop on the block, compared at +26E76 -- 'MMC1' at
 * 0x4216C0 (SPD1's place): [1] calls, [2] pixels, [3] pixels differing, [4] calls differing, [5] calls whose first
 * pixel is odd */
#define MMC    ((volatile uint32_t *)0x004216C0u)
#define MMF_ST ((volatile uint32_t *)0x005CC000u)    /* [0] armed [1] block [2] stride */
#define MMF_CP 0x005CC100u                          /* the block, its rows packed 42 a row: 3,528 bytes */
void a4_mmf_chk_pre(uint32_t p, uint32_t stride)
{
    if (MMC[0] != 0x31434D4Du) { for (uint32_t k = 1; k < 6u; k++) MMC[k] = 0; MMC[0] = 0x31434D4Du; }   /* 'MMC1' */
    /* the block packed 42 a row, ours run on the copy with the block's own alignment (an odd start takes the same
     * single-pixel ends as on the screen) */
    const uint32_t odd = p & 2u;
    const uint32_t base = MMF_CP + odd;             /* the copy keeps the block's alignment */
    for (uint32_t r = 0; r < 42u; r++)
        for (uint32_t x = 0; x < 42u; x++)
            *(volatile uint16_t *)(base + 2u * (42u * r + x)) = *(volatile uint16_t *)(p + 2u * (stride * r + x));
    a4_mm_fade(base, 42u);
    MMF_ST[1] = p; MMF_ST[2] = stride; MMF_ST[0] = 1u;
    if (odd) MMC[5]++;
}
void a4_mmf_chk_post(void)
{
    if (!MMF_ST[0]) return;
    MMF_ST[0] = 0;
    const uint32_t p = MMF_ST[1], stride = MMF_ST[2], base = MMF_CP + (p & 2u);
    uint32_t d = 0;
    for (uint32_t r = 0; r < 42u; r++)
        for (uint32_t x = 0; x < 42u; x++)
            d += *(volatile uint16_t *)(base + 2u * (42u * r + x)) != *(volatile uint16_t *)(p + 2u * (stride * r + x));
    MMC[1]++; MMC[2] += 42u * 42u;
    if (d) { MMC[3] += d; MMC[4]++; }
}
#endif
#endif
