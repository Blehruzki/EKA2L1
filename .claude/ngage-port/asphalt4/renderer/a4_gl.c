/* a4_gl.c -- MBX stage 6: render the frame's textured 3D on the GPU, RUN-LENGTH
 * batched, no depth buffer.
 *
 * Stage 4 drew each primitive the instant a4_prim.c forwarded it (+0x300B2):
 * bindtex + two pointer sets + glDrawArrays(3), ~490 times a frame. Stage 5
 * sorted the whole frame by texture and used one glDrawElements per texture with
 * a depth buffer to undo the reorder -- but the real MBX renders the depth-sorted
 * scene with wrong occlusion (the road/floor drops out), a divergence the bench's
 * HLE GL never showed.
 *
 * Stage 6 does not reorder anything. It accumulates each triangle (pos x,y +
 * texcoord u,v) in arrival order and, at the 3D->2D boundary, draws it back in
 * that same order -- merging only *consecutive* same-texture triangles into one
 * glDrawArrays. The pixels this produces are byte-for-byte what the per-triangle
 * path produced (same triangles, same order, last-drawn wins), so it cannot
 * occlude wrongly; it just issues ~2.7x fewer GL calls (one per texture *run*,
 * not per triangle). No depth buffer, no sort, nothing for the MBX to get wrong.
 *
 * Round 10: stage 5's phone failure was never diagnosed (whether config 6 even has a
 * depth buffer was not known), and depth is in the game itself: its perspective span
 * (0x333f4, the flags-1 class) DOES depth-test, against a per-frame 1/z buffer; its
 * other spans do not touch it. A4_ZBUF reproduces exactly that: depth = min(ZK/ZW, 1)
 * on the flags-1 triangles, GL_GEQUAL, cleared to 0 each frame, every other class
 * drawn untested in arrival order. Every class a race uses is now taken (KIND_*), so
 * nothing software lands on top of the GPU image out of order.
 *
 * The composite (readback + sentinel-masked blit) is unchanged; on device it is
 * a zero-copy pixmap and A4_NO_BLIT skips the readback for CPU measurement.
 *
 * Function pointers: a4_gl_iat[] (a4_gl.s), filled by the libGLES_CM import. The
 * depth/eglChooseConfig slots [26..29] are left imported but unused here.
 */
#include <stdint.h>
#ifdef A4_LISTDUMP
#include "a4_memo.h"                /* round 60: the list dump's mesh call per face */
#endif
#if defined(A4_CAREARLYCHECK) && (defined(A4_GOBJ86CHECK) || defined(A4_SHADCHECK) || defined(A4_CARPROBE) || \
    defined(A4_MSKIP_ALT) || defined(A4_WRAPPROBE) || defined(A4_ABCYCLE17))
#error "A4_CAREARLYCHECK counts in CRK1 [40..43], which those use"
#endif
#if defined(A4_GOBJ86CHECK) && (defined(A4_SHADCHECK) || defined(A4_CARPROBE) || defined(A4_MSKIP_ALT) || \
    defined(A4_WRAPPROBE) || defined(A4_ABCYCLE17) || defined(A4_GOBJINSSORT))
#error "A4_GOBJ86CHECK counts in CRK1 [40..43] (with the radix sort), which those use or replace"
#endif
#ifdef A4_CLIPG
#if !(defined(A4_LEAN) && defined(A4_COVREDRAW))
#error "A4_CLIPG cuts in lean_tail and counts in CRK1 (A4_GL_CRK, beside A4_COVREDRAW's state)"
#endif
#include "a4_clip.h"                /* round 82: the game's giant triangles cut to a guard band (tools/cliptest.c) */
#ifndef CLIPG
#define CLIPG 1024                  /* pixels beyond each edge of the panel a corner may lie before the triangle is cut */
#endif
#endif

#define A4_GL_SCRATCH 0x00401000u
#define A4_GL_READBUF 0x00403000u        /* one strip: 320*STRIP*4, ends at 0x408000 */
#define A4_GL_BB      0x00400700u        /* the 3D target's pixels: ctx[0x4c] at each frame's first
                                          * triangle (and a4_cachebb_tramp, in the software span) */
#ifndef STRIP
#define STRIP 16                         /* readback strip height (keeps image .bss small);
                                          * -DSTRIP=n overrides, for the per-call-overhead test */
#endif
#define A4_GL_MAGIC   0x6C900DE6u
#define VP_W 320
#define VP_H 240
#define FB_STRIDE VP_W                   /* 320x240 render surface: stride = width (320) */
#ifndef CLIP_TOP
#define CLIP_TOP 11                      /* top rows are the HUD banner, not the 3D viewport
                                          * (the frame's scene fill is x0 y11 w320 h229) --
                                          * the blit must not touch them or GPU scene pixels
                                          * leak into the position/lap/WANTED strip.
                                          * That was when the composite ran at the frame
                                          * end, over the HUD; it now runs at the frame's
                                          * first GPU triangle, before the HUD, and these
                                          * rows show the sky backdrop in a tunnel (the
                                          * "blue banner"). -DCLIP_TOP=0 composites them. */
#endif
#ifndef NCACHE
#define NCACHE 256
#endif
/* The texel pointer in a texture descriptor: +0x10, where every span filler reads it
 * (0x333f4, 0x33964, 0x33d18, 0x33ea8). +0x0C, used until round 10, equals it on every
 * texture the earlier classes draw (A4_TEXPROBE: 144 of 144) but is 0 on the 0x33ea8
 * (alpha-map) textures, which then fell to software. */
#define TS_PIX 4
#ifndef START_AFTER
#define START_AFTER 50000u               /* skip the intro video; reachable on the bench */
#endif

/* Batch buffers, immediately after the readback strip (0x408000). Triangles in
 * arrival order: per vertex a position + UVC int32 texcoords (GL_FIXED), 3 verts a
 * triangle; one uint32 GL texture name a triangle (for run detection). MAXT is the
 * BATCH size, not a frame limit: when the batch fills it is drawn and refilled, so a
 * frame may have any number of triangles. (It used to be a frame cap whose overflow
 * triangles were drawn and then erased by the frame-end clear -- the road "popping
 * out" whenever a frame passed 640 triangles; MBX.md.) Sizes must fit under
 * GL_SCRATCH + GL_SCRATCH_SIZE in injector.py (top 0x413000). */
#ifdef A4_HPERSP
/* A4_HPERSP: perspective-correct texturing through the VERTEX w. Positions are
 * homogeneous GL_FIXED (x*W, y*W, 0, W) with W proportional to ZW (vptr[2], the
 * vertex w: it grows with distance, MBX.md "Measured the perspective input"); the GPU
 * divides the position back to the same screen (x,y) and interpolates the plain
 * (U,V) texcoords with 1/W weighting -- what every 3D GPU does natively. It does not
 * depend on the texcoord q being divided per fragment, which A4_PERSP needs (the bench
 * only does that with EKA2L1_TEXPROJ, and the N95's MBX evidently does not). */
#ifndef MAXT
#define MAXT 512
#endif
#define POSC 4u                         /* int32 (GL_FIXED) x*W, y*W, 0, W */
#define POSB 4u
#define UVC 2u
#else
#ifndef MAXT
#define MAXT 640
#endif
#define POSC 2u                         /* int16 (GL_SHORT) x, y */
#define POSB 2u
/* Texcoord components per vertex: 2 (s,t) affine, or 4 (s,t,0,q) projective
 * (A4_PERSP). GL ES 1.1 samples at (s/q, t/q), so interpolating (u/w, v/w, 1/w) and
 * dividing PER FRAGMENT is perspective-correct -- only where the GL does divide per
 * fragment (the bench with EKA2L1_TEXPROJ). q = 1/ZW; ZW (vptr[2]) is the vertex w. */
#ifdef A4_PERSP
#define UVC 4u
#else
#define UVC 2u
#endif
#endif
#define A4_GL_POS   0x00408000u
#define A4_GL_UV    (A4_GL_POS + (3u*MAXT*POSC*POSB))
#define A4_GL_TEXID (A4_GL_UV  + (3u*MAXT*UVC*4u))    /* uint32 * MAXT */

/* EGL */
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_NONE 0x3038
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PIXMAP_BIT 0x0002            /* probe: does the device offer a pixmap config? */
#define GLES_CONFIG 6u
#ifdef A4_WINDOW
/* The GPU presents through an EGL window surface. The native window must live
 * in the app's OWN window-server session, because libGLES_CM resolves the
 * session internally via CCoeEnv::Static()->WsSession(); a window in a second
 * session is an invalid handle to it (the device's WSERV 6). So we take the
 * app's session and root group from CCoeEnv (cone Static/RootWin) and create
 * our RWindow as a child of the app's root group, in the app's session -- the
 * RWindow object is ours (in scratch), the session and buffer are the app's. */
#define EGL_WINDOW_BIT 0x0004
#define EGL_BUFFER_SIZE 0x3020
#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE  0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE   0x3024
#define ECOLOR64K 7                      /* TDisplayMode: the game's 565 surface */
#define A4_WS_OBJ 0x00402800u            /* our RWindow object (MWsClientClass + TRect) */
#define A4_CTRL_OBJ 0x00402840u          /* our crafted CCoeControl (client handle); free
                                          * gap between the window object and the readback
                                          * strip (0x403000). iFlags@+0x1C, iWin@+0x20. */
#endif
/* GL enums */
#define GL_TRIANGLES 0x0004
#define GL_FLAT 0x1D00
#define GL_FIXED 0x140C
#define GL_SHORT 0x1402
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_ALPHA_TEST 0x0BC0
#define GL_GREATER 0x0204
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_REPEAT 0x2901
#define GL_VERTEX_ARRAY 0x8074
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_PROJECTION 0x1701
#define GL_MODELVIEW 0x1700
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_REPLACE 0x1E01
#define GL_BLEND 0x0BE2
#define GL_ONE 1
#define GL_IMPLEMENTATION_COLOR_READ_TYPE_OES   0x8B9A
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES 0x8B9B
#define FX 0x10000
/* Round 72 (phone rounds 70/70b: grey horizontal lines, one screen row each, across the ground and behind the
 * cars and the roadside objects -- the software sky's fill showing through a row of ground no triangle covered).
 * The table's triangles reach the GPU at the game's integer screen points with a W scaled per triangle (tri_conv),
 * so two triangles share an edge's points but not its arithmetic; on a GPU that samples at integer coordinates
 * (Direct3D's convention, not GL's half-integer one) a horizontal edge at an integer row passes through every
 * sample of that row, and the two triangles' last-bit differences can leave it to neither. PX_OFF moves every
 * GPU projection -- the 2D one of the table's triangles and the 3D ones of the list, the objects and the cars,
 * together, so no seam between them moves -- a quarter pixel toward GL's window origin (screen x - 1/4, screen
 * y + 1/4): an integer edge is then a quarter pixel from the samples under either convention, and a span [a, b) of
 * integer edges covers the pixels a .. b-1 under both -- what GL covered before. A4_MBXTIE (bench) models the
 * tie: half a pixel more (the edges on GL's samples, as a GPU sampling at integers puts them) and each triangle's
 * rows moved 1/128 pixel by its W scale's parity. */
#ifndef PX_OFF
#define PX_OFF (FX / 4)
#endif
#ifdef A4_MBXTIE
#define PX_OFF_ALL (PX_OFF + FX / 2)
#else
#define PX_OFF_ALL (PX_OFF)
#endif

/* What a batched triangle is drawn as: the top nibble of its TEXID word (the low
 * bits are the GL texture name, or for a flat triangle its RGB565 colour). A run is
 * a stretch of equal words, so a kind change also starts a new glDrawArrays. */
#define KIND_TEX  0u     /* textured, colour key (flags 1 and the default rasterizer) */
#define KIND_FLAT 1u     /* flat colour, opaque (flags 2: 0x2fbdc -> span 0x33b46) */
#define KIND_ADD  2u     /* textured, saturating add (flags 8: 0x2f358 -> span 0x33d18) */
#define KIND_SHAD 3u     /* untextured darken, dst*12/16 (flags 0x20: 0x2ecb4 -> 0x33f8c) */
#define KIND_TEXZ 4u     /* KIND_TEX, depth-tested and depth-writing (flags 1 under A4_ZBUF) */
#define KIND_ALPHA 5u    /* textured, per-texel 4-bit alpha blend (flags 0x100: 0x2e56c -> 0x33ea8) */
#define KIND_ADDF 6u     /* KIND_ADD at a/16 (the billboard blit's mode 3); a in bits 20..27 */
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DEPTH_TEST 0x0B71
#define GL_DEPTH_BUFFER_BIT 0x0100
#define GL_GEQUAL 0x0206
#define GL_DEPTH_BITS 0x0D56
#define GL_STENCIL_BITS 0x0D57
#define GL_ALPHA_BITS 0x0D55
#define GL_RENDERER 0x1F01                /* round 89 (A4_GPUCHECK): glGetString's name of the renderer */
#define GL_BGRA 0x80E1                   /* IMG/EXT read_format_bgra: the N95's own read pair */
#define EGL_ALPHA_SIZE_Z 0x3021
#define GL_STENCIL_TEST 0x0B90
#define GL_STENCIL_BUFFER_BIT 0x0400
#define GL_EQUAL 0x0202
#define GL_KEEP 0x1E00
#define GL_INCR 0x1E02
#define EGL_STENCIL_SIZE 0x3026
#define EGL_PBUFFER_BIT 0x0001
#define EGL_DEPTH_SIZE 0x3025
#ifndef EGL_RED_SIZE                     /* (A4_WINDOW defines these too) */
#define EGL_BLUE_SIZE  0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE   0x3024
#endif
#ifndef ZK
#define ZK 128           /* depth = min(ZK/ZW, 1); near road vertices sit at ZW ~200 */
#endif
#define GL_ZERO 0
#define GL_SRC_ALPHA 0x0302
#define GL_SRC_COLOR 0x0300
#define GL_DST_ALPHA 0x0304
#define GL_MODULATE 0x2100
#define GL_NOTEQUAL 0x0205
#define GL_LESS 0x0201

/* GL phase timers and the per-window A/B mode (round 10). a4_tel.c writes them into
 * each capture's header and starts the next window; ticks are User::NTickCount. */
#define A4_PERF ((volatile uint32_t *)0x00412C00u)
enum { PF_MODE, PF_RENDERS, PF_T0, PF_COMP, PF_READ, PF_DRAW, PF_GLFLUSH,
       PF_CALLS, PF_TRIS, PF_FLAT, PF_ADD, PF_DUAL, PF_SHAD, PF_M1BAKE, PF_M1TEX, PF_M1T, PF_AFFINE, PF_LATE,
       PF_BB, PF_BBSW, PF_BB2, PF_FILL, PF_TEXRE, PF_EVICT, PF_SURF,
       /* round 16 phase timers (this window, nticks): the 3D pass (first triangle to the
        * composite), the composite (the last batch, the read, the blit), the 2D after it
        * (to the present), the game's present call (+1EC: the runtime's convert and post),
        * and our draw_primitive hook (every 4th call timed, x4); then their marks */
       PF_T3D, PF_TFLUSH, PF_T2D, PF_TPRES, PF_HOOK, PF_MFIRST, PF_MFLEND, PF_MPRES, PF_FLAGS, PF_HOOKN,
       PF_SKIPPED, PF_REO, PF_RUNS0, PF_NPRES, PF_LASTFIRST,
       PF_MESH, PF_MKEYS, PF_MDRAW, PF_MLOST,   /* A4_MESH: this window's list triangles drawn, its draw calls, its ticks, triangles lost */
       /* A4_STEPTIME (round 30): this window's logic ticks, steps, timed spans, +12D5A ticks;
        * then the open span's mark, its counts (n | m << 8), its +12D5A and +15A52 ticks and calls */
       PF_TLOGIC, PF_NSTEP, PF_NSPAN, PF_TCAM, PF_MLOGIC, PF_LSTEP, PF_SCAM, PF_SMAIN, PF_NMAIN, PF_TSPEC, PF_MSPEC,
       PF_PREVHAD, PF_HELD,   /* A4_DROPHOLD (round 37): the last 3D frame's triangles; frames held back | no-render presents held << 16 (totals) */
       PF_HOLDCALL, PF_HOLDT, /* A4_DROPHOLD: the held present's call site; when it was held (ntick) */
       PF_FWHELD,             /* A4_DROPHOLD: framework posts (+6B4) held (total) */
       PF_N };
#define PFF_2D 1u        /* a composite ended this frame and its 2D is being timed */
#define PFF_PRES 2u      /* the game's present call is being timed */
#define PFF_WROTE 4u     /* a4_tel.c wrote a capture since the last render began */
#define PFF_LOGIC 8u     /* A4_STEPTIME: a logic span is open (+15B1C returned, +12992 not yet called) */
_Static_assert(PF_N <= 60, "A4_PERF holds 64 words (0x412C00-0x412D00); 60-63 are A4_MESHCHECK's");
/* integer square root, floor (round 40: the camera's distance from the car) */
static uint32_t __attribute__((unused)) isqrt64(int64_t v)
{
    if (v <= 0) return 0;
    uint64_t x = (uint64_t)v, r = 0, b = (uint64_t)1 << 62;
    while (b > x) b >>= 2;
    while (b) { if (x >= r + b) { x -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return (uint32_t)r;
}
#if defined(A4_SPECCAMFOLLOW) && !defined(A4_DROPHOLD)
#error "A4_SPECCAMFOLLOW reads the chase camera's running average A4_DROPHOLD keeps"
#endif
#if defined(A4_DROPHOLD) && !defined(A4_SKIPREPRES)
#error "A4_DROPHOLD holds a frame back in the A4_SKIPREPRES present path"
#endif
#define AB_FLUSH 1u      /* glFlush after the frame's last batch (start the tile render) */
#define AB_NATIVE 2u     /* read back in the implementation's own pair (OES_read_format): BGRA
                          * on the N95 (round 10), RGB565 on a device that names that */
#define AB_SKIPREP 4u    /* skip the race loop's two re-presents (A4_SKIPREPRES, round 18) */
#define AB_REORDER 8u    /* group the batch into fewer draw calls (A4_REORDER, round 18) */
#define AB_INDEXED 16u   /* draw the groups through an index list instead of a copy (round 20) */
#define AB_LEAN 32u      /* the hook's lean path (lean_tail, round 21) */
#define AB_DEFER 64u     /* the hook only records the triangle; the batch converts it (round 22) */
#define AB_PLD 128u      /* prefetch the triangle's game data at the hook's entry (round 23) */
#define AB_BIGSTRIP 256u /* read back in 24-row strips through the reorder's buffer (round 23) */
#define AB_ATLAS 512u    /* in-range triangles of small textures drawn from two shared atlases (round 24) */
#ifndef A4_ABMODE
#define A4_ABMODE 0u     /* the mode when nothing cycles it (no A4_ABCYCLE) */
#endif
extern uint32_t a4_ntick(void);         /* a4_gl.s: User::NTickCount's fast exec */

extern volatile uint32_t *a4_gl_iat_ptr(void);
#ifdef A4_GLDYN
/* Round 89 (the owner: "if it has no opengl es library at all, shouldn't just fall back to software rendering?"): no
 * libgles_cm import -- the loader refuses an exe whose imported library or ordinal is missing before any of its code
 * runs. a4_gl_iat (a4_gl.s) keeps the ordinals as plain words; at the hook's first triangle gl_dyn_link loads the
 * library with the game's own RLibrary::Load and resolves each ordinal with RLibrary::Lookup into this RAM table, [0]
 * written last. A library or an ordinal missing leaves [0] 0, which every GL path reads as "no GL" (the iat[0] <
 * 0x10000 tests): the game's own renderer for the session. GLD: [0] magic, [1] state (0 not tried, 1 linked, 2
 * failed), [2] the RLibrary handle, [3] why (Load's error, or 0x10000 | the slot whose ordinal Lookup refused), [4..]
 * the functions, in a4_gl_iat's order. */
#if !defined(A4_M1SKY) || !defined(A4_GPUCHECK) || defined(A4_M1LIVE) || defined(A4_IDLECEN)
#error "A4_GLDYN: the table holds a4_gl_iat's 48 slots (A4_M1SKY's and A4_GPUCHECK's included) at 0x5C3800 (A4_M1LIVE's place); not with A4_IDLECEN (its own RLibrary use)"
#endif
#define GLD ((volatile uint32_t *)0x005C3800u)
#define GLD_N 48u
_Static_assert(0x005C3800u + 4u * (4u + GLD_N) <= 0x005C4000u, "the linked table within the scratch");
#define a4_gl_iat_ptr() (GLD + 4)               /* every GL call through the RAM table; (a4_gl_iat_ptr)() the ordinals */
#endif
#ifdef A4_TEL
extern void a4_tel_tick(uint32_t had);   /* a4_tel.c: on-device telemetry/capture */
#endif

struct glr {
    uint32_t up, frames, prims, errc, ntex, seen;
    uint32_t flushed;                 /* GPU world already composited into this frame */
    uint32_t bstep;                   /* furthest EGL/GL bring-up step reached (diag) */
    uint32_t last_prims;              /* prims of the last completed frame (device probe) */
    uint32_t depthcfg;                /* unused in stage 6 (no depth); kept for the probe */
    uint32_t pixmapcap;               /* 1 = device offers a pixmap-capable EGL config */
    uint32_t miny, maxy;              /* screen-row extent the GPU drew this frame (top-down) */
    uint32_t pminy, pmaxy;            /* extent of the PREVIOUS frame -- what the pipelined
                                       * readback composites (it is what the pbuffer holds) */
    uint32_t disp, surf, winstep;     /* A4_WINDOW: display, window surface, how far the window got */
    uint32_t wvis;                    /* A4_WINDOW: our window is visible (hidden while the game is in 2D) */
    uint32_t idle2d;                  /* A4_WINDOW: consecutive present hooks with no 3D primitives */
    uint32_t env, grp, appbuf, appsess; /* A4_WINDOW diag: CCoeEnv, root group, shared RWsBuffer, app session */
    uint32_t appui, istack, stkcount;  /* A4_WINDOW diag: CCoeAppUi, its control stack, #controls on it */
    uint32_t ctrl[8], ctrlwin[8];      /* A4_WINDOW diag: the stack's iControl + each control's iWin (+0x20) */
    uint32_t ctrlh;                    /* A4_WINDOW diag: the CCoeControl* chosen as our window's client handle */
    uint32_t cache_ptr[NCACHE];
    uint32_t cache_id[NCACHE];
    uint32_t cache_tr[NCACHE];         /* 1 = texture is a colorkey (transparent) sprite */
    uint32_t bfill;                    /* triangles in the batch buffers (drawn when MAXT) */
    uint32_t lasthit;                  /* tex_index: cache slot of the previous lookup */
    uint32_t dual;                     /* the first GPU frame: software draws it too (no
                                        * previous GPU image to composite yet) */
    uint32_t rdfmt, rdtype, rderr;     /* OES_read_format probe: the implementation's read
                                        * format/type, and the GL error the probe left */
    uint32_t fmode;                    /* the A/B mode this frame runs in (AB_*) */
    uint32_t zcfg, zbits;              /* A4_ZBUF: the pbuffer config chosen, its depth bits */
    uint32_t sbits;                    /* its stencil bits (0: shadows darken overlaps twice) */
    uint32_t abits;                    /* its alpha bits: >0 -> dst alpha is the drawn-mask (A4_IMM) */
    uint32_t cache_m1r[NCACHE];        /* mode-1 entry: the [lo, hi] of map values it uses */
    uint32_t cache_ck[NCACHE];         /* mode-1 entry: m1_sig of the table at its last bake */
    uint32_t cache_fr[NCACHE];         /* mode-1 entry: the present it was last checked in */
    uint32_t cache_tab[NCACHE];        /* mode-1 entry: the table it was baked from (part of the key) */
    uint32_t rendered;                 /* A4_DROPHOLD: the race made a render since the last real present */
    uint32_t camok;                    /* A4_DROPHOLD: camoff holds the last render's camera offset */
    int32_t camoff[3];                 /* A4_DROPHOLD: the camera less the player car at the last render */
    int32_t goodoff[3];                /* A4_DROPHOLD: the same at the last frame that went out */
    uint32_t droprec;                  /* A4_SLOWREC: 1 + the drop ring entry this frame wrote (0: none) */
    int32_t chaseavg[3];               /* round 40: the camera's distance from the player car on the
                                        * ground [0] and its height [1], running averages x16 (the
                                        * chase camera: ~97% of race renders); [2] unused */
    uint32_t chaseinit;
    uint32_t lz_want, lz_have;         /* round 50: the lazy GL state (gl_enable/gl_disable/gl_depthmask): what the
                                        * code has asked for and what GL has; zero is GL's own initial state */
    uint32_t zclean;                   /* round 51 (A4_ZSKIP): the rasterizer context whose 1/w buffer is all zero
                                        * since its last clear (0: none known -- the bss-zeroed start) */
    uint32_t lpt;                      /* round 56 (A4_LONGPRESS): when the pause key's long-press count last dropped */
    uint32_t gobjprev;                 /* round 71 (A4_SLOWREC): the GPU objects the last 3D frame took */
#ifdef A4_GPUCHECK
    uint32_t retry;                    /* round 89: the triangle count (seen) before which a failed bring-up is not tried again */
#endif
};

_Static_assert(sizeof(struct glr) <= A4_GL_READBUF - A4_GL_SCRATCH, "glr overlaps the readback strip");

#ifdef A4_IDLECEN
/* Round 57: the CPU-idle census (bench and probe builds). A thread of ours at EPriorityNull -- absolute priority 3 in
 * a foreground process (kernelhwsrv sthread.cpp, ThreadPriorityTable), below every system thread that matters --
 * counts as fast as it can, so it runs only while nothing else in the phone is ready: its counts over a span, against
 * its rate when the phone is otherwise idle, are the span's idle CPU. Kept per window and inside three spans: the
 * game's yield (DoPresent's call, the runtime's timer wait), the readback (glReadPixels), and the runtime's post.
 * Waits can be overlapped by a second thread; work cannot -- this is what says which the frame holds.
 * No import block is added: the game's own RLibrary::Load / Lookup slots (euser 1308, 1838) load euser and look up
 * RThread::Create (the RAllocator variant, 1158: NULL = the creating thread's heap), RThread::SetPriority (1786),
 * RThread::Resume (1795) and User::After (645) -- kernelhwsrv's euseru.def, early frozen ordinals; the bench's RM-320
 * ROM confirms them by running. The thread counts only in windows whose mode has AB_IDLE (A4_ABCYCLE16 alternates it),
 * and sleeps 50 ms at a time otherwise, so its own cost is the difference between the two slots' aggregates. */
#if defined(A4_RBPROBE)
#error "A4_IDLECEN keeps its record where A4_RBPROBE's is (0x412A00): one or the other"
#endif
#if !defined(A4_TEL) || !defined(A4_DROPHOLD) || !defined(A4_ABCYCLE16)
#error "A4_IDLECEN needs A4_TEL (its record), A4_DROPHOLD (the framework's post) and A4_ABCYCLE16 (on and off by window)"
#endif
#define IDL_MAGIC 0x314C4449u          /* 'IDL1' */
struct idl {
    uint32_t magic, state, why, maxt;      /* 'IDL1'; 1 counting, 2+ the step it stopped at (why: its error); see maxc */
    uint32_t calc, calms, maxc, force;     /* the calibration's counts and ticks (rate = calc / calms, read off-line: the
                                            * blob has no divide); the yield of 5 ticks or more with the most counts a
                                            * tick (maxc over maxt); count whatever the window */
    uint32_t cnt, tsnap, lib, thr;         /* the census thread's counter; the tick at the record's write; the handles */
    uint32_t fafter, pad0, pad1, pad2;     /* User::After */
    uint32_t yic, yims, yin, rdc;          /* in the game's yield: counts, ticks, calls (counting windows only); readback counts */
    uint32_t rdms, poc, poms, pon;         /* readback ticks; in the runtime's post: counts, ticks, calls */
    uint32_t yc0, yt0, pc0, pt0;           /* the open marks: the yield's, the post's */
};
#define IDL ((volatile struct idl *)0x00412A00u)
_Static_assert(sizeof(struct idl) <= 0x200u, "the census record past its block (A4_PERF at 0x412C00)");
#define AB_IDLE 1048576u                   /* bit 20: the census counts in this window */
#define IDL_ON() ((A4_PERF[PF_MODE] & AB_IDLE) != 0u)
typedef void (*idl_after_fn)(int);
typedef int (*idl_load_fn)(void *, const void *, const void *);
typedef void *(*idl_lookup_fn)(const void *, int);
typedef int (*idl_create_fn)(void *, const void *, int (*)(void *), int, void *, void *, int);
typedef void (*idl_thr_fn)(const void *);
typedef void (*idl_prio_fn)(const void *, int);
extern const int32_t a4_rlib_load, a4_rlib_lookup;   /* a4_gl.s: (the game's import slot) - (the word) */
struct idl_des { uint32_t len; const void *p; };       /* a TPtrC16: EPtrC (1) << 28 | length, the text */

static int idl_main(void *p)
{
    volatile struct idl *I = (volatile struct idl *)p;
    for (;;) {
        if (I->force || IDL_ON()) { uint32_t c = I->cnt; for (int k = 0; k < 256; k++) I->cnt = ++c; }
        else ((idl_after_fn)(uintptr_t)I->fafter)(50000);
    }
    return 0;
}

/* once, from a4_tel_tick's first call (the main thread); 100 ms asleep while the census counts calibrates its rate */
void a4_idle_start(void)
{
    volatile struct idl *I = IDL;
    if (I->magic == IDL_MAGIC) return;
    I->magic = IDL_MAGIC; I->state = 2u;
    idl_load_fn load = *(idl_load_fn const *)((uint32_t)(uintptr_t)&a4_rlib_load + (uint32_t)a4_rlib_load);
    idl_lookup_fn lookup = *(idl_lookup_fn const *)((uint32_t)(uintptr_t)&a4_rlib_lookup + (uint32_t)a4_rlib_lookup);
    uint16_t nm[12]; const char *c = "euser.dll"; int n = 0;
    while (c[n]) { nm[n] = (uint16_t)(uint8_t)c[n]; n++; }
    struct idl_des dn = { (1u << 28) | (uint32_t)n, nm }, dp = { 1u << 28, nm };
    uint32_t lib = 0;
    int r = load(&lib, &dn, &dp);
    if (r) { I->why = (uint32_t)r; return; }
    I->lib = lib; I->state = 3u;
    idl_create_fn create = (idl_create_fn)lookup(&lib, 1158);
    idl_prio_fn prio = (idl_prio_fn)lookup(&lib, 1786);
    idl_thr_fn resume = (idl_thr_fn)lookup(&lib, 1795);
    idl_after_fn after = (idl_after_fn)lookup(&lib, 645);
    if (!create || !prio || !resume || !after) {
        I->why = (create ? 0u : 1u) | (prio ? 0u : 2u) | (resume ? 0u : 4u) | (after ? 0u : 8u); return;
    }
    I->fafter = (uint32_t)(uintptr_t)after; I->state = 4u;
    uint16_t tn[8]; c = "a4idle"; n = 0;
    while (c[n]) { tn[n] = (uint16_t)(uint8_t)c[n]; n++; }
    struct idl_des dt = { (1u << 28) | (uint32_t)n, tn };
    uint32_t thr = 0;
    r = create(&thr, &dt, idl_main, 0x1000, 0, (void *)I, 0 /* EOwnerProcess */);
    if (r) { I->why = (uint32_t)r; return; }
    I->thr = thr; I->state = 5u;
    prio(&thr, -30);                                   /* EPriorityNull */
    I->force = 1u;
    resume(&thr);
    {   const uint32_t c0 = I->cnt, t0 = a4_ntick();
        after(100000);
        I->calc = I->cnt - c0; I->calms = a4_ntick() - t0; }
    I->force = 0u;
    I->state = 1u;
}
#define IDL_LIVE() (IDL->state == 1u && IDL_ON())
#endif

#ifdef A4_MESH
/* The structural step (MBX.md "Structural step, map 2"): the faces the mesh routine
 * +349F8 would insert into the ordering table, taken at the insert (a4_mesh_insert, the
 * BLX at +34ADC) into one list for the frame -- view-space x' y' z' and the face's own
 * texcoord words, GL_SHORT, 6 halfwords a corner -- and drawn at the frame's first
 * triangle with one projection matrix, one draw call a texture, depth-tested and
 * writing. The game's transform and culls run as they did; its projection, ordering
 * table, face draw and our draw_primitive hook do not run for these faces. */
#define AB_MESH 1024u    /* the mesh list (A4_MESH) */
#define AB_HSPEC 2048u   /* round 31: the speculative half-step's frames (A4_HALFSPEC) */
#define AB_PX6 4096u     /* round 50: the ARMv6 pixel loops and the runtime's convert ours (A4_PX6) */
#define AB_PXPLD 8192u   /* round 50: those loops with a prefetch of their source (A4_PX6) */
#define AB_ZSKIP 16384u  /* round 51: the begin-frame clear of the 1/w buffer skipped while it is known clean (A4_ZSKIP) */
#define AB_FRONT 32768u  /* round 53: the lifted mesh routine (+349F8, the hand transform inside) */
#define AB_MEMO 65536u   /* round 53: with it, the corner memo (A4_MESHMEMO); alone (slot 2) the game's front end again */
#define AB_GPUSKY 131072u /* round 54: the backdrop drawn on the GPU (A4_GPUSKY; stepped per window by A4_ABCYCLE14) */
#define AB_MSKIP 2097152u /* round 83: bit 21, a fully drawn row's drawn-mask pass skipped (A4_LINEFILL; A4_ABCYCLE17 steps it) */
#ifdef A4_ABCYCLE17
#define MSKIP_ON(mode) (((mode) & AB_MSKIP) != 0u)
#elif defined(A4_MSKIP_NEVER)
#define MSKIP_ON(mode) 0   /* bench (round 83): the mask pass on every row, as round 82 -- the profile's baseline */
#elif defined(A4_MSKIP_ALT)
/* bench (round 83): the skip on odd frames only -- neighbouring frames show nearly the same scene, so the composite's
 * time on odd and even frames (CRK1 [40]/[41] ticks less the readback's, [42]/[43] frames) is the skip's saving */
#ifndef MSKIP_PAR
#define MSKIP_PAR 0u   /* 0: the skip on odd frames; 1: on even ones (the mirror run, for a bias of the parity itself) */
#endif
#define MSKIP_ON(mode) (((((const volatile struct glr *)A4_GL_SCRATCH)->frames ^ MSKIP_PAR) & 1u) != 0u)
#else
#define MSKIP_ON(mode) 1
#endif
#define AB_RBVAR 262144u  /* rounds 55-56: bits 18-19, route B's probe variant (A4_RBPROBE; stepped by A4_ABCYCLE15): 0 the
                           * runtime presents, 1 the frame through an EGL window surface on the runtime's window, 2 as 1
                           * at swap interval 0, 3 the runtime with its posts of an unchanged frame skipped */
#if defined(A4_MSKIP_ALT) && (defined(A4_ABCYCLE17) || defined(A4_WRAPPROBE) || !defined(A4_LINEFILL))
#error "A4_MSKIP_ALT alternates the mask skip by frame (CRK1 [40..43]: not with A4_ABCYCLE17 or A4_WRAPPROBE's [40..44])"
#endif
#if defined(A4_ABCYCLE17) && (!defined(A4_LINEFILL) || !defined(A4_TEL) || !(A4_ABMODE + 0) || defined(A4_ABCYCLE16) || defined(A4_ABCYCLE15) || defined(A4_ABCYCLE14) || defined(A4_ABCYCLE13) || defined(A4_ABCYCLE12) || defined(A4_ABCYCLE11))
#error "A4_ABCYCLE17 alternates A4_LINEFILL's mask skip (AB_MSKIP) over the build's A4_ABMODE (alone)"
#endif
#if defined(A4_ABCYCLE16) && (!defined(A4_IDLECEN) || defined(A4_ABCYCLE15) || defined(A4_ABCYCLE14) || defined(A4_ABCYCLE13) || defined(A4_ABCYCLE12) || defined(A4_ABCYCLE11))
#error "A4_ABCYCLE16 alternates the census (A4_IDLECEN) over the build's A4_ABMODE (alone)"
#endif
#if defined(A4_ABCYCLE15) && (!defined(A4_RBPROBE) || defined(A4_ABCYCLE14) || defined(A4_ABCYCLE13) || defined(A4_ABCYCLE12) || defined(A4_ABCYCLE11))
#error "A4_ABCYCLE15 steps route B's probe variant (A4_RBPROBE) over the build's A4_ABMODE (alone)"
#endif
#if defined(A4_ABCYCLE14) && (!defined(A4_GPUSKY) || defined(A4_ABCYCLE13) || defined(A4_ABCYCLE12) || defined(A4_ABCYCLE11))
#error "A4_ABCYCLE14 steps AB_GPUSKY (A4_GPUSKY) per window over the build's A4_ABMODE (alone)"
#endif
#if defined(A4_ABCYCLE11) && !defined(A4_PX6)
#error "A4_ABCYCLE11 steps A4_PX6's loops: build with A4_PX6"
#endif
#if defined(A4_ABCYCLE11) && !(A4_ABMODE + 0)
#error "A4_ABCYCLE11 keeps the build's A4_ABMODE for every other bit: give it one"
#endif
#if defined(A4_ABCYCLE12) && (!defined(A4_ZSKIP) || !(A4_ABMODE + 0) || defined(A4_ABCYCLE11))
#error "A4_ABCYCLE12 steps A4_ZSKIP's skip per window over the build's A4_ABMODE (not with A4_ABCYCLE11)"
#endif
#if defined(A4_ABCYCLE13) && (!defined(A4_MESHMEMO) || !defined(A4_FASTXF) || !defined(A4_ENG_349F8) || defined(A4_ENG_349B0) \
    || !defined(A4_NODIRECT_349F8) || !(A4_ABMODE + 0) || defined(A4_ABCYCLE11) || defined(A4_ABCYCLE12) || defined(A4_LIFTCHECK))
#error "A4_ABCYCLE13 steps the lifted mesh routine (A4_ENG_349F8 through its veneer, A4_NODIRECT_349F8, A4_FASTXF; the insert +349B0 the game's) x A4_MESHMEMO per window over the build's A4_ABMODE (alone)"
#endif
#if defined(A4_PX6) && defined(A4_ABCYCLE11)
#define PX6_ON(mode) (((mode) & AB_PX6) != 0u)       /* stepped per window (a4_tel.c) */
#define PX6_PLD(mode) (((mode) & AB_PXPLD) != 0u)
#elif defined(A4_PX6)
#define PX6_ON(mode) 1
#ifdef A4_PXPLD
#define PX6_PLD(mode) 1
#else
#define PX6_PLD(mode) 0
#endif
#endif
#define GL_CULL_FACE 0x0B44
#define GL_TEXTURE 0x1702
#define GL_DST_COLOR 0x0306
#define GL_ALWAYS 0x0207
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define A4_GL_MESH 0x00423000u
#ifndef MESH_MAXT
#define MESH_MAXT 2048u
#endif
#define MESH_NK 128u                    /* textures a frame's list may use (key slot 0xFF: dropped) */
#define MESH_GW (VP_W / 16)
#define MESH_GH (VP_H / 16)
struct mesh {
    uint32_t frame;                     /* s->frames the list was gathered in */
    uint32_t n;                         /* triangles in it */
    uint32_t drawn;                     /* drawn (or dropped) this frame: no more taken */
    uint32_t active;                    /* this frame drew mesh triangles: the table's classes depth-test */
    uint32_t cam, F;                    /* the mesh context it was taken under, its focal (cam[1]) */
    uint32_t nk;                        /* keys at the last draw */
    uint32_t culled;                    /* back faces consumed at the insert (total) */
    uint32_t gctx;                      /* the rasterizer context of the last frame's first triangle */
    uint32_t fellback;                  /* perspective faces left to the table by the fallback test (total) */
    uint32_t kid[MESH_NK];              /* a key's GL texture */
    uint16_t kcnt[MESH_NK], koff[MESH_NK];
    uint8_t kws[MESH_NK], khs[MESH_NK]; /* its texcoord shifts */
    uint32_t nearf;                     /* the last frame a TBillboard within MESH_NEAR was drawn (+1) */
    uint16_t qlo, qhi;                  /* round 50: the frame's lowest and highest table bucket (MESH_Q) */
    uint32_t stale;                     /* round 34: lists drawn after a present came between their
                                         * inserts and the walk (dropped before; total) */
    uint16_t grid[MESH_GW * MESH_GH];   /* per 16-pixel tile, the nearest bucket of a drawn list face
                                         * whose box meets it (0xFFFF: none) -- mesh_draw */
};
#define MESH ((volatile struct mesh *)A4_GL_MESH)
#ifdef A4_COVREDRAW
/* Round 78 (phone round 77: the pickups "inserting themselves into the pavement", the car's shadow "missing pieces ...
 * dipping below the road", the searchlight cut in blocks): the game paints its shadows and sprites over whatever it
 * drew before, and only what it paints after them -- nearer things -- hides them. Here such an element became
 * depth-tested wherever a GPU car or object covered its tile, so the road, which the game paints before it, hid it
 * wherever the road was nearer than the element's depth or the cover's. Now an element only GPU items cover is drawn
 * passing every test and writing its own depth (CVR_FLAG in its TEXID word: GL_ALWAYS, depth writes on), and those
 * items are drawn once more before the composite (cvr_redraw) with the usual test and no writes: each of their
 * pixels nearer than what is in the buffer -- the element where it lies, the items' own pixels where they are
 * visible -- lands again; the road nearer than an item still wins. Any other untested element over a pending item
 * writes depth 1 (CVR_FLAG at window depth 1), so the redraw cannot cover it; one tested against a list face there
 * draws the batch and the items first (cvr_flush). State at 0x5C0400 (A4_SCRATCH_SIZE 0x1C0000): the list's own tile
 * grid (lframe, lgrid, before the GPU's items join it), the pending items (objects in ob, cars in cb) and their
 * screen box (r), counters (k). */
#define A4_GL_CVR 0x005C0400u
#define A4_GL_CRK 0x005C0800u   /* round 81/82: the crack and cut-triangle counters ('CRK1', CRK_N words) */
#define CRK_N 64u               /* round 82e: [32..34] the giant faces, objects and cars handed back to the game; 82f:
                                 * [35..39] the wrapped corners, [40..44] the bench's wrap probe; 83: [45..47] the bench's
                                 * mask check, [48..49] the rows and pixels filled; 84: [50..51] the shadow batch; 86:
                                 * [52..61] A4_PHTIMERS (a4_eng.h), [62] the objects' and cars' flushes, [63] the shadow's draws */
_Static_assert(CRK_N * 4u <= 256u, "CRK1 within the 256 bytes the telemetry writes, before CUT1");
#if defined(A4_COPYCEN) && (defined(A4_M1SKYFACE) || defined(A4_M1MAPCHG) || defined(A4_CARWHY) || defined(A4_M1SKYCEN) \
    || defined(A4_DARKCEN) || defined(A4_OBJMODECEN) || defined(A4_F40CEN) || defined(A4_M1PDCEN) || !defined(A4_GPUSKY))
#error "A4_COPYCEN counts in CRK1 [40..47], as these censuses do, and reads the GPU sky's state"
#endif
#ifdef A4_DEFERCEN
/* bench (round 89): would deferring the blended copies kept below the GPU's sky to the composite pay? Each copy kept
 * in a GPU-sky frame before its composite is listed (its rows and columns; a cut triangle's pieces once); each
 * billboard left to the software blit there is tested against the list (a glow over a pending copy would force it
 * to be drawn first); the composite marks the rows with a pixel the GPU left undrawn. At the composite: CRK1 [40]
 * alpha copies, [41] their rows, [42] of those rows with an undrawn pixel, [43] additive copies, [44] software
 * billboards before the composite below the sky, [45] of them over a listed copy, [46] copies under such a billboard,
 * [47] composites with a listed copy. State at 0x460000: [0] the frame, [1] entries, [2..9] the rows' bits, entries of
 * 4 words from [16]: y0 | y1 << 16, x0 | x1 << 16, kind | 0x100 (a billboard over it), desc. */
#if defined(A4_COPYCEN) || defined(A4_BLENDCEN) || defined(A4_M1SKYFACE) || defined(A4_M1MAPCHG) || defined(A4_CARWHY) \
    || defined(A4_M1SKYCEN) || defined(A4_DARKCEN) || defined(A4_OBJMODECEN) || defined(A4_F40CEN) || defined(A4_M1PDCEN) \
    || !defined(A4_GPUSKY)
#error "A4_DEFERCEN counts in CRK1 [40..47] and keeps its list at 0x460000"
#endif
#define DFC ((volatile uint32_t *)0x00460000u)
#define DFC_N 256u
static void dfc_reset(uint32_t fr) { DFC[0] = fr; DFC[1] = 0; for (uint32_t k = 2; k < 10u; k++) DFC[k] = 0; }
#endif
#if defined(A4_PROFSEG) || defined(A4_PROF2D)
/* bench: the profile gate's two marks, distinct bodies so they stay two functions */
__attribute__((noinline)) void a4_pg_on(void) { ((volatile uint32_t *)0x00412D00u)[60] = 1u; }
__attribute__((noinline)) void a4_pg_off(void) { ((volatile uint32_t *)0x00412D00u)[61] = 2u; }
#endif
#define A4_GL_CUT 0x005C0900u   /* round 82f: 'CUT1', the last CUT_N triangles cut, their raw corners (lean_tail) */
#define CUT_N 16u
#define CUT_W 24u
static inline volatile uint32_t *crk_get(void)
{
    volatile uint32_t *C = (volatile uint32_t *)A4_GL_CRK;
    if (C[0] != 0x314B5243u) { for (uint32_t k = 1; k < CRK_N; k++) C[k] = 0; C[0] = 0x314B5243u; }   /* 'CRK1' */
    return C;
}
#ifdef A4_BLENDCEN
/* bench (round 86, Montmartre): the blended classes' software copies against the GPU's drawn mask. lean_tail_cv
 * notes each blended triangle it also leaves to the game's span (its screen corners; 400 a frame, at 0x462600);
 * the composite's rows go into a drawn-mask, a bit a pixel (0x460000, 240 rows of 10 words); after the composite
 * each noted triangle's pixels (centres inside, corners doubled, exact in 64 bits) are counted against it -- CRK1
 * [40] composites, [41] alpha triangles, [42] their pixels, [43] of them the GPU left undrawn (where the copy
 * shows), [44] alpha triangles with any such pixel, [47] their pixels; [45] additive triangles, [46] pixels */
#define BLM ((volatile uint32_t *)0x00460000u)
#define BLN (*(volatile uint32_t *)0x00462600u)
#define BLT ((volatile int16_t *)0x00462604u)
#define BLT_N 400u
_Static_assert(0x00460000u + VP_H * (VP_W / 32u) * 4u <= 0x00462600u && 0x00462604u + BLT_N * 16u <= 0x00464000u,
               "the census below the objects' state");
static void blend_reset(void)
{
    BLN = 0;
    for (uint32_t i = 0; i < VP_H * (VP_W / 32u); i++) BLM[i] = 0;
}
static void blend_note(uint32_t alpha, const uint32_t *desc)
{
    const uint32_t n = BLN, tag = (uint32_t)(uintptr_t)desc | alpha;
    if (n >= BLT_N) return;
    if (n && *(volatile uint32_t *)(BLT + 8u * (n - 1u) + 6u) == tag) return;   /* a clipped triangle's later pieces */
    const uint32_t *v0 = (const uint32_t *)desc[3], *v1 = (const uint32_t *)desc[6], *v2 = (const uint32_t *)desc[9];
    volatile int16_t *t = BLT + 8u * n;
    t[0] = (int16_t)(int32_t)v0[0]; t[1] = (int16_t)(int32_t)v0[1]; t[2] = (int16_t)(int32_t)v1[0];
    t[3] = (int16_t)(int32_t)v1[1]; t[4] = (int16_t)(int32_t)v2[0]; t[5] = (int16_t)(int32_t)v2[1];
    *(volatile uint32_t *)(t + 6) = tag;
    BLN = n + 1u;
}
static void blend_census(void)
{
    volatile uint32_t *C = crk_get();
    const uint32_t n = BLN > BLT_N ? BLT_N : BLN;
    C[40]++;
    for (uint32_t i = 0; i < n; i++) {
        const volatile int16_t *t = BLT + 8u * i;
        const uint32_t al = *(const volatile uint32_t *)(t + 6) & 1u;
        const int64_t X0 = 2 * t[0], Y0 = 2 * t[1], X1 = 2 * t[2], Y1 = 2 * t[3], X2 = 2 * t[4], Y2 = 2 * t[5];
        const int64_t ar = (X1 - X0) * (Y2 - Y0) - (Y1 - Y0) * (X2 - X0);
        int32_t xl = t[0], xh = t[0], yl = t[1], yh = t[1];
        if (t[2] < xl) xl = t[2];
        if (t[2] > xh) xh = t[2];
        if (t[4] < xl) xl = t[4];
        if (t[4] > xh) xh = t[4];
        if (t[3] < yl) yl = t[3];
        if (t[3] > yh) yh = t[3];
        if (t[5] < yl) yl = t[5];
        if (t[5] > yh) yh = t[5];
        if (xl < 0) xl = 0;
        if (yl < 0) yl = 0;
        if (xh > VP_W - 1) xh = VP_W - 1;
        if (yh > VP_H - 1) yh = VP_H - 1;
        uint32_t pix = 0, und = 0;
        if (ar != 0)
            for (int32_t y = yl; y <= yh; y++)
                for (int32_t x = xl; x <= xh; x++) {
                    const int64_t px = 2 * x + 1, py = 2 * y + 1;
                    const int64_t e0 = (X1 - X0) * (py - Y0) - (Y1 - Y0) * (px - X0);
                    const int64_t e1 = (X2 - X1) * (py - Y1) - (Y2 - Y1) * (px - X1);
                    const int64_t e2 = (X0 - X2) * (py - Y2) - (Y0 - Y2) * (px - X2);
                    if (ar > 0 ? (e0 < 0 || e1 < 0 || e2 < 0) : (e0 > 0 || e1 > 0 || e2 > 0)) continue;
                    pix++;
                    if (!((BLM[(uint32_t)y * (VP_W / 32u) + ((uint32_t)x >> 5)] >> ((uint32_t)x & 31u)) & 1u)) und++;
                }
        if (al) { C[41]++; C[42] += pix; C[43] += und; if (und) { C[44]++; C[47] += pix; } }   /* [47]: those triangles' pixels */
        else    { C[45]++; C[46] += pix; }
    }
    blend_reset();
}
#endif
#ifdef A4_FLUSHPROBE
/* bench (round 84, Dubai's cars): the frame's events in order at 0x5BF000 ([0] count, then type << 24 | value); at
 * the present copied to CUT1's place for the telemetry -- 1 a GPU frame begun (frames), 2 its cars drawn (n), 3 a
 * composite (its caller's blob offset), 4 a triangle after it (flags), 5 a billboard to software (site), 6 the present */
#define FPB ((volatile uint32_t *)0x005BF000u)
static void fp_ev(uint32_t t, uint32_t v)
{
    volatile uint32_t *b = FPB;
    const uint32_t n = b[0];
    if (n < 255u) { b[1u + n] = t << 24 | (v & 0xFFFFFFu); b[0] = n + 1u; }
}
#endif
#define CVR_FLAG 0x08000000u   /* the run passes every test and writes its depth */
#define CVR_WRITE 0x04000000u  /* the run keeps its test and writes its depth (bm78c: tested elements over a pending item) */
struct cvr { uint32_t lframe, pend; int16_t r[4]; uint32_t ob[6], cb; uint32_t magic, k[8]; uint16_t lgrid[MESH_GW * MESH_GH]; };
#define CVR ((volatile struct cvr *)A4_GL_CVR)
_Static_assert(A4_GL_CVR + sizeof(struct cvr) <= 0x005C1000u, "the cover redraw's state past the scratch");
_Static_assert(__builtin_offsetof(struct cvr, magic) == 44u, "a4_tel.c writes CVR1 (magic, k) from +44");
static int cvr_hits(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
static int cvr_add(int32_t b, int32_t x0, int32_t y0, int32_t x1, int32_t y1);
static void cvr_flush(volatile struct glr *s);
#endif
#ifdef A4_SHADLATE
/* Round 89 (phone round r91j: the shadow "breaks up weirdly when using the turbo" -- the nitro's sprites over the bike
 * cut out of the shadow, CRK1 [46] 20 quads kept out, a whole shadow gone in a4mark2). The game paints the shadow
 * before the sprites over it; here the shadow is drawn at the frame's end, so a sprite whose quad meets the frame's
 * shadow is held back -- its quads' arguments kept (rec set while a4_gl_bb pushes them) -- and pushed again after the
 * shadow and the cars drawn over it (shl_replay). Texture names stay good: the cache never evicts an entry used in
 * this present (cache_slot). Past SHL_N quads a frame a sprite is drawn in place, as before C104 (counted). */
#define A4_GL_SHL 0x005C4000u          /* after M1SKY / the GL table (0x5C3100-0x5C3D00): A4_SCRATCH_SIZE 0x1C8000 */
#define SHL_N 512u
struct shl { uint32_t magic, frame, n, rec, ovf; int32_t q[SHL_N][8];    /* x0|y0<<16, x1|y1<<16, S0, T0, S1, T1, id, zw */
#ifdef A4_SHLREDRAW
             uint32_t sob[6], scb, hob[6], hcb;   /* the GPU objects / cars this sprite's cells met; those of the held ones */

#endif
};
#define SHL ((volatile struct shl *)A4_GL_SHL)
#ifdef A4_SHLREDRAW
#define SHL_HCLR(L) do { for (uint32_t j_ = 0; j_ < 6u; j_++) (L)->hob[j_] = 0; (L)->hcb = 0; } while (0)
#else
#define SHL_HCLR(L) do { } while (0)
#endif
#define SHL_MAGIC 0x314C4853u          /* 'SHL1' */
#ifdef A4_FLARECEN4
#define FLC4D ((volatile int32_t *)0x005C8100u)   /* [0] the sprite being pushed, [2 + k] held quad k's (as FLC2D) */
#define FLC4W ((volatile int32_t *)0x005C8A00u)   /* A4_FLARECEN4's counters (fl4_push, fl4_end) */
#define FLC4S ((volatile uint32_t *)0x005C8A40u)  /* [0] frame, [1] cars with flagged quads not yet drawn after, [2 + i] */
_Static_assert(A4_GL_SHL + sizeof(struct shl) <= 0x005C8100u && 0x005C8100u + 4u * (SHL_N + 2u) <= 0x005C8A00u,
               "A4_FLARECEN4's distances after the held-back list, before its counters");
#if defined(A4_FLARECEN) || defined(A4_FLARECEN2) || defined(A4_FLARECEN3) || defined(A4_SHADLATECHK) || !defined(A4_COVREDRAW) \
    || !defined(A4_GPUCAR) || !defined(A4_SHADLATE) || !defined(A4_LINEFILL)
#error "A4_FLARECEN4 uses SHLK's words and CRK1 [40..49]"
#endif
struct glr;
static void fl4_drawn(volatile struct glr *s, uint32_t i);
#endif
#ifdef A4_FLARECEN3
#define FLC3W ((volatile int32_t *)0x005C8A00u)   /* bench (round 89, r91n): A4_FLARECEN3's counters (a4_gl_bb) */
#if defined(A4_FLARECEN) || defined(A4_FLARECEN2) || defined(A4_BBREMARK) || !defined(A4_BBREDRAWFIRST) || !defined(A4_SHLREDRAW) \
    || !defined(A4_SHADSPAN) || !defined(A4_LINEFILL)
#error "A4_FLARECEN3 counts C109's in-place flares (A4_BBREDRAWFIRST's flush) in CRK1 [40..44]"
#endif
#endif
#ifdef A4_FLARECEN2
/* bench (round 89, r91m): [0] the distance of the sprite being pushed (a4_gl_bb), [2 + k] held quad k's; the census's
 * counters at FLC2W (flarecen2) */
#define FLC2D ((volatile int32_t *)0x005C8100u)
#define FLC2W ((volatile int32_t *)0x005C8A00u)
_Static_assert(A4_GL_SHL + sizeof(struct shl) <= 0x005C8100u && 0x005C8100u + 4u * (SHL_N + 2u) <= 0x005C8A00u,
               "the census's distances after the held-back list, before its counters");
#if defined(A4_SHADLATECHK) || defined(A4_FLARECEN) || !defined(A4_SHLREDRAW) || !defined(A4_SHADSPAN) || !defined(A4_LINEFILL)
#error "A4_FLARECEN2 uses SHLK's words and CRK1 [40..47], and counts against A4_SHLREDRAW's set and the span shadow's cars"
#endif
#endif
static void quad_push(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                      int32_t S0, int32_t T0, int32_t S1, int32_t T1, uint32_t id, int32_t zw);
_Static_assert(A4_GL_SHL + sizeof(struct shl) <= 0x005C9000u, "the held-back sprites within A4_SCRATCH_SIZE 0x1C8000");
#if defined(A4_BLDEFER) || defined(A4_BLURCHECK) || defined(A4_SNOWCHECK)
#error "A4_SHADLATE keeps its list at 0x5C4000, where A4_BLDEFER, A4_BLURCHECK and A4_SNOWCHECK keep theirs"
#endif
#if !defined(A4_SHADSPAN) || !defined(A4_SHADSPANCEN)
#error "A4_SHADLATE: the span shadow's (A4_SHADSPAN) sprites, counted in its census (A4_SHADSPANCEN)"
#endif
#endif
#if (defined(A4_SHLREDRAW) && (!defined(A4_SHADLATE) || !defined(A4_COVREDRAW) || !defined(A4_BBCELL))) \
    || (defined(A4_SHLREDRAWAB) && !defined(A4_SHLREDRAW)) \
    || (defined(A4_SHLREDRAWS) && (!defined(A4_SHLREDRAW) || !defined(A4_SHADSPAN))) \
    || (defined(A4_SHLREDRAWSAB) && (!defined(A4_SHLREDRAWS) || defined(A4_SHLREDRAWAB))) \
    || (defined(A4_BBREMARK) && (!defined(A4_BBREDRAWFIRST) || !defined(A4_SHLREDRAW))) \
    || (defined(A4_BBREMARKAB) && (!defined(A4_BBREMARK) || defined(A4_SHLREDRAWSAB) || defined(A4_SHLREDRAWAB)))
#error "A4_SHLREDRAW: the held-back sprites' (A4_SHADLATE) covering items drawn again after them (A4_COVREDRAW, A4_BBCELL)"
#endif
#ifdef A4_SHADLATECHK
/* bench (round 89, rule 4 on C106): the held-back sprites are drawn at the frame's end, after everything the game drew
 * after them. A depth-tested one is still ordered by the depth buffer; an untested one (a frame without the list, or a
 * quad with no distance of its own) now covers what the game painted over it. CRK1, in place of the r91j census: [40]
 * held quads replayed, [41] of them untested, [42] faces drawn after a tested held quad and meeting it (the triangle
 * against the rectangle, exactly), [43] faces drawn after an untested one and meeting it in a list frame, [44] the
 * same in a frame without the list, [45] of [43] + [44] the face nearer than the sprite (or a distance unknown), [46]
 * untested held quads meeting a car of the frame (low 16 bits) | quads drawn in place after a held one and meeting it
 * << 16, [47] the last frame of a [43] / [44] hit. State: [0] the distance of the sprite being pushed (a4_gl_bb), [1]
 * set while the held quads are replayed, [2 + k] held quad k's sprite distance. */
#define SHLK ((volatile int32_t *)0x005C8100u)
_Static_assert(A4_GL_SHL + sizeof(struct shl) <= 0x005C8100u && 0x005C8100u + 4u * (SHL_N + 2u) <= 0x005C9000u,
               "the check's state after the held-back list, within A4_SCRATCH_SIZE 0x1C8000");
#ifndef A4_SHADLATE
#error "A4_SHADLATECHK checks A4_SHADLATE"
#endif
#endif
#if (defined(A4_SHADLATECHKALL) || defined(A4_SHADLATECHK2)) && !defined(A4_SHADLATECHK) \
    || (defined(A4_SHADLATECHK3) && !defined(A4_SHADLATECHK2))
#error "A4_SHADLATECHKALL (its mutant) and A4_SHADLATECHK2 (its hits by kind) build on A4_SHADLATECHK"
#endif
#ifdef A4_SHADLATECHK2
/* bench: A4_SHADLATECHK's hits on UNTESTED held quads by kind, in CRK1 [40..47] in place of its counts -- the order
 * matters only where one side is opaque (TEX, TEXZ, FLAT: additive ADD / ADDF sum the same either way). [40] opaque
 * faces over an additive held quad (low 16) | over an opaque one << 16, [41] other faces (ADD, ALPHA, SHAD) over any
 * (low 16) | in-place quads over a held one, both additive << 16, [42] in-place quads over a held one, either opaque
 * (low 16) | the last opaque-face hit's frame << 16, then that hit: [43] the face's flags (low 28 bits) | kind << 28,
 * [44] its box x0 | y0 << 16, [45] x1 | y1 << 16, [46] the held quad's TEXID word, [47] its rectangle on the panel,
 * x0 | y0 << 9 | width << 17 | height << 25 (clamped) */
#define SHLK2_OPAQUE(k) ((k) == KIND_TEX || (k) == KIND_TEXZ || (k) == KIND_FLAT)
#define SHLK2_ADD(k) ((k) == KIND_ADD || (k) == KIND_ADDF)
#ifdef A4_SHADLATECHK3
/* bench: CHK2's "other faces" by kind, in place of the opaque hit's detail ([43..47]): [43] ADD faces, [44] ALPHA, [45]
 * SHAD, over an untested held quad; [46] of those, the held quad additive (ADD / ADDF); [47] the last one's frame */
#endif
static inline void shlk2_half(volatile uint32_t *w, int hi)
{
    const uint32_t v = hi ? *w >> 16 : *w & 0xFFFFu;
    if (v != 0xFFFFu) *w += hi ? 0x10000u : 1u;
}
#endif
/* Per triangle, from the list's base: its corners (36 bytes), texture word, screen box (the
 * game's integer projection, padded as tbox_calc pads), table bucket; at the draw its place
 * in table order, the next of its run, its indices (the bucket counts while sorting), its
 * key slot; then the runs. */
#define MESH_V   ((int16_t *)(A4_GL_MESH + 0x800u))                          /* x y z u v - a corner */
#define MESH_T   ((uint32_t *)(A4_GL_MESH + 0x800u + 36u * MESH_MAXT))       /* texture word | m1 */
#define MESH_B   ((int16_t *)(A4_GL_MESH + 0x800u + 40u * MESH_MAXT))        /* screen box x0 y0 x1 y1 */
#define MESH_Q   ((uint16_t *)(A4_GL_MESH + 0x800u + 48u * MESH_MAXT))       /* table bucket (deepest ZW >> 3) */
#define MESH_ORD ((uint16_t *)(A4_GL_MESH + 0x800u + 50u * MESH_MAXT))       /* table order, back to front */
#define MESH_NX  ((uint16_t *)(A4_GL_MESH + 0x800u + 52u * MESH_MAXT))       /* next in its run */
#define MESH_I   ((uint16_t *)(A4_GL_MESH + 0x800u + 54u * MESH_MAXT))       /* indices, by run (counts first) */
#define MESH_K   ((uint8_t *)(A4_GL_MESH + 0x800u + 60u * MESH_MAXT))        /* key slot (at the draw) */
#ifndef MESH_NR
#define MESH_NR 512u                    /* runs held before they are drawn (a frame's list makes at most ~210
                                         * draw calls in the races benched; 1024 until round 50) */
#endif
#ifndef MESH_NEARF
#define MESH_NEARF 8u                   /* frames the near cut stays on after a near sprite */
#endif
#ifndef MESH_NEAR
#define MESH_NEAR 512                   /* deepest ZW under which a face stays in the table, while a
                                         * near sprite is about (MESH_NEARF) -- r28b had it always on, ~55
                                         * faces a frame, ~3 ms on the phone; 256 lets the flame sink */
#endif
/* a run of the list: its key (texture slot | texz << 8), its faces' ZW range (A4_MESHZ), box, faces */
struct mrun { uint16_t kslot; int16_t zlo; int16_t box[4]; uint16_t head, tail, cnt; int16_t zhi; };
#define MESH_RB  ((A4_GL_MESH + 0x800u + 61u * MESH_MAXT + 3u) & ~3u)        /* word aligned */
#define MESH_R   ((struct mrun *)MESH_RB)
/* round 50: each face's ZW range (its corners' -z', min then max: ZK..32768, so uint16), written at the
 * insert for the run grouping's A4_MESHZ test -- which read the three corners out of MESH_V (45 KB for a
 * full list, past the 32 KB data cache) at the draw */
#define MESH_Z   ((uint16_t *)(MESH_RB + 20u * MESH_NR))
#define MESH_TOP ((MESH_RB + 20u * MESH_NR + 4u * MESH_MAXT + 0xFFFu) & ~0xFFFu)
#define A4_MESH_SCRATCH_TOP 0x00447000u /* injector.py GL_SCRATCH + A4_SCRATCH_SIZE (0x46000) */
_Static_assert(sizeof(struct mrun) == 20u, "run record");
_Static_assert(4096u * 2u <= 6u * MESH_MAXT, "bucket counts in the index area");
_Static_assert(sizeof(struct mesh) <= 0x800u, "mesh header past its block");
_Static_assert(MESH_TOP <= A4_MESH_SCRATCH_TOP, "mesh list past the scratch");
_Static_assert(3u * MESH_MAXT <= 0x10000u, "uint16 indices");
#define MESH_ON() (MESH->active)
#ifdef A4_MESHCHECK
/* Bench (with A4_DUALCAP): the list's faces go to the ordering table as well, so software
 * draws the stock picture; the hook leaves them off the GPU (mesh_has), so the GPU picture
 * of the same frame is the mesh path's. MESH_D: each list triangle's face; MESH_H: an open
 * hash of them (4096 slots, the list at most half fills it), cleared whole each frame. */
#ifndef A4_DUALCAP
#error "A4_MESHCHECK compares against the software picture: build it with A4_DUALCAP"
#endif
#define MESH_D ((uint32_t *)MESH_TOP)
#define MESH_H ((uint32_t *)(MESH_TOP + 4u * MESH_MAXT))
#define MESH_HN 4096u
#define MESH_FH ((uint32_t *)(MESH_TOP + 4u * MESH_MAXT + 4u * MESH_HN))      /* every 0x4001 face seen */
#define MESH_FV ((uint8_t *)(MESH_TOP + 4u * MESH_MAXT + 8u * MESH_HN))       /* 1 + its fallback verdict */
_Static_assert(MESH_TOP + 4u * MESH_MAXT + 9u * MESH_HN <= 0x00452000u, "check tables past the scratch (A4_SCRATCH_SIZE 0x51000)");
#ifdef A4_MESHSTATE
/* bench: does a listed face change between its insert (what the list keeps) and the table's
 * draw of it (what software draws)? The hash slot's list index, and counters written to the
 * capture (a4_tel.c): [0] walk draws of listed faces, [1] texture word differs, [2] a
 * texcoord differs, [3] a vertex's view x'y'z' differs, [4] flags not a listed class, [5]
 * listed faces (all frames), [7] inserts of a face listed already this frame, [8] those at
 * another view position (an instanced mesh), [9] walk draws of a face drawn already, [10]
 * distinct faces listed, [11] distinct faces the walk drew, [12..15] walk draws in span mode
 * 0, 1, 2, 3+ (gctx[0x64]); [16..47] the first 8 cases (face, what | corner << 8, then, now);
 * [48] then 7 of (face | mode, texture) drawn in a mode other than 0 */
#define MESH_HX ((uint16_t *)(MESH_TOP + 4u * MESH_MAXT + 9u * MESH_HN))
#define MESH_SC ((volatile uint32_t *)(MESH_TOP + 4u * MESH_MAXT + 11u * MESH_HN))
_Static_assert(MESH_TOP + 4u * MESH_MAXT + 11u * MESH_HN == 0x00454000u, "a4_tel.c reads MESH_SC at 0x454000");
_Static_assert(MESH_TOP + 4u * MESH_MAXT + 11u * MESH_HN + 256u <= 0x00455000u, "A4_SCRATCH_SIZE 0x54000");
static void mesh_sc_case(uint32_t face, uint32_t what, uint32_t then, uint32_t now)
{
    volatile uint32_t *c = MESH_SC;
    uint32_t k = c[6];
    if (k < 8u) { c[16 + k * 4] = face; c[17 + k * 4] = what; c[18 + k * 4] = then; c[19 + k * 4] = now; c[6] = k + 1u; }
}
#endif
static inline uint32_t mesh_hslot(uint32_t p) { return ((p >> 2) * 2654435761u) >> 20; }
static int mesh_has(uint32_t p)
{
    const uint32_t *H = MESH_H;
    for (uint32_t i = mesh_hslot(p);; i = (i + 1u) & (MESH_HN - 1u)) {
        if (H[i] == p) return 1;
        if (!H[i]) return 0;
    }
}
#endif
#endif

/* sentinel the pbuffer is cleared to each frame: pixels the GPU never drew read
 * back as pure magenta, so the blit can leave them to the software layer. */
#define SENTINEL_R 0xFFu
#define SENTINEL_G 0x00u
#define SENTINEL_B 0xFFu

/* small typed views of the IAT */
#ifdef A4_PHTIMERS
/* Round 86 (the phone's table draw, ~20 ms a scene in phone round r86c): 'TIM2', GL calls counted by class at the IAT,
 * summed from the launch, at 0x5C0F10 (after CUT1, to the scratch's end; bench A4_STREAMCEN's SCN2 overlaps it):
 * [1..4] calls -- draws (22, 27), texture binds (11), matrix (15, 16, 42), every other; [5] corners drawn; the same four
 * made inside [6..9] the objects' flush, [10..13] the cars' flush, [14..17] the batch's draws (batch_draw), [18..21]
 * the list's draw (mesh_draw), [22..25] the shadow's draws (shb_draw). With the blocks' ticks (CRK1 [62] [63], the
 * header's batch and list draw) the phone's own cost of a GL call. */
#if defined(A4_STREAMCEN)
#error "A4_PHTIMERS keeps TIM2 at 0x5C0F10, where A4_STREAMCEN's SCN2 runs"
#endif
#if defined(A4_FRC4) && !defined(A4_FRAMEREC)
#error "A4_FRC4 closes each render at the frame record's tick (A4_FRAMEREC)"
#endif
#define A4_GL_TIM2 0x005C0F10u
_Static_assert(A4_GL_TIM2 + 60u * 4u <= 0x005C1000u, "TIM2 within the scratch");
static inline volatile uint32_t *tim2(void)
{
    volatile uint32_t *T = (volatile uint32_t *)A4_GL_TIM2;
    if (T[0] != 0x324D4954u) { for (uint32_t k = 1; k < 60u; k++) T[k] = 0; T[0] = 0x324D4954u; }   /* 'TIM2' */
    return T;
}
__attribute__((noinline)) static uint32_t gl_cnt(uint32_t i)   /* out of line: one call a GL call, not 12 KB of copies */
{
    tim2()[1u + (i == 22u || i == 27u ? 0u : i == 11u ? 1u : (i == 15u || i == 16u || i == 42u) ? 2u : 3u)]++;
    return i;
}
#define F(i) (a4_gl_iat_ptr()[gl_cnt(i)])
#ifdef A4_DARKCEN
#define DARKPATH(n) (tim2()[58] = (n))     /* bench (the black props): which path resolves the texture next */
#else
#define DARKPATH(n) ((void)0)
#endif
#define TIM2_SNAP(v) uint32_t v[4]; { volatile uint32_t *T_ = tim2(); for (uint32_t q_ = 0; q_ < 4u; q_++) v[q_] = T_[1u + q_]; }
#define TIM2_ADD(v, b) { volatile uint32_t *T_ = tim2(); for (uint32_t q_ = 0; q_ < 4u; q_++) T_[(b) + q_] += T_[1u + q_] - v[q_]; }
#define TIM2_CORNERS(c) (tim2()[5] += (uint32_t)(c))
#ifdef A4_FRC4
/* Round 87 (phone round r86c: Montmartre's renders 75-90 ms, the 3D pass 44 ms of which our hook 15.8 -- and the bench
 * does not show the game's other 28): 'FRC4', a render's own split, so the owner's marks say where each slow render's
 * time went. At each render's start (the frame record's tick, FRC1 e[0]) the render before is closed: 8 words, a ring
 * of 256 at 0x5C1000 after a 16-byte header ('FRC4', count, 256, 8) -- [0] its start tick; ms (bytes, to 255): [1] the
 * 3D pass | our hook << 8 | the composite << 16 | its reads << 24, [2] the 2D | the present << 8 | the batch's draws
 * << 16 | the list's draw << 24, [3] the scenery walk | the cars << 8 | the shadow's insert << 16 | +31A26/+31A50 << 24
 * (CRK1 [53..56]), [4] the table's draw (CRK1 [57]) | the objects' flush << 8 | the cars' << 16 | the shadow's draws
 * << 24; GL calls (TIM2, halves to 65,535): [5] draws | binds << 16, [6] matrix | other << 16; [7] corners drawn (24
 * bits) | the logic's ticks (7 bits) << 24 | bit 31: a window counter went back (a capture in it: those read from 0).
 * The snapshot it closes against follows the ring (24 words). */
#define A4_GL_FRC4 0x005C1000u
#define FRC4_N 256u
_Static_assert(A4_GL_FRC4 + 16u + FRC4_N * 32u + 24u * 4u <= 0x005C3100u, "FRC4 within A4_SCRATCH_SIZE 0x1C3000's scratch");
static void a4_frc4_mark(uint32_t now)
{
    volatile uint32_t *R = (volatile uint32_t *)A4_GL_FRC4, *P = R + 4u + FRC4_N * 8u;
    volatile uint32_t *pf = A4_PERF, *C = crk_get(), *T = tim2();
    const uint32_t v[16] = { pf[PF_T3D], pf[PF_HOOK], pf[PF_COMP], pf[PF_READ], pf[PF_T2D], pf[PF_TPRES], pf[PF_DRAW],
                             pf[PF_MDRAW], C[53], C[54], C[55], C[56], C[57], C[62], C[63], pf[PF_TLOGIC] };
    if (R[0] != 0x34435246u) { R[0] = 0x34435246u; R[1] = 0; R[2] = FRC4_N; R[3] = 8u; P[22] = 0; }   /* 'FRC4' */
    if (P[22] == 0x50414E53u) {                                 /* 'SNAP': the render before is closed */
        uint32_t d[16], back = 0;
        for (uint32_t k = 0; k < 16u; k++) {
            if (k == 13u) continue;
            if (v[k] >= P[k]) d[k] = v[k] - P[k]; else { d[k] = v[k]; back = 1u; }
            if (d[k] > 255u) d[k] = 255u;
        }
        const uint32_t ol = (v[13] - P[13]) & 0xFFFFu, oh = ((v[13] >> 16) - (P[13] >> 16)) & 0xFFFFu;
        uint32_t gd[5];
        for (uint32_t k = 0; k < 5u; k++) { gd[k] = T[1u + k] - P[16u + k]; if (k < 4u && gd[k] > 65535u) gd[k] = 65535u; }
        if (gd[4] > 0xFFFFFFu) gd[4] = 0xFFFFFFu;
        volatile uint32_t *e = R + 4u + (R[1] % FRC4_N) * 8u;
        e[0] = P[21];
        e[1] = d[0] | d[1] << 8 | d[2] << 16 | d[3] << 24;
        e[2] = d[4] | d[5] << 8 | d[6] << 16 | d[7] << 24;
        e[3] = d[8] | d[9] << 8 | d[10] << 16 | d[11] << 24;
        e[4] = d[12] | (ol > 255u ? 255u : ol) << 8 | (oh > 255u ? 255u : oh) << 16 | d[14] << 24;
        e[5] = gd[0] | gd[1] << 16;
        e[6] = gd[2] | gd[3] << 16;
        e[7] = gd[4] | (d[15] > 127u ? 127u : d[15]) << 24 | back << 31;
        R[1]++;
    }
    for (uint32_t k = 0; k < 16u; k++) P[k] = v[k];
    for (uint32_t k = 0; k < 5u; k++) P[16u + k] = T[1u + k];
    P[21] = now; P[22] = 0x50414E53u;
}
#endif
#else
#ifdef A4_FRC4
#error "A4_FRC4 reads A4_PHTIMERS' timers and TIM2"
#endif
#define F(i) (a4_gl_iat_ptr()[i])       /* pc-relative getter; no writable globals */
#define TIM2_SNAP(v)
#define TIM2_ADD(v, b)
#define TIM2_CORNERS(c) ((void)0)
#endif
static int   egl_get_display(int d){ return ((int(*)(int))F(0))(d); }
static int   egl_initialize(int d,int*a,int*b){ return ((int(*)(int,int*,int*))F(1))(d,a,b); }
static int   egl_pbuffer(int d,uint32_t c,int*a) __attribute__((unused));   /* unused in -DA4_WINDOW */
static int   egl_pbuffer(int d,uint32_t c,int*a){ return ((int(*)(int,uint32_t,int*))F(2))(d,c,a); }
static int   egl_context(int d,uint32_t c,int s,int*a){ return ((int(*)(int,uint32_t,int,int*))F(3))(d,c,s,a); }
static int   egl_make_current(int d,int r,int w,int c){ return ((int(*)(int,int,int,int))F(4))(d,r,w,c); }
static void  gl_viewport(int x,int y,int w,int h){ ((void(*)(int,int,int,int))F(5))(x,y,w,h); }
static void  gl_clearcolorx(int r,int g,int b,int a){ ((void(*)(int,int,int,int))F(6))(r,g,b,a); }
static void  lz_flush(void);
static void  gl_clear(uint32_t m){ lz_flush(); ((void(*)(uint32_t))F(7))(m); }
static void  gl_finish(void) __attribute__((unused));
static void  gl_finish(void){ ((void(*)(void))F(8))(); }   /* unused since the pipelined readback; kept for A/B builds */
static void  gl_readpixels(int,int,int,int,uint32_t,uint32_t,void*) __attribute__((unused));   /* unused in -DA4_NO_BLIT */
static void  gl_readpixels(int x,int y,int w,int h,uint32_t f,uint32_t t,void*p){ ((void(*)(int,int,int,int,uint32_t,uint32_t,void*))F(9))(x,y,w,h,f,t,p); }
static void  gl_gentex(int n,uint32_t*t){ ((void(*)(int,uint32_t*))F(10))(n,t); }
#ifdef A4_M1SKY
static void  gl_deltex(int n,const uint32_t*t){ ((void(*)(int,const uint32_t*))F(46))(n,t); }   /* ord 47, A4_M1SKY's slot */
#endif
#ifdef A4_GPUCHECK
#ifndef A4_M1SKY
#error "A4_GPUCHECK's glGetString is IAT slot 47, after A4_M1SKY's 46"
#endif
static const char *gl_getstring(uint32_t n){ return ((const char *(*)(uint32_t))F(47))(n); }   /* ord 70 */
#endif
static void  gl_bindtex(uint32_t tg,uint32_t t){ ((void(*)(uint32_t,uint32_t))F(11))(tg,t); }
static void  gl_teximage(uint32_t tg,int l,int ifmt,int w,int h,int b,uint32_t f,uint32_t t,const void*p){ ((void(*)(uint32_t,int,int,int,int,int,uint32_t,uint32_t,const void*))F(12))(tg,l,ifmt,w,h,b,f,t,p); }
static void  gl_texparamx(uint32_t tg,uint32_t p,int v){ ((void(*)(uint32_t,uint32_t,int))F(13))(tg,p,v); }
static void  gl_enable_now(uint32_t c){ ((void(*)(uint32_t))F(14))(c); }
static void  gl_matrixmode(uint32_t m){ ((void(*)(uint32_t))F(15))(m); }
static void  gl_loadidentity(void){ ((void(*)(void))F(16))(); }
static void  gl_orthox(int l,int r,int b,int t,int n,int f){ ((void(*)(int,int,int,int,int,int))F(17))(l,r,b,t,n,f); }
static void  gl_enableclient(uint32_t a){ ((void(*)(uint32_t))F(18))(a); }
static void  gl_vertexptr(int s,uint32_t t,int st,const void*p){ ((void(*)(int,uint32_t,int,const void*))F(19))(s,t,st,p); }
static void  gl_texcoordptr(int s,uint32_t t,int st,const void*p){ ((void(*)(int,uint32_t,int,const void*))F(20))(s,t,st,p); }
static void  gl_color4x(int r,int g,int b,int a){ ((void(*)(int,int,int,int))F(21))(r,g,b,a); }
static void  gl_drawarrays(uint32_t m,int f,int c){ lz_flush(); TIM2_CORNERS(c); ((void(*)(uint32_t,int,int))F(22))(m,f,c); }
static void  gl_drawelements(uint32_t m,int c,uint32_t t,const void*ix) __attribute__((unused));
static void  gl_drawelements(uint32_t m,int c,uint32_t t,const void*ix){ lz_flush(); TIM2_CORNERS(c); ((void(*)(uint32_t,int,uint32_t,const void*))F(27))(m,c,t,ix); }   /* ord 55 (stage 4, against the ROM) */
static void  gl_shademodel(uint32_t m){ ((void(*)(uint32_t))F(23))(m); }
static void  gl_texenvx(uint32_t tg,uint32_t p,int v){ ((void(*)(uint32_t,uint32_t,int))F(24))(tg,p,v); }
static uint32_t gl_geterror(void){ return ((uint32_t(*)(void))F(25))(); }   /* device probe */
static int   egl_choose_config(int d,const int*a,uint32_t*c,int n,int*num){ return ((int(*)(int,const int*,uint32_t*,int,int*))F(26))(d,a,c,n,num); }
static void  gl_alphafuncx(uint32_t func,int ref){ ((void(*)(uint32_t,int))F(33))(func,ref); }   /* A4_TEL colorkey: alpha test */
static void  gl_disable_now(uint32_t c){ ((void(*)(uint32_t))F(32))(c); }
static void  gl_blendfunc(uint32_t sf,uint32_t df){ ((void(*)(uint32_t,uint32_t))F(35))(sf,df); }
static void  gl_flush(void){ ((void(*)(void))F(36))(); }
static void  gl_getintegerv(uint32_t pn,int*v){ ((void(*)(uint32_t,int*))F(37))(pn,v); }
static void  gl_stencilfunc(uint32_t f,int r,uint32_t m){ ((void(*)(uint32_t,int,uint32_t))F(38))(f,r,m); }
static void  gl_stencilop(uint32_t a,uint32_t b,uint32_t c){ ((void(*)(uint32_t,uint32_t,uint32_t))F(39))(a,b,c); }
static void  gl_clearstencil(int v){ ((void(*)(int))F(40))(v); }
/* imported, deliberately unused: a masked channel is the round-11 slowdown on the N95 */
static void  gl_colormask(uint32_t r,uint32_t g,uint32_t b,uint32_t a) __attribute__((unused));
static void  gl_colormask(uint32_t r,uint32_t g,uint32_t b,uint32_t a){ ((void(*)(uint32_t,uint32_t,uint32_t,uint32_t))F(41))(r,g,b,a); }
static void  gl_depthfunc(uint32_t f) __attribute__((unused));
static void  gl_depthfunc(uint32_t f){ ((void(*)(uint32_t))F(28))(f); }
static void  gl_cleardepthx(int d) __attribute__((unused));
static void  gl_cleardepthx(int d){ ((void(*)(int))F(29))(d); }
static void  gl_loadmatrixx(const int*m) __attribute__((unused));
static void  gl_loadmatrixx(const int*m){ ((void(*)(const int*))F(42))(m); }       /* ord 84 (A4_MESH) */
static void  gl_depthmask_now(uint32_t f){ ((void(*)(uint32_t))F(43))(f); }          /* ord 49 (A4_MESH) */
/* Round 50: the capabilities the kinds switch, and the depth mask, are set lazily -- the code asks
 * (gl_enable, gl_disable, gl_depthmask: unchanged at every call site) and GL is told at the next draw
 * or clear (lz_flush), the only calls these states act on. A kind's leave/enter pair turned the depth
 * test and mask off and on again with nothing drawn between (~100 calls a frame, the GPU-model census:
 * EKA2L1_GPUMODEL_CALLS). Bit 6 is the mask OFF, so the zeroed struct is GL's initial state (every
 * one of these disabled, depth writes on), as at the context's creation (bring-up, glr bss-zeroed). */
#ifndef A4_EAGERGL
#define LZ_NOMASK 64u
static inline uint32_t lz_cap(uint32_t c)
{
    return c == GL_DEPTH_TEST ? 1u : c == GL_BLEND ? 2u : c == GL_ALPHA_TEST ? 4u : c == GL_TEXTURE_2D ? 8u
         : c == GL_STENCIL_TEST ? 16u : c == GL_CULL_FACE ? 32u : 0u;
}
static void gl_enable(uint32_t c)
{
    const uint32_t b = lz_cap(c);
    if (b) ((volatile struct glr *)A4_GL_SCRATCH)->lz_want |= b;
    else gl_enable_now(c);
}
static void gl_disable(uint32_t c)
{
    const uint32_t b = lz_cap(c);
    if (b) ((volatile struct glr *)A4_GL_SCRATCH)->lz_want &= ~b;
    else gl_disable_now(c);
}
static void gl_depthmask(uint32_t f) __attribute__((unused));
static void gl_depthmask(uint32_t f)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (f) s->lz_want &= ~LZ_NOMASK; else s->lz_want |= LZ_NOMASK;
}
static void lz_flush(void)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    const uint32_t w = s->lz_want, d = w ^ s->lz_have;
    if (!d) return;
    if (d & 1u)  { if (w & 1u)  gl_enable_now(GL_DEPTH_TEST);   else gl_disable_now(GL_DEPTH_TEST); }
    if (d & 2u)  { if (w & 2u)  gl_enable_now(GL_BLEND);        else gl_disable_now(GL_BLEND); }
    if (d & 4u)  { if (w & 4u)  gl_enable_now(GL_ALPHA_TEST);   else gl_disable_now(GL_ALPHA_TEST); }
    if (d & 8u)  { if (w & 8u)  gl_enable_now(GL_TEXTURE_2D);   else gl_disable_now(GL_TEXTURE_2D); }
    if (d & 16u) { if (w & 16u) gl_enable_now(GL_STENCIL_TEST); else gl_disable_now(GL_STENCIL_TEST); }
    if (d & 32u) { if (w & 32u) gl_enable_now(GL_CULL_FACE);    else gl_disable_now(GL_CULL_FACE); }
    if (d & LZ_NOMASK) gl_depthmask_now((w & LZ_NOMASK) ? 0u : 1u);
    s->lz_have = w;
}
#else
/* bench (A4_EAGERGL): every call made where it is asked, as before round 50 -- the A/B's other side */
static void gl_enable(uint32_t c){ gl_enable_now(c); }
static void gl_disable(uint32_t c){ gl_disable_now(c); }
static void gl_depthmask(uint32_t f) __attribute__((unused));
static void gl_depthmask(uint32_t f){ gl_depthmask_now(f); }
static void lz_flush(void) { }
#endif
static void  gl_texsubimage(uint32_t tg,int l,int xo,int yo,int w,int h,uint32_t f,uint32_t t,const void*p){ ((void(*)(uint32_t,int,int,int,int,int,uint32_t,uint32_t,const void*))F(34))(tg,l,xo,yo,w,h,f,t,p); }
#ifdef A4_WINDOW
extern volatile uint32_t *a4_ws_iat_ptr(void);
extern volatile uint32_t *a4_cone_iat_ptr(void);
#define W(i) (a4_ws_iat_ptr()[i])
#define C(i) (a4_cone_iat_ptr()[i])
static void *coe_static(void){ return ((void*(*)(void))C(0))(); }                 /* CCoeEnv::Static() */

static int  ws_flush(void *w){ return ((int(*)(void*))W(2))(w); }
static int  rw_construct(void *r, void *parent, uint32_t h) __attribute__((unused));
static int  rw_construct(void *r, void *parent, uint32_t h){ return ((int(*)(void*,void*,uint32_t))W(8))(r, parent, h); }
static int  rw_construct_backup(void *r, void *parent, int dmode, uint32_t h) __attribute__((unused));
static int  rw_construct_backup(void *r, void *parent, int dmode, uint32_t h){ return ((int(*)(void*,void*,int,uint32_t))W(15))(r, parent, dmode, h); }
static void rw_setextent(void *r, const int *pt, const int *sz){ ((void(*)(void*,const int*,const int*))W(9))(r, pt, sz); }
static void rw_activate(void *r){ ((void(*)(void*))W(10))(r); }
static void rw_setvisible(void *r, int v){ ((void(*)(void*,int))W(11))(r, v); }
static int  rw_setdispmode(void *r, int m) __attribute__((unused));
static int  rw_setdispmode(void *r, int m){ return ((int(*)(void*,int))W(12))(r, m); }
static void rw_nontransparent(void *r){ ((void(*)(void*))W(13))(r); }
static int  egl_window_surface(int d, uint32_t c, void *win, const int *a){ return ((int(*)(int,uint32_t,void*,const int*))F(30))(d, c, win, a); }
static int  egl_swap(int d, int sf){ return ((int(*)(int,int))F(31))(d, sf); }
#endif

/* what the frame's clear covers: colour, and depth/stencil when the pbuffer has them */
static uint32_t clear_bits(volatile struct glr *s)
{
    return GL_COLOR_BUFFER_BIT | (s->zbits ? GL_DEPTH_BUFFER_BIT : 0u) | (s->sbits ? GL_STENCIL_BUFFER_BIT : 0u);
}

#ifdef A4_GPUCHECK
#define A4_GL_NEVER 0x0FF0DEADu                  /* s->up: the bring-up refused this phone's GL for the session */
#define GPU_RETRY 20000u                         /* triangles before a failed bring-up is tried again (a few seconds) */
/* "MBX" or "PowerVR" anywhere in the renderer's name, any case (at most 128 characters read; compared character by
 * character -- no string constants in the blob, whose data is not relocated) */
static inline char gpu_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
static int gpu_is_pvr(const char *r)
{
    if (!r) return 0;
    for (uint32_t i = 0; i < 128u && r[i]; i++) {
        const char a = gpu_up(r[i]);
        if (a == 'M' && gpu_up(r[i + 1]) == 'B' && gpu_up(r[i + 2]) == 'X') return 1;
        if (a == 'P' && gpu_up(r[i + 1]) == 'O' && gpu_up(r[i + 2]) == 'W' && gpu_up(r[i + 3]) == 'E'
            && gpu_up(r[i + 4]) == 'R' && gpu_up(r[i + 5]) == 'V' && gpu_up(r[i + 6]) == 'R') return 1;
    }
    return 0;
}
#endif
static int bringup(volatile struct glr *s)
{
    s->bstep = 1;                                                  /* entered bring-up */
    int disp = egl_get_display(0);                 if (!disp) return 0; s->bstep = 2;
    int a=0,b=0; if (!egl_initialize(disp,&a,&b))   return 0;       s->bstep = 3;
    /* PROBE: does this device's GL offer a pixmap-capable config? That decides
     * whether the zero-copy "render straight into the backbuffer" path is possible
     * on the N95 (vs. the current glReadPixels readback). */
    { int pca[] = { EGL_SURFACE_TYPE, EGL_PIXMAP_BIT, EGL_NONE };
      uint32_t pcfg = 0; int pnum = 0;
      if (egl_choose_config(disp, pca, &pcfg, 1, &pnum) && pnum > 0) s->pixmapcap = 1; }
#ifdef A4_WINDOW
    /* The native window must be in the app's own session. Take the session and
     * root group from CCoeEnv; create our RWindow as a child of the root group,
     * sharing the app's RWsBuffer. The window object is ours (scratch), so the
     * app's framework never sees it, but the server and EGL do, in the right
     * session. The app's own window/DSA region is occluded where ours sits -- on
     * the device the runtime's DSA copy then stops there (CLAUDE.md gap: the
     * bench draws the DSA regardless, so the bench cannot show this). */
    /* The native window must live in the app's own window-server session, the
     * one libGLES_CM resolves via CCoeEnv::Static()->WsSession(). Get CCoeEnv
     * (cone Static, 182, resolves), then find iWsSession and iRootWin INSIDE it
     * by content, not by a fixed offset -- the layout differs across S60
     * editions (SYMBIAN.md), and the bench ROM (RM-409 = Nokia 5320, 3.2) is a
     * different edition from the N95 (3.1), so a measured offset would be wrong
     * on the phone. Both members are MWsClientClass {iWsHandle, iBuffer}; the
     * session has its RSessionBase kernel handle at word+2, the group has a
     * window-server handle at word+0 and the same iBuffer. */
    if (C(0) < 0x10000u) { s->winstep = 0xC0; return 0; }
    void *env = coe_static();           s->winstep = 1; if (!env) return 0;
    s->env = (uint32_t)env;
    volatile uint32_t *e = (volatile uint32_t *)env;
    uint32_t appbuf = 0, appsess = 0, grp = 0;
    /* pass 1: the RWsSession -- word[1] a heap pointer, word[2] a kernel handle */
    for (int o = 0; o + 3 <= 0x80; o++) {
        uint32_t b = e[o + 1], hk = e[o + 2];
        if (b >= 0x00080000u && b < 0x10000000u && hk >= 0x40000000u) { appsess = (uint32_t)env + 4 * o; appbuf = b; break; }
    }
    if (!appsess) { s->winstep = 0xC2; return 0; }
    /* pass 2: the RWindowGroup -- a different member whose iBuffer is the same,
     * preceded by a window-server handle (nonzero, not a pointer). */
    for (int o = 0; o + 2 <= 0x80; o++) {
        uint32_t h = e[o], b = e[o + 1];
        if (b == appbuf && h != 0 && h < 0x00080000u && ((uint32_t)env + 4 * o) != appsess) { grp = (uint32_t)env + 4 * o; break; }
    }
    if (!grp) { s->winstep = 0xC3; return 0; }
    s->appbuf = appbuf; s->appsess = appsess; s->grp = grp;   s->winstep = 3;
    /* build our RWindow object: MWsClientClass {iWsHandle=0, iBuffer=appbuf} */
    uint8_t *wsb = (uint8_t *)A4_WS_OBJ; void *win = wsb;
    for (int i = 0; i < 0x20; i++) wsb[i] = 0;
    ((volatile uint32_t *)win)[1] = appbuf;
#ifdef A4_BACKUP
    /* A BACKED-UP window (window_type backed_up). The server maintains its bitmap
     * and redraws it itself, so the client gets NO redraw events -- the app's cone
     * CCoeRedrawer never sees our window, dissolving the client-handle dilemma
     * (cone wanted 0-or-a-real-control, the window server wants non-zero: WSERV 4).
     * EGL still accepts it (same window_kind::client). Construct takes the display
     * mode. The handle here is a deliberate POISON value (unmapped, aligned,
     * non-zero): if a backed-up window truly bypasses cone, nothing dereferences
     * it and the race runs; if cone ever does touch it, the fault address is this
     * value, proving it does not. */
    if (rw_construct_backup(win, (void *)grp, ECOLOR64K, 0x7FFFFFFCu) != 0) return 0;   s->winstep = 4;
#else
    /* A REDRAW window (it presents; the device rejects a null handle at Construct,
     * WSERV 4) with a CRAFTED minimal CCoeControl as the client handle. The app is
     * a DSA title whose cone control stack is empty (proven: iStack iCount=0,
     * iBase=NULL), so there is no real control to borrow. cone's CCoeRedrawer::RunL
     * asserts (handle&3)==0 (CONE 46), then does window=(CCoeControl*)handle; if
     * (window) window->HandleRedrawEvent(rect). HandleRedrawEvent is
     *   Window().BeginRedraw(r); if(IsReadyToDraw()){...Draw()...} Window().EndRedraw();
     * and IsReadyToDraw() is ((iFlags&(EInvisible|EActivated))==EActivated) ||
     * (iFlags&EBackedUpWindow) -- so iFlags==0 makes it FALSE and the whole draw
     * block (ActivateGc, the virtual Draw, DrawComponents) is skipped. What is left
     * is BeginRedraw/EndRedraw on the control's iWin(+0x20): point it at OUR OWN
     * window and the redraw of our window is a no-op that VALIDATES it (no redraw
     * storm) and dereferences nothing else. No virtual is ever dispatched on this
     * control (Draw is skipped; the keypad-only N95 has no pointer events, the sole
     * aDestination-deref path in CCoeAppUi::HandleWsEventL), so the vtable is unused.
     * This is exactly what the earlier crafted control got wrong -- its iFlags/iWin
     * drove it into the Draw block on a redraw-during-orientation. */
    { uint32_t appui = e[0x24 / 4];   s->appui = appui;   /* diagnostic: confirm empty */
      if (appui >= 0x00080000u && appui < 0x10000000u) {
          volatile uint32_t *au = (volatile uint32_t *)appui;
          uint32_t stk = au[0x0C / 4];   s->istack = stk;
          if (stk >= 0x00080000u && stk < 0x10000000u)
              s->stkcount = ((volatile uint32_t *)stk)[0x04 / 4];
      } }
    uint8_t *cb = (uint8_t *)A4_CTRL_OBJ;
    for (int i = 0; i < 0x28; i++) cb[i] = 0;             /* zeroed: vptr 0, iFlags 0 */
    ((volatile uint32_t *)cb)[0x20 / 4] = (uint32_t)win;  /* iWin -> our own window */
    s->ctrlh = (uint32_t)cb;
    if (rw_construct(win, (void *)grp, (uint32_t)cb) != 0) return 0;   s->winstep = 4;
    rw_setdispmode(win, ECOLOR64K);
#endif
    { int pt[2] = { 0, 0 }, sz[2] = { VP_W, VP_H }; rw_setextent(win, pt, sz); }
    rw_nontransparent(win);
    rw_activate(win); rw_setvisible(win, 1);
    ws_flush((void *)appsess);          s->winstep = 5;
    /* Ask for an OPAQUE 565 config explicitly. Requesting only EGL_BUFFER_SIZE 16
     * lets the device pick a 16-bit config WITH alpha (RGBA4444/5551); the N95
     * window server then screen-door (dither) composites our window -- the
     * checkerboard glitch seen on hardware. EGL_ALPHA_SIZE 0 + 5/6/5 forces the
     * native no-alpha surface, so the window composites opaque. (The bench always
     * composited opaque, so it never showed this; keep 565 explicit for parity.) */
    int ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                 EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5,
                 EGL_ALPHA_SIZE, 0, EGL_BUFFER_SIZE, 16, EGL_NONE };
    uint32_t cfg = 0; int ncfg = 0;
    if (!egl_choose_config(disp, ca, &cfg, 1, &ncfg) || ncfg < 1) return 0; s->winstep = 6;
    int surf = egl_window_surface(disp, cfg, win, 0); if (!surf) return 0; s->bstep = 4; s->winstep = 7;
    int ctx  = egl_context(disp, cfg, 0, 0);          if (!ctx)  return 0; s->bstep = 5;
    s->disp = (uint32_t)disp; s->surf = (uint32_t)surf; s->wvis = 1;
#else
    int pb[] = { EGL_WIDTH, VP_W, EGL_HEIGHT, VP_H, EGL_NONE, 0, 0 };
    uint32_t pcfg = GLES_CONFIG;
#ifdef A4_ZBUF
    /* A pbuffer config WITH a depth buffer: the game depth-tests its perspective class
     * (span 0x333f4 keeps a per-frame 1/z buffer). Config 6, used until now, is a fixed
     * index whose depth on the N95 was never known -- stage 5's depth build lost the road
     * on the phone and was abandoned without that being checked. Falls back to config 6;
     * glGetIntegerv(GL_DEPTH_BITS) below then says whether depth is really there. */
    /* Depth always; then, best first, alpha (the drawn-mask, A4_IMM) and stencil (shadows
     * darken once, KIND_SHAD): depth+alpha+stencil, depth+alpha, depth alone. The N95 has
     * no stencil config (round 10); whether it has alpha is what zcfg/abits will say. */
    { int za[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6,
                   EGL_BLUE_SIZE, 5, EGL_DEPTH_SIZE, 16, EGL_ALPHA_SIZE_Z, 1, EGL_STENCIL_SIZE, 1,
                   EGL_NONE };
      uint32_t c = 0; int n = 0;
      if (egl_choose_config(disp, za, &c, 1, &n) && n > 0) pcfg = c;
      else {
          za[12] = EGL_NONE;                        /* drop the stencil request */
          if (egl_choose_config(disp, za, &c, 1, &n) && n > 0) pcfg = c;
          else {
              za[10] = EGL_NONE;                    /* and the alpha request */
              if (egl_choose_config(disp, za, &c, 1, &n) && n > 0) pcfg = c;
          }
      } }
#endif
    s->zcfg = pcfg;
    int surf = egl_pbuffer(disp, pcfg, pb);  if (!surf) return 0; s->bstep = 4;
    int ctx  = egl_context(disp, pcfg, 0, 0);if (!ctx)  return 0; s->bstep = 5;
#endif
    if (!egl_make_current(disp, surf, surf, ctx))   return 0;       s->bstep = 6;
#ifdef A4_GPUCHECK
    /* round 89 (the owner: "check at startup which graphics chip is present"): the GPU path only on a PowerVR. The N95
     * 8GB's renderer is "1.2.19.1 HW PowerVR MBX with VGP" (its ROM's own string), the bench's "POWERVR EKA2L1". On a
     * phone with no graphics chip the GL is software on the same CPU -- this path through it would be slower than the
     * game's own renderer -- so anything else is refused for the session (-1): the game draws everything itself, as
     * stock. The pbuffer and context made above are left (released from current, never used). */
#ifdef A4_GPUCHECK_NOPVR
    if (1) { (void)gl_getstring(GL_RENDERER); egl_make_current(disp, 0, 0, 0); s->bstep = 0xE0; return -1; }  /* bench: refused */
#endif
    if (!gpu_is_pvr(gl_getstring(GL_RENDERER))) { egl_make_current(disp, 0, 0, 0); s->bstep = 0xE0; return -1; }
#endif
#ifdef A4_RBPROBE
    { extern void a4_rb_note(int, int, int); a4_rb_note(disp, surf, ctx); }
#endif
    gl_viewport(0,0,VP_W,VP_H);
    gl_enable(GL_TEXTURE_2D);
    gl_shademodel(GL_FLAT);
    gl_texenvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    gl_enable(GL_ALPHA_TEST);                         /* colorkey: discard texel-0 (alpha 0) */
    gl_alphafuncx(GL_GREATER, 0);                     /* keep fragments with alpha > 0 */
    gl_color4x(FX,FX,FX,FX);
    gl_enableclient(GL_VERTEX_ARRAY);
    gl_enableclient(GL_TEXTURE_COORD_ARRAY);
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(PX_OFF_ALL, VP_W*FX + PX_OFF_ALL, VP_H*FX - PX_OFF_ALL, -PX_OFF_ALL, -FX, FX);      /* top-left origin, 2D (no depth) */
    gl_matrixmode(GL_MODELVIEW); gl_loadidentity();
    gl_clearcolorx(FX, 0, FX, FX);                   /* sentinel-clear once, so the first pipelined
                                                      * readback (before any draw) is all-sentinel */
    gl_clear(GL_COLOR_BUFFER_BIT);
    s->pminy = VP_H; s->pmaxy = 0;                   /* nothing to read back yet */
    { uint32_t e = gl_geterror(); if (s->errc == 0) s->errc = e; }  /* catch a bring-up GL error */
    /* The read format the implementation prefers besides RGBA/UNSIGNED_BYTE (GL ES 1.1,
     * OES_read_format). The composite reads 565 only where this says RGB/565 (AB_565). Its
     * own error is kept apart, so an implementation without the query cannot set errc. */
    { int f = 0, t = 0;
      gl_getintegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES, &f);
      gl_getintegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE_OES, &t);
      s->rdfmt = (uint32_t)f; s->rdtype = (uint32_t)t; s->rderr = gl_geterror(); }
#ifdef A4_ZBUF
    /* The game's test passes when the pixel's 1/z is >= the stored one, the buffer zeroed
     * each frame (0x31c70 -> 0x2def4): GL_GEQUAL on depth = min(ZK/ZW, 1), cleared to 0.
     * No depth bits -> zbits 0 -> the flags-1 triangles draw untested, as before. */
    { int zb = 0, sb = 0, ab = 0; gl_getintegerv(GL_DEPTH_BITS, &zb); gl_getintegerv(GL_STENCIL_BITS, &sb);
      gl_getintegerv(GL_ALPHA_BITS, &ab);
#ifdef A4_NOSTENCIL
      sb = 0;                                       /* bench: the N95's state (no stencil) */
#endif
      s->zbits = (uint32_t)zb; s->sbits = (uint32_t)sb;
#ifdef A4_IMM
      s->abits = (uint32_t)ab;
#endif
      gl_cleardepthx(0); gl_depthfunc(GL_GEQUAL);
      if (sb > 0) { gl_clearstencil(0); gl_stencilfunc(GL_EQUAL, 0, 0xFFu); gl_stencilop(GL_KEEP, GL_KEEP, GL_INCR); }
      gl_clear(clear_bits(s));
      { uint32_t e = gl_geterror(); if (s->errc == 0) s->errc = e; } }
#endif
    return 1;
}

/* texture cache: returns the cache INDEX for desc+0x30, uploading on a miss and
 * flagging whether the texture is a colorkey (transparent) sprite -- the game's
 * software filler treats texel value 0 as transparent, so a texture with many 0
 * texels is a sprite we must leave to software (the GPU would draw its black
 * background opaque). -1 on failure (caller falls through to software). */
/* Each cache entry's provenance (round 13): the texels it was made from, their size, a
 * sampled hash of them, and the last present it was used in. The cache was keyed by the
 * descriptor address alone, and a descriptor freed and reallocated for another texture
 * -- the garage's next car -- kept the old one's GL texture (stretched, by its UVs
 * normalised for the new size); and it never let an entry go, so after the garage it was
 * full and every new texture went to software. Above the batch scratch, to 0x414000. */
#define A4_GL_TEXC 0x00413000u
struct texc { uint32_t src[NCACHE], wh[NCACHE], hs[NCACHE], lu[NCACHE]; };
#define TX ((volatile struct texc *)A4_GL_TEXC)
#define A4_GL_SCRATCH_TOP 0x00423000u              /* injector.py GL_SCRATCH + GL_SCRATCH_SIZE */
_Static_assert(A4_GL_TEXC + sizeof(struct texc) <= A4_GL_SCRATCH_TOP, "texc past the scratch");
/* tex_index's hint (round 18): a slot + 1 for each hash of (key, table, texels), checked
 * in full before use, so a stale or colliding hint only costs the linear search it
 * replaced (20% of the hook's instructions in round 16's bench profile) */
#define A4_GL_THINT 0x00420800u
#define THINT ((uint16_t *)A4_GL_THINT)
#define THINT_N 1024u
_Static_assert(A4_GL_THINT + 2u * THINT_N <= 0x00421000u, "texture hints past the aggregates");
#ifdef A4_ATLAS
/* Round 24: two shared textures, 1024x512 -- [0] RGB565 for opaque textures, [1] RGBA5551 for
 * colour-keyed ones, as their own textures are (tex_make's tr) -- that a triangle may draw
 * from instead of its texture's own, so consecutive runs of different textures become one
 * draw call (the census: reorder alone 210 calls a frame, with an atlas ~110; a call is
 * ~31 us on the N95). Only where nothing changes: kinds TEX, TEXZ, ADD (ALPHA's texture is
 * RGBA8888, mode 1 is re-baked), textures up to 128x128, and triangles whose texcoords all
 * lie inside [0, 1] of the texture. Each copy is padded by one texel of the opposite edge,
 * so a sample a texel outside (the edge of [0, 1]) reads what GL_REPEAT reads on the
 * texture itself. Shelves by padded height; a full atlas places no more (the texture's own
 * is always there). Per cache slot: where its copy is and in which state. */
#define ATL_W 1024u
#define ATL_SH 48u
#define ATL_PQ 32u               /* copies waiting for the end of a frame */
#ifndef ATL_PER_FRAME
#define ATL_PER_FRAME 4u         /* copies uploaded after one frame's composite, at most */
#endif
struct atl { uint32_t name[2], ok, nsh[2], top[2], h, vs;   /* h: 1024, or 512 if the larger was refused; vs: log2(h) */
             uint16_t shy[2][ATL_SH], shh[2][ATL_SH], shx[2][ATL_SH];
             uint32_t xy[NCACHE]; uint16_t wh[NCACHE]; uint8_t st[NCACHE], ai[NCACHE];
             uint32_t npend, pts[ATL_PQ]; uint16_t pslot[ATL_PQ]; };
#define A4_GL_ATL 0x00422000u
#ifndef A4_REORDER
#error "A4_ATLAS builds its padded copies in the reorder's arrays"
#endif
#define ATL ((volatile struct atl *)A4_GL_ATL)
_Static_assert(A4_GL_ATL + sizeof(struct atl) <= A4_GL_SCRATCH_TOP, "atlas state past the scratch");
#define ATLST_NONE 0u
#define ATLST_OK 1u
#define ATLST_STALE 2u           /* placed, its texture remade: upload again before use */
#define ATLST_FULL 3u            /* refused (no room): not asked again until the slot is remade */
#define ATLST_PENDING 4u         /* placed, waiting for the end of the frame to be uploaded */
#endif

#if defined(A4_STEPTIME) && !defined(A4_AGG)
#error "A4_STEPTIME keeps its sums beside the aggregates: build it with A4_AGG"
#endif
#ifdef A4_AGG
/* Round 19: the race's numbers by A/B mode, over whole segments instead of the ring's last
 * 8 windows. A segment ends at a gap of 1.5 s or more between two renders (a load, a
 * pause); seg[0] is the current one, seg[1] and seg[2] the two before. Per segment and
 * mode ((mode >> 2) & 3): [0..15] the window sums a4_tel.c adds at each capture (renders,
 * ticks, 3D, hook, composite, read, batch draw, 2D, present, grouping, calls, calls before
 * grouping, triangles, presents, skipped, windows), [16..31] the render-to-render times in
 * 5 ms bins ([16] < 60 ms, [17] 60-64, ... [30] 125-129, [31] >= 130), the render after a
 * capture's write left out. Written after the census tail in every capture. */
#define A4_GL_AGG 0x00421000u
struct agg { uint32_t seg[3][4][32]; };
#define AGG ((volatile struct agg *)A4_GL_AGG)
#ifdef A4_STEPTIME
/* Round 30: the game's logic per step, by segment like the aggregates (rotated with them).
 * A span is one call of the race update +1670E: from +15B1C's return (the step count) to
 * the render call +12992 -- the n logic steps, the m - n slow-motion updates and +12D5A.
 * Per segment, 32 words: [0] spans, [1] steps (sum of n), [2] span ticks, [3] +12D5A ticks,
 * [4] the longest span, [5] sum of m - n, [6] +15A52 ticks, [7] its calls, [8..13] spans by
 * n = 0..5, [14] spans of 500 ms or more (a load: left out of everything else), [15] 'STP1',
 * [16..27] spans with n = 1 by length, 4 ms bins ([27] >= 44 ms); then the render call
 * +12992 itself (under 500 ms): [28] its ticks, [29] its ticks before the frame's first
 * triangle, [30] calls, [31] calls with no triangle. Ticks are NTickCount. */
#ifdef A4_FRAMEREC
/* Round 41 (the owner's held-steering jitter, not reproduced on the bench by any measure): the
 * phone's own frames. For each of the last FREC_N renders: the ms it started (a4_ntick), the ms
 * its frame went out (the next made present; 0 if none), the speculation's fraction q16 | the
 * camera mode (race+0x94) << 20 | bit 31 a fraction computed, the player car's x and z, its
 * heading (+0x678) | the camera's yaw (+0x68) << 16, the camera's x and z -- as drawn. [0]
 * 'FRC1', [1] renders recorded; entries of 8 words from [4]. a4_tel.c writes it after the slow
 * block in every capture; tools/frec.py reads it. */
#define A4_GL_FREC 0x00456000u
#define FREC_N 256u
#if defined(A4_KINEDRAW) && !defined(A4_INTERP)
/* engine map 1 (round 47 on the phone: cars flew, and the frame record had no height): a second
 * ring, 'FRC2', in A4_INTERP's block (unused without it): per render [0] the same ms as FRC1's
 * entry, [1] the player's drawn y | the camera's y << 16, [2] the step's y | its +0D0 << 16,
 * [3] the step's x less the drawn x | the step's z less the drawn z << 16 (16 bits each, signed).
 * a4_tel.c appends it after FRC1; tools/frec2.py reads both. */
#define A4_GL_FREC2 0x0045C000u
#define FREC2_N 255u
_Static_assert(A4_GL_FREC2 + 16u + FREC2_N * 16u <= 0x0045D000u, "FRC2 past the block before HP");
#endif
_Static_assert(A4_GL_FREC >= 0x00455800u + 0x680u && A4_GL_FREC + 16u + FREC_N * 32u <= 0x00460000u, "the frame record");
#endif
#ifdef A4_FRC3
#if !(defined(A4_FRAMEREC) && defined(A4_ENG3) && defined(A4_GPUOBJ) && defined(A4_DROPHOLD) && defined(A4_MESH) && defined(A4_BBCELL))
#error "A4_FRC3 goes beside FRC1 in a 3x build with the GPU objects and the sprite cells: A4_FRAMEREC, A4_ENG3, A4_GPUOBJ, A4_DROPHOLD, A4_MESH, A4_BBCELL"
#endif
#if defined(A4_KINEDRAW) || defined(A4_IDLECEN) || defined(A4_RBPROBE)
#error "A4_FRC3 is written right after FRC1 (a4_tel.c): not with FRC2, the idle census or route B's probe after it"
#endif
/* Phone round 76 (after round 75: the choppy rotations, the snap-back in turns, the searchlight hidden behind the road,
 * the far buildings gone mid-way along The Fame Avenue): a third ring beside FRC1, 36 words a render, the same 256
 * renders. [0] FRC1's ms; [1..15] a4_eng.c a4_eng_frc3, before the render: [1] the engine's substep count, [2] its
 * substep | n << 4 | the camera mode << 8 | the slow-motion scale << 16; the player car: [3] heading +678 | turn term
 * +9F8 << 16, [4] pitch +674 | roll +67C << 16, [5] the matrix's forward axis x | z << 16 (+704, +70C), [6] its y |
 * the side axis's y (+714) << 16 -- these two after the render, which makes the matrix as it draws the car
 * (a4_eng_frc3_post) -- [7] velocity x | z << 16, [8] keys (K+4) | steering rate +A1C << 16; one other car:
 * [9] its slot (31 none, 30 not a race slot) | 32 the camera's car / 64 a wreck | +034 (to 511) << 7 | heading << 16, [10]
 * pitch | roll << 16, [11] x, [12] z, [13] y | its wreck path frame +034 << 16, [14] +044 | +048 << 16, [15] +B28's low half |
 * the path +03C << 16 (the wreck's draw, +DD2A: while +034 is not -1 and +B28 bit 11 is set it turns the car -42 x
 * +034 (bit 4 the sign) about the path's axis; +DEFE eases with +044 and +048). After the render: the largest sprite of it the TBillboard path tested or drew (the sprite list, A4_GL_SPL):
 * [16] its rectangle (x / 2 + 64, y / 2 + 64 as bytes: x0, y0, x1, y1), [17] the cells a list face covers | the
 * cells covered at all << 16, [18] its bucket | the nearest cover's << 16, [19] sprites | tested << 8 | its texture's
 * w << 16 | h << 24; the scenery objects, this render's counts (each to 255): [20] taken | refused out of range << 8
 * | the store full << 16 | too near << 24, [21] the camera's rotation or the object moved | texture, mode or mesh << 8
 * | drawn or off << 16 | calls << 24, [22] the taken items' farthest bucket | those at 2,000 or more << 16, [23] the
 * list's triangles drawn | lost << 16 | GL errors << 24 (since the render before began: a4_frc3_pre). What the render
 * drew the cars with -- +A434's outputs, the angles a car is drawn at (+678 with the turn term +9F8 when it slides,
 * the lean from +A04..+A24) and an offset, a4_eng.c a4_h_a434, the first call of the render for that car: [24] the
 * player's second output | its first << 16, [25] its third | the offset's x << 16, [26] the offset's y | z << 16;
 * [27..29] the other car's the same; [30] the camera's pitch +0x64 | roll +0x6C << 16; [31] +A434's calls for the
 * player | for the other car << 8 | all << 16 | the call site of the first (bit 24 the player's from +E88C, bit 25 the
 * other's); the player's own wreck: [32] +034 | +03C << 16, [33] +044 | +048 << 16, [34] +B28's low half | its
 * segment +01C << 16; [35] the other car's address. */
#ifndef A4_GL_FREC3
#define A4_MARK_STATE 0x005B0000u   /* a4_eng.h's */
#define A4_GL_FREC3   0x005B0400u
#define A4_GL_SPL     0x005B9800u
#define A4_GL_GRD     0x005B9A00u
#define A4_FREC3_N    256u
#define A4_FREC3_W    36u
#endif
#define FREC3_N A4_FREC3_N
#define FREC3_W A4_FREC3_W
#define SPL_N   16u
_Static_assert(A4_GL_FREC3 + 16u + FREC3_N * FREC3_W * 4u <= A4_GL_SPL, "FRC3 past the sprite list");
_Static_assert(A4_GL_SPL + 32u + SPL_N * 16u <= A4_GL_GRD, "the sprite list past the list's tiles");
_Static_assert(A4_GL_GRD + 16u + 2u * (VP_W / 16u) * (VP_H / 16u) <= 0x005BA000u, "the list's tiles past the scratch (A4_SCRATCH_SIZE 0x1B9000)");
#endif
#define A4_GL_STEP 0x00421700u
#define STEPB ((volatile uint32_t *)A4_GL_STEP)
_Static_assert(A4_GL_STEP >= A4_GL_AGG + sizeof(struct agg) + 4u && A4_GL_STEP + 3u * 32u * 4u <= 0x00422000u,
               "the step block between the aggregates' format word and the atlas");
#endif
/* the slot of a mode: bit 0 AB_SKIPREP, bit 1 AB_INDEXED (round 20; round 19 used
 * (mode >> 2) & 3, its files carry no format word after the segments) */
#if defined(A4_ABCYCLE17)
#define AGG_SLOT(m) (((m) >> 21) & 1u)                                       /* round 83: the mask skip (AB_MSKIP) */
#elif defined(A4_ABCYCLE16)
#define AGG_SLOT(m) (((m) >> 20) & 1u)                                       /* round 57: the census counting (AB_IDLE) */
#elif defined(A4_ABCYCLE15)
#define AGG_SLOT(m) (((m) >> 18) & 3u)                                       /* route B's probe variant 0..3 */
#elif defined(A4_ABCYCLE14)
#define AGG_SLOT(m) (((m) >> 17) & 1u)                                       /* bit 0 AB_GPUSKY */
#elif defined(A4_ABCYCLE13)
#define AGG_SLOT(m) (((m) >> 15) & 3u)                                       /* bit 0 AB_FRONT, bit 1 AB_MEMO */
#elif defined(A4_ABCYCLE12)
#define AGG_SLOT(m) (((m) >> 14) & 1u)                                       /* bit 0 AB_ZSKIP */
#elif defined(A4_ABCYCLE11)
#define AGG_SLOT(m) (((m) >> 12) & 3u)                                       /* bit 0 AB_PX6, bit 1 AB_PXPLD */
#elif defined(A4_ABCYCLE10)
#define AGG_SLOT(m) (((m) >> 10) & 2u)                                       /* bit 1: AB_HSPEC */
#elif defined(A4_ABCYCLE9)
#define AGG_SLOT(m) (((m) >> 9) & 2u)                                        /* bit 1: AB_MESH */
#elif defined(A4_ABCYCLE8)
#define AGG_SLOT(m) (((m) >> 8) & 2u)                                        /* bit 1: AB_ATLAS */
#elif defined(A4_ABCYCLE7)
#define AGG_SLOT(m) ((((m) >> 7) & 1u) | (((m) >> 7) & 2u))                  /* bit 0: AB_PLD, bit 1: AB_BIGSTRIP */
#elif defined(A4_ABCYCLE6)
#define AGG_SLOT(m) ((((m) >> 2) & 1u) | (((m) >> 5) & 2u))                  /* bit 1: AB_DEFER */
#else
#define AGG_SLOT(m) ((((m) >> 2) & 1u) | ((((m) >> 3) | ((m) >> 4)) & 2u))   /* bit 1: AB_INDEXED or AB_LEAN */
#endif
_Static_assert(A4_GL_AGG + sizeof(struct agg) <= A4_GL_SCRATCH_TOP, "aggregates past the scratch");
static void agg_render(uint32_t now)
{
    uint32_t last = A4_PERF[PF_LASTFIRST];
    A4_PERF[PF_LASTFIRST] = now;
    uint32_t wrote = A4_PERF[PF_FLAGS] & PFF_WROTE;
    A4_PERF[PF_FLAGS] &= ~PFF_WROTE;
    if (!last || wrote) return;
    uint32_t iv = now - last;
    if (iv >= 1500u) {                                  /* a load or a pause: a new segment */
        volatile uint32_t *a = &AGG->seg[0][0][0];
        for (uint32_t k = 0; k < 128u; k++) { a[256u + k] = a[128u + k]; a[128u + k] = a[k]; a[k] = 0; }
#ifdef A4_STEPTIME
        for (uint32_t k = 0; k < 32u; k++) { STEPB[64u + k] = STEPB[32u + k]; STEPB[32u + k] = STEPB[k]; STEPB[k] = 0; }
#endif
        return;
    }
    uint32_t b = iv < 60u ? 0u : iv >= 130u ? 15u : ((iv - 55u) * 13108u) >> 16;   /* /5, exact here */
    AGG->seg[0][AGG_SLOT(A4_PERF[PF_MODE])][16u + b]++;
}
#endif
#ifdef A4_STEPTIME
/* The race update's calls, rerouted through here (injector STEP_HOOKS: the four bl's become
 * BLX). Each calls the game's own function at the placeholder's target; the return value is
 * passed back although +1670E reads none of them. */
extern const int32_t a4_stepcnt, a4_stepcam, a4_steprend, a4_stepmain;   /* a4_gl.s */
extern int a4_gcall1(uint32_t fn, uint32_t a0);    /* a4_gl.s: a game call that keeps r4-r11 */
#define GAMEFN(ph) ((uint32_t)(uintptr_t)&(ph) + (uint32_t)(ph))
#ifdef A4_TRACEARM
/* bench: an empty function entered once, at the A4_TRACEARM-th timed span, so a PC trace
 * (EKA2L1_PCTRACE_START = this function's address) starts mid-race instead of at the boot */
__attribute__((noinline)) void a4_trace_arm(void) { __asm__ volatile("" ::: "memory"); }
#endif
int a4_step_count(void *self, int32_t *m, int32_t *n)           /* +16796: bl +15B1C */
{
#ifdef A4_HALFSPEC
    {   /* a speculative state is put back after the render that draws it, or at the even
         * half-step after it, both inside the update that made it; one still pending here
         * outlived its update (none should: the early returns are in whole steps, after the
         * restore) and may belong to a race that is gone -- dropped, never restored, counted */
        volatile uint32_t *sp = (volatile uint32_t *)0x00447000u;   /* A4_GL_SPEC */
        if (sp[1]) { sp[1] = 0; sp[30]++; }
    }
#endif
#ifdef A4_LOCKSTEP
    {   /* the time the step count reads (+15B1C: t = [[G+0x1114]+0x2C], G from +52CA0, taken
         * here to be [race+0x38] -- the key object K's word 11; last t at [race+0x44]) set to
         * exactly A4_LOCKSTEP periods on, so no reader of that clock sees the host's */
        uint32_t race = (uint32_t)(uintptr_t)self, ctx = *(volatile uint32_t *)(race + 0x38);
        uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
#ifdef A4_LOCKSTEP_P
        uint32_t P = A4_LOCKSTEP_P;  /* the period each lockstep update advances by */
#else
        uint32_t P = (A4_LOCKSTEP) == 2 ? 10667u : 21333u;
#endif
        if (K) ((volatile uint32_t *)K)[11] = *(volatile uint32_t *)(race + 0x44) + (uint32_t)(A4_LOCKSTEP) * P;
    }
#endif
#ifdef A4_TRACEARM
    if (STEPB[0] == (uint32_t)(A4_TRACEARM)) a4_trace_arm();
#endif
#ifdef A4_BENCH_SLOWMO
    /* bench (round 41): the game's slow motion forced -- the race's time scale (+15B1C reads
     * [race+0x84C], 256 normal) set to A4_BENCH_SLOWMO for 3 s of every 10 (host ms), 256 the
     * rest -- to reproduce on the bench what a takedown's slow motion does to the frames */
    *(volatile uint32_t *)((uint32_t)(uintptr_t)self + 0x84Cu) = ((a4_ntick() / 1000u) % 10u) >= 7u ? (uint32_t)(A4_BENCH_SLOWMO) : 256u;
#endif
#ifdef A4_BENCH_SLOWCAM
    /* bench (round 73): the game's slow motion forced while the race camera (race+0x48) is the crash camera (mode
     * 0x18: the camera object is race+0x48 itself, its mode at +0x4C, race+0x94) -- a takedown's slow motion where the
     * crash-steer route only crashes at normal speed */
    *(volatile uint32_t *)((uint32_t)(uintptr_t)self + 0x84Cu) = *(volatile uint32_t *)((uint32_t)(uintptr_t)self + 0x94u) == 0x18u ? 512u : 256u;
#endif
#ifdef A4_BENCH_SLOWSTEP
    /* bench (round 73): the game's slow motion forced by the race's own step (race+0x30) -- 512 for A4_BENCH_SLOWSTEP
     * steps of every three times that, 256 the rest -- so two lockstep runs slow down on the same whole steps */
    {   const uint32_t st = *(volatile uint32_t *)((uint32_t)(uintptr_t)self + 0x30u);
        *(volatile uint32_t *)((uint32_t)(uintptr_t)self + 0x84Cu) = st > 200u && (st / (A4_BENCH_SLOWSTEP)) % 3u == 2u ? 512u : 256u; }
#endif
    int r = ((int (*)(void *, int32_t *, int32_t *))GAMEFN(a4_stepcnt))(self, m, n);
#if defined(A4_ENG6) && defined(A4_ENG3)
    { extern void a4_eng6_count(uint32_t race, int32_t *m, int32_t *n); a4_eng6_count((uint32_t)(uintptr_t)self, m, n); }
#endif
#ifdef A4_LOCKSTEP
    /* bench (round 31): game time cut loose from the clock -- every race update that would
     * render runs exactly A4_LOCKSTEP steps (1 normal, 2 with the step halved) and then
     * renders, so steps and renders interleave the same way in every run and in both builds
     * (the render feeds the simulation). The game runs slower than real time when behind. */
    if (*m > 0) { *m = (int32_t)(A4_LOCKSTEP); *n = (int32_t)(A4_LOCKSTEP); }
#endif
    volatile uint32_t *pf = A4_PERF;
    pf[PF_LSTEP] = ((uint32_t)*n & 0xFFu) | (((uint32_t)*m & 0xFFu) << 8);
    pf[PF_SCAM] = 0; pf[PF_SMAIN] = 0; pf[PF_NMAIN] = 0;
    pf[PF_FLAGS] |= PFF_LOGIC;
    pf[PF_MLOGIC] = a4_ntick();                                 /* last: the call above is not in it */
    return r;
}
#ifdef A4_CARREC
/* bench (round 31, the faster-step work): each logic step, after the game has taken its
 * keys (+25E8), a record of the step and the player car, handed to an empty function so
 * EKA2L1_PCMEM can write them out (two ats at its address: 0x20 bytes at r0, the car at r1).
 * The record: 'CREC', the step number, the key bits before and now (K+0, K+4, K =
 * [[race+0x38]+0x1114]), the car, the player's index, the race's step period word. */
#define A4_GL_CREC 0x00421900u      /* after STEPB (0x421700 + 3 x 128 = 0x421880) */
__attribute__((noinline)) void a4_rec_emit(const void *hdr, const void *car)
{ __asm__ volatile("" :: "r"(hdr), "r"(car) : "memory"); }
#ifdef A4_RENDREC
/* a second emitter for the per-render dumps of the race and its context (EKA2L1_PCMEM ats
 * at its own address: r0 0x20, r1 and r2 0x4000 each); its body differs so it is not merged */
__attribute__((noinline)) void a4_rec_emit3(const void *hdr, const void *race, const void *ctx)
{ __asm__ volatile("nop\n\tnop" :: "r"(hdr), "r"(race), "r"(ctx) : "memory"); }
#endif
/* round 41 (the oracle with the camera): the header, the player car and the race object's first
 * 0x100 bytes (its camera +0x58..+0x70) -- EKA2L1_PCMEM ats at its address: r0 0x20, r1 0xA00,
 * r2 0x100 */
__attribute__((noinline)) void a4_rec_emit2(const void *hdr, const void *car, const void *race)
{
    __asm__ volatile("" : : "r"(hdr), "r"(car), "r"(race) : "memory");
}
#ifndef A4_AS_START
#define A4_AS_START 260u             /* A4_AUTOSTEER: the step the weave starts (the race starts at ~145) */
#endif
#ifndef A4_AS_ON
#define A4_AS_ON 3u                  /* steps a turn key is held */
#endif
#ifndef A4_AS_OFF
#define A4_AS_OFF 14u                /* steps free after it */
#endif
#ifndef A4_KEY_R
#define A4_KEY_R 0x8u                /* '2' (turn right, landscape 270): a guess -- '5' is bit 6 */
#endif
#ifndef A4_KEY_L
#define A4_KEY_L 0x200u              /* '8' (turn left) */
#endif
#ifdef A4_AUTOPILOT
/* bench (round 45): the autopilot's '5' (K+4 bit 6) released from step A4_AUTOPILOT_REL on, to
 * tell the turbo's words from the rest (the car keeps its speed on its own once moving) */
#ifdef A4_AUTOPILOT_REL
#define A4_AP_KEY(st) ((st) >= (A4_AUTOPILOT_REL) ? 0u : 0x40u)
#elif defined(A4_AUTOPILOT_TAP)
/* or let go for three steps in every A4_AUTOPILOT_TAP: a fresh press of '5' each time (the
 * bench script must not hold the key itself: NOKEY5=1) */
#define A4_AP_KEY(st) ((st) % (A4_AUTOPILOT_TAP) < 3u ? 0u : 0x40u)
#else
#define A4_AP_KEY(st) 0x40u
#endif
#endif
#ifdef A4_AUTOPILOT
#ifndef A4_KEY_BRAKE
#define A4_KEY_BRAKE 0x80u           /* '6' (brakes; reverse at rest): a guess by the pattern above */
#endif
/* the autopilot's keys this step */
static __attribute__((unused)) uint32_t ap_key(uint32_t race, uint32_t st)
{
#ifdef A4_AUTOPILOT_UNSTICK
    /* bench (round 45): the bench driver cannot get a stopped car going again -- a car at rest
     * mid-race with '5' held stays dead (+A00 900, speed 0) in every build, stock included (the
     * lockstep records orna, orn, ors). At rest 12 or more steps after its last contact (+0E0):
     * '6' (brakes: reverse) for 20 steps, then '5' with '2' (turn right) for 20, and round again
     * -- one rule for every build, in game steps */
    uint32_t pl = *(volatile uint32_t *)(race + 0x390);
    uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 16u;
    uint32_t car = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
    if (car) {
        volatile int32_t *cw = (volatile int32_t *)car;
        int32_t e0 = cw[0xE0u / 4u];
        if (cw[0x7D0u / 4u] == 0 && e0 >= 12)
            return (e0 % 40) < 20 ? A4_KEY_BRAKE : (0x40u | A4_KEY_R);
    }
#else
    (void)race;
#endif
#ifdef A4_BENCH_REVERSE
    /* bench (round 88, after r91c: the owner -- no reflection on the front windshield while reversing, the camera at
     * the car's front): the brake held from step A4_BENCH_REVERSE for A4_BENCH_REVERSE_LEN steps -- '6' and bit 18,
     * which +2092 adds to action 0's (the brake's) mapped keys whatever the save's key map says (round 74's reading for
     * the nitro's bit 19): the car stops, then reverses, and the chase camera turns to its front */
#ifndef A4_BENCH_REVERSE_LEN
#define A4_BENCH_REVERSE_LEN 120u
#endif
    /* (held throughout, or let go once after 40 steps, the car stopped and stayed: so a fresh press every 20 steps,
     * 3 let go in each) */
    if (st >= (A4_BENCH_REVERSE) && st < (A4_BENCH_REVERSE) + (A4_BENCH_REVERSE_LEN))
        return ((st - (A4_BENCH_REVERSE)) % 20u < 3u) ? 0u : A4_KEY_BRAKE | 0x40000u;
#endif
    return A4_AP_KEY(st);
}
#endif
/* what: 1 the keys and the step count (at the whole step), 2 the record (round 43: a half-step
 * build emits it at the odd half-step, the state the whole step left, as a normal build's next
 * step sees it), 3 both */
#ifdef A4_BENCH_INJECT
#include "eng/inject.h"
#endif
static void car_record(uint32_t race, uint32_t what)
{
#ifdef A4_ENG3
    {   /* round 50, the 3x engine: the keys and the record before a whole step only (a4_eng.h's state:
         * magic, race, cnt, sub, n -- round 73: the next race step is whole when the last was its step's n-1st), so
         * the autopilot's scripts and the records keep the game's steps (85.33 ms; 170.67 in slow motion) */
        volatile uint32_t *eg = (volatile uint32_t *)0x0045D000u;
        if (eg[0] == 0x33454E47u && eg[2] != 0u && eg[3] + 1u < eg[4]) return;
    }
#endif
    volatile uint32_t *r = (volatile uint32_t *)A4_GL_CREC;
    uint32_t ctx = *(volatile uint32_t *)(race + 0x38);
    uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
    uint32_t pl = *(volatile uint32_t *)(race + 0x390);
    uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
    uint32_t car = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
#ifdef A4_AUTOPILOT
    /* bench: the keys replaced by a script in game time (the same in a normal and a
     * halved-step build): accelerate (K+4 bit 6, the '5' key) held from the first step */
#ifdef A4_AUTOSTEER
    /* round 41: and steering in game time -- throttle to A4_AS_START, then right held A4_AS_ON
     * steps, free A4_AS_OFF, left A4_AS_ON, free A4_AS_OFF, round again (r[1]: the steps so far) */
    if (K && (what & 1u)) {
        uint32_t k = 0x40u, st = r[1];
        if (st >= (A4_AS_START)) {
            uint32_t ph = (st - (A4_AS_START)) % (2u * ((A4_AS_ON) + (A4_AS_OFF)));
            k |= ph < (A4_AS_ON) ? A4_KEY_R : (ph >= (A4_AS_ON) + (A4_AS_OFF) && ph < 2u * (A4_AS_ON) + (A4_AS_OFF)) ? A4_KEY_L : 0u;
        }
        ((volatile uint32_t *)K)[0] = k; ((volatile uint32_t *)K)[1] = k;
    }
#else
    if (K && (what & 1u)) {
        uint32_t k = ap_key(race, r[1]);
#ifdef A4_AUTOPILOT_TAP
        /* round 69: K[0] is the handler's last keys and K[1] this step's -- the builder's presses (the nitro, bit 0x20)
         * are K[1] & ~K[0]. Written equal, a tap was never a press: K[0] now holds the last step's script */
        uint32_t k0 = r[1] ? ap_key(race, r[1] - 1u) : k;
#endif
#if defined(A4_BENCH_SEEK) && defined(A4_ENG3)
        /* bench (round 73): the seek driver on the 3x engine -- the nearest car ahead within 2,500, traffic (live:
         * +0x128 bit 0 clear) or an opponent (race slots 0-7 but the player), steered at by the bearing's sign: to
         * hit traffic and take opponents down, which the racing line rarely does (the takedown camera) */
        {   extern uint32_t a4_eng_traffic(void);
            const uint32_t ta = a4_eng_traffic();
            if (car && r[1] > 200u) {
                const volatile int32_t *pc = (const volatile int32_t *)car;
                int32_t vx = pc[0x10u / 4u], vz = pc[0x18u / 4u], best = 0x7FFFFFFF; int64_t bcr = 0;
                for (uint32_t i = 0; i < 24u; i++) {
                    const volatile int32_t *t;
                    if (i < 16u) { if (!ta) continue; t = (const volatile int32_t *)(ta + i * 0x148u); if (t[0x128u / 4u] & 1) continue; }
                    else { const uint32_t oc = *(volatile uint32_t *)(race + 0x394u + 4u * (i - 16u)); if (!oc || oc == car) continue; t = (const volatile int32_t *)oc; }
                    int32_t dx = t[1] - pc[1], dz = t[3] - pc[3];
                    if (dx > 2500 || dx < -2500 || dz > 2500 || dz < -2500) continue;
                    int64_t dot = (int64_t)vx * dx + (int64_t)vz * dz;
                    int32_t d = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
                    if (dot <= 0 || d < 150 || d >= best) continue;
                    best = d; bcr = (int64_t)vx * dz - (int64_t)vz * dx;
                    int64_t lim = ((int64_t)((vx < 0 ? -vx : vx) + (vz < 0 ? -vz : vz)) * d) / 40;
                    if (bcr < lim && bcr > -lim) bcr = 0;
                }
                if (best != 0x7FFFFFFF && bcr) k |= ((bcr > 0) == ((A4_BENCH_SEEK) > 0)) ? A4_KEY_R : A4_KEY_L;
            }
        }
#endif
#if defined(A4_BENCH_SEEK) && defined(A4_SPECTRAFFIC)
        /* bench (r49 on the phone: traffic "passed through"): steer at the nearest live traffic car
         * ahead (its +0x128 bit 0 clear: the collision's own skip), by the game's positions -- to
         * meet traffic far more often than the racing line does. A4_BENCH_SEEK is the sign: 1 or -1
         * (which key turns which way is a guess, settled by whether the bearing closes) */
        uint32_t ta = ((volatile uint32_t *)0x00447000u)[27];   /* A4_GL_SPEC word 27: the traffic array (a4_h_fb12) */
        if (car && ta && r[1] > 200u) {
            const volatile int32_t *pc = (const volatile int32_t *)car;
            int32_t vx = pc[0x10u / 4u], vz = pc[0x18u / 4u], best = 0x7FFFFFFF; int64_t bcr = 0;
            for (uint32_t i = 0; i < 16u; i++) {
                const volatile int32_t *t = (const volatile int32_t *)(ta + i * 0x148u);
                if (t[0x128u / 4u] & 1) continue;
                int32_t dx = t[1] - pc[1], dz = t[3] - pc[3];
                if (dx > 2500 || dx < -2500 || dz > 2500 || dz < -2500) continue;
                int64_t dot = (int64_t)vx * dx + (int64_t)vz * dz;
                int32_t d = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
                if (dot <= 0 || d < 150 || d >= best) continue;
                best = d; bcr = (int64_t)vx * dz - (int64_t)vz * dx;
                /* bearing's sine x |v||d|: steer when it is over ~2 degrees of the way */
                int64_t lim = ((int64_t)((vx < 0 ? -vx : vx) + (vz < 0 ? -vz : vz)) * d) / 40;
                if (bcr < lim && bcr > -lim) bcr = 0;
            }
            if (best != 0x7FFFFFFF && bcr) k |= ((bcr > 0) == ((A4_BENCH_SEEK) > 0)) ? A4_KEY_R : A4_KEY_L;
        }
#endif
#ifdef A4_AUTOPILOT_TAP
        ((volatile uint32_t *)K)[0] = k0; ((volatile uint32_t *)K)[1] = k;
#else
        ((volatile uint32_t *)K)[0] = k; ((volatile uint32_t *)K)[1] = k;
#endif
#ifdef A4_BENCH_NITRO
        /* bench (round 73, the helicopter "farther every time I hit the nitro"): a press of the nitro (bit 0x20, a
         * press being K[1] & ~K[0]) every A4_BENCH_NITRO steps from step 260 */
        if (r[1] >= 260u && r[1] % (A4_BENCH_NITRO) == 0u) {
            /* round 74: and bit 19, which +2092 adds to action 1's (the nitro's) mapped keys whatever the save's
             * key map says -- 0x20 alone started no boost on the owner's save */
            ((volatile uint32_t *)K)[1] = ((volatile uint32_t *)K)[0] | 0x20u | 0x80000u;
#ifdef A4_BENCH_NITROFILL
            /* round 74: the autopilot earns no nitro, so a press started nothing (+1BE70 starts a boost at +AD8 >=
             * 256, chains one at > 512): the player's +AD8 topped up to A4_BENCH_NITROFILL before each press */
            const uint32_t pl_ = *(volatile uint32_t *)(race + 0x390u), pi_ = pl_ ? *(volatile uint32_t *)(pl_ + 0xCu) : 16u;
            const uint32_t pc_ = pi_ < 16u ? *(volatile uint32_t *)(race + 0x394u + 4u * pi_) : 0u;
            if (pc_ && *(volatile int32_t *)(pc_ + 0xAD8u) < (A4_BENCH_NITROFILL)) *(volatile int32_t *)(pc_ + 0xAD8u) = (A4_BENCH_NITROFILL);
#endif
        }
#endif
    }
#endif
#endif
    if (what & 1u) r[1]++;
#ifdef A4_BENCH_SEED
    /* bench (round 50, the engine's lockstep oracle): the C library's random() state set to the same
     * value at the race's first step in every run -- two runs of one build parted at step ~136 because
     * the menus before the race (real-time key presses) draw a different count of random numbers. On
     * the bench's libc (EKA2L1, measured with EKA2L1_WATCH): random()'s 31-word table at 0x50016C, the
     * front pointer at 0x50014C three words ahead of the rear one at 0x500150. Never in a phone build. */
    if ((what & 1u) && r[1] == 1u) {
        volatile uint32_t *tb = (volatile uint32_t *)0x0050016Cu;
        uint32_t x = (uint32_t)(A4_BENCH_SEED);
        for (uint32_t k = 0; k < 31u; k++) { x = x * 1103515245u + 12345u; tb[k] = x; }
        *(volatile uint32_t *)0x00500150u = 0x0050016Cu;
        *(volatile uint32_t *)0x0050014Cu = 0x0050016Cu + 12u;
        /* and rand() -- a Park-Miller generator (16807: its first write after a seed of 1, EKA2L1_WATCH)
         * with its own state at 0x500148: called by the traffic (+F1B0) and the cars' helpers in the step */
        *(volatile uint32_t *)0x00500148u = (uint32_t)(A4_BENCH_SEED) | 1u;
    }
#endif
#ifdef A4_BENCH_STALL
    /* bench (round 43): the player stopped dead at this step -- speed, engine, velocity zeroed --
     * to see whether the game itself gets a stopped car going again */
    if ((what & 1u) && car && r[1] >= (A4_BENCH_STALL) && r[1] < (A4_BENCH_STALL) + 3u) {
        volatile int32_t *cw = (volatile int32_t *)car;
        cw[0x7D0u / 4u] = 0; cw[0x7D8u / 4u] = 0; cw[0x680u / 4u] = 0; cw[0x688u / 4u] = 0;
        cw[0x010u / 4u] = 0; cw[0x014u / 4u] = 0; cw[0x018u / 4u] = 0; cw[0x0B4u / 4u] = 0;
        cw[0x0A8u / 4u] = cw[0x004u / 4u]; cw[0x0ACu / 4u] = cw[0x008u / 4u]; cw[0x0B0u / 4u] = cw[0x00Cu / 4u];
    }
#endif
#ifdef A4_BENCH_INJECT
    /* bench (round 50): at the steps tools/mkinject.py chose, the player car becomes stock's at that step
     * (renderer/eng/inject.h, from a stock run's record; the vtable, owner block and address words stay
     * the live car's), so stock and the 3x engine go on from one state and compare like for like.
     * Before a whole step (the 3x engine's records are taken there too). Never in a phone build. */
    if ((what & 1u) && car) {
        for (uint32_t q = 0; q < A4_INJ_N; q++) {
            if (r[1] != a4_inj_step[q]) continue;
            volatile uint32_t *cw = (volatile uint32_t *)car;
            for (uint32_t k = 0; k < A4_INJ_W; k++)
                if (!((a4_inj_keep[k >> 5] >> (k & 31u)) & 1u)) cw[k] = a4_inj_car[q][k];
#ifdef A4_ENG3
            ((volatile uint32_t *)0x0045D000u)[7] = 1u;   /* a4_eng.h ENG->flush: the lag rings held the old car */
#endif
        }
    }
#endif
    if (!(what & 2u)) return;
    r[0] = 0x43455243u; r[2] = K ? ((volatile uint32_t *)K)[0] : 0; r[3] = K ? ((volatile uint32_t *)K)[1] : 0;
    r[4] = car; r[5] = idx; r[6] = K ? ((volatile uint32_t *)K)[11] : 0; r[7] = *(volatile uint32_t *)(race + 0x44);
#ifdef A4_CREC_SCALE
    /* bench (round 73): the slow-motion scale (race+0x84C) << 8 and the engine's substeps a step (n) << 24 beside it */
    r[5] = idx | (*(volatile uint32_t *)(race + 0x84Cu) & 0xFFFFu) << 8 | (*(volatile uint32_t *)0x0045D010u & 0xFFu) << 24;
#endif
#ifdef A4_HDIST
    {   /* bench (round 73): the helicopter -- the police slot holding type 4 (+C70) -- its x, y, z, the player's x, z
         * and the player's boost countdown +AE0 in the header words 2-7, 'HDST' */
        /* round 74: race slot 10 (police slot 2) while it holds type 4, as A4_HELIREC took it (hn3 / hn4: the first or
         * the nearest type-4 unit was a parked one at height -776) */
        const uint32_t h10 = *(volatile uint32_t *)(race + 0x394u + 4u * 10u);
        const uint32_t hc = h10 && *(volatile int32_t *)(h10 + 0xC70u) == 4 ? h10 : 0u;
        r[0] = 0x54534448u;
        r[2] = hc ? *(volatile uint32_t *)(hc + 4u) : 0x80000000u; r[3] = hc ? *(volatile uint32_t *)(hc + 8u) : 0u; r[4] = hc ? *(volatile uint32_t *)(hc + 0xCu) : 0u;
        r[5] = car ? *(volatile uint32_t *)(car + 4u) : 0u; r[6] = car ? *(volatile uint32_t *)(car + 0xCu) : 0u; r[7] = car ? *(volatile uint32_t *)(car + 0xAE0u) : 0u;
    }
#endif
    a4_rec_emit2((const void *)r, car ? (const void *)car : (const void *)r, (const void *)race);
#ifdef A4_CARREC_AI
    {   /* bench (round 43): an opponent too (race slot 1, or 2 if the player is 1): 'CREA' */
        volatile uint32_t q[8];          /* on the stack: CREC + 0x40 is A4_GL_HSTEP */
        uint32_t ai = idx == 1u ? 2u : 1u, aic = *(volatile uint32_t *)(race + 0x394 + 4u * ai);
        q[0] = 0x41455243u; q[1] = r[1]; q[2] = r[2]; q[3] = r[3]; q[4] = aic; q[5] = ai; q[6] = r[6]; q[7] = r[7];
        if (aic) a4_rec_emit2((const void *)q, (const void *)aic, (const void *)race);
    }
#endif
}
#endif
int a4_step_main(void *self)                                    /* +167B4: bl +15A52, once a step */
{
#if defined(A4_CARREC) && defined(A4_HALFPHYS)
    car_record((uint32_t)(uintptr_t)self, 1u);
#elif defined(A4_CARREC)
    car_record((uint32_t)(uintptr_t)self, 3u);
#endif
    uint32_t t0 = a4_ntick();
    int r = ((int (*)(void *))GAMEFN(a4_stepmain))(self);

    A4_PERF[PF_SMAIN] += a4_ntick() - t0; A4_PERF[PF_NMAIN]++;
    return r;
}
#if defined(A4_ENG6) && defined(A4_ENG3)
extern const int32_t a4_stepfill;
int a4_step_fill(void *self)                                    /* +1693C: bl +1300C (round 73, A4_ENG6 builds only) */
{
    extern void a4_eng6_fill_pre(void), a4_eng6_fill_post(void);
    a4_eng6_fill_pre();
    int r = a4_gcall1(GAMEFN(a4_stepfill), (uint32_t)(uintptr_t)self);
    a4_eng6_fill_post();
    return r;
}
#endif
int a4_step_cam(void *self)                                     /* +16966: bl +12D5A */
{
    uint32_t t0 = a4_ntick();
    int r = a4_gcall1(GAMEFN(a4_stepcam), (uint32_t)(uintptr_t)self);
    A4_PERF[PF_SCAM] += a4_ntick() - t0;
    return r;
}
#ifdef A4_HALFLOGIC
/* Round 31, milestone 1: with the step halved (A4_HALFSTEP), the game's whole step runs on
 * every other half-step only and the others do nothing, so the game keeps its speed; a
 * render whose batch held no whole step is skipped (the render feeds the simulation: the
 * texture animator, per-car flips and countdowns in +12952), so renders fall after whole
 * steps as in the normal build. The plumbing for the half-steps that will move the cars. */
#ifdef A4_STEPTIME
_Static_assert(A4_GL_STEP + 3u * 32u * 4u <= 0x00421900u, "the step block runs into the bench records (round 31: it did, at 0x421800)");
#endif
#define A4_GL_HSTEP 0x00421940u      /* [0] half-steps, [1] whole steps since the last render,
                                      * [2] calls recorded this whole step, [3] replaying,
                                      * [4] calls past HCALL_MAX (not recorded),
                                      * [5] whole steps since a render kept its own changes */
#ifdef A4_HALFMOTION
/* Milestone 2: the whole step's car calls -- the physics loop's +1DE78/+1F1F8 (the player)
 * and +1F1F8/+1FD0E (every other car) and the movement loop's +1EA64/+1FD5C -- are recorded with their arguments as the step makes them
 * and replayed on the odd half-step after it, so the cars move every half-step. Untouched
 * inside, each call still advances a whole step's worth: the comparison against the normal
 * build names what to halve. Up to HCALL_MAX calls (15 car slots, two loops, and room);
 * calls past it are counted at HSTEP[4]. */
#define A4_GL_HCALL 0x00421960u      /* HCALL_MAX x 6 words: which, r0..r3, the stack argument */
#define HCALL_MAX 48u
_Static_assert(A4_GL_HCALL + HCALL_MAX * 6u * 4u <= 0x00422000u, "the recorded car calls past the atlas");
extern const int32_t a4_hc_1de78, a4_hc_1f1f8, a4_hc_1ea64, a4_hc_1fd5c, a4_hc_1fd0e;   /* a4_gl.s */
static void hcall_rec(uint32_t which, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t s0)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
    if (h[3]) return;
    if (h[2] >= HCALL_MAX) { h[4]++; return; }
    volatile uint32_t *c = (volatile uint32_t *)A4_GL_HCALL + 6u * h[2]++;
    c[0] = which; c[1] = a0; c[2] = a1; c[3] = a2; c[4] = a3; c[5] = s0;
}
typedef int (*fn5)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef int (*fn3)(uint32_t, uint32_t, uint32_t);
typedef int (*fn2)(uint32_t, uint32_t);
typedef int (*fn1)(uint32_t);
#ifdef A4_HALFPHYS
/* Round 42 (owner, after the interpolation: "I think we need to find a way for the game to
 * actually produce these frames with the physics working accordingly"): the game's logic every
 * half-step for real. The step has no time delta (round 30): its amounts are per step. So the
 * game's own code runs every half-step -- the cars' physics and movement and the camera, with the
 * keys of that half-step -- and of what it changes, the continuous quantities are kept half:
 *  - the movement (+1EA64, +1FD5C) is handed half the car's velocity (+010/+014/+018: exactly
 *    the position's change a step, the oracle's stock run) and integrates half a step itself --
 *    walls, the track segment, all its own; the velocity put back after (a collision's change
 *    to it scaled back up);
 *  - the physics (+1DE78, +1F1F8, +1FD0E): its change to each rate field (hp_rate: the speed
 *    words, +7D8, the heading +678, +680/+688, the steering +0B8/+0C0, the slip +0C4/+0CC,
 *    +028, the wheels' phase +020, the step counters +0E0/+820) kept half;
 *  - the camera (+12DEC): its change to the position, angles, transition counter and lag pair
 *    kept half -- unless it is playing a script (a takedown, a crash, an event camera), which
 *    then runs at the whole step only, as the game made it.
 * Halves of integer units carry their remainder (hp_half), so two half-steps add up exactly.
 * Everything else (the race's decisions, timers, the AI's choices, traffic, effects, sounds)
 * runs once a step in the game's own whole step, as now. Nothing is put back: every half-step
 * is the game's state. Only the render after an odd half-step has its own once-a-step changes
 * undone (the per-car flip, the countdown, +0x388), as the game renders once a step. */
#define A4_GL_HP 0x0045D000u
#define HP_CARS 16u
/* Which words each call changes, measured (hpc: the player car copied before each of its calls at
 * an odd half-step, 1,451 calls, the Veyron): +1DE78 moves the position (+004/+00C by the whole
 * velocity on every call) and runs the engine (+7D0, +7D8, +7E4) and counters (+820, +A2C, +A34,
 * +A00, +ADC); +1EA64 changes the velocity (+010/+018), the height (+008, copies +0AC/+0D0), the
 * wheels' phase +020, the revolutions +02C, +028, the speed copy +0B4, the steering and slip
 * (+0B8/+0C0/+0C4/+0CC), the heading +678. Of each such change a half-step keeps half. Left as
 * the call computes them: copies and derived words (the position copies +0A8/+0B0, the
 * orientation matrices, the track segment +01C), flags (+B28), contact forces (+0F0/+0F8), and a
 * call's change to the position in +1EA64 (a wall pushing the car out). Each entry: the offset,
 * its circle (0: none), its quantum (+0B8/+0C0 move only in 12s -- offsets into a table of
 * 12-byte entries, a guess -- and are halved in 12s), the change beyond which it is a jump. */
struct hprate { uint16_t off, circ, q, jump, pos; };
/* round 43: the words each call integrates -- changed by the call AND carrying a nudge through it
 * (A4_HPPROBE sets 1-3, rows in MBX.md) -- are halved: a rate a step becomes half of it a
 * half-step. The words a call recomputes from the others (the probe's "overwritten": +1EA64's
 * velocity +010/+018, height +008, wheels +020, rpm +02C, slip +0B8..+0C0, segment +01C; +1DE78's
 * +07C, +680/+688, +7E4, +7F8, +7FC, +A00, +A18..+A20, +A78, +AF8, +B28) are left as computed:
 * halving one makes it a lag filter. +7D0 (the speed) carries -0.45 of a nudge: recomputed from
 * +7D8, left as computed (a guess). A change bigger than `jump` is an event (a gear change's
 * drop, a bump, a reload, a respawn) and stands whole: halved, it would be half an event. `pos`:
 * only increases are a rate. The census's per-call changes (hpc) set each threshold */
static const struct hprate hp_k1[] = {      /* +1DE78 (the player), and the half of +1F1F8 / +1FD0E that it covers */
    { 0x004, 0, 1, 2048, 0 }, { 0x00C, 0, 1, 2048, 0 },                 /* place: += the velocity */
    { 0x7D8, 0, 1, 64, 0 },                                              /* the engine: +-8/16 a step; a shift -256 */
    { 0x820, 0, 1, 1, 0 }, { 0xA2C, 0, 1, 1, 0 }, { 0xA34, 0, 1, 1, 0 }, { 0xADC, 0, 1, 2, 0 },   /* +1 a step */
    { 0x7C4, 0, 1, 1, 0 }, { 0xAEC, 0, 1, 1, 0 },                       /* countdowns, -1 a step */
    { 0xA24, 0, 1, 64, 0 },                                              /* +6, -2, -34..-46 a step */
    { 0xA7C, 0, 1, 1, 0 },                                               /* a kick of -8 at a steering edge, back by 1 a step */
    { 0xABC, 0, 1, 4096, 0 },                                            /* -4..-16 a step, +240 a step while it fills */
    { 0x808, 0, 1, 4096, 0 }, { 0x80C, 0, 1, 4096, 0 },                 /* filters: 7/8, 3/4 of themselves a step */
    { 0xB20, 0, 1, 1, 1 },                                               /* +1 a step to 48; x3/4 at a steering key's edge */
    { 0x678, 2048, 1, 256, 0 } };                                        /* heading: turned here while a steering key is held
                                                                          * (A4_HPTRACE, -26 /2048 a call) */
static const struct hprate hp_k3[] = {      /* +1EA64 / +1FD5C, and the other half of +1F1F8 / +1FD0E */
    { 0x678, 2048, 1, 256, 0 },                                          /* heading: up to ~50 /2048 a step */
    { 0x0C4, 0, 1, 4096, 0 }, { 0x0C8, 0, 1, 4096, 0 }, { 0x0CC, 0, 1, 4096, 0 },   /* filters: 7/8 a step */
    { 0xA6C, 0, 1, 1, 0 },                                               /* 9..5 by -1 a step, reloaded +4 */
    { 0xB18, 0, 1, 1, 0 } };                                             /* a kick of -4, back by 1 a step (+B98: the top speed, a max) */
#define HP_N1 (sizeof hp_k1 / sizeof hp_k1[0])
#define HP_N3 (sizeof hp_k3 / sizeof hp_k3[0])
#define HP_NR (HP_N1 + HP_N3)
#define HP_NC 9u                     /* the camera words once halved (round 42: +0x58..+0x70, +0xE4, +0xE8) */
struct hp {
    uint32_t race;                   /* the race the carries belong to */
    uint32_t car[HP_CARS];           /* the cars seen, for their carries */
    int32_t rc[HP_CARS][32];         /* hp_k1's then hp_k3's remainders (16.16) */
    int32_t pp[HP_CARS][3];          /* the place +1EA64 measured against at its last call (+0A8/+0AC/+0B0) */
    uint8_t ppv[HP_CARS];
    int32_t cw[6], cwp[6], cwpp[6];  /* the camera as the last three whole steps left it */
    uint32_t started, rstep;         /* the race has started (the player's +0E0 seen above 0); its step count */
    int32_t pw[4];                   /* the player car (+004, +008, +00C, +678) as the whole step left it */
    int32_t pwp[4];                  /* the same at the step before (A4_CAMALL) */
    int32_t pwpp[4];                 /* and two steps before */
    uint32_t pwpps;
    uint32_t hold;                   /* A4_SCRIPTHOLD: this frame drawn at the step (a scripted camera) */
    uint32_t pws, pwps;              /* the steps pw and pwp were taken at */
    uint32_t cwv, camx, cmode;       /* steps of it seen; the odd half-step's camera to put back; its mode */
    uint32_t committed, fwhole;      /* A4_FRACPHYS: the step's fraction the renders have moved the cars;
                                      * what the whole step then moves them (16.16) */
    uint8_t ran[HP_CARS];            /* the car's calls ran at the last odd half-step */
    uint8_t halve[HP_CARS];          /* ... so this whole step is halved for it: else it is a whole step's */
#ifdef A4_KINEPHYS
    int32_t kc[HP_CARS][3];          /* carries (16.16): x, z, heading */
    int32_t ks[HP_CARS][2];          /* this step's move at the renders (x, z) */
    int32_t kerr[HP_CARS][2];        /* the step's move less the game's own (x, z), for +1EA64's measurement */
    int32_t hdl[HP_CARS], turn[HP_CARS], wl[HP_CARS], wr[HP_CARS];
    uint32_t hds[HP_CARS];           /* the whole step hdl/wl were taken at */
    int32_t yW[HP_CARS], dW[HP_CARS], wW[HP_CARS];   /* drawn-only words as the whole step left them */
    uint8_t disp[HP_CARS];
    uint32_t wstep;
#ifdef A4_KINEDRAW
    int32_t xW[HP_CARS], zW[HP_CARS], hW[HP_CARS], aW[HP_CARS], bW[HP_CARS];   /* drawn-only, as the step left them */
    int32_t gW[HP_CARS], dWp[HP_CARS];   /* the ground's change last step, and its height a step back */
    int32_t kE[HP_CARS][4], kD[HP_CARS][4];   /* the corrector (x, z, heading, height; 1/256): offset, last drawn */
    uint32_t kT[HP_CARS];            /* when it was last drawn (whole steps << 16 | q16) */
    uint8_t kV[HP_CARS];
    int32_t cE[4], cD[4];            /* the chase camera's (+0x58, +0x5C, +0x60, +0x68) */
    uint32_t cT, cV;
    uint32_t kn, kbig, kcut;         /* corrections made, of them over 16 units / 16 /2048, reset at a cut */
    int32_t tE[16][2], tD[16][2];    /* the traffic's (x, z) */
    uint32_t tT[16], tstep;
    uint8_t tV[16];
#ifdef A4_KD_MINTURN
    int32_t traw[HP_CARS];           /* round 57: the last step's own heading change, before A4_KD_MINTURN's rule */
    int32_t sraw[HP_CARS];           /* ... and the car's steering (+7FC) at that step */
#endif
#ifdef A4_PACE
    uint32_t pc_on, pc_t, pc_p;      /* round 59: PACE_MAGIC once set up; the last render's start, its frame's present
                                      * (ms ticks, 0 = not yet) */
    int32_t pc_last, pc_avg;         /* that frame's delay (ms), the running mean of the delays (ms x 16, < 0 = none) */
#endif
#endif
#endif
    int8_t cc[12];                   /* the camera's */
    uint32_t odd;                    /* the last half-step was odd: the render after it is undone */
    uint32_t camscript;              /* the camera was on a script at the last odd half-step */
    uint32_t replaying;              /* the odd half-step's own calls: the hooks leave them alone */
    uint32_t nodd, nscript;
    uint32_t ntr;                    /* bench (A4_HPTRACE): the calls traced */          /* counts: odd half-steps run, of them with the camera on a script */
};
_Static_assert(HP_NR <= 32u && HP_NC <= 12u, "carry arrays");
_Static_assert(A4_GL_HP >= 0x0045C000u + (16u + 15u * 16u + 8u) * 4u && A4_GL_HP + sizeof(struct hp) <= 0x00460000u, "the half-step physics block");
#define HP ((volatile struct hp *)A4_GL_HP)
#ifdef A4_HPPROBE
#define HP_HALVE 0                   /* bench: the probe's car runs the game's own whole-step dynamics */
#else
/* round 43: a whole step is half a step only for a car whose calls ran at the odd half-step
 * before it. One that did not (before the start, a car just spawned) moves a whole step: halved,
 * it moved half a step in a whole step's time, +1EA64 measured half its speed and the next call
 * took that for a crash (the speed and engine zeroed at the start) */
#define HP_HALVE (!HP->replaying && hp_halve(a0))
#endif
#ifdef A4_FRACPHYS
#define HP_FWHOLE (HP->fwhole)           /* the rest of the step the renders left */
#else
#define HP_FWHOLE 32768u
#endif
/* d x f16/65536, floored, the remainder carried (16.16) so integer units add up over a step's
 * parts (round 43: a half-step is f16 32768; A4_FRACPHYS any fraction) */
static int32_t hp_frac(int32_t d, uint32_t f16, volatile int32_t *c)
{
    int32_t t = d * (int32_t)f16 + *c, a = t >> 16;
    *c = t - a * 65536;
    return a;
}
static uint32_t hp_idx(uint32_t car)
{
    uint32_t i;
    for (i = 0; i < HP_CARS; i++) if (HP->car[i] == car) return i;
    for (i = 0; i < HP_CARS; i++) if (!HP->car[i]) break;
    if (i == HP_CARS) return HP_CARS;
    HP->car[i] = car;
    for (uint32_t f = 0; f < 32u; f++) HP->rc[i][f] = 0;
    HP->ppv[i] = 0; HP->ran[i] = 0; HP->halve[i] = 0;
#ifdef A4_KINEDRAW
    HP->kV[i] = 0; HP->disp[i] = 0;
#endif
    return i;
}
/* round 43: +1EA64 measures the car's velocity (+010/+014/+018, and from it +0B4, +0B8..+0C0,
 * +0C4..+0CC) as its place less +0A8/+0AC/+0B0, then sets those to its place (A4_HPPROBE=2: a
 * nudge of +0A8 moves +010 by -1.00, +0B8 by -12). Every other word the car runs on takes that
 * as a whole step's movement, so a half-step call is measured against the place two half-step
 * calls back: exactly a whole step, the two halves' rounding cancelling; after a whole step's call
 * (one not halved: the start, a car just spawned) its own half doubled. Not across a jump */
static int32_t iabs32(int32_t x);
#ifdef A4_FRACPHYS
/* A4_FRACPHYS: at a render's part-step the velocity stays as the last whole step measured it
 * (+0A8.. = place less it); at the whole step it is measured over the whole step (+0A8.. = the
 * place the last whole step's call left, hp_meas_post). Stock measures once a step too */
static void hp_meas(uint32_t car, uint32_t half) __attribute__((unused));
static void hp_meas(uint32_t car, uint32_t half)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    if (HP->replaying) {
        int32_t vx = c[0x10u / 4u], vy = c[0x14u / 4u], vz = c[0x18u / 4u];
        if (iabs32(vx) < 2048 && iabs32(vy) < 2048 && iabs32(vz) < 2048) {
            c[0xA8u / 4u] = c[1] - vx; c[0xACu / 4u] = c[2] - vy; c[0xB0u / 4u] = c[3] - vz;
        }
    } else if (half && HP->ppv[i]) {
        if (iabs32(c[1] - HP->pp[i][0]) < 4096 && iabs32(c[3] - HP->pp[i][2]) < 4096 && iabs32(c[2] - HP->pp[i][1]) < 4096) {
            c[0xA8u / 4u] = HP->pp[i][0]; c[0xACu / 4u] = HP->pp[i][1]; c[0xB0u / 4u] = HP->pp[i][2];
        }
    }
}
static void hp_meas_post(uint32_t car) __attribute__((unused));
static void hp_meas_post(uint32_t car)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    HP->pp[i][0] = c[0xA8u / 4u]; HP->pp[i][1] = c[0xACu / 4u]; HP->pp[i][2] = c[0xB0u / 4u]; HP->ppv[i] = 1;
}
#else
static void hp_meas_post(uint32_t car) { (void)car; }
static void hp_meas(uint32_t car, uint32_t half) __attribute__((unused));
static void hp_meas(uint32_t car, uint32_t half)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    int32_t p0 = c[0xA8u / 4u], p1 = c[0xACu / 4u], p2 = c[0xB0u / 4u];
    if (half && HP->ppv[i] == 2u) {              /* two half-step calls back: a whole step */
        if (iabs32(c[1] - HP->pp[i][0]) < 4096 && iabs32(c[3] - HP->pp[i][2]) < 4096 && iabs32(c[2] - HP->pp[i][1]) < 4096) {
            c[0xA8u / 4u] = HP->pp[i][0]; c[0xACu / 4u] = HP->pp[i][1]; c[0xB0u / 4u] = HP->pp[i][2];
        }
    } else if (half && HP->ppv[i] == 1u) {       /* the call before was a whole step's: this half doubled */
        if (iabs32(c[1] - p0) < 2048 && iabs32(c[3] - p2) < 2048 && iabs32(c[2] - p1) < 2048) {
            c[0xA8u / 4u] = 2 * p0 - c[1]; c[0xACu / 4u] = 2 * p1 - c[2]; c[0xB0u / 4u] = 2 * p2 - c[3];
        }
    }
    HP->pp[i][0] = p0; HP->pp[i][1] = p1; HP->pp[i][2] = p2; HP->ppv[i] = half ? 2u : 1u;
}
#endif
/* the camera mode (race+0x94; MBX round 41): 2 the chase camera behind the car while racing,
 * 0x17 the start's fly-in, 0x18 the crash camera, 0x2A the helicopter's. Only the chase camera
 * runs at an odd half-step: the others keep timers of their own, which an extra call advances
 * (the fly-in ran 1.5x fast and the race started 15 steps early). A guess that 2 is the only
 * camera that follows the car: the game's other views, if it has any, are not yet seen */
#define HP_CAMMODE(race) (*(volatile uint32_t *)((race) + 0x94u) & 0xFFu)
static uint32_t __attribute__((unused)) hp_halve(uint32_t car)
{
    uint32_t i = hp_idx(car);
    return i < HP_CARS && HP->halve[i];
}
static const struct hprate *hp_ent(uint32_t f) { return f < HP_N1 ? &hp_k1[f] : &hp_k3[f - HP_N1]; }
#ifdef A4_KINEPHYS
/* round 44 (r44 on the phone: jumps short, turbos short, the other cars lagging and weaving --
 * the game's car calls run at every render ran everything the census never saw at the frame
 * rate): no game code at a render. The game's step computes everything as in a normal build;
 * a render moves each car along the velocity that step measured (+010/+018) and turns it at
 * that step's rate, by the time since the last render, and keeps it (nothing taken back); the
 * height and the wheels are moved for the drawing only. The step's own move (+1DE78 / +1F1F8,
 * position and heading, and +1EA64's heading) is then scaled to the rest of the step, and
 * +1EA64 measures the move the game itself made, so its speed model never sees part of a step */
static int32_t hp_wrap(int32_t d, int32_t circ) { d &= circ - 1; return d >= circ / 2 ? d - circ : d; }
static int32_t iabs32(int32_t x);
static void __attribute__((unused)) hp_kmove(uint32_t car, uint32_t f16, uint32_t first, uint32_t qt)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    if (first) {
        int32_t hd = c[0x678u / 4u], w = c[0x020u / 4u], t = 0, u = 0;
        if (HP->hds[i] + 1u == HP->wstep) {
            t = hp_wrap(hd - HP->hdl[i], 2048); if (t >= 256 || t <= -256) t = 0;
            u = hp_wrap(w - HP->wl[i], 4096); if (u >= 1024 || u <= -1024) u = 0;
        }
        HP->turn[i] = t; HP->wr[i] = u; HP->hdl[i] = hd; HP->wl[i] = w; HP->hds[i] = HP->wstep;
        HP->yW[i] = c[2]; HP->dW[i] = c[0xD0u / 4u]; HP->wW[i] = w; HP->disp[i] = 1;
    }
    int32_t vx = c[0x10u / 4u], vz = c[0x18u / 4u], vy = c[0x14u / 4u], moved = 0;
    if (iabs32(vx) < 2048 && iabs32(vz) < 2048) {
        int32_t dx = hp_frac(vx, f16, &HP->kc[i][0]), dz = hp_frac(vz, f16, &HP->kc[i][1]);
        c[1] += dx; c[3] += dz; HP->ks[i][0] += dx; HP->ks[i][1] += dz;
        moved = vx || vz;
    }
    if (HP->turn[i]) { c[0x678u / 4u] = (c[0x678u / 4u] + hp_frac(HP->turn[i], f16, &HP->kc[i][2])) & 2047; moved = 1; }
    if (moved) HP->ran[i] = 1;
    if (HP->disp[i]) {               /* drawn only: put back before the whole step */
        int32_t dy = iabs32(vy) < 1024 ? (int32_t)(((int64_t)vy * (int32_t)qt) >> 16) : 0;
        c[2] = HP->yW[i] + dy; c[0xD0u / 4u] = HP->dW[i] + dy;
        c[0x020u / 4u] = (HP->wW[i] + (int32_t)(((int64_t)HP->wr[i] * (int32_t)qt) >> 16)) & 4095;
    }
}
#ifdef A4_KINEDRAW
/* round 46 (r45 on the calibrated bench: its committed moves parted its path from the game's at the
 * first step -- 200 units sideways by the first curve, which it then took ten steps late, wrecking in
 * all three real-time races): the frames are DRAWN only. Each car is drawn from the state its step
 * left -- along that step's velocity (+010/+018: exactly its move, the heading being the velocity's
 * direction, median 1 /2048), turned by A4_KD_TURN of that step's turn (the game turns in pulses of
 * ~20 /2048 a step, 2-4 steps long: 3/4 halves the misses at a pulse's ends, jt_n), the height on
 * its vertical velocity but never under the ground drawn on by its own last change -- and every
 * drawn word is put back before the next step, which runs as in a normal build.
 * The snap fix: where a new step's state disagrees with what the frames drew (a turn pulse's end, a
 * contact, a key let go), the first frame after it continues from where the last frame drew the
 * car, at the new velocity, and the difference fades out over A4_KD_TAU (a step): no frame jumps,
 * and the picture is the game's own again within a step. Not across a cut (a respawn, a reset) */
#ifndef A4_KD_TURN
#ifdef A4_ENGDRAW
#define A4_KD_TURN 65536u            /* engine map 1: the heading turns in whole pulses (0, +-20 a step, run y1:
                                      * the next step repeats the last turn in 87% of steps) -- not 3/4 */
#else
#define A4_KD_TURN 49152u            /* 16.16 */
#endif
#endif
#ifndef A4_KD_TAUSH
#define A4_KD_TAUSH 16u              /* the fade: 1 << A4_KD_TAUSH of 1/65536 step (16: one step) */
#endif
#define KD_CIRC (2048 << 8)
static int32_t kd_fade(int32_t e, uint32_t dt)
{
    if (dt >= (1u << A4_KD_TAUSH)) return 0;
    return (int32_t)(((int64_t)e * (int64_t)((1u << A4_KD_TAUSH) - dt)) >> A4_KD_TAUSH);
}
static int32_t kd_wrap(int32_t d) { d &= KD_CIRC - 1; return d >= KD_CIRC / 2 ? d - KD_CIRC : d; }
/* round 47: (ox, oz) turned by dh (/2048, the heading's convention: h = -atan2(z, x) - 512, so a
 * turn of dh is -dh in x-z), |dh| < 512; sin and cos by their series in Q30, no divide */
static void kd_rot(int32_t ox, int32_t oz, int32_t dh, int32_t *rx, int32_t *rz)
{
    int64_t t = -(int64_t)dh * 3294199;                          /* radians, Q30 (2 pi / 2048 = 0.0030679616) */
    int64_t t2 = (t * t) >> 30, t3 = (t2 * t) >> 30, t4 = (t2 * t2) >> 30, t5 = (t4 * t) >> 30, t6 = (t4 * t2) >> 30;
    int64_t sn = t - ((t3 * 178956971) >> 30) + ((t5 * 8947849) >> 30);                       /* t - t^3/6 + t^5/120 */
    int64_t cs = ((int64_t)1 << 30) - (t2 >> 1) + ((t4 * 44739243) >> 30) - ((t6 * 1491308) >> 30);   /* 1 - t^2/2 + t^4/24 - t^6/720 */
    *rx = (int32_t)(((int64_t)ox * cs - (int64_t)oz * sn) >> 30);
    *rz = (int32_t)(((int64_t)ox * sn + (int64_t)oz * cs) >> 30);
}
/* one frame of the corrector for n words: m the model now, v its velocity a step (both 1/256), w the
 * words on the circle; first: the first frame since a new step; returns 0 at a cut */
static uint32_t kd_correct(volatile int32_t *E, volatile int32_t *D, volatile uint32_t *T, volatile uint8_t *V,
                           int32_t *m, const int32_t *v, uint32_t n, uint32_t circ, uint32_t first, uint32_t tnow,
                           const int32_t *cut)
{
    uint32_t dt = tnow - *T, ok = 1;
#ifdef A4_KD_NOCORR
    first = 0; *V = 0;               /* bench: the corrector off, each frame the model alone */
#endif
    if (!*V || dt > (2u << 16)) {
        for (uint32_t w = 0; w < n; w++) E[w] = 0;
    } else if (first) {
        for (uint32_t w = 0; w < n; w++) {
#ifdef A4_ENGDRAW
            /* engine map 1: the last frame's point continued -- its model part at the new velocity,
             * its offset still fading. Continuing the drawn point whole (as r46-r47) carried the
             * offset across every step whose first frame was its only one, and froze what the
             * velocity missed (a falling car whose +014 is 0) */
            int32_t p = D[w] - E[w] + (int32_t)(((int64_t)v[w] * (int64_t)dt) >> 16) + kd_fade(E[w], dt);
#else
            int32_t p = D[w] + (int32_t)(((int64_t)v[w] * (int64_t)dt) >> 16);
#endif
            int32_t e = p - m[w];
            if ((circ >> w) & 1u) e = kd_wrap(e);
            E[w] = e;
            if (iabs32(e) > cut[w]) ok = 0;
        }
        if (!ok) for (uint32_t w = 0; w < n; w++) E[w] = 0;
        else { HP->kn++; if (iabs32(E[0]) > (16 << 8) || (n > 1u && iabs32(E[1]) > (16 << 8)) || (n > 2u && iabs32(E[2]) > (16 << 8))) HP->kbig++; }
    } else {
        for (uint32_t w = 0; w < n; w++) E[w] = kd_fade(E[w], dt);
    }
    if (!ok) HP->kcut++;
    for (uint32_t w = 0; w < n; w++) { m[w] += E[w]; D[w] = m[w]; }
    *T = tnow; *V = 1;
    return ok;
}
#ifdef A4_PACE
/* Round 59 (phone round 58: "the faster I go, the more noticeable the screen tearing"): a frame is drawn for the
 * moment its render starts and shown when its present goes out, 33-80 ms later (mean 67, sd 13; the frame record,
 * 208 chase frames), so the picture is off its display moment by the speed times that delay less its mean -- 47
 * game units at the median at ~4 units/ms, and unevenly, frame to frame. A frame's delay is mostly its
 * neighbour's (the difference's median ~2 ms): each frame is drawn that much further on (or back) from its render
 * start -- the last frame's delay less the running mean, within +-A4_PACE_MAX ms -- so frames are shown a steady
 * time after the moment they show (replayed on round 58's record: 47 -> 8 units at the median, 77 -> 48 at 90%).
 * In the logic clock's units (K+0x2C: 10,667 a 42.67 ms half-step, 250 a ms). Not in slow motion (A4_SLOWMOQ's
 * fraction is its own). */
#if !defined(A4_HALFSPEC) || !defined(A4_KINEDRAW)
#error "A4_PACE moves the half-step speculation's fraction (A4_HALFSPEC) of the drawn frames (A4_KINEDRAW)"
#endif
#define PACE_MAGIC 0x45434150u           /* 'PACE' */
#ifndef A4_PACE_MAX
#define A4_PACE_MAX 40
#endif
static uint32_t pace_ph(uint32_t ph)
{
    const uint32_t now = a4_ntick();
    if (HP->pc_on != PACE_MAGIC) { HP->pc_on = PACE_MAGIC; HP->pc_t = 0; HP->pc_p = 0; HP->pc_last = 0; HP->pc_avg = -1; }
    int32_t have = 0;
    if (HP->pc_t && HP->pc_p) {
        const int32_t L = (int32_t)(HP->pc_p - HP->pc_t);
        if (L >= 0 && L < 500) {             /* not across a load */
            HP->pc_last = L; have = 1;
            HP->pc_avg = HP->pc_avg < 0 ? L << 4 : HP->pc_avg + (((L << 4) - HP->pc_avg) >> 3);
        }
    }
    HP->pc_t = now; HP->pc_p = 0;
    if (!have || HP->pc_avg < 0) return ph;  /* no frame of the last render went out: drawn at its start */
    int32_t off = HP->pc_last - (HP->pc_avg >> 4);
    if (off > A4_PACE_MAX) off = A4_PACE_MAX; else if (off < -A4_PACE_MAX) off = -A4_PACE_MAX;
    const int32_t p = (int32_t)ph + off * 250;
    return p < 0 ? 0u : (uint32_t)p;
}
#endif
static void hp_kdraw(uint32_t car, uint32_t qt, uint32_t first, uint32_t tnow)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    if (first) {                     /* the state the step left: drawn from, and put back before the next step */
        int32_t hd = c[0x678u / 4u], w = c[0x020u / 4u], d = c[0xD0u / 4u], t = 0, u = 0, g = 0;
#ifdef A4_GAPRATE
        /* round 49 (r48 on the phone, the LA climb: two steps between frames, the road up 225, the
         * rates zeroed for not being a step apart, the car held 160 under it): over a gap of n
         * steps a rate is the change over n */
        uint32_t gap = HP->wstep - HP->hds[i];
        if (gap >= 1u && gap <= 3u) {
            int32_t gt = hp_wrap(hd - HP->hdl[i], 2048), gu = hp_wrap(w - HP->wl[i], 4096), gg = d - HP->dWp[i];
            if (gap == 2u) { gt /= 2; gu /= 2; gg /= 2; }
            else if (gap == 3u) { gt = (int32_t)(((int64_t)gt * 21845) >> 16); gu = (int32_t)(((int64_t)gu * 21845) >> 16); gg = (int32_t)(((int64_t)gg * 21845) >> 16); }
            t = gt; if (t >= 256 || t <= -256) t = 0;
            u = gu; if (u >= 1024 || u <= -1024) u = 0;
            g = gg; if (g >= 512 || g <= -512) g = 0;
#else
        if (HP->hds[i] + 1u == HP->wstep) {
            t = hp_wrap(hd - HP->hdl[i], 2048); if (t >= 256 || t <= -256) t = 0;
            u = hp_wrap(w - HP->wl[i], 4096); if (u >= 1024 || u <= -1024) u = 0;
            g = d - HP->dWp[i]; if (g >= 512 || g <= -512) g = 0;
#endif
#ifdef A4_ENGDRAW
            /* a respawn moves the car thousands of units in one step (run y2b, slot 5, step 978:
             * 4,600 in x-z and +452 in y, the road's "slope" then 471 a step): nothing of it is a rate */
#ifdef A4_GAPRATE
            if (iabs32(c[1] - HP->xW[i]) > 2048 * (int32_t)gap || iabs32(c[3] - HP->zW[i]) > 2048 * (int32_t)gap) t = u = g = 0;
            /* round 49 (gap_y5: the player put back on the road after its crash, 708 units in a step with
             * its velocity 0 -- under the 1,024 cut, the corrector drew it at the old place a frame, the
             * camera with it): +010/+018 is the step's own move (exact in 99% of steps), so a step that
             * moved otherwise by over 256 units is a placement, and the frame does not bridge it */
            if (iabs32(c[1] - (HP->xW[i] + c[0x10u / 4u] * (int32_t)gap)) > 256 || iabs32(c[3] - (HP->zW[i] + c[0x18u / 4u] * (int32_t)gap)) > 256) {
                t = u = g = 0; HP->kV[i] = 0;
            }
#else
            if (iabs32(c[1] - HP->xW[i]) > 2048 || iabs32(c[3] - HP->zW[i]) > 2048) t = u = g = 0;
#endif
#endif
        }
#ifdef A4_KD_MINTURN
        /* round 57 (the owner's snap-back, phone round 57: the drawn heading 663, 704, 668, 580 in a hard turn):
         * the frames turned the car by the last step's whole heading change, and a change that does not repeat
         * carried the frames past where the next step put the car; the corrector then brought them back against
         * the motion. The game turns the car by its steering +7FC (-4096..4096, ~28 a step at full lock at
         * speed), which says more about the next turn than the last turn does (bench recordings s_ys57, s_ys57b,
         * s_ysr57, s_yse57; tools predrules2.py, turnfit.py). The frames do not turn the car after a step
         *  - where the steering eased (|+7FC| fell): the last turn before it lets go (-24, -18, then 0);
         *  - that turned against both the step before and the steering: a kick (a contact; the game 268, 304,
         *    290 with the steering still left, drawn 254, 279, 327, 323, 285);
         *  - that turned against a steering grown past 1,024 the other way: the turn reverses next (18 of 18).
         * The player's overshoots of 15 and more 17, 14, 18, 15 -> 2, 2, 2, 2 (of ~1,000 steps a run), its mean
         * error 1.61-1.90 -> 1.40-1.79, 99% 27-28 -> 24-26; the other cars' overshoots 43, 87, 5, 14 -> 23, 25,
         * 2, 3. (Tried first: the smaller of the two steps' changes -- more lag, 99% 33 against 21; then a
         * reversal stopped and a start capped at 20 -- zig-zags 4 -> 0 but the player lagging more.) The chase
         * camera's prediction reads the same turn. */
        {   const int32_t tp = HP->traw[i], s = c[0x7FCu / 4u], sp = HP->sraw[i];
            HP->traw[i] = t; HP->sraw[i] = s;
            if (iabs32(s) < iabs32(sp)) t = 0;
            else if (((t > 0 && tp < 0) || (t < 0 && tp > 0)) && ((t > 0 && s <= 0) || (t < 0 && s >= 0))) t = 0;
            else if (((t > 0 && s < 0) || (t < 0 && s > 0)) && iabs32(s) >= 1024 && iabs32(s) > iabs32(sp)
                     && ((s > 0) == (sp > 0)) && sp != 0) t = 0;
        }
#endif
        HP->turn[i] = t; HP->wr[i] = u; HP->hdl[i] = hd; HP->wl[i] = w; HP->hds[i] = HP->wstep;
        HP->gW[i] = g; HP->dWp[i] = d;
        HP->xW[i] = c[1]; HP->yW[i] = c[2]; HP->zW[i] = c[3]; HP->hW[i] = hd; HP->dW[i] = d; HP->wW[i] = w;
        HP->aW[i] = c[0xA8u / 4u]; HP->bW[i] = c[0xB0u / 4u];
        HP->disp[i] = 1;
    }
    if (!HP->disp[i]) return;
#ifdef A4_SCRIPTHOLD
    if (HP->hold) { qt = 0; HP->kV[i] = 0; }   /* drawn at the step, the corrector started again */
#endif
    int32_t vx = c[0x10u / 4u], vy = c[0x14u / 4u], vz = c[0x18u / 4u];
    if (iabs32(vx) >= 2048 || iabs32(vz) >= 2048) vx = vz = 0;
#ifdef A4_ENGDRAW
    /* engine map 1 (ENGINE.md): +014 is measured before the vertical logic moves y, so the height
     * moves by the engine's own rule -- in the air y += +A58 next step (+1EE28), on the road it
     * follows +0D0 (its last change, the road's slope under the car) */
    vy = HP->yW[i] > HP->dW[i] ? c[0xA58u / 4u] : HP->gW[i];
#endif
    if (iabs32(vy) >= 1024) vy = 0;
    int32_t tv = (int32_t)(((int64_t)HP->turn[i] * (int32_t)A4_KD_TURN) >> 16);
    int32_t v[4] = { vx << 8, vz << 8, tv << 8, vy << 8 };
    int32_t m[4];
    m[0] = (HP->xW[i] << 8) + (int32_t)(((int64_t)v[0] * (int32_t)qt) >> 16);
    m[1] = (HP->zW[i] << 8) + (int32_t)(((int64_t)v[1] * (int32_t)qt) >> 16);
    m[2] = (HP->hW[i] << 8) + (int32_t)(((int64_t)v[2] * (int32_t)qt) >> 16);
    m[3] = (HP->yW[i] << 8) + (int32_t)(((int64_t)v[3] * (int32_t)qt) >> 16);
    static const int32_t cut[4] = { 1024 << 8, 1024 << 8, 128 << 8, 512 << 8 };
    kd_correct(HP->kE[i], HP->kD[i], &HP->kT[i], &HP->kV[i], m, v, 4u, 4u, first, tnow, cut);
    /* the ground under the drawn car: on it, the car; in the air, drawn on by its own last change */
    int32_t air = HP->yW[i] > HP->dW[i];
#ifdef A4_ENGDRAW
    /* the road drawn on by its own last change; a car in the air lands on it (+1EF0A), a car on the
     * road keeps the step's height above it (the floor is +0D0 - 64, +1EF26) */
    int32_t gnd = (HP->dW[i] << 8) + (int32_t)(((int64_t)(HP->gW[i] << 8) * (int32_t)qt) >> 16);
    if (!air) gnd += (HP->yW[i] - HP->dW[i]) << 8;
    if (air && m[3] < gnd) { m[3] = gnd; HP->kD[i][3] = gnd; }
#else
    int32_t gnd = (HP->dW[i] << 8) + (air ? (int32_t)(((int64_t)(HP->gW[i] << 8) * (int32_t)qt) >> 16) : (m[3] - (HP->yW[i] << 8)));
    if (m[3] < gnd) { m[3] = gnd; HP->kD[i][3] = gnd; }
#endif
    int32_t x = (m[0] + 128) >> 8, z = (m[1] + 128) >> 8;
    c[1] = x; c[3] = z;
    c[0xA8u / 4u] = HP->aW[i] + (x - HP->xW[i]); c[0xB0u / 4u] = HP->bW[i] + (z - HP->zW[i]);
    c[0x678u / 4u] = ((m[2] + 128) >> 8) & 2047;
    c[2] = (m[3] + 128) >> 8; c[0xD0u / 4u] = (gnd + 128) >> 8;
#ifdef A4_ENGDRAW
    {   /* +020 is the car's fraction along its segment (+24524 writes it, clamped; ENGINE.md), read by
         * the render with the segment +01C: past the segment's end it stays at the end -- wrapped,
         * it put the car back at the start of the segment it is leaving */
        int32_t fw = HP->wW[i] + (int32_t)(((int64_t)HP->wr[i] * (int32_t)qt) >> 16);
        c[0x020u / 4u] = fw < 0 ? 0 : fw > 4095 ? 4095 : fw;
    }
#else
    c[0x020u / 4u] = (HP->wW[i] + (int32_t)(((int64_t)HP->wr[i] * (int32_t)qt) >> 16)) & 4095;
#endif
}
#endif
/* the whole step, a car that moved at the renders: before its call */
static void __attribute__((unused)) hp_kpre(uint32_t car, int32_t *k0, uint32_t kind)
{
    uint32_t i = hp_idx(car);
    volatile int32_t *c = (volatile int32_t *)car;
    k0[0] = c[1]; k0[1] = c[3]; k0[2] = c[0x678u / 4u];
    if (kind == 3u && i < HP_CARS) {   /* +1EA64 measures place less +0A8/+0B0: the game's own move */
        c[0xA8u / 4u] += HP->kerr[i][0]; c[0xB0u / 4u] += HP->kerr[i][1];
        HP->kerr[i][0] = HP->kerr[i][1] = 0;
    }
}
static void __attribute__((unused)) hp_kpost(uint32_t car, const int32_t *k0, uint32_t kind, uint32_t f16)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    if (kind == 1u || kind == 2u) {  /* the move: the rest of the step's share of it */
        int32_t dx = c[1] - k0[0], dz = c[3] - k0[1];
        if (iabs32(dx) < 2048 && iabs32(dz) < 2048) {
            int32_t sx = hp_frac(dx, f16, &HP->kc[i][0]), sz = hp_frac(dz, f16, &HP->kc[i][1]);
            c[1] = k0[0] + sx; c[3] = k0[1] + sz;
            HP->kerr[i][0] = HP->ks[i][0] + sx - dx; HP->kerr[i][1] = HP->ks[i][1] + sz - dz;
        }
        HP->ks[i][0] = HP->ks[i][1] = 0;
    }
    if (kind <= 3u) {                /* the turn */
        int32_t dh = hp_wrap(c[0x678u / 4u] - k0[2], 2048);
        if (dh < 256 && dh > -256) c[0x678u / 4u] = (k0[2] + hp_frac(dh, f16, &HP->kc[i][2])) & 2047;
    }
}
#endif
static void hp_phys_pre(uint32_t car, int32_t *sv) __attribute__((unused));
static void hp_phys_pre(uint32_t car, int32_t *sv)
{
    const volatile int32_t *c = (const volatile int32_t *)car;
    for (uint32_t f = 0; f < HP_NR; f++) sv[f] = c[hp_ent(f)->off / 4u];
}
/* which: 1 the +1DE78 words, 2 the +1EA64 words, 3 both (+1F1F8 / +1FD0E: not measured, a guess) */
static void hp_phys_post(uint32_t car, const int32_t *sv, uint32_t which, uint32_t f16) __attribute__((unused));
static void hp_phys_post(uint32_t car, const int32_t *sv, uint32_t which, uint32_t f16)
{
    uint32_t i = hp_idx(car);
    if (i >= HP_CARS) return;
    volatile int32_t *c = (volatile int32_t *)car;
    for (uint32_t f = 0; f < HP_NR; f++) {
        if (!(which & (f < HP_N1 ? 1u : 2u))) continue;
        const struct hprate *e = hp_ent(f);
        uint32_t w = e->off / 4u, circ = e->circ;
        int32_t q = (int32_t)e->q, d = c[w] - sv[f];
        if (circ) { d &= (int32_t)circ - 1; if (d >= (int32_t)circ / 2) d -= (int32_t)circ; }
        if (d > (int32_t)e->jump || d < -(int32_t)e->jump) continue;        /* an event (a reset, a respawn): as computed */
        if (e->pos && d <= 0) continue;
        int32_t u = d;               /* d in units of q (1 or 12; no divide in the blob: t/12 = t*43691 >> 19, exact below 2^17) */
        if (q == 12) {
            int32_t t = d < 0 ? -d : d, k = (int32_t)(((uint32_t)t * 43691u) >> 19);
            if (k * 12 != t) continue;                     /* not in its quantum: as computed */
            u = d < 0 ? -k : k;
        }
        int32_t v = sv[f] + q * hp_frac(u, f16, &HP->rc[i][f]);
        c[w] = circ ? (v & ((int32_t)circ - 1)) : v;
    }
}
#endif
#if defined(A4_HALFPHYS) && (defined(A4_HPCENSUS) || defined(A4_HPPROBE) || defined(A4_HPTRACE) || defined(A4_CAMCENSUS))
/* bench (round 42): the census (A4_HPCENSUS), the nudge probe (A4_HPPROBE) and the trace
 * (A4_HPTRACE) emit here: EKA2L1_PCMEM ats at its address, r0 0x10 (a header), r1 0xC7C (the
 * car before), r2 0xC7C (after) */
__attribute__((noinline)) void a4_hp_census(const void *hdr, const void *before, const void *after)
{
    __asm__ volatile("" : : "r"(hdr), "r"(before), "r"(after) : "memory");
}
#endif
#if defined(A4_HALFPHYS) && defined(A4_HPTRACE)
/* bench (round 43): the player car's calls around the start (its +0E0 up to 4), whole steps and
 * odd half-steps both, the car before and after each: [0] 'HPTR', [1] kind | replaying << 8 |
 * the half-step << 16, [2] the call's r1 (the key bits), [3] the car */
#define HP_TRB (A4_GL_HP + 0x1000u)
static uint32_t hp_tr_on(uint32_t car)
{
    uint32_t race = HP->race;
    if (!race || HP->ntr >= 400u) return 0;
    uint32_t pl = *(volatile uint32_t *)(race + 0x390), pidx = pl ? *(volatile uint32_t *)(pl + 0xC) : 99u;
#ifdef A4_HPTR_SLOT                  /* another race slot's car instead of the player's */
    pidx = (A4_HPTR_SLOT);
#endif
    if (pidx >= 16u || *(volatile uint32_t *)(race + 0x394 + 4u * pidx) != car) return 0;
    int32_t e0 = *(volatile int32_t *)(car + 0xE0u), r8 = *(volatile int32_t *)(car + 0x7D8u);
#ifdef A4_HPTR_LO                    /* a window of the player's steps since the start instead */
    (void)r8;
    return e0 >= (A4_HPTR_LO) && e0 <= (A4_HPTR_HI);
#elif defined(A4_HPTR_H0)            /* or of half-steps */
    uint32_t hs = ((volatile uint32_t *)A4_GL_HSTEP)[0];
    (void)e0; (void)r8;
    return hs >= (A4_HPTR_H0) && hs <= (A4_HPTR_H1);
#else
    return e0 <= 4 && (e0 > 0 || r8 != 631);
#endif
}
static void hp_tr_pre(uint32_t car)
{
    for (uint32_t i = 0; i < 0xC7Cu / 4u; i++) ((volatile uint32_t *)HP_TRB)[i] = ((volatile uint32_t *)car)[i];
}
static void hp_tr_post(uint32_t kind, uint32_t car, uint32_t a1)
{
    volatile uint32_t *hd = (volatile uint32_t *)(HP_TRB + 0xC80u);
    hd[0] = 0x52545048u; hd[1] = kind | HP->replaying << 8 | (((volatile uint32_t *)A4_GL_HSTEP)[0] & 0xFFFFu) << 16;
    hd[2] = a1; hd[3] = car;
    a4_hp_census((const void *)hd, (const void *)HP_TRB, (const void *)car);
    HP->ntr++;
}
#define HP_TR_PRE(car) uint32_t tr_ = hp_tr_on(car); if (tr_) hp_tr_pre(car)
#define HP_TR_POST(k, car, a1) if (tr_) hp_tr_post(k, car, a1)
#else
#define HP_TR_PRE(car)
#define HP_TR_POST(k, car, a1)
#endif
#ifdef A4_HALFPHYS
/* the car calls at a whole step: each halved for a car whose calls ran at the odd half-step before
 * (HP_HALVE); `which` the words (1 +1DE78's, 2 +1EA64's, 3 both: +1F1F8 / +1FD0E not measured, a
 * guess). +1EA64's measuring history is kept at every call */
#ifdef A4_KINEDRAW
#define HP_HOOK(kind, which, call)   /* round 46: the step as in a normal build */
#elif defined(A4_KINEPHYS)
#define HP_HOOK(kind, which, call) \
    if (!HP->replaying) { \
        uint32_t hv = HP_HALVE; \
        int32_t k0[3]; \
        if (hv) hp_kpre(a0, k0, kind); \
        int r = call; \
        if (hv) hp_kpost(a0, k0, kind, HP_FWHOLE); \
        return r; \
    }
#else
#define HP_HOOK(kind, which, call) \
    if (!HP->replaying) { \
        HP_TR_PRE(a0); \
        uint32_t hv = HP_HALVE; \
        int32_t sv[HP_NR]; \
        if ((kind) == 3u) hp_meas(a0, hv); \
        if (hv) hp_phys_pre(a0, sv); \
        int r = call; \
        if (hv) hp_phys_post(a0, sv, which, HP_FWHOLE); \
        if ((kind) == 3u) hp_meas_post(a0); \
        HP_TR_POST((kind) | hv << 4, a0, a1); \
        return r; \
    }
#endif
#else
#define HP_HOOK(kind, which, call)
#endif
int a4_h_1de78(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t s0)
{
    hcall_rec(1, a0, a1, a2, a3, s0);
    HP_HOOK(1u, 1u, ((fn5)GAMEFN(a4_hc_1de78))(a0, a1, a2, a3, s0))
    return ((fn5)GAMEFN(a4_hc_1de78))(a0, a1, a2, a3, s0);
}
int a4_h_1f1f8(uint32_t a0, uint32_t a1, uint32_t a2)
{
    hcall_rec(2, a0, a1, a2, 0, 0);
    HP_HOOK(2u, 3u, ((fn3)GAMEFN(a4_hc_1f1f8))(a0, a1, a2))
    return ((fn3)GAMEFN(a4_hc_1f1f8))(a0, a1, a2);
}
int a4_h_1ea64(uint32_t a0, uint32_t a1, uint32_t a2)
{
    hcall_rec(3, a0, a1, a2, 0, 0);
    HP_HOOK(3u, 2u, ((fn3)GAMEFN(a4_hc_1ea64))(a0, a1, a2))
    return ((fn3)GAMEFN(a4_hc_1ea64))(a0, a1, a2);
}
int a4_h_1fd5c(uint32_t a0, uint32_t a1)
{
    hcall_rec(4, a0, a1, 0, 0, 0);
    HP_HOOK(4u, 2u, ((fn2)GAMEFN(a4_hc_1fd5c))(a0, a1))
    return ((fn2)GAMEFN(a4_hc_1fd5c))(a0, a1);
}
int a4_h_1fd0e(uint32_t a0)
{
    uint32_t a1 = 0;
    hcall_rec(5, a0, 0, 0, 0, 0);
    HP_HOOK(5u, 3u, ((fn1)GAMEFN(a4_hc_1fd0e))(a0))
    (void)a1;
    return ((fn1)GAMEFN(a4_hc_1fd0e))(a0);
}
static void hcall_replay(void) __attribute__((unused));
static void hcall_replay(void)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
    h[3] = 1;
    for (uint32_t i = 0; i < h[2]; i++) {
        volatile uint32_t *c = (volatile uint32_t *)A4_GL_HCALL + 6u * i;
        switch (c[0]) {
        case 1: ((fn5)GAMEFN(a4_hc_1de78))(c[1], c[2], c[3], c[4], c[5]); break;
        case 2: ((fn3)GAMEFN(a4_hc_1f1f8))(c[1], c[2], c[3]); break;
        case 3: ((fn3)GAMEFN(a4_hc_1ea64))(c[1], c[2], c[3]); break;
        case 4: ((fn2)GAMEFN(a4_hc_1fd5c))(c[1], c[2]); break;
        case 5: ((fn1)GAMEFN(a4_hc_1fd0e))(c[1]); break;

        }
    }
    h[3] = 0;
}
#endif
#ifdef A4_HALFSPEC
/* Milestone 2b, the speculative half-step: on an odd half-step every car the whole step
 * touched (the recorded calls' r0) and the key object are saved, the keys taken (+25E8),
 * the step's car calls replayed -- a whole step ahead, with the keys of now -- and each car
 * set half way between the saved state and that one in its position and orientation words;
 * that is what the render after it draws. At the next even half-step everything saved is put
 * back and the game's own step runs as if nothing had happened: whole steps stay exactly the
 * original game's, a key shows half a step sooner, and the screen gets a frame between. */
#define A4_GL_SPEC 0x00447000u       /* [0] cars, [1] pending, [2] K, [3] the race, [4..19] the cars, [24] in the
                                      * speculative camera update (A4_SPECCAMSAFE), [30] stale drops,
                                      * [32..47] K's words, [64..] the race object (0x9EC bytes) */
#define SPEC_RACESZ 0x9ECu           /* the race object (+778A allocates it, constructor +16BDC) */
_Static_assert(A4_GL_SPEC + 0x100u + SPEC_RACESZ <= 0x00448000u, "the race snapshot runs into the cars'");
#define A4_GL_SNAP 0x00448000u       /* the cars, 0xC7C bytes each (every 0xC7C allocation: +17A54 ...) */
#define SPEC_CARSZ 0xC7Cu
#define SPEC_MAXCARS 16u
_Static_assert(A4_GL_SNAP + SPEC_MAXCARS * SPEC_CARSZ <= 0x00460000u, "car snapshots past 0x460000 (A4_SCRATCH_SIZE 0x5F000)");
extern const int32_t a4_hc_25e8, a4_hc_12dec;   /* a4_gl.s: the key handler, the camera's update */
static void words_copy(volatile uint32_t *d, const volatile uint32_t *s, uint32_t n) { while (n--) *d++ = *s++; }
/* round 33: the speculative frame drawn at the fraction of a step the game's clock has reached
 * (q16 of 65536), not at the half: a + (b - a) * q16, angles the short way round */
static int32_t lerp_q16(int32_t a, int32_t b, uint32_t q16) { return a + (int32_t)(((int64_t)(b - a) * (int64_t)q16) >> 16); }
static int32_t lerp_ang(int32_t a, int32_t b, uint32_t q16, uint32_t circle)
{
    int32_t d = (int32_t)((uint32_t)(b - a) & (circle - 1u));
    if (d >= (int32_t)(circle >> 1)) d -= (int32_t)circle;
    return a + (int32_t)(((int64_t)d * (int64_t)q16) >> 16);
}
static int32_t iabs32(int32_t x) { return x < 0 ? -x : x; }
#define SPEC_CUT 1024                /* more than this in x or z in one step: a respawn or a camera cut,
                                      * drawn where it was rather than half way across */
/* The car words the render draws from that the replayed step moves (round 31 phone follow-up:
 * EKA2L1_RWATCH gated to the render, rcar9, against each word's share on the speculative
 * frames, spec7): the position (+004..+00C and its copies +0A8..+0B0, +0D0), the speed +7D0
 * and +7F8 plainly; the heading +678 (the render's matrix +6D4..+718 is exactly it on a 2048
 * circle) and the wheels' spin +020 (0..4095, at most 666 a step at 135 km/h) the short way
 * round. Until this round the list held +04C..+06C as "orientation" -- the collision box,
 * which the replayed calls never move -- and not the heading: every car turned a whole step
 * on the speculative frames and not at all on the next. Also read by the render and moved
 * by the step: +A20/+A24 (-21..40, a steering or lean amount) and +A7C (-8..8, decaying),
 * plainly. Left at the step's value: the track segment +01C, the gear +7BC, the per-render
 * flip +66C, +A78 (0 or 32), +AC0 (4..7), the bits +B28 (indices and flags). The physics-side
 * matrix +6D4..+718 is not read by the render (rone8: it reads +678 at +A44C). */
static const uint16_t spec_mid[] __attribute__((unused)) = { 0x004, 0x008, 0x00C, 0x0A8, 0x0AC, 0x0B0, 0x0D0, 0x7D0, 0x7F8,
                                     0xA20, 0xA24, 0xA7C };   /* read by the render (rone8): signed, small */
/* Round 33: which words the speculation changed (spec_run marks them before the render), so a
 * render whose own side effects are kept -- the first after each whole step, as the game draws
 * once a step -- has only those words put back: the render's per-car flip +66C, its countdown
 * +164, the race's +0x388 advance once a step as in the game. Every other render is undone
 * whole. (spec11: with a render-time speculation in every frame and the whole restore, the
 * flip never advanced -- 167 of 167 steps differing from the normal build.) */
#ifdef A4_SPECTRAFFIC
#define TRAF_OFF   0x6F4Cu           /* the traffic array in G (+14ADE/+14BEA, +FB16: literal 0x6F4C) */
#define TRAF_N     16u               /* its slots (+FAD8, +FB1C, +149CE loops) */
#define TRAF_CARSZ 0x148u            /* a CTrafficCar (stride in every loop over the array) */
#define TRAF_SZ    (TRAF_N * TRAF_CARSZ)
#define A4_GL_TSNAP 0x00458400u      /* the traffic array's snapshot */
#define A4_GL_TBM   (A4_GL_TSNAP + TRAF_SZ)   /* its bitmap, one bit a word */
#define A4_GL_TPREV 0x0045A000u      /* the array just before the last real +FB12 (a4_h_fb12) */
_Static_assert(A4_GL_TSNAP >= 0x00456000u + 16u + 256u * 32u && A4_GL_TBM + (TRAF_SZ / 4u + 31u) / 32u * 4u <= A4_GL_TPREV
               && A4_GL_TPREV + TRAF_SZ <= 0x00460000u, "the traffic snapshot");
#endif
#define A4_GL_SPECBM 0x00455000u     /* bitmaps: per car 25 words (0xC7C / 4 = 799 bits), the race 20 (635), K 1 */
#define BM_CAR 25u
#define BM_RACE 20u
_Static_assert(A4_GL_SNAP + SPEC_MAXCARS * SPEC_CARSZ <= A4_GL_SPECBM, "the bitmaps over the car snapshots");
_Static_assert(A4_GL_SPECBM + (SPEC_MAXCARS * BM_CAR + BM_RACE + 1u) * 4u <= 0x00460000u, "the bitmaps past 0x460000");
static void bm_mark(volatile uint32_t *bm, const volatile uint32_t *now, const volatile uint32_t *was, uint32_t n)
{
    for (uint32_t w = 0; w < n; w += 32u) {
        uint32_t m = 0;
        for (uint32_t b = 0; b < 32u && w + b < n; b++) if (now[w + b] != was[w + b]) m |= 1u << b;
        bm[w >> 5] = m;
    }
}
static void bm_restore(volatile uint32_t *dst, const volatile uint32_t *was, const volatile uint32_t *bm, uint32_t n)
{
    for (uint32_t w = 0; w < n; w += 32u) {
        uint32_t m = bm[w >> 5];
        while (m) { uint32_t b = (uint32_t)__builtin_ctz(m); dst[w + b] = was[w + b]; m &= m - 1u; }
    }
}
static void spec_restore(void)
{
    volatile uint32_t *sp = (volatile uint32_t *)A4_GL_SPEC, *bm = (volatile uint32_t *)A4_GL_SPECBM;
    if (!sp[1]) return;
    if (sp[20]) {                    /* keep the render's own changes: put back only the speculation's */
        for (uint32_t i = 0; i < sp[0]; i++)
            bm_restore((volatile uint32_t *)sp[4 + i], (volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), bm + i * BM_CAR, SPEC_CARSZ / 4u);
        if (sp[2]) bm_restore((volatile uint32_t *)sp[2], sp + 32, bm + SPEC_MAXCARS * BM_CAR + BM_RACE, 16);
        if (sp[3]) bm_restore((volatile uint32_t *)sp[3], sp + 64, bm + SPEC_MAXCARS * BM_CAR, SPEC_RACESZ / 4u);
#ifdef A4_SPECTRAFFIC
        if (sp[26]) bm_restore((volatile uint32_t *)sp[26], (volatile uint32_t *)A4_GL_TSNAP, (volatile uint32_t *)A4_GL_TBM, TRAF_SZ / 4u);
#endif
    } else {
        for (uint32_t i = 0; i < sp[0]; i++)
            words_copy((volatile uint32_t *)sp[4 + i], (volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), SPEC_CARSZ / 4u);
        if (sp[2]) words_copy((volatile uint32_t *)sp[2], sp + 32, 16);
        if (sp[3]) words_copy((volatile uint32_t *)sp[3], sp + 64, SPEC_RACESZ / 4u);
#ifdef A4_SPECTRAFFIC
        if (sp[26]) words_copy((volatile uint32_t *)sp[26], (volatile uint32_t *)A4_GL_TSNAP, TRAF_SZ / 4u);
#endif
    }
    sp[1] = 0; sp[20] = 0;
}
#ifdef A4_SPECTRAFFIC
/* Round 41 (r40 on the phone: "at high speed is hard to connect or crash against traffic cars"):
 * the traffic. Its 16 cars (CTrafficCar, 0x148 bytes each, an array at G+0x6F4C) are moved once
 * a step by +FB12(G, ...) from +14574, before the car loops -- a call the speculation never
 * made, so on every green frame the traffic stood at the last whole step while the player and
 * the scene were drawn up to a step ahead. +FB12 is not replayed: it also writes the track's
 * spawn records (+FCC6, bench lk43), outside anything saved. Instead the array is copied just
 * before each real +FB12 (A4_GL_TPREV), and a green frame draws each traffic car extrapolated
 * by q of its last whole step (spec_run), put back after the render like the cars. */
extern const int32_t a4_hc_fb12;
int a4_h_fb12(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t s0)
{
    volatile uint32_t *sp = (volatile uint32_t *)A4_GL_SPEC;
    words_copy((volatile uint32_t *)A4_GL_TPREV, (volatile uint32_t *)(a0 + TRAF_OFF), TRAF_SZ / 4u);
    sp[27] = a0 + TRAF_OFF;          /* the array, and that A4_GL_TPREV holds it a step back ... */
    sp[28] = ((volatile uint32_t *)A4_GL_HSTEP)[0];   /* ... as of this half-step (spec_run: only the step just past) */
    return ((fn5)GAMEFN(a4_hc_fb12))(a0, a1, a2, a3, s0);
}
#endif
#ifdef A4_FRAMEMARK
/* round 41, bench only: in each speculation, the player car as the last whole step left it
 * (x, z, heading +0x678, q16) and as the replayed step predicts it a whole step on (x, z,
 * heading, ms), and the camera likewise (saved x, z, predicted x, z; saved yaw, predicted yaw,
 * the cut flag), for EKA2L1_PCTRACE_REGS: the prediction against the next step's own state */
__attribute__((noinline)) void a4_spec_mark(uint32_t x, uint32_t z, uint32_t hd, uint32_t q16)
{
    __asm__ volatile("" : : "r"(x), "r"(z), "r"(hd), "r"(q16) : "memory");
}
__attribute__((noinline)) void a4_spec_mark2(uint32_t x, uint32_t z, uint32_t hd, uint32_t t)
{
    __asm__ volatile("" : : "r"(x), "r"(z), "r"(hd), "r"(t) : "memory");
}
__attribute__((noinline)) void a4_spec_mark3(uint32_t ox, uint32_t oz, uint32_t px, uint32_t pz)
{
    __asm__ volatile("" : : "r"(ox), "r"(oz), "r"(px), "r"(pz) : "memory");
}
__attribute__((noinline)) void a4_spec_mark4(uint32_t oyaw, uint32_t pyaw, uint32_t a, uint32_t b)
{
    __asm__ volatile("" : : "r"(oyaw), "r"(pyaw), "r"(a), "r"(b) : "memory");
}
/* bench (round 41, with A4_SPECGATE): what the speculation saves -- the race object, K, the
 * number of cars, then the cars four at a time -- for a leak check's classifier */
__attribute__((noinline)) void a4_spec_ptrs(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    __asm__ volatile("" : : "r"(a), "r"(b), "r"(c), "r"(d) : "memory");
}
/* bench (round 41, A4_SPECTRAFFIC): a traffic car as drawn -- its slot, x, z, the ms */
__attribute__((noinline)) void a4_traf_mark(uint32_t slot, uint32_t x, uint32_t z, uint32_t t)
{
    __asm__ volatile("" : : "r"(slot), "r"(x), "r"(z), "r"(t) : "memory");
}
#endif
#ifdef A4_INTERP
/* Round 41, after r41 on the phone ("they look like they snap back into position as I get
 * closer ... the same effect as the steering jitter"; the bench at the Veyron's speed with an
 * autopilot steering continuously: every one-frame reversal a frame drawn late in its step
 * toward a prediction the next step did not follow -- a key changed after it was drawn): the
 * frame drawn BETWEEN the last two whole steps instead of between the last one and a
 * prediction. Nothing is replayed (no keys taken, no car calls, no camera update); what a frame
 * shows the game has already done. One step (85 ms) later on screen than the speculation. The
 * state before each whole step is captured here at its even half-step (ip_capture), the state
 * after it is the speculation's snapshot (spec_run), and the save and restore around the render
 * are the speculation's, so the render's own once-a-step changes are kept or undone as before. */
#define A4_GL_IP 0x0045C000u         /* [0] the race, [1..15] the car slots' cars, [16..] 15 x 16 words, then the camera's 6 */
#define IP_NCAR 15u
#define IP_W 16u
_Static_assert(A4_GL_IP + (16u + IP_NCAR * IP_W + 8u) * 4u <= 0x00460000u, "the interpolation buffer");
static const uint16_t ip_words[] = { 0x004, 0x008, 0x00C, 0x0A8, 0x0AC, 0x0B0, 0x0D0, 0x7D0, 0x7F8, 0xA20, 0xA24, 0xA7C,
                                     0x678, 0x020 };   /* spec_mid, then the heading (2048) and the wheels (4096) */
static void ip_capture(uint32_t race)
{
    volatile uint32_t *B = (volatile uint32_t *)A4_GL_IP;
    if (!race) return;
    B[0] = race;
    for (uint32_t i = 0; i < IP_NCAR; i++) {
        const volatile uint32_t *c = *(volatile uint32_t *volatile *)(race + 0x394 + 4u * i);
        B[1 + i] = (uint32_t)(uintptr_t)c;
        if (c) for (uint32_t f = 0; f < sizeof ip_words / sizeof ip_words[0]; f++) B[16 + i * IP_W + f] = c[ip_words[f] / 4u];
    }
    for (uint32_t w = 0; w < 6u; w++) B[16 + IP_NCAR * IP_W + w] = ((volatile uint32_t *)race)[0x58u / 4u + w];
}
#endif
static void __attribute__((unused)) spec_run(uint32_t race, uint32_t q16)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP, *sp = (volatile uint32_t *)A4_GL_SPEC;
    uint32_t n = 0;
    for (uint32_t i = 0; i < h[2]; i++) {          /* the cars of the recorded calls, once each */
        uint32_t car = ((volatile uint32_t *)A4_GL_HCALL)[6u * i + 1u], j;

        for (j = 0; j < n && sp[4 + j] != car; j++) ;
        if (j == n && n < SPEC_MAXCARS) sp[4 + n++] = car;
    }
    sp[0] = n;
    for (uint32_t i = 0; i < n; i++)
        words_copy((volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), (volatile uint32_t *)sp[4 + i], SPEC_CARSZ / 4u);
    uint32_t ctx = *(volatile uint32_t *)(race + 0x38);
    uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
    sp[2] = K;
    if (K) words_copy(sp + 32, (volatile uint32_t *)K, 16);
    sp[3] = race;                    /* the race object, its camera (+0x48) with it */
    words_copy(sp + 64, (volatile uint32_t *)race, SPEC_RACESZ / 4u);
#ifdef A4_SPECTRAFFIC
    /* the traffic array, if the whole step just past moved it (a4_h_fb12 runs inside that
     * step's even half-step, after a4_halfstep counted it: h[0] equal, or one more after the
     * odd half-step since), saved */
    sp[26] = (sp[27] && h[0] - sp[28] <= 1u) ? sp[27] : 0u;
    if (sp[26]) words_copy((volatile uint32_t *)A4_GL_TSNAP, (volatile uint32_t *)sp[26], TRAF_SZ / 4u);
#endif
    sp[1] = 1;
#if defined(A4_SPECGATE) && defined(A4_FRAMEMARK)
#ifdef A4_SPECTRAFFIC
    a4_spec_ptrs(race, K, n, sp[26]);
#else
    a4_spec_ptrs(race, K, n, 0);
#endif
    for (uint32_t i = 0; i < n; i += 4u) a4_spec_ptrs(sp[4 + i], sp[5 + i], sp[6 + i], sp[7 + i]);
#endif
#ifdef A4_SPECGATE
    sp[31] = 1;                      /* bench: EKA2L1_WATCHGATE=44707C -- the game's writes from here */
#endif
#ifndef A4_INTERP
    if (K) {
        ((void (*)(uint32_t, uint32_t))GAMEFN(a4_hc_25e8))(K, 0);
#ifdef A4_AUTOPILOT
        {
            uint32_t k = ap_key(race, ((volatile uint32_t *)A4_GL_CREC)[1]);
            ((volatile uint32_t *)K)[0] = k; ((volatile uint32_t *)K)[1] = k;
        }
#endif
    }
    hcall_replay();
#endif
#ifdef A4_INTERP
    {   /* each car, the camera and the traffic between the state before the last whole step
         * (A4_GL_IP, A4_GL_TPREV) and the state it left (now, saved above) */
        volatile uint32_t *B = (volatile uint32_t *)A4_GL_IP;
        if (B[0] == race) {
            for (uint32_t i = 0; i < IP_NCAR; i++) {
                volatile int32_t *c = (volatile int32_t *)B[1 + i];
                if (!c || *(volatile uint32_t *)(race + 0x394 + 4u * i) != B[1 + i]) continue;
                uint32_t j;          /* only a car saved above (put back after the render) */
                for (j = 0; j < n && sp[4 + j] != B[1 + i]; j++) ;
                if (j == n) continue;
                const volatile int32_t *p = (const volatile int32_t *)(B + 16 + i * IP_W);
                if (iabs32(c[1] - p[0]) > SPEC_CUT || iabs32(c[3] - p[2]) > SPEC_CUT) continue;   /* a respawn: as it is */
                for (uint32_t f = 0; f < 12u; f++) { uint32_t w = ip_words[f] / 4u; c[w] = lerp_q16(p[f], c[w], q16); }
                c[0x678u / 4u] = lerp_ang(p[12], c[0x678u / 4u], q16, 2048u);
                c[0x020u / 4u] = lerp_ang(p[13], c[0x020u / 4u], q16, 4096u);
            }
            volatile int32_t *cm = (volatile int32_t *)race;
            const volatile int32_t *pc = (const volatile int32_t *)(B + 16 + IP_NCAR * IP_W);
            uint32_t cut = 0;
            for (uint32_t w = 0; w < 3u; w++) if (iabs32(cm[0x58u / 4u + w] - pc[w]) > SPEC_CUT) cut = 1;
            for (uint32_t w = 3; w < 6u; w++) { uint32_t d = (uint32_t)(cm[0x58u / 4u + w] - pc[w]) & 2047u; if ((d > 1024u ? 2048u - d : d) > 256u) cut = 1; }
            if (!cut) {
                for (uint32_t w = 0; w < 3u; w++) cm[0x58u / 4u + w] = lerp_q16(pc[w], cm[0x58u / 4u + w], q16);
                for (uint32_t w = 3; w < 6u; w++) cm[0x58u / 4u + w] = lerp_ang(pc[w], cm[0x58u / 4u + w], q16, 2048u);
            }
        }
#ifdef A4_SPECTRAFFIC
        if (sp[26]) for (uint32_t i = 0; i < TRAF_N; i++) {
            volatile int32_t *c = (volatile int32_t *)(sp[26] + i * TRAF_CARSZ);
            const volatile int32_t *p = (const volatile int32_t *)(A4_GL_TPREV + i * TRAF_CARSZ);
            if (c[1] == p[1] && c[3] == p[3]) continue;
            if (iabs32(c[1] - p[1]) > SPEC_CUT || iabs32(c[3] - p[3]) > SPEC_CUT || iabs32(c[0x11Cu / 4u] - p[0x11Cu / 4u]) > 512) continue;
            static const uint16_t tw[] = { 0x004, 0x008, 0x00C, 0x04C, 0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C,
                                           0x0A8, 0x0AC, 0x0B0, 0x11C, 0x120, 0x124 };
            for (uint32_t f = 0; f < sizeof tw / sizeof tw[0]; f++) { uint32_t w = tw[f] / 4u; c[w] = lerp_q16(p[w], c[w], q16); }
            c[0x020u / 4u] = lerp_ang(p[0x020u / 4u], c[0x020u / 4u], q16, 4096u);
        }
#endif
    }
    if (0)
#endif
    {   /* the camera after the cars, as the game's own between-steps update does it in slow
         * motion (+1300C -> +12DEC(race, &0) -> +5968) */
        volatile uint32_t z = 0;
#if !defined(A4_SPECNOCAM) && !defined(A4_SPECCAMFOLLOW)
#ifdef A4_SPECGATECAM
        /* bench (round 40): EKA2L1_WATCHGATE=44707C opened around the speculative camera update
         * alone, with the present count + 1 (the emulator logs the opening value) */
        sp[31] = ((volatile struct glr *)A4_GL_SCRATCH)->frames + 1u;
#endif
#ifdef A4_SPECCAMSAFE
        sp[24] = 1;   /* a4_cs_*_tramp: the camera scripts not played or set up from here */
        sp[25] = 0;   /* ... and each call they skip counted */
#endif
        ((void (*)(uint32_t, volatile uint32_t *))GAMEFN(a4_hc_12dec))(race, &z);
#ifdef A4_SPECCAMSAFE
        sp[24] = 0;
#endif
#ifdef A4_SPECGATECAM
        sp[31] = 0;
#endif
#else
        /* round 40: not run speculatively. The bench at the phone's rhythm: with it, the
         * empty render at the hill in every race (r40c, c7); without it (A4_SPECNOCAM), none in
         * two races. It allocates and frees list nodes outside the saved objects (round 31's
         * leak6: +5912 -> +5205A), the camera's zones or events moved to where the car will be,
         * which the render then culls by and nothing restores. A4_SPECCAMFOLLOW moves the
         * chase camera with the player car instead, below. */
        (void)z;
#endif
    }
#ifdef A4_SPECGATE
    sp[31] = 0;                      /* ... to here: the keys, the replayed car calls, the camera */
#endif
#ifdef A4_FRAMEMARK
    {   uint32_t pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        uint32_t pcar = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
        for (uint32_t i = 0; i < n && pcar; i++) {
            if (sp[4 + i] != pcar) continue;
            const volatile uint32_t *c = (const volatile uint32_t *)pcar;
            const volatile uint32_t *o = (const volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ);
            const volatile uint32_t *cm = (const volatile uint32_t *)race;
            a4_spec_mark(o[1], o[3], o[0x678u / 4u], q16);
            a4_spec_mark2(c[1], c[3], c[0x678u / 4u], a4_ntick());
            a4_spec_mark3(sp[64 + 0x58u / 4u], sp[64 + 0x60u / 4u], cm[0x58u / 4u], cm[0x60u / 4u]);
            a4_spec_mark4(sp[64 + 0x68u / 4u], cm[0x68u / 4u], sp[25], cm[0x94u / 4u]);   /* skipped script calls, the camera mode */
            break;
        }
    }
#endif
#ifndef A4_INTERP
    {   /* the camera half way too, in the words the render draws it from (rcam8: the render
         * reads +0x58..+0x6C, +0x70 and +0x388 of these; EKA2L1_RWATCH gated to the render):
         * the position +0x58/+0x5C/+0x60 plainly, the angles +0x64/+0x68/+0x6C the short way
         * round a 2048 circle (round 31 phone follow-up: +0x68 fitted against the camera's
         * direction vector, 2048 not 4096 -- the 4096 guess turned the camera half round on a
         * wrap), +0x70 (37..48, with the speed) plainly. +0x388 (0..100, also read) is the
         * render's own counter, advanced in the render and undone by the restore (spec10: 1.00
         * with a midpoint written before the render) -- left alone */
        volatile int32_t *cm = (volatile int32_t *)race;
        const volatile int32_t *co = (const volatile int32_t *)(sp + 64);
        /* a cut: more than SPEC_CUT on any axis -- height too (round 39: the owner's
         * "helicopter position for a frame or two" before the news helicopter event; x and
         * z alone let a camera that rose to an event view be drawn half way up) -- or an
         * angle turned more than an eighth of the circle in one step */
        uint32_t cut = 0;
        for (uint32_t w = 0x58u / 4u; w <= 0x60u / 4u; w++) if (iabs32(cm[w] - co[w]) > SPEC_CUT) cut = 1;
        for (uint32_t w = 0x64u / 4u; w <= 0x6Cu / 4u; w++) {
            uint32_t d = (uint32_t)(cm[w] - co[w]) & 2047u;
            if ((d > 1024u ? 2048u - d : d) > 256u) cut = 1;
        }
#if defined(A4_SPECSCRIPTHOLD) && defined(A4_SPECCAMSAFE)
        /* round 41 (r40 on the phone: "the cars online lag during takedown cameras"): a camera
         * driven by a script (a takedown, a crash, an event) has its script player skipped in
         * the speculation (A4_SPECCAMSAFE), so the speculated camera stays at the whole step
         * while the cars are drawn up to a step ahead -- they slide forward and snap back each
         * step. Such a frame is drawn at the whole step: camera and cars as the game left them */
        if (sp[25]) {
            cut = 1;
#ifdef A4_SLOWREC
            if ((((volatile uint32_t *)0x00455800u)[14] & 0xFFFFu) != 0xFFFFu) ((volatile uint32_t *)0x00455800u)[14]++;   /* low half: frames drawn at the whole step for it */
#endif
        }
#endif
        if (cut) {
            for (uint32_t w = 0x58u / 4u; w <= 0x70u / 4u; w++) cm[w] = co[w];   /* a cut: the camera as it was */
        } else {
            for (uint32_t w = 0x58u / 4u; w <= 0x60u / 4u; w++) cm[w] = lerp_q16(co[w], cm[w], q16);
            for (uint32_t w = 0x64u / 4u; w <= 0x6Cu / 4u; w++) {
                cm[w] = lerp_ang(co[w], cm[w], q16, 2048u);
#ifdef A4_ANGWRAP
                /* bench (round 40): the game keeps these words in 0..4095; an interpolation across
                 * the wrap can hand it 4096 and over or below 0 */
                cm[w] &= 4095;
#endif
            }
#ifdef A4_KEEP70
            /* round 40: +0x70 kept at the whole step's (a camera-transition counter, 125 on the
             * chase camera, reset where a transition starts: not a quantity to interpolate). The bench at the phone's rhythm: at each
             * empty render +0x70 (normally 125) had dropped to 43-65 while pitch, roll, yaw and
             * the position were steady -- the speculated camera update computes a low +0x70 at the
             * hill and the interpolation drew half way to it; the render culls by it */
            cm[0x70u / 4u] = co[0x70u / 4u];
#else
            cm[0x70u / 4u] = lerp_q16(co[0x70u / 4u], cm[0x70u / 4u], q16);
#endif
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        volatile int32_t *c = (volatile int32_t *)sp[4 + i];
        const volatile int32_t *o = (const volatile int32_t *)(A4_GL_SNAP + i * SPEC_CARSZ);
        if (iabs32(c[0x004u / 4u] - o[0x004u / 4u]) > SPEC_CUT || iabs32(c[0x00Cu / 4u] - o[0x00Cu / 4u]) > SPEC_CUT
#if defined(A4_SPECSCRIPTHOLD) && defined(A4_SPECCAMSAFE)
            || sp[25]
#endif
            ) {
            words_copy((volatile uint32_t *)c, (const volatile uint32_t *)o, SPEC_CARSZ / 4u);   /* a respawn: as it was */
            continue;
        }
        for (uint32_t f = 0; f < sizeof spec_mid / sizeof spec_mid[0]; f++) {
            uint32_t w = spec_mid[f] / 4u;
            c[w] = lerp_q16(o[w], c[w], q16);
        }
        c[0x678u / 4u] = lerp_ang(o[0x678u / 4u], c[0x678u / 4u], q16, 2048u);
        c[0x020u / 4u] = lerp_ang(o[0x020u / 4u], c[0x020u / 4u], q16, 4096u);
    }
#ifdef A4_SPECTRAFFIC
#ifndef A4_TRAFNOX
    if (sp[26]) for (uint32_t i = 0; i < TRAF_N; i++) {
        /* each traffic car carried on by q of its last whole step (now less a step back), in
         * the words the bench saw move (tfm: a car's +004..+00C and their copies +04C..+054
         * and +0A8..+0B0, the rotation +058..+06C in 4096ths, the heading +11C, the direction
         * +120/+124, the wheels +020); one that jumped (a respawn, past SPEC_CUT) or turned
         * hard in that step is drawn as the step left it */
        volatile int32_t *c = (volatile int32_t *)(sp[26] + i * TRAF_CARSZ);
        const volatile int32_t *p = (const volatile int32_t *)(A4_GL_TPREV + i * TRAF_CARSZ);
        if (c[1] == p[1] && c[3] == p[3]) continue;   /* not moved (or not in use) */
        uint32_t keep = iabs32(c[1] - p[1]) > SPEC_CUT || iabs32(c[3] - p[3]) > SPEC_CUT;
        for (uint32_t w = 0x058u / 4u; w <= 0x06Cu / 4u && !keep; w++) if (iabs32(c[w] - p[w]) > 1024) keep = 1;
        if (iabs32(c[0x11Cu / 4u] - p[0x11Cu / 4u]) > 512) keep = 1;
        if (keep) continue;
        static const uint16_t tmid[] = { 0x004, 0x008, 0x00C, 0x04C, 0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C,
                                         0x0A8, 0x0AC, 0x0B0, 0x11C, 0x120, 0x124 };
        for (uint32_t f = 0; f < sizeof tmid / sizeof tmid[0]; f++) {
            uint32_t w = tmid[f] / 4u;
            c[w] += (int32_t)(((int64_t)(c[w] - p[w]) * (int64_t)q16) >> 16);
        }
        {   int32_t d = (int32_t)(((uint32_t)(c[0x020u / 4u] - p[0x020u / 4u]) + 2048u) & 4095u) - 2048;   /* the wheels round 4096 */
            c[0x020u / 4u] = (c[0x020u / 4u] + (int32_t)(((int64_t)d * (int64_t)q16) >> 16)) & 4095; }
    }
#endif
#endif
#endif /* !A4_INTERP */
#ifdef A4_SPECCAMFOLLOW
    {   /* the chase camera moved with the player car by the car's interpolated motion (the
         * camera words are the whole step's here, the game's update not run); any other camera
         * (a crash, a takedown, an event: its offset off the running average by more than 128
         * on an axis) stays where the whole step put it */
        volatile struct glr *g = (volatile struct glr *)A4_GL_SCRATCH;
        uint32_t pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        uint32_t pcar = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
        for (uint32_t i = 0; i < n && pcar && g->chaseinit; i++) {
            if (sp[4 + i] != pcar) continue;
            volatile int32_t *c = (volatile int32_t *)sp[4 + i];
            const volatile int32_t *o = (const volatile int32_t *)(A4_GL_SNAP + i * SPEC_CARSZ);
            volatile int32_t *cm = (volatile int32_t *)race;
            int32_t ox = cm[0x58 / 4] - o[1], oy = cm[0x5C / 4] - o[2], oz = cm[0x60 / 4] - o[3];
            int32_t dd = (int32_t)isqrt64((int64_t)ox * ox + (int64_t)oz * oz) - g->chaseavg[0] / 16, dy = oy - g->chaseavg[1] / 16;
            uint32_t chase = dd <= 64 && dd >= -64 && dy <= 64 && dy >= -64;
            if (chase) for (int a = 0; a < 3; a++) cm[0x58 / 4 + a] += c[1 + a] - o[1 + a];
        }
    }
#endif
#ifdef A4_SPECLEAN
    /* bench (round 40: the empty render is the speculation's -- r40ns, the half-step logic
     * alone, at the phone's rhythm, had none): every word the replayed half-step changed that
     * is NOT drawn half way put back to the whole step's for the render. A4_SPECLEAN bits:
     * 1 the cars (spec_mid, the heading +0x678 and the wheels +0x020 kept), 2 the race (the
     * camera +0x58..+0x70 kept), 4 K (the keys) */
    if (A4_SPECLEAN & 1) for (uint32_t i = 0; i < n; i++) {
        volatile uint32_t *c = (volatile uint32_t *)sp[4 + i];
        const volatile uint32_t *o = (const volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ);
        for (uint32_t w = 0; w < SPEC_CARSZ / 4u; w++) {
            uint32_t keep = (w == 0x678u / 4u || w == 0x020u / 4u);
            for (uint32_t f = 0; f < sizeof spec_mid / sizeof spec_mid[0] && !keep; f++) if (spec_mid[f] / 4u == w) keep = 1;
            if (!keep) c[w] = o[w];
        }
    }
    if (A4_SPECLEAN & 2) for (uint32_t w = 0; w < SPEC_RACESZ / 4u; w++)
        if (w < 0x58u / 4u || w > 0x70u / 4u) ((volatile uint32_t *)race)[w] = sp[64 + w];
    if ((A4_SPECLEAN & 4) && K) words_copy((volatile uint32_t *)K, sp + 32, 16);
#endif
    {   /* what the speculation changed, for a restore that keeps the render's own changes */
        volatile uint32_t *bm = (volatile uint32_t *)A4_GL_SPECBM;
        for (uint32_t i = 0; i < n; i++)
            bm_mark(bm + i * BM_CAR, (volatile uint32_t *)sp[4 + i], (volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), SPEC_CARSZ / 4u);
        bm_mark(bm + SPEC_MAXCARS * BM_CAR, (volatile uint32_t *)race, sp + 64, SPEC_RACESZ / 4u);
        if (K) bm_mark(bm + SPEC_MAXCARS * BM_CAR + BM_RACE, (volatile uint32_t *)K, sp + 32, 16);
#ifdef A4_SPECTRAFFIC
        if (sp[26]) bm_mark((volatile uint32_t *)A4_GL_TBM, (volatile uint32_t *)sp[26], (volatile uint32_t *)A4_GL_TSNAP, TRAF_SZ / 4u);
#endif
    }
}
#endif
#ifdef A4_HALFPHYS
/* the game's own camera updates (the whole step's +14EEC, slow motion's +1306C), halved too */
int a4_h_12dec(uint32_t race, uint32_t p)
{
    /* round 43: the whole step's camera as the game computes it. Halving the chase camera's
     * update (a filter toward a point behind the car) left it half a step's travel further back
     * (crec: 398 units from the car against 319); the odd half-step draws it extrapolated */
#ifdef A4_CAMCENSUS
    {   /* bench (round 43): every race word the camera update writes -- the race object before
         * and after, through a4_hp_census (r0 0x10, r1 0x9EC, r2 0x9EC) */
        volatile uint32_t *b = (volatile uint32_t *)(A4_GL_HP + 0x1000u), *hd = b + 0x9ECu / 4u + 4u;
        for (uint32_t i = 0; i < 0x9ECu / 4u; i++) b[i] = ((volatile uint32_t *)race)[i];
        int r = ((fn2)GAMEFN(a4_hc_12dec))(race, p);
        hd[0] = 0x4D414348u; hd[1] = HP_CAMMODE(race); hd[2] = ((volatile uint32_t *)A4_GL_HSTEP)[0]; hd[3] = race;
        a4_hp_census((const void *)hd, (const void *)b, (const void *)race);
        return r;
    }
#endif
    return ((fn2)GAMEFN(a4_hc_12dec))(race, p);
}
/* the odd half-step: the whole step's car calls again (each halved as in the hooks), the camera
 * (the chase camera only, halved; on a script or another camera it waits for the whole step).
 * The census (A4_HPCENSUS) and the probe (A4_HPPROBE) emit through a4_hp_census, above */
static void hp_sub(uint32_t race, uint32_t f16, uint32_t first)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP, *sp = (volatile uint32_t *)A4_GL_SPEC;
    if (HP->race != race) {
        HP->race = race;
        for (uint32_t i = 0; i < HP_CARS; i++) HP->car[i] = 0;
        for (uint32_t f = 0; f < 12u; f++) HP->cc[f] = 0;
        HP->camscript = 0; HP->cwv = 0; HP->camx = 0; HP->started = 0;
    }
    uint32_t ctx = race ? *(volatile uint32_t *)(race + 0x38) : 0;
    uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
    if (!race) return;
    HP->replaying = 1; h[3] = 1;
    /* round 43: not the keys (+25E8): it is the key queue, K[0] = K[1] and the presses since,
     * so a call here took a press's edge before the whole step saw it. The car calls replay
     * the whole step's arguments; the keys stay as the whole step read them */
    (void)K;
    uint32_t pl = *(volatile uint32_t *)(race + 0x390), pidx = pl ? *(volatile uint32_t *)(pl + 0xC) : 99u;
    uint32_t pcar = pidx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * pidx) : 0;
    /* round 43: the car calls replay the whole step's arguments, whose key bits (+1DE78's r1,
     * built at +14748..+14930) the step forces to 8, the brake, until the start: replayed after
     * the start's step they braked the launch to a stall. Before the start nothing moves, so no
     * car call runs at an odd half-step until the player's +0E0 (its steps since the start) counts */
    /* once a race: +0E0 counts the player's steps since its last contact (0 for a few steps
     * after a hit, crec_orn step 1076), so gating on it froze the cars at every contact */
    {   uint32_t rs = *(volatile uint32_t *)(race + 0x30u);   /* steps since the race loaded: back to 0 on a restart */
        if (rs < HP->rstep) HP->started = 0;
        HP->rstep = rs;
    }
    if (pcar && *(volatile int32_t *)(pcar + 0xE0u) > 0) HP->started = 1;
    uint32_t started = pcar && HP->started;
    if (pcar && first) {
        for (uint32_t f = 0; f < 4u; f++) { HP->pwpp[f] = HP->pwp[f]; HP->pwp[f] = HP->pw[f]; }
        HP->pwpps = HP->pwps; HP->pwps = HP->pws; HP->pws = HP->wstep;
        HP->pw[0] = ((volatile int32_t *)pcar)[1]; HP->pw[1] = ((volatile int32_t *)pcar)[2];
        HP->pw[2] = ((volatile int32_t *)pcar)[3]; HP->pw[3] = ((volatile int32_t *)pcar)[0x678u / 4u];
    }
#ifdef A4_HPPROBE
    /* the probe changes nothing at an odd half-step: the player car and the race object as they
     * were put back after its calls (slot 2 of the snapshot area, the race in sp + 64) */
    volatile uint32_t *s2 = (volatile uint32_t *)(A4_GL_SNAP + 2u * SPEC_CARSZ);
    uint32_t saved = 0;
    words_copy(sp + 64, (volatile uint32_t *)race, SPEC_RACESZ / 4u);
#endif
#ifdef A4_KINEPHYS
    {   /* the cars the whole step moved (+1DE78, +1F1F8), each once: along its own velocity */
        uint32_t seen = 0;
        uint32_t qt = HP->committed + f16;
        for (uint32_t i = 0; i < h[2]; i++) {
            volatile uint32_t *c = (volatile uint32_t *)A4_GL_HCALL + 6u * i;
            if (c[0] != 1u && c[0] != 2u) continue;
            uint32_t ci = hp_idx(c[1]);
            if (ci >= HP_CARS || (seen >> ci) & 1u) continue;
            seen |= 1u << ci;
#ifdef A4_KINEDRAW
            hp_kdraw(c[1], qt, first, (HP->wstep << 16) + qt);
#else
            hp_kmove(c[1], f16, first, qt);
#endif
        }
    }
    for (uint32_t i = 0; i < 0u; i++) {
#else
    for (uint32_t i = 0; i < h[2] && started; i++) {
#endif
        volatile uint32_t *c = (volatile uint32_t *)A4_GL_HCALL + 6u * i;
        uint32_t car = c[1];
#ifdef A4_HPPROBE
        if (car != pcar) continue;   /* the other cars: not run at all */
        if (!saved) { words_copy(s2, (volatile uint32_t *)car, SPEC_CARSZ / 4u); saved = 1; }
        if (car == pcar) {
            /* bench (round 42): which words are the car's own state and which are recomputed. The
             * call run from the same start twice -- as it is, and with one word nudged first (the
             * words in turn, one an odd half-step) -- both results emitted: a nudge that carries
             * through to the result is state (an integrator); one the call overwrites is derived.
             * The car then left with the plain result. EKA2L1_PCMEM ats at a4_hp_census: r0 0x10
             * ([0] 'HPPR', [1] kind | word << 8, [2] the nudge, [3] the car), r1 0xC7C (plain),
             * r2 0xC7C (nudged) */
#if A4_HPPROBE == 2                 /* round 43: what the measured velocity is measured against */
            static const uint16_t pw[] = { 0x04C, 0x050, 0x054, 0x0A8, 0x0AC, 0x0B0, 0x680, 0x688, 0x7E4, 0x0B4, 0x9FC, 0x0D0 };
#elif A4_HPPROBE == 3               /* round 43: the rest of the census's words (the low bit: nudge by 1) */
            static const uint16_t pw[] = { 0x07C, 0x7C4, 0x7FC, 0x808, 0x80C, 0xA18, 0xA1C, 0xA20, 0xA78,       /* not +034/+048: */
                                           0xAEC, 0xAF8, 0xB20, 0x01C | 1, 0x0BC, 0x0C8,                          /* pointers, a nudge */
                                           0x0E8, 0x0EC, 0xA40, 0xA44, 0xA58, 0xA5C, 0xA6C, 0xA70, 0xA74,         /* faulted the game */
                                           0xB18, 0xB28 | 1, 0xC1C };
#else
            static const uint16_t pw[] = { 0x004, 0x008, 0x00C, 0x010, 0x014, 0x018, 0x020, 0x028, 0x02C, 0x0B4, 0x0B8, 0x0C0,
                                           0x0C4, 0x0CC, 0x0D4, 0x0E0, 0x678, 0x680, 0x688, 0x7D0, 0x7D8, 0x7E4, 0x7F8, 0x820,
                                           0xA00, 0xA24, 0xA2C, 0xA34, 0xA7C, 0xABC, 0xADC, 0xB98, 0x0F0, 0x0F8, 0x164, 0x15C };
#endif
            volatile uint32_t *hd = (volatile uint32_t *)(A4_GL_SNAP + SPEC_MAXCARS * SPEC_CARSZ - 0x10u);
            volatile uint32_t *s0 = (volatile uint32_t *)A4_GL_SNAP, *s1 = (volatile uint32_t *)(A4_GL_SNAP + SPEC_CARSZ);
            uint32_t pwi = pw[(HP->nodd / 2u) % (sizeof pw / sizeof pw[0])], wi = pwi / 4u;
            int32_t nudge = (pwi & 1u) ? 1 : (wi == 0x0B8u / 4u || wi == 0x0C0u / 4u) ? 48 : (wi == 0x0E0u / 4u || wi == 0x820u / 4u || wi == 0xA2Cu / 4u || wi == 0xA34u / 4u || wi == 0x164u / 4u || wi == 0x15Cu / 4u) ? 3 : 64;
            for (uint32_t run = 0; run < 2u; run++) {
                if (run == 0) words_copy(s0, (volatile uint32_t *)car, SPEC_CARSZ / 4u);
                else { words_copy((volatile uint32_t *)car, s0, SPEC_CARSZ / 4u); ((volatile int32_t *)car)[wi] += nudge; }
                switch (c[0]) {
                case 1: ((fn5)GAMEFN(a4_hc_1de78))(c[1], c[2], c[3], c[4], c[5]); break;
                case 2: ((fn3)GAMEFN(a4_hc_1f1f8))(c[1], c[2], c[3]); break;
                case 3: ((fn3)GAMEFN(a4_hc_1ea64))(c[1], c[2], c[3]); break;
                case 4: ((fn2)GAMEFN(a4_hc_1fd5c))(c[1], c[2]); break;
                case 5: ((fn1)GAMEFN(a4_hc_1fd0e))(c[1]); break;
                }
                if (run == 0) words_copy(s1, (volatile uint32_t *)car, SPEC_CARSZ / 4u);
            }
            hd[0] = 0x52505048u; hd[1] = c[0] | (wi * 4u) << 8; hd[2] = (uint32_t)nudge; hd[3] = car;
            a4_hp_census((const void *)hd, (const void *)s1, (const void *)car);
            words_copy((volatile uint32_t *)car, s1, SPEC_CARSZ / 4u);   /* the plain result, for the next call */
            continue;
        }
#endif
#ifdef A4_HPCENSUS
        if (car == pcar) {           /* the call unhalved, the car before and after it */
            volatile uint32_t *hd = (volatile uint32_t *)(A4_GL_SNAP + SPEC_MAXCARS * SPEC_CARSZ - 0x10u);
            words_copy((volatile uint32_t *)A4_GL_SNAP, (volatile uint32_t *)car, SPEC_CARSZ / 4u);
            switch (c[0]) {
            case 1: ((fn5)GAMEFN(a4_hc_1de78))(c[1], c[2], c[3], c[4], c[5]); break;
            case 2: ((fn3)GAMEFN(a4_hc_1f1f8))(c[1], c[2], c[3]); break;
            case 3: ((fn3)GAMEFN(a4_hc_1ea64))(c[1], c[2], c[3]); break;
            case 4: ((fn2)GAMEFN(a4_hc_1fd5c))(c[1], c[2]); break;
            case 5: ((fn1)GAMEFN(a4_hc_1fd0e))(c[1]); break;
            }
            hd[0] = 0x4E435048u; hd[1] = c[0]; hd[2] = HP->nodd; hd[3] = car;
            a4_hp_census((const void *)hd, (const void *)A4_GL_SNAP, (const void *)car);
            continue;
        }
#endif
        if (c[0] >= 1u && c[0] <= 5u) {
            int32_t sv[HP_NR];
            HP_TR_PRE(car);
            { uint32_t ci = hp_idx(car); if (ci < HP_CARS) HP->ran[ci] = 1; }
            if (c[0] == 3u) hp_meas(car, 1u);
            hp_phys_pre(car, sv);
            switch (c[0]) {
            case 1: ((fn5)GAMEFN(a4_hc_1de78))(c[1], c[2], c[3], c[4], c[5]); break;
            case 2: ((fn3)GAMEFN(a4_hc_1f1f8))(c[1], c[2], c[3]); break;
            case 3: ((fn3)GAMEFN(a4_hc_1ea64))(c[1], c[2], c[3]); break;
            case 4: ((fn2)GAMEFN(a4_hc_1fd5c))(c[1], c[2]); break;
            case 5: ((fn1)GAMEFN(a4_hc_1fd0e))(c[1]); break;
            }
            hp_phys_post(car, sv, c[0] == 1u ? 1u : (c[0] == 3u || c[0] == 4u) ? 2u : 3u, f16);
            HP_TR_POST(c[0], car, c[2]);
        }
    }
#ifdef A4_HPPROBE
    if (saved) words_copy((volatile uint32_t *)pcar, s2, SPEC_CARSZ / 4u);
    words_copy((volatile uint32_t *)race, sp + 64, SPEC_RACESZ / 4u);
    if (0)
#endif
    {   /* round 43: the camera at an odd half-step. The whole step's camera is the game's own
         * (a4_h_12dec: halving it left the chase camera half a step's travel further back). Here
         * the chase camera (mode 2) is moved with the player car's own half-step -- its place by
         * the car's, its yaw (+0x68) by 3/4 of the car's turn (the game's chase camera takes about
         * 3/4 of a turn in the step it happens, crec_orna, then closes the rest slowly) -- and
         * put back before the next whole step, so the game's camera runs exactly as in a normal
         * build. Extrapolating the camera's own last step instead overshot where a turn eased
         * (camera yaw reversals 8 in 417 frames). Not on another camera (held) */
        volatile int32_t *cm = (volatile int32_t *)race;
        uint32_t qt = HP->committed + f16;   /* the step's fraction drawn (A4_FRACPHYS; a half-step 32768) */
#ifndef A4_FRACPHYS
        qt = 32768u;
#endif
        if (first) {
            for (uint32_t f = 0; f < 6u; f++) { HP->cwpp[f] = HP->cwp[f]; HP->cwp[f] = HP->cw[f]; HP->cw[f] = cm[0x58u / 4u + f]; }
            if (HP->cwv < 3u) HP->cwv++;
            if (HP_CAMMODE(race) != HP->cmode) HP->cwv = 1;   /* a new camera: its steps start again */
            HP->cmode = HP_CAMMODE(race);
        }
        HP->camx = 1;
        if (HP_CAMMODE(race) == 2u && pcar && started) {
            const volatile int32_t *pc = (const volatile int32_t *)pcar;
            int32_t dx = pc[1] - HP->pw[0], dy = pc[2] - HP->pw[1], dz = pc[3] - HP->pw[2];
            int32_t dh = (pc[0x678u / 4u] - HP->pw[3]) & 2047; if (dh >= 1024) dh -= 2048;
            if (dx < 2048 && dx > -2048 && dz < 2048 && dz > -2048 && dy < 2048 && dy > -2048 && dh < 256 && dh > -256) {
                /* the height on its own vertical move, not the car's: following the car down
                 * over a crest put the camera inside the hill (round 37's empty renders: the
                 * terrain's faces turned away and culled; r44t held two such frames) */
                int32_t vy = HP->cwv >= 2u ? HP->cw[1] - HP->cwp[1] : 0;
                if (vy > 256) vy = 256; else if (vy < -256) vy = -256;
                (void)dy;
                cm[0x58u / 4u] = HP->cw[0] + dx; cm[0x60u / 4u] = HP->cw[2] + dz;
                cm[0x5Cu / 4u] = HP->cw[1] + (int32_t)(((int64_t)vy * (int32_t)qt) >> 16);
                cm[0x68u / 4u] = (HP->cw[4] + (3 * dh) / 4) & 2047;
#ifdef A4_KINEDRAW
                {   /* round 47 (r46 on the phone: "the camera doesn't follow the car appropriately" --
                     * the car's bearing in the view spread 35/76/91 /2048 against r42's 2/6/23; the
                     * bench's own frames showed it, unread: jt_d 10/84/122, the Veyron 75/144/214, the
                     * corrector off 0/6/17): the camera's position had its own corrector, so in a curve,
                     * where the game's camera orbits the car step by step, it was held off its orbit and
                     * the car slid across the view. Now the camera is RIGID on the drawn car: the game's
                     * own offset from the car at the step (always straight behind along its yaw: offset
                     * direction yaw - 1024, spread 0-2 /2048 on r42ph, r44ph, r45t) turned by the yaw the
                     * frame draws -- the game's camera yaw and 3/4 of the car's drawn turn, as round 45
                     * (the camera's turn is the game's: no corrector of its own) -- and set on the drawn
                     * car. The framing is the game's by construction; the height keeps its own rate */
                    int32_t yaw = cm[0x68u / 4u];
#ifdef A4_ENGDRAW
                    /* engine map 1 (+4B40, run y1): the game's chase camera is rigid on the car at
                     * every step -- yaw = the car's heading (1,238 steps, within -1..0: the shake of
                     * +49C4), height = the car's y + 52 (+A8C) + 53 + a slope term -- so the frame's
                     * camera turns with the whole drawn turn and keeps its height above the drawn car */
                    yaw = (HP->cw[4] + dh) & 2047;
                    cm[0x5Cu / 4u] = pc[2] + (HP->cw[1] - HP->pw[1]);
#if defined(A4_CAMBLEND) && defined(A4_CAMYAWRATE)
#error "A4_CAMBLEND replaces A4_CAMYAWRATE's carry: one or the other"
#endif
#ifdef A4_CAMBLEND
                    {   /* round 59 (phone round 58: the camera's yaw stepping +8, +9, +19, +10, +5, +12, +2, +9 a frame in
                         * a turn; the bench's Veyron 22-28 one-frame yaw reversals where the game's camera hunts behind
                         * the car, its offset -50, -40, -46, -44): the frames took the game's offset (camera yaw less
                         * the car's heading) afresh at each step, so every change of it was a jump at the step's
                         * first frame, and an irregular one a turn back. Now the offset moves from the step before's
                         * to this step's over the step -- continuous, a step late (42 ms, in a quantity that changes
                         * a few /2048 a step): yaw = the drawn heading + o(k-1) + (o(k) - o(k-1)) q. Replayed on seven
                         * bench recordings (tools/camoff.py): one-frame yaw reversals 28 -> 11, 20 -> 16, 13 -> 12 on
                         * the steering runs, the same on the autopilot's (a rigid camera there), the yaw off the game
                         * camera's path within 1-2 at 90-99%. A jump over 128 /2048, a missed step or a new camera:
                         * this step's offset at once, as before */
                        if (HP->cwv >= 2u && HP->pwps + 1u == HP->pws) {
                            const int32_t o0 = hp_wrap(HP->cw[4] - HP->pw[3], 2048), o1 = hp_wrap(HP->cwp[4] - HP->pwp[3], 2048);
                            const int32_t g = hp_wrap(o0 - o1, 2048);
                            const uint32_t qb = qt > 65536u ? 65536u : qt;
                            if (iabs32(g) <= 128) yaw = (yaw - (int32_t)(((int64_t)g * (int32_t)(65536u - qb)) >> 16)) & 2047;
                        }
                    }
#endif
#ifdef A4_CAMYAWRATE
                    {   /* round 59 (phone round 58, 8.1-8.8 s: the camera's yaw stepping +8, +9, +19, +10, +5, +12, +2,
                         * +9 a frame in a turn; the bench's Veyron, a 7 /2048 turn-back at each step): the game's chase
                         * camera is rigid on the car on the bench's route, but in a fast turn it falls behind -- its
                         * yaw less the car's heading 0, -5, -14, -22, -32 over steps -- and the frames held each step's
                         * offset, then jumped to the next. Now the offset moves on by its own last change while the
                         * camera is FALLING BEHIND: the offset growing two steps running (|o0| > |o1| > |o2|, each
                         * change away from the car), by 4 to 64 /2048 a step, steadily (within half itself, plus 2,
                         * of the step before's), over three steps of this camera with none missed. Replayed off and
                         * on over seven bench recordings (tools/camrate.py): carrying any steady change (the first
                         * version) moved 34-58 frames a run and was a wash (mean off the game camera's path 6.0 vs
                         * 5.9, 15 frames better, 33 worse); while falling behind, 14-20 frames a run, 3.5-5.8 ->
                         * 2.4-3.4, 63 better, 24 worse. A camera catching up slows as it closes: not carried */
                        int32_t g = 0;
                        if (HP->cwv >= 3u && HP->pwps + 1u == HP->pws && HP->pwpps + 1u == HP->pwps) {
                            const int32_t o0 = hp_wrap(HP->cw[4] - HP->pw[3], 2048), o1 = hp_wrap(HP->cwp[4] - HP->pwp[3], 2048);
                            const int32_t o2 = hp_wrap(HP->cwpp[4] - HP->pwpp[3], 2048);
                            const int32_t g1 = hp_wrap(o0 - o1, 2048), g2 = hp_wrap(o1 - o2, 2048);
                            if (iabs32(o0) > iabs32(o1) && iabs32(o1) > iabs32(o2) && (g1 > 0) == (o0 > 0) && (g2 > 0) == (o1 > 0)
                                && g1 != 0 && g2 != 0 && iabs32(g1) >= 4 && iabs32(g1) <= 64 && iabs32(g1 - g2) <= iabs32(g1) / 2 + 2) g = g1;
                        }
                        yaw = (yaw + (int32_t)(((int64_t)g * (int32_t)qt) >> 16)) & 2047;
                    }
#endif
#endif
#ifdef A4_KD_CAMYAWCORR              /* bench (round 47, r47a): the yaw through the corrector -- off: a large
                                      * offset faded out across one sparse frame (a 100 /2048 jump), and the car's
                                      * heading against the camera's spread 22/93/128 (r42ph 7/25/59) */
                    {
                        uint32_t pi = hp_idx(pcar);
                        int32_t tv = pi < HP_CARS ? (int32_t)(((int64_t)HP->turn[pi] * (int32_t)A4_KD_TURN) >> 16) : 0;
                        int32_t v[1] = { ((3 * tv) / 4) << 8 };
                        int32_t m[1] = { yaw << 8 };
                        static const int32_t cut[1] = { 256 << 8 };
                        volatile uint8_t cv = (uint8_t)HP->cV;
                        kd_correct(HP->cE + 3, HP->cD + 3, &HP->cT, &cv, m, v, 1u, 1u, first, (HP->wstep << 16) + qt, cut);
                        HP->cV = cv;
                        yaw = ((m[0] + 128) >> 8) & 2047;
                    }
#endif
                    int32_t rx, rz;
                    kd_rot(HP->cw[0] - HP->pw[0], HP->cw[2] - HP->pw[2], hp_wrap(yaw - HP->cw[4], 2048), &rx, &rz);
                    cm[0x58u / 4u] = pc[1] + rx; cm[0x60u / 4u] = pc[3] + rz;
                    cm[0x68u / 4u] = yaw;
                }
#endif
            } else {
#ifdef A4_KINEDRAW
                HP->cV = 0;          /* the car jumped (a respawn): the camera's corrector starts again */
#endif
            }
        }
#ifdef A4_CAMALL
#ifdef A4_SCRIPTHOLD
        else if (HP->hold) { }       /* the game's own camera, as the step (or its slow motion) left it */
#endif
        else if (pcar && started) {
            /* round 49 (r48 on the phone: "back and forth" in the takedown, the crash, the helicopter
             * view and the race's end -- the camera modes other than the chase): every camera the step
             * places follows the player car (+12DEC takes it from +52206); the chase family 1/2/3/0x2A
             * rigidly (+4B40), the others by their own rules (+490A, +50EC, the scripts +57AC/+554C).
             * The frame keeps the camera's offset from the player car in the car's own frame and
             * moves it on by its own last change: the drawn car + R(drawn turn) (o_k + (o_k - R(dh_k)
             * o_k-1) q) -- exact for a camera fixed to the car (the change 0), exact for one standing
             * still while the car drives by (the change minus the car's move), near for an orbit
             * (the race's end turns ~8 /2048 a step). Its height above the car and its yaw less the
             * car's heading likewise; pitch and roll by their own change. Up to r48 these modes moved
             * the camera on its own path only while that path repeated, else held it at the step
             * while the cars moved on: the back and forth. A new mode, a jump or a respawn: held to
             * the car at the step's offset, no change carried */
            const volatile int32_t *pc = (const volatile int32_t *)pcar;
            int32_t dx = pc[1] - HP->pw[0], dy = pc[2] - HP->pw[1], dz = pc[3] - HP->pw[2];
            int32_t dh = hp_wrap(pc[0x678u / 4u] - HP->pw[3], 2048);
#ifdef A4_KINEDRAW
            HP->cV = 0;
#endif
            if (iabs32(dx) < 2048 && iabs32(dz) < 2048 && iabs32(dy) < 2048 && iabs32(dh) < 256) {
                int32_t ox = HP->cw[0] - HP->pw[0], oz = HP->cw[2] - HP->pw[2], oy = HP->cw[1] - HP->pw[1];
                int32_t yo = hp_wrap(HP->cw[4] - HP->pw[3], 2048);
                int32_t gx = 0, gz = 0, gy = 0, gyo = 0, gp = 0, gr = 0;
                int32_t dhk = hp_wrap(HP->pw[3] - HP->pwp[3], 2048);
                if (HP->cwv >= 2u && HP->pwps + 1u == HP->pws && iabs32(dhk) < 256
                    && iabs32(HP->pw[0] - HP->pwp[0]) < 2048 && iabs32(HP->pw[2] - HP->pwp[2]) < 2048) {
                    int32_t px, pz;
                    kd_rot(HP->cwp[0] - HP->pwp[0], HP->cwp[2] - HP->pwp[2], dhk, &px, &pz);
                    gx = ox - px; gz = oz - pz;
                    gy = oy - (HP->cwp[1] - HP->pwp[1]);
                    gyo = hp_wrap(yo - hp_wrap(HP->cwp[4] - HP->pwp[3], 2048), 2048);
                    gp = HP->cw[3] - HP->cwp[3]; gr = hp_wrap(HP->cw[5] - HP->cwp[5], 2048);
                    if (iabs32(gx) > 512 || iabs32(gz) > 512 || iabs32(gy) > 512 || iabs32(gyo) > 128
                        || iabs32(gp) > 128 || iabs32(gr) > 128) gx = gz = gy = gyo = gp = gr = 0;   /* a cut */
                    /* only a steady change is carried (the finish's orbit, +8 a step): the step before's
                     * change is found the same way, and a component that differs from it by over half
                     * itself (plus a little) is noise -- the game's own shake at speed (+49C4: the yaw +-6,
                     * x and y a few units, at random each step: r49t's helicopter view) -- and not carried */
                    if (HP->cwv >= 3u && HP->pwpps + 1u == HP->pwps) {
                        int32_t dhp = hp_wrap(HP->pwp[3] - HP->pwpp[3], 2048);
                        if (iabs32(dhp) < 256) {
                            int32_t ppx, ppz;
                            kd_rot(HP->cwpp[0] - HP->pwpp[0], HP->cwpp[2] - HP->pwpp[2], dhp, &ppx, &ppz);
                            int32_t hx = (HP->cwp[0] - HP->pwp[0]) - ppx, hz = (HP->cwp[2] - HP->pwp[2]) - ppz;
                            int32_t hy = (HP->cwp[1] - HP->pwp[1]) - (HP->cwpp[1] - HP->pwpp[1]);
                            int32_t hyo = hp_wrap(hp_wrap(HP->cwp[4] - HP->pwp[3], 2048) - hp_wrap(HP->cwpp[4] - HP->pwpp[3], 2048), 2048);
                            int32_t hp_ = HP->cwp[3] - HP->cwpp[3], hr = hp_wrap(HP->cwp[5] - HP->cwpp[5], 2048);
                            if (iabs32(gx - hx) > iabs32(gx) / 2 + 4) gx = 0;
                            if (iabs32(gz - hz) > iabs32(gz) / 2 + 4) gz = 0;
                            if (iabs32(gy - hy) > iabs32(gy) / 2 + 4) gy = 0;
                            if (iabs32(gyo - hyo) > iabs32(gyo) / 2 + 2) gyo = 0;
                            if (iabs32(gp - hp_) > iabs32(gp) / 2 + 2) gp = 0;
                            if (iabs32(gr - hr) > iabs32(gr) / 2 + 2) gr = 0;
                        } else gx = gz = gy = gyo = gp = gr = 0;
                    } else gx = gz = gy = gyo = gp = gr = 0;
                }
                int32_t qi = (int32_t)qt;
                ox += (int32_t)(((int64_t)gx * qi) >> 16); oz += (int32_t)(((int64_t)gz * qi) >> 16);
                int32_t rx, rz;
                kd_rot(ox, oz, dh, &rx, &rz);
                cm[0x58u / 4u] = pc[1] + rx; cm[0x60u / 4u] = pc[3] + rz;
                cm[0x5Cu / 4u] = pc[2] + oy + (int32_t)(((int64_t)gy * qi) >> 16);
                cm[0x64u / 4u] = HP->cw[3] + (int32_t)(((int64_t)gp * qi) >> 16);
                cm[0x68u / 4u] = (pc[0x678u / 4u] + yo + (int32_t)(((int64_t)gyo * qi) >> 16)) & 2047;
                cm[0x6Cu / 4u] = (HP->cw[5] + (int32_t)(((int64_t)gr * qi) >> 16)) & 2047;
            }
        }
#else
        else if (HP_CAMMODE(race) != 2u && HP->cwv >= 3u) {
#ifdef A4_KINEDRAW
            HP->cV = 0;
#endif
            /* another camera (the fly-in, the crash camera, the helicopter's): its own path,
             * drawn on by its last whole step's move -- only where that move is the one before
             * it again (a steady path); the crash camera jumps step to step (yaw 1166, 1019,
             * 1180, r44t) and is held. Not across a cut */
            int32_t dv[6]; uint32_t cut = 0;
            for (uint32_t f = 0; f < 6u; f++) {
                int32_t d = HP->cw[f] - HP->cwp[f], e = HP->cwp[f] - HP->cwpp[f];
                if (f >= 3u) { d &= 2047; if (d >= 1024) d -= 2048; e &= 2047; if (e >= 1024) e -= 2048; }
                if (d > 1024 || d < -1024) cut = 1;
                if (iabs32(d - e) > iabs32(d) / 2 + 8) cut = 1;
                dv[f] = d;
            }
            if (!cut) for (uint32_t f = 0; f < 6u; f++) {
                int32_t v = HP->cw[f] + (int32_t)(((int64_t)dv[f] * (int32_t)qt) >> 16);
                cm[0x58u / 4u + f] = f >= 3u ? (v & 2047) : v;
            }
        }
#endif
        (void)sp;
    }
    h[3] = 0; HP->replaying = 0; HP->nodd++;
}
/* before the render after an odd half-step: what the render changes is put back after it (the
 * speculation's save and whole restore), and the traffic drawn half a step on */
static void hp_snap(uint32_t race) __attribute__((unused));
static void hp_snap(uint32_t race)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP, *sp = (volatile uint32_t *)A4_GL_SPEC;
    uint32_t n = 0;
    for (uint32_t i = 0; i < h[2]; i++) {
        uint32_t car = ((volatile uint32_t *)A4_GL_HCALL)[6u * i + 1u], j;
        for (j = 0; j < n && sp[4 + j] != car; j++) ;
        if (j == n && n < SPEC_MAXCARS) sp[4 + n++] = car;
    }
    sp[0] = n;
    for (uint32_t i = 0; i < n; i++)
        words_copy((volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), (volatile uint32_t *)sp[4 + i], SPEC_CARSZ / 4u);
    uint32_t ctx = *(volatile uint32_t *)(race + 0x38);
    uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
    sp[2] = K;
    if (K) words_copy(sp + 32, (volatile uint32_t *)K, 16);
    sp[3] = race;
    words_copy(sp + 64, (volatile uint32_t *)race, SPEC_RACESZ / 4u);
#ifdef A4_SPECTRAFFIC
    sp[26] = (sp[27] && h[0] - sp[28] <= 2u) ? sp[27] : 0u;
    if (sp[26]) {
        words_copy((volatile uint32_t *)A4_GL_TSNAP, (volatile uint32_t *)sp[26], TRAF_SZ / 4u);
        for (uint32_t i = 0; i < TRAF_N; i++) {
            volatile int32_t *c = (volatile int32_t *)(sp[26] + i * TRAF_CARSZ);
            const volatile int32_t *p = (const volatile int32_t *)(A4_GL_TPREV + i * TRAF_CARSZ);
            if (c[1] == p[1] && c[3] == p[3]) continue;
            if (iabs32(c[1] - p[1]) > SPEC_CUT || iabs32(c[3] - p[3]) > SPEC_CUT || iabs32(c[0x11Cu / 4u] - p[0x11Cu / 4u]) > 512) continue;
            static const uint16_t tw[] = { 0x004, 0x008, 0x00C, 0x04C, 0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C,
                                           0x0A8, 0x0AC, 0x0B0, 0x11C, 0x120, 0x124 };
            for (uint32_t f = 0; f < sizeof tw / sizeof tw[0]; f++) { uint32_t w = tw[f] / 4u; c[w] += (c[w] - p[w]) / 2; }
        }
    }
#endif
    sp[1] = 1; sp[20] = 0;
}
#ifdef A4_KINEDRAW
/* round 46 (lockstep against stock, crec_ord / crec_ors0: every physics word identical for 499
 * steps, but the render's own counters -- +15C, two +B28 flag bits, then +AD8/+ADC one off -- ran
 * once a frame, not once a step: since round 43 every frame kept the render's own changes): a
 * frame after the step's first leaves nothing behind. The cars the step moved and the race
 * object are saved after the frame is drawn on and put back whole at the next half-step
 * (spec_restore, with the traffic hp_tsnap saved), as rounds 33-42 undid every frame but the
 * first. The first frame keeps its own changes, as the game renders once a step */
static void kd_snapall(uint32_t race)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP, *sp = (volatile uint32_t *)A4_GL_SPEC;
    uint32_t n = 0;
    for (uint32_t i = 0; i < h[2]; i++) {
        uint32_t car = ((volatile uint32_t *)A4_GL_HCALL)[6u * i + 1u], j;
        for (j = 0; j < n && sp[4 + j] != car; j++) ;
        if (j == n && n < SPEC_MAXCARS) sp[4 + n++] = car;
    }
    sp[0] = n;
    for (uint32_t i = 0; i < n; i++)
        words_copy((volatile uint32_t *)(A4_GL_SNAP + i * SPEC_CARSZ), (volatile uint32_t *)sp[4 + i], SPEC_CARSZ / 4u);
    sp[2] = 0;                       /* not K: the keys that arrive before the next half-step are the player's */
    sp[3] = race;
    words_copy(sp + 64, (volatile uint32_t *)race, SPEC_RACESZ / 4u);
    sp[1] = 1; sp[20] = 0;           /* put back whole, the traffic's snapshot (hp_tsnap) with it */
}
#endif
#ifdef A4_FRACPHYS
/* A4_FRACPHYS, before a render: the traffic drawn q16 of a step past the whole step that moved
 * it (each car by that much of its last step), put back after the render -- only the words
 * moved, the render's own changes kept (spec_restore with SPEC word 20 set) */
static void hp_tsnap(uint32_t race, uint32_t q16)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP, *sp = (volatile uint32_t *)A4_GL_SPEC;
    (void)race;
    sp[0] = 0; sp[2] = 0; sp[3] = 0;
#ifdef A4_SPECTRAFFIC
#ifdef A4_KINEDRAW
    sp[26] = (sp[27] && h[0] - sp[28] <= 2u) ? sp[27] : 0u;   /* round 46: every frame (the corrector at q 0 too) */
#ifdef A4_SCRIPTHOLD
    if (HP->hold) { q16 = 0; for (uint32_t i = 0; i < TRAF_N; i++) HP->tV[i] = 0; }
#endif
    uint32_t tfirst = sp[28] != HP->tstep;
    HP->tstep = sp[28];
#else
    sp[26] = (sp[27] && h[0] - sp[28] <= 2u && q16) ? sp[27] : 0u;
#endif
    if (sp[26]) {
        words_copy((volatile uint32_t *)A4_GL_TSNAP, (volatile uint32_t *)sp[26], TRAF_SZ / 4u);
        for (uint32_t i = 0; i < TRAF_N; i++) {
            volatile int32_t *c = (volatile int32_t *)(sp[26] + i * TRAF_CARSZ);
            const volatile int32_t *p = (const volatile int32_t *)(A4_GL_TPREV + i * TRAF_CARSZ);
#ifdef A4_KINEDRAW
            if (iabs32(c[1] - p[1]) > SPEC_CUT || iabs32(c[3] - p[3]) > SPEC_CUT || iabs32(c[0x11Cu / 4u] - p[0x11Cu / 4u]) > 512) { HP->tV[i] = 0; continue; }
#else
            if (c[1] == p[1] && c[3] == p[3]) continue;
            if (iabs32(c[1] - p[1]) > SPEC_CUT || iabs32(c[3] - p[3]) > SPEC_CUT || iabs32(c[0x11Cu / 4u] - p[0x11Cu / 4u]) > 512) continue;
#endif
            static const uint16_t tw[] = { 0x004, 0x008, 0x00C, 0x04C, 0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C,
                                           0x0A8, 0x0AC, 0x0B0, 0x11C, 0x120, 0x124 };
#ifdef A4_KINEDRAW
            /* round 46: the traffic through the corrector (r41 on the phone: traffic "snap back into
             * position as I get closer" -- a car that braked or swerved meeting its extrapolation).
             * Its offset goes on the position (+004, +00C) and on each word that moved exactly as the
             * position did this step and sits near it (its copies), found here rather than assumed */
            int32_t dx = c[1] - p[1], dz = c[3] - p[3];
            uint32_t xc = 0, zc = 0;
            for (uint32_t f = 0; f < sizeof tw / sizeof tw[0]; f++) {
                uint32_t w = tw[f] / 4u;
                if (c[w] - p[w] == dx && iabs32(c[w] - c[1]) <= 64) xc |= 1u << f;
                else if (c[w] - p[w] == dz && iabs32(c[w] - c[3]) <= 64) zc |= 1u << f;
            }
#endif
            for (uint32_t f = 0; f < sizeof tw / sizeof tw[0]; f++) { uint32_t w = tw[f] / 4u; c[w] += (int32_t)(((int64_t)(c[w] - p[w]) * (int32_t)q16) >> 16); }
#ifdef A4_KINEDRAW
            {
                int32_t m[2] = { c[1] << 8, c[3] << 8 }, v[2] = { dx << 8, dz << 8 };
                static const int32_t cut[2] = { 1024 << 8, 1024 << 8 };
                kd_correct(HP->tE[i], HP->tD[i], &HP->tT[i], &HP->tV[i], m, v, 2u, 0u, tfirst, (HP->wstep << 16) + q16, cut);
                int32_t ex = ((m[0] + 128) >> 8) - c[1], ez = ((m[1] + 128) >> 8) - c[3];
                for (uint32_t f = 0; f < sizeof tw / sizeof tw[0]; f++) {
                    uint32_t w = tw[f] / 4u;
                    if ((xc >> f) & 1u) c[w] += ex; else if ((zc >> f) & 1u) c[w] += ez;
                }
            }
#endif
        }
        bm_mark((volatile uint32_t *)A4_GL_TBM, (volatile uint32_t *)sp[26], (volatile uint32_t *)A4_GL_TSNAP, TRAF_SZ / 4u);
    }
    sp[1] = sp[26] ? 1u : 0u; sp[20] = 1;
#else
    (void)q16; (void)h;
#endif
}
#endif
#endif
int a4_halfstep(uint32_t race)
{
    volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
    (void)race;
    uint32_t k = h[0]++;
    if (k & 1u) {                    /* odd */
#if defined(A4_FRACPHYS)
        spec_restore();              /* the traffic drawn on at the last render put back */
        h[1]++;                      /* round 43: the cars move at the renders, by the time each is at */
#elif defined(A4_HALFPHYS)
        spec_restore();
#ifdef A4_CARREC
        if (race) car_record(race, 2u);   /* bench: the state the whole step left, as a normal build records it */
#endif
        hp_sub(race, 32768u, 1u);    /* round 42: the game's cars and camera, half a step, for real */
        HP->odd = 1;
        h[1]++;
#elif defined(A4_HALFSPEC)
#ifdef A4_ABCYCLE10
        if (A4_PERF[PF_MODE] & AB_HSPEC)  /* the A/B: off, the odd half-step is empty and draws nothing */
#endif
            h[1]++;                  /* round 33: worth a render -- the speculation runs at the render, at
                                      * the fraction of a step the clock has reached (a4_step_render) */
#elif defined(A4_HALFMOTION)
        hcall_replay();
        h[1]++;                      /* the cars moved: worth a render */
#endif
        return 1;
    }
#ifdef A4_HALFSPEC
    spec_restore();                  /* the game's own step from the saved state */
    h[5]++;                          /* a whole step: the next render keeps its own changes */
#endif
#ifdef A4_INTERP
    ip_capture(race);                /* the state before this whole step, to draw the next frames from */
#endif
#ifdef A4_HALFPHYS
    HP->odd = 0;
    if (HP->race != race) { HP->race = race; for (uint32_t i = 0; i < HP_CARS; i++) HP->car[i] = 0; HP->camscript = 0; HP->cwv = 0; HP->camx = 0; HP->started = 0; }
    for (uint32_t i = 0; i < HP_CARS; i++) { HP->halve[i] = HP->ran[i]; HP->ran[i] = 0; }
#ifdef A4_KINEPHYS
    for (uint32_t i = 0; i < HP_CARS; i++) {
        volatile int32_t *c = (volatile int32_t *)HP->car[i];
        if (HP->disp[i] && c) { c[2] = HP->yW[i]; c[0xD0u / 4u] = HP->dW[i]; c[0x020u / 4u] = HP->wW[i]; }
#ifdef A4_KINEDRAW
        if (HP->disp[i] && c) {      /* round 46: every drawn word back as the step left it */
            c[1] = HP->xW[i]; c[3] = HP->zW[i]; c[0x678u / 4u] = HP->hW[i];
            c[0xA8u / 4u] = HP->aW[i]; c[0xB0u / 4u] = HP->bW[i];
        }
#endif
        HP->disp[i] = 0;
        if (!HP->halve[i]) { HP->ks[i][0] = HP->ks[i][1] = 0; HP->kerr[i][0] = HP->kerr[i][1] = 0; }
    }
    HP->wstep++;
#endif
    HP->fwhole = HP->committed < 65536u ? 65536u - HP->committed : 0u;   /* A4_FRACPHYS */
    HP->committed = 0;
    if (HP->camx && race) {          /* the camera the last whole step left, for the game's own step */
        for (uint32_t f = 0; f < 6u; f++) ((volatile int32_t *)race)[0x58u / 4u + f] = HP->cw[f];
        HP->camx = 0;
    }
#endif
#ifdef A4_HALFMOTION
    h[2] = 0;                        /* the whole step about to run records its car calls */
#endif
    h[1]++;
    return 0;                        /* even: the game's own step */
}
#endif
#ifdef A4_FRAMEMARK
/* round 37, bench only: called just before each render call (after the speculation moved
 * the camera), for EKA2L1_PCTRACE_REGS:
 * r0, r1, r2 = the camera's position (race +0x58, +0x5C, +0x60), r3 = its angles +0x64 and
 * +0x68 (12 bits each) and HSTEP[1] << 24. (r37n: the object at [race+0x38], whose bytes 4
 * and 9 make +12992 skip its 3D, read 0 at every render's entry.) */
__attribute__((noinline)) void a4_render_mark(uint32_t x, uint32_t y, uint32_t z, uint32_t ang)
{
    __asm__ volatile("" : : "r"(x), "r"(y), "r"(z), "r"(ang) : "memory");
}
/* and the player car's position (+0x04/+0x08/+0x0C) and heading (+0x678) */
__attribute__((noinline)) void a4_render_mark2(uint32_t x, uint32_t y, uint32_t z, uint32_t hd)
{
    __asm__ volatile("" : : "r"(x), "r"(y), "r"(z), "r"(hd) : "memory");
}
/* and the camera's pitch +0x64, roll +0x6C and +0x70 as the render reads them (round 40) */
__attribute__((noinline)) void a4_render_mark3(uint32_t pitch, uint32_t roll, uint32_t w70, uint32_t yaw)
{
    __asm__ volatile("" : : "r"(pitch), "r"(roll), "r"(w70), "r"(yaw) : "memory");
}
#endif
int a4_step_render(void *self)                                  /* +1696C: bl +12992 */
{
    volatile uint32_t *pf = A4_PERF;
#if defined(A4_TKREC) && defined(A4_ENG3)
    { extern void a4_eng_tkrec(uint32_t race, uint32_t frames); a4_eng_tkrec((uint32_t)(uintptr_t)self, ((volatile struct glr *)A4_GL_SCRATCH)->frames); }
#endif
#ifdef A4_HCREC
    {   /* bench (round 74, phone round 73: the news copter "farther and farther every time I hit the nitro"): every
         * render -- the frame, the camera mode (race+0x94), the camera's x y z (race+0x48 +0x10..), the player's x y z,
         * its boost countdown +AE0, its speed +7D0, its heading +678, the tick; and (round 74, the owner's photos: the
         * copter in the chase view, farther through a boost) race slot 10's x y z, type +C70, the car it follows +C40
         * (and whether that is the player), its state +C6C, timers +C44 / +C48, the eased offset +C60..+C68, its
         * height +C4C, its last place +0A8.. and velocity +010.., and the player's nitro +AD8 | boost chain +AE8 << 16: 32 words, a ring
         * of 64 at 0x5A2000 handed to a4_camp_emit; in the 3x build and the stock one alike. Never a phone build. */
        extern void a4_camp_emit(const void *);
        volatile uint32_t *rg = (volatile uint32_t *)0x005A2000u;
        const uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390u);
        const uint32_t pi = pl ? *(volatile uint32_t *)(pl + 0xCu) : 16u;
        const uint32_t pc = pi < 16u ? *(volatile uint32_t *)(race + 0x394u + 4u * pi) : 0u;
        const uint32_t i = rg[0] & 63u;
        volatile uint32_t *e = rg + 4u + 32u * i;
        e[0] = ((volatile struct glr *)A4_GL_SCRATCH)->frames; e[1] = *(volatile uint32_t *)(race + 0x94u);
        for (uint32_t k = 0; k < 3u; k++) e[2u + k] = *(volatile uint32_t *)(race + 0x48u + 0x10u + 4u * k);
        for (uint32_t k = 0; k < 3u; k++) e[5u + k] = pc ? *(volatile uint32_t *)(pc + 4u + 4u * k) : 0u;
        e[8] = pc ? *(volatile uint32_t *)(pc + 0xAE0u) : 0u; e[9] = pc ? *(volatile uint32_t *)(pc + 0x7D0u) : 0u;
        e[10] = pc ? *(volatile uint32_t *)(pc + 0x678u) : 0u; e[11] = a4_ntick();
        {   /* race slot 10 (police slot 2: the helicopter's in round 71): its x y z and type +C70 */
            const uint32_t h = *(volatile uint32_t *)(race + 0x394u + 4u * 10u);
            for (uint32_t k = 0; k < 3u; k++) e[12u + k] = h ? *(volatile uint32_t *)(h + 4u + 4u * k) : 0x80000000u;
            e[15] = h ? *(volatile uint32_t *)(h + 0xC70u) : 0xFFFFFFFFu;
            e[16] = h ? *(volatile uint32_t *)(h + 0xC40u) : 0u; e[17] = h && pc && e[16] == pc;
            e[18] = h ? *(volatile uint32_t *)(h + 0xC6Cu) : 0xFFFFFFFFu;
            e[19] = h ? *(volatile uint32_t *)(h + 0xC44u) : 0u; e[20] = h ? *(volatile uint32_t *)(h + 0xC48u) : 0u;
            for (uint32_t k = 0; k < 3u; k++) e[21u + k] = h ? *(volatile uint32_t *)(h + 0xC60u + 4u * k) : 0u;
            e[24] = h ? *(volatile uint32_t *)(h + 0xC4Cu) : 0u;
            e[25] = pc ? (*(volatile uint32_t *)(pc + 0xAD8u) & 0xFFFFu) | *(volatile uint32_t *)(pc + 0xAE8u) << 16 : 0u;  /* nitro amount | chain << 16 */
            for (uint32_t k = 0; k < 3u; k++) e[26u + k] = h ? *(volatile uint32_t *)(h + 0x0A8u + 4u * k) : 0u;
            for (uint32_t k = 0; k < 3u; k++) e[29u + k] = h ? *(volatile uint32_t *)(h + 0x010u + 4u * k) : 0u;
        }
        rg[0] = i + 1u;
        if (((i + 1u) & 63u) == 0u) a4_camp_emit((const void *)(rg + 4u));
    }
#endif
#if defined(A4_FRAMEMARK) || defined(A4_FRAMEREC)
    uint32_t mark_q16 = 0;   /* the speculation's fraction this render, bit 31 = computed */
#endif

#ifdef A4_HALFLOGIC
    {   volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
        if (!h[1]) {                 /* no whole step since the last render: skipped, its half-steps counted */
            if (pf[PF_FLAGS] & PFF_LOGIC) pf[PF_NSTEP] += pf[PF_LSTEP] & 0xFFu;
            pf[PF_FLAGS] &= ~PFF_LOGIC;
#ifdef A4_SLOWREC
            ((volatile uint32_t *)0x00455800u)[25]++;  /* a render skipped (no half-step since the last) */
#endif
            return 0; }
        h[1] = 0; }
#endif
    if (pf[PF_FLAGS] & PFF_LOGIC) {
        uint32_t t = a4_ntick() - pf[PF_MLOGIC], ns = pf[PF_LSTEP];
        uint32_t n = ns & 0xFFu, m = ns >> 8;
        pf[PF_FLAGS] &= ~PFF_LOGIC;
        if (t >= 500u) STEPB[14]++;                             /* a load inside the update */
        else {
            pf[PF_TLOGIC] += t; pf[PF_NSTEP] += n; pf[PF_NSPAN]++; pf[PF_TCAM] += pf[PF_SCAM];
            STEPB[0]++; STEPB[1] += n; STEPB[2] += t;
            if (t > STEPB[4]) STEPB[4] = t;
            STEPB[5] += m > n ? m - n : 0u;
#ifndef A4_HALFSPEC
            STEPB[3] += pf[PF_SCAM]; STEPB[6] += pf[PF_SMAIN]; STEPB[7] += pf[PF_NMAIN];
#endif
            STEPB[8u + (n > 5u ? 5u : n)]++;
            if (n == 1u) STEPB[16u + (t >= 44u ? 11u : t >> 2)]++;
        }
        STEPB[15] = 0x31505453u;                                /* 'STP1' */
    }
#ifdef A4_HALFSPEC
    /* Round 33: the speculative frame at the render, at the game time the update ran (round 32's
     * frames showed the game at half-step instants -- one, two or three half-steps a frame for
     * ~65 ms of real time each, unevenly: the phone's step block, n = 1 / 2 / 3+ in 39 / 52 /
     * 9% of renders). The state is the last whole step; the clock t (K+0x2C, what +15B1C
     * counted from) is past it by t mod 10667 plus a half-step if the last half-step was odd.
     * That fraction of a step (q16) is how far between the whole step and its prediction the
     * frame is drawn. The telemetry: header [63] (this window's ticks and longest run) and, per
     * segment, STEPB[3] the ticks, [6] the runs, [7] the longest run | runs of 8 ms or more << 16. */
#ifdef A4_ABCYCLE10
    if (A4_PERF[PF_MODE] & AB_HSPEC)
#endif
    {   uint32_t race = (uint32_t)(uintptr_t)self, ctx = *(volatile uint32_t *)(race + 0x38);
        uint32_t K = ctx ? *(volatile uint32_t *)(ctx + 0x1114) : 0;
        volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
        if (K && h[0]) {
            uint32_t t = ((volatile uint32_t *)K)[11];
            uint32_t q = (uint32_t)(((uint64_t)t * 0x312684D0u) >> 43);   /* t / 10667, exact below 2^31 */
            uint32_t ph = t - q * 10667u + (((h[0] - 1u) & 1u) ? 10667u : 0u);   /* 0 .. 21333 */
#ifdef A4_PACE
            ph = pace_ph(ph);                                                   /* round 59: for its display moment */
#endif
            uint32_t q16 = (uint32_t)(((uint64_t)ph * 201320u) >> 16);         /* ph * 65536 / 21334 */
#ifdef A4_SLOWMOQ
            {   /* round 41 (r40 on the phone: "the cars online lag during takedown cameras"):
                 * the logic half-step's period is the race's time scale times 10667 >> 8
                 * (+15B1C: [race+0x84C], 256 at normal speed, more in slow motion), not 10667.
                 * At 10667 in slow motion the fraction swept a whole step more than once per
                 * step: the cars drawn up to a step ahead, then back, then ahead again */
                uint32_t sc = *(volatile uint32_t *)(race + 0x84Cu);
                if (sc != 256u && sc > 0u && sc <= 0x4000u) {
                    uint32_t P = (sc * 10667u) >> 8, r = 0, D, f = 0;
                    for (int b = 31; b >= 0; b--) { r = (r << 1) | ((t >> b) & 1u); if (r >= P) r -= P; }   /* t mod P */
                    ph = r + (((h[0] - 1u) & 1u) ? P : 0u);   /* 0 .. 2P */
                    D = 2u * P;
                    for (int b = 0; b < 16; b++) { ph <<= 1; f <<= 1; if (ph >= D) { ph -= D; f |= 1u; } }   /* ph / 2P, 16 bits */
                    q16 = f;
#ifdef A4_SLOWREC
                    ((volatile uint32_t *)0x00455800u)[14] += 0x10000u;   /* high half: speculations in slow motion */
#endif
                }
            }
#endif
#if defined(A4_FRAMEMARK) || defined(A4_FRAMEREC)
            mark_q16 = q16 | 0x80000000u;
#endif
            if (q16 > 65535u) q16 = 65535u;
#if defined(A4_FRACPHYS)
            /* round 43: the cars moved by the game's own calls to the time this render is at
             * (q16 of the step past the whole step) and kept -- every frame the game's state at its
             * own moment, no prediction to take back. The traffic (moved once a step, +FB12 not
             * replayed) drawn q16 on and put back after. The render's own changes kept, as r41 */
            if (1) {
                uint32_t s0 = a4_ntick();
#ifdef A4_CARREC
                if (HP->committed == 0u) car_record(race, 2u);   /* bench: the state the whole step and its camera left */
#endif
#ifdef A4_KINEDRAW
                {   /* round 46: every frame drawn (the corrector needs each one), at its own q16 */
                    uint32_t f = q16 > HP->committed ? q16 - HP->committed : 0u, first = HP->committed == 0u;
#ifdef A4_SCRIPTHOLD
                    {   /* round 49: a scripted camera (the crash 0x18 and the race's other event cameras,
                         * +554C/+57AC's keyframe paths and their kin) turns where no step's change can say,
                         * and the frames drew it back and forth (the crash: 3-5 reversals in ~45 frames on
                         * the bench after A4_CAMALL, 13 before). In those, the frame is the game's step --
                         * the camera and every car as it left them -- as round 40's A4_SPECSCRIPTHOLD did */
                        uint32_t cmode = HP_CAMMODE(race);
                        HP->hold = cmode == 0x14u || (cmode >= 0x17u && cmode <= 0x1Du);
#ifdef A4_BENCH_HOLDTEST
                        HP->hold |= ((a4_ntick() / 1000u) % 10u) >= 7u;   /* bench: the hold forced 3 s in 10, to test it */
#endif
                    }
#endif
                    hp_sub(race, f, first);
#ifdef A4_CARREC
                    if (first) {   /* bench: the corrections the step's first frame made, 'CRKD' */
                        uint32_t pl = *(volatile uint32_t *)(race + 0x390), pidx = pl ? *(volatile uint32_t *)(pl + 0xC) : 99u;
                        uint32_t pcar = pidx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * pidx) : 0;
                        uint32_t pi = pcar ? hp_idx(pcar) : HP_CARS;
                        volatile uint32_t q[8];
                        q[0] = 0x444B5243u; q[1] = ((volatile uint32_t *)A4_GL_CREC)[1]; q[2] = HP->kn; q[3] = HP->kbig; q[4] = HP->kcut;
                        q[5] = pi < HP_CARS ? (uint32_t)HP->kE[pi][0] : 0; q[6] = pi < HP_CARS ? (uint32_t)HP->kE[pi][2] : 0;
                        q[7] = (uint32_t)HP->cE[3];
                        a4_rec_emit2((const void *)q, (const void *)A4_GL_HP, (const void *)race);
                    }
#ifdef A4_YREC
                    /* bench (engine map, after round 47 on the phone: cars fly off and snap back): every
                     * car as this frame draws it, with the step's own values beside it -- 'FRKD', the
                     * step, q16 | car slot << 24 | first << 31, the step's y, +0D0, x, z, heading */
                    {   /* and the camera as this frame draws it: 'FRKC', the step, q16 | first << 31, the camera
                         * mode, the slow-motion scale race+0x84C (256 normal), the race's own step race+0x30;
                         * the player car and the race object (camera +0x48..) beside it */
                        uint32_t pl = *(volatile uint32_t *)(race + 0x390), pidx = pl ? *(volatile uint32_t *)(pl + 0xC) : 99u;
                        uint32_t pcar = pidx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * pidx) : 0;
                        volatile uint32_t q[8];
                        q[0] = 0x434B5246u; q[1] = ((volatile uint32_t *)A4_GL_CREC)[1];
                        q[2] = (q16 & 0xFFFFFFu) | (first << 31); q[3] = HP_CAMMODE(race);
                        q[4] = *(volatile uint32_t *)(race + 0x84Cu); q[5] = *(volatile uint32_t *)(race + 0x30u);
                        q[6] = HP->wstep; q[7] = pcar;
                        if (pcar) a4_rec_emit2((const void *)q, (const void *)pcar, (const void *)race);
                    }
                    for (uint32_t ci = 0; ci < HP_CARS; ci++) {
                        if (!HP->car[ci] || !HP->disp[ci]) continue;
                        volatile uint32_t q[8];
                        q[0] = 0x444B5246u; q[1] = ((volatile uint32_t *)A4_GL_CREC)[1];
                        q[2] = (q16 & 0xFFFFFFu) | (ci << 24) | (first << 31);
                        q[3] = (uint32_t)HP->yW[ci]; q[4] = (uint32_t)HP->dW[ci]; q[5] = (uint32_t)HP->xW[ci];
                        q[6] = (uint32_t)HP->zW[ci]; q[7] = (uint32_t)HP->hW[ci];
                        a4_rec_emit2((const void *)q, (const void *)HP->car[ci], (const void *)race);
                    }
#endif
#endif
                    HP->committed += f; if (!HP->committed) HP->committed = 1u;   /* the step's first frame done */
                    hp_tsnap(race, q16);
#if defined(A4_YREC) && defined(A4_SPECTRAFFIC)
                    {   /* bench (r49 on the phone: traffic "passed through", no hit): every traffic car near
                         * the player as this frame draws it, with the game's own position beside it --
                         * 'FRKT', the step, q16 | slot << 24 | first << 31, drawn x, z, the step's x, z,
                         * the drawn heading +11C (the game's: the snapshot when the frame moved it) */
                        volatile uint32_t *sp = (volatile uint32_t *)A4_GL_SPEC;
                        uint32_t arr = sp[26] ? sp[26] : sp[27];
                        uint32_t pl = *(volatile uint32_t *)(race + 0x390), pidx = pl ? *(volatile uint32_t *)(pl + 0xC) : 99u;
                        uint32_t pcar = pidx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * pidx) : 0;
                        for (uint32_t i = 0; arr && pcar && i < TRAF_N; i++) {
                            const volatile int32_t *c = (const volatile int32_t *)(arr + i * TRAF_CARSZ);
                            const volatile int32_t *s = sp[26] ? (const volatile int32_t *)(A4_GL_TSNAP + i * TRAF_CARSZ) : c;
                            const volatile int32_t *pc = (const volatile int32_t *)pcar;
                            if (iabs32(c[1] - pc[1]) > 4000 || iabs32(c[3] - pc[3]) > 4000) continue;
                            volatile uint32_t q[8];
                            q[0] = 0x544B5246u; q[1] = ((volatile uint32_t *)A4_GL_CREC)[1];
                            q[2] = (q16 & 0xFFFFFFu) | (i << 24) | (first << 31);
                            q[3] = (uint32_t)c[1]; q[4] = (uint32_t)c[3]; q[5] = (uint32_t)s[1]; q[6] = (uint32_t)s[3];
                            q[7] = (uint32_t)c[0x11Cu / 4u];
                            a4_rec_emit2((const void *)q, (const void *)c, (const void *)race);
                        }
                    }
#endif
                    if (!first) kd_snapall(race);
                }
#else
                if (q16 > HP->committed + 256u) { hp_sub(race, q16 - HP->committed, HP->committed == 0u); HP->committed = q16; }
                hp_tsnap(race, HP->committed);
#endif
#elif defined(A4_HALFPHYS)
            /* every half-step is the game's own state: drawn as it is. After an odd half-step the
             * render's own once-a-step changes are undone (and the traffic, moved once a step,
             * drawn half a step on) */
            (void)q16;
#if defined(A4_FRAMEMARK) || defined(A4_FRAMEREC)
            mark_q16 = (HP->odd ? 32768u : 0u) | 0x80000000u;
#endif
            if (HP->odd) {
                hp_snap(race);
#elif defined(A4_INTERP)
            if (1) {                 /* every frame: at q 0 it shows the step before, not this one */
#else
            if (q16 >= 2048u) {      /* under 1/32 of a step (2.7 ms): the whole step as it is */
#endif
#if defined(A4_FRACPHYS)
#elif !defined(A4_HALFPHYS)
                uint32_t s0 = a4_ntick();
                spec_run(race, q16);
                ((volatile uint32_t *)A4_GL_SPEC)[20] = h[5] ? 1u : 0u;   /* the first render since a whole step keeps its own changes */
#else
                uint32_t s0 = a4_ntick();
#endif
                uint32_t dt = a4_ntick() - s0;
                A4_PERF[PF_TSPEC] += dt; if (dt > A4_PERF[PF_MSPEC]) A4_PERF[PF_MSPEC] = dt;
                STEPB[3] += dt; STEPB[6]++;
                if (dt > (STEPB[7] & 0xFFFFu)) STEPB[7] = (STEPB[7] & 0xFFFF0000u) | (dt > 0xFFFFu ? 0xFFFFu : dt);
                if (dt >= 8u) STEPB[7] += 0x10000u;
            }
        }
    }
#endif
    /* the render call itself, and its part before the first triangle (the game's own
     * transforms and sort, which the 3D pass timer -- first triangle to composite -- misses) */
    uint32_t t0 = a4_ntick();
#ifdef A4_CLOSECAM
    /* bench (round 33, the owner's crash photos: the car in pieces in the close crash camera,
     * green off): the camera pulled to 1/A4_CLOSECAM of its distance from the player car for
     * the render and put back after, so a check build's same-frame captures (software against
     * GPU) show what a camera that close does to the GPU picture */
    int32_t cc_save[3]; uint32_t cc_on = 0;
    {   uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        uint32_t car = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
        if (car) {
            volatile int32_t *cm = (volatile int32_t *)race;
            const volatile int32_t *c = (const volatile int32_t *)car;
            for (int i = 0; i < 3; i++) {
                cc_save[i] = cm[0x58 / 4 + i];
                cm[0x58 / 4 + i] = c[1 + i] + (cm[0x58 / 4 + i] - c[1 + i]) / (A4_CLOSECAM);
            }
            cc_on = 1;
        }
    }
#endif
#ifdef A4_RENDGATE
    ((volatile uint32_t *)0x00447000u)[31] = 1;     /* bench: EKA2L1_WATCHGATE=44707C -- what the render reads */
#endif
#ifdef A4_FRAMEMARK
    {   volatile uint32_t *c = (volatile uint32_t *)self;
        volatile uint32_t *h = (volatile uint32_t *)A4_GL_HSTEP;
        uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        volatile uint32_t *car = idx < 16u ? *(volatile uint32_t *volatile *)(race + 0x394 + 4u * idx) : 0;
        /* round 40: r3 = the camera's yaw (12 bits) | the speculation's fraction q16 >> 4
         * (12 bits) << 12 | HSTEP[5] (renders since the last whole step... as counted) << 24;
         * the car mark: x, z, its heading (+0x678), and the real time (a4_ntick, 1 ms) */
        a4_render_mark(c[0x58u / 4u], c[0x5Cu / 4u], c[0x60u / 4u],
                       (c[0x68u / 4u] & 0xFFFu) | ((mark_q16 >> 4) & 0xFFFu) << 12 | (mark_q16 >> 31) << 31 | (h[5] & 0x7Fu) << 24);
        a4_render_mark2(car ? car[1] : 0, car ? car[3] : 0, car ? car[0x678u / 4u] : 0, a4_ntick());
        a4_render_mark3(c[0x64u / 4u], c[0x6Cu / 4u], c[0x70u / 4u], c[0x68u / 4u]);
#ifdef A4_SPECTRAFFIC
        {   volatile uint32_t *sp = (volatile uint32_t *)A4_GL_SPEC;
            if (sp[27]) for (uint32_t i = 0; i < TRAF_N; i++) {
                const volatile int32_t *tc = (const volatile int32_t *)(sp[27] + i * TRAF_CARSZ);
                const volatile int32_t *tp = (const volatile int32_t *)(A4_GL_TPREV + i * TRAF_CARSZ);
                if (tc[1] != tp[1] || tc[3] != tp[3]) { a4_traf_mark(i, (uint32_t)tc[1], (uint32_t)tc[3], a4_ntick()); break; }
            }
        }
#endif
    }
#endif
#ifdef A4_PROFSEG
    {   /* bench (round 86, Montmartre): a profile gate by the camera's track segment (race+0x70) -- a4_pg_on at a
         * render inside [A4_PROFSEG, A4_PROFSEG_HI], a4_pg_off at one outside: EKA2L1_PCPROF_ON / _OFF at their
         * addresses profile whole frames in that stretch */
        const uint32_t sg = ((const volatile uint32_t *)self)[0x70u / 4u] & 0xFFFu;
        if (sg >= (A4_PROFSEG) && sg <= (A4_PROFSEG_HI)) a4_pg_on(); else a4_pg_off();
    }
#endif
#ifdef A4_FRAMEREC
    {   /* round 41: the frame record (see A4_GL_FREC) -- this render's entry */
        volatile uint32_t *F = (volatile uint32_t *)A4_GL_FREC, *c = (volatile uint32_t *)self;
        uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        volatile uint32_t *car = idx < 16u ? *(volatile uint32_t *volatile *)(race + 0x394 + 4u * idx) : 0;
        if (F[0] != 0x31435246u) { F[0] = 0x31435246u; F[1] = 0; F[2] = 0; F[3] = 0; }   /* 'FRC1' */
        volatile uint32_t *e = F + 4u + (F[1] % FREC_N) * 8u;
        e[0] = a4_ntick(); e[1] = 0;
#ifdef A4_FRC4
        a4_frc4_mark(e[0]);                         /* round 87: the render before, closed at this one's tick */
#endif
#ifdef A4_ENG3
        /* round 72 (phone round 71b, "the scenery keeps disappearing"): with no speculation (A4_ENG3) the fraction's
         * bits carry the camera's track segment (race+0x70, 12 bits) | its direction word set << 12 | the scenery
         * objects the GPU took in this render (7 bits, saturated: filled in after the render, A4_DROPHOLD's block)
         * << 13 -- the camera mode << 20 as before; bit 31 clear */
        (void)mark_q16;
        e[2] = (c[0x70u / 4u] & 0xFFFu) | (c[0x74u / 4u] ? 1u << 12 : 0u) | (c[0x94u / 4u] & 0xFFu) << 20
             | (*(volatile uint32_t *)0x0045D00Cu & 7u) << 28;   /* the engine's substep (ENG->sub, 0-5) */
#else
        e[2] = mark_q16 | (c[0x94u / 4u] & 0xFFu) << 20;   /* q16, the camera mode, bit 31 = a fraction computed */
#endif
        e[3] = car ? car[1] : 0; e[4] = car ? car[3] : 0;
        e[5] = (car ? car[0x678u / 4u] & 0xFFFFu : 0u) | (c[0x68u / 4u] & 0xFFFFu) << 16;
        e[6] = c[0x58u / 4u]; e[7] = c[0x60u / 4u];
#ifdef A4_CAMREC
        /* bench (round 77, the turn's end): in place of the camera's x and z, the chase yaw's own terms -- race+0xE4
         * and the sway race+0x104 (+4B40), with the car's byte +824 (the sway's switch) in [7]'s top byte */
        e[6] = c[0xE4u / 4u]; e[7] = (c[0x104u / 4u] & 0x00FFFFFFu) | (car ? (uint32_t)*(volatile uint8_t *)((uintptr_t)car + 0x824u) << 24 : 0u);
#endif
#ifdef A4_GL_FREC2
        {
            volatile uint32_t *F2 = (volatile uint32_t *)A4_GL_FREC2;
            if (F2[0] != 0x32435246u) { F2[0] = 0x32435246u; F2[1] = 0; }   /* 'FRC2' */
            volatile uint32_t *e2 = F2 + 4u + (F2[1] % FREC2_N) * 4u;
            uint32_t pi = HP_CARS;   /* a lookup only: hp_idx would register a car it does not know */
            for (uint32_t k = 0; car && k < HP_CARS; k++) if (HP->car[k] == (uint32_t)(uintptr_t)car) { pi = k; break; }
            int32_t dy = car ? (int32_t)car[2] : 0, sy = dy, sd = car ? (int32_t)car[0xD0u / 4u] : 0, ex = 0, ez = 0;
            if (pi < HP_CARS && HP->disp[pi]) {
                sy = HP->yW[pi]; sd = HP->dW[pi];
                ex = HP->xW[pi] - (int32_t)car[1]; ez = HP->zW[pi] - (int32_t)car[3];
            }
            e2[0] = e[0];
            e2[1] = ((uint32_t)dy & 0xFFFFu) | (c[0x5Cu / 4u] & 0xFFFFu) << 16;
            e2[2] = ((uint32_t)sy & 0xFFFFu) | ((uint32_t)sd & 0xFFFFu) << 16;
            e2[3] = ((uint32_t)ex & 0xFFFFu) | ((uint32_t)ez & 0xFFFFu) << 16;
            F2[1]++;
        }
#endif
        F[1]++;
#ifdef A4_FRC3
        {   /* round 76: FRC3's entry for this render (A4_GL_FREC3), its car words now; filled and counted after it */
            extern void a4_eng_frc3(uint32_t race, volatile uint32_t *e);
            extern void a4_frc3_pre(void);
            volatile uint32_t *F3 = (volatile uint32_t *)A4_GL_FREC3;
            if (F3[0] != 0x33435246u) { F3[0] = 0x33435246u; F3[1] = 0; F3[2] = FREC3_W; F3[3] = FREC3_N; }   /* 'FRC3' */
            volatile uint32_t *e3 = F3 + 4u + (F3[1] % FREC3_N) * FREC3_W;
            e3[0] = e[0];
            for (uint32_t k = 16u; k < FREC3_W; k++) e3[k] = 0u;
#ifdef A4_BENCH_AUTOMARK
            {   /* bench (round 76): a mark asked for at the 40th render of a crash / takedown (0x18) or news (0x2A) camera,
                 * as the owner would press C -- the marks checked in the states the phone round is for. Never a phone
                 * build. The sprite list's word 6: the camera mode | its renders << 8 */
                volatile uint32_t *L = (volatile uint32_t *)A4_GL_SPL;
                const uint32_t cmo = *(volatile uint32_t *)(race + 0x94u) & 0xFFu;
                if ((L[6] & 0xFFu) != cmo) L[6] = cmo;
                else if (cmo == 0x18u || cmo == 0x2Au) {
                    if ((L[6] >> 8) == 40u) {
                        ((volatile uint32_t *)A4_MARK_STATE)[16] = a4_ntick();   /* as a4_key_down stamps a press */
                        (*(volatile uint32_t *)A4_MARK_STATE)++;
                    }
                    L[6] += 256u;
                }
            }
#endif
            a4_eng_frc3(race, e3);
            a4_frc3_pre();
        }
#endif
    }
#endif
    int r = a4_gcall1(GAMEFN(a4_steprend), (uint32_t)(uintptr_t)self);   /* the render: span trampolines inside */
#ifdef A4_FRC3
    {   extern void a4_frc3_post(volatile uint32_t *e3);
        extern void a4_eng_frc3_post(uint32_t race, volatile uint32_t *e);
        volatile uint32_t *F3 = (volatile uint32_t *)A4_GL_FREC3;
        if (F3[0] == 0x33435246u) {
            volatile uint32_t *e3 = F3 + 4u + (F3[1] % FREC3_N) * FREC3_W;
            a4_eng_frc3_post((uint32_t)(uintptr_t)self, e3);   /* the axes the render drew the cars with */
            a4_frc3_post(e3);
            F3[1]++;
        }
    }
#endif
#ifdef A4_DROPHOLD
    {   /* a render that draws nothing is a frame too; and where the camera stood from the
         * player car as it drew (after the speculation moved both): a camera cut changes
         * that, the empty render does not (r37o: steady to ~15 units a render through it) */
        volatile struct glr *g = (volatile struct glr *)A4_GL_SCRATCH;
        uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        const volatile int32_t *car = idx < 16u ? *(const volatile int32_t *volatile *)(race + 0x394 + 4u * idx) : 0;
        const volatile int32_t *cm = (const volatile int32_t *)race;
        g->rendered = 1;
        g->camok = car != 0;
#if defined(A4_FRAMEREC) && defined(A4_ENG3) && defined(A4_GPUOBJ)
        {   /* round 72: the objects taken in this render, into its frame record entry (written before the render) */
            extern uint32_t a4_gobj_now(uint32_t frames);
            volatile uint32_t *F = (volatile uint32_t *)A4_GL_FREC;
            if (F[0] == 0x31435246u && F[1]) {
                volatile uint32_t *e = F + 4u + ((F[1] - 1u) % FREC_N) * 8u;
                const uint32_t on = a4_gobj_now(g->frames);
                e[2] = (e[2] & ~(0x7Fu << 13)) | (on > 127u ? 127u : on) << 13;
            }
        }
#endif
        /* round 71: the camera's track segment (cam+0x28, race+0x70) and its direction word (cam+0x2C, race+0x74: the
         * render's segment window +C9B0 runs ahead of the segment when 0, behind it otherwise -- the scenery objects
         * +CF6E draws are that window's) as it drew, and the engine's last substep, for the drop record */
        g->chaseavg[2] = (cm[0x70 / 4] & 0xFFF) | (cm[0x74 / 4] ? 1 << 12 : 0)
#ifdef A4_ENG3
                         | (int32_t)((*(volatile uint32_t *)0x0045D00Cu > 3u ? 3u : *(volatile uint32_t *)0x0045D00Cu) << 13)
#endif
                         ;
#ifdef A4_SEGREC
        {   /* bench (round 71, the vanishing scenery): every race render -- a ring of 256 x 8 words at 0x5A2000 (A4_SCRATCH_SIZE
             * >= 0x1A6000) handed to a4_camp_emit when it wraps: frame, segment, direction, the engine's substep count,
             * the objects taken this frame, the camera x z and yaw, the player car x z */
            extern void a4_camp_emit(const void *);
            extern uint32_t a4_gobj_now(uint32_t frames);
            volatile uint32_t *rg = (volatile uint32_t *)0x005A2000u;
            uint32_t i = rg[0] & 255u;
            volatile uint32_t *e = rg + 4u + 8u * i;
            e[0] = g->frames; e[1] = (uint32_t)cm[0x70 / 4] | (uint32_t)cm[0x74 / 4] << 16;
            e[2] = *(volatile uint32_t *)0x0045D008u;
            e[3] = a4_gobj_now(g->frames) | (uint32_t)cm[0x84C / 4] << 16;   /* | the slow-motion scale (256 normal) */
            e[4] = (uint32_t)cm[0x58 / 4]; e[5] = (uint32_t)cm[0x60 / 4]; e[6] = (uint32_t)cm[0x68 / 4];
            e[7] = car ? ((uint32_t)car[1] & 0xFFFFu) | (uint32_t)car[3] << 16 : 0u;
            rg[0] = i + 1u;
            if (((i + 1u) & 255u) == 0u) a4_camp_emit((const void *)(rg + 4u));
        }
#endif
        if (car) for (int i = 0; i < 3; i++) g->camoff[i] = cm[0x58 / 4 + i] - car[1 + i];
        if (car) {   /* the running average of the offset's distance on the ground and height -- what does
                      * not turn with the car (r40cf: the world-frame offset turns in every bend, and the
                      * chase test failed there) -- the player's chase camera, whatever the car or view */
            int32_t v[2] = { (int32_t)isqrt64((int64_t)g->camoff[0] * g->camoff[0] + (int64_t)g->camoff[2] * g->camoff[2]), g->camoff[1] };
            if (!g->chaseinit) { g->chaseavg[0] = v[0] * 16; g->chaseavg[1] = v[1] * 16; g->chaseinit = 1; }
            else {   /* quickly while near it (within 64), slowly (1/256) while off it: a long crash
                      * camera does not drag it away, a view the player switches to for good does */
                uint32_t near = 1;
                for (int i = 0; i < 2; i++) { int32_t d = v[i] - g->chaseavg[i] / 16; if (d > 64 || d < -64) near = 0; }
                for (int i = 0; i < 2; i++)
                    g->chaseavg[i] += near ? v[i] - g->chaseavg[i] / 16 : (v[i] * 16 - g->chaseavg[i]) / 256;
            }
        }
    }
#endif
#ifdef A4_SLOWREC
    ((volatile uint32_t *)0x00455800u)[24]++; ((volatile uint32_t *)0x00455800u)[19] = 1;   /* renders; one since the last present */
#endif
#ifdef A4_CLOSECAM
    if (cc_on) { volatile int32_t *cm = (volatile int32_t *)self; for (int i = 0; i < 3; i++) cm[0x58 / 4 + i] = cc_save[i]; }
#endif
#ifdef A4_RENDGATE
    ((volatile uint32_t *)0x00447000u)[31] = 0;
#endif
#if defined(A4_CARREC) && defined(A4_RENDREC)
    {   /* bench: after each render, the mesh context ('CRNC') and the player car ('CRNP'), with
         * the half-step count, through the recorder's emitter */
        volatile uint32_t *q = (volatile uint32_t *)(A4_GL_CREC + 0x20u);
        uint32_t race = (uint32_t)(uintptr_t)self, pl = *(volatile uint32_t *)(race + 0x390);
        uint32_t idx = pl ? *(volatile uint32_t *)(pl + 0xC) : 0;
        uint32_t car = idx < 16u ? *(volatile uint32_t *)(race + 0x394 + 4u * idx) : 0;
        uint32_t cam = MESH->cam;
#ifdef A4_HALFLOGIC
        uint32_t hs = ((volatile uint32_t *)A4_GL_HSTEP)[0];
#else
        uint32_t hs = 0;
#endif
        q[0] = 0x434E5243u; q[1] = hs; q[2] = cam; q[3] = car; q[4] = q[5] = q[6] = q[7] = 0;
        if (cam) a4_rec_emit((const void *)q, (const void *)cam);
        q[0] = 0x504E5243u;
        if (car) a4_rec_emit((const void *)q, (const void *)car);
        q[0] = 0x524E5243u;          /* 'CRNR': the race object and its context */
        a4_rec_emit3((const void *)q, (const void *)race, (const void *)*(volatile uint32_t *)(race + 0x38));
#ifdef A4_HALFSPEC
        /* round 31 phone follow-up: 'CRNS' the step's call log (HSTEP + HCALL) and the
         * speculation's header (which cars it saved), 'CRNA' every car slot (race+0x394, 15):
         * each car's own split on the speculative frames, not only the player's */
        q[0] = 0x534E5243u;
        a4_rec_emit3((const void *)q, (const void *)A4_GL_HSTEP, (const void *)A4_GL_SPEC);
        for (uint32_t i = 0; i < 15u; i++) {
            uint32_t c = *(volatile uint32_t *)(race + 0x394 + 4u * i);
            if (!c) continue;
            q[0] = 0x414E5243u; q[2] = i; q[3] = c;
            a4_rec_emit((const void *)q, (const void *)c);
        }
#endif
    }
#endif
#ifdef A4_HALFSPEC
    /* the speculative state has been drawn: put everything back now, before the next race
     * update's own bookkeeping runs (+15B1C writes the last time to race+0x44; restored at the
     * next even half-step instead, that time went back and the steps were counted twice) */
    {   volatile uint32_t *sp = (volatile uint32_t *)A4_GL_SPEC;
        if (!sp[1] || sp[20]) ((volatile uint32_t *)A4_GL_HSTEP)[5] = 0;   /* this render's own changes stood */
    }
    spec_restore();
#endif
    uint32_t t1 = a4_ntick(), pre = pf[PF_MFIRST] - t0;
    if (t1 - t0 < 500u) {
        STEPB[28] += t1 - t0; STEPB[30]++;
        if (pre <= t1 - t0) STEPB[29] += pre;                   /* MFIRST set inside this call */
        else STEPB[31]++;                                       /* a render with no triangle */
    }
    return r;
}
#endif

static inline uint32_t thint_of(uint32_t key, uint32_t tabk, uint32_t src)
{
    return ((key >> 2) ^ (key >> 12) ^ (tabk >> 4) ^ (src >> 3) ^ (src >> 13)) & (THINT_N - 1u);
}

#ifdef A4_REORDER
/* The batch reorder (round 18). A GL draw call costs ~32 us on the N95 whatever it draws
 * (round 16's windows: batch draw against calls and triangles), and the game changes
 * texture every ~4 triangles. A triangle may be drawn earlier than its turn, joining an
 * earlier run of its own texture and kind, when its screen box misses every run it moves
 * past: triangles that share no pixel draw the same pixels in either order, depth and
 * blending included, so the image is the same. Each triangle's box (int16 x0 y0 x1 y1,
 * one pixel of slack for the fill rule, clamped to the viewport) is kept beside the batch;
 * batch_draw groups, copies the vertices into run order and draws a call a run. Bench
 * census (A4_SEQDUMP, 80 race frames): 345 calls a frame -> 210. */
#define A4_GL_TBOX 0x00414000u
struct reo { int32_t pos[3u * MAXT * POSC]; int32_t uv[3u * MAXT * UVC]; uint32_t key[MAXT];
             int16_t box[MAXT * 4u]; uint16_t head[MAXT], tail[MAXT], cnt[MAXT], next[MAXT]; };
#define A4_GL_REO 0x00415000u
#define RO ((struct reo *)A4_GL_REO)
#ifndef A4_HPERSP
#error "A4_REORDER copies HPERSP vertices (int32 x4)"
#endif
_Static_assert(A4_GL_TBOX + 8u * MAXT <= A4_GL_REO, "triangle boxes past the reorder");
_Static_assert(A4_GL_REO + sizeof(struct reo) <= 0x00420800u, "reorder past the texture hints");
_Static_assert(VP_H % 24 == 0 && 24u * VP_W * 4u <= sizeof(((struct reo *)0)->pos) + sizeof(((struct reo *)0)->uv), "24-row strips fit the reorder's arrays");
_Static_assert((A4_GL_POS & 7u) == 0 && (A4_GL_UV & 7u) == 0 && (A4_GL_REO & 7u) == 0
               && ((3u * MAXT * POSC * 4u) & 7u) == 0, "the grouping copies doublewords");
#ifndef REO_SCAN
#define REO_SCAN 32u             /* runs a triangle may look back over (bench: 32 ~ unlimited) */
#endif
#ifdef A4_PROFSYM
#define PROF_NI __attribute__((noinline))     /* bench (round 88): the per-triangle path's parts as their own symbols */
#else
#define PROF_NI
#endif
static inline void tbox_calc(int16_t *b, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    x0 -= 1; y0 -= 1; x1 += 1; y1 += 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > VP_W - 1) x1 = VP_W - 1;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
    if (x0 > x1 || y0 > y1) { x0 = y0 = 0x7FFF; x1 = y1 = -0x8000; }   /* off screen: misses all */
    b[0] = (int16_t)x0; b[1] = (int16_t)y0; b[2] = (int16_t)x1; b[3] = (int16_t)y1;
}
static void tbox_set(uint32_t n, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    tbox_calc((int16_t *)A4_GL_TBOX + n * 4u, x0, y0, x1, y1);
}
#endif

#ifdef A4_SEQDUMP
/* Bench diagnostic: every triangle a frame puts into the batch, in order, as 4 words --
 * TEXID, x0 | y0 << 16, x1 | y1 << 16 (its screen bounding box, clamped), and
 * inrange | (w << 1) | (h << 12) (inrange: every texcoord inside [0, 1], so the texture
 * could sit in an atlas; w, h its size) -- into a frame buffer at 0x423010; at the frame's
 * flush it is copied to the completed buffer at 0x42F010 under a sequence number for
 * EKA2L1_MEMSNAP (0x423000: [0] seq, 0 while the copy runs; [1] triangles; [2] the
 * running count). Needs A4_SCRATCH_SIZE=0x3B000 (the scratch then ends at 0x43C000). */
#define SEQ_HDR  ((volatile uint32_t *)0x00423000u)
#define SEQ_CUR  ((uint32_t *)0x00423010u)
#define SEQ_DONE ((uint32_t *)0x0042F010u)
#define SEQ_MAX  3072u
static void seq_add(uint32_t id, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t info)
{
    uint32_t n = SEQ_HDR[2];
    if (n >= SEQ_MAX) return;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > VP_W - 1) x1 = VP_W - 1; if (y1 > VP_H - 1) y1 = VP_H - 1;
    uint32_t *e = SEQ_CUR + n * 4u;
    e[0] = id; e[1] = (uint32_t)(x0 & 0xFFFF) | ((uint32_t)y0 << 16);
    e[2] = (uint32_t)(x1 & 0xFFFF) | ((uint32_t)y1 << 16); e[3] = info;
    SEQ_HDR[2] = n + 1u;
}
static void seq_frame_done(void)
{
    uint32_t n = SEQ_HDR[2], seq = SEQ_HDR[3] + 1u;
    SEQ_HDR[0] = 0;
    for (uint32_t k = 0; k < n * 4u; k++) SEQ_DONE[k] = SEQ_CUR[k];
    SEQ_HDR[1] = n; SEQ_HDR[3] = seq; SEQ_HDR[0] = seq; SEQ_HDR[2] = 0;
}
#endif

/* 16 texels spread over the texture, and its size: a texture loaded where another was
 * differs here (one changed in place since round 10's probe found none in a race). 64
 * until round 18: each is a likely cache miss, once a present for every texture used. */
static uint32_t tex_hash(const uint16_t *px, uint32_t n, uint32_t seed)
{
    uint32_t h = 0x811C9DC5u ^ seed ^ n, step = n >> 4;
    if (!step) step = 1;
    for (uint32_t k = 0; k < n; k += step) h = (h ^ px[k]) * 16777619u;
    return h;
}


/* Mode 1 of the default span (0x33964 with ctx[0x64] == 1: the 0x104000 class, ~15% of
 * calls). Per texel: T = tex[i] (0 = transparent); M = map2[i] (ctx[0x5c], the texture's
 * own layout); if M, the texel is T plus a quarter of table[M] (ctx[0x60], 16-bit colours),
 * summed with the span's own carry trick (0x33a3c). A function of texture space alone, so
 * it is baked into the GL texture. A black base whose lit parts come from the table is why
 * the speed-camera signs drew as black boxes (round 10); the table can change between
 * frames (a speed display), so each present the table entries the texture uses are hashed
 * and a change re-bakes it. */
#ifndef M1_BIG
#define M1_BIG 16384u            /* texels: a mode-1 texture this big re-bakes at most ... */
#endif
#ifndef M1_BIG_EVERY
#define M1_BIG_EVERY 8u          /* ... every this many presents (~3 a second in a race) */
#endif
static inline uint16_t m1_texel(uint32_t T, uint32_t M, const uint16_t *tab)
{
    if (!M) return (uint16_t)T;
    uint32_t q = tab[M];
    q = (((q & 0xF7DEu) >> 1) & 0xF7DEu) >> 1;
    uint32_t sum = T + q;
    uint32_t cy = (T ^ sum ^ q) & 0x10820u;
    return (uint16_t)((cy - (cy >> 4)) | sum);
}

/* the table the span would use: ctx[0x60], moved on 80 bytes a pixel of width when the
 * frame is not wider than tall (0x339ec; the 320x240 race frame is not moved) */
static const uint16_t *m1_table(const uint32_t *gctx)
{
    const uint32_t *base = (const uint32_t *)((uintptr_t)gctx + 0x40100u);
    uint32_t fw = *(const uint32_t *)base[0x10 / 4], fh = *(const uint32_t *)base[0x14 / 4];
    uintptr_t t = gctx[0x60 / 4];
    if (fw <= fh) t += fw * 80u;
    return (const uint16_t *)t;
}

/* Hash of what a mode-1 bake read from the table, plus the map's address: every table[M]
 * for M in [lo, hi] when that range is small, else 64 texels' worth. The table's own
 * address is left out -- contents decide, so a table that moves buffer unchanged does not
 * re-bake. */
static uint32_t m1_sig(const uint16_t *map2, const uint16_t *tab, uint32_t lohi, uint32_t n)
{
    uint32_t c = 0x811C9DC5u ^ (uint32_t)(uintptr_t)map2;
    uint32_t lo = lohi & 0xFFFFu, hi = lohi >> 16;
    if (lo > hi) return c;                          /* no M at all: nothing to track */
    if (hi - lo <= 1024u) {
        for (uint32_t m = lo; m <= hi; m++) c = (c ^ tab[m]) * 16777619u;
    } else {
        uint32_t step = n >> 6; if (!step) step = 1;
        for (uint32_t k = 0; k < n; k += step) c = (c ^ tab[map2[k]]) * 16777619u;
    }
    return c;
}

/* Upload texture ts into GL texture id (bound here). tr: 5551 with alpha 0 on the zero
 * texels (else 565); alloc: (re)specify the level first. map2/tab non-null: the mode-1
 * bake. Converted in row strips through the readback scratch (free here: composite_prev
 * ran at the frame's first triangle). Returns the [lo, hi] range of M seen (lo > hi when
 * none). No integer divide: the freestanding blob has no __aeabi_uidiv. */
static uint32_t tex_upload(uint32_t id, const uint32_t *ts, uint32_t tr, int alloc,
                           const uint16_t *map2, const uint16_t *tab)
{
    uint32_t w = ts[1] + 1, h = ts[2] + 1;
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    uint32_t lo = 0xFFFFu, hi = 0;
    gl_bindtex(GL_TEXTURE_2D, id);
    uint32_t fmt = tr ? GL_RGBA : GL_RGB, typ = tr ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_SHORT_5_6_5;
    if (!tr && !map2) {                             /* plain opaque: straight from the game */
        gl_teximage(GL_TEXTURE_2D, 0, (int)fmt, (int)w, (int)h, 0, fmt, typ, px16);
        return 1;                                   /* lo > hi */
    }
    if (alloc) gl_teximage(GL_TEXTURE_2D, 0, (int)fmt, (int)w, (int)h, 0, fmt, typ, 0);
    uint16_t *conv = (uint16_t *)A4_GL_READBUF;   /* 0x403000..0x408000 = 10240 u16 */
#ifdef A4_M1MAPCEN
    if (map2 && w * h >= 16384u) {
        /* bench (round 88, the owner: the reflection "the stock way or remade to mimic it"): is the map smooth enough
         * to carry as texture coordinates? M -> the table's (x, y) on the 320-wide screen; each texel against its right
         * and lower neighbour (both with M): CRK1 [40] bakes, [41] texels with M, [42] pairs, [43] pairs within 1 px
         * both ways, [44] within 4 px, [45] the bigger jumps, [46] M's min | max << 16, [47] the texture w | h << 16 */
        volatile uint32_t *C = crk_get();
        uint32_t mlo = 0xFFFFu, mhi = 0;
        C[40]++; C[47] = w | (h << 16);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t i = y * w + x, M = px16[i] ? map2[i] : 0u;
                if (!M) continue;
                C[41]++;
                if (M < mlo) mlo = M;
                if (M > mhi) mhi = M;
                const uint32_t my = (uint32_t)(((uint64_t)M * 13421773u) >> 32), mx = M - my * 320u;
                const uint32_t nb[2] = { x + 1u < w ? i + 1u : 0xFFFFFFFFu, y + 1u < h ? i + w : 0xFFFFFFFFu };
                for (int k = 0; k < 2; k++) {
                    if (nb[k] == 0xFFFFFFFFu || !px16[nb[k]] || !map2[nb[k]]) continue;
                    const uint32_t N = map2[nb[k]], ny = (uint32_t)(((uint64_t)N * 13421773u) >> 32), nx = N - ny * 320u;
                    const int32_t dx = (int32_t)nx - (int32_t)mx, dy = (int32_t)ny - (int32_t)my;
                    const int32_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
                    C[42]++;
                    if (ax <= 1 && ay <= 1) C[43]++;
                    else if (ax <= 4 && ay <= 4) C[44]++;
                    else C[45]++;
                }
            }
        C[46] = mlo | (mhi << 16);
#ifdef A4_RESTTIME
#error "A4_M1MAPCEN's footprint uses CRK1 [12..15], A4_RESTTIME's words"
#endif
        {   /* the reflective texels' footprint: [12] rows holding any, [13] first | last row << 16, [14] the rows'
             * spans summed (first to last reflective texel of each row), [15] 32 x 32 blocks holding any */
            uint32_t rows = 0, r0 = 0xFFFFu, r1 = 0, span = 0, blk = 0;
            for (uint32_t y = 0; y < h; y++) {
                uint32_t a = 0xFFFFu, b = 0;
                for (uint32_t x = 0; x < w; x++) { const uint32_t i = y * w + x; if (px16[i] && map2[i]) { if (x < a) a = x; b = x; } }
                if (a != 0xFFFFu) { rows++; span += b - a + 1u; if (y < r0) r0 = y; r1 = y; }
            }
            for (uint32_t by = 0; by < h; by += 32u)
                for (uint32_t bx = 0; bx < w; bx += 32u) {
                    uint32_t any = 0;
                    for (uint32_t y = by; y < by + 32u && y < h && !any; y++)
                        for (uint32_t x = bx; x < bx + 32u && x < w; x++) if (px16[y * w + x] && map2[y * w + x]) { any = 1; break; }
                    blk += any;
                }
            C[12] = rows; C[13] = r0 | (r1 << 16); C[14] = span; C[15] = blk;
        }
    }
#endif
    uint32_t y0 = 0, nrow = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t i = y * w + x, t16 = px16[i];
            if (map2 && t16) {
                uint32_t M = map2[i];
                if (M) { if (M < lo) lo = M; if (M > hi) hi = M; }
                t16 = m1_texel(t16, M, tab);
            }
#ifdef A4_M1TINT
            if (map2 && t16) t16 = 0xF81Fu;          /* bench: a mode-1 bake's texels solid magenta (key kept) */
#endif
#ifdef A4_M1TINTR
            if (map2 && t16 && map2[i]) t16 = 0xF81Fu;   /* bench (round 89): a bake's REFLECTING texels magenta -- a
                                                          * reflection drawn from the bake, not the live pass */
#endif
            conv[nrow * w + x] = tr ? (uint16_t)((t16 & 0xF800) | (((t16 >> 6) & 0x1F) << 6)
                                                 | ((t16 & 0x1F) << 1) | (px16[i] ? 1u : 0u))
                                    : (uint16_t)t16;
        }
        nrow++;
        if ((nrow + 1) * w > 10240u || y == h - 1) {  /* strip full, or last row */
            gl_texsubimage(GL_TEXTURE_2D, 0, 0, (int)y0, (int)w, (int)nrow, fmt, typ, conv);
            y0 = y + 1; nrow = 0;
        }
    }
    return lo | (hi << 16);
}

/* The 0x33ea8 texture: RGBA8888, colour from the 565 texel, alpha (a>>4)*16 from the byte
 * map at desc+0x2c -- the span's a/16 (to 1/255). Row strips through the readback scratch
 * as tex_upload; returns 1 (no mode-1 range). */
static uint32_t tex_upload_alpha(uint32_t id, const uint32_t *ts)
{
    uint32_t w = ts[1] + 1, h = ts[2] + 1;
#ifdef A4_ALPHAHIST
    {   /* diagnosis: uploads [16], and the first descriptor's 16 words at [17..32] */
        volatile uint32_t *ah = (volatile uint32_t *)0x00412D00u;
        if (ah[16]++ == 0) for (int k = 0; k < 16; k++) ah[17 + k] = ts[k];
    }
#endif
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    const uint8_t *am = (const uint8_t *)ts[11];
    gl_bindtex(GL_TEXTURE_2D, id);
    gl_teximage(GL_TEXTURE_2D, 0, GL_RGBA, (int)w, (int)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    uint32_t *conv = (uint32_t *)A4_GL_READBUF;   /* 5120 RGBA texels */
    uint32_t y0 = 0, nrow = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t i = y * w + x, t = px16[i];
            uint32_t r = ((t >> 11) & 31u) << 3, g = ((t >> 5) & 63u) << 2, b = (t & 31u) << 3;
            uint32_t a = am ? (uint32_t)(am[i] >> 4) << 4 : 0xFFu;
#ifdef A4_ALPHAHIST
            /* diagnosis: the alpha nibbles of 0x33ea8 textures, at 0x412D00 [0..15] */
            if (am) ((volatile uint32_t *)0x00412D00u)[am[i] >> 4]++;
#endif
            /* premultiplied (KIND_ALPHA blends GL_DST_ALPHA, GL_ONE_MINUS_SRC_ALPHA):
             * c*a/255 as (x + 1 + (x >> 8)) >> 8, exact for x = c*a < 65535, no divide */
            { uint32_t x;
              x = r * a; r = (x + 1u + (x >> 8)) >> 8;
              x = g * a; g = (x + 1u + (x >> 8)) >> 8;
              x = b * a; b = (x + 1u + (x >> 8)) >> 8; }
            conv[nrow * w + x] = r | (g << 8) | (b << 16) | (a << 24);
        }
        nrow++;
        if ((nrow + 1) * w > 5120u || y == h - 1) {
            gl_texsubimage(GL_TEXTURE_2D, 0, 0, (int)y0, (int)w, (int)nrow, GL_RGBA, GL_UNSIGNED_BYTE, conv);
            y0 = y + 1; nrow = 0;
        }
    }
    return 1;
}

/* A slot for a new entry: the next unused one, else the entry used longest ago -- never
 * one used in this present (its GL name is in the batch, not yet drawn). *id is its GL
 * name (made here for an unused slot). -1 when all are in use this present. */
static int cache_slot(volatile struct glr *s, uint32_t *id)
{
    if (s->ntex < NCACHE) {
        *id = 0;
        gl_gentex(1, id);
        return (int)s->ntex++;
    }
    int v = -1; uint32_t age = 0;
    for (uint32_t k = 0; k < NCACHE; k++) {
        uint32_t a = s->frames - TX->lu[k];
        if (a > age) { age = a; v = (int)k; }
    }
    if (v < 0) return -1;                           /* every entry drawn this present */
    *id = s->cache_id[v];
    A4_PERF[PF_EVICT]++;
    return v;
}

#ifdef A4_M1LIVE
/* Round 88 (the owner: "reflections are not working" ... "Are you entirely sure it can't be restored the stock way"):
 * the player car's paint is a 256 x 256 mode-1 texture whose table is the screen itself (mw88: rows 0-66 -- the
 * game reflects whatever is on the top of the screen when the car is drawn). Baked whole (128 KB, ~30 ms on the
 * N95) only when 64 sampled table entries changed, at most every 8th present, it stood still in LA and New York and
 * hitched in Paris. Here such a texture (a big mode-1 one whose table is the 3D surface) keeps the rectangles that
 * hold its reflective texels (both T and M not 0: the only ones the table changes -- 5,830 of 65,536 on the player's
 * car, in 132 rows), and after each composite those are made again with the span's own arithmetic (m1_texel) from
 * the surface just composited -- the 3D picture's top rows before the 2D, the flare and the blur go over them, one
 * frame later than stock's -- and only they go through glTexSubImage2D. Its whole-texture re-bake is not run.
 * State at 0x5C3100 (the scratch's tail after FRC4); the phone's cost in TIM2 [40..47]: [40] refreshes, [41] their
 * ticks gathering, [42] uploading, [43] texels made, [44] rectangles uploaded, [45] entries noted, [46] refreshes
 * skipped (not drawn lately), [47] entries dropped; [48] the pace now (a refresh every n composites) | the most it
 * has been << 16. The pace: every 32 refreshes their mean cost decides, the fewest composites between refreshes
 * that keep it at 0.75 ms a render or less -- every composite, every 2nd, 4th or 8th (the bench's model: ~1.65 ms a
 * refresh, every 4th; the MBX driver's cost of a part upload was never measured: a slow one costs the frame rate
 * little and the reflection only its rate). */
#define M1L_BASE 0x005C3100u
#define M1L_NE 2u
#define M1L_NR 256u
#ifndef M1L_MERGE
#define M1L_MERGE 6u                 /* rows merge into one rectangle while its area stays under MERGE/4 of their spans */
#endif
struct m1lent { uint32_t idx, key, tab, map, src, w, h, tr, nr, texels; uint32_t r[M1L_NR]; };
struct m1live { uint32_t magic, tick, every, acc, cnt; struct m1lent e[M1L_NE]; };
#define M1L ((volatile struct m1live *)M1L_BASE)
#define M1L_MAGIC 0x4C31314Du                    /* 'M11L' */
_Static_assert(M1L_BASE + sizeof(struct m1live) <= 0x005C4000u, "M1LIVE within A4_SCRATCH_SIZE 0x1C3000's scratch");
#ifndef A4_PHTIMERS
#error "A4_M1LIVE counts in TIM2 (A4_PHTIMERS)"
#endif
static volatile struct m1live *m1l_get(void)
{
    volatile struct m1live *L = M1L;
    if (L->magic != M1L_MAGIC) {
        L->tick = 0; L->every = 1u; L->acc = 0; L->cnt = 0;
        for (uint32_t k = 0; k < M1L_NE; k++) L->e[k].idx = 0xFFFFFFFFu;
        L->magic = M1L_MAGIC;
    }
    return L;
}
static int m1l_has(uint32_t i)
{
    volatile struct m1live *L = m1l_get();
    for (uint32_t k = 0; k < M1L_NE; k++) if (L->e[k].idx == i) return 1;
    return 0;
}
/* tex_make's: slot i now holds ts (map2 0: not a mode-1 bake); a big mode-1 one on the surface's table is noted */
static void m1l_note(volatile struct glr *s, uint32_t i, const uint32_t *ts, const uint16_t *map2, const uint16_t *tab, uint32_t tr)
{
    volatile struct m1live *L = m1l_get();
    for (uint32_t k = 0; k < M1L_NE; k++) if (L->e[k].idx == i) { L->e[k].idx = 0xFFFFFFFFu; tim2()[47]++; }
    const uint32_t w = ts[1] + 1u, h = ts[2] + 1u;
    if (!map2 || w * h < M1_BIG || w > 256u || h > 256u) return;
    if ((uint32_t)(uintptr_t)tab != *(volatile uint32_t *)A4_GL_BB) return;   /* not the screen's table */
    uint32_t k = 0;
    while (k < M1L_NE && L->e[k].idx != 0xFFFFFFFFu) k++;
    if (k == M1L_NE) {                              /* full: the one drawn longest ago gives way */
        k = 0;
        for (uint32_t q = 1; q < M1L_NE; q++) if (TX->lu[L->e[q].idx] < TX->lu[L->e[k].idx]) k = q;
        tim2()[47]++;
    }
    volatile struct m1lent *e = &L->e[k];
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    uint32_t nr = 0, texels = 0, open = 0, y0 = 0, a0 = 0, b0 = 0, sum = 0;
    for (uint32_t y = 0; y <= h; y++) {
        uint32_t a = 0xFFFFu, b = 0, n = 0;
        if (y < h)
            for (uint32_t x = 0; x < w; x++) { const uint32_t t = y * w + x; if (px16[t] && map2[t]) { if (x < a) a = x; b = x; n++; } }
        texels += n;
        if (open && n && (y - y0 + 1u) * ((b > b0 ? b : b0) - (a < a0 ? a : a0) + 1u) * 4u <= M1L_MERGE * (sum + b - a + 1u)
            && (y - y0 + 1u) * ((b > b0 ? b : b0) - (a < a0 ? a : a0) + 1u) <= 10240u - 256u) {   /* READBUF, the padding's room */
            if (a < a0) a0 = a;
            if (b > b0) b0 = b;
            sum += b - a + 1u;
            continue;
        }
        if (open) {                                 /* the open rectangle ends at the row before */
            if (nr == M1L_NR) return;               /* (cannot be: a row a rectangle at most) */
            if (!((b0 - a0) & 1u)) { if (b0 + 1u < w) b0++; else a0--; }   /* an even width: rows of whole words (UNPACK 4) */
            e->r[nr++] = y0 | (y - 1u - y0) << 8 | a0 << 16 | b0 << 24;
            open = 0;
        }
        if (n) { open = 1; y0 = y; a0 = a; b0 = b; sum = b - a + 1u; }
    }
    e->key = (uint32_t)(uintptr_t)ts | 1u; e->tab = (uint32_t)(uintptr_t)tab; e->map = (uint32_t)(uintptr_t)map2; e->src = ts[TS_PIX];
    e->w = w; e->h = h; e->tr = tr; e->nr = nr; e->texels = texels; e->idx = i;
    tim2()[45]++;
}
/* after each composite: the noted textures drawn lately, their reflective rectangles made again from the surface */
static void m1l_refresh(volatile struct glr *s)
{
    volatile struct m1live *L = m1l_get();
    if (++L->tick < L->every) return;
    L->tick = 0;
    volatile uint32_t *T = tim2();
    const uint32_t tr0 = a4_ntick();
    const uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
    for (uint32_t k = 0; k < M1L_NE; k++) {
        volatile struct m1lent *e = &L->e[k];
        const uint32_t i = e->idx;
        if (i == 0xFFFFFFFFu) continue;
        const uint32_t *ts = (const uint32_t *)(uintptr_t)(e->key & ~3u);
        if (i >= s->ntex || s->cache_ptr[i] != e->key || s->cache_tab[i] != e->tab || TX->src[i] != e->src
            || ts[TS_PIX] != e->src || ts[1] + 1u != e->w || ts[2] + 1u != e->h) { e->idx = 0xFFFFFFFFu; T[47]++; continue; }
        if (s->frames - TX->lu[i] > 2u || e->tab != bb) { T[46]++; continue; }
        const uint16_t *px16 = (const uint16_t *)(uintptr_t)e->src, *map2 = (const uint16_t *)(uintptr_t)e->map;
        const uint16_t *tab = (const uint16_t *)(uintptr_t)e->tab;
        const uint32_t w = e->w, tr = e->tr;
        const uint32_t fmt = tr ? GL_RGBA : GL_RGB, typ = tr ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_SHORT_5_6_5;
        uint16_t *const conv = (uint16_t *)A4_GL_READBUF;  /* free after the composite's reads */
        const uint32_t t0 = a4_ntick();
        uint32_t tg = 0;
        gl_bindtex(GL_TEXTURE_2D, s->cache_id[i]);
        for (uint32_t q = 0; q < e->nr; q++) {
            const uint32_t r = e->r[q], y0 = r & 0xFFu, nh = ((r >> 8) & 0xFFu) + 1u, a = (r >> 16) & 0xFFu, b = r >> 24;
            const uint32_t tg0 = a4_ntick();
            uint16_t *c = conv;
            for (uint32_t y = y0; y < y0 + nh; y++)     /* tex_upload's own texels: T, or m1_texel where T is not 0 */
                for (uint32_t x = a, t = y * w + a; x <= b; x++, t++) {
                    uint32_t t16 = px16[t];
                    if (t16) t16 = m1_texel(t16, map2[t], tab);
                    *c++ = tr ? (uint16_t)((t16 & 0xF800) | (((t16 >> 6) & 0x1F) << 6) | ((t16 & 0x1F) << 1) | (px16[t] ? 1u : 0u))
                              : (uint16_t)t16;
                }
            tg += a4_ntick() - tg0;
            gl_texsubimage(GL_TEXTURE_2D, 0, (int)a, (int)y0, (int)(b - a + 1u), (int)nh, fmt, typ, conv);
            T[43] += (b - a + 1u) * nh; T[44]++;
        }
        T[40]++; T[41] += tg; T[42] += (a4_ntick() - t0) - tg;
    }
    L->acc += a4_ntick() - tr0;
    if (++L->cnt == 32u) {                          /* the pace from the last 32 refreshes' ticks: mean / every <= 0.75 ms */
        const uint32_t a = L->acc;                  /* 32 x the mean: 24 is 0.75 ms */
        L->every = a <= 24u ? 1u : a <= 48u ? 2u : a <= 96u ? 4u : 8u;
        L->acc = 0; L->cnt = 0;
        const uint32_t hi = T[48] >> 16 > L->every ? T[48] >> 16 : L->every;
        T[48] = L->every | hi << 16;
    }
}
#endif
#if defined(A4_M1HOOK) && !defined(A4_M1SKY)
#error "A4_M1HOOK extends A4_M1SKY"
#endif
#ifdef A4_M1SKY
/* Round 88. The paint's reflection on the GPU. r91a's (A4_M1LIVE) rewrote the paint after each composite: 18.2 ms of
 * uploads a refresh on the phone (~2.3 ms a call into a texture already drawn with), so it stepped every 8th render
 * (the owner: "every half a second"). r91b drew a sky made once: smooth, but only the sky (the owner: "just
 * reflecting one specific texture, instead of updating as it passes through trees, buildings"). This:
 * - the paint (a big mode-1 texture on the screen's table, drawn by the player's GPU car) is made once as RGBA8888 --
 *   its T, alpha 0 where T is 0 (the colour key, as before), 0x80 where it reflects (M != 0), 0xFF elsewhere -- and
 *   drawn as ever (GL_REPLACE writes that alpha into the frame; 0x80 is still "drawn" to the composite);
 * - after each composite the frame's top rows -- what stock's reflection reads, the 3D over the backdrop included --
 *   go at twice their quarter into a small texture under a fresh name (m1s_capture: the phone uploads into a fresh
 *   texture cheaply, r91b's half sky 256 KB in 11 ms);
 * - right after the car in the next frame, its reflecting faces again over that capture, at texture coordinates that
 *   are each corner's point on the screen, with GL_EQUAL depth and blending (1 - dst alpha, 1): a reflecting texel
 *   gets 0.498 of twice the quarter, any other none, and every car pixel ends with alpha 0xFF again. Only the faces
 *   with a reflecting texel in their box are drawn again (on LA's Veyron 56 of the paint's 564), and each one's corner
 *   points are the least-squares plane of the map's points over its texels.
 * So the reflection is stock's source one frame late (as A4_M1LIVE's), at 4:3 across, the map drawn as a plane per
 * face. State at 0x5C3100 (A4_M1LIVE's place; not with it). TIM2 [40] second passes drawn, [41] passes not drawn (no
 * capture, or an old one) | captures refused for a GL error << 16, [42] point tables made, [43] faces drawn again |
 * of them those fitted flat (their texels on one line: the mean point) << 16, [44] captures, [45] the last capture's
 * texture name | the highest << 16 (names reused: the deletes work), [46] ticks capturing, [47] paints made, [49]
 * ticks making the point tables << 16. glDeleteTextures (ord 47) is imported with the flag (a4_gl.s [46]). */
#ifdef A4_M1LIVE
#error "A4_M1SKY replaces A4_M1LIVE"
#endif
#if (defined(A4_M1SKYFACE) || defined(A4_M1MAPCHG) || defined(A4_CARWHY)) && (defined(A4_M1SKYCEN) || defined(A4_DARKCEN) || defined(A4_OBJMODECEN) || defined(A4_F40CEN))
#error "A4_M1SKYFACE / A4_M1MAPCHG use CRK1 [40..47] (and TIM2 [50..55]), as those censuses do"
#endif
#if defined(A4_M1PDCEN) && (defined(A4_M1SKYFACE) || defined(A4_M1MAPCHG) || defined(A4_CARWHY) || defined(A4_M1SKYCEN) \
    || defined(A4_DARKCEN) || defined(A4_OBJMODECEN) || defined(A4_F40CEN) || !defined(A4_M1HOOK))
#error "A4_M1PDCEN (A4_M1HOOK's paints) counts in CRK1 [40..47], as these censuses do"
#endif
#if defined(A4_M1SKYFACE) && defined(A4_M1MAPCHG)
#error "A4_M1SKYFACE and A4_M1MAPCHG share CRK1 [40..45]"
#endif
#if !defined(A4_GPUSKY) || !defined(A4_GPUCAR) || !defined(A4_CARANIM) || !defined(A4_PHTIMERS)
#error "A4_M1SKY: the GPU's sky and cars (A4_GPUSKY, A4_GPUCAR, A4_CARANIM's bake), TIM2 (A4_PHTIMERS)"
#endif
#if defined(A4_M1HOOK) && (!defined(A4_LEAN) || !defined(A4_HPERSP) || !defined(A4_REORDER) || defined(A4_DEFER) || defined(A4_ATLAS))
#error "A4_M1HOOK: the hook's lean path (A4_LEAN, A4_HPERSP, A4_REORDER; not A4_DEFER or A4_ATLAS)"
#endif
struct m1sky { uint32_t magic, mi, verts, ofs, scr, ready, desc, nidx;
               uint32_t want, cur, cfr, ring[3], rix, errs, ncomp;      /* the frame's capture (m1s_capture) */
#ifdef A4_M1HOOK
               uint32_t np, pd[3];                  /* the mesh's paints (m1s_pd): every big mode-1 group's texture */
               uint32_t hash, tc, hix, hn, hlast;   /* the game's own draw of the car (m1h_*): the faces' hash, the batch's */
#endif                                              /* capture points and second-pass list, its length, its last slot */
               };
#define M1S ((volatile struct m1sky *)0x005C3100u)
#define M1S_MAGIC 0x31534D31u                    /* '1MS1' */
_Static_assert(0x005C3100u + sizeof(struct m1sky) <= 0x005C4000u, "M1SKY within A4_SCRATCH_SIZE 0x1C3000's scratch");
static volatile struct m1sky *m1s_get(void)
{
    volatile struct m1sky *S = M1S;
    if (S->magic != M1S_MAGIC) {
        S->mi = 0; S->ready = 0; S->want = 0xFFFFFFFFu; S->cur = 0; S->cfr = 0xFFFFFFFFu;
        S->ring[0] = S->ring[1] = S->ring[2] = 0; S->rix = 0; S->errs = 0; S->ncomp = 0;
#ifdef A4_M1HOOK
        S->np = 0; S->pd[0] = S->pd[1] = S->pd[2] = 0; S->hash = 0; S->hn = 0; S->hlast = 0;
#endif
        S->magic = M1S_MAGIC;
    }
    return S;
}
#define M1S_TW 256u                                 /* the capture: 256 x 64 texels for the screen's top rows -- */
#define M1S_TH 64u                                  /* 4:3 across (texels 240-255 the last column), 1:1 down to row 63 */
#define M1S_OLD 1u                                  /* composites a capture may be behind (s->frames counts the game's
                                                     * logic frames: three a render on the 3x engine) */
/* tex_make's var 3: the paint as RGBA8888 -- T, alpha 0 (T 0) / 0x80 (M) / 0xFF -- in strips through the readback */
static uint32_t m1s_upload(uint32_t id, const uint32_t *ts, const uint16_t *map2)
{
    const uint32_t w = ts[1] + 1u, h = ts[2] + 1u;
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    gl_bindtex(GL_TEXTURE_2D, id);
    gl_teximage(GL_TEXTURE_2D, 0, GL_RGBA, (int)w, (int)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    uint32_t *conv = (uint32_t *)A4_GL_READBUF;    /* 5120 RGBA texels */
    uint32_t y0 = 0, nrow = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t i = y * w + x, t = px16[i];
            const uint32_t r5 = t >> 11, g6 = (t >> 5) & 63u, b5 = t & 31u;
            const uint32_t a = !t ? 0u : map2[i] ? 0x80u : 0xFFu;
            conv[nrow * w + x] = ((r5 << 3) | (r5 >> 2)) | ((g6 << 2) | (g6 >> 4)) << 8 | ((b5 << 3) | (b5 >> 2)) << 16 | a << 24;
#ifdef A4_M1STINT
            if (a == 0x80u) conv[nrow * w + x] = 0x8000FF00u;   /* bench (round 88): the paint's reflecting texels green */
#endif
        }
        nrow++;
        if ((nrow + 1u) * w > 5120u || y == h - 1u) {
            gl_texsubimage(GL_TEXTURE_2D, 0, 0, (int)y0, (int)w, (int)nrow, GL_RGBA, GL_UNSIGNED_BYTE, conv);
            y0 = y + 1u; nrow = 0;
        }
    }
    tim2()[47]++;
    return 1;
}
/* the paint the car flush asks for as var 3: a mode-1 texture of 16K texels or more on the screen's own table */
static inline int m1s_paint(uint32_t d, const uint16_t *m1tab)
{
    const uint32_t *ts = (const uint32_t *)(uintptr_t)d;
    return (ts[1] + 1u) * (ts[2] + 1u) >= M1_BIG && ts[1] < 256u && ts[2] < 256u
        && (uint32_t)(uintptr_t)m1tab == *(volatile uint32_t *)A4_GL_BB;
}
#ifdef A4_M1HOOK
/* round 89: a paint by its size (m1s_paint less the table, which each caller checks), and is d one of the mesh's */
static inline int m1s_big(uint32_t d)
{
    const uint32_t *ts = (const uint32_t *)(uintptr_t)d;
    return (ts[1] + 1u) * (ts[2] + 1u) >= M1_BIG && ts[1] < 256u && ts[2] < 256u;
}
static inline int m1s_inpd(volatile struct m1sky *S, uint32_t d) { return d && (d == S->pd[0] || d == S->pd[1] || d == S->pd[2]); }
#define M1H_BITS 11u                                /* the faces' hash: 2,048 words (face + 1 | paint << 16 | reflects << 24) */
#define M1H_NH (1u << M1H_BITS)
#define M1H_REC ((4u * M1H_NH + 12u * MAXT + 6u * MAXT + 11u) / 12u)   /* the arena's records for the hash and the batch's */
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#endif
/* (Re)make slot i's GL texture from ts: the alpha-map texture (var 2), the mode-1 bake
 * (var 1) or the plain/colour-key one, and record what it was made from. */
#if defined(A4_GPUSKY) && defined(A4_SKYSTORESKIP) && (!defined(A4_SKYCHECK) || defined(A4_SKYPUTCHECK))
#define SKY_DUE 1                                   /* the sky's stores skipped (SKY_SKIP 1): a bake of the screen's table puts them first */
static void sky_due(void);
#endif
static void tex_make(volatile struct glr *s, int i, uint32_t id, const uint32_t *ts, const uint16_t *m1map, const uint16_t *m1tab, int var)
{
#ifdef SKY_DUE
    if (var == 1 && (uint32_t)(uintptr_t)m1tab == *(volatile uint32_t *)A4_GL_BB) sky_due();
#endif
    uint32_t w = ts[1] + 1, h = ts[2] + 1, total = w * h;
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    /* The game's software filler treats texel value 0 (pure black) as transparent.
     * A texture with ANY such texel, GPU-drawn opaque, shows black where software
     * shows through (the "black background trees"). Handle it ON the GPU: a colorkey
     * texture is uploaded as 5551 with alpha=0 on the zero texels, and the alpha
     * test (enabled in bring-up) discards them -- matching software exactly, and
     * keeping the sprite on the GPU (no slow software fallback). Opaque textures
     * (no zero texels) stay 565; GL_REPLACE on an RGB texture yields alpha 1, so the
     * alpha test passes and they are unaffected. */
    uint32_t tr = 0;
    for (uint32_t k = 0; k < total; k++) if (px16[k] == 0) { tr = 1; break; }
#ifdef A4_DARKCEN
    {   /* bench (round 88, the black props: their pixels 0x000008, the 565 texel 0x0001): a texture made whose opaque
         * texels are mostly 0x0001 -- CRK1 [40] such makes, [41] the last one's descriptor, [42] w | h << 16, [43] var |
         * its texels with a map value (m1map set) << 8, [44] the table pointer given, [45] the first such texel's M |
         * tab[M] << 16, [46] opaque texels, [47] 0x0001 texels; TIM2 [50..57] the same for the first one */
        uint32_t op = 0, dk = 0, nm = 0, m0 = 0, q0 = 0;
        for (uint32_t k = 0; k < total; k++) {
            const uint32_t t = px16[k];
            if (!t) continue;
            op++;
            if (t == 1u) dk++;
            const uint32_t M = m1map ? m1map[k] : 0u;
            if (M) { nm++; if (!m0 && t == 1u) { m0 = M; q0 = m1tab ? m1tab[M] : 0xFFFFu; } }
        }
        if (op && dk * 2u > op) {
            volatile uint32_t *C = crk_get(), *T = tim2();
            const uint32_t rec[8] = { C[40] + 1u, (uint32_t)(uintptr_t)ts, w | h << 16, (uint32_t)var | (T[58] & 15u) << 4 | (nm << 8),
                                      (uint32_t)(uintptr_t)m1tab, m0 | q0 << 16, op, dk };
            for (uint32_t q = 1; q < 8u; q++) C[40u + q] = rec[q];
            if (!T[51]) for (uint32_t q = 1; q < 8u; q++) T[50u + q] = rec[q];
            C[40]++; T[50] = C[40];
        }
    }
#endif
    const uint16_t *map2 = 0, *tab = 0;
    if (var == 1) { map2 = m1map; tab = m1tab; }   /* ctx[0x5c] and m1_table(ctx), taken by the caller */
#ifdef A4_M1SKY
    uint32_t r = var == 2 ? tex_upload_alpha(id, ts) : var == 3 ? m1s_upload(id, ts, m1map) : tex_upload(id, ts, tr, 1, map2, tab);
#else
    uint32_t r = var == 2 ? tex_upload_alpha(id, ts) : tex_upload(id, ts, tr, 1, map2, tab);
#endif
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    s->cache_id[i] = id; s->cache_tr[i] = tr;
#ifdef A4_ATLAS
    ATL->st[i] = (ATL->st[i] == ATLST_OK || ATL->st[i] == ATLST_STALE) ? ATLST_STALE : ATLST_NONE;   /* the copy is of the old texels */
    /* (a pending copy becomes NONE: its queue entry finds that and lets the place go) */
#endif
    s->cache_m1r[i] = r; s->cache_fr[i] = s->frames;
    s->cache_ck[i] = var == 1 ? m1_sig(map2, tab, r, total) : 0;
#ifdef A4_M1LIVE
    m1l_note(s, (uint32_t)i, ts, map2, tab, tr);     /* (map2 0 unless var 1) */
#endif
    uint32_t am = var == 2 ? ts[11] : 0u;           /* the alpha map is part of what it was made from */
    TX->src[i] = ts[TS_PIX]; TX->wh[i] = ts[1] | (ts[2] << 16);
    TX->hs[i] = tex_hash(px16, total, am); TX->lu[i] = s->frames;
}

/* texture cache: the cache INDEX for desc+0x30 (and, for a mode-1 triangle, its map and
 * table), uploading on a miss. A mode-1 entry is keyed desc|1 and the alpha-map one desc|2
 * (descriptors are word aligned), so a texture drawn several ways has a GL texture each.
 * The texel pointer is part of the key; a hit is checked against what the entry was made
 * from -- the size on every hit, a sampled hash of the texels once a present -- and
 * remade if the descriptor now holds another texture. -1 on failure (the caller falls
 * through to software). */
/* m1map, m1tab: ctx[0x5c] and m1_table(ctx) for a mode-1 triangle (var 1), read by the
 * caller when the triangle came in (round 22: the deferred path calls this later, when the
 * game's context may describe another object) */
static int tex_index(volatile struct glr *s, uint32_t tsaddr, const uint16_t *m1map, const uint16_t *m1tab, int var)
{
    uint32_t *ts = (uint32_t *)tsaddr;
    int m1 = var == 1;                              /* 1: mode-1 bake; 2: the alpha-map texture */
    uint32_t key = tsaddr | (uint32_t)var;
    /* a mode-1 entry is also keyed by its table: objects sharing a texture can each bring
     * their own (ctx[0x60]) -- the tunnel-exit gantry's signs drew black with one image a
     * texture (round 11) */
    uint32_t tabk = m1 ? (uint32_t)(uintptr_t)m1tab : 0u;
    uint32_t w = ts[1] + 1, h = ts[2] + 1, n = w * h;
    const void *pix = (const void *)ts[TS_PIX];
    if (!pix || w > 1024 || h > 1024) return -1;
    int i = -1;
    /* consecutive triangles usually share a texture: try the previous slot first
     * (the linear search below runs per triangle over up to NCACHE entries) */
    /* The texel pointer is part of the key too: some textures animate by the game swapping
     * it among a few frames (a 64x64 alpha-map one and a 32x32 one in the bench race,
     * round 14 -- frozen on their first frame until then), and each frame keeps its entry. */
    uint32_t src = ts[TS_PIX];
    uint32_t hh = thint_of(key, tabk, src);
    { uint32_t li = s->lasthit; if (li < s->ntex && s->cache_ptr[li] == key && s->cache_tab[li] == tabk && TX->src[li] == src) i = (int)li; }
    if (i < 0) {
        uint32_t li = THINT[hh];
        if (li && --li < s->ntex && s->cache_ptr[li] == key && s->cache_tab[li] == tabk && TX->src[li] == src) { s->lasthit = li; i = (int)li; }
    }
    for (uint32_t k = 0; i < 0 && k < s->ntex; k++)
        if (s->cache_ptr[k] == key && s->cache_tab[k] == tabk && TX->src[k] == src) { s->lasthit = k; i = (int)k; THINT[hh] = (uint16_t)(k + 1u); }
    if (i >= 0) {
        if (TX->wh[i] != (ts[1] | (ts[2] << 16))
            || (TX->lu[i] != s->frames && TX->hs[i] != tex_hash((const uint16_t *)pix, n, var == 2 ? ts[11] : 0u))) {
            A4_PERF[PF_TEXRE]++;                    /* another texture here now */
#ifdef A4_REMADEPROBE
            {   /* diagnosis, 0x412D00 (A4_FLAGHIST's tail): [0] count, then a ring of 20
                 * (key, why: 2 size | 4 hash, or 8 either while used this present, w | h << 16,
                 * old pointer, new pointer, present) */
                volatile uint32_t *rp = (volatile uint32_t *)0x00412D00u;
                uint32_t k = rp[0] % 20u, why = 0u
                    | (TX->wh[i] != (ts[1] | (ts[2] << 16)) ? 2u : 0u) | (TX->lu[i] == s->frames ? 8u : 4u);
                rp[1+k*6] = key; rp[2+k*6] = why; rp[3+k*6] = w | (h << 16);
                rp[4+k*6] = TX->src[i]; rp[5+k*6] = ts[TS_PIX]; rp[6+k*6] = s->frames; rp[0]++;
            }
#endif
            if (TX->lu[i] == s->frames) {
                /* already drawn with in this present: its GL name is in the batch, so the
                 * new texture takes another slot and this key is retired */
                uint32_t id;
                int j = cache_slot(s, &id);
                if (j < 0) return -1;
                s->cache_ptr[i] = 0xFFFFFFFFu;      /* no descriptor or sprite has this key */
                s->cache_ptr[j] = key; s->cache_tab[j] = tabk;
                tex_make(s, j, id, ts, m1map, m1tab, var);
                s->lasthit = (uint32_t)j; THINT[hh] = (uint16_t)(j + 1);
                return j;
            }
            tex_make(s, i, s->cache_id[i], ts, m1map, m1tab, var);
            return i;
        }
        TX->lu[i] = s->frames;
        /* once a present: has the table moved? A big texture at most every M1_BIG_EVERY
         * presents: the one that re-bakes all the time is the player's car body (256x256,
         * its paint reflection, a table the game rewrites every frame), and a re-bake is
         * the whole texture through the CPU and glTexSubImage2D. */
        if (m1 && s->cache_fr[i] != s->frames && (n < M1_BIG || s->frames - s->cache_fr[i] >= M1_BIG_EVERY)) {
            s->cache_fr[i] = s->frames;
            const uint16_t *map2 = m1map, *tab = m1tab;
#ifdef SKY_DUE
            if ((uint32_t)(uintptr_t)tab == *(volatile uint32_t *)A4_GL_BB) sky_due();
#endif
#ifdef A4_M1LIVE
            if (!m1l_has((uint32_t)i) && m1_sig(map2, tab, s->cache_m1r[i], n) != s->cache_ck[i]) {   /* (noted: m1l_refresh's) */
#else
            if (m1_sig(map2, tab, s->cache_m1r[i], n) != s->cache_ck[i]) {
#endif
                uint32_t t0 = a4_ntick();
#ifdef A4_M1WHERE
                {   /* bench (round 88, C89's re-bakes): CRK1 [40] re-bakes, [41] the table's address, [42] the surface's,
                     * [43] the map's, [44] the range used lo | hi << 16, [45] the texture's w | h << 16, [46] the descriptor */
                    volatile uint32_t *C_ = crk_get();
                    C_[40]++; C_[41] = (uint32_t)(uintptr_t)tab; C_[42] = *(volatile uint32_t *)A4_GL_BB;
                    C_[43] = (uint32_t)(uintptr_t)map2; C_[44] = s->cache_m1r[i]; C_[45] = ts[1] | (ts[2] << 16); C_[46] = tsaddr;
                }
#endif
                s->cache_m1r[i] = tex_upload(s->cache_id[i], ts, s->cache_tr[i], 0, map2, tab);
                s->cache_ck[i] = m1_sig(map2, tab, s->cache_m1r[i], n);
                A4_PERF[PF_M1BAKE]++; A4_PERF[PF_M1TEX] += n; A4_PERF[PF_M1T] += a4_ntick() - t0;
#ifdef A4_M1PROBE
                {   /* diagnosis: a ring of the last 8 re-bakes at 0x412E00: [0] count, then
                     * (desc, w | h<<16, lo | hi<<16, table entries that differ from the
                     * previous re-bake's copy at 0x412F00, up to 64 entries) */
                    volatile uint32_t *mp = (volatile uint32_t *)0x00412E00u;
                    volatile uint16_t *cp = (volatile uint16_t *)0x00412F00u;
                    uint32_t k = mp[0] & 7u, lo = s->cache_m1r[i] & 0xFFFFu, hi = s->cache_m1r[i] >> 16, dif = 0;
                    for (uint32_t m = lo; m <= hi && m - lo < 64u; m++) { if (cp[m - lo] != tab[m]) dif++; cp[m - lo] = tab[m]; }
                    mp[1+k*4] = tsaddr; mp[2+k*4] = (ts[1] + 1) | ((ts[2] + 1) << 16);
                    mp[3+k*4] = s->cache_m1r[i]; mp[4+k*4] = dif; mp[0]++;
                }
#endif
            }
        }
        return i;
    }
    uint32_t id;
    int idx = cache_slot(s, &id);
    if (idx < 0) return -1;
    s->cache_ptr[idx] = key; s->cache_tab[idx] = tabk;
    tex_make(s, idx, id, ts, m1map, m1tab, var);
    s->lasthit = (uint32_t)idx; THINT[hh] = (uint16_t)(idx + 1);
    return idx;
}

/* returns 1 if the primitive was taken by the GPU path (the caller skips the
 * software rasteriser), 0 to fall through. The triangle is accumulated in arrival
 * order and drawn later, in a4_gl_flush; an overflow past MAXT is drawn now. */
static void composite_prev(volatile struct glr *s) __attribute__((unused));
#ifdef A4_PHTIMERS
static void batch_draw_body(uint32_t nt);
static void batch_draw(uint32_t nt) { TIM2_SNAP(v); batch_draw_body(nt); TIM2_ADD(v, 14u); }   /* round 86: its calls counted */
#define BATCH_DRAW_FN batch_draw_body
#else
static void batch_draw(uint32_t nt);
#define BATCH_DRAW_FN batch_draw
#endif
#ifdef A4_LINEREC
/* Round 77 (lt77: rows beside a line drawn by neither a list face nor a GPU object -- the game's own triangles, the
 * stream): per screen row, the last stream triangle of the frame whose box ends on the row and the last whose box
 * begins on it (the box unpadded), as batch_draw takes them: 11 words -- the frame, its texture word, and its three
 * vertices as the GPU got them (x*W, y*W, W, GL_FIXED). line_rec copies rows y-1..y+1. 240 x 2 x 44 bytes from
 * 0x5BB000 (A4_SCRATCH_SIZE 0x1C0000). */
#define A4_GL_LTE 0x005BB000u
#define LTE_W 11u
static void lte_take(uint32_t nt)
{
    const volatile struct glr *sg = (const volatile struct glr *)A4_GL_SCRATCH;
    const int16_t *tb = (const int16_t *)A4_GL_TBOX;
    const int32_t *P = (const int32_t *)A4_GL_POS;
    const uint32_t *tid = (const uint32_t *)A4_GL_TEXID, fr = sg->frames;
    volatile uint32_t *T = (volatile uint32_t *)A4_GL_LTE;
    for (uint32_t t = 0; t < nt; t++) {
        const int16_t *b = tb + t * 4u;
        if (b[1] > b[3]) continue;                                   /* off screen */
        const int32_t yt = b[1] + 1, yb = b[3] - 1;                  /* tbox_calc pads by one */
        for (uint32_t e = 0; e < 2u; e++) {
            const int32_t y = e ? yt : yb;
            if (y < 0 || y >= VP_H) continue;
            volatile uint32_t *q = T + ((uint32_t)y * 2u + e) * LTE_W;
            const int32_t *v = P + t * (3u * POSC);
            q[0] = fr; q[1] = tid[t];
            for (uint32_t k = 0; k < 3u; k++) { q[2u + 3u * k] = (uint32_t)v[POSC * k]; q[3u + 3u * k] = (uint32_t)v[POSC * k + 1u]; q[4u + 3u * k] = (uint32_t)v[POSC * k + 3u]; }
        }
    }
}
#endif
#ifdef A4_HPERSP
static inline int bitlen(uint32_t v) { return v ? 32 - __builtin_clz(v) : 0; }   /* CLZ (ARMv5) */
#endif

#ifdef A4_PERSP
/* Unsigned 32/32 divide by restoring shift-subtract -- the renderer is
 * freestanding (no libgcc), so neither hardware divide nor a compiler __aeabi
 * helper is available; this uses only shifts, compares and subtracts. Used for
 * the per-vertex reciprocal 1/w (2^22 / ZW). ~32 iterations; a few per triangle,
 * well under 2% of the frame. */
static uint32_t a4_udiv(uint32_t num, uint32_t den) __attribute__((unused));
static uint32_t a4_udiv(uint32_t num, uint32_t den)
{
    if (den == 0) return 0xFFFFFFFFu;
    uint32_t q = 0, r = 0;
    for (int i = 31; i >= 0; --i) {
        r = (r << 1) | ((num >> i) & 1u);
        if (r >= den) { r -= den; q |= (1u << i); }
    }
    return q;
}
#endif

#ifdef A4_ZBUF
/* The perspective rasterizer's own affine fallback (0x2f6fc, read from the image): with
 * its vertices ordered by y as 0x2ff60 orders them, if the top vertex's ZW is over 500 and
 * the reciprocal-table values (RT[ZW], ctx+0x8C, 32768 words, 0x522c8) of the other two
 * differ from the top's by dq1, dq2 with dq1*dq1 + dq2*dq2 < 100 (32-bit, as the game does
 * it), the triangle goes to 0x2e1c8 instead -- affine, colour key, the ctx[0x64] modes,
 * and NO depth test or write. So the game's distant flat-depth triangles are painter's
 * order, and only the others depth-test. */
static int32_t persp_rt(const uint32_t *gctx, int32_t z)
{
    const int32_t *rt = (const int32_t *)((uintptr_t)gctx + 0x8Cu);
    return rt[z < 0 ? 0 : z >= 32768 ? 32767 : z];
}
static int persp_fallback(const uint32_t *gctx, const uint32_t *desc)
{
    const int32_t *v0 = (const int32_t *)desc[0x0C / 4], *v1 = (const int32_t *)desc[0x18 / 4],
                  *v2 = (const int32_t *)desc[0x24 / 4];
    int32_t y0 = v0[1], y1 = v1[1], y2 = v2[1];
    const int32_t *top;                             /* 0x2ff60's first output, branch for branch */
    if (y0 <= y1) top = (y1 <= y2 || y0 <= y2) ? v0 : v2;
    else          top = (y2 >= y0 || y2 > y1) ? v1 : v2;
    if (top[2] <= 500) return 0;
    const int32_t *a = top == v0 ? v1 : v0, *b = top == v2 ? v1 : v2;
    int32_t q = persp_rt(gctx, top[2]);
    uint32_t d1 = (uint32_t)(persp_rt(gctx, a[2]) - q), d2 = (uint32_t)(persp_rt(gctx, b[2]) - q);
    return (int32_t)(d1 * d1 + d2 * d2) < 100;
}
#endif

#if defined(A4_LEAN) && defined(A4_HPERSP) && defined(A4_REORDER) && defined(A4_IMM)
/* Round 21: the hook's work after the class is known, in one pass and written straight
 * into the batch slot -- the same words as the path in draw_prim_take (A4_LEANCHECK
 * compares them triangle by triangle). The phone's hook costs ~7 us a triangle outside
 * its GL calls (round 18-20 windows, least squares), ~600 instructions on the bench. What
 * changes: the three vertices read once (positions, texcoords, depths, extents together),
 * no local copies of the outputs, the triangle's box from the same pass, the frame's row
 * extent in locals, and tex_index's commonest outcome inline -- the texture of the last
 * hit, already used in this present, nothing to re-check (tex_index's own conditions for
 * returning that slot at once). Writes pos[12], uv[6], *idp, box[4], yr[2]; 0 if the
 * texture fails (as the path it replaces returns 0 then). */
/* the triangle's texture: its TEXID word, and the texcoord shifts; tex_index's commonest
 * outcome inline -- the last hit, already used in this present, nothing to re-check (the
 * conditions on which tex_index returns that slot untouched). -1: the texture fails. */
#ifdef A4_ATLAS
/* the padded copy of slot i's texture (w x h, tr) into atlas a at inner origin (x, y): rows
 * and columns -1 and w (h) are the opposite edge's, built in the reorder's arrays (free in
 * the hook; 130 x 130 x 2 = 33.8 KB of 36) */
static void atl_upload(int a, uint32_t x, uint32_t y, const uint32_t *ts, uint32_t w, uint32_t h, uint32_t tr)
{
    const uint16_t *px16 = (const uint16_t *)ts[TS_PIX];
    uint16_t *buf = (uint16_t *)RO->pos;
    uint32_t pw = w + 2u;
    for (uint32_t py = 0; py < h + 2u; py++) {
        uint32_t sy = py == 0 ? h - 1u : py == h + 1u ? 0u : py - 1u;
        const uint16_t *row = px16 + sy * w;
        uint16_t *dst = buf + py * pw;
        for (uint32_t pxx = 0; pxx < pw; pxx++) {
            uint32_t sx = pxx == 0 ? w - 1u : pxx == w + 1u ? 0u : pxx - 1u;
            uint32_t t16 = row[sx];
            dst[pxx] = tr ? (uint16_t)((t16 & 0xF800) | (((t16 >> 6) & 0x1F) << 6) | ((t16 & 0x1F) << 1) | (t16 ? 1u : 0u))
                          : (uint16_t)t16;
        }
    }
    gl_bindtex(GL_TEXTURE_2D, ATL->name[a]);
    gl_texsubimage(GL_TEXTURE_2D, 0, (int)x - 1, (int)y - 1, (int)pw, (int)(h + 2u),
                   tr ? GL_RGBA : GL_RGB, tr ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_SHORT_5_6_5, buf);
}
/* slot i's atlas copy, placed and uploaded if need be: its inner origin x | y << 16, or 0
 * when it has none (the atlas could not be made, or is full for this size) */
static uint32_t atl_get(volatile struct glr *s, int i, const uint32_t *ts, uint32_t w, uint32_t h)
{
    volatile struct atl *A = ATL;
    if (A->ok != 1u) {
        if (A->ok) return 0;                        /* making it failed once: never again */
        uint32_t nm[2] = { 0, 0 }, e = 0, hh = 1024u;
        gl_gentex(2, nm);
        (void)gl_geterror();                        /* a draw's error is flush's to report; not ours */
        for (int tries = 0; tries < 2; tries++, hh = 512u) {
            for (int a = 0; a < 2; a++) {
                gl_bindtex(GL_TEXTURE_2D, nm[a]);
                gl_teximage(GL_TEXTURE_2D, 0, a ? GL_RGBA : GL_RGB, (int)ATL_W, (int)hh, 0,
                            a ? GL_RGBA : GL_RGB, a ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_SHORT_5_6_5, 0);
                gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                A->name[a] = nm[a]; A->nsh[a] = 0; A->top[a] = 0;
            }
            e = gl_geterror();
            if (!e) break;                          /* 2 MB each refused (out of memory): 1 MB each */
        }
        /* how the making went: 1 = 1024x1024 each, 3 = 1024x512 each, else the GL error */
        ((volatile uint32_t *)0x00412D00u)[118] = e ? e : hh == 1024u ? 1u : 3u;
        if (e) { A->ok = 2u; return 0; }
        A->h = hh; A->vs = hh == 1024u ? 10u : 9u;
        A->ok = 1u;
    }
    uint32_t a = s->cache_tr[i] ? 1u : 0u, wh = w | (h << 8);
    if (A->st[i] != ATLST_NONE && (A->ai[i] != a || A->wh[i] != wh)) A->st[i] = ATLST_NONE;   /* another size: leave the old place */
    if (A->st[i] == ATLST_OK) return A->xy[i];
    if (A->st[i] == ATLST_FULL || A->st[i] == ATLST_PENDING) return 0;
    /* Round 25: no upload here. Uploaded mid-frame, into a texture that this frame's
     * submitted draws use, each copy cost the N95 a stall (round 24: the race's start, 36
     * renders over 130 ms); queued instead, it goes up after the frame's composite
     * (atl_flush_pending), and the triangle draws from its own texture until then. */
    if (A->npend >= ATL_PQ) return 0;               /* the queue is full: ask again later */
    if (A->st[i] == ATLST_STALE) {
        A->pslot[A->npend] = (uint16_t)i; A->pts[A->npend] = (uint32_t)(uintptr_t)ts; A->npend++;
        A->st[i] = ATLST_PENDING;
        return 0;
    }
    uint32_t pw = w + 2u, ph = h + 2u, k, n = A->nsh[a];
    for (k = 0; k < n; k++) if (A->shh[a][k] == ph && A->shx[a][k] + pw <= ATL_W) break;
    if (k == n) {
        if (n == ATL_SH || A->top[a] + ph > A->h) { A->st[i] = ATLST_FULL; ((volatile uint32_t *)0x00412D00u)[117]++; return 0; }
        A->shy[a][k] = (uint16_t)A->top[a]; A->shh[a][k] = (uint16_t)ph; A->shx[a][k] = 0;
        A->top[a] += ph; A->nsh[a] = n + 1u;
    }
    uint32_t x = A->shx[a][k] + 1u, y = A->shy[a][k] + 1u;
    A->shx[a][k] = (uint16_t)(A->shx[a][k] + pw);
    A->xy[i] = x | (y << 16); A->wh[i] = (uint16_t)wh; A->ai[i] = (uint8_t)a; A->st[i] = ATLST_PENDING;
    A->pslot[A->npend] = (uint16_t)i; A->pts[A->npend] = (uint32_t)(uintptr_t)ts; A->npend++;
    ((volatile uint32_t *)0x00412D00u)[116]++;
    return 0;
}
/* After a frame's composite (its glReadPixels has finished the frame's GPU work, so no draw
 * holds the atlas): up to ATL_PER_FRAME queued copies uploaded, oldest first. An entry whose
 * slot was remade or reused since (no longer PENDING, or another texture's texels) is
 * dropped; its place is left. */
static void atl_flush_pending(volatile struct glr *s)
{
    volatile struct atl *A = ATL;
    uint32_t n = A->npend, done = 0, k = 0;
    if (!n || A->ok != 1u) return;
    while (k < n && done < ATL_PER_FRAME) {
        uint32_t i = A->pslot[k];
        const uint32_t *ts = (const uint32_t *)A->pts[k];
        k++;
        if (A->st[i] != ATLST_PENDING) continue;
        uint32_t w = A->wh[i] & 0xFFu, h = A->wh[i] >> 8;
        if (TX->src[i] != ts[TS_PIX] || ts[1] + 1u != w || ts[2] + 1u != h
            || (s->cache_tr[i] ? 1u : 0u) != A->ai[i]) { A->st[i] = ATLST_NONE; continue; }
        atl_upload((int)A->ai[i], A->xy[i] & 0xFFFFu, A->xy[i] >> 16, ts, w, h, A->ai[i]);
        A->st[i] = ATLST_OK;
        done++;
    }
    for (uint32_t j = k; j < n; j++) { A->pslot[j - k] = A->pslot[j]; A->pts[j - k] = A->pts[j]; }
    A->npend = n - k;
    ((volatile uint32_t *)0x00412D00u)[119] += done;
}
#endif
static inline PROF_NI int tri_tex(volatile struct glr *s, uint32_t kind, int m1, uint32_t tsaddr,
                          const uint16_t *m1map, const uint16_t *m1tab, uint32_t *idp, int *wshp, int *hshp)
{   /* returns the cache slot (>= 0), -2 for an untextured kind, -1 when the texture fails */
    if (kind == KIND_SHAD) { *idp = KIND_SHAD << 28; *wshp = *hshp = 0; return -2; }
    if (kind == KIND_FLAT) { *idp = (KIND_FLAT << 28) | (tsaddr & 0xFFFFu); *wshp = *hshp = 0; return -2; }
    const uint32_t *ts = (const uint32_t *)tsaddr;
    uint32_t tw = ts[1] + 1, th = ts[2] + 1;
    *wshp = tw ? 31 - __builtin_clz(tw) : 0;
    *hshp = th ? 31 - __builtin_clz(th) : 0;
    int var = kind == KIND_ALPHA ? 2 : m1, ti = -1;
    uint32_t li = s->lasthit;
    if (li < s->ntex) {
        uint32_t key = tsaddr | (uint32_t)var;
        uint32_t tabk = var == 1 ? (uint32_t)(uintptr_t)m1tab : 0u;
        if (s->cache_ptr[li] == key && s->cache_tab[li] == tabk && TX->src[li] == ts[TS_PIX]
            && TX->wh[li] == (ts[1] | (ts[2] << 16)) && TX->lu[li] == s->frames
            && (var != 1 || s->cache_fr[li] == s->frames)) ti = (int)li;
    }
#ifdef A4_M1SKY
    if (ti < 0) ti = tex_index(s, tsaddr, (var == 1 || var == 3) ? m1map : 0, var == 1 ? m1tab : 0, var);   /* 3: m1s_upload */
#else
    if (ti < 0) ti = tex_index(s, tsaddr, var == 1 ? m1map : 0, var == 1 ? m1tab : 0, var);
#endif
    if (ti < 0) return -1;
    *idp = (kind << 28) | s->cache_id[ti];
    return ti;
}
/* positions (x*W, y*W, -min(zq, W), W) and texcoords of one triangle from its screen
 * points (int16, as the game's), depths and texcoord words; xlo..yhi its extents */
static inline PROF_NI void tri_conv(uint32_t kind, int wsh, int hsh, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                            int32_t x2, int32_t y2, int32_t za, int32_t zb, int32_t zc, const uint32_t *uvw,
                            int32_t xlo, int32_t xhi, int32_t ylo, int32_t yhi, int32_t *pos, int32_t *uv, int fb)
{   /* fb: the positions' fraction bits (0; round 82's cut triangles 4) -- the extents xlo..yhi are whole pixels */
    if (kind == KIND_TEX || kind == KIND_TEXZ || kind == KIND_ADD || kind == KIND_ALPHA) {
        uv[0] = ((int32_t)uvw[0] * 4096) >> wsh; uv[1] = ((int32_t)uvw[1] * 4096) >> hsh;
        uv[2] = ((int32_t)uvw[2] * 4096) >> wsh; uv[3] = ((int32_t)uvw[3] * 4096) >> hsh;
        uv[4] = ((int32_t)uvw[4] * 4096) >> wsh; uv[5] = ((int32_t)uvw[5] * 4096) >> hsh;
    } else { uv[0] = uv[1] = uv[2] = uv[3] = uv[4] = uv[5] = 0; }
    /* the extents bound |x|, |y|: max(-lo, hi) over both axes, at least 1 */
    int32_t m = 1;
    if (-xlo > m) m = -xlo;
    if (xhi > m) m = xhi;
    if (-ylo > m) m = -ylo;
    if (yhi > m) m = yhi;
    uint32_t w0 = (uint32_t)(za > 0 ? za : 1), w1 = (uint32_t)(zb > 0 ? zb : 1), w2 = (uint32_t)(zc > 0 ? zc : 1);
    uint32_t zmax = w0 > w1 ? w0 : w1;
    if (w2 > zmax) zmax = w2;
    int shift = (26 - bitlen((uint32_t)m)) - bitlen(zmax);
    int32_t zq = 0;
    if (kind == KIND_TEXZ) zq = shift >= 0 ? (ZK << shift) : (ZK >> -shift);
#ifdef A4_MESH
    else if (MESH_ON()) {
        /* a mesh frame: every class tests its true depth against the list's (draw_run); a
         * shadow 1/64 nearer, so the road it lies on does not hide it where both write */
#ifndef A4_SHADZSH
#define A4_SHADZSH 6    /* round 89 (bench): the shadow's nudge, ZK >> this (6: 1/64, every build before) */
#endif
#ifdef A4_SHADZFAR
        /* round 89 (A4_SHADZFAR): wsh, which a shadow never uses (no texture: every other caller passes 0), set by
         * shf_rec for a face only GPU objects cover, away from every car: the larger nudge, ZK >> A4_SHADZFAR */
        int32_t zk = kind == KIND_SHAD ? ZK + (ZK >> (wsh ? A4_SHADZFAR : A4_SHADZSH)) : ZK;
#else
        int32_t zk = kind == KIND_SHAD ? ZK + (ZK >> A4_SHADZSH) : ZK;
#endif
        zq = shift >= 0 ? (zk << shift) : (zk >> -shift);
    }
#endif
    int32_t W0 = (int32_t)(shift >= 0 ? (w0 << shift) : (w0 >> -shift));
    int32_t W1 = (int32_t)(shift >= 0 ? (w1 << shift) : (w1 >> -shift));
    int32_t W2 = (int32_t)(shift >= 0 ? (w2 << shift) : (w2 >> -shift));
    if (W0 < 1) W0 = 1;
    if (W1 < 1) W1 = 1;
    if (W2 < 1) W2 = 1;
    pos[0] = (x0 * W0) >> fb; pos[1]  = (y0 * W0) >> fb; pos[2]  = -(zq < W0 ? zq : W0); pos[3]  = W0;
    pos[4] = (x1 * W1) >> fb; pos[5]  = (y1 * W1) >> fb; pos[6]  = -(zq < W1 ? zq : W1); pos[7]  = W1;
    pos[8] = (x2 * W2) >> fb; pos[9]  = (y2 * W2) >> fb; pos[10] = -(zq < W2 ? zq : W2); pos[11] = W2;
#ifdef A4_MBXTIE
    if (shift & 1) { pos[1] += W0 >> 7; pos[5] += W1 >> 7; pos[9] += W2 >> 7; }   /* bench: the tie's model */
    else           { pos[1] -= W0 >> 7; pos[5] -= W1 >> 7; pos[9] -= W2 >> 7; }
#endif
}
static inline void ext3(int32_t a, int32_t b, int32_t c, int32_t *lo, int32_t *hi)
{
    int32_t l = a, h = a;
    if (b < l) l = b;
    if (b > h) h = b;
    if (c < l) l = c;
    if (c > h) h = c;
    *lo = l; *hi = h;
}
#if defined(A4_MESH) && !defined(MESH_TRIALL)
/* Round 28: in a list frame the table's classes other than the perspective one -- glows,
 * cut-outs, flat slabs, shadows, the default span -- were all depth-tested, against the
 * table's road as well; the game tests none of them, painting each over whatever it draws
 * before. Such a triangle needs the test only where a list face the table would draw after
 * it -- a strictly nearer bucket -- covers it: by the tile grid (mesh_draw), conservative
 * at 16 pixels. Its bucket as +349B0 takes it: TFace's key (+3121E, the deepest ZW), >> 3,
 * -16 for flag 0x10000, +16 for 0x20000; a TFakeZFace's key is 1 (+522C2), drawn after
 * everything; a clipped copy (+35D3A's pool, no record of its own) by the deepest ZW. */
static PROF_NI int mesh_tri_covered(const uint32_t *desc, int32_t za, int32_t zb, int32_t zc,
                            int32_t xlo, int32_t ylo, int32_t xhi, int32_t yhi)
{
    extern const int32_t a4_tfvt, a4_tfzvt;
    uint32_t vt = desc[0];
    if (vt == (uint32_t)(uintptr_t)&a4_tfzvt + (uint32_t)a4_tfzvt) return 0;
    int32_t key = za > zb ? za : zb;
    if (zc > key) key = zc;
    int32_t b = key >> 3;
    if (vt == (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt) {
        if (desc[1] & 0x10000u) b -= 16;
        if (desc[1] & 0x20000u) b += 16;
    }
    if (b <= 0) return 0;
    if (xhi < 0 || yhi < 0 || xlo >= VP_W || ylo >= VP_H) return 0;
    int32_t tx0 = xlo < 0 ? 0 : xlo >> 4, tx1 = xhi >= VP_W ? MESH_GW - 1 : xhi >> 4;
    int32_t ty0 = ylo < 0 ? 0 : ylo >> 4, ty1 = yhi >= VP_H ? MESH_GH - 1 : yhi >> 4;
    const uint16_t *g = (const uint16_t *)MESH->grid;
#ifdef A4_COVREDRAW
    /* round 78: 1 where a nearer list face is in a tile, 2 where only the GPU's items are (CVR) */
    const volatile struct cvr *cv = CVR;
    const int lok = cv->lframe == ((volatile struct glr *)A4_GL_SCRATCH)->frames;
    int any = 0;
    for (int32_t ty = ty0; ty <= ty1; ty++)
        for (int32_t tx = tx0; tx <= tx1; tx++)
            if ((int32_t)g[ty * MESH_GW + tx] < b) {
                any = 1;
                if (!lok || (int32_t)cv->lgrid[ty * MESH_GW + tx] < b) return 1;
            }
    return any ? 2 : 0;
#else
    for (int32_t ty = ty0; ty <= ty1; ty++)
        for (int32_t tx = tx0; tx <= tx1; tx++)
            if ((int32_t)g[ty * MESH_GW + tx] < b) return 1;
    return 0;
#endif
}
#ifdef A4_COVREDRAW
/* the bucket mesh_tri_covered compares (TFace's key: the deepest ZW >> 3, the flag nudges) */
static PROF_NI int32_t cvr_tri_bucket(const uint32_t *desc, int32_t za, int32_t zb, int32_t zc)
{
    extern const int32_t a4_tfvt;
    int32_t key = za > zb ? za : zb;
    if (zc > key) key = zc;
    int32_t b = key >> 3;
    if (desc[0] == (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt) {
        if (desc[1] & 0x10000u) b -= 16;
        if (desc[1] & 0x20000u) b += 16;
    }
    return b;
}
#endif
#endif
#if defined(A4_SHADSINK) && defined(A4_MESH) && defined(A4_MESHCHECK)
/* Bench (round 33, owner: "the car's shadow would start clipping through the road"; check
 * build: software draws the frame, its 1/z buffer holds every perspective face drawn so far --
 * the road, the player's car): at each shadow triangle of a list frame, its pixels where the
 * game's buffer is nearer than the shadow -- pixels a depth-tested GPU shadow loses that the
 * game, which never tests a shadow, paints. Split by whether lean_conv tests it (covered by a
 * nearer list face) or draws it untested at window depth 1. 0x454100: [0] shadow triangles,
 * [1] covered ones, [2] their pixels, [3..8] of those hidden at the shadow's depth brought
 * nearer by 0, 1/64 (the build's bias), 1/32, 1/16, 1/8, 1/4; [9] the uncovered ones' pixels,
 * [10..15] hidden likewise (never tested: for scale). Per-pixel depth by barycentrics without
 * a divide (no libgcc): hidden when zbuf * area * 64 > sum(w_i z_i) * (64 + 64 b). */
static void shad_sink(const uint32_t *gctx, const uint32_t *desc)
{
    if (!MESH_ON()) return;
    volatile uint32_t *k = (volatile uint32_t *)0x00454100u;
    const int32_t *zbuf = (const int32_t *)gctx[0x40118 / 4];
    const int32_t *rt = (const int32_t *)((uintptr_t)gctx + 0x8Cu);
    if (!zbuf) return;
    const uint32_t *v0 = (const uint32_t *)desc[3], *v1 = (const uint32_t *)desc[6], *v2 = (const uint32_t *)desc[9];
    int32_t x0 = (int16_t)(int32_t)v0[0], y0 = (int16_t)(int32_t)v0[1], x1 = (int16_t)(int32_t)v1[0], y1 = (int16_t)(int32_t)v1[1];
    int32_t x2 = (int16_t)(int32_t)v2[0], y2 = (int16_t)(int32_t)v2[1];
    int32_t wa = (int32_t)v0[2], wb = (int32_t)v1[2], wc = (int32_t)v2[2];
    if (wa < 1 || wb < 1 || wc < 1 || wa > 32767 || wb > 32767 || wc > 32767) return;
    int64_t z0 = rt[wa], z1 = rt[wb], z2 = rt[wc];
    int32_t xlo, xhi, ylo, yhi;
    ext3(x0, x1, x2, &xlo, &xhi); ext3(y0, y1, y2, &ylo, &yhi);
    int cov = mesh_tri_covered(desc, wa, wb, wc, xlo, ylo, xhi, yhi);
    k[0]++; if (cov) k[1]++;
    int64_t area = (int64_t)(x1 - x0) * (y2 - y0) - (int64_t)(y1 - y0) * (x2 - x0);
    if (area == 0) return;
    int64_t sg = area > 0 ? 1 : -1, aa = area * sg;
    static const int32_t fac[6] = { 64, 65, 66, 68, 72, 80 };
    if (xlo < 0) xlo = 0;
    if (ylo < 0) ylo = 0;
    if (xhi > VP_W - 1) xhi = VP_W - 1;
    if (yhi > VP_H - 1) yhi = VP_H - 1;
    for (int32_t y = ylo; y <= yhi; y++)
        for (int32_t x = xlo; x <= xhi; x++) {
            int64_t e0 = ((int64_t)(x2 - x1) * (y - y1) - (int64_t)(y2 - y1) * (x - x1)) * sg;
            int64_t e1 = ((int64_t)(x0 - x2) * (y - y2) - (int64_t)(y0 - y2) * (x - x2)) * sg;
            int64_t e2 = ((int64_t)(x1 - x0) * (y - y0) - (int64_t)(y1 - y0) * (x - x0)) * sg;
            if (e0 < 0 || e1 < 0 || e2 < 0) continue;
            int64_t S = e0 * z0 + e1 * z1 + e2 * z2;          /* the shadow's depth * area */
            int64_t Z = (int64_t)zbuf[y * VP_W + x] * aa * 64;
            k[cov ? 2 : 9]++;
            for (int q = 0; q < 6; q++) if (Z > S * fac[q]) k[(cov ? 3 : 10) + q]++;
        }
}
#endif
#ifdef A4_M1HOOK
static uint32_t m1h_face(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t d);
static void m1h_note(const void *cvp, uint32_t slot, uint32_t hf);
#define M1H_PARM , uint32_t hslot                  /* the batch slot written (M1H_NONE: a check's own copy) */
#define M1H_ARG(n) , (n)
#define M1H_NONE 0xFFFFFFFFu
#else
#define M1H_PARM
#define M1H_ARG(n)
#endif
static PROF_NI int lean_conv(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, int m1,
                     uint32_t tsaddr, int32_t *pos, int32_t *uv, uint32_t *idp, int16_t *box, int32_t *yr, const void *cvp
                     M1H_PARM)
{   /* cvp: round 82 -- a piece of a cut triangle (A4_CLIPG: three struct clipv, positions in 1/16 pixel) in place of
     * desc's corners and texture words; desc still gives the class, the texture and the face's record */
    int wsh, hsh;
    int mv = m1 && kind != KIND_ALPHA;
    DARKPATH(1u);
#ifdef A4_M1HOOK
    /* round 89: a paint face of the player's car the game draws itself -- var 3, its reflection in the second pass */
    const uint32_t hf = mv && hslot != M1H_NONE ? m1h_face(s, gctx, desc, tsaddr) : 0u;
    int ti = tri_tex(s, kind, hf ? 3 : m1, tsaddr, mv ? (const uint16_t *)gctx[0x5c / 4] : 0, mv ? m1_table(gctx) : 0,
                     idp, &wsh, &hsh);
#else
    int ti = tri_tex(s, kind, m1, tsaddr, mv ? (const uint16_t *)gctx[0x5c / 4] : 0, mv ? m1_table(gctx) : 0,
                     idp, &wsh, &hsh);
#endif
    if (ti == -1) return 0;
    const uint32_t *v0 = (const uint32_t *)desc[3], *v1 = (const uint32_t *)desc[6], *v2 = (const uint32_t *)desc[9];
    int32_t x0 = (int16_t)(int32_t)v0[0], y0 = (int16_t)(int32_t)v0[1];
    int32_t x1 = (int16_t)(int32_t)v1[0], y1 = (int16_t)(int32_t)v1[1];
    int32_t x2 = (int16_t)(int32_t)v2[0], y2 = (int16_t)(int32_t)v2[1];
    int32_t za = (int32_t)v0[2], zb = (int32_t)v1[2], zc = (int32_t)v2[2];
    uint32_t uvw[6] = { desc[4], desc[5], desc[7], desc[8], desc[10], desc[11] };
    int32_t xlo, xhi, ylo, yhi;
    int fb = 0;
#ifdef A4_CLIPG
    if (cvp) {
        const struct clipv *cv = (const struct clipv *)cvp;
        x0 = cv[0].x; y0 = cv[0].y; x1 = cv[1].x; y1 = cv[1].y; x2 = cv[2].x; y2 = cv[2].y;
        za = cv[0].z; zb = cv[1].z; zc = cv[2].z;
        uvw[0] = (uint32_t)cv[0].u; uvw[1] = (uint32_t)cv[0].v; uvw[2] = (uint32_t)cv[1].u; uvw[3] = (uint32_t)cv[1].v;
        uvw[4] = (uint32_t)cv[2].u; uvw[5] = (uint32_t)cv[2].v;
        fb = CLIP_FB;
    }
#else
    (void)cvp;
#endif
    ext3(x0, x1, x2, &xlo, &xhi); ext3(y0, y1, y2, &ylo, &yhi);
    if (fb) { xlo >>= fb; ylo >>= fb; xhi = (xhi + (1 << fb) - 1) >> fb; yhi = (yhi + (1 << fb) - 1) >> fb; }   /* whole pixels */
    tbox_calc(box, xlo, ylo, xhi, yhi);
    yr[0] = ylo < 0 ? 0 : ylo >= VP_H ? VP_H - 1 : ylo;
    yr[1] = yhi < 0 ? 0 : yhi >= VP_H ? VP_H - 1 : yhi;
    tri_conv(kind, wsh, hsh, x0, y0, x1, y1, x2, y2, za, zb, zc, uvw, xlo, xhi, ylo, yhi, pos, uv, fb);
#if defined(A4_MESH) && !defined(MESH_TRIALL)       /* MESH_TRIALL: bench, round 27's rule */
#ifdef A4_COVREDRAW
    if (MESH_ON() && kind != KIND_TEXZ) {
        const int cv = mesh_tri_covered(desc, za, zb, zc, xlo, ylo, xhi, yhi);
        if (cv == 2 && kind == KIND_SHAD) {         /* a shadow only GPU items cover: its own depth, written; they again */
            *idp |= CVR_FLAG;
            cvr_add(cvr_tri_bucket(desc, za, zb, zc), xlo, ylo, xhi, yhi);
            CVR->k[0]++;
        } else if (cv != 0) {                       /* tested at its own depth as before; over a pending item it writes it */
            if (cvr_hits(xlo, ylo, xhi, yhi)) { *idp |= CVR_WRITE; CVR->k[1]++; }
        } else if (cv == 0) {
            /* untested; over an item the redraw will draw again, it keeps its own depth and writes it (no GPU item is
             * nearer, so the redraw leaves it, and a nearer road the game paints later still lands) */
            if (cvr_hits(xlo, ylo, xhi, yhi)) { *idp |= CVR_FLAG; CVR->k[1]++; }
            else { pos[2] = -pos[3]; pos[6] = -pos[7]; pos[10] = -pos[11]; }   /* window depth 1: untested */
        }
    }
#else
    if (MESH_ON() && kind != KIND_TEXZ
        && !mesh_tri_covered(desc, za, zb, zc, xlo, ylo, xhi, yhi)) {
        pos[2] = -pos[3]; pos[6] = -pos[7]; pos[10] = -pos[11];   /* window depth 1: untested */
    }
#endif
#endif
#ifdef A4_M1HOOK
    if (hf) m1h_note(cvp, hslot, hf);               /* its points and its place in the batch's second pass */
#endif
#ifdef A4_ATLAS
    if ((s->fmode & AB_ATLAS) && ti >= 0 && !mv && (kind == KIND_TEX || kind == KIND_TEXZ || kind == KIND_ADD)
        && wsh <= 7 && hsh <= 7 && ((const uint32_t *)tsaddr)[1] + 1u == (1u << wsh)
        && ((const uint32_t *)tsaddr)[2] + 1u == (1u << hsh)) {          /* a power of two each way, as GL ES 1.x textures are */
        /* texcoord words are texels * 16 (tri_conv: x 4096 >> log2 size = / 16 / size); in [0, 1]:
         * every U in [0, 16 w], V in [0, 16 h] */
        int32_t uw = 16 << wsh, vh = 16 << hsh;
        const int32_t *q = (const int32_t *)uvw;
        if (q[0] >= 0 && q[0] <= uw && q[2] >= 0 && q[2] <= uw && q[4] >= 0 && q[4] <= uw
            && q[1] >= 0 && q[1] <= vh && q[3] >= 0 && q[3] <= vh && q[5] >= 0 && q[5] <= vh) {
            uint32_t xy = atl_get(s, ti, (const uint32_t *)tsaddr, 1u << wsh, 1u << hsh);
            if (xy) {
                /* normalised GL_FIXED over the atlas: (16 * origin + U) * 65536 / (16 * 1024) = << 2,
                 * (16 * origin + V) * 65536 / (16 * h) = << (16 - 4 - log2 h): 2 for 1024, 3 for 512 */
                int32_t ox = (int32_t)(xy & 0xFFFFu) << 4, oy = (int32_t)(xy >> 16) << 4;
                int vsh = 12 - (int)ATL->vs;
                uv[0] = (ox + q[0]) << 2; uv[1] = (oy + q[1]) << vsh;
                uv[2] = (ox + q[2]) << 2; uv[3] = (oy + q[3]) << vsh;
                uv[4] = (ox + q[4]) << 2; uv[5] = (oy + q[5]) << vsh;
                *idp = (kind << 28) | ATL->name[s->cache_tr[ti] ? 1 : 0];
                ((volatile uint32_t *)0x00412D00u)[115]++;
            }
        }
    }
#endif
    return 1;
}
#if defined(A4_SKYCEN) || defined(A4_SKYSKIP) || defined(A4_GPUSKY)
/* Round 54: software's copy of a blended triangle below the sky band. The blended classes (KIND_ADD,
 * KIND_ALPHA) are drawn twice -- by the GPU, and by the game's span (lean_tail returns 0) -- since over
 * a pixel no opaque GPU class drew (dst alpha 0: the backdrop) only software's copy shows; elsewhere the
 * composite overwrites it. The sky routine +35FDA draws the backdrop before the first triangle: a top
 * fill, the band, the bottom fill. a4_sky_tramp (a4_tramp.s) notes where the band ended in A4_GL_SKY:
 * [0] the framebuffer pointer past the band's last row (0: no band since the last composite), [1] the
 * framebuffer, [2] calls. sky_row: the band's first row below it, VP_H when no band is noted. */
#define A4_GL_SKY ((volatile uint32_t *)0x00412800u)   /* clear of CVT (0x412100-0x4122C0) and A4_PERF (0x412C00) */
static uint32_t sky_row(void) __attribute__((unused));
static uint32_t sky_row(void)
{
    uint32_t e = A4_GL_SKY[0], b = A4_GL_SKY[1];
    if (!e || e < b || e - b > 2u * VP_W * VP_H) return VP_H;
    return (((e - b) >> 7) * 52429u) >> 18;                     /* bytes / 640, exact for whole rows */
}
#endif
#ifdef A4_SKYCEN
/* Bench: census at 0x412D00 -- [40] frames composited with a band noted, [41] without, [42] sky calls,
 * [43] the sum of the band's first row below it, [46] the largest such row, [47] pixels with no opaque
 * GPU class under them at or below that row, [48] frames with any, [49] such pixels above it, [50]
 * blended triangles taken, [51] of them starting at or below the band (the candidates; with A4_SKYSKIP
 * the skipped), [52] candidate-box pixels with no opaque GPU class under them (what a skip could lose:
 * a box over-covers its triangle), [53] frames with any, [54] the candidates' box area, [55] all
 * blended triangles' box area, [56] composites whose framebuffer is not the sky's, [57] the bitmap
 * holds a box. Rows above CLIP_TOP (not composited) count as not covered. SKYBM: the candidates'
 * boxes, a bit a pixel. */
#if !defined(A4_ROWSTAT) || defined(A4_FLAGHIST) || defined(A4_REMADEPROBE) || defined(A4_ALPHAHIST) || defined(A4_MESHMEMO)
#error "A4_SKYCEN counts in A4_ROWSTAT's pass, at 0x412D00 [40..66] (the diagnostic tables) and 0x460000 (the memo's home)"
#endif
#define SKYCK ((volatile uint32_t *)0x00412D00u)
#define SKYBM ((volatile uint32_t *)0x00460000u)   /* 240 rows of 10 words, to 0x462580 */
static void sky_note(uint32_t kind, const uint32_t *desc)
{
    if (kind != KIND_ADD && kind != KIND_ALPHA) return;
    const uint32_t *v0 = (const uint32_t *)desc[3], *v1 = (const uint32_t *)desc[6], *v2 = (const uint32_t *)desc[9];
    int32_t xlo, xhi, ylo, yhi;
    ext3((int16_t)(int32_t)v0[0], (int16_t)(int32_t)v1[0], (int16_t)(int32_t)v2[0], &xlo, &xhi);
    ext3((int16_t)(int32_t)v0[1], (int16_t)(int32_t)v1[1], (int16_t)(int32_t)v2[1], &ylo, &yhi);
    SKYCK[50]++;
    int32_t x0 = xlo < 0 ? 0 : xlo, x1 = xhi > VP_W - 1 ? VP_W - 1 : xhi;
    int32_t y0 = ylo < 0 ? 0 : ylo, y1 = yhi > VP_H - 1 ? VP_H - 1 : yhi;
    if (x0 > x1 || y0 > y1) return;
    uint32_t area = (uint32_t)(x1 - x0 + 1) * (uint32_t)(y1 - y0 + 1);
    SKYCK[55] += area;
    if ((uint32_t)y0 < sky_row()) return;                       /* the skip's own test (lean_tail's yr[0]) */
    SKYCK[51]++; SKYCK[54] += area; SKYCK[57] = 1;
    for (int32_t y = y0; y <= y1; y++)
        for (int32_t x = x0; x <= x1; x++) SKYBM[y * 10 + (x >> 5)] |= 1u << (x & 31);
}
#endif
#if defined(A4_SKYCEN) || defined(A4_SKYSKIP) || defined(A4_GPUSKY)
/* the frame's end (its composite, or one with nothing to read): the band forgotten (a frame without a
 * sky call skips nothing), the census bitmap cleared */
static void sky_frame_end(void)
{
#ifdef A4_GPUSKY
    ((volatile uint32_t *)0x00412840u)[0] = 0;      /* SKYS->state = SK_NONE (struct skys, below) */
#endif
#ifdef A4_SKYCEN
    SKYCK[42] = A4_GL_SKY[2];
    if (A4_GL_SKY[0]) {     /* [58] the last image's w | h << 16, [59] image changes, [60] frames with the
                             * bottom fill, [61] without, [62] [63] the widest and tallest, [64] its pixels */
        const uint16_t *hd = (const uint16_t *)A4_GL_SKY[3];
        uint32_t wh = hd ? (uint32_t)hd[0] | ((uint32_t)hd[1] << 16) : 0u, px = hd ? ((const uint32_t *)hd)[4] : 0u;
        if (wh != SKYCK[58] || px != SKYCK[64]) SKYCK[59]++;
        SKYCK[58] = wh; SKYCK[64] = px;
        if (A4_GL_SKY[4]) SKYCK[60]++; else SKYCK[61]++;
        if ((wh & 0xFFFFu) > SKYCK[62]) SKYCK[62] = wh & 0xFFFFu;
        if ((wh >> 16) > SKYCK[63]) SKYCK[63] = wh >> 16;
    }
    if (SKYCK[57]) { for (uint32_t i = 0; i < 10u * VP_H; i++) SKYBM[i] = 0; SKYCK[57] = 0; }
#endif
    A4_GL_SKY[0] = 0;
}
#endif
#ifdef A4_GPUSKY
/* Round 54: the backdrop on the GPU (the code before draw_prim_take). SKYS: [state] SK_NONE until the
 * frame's first sky store, SK_REC (recording for the GPU), SK_SW (the routine's own stores ran, or
 * the recorded ones were replayed in software), SK_GPU (drawn on the GPU at the frame's first triangle);
 * back to SK_NONE at the frame's composite. */
#if defined(A4_SKYSKIP) || !defined(A4_IMM) || !defined(A4_TAKEBB) || CLIP_TOP != 0 || defined(A4_DUALCAP) || defined(A4_DEFER)
#error "A4_GPUSKY: the immediate composite of every row (CLIP_TOP 0), billboards on the GPU; not with A4_SKYSKIP, A4_DUALCAP, A4_DEFER"
#endif
enum { SK_NONE, SK_REC, SK_SW, SK_GPU };
struct skys {
    uint32_t state, why, fb, hdr, flag, yb;    /* why: the reason a frame stayed software (sky_decide); flag:
                                                * the bottom fill's; yb: the first row the GPU's backdrop
                                                * does not cover (VP_H with the bottom fill) */
    uint32_t top_a, top_b, top_c;              /* the top fill [a, b), its colour pair; b 0: not reached */
    uint32_t bot_a, bot_b, bot_c;              /* the bottom fill */
    uint32_t nrun, lr[3], dst[3], src[3], n[3], rows[3], sst[3];   /* a run of band rows per memmove site */
    uint32_t tex, tw2, th2, tpix, twh, thash;  /* the sky texture: its GL name, size (log2), what it holds */
    uint32_t p0;                               /* the frame's prims once its start (backdrop, list) is drawn */
    uint32_t bb2f, bb2n;                       /* round 88: the frame of the last +3059E call, calls seen */
    uint32_t put;                              /* round 89 (SKY_DUE): the recorded stores put in this frame */
};
#define SKYS ((volatile struct skys *)0x00412840u)
_Static_assert(0x00412840u + sizeof(struct skys) <= 0x00412A00u, "the sky record past its block (A4_PERF at 0x412C00)");
/* rows [0, sky_rows) hold the GPU's backdrop this frame (0: none). Without the bottom fill the rows below
 * the band keep the last frame's pixels where nothing is drawn, so software keeps its copy of a blended
 * triangle or billboard that reaches them. */
static inline uint32_t sky_rows(volatile struct glr *s) { return SKYS->state == SK_GPU && !s->flushed ? SKYS->yb : 0u; }
#ifdef A4_SKYCHECK
/* rows [y0, y1] software draws a copy into by design (a blended triangle or billboard reaching below the
 * backdrop): A4_SKYCHECK's row test leaves them out (0x460000: 240 hashes, the armed word, 8 mask words) */
static void sky_check_expect(int32_t y0, int32_t y1)
{
    volatile uint32_t *m = (volatile uint32_t *)0x00460000u + VP_H + 1;
#ifdef A4_SKYCHECK_MARGIN
    y0 -= (A4_SKYCHECK_MARGIN); y1 += (A4_SKYCHECK_MARGIN);   /* bench: are the rows left over a row or two off? */
#endif
    if (y0 < 0) y0 = 0;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
    for (int32_t y = y0; y <= y1; y++) m[y >> 5] |= 1u << (y & 31);
}
#endif
#endif
#ifdef A4_BLDEFER
/* Round 89 (toward 30 fps; pf96: the game's alpha span +33EA8 4.3% of the bench frame in night Paris). The blended
 * classes' software copies kept below the GPU's sky (a triangle reaching below the backdrop's rows) are few and big --
 * a tree passing the camera, ~170 rows, up to the whole screen, ~0.9 a render -- and the composite covers ~97.5% of
 * their rows (dc96: 2.5% of the rows hold a pixel the GPU left undrawn). Such a copy is no longer drawn at its turn: it
 * is listed with a copy of what the game's path reads (the primitive's first 13 words, its three corners' first 6 --
 * bk97: the game's own may change before the composite), and after the composite the game's path draws it again from
 * that copy on the rows with a pixel still undrawn only (the span calls filtered, a4_span_a / a4_span_d), each such
 * row kept first and put back wherever the GPU drew or the crack fill wrote. The listed copies keep their order; any
 * other software draw into the frame before the composite (a triangle left to software, a billboard's blit over a
 * listed copy, the two-scale blit) has the game draw the list first, whole, as before; a billboard's blit or an
 * anti-aliased line over a listed copy has every listed copy drawn on its rows only (a band, logged so that those rows
 * are not drawn again). CRK1 [40] copies listed, [41] drawn again after the composite, [42] rows drawn again (low
 * half; high half: rows drawn in bands), [43] copies drawn whole before another software draw (low half), [44] lists dropped (a
 * frame that never composited; high half: copies drawn in bands; [43]'s high half: copies a band left alone, their
 * rows there drawn by an earlier band). State at 0x460000 (only the bench's checks use it otherwise): [0]
 * the frame, [1] entries, [2] the replay mode (1: whole, 2: the rows with a hole), [3] the hook's flags, [4] the
 * hook's call (a cut triangle's pieces are one call), [5] 'DEF1', [8..15] the rows with a hole; the hole mask at
 * 0x461400 (a bit a pixel: undrawn and not filled), the row kept at 0x463A00; 128 entries of 36 words past the old
 * scratch, at 0x5C4000 (A4_SCRATCH_SIZE 0x1C8000: [0] the call, [1] flags, [2] y0 | y1 << 16, [3] x0 | x1 << 16, [4]
 * ctx, [5..17] the primitive with its corner words pointing at [18..35], the corners; bk97: 32 overflowed with the
 * additive glows, ~11 a composite and some frames many more). */
#if !defined(A4_GPUSKY) || !defined(A4_LINEFILL) || !defined(A4_PX6) || !defined(A4_IMM) || !defined(A4_LEAN) \
    || defined(A4_BLENDCEN) || defined(A4_CECHECK) || defined(A4_BBCHECK) || defined(A4_DEFERCEN) || defined(A4_COPYCEN) \
    || defined(A4_M1SKYFACE) || defined(A4_M1MAPCHG) || defined(A4_CARWHY) || defined(A4_M1SKYCEN) || defined(A4_DARKCEN) \
    || defined(A4_OBJMODECEN) || defined(A4_F40CEN) || defined(A4_M1PDCEN) || defined(A4_DUALCAP) || defined(A4_LINEFILLVIS) \
    || defined(A4_SKYCHECK)
#error "A4_BLDEFER needs the GPU sky, the crack fill, the ARMv6 composite and the lean path; state at 0x460000 (A4_SKYCHECK's row hashes too), CRK1 [40..44]"
#endif
#if defined(A4_DEFERGATE) && (defined(A4_SKYGATE) || defined(A4_SKYRGATE) || defined(A4_BLDEFERCHK))
#error "A4_DEFERGATE uses A4_SKYGATE's gate word; build it alone"
#endif
#if defined(A4_BLDEFERCHK) && (defined(A4_BLURCHECK) || defined(A4_SNOWCHECK) || defined(A4_BBPROBE) \
    || defined(A4_FLAGHIST) || defined(A4_SWHIST) || defined(A4_REMADEPROBE))
#error "A4_BLDEFERCHK keeps screens at 0x5C4000 and its notes in 0x412D00's table (build it without A4_BBPROBE)"
#endif
#define DEF ((volatile uint32_t *)0x00460000u)
#define DEF_MAGIC 0x31464544u
#define DEF_N 128u
#define DEF_W 36u
#define DEF_E(k) ((volatile uint32_t *)0x005C4000u + (uint32_t)(k) * DEF_W)
#define DEF_HM(y) ((volatile uint32_t *)0x00461400u + (uint32_t)(y) * (VP_W / 32u))
#define DEF_ROW ((volatile uint16_t *)0x00463A00u)
#define DEF_BAND ((volatile uint32_t *)0x005C8800u)   /* [0] bands, then (y0 | y1 << 16, entries listed then) */
#define DEF_BN 127u
#define DEF_DR ((volatile uint32_t *)0x005C8C00u)     /* the copy being drawn: its rows drawn already, by a band */
#define DEF_BR ((volatile uint32_t *)0x005C8C20u)     /* a band's rows, for the span calls: [0] y0, [1] y1 */
_Static_assert(0x005C8800u + (1u + DEF_BN * 2u) * 4u <= 0x005C8C00u && 0x005C8C20u + 8u <= 0x005C9000u, "the bands");
_Static_assert(0x005C4000u + DEF_N * DEF_W * 4u <= 0x005C8800u && 0x00461400u + VP_H * (VP_W / 32u) * 4u <= 0x00463A00u
               && 0x00463A00u + VP_W * 2u <= 0x00463C80u, "the deferral's state: below GOBJ_BASE 0x464000, the entries to 0x5C9000");
extern const int32_t a4_dprim, a4_spana, a4_spand;   /* a4_gl.s: target - (the word), patched by the injector */
typedef int (*def_prim_fn)(uint32_t *, uint32_t *, uint32_t);
typedef uint32_t (*def_span_fn)(uint32_t, uint32_t, uint32_t, uint32_t);
static inline uint32_t def_n(void) { return DEF[5] == DEF_MAGIC ? DEF[1] : 0u; }
static void def_init(void) { for (uint32_t k = 0; k < 16u; k++) DEF[k] = 0; DEF[5] = DEF_MAGIC; }
static inline def_prim_fn def_dp(void) { return (def_prim_fn)((uint32_t)(uintptr_t)&a4_dprim + (uint32_t)a4_dprim); }
#ifdef A4_BLDEFERCHK
/* bench: A4_BLDEFER's check, three counts that must stay 0. (1) each listed copy drawn by the game's path into a cleared
 * screen of its own (0x5C4000) twice -- at its turn from the game's primitive, and when drawn again from the copy --
 * and its rectangle hashed: CRK1 [45] low half differing, high half compared. (2) the screen kept when a list starts
 * (0x5E9800); at the composite each pixel of a listed copy's rectangle changed since is marked (0x60F000); after the
 * composite and the fill, [46] such pixels that are holes (another software write after a copy's turn, now under the
 * copy instead of over it). (3) at an early draw of the list, [47] the pixels of its rectangles changed since the list
 * started. (2) and (3) count only copies whose rectangle on the screen changed after their own turn (its hash then,
 * DFK_B): a change before it is in the order it was. Notes at 0x412D00 (A4_BBPROBE's table, which the capture writes):
 * [0] 'DFK1', [1] changed holes noted, 6 words each from [2] (x | y << 16, screen | kept << 16, frame, kind | k << 8 |
 * n << 16, entry y, entry x; 12 kept, to [73]), [74] render differences noted, 5 words each from [75] (flags, call,
 * entry y, entry x, hash at the turn; 4 kept, to [94]), [95..100] early draws by cause (def_flush's why), [101] changes
 * before one noted, 7 words each from [102] (2 kept, to [115]); [119] hole pixels the composite or the fill wrote (must
 * be 0), [120] undrawn pixels taken as filled but left as they were (a fill of an equal colour, else a fault), [121]
 * span writes outside the columns kept (must be 0). A4_SCRATCH_SIZE 0x23F000 or more (injector.py). */
#define DFK_SCR ((volatile uint16_t *)0x005C9000u)
#define DFK_SNAP ((volatile uint16_t *)0x005EE800u)
#define DFK_CHG(y) ((volatile uint32_t *)0x00614000u + (uint32_t)(y) * (VP_W / 32u))
#define DFK_H ((volatile uint32_t *)0x00616600u)
#define DFK_B ((volatile uint32_t *)0x00616800u)
#define DFK_NOTE ((volatile uint32_t *)0x00412D00u)
#define DFK_BBL ((volatile uint32_t *)0x00616A00u)   /* [0] n, then (the hook's call, x0 | y0 << 16, x1 | y1 << 16) */
#define DFK_WL ((volatile uint32_t *)0x0063F000u)    /* the lines' and billboards' writes since the list began: [0] n,
                                                      * then (the hook's call then, x0 | y0 << 16, x1 | y1 << 16 incl.) */
#define DFK_WN 256u
#define DFK_PRE ((volatile uint16_t *)0x00617000u)   /* the screen before the composite */
#define DFK_HM0 ((volatile uint32_t *)0x0063C800u)   /* the undrawn masks before the fill's pixels are taken out */
_Static_assert(0x00617000u + VP_H * FB_STRIDE * 2u <= 0x0063C800u && 0x0063C800u + VP_H * (VP_W / 32u) * 4u <= 0x0063F000u
               && 0x0063F000u + (1u + DFK_WN * 3u) * 4u <= 0x00640000u, "the check's screen before the composite, masks, log");
/* a software write into the screen while copies are listed (a line's or a billboard's), logged with the hook's call:
 * a pixel it changed before a copy's turn is not a change after it (the screen kept at the list's start predates it) */
static void dfk_wlog(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > VP_W - 1) x1 = VP_W - 1;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
    if (x0 > x1 || y0 > y1) return;
    const uint32_t n = DFK_WL[0];
    if (n < DFK_WN) { volatile uint32_t *w = DFK_WL + 1u + n * 3u; w[0] = DEF[4]; w[1] = (uint32_t)x0 | (uint32_t)y0 << 16; w[2] = (uint32_t)x1 | (uint32_t)y1 << 16; }
    DFK_WL[0] = n + 1u;
}
/* (x, y) written by a logged write before the hook's call t */
static int dfk_before(uint32_t x, uint32_t y, uint32_t t)
{
    for (uint32_t i = 0, n = DFK_WL[0] < DFK_WN ? DFK_WL[0] : DFK_WN; i < n; i++) {
        volatile uint32_t *w = DFK_WL + 1u + i * 3u;
        if (w[0] < t && x >= (w[1] & 0xFFFFu) && x <= (w[2] & 0xFFFFu) && y >= (w[1] >> 16) && y <= (w[2] >> 16)) return 1;
    }
    return 0;
}
_Static_assert(0x00616A00u + (1u + 64u * 3u) * 4u <= 0x00617000u, "the billboards' log");
_Static_assert(0x005C9000u + VP_H * FB_STRIDE * 2u <= 0x005EE800u && 0x005EE800u + VP_H * FB_STRIDE * 2u <= 0x00614000u
               && 0x00614000u + VP_H * (VP_W / 32u) * 4u <= 0x00616600u && 0x00616600u + DEF_N * 4u <= 0x00616800u
               && 0x00616800u + DEF_N * 4u <= 0x00617000u, "the check's screens and hashes");
/* the hash of entry k's rectangle on the screen */
static uint32_t dfk_box(volatile uint32_t *e)
{
    const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    uint32_t h = 0x811C9DC5u;
    for (uint32_t y = e[2] & 0xFFFFu; y <= e[2] >> 16; y++)
        for (uint32_t x = e[3] & 0xFFFFu; x <= e[3] >> 16; x++) h = (h ^ fb[y * FB_STRIDE + x]) * 0x01000193u;
    return h;
}
static void dfk_note_init(void) { if (DFK_NOTE[0] != 0x314B4644u) { for (uint32_t k = 1; k < 122u; k++) DFK_NOTE[k] = 0; DFK_NOTE[0] = 0x314B4644u; } }
/* the game's path draws desc into the cleared screen DFK_SCR; the hash of rectangle e[2] x e[3] */
static uint32_t dfk_render(volatile uint32_t *e, uint32_t *desc)
{
    const uint32_t y0 = e[2] & 0xFFFFu, y1 = e[2] >> 16, x0 = e[3] & 0xFFFFu, x1 = e[3] >> 16;
    for (uint32_t y = y0; y <= y1; y++) for (uint32_t x = x0; x <= x1; x++) DFK_SCR[y * FB_STRIDE + x] = 0;
    uint32_t *ctx = (uint32_t *)e[4];
    const uint32_t fb = ctx[0x4c / 4], md = DEF[2];
    ctx[0x4c / 4] = (uint32_t)(uintptr_t)DFK_SCR;
    DEF[2] = 1u;
    def_dp()(ctx, desc, e[1]);
    DEF[2] = md;
    ctx[0x4c / 4] = fb;
    uint32_t h = 0x811C9DC5u;
    for (uint32_t y = y0; y <= y1; y++) for (uint32_t x = x0; x <= x1; x++) h = (h ^ DFK_SCR[y * FB_STRIDE + x]) * 0x01000193u;
    return h;
}
static void dfk_cmp(uint32_t k)
{
    volatile uint32_t *e = DEF_E(k), *C = crk_get();
    C[45] += 0x10000u;
    const uint32_t h = dfk_render(e, (uint32_t *)(e + 5));
    if (h != DFK_H[k]) {
        C[45]++;
        dfk_note_init();
        const uint32_t n = DFK_NOTE[74];
        if (n < 4u) { volatile uint32_t *q = DFK_NOTE + 75u + n * 5u; q[0] = e[1]; q[1] = e[0]; q[2] = e[2]; q[3] = e[3]; q[4] = DFK_H[k]; }
        DFK_NOTE[74] = n + 1u;
    }
}
static void dfk_snap(void)
{
    const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    for (uint32_t i = 0; i < (uint32_t)VP_H * FB_STRIDE; i++) DFK_SNAP[i] = fb[i];
}
/* the pixels of entry k's rectangle on rows [ya, yb] that differ from the screen kept */
static uint32_t dfk_diff_rows(uint32_t k, uint32_t ya, uint32_t yb)
{
    volatile uint32_t *e = DEF_E(k);
    const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    uint32_t n = 0;
    for (uint32_t y = (e[2] & 0xFFFFu) > ya ? e[2] & 0xFFFFu : ya; y <= e[2] >> 16 && y <= yb; y++) {
        if ((DEF_DR[y >> 5] >> (y & 31u)) & 1u) continue;   /* a band drew the copy there: what follows is after it */
        for (uint32_t x = e[3] & 0xFFFFu; x <= e[3] >> 16; x++)
            n += fb[y * FB_STRIDE + x] != DFK_SNAP[y * FB_STRIDE + x] && !dfk_before(x, y, e[0]);
    }
    return n;
}
static void dfk_resnap(uint32_t ya, uint32_t yb)
{
    const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    for (uint32_t i = ya * FB_STRIDE; i < (yb + 1u) * FB_STRIDE; i++) DFK_SNAP[i] = fb[i];
}
/* the pixels of entry k's rectangle that differ from the screen kept; mark: into DFK_CHG */
static uint32_t dfk_diff(uint32_t k, int mark)
{
    volatile uint32_t *e = DEF_E(k);
    const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    uint32_t n = 0;
    for (uint32_t y = e[2] & 0xFFFFu; y <= e[2] >> 16; y++) {
        if (mark && ((DEF_DR[y >> 5] >> (y & 31u)) & 1u)) continue;   /* a band drew the copy there */
        for (uint32_t x = e[3] & 0xFFFFu; x <= e[3] >> 16; x++)
            if (fb[y * FB_STRIDE + x] != DFK_SNAP[y * FB_STRIDE + x] && !dfk_before(x, y, e[0])) {
                n++;
                if (mark) DFK_CHG(y)[x >> 5] |= 1u << (x & 31u);
            }
    }
    return n;
}
#endif
/* entry k's rows the bands drew already (those after it was listed), into DEF_DR; 1 if any */
static uint32_t def_dr(uint32_t k)
{
    uint32_t any = 0;
    for (uint32_t w = 0; w < 8u; w++) DEF_DR[w] = 0;
    for (uint32_t b = 0, nb = DEF_BAND[0]; b < nb; b++) {
        if (DEF_BAND[2u + 2u * b] <= k) continue;   /* listed after the band */
        const uint32_t ya = DEF_BAND[1u + 2u * b] & 0xFFFFu, yb = DEF_BAND[1u + 2u * b] >> 16;
        for (uint32_t y = ya; y <= yb; y++) DEF_DR[y >> 5] |= 1u << (y & 31u);
        any = 1;
    }
    return any;
}
/* the game draws entry k from its copy: mode 1 whole, 2 the rows with a hole, 3 the rows of DEF_BR -- neither of the
 * last two on a row a band drew already */
static void def_draw(uint32_t k, uint32_t mode)
{
    volatile uint32_t *e = DEF_E(k);
    DEF[6] = e[3] & 0xFFFFu; DEF[7] = e[3] >> 16;    /* the span's columns, for its row kept */
    DEF[2] = mode;
    def_dp()((uint32_t *)e[4], (uint32_t *)(e + 5), e[1]);
    DEF[2] = 0;
}
/* the game draws the listed copies now, whole and in order: another software draw into the frame comes next (why:
 * 0 the list full, 1 a triangle left to software, 2 a billboard's blit, 3 the two-scale blit, 4 no composite, 5 an
 * anti-aliased line, CFakeZAALine3DGradient's, 6 a billboard's blit and 7 a fill into the 3D surface at another row
 * length) */
static void def_flush(uint32_t why)
{
    const uint32_t n = def_n();
    if (!n) return;
#ifdef A4_BLDEFERCHK
    dfk_note_init();
    if (why < 6u) DFK_NOTE[95u + why]++; else DFK_NOTE[116] += why == 6u ? 1u : 0x10000u;   /* [116]: 6 low, 7 high */
    for (uint32_t k = 0; k < n; k++) {
        dfk_cmp(k);
        def_dr(k);
        const uint32_t d = dfk_box(DEF_E(k)) != DFK_B[k] ? dfk_diff_rows(k, 0u, VP_H - 1u) : 0u;
        crk_get()[47] += d;
        if (d && DFK_NOTE[101] < 2u) {   /* the first changed pixel of the rectangle, and the software billboard
                                          * blitted after the copy's turn nearest it */
            volatile uint32_t *e = DEF_E(k);
            const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
            for (uint32_t y = e[2] & 0xFFFFu; y <= e[2] >> 16; y++)
                for (uint32_t x = e[3] & 0xFFFFu; x <= e[3] >> 16; x++)
                    if (fb[y * FB_STRIDE + x] != DFK_SNAP[y * FB_STRIDE + x] && DFK_NOTE[101] < 2u) {
                        volatile uint32_t *q = DFK_NOTE + 102u + DFK_NOTE[101] * 7u;
                        q[0] = x | y << 16; q[1] = fb[y * FB_STRIDE + x] | (uint32_t)DFK_SNAP[y * FB_STRIDE + x] << 16;
                        q[2] = (e[1] & 0xFFFFu) | why << 16 | k << 20 | n << 26; q[3] = e[2]; q[4] = e[3];
                        q[5] = q[6] = 0xFFFFFFFFu;
                        uint32_t best = 0xFFFFFFFFu;
                        for (uint32_t b = 0; b < DFK_BBL[0] && b < 64u; b++) {
                            volatile uint32_t *r = DFK_BBL + 1u + b * 3u;
                            if (r[0] <= e[0]) continue;                 /* blitted before the copy's turn */
                            const int32_t bx0 = (int32_t)(r[1] & 0xFFFFu), by0 = (int32_t)(r[1] >> 16), bx1 = (int32_t)(r[2] & 0xFFFFu), by1 = (int32_t)(r[2] >> 16);
                            int32_t dx = (int32_t)x < bx0 ? bx0 - (int32_t)x : (int32_t)x >= bx1 ? (int32_t)x - bx1 + 1 : 0;
                            int32_t dy = (int32_t)y < by0 ? by0 - (int32_t)y : (int32_t)y >= by1 ? (int32_t)y - by1 + 1 : 0;
                            if ((uint32_t)(dx + dy) < best) { best = (uint32_t)(dx + dy); q[5] = r[1]; q[6] = r[2]; }
                        }
                        DFK_NOTE[101]++;
                        y = 0xFFFFu; break;
                    }
        }
    }
#endif
#ifdef A4_DEFERGATE
    *(volatile uint32_t *)0x005C30F0u = 0u;          /* bench: the watch's gate shut -- the list's own draws */
#endif
    if (!DEF_BAND[0]) for (uint32_t k = 0; k < n; k++) def_draw(k, 1u);
    else {                                           /* the rows a band drew stay as they are */
        DEF_BR[0] = 0; DEF_BR[1] = VP_H - 1u;
        for (uint32_t k = 0; k < n; k++) { def_dr(k); def_draw(k, 3u); }
    }
    DEF[1] = 0; DEF_BAND[0] = 0;
    crk_get()[43] += n;
}
/* a software write into rows [ya, yb] over a listed copy comes next: every listed copy drawn on those rows now, in order
 * (exact there: they come before the write, as at their turns; the other rows stay listed) */
static void def_band(int32_t ya, int32_t yb, uint32_t why)
{
    const uint32_t n = def_n();
    if (!n) return;
    if (ya < 0) ya = 0;
    if (yb > VP_H - 1) yb = VP_H - 1;
    if (ya > yb) return;
    const uint32_t nb = DEF_BAND[0];
    if (nb == DEF_BN) { def_flush(why); return; }
#ifdef A4_BLDEFERCHK
    dfk_note_init();
    DFK_NOTE[95u + (why < 6u ? why : 5u)]++;
    for (uint32_t k = 0; k < n; k++)                 /* changed since the copy's turn (or the last band), on these rows */
        if (dfk_box(DEF_E(k)) != DFK_B[k]) {
            def_dr(k);
            const uint32_t d = dfk_diff_rows(k, (uint32_t)ya, (uint32_t)yb);
            crk_get()[47] += d;
            if (d && DFK_NOTE[101] < 1u) {           /* the first such pixel: where, what, the band and its cause (one
                                                      * note: [110..113] hold the billboard nearest it) */
                volatile uint32_t *e = DEF_E(k);
                const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
                for (uint32_t y = (e[2] & 0xFFFFu) > (uint32_t)ya ? e[2] & 0xFFFFu : (uint32_t)ya; y <= e[2] >> 16 && y <= (uint32_t)yb; y++) {
                    if ((DEF_DR[y >> 5] >> (y & 31u)) & 1u) continue;
                    uint32_t x = e[3] & 0xFFFFu;
                    while (x <= e[3] >> 16 && (fb[y * FB_STRIDE + x] == DFK_SNAP[y * FB_STRIDE + x] || dfk_before(x, y, e[0]))) x++;
                    if (x > e[3] >> 16) continue;
                    volatile uint32_t *q = DFK_NOTE + 102u + DFK_NOTE[101] * 7u;
                    q[0] = x | y << 16; q[1] = fb[y * FB_STRIDE + x] | (uint32_t)DFK_SNAP[y * FB_STRIDE + x] << 16;
                    q[2] = (e[1] & 0xFFFFu) | why << 16 | k << 20 | n << 26; q[3] = e[2]; q[4] = e[3];
                    q[5] = (uint32_t)ya | (uint32_t)yb << 16; q[6] = DEF_BAND[0] | 0x80000000u;   /* a band's note */
                    {   /* the software billboards logged since the list began: the nearest to the pixel, after the turn */
                        uint32_t best = 0xFFFFFFFFu, bi = 0xFFu;
                        for (uint32_t b = 0; b < DFK_BBL[0] && b < 64u; b++) {
                            volatile uint32_t *r = DFK_BBL + 1u + b * 3u;
                            if ((r[0] & 0x3FFFFFFFu) <= e[0]) continue;
                            const int32_t bx0 = (int32_t)(r[1] & 0xFFFFu), by0 = (int32_t)(r[1] >> 16), bx1 = (int32_t)(r[2] & 0xFFFFu), by1 = (int32_t)(r[2] >> 16);
                            const int32_t dx = (int32_t)x < bx0 ? bx0 - (int32_t)x : (int32_t)x >= bx1 ? (int32_t)x - bx1 + 1 : 0;
                            const int32_t dy = (int32_t)y < by0 ? by0 - (int32_t)y : (int32_t)y >= by1 ? (int32_t)y - by1 + 1 : 0;
                            if ((uint32_t)(dx + dy) < best) { best = (uint32_t)(dx + dy); bi = b; }
                        }
                        if (bi != 0xFFu) {   /* [116..118] reused: its rect, its flags and the distance */
                            volatile uint32_t *r = DFK_BBL + 1u + bi * 3u;
                            DFK_NOTE[110] = r[1]; DFK_NOTE[111] = r[2]; DFK_NOTE[112] = (r[0] & 0xC0000000u) | (best & 0xFFFFu);
                            DFK_NOTE[113] = DFK_BBL[0];
                        }
                    }
                    DFK_NOTE[101]++;
                    break;
                }
            }
        }
#endif
    DEF_BR[0] = (uint32_t)ya; DEF_BR[1] = (uint32_t)yb;
    uint32_t drawn = 0;
    for (uint32_t k = 0; k < n; k++) {
        volatile uint32_t *e = DEF_E(k);
        const int32_t ra = (int32_t)(e[2] & 0xFFFFu) > ya ? (int32_t)(e[2] & 0xFFFFu) : ya;
        const int32_t rb = (int32_t)(e[2] >> 16) < yb ? (int32_t)(e[2] >> 16) : yb;
        if (ra > rb) continue;                       /* none of its rows in the band */
        if (def_dr(k)) {                             /* every one of them drawn by an earlier band: nothing to do */
            int32_t y = ra;
            while (y <= rb && ((DEF_DR[(uint32_t)y >> 5] >> ((uint32_t)y & 31u)) & 1u)) y++;
            if (y > rb) { crk_get()[43] += 0x10000u; continue; }
        }
        def_draw(k, 3u); drawn++;
    }
    DEF_BAND[1u + 2u * nb] = (uint32_t)ya | (uint32_t)yb << 16; DEF_BAND[2u + 2u * nb] = n;
    DEF_BAND[0] = nb + 1u;
    crk_get()[44] += drawn << 16;
#ifdef A4_BLDEFERCHK
    dfk_resnap((uint32_t)ya, (uint32_t)yb);          /* the band's own draws: the screen kept again there */
    for (uint32_t k = 0; k < n; k++) DFK_B[k] = dfk_box(DEF_E(k));
#endif
}
/* any listed copy over the rectangle [x0, x1] x [y0, y1] (inclusive) */
static int def_over(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    for (uint32_t k = 0, n = def_n(); k < n; k++) {
        volatile uint32_t *e = DEF_E(k);
        if (y0 <= (int32_t)(e[2] >> 16) && y1 >= (int32_t)(e[2] & 0xFFFFu)
            && x0 <= (int32_t)(e[3] >> 16) && x1 >= (int32_t)(e[3] & 0xFFFFu)) return 1;
    }
    return 0;
}
/* a copy leaves the composite's way: deferred while the composite will be the ARMv6 one with its masks (the N95's) */
static int def_ok(volatile struct glr *s, const uint32_t *gctx)
{
    const uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
    return DEF[5] == DEF_MAGIC && SKYS->state == SK_GPU && !s->flushed && gctx[0x4c / 4] == bb && !(bb & 3u)
        && (s->fmode & AB_NATIVE) && s->abits != 0 && s->rdfmt == GL_BGRA && s->rdtype == GL_UNSIGNED_BYTE
        && PX6_ON(s->fmode);
}
static void def_add(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc)
{
    if (DEF[1] && DEF[0] != s->frames) { DEF[1] = 0; crk_get()[44]++; }   /* a frame that never composited */
    uint32_t m = DEF[1];
    if (m && DEF_E(m - 1u)[0] == DEF[4]) return;                          /* a cut triangle's next piece */
    /* the corners as the game's path reads them (whole words: +2E56C's ldr [corner, #4]), the box on the screen */
    const int32_t *a = (const int32_t *)desc[3], *b = (const int32_t *)desc[6], *c = (const int32_t *)desc[9];
    int32_t x0 = a[0] < b[0] ? a[0] : b[0], x1 = a[0] > b[0] ? a[0] : b[0];
    int32_t y0 = a[1] < b[1] ? a[1] : b[1], y1 = a[1] > b[1] ? a[1] : b[1];
    if (c[0] < x0) x0 = c[0];
    if (c[0] > x1) x1 = c[0];
    if (c[1] < y0) y0 = c[1];
    if (c[1] > y1) y1 = c[1];
    if (x0 < 0) x0 = 0;
    if (x1 > VP_W - 1) x1 = VP_W - 1;
    if (y0 < 0) y0 = 0;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
    if (x0 > x1 || y0 > y1) return;                                          /* no pixel on the screen */
    if (m == DEF_N) { def_flush(0u); m = 0; }
    volatile uint32_t *e = DEF_E(m);
    e[0] = DEF[4]; e[1] = DEF[3]; e[2] = (uint32_t)y0 | (uint32_t)y1 << 16;
    e[3] = (uint32_t)x0 | (uint32_t)x1 << 16; e[4] = (uint32_t)(uintptr_t)gctx;
    for (uint32_t k = 0; k < 13u; k++) e[5 + k] = desc[k];
    for (uint32_t j = 0; j < 3u; j++) {
        const uint32_t *v = (const uint32_t *)desc[3u + 3u * j];
        for (uint32_t k = 0; k < 6u; k++) e[18u + 6u * j + k] = v[k];
        e[5u + 3u + 3u * j] = (uint32_t)(uintptr_t)(e + 18u + 6u * j);
    }
#ifdef A4_BLDEFERCHK
    DFK_H[m] = dfk_render(e, (uint32_t *)desc);                              /* from the game's own, at its turn */
    DFK_B[m] = dfk_box(e);
    if (!m) { dfk_snap(); DFK_BBL[0] = 0; DFK_WL[0] = 0; }
#endif
    DEF[0] = s->frames; DEF[1] = m + 1u;
    crk_get()[40]++;
#ifdef A4_DEFERGATE
    /* bench (round 89): the emulator's EKA2L1_WATCHGATE word open while copies are listed -- a watch over the surface
     * (EKA2L1_WATCHONCE) names what writes into it then (FRC4's spare words, A4_SKYGATE's) */
    if (!m) *(volatile uint32_t *)0x005C30F0u = 1u;
#endif
}
/* after the composite: the crack fill's pixels taken out of the rows' undrawn masks -- round 81's rule, from the drawn
 * masks: composited row p fills row p+1 where p and p+2 are drawn and p+1 not (with rows to p+2 composited), and rows
 * p+1, p+2 where p and p+3 are drawn and both not (rows to p+3 composited); the composite ran rows yb up to yt */
static uint32_t def_u(uint32_t y, uint32_t w)     /* row y's undrawn bits, word w (0: none) */
{
    return ((DEF[8u + (y >> 5)] >> (y & 31u)) & 1u) ? DEF_HM(y)[w] : 0u;
}
static void def_holes(uint32_t yt, uint32_t yb)
{
    /* only the rows with an undrawn pixel, top down; the two before keep their masks as composited (a row above with
     * none is all drawn) */
    uint32_t o[2][VP_W / 32], orow[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu }, t = 0;
    for (uint32_t wy = yt >> 5; wy <= yb >> 5; wy++) {
        uint32_t bits = DEF[8u + wy];
        while (bits) {
            const uint32_t y = (wy << 5) + (uint32_t)__builtin_ctz(bits);
            bits &= bits - 1u;
            if (y < yt || y > yb) continue;
            const uint32_t *p1 = orow[t ^ 1u] == y - 1u ? o[t ^ 1u] : orow[t] == y - 1u ? o[t] : 0;   /* row y-1 */
            const uint32_t *p2 = orow[t ^ 1u] == y - 2u ? o[t ^ 1u] : orow[t] == y - 2u ? o[t] : 0;   /* row y-2 */
            uint32_t any = 0;
            for (uint32_t w = 0; w < VP_W / 32; w++) {
                const uint32_t u = DEF_HM(y)[w], pb = p1 ? p1[w] : 0u, pa = p2 ? p2[w] : 0u;
                const uint32_t u1 = y + 1u <= yb ? def_u(y + 1u, w) : 0xFFFFFFFFu, u2 = y + 2u <= yb ? def_u(y + 2u, w) : 0xFFFFFFFFu;
                uint32_t f = 0;
                if (y >= yt + 1u && y + 1u <= yb) f |= ~pb & u & ~u1;                    /* c1, from row y-1 */
                if (y >= yt + 1u && y + 2u <= yb) f |= ~pb & u & u1 & ~u2;               /* c2, rows y and y+1 */
                if (y >= yt + 2u && y + 1u <= yb) f |= ~pa & pb & u & ~u1;               /* c2, rows y-1 and y */
                o[t][w] = u;
                const uint32_t h = u & ~f;
                DEF_HM(y)[w] = h;
                any |= h;
            }
            orow[t] = y; t ^= 1u;
            if (!any) DEF[8u + (y >> 5)] &= ~(1u << (y & 31u));
        }
    }
}
/* a hole (undrawn, not filled) in row y within [x0, x1] */
static int def_rowhit(uint32_t y, uint32_t x0, uint32_t x1)
{
    if (!((DEF[8u + (y >> 5)] >> (y & 31u)) & 1u)) return 0;
    volatile uint32_t *hm = DEF_HM(y);
    for (uint32_t w = x0 >> 5; w <= x1 >> 5; w++) {
        uint32_t m = hm[w];
        if (w == x0 >> 5) m &= 0xFFFFFFFFu << (x0 & 31u);
        if (w == x1 >> 5 && (x1 & 31u) != 31u) m &= (2u << (x1 & 31u)) - 1u;
        if (m) return 1;
    }
    return 0;
}
/* after the composite: the listed copies the game draws again, on the rows with a hole only */
static void def_replay(void)
{
    const uint32_t n = def_n();
    if (!n) return;
    volatile uint32_t *C = crk_get();
    DEF[1] = 0;
#ifdef A4_BLDEFERCHK
    for (uint32_t k = 0; k < n; k++) {
        volatile uint32_t *e = DEF_E(k);
        dfk_cmp(k);
        for (uint32_t y = e[2] & 0xFFFFu; y <= e[2] >> 16; y++) {
            if (!((DEF[8u + (y >> 5)] >> (y & 31u)) & 1u)) continue;
            for (uint32_t x = e[3] & 0xFFFFu; x <= e[3] >> 16; x++)
                if ((DFK_CHG(y)[x >> 5] >> (x & 31u)) & (DEF_HM(y)[x >> 5] >> (x & 31u)) & 1u) {
                    C[46]++;
                    dfk_note_init();
                    const uint32_t m = DFK_NOTE[1];
                    if (m < 12u) {
                        volatile uint32_t *q = DFK_NOTE + 2u + m * 6u;
                        const volatile uint16_t *fb = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
                        q[0] = x | y << 16; q[1] = fb[y * FB_STRIDE + x] | (uint32_t)DFK_SNAP[y * FB_STRIDE + x] << 16;
                        q[2] = DEF[0]; q[3] = (e[1] & 0xFFu) | k << 8 | n << 16; q[4] = e[2]; q[5] = e[3];
                    }
                    DFK_NOTE[1] = m + 1u;
                }
        }
    }
#endif
    for (uint32_t k = 0; k < n; k++) {
        volatile uint32_t *e = DEF_E(k);
        const uint32_t y0 = e[2] & 0xFFFFu, y1 = e[2] >> 16, x0 = e[3] & 0xFFFFu, x1 = e[3] >> 16;
        const uint32_t banded = DEF_BAND[0] ? def_dr(k) : (DEF_DR[0] = DEF_DR[1] = DEF_DR[2] = DEF_DR[3] = DEF_DR[4]
                                                          = DEF_DR[5] = DEF_DR[6] = DEF_DR[7] = 0u);
        uint32_t hit = 0;
        for (uint32_t y = y0; y <= y1 && !hit; y++)
            hit = (uint32_t)def_rowhit(y, x0, x1) && !(banded && ((DEF_DR[y >> 5] >> (y & 31u)) & 1u));
        if (!hit) continue;
        def_draw(k, 2u);
        C[41]++;
    }
    DEF_BAND[0] = 0;
}
/* the game's span calls (+2E56C's four to +33EA8, +2F358's four to +33D18): straight through, except in a replay,
 * where a row without a hole is left alone and a row with one is kept and put back where the GPU drew */
static uint32_t def_span(def_span_fn f, uint32_t ctx, uint32_t y, uint32_t e, uint32_t r3)
{
    const uint32_t md = DEF[2];
    if (md < 2u) return f(ctx, y, e, r3);
    if (y >= (uint32_t)VP_H || ((DEF_DR[y >> 5] >> (y & 31u)) & 1u)) return 0;   /* a band drew it */
    if (md == 3u) { if (y < DEF_BR[0] || y > DEF_BR[1]) return 0; crk_get()[42] += 0x10000u; return f(ctx, y, e, r3); }
    if (!((DEF[8u + (y >> 5)] >> (y & 31u)) & 1u)) return 0;
    /* the row kept by words over the copy's columns, 4 pixels wider each side (the triangle lies within its corners) */
    volatile uint32_t *row = (volatile uint32_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB + y * (FB_STRIDE / 2u);
    volatile uint32_t *kept = (volatile uint32_t *)DEF_ROW;
    const uint32_t wa = DEF[6] >= 4u ? (DEF[6] - 4u) >> 1 : 0u, wb = DEF[7] + 4u < (uint32_t)VP_W ? (DEF[7] + 4u) >> 1 : VP_W / 2u - 1u;
#ifdef A4_BLDEFERCHK
    uint16_t whole[VP_W];
    for (uint32_t x = 0; x < (uint32_t)VP_W; x++) whole[x] = ((volatile uint16_t *)row)[x];
#endif
    for (uint32_t w = wa; w <= wb; w++) kept[w] = row[w];
    const uint32_t r = f(ctx, y, e, r3);
    const volatile uint32_t *hm = DEF_HM(y);
    for (uint32_t w = wa; w <= wb; w++) {
        const uint32_t hb = (hm[w >> 4] >> ((w & 15u) * 2u)) & 3u;     /* pixels 2w, 2w+1: a hole each? */
        if (hb == 3u) continue;
        const uint32_t m = (hb & 1u ? 0xFFFFu : 0u) | (hb & 2u ? 0xFFFF0000u : 0u);   /* the holes keep the copy */
        row[w] = (row[w] & m) | (kept[w] & ~m);
    }
#ifdef A4_BLDEFERCHK
    for (uint32_t x = 0; x < (uint32_t)VP_W; x++)       /* outside the columns kept, the span must have written nothing */
        if ((x >> 1 < wa || x >> 1 > wb) && ((volatile uint16_t *)row)[x] != whole[x]) { dfk_note_init(); DFK_NOTE[121]++; }
#endif
    crk_get()[42]++;
    return r;
}
uint32_t a4_span_a(uint32_t ctx, uint32_t y, uint32_t e, uint32_t r3)
{
    return def_span((def_span_fn)((uint32_t)(uintptr_t)&a4_spana + (uint32_t)a4_spana), ctx, y, e, r3);
}
uint32_t a4_span_d(uint32_t ctx, uint32_t y, uint32_t e, uint32_t r3)
{
    return def_span((def_span_fn)((uint32_t)(uintptr_t)&a4_spand + (uint32_t)a4_spand), ctx, y, e, r3);
}
/* CFakeZAALine3DGradient's draw (+3334C) puts an anti-aliased gradient line into the screen through +2BC9A (its two
 * calls, +333A8 and +333E2), among the table's triangles and not through draw_primitive (dg97: the gated watch over
 * the surface, night Paris) -- over a listed copy it would land under the copy drawn later: the list first. +2BC9A:
 * r0 the surface (its row in pixels at +4, its pixels at +0xC), r1 and r2 the ends (x, y in pixels), r3 the clip's
 * top-left, then on the stack
 * the clip's bottom-right, the gradient, its length, 1. The line lies within its ends' box, a pixel or two wider. */
typedef uint32_t (*def_line_fn)(uint32_t, const int32_t *, const int32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
extern const int32_t a4_aaln;
uint32_t a4_aaline(uint32_t surf, const int32_t *p0, const int32_t *p1, uint32_t c0, uint32_t c1, uint32_t g, uint32_t n,
                   uint32_t one)
{
    if (def_n() && !((volatile struct glr *)A4_GL_SCRATCH)->flushed
        && ((const volatile uint32_t *)(uintptr_t)surf)[3] == *(volatile uint32_t *)A4_GL_BB) {   /* its pixels at +0xC */
        const int32_t xa = p0[0] < p1[0] ? p0[0] : p1[0], xb = p0[0] < p1[0] ? p1[0] : p0[0];
        const int32_t ya = p0[1] < p1[1] ? p0[1] : p1[1], yb = p0[1] < p1[1] ? p1[1] : p0[1];
#ifdef A4_AALINEALL
        (void)xa; (void)xb; (void)ya; (void)yb;
        def_flush(5u);                               /* bench: every line draws the list first */
#else
        if (def_over(xa - 2, ya - 2, xb + 2, yb + 2)) def_band(ya - 2, yb + 2, 5u);
#endif
#ifdef A4_BLDEFERCHK
        dfk_wlog(xa - 2, ya - 2, xb + 2, yb + 2);
#endif
    }
#ifdef A4_BLDEFERCHK
    {   dfk_note_init();                             /* bench: the last line's end and the lines counted */
        DFK_NOTE[117] = (uint32_t)p1[0] | (uint32_t)p1[1] << 16;
        DFK_NOTE[118]++; }
#endif
    return ((def_line_fn)((uint32_t)(uintptr_t)&a4_aaln + (uint32_t)a4_aaln))(surf, p0, p1, c0, c1, g, n, one);
}
#endif
static int lean_tail_cv(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, int m1, uint32_t tsaddr,
                        const void *cvp);
#ifdef A4_CLIPG
/* round 82f: cx + F x / d outside [-CLIPG, VP_W + CLIPG] or cy - F y / d outside [-CLIPG, VP_H + CLIPG] (d > 0), on the
 * view coordinates and exactly -- no projection, so nothing wraps (the game's does past +-32,767 px) */
static inline int clip_beyond_v(int32_t F, int32_t cx, int32_t cy, int32_t x, int32_t y, int32_t d)
{
    const int64_t fx = (int64_t)F * x, fy = (int64_t)F * y, dd = d;
    return fx < (int64_t)(-CLIPG - cx) * dd || fx > (int64_t)(VP_W + CLIPG - cx) * dd
        || fy > (int64_t)(cy + CLIPG) * dd || fy < (int64_t)(cy - VP_H - CLIPG) * dd;
}
#endif
static int lean_tail(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, int m1, uint32_t tsaddr)
{
#ifdef A4_CLIPG
    {   /* round 82 (the owner's video: lines and bands across the picture at a tunnel exit at top speed, drawn and
         * depth-tested): a triangle with a corner more than CLIPG pixels off the panel is cut to the band around it
         * on the CPU (a4_clip.h, perspective-correct; tools/cliptest.c) and drawn as a fan, so the MBX never clips a
         * corner 140 screens away in fixed point. CRK1 [29] triangles cut, [30] pieces drawn, [31] the farthest corner. */
        const uint32_t *vv[3] = { (const uint32_t *)desc[3], (const uint32_t *)desc[6], (const uint32_t *)desc[9] };
#ifdef A4_WRAPPROBE
        {   /* bench (phone round 82: 6,491 cut, 774 pieces; corners to 32,764): is a corner's screen word past int16, and
             * does the projection from its view coordinates (v+0xC..0x14) differ from what we read? CRK1 [40] corners
             * whose 32-bit x or y word is past int16, [41] corners (a projected mesh vertex: zw == -z') whose projection
             * differs from the int16 read by more than 2 px, [42] of those the projection inside int16 (the game's
             * reciprocal table at far depths), [43] the largest |projection|, [44] corners compared */
            volatile uint32_t *C = crk_get();
            const int32_t F = (int32_t)MESH->F, cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
            for (int i = 0; i < 3; i++) {
                const int32_t wx = (int32_t)vv[i][0], wy = (int32_t)vv[i][1];
                if (wx != (int16_t)wx || wy != (int16_t)wy) C[40]++;
                const int32_t vx = (int32_t)vv[i][3], vy = (int32_t)vv[i][4], vz = (int32_t)vv[i][5];
                if (vz >= 0 || (int32_t)vv[i][2] != -vz || F < 1) continue;
                C[44]++;
                const int64_t px = cx + clip_sdivr((int64_t)vx * F, (uint32_t)-vz), py = cy - clip_sdivr((int64_t)vy * F, (uint32_t)-vz);
                const int64_t dx = px - (int16_t)wx, dy = py - (int16_t)wy;
                if (dx > 2 || dx < -2 || dy > 2 || dy < -2) {
                    C[41]++;
                    if (px >= -32768 && px <= 32767 && py >= -32768 && py <= 32767) C[42]++;
                }
                const int64_t ap = px < 0 ? -px : px, aq = py < 0 ? -py : py, am = ap > aq ? ap : aq;
                if (am > (int64_t)C[43]) C[43] = am > 0x7FFFFFFF ? 0x7FFFFFFFu : (uint32_t)am;
            }
        }
#endif
        /* Round 82f (phone round 82: the lines stayed; 6,491 cut into 774 pieces, corners at the int16 limit; bench probe
         * b82w: the game's projection multiplies in 32 bits and keeps the product >> 16, so its screen word is the true
         * position modulo 65,536 and a corner past +-32,767 px lands on the wrong side -- its triangle drawn wrong, or
         * cut to nothing): a corner that could project that far -- nearer than 2 F or a view coordinate past int16, and
         * |F x'| or |F y'| >= 32,000 d (the game's table runs up to 0.34% high: 1.5% to spare) -- is
         * projected again with the game's own arithmetic in 64 bits (clip_proj64, 1/16 px), kept where it agrees with
         * the game's word modulo 65,536 (clip_agrees: else another camera's F, left as read), and the band test and the
         * cut use it. F is the list's, this frame's (MESH->F). CRK1 [35] corners past int16 (wraps undone), [36]
         * corners refused, [39] corners projected again. */
        const int32_t F = MESH->frame == s->frames ? (int32_t)MESH->F : 0;
        const int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
        int32_t X[3], Y[3];
        uint32_t fix = 0, ref = 0, wrp = 0;
        int giant = 0; int32_t far = 0;
        for (int i = 0; i < 3; i++) {
            const int32_t wx = (int16_t)(int32_t)vv[i][0], wy = (int16_t)(int32_t)vv[i][1];
            X[i] = wx * (1 << CLIP_FB); Y[i] = wy * (1 << CLIP_FB);
            const int32_t d = (int32_t)vv[i][2], vz = (int32_t)vv[i][5];
            if (F > 0 && d > 0 && vz == -d) {               /* a projected mesh vertex: zw == -z' */
                const int32_t vx = (int32_t)vv[i][3], vy = (int32_t)vv[i][4];
                const int64_t fx = (int64_t)F * vx, fy = (int64_t)F * vy, lim = (int64_t)32000 * d;
                if ((d < 2 * F || (uint32_t)vx + 32768u > 65535u || (uint32_t)vy + 32768u > 65535u)
                    && (fx >= lim || -fx >= lim || fy >= lim || -fy >= lim)) {   /* r82g: only where it can reach int16's edge */
                    int64_t tx, ty;
                    clip_proj64((const int32_t *)((uintptr_t)gctx + 0x2008Cu), (int32_t)gctx[0x4010C / 4],
                                (int32_t)gctx[0x40108 / 4], F, cx, cy, vx, vy, vz, &tx, &ty);
                    if (clip_agrees(tx, wx) && clip_agrees(ty, wy)) {
                        X[i] = clip_clamp(tx); Y[i] = clip_clamp(ty); fix++;
                        if ((tx >> CLIP_FB) != (int16_t)(tx >> CLIP_FB) || (ty >> CLIP_FB) != (int16_t)(ty >> CLIP_FB)) wrp++;
                    } else ref++;
                }
            }
            const int32_t x = X[i] >> CLIP_FB, y = Y[i] >> CLIP_FB;
            if (x < -CLIPG || x > VP_W + CLIPG || y < -CLIPG || y > VP_H + CLIPG) giant = 1;
            const int32_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
            if (ax > far) far = ax;
            if (ay > far) far = ay;
        }
        if (fix | ref) { volatile uint32_t *C = crk_get(); C[35] += wrp; C[36] += ref; C[39] += fix; }
        if (giant) {
            struct clipv t[3], o[CLIPV_MAX];
            for (int i = 0; i < 3; i++) {
                t[i].x = X[i];
                t[i].y = Y[i];
                t[i].z = (int32_t)vv[i][2];
                t[i].u = (int32_t)desc[4 + 3 * i]; t[i].v = (int32_t)desc[5 + 3 * i];
            }
            const int n = clip_tri(t, -CLIPG * (1 << CLIP_FB), -CLIPG * (1 << CLIP_FB), (VP_W + CLIPG) * (1 << CLIP_FB),
                                   (VP_H + CLIPG) * (1 << CLIP_FB), o);
            volatile uint32_t *C = crk_get();
            C[29]++; if (n >= 3) C[30] += (uint32_t)(n - 2); if ((uint32_t)far > C[31]) C[31] = (uint32_t)far;
#ifdef A4_WRAPREC
            if (wrp)   /* bench: only the triangles with a wrapped corner undone -- what the offline check rasterises */
#endif
#ifdef A4_STREAMCEN
            if (0)     /* bench (round 83): the census owns CUT1's place */
#endif
#if defined(A4_CARPROBE2) || defined(A4_FLUSHPROBE) || defined(A4_WHEELCEN) || defined(A4_WHEELDESC) || defined(A4_CARMESHLOG) \
    || defined(A4_TYREMAP) || defined(A4_TWINCEN) || defined(A4_LAMPSCAN)
            if (0)     /* bench (round 84): the car probe owns CUT1's place */
#endif
            {   /* 'CUT1': this cut's raw corners, the last CUT_N kept -- a mark at a gap shows what was cut in its frame */
                volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
                if (U[0] != 0x31545543u) { U[1] = 0; U[0] = 0x31545543u; }
                volatile uint32_t *w = U + 2u + (U[1] & (CUT_N - 1u)) * CUT_W;
                w[0] = (s->frames & 0xFFFFFu) | ((uint32_t)F & 0xFFFu) << 20;
                w[1] = (kind & 0xFFu) | (uint32_t)(n & 0xFF) << 8 | fix << 16 | ref << 20 | wrp << 24;
                for (int i = 0; i < 3; i++) {
                    w[2 + 5 * i] = (vv[i][0] & 0xFFFFu) | vv[i][1] << 16;
                    w[3 + 5 * i] = vv[i][2]; w[4 + 5 * i] = vv[i][3]; w[5 + 5 * i] = vv[i][4]; w[6 + 5 * i] = vv[i][5];
                    w[17 + 2 * i] = (uint32_t)X[i]; w[18 + 2 * i] = (uint32_t)Y[i];
                }
                w[23] = tsaddr;
                U[1]++;
            }
#ifdef A4_GPUSKY
            /* round 88: a blended triangle's pieces each say whether software's copy is needed (one reaching below
             * the GPU's backdrop); within it, the GPU's alone -- as an uncut triangle (to round 87 always copied) */
            int r = 1;
#else
            int r = (kind == KIND_ADD || kind == KIND_ALPHA) ? 0 : 1;
#endif
            for (int k = 1; k + 1 < n; k++) {
                const struct clipv f[3] = { o[0], o[k], o[k + 1] };
                if (!lean_tail_cv(s, gctx, desc, kind, m1, tsaddr, f)) r = 0;
            }
#if defined(A4_GPUSKY) && defined(A4_SKYCHECK)
            if (!r && (kind == KIND_ADD || kind == KIND_ALPHA)) {   /* bench: software's copy is the whole triangle */
                const uint32_t *a = (const uint32_t *)desc[3], *b = (const uint32_t *)desc[6], *c = (const uint32_t *)desc[9];
                int32_t y0 = (int16_t)(int32_t)a[1], y1 = y0;
                const int32_t yb = (int16_t)(int32_t)b[1], yc = (int16_t)(int32_t)c[1];
                if (yb < y0) y0 = yb;
                if (yb > y1) y1 = yb;
                if (yc < y0) y0 = yc;
                if (yc > y1) y1 = yc;
                sky_check_expect(y0, y1);
            }
#endif
            return r;
        }
    }
#endif
    return lean_tail_cv(s, gctx, desc, kind, m1, tsaddr, 0);
}
static int lean_tail_cv(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, int m1, uint32_t tsaddr,
                        const void *cvp)
{
    uint32_t n = s->bfill;
    if (n >= MAXT) {                                /* batch full: draw it, then refill */
        uint32_t t0 = a4_ntick(); batch_draw(n); A4_PERF[PF_DRAW] += a4_ntick() - t0;
        n = 0; s->bfill = 0;
    }
    int32_t yr[2];
    if (!lean_conv(s, gctx, desc, kind, m1, tsaddr, (int32_t *)A4_GL_POS + n * 12u, (int32_t *)A4_GL_UV + n * 6u,
                   (uint32_t *)A4_GL_TEXID + n, (int16_t *)A4_GL_TBOX + n * 4u, yr, cvp M1H_ARG(n))) return 0;
#ifdef A4_SKYCEN
    sky_note(kind, desc);
#endif
    if ((uint32_t)yr[0] < s->miny) s->miny = (uint32_t)yr[0];
    if ((uint32_t)yr[1] > s->maxy) s->maxy = (uint32_t)yr[1];
    s->bfill = n + 1;
    s->prims++;
    if (kind == KIND_FLAT) A4_PERF[PF_FLAT]++;
    else if (kind == KIND_ADD) A4_PERF[PF_ADD]++;
    else if (kind == KIND_SHAD) A4_PERF[PF_SHAD]++;
#ifdef A4_SKYSKIP
    /* round 54: a blended triangle starting at or below the sky band -- software's copy left out
     * (the composite overwrites it wherever an opaque GPU class drew: A4_SKYCEN's census) */
    if (kind == KIND_ADD || kind == KIND_ALPHA) return (uint32_t)yr[0] >= sky_row();
#endif
#ifdef A4_COPYCEN
    if (kind == KIND_ALPHA || kind == KIND_ADD) {   /* bench (round 89): CRK1 [40] alpha triangles, [41] their software
                                                     * copies kept, [42] additive, [43] kept */
        volatile uint32_t *C = crk_get();
        const uint32_t kept = !((uint32_t)yr[1] < sky_rows(s));
        if (kind == KIND_ALPHA) { C[40]++; C[41] += kept; } else { C[42]++; C[43] += kept; }
    }
#endif
#ifdef A4_GPUSKY
    /* rows the GPU's backdrop covers hold an opaque GPU colour at every pixel: software's copy of a blended
     * triangle within them would be overwritten everywhere */
#ifdef A4_SKYCHECK
    if ((kind == KIND_ADD || kind == KIND_ALPHA) && sky_rows(s) && (uint32_t)yr[1] >= sky_rows(s)) sky_check_expect(yr[0], yr[1]);
#endif
    if (kind == KIND_ADD || kind == KIND_ALPHA) {
        if ((uint32_t)yr[1] < sky_rows(s)) return 1;
#ifdef A4_BLENDCEN
        blend_note(kind == KIND_ALPHA, desc);   /* bench: the copy kept below the backdrop's rows */
#endif
#ifdef A4_BLDEFER
        if (def_ok(s, gctx)) { def_add(s, gctx, desc); return 1; }   /* round 89: drawn after the composite, where it shows */
#endif
#ifdef A4_DEFERCEN
        if (SKYS->state == SK_GPU && !s->flushed) {
            if (DFC[0] != s->frames) dfc_reset(s->frames);
            const uint32_t m = DFC[1];
            if (m < DFC_N && !(m && DFC[16 + (m - 1u) * 4u + 3u] == (uint32_t)(uintptr_t)desc)) {
                const uint32_t *a = (const uint32_t *)desc[3], *b = (const uint32_t *)desc[6], *c = (const uint32_t *)desc[9];
                int32_t xa = (int16_t)(int32_t)a[0], xb = (int16_t)(int32_t)b[0], xc = (int16_t)(int32_t)c[0];
                int32_t lo = xa < xb ? xa : xb, hi = xa > xb ? xa : xb;
                if (xc < lo) lo = xc;
                if (xc > hi) hi = xc;
                if (lo < 0) lo = 0;
                if (hi > VP_W - 1) hi = VP_W - 1;
                volatile uint32_t *e = DFC + 16u + m * 4u;
                e[0] = (uint32_t)yr[0] | (uint32_t)yr[1] << 16; e[1] = (uint32_t)lo | (uint32_t)hi << 16;
                e[2] = kind; e[3] = (uint32_t)(uintptr_t)desc;
                DFC[1] = m + 1u;
            }
        }
#endif
        return 0;
    }
#endif
#ifdef A4_BLENDCEN
    if (kind == KIND_ADD || kind == KIND_ALPHA) blend_note(kind == KIND_ALPHA, desc);   /* bench: its software copy */
#endif
    return (kind == KIND_ADD || kind == KIND_ALPHA) ? 0 : 1;
}
#elif defined(A4_LEAN)
#error "A4_LEAN is written for A4_HPERSP + A4_REORDER + A4_IMM"
#endif

#ifdef A4_DEFER
/* Round 22: the hook only records. Its phone cost is ~2,400 cycles a triangle for ~440
 * instructions (rounds 18-21) -- stalls, not work; one cause that fits the size is the
 * hook's ~1.8 KB of code evicted from the 16 KB instruction cache between the game's
 * per-triangle calls, which a tight loop over a whole batch would not suffer (a guess:
 * the A/B against the lean path is the measurement). defer_take writes the triangle's raw
 * record (16 words) into its batch slot -- the POS/UV region, unused in this mode -- and
 * batch_draw converts every record of the batch in one pass, then writes each run's
 * vertices straight into the reorder's arrays (no copy). Triangle record: [0] kind |
 * m1 << 4, [1] the texture word, [2] [3] ctx[0x5c] and m1_table(ctx) for mode 1 (the
 * context describes another object by the time the batch is drawn), [4..6] x | y << 16
 * (int16, as the game's), [7..9] the depths, [10..15] the texcoord words. Quad record
 * (quad_push): [0] DEF_QUAD, [1] its TEXID, [2] [3] its box (x | y << 16, inclusive),
 * [4..9] the three vertices' (x, y), [10..15] their (s, t). */
#define DEF_W 16u
#define DEF_QUAD 0x20u
#define DEF_DROP 0xFFFFFFFFu     /* a record whose texture failed at the batch: not drawn */
#define DEFR(n) ((uint32_t *)A4_GL_POS + (n) * DEF_W)
_Static_assert(DEF_W * 4u * MAXT <= 3u * MAXT * (POSC * POSB + UVC * 4u), "records past the POS/UV region");
static int defer_take(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, int m1, uint32_t tsaddr)
{
    if (kind != KIND_SHAD && kind != KIND_FLAT) {      /* what tex_index refuses at once: software */
        const uint32_t *ts = (const uint32_t *)tsaddr;
        if (!ts[TS_PIX] || ts[1] + 1 > 1024u || ts[2] + 1 > 1024u) return 0;
    }
    uint32_t n = s->bfill;
    if (n >= MAXT) {
        uint32_t t0 = a4_ntick(); batch_draw(n); A4_PERF[PF_DRAW] += a4_ntick() - t0;
        n = 0; s->bfill = 0;
    }
    uint32_t *r = DEFR(n);
    const uint32_t *v0 = (const uint32_t *)desc[3], *v1 = (const uint32_t *)desc[6], *v2 = (const uint32_t *)desc[9];
    r[0] = kind | ((uint32_t)m1 << 4);
    r[1] = tsaddr;
    if (m1 && kind != KIND_ALPHA) { r[2] = gctx[0x5c / 4]; r[3] = (uint32_t)(uintptr_t)m1_table(gctx); }
    else r[2] = r[3] = 0;
    r[4] = (v0[0] & 0xFFFFu) | (v0[1] << 16); r[5] = (v1[0] & 0xFFFFu) | (v1[1] << 16); r[6] = (v2[0] & 0xFFFFu) | (v2[1] << 16);
    r[7] = v0[2]; r[8] = v1[2]; r[9] = v2[2];
    r[10] = desc[4]; r[11] = desc[5]; r[12] = desc[7]; r[13] = desc[8]; r[14] = desc[10]; r[15] = desc[11];
#ifdef A4_DEFERCHECK
    {   /* bench: what the lean path makes of this triangle now, for batch_draw to compare */
        int32_t yr[2];
        uint32_t *sh = (uint32_t *)0x00423000u + n * 24u;    /* pos 12, uv 6, id, box 2, ok, rows 2 */
        sh[19] = lean_conv(s, gctx, desc, kind, m1, tsaddr, (int32_t *)sh, (int32_t *)sh + 12, sh + 18,
                           (int16_t *)(sh + 20), yr, 0 M1H_ARG(M1H_NONE));
        sh[22] = (uint32_t)yr[0]; sh[23] = (uint32_t)yr[1];
    }
#endif
    s->bfill = n + 1;
    s->prims++;
    return (kind == KIND_ADD || kind == KIND_ALPHA) ? 0 : 1;
}
#endif

#ifdef A4_MESH
extern const int32_t a4_otins, a4_tfvt;      /* a4_gl.s: target - (the word), patched by the injector */
#define MESH_FITS(a) ((uint32_t)((int32_t)(a) + 32768) < 65536u)
/* A face the mesh routine passed its culls, into the frame's list: 1 = taken (the ordering
 * table never sees it). Taken: a TFace (its vtable; not a TFakeZFace), in one of the three
 * classes the mesh routine gives (map 2: 0x4001 perspective, 0x4000 default, 0x104000
 * default in span mode 1 -- all three with the 2D back-face bit, which the list's draw
 * does with GL_CULL_FACE; anything else, the near-clip variants among them, goes to the
 * table), a texture tex_index would take, its three vertices at z' <= -ZK (so the GPU
 * never clips at the near plane: z_ndc = ZK/-z' <= 1) and every coordinate in int16. The
 * mode is the window's (A4_PERF), not s->fmode, which the frame's first triangle sets
 * after these inserts. */
static int mesh_fallback(const uint32_t *gctx, int32_t F, const int32_t *v0, const int32_t *v1, const int32_t *v2) __attribute__((unused));
static void mesh_scr(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy, int32_t x, int32_t y, int32_t z,
                     int32_t *sx, int32_t *sy);
#ifdef A4_MESHMEMO
/* Round 50: each face's three corners were projected (mesh_scr, and for the perspective class mesh_sy
 * and persp_rt again) at every face that shares them -- each a read of a 128 KB table of the game's,
 * a data-cache miss more often than not (the cycle profile's hottest loads). Both are pure functions of
 * the corner's view x' y' z' and the frame's projection (gctx, F, the screen centre: fixed while a
 * frame's list is gathered, mesh_take refuses another camera), so a corner's are kept, keyed by its
 * exact coordinates and the call of the mesh routine it was met in (MC1: kept for the frame it was not
 * exact -- the game's tables behind the projection change between meshes; within a call of +349F8 nothing
 * changes them): the same numbers, worked out once. 128 entries of 32 bytes at 0x452000 (free in a 3x-engine
 * build: the half-step machinery that uses it cannot be built with it); the call count at 0x451FFC, bumped
 * by the lifted +349F8 at its entry (edits.py ALWAYS), so the memo needs the lifted mesh routine. */
#include "a4_memo.h"
#if !defined(A4_HALFSPEC) && (defined(A4_MESHSTATE) || defined(A4_MESHCHECK))
#error "A4_MESHMEMO keeps its table at 0x451FFC-0x453000, which that uses"
#endif
#if defined(A4_HALFSPEC) && (defined(A4_LIFTCHECK) || defined(A4_CECHECK) || defined(A4_BBCHECK) || defined(A4_PAINTCHECK_BIG))
#error "A4_MESHMEMO in a half-step build keeps its table at 0x460000-0x461004 (a4_memo.h), where that check keeps its buffers"
#endif
/* round 53: the memo is used only while the lifted mesh routine runs -- the game's own one bumps no generation, and
 * a corner kept under the last lifted call would be taken for one of its */
#ifdef A4_ABCYCLE13
#define MEMO_ON() ((A4_PERF[PF_MODE] & (AB_FRONT | AB_MEMO)) == (AB_FRONT | AB_MEMO))
#else
#define MEMO_ON() 1
#endif
#if !defined(A4_ENGINE) || !(defined(A4_ENG_ALL) || defined(A4_ENG_349F8))
#error "A4_MESHMEMO is kept per call of the lifted mesh routine: build it with A4_ENGINE and A4_ENG_349F8 (or ALL)"
#endif
struct mvtx { int32_t x, y, z, sx, sy, prt; uint32_t stamp, hasprt; };
#define MVT ((struct mvtx *)A4_MEMO_TABLE)
#define MVN 128u
static int32_t persp_rt(const uint32_t *gctx, int32_t z);
static void mesh_scr(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy, int32_t x, int32_t y, int32_t z,
                     int32_t *sx, int32_t *sy);
/* A corner's kept numbers are copied out (struct mpt): MC1 and MC2 found the kept ones wrong on 1-3% of
 * faces, and the cause was here -- a pointer into the table, overwritten by the next corner of the same
 * face when the two hash to one slot. */
struct mpt { int32_t z, sx, sy; struct mvtx *e; };
static inline struct mvtx *mesh_vtx_e(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy, const int32_t *v, uint32_t stamp)
{
    const int32_t x = v[3], y = v[4], z = v[5];
    struct mvtx *e = MVT + ((((uint32_t)x * 0x9E3779B1u) ^ ((uint32_t)y * 0x85EBCA77u) ^ ((uint32_t)z * 0xC2B2AE3Du)) >> 25);
    if (e->stamp != stamp || e->x != x || e->y != y || e->z != z) {
        e->x = x; e->y = y; e->z = z; e->stamp = stamp; e->hasprt = 0;
        mesh_scr(gctx, F, cx, cy, x, y, z, &e->sx, &e->sy);
    }
#ifdef A4_MEMOCHECK
    else ((volatile uint32_t *)0x00412D00u)[103]++;
#endif
    return e;
}
static inline struct mpt mesh_vtx(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy, const int32_t *v, uint32_t stamp)
{
    struct mvtx *e = mesh_vtx_e(gctx, F, cx, cy, v, stamp);
    struct mpt p = { v[5], e->sx, e->sy, e };
    return p;
}
/* a corner's perspective term: kept with it while its entry still holds it (same coordinates), else
 * worked out (the entry may have gone to another corner since) */
static inline int32_t mesh_vprt(const uint32_t *gctx, const struct mpt *p, const int32_t *v)
{
    struct mvtx *e = p->e;
    if (e->x == v[3] && e->y == v[4] && e->z == v[5]) {
        if (!e->hasprt) { e->prt = persp_rt(gctx, -e->z); e->hasprt = 1; }
        return e->prt;
    }
    return persp_rt(gctx, -p->z);
}
/* mesh_fallback on the kept corners: the same rule, the same numbers */
static int mesh_fallback_m(const uint32_t *gctx, const struct mpt *e0, const struct mpt *e1, const struct mpt *e2,
                           const int32_t *v0, const int32_t *v1, const int32_t *v2)
{
    int32_t y0 = e0->sy, y1 = e1->sy, y2 = e2->sy;
    const struct mpt *et, *ea, *eb;                 /* 0x2ff60's first output, branch for branch */
    const int32_t *vt, *va, *vb;
    if (y0 <= y1) { if (y1 <= y2 || y0 <= y2) { et = e0; ea = e1; eb = e2; vt = v0; va = v1; vb = v2; } else { et = e2; ea = e0; eb = e1; vt = v2; va = v0; vb = v1; } }
    else { if (y2 >= y0 || y2 > y1) { et = e1; ea = e0; eb = e2; vt = v1; va = v0; vb = v2; } else { et = e2; ea = e0; eb = e1; vt = v2; va = v0; vb = v1; } }
    if (-et->z <= 500) return 0;
    int32_t q = mesh_vprt(gctx, et, vt);
    uint32_t d1 = (uint32_t)(mesh_vprt(gctx, ea, va) - q), d2 = (uint32_t)(mesh_vprt(gctx, eb, vb) - q);
    return (int32_t)(d1 * d1 + d2 * d2) < 100;
}
#endif
#ifdef A4_TAKE2
#define mesh_take mesh_take_ref    /* round 54: the insert as it was -- A4_TAKECHECK's reference */
static int mesh_take(uint32_t *cam, const uint32_t *face) __attribute__((unused));
#endif
static int mesh_take(uint32_t *cam, const uint32_t *face)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile struct mesh *m = MESH;
    if ((A4_PERF[PF_MODE] & (AB_MESH | AB_LEAN | AB_DEFER)) != (AB_MESH | AB_LEAN)
        || s->up != A4_GL_MAGIC || !s->zbits || !s->abits) return 0;
    if (m->frame != s->frames) {                    /* the frame's first insert */
#ifdef A4_MESHCHECK
        for (uint32_t j = 0; j < MESH_HN; j++) { MESH_H[j] = 0; MESH_FH[j] = 0; }   /* the last frame's out of
                                                     * the hashes (all of it: a deletion would cut probe chains) */
#endif
        m->frame = s->frames; m->n = 0; m->drawn = 0;
        m->cam = (uint32_t)(uintptr_t)cam; m->F = cam[1];
        m->qlo = 0xFFFFu; m->qhi = 0;
    }
    uint32_t n = m->n;
    if (m->drawn || m->cam != (uint32_t)(uintptr_t)cam || n >= MESH_MAXT) return 0;
    if (face[0] != (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt) return 0;
    uint32_t fl = face[1], m1;
    if (fl == 0x4001u || fl == 0x4000u) m1 = 0;
#ifdef A4_MESH_M1
    else if (fl == 0x104000u) m1 = 1;
#endif
    else return 0;
    /* The mode-1 class (0x104000) stays in the table unless A4_MESH_M1: its "table" is the
     * render target itself (ctx[0x60] == ctx[0x4c]), so its bake samples the frame as it
     * stands when the face is drawn -- late in the walk for the player's car, whose paint
     * and window reflect the scenery drawn by then. Baked at the list's draw (the walk's
     * start) the reflection was gone (MBX.md, mesh bench 1). */
#ifdef MESH_EXCL
    /* bench: classes left to the table (1: 0x4001, 2: 0x4000, 4: 0x104000) */
    if ((MESH_EXCL & 1) && fl == 0x4001u) return 0;
    if ((MESH_EXCL & 2) && fl == 0x4000u) return 0;
    if ((MESH_EXCL & 4) && fl == 0x104000u) return 0;
#endif
    const uint32_t *ts = (const uint32_t *)face[12];
    if (!ts || !ts[TS_PIX] || ts[1] + 1u > 1024u || ts[2] + 1u > 1024u) return 0;
    const int32_t *v0 = (const int32_t *)face[3], *v1 = (const int32_t *)face[6], *v2 = (const int32_t *)face[9];
    int32_t z0 = v0[5], z1 = v1[5], z2 = v2[5];     /* view z' at +0x14 */
    if (z0 > -ZK || z1 > -ZK || z2 > -ZK || !MESH_FITS(z0) || !MESH_FITS(z1) || !MESH_FITS(z2)) return 0;
    /* Round 28: a face whose deepest vertex is within MESH_NEAR stays in the table, drawn in
     * the walk's order with the sprites around it -- the player's car's plain parts (~55
     * faces a frame, 6.6% of the list): the nitro flame (quads at 191-230) is painted over
     * the road and under those parts by order, which no depth test reproduces (MBX.md). */
    if (-z0 < MESH_NEAR && -z1 < MESH_NEAR && -z2 < MESH_NEAR
        && m->nearf && s->frames - (m->nearf - 1u) < MESH_NEARF) return 0;
    const uint32_t *gctx = (const uint32_t *)m->gctx;
    if (!gctx) return 0;                            /* no frame drawn yet: no projection */
    uint32_t texz = 0;
#ifdef A4_MESHMEMO
    const int memo = MEMO_ON();
    struct mpt e0 = { 0, 0, 0, 0 }, e1 = e0, e2 = e0;
    if (memo) {
        const int32_t mF = (int32_t)m->F, mcx = *(const int32_t *)gctx[0x40110 / 4] >> 1, mcy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
        const uint32_t mst = *(volatile uint32_t *)A4_MEMO_STAMP | 0x80000000u;   /* the mesh routine's call: never the zeroed table's 0 */
        e0 = mesh_vtx(gctx, mF, mcx, mcy, v0, mst); e1 = mesh_vtx(gctx, mF, mcx, mcy, v1, mst);
        e2 = mesh_vtx(gctx, mF, mcx, mcy, v2, mst);
    }
#endif
    if (fl == 0x4001u) {
#ifdef A4_MESHMEMO
        int fb = memo ? mesh_fallback_m(gctx, &e0, &e1, &e2, v0, v1, v2) : mesh_fallback(gctx, (int32_t)m->F, v0, v1, v2);
#ifdef A4_MEMOCHECK
        if (memo) {   /* bench: the kept corners against the projection worked out again ([100] faces, [101] differing
             * fallback verdicts, [102] differing screen points; [103] corners found kept) */
            volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
            ck[100]++;
            if (fb != mesh_fallback(gctx, (int32_t)m->F, v0, v1, v2)) ck[101]++;
        }
#endif
#else
        int fb = mesh_fallback(gctx, (int32_t)m->F, v0, v1, v2);
#endif
#ifdef A4_MESHCHECK
        {   uint32_t j = mesh_hslot((uint32_t)(uintptr_t)face);
            while (MESH_FH[j] && MESH_FH[j] != (uint32_t)(uintptr_t)face) j = (j + 1u) & (MESH_HN - 1u);
            MESH_FH[j] = (uint32_t)(uintptr_t)face; MESH_FV[j] = (uint8_t)(1 + fb); }
#endif
        /* The list is painted in table order (mesh_draw), as the game paints everything; the
         * default class and the perspective class's affine fallback untested, a 0x4001 face
         * that keeps its perspective span depth-tested and writing (the game's 1/z buffer):
         * texz, bit 1 of its texture word. */
        if (fb) m->fellback++;
        else texz = 2u;
    }
    int32_t x0 = v0[3], y0 = v0[4], x1 = v1[3], y1 = v1[4], x2 = v2[3], y2 = v2[4];
    if (!(MESH_FITS(x0) && MESH_FITS(y0) && MESH_FITS(x1) && MESH_FITS(y1) && MESH_FITS(x2) && MESH_FITS(y2))) return 0;
    uint32_t a0 = face[4], b0 = face[5], a1 = face[7], b1 = face[8], a2 = face[10], b2 = face[11];
    if (!(MESH_FITS(a0) && MESH_FITS(b0) && MESH_FITS(a1) && MESH_FITS(b1) && MESH_FITS(a2) && MESH_FITS(b2))) return 0;
    {   /* The game's 2D back-face test, done before projecting: it draws where the screen
         * area (x1-x0)(y2-y0) - (x2-x0)(y1-y0) < 0. With sx = cx + F x'/w, sy = cy - F y'/w,
         * w = -z' > 0, that area is F^2 det[x' y' z'] / (w0 w1 w2), the same sign as the
         * determinant of the three view-space vertices: drawn where det < 0. Taken here,
         * a back face is consumed (the table would have dropped it at its draw). int16
         * coordinates (MESH_FITS, all nine): each 2x2 minor is within 2^31 - 32768, so it
         * is exact in 32 bits (round 50: wrapping products, 6 MULs); only the three terms
         * of up to 2^47 need 64 bits (SMULL). Before, every product was 64-bit: 6 SMULLs
         * and three 64x64 multiplies, 2.2% of the race's modelled cycles (pct19). Checked
         * against the all-64-bit form on the host: 2e8 random and 4e7 corner cases. */
        const int32_t ma = (int32_t)((uint32_t)y1 * (uint32_t)z2 - (uint32_t)z1 * (uint32_t)y2);
        const int32_t mb = (int32_t)((uint32_t)z1 * (uint32_t)x2 - (uint32_t)x1 * (uint32_t)z2);
        const int32_t mc = (int32_t)((uint32_t)x1 * (uint32_t)y2 - (uint32_t)y1 * (uint32_t)x2);
        int64_t d = (int64_t)x0 * ma + (int64_t)y0 * mb + (int64_t)z0 * mc;
        if (d >= 0) { MESH->culled++; return 1; }
    }
    int16_t *c = MESH_V + n * 18u;
    {   /* round 51: the face's 18 halfwords (x y z u v 0 a corner) as 9 words, low half first -- the same
         * bytes in half the stores (36-byte records, word aligned): the record stream is the list's main
         * store traffic, and a store is what the ARM1136's write buffer and the round-50 model both
         * count. A4_VPACKCHECK reads them back as the halfwords they replace. */
        typedef uint32_t __attribute__((may_alias)) u32a;
        u32a *w = (u32a *)c;
#define VP2(lo, hi) ((uint32_t)(uint16_t)(lo) | ((uint32_t)(uint16_t)(hi) << 16))
        w[0] = VP2(x0, y0); w[1] = VP2(z0, a0); w[2] = (uint16_t)b0;
        w[3] = VP2(x1, y1); w[4] = VP2(z1, a1); w[5] = (uint16_t)b1;
        w[6] = VP2(x2, y2); w[7] = VP2(z2, a2); w[8] = (uint16_t)b2;
#undef VP2
#ifdef A4_VPACKCHECK
#ifdef A4_LISTCHECK
#error "A4_VPACKCHECK counts in census words 74/75, which A4_LISTCHECK uses"
#endif
        {   volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
            const int16_t want[18] = { (int16_t)x0, (int16_t)y0, (int16_t)z0, (int16_t)a0, (int16_t)b0, 0,
                                       (int16_t)x1, (int16_t)y1, (int16_t)z1, (int16_t)a1, (int16_t)b1, 0,
                                       (int16_t)x2, (int16_t)y2, (int16_t)z2, (int16_t)a2, (int16_t)b2, 0 };
            const volatile int16_t *rc = c;
#ifdef A4_VPACKCHECK_MUTANT
            if ((ck[75] & 255u) == 128u) ((volatile int16_t *)c)[7] ^= 1;   /* the check's own test */
#endif
            for (int k = 0; k < 18; k++) if (rc[k] != want[k]) { ck[74]++; break; }
            ck[75]++;
        }
#endif
    }
    MESH_T[n] = (uint32_t)(uintptr_t)ts | m1 | texz; /* descriptors are word aligned */
#ifdef A4_LISTDUMP
    ((uint16_t *)A4_MEMO_TABLE)[n] = (uint16_t)*(volatile uint32_t *)A4_MEMO_STAMP;   /* bench: the face's mesh call */
#endif
    {   /* where the table would put it: its screen box from the game's own projection (for
         * the run grouping's overlap test) and its bucket, +349B0's (key >> 3, TFace's key
         * +3121E = the deepest vertex's ZW; these classes carry neither of the +-16 bits) */
        int32_t F = (int32_t)m->F, cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
        int32_t sx0, sy0, sx1, sy1, sx2, sy2, xlo, xhi, ylo, yhi;
#ifdef A4_MESHMEMO
        if (!memo) {
            mesh_scr(gctx, F, cx, cy, x0, y0, z0, &sx0, &sy0);
            mesh_scr(gctx, F, cx, cy, x1, y1, z1, &sx1, &sy1);
            mesh_scr(gctx, F, cx, cy, x2, y2, z2, &sx2, &sy2);
        } else {
        sx0 = e0.sx; sy0 = e0.sy; sx1 = e1.sx; sy1 = e1.sy; sx2 = e2.sx; sy2 = e2.sy;
#ifdef A4_MEMOCHECK
        {   volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
            int32_t a0, b0, a1, b1, a2, b2;
            mesh_scr(gctx, F, cx, cy, x0, y0, z0, &a0, &b0);
            mesh_scr(gctx, F, cx, cy, x1, y1, z1, &a1, &b1);
            mesh_scr(gctx, F, cx, cy, x2, y2, z2, &a2, &b2);
#ifdef A4_MEMOCHECK_MUTANT
            a0 ^= 1;
#endif
            if (a0 != sx0 || b0 != sy0 || a1 != sx1 || b1 != sy1 || a2 != sx2 || b2 != sy2) ck[102]++;
        }
#endif
        }
#else
        mesh_scr(gctx, F, cx, cy, x0, y0, z0, &sx0, &sy0);
        mesh_scr(gctx, F, cx, cy, x1, y1, z1, &sx1, &sy1);
        mesh_scr(gctx, F, cx, cy, x2, y2, z2, &sx2, &sy2);
#endif
        ext3(sx0, sx1, sx2, &xlo, &xhi); ext3(sy0, sy1, sy2, &ylo, &yhi);
        tbox_calc(MESH_B + n * 4u, xlo, ylo, xhi, yhi);
        int32_t zw = -z0, zl = -z0;
        if (-z1 > zw) zw = -z1;
        if (-z2 > zw) zw = -z2;
        if (-z1 < zl) zl = -z1;
        if (-z2 < zl) zl = -z2;
        const uint32_t q = (uint32_t)((zw >> 3) > 4095 ? 4095 : (zw >> 3));
        MESH_Q[n] = (uint16_t)q;
        if (q < m->qlo) m->qlo = (uint16_t)q;
        if (q > m->qhi) m->qhi = (uint16_t)q;
        MESH_Z[2u * n] = (uint16_t)zl; MESH_Z[2u * n + 1u] = (uint16_t)zw;
    }
#ifdef A4_MESHCHECK
    MESH_D[n] = (uint32_t)(uintptr_t)face;
    {   uint32_t j = mesh_hslot((uint32_t)(uintptr_t)face);
        while (MESH_H[j] && MESH_H[j] != (uint32_t)(uintptr_t)face) j = (j + 1u) & (MESH_HN - 1u);
#ifdef A4_MESHSTATE
        if (MESH_H[j]) {                            /* listed already this frame */
            uint32_t o = MESH_HX[j] & 0x7FFFu;
            const int16_t *ov = MESH_V + o * 18u, *nv = MESH_V + n * 18u;
            MESH_SC[7]++;
            if (ov[2] != nv[2] || ov[0] != nv[0] || ov[1] != nv[1]) { MESH_SC[8]++; mesh_sc_case((uint32_t)(uintptr_t)face, 5u, (uint16_t)ov[2], (uint16_t)nv[2]); }
        } else MESH_SC[10]++;                       /* distinct faces listed */
        MESH_HX[j] = (uint16_t)n; MESH_SC[5]++;
#endif
        MESH_H[j] = (uint32_t)(uintptr_t)face;
    }
#endif
    m->n = n + 1;
    return 1;
}
#ifdef A4_TAKE2
#undef mesh_take
static int mesh_take(uint32_t *cam, const uint32_t *face);
#endif

/* The screen point +51E44 would give a vertex (map 2): its integer arithmetic, 32-bit wrap
 * included; the near ranges pre-shift by 4-7 bits as +51F08 does. RT2 = gctx+0x2008C. */
static void mesh_scr(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy, int32_t x, int32_t y, int32_t z,
                     int32_t *sx, int32_t *sy)
{
    const uint32_t *base = (const uint32_t *)((uintptr_t)gctx + 0x40100u);
    const int32_t *rt2 = (const int32_t *)((uintptr_t)gctx + 0x2008Cu);
    int m = z > -64 ? 7 : z > -128 ? 6 : z > -256 ? 5 : z > -512 ? 4 : 0;
    int32_t lz = m ? (int32_t)((uint32_t)(-z) << m) : (int32_t)((uint32_t)(-z) & 0x7FFFu), r;
    if (lz <= 0) r = (int32_t)base[0x0c / 4];
    else if (lz >= 0x8020) r = (int32_t)base[0x08 / 4];
    else r = rt2[lz];
    r = (int32_t)((uint32_t)r * (uint32_t)F) >> 6;
    int32_t xx = m ? (int32_t)((uint32_t)x << m) : x, yy = m ? (int32_t)((uint32_t)y << m) : y;
    *sx = cx + ((int32_t)((uint32_t)xx * (uint32_t)r + 0x8000u) >> 16);
    *sy = cy - ((int32_t)((uint32_t)yy * (uint32_t)r + 0x8000u) >> 16);
}
static int32_t mesh_sy(const uint32_t *gctx, int32_t F, int32_t cy, int32_t y, int32_t z)
{
    int32_t sx, sy;
    mesh_scr(gctx, F, 0, cy, 0, y, z, &sx, &sy);
    return sy;
}
/* The perspective rasterizer's affine fallback (persp_fallback's rule, on the vertices the
 * projection would make): such a face neither tests nor writes the game's depth -- it is
 * painted in table order, over whatever is behind it -- so the list, which depth-tests,
 * cannot stand in for it (round 26: the exit gantry's signs hang behind its beam). */
static int mesh_fallback(const uint32_t *gctx, int32_t F, const int32_t *v0, const int32_t *v1, const int32_t *v2)
{
    int32_t cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int32_t y0 = mesh_sy(gctx, F, cy, v0[4], v0[5]), y1 = mesh_sy(gctx, F, cy, v1[4], v1[5]);
    int32_t y2 = mesh_sy(gctx, F, cy, v2[4], v2[5]);
    int32_t w0 = -v0[5], w1 = -v1[5], w2 = -v2[5];
    int32_t wt, wa, wb;                             /* 0x2ff60's first output, branch for branch */
    if (y0 <= y1) { if (y1 <= y2 || y0 <= y2) { wt = w0; wa = w1; wb = w2; } else { wt = w2; wa = w0; wb = w1; } }
    else { if (y2 >= y0 || y2 > y1) { wt = w1; wa = w0; wb = w2; } else { wt = w2; wa = w0; wb = w1; } }
    if (wt <= 500) return 0;
    int32_t q = persp_rt(gctx, wt);
    uint32_t d1 = (uint32_t)(persp_rt(gctx, wa) - q), d2 = (uint32_t)(persp_rt(gctx, wb) - q);
    return (int32_t)(d1 * d1 + d2 * d2) < 100;
}

#ifdef A4_TAKE2
/* mesh_scr's body, inlined into the new insert (three a face) */
static inline __attribute__((always_inline)) void mesh_scr_i(const uint32_t *gctx, int32_t F, int32_t cx, int32_t cy,
    int32_t x, int32_t y, int32_t z, int32_t *sx, int32_t *sy)
{
    const uint32_t *base = (const uint32_t *)((uintptr_t)gctx + 0x40100u);
    const int32_t *rt2 = (const int32_t *)((uintptr_t)gctx + 0x2008Cu);
    int m = z > -64 ? 7 : z > -128 ? 6 : z > -256 ? 5 : z > -512 ? 4 : 0;
    int32_t lz = m ? (int32_t)((uint32_t)(-z) << m) : (int32_t)((uint32_t)(-z) & 0x7FFFu), r;
    if (lz <= 0) r = (int32_t)base[0x0c / 4];
    else if (lz >= 0x8020) r = (int32_t)base[0x08 / 4];
    else r = rt2[lz];
    r = (int32_t)((uint32_t)r * (uint32_t)F) >> 6;
    int32_t xx = m ? (int32_t)((uint32_t)x << m) : x, yy = m ? (int32_t)((uint32_t)y << m) : y;
    *sx = cx + ((int32_t)((uint32_t)xx * (uint32_t)r + 0x8000u) >> 16);
    *sy = cy - ((int32_t)((uint32_t)yy * (uint32_t)r + 0x8000u) >> 16);
}
#endif
#ifdef A4_TAKE2
#if defined(A4_MESHCHECK) || defined(A4_MESHSTATE) || defined(A4_MESHMEMO) || defined(A4_VPACKCHECK) || defined(A4_MESH_M1) || defined(MESH_EXCL)
#error "A4_TAKE2 is the phone's insert: the bench variants (MESHCHECK, MESHSTATE, MESHMEMO, VPACKCHECK, MESH_M1, MESH_EXCL) keep the old one"
#endif
/* Round 54: the insert again, its work and its results as before (A4_TAKECHECK runs the old one beside it on
 * every face and compares all it writes). The whole-frame profile (dprof54, the W-4 model) put the old one, with
 * its projection and fallback helpers, at ~13% of the frame -- ~460 instructions a face, ~2,400 faces a frame.
 * What changes: each corner projected once (mesh_scr) -- the perspective class's fallback test (mesh_fallback)
 * projected the three corners for their screen y and the box projected them again; a corner's y does not depend
 * on its x, so the fallback takes the box's -- the screen centre and focal read once a face, and the list and the
 * GL state through plain pointers (the old one went through volatile ones: every field to memory and back; one
 * thread writes them) -- and the coordinate checks and the back-face test before any projection, so a face not
 * kept is never projected (the old one projected a perspective face's corners for its fallback before them). The
 * only difference left is fellback, a count nothing reads: now of the faces kept. */
static int mesh_take(uint32_t *cam, const uint32_t *face)
{
    const struct glr *s = (const struct glr *)A4_GL_SCRATCH;
    struct mesh *m = (struct mesh *)A4_GL_MESH;
    if ((A4_PERF[PF_MODE] & (AB_MESH | AB_LEAN | AB_DEFER)) != (AB_MESH | AB_LEAN)
        || s->up != A4_GL_MAGIC || !s->zbits || !s->abits) return 0;
    const uint32_t frames = s->frames;
    if (m->frame != frames) {                       /* the frame's first insert */
        m->frame = frames; m->n = 0; m->drawn = 0;
        m->cam = (uint32_t)(uintptr_t)cam; m->F = cam[1];
        m->qlo = 0xFFFFu; m->qhi = 0;
    }
    const uint32_t n = m->n;
    if (m->drawn || m->cam != (uint32_t)(uintptr_t)cam || n >= MESH_MAXT) return 0;
    if (face[0] != (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt) return 0;
    const uint32_t fl = face[1];
    if (fl != 0x4001u && fl != 0x4000u) return 0;
    const uint32_t *ts = (const uint32_t *)face[12];
    if (!ts || !ts[TS_PIX] || ts[1] + 1u > 1024u || ts[2] + 1u > 1024u) return 0;
    const int32_t *v0 = (const int32_t *)face[3], *v1 = (const int32_t *)face[6], *v2 = (const int32_t *)face[9];
    const int32_t z0 = v0[5], z1 = v1[5], z2 = v2[5];
    if (z0 > -ZK || z1 > -ZK || z2 > -ZK || !MESH_FITS(z0) || !MESH_FITS(z1) || !MESH_FITS(z2)) return 0;
    if (-z0 < MESH_NEAR && -z1 < MESH_NEAR && -z2 < MESH_NEAR
        && m->nearf && frames - (m->nearf - 1u) < MESH_NEARF) return 0;
    const uint32_t *gctx = (const uint32_t *)m->gctx;
    if (!gctx) return 0;
    const int32_t x0 = v0[3], y0 = v0[4], x1 = v1[3], y1 = v1[4], x2 = v2[3], y2 = v2[4];
    if (!(MESH_FITS(x0) && MESH_FITS(y0) && MESH_FITS(x1) && MESH_FITS(y1) && MESH_FITS(x2) && MESH_FITS(y2))) return 0;
    const uint32_t a0 = face[4], b0 = face[5], a1 = face[7], b1 = face[8], a2 = face[10], b2 = face[11];
    if (!(MESH_FITS(a0) && MESH_FITS(b0) && MESH_FITS(a1) && MESH_FITS(b1) && MESH_FITS(a2) && MESH_FITS(b2))) return 0;
    {   /* the game's 2D back-face test, as the old insert's (exact: int16 coordinates) */
        const int32_t ma = (int32_t)((uint32_t)y1 * (uint32_t)z2 - (uint32_t)z1 * (uint32_t)y2);
        const int32_t mb = (int32_t)((uint32_t)z1 * (uint32_t)x2 - (uint32_t)x1 * (uint32_t)z2);
        const int32_t mc = (int32_t)((uint32_t)x1 * (uint32_t)y2 - (uint32_t)y1 * (uint32_t)x2);
        const int64_t d = (int64_t)x0 * ma + (int64_t)y0 * mb + (int64_t)z0 * mc;
        if (d >= 0) { m->culled++; return 1; }
    }
    /* only a face the list keeps is projected: the coordinate checks and the back-face test need no screen
     * point, and their results do not depend on the fallback's (which only picks the depth class) */
    const int32_t F = (int32_t)m->F, cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int32_t sx0, sy0, sx1, sy1, sx2, sy2;
    mesh_scr_i(gctx, F, cx, cy, x0, y0, z0, &sx0, &sy0);
    mesh_scr_i(gctx, F, cx, cy, x1, y1, z1, &sx1, &sy1);
    mesh_scr_i(gctx, F, cx, cy, x2, y2, z2, &sx2, &sy2);
#ifdef A4_CLIPG
    /* round 82e: a corner more than CLIPG pixels off the panel -- the GPU would clip the face there in fixed point;
     * the game's table draws it instead, through lean_tail's cut */
    if (sx0 < -CLIPG || sx0 > VP_W + CLIPG || sy0 < -CLIPG || sy0 > VP_H + CLIPG
        || sx1 < -CLIPG || sx1 > VP_W + CLIPG || sy1 < -CLIPG || sy1 > VP_H + CLIPG
        || sx2 < -CLIPG || sx2 > VP_W + CLIPG || sy2 < -CLIPG || sy2 > VP_H + CLIPG) { crk_get()[32]++; return 0; }
    {   /* round 82f: mesh_scr_i wraps as the game's projection does (modulo 65,536 past +-32,767 px); with |x'|, |y'| <
         * 32,768 (MESH_FITS) only a corner nearer than ~1.005 F can, so those are tested exactly on the view coordinates.
         * CRK1 [37] faces handed back by this test alone */
        const int32_t lim = F + (F >> 4);
        if ((-z0 < lim && clip_beyond_v(F, cx, cy, x0, y0, -z0)) || (-z1 < lim && clip_beyond_v(F, cx, cy, x1, y1, -z1))
            || (-z2 < lim && clip_beyond_v(F, cx, cy, x2, y2, -z2))) { volatile uint32_t *C = crk_get(); C[32]++; C[37]++; return 0; }
    }
#endif
    uint32_t texz = 0;
    if (fl == 0x4001u) {                            /* mesh_fallback, on the screen y's above */
        int32_t wt, wa, wb;                         /* 0x2ff60's first output, branch for branch */
        if (sy0 <= sy1) { if (sy1 <= sy2 || sy0 <= sy2) { wt = -z0; wa = -z1; wb = -z2; } else { wt = -z2; wa = -z0; wb = -z1; } }
        else { if (sy2 >= sy0 || sy2 > sy1) { wt = -z1; wa = -z0; wb = -z2; } else { wt = -z2; wa = -z0; wb = -z1; } }
        int fb = 0;
        if (wt > 500) {
            const int32_t q = persp_rt(gctx, wt);
            const uint32_t d1 = (uint32_t)(persp_rt(gctx, wa) - q), d2 = (uint32_t)(persp_rt(gctx, wb) - q);
            fb = (int32_t)(d1 * d1 + d2 * d2) < 100;
        }
        if (fb) m->fellback++;                      /* counted among the faces kept (the old one counted before the checks) */
        else texz = 2u;
    }
    {   typedef uint32_t __attribute__((may_alias)) u32a;
        u32a *w = (u32a *)(MESH_V + n * 18u);
#define VP2(lo, hi) ((uint32_t)(uint16_t)(lo) | ((uint32_t)(uint16_t)(hi) << 16))
        w[0] = VP2(x0, y0); w[1] = VP2(z0, a0); w[2] = (uint16_t)b0;
        w[3] = VP2(x1, y1); w[4] = VP2(z1, a1); w[5] = (uint16_t)b1;
        w[6] = VP2(x2, y2); w[7] = VP2(z2, a2); w[8] = (uint16_t)b2;
#undef VP2
    }
    MESH_T[n] = (uint32_t)(uintptr_t)ts | texz;     /* m1 0: the two classes taken */
#ifdef A4_LISTDUMP
    ((uint16_t *)A4_MEMO_TABLE)[n] = (uint16_t)*(volatile uint32_t *)A4_MEMO_STAMP;   /* bench: the face's mesh call */
#endif
    {   int32_t xlo, xhi, ylo, yhi;
        ext3(sx0, sx1, sx2, &xlo, &xhi); ext3(sy0, sy1, sy2, &ylo, &yhi);
        tbox_calc(MESH_B + n * 4u, xlo, ylo, xhi, yhi);
        int32_t zw = -z0, zl = -z0;
        if (-z1 > zw) zw = -z1;
        if (-z2 > zw) zw = -z2;
        if (-z1 < zl) zl = -z1;
        if (-z2 < zl) zl = -z2;
        const uint32_t q = (uint32_t)((zw >> 3) > 4095 ? 4095 : (zw >> 3));
        MESH_Q[n] = (uint16_t)q;
        if (q < m->qlo) m->qlo = (uint16_t)q;
        if (q > m->qhi) m->qhi = (uint16_t)q;
        MESH_Z[2u * n] = (uint16_t)zl; MESH_Z[2u * n + 1u] = (uint16_t)zw;
    }
    m->n = n + 1;
    return 1;
}
#endif

#ifdef A4_TAKECHECK
#if !defined(A4_TAKE2) || defined(A4_LIFTCHECK) || defined(A4_CECHECK) || defined(A4_BBCHECK) || defined(A4_MEMOCHECK)
#error "A4_TAKECHECK compares A4_TAKE2's insert with the old one, in census words 100-103 (which that check uses)"
#endif
/* Bench (round 54): every face through the new insert, then -- the list's state put back -- through the old one
 * (mesh_take_ref), and all either wrote compared: the return, the list's counters (n, culled, the bucket
 * range; fellback is now counted among the faces kept) and the face's slot (record, texture word, box, bucket, depth range). Census [100] faces,
 * [101] whose return or counters differed, [102] whose slot differed, [103] slots compared. The old one's
 * results stand. A4_TAKECHECK_MUTANT flips a bit of the new record every 256th face. */
static int mesh_take_check(uint32_t *cam, const uint32_t *face)
{
    struct mesh *m = (struct mesh *)A4_GL_MESH;
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
    const uint32_t fr0 = m->frame, n0 = m->n, cu0 = m->culled, fb0 = m->fellback;
    const uint16_t ql0 = m->qlo, qh0 = m->qhi;
    const int rn = mesh_take(cam, face);
    const int init = m->frame != fr0;               /* the new one began the frame's list */
    const uint32_t base = init ? 0u : n0, nn = m->n, cun = m->culled, fbn = m->fellback;
    const uint16_t qln = m->qlo, qhn = m->qhi;
    const int slot = rn && nn == base + 1u;
    uint32_t sv[9], st = 0, sb[2] = { 0, 0 }, sq = 0, sz = 0;
    if (slot) {
        const uint32_t *w = (const uint32_t *)(const void *)(MESH_V + base * 18u);
#ifdef A4_TAKECHECK_MUTANT
        if ((ck[100] & 255u) == 128u) ((uint32_t *)(void *)(MESH_V + base * 18u))[4] ^= 0x10000u;
#endif
        for (int k = 0; k < 9; k++) sv[k] = w[k];
        st = MESH_T[base]; sb[0] = ((const uint32_t *)(const void *)MESH_B)[2u * base]; sb[1] = ((const uint32_t *)(const void *)MESH_B)[2u * base + 1u];
        sq = MESH_Q[base]; sz = ((const uint32_t *)(const void *)MESH_Z)[base];
    }
    m->n = base; m->culled = cu0; m->fellback = fb0;
    m->qlo = init ? 0xFFFFu : ql0; m->qhi = init ? 0u : qh0;
    const int rr = mesh_take_ref(cam, face);
    ck[100]++;
    (void)fbn;                                      /* fellback: counted differently (of the faces kept), read by nothing */
    if (rr != rn || m->n != nn || m->culled != cun || m->qlo != qln || m->qhi != qhn) ck[101]++;
    else if (slot) {
        const uint32_t *w = (const uint32_t *)(const void *)(MESH_V + base * 18u);
        int d = MESH_T[base] != st || ((const uint32_t *)(const void *)MESH_B)[2u * base] != sb[0]
                || ((const uint32_t *)(const void *)MESH_B)[2u * base + 1u] != sb[1] || MESH_Q[base] != sq
                || ((const uint32_t *)(const void *)MESH_Z)[base] != sz;
        for (int k = 0; k < 9; k++) d |= w[k] != sv[k];
        if (d) ck[102]++;
        ck[103]++;
    }
    return rr;
}
#endif
/* +34ADC's BLX (r0 = cam, r1 = face, as the bl to +349B0 had them); returns to +34AE0. */
void a4_mesh_insert(uint32_t *cam, uint32_t *face)
{
#ifdef A4_LIFTCHECK
    {   /* bench: the mesh routine run twice (a4_eng.c a4_engv_349F8) -- its inserts listed, not made */
        volatile uint32_t *lk = (volatile uint32_t *)0x00460000u;
        uint32_t md = lk[0];
        if (md == 1u || md == 2u) {
            uint32_t n = lk[md];
            volatile uint32_t *L = (volatile uint32_t *)(md == 1u ? 0x00460010u : 0x00464010u);
            if (n < 2048u) { L[2u * n] = (uint32_t)(uintptr_t)cam; L[2u * n + 1u] = (uint32_t)(uintptr_t)face; }
            lk[md] = n + 1u;
            return;
        }
    }
#endif
#ifdef A4_MESHCHECK
    mesh_take(cam, face);                           /* listed, and to the table as well (software draws it) */
#elif defined(A4_TAKECHECK)
    if (mesh_take_check(cam, face)) return;
#else
    if (mesh_take(cam, face)) return;
#endif
    ((void (*)(uint32_t *, uint32_t *))((uint32_t)(uintptr_t)&a4_otins + (uint32_t)a4_otins))(cam, face);
}

/* The frame's list, at its first triangle (draw_prim_take, after the clear): each
 * triangle's texture resolved now, with the context the ordering table's faces would
 * have been drawn under (ctx[0x5c] and the mode-1 table for the 0x104000 class), grouped
 * by texture through an index list, and drawn with the frame's projection -- x_c =
 * 2F/W x' + (1 - 2cx/W) z', y_c = 2F/H y' + (2cy/H - 1) z', z_c = ZK, w_c = -z' (MBX.md
 * map 2: sx = cx + F x'/-z', sy = cy - F y'/-z'; window depth 0.5 + ZK/ZW/2 less 1/64,
 * the hook's KIND_TEXZ set back a little) -- texcoords scaled by a texture matrix (words are texels * 16), the
 * depth test on and writing, back faces culled (the game's 2D test: drawn where the
 * screen-space area is negative, i.e. counter-clockwise once GL's y points up). */
#ifdef A4_LISTDUMP
#include "a4_memo.h"
#if defined(A4_MESHMEMO) || defined(A4_LISTCHECK) || defined(A4_LIFTCHECK) || defined(A4_CECHECK) || defined(A4_BBCHECK) || defined(A4_PAINTCHECK_BIG)
#error "A4_LISTDUMP keeps each list face's mesh call (round 60) in A4_MESHMEMO's table area, which these use"
#endif
/* bench (round 58): every 64th frame's list as mesh_draw gets it -- EKA2L1_PCMEM ats at this function's address:
 * r0 the header (32 bytes: 'LIST', faces, F, cx, cy, depth bits, frame, texture keys; then 128 log2 widths and 128
 * log2 heights, a byte a key: 0x120 in all), r1 MESH_V (36 bytes a
 * face), r2 MESH_T and what follows it (T, B, Q, ORD; K at +0xC000), r3 MESH_Z -- for tools/listcmp.py, which
 * replays the run grouping under other rules and compares the pictures pixel by pixel */
__attribute__((noinline)) void a4_list_emit(const void *hdr, const void *v, const void *t, const void *z)
{
    __asm__ volatile("" : : "r"(hdr), "r"(v), "r"(t), "r"(z) : "memory");
}
__attribute__((noinline)) void a4_list_emit2(const void *obj)   /* r0: 4 KB, a uint16 a face (round 60) */
{
    __asm__ volatile("" : : "r"(obj) : "memory");
}
#endif
#ifdef A4_CARCENSUS
/* Bench (round 67, the draw-time work): the car meshes (CBasicMesh +34AEA -> the mesh routine +349F8, returning to
 * +34B16) as a GPU path would take them. Per call, after the game's transform: the arrays, counts and mode; the view z
 * range and how many vertices are nearer than the list's near plane (ZW 126) and the game's (64); the faces by vtable
 * (TFace +B08EC, TFakeZFace +B08CC), by the flag classes the routine set last frame, by texture kind (colour key at
 * descriptor +0x28 != 0xFF, alpha map +0x2C); the distinct descriptors; and the first three faces raw (13 words).
 * 64-word records, a ring of 64 at 0x5A2000 (A4_SCRATCH_SIZE >= 0x1A8000), handed to a4_cc_emit when it wraps. */
__attribute__((noinline)) void a4_cc_emit(const void *p) { __asm__ volatile("" : : "r"(p) : "memory"); }
void a4_car_census(uint32_t ctx, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf, uint32_t mode, uint32_t lr)
{
    extern const int32_t a4_hc_25e8;
    const uint32_t gbase = (uint32_t)(uintptr_t)&a4_hc_25e8 + (uint32_t)a4_hc_25e8 - (0x25E8u | 1u);
    if (lr != gbase + 0x34B17u || nv > 4096u || nf > 4096u) return;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile uint32_t *rg = (volatile uint32_t *)0x005A2000u;
    const uint32_t i = rg[0] & 63u;
    volatile uint32_t *e = rg + 4u + 64u * i;
    uint32_t k;
    for (k = 0; k < 64u; k++) e[k] = 0;
    e[0] = s->frames; e[1] = verts; e[2] = nv; e[3] = faces; e[4] = nf; e[5] = mode; e[6] = ctx;
    {   int32_t zmin = 0x7FFFFFFF, zmax = -0x7FFFFFFF; uint32_t n126 = 0, n64 = 0;
        for (k = 0; k < nv; k++) {
            const int32_t z = (int32_t)*(const volatile uint32_t *)(uintptr_t)(verts + 40u * k + 0x14u);
            if (z < zmin) zmin = z;
            if (z > zmax) zmax = z;
            if (z > -126) n126++;
            if (z > -64) n64++;
        }
        e[7] = (uint32_t)zmin; e[8] = (uint32_t)zmax; e[9] = n126; e[10] = n64; }
    {   uint32_t vt[4] = { 0, 0, 0, 0 }, vc[4] = { 0, 0, 0, 0 }, ds[16], nd = 0;
        for (k = 0; k < nf; k++) {
            const uint32_t fp = faces + 52u * k, v = *(const volatile uint32_t *)(uintptr_t)fp;
            const uint32_t fl = *(const volatile uint32_t *)(uintptr_t)(fp + 4u), d = *(const volatile uint32_t *)(uintptr_t)(fp + 0x30u);
            uint32_t j = 0;
            while (j < 4u && vt[j] && vt[j] != v) j++;
            if (j < 4u) { vt[j] = v; vc[j]++; }
            for (j = 0; j < 3u && e[19u + 2u * j + 1u] && e[19u + 2u * j] != fl; j++) ;   /* three flag values, counted */
            if (j < 3u) { e[19u + 2u * j] = fl; e[19u + 2u * j + 1u]++; }
            if (d && !e[57]) { e[57] = *(const volatile uint32_t *)(uintptr_t)(d + 4u); e[58] = *(const volatile uint32_t *)(uintptr_t)(d + 8u); }
            if (d) {
                if (*(const volatile uint8_t *)(uintptr_t)(d + 0x28u) != 0xFFu) e[59]++;
                if (*(const volatile uint32_t *)(uintptr_t)(d + 0x2Cu)) e[60]++;
                for (j = 0; j < nd && ds[j] != d; j++) ;
                if (j == nd && nd < 16u) ds[nd++] = d;
            }
            e[26] |= fl;
        }
        for (k = 0; k < 4u; k++) { e[11u + 2u * k] = vt[k]; e[12u + 2u * k] = vc[k]; }
        e[25] = nd;
        for (k = 0; k < 2u && k < nf; k++)
            for (uint32_t w = 0; w < 13u; w++) e[27u + 13u * k + w] = *(const volatile uint32_t *)(uintptr_t)(faces + 52u * k + 4u * w);
        {   uint32_t umax = 0, vmax = 0;                          /* the texcoords' range over the mesh */
            for (k = 0; k < nf; k++) for (uint32_t c = 0; c < 3u; c++) {
                const uint32_t u = *(const volatile uint32_t *)(uintptr_t)(faces + 52u * k + 0x10u + 12u * c);
                const uint32_t v = *(const volatile uint32_t *)(uintptr_t)(faces + 52u * k + 0x14u + 12u * c);
                if (u > umax) umax = u;
                if (v > vmax) vmax = v;
            }
            e[61] = umax; e[62] = vmax; }
        e[63] = mode; }
    rg[0] = i + 1u;
    if (((i + 1u) & 63u) == 0u) a4_cc_emit((const void *)(rg + 4u));
}
#endif
#ifdef A4_GPUOBJ
/* Round 60, the scenery prototype (owner: "start the scenery prototype"; MBX.md round 60): the static roadside
 * objects drawn by the GPU from the game's own data instead of the game's per-object path. The scenery walk +CF6E
 * culls an object by its sphere, pushes the camera matrix, translates it by the object's place and calls +CE8C(obj,
 * ctx, textures, r3), which unpacks the object (int16 xyz at [obj+0x20], [obj+0x1C] of them; 10-byte faces at
 * [obj+0x28], [obj+0x24] of them: corners b1 b0 b2, texture b3 into the table, texcoords b6 b7 / b4 b5 / b8 b9 x16)
 * and hands it to the mesh routine +349F8 with the camera ctx[4] (its matrix: [cam+0x3C], x' = (m0 x + m3 y + m6 z)
 * >> 14 + m9 and so on, +523A2..+523E6), ctx[0] and the mode 0 (a constant: +CF50 movs r1,#0 -> [sp+8], the
 * mesh routine's [sp+0x40], its table index; the first version took ctx[0] for the mode and refused every object). Here (an edit at +CE90 in the lifted +CE8C,
 * A4_ENG_0CE8C) an object whose faces are all the list's class -- every texture plain (no colour key at
 * descriptor +0x28, no alpha map at +0x2C) -- is taken: its matrix kept, the game's unpack, transform, culls and
 * inserts skipped. Its mesh is expanded once into per-corner records (x y z u v -, the list's layout) grouped by
 * texture, in an arena; the frame's objects are drawn before the list with the list's projection and the object's
 * matrix as the GPU's modelview, every face depth-tested (GEQUAL, writing) -- and in a GPUOBJ build the list's
 * painted faces are depth-tested too (round 60's replay: plain depth testing changes 2.5% of the list's pixels
 * against the game's order, the fewest of the orders tried). Bench first (A4_SCRATCH_SIZE >= 0xC0000: the arena).
 * Batched (timing run 2: an object a draw left ~2 ms of driver calls a frame): a static object's matrix is the
 * camera's (the stack base [cam+0x38]) with the translation t + (R p) >> 14, p = [obj+0..8] (+D104 ldm, +321BC);
 * an object whose rotation is the camera's and whose translation is exactly that is taken with its offset d = p - o
 * from an origin o at the camera, and the frame's objects are drawn with one modelview (R, the camera's translation
 * moved to o), a draw a texture: their corners copied, offset by d, into a staging buffer. Anything else (a knocked
 * prop's rotation, an offset past int16) is left to the game. */
static inline int32_t go_iabs(int32_t x) { return x < 0 ? -x : x; }   /* iabs32 is A4_HALFSPEC's */
void a4_gobj_copy(uint32_t *dst, const uint32_t *src, uint32_t n, uint32_t dxy, uint32_t dz);   /* a4_px.s */
typedef uint32_t __attribute__((may_alias)) go_u32;
typedef uint8_t __attribute__((may_alias)) go_u8;
typedef int16_t __attribute__((may_alias)) go_s16;
#define GO32(a)  (*(const volatile go_u32 *)(uintptr_t)(a))
#define GO8(a)   (*(const volatile go_u8 *)(uintptr_t)(a))
#define GOS16(a) (*(const volatile go_s16 *)(uintptr_t)(a))
#define GOBJ_BASE  0x00464000u
#define GOBJ_NI    192u                     /* objects a frame */
#ifdef A4_GOBJNG
/* Round 87 (phone round r86c, Montmartre: every mesh refusal on the phone, 2,317 by mark 4, a mesh of more than 12
 * texture groups; bench A4_NGWHY: 13-19 groups, ~16 on average, 134-152 faces, every texture plain): GOBJ_NG groups
 * a mesh, the meshes held fewer so the records fit (36 + 5 x NG bytes) under the hash; the take refuses an object
 * whose groups would pass the flush's GOBJ_NE (the game draws it) instead of the flush dropping them */
#define GOBJ_NM    1440u
#define GOBJ_NG    (A4_GOBJNG)
#else
#define GOBJ_NM    2048u                    /* distinct meshes held (a 120 s race: 910, 45.5k corners) */
#define GOBJ_NG    12u                      /* texture groups a mesh */
#endif
#define GOBJ_NH    4096u                    /* the meshes' hash (uint16 index + 1, linear probing) */
#define GOBJ_HASH  0x00497000u
#define GOBJ_BND   0x00499000u              /* round 71: each mesh's bounds in its own frame, int16 x y z lo, x y z hi */
#define GOBJ_ARENA 0x0049F000u              /* per-corner records, 12 bytes each, to the staging (0x499000 to round 70) */
#ifndef A4_GOBJ_AEND
#define A4_GOBJ_AEND 0x005A0000u            /* A4_SCRATCH_SIZE 0x1A0000: ~1 MB of corners */
#endif
#define GOBJ_AEND  A4_GOBJ_AEND
#define GOBJ_SN    4095u                    /* staging: corners a draw (a multiple of 3), at the arena's end */
#define GOBJ_STAGE (GOBJ_AEND - 0x10000u)   /* round 86: 8 KB lower (0xE000 before), for the sort's arrays */
#define GOBJ_NE    (GOBJ_NI * 4u)           /* the flush's (texture, item, group)s: keys and refs, after the staging */
#define GOBJ_KEY2  ((uint32_t *)(GOBJ_AEND - 0x4000u))   /* round 86: the radix sort's second key and ref arrays */
#define GOBJ_REF2  ((uint32_t *)(GOBJ_AEND - 0x3400u))
#define GOBJ_CNT   ((uint32_t *)(GOBJ_AEND - 0x2800u))   /* and its 256 counters */
#define GOBJ_KEY   ((uint32_t *)(GOBJ_AEND - 0x2000u))
#define GOBJ_REF   ((uint32_t *)(GOBJ_AEND - 0x1000u))
_Static_assert(GOBJ_NE * 4u <= 0xC00u && GOBJ_SN * 12u <= 0xC000u, "the staging and the flush's keys");
_Static_assert(GOBJ_STAGE + GOBJ_SN * 12u <= GOBJ_AEND - 0x4000u, "the staging below the sort's arrays");
struct gitem { uint32_t mesh, textab; int32_t d[3]; int16_t box[4]; uint16_t qn, qf; };   /* screen box, nearest/farthest bucket */
struct gmesh { uint32_t verts, faces, nf, ofs, ng; uint16_t gs[GOBJ_NG], gc[GOBJ_NG]; uint8_t gt[GOBJ_NG]; uint16_t ext, rad;
               uint32_t fp[3]; };                  /* the data's first words: a mesh moved under the same address */
struct gstate {
    uint32_t magic, frame, n, drawn, F, nmesh, aused;
    uint32_t taken, refused_mode, refused_tex, refused_far, refused_full, built, frames_drawn, draws;  /* totals */
    uint32_t calls, refused_off, refused_drawn, refused_mesh;   /* bench: every call, and the early refusals */
    uint32_t full, resets, peak;            /* store full this frame (reset at the next); resets; most corners held */
    uint32_t batches, refused_rot, refused_range, refused_moved;   /* draws; not the camera's rotation, offset, translation */
    uint32_t stale, gaps;                   /* a held mesh's data changed; the store emptied after frames without objects */
    uint32_t carlate;                       /* round 86: the early car take's verdict for the late one (a4_car_early) */
    uint32_t refused_near;                  /* nearer than the GPU's near plane in part: the game draws it */
    uint32_t cpchk, cpdiff;                 /* bench (A4_GOBJCOPYCHECK): chunks of the ARMv6 copy checked, words differing */
#ifdef A4_GOBJNG
    uint32_t ngsum;                         /* round 87: the frame's items' groups (the flush draws GOBJ_NE) */
#endif
    int32_t R[9], T[3], o[3];               /* the frame's: the camera's rotation, the translation at o, the origin */
    struct gitem it[GOBJ_NI];
};
#define GOBJ ((volatile struct gstate *)GOBJ_BASE)
#define GMESH ((struct gmesh *)0x00467000u)
_Static_assert(0x00467000u + GOBJ_NM * sizeof(struct gmesh) <= GOBJ_HASH, "the meshes under the hash");
_Static_assert(GOBJ_NG <= 64u && GOBJ_NM < 65535u, "a group index in a ref's low byte, a mesh in the hash's uint16");
#define GBND  ((int16_t (*)[6])GOBJ_BND)
_Static_assert(GOBJ_BND + GOBJ_NM * 12u <= GOBJ_ARENA, "the objects' bounds under the arena");
_Static_assert(GOBJ_BASE + sizeof(struct gstate) <= 0x00467000u, "the objects' items");
#ifdef A4_GPUCAR
/* Round 67 (the draw-time work: owner "start on that remaining job"; MBX.md round 67): the cars on the GPU. A car is
 * a CBasicMesh (+34AEA -> the mesh routine +349F8, back to +34B16): 40-byte vertices (model x y z, int32, at +0x18),
 * 52-byte TFaces (vertex pointers +0xC +0x18 +0x24, texcoords x16 after each, the texture descriptor +0x30), drawn
 * with the matrix [cam+0x3C] (the camera times the car) -- 7 a frame, ~2,000 faces (the census, A4_CARCENSUS). The
 * game's own transform still runs (the vertices' view coords for whoever reads them); after it, a mesh the GPU can
 * draw skips the routine's per-face work (cull, back-face test, class, insert) and is drawn at the frame's first
 * triangle with the list's projection and the car's matrix as the modelview: baked once into per-corner records
 * (x y z u v -, int16, the scenery's layout) grouped by texture and class, a draw a group. A face's class is the
 * routine's: the mode's word (the table at +34DD4, [mode*8 + 4]) kept whole when the face's own flags hold
 * 0x4100000 and without those bits otherwise -- 0x104000 the paint's reflection (mode 1, tri_tex's bake, as the
 * table draws it now), 0x4000 plain; any other class, a coloured-key or alpha texture, a vertex past int16, a mesh
 * nearer than the list's near plane: the game draws it. */
#define GCAR_BASE 0x00466000u
#define GCAR_NI   16u                       /* cars a frame */
#define GCAR_NM   24u                       /* car meshes held */
#define GCAR_NG   6u                        /* (texture, class) groups a mesh */
struct gcitem { uint32_t mesh, F; int32_t M[12]; int16_t box[4]; uint16_t qn, qf; };
struct gcmesh { uint32_t verts, faces, nv, nf, ofs, ng; uint32_t gd[GCAR_NG]; uint8_t gm1[GCAR_NG]; uint16_t gs[GCAR_NG], gc[GCAR_NG];
                uint16_t rad, ext; uint32_t fp[4]; };
struct gcstate { uint32_t magic, frame, n, nmesh, taken, built, draws, frames_drawn;
                 uint32_t refused_mode, refused_class, refused_tex, refused_near, refused_range, refused_full, refused_drawn, stale;
                 struct gcitem it[GCAR_NI]; };
#define GCAR ((volatile struct gcstate *)GCAR_BASE)
#define GCMESH ((struct gcmesh *)(GCAR_BASE + 0x600u))
#define GCBND  ((int16_t (*)[6])(GCAR_BASE + 0x480u))   /* round 71: each car mesh's bounds, as GBND */
_Static_assert(GOBJ_BASE + sizeof(struct gstate) <= GCAR_BASE, "the objects' items under the cars'");
_Static_assert(GCAR_BASE + sizeof(struct gcstate) <= GCAR_BASE + 0x480u, "the cars' items");
_Static_assert(0x480u + GCAR_NM * 12u <= 0x600u, "the cars' bounds");
_Static_assert(GCAR_BASE + 0x600u + GCAR_NM * sizeof(struct gcmesh) <= 0x00467000u, "the cars' meshes");
#define GCAR_MAGIC 0x52414347u                   /* 'GCAR' */
#ifdef A4_CARANIM
#ifndef A4_GPUCAR
#error "A4_CARANIM animates A4_GPUCAR's meshes"
#endif
/* The owner (round 88): "check and make sure the cars wheels are actually spinning". +1B084, which the scene (+DCE2)
 * calls for the player's car before its body is drawn, animates that car's own mesh every render: the 40 faces listed
 * at +26C take the descriptor +180[+66C] (+66C cycling 1, 2 while the speed +7D0 is not 0, else 0: the tyres' two
 * frames), and the 24 vertices indexed at +1AC take x = +20C[i] + r * steer / 1024 (r -3..3 but 0, four vertices
 * each) and y = +23C[i] plus a bounce. The bake froze them on its own render's. With A4_CARANIM that mesh is baked
 * with those faces in groups of their own whose texture is read from a face of theirs when drawn, and the corners on
 * those vertices are copied again at each take; the car is the game's if they cannot be (the state: GCANIM). */
struct gcanim { uint32_t magic, car, frame, mi, verts, ofs, info, refreshed, refused, rebakes; };
#define GCANIM ((volatile struct gcanim *)(GCAR_BASE + 0x600u + GCAR_NM * sizeof(struct gcmesh)))
#define GCANIM_MAGIC 0x4D494E41u                 /* 'ANIM' */
_Static_assert(GCAR_BASE + 0x600u + GCAR_NM * sizeof(struct gcmesh) + sizeof(struct gcanim) <= 0x00467000u, "the cars' animation");
#define GC_GD(me, k) (((me)->gm1[k] & 2u) ? GO32((me)->gd[k] + 0x30u) : (me)->gd[k])   /* a live group: its face's */
#define GC_M1(me, k) ((uint32_t)(me)->gm1[k] & 1u)
#ifdef A4_TYRETINT
#ifndef A4_ANIMTINT
#error "A4_TYRETINT is a colour of A4_ANIMTINT's"
#endif
/* bench (round 89, the owner: "the front wheels are spinning. But the back wheels dont"): a static group on one of the
 * tyre frames' descriptors (the shared slots +1B084 hands the list's faces, car+180[0..2]) -- drawn green */
static int tyre_static(const struct gcmesh *me, uint32_t k)
{
    volatile struct gcanim *A = GCANIM;
    if (A->magic != GCANIM_MAGIC || !A->car || (me->gm1[k] & 2u)) return 0;
    for (uint32_t j = 0; j < 3u; j++) if (me->gd[k] == GO32(A->car + 0x180u + 4u * j)) return 1;
    return 0;
}
#define TYRE_GREEN(me, k) else if (tyre_static(me, k)) { gl_disable(GL_TEXTURE_2D); gl_color4x(0, FX, 0, FX); }
#else
#define TYRE_GREEN(me, k)
#endif
#ifdef A4_FRAMETINT
#if !defined(A4_ANIMTINT) || !defined(A4_WHEELDESC)
#error "A4_FRAMETINT colours A4_ANIMTINT's groups by the frame of A4_WHEELDESC's car"
#endif
/* bench (round 89, the owner: "make a thorough check on all vehicles to ensure all wheels are spinning"): which of the
 * player's tyre frames (car+180[0..2]) a descriptor is, 3 if none; its colour -- frame 1 magenta, frame 2 violet,
 * frame 0 blue (none of the three met on any vehicle's screen otherwise) */
static uint32_t spc_frame(uint32_t d)
{
    const volatile uint32_t *U = (const volatile uint32_t *)A4_GL_CUT;
    const uint32_t car = U[0] == 0x31534457u ? U[2] : 0u;
    if (car) for (uint32_t j = 0; j < 3u; j++) if (GO32(car + 0x180u + 4u * j) == d) return j;
    return 3u;
}
static void tint_frame(uint32_t d)
{
    const uint32_t k = spc_frame(d);
    if (k == 1u) gl_color4x(FX, 0, FX, FX); else if (k == 2u) gl_color4x(FX / 2, 0, FX, FX);
    else if (k == 0u) gl_color4x(0, 0, FX, FX); else gl_color4x(FX, FX, FX, FX);
}
#define ANIM_COLOUR(me, k) tint_frame(GC_GD(me, k))
#else
#define ANIM_COLOUR(me, k) gl_color4x(FX, 0, FX, FX)
#endif
#else
#define GC_GD(me, k) ((me)->gd[k])
#define GC_M1(me, k) ((me)->gm1[k])
#endif
#endif
_Static_assert(0x00467000u + GOBJ_NM * sizeof(struct gmesh) <= GOBJ_HASH, "the mesh table");
_Static_assert(GOBJ_HASH + GOBJ_NH * 2u <= GOBJ_ARENA, "the hash");
#define GHASH ((uint16_t *)GOBJ_HASH)
static uint32_t gobj_slot(uint32_t verts, uint32_t faces) { return ((verts >> 2) ^ (faces >> 3) ^ (verts >> 13)) & (GOBJ_NH - 1u); }
/* the store emptied: every mesh is rebuilt when next drawn (only between frames: a frame's items point into it) */
static void gobj_clear(volatile struct gstate *g)
{
    uint32_t *h = (uint32_t *)GOBJ_HASH;
    for (uint32_t k = 0; k < GOBJ_NH / 2u; k++) h[k] = 0;
    g->nmesh = 0; g->aused = 0; g->full = 0;
#ifdef A4_GPUCAR
    GCAR->nmesh = 0;
#endif
#ifdef A4_CARANIM
    GCANIM->mi = 0;
#endif
#ifdef A4_M1SKY
    M1S->mi = 0;                                    /* the registered mesh went with the store */
#ifdef A4_M1HOOK
    M1S->hn = 0;
#endif
#endif
}
#define GOBJ_MAGIC 0x4A424F47u                   /* 'GOBJ' */
static void gobj_reset(volatile struct gstate *g)
{
    if (g->magic != GOBJ_MAGIC) {
        g->magic = GOBJ_MAGIC; g->nmesh = 0; g->aused = 0;
        g->taken = g->refused_mode = g->refused_tex = g->refused_far = g->refused_full = g->built = g->frames_drawn = g->draws = 0;
        g->calls = g->refused_off = g->refused_drawn = g->refused_mesh = 0;
        g->resets = g->peak = 0; g->batches = g->refused_rot = g->refused_range = g->refused_moved = 0;
        g->stale = g->gaps = 0; g->refused_near = 0;
        g->frame = 0xFFFFFFFFu; g->n = 0; g->drawn = 0;
        gobj_clear(g);
    }
}
/* the object's mesh in the arena (built once; 0 if it cannot be) */
/* Round 71 (r71 on the phone: pickups and the helicopter's light still "clipping through the road ... depending on
 * where I stand"): an item's screen box and depth buckets for the sprites' cover test (gobj_bb_deep) and the list's
 * grid -- from the eight corners of its mesh's own bounds (bnd: x y z lo, x y z hi) turned into view space by its
 * rotation R (Q14, column-major: view r = (R[r] x + R[3+r] y + R[6+r] z) >> 14 + T[r]) and projected, instead of
 * the cube around its bounding sphere. A car seen from behind covers a box about its own size, not the sphere's
 * cube (2.5 times its area); the player's car, whose sphere comes within 512 of the camera, no longer covers the
 * whole screen (it did: every sprite on screen was depth-tested against it). Every corner is ahead of the near
 * plane (the take refused the item otherwise: its sphere holds the corners), so mesh_scr_i projects each.
 * A4_GOBJ_SPHEREBOX (bench): the round 60-70 box. */
static int gitem_box(const uint32_t *gx, int32_t F, const int32_t *R, const int32_t *T, const int16_t *bnd, int32_t rad,
                     volatile int16_t *box, volatile uint16_t *qn, volatile uint16_t *qf)
{
    const int32_t cx = *(const int32_t *)gx[0x40110 / 4] >> 1, cy = *(const int32_t *)gx[0x40114 / 4] >> 1;
    int32_t xlo = 0x7FFFFFFF, ylo = 0x7FFFFFFF, xhi = -0x7FFFFFFF, yhi = -0x7FFFFFFF, zlo = 0x7FFFFFFF, zhi = -0x7FFFFFFF;
    int xgiant = 0;                     /* round 82f: beyond the band by the exact test (A4_CLIPG) */
    (void)xgiant;
    if (F < 1) F = 1;
    if (F > 16383) F = 16383;
#ifdef A4_GOBJ_SPHEREBOX
    (void)bnd; (void)zlo; (void)zhi;
    {   const int32_t r = rad + 2, vx = T[0], vy = T[1], vz = T[2];
        int32_t zn = vz + r, zf = vz - r;
        const uint32_t n_ = zn < 0 ? (uint32_t)(-zn) >> 3 : 0u, f_ = zf < 0 ? (uint32_t)(-zf) >> 3 : 0u;
        *qn = (uint16_t)(n_ > 4095u ? 4095u : n_); *qf = (uint16_t)(f_ > 4095u ? 4095u : f_);
        if (zn > -512) { box[0] = -1; box[1] = -1; box[2] = VP_W; box[3] = VP_H; return 0; }
        if (zf < -0x7FFF) zf = -0x7FFF;
        for (uint32_t k = 0; k < 8u; k++) {
            int32_t x = (k & 1u) ? vx + r : vx - r, y = (k & 2u) ? vy + r : vy - r, sx, sy;
            if (x > 32767) x = 32767;
            if (x < -32767) x = -32767;
            if (y > 32767) y = 32767;
            if (y < -32767) y = -32767;
            mesh_scr_i(gx, F, cx, cy, x, y, (k & 4u) ? zf : zn, &sx, &sy);
            if (sx < xlo) xlo = sx;
            if (sx > xhi) xhi = sx;
            if (sy < ylo) ylo = sy;
            if (sy > yhi) yhi = sy;
        }
    }
#else
    (void)rad;
    /* round 86: each axis's two products a row taken once (18 multiplies, not 72); a corner's row the sum of the same
     * three products as before, so every corner exactly as before (pg85la: the transforms ~0.4 ms a render) */
    int64_t ax[3][2], ay[3][2], az[3][2];
    for (uint32_t r = 0; r < 3u; r++) {
        ax[r][0] = (int64_t)R[r] * bnd[0]; ax[r][1] = (int64_t)R[r] * bnd[3];
        ay[r][0] = (int64_t)R[3u + r] * bnd[1]; ay[r][1] = (int64_t)R[3u + r] * bnd[4];
        az[r][0] = (int64_t)R[6u + r] * bnd[2]; az[r][1] = (int64_t)R[6u + r] * bnd[5];
    }
    for (uint32_t k = 0; k < 8u; k++) {
        const uint32_t ix = k & 1u, iy = (k >> 1) & 1u, iz = (k >> 2) & 1u;
        int32_t v[3], sx, sy;
        for (uint32_t r = 0; r < 3u; r++) v[r] = (int32_t)((ax[r][ix] + ay[r][iy] + az[r][iz]) >> 14) + T[r];
#ifdef A4_GOBJ86CHECK
        {   /* bench: the corner as round 85 took it -- CRK1 [42] corners, [43] differing */
            volatile uint32_t *C = crk_get();
            const int32_t px = bnd[ix ? 3 : 0], py = bnd[iy ? 4 : 1], pz = bnd[iz ? 5 : 2];
            C[42]++;
            for (uint32_t r = 0; r < 3u; r++)
                if (v[r] != (int32_t)(((int64_t)R[r] * px + (int64_t)R[3u + r] * py + (int64_t)R[6u + r] * pz) >> 14) + T[r])
                    C[43]++;
        }
#endif
        if (v[2] > -(ZK + 4)) { box[0] = -1; box[1] = -1; box[2] = VP_W; box[3] = VP_H; zhi = 0; break; }   /* never: the take's test */
#ifdef A4_CLIPG
        /* round 82f: mesh_scr_i wraps past +-32,767 px (the game's projection does): a corner near enough to, or past
         * int16 before the clamp below, is tested exactly on its view coordinates */
        if ((-v[2] < 2 * F || v[0] > 32767 || v[0] < -32767 || v[1] > 32767 || v[1] < -32767)
            && clip_beyond_v(F, cx, cy, v[0], v[1], -v[2])) xgiant = 1;
#endif
        if (v[2] < zlo) zlo = v[2];
        if (v[2] > zhi) zhi = v[2];
        for (uint32_t r = 0; r < 2u; r++) { if (v[r] > 32767) v[r] = 32767; if (v[r] < -32767) v[r] = -32767; }
        mesh_scr_i(gx, F, cx, cy, v[0], v[1], v[2] < -0x7FFF ? -0x7FFF : v[2], &sx, &sy);
        if (sx < xlo) xlo = sx;
        if (sx > xhi) xhi = sx;
        if (sy < ylo) ylo = sy;
        if (sy > yhi) yhi = sy;
    }
    {   const int32_t zn = zhi + 2, zf = zlo - 2;
        const uint32_t n_ = zn < 0 ? (uint32_t)(-zn) >> 3 : 0u, f_ = zf < 0 ? (uint32_t)(-zf) >> 3 : 0u;
        *qn = (uint16_t)(n_ > 4095u ? 4095u : n_); *qf = (uint16_t)(f_ > 4095u ? 4095u : f_);
        if (zhi == 0) return 0; }
#endif
    xlo -= 2; ylo -= 2; xhi += 2; yhi += 2;
#ifdef A4_CLIPG
    /* round 82e: the box reaches more than CLIPG pixels off the panel -- the GPU would clip the item's triangles there
     * itself, in fixed point (the cut in lean_tail sees only the game's own); the take hands the item back */
    const int giant = (xlo < -CLIPG || xhi > VP_W + CLIPG || ylo < -CLIPG || yhi > VP_H + CLIPG) ? 1 : xgiant ? 2 : 0;
#else
    const int giant = 0;
#endif
    box[0] = (int16_t)(xlo < -1 ? -1 : xlo > VP_W ? VP_W : xlo);
    box[1] = (int16_t)(ylo < -1 ? -1 : ylo > VP_H ? VP_H : ylo);
    box[2] = (int16_t)(xhi < -1 ? -1 : xhi > VP_W ? VP_W : xhi);
    box[3] = (int16_t)(yhi < -1 ? -1 : yhi > VP_H ? VP_H : yhi);
    return giant;
}
#ifdef A4_NGWHY
#if defined(A4_OBJWHY) || defined(A4_GOBJCOPYCHECK)
#error "A4_NGWHY keeps the take's texture table in GOB1's cpchk and counts in CRK1 [40..47]"
#endif
#define NGW_TEXTAB (g->cpchk)
#endif
#ifdef A4_DEDUPCEN
/* bench (round 88, RE 3: the phone's GL time ~0.9 us a corner): a baked mesh's corners (12-byte records x y z u v -)
 * against its distinct ones, group by group -- what an indexed draw would hand the driver. CRK1 [40] the objects'
 * corners, [41] distinct, [42] the cars' corners, [43] distinct, [44] object meshes, [45] car meshes */
#if defined(A4_OBJWHY) || defined(A4_BLENDCEN) || defined(A4_NGWHY)
#error "A4_DEDUPCEN counts in CRK1 [40..45]"
#endif
static void dedup_note(uint32_t base, const uint16_t *gs, const uint16_t *gc, uint32_t ng, uint32_t w)
{
    volatile uint32_t *C = crk_get();
    for (uint32_t k = 0; k < ng; k++) {
        const uint32_t *r = (const uint32_t *)(base + 36u * gs[k]);
        const uint32_t n = 3u * gc[k];
        uint32_t u = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t j = 0;
            for (; j < i; j++)
                if (r[3u * j] == r[3u * i] && r[3u * j + 1u] == r[3u * i + 1u] && (r[3u * j + 2u] & 0xFFFFu) == (r[3u * i + 2u] & 0xFFFFu)) break;
            if (j == i) u++;
        }
        C[w] += n; C[w + 1u] += u;
    }
    C[44u + (w >> 1) - 20u]++;
}
#endif
static struct gmesh *gobj_mesh(volatile struct gstate *g, uint32_t obj)
{
    const uint32_t verts = GO32(obj + 0x20u), faces = GO32(obj + 0x28u), nv = GO32(obj + 0x1Cu), nf = GO32(obj + 0x24u);
    if (!verts || !faces || nf == 0u || nf > 1024u || nv == 0u || nv > 256u) return 0;
    uint32_t h = gobj_slot(verts, faces);
    for (uint32_t q; (q = GHASH[h]) != 0u; h = (h + 1u) & (GOBJ_NH - 1u)) {
        const struct gmesh *e = &GMESH[q - 1u];
        if (e->verts == verts && e->faces == faces && e->nf == nf) {
            if (e->fp[0] != GO32(verts) || e->fp[1] != GO32(verts + 4u) || e->fp[2] != GO32(faces)) {
                g->stale++; g->full = 1; return 0;          /* another track's data: emptied at the next frame */
            }
            return &GMESH[q - 1u];
        }
    }
    if (g->full || g->nmesh >= GOBJ_NM || GOBJ_ARENA + (g->aused + 3u * nf) * 12u > GOBJ_STAGE) {
        g->full = 1; g->refused_full++; return 0;           /* emptied at the next frame */
    }
    struct gmesh *me = &GMESH[g->nmesh];
    int16_t *const bnd = GBND[g->nmesh];
    uint32_t ng = 0, o = 0, ext = 0, e2 = 0;
    int16_t *rec = (int16_t *)(GOBJ_ARENA + g->aused * 12u);
    bnd[0] = bnd[1] = bnd[2] = 32767; bnd[3] = bnd[4] = bnd[5] = -32767;
    /* faces grouped by texture index, each group's faces in the mesh's own order */
    for (uint32_t f = 0; f < nf; f++) {
        const uint32_t t = GO8(faces + 10u * f + 3u);
        uint32_t k = 0;
        while (k < ng && me->gt[k] != t) k++;
        if (k == ng) { if (ng == GOBJ_NG) {
#ifdef A4_OBJWHY
            crk_get()[46]++;
#endif
#ifdef A4_NGWHY
            {   /* bench (round 87): a mesh of more than GOBJ_NG groups -- CRK1 [40] such refusals, [41] their groups
                 * summed, [42] the most, [43] their faces, [44] of them every texture plain (the take's own test),
                 * [45] at most 16 groups, [46] at most 24, [47] at most 32 */
                uint8_t tt[64]; uint32_t nt = 0, plain = 1;
                for (uint32_t f2 = 0; f2 < nf; f2++) {
                    const uint32_t t2 = GO8(faces + 10u * f2 + 3u);
                    uint32_t q = 0;
                    while (q < nt && tt[q] != t2) q++;
                    if (q == nt && nt < 64u) tt[nt++] = (uint8_t)t2;
                }
                for (uint32_t q = 0; q < nt; q++) {
                    const uint32_t ts = GO32(NGW_TEXTAB + 4u * tt[q]);
                    if (!ts || !GO32(ts + 4u * TS_PIX) || GO8(ts + 0x28u) != 0xFFu || GO32(ts + 0x2Cu) != 0u
                        || GO32(ts + 4u) + 1u > 1024u || GO32(ts + 8u) + 1u > 1024u) plain = 0;
                }
                volatile uint32_t *C = crk_get();
                C[40]++; C[41] += nt; if (nt > C[42]) C[42] = nt; C[43] += nf; C[44] += plain;
                C[45] += nt <= 16u; C[46] += nt <= 24u; C[47] += nt <= 32u;
            }
#endif
            g->refused_full++; return 0; } me->gt[ng] = (uint8_t)t; ng++; }
    }
    for (uint32_t k = 0; k < ng; k++) {
        me->gs[k] = (uint16_t)o; me->gc[k] = 0;
        for (uint32_t f = 0; f < nf; f++) {
            const uint32_t fp = faces + 10u * f;
            if (GO8(fp + 3u) != me->gt[k]) continue;
            static const uint8_t vi[3] = { 1, 0, 2 }, ui[3] = { 6, 4, 8 };   /* corner: vertex byte, its u byte (v next) */
            for (uint32_t c = 0; c < 3u; c++) {
                const uint32_t v = GO8(fp + vi[c]);
                if (v >= nv) return 0;
                const uint32_t vp = verts + 6u * v;
                int16_t *r = rec + (o * 3u + c) * 6u;
                r[0] = GOS16(vp); r[1] = GOS16(vp + 2u); r[2] = GOS16(vp + 4u);
                for (uint32_t a = 0; a < 3u; a++) { const uint32_t e = (uint32_t)go_iabs(r[a]); if (e > ext) ext = e;
                                                    if (r[a] < bnd[a]) bnd[a] = r[a];
                                                    if (r[a] > bnd[3u + a]) bnd[3u + a] = r[a]; }
                {   const uint32_t q2 = (uint32_t)(r[0] * r[0]) + (uint32_t)(r[1] * r[1]) + (uint32_t)(r[2] * r[2]);
                    if (q2 > e2) e2 = q2; }
                r[3] = (int16_t)(GO8(fp + ui[c]) << 4); r[4] = (int16_t)(GO8(fp + ui[c] + 1u) << 4); r[5] = 0;
            }
            o++; me->gc[k]++;
        }
    }
    me->verts = verts; me->faces = faces; me->nf = nf; me->ofs = g->aused; me->ng = ng; me->ext = (uint16_t)ext;
    {   uint32_t x = e2, r = 0, b = 1u << 30;               /* the radius: isqrt of the farthest corner's square, up */
        while (b > x) b >>= 2;
        while (b) { if (x >= r + b) { x -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
        me->rad = (uint16_t)(r + 1u > 0xFFFFu ? 0xFFFFu : r + 1u); }
    me->fp[0] = GO32(verts); me->fp[1] = GO32(verts + 4u); me->fp[2] = GO32(faces);
#ifdef A4_DEDUPCEN
    dedup_note(GOBJ_ARENA + 12u * me->ofs, (const uint16_t *)me->gs, (const uint16_t *)me->gc, me->ng, 40u);
#endif
    GHASH[h] = (uint16_t)(g->nmesh + 1u);
    g->aused += 3u * nf; g->nmesh++; g->built++;
    if (g->aused > g->peak) g->peak = g->aused;
    return me;
}
/* the lifted +CE8C's entry (eng/edits.py): 1 = taken, the game's path skipped */
int a4_obj_take(uint32_t obj, uint32_t ctx, uint32_t textab, uint32_t r3)
{
    (void)r3;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile struct gstate *g = GOBJ;
    gobj_reset(g);
    g->calls++;
    if ((A4_PERF[PF_MODE] & (AB_MESH | AB_LEAN | AB_DEFER)) != (AB_MESH | AB_LEAN)
        || s->up != A4_GL_MAGIC || !s->zbits || !s->abits || !MESH->gctx) { g->refused_off++; return 0; }
    if (g->frame != s->frames) {
        /* no objects for 64 frames (a menu, a load): the next race's data may sit where this one's did */
        if (s->frames - g->frame > 64u && g->nmesh) { g->full = 1; g->gaps++; }
        g->frame = s->frames; g->n = 0; g->drawn = 0;
#ifdef A4_GOBJNG
        g->ngsum = 0;
#endif
        if (g->full) { gobj_clear(g); g->resets++; }
    }
    if (g->drawn || g->n >= GOBJ_NI) { g->refused_drawn++; return 0; }
#ifdef A4_GOBJ_AB
    /* bench (phone round 60): the objects on and off by turns of 2^A4_GOBJ_AB frames in one run, the frames they
     * draw marked (a yellow 16 x 8 bar, top middle: a4_gl_flush; magenta is the composite's sentinel), so neighbouring frames show one place both ways */
    if ((s->frames >> (A4_GOBJ_AB)) & 1u) { g->refused_off++; return 0; }
#endif
    const uint32_t cam = GO32(ctx + 4u), mp = cam ? GO32(cam + 0x3Cu) : 0, cp = cam ? GO32(cam + 0x38u) : 0;
#ifdef A4_CAMADDR
    {   /* bench (round 72, the vanishing scenery): the mesh context's camera and its focal (cam+4), stored only when
         * they change, for EKA2L1_WATCH on 0x454400..0x454408 */
        volatile uint32_t *w = (volatile uint32_t *)0x00454400u;
        if (w[0] != cam) w[0] = cam;
        if (cam && w[1] != GO32(cam + 4u)) w[1] = GO32(cam + 4u);
    }
#endif
    if (!mp || !cp || mp == cp) {
#ifdef A4_OBJWHY
        crk_get()[44]++;                                   /* bench: [44] the mode refusals */
#endif
        g->refused_mode++; return 0; }
    const int32_t *M = (const int32_t *)mp, *C = (const int32_t *)cp;   /* the object's, the camera's */
    for (uint32_t k = 0; k < 9u; k++) if (M[k] != C[k]) { g->refused_rot++; return 0; }
    const int32_t px = (int32_t)GO32(obj), py = (int32_t)GO32(obj + 4u), pz = (int32_t)GO32(obj + 8u);
    for (uint32_t r = 0; r < 3u; r++) {                    /* +321BC's arithmetic, 32-bit as the game's */
        const uint32_t q = (uint32_t)C[r] * (uint32_t)px + (uint32_t)C[3u + r] * (uint32_t)py + (uint32_t)C[6u + r] * (uint32_t)pz;
        if (M[9u + r] != C[9u + r] + ((int32_t)q >> 14)) { g->refused_moved++; return 0; }
    }
#ifdef A4_NGWHY
    g->cpchk = textab;                                     /* bench: the take's texture table, for gobj_mesh's census */
#endif
    struct gmesh *me = gobj_mesh(g, obj);
    if (!me) {
#ifdef A4_OBJWHY
        crk_get()[45]++;                                   /* bench: [45] the mesh refusals ([46] of them, > GOBJ_NG groups) */
#endif
        g->refused_mesh++; return 0; }
    for (uint32_t k = 0; k < me->ng; k++) {                /* every texture plain: the list's class */
        const uint32_t ts = GO32(textab + 4u * me->gt[k]);
        if (!ts || !GO32(ts + 4u * TS_PIX) || GO8(ts + 0x28u) != 0xFFu || GO32(ts + 0x2Cu) != 0u
            || GO32(ts + 4u) + 1u > 1024u || GO32(ts + 8u) + 1u > 1024u) {
#ifdef A4_OBJWHY
            {   /* bench (round 86): the first test the texture fails -- CRK1 [40] none / no texels, [41] +0x28 != 0xFF,
                 * [42] an alpha map at +0x2C, [43] larger than 1,024; [47] the refused objects' faces */
                volatile uint32_t *C = crk_get();
                C[!ts || !GO32(ts + 4u * TS_PIX) ? 40 : GO8(ts + 0x28u) != 0xFFu ? 41 : GO32(ts + 0x2Cu) ? 42 : 43]++;
                C[47] += me->nf;
            }
#endif
            g->refused_tex++; return 0; }
    }
    if (g->n == 0u) {                                      /* the frame's camera: the origin o at its place */
        int64_t o[3];
        for (uint32_t r = 0; r < 3u; r++) {                /* p - c = R^T t / 2^14 (R / 2^14 a rotation) */
            o[r] = -(((int64_t)C[3u * r] * C[9] + (int64_t)C[3u * r + 1u] * C[10] + (int64_t)C[3u * r + 2u] * C[11]) >> 14);
            if (o[r] > 0x3FFFFFFF || o[r] < -0x3FFFFFFF) o[r] = 0;
        }
        for (uint32_t r = 0; r < 3u; r++) {
            const int64_t t = C[9u + r] + (((int64_t)C[r] * o[0] + (int64_t)C[3u + r] * o[1] + (int64_t)C[6u + r] * o[2]) >> 14);
            if (t > 32000 || t < -32000) { o[0] = o[1] = o[2] = 0; break; }
        }
        for (uint32_t r = 0; r < 3u; r++) {
            g->o[r] = (int32_t)o[r];
            g->T[r] = C[9u + r] + (int32_t)(((int64_t)C[r] * o[0] + (int64_t)C[3u + r] * o[1] + (int64_t)C[6u + r] * o[2]) >> 14);
        }
        if (go_iabs(g->T[0]) > 32000 || go_iabs(g->T[1]) > 32000 || go_iabs(g->T[2]) > 32000) { g->refused_range++; return 0; }
        for (uint32_t k = 0; k < 9u; k++) g->R[k] = C[k];
    } else {
        for (uint32_t k = 0; k < 9u; k++) if (g->R[k] != C[k]) { g->refused_rot++; return 0; }
    }
    /* Phone round 60 (bench A/B, A4_GOBJ_AB): the GPU's near plane is the list's (w = ZK - ZK/64), and an object
     * nearer than that in part lost that part -- a tunnel wall, a parasol, a lamp post beside the car gone and what
     * is behind them showing. The list never takes such a face; the whole object goes to the game. */
    if (M[11] + (int32_t)me->rad + 2 > -(ZK + 4)) { g->refused_near++; return 0; }
    const int64_t dx = (int64_t)px - g->o[0], dy = (int64_t)py - g->o[1], dz = (int64_t)pz - g->o[2];
    const int64_t lim = 32767 - (int64_t)me->ext;
    if (dx > lim || dx < -lim || dy > lim || dy < -lim || dz > lim || dz < -lim) { g->refused_range++; return 0; }
#ifdef A4_GOBJNG
    if (g->ngsum + me->ng > GOBJ_NE) { g->refused_drawn++; return 0; }   /* the flush would leave its groups undrawn */
#endif
    volatile struct gitem *it = &g->it[g->n++];
    it->mesh = (uint32_t)(uintptr_t)me; it->textab = textab;
    it->d[0] = (int32_t)dx; it->d[1] = (int32_t)dy; it->d[2] = (int32_t)dz;
    {   /* Phone round 60: the table's untested classes -- a prop's own shadow (bikes, tyres black), cut-outs -- were
         * painted over these objects: they are tested only where the list's tile grid holds a nearer face, and the
         * objects were in no grid. So each object's screen box and depth buckets (as mesh_take's: ZW >> 3): since
         * round 71 its mesh's own bounds turned and projected (gitem_box); to round 70 the cube around its bounding
         * sphere. */
        const uint32_t *gx = (const uint32_t *)(uintptr_t)MESH->gctx;
        const int gb = gitem_box(gx, (int32_t)GO32(cam + 4u), M, M + 9, GBND[me - GMESH], (int32_t)me->rad, it->box, &it->qn, &it->qf);
        if (gb) {
#ifdef A4_CLIPG
            volatile uint32_t *C = crk_get();
            g->n--; C[33]++; if (gb == 2) C[38]++; return 0;   /* round 82e: to the game, whose triangles lean_tail cuts */
#endif
        }
    }
    g->F = GO32(cam + 4u);
#ifdef A4_GOBJNG
    g->ngsum += me->ng;
#endif
#ifdef A4_OBJMODECEN
    {   /* bench (round 88, the black props): the objects taken by the class word their mesh mode ([ctx], +CE8C's call
         * of +349F8) gives -- CRK1 [40..47] four (class, objects taken) pairs, the first four classes met */
        extern const int32_t a4_hc_25e8;
        const uint32_t gb_ = (uint32_t)(uintptr_t)&a4_hc_25e8 + (uint32_t)a4_hc_25e8 - (0x25E8u | 1u);
        const uint32_t md_ = GO32(ctx), w1_ = md_ <= 7u ? GO32(GO32(gb_ + 0x34DD4u) + 8u * md_ + 4u) : 0xFFFF0000u | md_;
        volatile uint32_t *C = crk_get();
        for (uint32_t q = 0; q < 4u; q++)
            if (C[40u + 2u * q] == w1_ || !C[41u + 2u * q]) { C[40u + 2u * q] = w1_; C[41u + 2u * q]++; break; }
    }
#endif
    g->taken++;
    return 1;
}
/* the frame's objects, before the list (a4_gl_draw_prim, the walk's first triangle) */
/* Round 78 (phone round 77, the owner: "a whole section of the screen (upper half) gets chopped off", "pops out and
 * in again ... at random intervals"; LA's records: objects drawn with an empty list in 456 of 1,402 renders, Paris 37
 * of 829): the composite copies only the frame's drawn rows (miny..maxy). The list sets them all when it draws a face
 * (mesh_draw), the table's triangles and sprites by their own rows -- but the GPU's objects and cars set none, so in a
 * frame whose list is empty the rows above the table's topmost triangle were never copied and the game's own sky
 * stood where the buildings were drawn. Each drawn item's screen box (conservative: its bounding sphere x 1.75, or
 * the car mesh's bounds, projected) now extends the rows. */
#ifdef A4_ROWCHECK
/* bench: the old rows kept (the items do not extend them) and the items' own top row recorded beside the composite's
 * top -- FRC1's camera-x word becomes miny | the items' top << 16 (a4_gl_flush): renders whose items began above the
 * composite lost those rows */
#define rc_miny (*(volatile uint32_t *)0x005B03F0u)      /* a free scratch word (the wreck state ends at 0x5B0288) */
#endif
static void rows_extend(volatile struct glr *s, const volatile int16_t *b)
{
    int32_t y0 = b[1], y1 = b[3];
    if (b[0] > b[2] || y0 > y1 || y1 < 0 || y0 >= VP_H) return;    /* off screen */
    if (y0 < 0) y0 = 0;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
#ifdef A4_ROWCHECK
    if ((uint32_t)y0 < rc_miny) rc_miny = (uint32_t)y0;
    (void)s;
#else
    if ((uint32_t)y0 < s->miny) s->miny = (uint32_t)y0;
    if ((uint32_t)y1 > s->maxy) s->maxy = (uint32_t)y1;
#endif
}
/* Round 86: a stable LSD radix sort of n (key, ref) pairs by key, a byte a pass, the passes where every key has the
 * same byte skipped; the result back in key / ref. Stable: equal keys keep their order. */
static void gobj_sort(uint32_t *key, uint32_t *ref, uint32_t n)
{
    uint32_t *k0 = key, *r0 = ref, *k1 = GOBJ_KEY2, *r1 = GOBJ_REF2, *const cnt = GOBJ_CNT, diff = 0;
    for (uint32_t i = 1; i < n; i++) diff |= key[i] ^ key[0];
    for (uint32_t sh = 0; sh < 32u; sh += 8u) {
        if (!((diff >> sh) & 255u)) continue;
        for (uint32_t b = 0; b < 256u; b++) cnt[b] = 0;
        for (uint32_t i = 0; i < n; i++) cnt[(k0[i] >> sh) & 255u]++;
        for (uint32_t b = 0, p = 0; b < 256u; b++) { const uint32_t c = cnt[b]; cnt[b] = p; p += c; }
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t d = cnt[(k0[i] >> sh) & 255u]++;
            k1[d] = k0[i]; r1[d] = r0[i];
        }
        uint32_t *t = k0; k0 = k1; k1 = t; t = r0; r0 = r1; r1 = t;
    }
    if (k0 != key) for (uint32_t i = 0; i < n; i++) { key[i] = k0[i]; ref[i] = r0[i]; }
}
static void gobj_flush(volatile struct glr *s, uint32_t *gctx)
{
    volatile struct gstate *g = GOBJ;
    if (g->magic != GOBJ_MAGIC || g->frame != s->frames || g->drawn) return;
    g->drawn = 1;
    const uint32_t n = g->n;
    if (!n) return;
    int32_t F = (int32_t)g->F;
    if (F < 1) F = 1;
    if (F > 16383) F = 16383;
    const int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int P[16], MV[16], TM[16];
    for (int i = 0; i < 16; i++) { P[i] = 0; MV[i] = 0; TM[i] = 0; }
    P[0] = (F << 17) / VP_W; P[5] = (F << 17) / VP_H;            /* the list's projection (mesh_draw) */
    P[8] = FX - (cx << 17) / VP_W; P[9] = (cy << 17) / VP_H - FX; P[11] = -FX;
    P[8] += (2 * PX_OFF_ALL) / VP_W; P[9] += (2 * PX_OFF_ALL) / VP_H;   /* the 2D projection's offset (PX_OFF) */
    P[14] = ZK * FX - ((ZK * FX) >> 6);
    gl_matrixmode(GL_PROJECTION); gl_loadmatrixx(P);
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_GEQUAL); gl_enable(GL_CULL_FACE); gl_depthmask(1);
    gl_vertexptr(3, GL_SHORT, 12, (const void *)GOBJ_STAGE);
    gl_texcoordptr(2, GL_SHORT, 12, (const void *)(GOBJ_STAGE + 6u));
#ifdef A4_OBJFLAT
    gl_disable(GL_TEXTURE_2D); gl_color4x(0, FX, 0, FX);    /* bench (round 84, Dubai): the objects untextured, solid green */
#endif
    const uint16_t *m1map = (const uint16_t *)gctx[0x5c / 4];
    const uint16_t *m1tab = m1_table(gctx);
    /* one modelview: column-major GL_FIXED, rotation / 16384 = << 2, translation << 16 (|T| <= 32000: the take) */
    MV[0] = g->R[0] << 2; MV[1] = g->R[1] << 2; MV[2] = g->R[2] << 2;
    MV[4] = g->R[3] << 2; MV[5] = g->R[4] << 2; MV[6] = g->R[5] << 2;
    MV[8] = g->R[6] << 2; MV[9] = g->R[7] << 2; MV[10] = g->R[8] << 2;
    MV[12] = g->T[0] << 16; MV[13] = g->T[1] << 16; MV[14] = g->T[2] << 16; MV[15] = FX;
    gl_matrixmode(GL_MODELVIEW); gl_loadmatrixx(MV);
    gl_matrixmode(GL_TEXTURE);
    TM[10] = FX; TM[15] = FX;
    /* the frame's (texture, item, group)s, sorted by texture: a draw a texture */
    uint32_t *const key = GOBJ_KEY, *const ref = GOBJ_REF;
    uint32_t ne = 0;
#ifdef A4_GOBJINSSORT
    /* bench (round 86): the insertion sort to round 85 -- 0.6 ms a render of shifting (pg85la) */
    for (uint32_t i = 0; i < n; i++) {
        const struct gmesh *me = (const struct gmesh *)(uintptr_t)g->it[i].mesh;
        for (uint32_t k = 0; k < me->ng && ne < GOBJ_NE; k++) {
            const uint32_t ts = GO32(g->it[i].textab + 4u * me->gt[k]), r = (i << 8) | k;
            uint32_t j = ne++;
            while (j > 0u && key[j - 1u] > ts) { key[j] = key[j - 1u]; ref[j] = ref[j - 1u]; j--; }
            key[j] = ts; ref[j] = r;
        }
    }
#else
    /* round 86: taken in order, then sorted by a stable radix sort -- the insertion sort's order exactly: refs rise
     * with the order taken (item i, group k < 256: (i << 8) | k), so both are the sort by (texture, ref) */
    for (uint32_t i = 0; i < n; i++) {
        const struct gmesh *me = (const struct gmesh *)(uintptr_t)g->it[i].mesh;
        for (uint32_t k = 0; k < me->ng && ne < GOBJ_NE; k++) {
            key[ne] = GO32(g->it[i].textab + 4u * me->gt[k]); ref[ne] = (i << 8) | k; ne++;
        }
    }
    gobj_sort(key, ref, ne);
#endif
#ifdef A4_OBJWHY
    {   /* bench (round 86): the frame's groups against GOBJ_NE -- GOB1's cpchk the most in a flush, cpdiff the flushes
         * that reached it (the groups past it are not drawn) */
        uint32_t want = 0;
        for (uint32_t i = 0; i < n; i++) want += ((const struct gmesh *)(uintptr_t)g->it[i].mesh)->ng;
        if (want > g->cpchk) g->cpchk = want;
        if (want > GOBJ_NE) g->cpdiff++;
    }
#endif
#ifdef A4_GOBJ86CHECK
    {   /* bench (round 86): (texture, ref) strictly rising, as the insertion sort's -- CRK1 [40] frames, [41] faults */
        volatile uint32_t *C = crk_get();
        C[40]++;
        for (uint32_t e = 1; e < ne; e++)
            if (key[e - 1u] > key[e] || (key[e - 1u] == key[e] && ref[e - 1u] >= ref[e])) C[41]++;
    }
#endif
    int lw = -1, lh = -1; uint32_t lastid = 0xFFFFFFFFu, draws = 0;
    for (uint32_t e = 0; e < ne; ) {
        const uint32_t ts = key[e];
        uint32_t id; int wsh, hsh;
        DARKPATH(2u);
        const int ok = tri_tex(s, KIND_TEX, 0, ts, m1map, m1tab, &id, &wsh, &hsh) >= 0;
        if (ok) {
            if (wsh != lw || hsh != lh) { lw = wsh; lh = hsh; TM[0] = 4096 >> lw; TM[5] = 4096 >> lh; gl_loadmatrixx(TM); }
            if (id != lastid) { lastid = id; gl_bindtex(GL_TEXTURE_2D, id & 0x0FFFFFFFu); }
        }
        uint32_t *dst = (uint32_t *)GOBJ_STAGE, nv = 0;
        for (; e < ne && key[e] == ts; e++) {
            if (!ok) continue;
            const volatile struct gitem *it = &g->it[ref[e] >> 8];
            const struct gmesh *me = (const struct gmesh *)(uintptr_t)it->mesh;
            const uint32_t k = ref[e] & 255u, dxx = (uint32_t)it->d[0], dyy = (uint32_t)it->d[1] << 16, dzz = (uint32_t)it->d[2];
            const uint32_t *src = (const uint32_t *)(GOBJ_ARENA + 12u * (me->ofs + 3u * me->gs[k]));
#ifdef A4_PX6
            /* round 67: the copy in ARMv6 (a4_px.s a4_gobj_copy, two halves a SADD16), in runs the staging holds --
             * a group's corners and the staging's room both multiples of 3 */
            for (uint32_t left = 3u * me->gc[k]; left; ) {
                if (nv == GOBJ_SN) {                        /* staging full: draw what it holds */
                    gl_drawarrays(GL_TRIANGLES, 0, (int)nv); draws++;
                    dst = (uint32_t *)GOBJ_STAGE; nv = 0;
                }
                uint32_t c = GOBJ_SN - nv;
                if (c > left) c = left;
                a4_gobj_copy(dst, src, c, (dxx & 0xFFFFu) | dyy, dzz & 0xFFFFu);
#ifdef A4_GOBJCOPYCHECK
                if ((s->frames & 15u) == 0u) {              /* bench: the C loop's words against the copy's */
                    g->cpchk++;
                    for (uint32_t q = 0; q < c; q++) {
                        const uint32_t w0 = src[3u * q], w1 = src[3u * q + 1u];
                        if (dst[3u * q] != (((w0 + dxx) & 0xFFFFu) | ((w0 + dyy) & 0xFFFF0000u))) g->cpdiff++;
                        if (dst[3u * q + 1u] != (((w1 + dzz) & 0xFFFFu) | (w1 & 0xFFFF0000u))) g->cpdiff++;
                        if (dst[3u * q + 2u] != src[3u * q + 2u]) g->cpdiff++;
                    }
                }
#endif
                dst += 3u * c; src += 3u * c; nv += c; left -= c;
            }
#else
            for (uint32_t c = 3u * me->gc[k]; c; c--, src += 3) {
                if (nv == GOBJ_SN) {                        /* staging full: draw what it holds */
                    gl_drawarrays(GL_TRIANGLES, 0, (int)nv); draws++;
                    dst = (uint32_t *)GOBJ_STAGE; nv = 0;
                }
                const uint32_t w0 = src[0], w1 = src[1];  /* x y, z u, v -: offset x, y, z (int16, no carry across) */
                dst[0] = ((w0 + dxx) & 0xFFFFu) | ((w0 + dyy) & 0xFFFF0000u);
                dst[1] = ((w1 + dzz) & 0xFFFFu) | (w1 & 0xFFFF0000u);
                dst[2] = src[2];
                dst += 3; nv++;
            }
#endif
        }
        if (nv) { gl_drawarrays(GL_TRIANGLES, 0, (int)nv); draws++; }
    }
    g->batches += draws;
    g->draws += ne; g->frames_drawn++;
    for (uint32_t i = 0; i < n; i++) rows_extend(s, g->it[i].box);   /* round 78: their rows composited */
    MESH->active = 1;                                       /* the table's classes depth-test against them */
#ifdef A4_OBJFLAT
    gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
#endif
    gl_loadidentity();                                       /* the texture matrix */
    gl_matrixmode(GL_MODELVIEW); gl_loadidentity();
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(PX_OFF_ALL, VP_W*FX + PX_OFF_ALL, VP_H*FX - PX_OFF_ALL, -PX_OFF_ALL, -FX, FX);              /* bring-up's */
    gl_matrixmode(GL_MODELVIEW);
    gl_depthfunc(GL_GEQUAL);                                 /* bring-up's */
    gl_disable(GL_CULL_FACE); gl_disable(GL_DEPTH_TEST);
}
#ifdef A4_GPUCAR
static uint32_t gcar_gbase(void)                    /* the game's code base, from a placeholder the injector resolves */
{
    extern const int32_t a4_hc_25e8;
    return (uint32_t)(uintptr_t)&a4_hc_25e8 + (uint32_t)a4_hc_25e8 - (0x25E8u | 1u);
}
#ifdef A4_WHEELCEN
/* bench (the owner: "check and make sure the cars wheels are actually spinning"): each later take of a baked car mesh
 * set against the game's live mesh, corner by corner in the bake's own order -- CRK1 [40] takes compared, [41] of them
 * with a corner's position changed, [42] with a texcoord changed, [43] with a face's group (descriptor or class)
 * changed; the last take with any: [44] corners moved, [45] texcoords changed, [46] faces regrouped | nf << 16,
 * [47] its vertex array. CUT1's place (0x5C0900): [1] changed takes, then a ring of 12 of them, 24 words each -- the
 * frame, the mesh's index, its verts, moved | texcoords << 16, regrouped, the first moved vertex's address, its baked
 * x | y << 16 and z, its live x | y << 16 and z, the first changed texcoord's face | corner, baked u | v << 16, live,
 * the first regrouped face, its descriptor, its flags, the mesh's takes and changed takes so far; then from word 300
 * each mesh's takes and changed takes (24 x 2) */
static void wheel_cen(const struct gcmesh *me, uint32_t verts, uint32_t faces, uint32_t nf, uint32_t w1)
{
    volatile uint32_t *C = crk_get(), *U = (volatile uint32_t *)A4_GL_CUT;
    if (U[0] != 0x31545543u) { for (uint32_t k = 1; k < 386u; k++) U[k] = 0; U[0] = 0x31545543u; }
    const uint32_t mi = (uint32_t)(me - GCMESH);
    const int16_t *rec = (const int16_t *)(GOBJ_ARENA + 12u * me->ofs);
    uint32_t dp = 0, du = 0, dg = 0, o = 0, pv = 0, pb0 = 0, pb1 = 0, pl0 = 0, pl1 = 0, uf = 0, ub = 0, ul = 0, gf = 0;
    const uint32_t *aw = 0; uint32_t na = 0, rep[2] = { 0u, 0u };   /* A4_CARANIM's animated faces: their live groups */
#ifdef A4_CARANIM
    {   volatile struct gcanim *A = GCANIM;
        if (A->magic == GCANIM_MAGIC && A->mi == mi + 1u && A->verts == verts && A->ofs == me->ofs) {
            aw = (const uint32_t *)(uintptr_t)A->info; na = aw[0] & 0xFFFFu;
            for (uint32_t k = 0; k < me->ng; k++) if (me->gm1[k] & 2u) rep[me->gm1[k] & 1u] = me->gd[k];
        }
    }
#endif
    for (uint32_t k = 0; k < me->ng; k++)
        for (uint32_t f = 0, ja = 0; f < nf; f++) {
            const uint32_t fp = faces + 52u * f, fl = GO32(fp + 4u);
            const uint32_t m1 = (((fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u)) == 0x104000u) ? 1u : 0u;
            uint32_t key = GO32(fp + 0x30u), km = m1;
            if (ja < na && (aw[1u + ja] & ~3u) == fp) { ja++; key = rep[m1]; km = m1 | 2u; }
            if (key != me->gd[k] || km != me->gm1[k]) continue;
            if ((km & 2u) && GO32(fp + 0x30u) != GO32(key + 0x30u)) dg++;   /* drawn with another face's texture */
            if (o >= nf) { dg++; continue; }
            for (uint32_t cn = 0; cn < 3u; cn++) {
                const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
                const int16_t *r = rec + (o * 3u + cn) * 6u;
                const int16_t x = (int16_t)GO32(vp + 0x18u), y = (int16_t)GO32(vp + 0x1Cu), z = (int16_t)GO32(vp + 0x20u);
                if (x != r[0] || y != r[1] || z != r[2]) {
                    if (!dp++) { pv = vp; pb0 = (uint16_t)r[0] | (uint32_t)(uint16_t)r[1] << 16; pb1 = (uint16_t)r[2];
                                 pl0 = (uint16_t)x | (uint32_t)(uint16_t)y << 16; pl1 = (uint16_t)z; }
                }
                const int16_t u = (int16_t)GO32(fp + 0x10u + 12u * cn), v = (int16_t)GO32(fp + 0x14u + 12u * cn);
                if (u != r[3] || v != r[4]) {
                    if (!du++) { uf = fp | cn; ub = (uint16_t)r[3] | (uint32_t)(uint16_t)r[4] << 16;
                                 ul = (uint16_t)u | (uint32_t)(uint16_t)v << 16; }
                }
            }
            o++;
        }
    if (o != nf) dg += o > nf ? o - nf : nf - o;
    if (dg) {   /* the first face in no group of the bake */
        for (uint32_t f = 0, ja = 0; f < nf && !gf; f++) {
            const uint32_t fp = faces + 52u * f, fl = GO32(fp + 4u);
            const uint32_t m1 = (((fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u)) == 0x104000u) ? 1u : 0u;
            uint32_t key = GO32(fp + 0x30u), km = m1;
            if (ja < na && (aw[1u + ja] & ~3u) == fp) { ja++; key = rep[m1]; km = m1 | 2u; }
            uint32_t k = 0;
            while (k < me->ng && !(key == me->gd[k] && km == me->gm1[k])) k++;
            if (k == me->ng) gf = fp;
        }
    }
    C[40]++; if (dp) C[41]++; if (du) C[42]++; if (dg) C[43]++;
    if (mi < 24u) { U[300u + 2u * mi]++; if (dp || du || dg) U[301u + 2u * mi]++; }
    if (dp || du || dg) {
#ifdef A4_WHEELGATE
        *(volatile uint32_t *)0x005C30F0u = 1u;   /* bench: EKA2L1_WATCHGATE's word (FRC4's spare), open from the first change */
#endif
        C[44] = dp; C[45] = du; C[46] = dg | nf << 16; C[47] = verts;
        volatile uint32_t *w = U + 2u + (U[1] % 12u) * 24u;
        w[0] = ((volatile struct glr *)A4_GL_SCRATCH)->frames; w[1] = mi; w[2] = verts; w[3] = dp | du << 16; w[4] = dg;
        w[5] = pv; w[6] = pb0; w[7] = pb1; w[8] = pl0; w[9] = pl1; w[10] = uf; w[11] = ub; w[12] = ul;
        w[13] = gf; w[14] = gf ? GO32(gf + 0x30u) : 0u; w[15] = gf ? GO32(gf + 4u) : 0u;
        w[16] = mi < 24u ? U[300u + 2u * mi] : 0u; w[17] = mi < 24u ? U[301u + 2u * mi] : 0u;
        U[1]++;
    }
}
#endif
#ifdef A4_CARANIM
static uint32_t gc_isqrt(uint32_t x);
/* +DCE2 (eng/edits.py): the car +1B084 is about to animate, this render */
void a4_car_anim(uint32_t car)
{
    volatile struct gcanim *A = GCANIM;
    if (A->magic != GCANIM_MAGIC) { A->mi = 0; A->refreshed = A->refused = A->rebakes = 0; A->magic = GCANIM_MAGIC; }
#ifdef A4_LAMPFIX
    {   /* Round 89 (the owner: the Z1000 "suffers from the same shadows issue and the braking light doesn't work"). A
         * car's lamp vertices are the six words at car+80 (the .obj's trailing list: head lamps, tail lamps, a third
         * pair -- the Ducati 1098's 348 347 349 350 351 351). The Z1000's .obj ends with an empty list (carsb.bar
         * Cars\Z1k.obj), so all six are vertex 0 -- low inside the bike by the front wheel: its brake glow drawn
         * there, hidden by the bike but for an edge beside the wheel as it leans. Given its own: the head lamp 359
         * (0, 38, -35), the tail lamp 388 / 436 (0, 42, 49), as the other bikes' lists place them. The game reads the
         * six every render (patched at the start, the brake glow sits on the tail: bk_lf_12). Only a car whose six
         * are zero and whose mesh is the Z1000's (mesh+8 516 vertices, mesh+10 810 faces; 0, 359, 388, 436 where its
         * file has them) -- the player's or an opponent's; every other model lists its own lamps. */
        const uint32_t mesh = GO32(car + 0x108u), verts = mesh ? GO32(mesh + 4u) : 0u;
        uint32_t zero = verts != 0u;
        for (uint32_t k = 0; k < 6u && zero; k++) if (GO32(car + 0x80u + 4u * k)) zero = 0;
        if (zero && GO32(mesh + 8u) == 516u && GO32(mesh + 0x10u) == 810u) {   /* the mesh's vertices, faces */
#define LFV(i, x, y, z) ((int32_t)GO32(verts + 40u * (i) + 0x18u) == (x) && (int32_t)GO32(verts + 40u * (i) + 0x1Cu) == (y) \
                         && (int32_t)GO32(verts + 40u * (i) + 0x20u) == (z))
            if (LFV(0u, 4, 14, -38) && LFV(359u, 0, 38, -35) && LFV(388u, 0, 42, 49) && LFV(436u, 0, 42, 49)) {
                static const uint16_t lamps[6] = { 359u, 359u, 388u, 436u, 388u, 436u };
                for (uint32_t k = 0; k < 6u; k++) *(volatile uint32_t *)(uintptr_t)(car + 0x80u + 4u * k) = lamps[k];
            }
#undef LFV
        }
    }
#endif
#ifdef A4_LAMPSCAN
    if (GO32(car + 0x1A8u)) {
        /* bench (round 89, the owner: the Z1000's brake light): where the game keeps a car's lamp vertices (the .obj's
         * trailing list -- none in the Z1000's). 'LMP1' in CUT1's place, once a race for the player's car: [1] the car,
         * [2] its mesh [car+108], [3] the vertices, [4] their count; from [8], up to 40 finds, 2 words each: where (0
         * the car, 1 the mesh object) << 28 | offset, then what -- a pointer to vertex i (1 << 28 | i), a word or a
         * halfword pair equal to a lamp index of the Ducati 1098 (347..351: 2 << 28 | value), three int32 equal to a
         * lamp vertex's x y z (3 << 28 | vertex) */
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
        const uint32_t mesh = GO32(car + 0x108u), verts = mesh ? GO32(mesh + 4u) : 0u;
        if (verts && (U[0] != 0x31504D4Cu || U[1] != car)) {
            for (uint32_t k = 1; k < 96u; k++) U[k] = 0;
            U[0] = 0x31504D4Cu; U[1] = car; U[2] = mesh; U[3] = verts;
            uint32_t nv = 0;                                 /* the mesh's vertex count: the baked one, else 2,048 */
            for (uint32_t i = 0; i < GCAR_NM; i++) if (GCMESH[i].verts == verts) nv = GCMESH[i].nv;
            if (!nv) nv = 2048u;
            U[4] = nv;
            uint32_t n = 0;
            for (uint32_t w = 0; w < 2u; w++) {
                const uint32_t base = w ? mesh : car, len = w ? 0x200u : 0x2000u;
                for (uint32_t o = 0; o + 4u <= len && n < 40u; o += 4u) {
                    const uint32_t v = GO32(base + o);
                    uint32_t what = 0;
                    if (v >= verts && v < verts + 40u * nv && (v - verts) % 40u == 0u) what = 1u << 28 | (v - verts) / 40u;
                    else if ((v >= 347u && v <= 351u) || ((v & 0xFFFFu) >= 347u && (v & 0xFFFFu) <= 351u && (v >> 16) >= 347u && (v >> 16) <= 351u))
                        what = 2u << 28 | (v & 0x0FFFFFFFu);
                    else if (o + 12u <= len) {
                        for (uint32_t li = 347u; li <= 351u && !what; li++)
                            if (li < nv && (int32_t)v == (int32_t)GO32(verts + 40u * li + 0x18u) && GO32(base + o + 4u) == GO32(verts + 40u * li + 0x1Cu)
                                && GO32(base + o + 8u) == GO32(verts + 40u * li + 0x20u)) what = 3u << 28 | li;
                    }
                    if (what) { U[8u + 2u * n] = w << 28 | o; U[9u + 2u * n] = what; n++; }
                }
            }
            U[5] = n;
            for (uint32_t k = 0; k < 8u; k++) U[100u + k] = GO32(car + 0x80u + 4u * k);        /* raw: car+80..9C */
            for (uint32_t k = 0; k < 24u; k++) U[108u + k] = GO32(car + 0x1B70u + 4u * k);     /* raw: car+1B70..1BCC */
            for (uint32_t k = 0; k < 16u; k++) U[132u + k] = GO32(mesh + 4u * k);              /* raw: the mesh's head */
        }
    }
#endif
#ifdef A4_SPINCEN
    {
#ifdef A4_WHEELDESC
        volatile uint32_t *C = (volatile uint32_t *)A4_GL_CUT + 60u - 40u;
#else
        volatile uint32_t *C = crk_get();
#endif
        if (GO32(car + 0x1A8u)) {
            const uint32_t fr = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
            if (C[45] != fr) { C[45] = fr; C[44] &= 0xFFFF0000u; }
            C[44]++;
            if ((C[44] & 0xFFFFu) > (C[44] >> 16)) C[44] = (C[44] & 0xFFFFu) | (C[44] & 0xFFFFu) << 16;
        }
    }
#endif
    A->car = car; A->frame = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
#ifdef A4_WHEELDESC
    {   /* bench (round 89, the owner: "Nissan 350Z, Ferrari 599 GTB - the wheels don't spin"): CUT1's place, 'WDS1' --
         * [1] calls with +1A8 set, [2] the car, [3] its frame word +66C, [4..7] the descriptors car+180[0..3]; for
         * frames 1 and 2 ([8..27], [28..47]): the descriptor's address, its first 16 words, a hash of all its texels,
         * the render it was read; [48] the first tyre face (car+26C), [49..57] its first nine words */
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
        if (U[0] != 0x31534457u) { for (uint32_t k = 1; k < 72u; k++) U[k] = 0; U[0] = 0x31534457u; }
        if (GO32(car + 0x1A8u)) {
            U[1]++; U[2] = car; U[3] = GO32(car + 0x66Cu);
            for (uint32_t k = 0; k < 4u; k++) U[4u + k] = GO32(car + 0x180u + 4u * k);
            for (uint32_t f = 1; f <= 2u; f++) {
                volatile uint32_t *w = U + 8u + 20u * (f - 1u);
                const uint32_t d = GO32(car + 0x180u + 4u * f);
                if (!d || w[0] == d) continue;     /* hashed once per descriptor */
                w[0] = d;
                for (uint32_t k = 0; k < 16u; k++) w[1u + k] = GO32(d + 4u * k);
                const uint32_t tw = GO32(d + 4u) + 1u, th = GO32(d + 8u) + 1u, px = GO32(d + 4u * TS_PIX);
                uint32_t h = 0x811C9DC5u;
                if (px && tw <= 1024u && th <= 1024u)
                    for (uint32_t t = 0; t < tw * th; t++) h = (h ^ ((const volatile uint16_t *)(uintptr_t)px)[t]) * 16777619u;
                w[17] = h; w[18] = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
            }
            const uint32_t f0 = GO32(car + 0x26Cu);
            U[48] = f0;
            if (f0) for (uint32_t k = 0; k < 9u; k++) U[49u + k] = GO32(f0 + 4u * k);
        }
    }
#endif
#ifdef A4_CARANIMCEN
    {   /* bench (the owner: "only for players car. What about racing cars?"): CRK1 [40] calls of +1B084, [41] of them
         * with the car's +1A8 set (animated), [42] renders with a call, [43] the most calls in a render, [44] the last
         * render's calls, [45] the last car without +1A8 */
        volatile uint32_t *C = crk_get();
        const uint32_t fr = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
        C[40]++; if (GO32(car + 0x1A8u)) C[41]++; else C[45] = car;
        if (C[46] != fr) { C[46] = fr; C[42]++; C[44] = 0; }
        if (++C[44] > C[43]) C[43] = C[44];
    }
#endif
}
static uint32_t gca_car(uint32_t verts)             /* the car +1B084 animated this render, if this is its mesh */
{
    volatile struct gcanim *A = GCANIM;
    if (A->magic != GCANIM_MAGIC || A->frame != ((volatile struct glr *)A4_GL_SCRATCH)->frames || !A->car) return 0;
    if (!GO32(A->car + 0x1A8u) || GO32(GO32(A->car + 0x108u) + 4u) != verts) return 0;
    return A->car;
}
static int gca_face(uint32_t car, uint32_t fp)      /* one of the 40 faces it gives the tyres' frame */
{
    for (uint32_t k = 0; k < 40u; k++) if (GO32(car + 0x26Cu + 4u * k) == fp) return 1;
    return 0;
}
static uint32_t gca_vert(uint32_t car, uint32_t verts, uint32_t vp)   /* 1 + the index of a vertex of its 24, or 0 */
{
    for (uint32_t k = 0; k < 24u; k++) {
        const int32_t i = GOS16(car + 0x1ACu + 2u * k);
        if (i >= 0 && verts + 40u * (uint32_t)i == vp) return 1u + (uint32_t)i;
    }
    return 0;
}
#ifdef A4_CARTWIN
/* Round 89 (the owner: "the front wheels are spinning. But the back wheels dont"): some car models carry faces twice --
 * the 350Z and the 599 GTB a second copy of ~800 faces later in the array (350Z faces 192-322 and 1520-1650 for the
 * tyres), the same three corners and winding: the 40 tyre faces +1B084 animates each with a still twin on the tyre's
 * frame-0 image, ~760 static faces with a twin on other u v, the steered front treads with still twins. Two faces with
 * the same corners have the same deepest ZW, so the same table bucket, and the table draws a bucket newest first: the
 * lower index is drawn last and is what the game shows. On the GPU the copies are coplanar and the later group, or the
 * later record of one group, wins (GEQUAL): the rear tyres showed frame 0 always, the second copy's texels showed. So
 * the bake leaves out every face lying on a face of lower index of the same mesh -- one the game never shows (it draws
 * over it exactly: the cars' textures are opaque, gca_texok). Corners are compared at rest: for one of +1B084's 24
 * vertices (the animated mesh's) its base, x car+20C[j], y car+23C[j] (z it never writes), so a steered or bouncing
 * wheel finds its twins too. A face with a corner among the 24 is left out only on a face of the same three vertices
 * (they move together). Found by a hash of the corners (rotation-free), checked exactly; the 12 KB table in the
 * objects' staging (GOBJ_STAGE), which only a flush fills and draws (the bake is never inside one). */
#ifndef A4_CARANIM
#error "A4_CARTWIN compares the animated mesh's faces at rest (A4_CARANIM's car)"
#endif
#define CTW_NB 1024u                    /* buckets */
#define CTW_NF 2048u                    /* a mesh's faces at most (more: nothing left out) */
#define CTW_NV 2048u                    /* and its vertices */
#define CTW_HID 0x8000u                 /* in nxt: the face is left out */
struct ctw { uint16_t head[CTW_NB]; uint16_t nxt[CTW_NF]; uint16_t chk[CTW_NF]; uint8_t slot[CTW_NV]; };
_Static_assert(sizeof(struct ctw) % 8u == 0, "the twin table");
_Static_assert(sizeof(struct ctw) <= GOBJ_SN * 12u, "the twin table in the staging");
static inline uint32_t ctw_h(const int32_t *c)
{
    uint32_t h = ((uint32_t)c[0] * 0x9E3779B1u) ^ ((uint32_t)c[1] * 0x85EBCA77u) ^ ((uint32_t)c[2] * 0xC2B2AE3Du);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; return h;
}
/* a face's corners at rest (q, 9 words) and its vertices' indices (vi); 0 with a corner off the vertex array; *mv set
 * with a corner among the 24 */
static int ctw_face(const volatile struct ctw *T, uint32_t car, uint32_t verts, uint32_t nv, uint32_t fp, int32_t *q,
                    uint32_t *vi, uint32_t *mv)
{
    *mv = 0;
    for (uint32_t cn = 0; cn < 3u; cn++) {
        const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
        if (vp < verts || vp >= verts + 40u * nv || (vp - verts) % 40u) return 0;
        const uint32_t i = (vp - verts) / 40u, j = T->slot[i];
        vi[cn] = i;
        q[3u * cn + 2u] = (int32_t)GO32(vp + 0x20u);
        if (j) { q[3u * cn] = GOS16(car + 0x20Cu + 2u * (j - 1u)); q[3u * cn + 1u] = GOS16(car + 0x23Cu + 2u * (j - 1u)); *mv = 1; }
        else { q[3u * cn] = (int32_t)GO32(vp + 0x18u); q[3u * cn + 1u] = (int32_t)GO32(vp + 0x1Cu); }
    }
    return 1;
}
/* the rotation r that puts P's corners on q's (the same winding), or -1 */
static int ctw_rot(const int32_t *P, const int32_t *q)
{
    for (uint32_t r = 0; r < 3u; r++) {
        const uint32_t r1 = r == 2u ? 0u : r + 1u, r2 = r == 0u ? 2u : r - 1u;
        if (P[3u * r] == q[0] && P[3u * r + 1u] == q[1] && P[3u * r + 2u] == q[2] && P[3u * r1] == q[3] && P[3u * r1 + 1u] == q[4]
            && P[3u * r1 + 2u] == q[5] && P[3u * r2] == q[6] && P[3u * r2 + 1u] == q[7] && P[3u * r2 + 2u] == q[8]) return (int)r;
    }
    return -1;
}
#ifdef A4_TWINCEN
#if defined(A4_TYREMAP)
#error "A4_TWINCEN and A4_TYREMAP both write CUT1's place"
#endif
/* bench: 'TWN2' in CUT1's place -- [1] car meshes baked, [2] of them with a face left out, [3] faces left out (all
 * bakes); the last bake of the animated mesh: [4] its faces, [5] left out, of them [6] on an animated face, [7] on a
 * steered face (a corner among the 24, not animated), [8] on a still face with the same descriptor, flags and u v
 * (the same texels), [9] on a still face otherwise (other texels: the GPU showed the wrong copy), [10] animated faces
 * left out (a still twin at a lower index: the game shows the still one), [11] steered faces kept on a twin (other
 * vertices: they move apart), [12] the mesh's slot */
static void ctw_cen(const volatile struct ctw *T, uint32_t car, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf,
                    uint32_t slot, uint32_t nh, uint32_t kept)
{
    volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
    if (U[0] != 0x324E5754u) { for (uint32_t k = 1; k < 16u; k++) U[k] = 0; U[0] = 0x324E5754u; }
    U[1]++; if (nh) U[2]++; U[3] += nh;
    if (!car) return;
    uint32_t n6 = 0, n7 = 0, n8 = 0, n9 = 0, n10 = 0;
    for (uint32_t f = 0; f < nf; f++) {
        if (!(T->nxt[f] & CTW_HID)) continue;
        const uint32_t fp = faces + 52u * f;
        int32_t q[9]; uint32_t vi[3], mv;
        ctw_face(T, car, verts, nv, fp, q, vi, &mv);
        if (gca_face(car, fp)) n10++;
        for (uint32_t g = 0; g < f; g++) {              /* its partner: the lowest face with its corners */
            const uint32_t gp = faces + 52u * g;
            int32_t P[9]; uint32_t vg[3], mg;
            if (!ctw_face(T, car, verts, nv, gp, P, vg, &mg)) continue;
            const int r = ctw_rot(P, q);
            if (r < 0) continue;
            if (gca_face(car, gp)) n6++;
            else if (mg) n7++;
            else {
                uint32_t same = GO32(fp + 0x30u) == GO32(gp + 0x30u) && GO32(fp + 4u) == GO32(gp + 4u);
                for (uint32_t cn = 0; cn < 3u && same; cn++) {
                    const uint32_t cm = (uint32_t)r + cn - ((uint32_t)r + cn >= 3u ? 3u : 0u);
                    same = GO32(fp + 0x10u + 12u * cn) == GO32(gp + 0x10u + 12u * cm) && GO32(fp + 0x14u + 12u * cn) == GO32(gp + 0x14u + 12u * cm);
                }
                if (same) n8++; else n9++;
            }
            break;
        }
    }
    U[4] = nf; U[5] = nh; U[6] = n6; U[7] = n7; U[8] = n8; U[9] = n9; U[10] = n10; U[11] = kept; U[12] = slot;
}
#endif
/* the table for a mesh (car: the animated mesh's car, else 0): each face left out marked in nxt; the count */
static uint32_t ctw_build(volatile struct ctw *T, uint32_t car, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf,
                          uint32_t *kept)
{
    *kept = 0;
    for (uint32_t b = 0; b < CTW_NB; b++) T->head[b] = 0;
    for (uint32_t i = 0; i < nv; i++) T->slot[i] = 0;
    if (car) for (uint32_t j = 0; j < 24u; j++) {
        const int32_t i = GOS16(car + 0x1ACu + 2u * j);
        if (i >= 0 && (uint32_t)i < nv) T->slot[i] = (uint8_t)(j + 1u);
    }
    uint32_t nh = 0;
    for (uint32_t f = 0; f < nf; f++) {
        const uint32_t fp = faces + 52u * f;
        int32_t q[9]; uint32_t vi[3], mv;
        T->nxt[f] = 0;
        if (!ctw_face(T, car, verts, nv, fp, q, vi, &mv)) continue;   /* the bake refuses it */
        const uint32_t key = ctw_h(q) + ctw_h(q + 3) + ctw_h(q + 6);
        const uint32_t b = (key ^ (key >> 16)) & (CTW_NB - 1u);
        const uint16_t ck = (uint16_t)(key >> 16);
        uint32_t hit = 0;
        for (uint32_t g = T->head[b]; g && !hit; g = T->nxt[g - 1u] & ~CTW_HID) {
            if (T->chk[g - 1u] != ck) continue;
            int32_t P[9]; uint32_t vg[3], mg;
            if (!ctw_face(T, car, verts, nv, faces + 52u * (g - 1u), P, vg, &mg)) continue;
            const int r = ctw_rot(P, q);
            if (r < 0) continue;
            if (!mv) { hit = 1; break; }
            /* steered: only on the same three vertices */
            const uint32_t r1 = r == 2 ? 0u : (uint32_t)r + 1u, r2 = r == 0 ? 2u : (uint32_t)r - 1u;
            if (vg[r] == vi[0] && vg[r1] == vi[1] && vg[r2] == vi[2]) hit = 1;
            else (*kept)++;
        }
        if (hit) { T->nxt[f] = CTW_HID; nh++; continue; }
        T->chk[f] = ck; T->nxt[f] = T->head[b]; T->head[b] = (uint16_t)(f + 1u);
    }
    return nh;
}
#define CTW_HIDDEN(T, f) ((T) && ((T)->nxt[f] & CTW_HID))
#endif
static int gca_texok(uint32_t d)                    /* the bake's own test of a face's texture */
{
    return d && GO32(d + 4u * TS_PIX) && GO8(d + 0x28u) == 0xFFu && GO32(d + 0x2Cu) == 0u
        && GO32(d + 4u) + 1u <= 1024u && GO32(d + 8u) + 1u <= 1024u;
}
/* at each take of the animated mesh: the live groups' textures valid, every animated face of a class on its group's
 * texture, and the corners on the moved vertices copied again (the bounds widened to hold them); 0: the game's car */
static int gca_refresh(struct gcmesh *me, uint32_t mi, uint32_t info)
{
    const uint32_t *w = (const uint32_t *)(uintptr_t)info;
    const uint32_t na = w[0] & 0xFFFFu, np = w[0] >> 16;
    uint32_t rd[2] = { 0u, 0u };
    for (uint32_t k = 0; k < me->ng; k++)
        if (me->gm1[k] & 2u) {
            const uint32_t d = GO32(me->gd[k] + 0x30u);
            if (!gca_texok(d)) return 0;
            rd[me->gm1[k] & 1u] = d;
        }
    for (uint32_t j = 0; j < na; j++) { const uint32_t f = w[1u + j]; if (GO32((f & ~3u) + 0x30u) != rd[f & 1u]) return 0; }
    int16_t *const rec = (int16_t *)(GOBJ_ARENA + 12u * me->ofs);
    int16_t *const bnd = GCBND[mi];
    uint32_t ext = me->ext, rad = me->rad;
    for (uint32_t j = 0; j < np; j++) {
        const uint32_t p = w[1u + na + j], vp = me->verts + 40u * (p >> 16);
        const int32_t x = (int32_t)GO32(vp + 0x18u), y = (int32_t)GO32(vp + 0x1Cu), z = (int32_t)GO32(vp + 0x20u);
        if (go_iabs(x) > 32767 || go_iabs(y) > 32767 || go_iabs(z) > 32767) return 0;
        int16_t *const r = rec + 6u * (p & 0xFFFFu);
        r[0] = (int16_t)x; r[1] = (int16_t)y; r[2] = (int16_t)z;
        for (uint32_t a = 0; a < 3u; a++) { const uint32_t e = (uint32_t)go_iabs(r[a]); if (e > ext) ext = e;
                                            if (r[a] < bnd[a]) bnd[a] = r[a];
                                            if (r[a] > bnd[3u + a]) bnd[3u + a] = r[a]; }
        const uint32_t q2 = (uint32_t)(x * x) + (uint32_t)(y * y) + (uint32_t)(z * z);
        if (q2 >= rad * rad) { const uint32_t r1 = gc_isqrt(q2) + 1u; rad = r1 > 0xFFFFu ? 0xFFFFu : r1; }
    }
    me->ext = (uint16_t)ext; me->rad = (uint16_t)rad;
    return 1;
}
#endif
#ifdef A4_M1SKY
/* the paint's map at texture point (u, v) (1/16 texels, wrapped): the screen point it reflects (x | y << 16), or ~0 */
static uint32_t m1s_at(const uint16_t *px16, const uint16_t *map2, uint32_t w, uint32_t h, int32_t u, int32_t v)
{
    const uint32_t tx = ((uint32_t)u >> 4) & (w - 1u), ty = ((uint32_t)v >> 4) & (h - 1u), i = ty * w + tx;
    const uint32_t M = px16[i] ? map2[i] : 0u;
    if (!M) return 0xFFFFFFFFu;
    const uint32_t y = (uint32_t)(((uint64_t)M * 13421773u) >> 32);   /* M / 320 (M < 0x5400) */
    return (M - 320u * y) | y << 16;
}
/* a face's texels with a point on the map -- inside it (in), else anywhere in its box: stage 0 stops at the first
 * (is there one), 1 counts and sums them, 2 takes their moments about the means (1/16 texel, 1/16 px) */
struct m1fit { uint32_t n; int32_t sa, sb, sx, sy, ma, mb, mx, my; int64_t aa, ab, bb, ax, bx, ay, by; };
static uint32_t m1s_scan(const uint16_t *px16, const uint16_t *map2, uint32_t w, uint32_t h, const int16_t *r, int in,
                         int stage, struct m1fit *F)
{
    const int32_t u0 = r[3], v0 = r[4], u1 = r[9], v1 = r[10], u2 = r[15], v2 = r[16];
    const int64_t A = (int64_t)(u1 - u0) * (v2 - v0) - (int64_t)(u2 - u0) * (v1 - v0);
    int32_t lo_u = u0 < u1 ? u0 : u1, hi_u = u0 > u1 ? u0 : u1, lo_v = v0 < v1 ? v0 : v1, hi_v = v0 > v1 ? v0 : v1;
    if (u2 < lo_u) lo_u = u2;
    if (u2 > hi_u) hi_u = u2;
    if (v2 < lo_v) lo_v = v2;
    if (v2 > hi_v) hi_v = v2;
    const int32_t tx0 = lo_u >> 4, tx1 = hi_u >> 4, ty0 = lo_v >> 4, ty1 = hi_v >> 4;
    if ((uint32_t)(tx1 - tx0 + 1) * (uint32_t)(ty1 - ty0 + 1) > 65536u || (in && !A)) return 0;
    uint32_t n = 0;
    for (int32_t ty = ty0; ty <= ty1; ty++)
        for (int32_t tx = tx0; tx <= tx1; tx++) {
            const int32_t cx = tx * 16 + 8, cy = ty * 16 + 8;
            if (in) {
                int64_t e0 = (int64_t)(u2 - u1) * (cy - v1) - (int64_t)(v2 - v1) * (cx - u1);
                int64_t e1 = (int64_t)(u0 - u2) * (cy - v2) - (int64_t)(v0 - v2) * (cx - u2);
                int64_t e2 = (int64_t)(u1 - u0) * (cy - v0) - (int64_t)(v1 - v0) * (cx - u0);
                if (A < 0) { e0 = -e0; e1 = -e1; e2 = -e2; }
                if (e0 < 0 || e1 < 0 || e2 < 0) continue;
            }
            const uint32_t p = m1s_at(px16, map2, w, h, cx, cy);
            if (p == 0xFFFFFFFFu) continue;
            n++;
            if (stage == 0) return n;
            const int32_t sx = (int32_t)(p & 0xFFFFu), sy = (int32_t)(p >> 16);
            if (stage == 1) { F->sa += tx; F->sb += ty; F->sx += sx; F->sy += sy; }
            else if (stage == 2) {
                const int64_t da = cx - F->ma, db = cy - F->mb, dx = sx * 16 + 8 - F->mx, dy = sy * 16 + 8 - F->my;
                F->aa += da * da; F->ab += da * db; F->bb += db * db;
                F->ax += da * dx; F->bx += db * dx; F->ay += da * dy; F->by += db * dy;
            }
        }
    return n;
}
static inline int64_t m1s_abs64(int64_t v) { return v < 0 ? -v : v; }
/* n / d for d > 0 (to 2^62), rounded to nearest: shift and subtract in 64 bits (the blob has no divide) */
static int64_t m1s_sdivr(int64_t n, int64_t d)
{
    const uint64_t a = (uint64_t)m1s_abs64(n) + ((uint64_t)d >> 1), ud = (uint64_t)d;
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1u);
        if (r >= ud) { r -= ud; q |= (uint64_t)1 << i; }
    }
    return n < 0 ? -(int64_t)q : (int64_t)q;
}
#ifdef A4_M1HOOK
/* round 89: the faces' hash key -- the paint and the three texture points, in any order */
static inline uint32_t m1h_key(uint32_t d, int32_t u0, int32_t v0, int32_t u1, int32_t v1, int32_t u2, int32_t v2)
{
    const uint32_t p0 = ((uint32_t)u0 & 0xFFFFu) | (uint32_t)v0 << 16, p1 = ((uint32_t)u1 & 0xFFFFu) | (uint32_t)v1 << 16;
    const uint32_t p2 = ((uint32_t)u2 & 0xFFFFu) | (uint32_t)v2 << 16;
    return (((p0 + p1 + p2) * 0x9E3779B1u) ^ ((p0 ^ p1 ^ p2) * 0x85EBCA77u) ^ (d * 0xC2B2AE3Du)) >> (32u - M1H_BITS);
}
/* the triangle's texture points (u, v) against face record r's: each corner's for each point (2 bits a point) | 1 << 6,
 * or 0 when they differ */
static inline uint32_t m1h_match(const int16_t *r, const int32_t *u, const int32_t *v)
{
    uint32_t used = 0, perm = 0;
    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t cn = 0;
        while (cn < 3u && ((used >> cn) & 1u || r[6u * cn + 3u] != u[i] || r[6u * cn + 4u] != v[i])) cn++;
        if (cn == 3u) return 0;
        used |= 1u << cn; perm |= cn << (2u * i);
    }
    return perm | 1u << 6;
}
/* face o (record r, the mesh's paint pi) into the hash: its slot, or M1H_NH when the hash is full or an identical face
 * (the same paint and points: the same texels, so the same corners) is in it */
static uint32_t m1h_put(volatile struct m1sky *S, uint32_t *hs, uint32_t pi, const int16_t *r, uint32_t o)
{
    const int32_t u[3] = { r[3], r[9], r[15] }, v[3] = { r[4], r[10], r[16] };
    const int16_t *rec = (const int16_t *)(GOBJ_ARENA + 12u * S->ofs);
    uint32_t q = m1h_key(S->pd[pi], u[0], v[0], u[1], v[1], u[2], v[2]);
    for (uint32_t n = 0; n < M1H_NH; n++, q = (q + 1u) & (M1H_NH - 1u)) {
        const uint32_t e = hs[q];
        if (!e) { hs[q] = (o + 1u) | pi << 16; return q; }
        if (((e >> 16) & 3u) == pi && m1h_match(rec + 18u * ((e & 0xFFFFu) - 1u), u, v)) return M1H_NH;
    }
    return M1H_NH;
}
#endif
/* the mesh's faces on paint d with a reflecting texel in their box: each corner's screen point (x16, y16) from the
 * least-squares plane of the map's points over the face's texels (those inside it, else those in its box; the
 * points' mean where the texels are on one line), and the faces' corners listed for the second pass */
static void m1s_corners(volatile struct m1sky *S, const struct gcmesh *me, uint32_t d, const uint16_t *map2)
{
#ifdef A4_M1HOOK
    /* round 89: every paint of the mesh (m1s_pd), each face of them in the hash for the game's own draw of the car */
    uint32_t *hs = (uint32_t *)(uintptr_t)S->hash;
    for (uint32_t q = 0; q < M1H_NH; q++) hs[q] = 0;
#else
    const uint32_t w = GO32(d + 4u) + 1u, h = GO32(d + 8u) + 1u;
    const uint16_t *px16 = (const uint16_t *)GO32(d + 4u * TS_PIX);
#endif
    const int16_t *rec = (const int16_t *)(GOBJ_ARENA + 12u * me->ofs);
    int16_t *scr = (int16_t *)(uintptr_t)S->scr;
    uint16_t *ix = (uint16_t *)(uintptr_t)(S->scr + 12u * me->nf);
    uint32_t ni = 0;
    volatile uint32_t *T = tim2();
    const uint32_t t0 = a4_ntick();
    for (uint32_t k = 0; k < me->ng; k++) {
#ifdef A4_M1HOOK
        if (!(me->gm1[k] & 1u) || (me->gm1[k] & 2u) || !m1s_inpd(S, me->gd[k])) continue;
        const uint32_t dk = me->gd[k], w = GO32(dk + 4u) + 1u, h = GO32(dk + 8u) + 1u;
        const uint16_t *px16 = (const uint16_t *)GO32(dk + 4u * TS_PIX);
        const uint32_t pi = dk == S->pd[0] ? 0u : dk == S->pd[1] ? 1u : 2u;
#else
        if (!(me->gm1[k] & 1u) || (me->gm1[k] & 2u) || me->gd[k] != d) continue;
#endif
        for (uint32_t o = me->gs[k]; o < (uint32_t)me->gs[k] + me->gc[k]; o++) {
            const int16_t *r = rec + 18u * o;
            struct m1fit F;
#ifdef A4_M1HOOK
            const uint32_t hq = m1h_put(S, hs, pi, r, o);
#endif
#ifdef A4_M1SKYFACE
            {   /* bench: every face on the paint -- TIM2 [50] its centre at z > 0, [51] z < 0, [52] x > 0, [53] x < 0, [54]
                 * its normal's z > 0, [55] < 0; CRK1 [46] the paint's faces' z extent (min | max << 16, biased 32768),
                 * [47] x's (with CRK1 [40..45] below: the same for those that reflect) */
                const int64_t ax = r[6] - r[0], ay = r[7] - r[1], az = r[8] - r[2];
                const int64_t bx = r[12] - r[0], by = r[13] - r[1];
                const int64_t nz = ax * by - ay * bx;
                const int32_t cz = r[2] + r[8] + r[14], cx = r[0] + r[6] + r[12];
                if (cz > 0) T[50]++; else if (cz < 0) T[51]++;
                if (cx > 0) T[52]++; else if (cx < 0) T[53]++;
                if (nz > 0) T[54]++; else if (nz < 0) T[55]++;
                volatile uint32_t *Cr = crk_get();
                for (uint32_t cn = 0; cn < 3u; cn++)
                    for (uint32_t a = 0; a < 2u; a++) {
                        const uint32_t vv = (uint32_t)(r[6u * cn + (a ? 0u : 2u)] + 32768);
                        uint32_t lo = Cr[46u + a] & 0xFFFFu, hi = Cr[46u + a] >> 16;
                        if (!Cr[46u + a]) { lo = 0xFFFFu; hi = 0; }
                        if (vv < lo) lo = vv;
                        if (vv > hi) hi = vv;
                        Cr[46u + a] = lo | hi << 16;
                    }
                (void)az;
            }
#endif
            /* the box first (most of a paint's faces reflect nowhere: 508 of the Veyron's 564), then inside the face */
            if (!m1s_scan(px16, map2, w, h, r, 0, 0, &F)) continue;   /* not in the second pass */
            const int in = m1s_scan(px16, map2, w, h, r, 1, 0, &F) != 0;
            F.sa = F.sb = F.sx = F.sy = 0;
            const uint32_t n = m1s_scan(px16, map2, w, h, r, in, 1, &F);
            F.n = n;
            F.ma = (int32_t)clip_sdivr((int64_t)F.sa * 16 + 8 * (int64_t)n, n);
            F.mb = (int32_t)clip_sdivr((int64_t)F.sb * 16 + 8 * (int64_t)n, n);
            F.mx = (int32_t)clip_sdivr((int64_t)F.sx * 16 + 8 * (int64_t)n, n);
            F.my = (int32_t)clip_sdivr((int64_t)F.sy * 16 + 8 * (int64_t)n, n);
            F.aa = F.ab = F.bb = F.ax = F.bx = F.ay = F.by = 0;
            m1s_scan(px16, map2, w, h, r, in, 2, &F);
            /* the normal equations scaled alike to 2^23 or less: det <= 2^46, numerators <= 2^47, times an offset <= 2^13 */
            for (;;) {
                int64_t mx = m1s_abs64(F.aa);
                const int64_t v[6] = { F.ab, F.bb, F.ax, F.bx, F.ay, F.by };
                for (int i = 0; i < 6; i++) if (m1s_abs64(v[i]) > mx) mx = m1s_abs64(v[i]);
                if (mx <= (1 << 23)) break;
                F.aa >>= 1; F.ab >>= 1; F.bb >>= 1; F.ax >>= 1; F.bx >>= 1; F.ay >>= 1; F.by >>= 1;
            }
            const int64_t det = F.aa * F.bb - F.ab * F.ab;
            const int flat = det <= 0 || det * 1024 < F.aa * F.bb;   /* the texels near one line: the mean */
            if (flat) T[43] += 1u << 16;
            T[43]++;
            for (uint32_t cn = 0; cn < 3u; cn++) {
                const int64_t oa = r[6u * cn + 3u] - F.ma, ob = r[6u * cn + 4u] - F.mb;
                int64_t x = F.mx, y = F.my;
                if (!flat && m1s_abs64(oa) <= 8192 && m1s_abs64(ob) <= 8192) {
                    x += m1s_sdivr((F.ax * F.bb - F.bx * F.ab) * oa + (F.bx * F.aa - F.ax * F.ab) * ob, det);
                    y += m1s_sdivr((F.ay * F.bb - F.by * F.ab) * oa + (F.by * F.aa - F.ay * F.ab) * ob, det);
                }
                if (x < -32768) x = -32768;
                if (x > 32767) x = 32767;
                if (y < -32768) y = -32768;
                if (y > 32767) y = 32767;
                scr[2u * (3u * o + cn)] = (int16_t)x; scr[2u * (3u * o + cn) + 1u] = (int16_t)y;
                ix[ni++] = (uint16_t)(3u * o + cn);
            }
#ifdef A4_M1HOOK
            if (hq < M1H_NH) hs[hq] |= 1u << 24;    /* it reflects */
#endif
#ifdef A4_M1SKYFACE
            {   /* bench (round 88, after r91c: no reflection on the front windshield in reverse): the listed faces --
                 * CRK1 [40] centre z > 0, [41] z < 0, [42] x > 0, [43] x < 0, [44] normal z > 0, [45] < 0 */
                const int64_t ax = r[6] - r[0], ay = r[7] - r[1];
                const int64_t bx = r[12] - r[0], by = r[13] - r[1];
                const int64_t nz = ax * by - ay * bx;
                const int32_t cz = r[2] + r[8] + r[14], cx = r[0] + r[6] + r[12];
                volatile uint32_t *Cr = crk_get();
                if (cz > 0) Cr[40]++; else if (cz < 0) Cr[41]++;
                if (cx > 0) Cr[42]++; else if (cx < 0) Cr[43]++;
                if (nz > 0) Cr[44]++; else if (nz < 0) Cr[45]++;
            }
#endif
#ifdef A4_M1SKYCEN
            /* bench: [48] reflecting faces | fitted from their box's texels << 16, [50] the corners' interpolation off
             * the map (px, |dx| + |dy|) summed over [51] the texels inside the faces, [52] the most texels in a box */
            {   const int32_t u0 = r[3], v0 = r[4], u1 = r[9], v1 = r[10], u2 = r[15], v2 = r[16];
                const int64_t A = (int64_t)(u1 - u0) * (v2 - v0) - (int64_t)(u2 - u0) * (v1 - v0);
                int32_t lo_u = u0 < u1 ? u0 : u1, hi_u = u0 > u1 ? u0 : u1, lo_v = v0 < v1 ? v0 : v1, hi_v = v0 > v1 ? v0 : v1;
                if (u2 < lo_u) lo_u = u2;
                if (u2 > hi_u) hi_u = u2;
                if (v2 < lo_v) lo_v = v2;
                if (v2 > hi_v) hi_v = v2;
                const int32_t tx0 = lo_u >> 4, tx1 = hi_u >> 4, ty0 = lo_v >> 4, ty1 = hi_v >> 4;
                const uint32_t box = (uint32_t)(tx1 - tx0 + 1) * (uint32_t)(ty1 - ty0 + 1);
                if (box > T[52]) T[52] = box;
                T[48] += 1u + (in ? 0u : 1u << 16);
                const int16_t *q = scr + 2u * 3u * o;
                if (A && box <= 65536u) {
                    const uint32_t aA = (uint32_t)(A < 0 ? -A : A);
                    for (int32_t ty = ty0; ty <= ty1; ty++)
                        for (int32_t tx = tx0; tx <= tx1; tx++) {
                            const int32_t cx = tx * 16 + 8, cy = ty * 16 + 8;
                            int64_t w0 = (int64_t)(u2 - u1) * (cy - v1) - (int64_t)(v2 - v1) * (cx - u1);
                            int64_t w1 = (int64_t)(u0 - u2) * (cy - v2) - (int64_t)(v0 - v2) * (cx - u2);
                            int64_t w2 = (int64_t)(u1 - u0) * (cy - v0) - (int64_t)(v1 - v0) * (cx - u0);
                            if (A < 0) { w0 = -w0; w1 = -w1; w2 = -w2; }
                            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                            const uint32_t p = m1s_at(px16, map2, w, h, cx, cy);
                            if (p == 0xFFFFFFFFu) continue;
                            const int64_t ex = clip_sdivr(w0 * q[0] + w1 * q[2] + w2 * q[4], aA);
                            const int64_t ey = clip_sdivr(w0 * q[1] + w1 * q[3] + w2 * q[5], aA);
                            const int64_t dx = ex - ((int32_t)(p & 0xFFFFu) * 16 + 8), dy = ey - ((int32_t)(p >> 16) * 16 + 8);
                            T[50] += (uint32_t)(((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy)) >> 4);
                            T[51]++;
                        }
                }
            }
#endif
        }
    }
    S->nidx = ni; S->desc = d; S->ready = 1; T[42]++;
    T[49] += ((a4_ntick() - t0) & 0xFFFFu) << 16;   /* the point tables' making, ticks (high half) */
}
#ifdef A4_M1HOOK
/* round 89 (the owner, r91d: "It needs to work on all player's vehicles"): the registered mesh's paints -- each big
 * mode-1 group's texture (a second one too), at most three, in group order -- that have a texel to reflect (T != 0, M
 * != 0). A paint with none (the Ducati's: duc, 0 faces in the pass) is left to var 1, which is then T itself
 * (m1_texel), as stock's: no capture, no pass and no point table for it (duc: 9 tables in a race, 16 ms each on the
 * bench). np | 0x100: made, none an answer too. */
static void m1s_pd(volatile struct m1sky *S, const struct gcmesh *me, const uint16_t *map)
{
    uint32_t n = 0;
    S->pd[0] = S->pd[1] = S->pd[2] = 0;
    for (uint32_t k = 0; k < me->ng && n < 3u; k++) {
        const uint32_t d = me->gd[k];
        if (!(me->gm1[k] & 1u) || (me->gm1[k] & 2u) || !m1s_big(d) || m1s_inpd(S, d)) continue;
        const uint32_t t = (GO32(d + 4u) + 1u) * (GO32(d + 8u) + 1u);
        const uint16_t *px16 = (const uint16_t *)GO32(d + 4u * TS_PIX);
        uint32_t i = 0;
        while (i < t && !(px16[i] && map[i])) i++;
        if (i < t) S->pd[n++] = d;
    }
    S->np = n | 0x100u;
#ifdef A4_M1PDCEN
    {   /* bench (round 89, the owner: "Are you sure the effect will apply to all vehicles ... player's cars"): the player's
         * mesh's mode-1 groups with a texel to reflect, each made registration -- CRK1 [42] tables of paints made, [43]
         * such groups, [44] of them in the pass (pd), [45] left out for their size, [46] left out as animated, [47] left
         * out past three (low byte) | the last left out's w << 8 | h << 20 */
        volatile uint32_t *C = crk_get();
        C[42]++;
        for (uint32_t k = 0; k < me->ng; k++) {
            if (!(me->gm1[k] & 1u)) continue;
            const uint32_t d = GC_GD(me, k), w = GO32(d + 4u) + 1u, h = GO32(d + 8u) + 1u, t = w * h;
            const uint16_t *px16 = (const uint16_t *)GO32(d + 4u * TS_PIX);
            uint32_t i = 0;
            if (px16) while (i < t && !(px16[i] && map[i])) i++;
            if (!px16 || i == t) continue;
            C[43]++;
            if (!(me->gm1[k] & 2u) && m1s_inpd(S, d)) { C[44]++; continue; }
            if (me->gm1[k] & 2u) C[46]++;
            else if (!m1s_big(d)) C[45]++;
            else C[47] = ((C[47] & 0xFFu) + 1u) & 0xFFu;
            C[47] = (C[47] & 0xFFu) | (w & 0xFFFu) << 8 | (h & 0xFFFu) << 20;
        }
    }
#endif
}
#endif
/* the paint this car's second pass reflects on (its mode-1 groups drawn from it as var 3), or 0: none this frame */
static uint32_t m1s_will(const struct gcmesh *me, const uint16_t *m1map, const uint16_t *m1tab)
{
    volatile struct m1sky *S = m1s_get();
    if (S->mi != (uint32_t)(me - GCMESH) + 1u || S->verts != me->verts || S->ofs != me->ofs || S->errs) return 0;
#ifdef A4_M1HOOK
    if (!S->np) { if (!m1map) return 0; m1s_pd(S, me, m1map); }
    const uint32_t d = S->pd[0] && m1s_paint(S->pd[0], m1tab) ? S->pd[0] : 0u;   /* the first paint that reflects */
#else
    uint32_t d = 0;
    for (uint32_t k = 0; k < me->ng && !d; k++)
        if ((me->gm1[k] & 1u) && !(me->gm1[k] & 2u) && m1s_paint(me->gd[k], m1tab)) d = me->gd[k];
#endif
    if (!d || ((!S->ready || S->desc != d) && !m1map)) return 0;
#ifdef A4_M1MAPCHG
    if (m1map) {   /* bench (round 88, after r91c: no reflection on the front windshield in reverse): is the paint's map
                    * the same every frame? CRK1 [40] the map pointer, [41] its changes, [42] a sample hash (every 61st
                    * texel's M), [43] its changes, [44] the frame of the last change, [45] texels with M != 0 sampled */
        volatile uint32_t *Cr = crk_get();
        const uint32_t n = (GO32(d + 4u) + 1u) * (GO32(d + 8u) + 1u);
        uint32_t hsh = 2166136261u, nz = 0;
        for (uint32_t i = 0; i < n; i += 61u) { hsh = (hsh ^ m1map[i]) * 16777619u; nz += m1map[i] != 0; }
        if (Cr[40] != (uint32_t)(uintptr_t)m1map) { if (Cr[40]) Cr[41]++; Cr[40] = (uint32_t)(uintptr_t)m1map; Cr[44] = S->ncomp; }
        if (Cr[42] != hsh) { if (Cr[42]) Cr[43]++; Cr[42] = hsh; Cr[44] = S->ncomp; }
        Cr[45] = nz;
    }
#endif
    S->want = ((volatile struct glr *)A4_GL_SCRATCH)->frames;   /* this frame's composite captured for the next */
    return d;
}
#ifdef A4_M1HOOK
#define M1S_VAR(me, k, d) (((d) && m1s_inpd(M1S, (me)->gd[k]) && ((me)->gm1[k] & 1u) && !((me)->gm1[k] & 2u)) ? 3 : GC_M1(me, k))
#else
#define M1S_VAR(me, k, d) (((d) && (me)->gd[k] == (d) && ((me)->gm1[k] & 1u) && !((me)->gm1[k] & 2u)) ? 3 : GC_M1(me, k))
#endif
/* after a car's groups: its reflecting faces on paint d again, over the last frame's capture at their screen points
 * (1 - dst alpha, 1) */
static void m1s_pass(volatile struct glr *s, const struct gcmesh *me, uint32_t d, uint32_t base, const uint16_t *m1map)
{
    volatile struct m1sky *S = m1s_get();
    if (!S->ready || S->desc != d) m1s_corners(S, me, d, m1map);
    volatile uint32_t *T = tim2();
    /* no capture yet, or one older than the last composite's but one (a cut, the first render of a race): no
     * reflection this render -- the paint stays var 3 (falling back to var 1 would re-bake it, r90b's hitch) */
#ifdef A4_M1SKYCEN
    T[53] = S->ncomp; T[54] = S->cfr; T[55] = S->cur | S->want << 16;   /* bench: the last pass's composites, capture's, name */
#endif
    if (!S->cur || S->ncomp - S->cfr > M1S_OLD) { T[41]++; return; }
    int TM[16];
    for (int i = 0; i < 16; i++) TM[i] = 0;
    /* x16 screen points to the capture: s = 3 x16 / 16384 (texel i at px 4i/3), t = x16 / 1024 (texel j at row j) */
    TM[0] = 12; TM[5] = 64; TM[10] = FX; TM[15] = FX;
    gl_bindtex(GL_TEXTURE_2D, S->cur);
    gl_loadmatrixx(TM);                             /* (the texture matrix is current) */
    gl_texcoordptr(2, GL_SHORT, 4, (const void *)(uintptr_t)S->scr);
    gl_enable(GL_BLEND); gl_blendfunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE);
    gl_depthfunc(GL_EQUAL); gl_depthmask(0);
    if (S->nidx)                                    /* the faces that reflect (m1s_corners' list) */
        gl_drawelements(GL_TRIANGLES, (int)S->nidx, GL_UNSIGNED_SHORT, (const void *)(uintptr_t)(S->scr + 12u * me->nf));
    gl_disable(GL_BLEND); gl_depthfunc(GL_GEQUAL); gl_depthmask(1);
    gl_texcoordptr(2, GL_SHORT, 12, (const void *)(base + 6u));
    T[40]++;
}
#ifdef A4_M1HOOK
/* Round 89 (the owner's r91d videos, the Mini Cooper in reverse: its windshield flat light blue where stock's moves
 * with the scenery). With the camera nearer the car than the GPU's near plane (ZW 126) the car is the game's (r91d's
 * box test refuses it), its faces through the hook, the paint baked as var 1 from a table that holds no picture. So a
 * paint triangle there -- its texture one of the registered mesh's paints (m1s_pd), on the screen's table, its texture
 * points a face of the paint (m1s_corners' hash, in any order) -- is drawn as var 3 too, and where that face reflects it
 * goes into the batch's second pass (m1h_pass) at its corners' points, the GPU car's own (m1s_pass); a piece of a cut
 * triangle (A4_CLIPG) at each piece corner's point inside the face (barycentric in texture space, where the points are
 * a plane). A triangle matching no face (the game's near cut, an animated face) stays var 1. TIM2 [37] paint
 * triangles matched, [38] of them reflecting, [39] second passes drawn, [59] paint triangles matching no face. */
static uint32_t m1h_face(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t d)
{
    volatile struct m1sky *S = M1S;
    if (S->magic != M1S_MAGIC || !S->mi || S->errs || (S->np && !m1s_inpd(S, d))) return 0;
    const struct gcmesh *me = &GCMESH[S->mi - 1u];
    if (me->verts != S->verts || me->ofs != S->ofs) return 0;
    const uint16_t *map = (const uint16_t *)gctx[0x5c / 4];
    if (!map || (uint32_t)(uintptr_t)m1_table(gctx) != *(volatile uint32_t *)A4_GL_BB) return 0;
    if (!S->np) { m1s_pd(S, me, map); if (!m1s_inpd(S, d)) return 0; }
    if (!S->ready || S->desc != S->pd[0]) m1s_corners(S, me, S->pd[0], map);
    const uint32_t *hs = (const uint32_t *)(uintptr_t)S->hash;
    const int16_t *rec = (const int16_t *)(GOBJ_ARENA + 12u * S->ofs);
    const int32_t u[3] = { (int32_t)desc[4], (int32_t)desc[7], (int32_t)desc[10] };
    const int32_t v[3] = { (int32_t)desc[5], (int32_t)desc[8], (int32_t)desc[11] };
    uint32_t q = m1h_key(d, u[0], v[0], u[1], v[1], u[2], v[2]);
    for (uint32_t n = 0; n < M1H_NH; n++, q = (q + 1u) & (M1H_NH - 1u)) {
        const uint32_t e = hs[q];
        if (!e) break;
        if (S->pd[(e >> 16) & 3u] != d) continue;
        const uint32_t pm = m1h_match(rec + 18u * ((e & 0xFFFFu) - 1u), u, v);
        if (!pm) continue;
        if ((e >> 24) & 1u) S->want = s->frames;   /* a reflecting face: this frame's composite captured for the next */
        tim2()[37]++;
        return (e & 0x100FFFFu) | pm << 25;         /* face + 1 | reflects << 24 | each point's corner << 25 */
    }
    tim2()[59]++;
    return 0;
}
/* a matched triangle (m1h_face's hf) at batch slot `slot`: if its face reflects, its points and its place in the second
 * pass's list */
static void m1h_note(const void *cvp, uint32_t slot, uint32_t hf)
{
    volatile struct m1sky *S = M1S;
    if (!((hf >> 24) & 1u)) return;
    tim2()[38]++;
    if (!S->cur || S->ncomp - S->cfr > M1S_OLD || slot >= MAXT) return;   /* no capture to reflect this render */
    if (S->hn && slot <= S->hlast) S->hn = 0;       /* a batch begun again without a draw (a guard: none is) */
    const uint32_t o = (hf & 0xFFFFu) - 1u, pm = hf >> 25;
    const int16_t *q = (const int16_t *)(uintptr_t)S->scr + 6u * o;   /* the face's corners' points (x16, y16) */
    int16_t *tc = (int16_t *)(uintptr_t)S->tc + 6u * slot;
#ifdef A4_CLIPG
    if (cvp) {
        const struct clipv *cv = (const struct clipv *)cvp;
        const int16_t *r = (const int16_t *)(GOBJ_ARENA + 12u * S->ofs) + 18u * o;
        const int32_t u0 = r[3], v0 = r[4], u1 = r[9], v1 = r[10], u2 = r[15], v2 = r[16];
        int64_t A = (int64_t)(u1 - u0) * (v2 - v0) - (int64_t)(u2 - u0) * (v1 - v0);
        if (!A) return;
        for (uint32_t i = 0; i < 3u; i++) {
            const int32_t cx = cv[i].u, cy = cv[i].v;
            int64_t e0 = (int64_t)(u2 - u1) * (cy - v1) - (int64_t)(v2 - v1) * (cx - u1);
            int64_t e1 = (int64_t)(u0 - u2) * (cy - v2) - (int64_t)(v0 - v2) * (cx - u2);
            int64_t e2 = (int64_t)(u1 - u0) * (cy - v0) - (int64_t)(v1 - v0) * (cx - u0);
            const int64_t aA = A < 0 ? -A : A;
            if (A < 0) { e0 = -e0; e1 = -e1; e2 = -e2; }
            int64_t x = clip_sdivr(e0 * q[0] + e1 * q[2] + e2 * q[4], (uint32_t)aA);
            int64_t y = clip_sdivr(e0 * q[1] + e1 * q[3] + e2 * q[5], (uint32_t)aA);
            if (x < -32768) x = -32768;
            if (x > 32767) x = 32767;
            if (y < -32768) y = -32768;
            if (y > 32767) y = 32767;
            tc[2u * i] = (int16_t)x; tc[2u * i + 1u] = (int16_t)y;
        }
    } else
#else
    (void)cvp;
#endif
    for (uint32_t i = 0; i < 3u; i++) {
        const uint32_t cn = (pm >> (2u * i)) & 3u;
        tc[2u * i] = q[2u * cn]; tc[2u * i + 1u] = q[2u * cn + 1u];
    }
    uint16_t *ix = (uint16_t *)(uintptr_t)S->hix + 3u * S->hn;
    ix[0] = (uint16_t)(3u * slot); ix[1] = (uint16_t)(3u * slot + 1u); ix[2] = (uint16_t)(3u * slot + 2u);
    S->hn++; S->hlast = slot;
}
#endif
/* After the composite, before the 2D phase (the HUD, the blur): the frame's top rows -- all of it, the 3D over the
 * backdrop included, as stock's reflection reads them -- at twice their quarter, channel by channel, point-sampled into a
 * 256 x 64 RGB565 texture under a fresh name, for the next frame's pass. The phone (r91b): a fresh texture uploads
 * cheaply (the half sky's 256 KB and 13 calls in 11 ms), where rewriting one the GPU has drawn with cost r91a 2.3 ms
 * a call. The name from three captures back is deleted (drawn two frames ago, long read back). Only when the pass ran
 * this frame (m1s_will), and never again after a GL error. */
static void m1s_capture(volatile struct glr *s)
{
    volatile struct m1sky *S = m1s_get();
    S->ncomp++;                                     /* every composite: the pass's measure of a capture's age */
    if (S->want != s->frames || S->errs) return;
    volatile uint32_t *T = tim2();
    const uint32_t t0 = a4_ntick();
    const uint16_t *fb = (const uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
    uint16_t *conv = (uint16_t *)A4_GL_READBUF;      /* 10240 texels: 40 rows a strip */
    for (int e = 0; e < 8 && gl_geterror(); e++) {}
    uint32_t id = 0;
    gl_gentex(1, &id);
    if (!id) { S->errs = 1; T[41] += 1u << 16; return; }
    gl_bindtex(GL_TEXTURE_2D, id);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_teximage(GL_TEXTURE_2D, 0, GL_RGB, (int)M1S_TW, (int)M1S_TH, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 0);
    uint32_t y0 = 0, nrow = 0;
    for (uint32_t y = 0; y < M1S_TH; y++) {
        /* texel i from px 4i/3: of each 8 pixels the 1st-3rd and 5th-7th, two at a time, at twice the span's
         * quarter channel by channel -- ((r >> 2) << 12) | ((g >> 2) << 6) | ((b >> 2) << 1), which is (v >> 1) &
         * 0x73CE per pixel (checked for all 65,536) */
        const uint32_t *row = (const uint32_t *)(fb + y * VP_W);
        uint32_t *d = (uint32_t *)(conv + nrow * M1S_TW);
        for (uint32_t g = 0; g < VP_W / 8u; g++, row += 4, d += 3) {
            const uint32_t h0 = (row[0] >> 1) & 0x73CE73CEu, h1 = (row[1] >> 1) & 0x73CE73CEu;
            const uint32_t h2 = (row[2] >> 1) & 0x73CE73CEu, h3 = (row[3] >> 1) & 0x73CE73CEu;
            d[0] = h0; d[1] = (h1 & 0xFFFFu) | h2 << 16; d[2] = h2 >> 16 | h3 << 16;
        }
        {   const uint32_t last = (d[-1] >> 16) * 0x00010001u;   /* texels 240-255: the last column */
            for (uint32_t i = 0; i < (M1S_TW - 240u) / 2u; i++) d[i] = last; }
#ifdef A4_M1SKYMUT
        for (uint32_t i = 0; i < M1S_TW; i++)       /* bench: the test's own test -- all white, then all black, a capture each */
            conv[nrow * M1S_TW + i] = (uint16_t)((S->ncomp & 1u) ? 0x73CEu : 0u);   /* white, halved */
#endif
        nrow++;
        if ((nrow + 1u) * M1S_TW > 10240u || y == M1S_TH - 1u) {
            gl_texsubimage(GL_TEXTURE_2D, 0, 0, (int)y0, (int)M1S_TW, (int)nrow, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, conv);
            y0 = y + 1u; nrow = 0;
        }
    }
    if (gl_geterror()) { S->errs = 1; T[41] += 1u << 16; }   /* the reflection off for good: never a broken texture */
    const uint32_t old = S->ring[S->rix];
    if (old) { const uint32_t o1[1] = { old }; gl_deltex(1, o1); }
    S->ring[S->rix] = id; S->rix = S->rix == 2u ? 0u : S->rix + 1u;
    if (!S->errs) { S->cur = id; S->cfr = S->ncomp; }
    T[44]++;
    T[45] = (id & 0xFFFFu) | ((id > (T[45] >> 16) ? id : T[45] >> 16) << 16);
    T[46] += a4_ntick() - t0;
}
#endif
#ifdef A4_CARDEFORM
/* Round 89 (the owner's Z1000: "Sometimes a part of the bike clips through the players back"). The bake copies a car
 * mesh's corners once; a mesh whose vertices the game moves later (the Ducati's mesh 2, wc_duc: 642 corners away from
 * the bake in the braking stretch, when the bike is far enough from the camera to pass the near-plane test) was drawn
 * in its baked pose. Each car mesh's vertex positions are hashed at its bake (order-free: a mix of index and x y z per
 * vertex, XORed) and again at each take; a different hash hands that mesh to the game for the render (as a failed
 * gca_refresh does), so it is drawn as the game draws it. The 24 tyre vertices +1B084 moves every render are
 * gca_refresh's own and left out of both. The hashes sit in the 24 words between GCBND's end and GCMESH. */
#define GCVH ((volatile uint32_t *)(GCAR_BASE + 0x5A0u))
_Static_assert(0x480u + GCAR_NM * 12u <= 0x5A0u && 0x5A0u + GCAR_NM * 4u <= 0x600u, "the cars' vertex hashes, between the bounds and the meshes");
static inline uint32_t gcd_mix(uint32_t i, uint32_t vp)
{
    uint32_t h = (GO32(vp + 0x18u) * 0x9E3779B1u) ^ (GO32(vp + 0x1Cu) * 0x85EBCA77u) ^ (GO32(vp + 0x20u) * 0xC2B2AE3Du)
               ^ (i * 0x27D4EB2Fu);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h;
}
/* acar: the car +1B084 animates with this mesh (its 24 tyre vertices left out), or 0 */
static uint32_t gcd_hash(uint32_t verts, uint32_t nv, uint32_t acar)
{
    uint32_t h = 0;
    for (uint32_t i = 0; i < nv; i++) h ^= gcd_mix(i, verts + 40u * i);
    if (acar)
        for (uint32_t k = 0; k < 24u; k++) {
            const int32_t i = GOS16(acar + 0x1ACu + 2u * k);
            if (i < 0 || (uint32_t)i >= nv) continue;
            uint32_t dup = 0;
            for (uint32_t j = 0; j < k && !dup; j++) dup = GOS16(acar + 0x1ACu + 2u * j) == i;
            if (!dup) h ^= gcd_mix((uint32_t)i, verts + 40u * (uint32_t)i);   /* XOR again: out */
        }
    return h;
}
#endif
/* the car mesh's records in the arena (built once; 0 if it cannot be) */
static struct gcmesh *gcar_mesh(volatile struct gstate *g, volatile struct gcstate *c, uint32_t verts, uint32_t nv,
                                uint32_t faces, uint32_t nf, uint32_t w1)
{
    for (uint32_t i = 0; i < c->nmesh; i++) {
        struct gcmesh *e = &GCMESH[i];
        if (e->verts == verts && e->faces == faces && e->nf == nf && e->nv == nv) {
            if (e->fp[0] != GO32(verts + 0x18u) || e->fp[1] != GO32(verts + 0x1Cu) || e->fp[2] != GO32(faces + 0xCu)
                || e->fp[3] != GO32(faces + 0x30u)) { c->stale++; g->full = 1; return 0; }   /* emptied at the next frame */
#ifdef A4_CARANIM
            {   volatile struct gcanim *A = GCANIM;
                if (A->magic == GCANIM_MAGIC && A->mi == i + 1u && A->verts == verts && A->ofs == e->ofs) {
                    if (!gca_refresh(e, i, A->info)) { A->refused++; c->refused_range++; return 0; }
                    A->refreshed++;
                } else if (gca_car(verts)) { A->rebakes++; c->stale++; g->full = 1; return 0; }   /* baked before +1B084 ran */
            }
#endif
#ifdef A4_CARDEFORM
            {   uint32_t xc = 0;
#ifdef A4_CARANIM
                volatile struct gcanim *A = GCANIM;
                if (A->magic == GCANIM_MAGIC && A->mi == i + 1u && A->verts == verts && A->ofs == e->ofs) xc = A->car;
#endif
                const uint32_t h = gcd_hash(verts, nv, xc);
#ifdef A4_CARDEFORMCEN
                {   /* bench: CRK1 [40] takes checked, [41] of them moved, [42] the last moved mesh | nv << 16, [43] its
                     * frame, [44] meshes baked, [45] the last bake's mesh | nv << 16 */
                    volatile uint32_t *C = crk_get();
                    C[40]++; if (h != GCVH[i]) { C[41]++; C[42] = i | nv << 16; C[43] = ((volatile struct glr *)A4_GL_SCRATCH)->frames; }
                }
#endif
                if (h != GCVH[i]) { c->refused_range++; return 0; }   /* moved since its bake: the game's this render */
            }
#endif
#ifdef A4_WHEELCEN
            wheel_cen(e, verts, faces, nf, w1);
#endif
            return e;
        }
    }
#ifdef A4_CARANIM
    /* the animated mesh: after its records, a word (faces | corners << 16), its animated faces (address | class) in
     * face order, and its corners on the moved vertices (record | vertex index << 16) */
    const uint32_t acar = gca_car(verts);
    uint32_t nfa = 0, npa = 0, xu = 0;
#ifdef A4_CARTWIN
    volatile struct ctw *TW = 0;               /* every car mesh: its faces on a face of lower index left out */
    if (nf <= CTW_NF && nv <= CTW_NV) {
        TW = (volatile struct ctw *)GOBJ_STAGE;   /* the staging: filled and drawn only inside a flush */
        uint32_t kept;
        const uint32_t nh = ctw_build(TW, acar, verts, nv, faces, nf, &kept);
#ifdef A4_TWINCEN
        ctw_cen(TW, acar, verts, nv, faces, nf, c->nmesh, nh, kept);
#endif
        if (!nh) TW = 0;
    }
#endif
    if (acar) {
        for (uint32_t f = 0; f < nf; f++) {
            const uint32_t fp = faces + 52u * f;
#ifdef A4_CARTWIN
            if (CTW_HIDDEN(TW, f)) continue;
#endif
            if (gca_face(acar, fp)) nfa++;
            for (uint32_t cn = 0; cn < 3u; cn++) if (gca_vert(acar, verts, GO32(fp + 0xCu + 12u * cn))) npa++;
        }
        xu = (4u * (1u + nfa + npa) + 11u) / 12u;
    }
#ifdef A4_M1SKY
    /* the player's car (the mesh +1B084 animates) with a big mode-1 paint: room for its corners' screen points (3 nf x
     * 4 bytes: nf records) and their list for the second pass (3 nf x 2 bytes) after the rest. Only that one: the
     * registration is a single slot, and an opponent's mesh baked after it would take the pass away from it */
    uint32_t xs = 0;
    for (uint32_t f = 0; acar && f < nf && !xs; f++) {
        const uint32_t fp = faces + 52u * f, fl = GO32(fp + 4u), d = GO32(fp + 0x30u);
        if (((fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u)) == 0x104000u && d
            && (GO32(d + 4u) + 1u) * (GO32(d + 8u) + 1u) >= M1_BIG && GO32(d + 4u) < 256u && GO32(d + 8u) < 256u)
            xs = nf + (nf + 1u) / 2u;
    }
#ifdef A4_M1HOOK
    if (xs && nf < 0xFFFFu) xs += M1H_REC;          /* round 89: the faces' hash, the batch's points and list (m1h_*) */
    else xs = 0;
#endif
#ifdef A4_M1PDCEN
    if (acar) {   /* bench: CRK1 [40] the player's meshes built | of them registered for the pass << 16, [41] those with a
                   * mode-1 face but not registered (no big paint: a low-detail mesh?) */
        volatile uint32_t *C = crk_get();
        C[40] += xs ? 0x10001u : 1u;
        if (!xs) {
            uint32_t any = 0;
            for (uint32_t f = 0; f < nf && !any; f++) {
                const uint32_t fl = GO32(faces + 52u * f + 4u);
                any = ((fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u)) == 0x104000u;
            }
            if (any) C[41]++;
        }
    }
#endif
#else
    const uint32_t xs = 0;
#endif
    if (g->full || c->nmesh >= GCAR_NM || GOBJ_ARENA + (g->aused + 3u * nf + xu + xs) * 12u > GOBJ_STAGE) {
        g->full = 1; c->refused_full++; return 0;
    }
    uint32_t *const aw = (uint32_t *)(GOBJ_ARENA + 12u * (g->aused + 3u * nf));
    uint32_t na = 0, npw = 0, rep[2] = { 0u, 0u };
#else
    if (g->full || c->nmesh >= GCAR_NM || GOBJ_ARENA + (g->aused + 3u * nf) * 12u > GOBJ_STAGE) {
        g->full = 1; c->refused_full++; return 0;
    }
#endif
    struct gcmesh *me = &GCMESH[c->nmesh];
    int16_t *const bnd = GCBND[c->nmesh];
    uint32_t ng = 0, o = 0, ext = 0, e2 = 0;
    bnd[0] = bnd[1] = bnd[2] = 32767; bnd[3] = bnd[4] = bnd[5] = -32767;
    int16_t *rec = (int16_t *)(GOBJ_ARENA + g->aused * 12u);
    /* each face's group: its descriptor and class (the routine's for a face no vertex of which is near) */
    for (uint32_t f = 0; f < nf; f++) {
        const uint32_t fp = faces + 52u * f, fl = GO32(fp + 4u), d = GO32(fp + 0x30u);
        const uint32_t cls = (fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u);
        uint32_t m1;
        if (cls == 0x104000u) m1 = 1u; else if (cls == 0x4000u) m1 = 0u; else { c->refused_class++; return 0; }
        if (!d || !GO32(d + 4u * TS_PIX) || GO8(d + 0x28u) != 0xFFu || GO32(d + 0x2Cu) != 0u
            || GO32(d + 4u) + 1u > 1024u || GO32(d + 8u) + 1u > 1024u) { c->refused_tex++; return 0; }
#ifdef A4_CARTWIN
        if (CTW_HIDDEN(TW, f)) continue;            /* checked as any face, then left out (the game never shows it) */
#endif
#ifdef A4_CARANIM
        uint32_t key = d, km = m1;                  /* an animated face: its class's live group, keyed by its first face */
        if (acar && gca_face(acar, fp)) { if (!rep[m1]) rep[m1] = fp; key = rep[m1]; km = m1 | 2u; aw[1u + na++] = fp | m1; }
        uint32_t k = 0;
        while (k < ng && !(me->gd[k] == key && me->gm1[k] == km)) k++;
        if (k == ng) { if (ng == GCAR_NG) { c->refused_full++; return 0; } me->gd[ng] = key; me->gm1[ng] = (uint8_t)km; ng++; }
#else
        uint32_t k = 0;
        while (k < ng && !(me->gd[k] == d && me->gm1[k] == m1)) k++;
        if (k == ng) { if (ng == GCAR_NG) { c->refused_full++; return 0; } me->gd[ng] = d; me->gm1[ng] = (uint8_t)m1; ng++; }
#endif
    }
    for (uint32_t k = 0; k < ng; k++) {
        me->gs[k] = (uint16_t)o; me->gc[k] = 0;
#ifdef A4_CARANIM
        uint32_t ja = 0;
#endif
        for (uint32_t f = 0; f < nf; f++) {
            const uint32_t fp = faces + 52u * f, fl = GO32(fp + 4u);
#ifdef A4_CARTWIN
            if (CTW_HIDDEN(TW, f)) continue;
#endif
            const uint32_t m1 = (((fl & 0x4100000u) ? w1 : (w1 & ~0x4100000u)) == 0x104000u) ? 1u : 0u;
#ifdef A4_CARANIM
            uint32_t key = GO32(fp + 0x30u), km = m1;
            if (ja < na && (aw[1u + ja] & ~3u) == fp) { ja++; key = rep[m1]; km = m1 | 2u; }
            if (key != me->gd[k] || km != me->gm1[k]) continue;
#else
            if (GO32(fp + 0x30u) != me->gd[k] || m1 != me->gm1[k]) continue;
#endif
            for (uint32_t cn = 0; cn < 3u; cn++) {
                const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
                if (vp < verts || vp >= verts + 40u * nv || (vp - verts) % 40u) { c->refused_range++; return 0; }
                const int32_t x = (int32_t)GO32(vp + 0x18u), y = (int32_t)GO32(vp + 0x1Cu), z = (int32_t)GO32(vp + 0x20u);
                const int32_t u = (int32_t)GO32(fp + 0x10u + 12u * cn), v = (int32_t)GO32(fp + 0x14u + 12u * cn);
                if (go_iabs(x) > 32767 || go_iabs(y) > 32767 || go_iabs(z) > 32767 || go_iabs(u) > 32767 || go_iabs(v) > 32767) {
                    c->refused_range++; return 0;
                }
                int16_t *r = rec + (o * 3u + cn) * 6u;
                r[0] = (int16_t)x; r[1] = (int16_t)y; r[2] = (int16_t)z; r[3] = (int16_t)u; r[4] = (int16_t)v; r[5] = 0;
#ifdef A4_CARANIM
                if (acar) {
                    const uint32_t vi = gca_vert(acar, verts, vp);
                    if (vi) { if (npw == npa) { c->refused_full++; return 0; } aw[1u + nfa + npw++] = (o * 3u + cn) | (vi - 1u) << 16; }
                }
#endif
                for (uint32_t a = 0; a < 3u; a++) { const uint32_t e = (uint32_t)go_iabs(r[a]); if (e > ext) ext = e;
                                                    if (r[a] < bnd[a]) bnd[a] = r[a];
                                                    if (r[a] > bnd[3u + a]) bnd[3u + a] = r[a]; }
                {   const uint32_t q2 = (uint32_t)(x * x) + (uint32_t)(y * y) + (uint32_t)(z * z);
                    if (q2 > e2) e2 = q2; }
            }
            o++; me->gc[k]++;
        }
    }
    me->verts = verts; me->faces = faces; me->nv = nv; me->nf = nf; me->ofs = g->aused; me->ng = ng; me->ext = (uint16_t)ext;
    {   uint32_t x = e2, r = 0, b = 1u << 30;
        while (b > x) b >>= 2;
        while (b) { if (x >= r + b) { x -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
        me->rad = (uint16_t)(r + 1u > 0xFFFFu ? 0xFFFFu : r + 1u); }
    me->fp[0] = GO32(verts + 0x18u); me->fp[1] = GO32(verts + 0x1Cu); me->fp[2] = GO32(faces + 0xCu); me->fp[3] = GO32(faces + 0x30u);
#ifdef A4_TYREMAP
    if (acar) {   /* bench (round 89, the owner: "the front wheels are spinning. But the back wheels dont"): CUT1's place,
                   * 'TYR1' -- [1] faces, [2] +1B084's list slots set, [3] of them in this mesh, [4] faces on a tyre frame's
                   * descriptor (car+180[0..2]) not in the list, [5..7] those descriptors; from [8] the list's faces (40 x 2:
                   * centroid x | y << 16, z | slot << 16), from [88] the others (40 x 2: x | y << 16, z | desc index << 16) */
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
        for (uint32_t k = 1; k < 170u; k++) U[k] = 0;
        U[0] = 0x31525954u; U[1] = nf;
        for (uint32_t k = 0; k < 3u; k++) U[5u + k] = GO32(acar + 0x180u + 4u * k);
        for (uint32_t k = 0; k < 40u; k++) if (GO32(acar + 0x26Cu + 4u * k)) U[2]++;
        uint32_t nl = 0, no = 0;
        for (uint32_t f = 0; f < nf; f++) {
            const uint32_t fp = faces + 52u * f, d = GO32(fp + 0x30u);
            int32_t cx = 0, cy = 0, cz = 0;
            for (uint32_t cn = 0; cn < 3u; cn++) { const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
                cx += (int32_t)GO32(vp + 0x18u); cy += (int32_t)GO32(vp + 0x1Cu); cz += (int32_t)GO32(vp + 0x20u); }
            cx /= 3; cy /= 3; cz /= 3;
            uint32_t slot = 0xFFFFu;
            for (uint32_t k = 0; k < 40u; k++) if (GO32(acar + 0x26Cu + 4u * k) == fp) { slot = k; break; }
            if (slot != 0xFFFFu) {
                if (nl < 40u) { U[8u + 2u * nl] = ((uint32_t)cx & 0xFFFFu) | (uint32_t)cy << 16; U[9u + 2u * nl] = ((uint32_t)cz & 0xFFFFu) | slot << 16; }
                nl++;
            } else {
                uint32_t di = 3u;
                for (uint32_t k = 0; k < 3u; k++) if (d == U[5u + k]) di = k;
                if (di < 3u) {
                    if (no < 40u) { U[88u + 2u * no] = ((uint32_t)cx & 0xFFFFu) | (uint32_t)cy << 16; U[89u + 2u * no] = ((uint32_t)cz & 0xFFFFu) | di << 16; }
                    no++;
                }
            }
        }
        U[3] = nl; U[4] = no;
#ifdef A4_TYREMAP2
        {   /* bench: 'TYR2' -- the side faces (normal along x only) on a tyre descriptor, list or not, with a corner at
             * x >= 38 (one side's two wheels), in face order, 4 words each from [8]: centroid x | y << 16, z | (slot |
             * 0x8000 for a list face, else the descriptor index; | 0x4000 with a corner among +1B084's 24 moved
             * vertices) << 16, the face's index | nx << 16 (the model normal (v1 - v0) x (v2 - v0), clamped), its flag
             * word +4; [1] how many */
            for (uint32_t k = 1; k < 170u; k++) U[k] = 0;
            U[0] = 0x32525954u;
            uint32_t m = 0;
            for (uint32_t f = 0; f < nf; f++) {
                const uint32_t fp = faces + 52u * f, d = GO32(fp + 0x30u);
                int32_t X[3], Y[3], Z[3];
                for (uint32_t cn = 0; cn < 3u; cn++) { const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
                    X[cn] = (int32_t)GO32(vp + 0x18u); Y[cn] = (int32_t)GO32(vp + 0x1Cu); Z[cn] = (int32_t)GO32(vp + 0x20u); }
                if (X[0] < 38 && X[1] < 38 && X[2] < 38) continue;
                const int32_t ax = X[1] - X[0], ay = Y[1] - Y[0], az = Z[1] - Z[0], bx = X[2] - X[0], by = Y[2] - Y[0], bz = Z[2] - Z[0];
                int32_t nx = ay * bz - az * by;
                const int32_t ny = az * bx - ax * bz, nz = ax * by - ay * bx;
                if (!nx || ny || nz) continue;
                uint32_t tag = 0xFFFFu;
                for (uint32_t k = 0; k < 40u; k++) if (GO32(acar + 0x26Cu + 4u * k) == fp) { tag = 0x8000u | k; break; }
                if (tag == 0xFFFFu) for (uint32_t k = 0; k < 3u; k++) if (d == GO32(acar + 0x180u + 4u * k)) tag = k;
                if (tag == 0xFFFFu) continue;
                for (uint32_t cn = 0; cn < 3u; cn++) if (gca_vert(acar, verts, GO32(fp + 0xCu + 12u * cn))) tag |= 0x4000u;
                if (nx > 32767) nx = 32767;
                if (nx < -32767) nx = -32767;
                if (m < 40u) {
                    volatile uint32_t *w = U + 8u + 4u * m;
                    w[0] = ((uint32_t)((X[0] + X[1] + X[2]) / 3) & 0xFFFFu) | (uint32_t)((Y[0] + Y[1] + Y[2]) / 3) << 16;
                    w[1] = ((uint32_t)((Z[0] + Z[1] + Z[2]) / 3) & 0xFFFFu) | tag << 16;
                    w[2] = f | (uint32_t)nx << 16; w[3] = GO32(fp + 4u);
                }
                m++;
            }
            U[1] = m;
        }
#endif
    }
#endif
#ifdef A4_CARDEFORM
#ifdef A4_CARANIM
    GCVH[c->nmesh] = gcd_hash(verts, nv, acar);
#else
    GCVH[c->nmesh] = gcd_hash(verts, nv, 0u);
#endif
#ifdef A4_CARDEFORMCEN
    crk_get()[44]++; crk_get()[45] = c->nmesh | nv << 16;
#endif
#endif
#ifdef A4_DEDUPCEN
    dedup_note(GOBJ_ARENA + 12u * me->ofs, (const uint16_t *)me->gs, (const uint16_t *)me->gc, me->ng, 42u);
#endif
#ifdef A4_CARANIM
    if (acar) {
        if (na != nfa || npw != npa) { c->refused_full++; return 0; }
        aw[0] = na | npw << 16;
        volatile struct gcanim *A = GCANIM;
        A->mi = c->nmesh + 1u; A->verts = verts; A->ofs = me->ofs; A->info = (uint32_t)(uintptr_t)aw;
        g->aused += xu;
    }
#endif
#ifdef A4_M1SKY
    if (xs) {                                       /* the screen points are made at the first draw (m1s_corners) */
        volatile struct m1sky *S = m1s_get();
        S->mi = c->nmesh + 1u; S->verts = verts; S->ofs = me->ofs; S->ready = 0;
        S->scr = GOBJ_ARENA + 12u * (g->aused + 3u * nf);   /* after the records and the animation's words */
#ifdef A4_M1HOOK
        S->hash = S->scr + 12u * (nf + (nf + 1u) / 2u); S->tc = S->hash + 4u * M1H_NH; S->hix = S->tc + 12u * MAXT;
        S->np = 0; S->hn = 0; S->hlast = 0;
#endif
        g->aused += xs;
#ifdef A4_M1SKYCEN
        tim2()[56]++;                               /* bench: registrations */
#endif
    }
#endif
    g->aused += 3u * nf; c->nmesh++; c->built++;
    if (g->aused > g->peak) g->peak = g->aused;
    return me;
}
/* the lifted mesh routine after its transform (eng/edits.py +34A18): 1 = the car is the GPU's, the faces skipped */
static int a4_car_take_i(uint32_t cam, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf, uint32_t mode, uint32_t nobf,
                         uint32_t lr, int early);
#ifdef A4_STREAMCEN
/* bench (round 83): every car-mesh draw call of the frame for the stream census (a4_prim.c): 0x5C0E10 -- [0] the frame,
 * [1] calls, then 24 x (faces, faces + 52 nf, mode, taken) */
static volatile uint32_t *scn_car(uint32_t faces, uint32_t nf, uint32_t mode)
{
    volatile uint32_t *L = (volatile uint32_t *)0x005C0E10u;
    const uint32_t fr = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
    if (L[0] != fr) { L[0] = fr; L[1] = 0; }
    if (L[1] >= 24u) return 0;
    volatile uint32_t *d = L + 2u + L[1]++ * 4u;
    d[0] = faces; d[1] = faces + 52u * nf; d[2] = mode; d[3] = 0;
    return d;
}
#endif
/* Round 86: is a car with matrix M (Q14 rotation, column-major as the routine uses it: x' = (m0 x + m3 y + m6 z) >> 14
 * + m9) and every vertex within rad of its origin certainly inside each of +345E4's outcode tests? A view axis's
 * extent is its row's length times rad (plus the shift's rounding and a margin), so every corner lies in that box
 * about (m9, m10, m11); the box inside -29900 < z <= -64 and under each plane a y + b z <= 2^18 (a x + b z), the
 * camera's words [3,4] [6,7] [8,10] [11,13], gives no corner a bit, and the AND the cull tests is 0. The planes'
 * products are the game's 32-bit muls: any point of the box that could wrap them is not certain. */
static uint32_t gc_isqrt(uint32_t x)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > x) b >>= 2;
    while (b) { if (x >= r + b) { x -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return r;
}
static int gcar_inside(uint32_t cam, const int32_t *M, uint32_t rad)
{
    int64_t e[3];
    for (uint32_t i = 0; i < 3u; i++) {
        const uint32_t q = (uint32_t)(M[i] * M[i]) + (uint32_t)(M[3u + i] * M[3u + i]) + (uint32_t)(M[6u + i] * M[6u + i]);
        if (go_iabs(M[i]) > 32767 || go_iabs(M[3u + i]) > 32767 || go_iabs(M[6u + i]) > 32767 || q > 0xC0000000u) return 0;
        e[i] = (((int64_t)gc_isqrt(q) + 1) * (int64_t)rad >> 14) + 4;
    }
    const int64_t c[3] = { M[9], M[10], M[11] };
    if (c[2] - e[2] <= -29900 || c[2] + e[2] > -64) return 0;
    static const uint8_t pl[4][3] = { { 3, 4, 1 }, { 6, 7, 1 }, { 8, 10, 0 }, { 11, 13, 0 } };   /* a, b, the axis */
    for (uint32_t k = 0; k < 4u; k++) {
        const int64_t a = (int32_t)GO32(cam + 4u * pl[k][0]), b = (int32_t)GO32(cam + 4u * pl[k][1]);
        const uint32_t ax = pl[k][2];
        const int64_t aa = a < 0 ? -a : a, ba = b < 0 ? -b : b;
        const int64_t ca = c[ax] < 0 ? -c[ax] : c[ax], cza = c[2] < 0 ? -c[2] : c[2];
        if (aa * (ca + e[ax]) + ba * (cza + e[2]) >= 0x7FFFFFFFll) return 0;
        if (a * c[ax] + b * c[2] + aa * e[ax] + ba * e[2] > (1 << 18)) return 0;
    }
    return 1;
}
int a4_car_take(uint32_t cam, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf, uint32_t mode, uint32_t nobf, uint32_t lr)
{
#ifdef A4_STREAMCEN
    volatile uint32_t *scn_d = scn_car(faces, nf, mode);   /* (an early take is not in the census: bench) */
    const int scn_r = a4_car_take_i(cam, verts, nv, faces, nf, mode, nobf, lr, 0);
    if (scn_d && scn_r) scn_d[3] = 1;
    return scn_r;
#else
    return a4_car_take_i(cam, verts, nv, faces, nf, mode, nobf, lr, 0);
#endif
}
/* Round 86, +34A0A (before the transform): 1 = taken, the routine skipped. A car refused for any reason the late take
 * would refuse it for too is left to the routine with the late take off (carlate 0); one not certainly inside the
 * outcode tests (gcar_inside) goes on with it armed (carlate 1). A4_CAREARLYCHECK (bench): never taken here -- the
 * verdict kept (carlate 2 inside, 1 not) for a4_car_earlycheck to set against the routine's own cull. */
int a4_car_early(uint32_t cam, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf, uint32_t mode, uint32_t nobf, uint32_t lr)
{
    return a4_car_take_i(cam, verts, nv, faces, nf, mode, nobf, lr, 1);
}
#ifdef A4_CAREARLYCHECK
/* bench (round 86), +34A12 after the transform: CRK1 [40] cars judged inside, [41] of them the routine culled (cam[0]
 * nonzero: the verdict unsound), [42] cars not certain, [43] early refusals; the late take then runs as before */
void a4_car_earlycheck(uint32_t cam)
{
    volatile struct gstate *g = GOBJ;
    volatile uint32_t *C = crk_get();
    if (g->magic != GOBJ_MAGIC) return;
    if (g->carlate == 2u) { C[40]++; if (GO32(cam) & 0xFFu) C[41]++; g->carlate = 1u; }
    else if (g->carlate == 1u) C[42]++;
}
#endif
#ifdef A4_CARNEARBOX
/* the view-space z of the mesh box's nearest corner (gitem_box's transform: z = (R[2] x + R[5] y + R[8] z) >> 14 + T[2];
 * each axis's larger product, since the floor of the largest sum is the largest of the corners' floors) */
static int32_t gcar_box_near(const int32_t *M, const int16_t *bnd)
{
    int64_t sum = 0;
    for (uint32_t a = 0; a < 3u; a++) {
        const int64_t lo = (int64_t)M[2u + 3u * a] * bnd[a], hi = (int64_t)M[2u + 3u * a] * bnd[3u + a];
        sum += lo > hi ? lo : hi;
    }
    return (int32_t)(sum >> 14) + M[11];
}
#endif
static int a4_car_take_i(uint32_t cam, uint32_t verts, uint32_t nv, uint32_t faces, uint32_t nf, uint32_t mode, uint32_t nobf,
                         uint32_t lr, int early)
{
#ifdef A4_FLARECEN4
    {   /* bench (round 89, r91o): the flags of the faces the game hands its car draw -- do they carry the 16-bucket nudges
         * the table applies (0x10000 nearer, 0x20000 farther)? FLC4W [10] faces, [11] 0x10000, [12] 0x20000, [13] a
         * TFace's vtable, [14] 0x2000; CRK1 [50..54] */
        extern const int32_t a4_tfvt;
        volatile int32_t *W = FLC4W;
        const uint32_t tfv = (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt;
        if (W[15] != 0x34434C46) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = 0x34434C46; }
        for (uint32_t k = 0; k < nf && k < 4096u; k++) {
            const uint32_t fp = faces + 52u * k, fl = GO32(fp + 4u);
            W[10]++; if (fl & 0x10000u) W[11]++; if (fl & 0x20000u) W[12]++; if (GO32(fp) == tfv) W[13]++; if (fl & 0x2000u) W[14]++;
        }
    }
#endif
    const uint32_t gb = gcar_gbase();
    if (lr != gb + 0x34B17u) return 0;                     /* a CBasicMesh: the cars */
#ifdef A4_CARWHY
    /* bench (round 88, after r91c: in reverse the player's car is the game's, not the GPU's): for the mesh A4_M1SKY
     * registered (the player's), CRK1 [40] early calls, [41] late calls, [42] refused mode/off, [43] range, [44] no mesh,
     * [45] near plane, [46] early and not certainly inside (left to the late take), [47] its box (A4_CLIPG) or drawn */
    const int why_me = M1S->mi && verts == M1S->verts;
#define WHY(n) do { if (why_me) crk_get()[40u + (n)]++; } while (0)
    WHY(early ? 0u : 1u);
#else
#define WHY(n) do { } while (0)
#endif
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile struct gstate *g = GOBJ;
    volatile struct gcstate *c = GCAR;
    gobj_reset(g);
    if (early) g->carlate = 0u;                            /* round 86: refused below -> the late take refuses too */
    else { if (!g->carlate) return 0; g->carlate = 0u; }  /* the late take only after an early one left it armed */
    if (c->magic != GCAR_MAGIC) {
        uint32_t *w = (uint32_t *)GCAR_BASE;
        for (uint32_t k = 0; k < sizeof(struct gcstate) / 4u; k++) w[k] = 0;
        c->magic = GCAR_MAGIC; c->frame = 0xFFFFFFFFu;
    }
    if ((A4_PERF[PF_MODE] & (AB_MESH | AB_LEAN | AB_DEFER)) != (AB_MESH | AB_LEAN)
        || s->up != A4_GL_MAGIC || !s->zbits || !s->abits || !MESH->gctx) { c->refused_mode++; WHY(2u); return 0; }
    if (g->frame != s->frames) {                           /* the frame's first object or car: as a4_obj_take */
        if (s->frames - g->frame > 64u && g->nmesh) { g->full = 1; g->gaps++; }
        g->frame = s->frames; g->n = 0; g->drawn = 0;
#ifdef A4_GOBJNG
        g->ngsum = 0;
#endif
        if (g->full) { gobj_clear(g); g->resets++; }
    }
    if (c->frame != s->frames) { c->frame = s->frames; c->n = 0; }
    if (g->drawn || c->n >= GCAR_NI) { c->refused_drawn++; WHY(7u); return 0; }
#ifdef A4_GOBJ_AB
    if ((s->frames >> (A4_GOBJ_AB)) & 1u) { c->refused_mode++; return 0; }
#endif
    if (nobf || mode == 0u || mode > 7u || nv == 0u || nv > 1024u || nf == 0u || nf > 2048u) { c->refused_mode++; WHY(2u); return 0; }
    const uint32_t mp = GO32(cam + 0x3Cu);
    if (!mp) { c->refused_mode++; WHY(2u); return 0; }
    const int32_t *M = (const int32_t *)mp;
    if (go_iabs(M[9]) > 32000 || go_iabs(M[10]) > 32000 || go_iabs(M[11]) > 32000) { c->refused_range++; WHY(3u); return 0; }
    const uint32_t w1 = GO32(GO32(gb + 0x34DD4u) + 8u * mode + 4u);   /* the mode's class word (+349F8's [sp+4]) */
    struct gcmesh *me = gcar_mesh(g, c, verts, nv, faces, nf, w1);
    if (!me) { WHY(4u); return 0; }
#ifdef A4_CARNEARBOX
    /* round 88, after r91c (the owner: no reflection on the front windshield in reverse): the near-plane test on the
     * mesh's box, not its sphere. Reversing, the camera sits at the car's front, close enough that the sphere reached
     * the near plane though no vertex did (rvw: 361 refusals in the reverse stretch, none in the chase view) -- the
     * game drew the car then, with the paint baked once, so A4_M1SKY's live reflection never ran. The box is GCBND's
     * (grown with the animated corners at every take, gca_refresh) through gitem_box's own transform: its nearest
     * corner is the nearest any vertex can be, so the GPU's near plane still cuts nothing. */
    if (gcar_box_near(M, GCBND[me - GCMESH]) + 2 > -(ZK + 4)) { c->refused_near++; WHY(5u); return 0; }
#else
    if (M[11] + (int32_t)me->rad + 2 > -(ZK + 4)) { c->refused_near++; WHY(5u); return 0; }   /* the list's near plane */
#endif
    if (early) {                                            /* round 86: taken before the transform only if certain */
        const int in = gcar_inside(cam, M, me->rad);
#ifdef A4_CAREARLYCHECK
        g->carlate = in ? 2u : 1u; return 0;
#else
        if (!in) { g->carlate = 1u; WHY(6u); return 0; }
#endif
    }
    volatile struct gcitem *it = &c->it[c->n++];
    it->mesh = (uint32_t)(uintptr_t)me; it->F = GO32(cam + 4u);
    for (uint32_t k = 0; k < 12u; k++) it->M[k] = M[k];
    {   /* its screen box and depth buckets, for the list's grid and the sprites' cover (as a4_obj_take's) */
        const uint32_t *gx = (const uint32_t *)(uintptr_t)MESH->gctx;
        const int gb = gitem_box(gx, (int32_t)it->F, M, M + 9, GCBND[me - GCMESH], (int32_t)me->rad, it->box, &it->qn, &it->qf);
        if (gb) {
#ifdef A4_CLIPG
            volatile uint32_t *C = crk_get();
            c->n--; C[34]++; if (gb == 2) C[38]++; WHY(7u); return 0;   /* round 82e: as an object's */
#endif
        }
    }
    c->taken++;
#ifdef A4_CARMESHLOG
    {   /* bench (round 89, the owner's brake lights and bike): CUT1's place, 'CML1' -- [1] takes; per car mesh index mi
         * (24 x 12 words from [4]): verts, nf | nv << 16, mode, the class word w1, the span mode ctx[0x64] at the take,
         * its first face's descriptor, that descriptor's w-1 | h-1 << 16, its +0x28 word, its +0x2C word, takes, the
         * last frame taken, the first frame taken */
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
        if (U[0] != 0x314C4D43u) { for (uint32_t k = 1; k < 300u; k++) U[k] = 0; U[0] = 0x314C4D43u; }
        const uint32_t mi = (uint32_t)(me - GCMESH);
        U[1]++;
        if (mi < 24u) {
            volatile uint32_t *w = U + 4u + 12u * mi;
            const uint32_t d0 = GO32(faces + 0x30u);
            const uint32_t *gx = (const uint32_t *)(uintptr_t)MESH->gctx;
            w[0] = verts; w[1] = nf | nv << 16; w[2] = mode; w[3] = w1; w[4] = gx ? gx[0x64 / 4] : 0xFFFFFFFFu;
            w[5] = d0; w[6] = d0 ? (GO32(d0 + 4u) | GO32(d0 + 8u) << 16) : 0u;
            w[7] = d0 ? GO32(d0 + 0x28u) : 0u; w[8] = d0 ? GO32(d0 + 0x2Cu) : 0u;
            if (!w[9]) w[11] = s->frames;
            w[9]++; w[10] = s->frames;
        }
    }
#endif
#undef WHY
    return 1;
}
/* the frame's cars, after the scenery and before the list: a modelview a car, a draw a group */
#ifdef A4_SPINCHECK
#ifndef A4_FRAMETINT
#error "A4_SPINCHECK reads A4_FRAMETINT's colours"
#endif
/* Bench (round 89, the owner: "make a thorough check on all vehicles to ensure all wheels are spinning"): at the GPU's
 * draw of the mesh +1B084 animates, each wheel -- its animated faces grouped by side (the sign of their normal's x)
 * and end (of their z) -- is projected (the hub: the faces' mean, through the car's matrix and the game's projection,
 * sx = cx + F x / w, sy = cy - F y / w); one facing the camera (its side's normal within ~75 degrees of the view) and
 * on screen is read after the composite (spc_read): the 3 x 3 pixels there must show the colour of the tyre frame the
 * game set for this render (A4_FRAMETINT). CUT1's place from [90]: [90] the render noted, [91] its frame, [92..99]
 * per wheel its point x | y << 16 and on | steered << 1; [100] 'SPC1', [101] renders noted, [102] read, [103] read
 * with no known frame, [140] the last frame read, [141] frame changes between reads, [142] / [143] the mesh's faces
 * / vertices; per wheel L (0 side +x end +z,
 * 1 +x -z, 2 -x +z, 3 -x -z) at [104 + 8 L]: [0] facing and on screen, [1] showing this render's frame, [2] showing
 * the other frame's colour, [3] no frame colour (covered), [4] changes of the frame shown, [5] the last frame shown |
 * steered << 8, [6] the last point, [7] the last centre pixel (565) */
static int32_t spc_div(int32_t a, int32_t b)          /* a / b for b > 0, with no divide helper */
{
    uint32_t ua = a < 0 ? (uint32_t)-a : (uint32_t)a, q = 0, r = 0;
    for (int i = 31; i >= 0; i--) { r = (r << 1) | ((ua >> i) & 1u); if (r >= (uint32_t)b) { r -= (uint32_t)b; q |= 1u << i; } }
    return a < 0 ? -(int32_t)q : (int32_t)q;
}
static void spc_note(volatile struct glr *s, const volatile struct gcitem *it, const struct gcmesh *me, int32_t F,
                     int32_t cx, int32_t cy)
{
    volatile struct gcanim *A = GCANIM;
    if (A->magic != GCANIM_MAGIC || !A->mi || me != &GCMESH[A->mi - 1u] || A->verts != me->verts || !A->info) return;
    volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
    if (U[100] != 0x31435053u) {
        for (uint32_t k = 90; k < 256u; k++) U[k] = 0;
        for (uint32_t L = 0; L < 4u; L++) U[104u + 8u * L + 5u] = 0xFFu;
        U[140] = 0xFFu; U[100] = 0x31435053u;
    }
    U[101]++; U[142] = me->nf; U[143] = me->nv;      /* which mesh: the vehicle */
    const uint32_t *aw = (const uint32_t *)(uintptr_t)A->info, na = aw[0] & 0xFFFFu;
    const uint32_t car = U[0] == 0x31534457u ? U[2] : 0u;
    int32_t S[4][3]; uint32_t n[4], mv[4];
    for (uint32_t L = 0; L < 4u; L++) { S[L][0] = S[L][1] = S[L][2] = 0; n[L] = 0; mv[L] = 0; }
    for (uint32_t a = 0; a < na && a < 64u; a++) {
        const uint32_t fp = aw[1u + a] & ~3u;
        int32_t X[3], Y[3], Z[3]; uint32_t m = 0;
        for (uint32_t cn = 0; cn < 3u; cn++) {
            const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
            X[cn] = (int32_t)GO32(vp + 0x18u); Y[cn] = (int32_t)GO32(vp + 0x1Cu); Z[cn] = (int32_t)GO32(vp + 0x20u);
            if (car && gca_vert(car, me->verts, vp)) m = 1;
        }
        const int32_t nx = (Y[1] - Y[0]) * (Z[2] - Z[0]) - (Z[1] - Z[0]) * (Y[2] - Y[0]);
        const int32_t sz = Z[0] + Z[1] + Z[2];
        const uint32_t L = (nx > 0 ? 0u : 2u) + (sz > 0 ? 0u : 1u);
        S[L][0] += X[0] + X[1] + X[2]; S[L][1] += Y[0] + Y[1] + Y[2]; S[L][2] += sz; n[L]++; mv[L] |= m;
    }
    int32_t rad[4] = { 0, 0, 0, 0 };
    for (uint32_t a = 0; a < na && a < 64u; a++) {                   /* each wheel's radius about its hub */
        const uint32_t fp = aw[1u + a] & ~3u;
        int32_t X[3], Y[3], Z[3];
        for (uint32_t cn = 0; cn < 3u; cn++) { const uint32_t vp = GO32(fp + 0xCu + 12u * cn);
            X[cn] = (int32_t)GO32(vp + 0x18u); Y[cn] = (int32_t)GO32(vp + 0x1Cu); Z[cn] = (int32_t)GO32(vp + 0x20u); }
        const int32_t nx = (Y[1] - Y[0]) * (Z[2] - Z[0]) - (Z[1] - Z[0]) * (Y[2] - Y[0]);
        const uint32_t L = (nx > 0 ? 0u : 2u) + (Z[0] + Z[1] + Z[2] > 0 ? 0u : 1u);
        const int32_t hy = spc_div(S[L][1], (int32_t)(3u * n[L])), hz = spc_div(S[L][2], (int32_t)(3u * n[L]));
        for (uint32_t cn = 0; cn < 3u; cn++) {
            const int32_t dy = Y[cn] - hy, dz = Z[cn] - hz, e = (dy < 0 ? -dy : dy) > (dz < 0 ? -dz : dz) ? (dy < 0 ? -dy : dy) : (dz < 0 ? -dz : dz);
            if (e > rad[L]) rad[L] = e;
        }
    }
    U[90] = s->frames; U[91] = na ? spc_frame(GO32((aw[1] & ~3u) + 0x30u)) : 3u;
    const volatile int32_t *M = it->M;
    for (uint32_t L = 0; L < 4u; L++) {
        U[92u + 2u * L] = 0; U[93u + 2u * L] = mv[L] << 1; U[168u + L] |= mv[L];   /* [168 + L]: steered (front) */
        if (!n[L]) continue;
        const int32_t c0 = spc_div(S[L][0], (int32_t)(3u * n[L])), c1 = spc_div(S[L][1], (int32_t)(3u * n[L])),
                      c2 = spc_div(S[L][2], (int32_t)(3u * n[L]));
        const int32_t vx = ((M[0] * c0 + M[3] * c1 + M[6] * c2) >> 14) + M[9];
        const int32_t vy = ((M[1] * c0 + M[4] * c1 + M[7] * c2) >> 14) + M[10];
        const int32_t vz = ((M[2] * c0 + M[5] * c1 + M[8] * c2) >> 14) + M[11];
        const int32_t w = -vz;
        volatile uint32_t *D = U + 144u + 6u * L;            /* debug: c, v, the facing measure, the point, why not */
        D[0] = ((uint32_t)c0 & 0xFFFFu) | (uint32_t)c2 << 16; D[1] = ((uint32_t)vx & 0xFFFFu) | (uint32_t)vy << 16; D[2] = (uint32_t)vz;
        D[5] = 1u;
        if (w < ZK) continue;
        const int32_t sd = L < 2u ? 1 : -1;
        const int64_t dot = (int64_t)sd * ((int64_t)M[0] * vx + (int64_t)M[1] * vy + (int64_t)M[2] * vz);
        int32_t mx = vx < 0 ? -vx : vx; if ((vy < 0 ? -vy : vy) > mx) mx = vy < 0 ? -vy : vy; if (w > mx) mx = w;
        D[3] = (uint32_t)(int32_t)(-dot >> 14) ; D[5] = 2u;
        /* how squarely it faces: cos' = (n . -v) / max(|vx|, |vy|, w), at least the cosine; bins < 0, 0-.1, .1-.2,
         * .2-.3, >= .3 */
        const int32_t cq = spc_div((int32_t)(-dot >> 14) * 1000, mx);
        const uint32_t bin = cq < 0 ? 0u : cq < 100 ? 1u : cq < 200 ? 2u : cq < 300 ? 3u : 4u;
        const int32_t sx = cx + spc_div(F * vx, w), sy = cy - spc_div(F * vy, w);
        D[4] = ((uint32_t)sx & 0xFFFFu) | (uint32_t)sy << 16; D[5] = 3u;
        if (sx < 2 || sx > VP_W - 3 || sy < 2 || sy > VP_H - 3) continue;
        int32_t rp = spc_div(F * rad[L], w) + 1;                     /* its radius on screen */
        if (rp > 60) rp = 60;
        U[92u + 2u * L] = (uint32_t)sx | (uint32_t)sy << 16;
        U[93u + 2u * L] |= 4u | bin << 8 | (uint32_t)rp << 16;             /* on screen, binned, its radius */
        if (-dot * 4 < (int64_t)16384 * mx) continue;                    /* edge on or turned away */
        D[5] = 4u;
        U[92u + 2u * L] = (uint32_t)sx | (uint32_t)sy << 16; U[93u + 2u * L] |= 1u;
    }
}
static uint32_t spc_cls(uint32_t p)                    /* a 565 pixel: 0 blue, 1 magenta, 2 violet, 3 none */
{
    const uint32_t r = p >> 11, g = (p >> 5) & 63u, b = p & 31u;
    if (g > 8u || b < 28u) return 3u;
    if (r >= 28u) return 1u;
    if (r >= 12u && r <= 20u) return 2u;
    if (r <= 4u) return 0u;
    return 3u;
}
static void spc_read(volatile struct glr *s)
{
    volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
    if (U[100] != 0x31435053u || U[90] != s->frames) return;
    U[90] = 0xFFFFFFFFu;
    const uint32_t bb = *(volatile uint32_t *)A4_GL_BB, want = U[91];
    if (!bb) return;
    U[102]++;
    if (want > 2u) { U[103]++; return; }
    if (U[140] != 0xFFu && U[140] != want) U[141]++;
    U[140] = want;
    const volatile uint16_t *px = (const volatile uint16_t *)bb;
    for (uint32_t L = 0; L < 4u; L++) {
        if (!(U[93u + 2u * L] & 4u)) continue;                        /* on screen */
        const uint32_t sx = U[92u + 2u * L] & 0xFFFFu, sy = U[92u + 2u * L] >> 16;
        uint32_t cnt[4] = { 0, 0, 0, 0 };
        for (uint32_t dy = 0; dy < 3u; dy++)
            for (uint32_t dx = 0; dx < 3u; dx++) cnt[spc_cls(px[(sy + dy - 1u) * VP_W + sx + dx - 1u])]++;
        {   /* per facing bin b at [176 + 20 L + 4 b], over the square of its radius about the hub: renders, renders with
             * 4+ pixels of this render's frame, pixels of it, pixels of the other frames' colours */
            const int32_t rp = (int32_t)(U[93u + 2u * L] >> 16 & 0xFFu);
            int32_t x0 = (int32_t)sx - rp, x1 = (int32_t)sx + rp, y0 = (int32_t)sy - rp, y1 = (int32_t)sy + rp;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > VP_W - 1) x1 = VP_W - 1;
            if (y1 > VP_H - 1) y1 = VP_H - 1;
            uint32_t box[4] = { 0, 0, 0, 0 };
            for (int32_t y = y0; y <= y1; y++)
                for (int32_t x = x0; x <= x1; x++) box[spc_cls(px[(uint32_t)y * VP_W + (uint32_t)x])]++;
            volatile uint32_t *B = U + 176u + 20u * L + 4u * ((U[93u + 2u * L] >> 8) & 7u);
            B[0]++; if (box[want] >= 4u) B[1]++;
            B[2] += box[want]; B[3] += box[0] + box[1] + box[2] - box[want];
        }
        if (!(U[93u + 2u * L] & 1u)) continue;
        volatile uint32_t *R = U + 104u + 8u * L;
        R[0]++;
        if (cnt[want] >= 5u) {
            R[1]++;
            if ((R[5] & 0xFFu) != 0xFFu && (R[5] & 0xFFu) != want) R[4]++;
            R[5] = want | (U[93u + 2u * L] >> 1 & 1u) << 8;
        } else if (cnt[0] + cnt[1] + cnt[2] >= 5u) R[2]++;
        else R[3]++;
        R[6] = U[92u + 2u * L]; R[7] = px[sy * VP_W + sx];
    }
}
#endif
static void gcar_flush(volatile struct glr *s, uint32_t *gctx)
{
    volatile struct gcstate *c = GCAR;
#ifdef A4_CARPROBE
    {   /* bench (round 84, the owner's Dubai: no cars at the start): CRK1 [40] frames flushed, [41] of them with cars
         * taken this frame, [42] cars, [43] taken total; [44] car groups whose texture failed (total), [45] car groups
         * (total), [46] the texture cache's entries | those used this present << 16 (at the cars), [47] evictions */
        volatile uint32_t *C = crk_get();
        C[40]++;
        if (c->magic == GCAR_MAGIC && c->frame == s->frames && c->n) { C[41]++; C[42] = c->n; C[43] = c->taken; }
        C[47] = A4_PERF[PF_EVICT];
    }
#endif
    if (c->magic != GCAR_MAGIC || c->frame != s->frames || !c->n) return;
    const uint32_t n = c->n;
    int32_t F = (int32_t)c->it[0].F;
#ifdef A4_CARPROBE2
    {   /* bench (round 84, Dubai): CUT1's place, a ring of 16 flushes -- [0] frames, [1] cars, [2] F as taken, then up to
         * 7 cars: F, M[9], M[11] (view x, z), mesh ofs | ng << 24 */
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;
        if (U[0] != 0x31545543u) { U[1] = 0; U[0] = 0x31545543u; }
        volatile uint32_t *w = U + 2u + (U[1] & (CUT_N - 1u)) * CUT_W;
        w[0] = s->frames; w[1] = n; w[2] = (uint32_t)F;
        uint32_t j = 0;                             /* the nearest car (the largest view z) */
        for (uint32_t i = 1; i < n; i++) if (c->it[i].M[11] > c->it[j].M[11]) j = i;
        const volatile struct gcitem *it = &c->it[j];
        const struct gcmesh *me = (const struct gcmesh *)(uintptr_t)it->mesh;
#ifdef A4_CARPROBE3
        {   /* the nearest car's corners 0, 1, 2 and every 211th to 1,690: x | y << 16, z (18 words), its ofs, corners */
            static const uint16_t ix[9] = { 0, 1, 2, 211, 422, 633, 844, 1055, 1690 };
            const int16_t *r = (const int16_t *)(GOBJ_ARENA + 12u * me->ofs);
            const uint32_t nc = 3u * me->nf;
            for (uint32_t q = 0; q < 9u; q++) {
                const uint32_t c2 = ix[q] < nc ? ix[q] : nc - 1u;
                w[3 + 2 * q] = (uint16_t)r[6 * c2] | (uint32_t)(uint16_t)r[6 * c2 + 1] << 16;
                w[4 + 2 * q] = (uint32_t)(uint16_t)r[6 * c2 + 2];
            }
            w[21] = me->ofs; w[22] = nc;
        }
#else
        for (uint32_t k = 0; k < 12u; k++) w[3 + k] = (uint32_t)it->M[k];
        w[15] = me->ofs; w[16] = me->ng | (uint32_t)me->gm1[0] << 8 | (uint32_t)me->nf << 16;
        w[17] = me->gs[0] | (uint32_t)me->gc[0] << 16;
        {   const uint32_t *r = (const uint32_t *)(GOBJ_ARENA + 12u * me->ofs);
            w[18] = r[0]; w[19] = r[1]; w[20] = r[2]; }
        w[21] = j; w[22] = 0; w[23] = 0;
#endif
        U[1]++;
    }
#endif
    if (F < 1) F = 1;
    if (F > 16383) F = 16383;
    const int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int P[16], MV[16], TM[16];
    for (int i = 0; i < 16; i++) { P[i] = 0; MV[i] = 0; TM[i] = 0; }
    P[0] = (F << 17) / VP_W; P[5] = (F << 17) / VP_H;            /* the list's projection (mesh_draw) */
    P[8] = FX - (cx << 17) / VP_W; P[9] = (cy << 17) / VP_H - FX; P[11] = -FX;
    P[8] += (2 * PX_OFF_ALL) / VP_W; P[9] += (2 * PX_OFF_ALL) / VP_H;   /* the 2D projection's offset (PX_OFF) */
    P[14] = ZK * FX - ((ZK * FX) >> 6);
    gl_matrixmode(GL_PROJECTION); gl_loadmatrixx(P);
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_GEQUAL); gl_enable(GL_CULL_FACE); gl_depthmask(1);
#ifdef A4_CARNOCULL
    gl_disable(GL_CULL_FACE);                               /* bench (round 84, Dubai): the cars with both faces */
#endif
#ifdef A4_CARNODEPTH
    gl_depthfunc(GL_ALWAYS);                                /* bench (round 84, Dubai): the cars passing every depth test */
#endif
#ifdef A4_CARFLAT
    gl_disable(GL_TEXTURE_2D); gl_color4x(FX, 0, 0, FX);    /* bench (round 84, Dubai): the cars untextured, solid red */
#endif
    const uint16_t *m1map = (const uint16_t *)gctx[0x5c / 4];
    const uint16_t *m1tab = m1_table(gctx);
    TM[10] = FX; TM[15] = FX;
    int lw = -1, lh = -1; uint32_t lastid = 0xFFFFFFFFu, draws = 0;
    for (uint32_t i = 0; i < n; i++) {
        const volatile struct gcitem *it = &c->it[i];
        const struct gcmesh *me = (const struct gcmesh *)(uintptr_t)it->mesh;
        MV[0] = it->M[0] << 2; MV[1] = it->M[1] << 2; MV[2] = it->M[2] << 2;
        MV[4] = it->M[3] << 2; MV[5] = it->M[4] << 2; MV[6] = it->M[5] << 2;
        MV[8] = it->M[6] << 2; MV[9] = it->M[7] << 2; MV[10] = it->M[8] << 2;
        MV[12] = it->M[9] << 16; MV[13] = it->M[10] << 16; MV[14] = it->M[11] << 16; MV[15] = FX;
        gl_matrixmode(GL_MODELVIEW); gl_loadmatrixx(MV);
#ifdef A4_CARITEMTINT
        {   /* bench (round 89, the owner's Z1000: the tank over the rider's back): each car item untextured in its own
             * colour (item 0 red, 1 green, 2 yellow, 3 blue, 4 magenta, 5 cyan, 6 white, then again) -- which mesh
             * draws which pixel of a bike and its rider */
            const uint32_t q = (i % 7u) + 1u;
            gl_disable(GL_TEXTURE_2D);
            gl_color4x((q & 1u) ? FX : 0, (q & 2u) ? FX : 0, (q & 4u) ? FX : 0, FX);
        }
#endif
        gl_matrixmode(GL_TEXTURE); lw = -1; lh = -1;       /* the texture matrix reloaded under each car's */
        const uint32_t base = GOBJ_ARENA + 12u * me->ofs;
        gl_vertexptr(3, GL_SHORT, 12, (const void *)base);
        gl_texcoordptr(2, GL_SHORT, 12, (const void *)(base + 6u));
#ifdef A4_M1SKY
        const uint32_t skyd = m1s_will(me, m1map, m1tab);
#endif
        for (uint32_t k = 0; k < me->ng; k++) {
            uint32_t id; int wsh, hsh;
#ifdef A4_CARPROBE
            crk_get()[45]++;
            DARKPATH(3u);
            if (tri_tex(s, KIND_TEX, GC_M1(me, k), GC_GD(me, k), m1map, m1tab, &id, &wsh, &hsh) < 0) { crk_get()[44]++; continue; }
#elif defined(A4_M1SKY)
            DARKPATH(3u);
            if (tri_tex(s, KIND_TEX, M1S_VAR(me, k, skyd), GC_GD(me, k), m1map, m1tab, &id, &wsh, &hsh) < 0) continue;
#else
            DARKPATH(3u);
            if (tri_tex(s, KIND_TEX, GC_M1(me, k), GC_GD(me, k), m1map, m1tab, &id, &wsh, &hsh) < 0) continue;
#endif
            if (wsh != lw || hsh != lh) { lw = wsh; lh = hsh; TM[0] = 4096 >> lw; TM[5] = 4096 >> lh; gl_loadmatrixx(TM); }
            if (id != lastid) { lastid = id; gl_bindtex(GL_TEXTURE_2D, id & 0x0FFFFFFFu); }
#ifdef A4_SPINCEN
            if (me->gm1[k] & 2u) {   /* bench (round 89, the wheels): CRK1 [40] renders drawing an animated group, [41] of
                                      * them with another tyre frame than the last such render's, [42] the frame (the
                                      * group's live descriptor), [43] the last render counted, [44] calls of +1B084 with
                                      * +1A8 set in that render (A4_CARANIM's) | the most in one render << 16 */
#ifdef A4_WHEELDESC
                volatile uint32_t *C = (volatile uint32_t *)A4_GL_CUT + 60u - 40u;   /* in 'WDS1' at [60..65] */
#else
                volatile uint32_t *C = crk_get();
#endif
                const uint32_t d = GC_GD(me, k), fr = s->frames;
                if (C[43] != fr) { C[43] = fr; C[40]++; if (d != C[42]) C[41]++; C[42] = d; }
            }
#endif
#ifdef A4_ANIMTINT
            /* bench (round 89, the owner: "the wheels don't spin"): the tyres' animated groups (A4_CARANIM's) magenta,
             * untextured -- where the GPU shows them at all */
            if (me->gm1[k] & 2u) { gl_disable(GL_TEXTURE_2D); ANIM_COLOUR(me, k); }
            TYRE_GREEN(me, k)
            else { gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX); }
#endif
#ifdef A4_CARSTAGE
            {   /* bench (round 84, Dubai): the group's corners through the objects' staging, as gobj_flush draws */
                const uint32_t *src = (const uint32_t *)(base + 36u * me->gs[k]);
                for (uint32_t left = 3u * me->gc[k]; left; ) {
                    const uint32_t cn = left > GOBJ_SN ? GOBJ_SN : left;
                    uint32_t *dst = (uint32_t *)GOBJ_STAGE;
                    for (uint32_t q = 0; q < 3u * cn; q++) dst[q] = src[q];
                    gl_vertexptr(3, GL_SHORT, 12, (const void *)GOBJ_STAGE);
                    gl_texcoordptr(2, GL_SHORT, 12, (const void *)(GOBJ_STAGE + 6u));
                    gl_drawarrays(GL_TRIANGLES, 0, (int)cn);
                    src += 3u * cn; left -= cn;
                }
                draws++;
            }
#else
            gl_drawarrays(GL_TRIANGLES, 3 * (int)me->gs[k], 3 * (int)me->gc[k]); draws++;
#endif
        }
#ifdef A4_ANIMTINT
        gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);   /* bench: m1s_pass sets neither (the glass was tinted) */
#endif
#ifdef A4_M1SKY
        if (skyd) { m1s_pass(s, me, skyd, base, m1map); lastid = 0xFFFFFFFFu; draws++; }
#endif
#ifdef A4_SPINCHECK
        spc_note(s, it, me, F, cx, cy);
#endif
    }
#ifdef A4_CARPROBE
    {   uint32_t u = 0;
        for (uint32_t k = 0; k < s->ntex && k < NCACHE; k++) if (TX->lu[k] == s->frames) u++;
        crk_get()[46] = s->ntex | u << 16;                 /* the cache's entries, and those used this present */
    }
#endif
#ifdef A4_CARTRI
    {   /* bench (round 84, Dubai): a known triangle (x -300..300, y 0..300 in the car's own frame) through the nearest car's
         * modelview, from its own array in the scratch: shown, the matrices work and the cars' own corners are wrong */
        uint32_t j = 0;
        for (uint32_t i = 1; i < n; i++) if (c->it[i].M[11] > c->it[j].M[11]) j = i;
        const volatile struct gcitem *it = &c->it[j];
        MV[0] = it->M[0] << 2; MV[1] = it->M[1] << 2; MV[2] = it->M[2] << 2;
        MV[4] = it->M[3] << 2; MV[5] = it->M[4] << 2; MV[6] = it->M[5] << 2;
        MV[8] = it->M[6] << 2; MV[9] = it->M[7] << 2; MV[10] = it->M[8] << 2;
        MV[12] = it->M[9] << 16; MV[13] = it->M[10] << 16; MV[14] = it->M[11] << 16; MV[15] = FX;
        gl_matrixmode(GL_MODELVIEW); gl_loadmatrixx(MV);
        int16_t *t = (int16_t *)(uintptr_t)0x005BF000u;   /* A4_LINEREC's place: free in this build */
        t[0] = -300; t[1] = 0; t[2] = 0; t[3] = 0; t[4] = 0; t[5] = 0;
        t[6] = 300; t[7] = 0; t[8] = 0; t[9] = 0; t[10] = 0; t[11] = 0;
        t[12] = 0; t[13] = 300; t[14] = 0; t[15] = 0; t[16] = 0; t[17] = 0;
        gl_disable(GL_TEXTURE_2D); gl_disable(GL_CULL_FACE); gl_depthfunc(GL_ALWAYS); gl_color4x(0, 0, FX, FX);
        gl_vertexptr(3, GL_SHORT, 12, (const void *)t);
        gl_texcoordptr(2, GL_SHORT, 12, (const void *)(t + 3));
        gl_drawarrays(GL_TRIANGLES, 0, 3);
        gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX); gl_depthfunc(GL_GEQUAL);
    }
#endif
#if defined(A4_CARFLAT) || defined(A4_CARITEMTINT) || defined(A4_ANIMTINT)
    gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
#endif
#if defined(A4_CARPROBE2) && !defined(A4_CARPROBE3)
    {   volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT;   /* the GL error after the cars' draws, and their count */
        volatile uint32_t *w = U + 2u + ((U[1] - 1u) & (CUT_N - 1u)) * CUT_W;
        w[22] = gl_geterror(); w[23] = draws; }
#endif
#ifdef A4_FLUSHPROBE
    fp_ev(2u, n | draws << 8);
#endif
    c->draws += draws; c->frames_drawn++;
    for (uint32_t i = 0; i < n; i++) rows_extend(s, c->it[i].box);   /* round 78: their rows composited */
    MESH->active = 1;                                       /* the table's classes depth-test against them */
    gl_loadidentity();                                       /* the texture matrix */
    gl_matrixmode(GL_MODELVIEW); gl_loadidentity();
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(PX_OFF_ALL, VP_W*FX + PX_OFF_ALL, VP_H*FX - PX_OFF_ALL, -PX_OFF_ALL, -FX, FX);
    gl_matrixmode(GL_MODELVIEW);
    gl_depthfunc(GL_GEQUAL);
    gl_disable(GL_CULL_FACE); gl_disable(GL_DEPTH_TEST);
}
#endif
#ifdef A4_COVREDRAW
#if !(defined(A4_GPUOBJ) && defined(A4_GPUCAR) && defined(A4_MESH) && defined(A4_BBCELL) && defined(A4_LEAN) && defined(A4_HPERSP)) || defined(A4_DEFER)
#error "A4_COVREDRAW redraws the GPU's objects and cars over the table's elements (A4_GPUOBJ, A4_GPUCAR, A4_MESH, A4_BBCELL, A4_LEAN, A4_HPERSP; not A4_DEFER)"
#endif
_Static_assert(GOBJ_NI <= 192u && GCAR_NI <= 32u, "the pending sets' bits");
/* round 78: does a box meet the pending items' box */
#ifdef A4_SHADSPAN
static int shs_hits(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
#ifndef A4_SHADLATE
static void shs_exclude(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
#endif
#endif
static PROF_NI int cvr_hits(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const volatile struct cvr *v = CVR;
#ifdef A4_SHADSPAN
    if (shs_hits(x0, y0, x1, y1)) return 1;          /* round 89: the deferred shadow's cars, pending too */
#endif
    return v->pend && !(x1 < v->r[0] || x0 > v->r[2] || y1 < v->r[1] || y0 > v->r[3]);
}
static void cvr_box(const volatile int16_t *b)
{
    volatile struct cvr *v = CVR;
    if (!v->pend) { v->r[0] = b[0]; v->r[1] = b[1]; v->r[2] = b[2]; v->r[3] = b[3]; v->pend = 1; return; }
    if (b[0] < v->r[0]) v->r[0] = b[0];
    if (b[1] < v->r[1]) v->r[1] = b[1];
    if (b[2] > v->r[2]) v->r[2] = b[2];
    if (b[3] > v->r[3]) v->r[3] = b[3];
}
#ifdef A4_SHADBATCH
/* Round 84: the player's shadow in batches (MBX.md round 84). +2732E draws the shadow mesh a face at a time; its insert
 * (`bl +349B0` at +27402) is a BLX to a4_shadow_insert, which keeps a face it can take in SHB's list by its bucket and
 * sends only the bucket's first (its trigger) to the table. At the trigger's draw (shb_draw) the bucket's faces go through
 * lean_tail_cv in the order the table would have sent them, and cvr_add looks only at the GPU items that can meet the
 * bucket (shb_cvr_add): the same triangles, flags and pending items, without the table's walk, the face draw, its
 * projections, draw_primitive and the hook for each face. State at 0x5BA000 (A4_LINEREC's place, not in the phone
 * build). */
#if !defined(A4_MESH) || !defined(A4_TAKE2) || !defined(A4_LEAN) || !defined(A4_CLIPG) || !defined(A4_TAKESHADOW) \
    || defined(A4_LINEREC) || defined(A4_DEFER) || defined(A4_DUALCAP)
#error "A4_SHADBATCH: the lean path's mesh frame (A4_MESH, A4_TAKE2, A4_LEAN, A4_CLIPG, A4_TAKESHADOW, A4_COVREDRAW), its state where A4_LINEREC keeps its ring"
#endif
#if defined(A4_CARPROBE) && (defined(A4_SHADPROBE) || defined(A4_SHADCOUNT) || defined(A4_SHADCHECK) || defined(A4_WRAPPROBE) || defined(A4_MASKCHECK) || defined(A4_MSKIP_ALT))
#error "A4_CARPROBE counts in CRK1 [40..47], which that uses"
#endif
#if defined(A4_SHADPROBE) && (defined(A4_SHADCOUNT) || defined(A4_SHADCHECK) || defined(A4_WRAPPROBE) || defined(A4_MASKCHECK) || defined(A4_MSKIP_ALT))
#error "A4_SHADPROBE counts in CRK1 [40..47], which that uses"
#endif
#if defined(A4_SHADCOUNT) && (defined(A4_SHADCHECK) || defined(A4_WRAPPROBE) || defined(A4_MASKCHECK) || defined(A4_MSKIP_ALT))
#error "A4_SHADCOUNT counts in CRK1 [40..43], which that uses"
#endif
#if defined(A4_SHADCHECK) && (defined(A4_WRAPPROBE) || defined(A4_MASKCHECK) || defined(A4_MSKIP_ALT))
#error "A4_SHADCHECK counts in CRK1 [40..47], which that uses"
#endif
#define A4_GL_SHB 0x005BA000u
#define SHB_MAGIC 0x31424853u      /* 'SHB1' */
#define SHB_NG 64u                  /* buckets a frame */
#define SHB_NF 512u                 /* faces a frame */
#define SHB_END 0xFFFFu
struct shbg { uint32_t trig; int32_t b; uint16_t head, n; int16_t box[4]; };   /* trig: 0 once drawn; box: the union */
struct shbf { uint32_t face, xy[3]; int32_t w[3]; uint32_t next; };            /* xy: x | y << 16, whole pixels */
struct shb {
    uint32_t magic, frame, n, ng, last;
    uint32_t cand, cb, nco, ncc;    /* the candidate scan: on, its bucket, its objects and cars (by index, in order) */
    uint8_t co[GOBJ_NI], cc[GCAR_NI];
    uint32_t fset, fno, fnc;        /* the frame's candidates (every bucket's, found once): made, objects, cars */
    int32_t bmax; int16_t ubox[4];  /* the deepest bucket kept and the union of every face's box, this frame */
    uint8_t fo[GOBJ_NI], fc[GCAR_NI];
    uint8_t gmap[64];               /* a bucket's group + 1 by b & 63 (0: none; a clash falls back to the scan) */
#ifdef A4_SHADPROBE
    uint32_t pgctx;                 /* bench: the context the insert projected with */
#endif
#ifdef A4_SHADSPAN
    uint32_t sdef[2];               /* round 89: the buckets left to shs_draw (bit = group index) */
    uint32_t scars; int16_t sbox[4];   /* the cars the shadow's faces meet, and their boxes' union */
    uint32_t nex; int16_t ex[32][4];   /* the sprites drawn over those cars: their quads, kept out of the shadow */
#endif
#ifdef A4_SHADSPANVIS
    uint32_t vframe, vpx; int16_t vbox[4];   /* bench: the frame drawn solid, its map's pixels and box */
#endif
#ifdef A4_SHADLATE
    uint32_t lgi;                   /* r91j: the frame's group of faces the insert left to the table (shs_take_face) */
    uint32_t pframe; int16_t pbox[4];  /* the last frame drawn and its box (kept across frames: shl_wants) */
#endif
    struct shbg g[SHB_NG];
    struct shbf f[SHB_NF];
};
#define SHB ((struct shb *)A4_GL_SHB)
_Static_assert(A4_GL_SHB + sizeof(struct shb) <= 0x005C0280u, "the shadow batch's state past A4_LINEREC's place");
_Static_assert(GOBJ_NI <= 256u && GCAR_NI <= 256u, "candidate indices in a byte");
_Static_assert(__builtin_offsetof(struct shb, gmap) % 4u == 0u, "the bucket map cleared a word at a time");
/* the bucket's candidates: the items cvr_add would test, by its own tests, whose box meets u (the union of the bucket's
 * faces' boxes) -- every item that meets one of the faces, as each face's box lies in u */
static PROF_NI void shb_cand(volatile struct glr *s, int32_t b, const int16_t *u)
{
    struct shb *h = SHB;
    const volatile struct gstate *g = GOBJ;
    const volatile struct gcstate *c = GCAR;
    if (!h->fset) {     /* the frame's first: cvr_add's tests against the deepest bucket and the union of every box */
        uint32_t no = 0, nc = 0;
        const int32_t bm = h->bmax;
        const int16_t *v = h->ubox;
        if (g->magic == GOBJ_MAGIC && g->frame == s->frames && g->drawn)
            for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++) {
                const volatile struct gitem *it = &g->it[i];
                if ((int32_t)it->qn >= bm || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
                if (it->box[2] < v[0] || it->box[0] > v[2] || it->box[3] < v[1] || it->box[1] > v[3]) continue;
                h->fo[no++] = (uint8_t)i;
            }
        if (c->magic == GCAR_MAGIC && c->frame == s->frames)
            for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
                const volatile struct gcitem *it = &c->it[i];
                if ((int32_t)it->qn >= bm || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
                if (it->box[2] < v[0] || it->box[0] > v[2] || it->box[3] < v[1] || it->box[1] > v[3]) continue;
                h->fc[nc++] = (uint8_t)i;
            }
        h->fno = no; h->fnc = nc; h->fset = 1;
    }
    uint32_t no = 0, nc = 0;    /* the bucket's, from the frame's (b <= bmax, u inside ubox: a subset of the same tests) */
    for (uint32_t k = 0; k < h->fno; k++) {
        const uint32_t i = h->fo[k];
        const volatile struct gitem *it = &g->it[i];
        if ((int32_t)it->qn >= b) continue;
        if (it->box[2] < u[0] || it->box[0] > u[2] || it->box[3] < u[1] || it->box[1] > u[3]) continue;
        h->co[no++] = (uint8_t)i;
    }
    for (uint32_t k = 0; k < h->fnc; k++) {
        const uint32_t i = h->fc[k];
        const volatile struct gcitem *it = &c->it[i];
        if ((int32_t)it->qn >= b) continue;
        if (it->box[2] < u[0] || it->box[0] > u[2] || it->box[3] < u[1] || it->box[1] > u[3]) continue;
        h->cc[nc++] = (uint8_t)i;
    }
    h->nco = no; h->ncc = nc; h->cb = (uint32_t)b; h->cand = 1;
}
/* cvr_add over the candidates only: the same items pending, in the same order */
static int shb_cvr_add(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const struct shb *h = SHB;
    volatile struct cvr *v = CVR;
    int got = 0;
    for (uint32_t k = 0; k < h->nco; k++) {
        const uint32_t i = h->co[k];
        const volatile struct gitem *it = &GOBJ->it[i];
        if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
        if (!(v->ob[i >> 5] & (1u << (i & 31u)))) { v->ob[i >> 5] |= 1u << (i & 31u); cvr_box(it->box); }
        got++;
    }
    for (uint32_t k = 0; k < h->ncc; k++) {
        const uint32_t i = h->cc[k];
        const volatile struct gcitem *it = &GCAR->it[i];
        if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
        if (!(v->cb & (1u << i))) { v->cb |= 1u << i; cvr_box(it->box); }
        got++;
    }
    return got;
}
#endif
/* the GPU items this frame whose screen box meets [x0, x1] x [y0, y1] and whose nearest bucket is nearer than b (the
 * tile grid's own test, gobj_grid): pending, to be drawn again; their number */
static PROF_NI int cvr_add(int32_t b, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
#ifdef A4_SHADBATCH
    if (SHB->cand && SHB->magic == SHB_MAGIC && b == (int32_t)SHB->cb) return shb_cvr_add(x0, y0, x1, y1);   /* round 84: in a shadow bucket */
#endif
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile struct cvr *v = CVR;
    int got = 0;
    const volatile struct gstate *g = GOBJ;
    if (g->magic == GOBJ_MAGIC && g->frame == s->frames && g->drawn)
        for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++) {
            const volatile struct gitem *it = &g->it[i];
            if ((int32_t)it->qn >= b || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
            if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
            if (!(v->ob[i >> 5] & (1u << (i & 31u)))) { v->ob[i >> 5] |= 1u << (i & 31u); cvr_box(it->box); }
            got++;
        }
    const volatile struct gcstate *c = GCAR;
    if (c->magic == GCAR_MAGIC && c->frame == s->frames)
        for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
            const volatile struct gcitem *it = &c->it[i];
            if ((int32_t)it->qn >= b || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
            if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
            if (!(v->cb & (1u << i))) { v->cb |= 1u << i; cvr_box(it->box); }
            got++;
        }
    return got;
}
/* the pending items drawn again, as gobj_flush / gcar_flush draw them, with the usual test (GEQUAL) and no depth
 * writes: each pixel of theirs nearer than the buffer lands -- over the elements drawn since, where they are in
 * front; where something nearer than the item was drawn and wrote depth (the road, a flagged element), it stays */
#ifdef A4_CVRGREATER
/* Round 89 (phone round r91k: Paris's chevron rail before THE BANKS cut at a moving point, the wall behind it showing).
 * An item is pending from the moment something makes it so -- a sprite cell over it (cvr_cells), a shadow face only
 * GPU items cover -- and an element the table drew over it before that moment wrote no depth (an untested one at
 * window depth 1, a tested one that does not write), so the buffer there still held the item's own depth and the
 * redraw's GEQUAL repainted the item over the element: the rail's boards erased wherever the wall behind them had
 * been made pending, by whichever sprites met it that frame. The cover redraw tests GREATER: an item lands only where
 * something farther than it wrote its depth (a flagged sprite or shadow -- what the redraw is for), never over its
 * own depth again, so what lies on it unwritten stays. The span shadow's cars (shs_draw) keep GEQUAL: there the
 * shadow over a car wrote nothing and the car must land on its own depth. */
static void cvr_redraw_f(volatile struct glr *s, uint32_t zfunc)
#else
static void cvr_redraw(volatile struct glr *s)
#endif
{
    volatile struct cvr *v = CVR;
    if (!v->pend) return;
    uint32_t *gctx = (uint32_t *)(uintptr_t)MESH->gctx;
    const volatile struct gstate *g = GOBJ;
    const volatile struct gcstate *c = GCAR;
    if (!gctx) { v->pend = 0; return; }
    const int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    const uint16_t *m1map = (const uint16_t *)gctx[0x5c / 4];
    const uint16_t *m1tab = m1_table(gctx);
    int P[16], MV[16], TM[16];
    int32_t F = 1;
    if (g->magic == GOBJ_MAGIC && g->frame == s->frames) F = (int32_t)g->F;
    else if (c->magic == GCAR_MAGIC && c->frame == s->frames && c->n) F = (int32_t)c->it[0].F;
    if (F < 1) F = 1;
    if (F > 16383) F = 16383;
    for (int i = 0; i < 16; i++) { P[i] = 0; MV[i] = 0; TM[i] = 0; }
    P[0] = (F << 17) / VP_W; P[5] = (F << 17) / VP_H;            /* gobj_flush's projection */
    P[8] = FX - (cx << 17) / VP_W; P[9] = (cy << 17) / VP_H - FX; P[11] = -FX;
    P[8] += (2 * PX_OFF_ALL) / VP_W; P[9] += (2 * PX_OFF_ALL) / VP_H;
    P[14] = ZK * FX - ((ZK * FX) >> 6);
    gl_matrixmode(GL_PROJECTION); gl_loadmatrixx(P);
    /* round 78b: with depth writes, as the first draw -- without them every fragment of an item nearer than a flagged
     * element's depth passed in group order, and a car's wheel wells painted over its body (the owner's black boxes
     * at the finish, where a shadow under the car had written the ground's depth inside its outline) */
#ifdef A4_CVRGREATER
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(zfunc); gl_enable(GL_CULL_FACE); gl_depthmask(1);
#else
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_GEQUAL); gl_enable(GL_CULL_FACE); gl_depthmask(1);
#endif
    TM[10] = FX; TM[15] = FX;
    uint32_t draws = 0, odraws = 0, lastid = 0xFFFFFFFFu;
    int lw, lh;
    if (g->magic == GOBJ_MAGIC && g->frame == s->frames) {          /* the objects: one modelview, offsets per item */
        MV[0] = g->R[0] << 2; MV[1] = g->R[1] << 2; MV[2] = g->R[2] << 2;
        MV[4] = g->R[3] << 2; MV[5] = g->R[4] << 2; MV[6] = g->R[5] << 2;
        MV[8] = g->R[6] << 2; MV[9] = g->R[7] << 2; MV[10] = g->R[8] << 2;
        MV[12] = g->T[0] << 16; MV[13] = g->T[1] << 16; MV[14] = g->T[2] << 16; MV[15] = FX;
        gl_matrixmode(GL_MODELVIEW); gl_loadmatrixx(MV);
        gl_matrixmode(GL_TEXTURE); lw = -1; lh = -1;
        gl_vertexptr(3, GL_SHORT, 12, (const void *)GOBJ_STAGE);
        gl_texcoordptr(2, GL_SHORT, 12, (const void *)(GOBJ_STAGE + 6u));
#ifdef A4_CVRTINTOBJ
        gl_disable(GL_TEXTURE_2D); gl_color4x(FX, 0, FX, FX);   /* bench (round 89, r91k): the redrawn objects magenta */
#endif
        for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++) {
            if (!(v->ob[i >> 5] & (1u << (i & 31u)))) continue;
            const volatile struct gitem *it = &g->it[i];
            const struct gmesh *me = (const struct gmesh *)(uintptr_t)it->mesh;
            const uint32_t dxx = (uint32_t)it->d[0], dyy = (uint32_t)it->d[1] << 16, dzz = (uint32_t)it->d[2];
            for (uint32_t k = 0; k < me->ng; k++) {
                uint32_t id; int wsh, hsh;
                DARKPATH(4u);
                if (tri_tex(s, KIND_TEX, 0, GO32(it->textab + 4u * me->gt[k]), m1map, m1tab, &id, &wsh, &hsh) < 0) continue;
                if (wsh != lw || hsh != lh) { lw = wsh; lh = hsh; TM[0] = 4096 >> lw; TM[5] = 4096 >> lh; gl_loadmatrixx(TM); }
                if (id != lastid) { lastid = id; gl_bindtex(GL_TEXTURE_2D, id & 0x0FFFFFFFu); }
                const uint32_t *src = (const uint32_t *)(GOBJ_ARENA + 12u * (me->ofs + 3u * me->gs[k]));
                for (uint32_t left = 3u * me->gc[k]; left; ) {
                    uint32_t cn = left > GOBJ_SN ? GOBJ_SN : left;
                    uint32_t *dst = (uint32_t *)GOBJ_STAGE;
                    for (uint32_t q = 0; q < cn; q++, src += 3, dst += 3) {   /* x y, z u, v -: offset x, y, z */
                        const uint32_t w0 = src[0], w1 = src[1];
                        dst[0] = ((w0 + dxx) & 0xFFFFu) | ((w0 + dyy) & 0xFFFF0000u);
                        dst[1] = ((w1 + dzz) & 0xFFFFu) | (w1 & 0xFFFF0000u);
                        dst[2] = src[2];
                    }
                    gl_drawarrays(GL_TRIANGLES, 0, (int)cn); draws++; odraws++;
                    left -= cn;
                }
            }
        }
#ifdef A4_CVRTINTOBJ
        gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
#endif
    }
    if (c->magic == GCAR_MAGIC && c->frame == s->frames)            /* the cars: a modelview each */
        for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
            if (!(v->cb & (1u << i))) continue;
#ifdef A4_FLARECEN4
            fl4_drawn(s, i);
#endif
            const volatile struct gcitem *it = &c->it[i];
            const struct gcmesh *me = (const struct gcmesh *)(uintptr_t)it->mesh;
            MV[0] = it->M[0] << 2; MV[1] = it->M[1] << 2; MV[2] = it->M[2] << 2;
            MV[4] = it->M[3] << 2; MV[5] = it->M[4] << 2; MV[6] = it->M[5] << 2;
            MV[8] = it->M[6] << 2; MV[9] = it->M[7] << 2; MV[10] = it->M[8] << 2;
            MV[12] = it->M[9] << 16; MV[13] = it->M[10] << 16; MV[14] = it->M[11] << 16; MV[15] = FX;
            gl_matrixmode(GL_MODELVIEW); gl_loadmatrixx(MV);
            gl_matrixmode(GL_TEXTURE); lw = -1; lh = -1;
            const uint32_t base = GOBJ_ARENA + 12u * me->ofs;
            gl_vertexptr(3, GL_SHORT, 12, (const void *)base);
            gl_texcoordptr(2, GL_SHORT, 12, (const void *)(base + 6u));
#ifdef A4_CVRTINT
            gl_disable(GL_TEXTURE_2D); gl_color4x(FX, 0, FX, FX);   /* bench (round 89): the redrawn car magenta */
#endif
#ifdef A4_M1SKY
            const uint32_t skyd = m1s_will(me, m1map, m1tab);
#endif
            for (uint32_t k = 0; k < me->ng; k++) {
                uint32_t id; int wsh, hsh;
#ifdef A4_M1SKY
                DARKPATH(5u);
                if (tri_tex(s, KIND_TEX, M1S_VAR(me, k, skyd), GC_GD(me, k), m1map, m1tab, &id, &wsh, &hsh) < 0) continue;
#else
                DARKPATH(5u);
                if (tri_tex(s, KIND_TEX, GC_M1(me, k), GC_GD(me, k), m1map, m1tab, &id, &wsh, &hsh) < 0) continue;
#endif
                if (wsh != lw || hsh != lh) { lw = wsh; lh = hsh; TM[0] = 4096 >> lw; TM[5] = 4096 >> lh; gl_loadmatrixx(TM); }
                if (id != lastid) { lastid = id; gl_bindtex(GL_TEXTURE_2D, id & 0x0FFFFFFFu); }
#ifdef A4_ANIMTINT
                if (me->gm1[k] & 2u) { gl_disable(GL_TEXTURE_2D); ANIM_COLOUR(me, k); }   /* bench: as gcar_flush's */
                TYRE_GREEN(me, k)
                else { gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX); }
#endif
                gl_drawarrays(GL_TRIANGLES, 3 * (int)me->gs[k], 3 * (int)me->gc[k]); draws++;
            }
#ifdef A4_ANIMTINT
            gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);   /* bench: m1s_pass sets neither */
#endif
#ifdef A4_M1SKY
            if (skyd) { m1s_pass(s, me, skyd, base, m1map); lastid = 0xFFFFFFFFu; draws++; }
#endif
        }
#if defined(A4_CVRTINT) || defined(A4_ANIMTINT)
    gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
#endif
    v->k[4]++; v->k[5] += draws; v->k[7] += odraws;   /* k[7]: the objects' share (round 78b) */
    for (uint32_t j = 0; j < 6u; j++) v->ob[j] = 0;
    v->cb = 0; v->pend = 0;
    gl_loadidentity();                                       /* the texture matrix */
    gl_matrixmode(GL_MODELVIEW); gl_loadidentity();
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(PX_OFF_ALL, VP_W*FX + PX_OFF_ALL, VP_H*FX - PX_OFF_ALL, -PX_OFF_ALL, -FX, FX);              /* bring-up's */
    gl_matrixmode(GL_MODELVIEW);
    gl_depthfunc(GL_GEQUAL); gl_depthmask(1);                /* as kind_leave leaves a mesh frame */
    gl_disable(GL_CULL_FACE); gl_disable(GL_DEPTH_TEST);
}
#ifdef A4_CVRGREATER
#ifdef A4_CVRAB
/* bench (round 89, r91k): GREATER and GEQUAL in turn, 64 frames each (a4_gl_flush marks which: green, red) */
#define cvr_redraw(s) cvr_redraw_f((s), (((s)->frames >> 6) & 1u) ? GL_GREATER : GL_GEQUAL)
#else
#define cvr_redraw(s) cvr_redraw_f((s), GL_GREATER)
#endif
#endif
#if defined(A4_CVRAB) && !defined(A4_CVRGREATER)
#error "A4_CVRAB alternates A4_CVRGREATER's test"
#endif
#if defined(A4_SHLAB) && (!defined(A4_SHADLATE) || defined(A4_CVRAB))
#error "A4_SHLAB alternates A4_SHADLATE's hold-back, alone"
#endif
/* the batch so far, then the redraw: before an element the redraw must not cover */
static void cvr_flush(volatile struct glr *s)
{
    if (s->bfill) { uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0; }
    s->bfill = 0;
    cvr_redraw(s);
}
#endif
#ifdef A4_SHADBATCH
/* A shadow face +2732E inserts (cam, face: +349B0's arguments) into the frame's list: 1 = kept, the table never sees it;
 * 0 = to the table (refused, or its bucket's trigger). Taken: TFace's vtable and flags 0x20 exactly (+31246 sends it to
 * +34798, the plain face draw: draw_primitive's flags are face[1]); each corner flagged neither near nor out of range by
 * +344F6 (v[9] 0x10, 0x20: the latter leaves x y stale), at z <= -ZK, in int16, inside the CLIPG band and not where the
 * projection wraps (as mesh_take: lean_tail neither cuts nor re-projects such a face). Its corners projected as +51E44
 * does (mesh_scr_i), or read back where this frame projected them already (v[2] != 0: +34798's own memo, cleared by
 * +344F6), and written as +51E44 writes them. Its bucket is the table's: +3121E's key, the deepest -z, >> 3 (flags 0x20:
 * no nudge); 4096 and up the table drops, so it goes there. The mode is the window's (A4_PERF), as mesh_take's. */
static PROF_NI int shb_take(uint32_t *cam, uint32_t *face)
{
    const struct glr *s = (const struct glr *)A4_GL_SCRATCH;
    struct shb *h = SHB;
    if ((A4_PERF[PF_MODE] & (AB_MESH | AB_LEAN | AB_DEFER)) != (AB_MESH | AB_LEAN)
        || s->up != A4_GL_MAGIC || !s->zbits || !s->abits) return 0;
    const uint32_t frames = s->frames;
    if (h->magic != SHB_MAGIC || h->frame != frames) {      /* the frame's first: the last frame's buckets never drawn lost */
        if (h->magic == SHB_MAGIC) {
            uint32_t lost = 0;
            for (uint32_t k = 0; k < h->ng && k < SHB_NG; k++) if (h->g[k].trig) lost++;
            if (lost) crk_get()[51] += lost;
        }
        h->magic = SHB_MAGIC; h->frame = frames; h->n = 0; h->ng = 0; h->last = 0; h->cand = 0;
        h->fset = 0; h->bmax = -1;
#ifdef A4_SHADSPAN
        h->sdef[0] = 0; h->sdef[1] = 0; h->scars = 0; h->nex = 0;
        h->sbox[0] = 0x7FFF; h->sbox[1] = 0x7FFF; h->sbox[2] = -0x7FFF; h->sbox[3] = -0x7FFF;
#endif
#ifdef A4_SHADLATE
        h->lgi = 0xFFFFFFFFu;
#endif
        for (uint32_t k = 0; k < 16u; k++) ((uint32_t *)(void *)h->gmap)[k] = 0;
    }
    if (face[0] != (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt || face[1] != 0x20u) return 0;
    {   /* round 84 (the owner's crash at the next race): a race frame only -- the list begun this frame under this
         * camera and not yet drawn (mesh_take has read the context it projects with, in this frame); the garage's and
         * the results' cars (shpr84: faces offered with no list) go to the table as before round 84 */
        const struct mesh *mm = (const struct mesh *)A4_GL_MESH;
        if (mm->frame != frames || mm->cam != (uint32_t)(uintptr_t)cam || mm->drawn) return 0;
    }
#ifdef A4_SHADPROBE
    {   /* bench (round 84, the owner's crash at the next race): CRK1 [40] shadow faces offered, [41] of them with no list
         * started this frame, [42] with the list under another cam, [46] frames offered any; [47] the last such frame */
        const struct mesh *mm = (const struct mesh *)A4_GL_MESH;
        volatile uint32_t *C = crk_get();
        C[40]++;
        if (mm->frame != frames) C[41]++;
        else if (mm->cam != (uint32_t)(uintptr_t)cam) C[42]++;
        if (C[47] != frames) { C[46]++; C[47] = frames; }
        h->pgctx = ((const struct mesh *)A4_GL_MESH)->gctx;
    }
#endif
    const uint32_t *gctx = (const uint32_t *)((const struct mesh *)A4_GL_MESH)->gctx;
    const int32_t F = (int32_t)cam[1];
    const uint32_t n = h->n;
    if (!gctx || F < 1 || n >= SHB_NF) return 0;
    const int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int32_t *vv[3] = { (int32_t *)face[3], (int32_t *)face[6], (int32_t *)face[9] };
    int32_t sx[3], sy[3], w[3], wm = 0;
    for (int i = 0; i < 3; i++) {
        const int32_t *p = vv[i];
        const int32_t x = p[3], y = p[4], z = p[5];
        if (((uint32_t)p[9] & 0x30u) || z > -ZK || !MESH_FITS(x) || !MESH_FITS(y) || !MESH_FITS(z)) return 0;
#ifndef A4_SHADCHECK
        if (p[2]) {                                 /* projected this frame (by an earlier face here) */
            if (p[2] != -z) return 0;
            sx[i] = p[0]; sy[i] = p[1];
        } else
#endif
            mesh_scr_i(gctx, F, cx, cy, x, y, z, &sx[i], &sy[i]);
        w[i] = -z;
        if (sx[i] < -CLIPG || sx[i] > VP_W + CLIPG || sy[i] < -CLIPG || sy[i] > VP_H + CLIPG) return 0;
        /* where mesh_scr_i can wrap (round 82f) -- not with |x|, |y| < -z and F < 30,000: the offset F x / -z is then under
         * F px, and the 32-bit product under 2^31 with RT2's error to spare (the band test above already decided) */
        if (-z < F + (F >> 4) && !(F < 30000 && x > z && x < -z && y > z && y < -z)
            && clip_beyond_v(F, cx, cy, x, y, -z)) return 0;
        if (w[i] > wm) wm = w[i];
    }
    const int32_t b = wm >> 3;
    if (b >= 4096) return 0;
    uint32_t gi = h->last;
    if (gi >= h->ng || h->g[gi].b != b) {
        const uint32_t m = h->gmap[b & 63];
        if (m && h->g[m - 1u].b == b) gi = m - 1u;
        else for (gi = 0; gi < h->ng && h->g[gi].b != b; gi++) ;
    }
    int32_t xlo, xhi, ylo, yhi;
    ext3(sx[0], sx[1], sx[2], &xlo, &xhi); ext3(sy[0], sy[1], sy[2], &ylo, &yhi);
    int trig = 0;
    struct shbg *g = &h->g[gi];
    if (gi == h->ng) {                              /* the bucket's first face: its trigger, to the table */
        if (gi >= SHB_NG) return 0;
        g->trig = (uint32_t)(uintptr_t)face; g->b = b; g->head = SHB_END; g->n = 0;
        g->box[0] = (int16_t)xlo; g->box[1] = (int16_t)ylo; g->box[2] = (int16_t)xhi; g->box[3] = (int16_t)yhi;
        h->ng = gi + 1;
        if (!h->gmap[b & 63]) h->gmap[b & 63] = (uint8_t)(gi + 1u);
        trig = 1;
    } else {
        if (!g->trig) return 0;                     /* drawn already (a second walk this frame): the table, as before */
        if (xlo < g->box[0]) g->box[0] = (int16_t)xlo;
        if (ylo < g->box[1]) g->box[1] = (int16_t)ylo;
        if (xhi > g->box[2]) g->box[2] = (int16_t)xhi;
        if (yhi > g->box[3]) g->box[3] = (int16_t)yhi;
    }
    h->last = gi;
    if (b > h->bmax) h->bmax = b;
    if (!h->n) { h->ubox[0] = (int16_t)xlo; h->ubox[1] = (int16_t)ylo; h->ubox[2] = (int16_t)xhi; h->ubox[3] = (int16_t)yhi; }
    else {
        if (xlo < h->ubox[0]) h->ubox[0] = (int16_t)xlo;
        if (ylo < h->ubox[1]) h->ubox[1] = (int16_t)ylo;
        if (xhi > h->ubox[2]) h->ubox[2] = (int16_t)xhi;
        if (yhi > h->ubox[3]) h->ubox[3] = (int16_t)yhi;
    }
    struct shbf *f = &h->f[n];
    f->face = (uint32_t)(uintptr_t)face;
    for (int i = 0; i < 3; i++) {
        f->xy[i] = (uint32_t)(uint16_t)sx[i] | ((uint32_t)(uint16_t)sy[i] << 16);
        f->w[i] = w[i];
#ifndef A4_SHADCHECK
        if (!vv[i][2]) { vv[i][0] = sx[i]; vv[i][1] = sy[i]; vv[i][2] = w[i]; }   /* as +51E44 writes them */
#endif
    }
    f->next = g->head; g->head = (uint16_t)n; g->n++;   /* the table's order: the last inserted drawn first */
    h->n = n + 1;
    crk_get()[50]++;
#ifdef A4_SHADCHECK
    (void)trig;
    return 0;                                       /* bench: every face to the table as well; shb_check compares */
#else
    return trig ? 0 : 1;
#endif
}
/* +27402's BLX (r0 = cam, r1 = face, as the bl to +349B0 had them); returns to +27406 */
void a4_shadow_insert(uint32_t *cam, uint32_t *face)
{
#ifdef A4_SHADCOUNT
    {   /* bench (round 84): CRK1 [40] calls, [41] not TFace / flags 0x20, [42] a corner flagged near or out of range,
         * [43] the distinct meshes' faces this frame (cam changes, or face pointers far apart: [44] mesh starts) */
        volatile uint32_t *C = crk_get();
        C[40]++;
        if (face[0] != (uint32_t)(uintptr_t)&a4_tfvt + (uint32_t)a4_tfvt || face[1] != 0x20u) C[41]++;
        else {
            const int32_t *p0 = (const int32_t *)face[3], *p1 = (const int32_t *)face[6], *p2 = (const int32_t *)face[9];
            if (((uint32_t)p0[9] | (uint32_t)p1[9] | (uint32_t)p2[9]) & 0x30u) C[42]++;
            else if (p0[5] > -ZK || p1[5] > -ZK || p2[5] > -ZK) C[43]++;
        }
    }
#endif
    if (shb_take(cam, face)) return;
    ((void (*)(uint32_t *, uint32_t *))((uint32_t)(uintptr_t)&a4_otins + (uint32_t)a4_otins))(cam, face);
}
#ifndef A4_SHADCHECK
#if defined(A4_SHADFAST) && !(defined(A4_MESH) && defined(A4_COVREDRAW) && !defined(MESH_TRIALL) && defined(A4_LEAN))
#error "A4_SHADFAST is written for the lean path with A4_MESH and A4_COVREDRAW"
#endif
#if defined(A4_RESTTIME) && (!defined(A4_DROPHOLD) || !defined(A4_SHADFAST) || defined(A4_DEDUPCEN) || defined(A4_M1WHERE))
#error "A4_RESTTIME times the framework's post (A4_DROPHOLD's hook) and the shadow path's flushes (A4_SHADFAST), in CRK1 [12..19] [61]"
#endif
#if defined(A4_SHADFASTCHECK) && (!defined(A4_SHADFAST) || defined(A4_OBJWHY) || defined(A4_BLENDCEN) || defined(A4_NGWHY) \
    || defined(A4_DEDUPCEN) || defined(A4_M1WHERE))
#error "A4_SHADFASTCHECK checks A4_SHADFAST and counts in CRK1 [40..43]"
#endif
#if defined(A4_SHADZFAR) && (!defined(A4_SHADFAST) || defined(A4_SHADFASTCHECK) || !defined(A4_COVREDRAW) || (A4_SHADZFAR) < 1 \
    || (A4_SHADZFAR) >= (A4_SHADZSH))
#error "A4_SHADZFAR: A4_SHADFAST's records (not its check, which compares them with the per-face path's), a nudge above A4_SHADZSH's"
#endif
#if defined(A4_SHADZCEN) && (!defined(A4_SHADZFAR) || defined(A4_CARDEFORMCEN) || defined(A4_SPINCEN) || defined(A4_WHEELCEN) \
    || defined(A4_SHADPROBE) || defined(A4_SHADCOUNT) || defined(A4_SHADCHECK) || defined(A4_CARPROBE) || defined(A4_COPYCEN) \
    || defined(A4_DEFERCEN) || defined(A4_DEDUPCEN) || defined(A4_BLDEFER) || defined(A4_NGWHY) || defined(A4_BLENDCEN))
#error "A4_SHADZCEN counts A4_SHADZFAR's cases in CRK1 [40..47], the benches' censuses' words"
#endif
#ifdef A4_SHADFAST
/* Round 88 (phone r87a: the shadow's draws 4.9 ms a render for ~290 faces; round 86's profile: the generic per-face path,
 * no hot spot). A shadow face from the list straight to its batch record, as lean_tail_cv(s, gctx, face, KIND_SHAD, 0,
 * tsaddr, its list corners) makes it, without reading the face or its corners again: KIND_SHAD has no texture
 * (tri_tex: id KIND_SHAD << 28, sizes 0) and no texcoords (tri_conv: 0); the corners are whole pixels (lean_conv with
 * cvp: x << CLIP_FB in, whole-pixel extents, (x << 4) W >> 4 = x W out); the face is a TFace of flags 0x20 exactly
 * (shb_take took no other), so mesh_tri_covered's and cvr_tri_bucket's bucket is the deepest w >> 3 with no nudge. */
static inline int shf_covered(int32_t b, int32_t xlo, int32_t ylo, int32_t xhi, int32_t yhi)
{   /* mesh_tri_covered's grid test, A4_COVREDRAW's: 1 a nearer list face, 2 only the GPU's items, 0 none */
    if (b <= 0) return 0;
    if (xhi < 0 || yhi < 0 || xlo >= VP_W || ylo >= VP_H) return 0;
    int32_t tx0 = xlo < 0 ? 0 : xlo >> 4, tx1 = xhi >= VP_W ? MESH_GW - 1 : xhi >> 4;
    int32_t ty0 = ylo < 0 ? 0 : ylo >> 4, ty1 = yhi >= VP_H ? MESH_GH - 1 : yhi >> 4;
    const uint16_t *g = (const uint16_t *)MESH->grid;
    const volatile struct cvr *cv = CVR;
    const int lok = cv->lframe == ((volatile struct glr *)A4_GL_SCRATCH)->frames;
    int any = 0;
    for (int32_t ty = ty0; ty <= ty1; ty++)
        for (int32_t tx = tx0; tx <= tx1; tx++)
            if ((int32_t)g[ty * MESH_GW + tx] < b) {
                any = 1;
                if (!lok || (int32_t)cv->lgrid[ty * MESH_GW + tx] < b) return 1;
            }
    return any ? 2 : 0;
}
/* the record into pos, uv, *idp, box and yr; dry (the check build): the cover redraw's item not added nor counted,
 * *addp set where it would be */
static PROF_NI void shf_rec(const struct shbf *f, int32_t *pos, int32_t *uv, uint32_t *idp, int16_t *box, int32_t *yr,
                    int dry, int *addp)
{
    static const uint32_t z6[6] = { 0, 0, 0, 0, 0, 0 };
    const int32_t x0 = (int16_t)(f->xy[0] & 0xFFFFu), y0 = (int16_t)(f->xy[0] >> 16);
    const int32_t x1 = (int16_t)(f->xy[1] & 0xFFFFu), y1 = (int16_t)(f->xy[1] >> 16);
    const int32_t x2 = (int16_t)(f->xy[2] & 0xFFFFu), y2 = (int16_t)(f->xy[2] >> 16);
    const int32_t za = f->w[0], zb = f->w[1], zc = f->w[2];
    int32_t xlo, xhi, ylo, yhi;
    ext3(x0, x1, x2, &xlo, &xhi); ext3(y0, y1, y2, &ylo, &yhi);
    tbox_calc(box, xlo, ylo, xhi, yhi);
    yr[0] = ylo < 0 ? 0 : ylo >= VP_H ? VP_H - 1 : ylo;
    yr[1] = yhi < 0 ? 0 : yhi >= VP_H ? VP_H - 1 : yhi;
    *idp = KIND_SHAD << 28;
#ifdef A4_SHADZFAR
    /* Round 89 (the owner's r91h photos: the Z1000's shadow in pieces, the road showing through; zp101 against zpst,
     * zp96 the same). A face only GPU items cover is drawn over everything with its own depth and the items drawn
     * again over it (round 78); where the road under it is a GPU object standing above the shadow's plane by more
     * than the 1/64 nudge -- a road curving or banking away from the vehicle, a long shadow under a low light, a
     * bike's shadow tilted with its lean -- the road's redraw lands on it, which the game's order never does. Such a
     * face, its box meeting no car the bucket's candidates hold (a car that may cover it keeps the 1/64 rule, so its
     * own lower edges are judged as before), takes the larger nudge (zpz3: the holes gone at 1/8). */
    int32_t b = 0;
    int cv = 0, far = 0;
    if (MESH_ON()) {
        int32_t key = za > zb ? za : zb;
        if (zc > key) key = zc;
        b = key >> 3;
        cv = shf_covered(b, xlo, ylo, xhi, yhi);
        if (cv == 2) {
            const struct shb *h = SHB;
            far = 1;
            for (uint32_t k = 0; k < h->ncc && far; k++) {
                const volatile struct gcitem *it = &GCAR->it[h->cc[k]];
                if (!(it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi)) far = 0;
            }
        }
    }
#ifdef A4_SHADZCEN
    /* round 89 (phone ride-along, the owner's tunnel photos: the shadow's part by the bike gone on the MBX, whole on
     * the bench): which rule each shadow face took -- CRK1 [40] faces, [41] only GPU items cover and no car (1/8),
     * [42] only GPU items cover, a car near (1/64), [43] a nearer list face (tested, 1/64), [44] none (untested, or
     * flagged over pending items); [45] the render [46] [47] count: [46] far | near << 16, [47] list | none << 16 */
    if (!dry) {
        volatile uint32_t *C = crk_get();
        const uint32_t fr = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
        if (C[45] != fr) { C[45] = fr; C[46] = 0; C[47] = 0; }
        C[40]++;
        if (cv == 2) { if (far) { C[41]++; C[46] += 1u; } else { C[42]++; C[46] += 1u << 16; } }
        else if (cv == 1) { C[43]++; C[47] += 1u; }
        else { C[44]++; C[47] += 1u << 16; }
    }
#endif
    tri_conv(KIND_SHAD, far, 0, x0, y0, x1, y1, x2, y2, za, zb, zc, z6, xlo, xhi, ylo, yhi, pos, uv, 0);
    if (MESH_ON()) {
#else
    tri_conv(KIND_SHAD, 0, 0, x0, y0, x1, y1, x2, y2, za, zb, zc, z6, xlo, xhi, ylo, yhi, pos, uv, 0);
    if (MESH_ON()) {
        int32_t key = za > zb ? za : zb;
        if (zc > key) key = zc;
        const int32_t b = key >> 3;
        const int cv = shf_covered(b, xlo, ylo, xhi, yhi);
#endif
        if (cv == 2) {                              /* a shadow only GPU items cover: its own depth, written; they again */
            *idp |= CVR_FLAG;
            if (dry) *addp = 1;
            else { cvr_add(b, xlo, ylo, xhi, yhi); CVR->k[0]++; }
        } else if (cv != 0) {
            if (cvr_hits(xlo, ylo, xhi, yhi)) { *idp |= CVR_WRITE; if (!dry) CVR->k[1]++; }
        } else {
            if (cvr_hits(xlo, ylo, xhi, yhi)) { *idp |= CVR_FLAG; if (!dry) CVR->k[1]++; }
            else { pos[2] = -pos[3]; pos[6] = -pos[7]; pos[10] = -pos[11]; }   /* window depth 1: untested */
        }
    }
}
#endif
/* At a shadow-class triangle in the lean path: when desc is a trigger of this frame, its bucket's faces through
 * lean_tail_cv (desc's own result returned); -1 when it is not one (the per-face path draws it). */
static int shb_draw(volatile struct glr *s, uint32_t *gctx, const uint32_t *desc, uint32_t kind, uint32_t tsaddr)
{
    struct shb *h = SHB;
    if (h->magic != SHB_MAGIC || h->frame != s->frames) return -1;
    const uint32_t ng = h->ng < SHB_NG ? h->ng : SHB_NG;
    uint32_t gi = 0;
    while (gi < ng && h->g[gi].trig != (uint32_t)(uintptr_t)desc) gi++;
    if (gi == ng) return -1;
    struct shbg *g = &h->g[gi];
    g->trig = 0;
#ifdef A4_SHADPROBE
    {   /* bench: [43] buckets drawn under another context than the insert's, [44] buckets drawn off the screen's target,
         * [45] buckets drawn with the list inactive */
        volatile uint32_t *C = crk_get();
        if (h->pgctx != (uint32_t)(uintptr_t)gctx) C[43]++;
        if (gctx[0x4c / 4] != *(volatile uint32_t *)A4_GL_BB) C[44]++;
        if (!MESH_ON()) C[45]++;
    }
#endif
    shb_cand(s, g->b, g->box);
    int r = 1;
#ifdef A4_SHADSPAN
#ifdef A4_SHADLATE
    if (kind == KIND_SHAD) {                        /* r91j: in a frame without the list too (the LA tunnel: the old path) */
#else
    if (kind == KIND_SHAD && MESH_ON()) {
#endif
        /* round 89: the bucket is drawn with the frame's other buckets at its end (shs_draw), once a pixel; here only
         * the cars its faces meet are marked (shs_draw draws them again over it), and cvr_hits sees them from now on,
         * so a sprite drawn over one later keeps its own depth there, as over any pending item */
        h->sdef[gi >> 5] |= 1u << (gi & 31u);
        for (uint32_t k = g->head; k != SHB_END && k < SHB_NF; k = h->f[k].next) {
            const struct shbf *f = &h->f[k];
            int32_t xlo, xhi, ylo, yhi;
            ext3((int16_t)(f->xy[0] & 0xFFFFu), (int16_t)(f->xy[1] & 0xFFFFu), (int16_t)(f->xy[2] & 0xFFFFu), &xlo, &xhi);
            ext3((int16_t)(f->xy[0] >> 16), (int16_t)(f->xy[1] >> 16), (int16_t)(f->xy[2] >> 16), &ylo, &yhi);
            for (uint32_t c = 0; c < h->ncc; c++) {
                const uint32_t i = h->cc[c];
                const volatile struct gcitem *it = &GCAR->it[i];
                if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
                if (!(h->scars & (1u << i))) {
                    h->scars |= 1u << i;
                    if (it->box[0] < h->sbox[0]) h->sbox[0] = it->box[0];
                    if (it->box[1] < h->sbox[1]) h->sbox[1] = it->box[1];
                    if (it->box[2] > h->sbox[2]) h->sbox[2] = it->box[2];
                    if (it->box[3] > h->sbox[3]) h->sbox[3] = it->box[3];
                }
            }
        }
        h->cand = 0;
        return 1;
    }
#endif
#if defined(A4_SHADFAST) && !defined(A4_SHADFASTCHECK)
    if (kind == KIND_SHAD) {                        /* every face's record from the list (lean_tail_cv's for KIND_SHAD: 1) */
        for (uint32_t k = g->head; k != SHB_END && k < SHB_NF; k = h->f[k].next) {
            uint32_t n = s->bfill;
            if (n >= MAXT) {                        /* batch full: draw it, then refill (as lean_tail_cv) */
                uint32_t t0 = a4_ntick(); batch_draw(n); A4_PERF[PF_DRAW] += a4_ntick() - t0;
#ifdef A4_RESTTIME
                {   /* round 88: CRK1 [16] the ticks of the table's batch flushed inside the shadow's draws, [17] flushes */
                    volatile uint32_t *C_ = crk_get(); C_[16] += a4_ntick() - t0; C_[17]++; }
#endif
                n = 0; s->bfill = 0;
            }
            int32_t yr[2];
            shf_rec(&h->f[k], (int32_t *)A4_GL_POS + n * 12u, (int32_t *)A4_GL_UV + n * 6u, (uint32_t *)A4_GL_TEXID + n,
                    (int16_t *)A4_GL_TBOX + n * 4u, yr, 0, 0);
            if ((uint32_t)yr[0] < s->miny) s->miny = (uint32_t)yr[0];
            if ((uint32_t)yr[1] > s->maxy) s->maxy = (uint32_t)yr[1];
            s->bfill = n + 1;
            s->prims++;
            A4_PERF[PF_SHAD]++;
        }
        h->cand = 0;
        return 1;
    }
#endif
    for (uint32_t k = g->head; k != SHB_END && k < SHB_NF; k = h->f[k].next) {
        const struct shbf *f = &h->f[k];
#ifdef A4_SHADFASTCHECK
        /* bench: the dedicated record, made dry first, against lean_tail_cv's own at its slot -- CRK1 [40] faces, [41]
         * records differing, [42] the first's word (0-11 pos, 12-17 uv, 18 id, 19-22 box, 23 the add), [43] adds */
        int32_t cpos[12], cuv[6], cyr[2]; uint32_t cid; int16_t cbox[4]; int cadd = 0;
        if (s->bfill >= MAXT) {                     /* the generic path's flush first, so both see one cover state */
            uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0;
            s->bfill = 0;
        }
        const uint32_t k0 = CVR->k[0];
        if (kind == KIND_SHAD) shf_rec(f, cpos, cuv, &cid, cbox, cyr, 1, &cadd);
#endif
        struct clipv cv[3];
        for (int i = 0; i < 3; i++) {
            cv[i].x = (int32_t)(int16_t)(f->xy[i] & 0xFFFFu) * (1 << CLIP_FB);
            cv[i].y = (int32_t)(int16_t)(f->xy[i] >> 16) * (1 << CLIP_FB);
            cv[i].z = f->w[i]; cv[i].u = 0; cv[i].v = 0; cv[i].q = 0;
        }
        const int rr = lean_tail_cv(s, gctx, (const uint32_t *)(uintptr_t)f->face, kind, 0, tsaddr, cv);
        if (f->face == (uint32_t)(uintptr_t)desc) r = rr;
#ifdef A4_SHADFASTCHECK
        if (kind == KIND_SHAD) {
            volatile uint32_t *C = crk_get();
            const uint32_t n = s->bfill - 1u;
            const int32_t *gp = (const int32_t *)A4_GL_POS + n * 12u, *gu = (const int32_t *)A4_GL_UV + n * 6u;
            const int16_t *gb = (const int16_t *)A4_GL_TBOX + n * 4u;
            int bad = -1;
            for (int q = 0; q < 12 && bad < 0; q++) if (gp[q] != cpos[q]) bad = q;
            for (int q = 0; q < 6 && bad < 0; q++) if (gu[q] != cuv[q]) bad = 12 + q;
            if (bad < 0 && ((const uint32_t *)A4_GL_TEXID)[n] != cid) bad = 18;
            for (int q = 0; q < 4 && bad < 0; q++) if (gb[q] != cbox[q]) bad = 19 + q;
            if (bad < 0 && (CVR->k[0] - k0) != (uint32_t)cadd) bad = 23;
            if (bad < 0 && rr != 1) bad = 24;
            C[40]++; C[43] += (uint32_t)cadd;
            if (bad >= 0) { if (!C[41]) C[42] = (uint32_t)bad | (C[40] << 8); C[41]++; }
        }
#endif
    }
    h->cand = 0;
    return r;
}
#ifdef A4_SHADSPAN
#if !defined(A4_SHADFAST) || !defined(A4_COVREDRAW) || !defined(A4_MESH) || !defined(A4_HPERSP) || defined(A4_SHADFASTCHECK) \
    || defined(A4_SHADZCEN) || defined(A4_SHADCHECK)
#error "A4_SHADSPAN: A4_SHADFAST's batch in a mesh frame with the cover redraw (not its check, not A4_SHADZCEN's census)"
#endif
#ifndef A4_SHADSPANZ
#define A4_SHADSPANZ 3          /* the shadow's nudge toward the eye, ZK >> this (3: 1/8) */
#endif
#define SHS_MAP ((uint16_t *)GOBJ_STAGE)               /* the coverage map, a band of rows at a time: the objects' staging */
#define SHS_MAXPX ((0x10000u - 0x4000u) / 2u)          /* below the sort's arrays (GOBJ_STAGE's assert): 24,576 pixels */
#ifdef A4_SHADSPANCHK
#define SHS_BANDPX (SHS_MAXPX / 2u)                    /* bench: two maps, shs_raster's and the walk's, half each */
#else
#define SHS_BANDPX SHS_MAXPX
#endif
/* round 89: the cars the deferred shadow meets, for cvr_hits */
static int shs_hits(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const struct shb *h = SHB;
    return h->magic == SHB_MAGIC && h->frame == ((const volatile struct glr *)A4_GL_SCRATCH)->frames && h->scars
        && !(x1 < h->sbox[0] || x0 > h->sbox[2] || y1 < h->sbox[1] || y0 > h->sbox[3]);
}
/* round 89 (bq104: blocks on the 350Z's rear when braking): a sprite over the shadow's cars keeps its own depth over its
 * quad (round 78) and the cars drawn again do not land there -- the game paints it after the shadow, so here the shadow
 * stays out of its quad (shs_draw clears the map inside it); past 32 quads a frame the last one grows to hold the rest */
#ifndef A4_SHADLATE                                /* r91j: the sprites are held back instead (shl_wants) */
static void shs_exclude(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    struct shb *h = SHB;
    if (h->magic != SHB_MAGIC || h->frame != ((const volatile struct glr *)A4_GL_SCRATCH)->frames) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > VP_W - 1) x1 = VP_W - 1;
    if (y1 > VP_H - 1) y1 = VP_H - 1;
    if (x0 > x1 || y0 > y1) return;
    if (h->nex < 32u) {
        int16_t *e = h->ex[h->nex++];
        e[0] = (int16_t)x0; e[1] = (int16_t)y0; e[2] = (int16_t)x1; e[3] = (int16_t)y1;
        return;
    }
    int16_t *e = h->ex[31];
    if (x0 < e[0]) e[0] = (int16_t)x0;
    if (y0 < e[1]) e[1] = (int16_t)y0;
    if (x1 > e[2]) e[2] = (int16_t)x1;
    if (y1 > e[3]) e[3] = (int16_t)y1;
}
#endif
#ifdef A4_SHADLATE
/* round 89 (r91j): does a sprite's box [x0, x1] x [y0, y1] meet the frame's shadow (every face inserted this frame: ubox)
 * -- then it is held back and drawn after the shadow (shl_replay); the frame's list made ready here */
static int shl_wants(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const struct shb *h = SHB;
#ifdef A4_SHLAB
    if ((s->frames >> 6) & 1u) return 0;            /* bench (round 89, r91l): no sprite held back, every other 64 frames */
#endif
#ifdef A4_SHADLATECHKALL
    /* bench mutant of A4_SHADLATECHK: every sprite held back, so later faces over held quads exist for it to find */
    (void)h; (void)x0; (void)y0; (void)x1; (void)y1;
    {   volatile struct shl *L = SHL;
        if (L->magic != SHL_MAGIC || L->frame != s->frames) { L->magic = SHL_MAGIC; L->frame = s->frames; L->n = 0; L->rec = 0; L->ovf = 0; SHL_HCLR(L); }
        return 1; }
#endif
    if (h->magic != SHB_MAGIC || h->frame != s->frames) return 0;
    const int now = h->n && !(x1 < h->ubox[0] || x0 > h->ubox[2] || y1 < h->ubox[1] || y0 > h->ubox[3]);
    /* a frame whose faces the insert left to the table (no list begun: shs_take_face) learns its box only as they are
     * drawn: the last frame's drawn box stands in until then */
    const int last = h->pframe + 1u == s->frames
                     && !(x1 < h->pbox[0] || x0 > h->pbox[2] || y1 < h->pbox[1] || y0 > h->pbox[3]);
    if (!now && !last) return 0;
    volatile struct shl *L = SHL;
    if (L->magic != SHL_MAGIC || L->frame != s->frames) { L->magic = SHL_MAGIC; L->frame = s->frames; L->n = 0; L->rec = 0; L->ovf = 0; SHL_HCLR(L); }
    return 1;
}
/* round 89 (r91j, the LA tunnel: every render's shadow drawn the old way, a face at a time -- shad_tris +424 a render).
 * The insert batches a shadow face only in a frame whose list began under its camera (round 84: the projection it does
 * for the game needs the context mesh_take read); a frame with no list leaves every face to the table, and each came
 * here to be drawn alone. Now such a face -- projected by the game by its draw: each corner's vertex (desc[3 + 3k])
 * holds its screen x, y at [0], [1] and -z at [2] once projected (+51E44; shb_take writes them so for the game), its
 * camera z at [5] -- joins the frame's span shadow in a group of its own (only read here: the game's data untouched),
 * and the cars its box meets are drawn again over it. */
static int shs_take_face(volatile struct glr *s, const uint32_t *desc)
{
    struct shb *h = SHB;
    if (h->magic != SHB_MAGIC || h->frame != s->frames || h->n >= SHB_NF) return 0;
    int32_t sx[3], sy[3], w[3];
    for (int k = 0; k < 3; k++) {
        const int32_t *v = (const int32_t *)desc[3 + k * 3];
        w[k] = -v[5];
        if (w[k] < 1 || w[k] > 0xFFFF || v[2] != w[k]) return 0;   /* not projected this frame: the table's, as before */
        sx[k] = v[0]; sy[k] = v[1];
        if (sx[k] < -CLIPG || sx[k] > VP_W + CLIPG || sy[k] < -CLIPG || sy[k] > VP_H + CLIPG) return 0;
    }
    if (h->lgi >= SHB_NG) {                         /* the group, made at the frame's first such face */
        if (h->ng >= SHB_NG) return 0;
        const uint32_t gi = h->ng++;
        struct shbg *g = &h->g[gi];
        g->trig = 0; g->b = 0; g->head = SHB_END; g->n = 0;
        g->box[0] = 0x7FFF; g->box[1] = 0x7FFF; g->box[2] = -0x7FFF; g->box[3] = -0x7FFF;
        h->lgi = gi;
        h->sdef[gi >> 5] |= 1u << (gi & 31u);
    }
    int32_t xlo, xhi, ylo, yhi;
    ext3(sx[0], sx[1], sx[2], &xlo, &xhi); ext3(sy[0], sy[1], sy[2], &ylo, &yhi);
    struct shbg *g = &h->g[h->lgi];
    const uint32_t n = h->n;
    struct shbf *f = &h->f[n];
    f->face = (uint32_t)(uintptr_t)desc;
    for (int k = 0; k < 3; k++) { f->xy[k] = (uint32_t)(uint16_t)sx[k] | ((uint32_t)(uint16_t)sy[k] << 16); f->w[k] = w[k]; }
    f->next = g->head; g->head = (uint16_t)n; g->n++;
    h->n = n + 1u;
    if (n == 0u) { h->ubox[0] = (int16_t)xlo; h->ubox[1] = (int16_t)ylo; h->ubox[2] = (int16_t)xhi; h->ubox[3] = (int16_t)yhi; }
    else {
        if (xlo < h->ubox[0]) h->ubox[0] = (int16_t)xlo;
        if (ylo < h->ubox[1]) h->ubox[1] = (int16_t)ylo;
        if (xhi > h->ubox[2]) h->ubox[2] = (int16_t)xhi;
        if (yhi > h->ubox[3]) h->ubox[3] = (int16_t)yhi;
    }
    const volatile struct gcstate *c = GCAR;       /* the cars its box meets: drawn again over the shadow */
    if (c->magic == GCAR_MAGIC && c->frame == s->frames)
        for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
            const volatile struct gcitem *it = &c->it[i];
            if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
            if (!(h->scars & (1u << i))) {
                h->scars |= 1u << i;
                if (it->box[0] < h->sbox[0]) h->sbox[0] = it->box[0];
                if (it->box[1] < h->sbox[1]) h->sbox[1] = it->box[1];
                if (it->box[2] > h->sbox[2]) h->sbox[2] = it->box[2];
                if (it->box[3] > h->sbox[3]) h->sbox[3] = it->box[3];
            }
        }
#ifndef A4_SHADLATECHK
    crk_get()[44]++;                                /* r91j census: faces taken here (the table's), summed */
#endif
    return 1;
}
#ifdef A4_SHADLATECHK
static int shlk_tested(int32_t zw) { return MESH_ON() && zw > 0 && zw < 32768; }   /* quad_push's own test */
static void shlk_rect(const volatile int32_t *q, int32_t *r)
{
    r[0] = (int16_t)(q[0] & 0xFFFF); r[1] = (int16_t)((uint32_t)q[0] >> 16);
    r[2] = (int16_t)(q[1] & 0xFFFF) - 1; r[3] = (int16_t)((uint32_t)q[1] >> 16) - 1;   /* [x0, x1) x [y0, y1) */
}
/* does the triangle (x, y) meet the rectangle r (inclusive)? Its box meets it already: separated only by an edge with
 * every corner of r strictly on the far side */
static int shlk_tri_rect(const int32_t *x, const int32_t *y, const int32_t *r)
{
    const int64_t a = (int64_t)(x[1] - x[0]) * (y[2] - y[0]) - (int64_t)(y[1] - y[0]) * (x[2] - x[0]);
    if (a == 0) return 1;                            /* degenerate: its box decides */
    for (int e = 0; e < 3; e++) {
        const int j = e == 2 ? 0 : e + 1;
        const int64_t ex = x[j] - x[e], ey = y[j] - y[e];
        int out = 1;
        for (int c = 0; c < 4 && out; c++) {
            const int64_t cr = ex * ((c & 2 ? r[3] : r[1]) - y[e]) - ey * ((c & 1 ? r[2] : r[0]) - x[e]);
            if (a > 0 ? cr >= 0 : cr <= 0) out = 0;
        }
        if (out) return 0;
    }
    return 1;
}
/* a face the game draws now (draw_prim_take, before the lean path): over a quad held back this frame? */
static void shlk_face(volatile struct glr *s, const uint32_t *desc, uint32_t fkind, uint32_t flags)
{
    const volatile struct shl *L = SHL;
    if (L->magic != SHL_MAGIC || L->frame != s->frames || !L->n || SHLK[1]) return;
    int32_t x[3], y[3], fz = 0x7FFFFFFF, xl = 0x7FFF, xh = -0x8000, yl = 0x7FFF, yh = -0x8000;
    for (int k = 0; k < 3; k++) {
        const int32_t *v = (const int32_t *)desc[3 + 3 * k];
        x[k] = (int16_t)v[0]; y[k] = (int16_t)v[1];
        if (x[k] < xl) xl = x[k];
        if (x[k] > xh) xh = x[k];
        if (y[k] < yl) yl = y[k];
        if (y[k] > yh) yh = y[k];
        if (v[2] > 0 && v[5] == -v[2]) { if (fz > 0 && v[2] < fz) fz = v[2]; }
        else fz = 0;                                 /* a corner not projected: its distance unknown */
    }
    const uint32_t n = L->n < SHL_N ? L->n : SHL_N;
#ifdef A4_SHADLATECHK2
    (void)fz;
    for (uint32_t k = 0; k < n; k++) {
        int32_t r[4];
        shlk_rect(L->q[k], r);
        if (xh < r[0] || xl > r[2] || yh < r[1] || yl > r[3] || !shlk_tri_rect(x, y, r)) continue;
        if (shlk_tested(L->q[k][7])) continue;
        volatile uint32_t *C = crk_get();
        const uint32_t qk = (uint32_t)L->q[k][6] >> 28;
        if (!SHLK2_OPAQUE(fkind)) {
            shlk2_half(&C[41], 0);
#ifdef A4_SHADLATECHK3
            C[fkind == KIND_ADD ? 43 : fkind == KIND_ALPHA ? 44 : 45]++;
            if (SHLK2_ADD(qk)) C[46]++;
            C[47] = s->frames;
#endif
            return;
        }
#ifdef A4_SHADLATECHK3
        shlk2_half(&C[40], !SHLK2_ADD(qk));
        return;
#endif
        shlk2_half(&C[40], !SHLK2_ADD(qk));
        C[42] = (C[42] & 0xFFFFu) | (s->frames << 16);
        C[43] = (flags & 0x0FFFFFFFu) | fkind << 28;
        C[44] = ((uint32_t)xl & 0xFFFFu) | (uint32_t)yl << 16; C[45] = ((uint32_t)xh & 0xFFFFu) | (uint32_t)yh << 16;
        C[46] = (uint32_t)L->q[k][6];
        {   const int32_t cx0 = r[0] < 0 ? 0 : r[0] > 511 ? 511 : r[0], cy0 = r[1] < 0 ? 0 : r[1] > 255 ? 255 : r[1];
            const int32_t w = r[2] - r[0] + 1, h = r[3] - r[1] + 1;
            C[47] = (uint32_t)cx0 | (uint32_t)cy0 << 9 | (uint32_t)(w < 0 ? 0 : w > 255 ? 255 : w) << 17
                  | (uint32_t)(h < 0 ? 0 : h > 127 ? 127 : h) << 25; }
        return;
    }
    return;
#endif
    (void)fkind; (void)flags;
    int hit = 0;                                     /* 1 a tested quad, 2 an untested one, 3 untested, the face nearer */
    for (uint32_t k = 0; k < n && hit < 3; k++) {
        int32_t r[4];
        shlk_rect(L->q[k], r);
        if (xh < r[0] || xl > r[2] || yh < r[1] || yl > r[3] || !shlk_tri_rect(x, y, r)) continue;
        if (shlk_tested(L->q[k][7])) { if (!hit) hit = 1; continue; }
        const int32_t sd = SHLK[2 + k];
        hit = (fz <= 0 || sd <= 0 || fz < sd) ? 3 : 2;
    }
    if (!hit) return;
    volatile uint32_t *C = crk_get();
    if (hit == 1) { C[42]++; return; }
    C[MESH_ON() ? 43 : 44]++;
    if (hit == 3) C[45]++;
    C[47] = s->frames;
}
/* a quad drawn in place (quad_push, not held) over one held back this frame? */
static void shlk_quad(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t id)
{
    const volatile struct shl *L = SHL;
    if (L->magic != SHL_MAGIC || L->frame != s->frames || !L->n || SHLK[1]) return;
    const uint32_t n = L->n < SHL_N ? L->n : SHL_N;
    for (uint32_t k = 0; k < n; k++) {
        int32_t r[4];
        shlk_rect(L->q[k], r);
        if (x1 - 1 < r[0] || x0 > r[2] || y1 - 1 < r[1] || y0 > r[3]) continue;
#ifdef A4_SHADLATECHK2
        {   const uint32_t qk = (uint32_t)L->q[k][6] >> 28, ik = id >> 28;
            if (SHLK2_ADD(qk) && SHLK2_ADD(ik)) shlk2_half(&crk_get()[41], 1);
            else shlk2_half(&crk_get()[42], 0); }
#else
        (void)id;
        crk_get()[46] += 0x10000u;
#endif
        return;
    }
}
/* at the replay: the held quads, untested ones, and untested ones over a car of the frame */
static void shlk_replay(volatile struct glr *s, uint32_t n)
{
#ifdef A4_SHADLATECHK2
    (void)s; (void)n; return;                       /* its words hold the hits by kind */
#endif
    const volatile struct shl *L = SHL;
    volatile uint32_t *C = crk_get();
    const volatile struct gcstate *c = GCAR;
    const int cars = c->magic == GCAR_MAGIC && c->frame == s->frames;
    for (uint32_t k = 0; k < n; k++) {
        C[40]++;
        if (shlk_tested(L->q[k][7])) continue;
        C[41]++;
        int32_t r[4];
        shlk_rect(L->q[k], r);
        if (cars)
            for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
                const volatile struct gcitem *it = &c->it[i];
                if (it->box[2] < r[0] || it->box[0] > r[2] || it->box[3] < r[1] || it->box[1] > r[3]) continue;
                if ((C[46] & 0xFFFFu) != 0xFFFFu) C[46]++;
                break;
            }
    }
}
#endif
#ifdef A4_FLARECEN2
/* bench (round 89, r91m: the flares left on the bodies). Each held additive quad (KIND_ADD; KIND_FLAT under A4_BBFLAT)
 * against each GPU car whose box meets it: its own sprite's bucket (distance >> 3, no nudge) nearer than the car's
 * nearest -- FLC2W counter 12 + class -- or not (behind the car's nearest point): counter class * 4 + 2 if the car is
 * in A4_SHLREDRAW's set (drawn again after the held quads, where they wrote a farther depth) + 1 if among the span
 * shadow's cars (drawn again before them in C108). Class 0 flagged (its own depth,
 * written), 1 tested at a cover's depth, 2 untested. 16-bit counters, two a word; CRK1 [40..47] at the flush's end. */
static void flarecen2(volatile struct glr *s, uint32_t n)
{
    const volatile struct shl *L = SHL;
    const volatile struct gcstate *c = GCAR;
    const struct shb *h = SHB;
    if (c->magic != GCAR_MAGIC || c->frame != s->frames) return;
    const uint32_t scars = h->magic == SHB_MAGIC && h->frame == s->frames ? h->scars : 0u;
    volatile int32_t *W = FLC2W;
    if (W[15] != 0x32434C46) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = 0x32434C46; }   /* 'FLC2' */
    for (uint32_t k = 0; k < n; k++) {
        const volatile int32_t *q = L->q[k];
        const uint32_t id = (uint32_t)q[6], kind = id >> 28;
        if (kind != KIND_ADD && kind != KIND_FLAT) continue;
        const uint32_t cls = (id & CVR_FLAG) ? 0u : q[7] > 0 && q[7] < 32768 ? 1u : 2u;
        const int32_t own = FLC2D[2 + k] >> 3;
        const int32_t x0 = (int16_t)(q[0] & 0xFFFF), y0 = (int16_t)((uint32_t)q[0] >> 16);
        const int32_t x1 = (int16_t)(q[1] & 0xFFFF) - 1, y1 = (int16_t)((uint32_t)q[1] >> 16) - 1;
        for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
            const volatile struct gcitem *it = &c->it[i];
            if (it->box[0] > it->box[2] || it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
            const uint32_t j = own < (int32_t)it->qn ? 12u + cls
                             : cls * 4u + ((L->hcb >> i) & 1u ? 2u : 0u) + ((scars >> i) & 1u);
            W[j >> 1] += (j & 1u) ? 0x10000 : 1;
        }
    }
}
#endif
/* the held-back sprites, after the shadow and the cars drawn over it: their quads pushed in their order, then drawn */
static void shl_replay(volatile struct glr *s)
{
    volatile struct shl *L = SHL;
    if (L->magic != SHL_MAGIC || L->frame != s->frames) return;
    L->rec = 0;
    const uint32_t n = L->n < SHL_N ? L->n : SHL_N, ovf = L->ovf;
#ifdef A4_SHADLATECHK
    shlk_replay(s, n);
    SHLK[1] = 1;
#endif
    for (uint32_t k = 0; k < n; k++) {
        const volatile int32_t *q = L->q[k];
#ifdef A4_FLARECEN4
        FLC4D[0] = FLC4D[2 + k];
#endif
        quad_push(s, (int16_t)(q[0] & 0xFFFF), (int16_t)((uint32_t)q[0] >> 16), (int16_t)(q[1] & 0xFFFF),
                  (int16_t)((uint32_t)q[1] >> 16), q[2], q[3], q[4], q[5], (uint32_t)q[6], q[7]);
    }
    if (n) {
        uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0;
        s->bfill = 0;
    }
#ifdef A4_FLARECEN2
    flarecen2(s, n);
#endif
#ifdef A4_SHLREDRAW
    /* Round 89 (phone round r91l: opponents' headlights "show through the cars"). A sprite's quad over a nearer GPU
     * car or object takes its own depth, passing every test (CVR_FLAG), and the item is drawn again after it (the
     * cover redraw) to land wherever it is nearer -- the body over the far lamp's glow. A held sprite is drawn after
     * that redraw, so the items its flagged quads lie on are drawn once more now, after them: those whose box meets
     * one. GREATER (A4_CVRGREATER): they land only over the depth the sprites wrote, farther than them. */
    {
        volatile struct cvr *v = CVR;
        const volatile struct gstate *g = GOBJ;
        const volatile struct gcstate *c = GCAR;
        uint32_t any = 0;
#ifdef A4_SHLREDRAWS
        uint32_t hcb = L->hcb;
        /* Round 89 (phone round r91m: the opponents' headlights "still show"; hl118). A cell no item's box flags is flagged
         * all the same over one of the span shadow's cars (cvr_hits: shs_hits) -- a far lamp's glow whose nudged bucket
         * (flag bit 13: 4 nearer) is not behind the car's nearest, 887 of 1,991 held quads lying behind a car's nearest
         * point in hl118 -- and its car is not among this set's (the cells' and the pending items'): in C104 / C105 the
         * shadow's own redraw, after every sprite drawn in place, put the body over it; since C106 the held sprites come
         * after that redraw, and nothing did. The shadow's cars join the set: drawn again where they are nearer than
         * what the held quads wrote. */
        {   const struct shb *h = SHB;
#ifdef A4_SHLREDRAWSAB
            if (!((s->frames >> 6) & 1u))       /* bench: on in the red-marked frames, off (as C108) in the green */
#endif
            if (h->magic == SHB_MAGIC && h->frame == s->frames) hcb |= h->scars;
        }
#define SHLR_HCB hcb
#else
#define SHLR_HCB L->hcb
#endif
#ifdef A4_SHLREDRAWAB
        if (!((s->frames >> 6) & 1u))           /* bench: on in the red-marked frames, off (as C107) in the green */
#endif
        if (n && v->magic == 0x31525643u) {
            for (uint32_t j = 0; j < 6u; j++) v->ob[j] = 0;
            v->cb = 0;
            for (uint32_t k = 0; k < n; k++) {
                const volatile int32_t *q = L->q[k];
                if (!((uint32_t)q[6] & CVR_FLAG) || ((uint32_t)q[6] >> 28) == KIND_ADDF) continue;
                const int32_t x0 = (int16_t)(q[0] & 0xFFFF), y0 = (int16_t)((uint32_t)q[0] >> 16);
                const int32_t x1 = (int16_t)(q[1] & 0xFFFF) - 1, y1 = (int16_t)((uint32_t)q[1] >> 16) - 1;
                if (g->magic == GOBJ_MAGIC && g->frame == s->frames)
                    for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++) {
                        if (!(L->hob[i >> 5] & (1u << (i & 31u)))) continue;
                        const volatile struct gitem *it = &g->it[i];
                        if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
                        v->ob[i >> 5] |= 1u << (i & 31u); any = 1;
                    }
                if (c->magic == GCAR_MAGIC && c->frame == s->frames)
                    for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
                        if (!(SHLR_HCB & (1u << i))) continue;
                        const volatile struct gcitem *it = &c->it[i];
                        if (it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
                        v->cb |= 1u << i; any = 1;
                    }
            }
            if (any) { v->pend = 1; cvr_redraw(s); }
        }
#undef SHLR_HCB
        SHL_HCLR(L);
    }
#endif
#ifdef A4_SHADLATECHK
    SHLK[1] = 0;
    if (0) {
#else
    if (n | ovf) {
#endif
        volatile uint32_t *C = crk_get();
        uint32_t o = (C[47] >> 24) + ovf;
        C[47] = ((C[47] + n) & 0xFFFFFFu) | (o > 255u ? 255u : o) << 24;
    }
    L->n = 0; L->ovf = 0; L->frame = s->frames - 1u;   /* once */
}
#endif
/* one face into the band's map [by0, by1] x [bx0, bx1]: each pixel whose centre the triangle holds (its edges included)
 * keeps the least w of the faces over it (the nearest; w the face's nearest corner) */
PROF_NI static void shs_raster(const struct shbf *f, int32_t bx0, int32_t bx1, int32_t by0, int32_t by1, uint32_t mw,
                               uint16_t *map)
{
    int32_t ax = 2 * (int16_t)(f->xy[0] & 0xFFFFu), ay = 2 * (int16_t)(f->xy[0] >> 16);
    int32_t bx = 2 * (int16_t)(f->xy[1] & 0xFFFFu), by = 2 * (int16_t)(f->xy[1] >> 16);
    int32_t cx = 2 * (int16_t)(f->xy[2] & 0xFFFFu), cy = 2 * (int16_t)(f->xy[2] >> 16);
    int32_t area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (area == 0) return;
    if (area < 0) { int32_t t = bx; bx = cx; cx = t; t = by; by = cy; cy = t; }
    int32_t x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx, y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
    if (cx < x0) x0 = cx;
    if (cx > x1) x1 = cx;
    if (cy < y0) y0 = cy;
    if (cy > y1) y1 = cy;
    int32_t px0 = x0 >> 1, px1 = (x1 - 1) >> 1, py0 = y0 >> 1, py1 = (y1 - 1) >> 1;   /* pixels whose centre can be in */
    if (px0 < bx0) px0 = bx0;
    if (px1 > bx1) px1 = bx1;
    if (py0 < by0) py0 = by0;
    if (py1 > by1) py1 = by1;
    if (px0 > px1 || py0 > py1) return;
    uint32_t w = (uint32_t)f->w[0];
    if ((uint32_t)f->w[1] < w) w = (uint32_t)f->w[1];
    if ((uint32_t)f->w[2] < w) w = (uint32_t)f->w[2];
    if (w > 0xFFFEu) w = 0xFFFEu;
    if (w < 1u) w = 1u;
    /* edge e(P) = (B - A) x (P - A), >= 0 on the inside for each of AB, BC, CA; P = 2 px + 1 (the centre, doubled) */
    const int32_t e0x = by - ay, e0y = -(bx - ax), e1x = cy - by, e1y = -(cx - bx), e2x = ay - cy, e2y = -(ax - cx);
    const int32_t sx = 2 * px0 + 1, sy = 2 * py0 + 1;
    int32_t r0 = (bx - ax) * (sy - ay) - (by - ay) * (sx - ax);
    int32_t r1 = (cx - bx) * (sy - by) - (cy - by) * (sx - bx);
    int32_t r2 = (ax - cx) * (sy - cy) - (ay - cy) * (sx - cx);
    for (int32_t y = py0; y <= py1; y++) {
        int32_t q0 = r0, q1 = r1, q2 = r2;
        uint16_t *m = map + (uint32_t)(y - by0) * mw + (uint32_t)(px0 - bx0);
        for (int32_t x = px0; x <= px1; x++, m++) {
            if ((q0 | q1 | q2) >= 0 && *m > w) *m = (uint16_t)w;
            q0 -= 2 * e0x; q1 -= 2 * e1x; q2 -= 2 * e2x;
        }
        r0 -= 2 * e0y; r1 -= 2 * e1y; r2 -= 2 * e2y;
    }
}
#if defined(A4_SHADSPANWALK) || defined(A4_SHADSPANCHK)
/* round 89 (st105: a face ~7 rows of ~6 pixels inside a box of ~16; pf106: a walk over all three edges each row cost as
 * much as the box's tests): the same pixels as shs_raster -- a centre is in when it is on or inside every edge -- a
 * row at a time, the triangle split at its middle corner, so that each row is bounded by exactly two edges: above the
 * middle corner's y the two from the top corner, below it the two to the bottom one. (Corners are whole pixels, even
 * in doubled coordinates, and a row's centre odd, so no row passes through a corner; on such a row the third edge
 * holds over the whole stretch between the two.) Each bound is carried down from the row before and stepped a pixel
 * at a time to where it holds, inside [px0 - 1, px1 + 1]. A face with a coordinate past +-4096 pixels goes to
 * shs_raster (the products below stay within 32 bits for any face inside). */
struct shw { int32_t x, f, sx, sr; };                 /* a bound: x, its edge's test there, the test's step a pixel / row */
static inline void shw_set(struct shw *k, int32_t Px, int32_t Py, int32_t Qx, int32_t Qy, int32_t y, int32_t x, int32_t s)
{   /* the edge P -> Q (Py < Qy, doubled); s +1: a left bound, the test (2x + 1 - P.x) dy - (2y + 1 - P.y) dx >= 0; -1 right */
    const int32_t dx = Qx - Px, dy = Qy - Py;
    k->x = x; k->f = s * ((2 * x + 1 - Px) * dy - (2 * y + 1 - Py) * dx); k->sx = s * 2 * dy; k->sr = -s * 2 * dx;
}
static inline int32_t shw_left(struct shw *k, int32_t px0, int32_t px1)
{   /* the least x in [px0, px1 + 1] whose test holds (px1 + 1: none); the test rises with x */
    int32_t x = k->x, e = k->f;
    const int32_t d = k->sx;
    while (x <= px1 && e < 0) { x++; e += d; }
    while (x > px0 && e - d >= 0) { x--; e -= d; }
    k->x = x; k->f = e + k->sr;                       /* and down a row */
    return x;
}
static inline int32_t shw_right(struct shw *k, int32_t px0, int32_t px1)
{   /* the greatest x in [px0 - 1, px1] whose test holds (px0 - 1: none); the test falls with x (sx < 0) */
    int32_t x = k->x, e = k->f;
    const int32_t d = k->sx;
    while (x >= px0 && e < 0) { x--; e -= d; }
    while (x < px1 && e + d >= 0) { x++; e += d; }
    k->x = x; k->f = e + k->sr;
    return x;
}
PROF_NI static void shs_raster_walk(const struct shbf *f, int32_t bx0, int32_t bx1, int32_t by0, int32_t by1, uint32_t mw,
                                    uint16_t *map)
{
    int32_t X[3], Y[3];
    for (int i = 0; i < 3; i++) { X[i] = 2 * (int16_t)(f->xy[i] & 0xFFFFu); Y[i] = 2 * (int16_t)(f->xy[i] >> 16); }
    for (int i = 0; i < 3; i++)
        if (X[i] < -8192 || X[i] > 8192 || Y[i] < -8192 || Y[i] > 8192) { shs_raster(f, bx0, bx1, by0, by1, mw, map); return; }
    if ((X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]) == 0) return;   /* no area, as shs_raster */
    /* the corners by y: 0 top, 1 middle, 2 bottom */
    int t = 0, m = 1, b = 2;
    if (Y[m] < Y[t]) { int q = t; t = m; m = q; }
    if (Y[b] < Y[m]) { int q = m; m = b; b = q; }
    if (Y[m] < Y[t]) { int q = t; t = m; m = q; }
    const int32_t x0 = X[t], y0 = Y[t], x1 = X[m], y1 = Y[m], x2 = X[b], y2 = Y[b];
    int32_t xlo = x0 < x1 ? x0 : x1, xhi = x0 > x1 ? x0 : x1;
    if (x2 < xlo) xlo = x2;
    if (x2 > xhi) xhi = x2;
    int32_t px0 = xlo >> 1, px1 = (xhi - 1) >> 1, py0 = y0 >> 1, py1 = (y2 - 1) >> 1;   /* as shs_raster */
    if (px0 < bx0) px0 = bx0;
    if (px1 > bx1) px1 = bx1;
    if (py0 < by0) py0 = by0;
    if (py1 > by1) py1 = by1;
    if (px0 > px1 || py0 > py1) return;
    uint32_t w = (uint32_t)f->w[0];
    if ((uint32_t)f->w[1] < w) w = (uint32_t)f->w[1];
    if ((uint32_t)f->w[2] < w) w = (uint32_t)f->w[2];
    if (w > 0xFFFEu) w = 0xFFFEu;
    if (w < 1u) w = 1u;
    /* the long edge (top to bottom) on the left when the middle corner is right of it */
    const int lleft = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0) > 0;
    const int32_t ymid = y1 >> 1;                      /* the first row below the middle corner */
    struct shw lg, sh;                                 /* the long edge's bound, the short edge's */
    shw_set(&lg, x0, y0, x2, y2, py0, lleft ? px0 : px1, lleft ? 1 : -1);
    int32_t y = py0;
    uint16_t *row = map + (uint32_t)(py0 - by0) * mw;
#ifdef A4_SHADSPANSTAT
    uint32_t st_rows = 0, st_in = 0;
#endif
    for (int part = 0; part < 2; part++) {
        const int32_t yend = part == 0 ? (ymid - 1 < py1 ? ymid - 1 : py1) : py1;
        if (y > yend) continue;
        if (part == 0) shw_set(&sh, x0, y0, x1, y1, y, lleft ? px1 : px0, lleft ? -1 : 1);
        else shw_set(&sh, x1, y1, x2, y2, y, lleft ? px1 : px0, lleft ? -1 : 1);
        for (; y <= yend; y++, row += mw) {
            int32_t L, U;
            if (lleft) { L = shw_left(&lg, px0, px1); U = shw_right(&sh, px0, px1); }
            else { L = shw_left(&sh, px0, px1); U = shw_right(&lg, px0, px1); }
            for (int32_t x = L; x <= U; x++) if (row[x - bx0] > w) row[x - bx0] = (uint16_t)w;
#ifdef A4_SHADSPANSTAT
            st_rows++; if (U >= L) st_in += (uint32_t)(U - L + 1);
#endif
        }
    }
#ifdef A4_SHADSPANSTAT
    {   /* bench (round 89, pf106): CRK1 [44] face rows, [45] pixels inside, [47] box pixels -- summed over the faces */
        volatile uint32_t *C = crk_get();
        C[44] += st_rows; C[45] += st_in; C[47] += (uint32_t)((px1 - px0 + 1) * (py1 - py0 + 1));
    }
#endif
}
#endif
/* Round 89 (the owner's r91i captures: the shadow in pieces "pretty much anywhere", and two shades -- road 232, one layer
 * 176, two 128: the dst-alpha stamp does not hold on the MBX). The frame's deferred shadow drawn once, after the cover
 * redraw: its faces rasterised into a map of their box (a band of rows at a time), each pixel once whatever overlaps,
 * a run of a row one quad -- so no stamp; tested GEQUAL at the run's nearest depth nudged ZK >> A4_SHADSPANZ nearer, no
 * depth written: the ground under it (within the nudge) darkened, anything clearly nearer not; nothing drawn after it can
 * cover it again. Then the cars its faces met (shb_draw) drawn again over it with their usual test: their own depth is
 * still in the buffer, so they land wherever they are and no car is darkened, however low. The blend is the mesh
 * frame's (DST_COLOR / ONE_MINUS_DST_ALPHA, src 3/4): over a drawn pixel (alpha 1) dst x 3/4, over the clear's sentinel
 * (alpha 0) the sentinel kept -- which the MBX does, its blended alpha aside. */
PROF_NI static void shs_draw(volatile struct glr *s)
{
    struct shb *h = SHB;
#ifdef A4_SHADLATE
    if (h->magic != SHB_MAGIC || h->frame != s->frames || !(h->sdef[0] | h->sdef[1])) return;
#else
    if (h->magic != SHB_MAGIC || h->frame != s->frames || !(h->sdef[0] | h->sdef[1]) || !MESH_ON()) return;
#endif
#ifdef A4_SHADSPANTIM
    uint32_t tt = a4_ntick(), tr = 0, td = 0;      /* bench: [44] the box and the raster, [45] the runs and draws, [47] cars */
#define SHS_TLAP(acc) do { const uint32_t tn = a4_ntick(); (acc) += tn - tt; tt = tn; } while (0)
#else
#define SHS_TLAP(acc) ((void)0)
#endif
    const uint32_t ng = h->ng < SHB_NG ? h->ng : SHB_NG;
    int32_t bx0 = VP_W, by0 = VP_H, bx1 = -1, by1 = -1;
    uint32_t nf = 0;
    for (uint32_t gi = 0; gi < ng; gi++) {
        if (!(h->sdef[gi >> 5] & (1u << (gi & 31u)))) continue;
        for (uint32_t k = h->g[gi].head; k != SHB_END && k < SHB_NF; k = h->f[k].next) {
            const struct shbf *f = &h->f[k];
            int32_t xlo, xhi, ylo, yhi;
            ext3((int16_t)(f->xy[0] & 0xFFFFu), (int16_t)(f->xy[1] & 0xFFFFu), (int16_t)(f->xy[2] & 0xFFFFu), &xlo, &xhi);
            ext3((int16_t)(f->xy[0] >> 16), (int16_t)(f->xy[1] >> 16), (int16_t)(f->xy[2] >> 16), &ylo, &yhi);
            if (xlo < bx0) bx0 = xlo;
            if (xhi > bx1) bx1 = xhi;
            if (ylo < by0) by0 = ylo;
            if (yhi > by1) by1 = yhi;
            nf++;
        }
    }
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > VP_W - 1) bx1 = VP_W - 1;
    if (by1 > VP_H - 1) by1 = VP_H - 1;
    if (bx0 > bx1 || by0 > by1) { h->sdef[0] = h->sdef[1] = 0; return; }
    const uint32_t mw = (uint32_t)(bx1 - bx0 + 1);
    uint32_t rows = 1u;                             /* a band: the most rows, a power of two, the map holds (no divide) */
    while ((mw * rows * 2u) <= SHS_BANDPX && rows < 256u) rows <<= 1;
    int32_t *const pos = (int32_t *)A4_GL_POS;
    const int32_t zk = ZK + (ZK >> A4_SHADSPANZ);
#ifdef A4_SHADSPANVIS2
    /* bench (round 89, r91j's ragged far edge): each run solid, cyan where its test passes and red where it fails --
     * red over a car is the car nearer (drawn again in a real build), red over the road a hole */
#define SHS_DRAWN(n_) do { gl_drawarrays(GL_TRIANGLES, 0, (int)(3u * (n_))); gl_depthfunc(GL_LESS); gl_color4x(FX, 0, 0, FX); \
                           gl_drawarrays(GL_TRIANGLES, 0, (int)(3u * (n_))); gl_depthfunc(GL_GEQUAL); gl_color4x(0, FX, FX, FX); } while (0)
#else
#define SHS_DRAWN(n_) gl_drawarrays(GL_TRIANGLES, 0, (int)(3u * (n_)))
#endif
    uint32_t nt = 0, spans = 0, px = 0, bands = 0;
    SHS_TLAP(tr);
    gl_disable(GL_TEXTURE_2D); gl_enable(GL_BLEND); gl_blendfunc(GL_DST_COLOR, GL_ONE_MINUS_DST_ALPHA);
#ifdef A4_SHADTINT
    gl_color4x(0, 0, FX, (FX * 12) / 16);          /* bench: where the shadow lands, blue only */
#else
    gl_color4x((FX * 12) / 16, (FX * 12) / 16, (FX * 12) / 16, (FX * 12) / 16);
#endif
#if defined(A4_SHADSPANVIS) || defined(A4_SHADSPANVIS2)
    gl_disable(GL_BLEND); gl_color4x(0, FX, FX, FX);  /* bench: solid cyan, counted after the composite (shs_vis) */
#endif
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_GEQUAL); gl_depthmask(0); gl_disable(GL_CULL_FACE);
    gl_vertexptr(4, GL_FIXED, 0, (const void *)A4_GL_POS);
    gl_texcoordptr((int)UVC, GL_FIXED, 0, (const void *)A4_GL_UV);
    for (int32_t r0 = by0; r0 <= by1; r0 += (int32_t)rows) {
        const int32_t r1 = r0 + (int32_t)rows - 1 > by1 ? by1 : r0 + (int32_t)rows - 1;
        const uint32_t n = (uint32_t)(r1 - r0 + 1) * mw;
        SHS_TLAP(td);
#ifdef A4_SHADSPANWALK
        {   /* pf105: the fill a word at a time (two pixels; the map starts word-aligned, GOBJ_STAGE) */
            typedef uint32_t __attribute__((may_alias)) u32a;
            u32a *m32 = (u32a *)SHS_MAP;
            for (uint32_t i = 0; i < (n >> 1); i++) m32[i] = 0xFFFFFFFFu;
            if (n & 1u) SHS_MAP[n - 1u] = 0xFFFFu;
        }
#else
        for (uint32_t i = 0; i < n; i++) SHS_MAP[i] = 0xFFFFu;
#endif
        bands++;
#ifdef A4_SHADSPANCHK
        for (uint32_t i = 0; i < n; i++) SHS_MAP[SHS_BANDPX + i] = 0xFFFFu;
#endif
        for (uint32_t gi = 0; gi < ng; gi++) {
            if (!(h->sdef[gi >> 5] & (1u << (gi & 31u)))) continue;
            for (uint32_t k = h->g[gi].head; k != SHB_END && k < SHB_NF; k = h->f[k].next) {
#if defined(A4_SHADSPANCHK)
                shs_raster(&h->f[k], bx0, bx1, r0, r1, mw, SHS_MAP);
                shs_raster_walk(&h->f[k], bx0, bx1, r0, r1, mw, SHS_MAP + SHS_BANDPX);
#elif defined(A4_SHADSPANWALK)
                shs_raster_walk(&h->f[k], bx0, bx1, r0, r1, mw, SHS_MAP);
#else
                shs_raster(&h->f[k], bx0, bx1, r0, r1, mw, SHS_MAP);
#endif
            }
        }
#ifdef A4_SHADSPANCHK
        {   /* bench: CRK1 [44] the pixels compared, [45] those whose value differs between the two rasters, [47] bands */
            uint32_t dif = 0;
            for (uint32_t i = 0; i < n; i++) dif += SHS_MAP[i] != SHS_MAP[SHS_BANDPX + i];
            volatile uint32_t *C = crk_get();
            C[44] += n; C[45] += dif; C[47]++;
        }
#endif
        for (uint32_t e = 0; e < h->nex && e < 32u; e++) {    /* the sprites' quads over its cars: out (shs_exclude) */
            const int16_t *q = h->ex[e];
            int32_t qx0 = q[0] < bx0 ? bx0 : q[0], qx1 = q[2] > bx1 ? bx1 : q[2];
            int32_t qy0 = q[1] < r0 ? r0 : q[1], qy1 = q[3] > r1 ? r1 : q[3];
            for (int32_t y = qy0; y <= qy1; y++)
                for (int32_t x = qx0; x <= qx1; x++) SHS_MAP[(uint32_t)(y - r0) * mw + (uint32_t)(x - bx0)] = 0xFFFFu;
        }
        SHS_TLAP(tr);
        for (int32_t y = r0; y <= r1; y++) {
            const uint16_t *m = SHS_MAP + (uint32_t)(y - r0) * mw;
            uint32_t x = 0;
            while (x < mw) {
                if (m[x] == 0xFFFFu) { x++; continue; }
                uint32_t xa = x, w = m[x];
                while (x < mw && m[x] != 0xFFFFu) { if (m[x] < w) w = m[x]; x++; }
                /* the run's quad [xa, x) x [y, y + 1), its depth the run's nearest w, nudged: as tri_conv, one W */
                const int32_t X0 = bx0 + (int32_t)xa, X1 = bx0 + (int32_t)x, Y0 = y, Y1 = y + 1;
                int32_t mm = X1 > Y1 ? X1 : Y1;
                if (mm < 1) mm = 1;
                const int sh = (26 - bitlen((uint32_t)mm)) - bitlen(w);
                int32_t W = (int32_t)(sh >= 0 ? (w << sh) : (w >> -sh)), zq = sh >= 0 ? (zk << sh) : (zk >> -sh);
                if (W < 1) W = 1;
                const int32_t z = -(zq < W ? zq : W);
                if (nt + 2u > MAXT) {
                    SHS_DRAWN(nt); nt = 0;
                }
                int32_t *p = pos + nt * 12u;
                p[0] = X0 * W; p[1] = Y0 * W; p[2] = z; p[3] = W;   p[4] = X1 * W; p[5] = Y0 * W; p[6] = z; p[7] = W;
                p[8] = X0 * W; p[9] = Y1 * W; p[10] = z; p[11] = W;
                p[12] = X1 * W; p[13] = Y0 * W; p[14] = z; p[15] = W; p[16] = X1 * W; p[17] = Y1 * W; p[18] = z; p[19] = W;
                p[20] = X0 * W; p[21] = Y1 * W; p[22] = z; p[23] = W;
                nt += 2u; spans++; px += x - xa;
            }
        }
    }
    if (nt) SHS_DRAWN(nt);
    (void)bands; (void)spans; (void)nf; (void)px;   /* the census's, when built */
    gl_depthmask(1); gl_disable(GL_DEPTH_TEST); gl_disable(GL_BLEND); gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
    if ((uint32_t)by0 < s->miny) s->miny = (uint32_t)by0;   /* the composite reads these rows */
    if ((uint32_t)by1 > s->maxy) s->maxy = (uint32_t)by1;
    SHS_TLAP(td);
#if defined(A4_SHADSPANCEN) && !defined(A4_SHADLATECHK)
    {   /* round 89 (phone ride-along): CRK1 [40] frames drawn, [41] runs, [42] pixels, [43] faces, [44] frames of more
         * than one band, [45] the cars drawn again (a frame's bits ORed), [46] the last frame's runs | faces << 16 |
         * sprite quads kept out << 26, [47]
         * its box's width | height << 16 */
        volatile uint32_t *C = crk_get();
        C[40]++; C[41] += spans; C[42] += px; C[43] += nf;
#if defined(A4_SHADSPANTIM)
        C[44] += tr; C[45] += td;
#elif defined(A4_SHADLATE) && !defined(A4_SHADSPANVIS) && !defined(A4_SHADSPANCHK) && !defined(A4_SHADSPANSTAT)
        /* r91j: [44] faces the insert left to the table, drawn here (shs_take_face, summed), [45] the cars ORed, [46]
         * the last frame's runs | faces << 16 | sprite quads held back << 26 (shl_replay), [47] held-back quads summed
         * (low 24 bits) | quads drawn in place, the list full, << 24 */
        C[45] |= h->scars;
#elif !defined(A4_SHADSPANVIS) && !defined(A4_SHADSPANCHK) && !defined(A4_SHADSPANSTAT)
        if (bands > 1u) C[44]++;
        C[45] |= h->scars; C[47] = mw | (uint32_t)(by1 - by0 + 1) << 16;
#endif
#ifdef A4_SHADLATE
        {   const volatile struct shl *L = SHL;
            const uint32_t nl = L->magic == SHL_MAGIC && L->frame == s->frames ? L->n : 0u;
            C[46] = (spans & 0xFFFFu) | (nf & 0x3FFu) << 16 | (nl > 63u ? 63u : nl) << 26;
        }
#else
        C[46] = (spans & 0xFFFFu) | (nf & 0x3FFu) << 16 | (h->nex > 63u ? 63u : h->nex) << 26;
#endif
    }
#endif
    h->sdef[0] = h->sdef[1] = 0;
#ifdef A4_SHADLATE
    h->pframe = s->frames; h->pbox[0] = (int16_t)bx0; h->pbox[1] = (int16_t)by0; h->pbox[2] = (int16_t)bx1; h->pbox[3] = (int16_t)by1;
#endif
#ifdef A4_SHADSPANVIS
    h->vframe = s->frames; h->vpx = px; h->vbox[0] = (int16_t)bx0; h->vbox[1] = (int16_t)by0; h->vbox[2] = (int16_t)bx1;
    h->vbox[3] = (int16_t)by1;
    return;                                         /* bench: no car drawn over it -- what passed the test, counted */
#endif
#ifdef A4_SHADSPANVIS2
    return;                                         /* bench: no car drawn over it */
#endif
    /* the cars the shadow met, again over it (their own depth still in the buffer: they land where they are) */
    if (h->scars) {
        volatile struct cvr *v = CVR;
        for (uint32_t j = 0; j < 6u; j++) v->ob[j] = 0;
        v->cb = h->scars;
        v->r[0] = h->sbox[0]; v->r[1] = h->sbox[1]; v->r[2] = h->sbox[2]; v->r[3] = h->sbox[3]; v->pend = 1;
#ifdef A4_CVRGREATER
        cvr_redraw_f(s, GL_GEQUAL);                 /* the cars over the shadow, which wrote nothing: on their own depth */
#else
        cvr_redraw(s);
#endif
    }
#ifdef A4_SHADSPANTIM
    {   uint32_t tc = 0; SHS_TLAP(tc); crk_get()[47] += tc; }
#endif
#undef SHS_TLAP
#undef SHS_DRAWN
}
#ifdef A4_SHADSPANTIM
#if !defined(A4_SHADSPANCEN) || defined(A4_SHADSPANVIS) || defined(A4_SHADSPANCHK)
#error "A4_SHADSPANTIM (bench) times into A4_SHADSPANCEN's [44] [45] [47], which A4_SHADSPANVIS and CHK take too"
#endif
#endif
#ifdef A4_SHADSPANCHK
#if !defined(A4_SHADSPANCEN) || defined(A4_SHADSPANVIS)
#error "A4_SHADSPANCHK (bench) counts into A4_SHADSPANCEN's [44] [45] [47], which A4_SHADSPANVIS takes too"
#endif
#endif
#ifdef A4_SHADSPANSTAT
#if !defined(A4_SHADSPANCEN) || !defined(A4_SHADSPANWALK) || defined(A4_SHADSPANVIS) || defined(A4_SHADSPANCHK) \
    || defined(A4_SHADSPANTIM)
#error "A4_SHADSPANSTAT (bench) counts the walk into A4_SHADSPANCEN's [44] [45] [47], which VIS, CHK and TIM take too"
#endif
#endif
#ifdef A4_SHADSPANVIS
#ifndef A4_SHADSPANCEN
#error "A4_SHADSPANVIS counts into A4_SHADSPANCEN's words"
#endif
/* bench (round 89): after the composite, the solid cyan pixels in the frame's shadow box against its map's pixels --
 * CRK1 [44] cyan pixels found (summed; frames of more than one band not counted in this build), [45] map pixels of the
 * same frames, [47] the last such frame's cyan | map pixels << 16 (each capped at 65535) */
static void shs_vis(volatile struct glr *s)
{
    struct shb *h = SHB;
    const uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
    if (h->magic != SHB_MAGIC || h->vframe != s->frames || !bb || h->vbox[0] > h->vbox[2]) return;
    const volatile uint16_t *fb = (const volatile uint16_t *)bb;
    uint32_t n = 0;
    for (int32_t y = h->vbox[1]; y <= h->vbox[3]; y++)
        for (int32_t x = h->vbox[0]; x <= h->vbox[2]; x++) if (fb[(uint32_t)y * VP_W + (uint32_t)x] == 0x07FFu) n++;
    volatile uint32_t *C = crk_get();
    C[44] += n; C[45] += h->vpx;
    C[47] = (n > 0xFFFFu ? 0xFFFFu : n) | (h->vpx > 0xFFFFu ? 0xFFFFu : h->vpx) << 16;
    h->vframe = 0;
}
#endif
#endif
#else
/* Bench (A4_SHADCHECK): every shadow face also went to the table, which draws it a face at a time; here, at its draw, the
 * list's record of it against the game's: CRK1 [40] faces found in the list, [41] not found, [42] corners whose v[0..2]
 * (the game's projection, done by now) differ from the list's, [43] faces whose bucket differs, [44] faces whose pending
 * items by the candidates differ from cvr_add's own scan, [45] faces with an item to pend, [46] candidate tests, [47]
 * full-scan tests. */
static void shb_check(volatile struct glr *s, const uint32_t *desc)
{
    const struct shb *h = SHB;
    volatile uint32_t *C = crk_get();
    if (h->magic != SHB_MAGIC || h->frame != s->frames) { C[41]++; return; }
    uint32_t k = 0;
    while (k < h->n && k < SHB_NF && h->f[k].face != (uint32_t)(uintptr_t)desc) k++;
    if (k >= h->n || k >= SHB_NF) { C[41]++; return; }
    C[40]++;
    const struct shbf *f = &h->f[k];
    int32_t sx[3], sy[3], w[3];
    for (int i = 0; i < 3; i++) {
        const int32_t *p = (const int32_t *)desc[3 + 3 * i];
        sx[i] = (int16_t)(f->xy[i] & 0xFFFFu); sy[i] = (int16_t)(f->xy[i] >> 16); w[i] = f->w[i];
        if (p[0] != sx[i] || p[1] != sy[i] || p[2] != w[i]) C[42]++;
    }
    uint32_t gi = 0;
    while (gi < h->ng && gi < SHB_NG) {
        uint32_t j = h->g[gi].head, hit = 0;
        while (j != SHB_END && j < SHB_NF) { if (j == k) { hit = 1; break; } j = h->f[j].next; }
        if (hit) break;
        gi++;
    }
    if (gi >= h->ng || gi >= SHB_NG) { C[43]++; return; }
    const struct shbg *g = &h->g[gi];
    const int32_t *p0 = (const int32_t *)desc[3], *p1 = (const int32_t *)desc[6], *p2 = (const int32_t *)desc[9];
    const int32_t b = cvr_tri_bucket(desc, p0[2], p1[2], p2[2]);
    if (b != g->b) C[43]++;
    int32_t xlo, xhi, ylo, yhi;
    ext3(sx[0], sx[1], sx[2], &xlo, &xhi); ext3(sy[0], sy[1], sy[2], &ylo, &yhi);
    uint32_t fo[6] = { 0, 0, 0, 0, 0, 0 }, fc = 0, co[6] = { 0, 0, 0, 0, 0, 0 }, cc = 0;
    const volatile struct gstate *go = GOBJ;
    const volatile struct gcstate *gc = GCAR;
    const int ok = go->magic == GOBJ_MAGIC && go->frame == s->frames && go->drawn;
    const int okc = gc->magic == GCAR_MAGIC && gc->frame == s->frames;
    for (uint32_t i = 0; ok && i < go->n && i < GOBJ_NI; i++) {      /* cvr_add's own scan, on this face's box */
        const volatile struct gitem *it = &go->it[i];
        C[47]++;
        if ((int32_t)it->qn >= b || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
        if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
        fo[i >> 5] |= 1u << (i & 31u);
    }
    for (uint32_t i = 0; okc && i < gc->n && i < GCAR_NI; i++) {
        const volatile struct gcitem *it = &gc->it[i];
        C[47]++;
        if ((int32_t)it->qn >= b || it->box[0] > it->box[2] || it->box[1] > it->box[3]) continue;
        if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
        fc |= 1u << i;
    }
    shb_cand(s, g->b, g->box);                      /* the bucket's candidates, then shb_cvr_add's test on this box */
    for (uint32_t q = 0; q < h->nco; q++) {
        const uint32_t i = h->co[q];
        const volatile struct gitem *it = &go->it[i];
        C[46]++;
        if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
        co[i >> 5] |= 1u << (i & 31u);
    }
    for (uint32_t q = 0; q < h->ncc; q++) {
        const uint32_t i = h->cc[q];
        const volatile struct gcitem *it = &gc->it[i];
        C[46]++;
        if (it->box[2] < xlo || it->box[0] > xhi || it->box[3] < ylo || it->box[1] > yhi) continue;
        cc |= 1u << i;
    }
    SHB->cand = 0;
    int d = fc != cc, any = fc != 0;
    for (int j = 0; j < 6; j++) { d |= fo[j] != co[j]; any |= fo[j] != 0; }
    if (d) C[44]++;
    if (any) C[45]++;
}
#endif
#endif
/* the frame's drawn objects into the list's tile grid (mesh_draw): each its box at its nearest bucket; the count */
static uint32_t gobj_grid(volatile struct glr *s, uint16_t *grid)
{
    volatile struct gstate *g = GOBJ;
    if (g->magic != GOBJ_MAGIC || g->frame != s->frames || !g->drawn) return 0;
#ifdef A4_GOBJ_NOGRID
    return 0;                                       /* bench: r60's behaviour, the objects in no grid */
#endif
    uint32_t n = g->n;
    for (uint32_t i = 0; i < g->n; i++) {
        const volatile struct gitem *it = &g->it[i];
        const int32_t x0 = it->box[0], y0 = it->box[1], x1 = it->box[2], y1 = it->box[3];
        if (x1 < 0 || y1 < 0 || x0 >= VP_W || y0 >= VP_H || x0 > x1 || y0 > y1) continue;
        const int32_t tx0 = x0 < 0 ? 0 : x0 >> 4, tx1 = x1 >= VP_W ? MESH_GW - 1 : x1 >> 4;
        const int32_t ty0 = y0 < 0 ? 0 : y0 >> 4, ty1 = y1 >= VP_H ? MESH_GH - 1 : y1 >> 4;
        const uint16_t q = it->qn;
        for (int32_t ty = ty0; ty <= ty1; ty++)
            for (int32_t tx = tx0; tx <= tx1; tx++)
                if (q < grid[ty * MESH_GW + tx]) grid[ty * MESH_GW + tx] = q;
    }
#ifdef A4_GPUCAR
    {   const volatile struct gcstate *c = GCAR;
        if (c->magic == GCAR_MAGIC && c->frame == s->frames)
            for (uint32_t i = 0; i < c->n; i++) {
                const volatile struct gcitem *it = &c->it[i];
                const int32_t x0 = it->box[0], y0 = it->box[1], x1 = it->box[2], y1 = it->box[3];
                if (x1 < 0 || y1 < 0 || x0 >= VP_W || y0 >= VP_H || x0 > x1 || y0 > y1) continue;
                const int32_t tx0 = x0 < 0 ? 0 : x0 >> 4, tx1 = x1 >= VP_W ? MESH_GW - 1 : x1 >> 4;
                const int32_t ty0 = y0 < 0 ? 0 : y0 >> 4, ty1 = y1 >= VP_H ? MESH_GH - 1 : y1 >> 4;
                const uint16_t q = it->qn;
                for (int32_t ty = ty0; ty <= ty1; ty++)
                    for (int32_t tx = tx0; tx <= tx1; tx++)
                        if (q < grid[ty * MESH_GW + tx]) grid[ty * MESH_GW + tx] = q;
                n++;
            }
    }
#endif
    return n;
}
/* mesh_bb_depth's objects: the deepest bucket of an object nearer than the sprite (sb) whose box meets its rectangle,
 * at most sb - 1 (-1: none).
 * Round 71 (phone round 70: "the pickups and nitro are looking like they're clipping through the road again"): a
 * car whose buckets straddle the sprite's (qn < sb <= qf) covers it only when the sprite is behind the car's
 * middle. Not the scenery objects: a long wall or a block is no sphere, and a sprite in front of its middle can be
 * behind its near end (bc71: 1,118 such pairs in 233 frames, against 124 for the cars). Round 67 put the player's car on the GPU, one box and one bucket range for the whole car (z -379..-170),
 * where round 28 had kept its near faces in the table, drawn in the walk's order with the sprites (MESH_NEAR): the
 * nitro flame (quads at 191-230) and a pickup at the car then counted as covered, were tested at their own distance,
 * and the road under them, nearer than that, hid their lower part -- round 27's sinking. The game paints a straddling
 * object's faces behind the sprite under it and only its nearer faces over it; in front of the middle those are the
 * few (the flame over the car's tail), behind it the many (a pickup ahead of the car, under its body).
 * A4_BBSTRADALL (bench): round 67's rule, every straddling car a cover. */
#ifdef A4_BBCOV
/* bench: [0] 'BBCV', [1] calls, [2] calls a GPU item covers under round 67's rule, [3] under round 71's; per class (objects 4.., cars 8..): [+0] whole item nearer, [+1] straddling, the sprite behind
 * its middle, [+2] straddling, in front (a car: no cover since round 71), [+3] the sprite's bucket within MESH_NEAR;
 * [12] calls whose depth round 71 changed, [13] of those now untested by the GPU's items, [14] frames, [15] the last
 * frame seen */
#if defined(A4_BBSINK) || defined(A4_SHADSINK)
#error "A4_BBCOV shares 0x454100 with the sink probes"
#endif
#define BBCOV ((volatile uint32_t *)0x00454100u)
#endif
#ifdef A4_SPRCEN
/* bench (round 74, the searchlight and pickups cut flat): which cover set a sprite's test depth -- the list face
 * (its index) and the GPU item (class << 16 | index, class 1 an object, 2 a car) mesh_bb_depth found deepest */
#define SPRC ((volatile int32_t *)0x005A2004u)   /* the ring's header words: list face, GPU item, its depth */
#define spr_lf SPRC[0]
#define spr_oc SPRC[1]
#define spr_od SPRC[2]
#endif
static int32_t gobj_bb_deep(int32_t sb, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    volatile struct gstate *g = GOBJ;
    const volatile struct glr *s = (const volatile struct glr *)A4_GL_SCRATCH;
    if (g->magic != GOBJ_MAGIC || g->frame != s->frames || !g->drawn) return -1;
#ifdef A4_GOBJ_NOGRID
    return -1;
#endif
    int32_t deep = -1;
#ifdef A4_BBCOV
    volatile uint32_t *K = BBCOV;
    int32_t deep67 = -1;
    if (K[0] != 0x56434242u) { for (uint32_t j = 0; j < 16u; j++) K[j] = 0; K[0] = 0x56434242u; }
    if (K[15] != s->frames) { K[15] = s->frames; K[14]++; }
    K[1]++;
#define BBCOV_ITEM(cls_, qn_, qf_) do {                                                              \
        const int32_t d67_ = (int32_t)(qf_) < sb ? (int32_t)(qf_) : sb - 1;                         \
        if (d67_ > deep67) deep67 = d67_;                                                            \
        K[(cls_) + ((int32_t)(qf_) < sb ? 0u : 2 * sb > (int32_t)(qn_) + (int32_t)(qf_) ? 1u : 2u)]++; \
        if (sb * 8 < MESH_NEAR) K[(cls_) + 3u]++; } while (0)
#else
#define BBCOV_ITEM(cls_, qn_, qf_) do { } while (0)
#endif
#ifdef A4_BBSTRADALL
#define BB_STRAD_SKIP(qn_, qf_) 0
#else
#define BB_STRAD_SKIP(qn_, qf_) ((int32_t)(qf_) >= sb && 2 * sb <= (int32_t)(qn_) + (int32_t)(qf_))
#endif
    for (uint32_t i = 0; i < g->n; i++) {
        const volatile struct gitem *it = &g->it[i];
        if ((int32_t)it->qn >= sb) continue;
        if (it->box[2] < x0 || it->box[0] >= x1 || it->box[3] < y0 || it->box[1] >= y1) continue;
        BBCOV_ITEM(4u, it->qn, it->qf);
        int32_t d = it->qf < sb ? (int32_t)it->qf : sb - 1;
#ifdef A4_SPRCEN
        if (d > deep) { spr_oc = (int32_t)(0x10000u | i); spr_od = d; }
#endif
        if (d > deep) deep = d;
    }
#ifdef A4_GPUCAR
    {   const volatile struct gcstate *c = GCAR;
        if (c->magic == GCAR_MAGIC && c->frame == s->frames)
            for (uint32_t i = 0; i < c->n; i++) {
                const volatile struct gcitem *it = &c->it[i];
                if ((int32_t)it->qn >= sb) continue;
                if (it->box[2] < x0 || it->box[0] >= x1 || it->box[3] < y0 || it->box[1] >= y1) continue;
                BBCOV_ITEM(8u, it->qn, it->qf);
                if (BB_STRAD_SKIP(it->qn, it->qf)) continue;
                /* round 71 (bounds boxes): a car straddling the sprite, the sprite behind its middle, tests it at the
                 * middle -- the car's near half hides it, and the road under it, nearer than the sprite but not
                 * than the car's middle (a headlight at the car's front, a pickup under the car), does not */
                int32_t d = it->qf < sb ? (int32_t)it->qf
#ifndef A4_BBSTRADALL
                          : ((int32_t)it->qn + (int32_t)it->qf) / 2 < sb - 1 ? ((int32_t)it->qn + (int32_t)it->qf) / 2
#endif
                          : sb - 1;
#ifdef A4_SPRCEN
                if (d > deep) { spr_oc = (int32_t)(0x20000u | i); spr_od = d; }
#endif
                if (d > deep) deep = d;
            }
    }
#endif
#undef BBCOV_ITEM
#undef BB_STRAD_SKIP
#ifdef A4_BBCOV
    if (deep67 >= 0) K[2]++;
    if (deep >= 0) K[3]++;
    if (deep67 != deep) { K[12]++; if (deep < 0) K[13]++; }
#endif
    return deep;
}
#ifdef A4_BBCELL
/* Round 77 (A4_BBMARGIN; phone round 76: Paris's searchlight cut in blocks under GPU objects' boxes 1-7 buckets nearer
 * than it, LA's far pickup cut by road faces 1-4 nearer): a covered cell is depth-tested at its cover's depth, so
 * EVERYTHING the GPU drew nearer than that hides the sprite there -- the road under it too, which the game paints
 * BEFORE the sprite (its deepest point is farther) and so under it. A cover within BBC_MARGIN buckets of the sprite
 * (the game's own nudge for the light is 4: flag 0x2000's 0x20 ZW) is the sprite's own depth, not in front of it: it
 * no longer covers; and a scenery object straddling the sprite's depth (its box, not its faces, is all we have) no
 * longer covers either -- only one wholly nearer by the margin. Cars keep the middle rule, by the margin. */
#ifdef A4_BBMARGIN
#define BBC_MARGIN 4
#else
#define BBC_MARGIN 0
#endif
/* gobj_bb_deep per cell (A4_BBCELL): each GPU object's and car's depth (the same rules) on the cells its box meets */
#define BBC_LL 2u
static void gobj_bb_cells(int32_t sb, const int32_t *ex, const int32_t *ey, int32_t *cd)
{
    volatile struct gstate *g = GOBJ;
    const volatile struct glr *s = (const volatile struct glr *)A4_GL_SCRATCH;
    const uint32_t N = 1u << BBC_LL;
    if (g->magic != GOBJ_MAGIC || g->frame != s->frames || !g->drawn) return;
#ifdef A4_GOBJ_NOGRID
    return;
#endif
#define BBC_APPLY(bx_, d_) do { for (uint32_t c_ = 0; c_ < N * N; c_++) {                                        \
        const int32_t cx0_ = ex[c_ & (N - 1u)], cx1_ = ex[(c_ & (N - 1u)) + 1u], cy0_ = ey[c_ >> BBC_LL], cy1_ = ey[(c_ >> BBC_LL) + 1u]; \
        if ((bx_)[2] < cx0_ || (bx_)[0] >= cx1_ || (bx_)[3] < cy0_ || (bx_)[1] >= cy1_) continue;          \
        if ((d_) > cd[c_]) cd[c_] = (d_); } } while (0)
    for (uint32_t i = 0; i < g->n; i++) {
        const volatile struct gitem *it = &g->it[i];
        if ((int32_t)it->qn >= sb - BBC_MARGIN) continue;
#ifdef A4_BBMARGIN
        if ((int32_t)it->qf >= sb - BBC_MARGIN) continue;          /* round 77: straddling (or within the margin): not a cover */
#endif
        if (it->box[2] < ex[0] || it->box[0] >= ex[N] || it->box[3] < ey[0] || it->box[1] >= ey[N]) continue;
        const int32_t d = it->qf < sb ? (int32_t)it->qf : sb - 1;
        BBC_APPLY(it->box, d);
    }
#ifdef A4_GPUCAR
    {   const volatile struct gcstate *c = GCAR;
        if (c->magic == GCAR_MAGIC && c->frame == s->frames)
            for (uint32_t i = 0; i < c->n; i++) {
                const volatile struct gcitem *it = &c->it[i];
                if ((int32_t)it->qn >= sb) continue;
                if (it->box[2] < ex[0] || it->box[0] >= ex[N] || it->box[3] < ey[0] || it->box[1] >= ey[N]) continue;
#ifndef A4_BBSTRADALL
                if ((int32_t)it->qf >= sb && 2 * sb <= (int32_t)it->qn + (int32_t)it->qf) continue;   /* the middle rule */
#endif
                const int32_t d = it->qf < sb ? (int32_t)it->qf
#ifndef A4_BBSTRADALL
                          : ((int32_t)it->qn + (int32_t)it->qf) / 2 < sb - 1 ? ((int32_t)it->qn + (int32_t)it->qf) / 2
#endif
                          : sb - 1;
                if (d >= sb - BBC_MARGIN) continue;                     /* round 77: within the margin, the sprite's own depth */
                BBC_APPLY(it->box, d);
            }
    }
#endif
#undef BBC_APPLY
}
#endif
#if defined(A4_SEGREC) || (defined(A4_FRAMEREC) && defined(A4_ENG3))
uint32_t a4_gobj_now(uint32_t frames)              /* round 71/72: the objects taken this frame */
{
    const volatile struct gstate *go = GOBJ;
    return go->magic == GOBJ_MAGIC && go->frame == frames ? go->n : 0u;
}
#endif
#ifdef A4_FRC3
/* Round 76: FRC3's render words (A4_GL_FREC3). Before the render: the object counters (totals) kept in the mark's
 * state [4..15], the sprite list emptied. After it: the largest sprite, the counters' change, the taken items' depth
 * buckets. The list's triangles and the GL errors are counted where they happen -- the list is drawn at the frame's
 * composite, after the render returns -- so [23] holds them since the render before began: that render's, one entry
 * late. */
static uint32_t frc3_c(uint32_t now, uint32_t was) { const uint32_t d = now - was; return d > 255u ? 255u : d; }
void a4_frc3_pre(void)
{
    volatile uint32_t *M = (volatile uint32_t *)A4_MARK_STATE, *L = (volatile uint32_t *)A4_GL_SPL;
    const volatile struct gstate *g = GOBJ;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile uint32_t *F3 = (volatile uint32_t *)A4_GL_FREC3;
    volatile uint32_t *e3 = F3 + 4u + (F3[1] % FREC3_N) * FREC3_W;
    {   /* the list's triangles and the GL errors since the last render began (PF_MESH is reset with a capture's window) */
        const uint32_t pm = A4_PERF[PF_MESH], pl = A4_PERF[PF_MLOST], er = s->errc;
        const uint32_t dm = pm >= M[12] ? pm - M[12] : pm, dl = pl >= M[13] ? pl - M[13] : pl, de = er - M[14];
        e3[23] = (dm > 65535u ? 65535u : dm) | (dl > 255u ? 255u : dl) << 16 | (de > 255u ? 255u : de) << 24;
        M[12] = pm; M[13] = pl; M[14] = er;
    }
    M[4] = g->taken; M[5] = g->refused_range; M[6] = g->refused_full; M[7] = g->refused_near;
    M[8] = g->refused_rot + g->refused_moved; M[9] = g->refused_tex + g->refused_mode + g->refused_mesh;
    M[10] = g->refused_drawn + g->refused_off; M[11] = g->calls;
    L[0] = 0x314C5053u; L[1] = 0u; L[2] = 0u; L[5] = s->frames;   /* 'SPL1' */
}
void a4_frc3_post(volatile uint32_t *e3)
{
    volatile uint32_t *M = (volatile uint32_t *)A4_MARK_STATE, *L = (volatile uint32_t *)A4_GL_SPL;
    const volatile struct gstate *g = GOBJ;
    const volatile struct glr *s = (const volatile struct glr *)A4_GL_SCRATCH;
    uint32_t k, best = SPL_N, ba = 0u, nt = 0u;
    const uint32_t n = L[1] > SPL_N ? SPL_N : L[1];
    for (k = 0; k < n; k++) {
        const volatile uint32_t *q = L + 8u + 4u * k;
        const uint32_t a = (((q[0] >> 16) & 255u) - (q[0] & 255u)) * ((q[0] >> 24) - ((q[0] >> 8) & 255u)) + 1u;
        if (q[1] >> 16) nt++;
        if (a > ba) { ba = a; best = k; }
    }
    if (best < SPL_N) {
        const volatile uint32_t *q = L + 8u + 4u * best;
        e3[16] = q[0]; e3[17] = q[1]; e3[18] = q[2];
        e3[19] = (L[2] > 255u ? 255u : L[2]) | (nt > 255u ? 255u : nt) << 8 | (q[3] & 0xFFFFu) << 16;
    } else e3[19] = L[2] > 255u ? 255u : L[2];
    e3[20] = frc3_c(g->taken, M[4]) | frc3_c(g->refused_range, M[5]) << 8 | frc3_c(g->refused_full, M[6]) << 16
           | frc3_c(g->refused_near, M[7]) << 24;
    e3[21] = frc3_c(g->refused_rot + g->refused_moved, M[8]) | frc3_c(g->refused_tex + g->refused_mode + g->refused_mesh, M[9]) << 8
           | frc3_c(g->refused_drawn + g->refused_off, M[10]) << 16 | frc3_c(g->calls, M[11]) << 24;
    {   uint32_t mq = 0u, nf = 0u;
        if (g->magic == GOBJ_MAGIC && g->frame == s->frames)
            for (k = 0; k < g->n && k < GOBJ_NI; k++) {
                const uint32_t qf = g->it[k].qf;
                if (qf > mq) mq = qf;
                if (qf >= 2000u) nf++;
            }
        e3[22] = (mq > 65535u ? 65535u : mq) | (nf > 255u ? 255u : nf) << 16;
    }
}
/* the mark's (a4_tel.c): the scenery objects' state as the last render left it -- the counters, the frame's camera,
 * each taken item's mesh, offset, screen box and depth buckets */
uint32_t a4_frc3_gobj(const void **p) { *p = (const void *)GOBJ; return (uint32_t)sizeof(struct gstate); }
/* the car draws' bl +A434 (injector.py at +DBE0 / +E88C; tools/lift.py in the lifted +D3BA): a4_eng.c records it */
extern uint32_t a4_h_a434_at(uint32_t car, int32_t *a, int32_t *b, int32_t *c, int32_t *o, uint32_t site);
uint32_t a4_h_a434_dbe0(uint32_t car, int32_t *a, int32_t *b, int32_t *c, int32_t *o) { return a4_h_a434_at(car, a, b, c, o, 0u); }
uint32_t a4_h_a434_e88c(uint32_t car, int32_t *a, int32_t *b, int32_t *c, int32_t *o) { return a4_h_a434_at(car, a, b, c, o, 1u); }
/* and the merged tile grid (the list's faces and the GPU's objects, mesh_draw / gobj_grid) as the last frame left it */
uint32_t a4_frc3_grid(const void **p) { *p = (const void *)MESH->grid; return 2u * MESH_GW * MESH_GH; }
#endif
/* bench: the counters, every 256th flush, EKA2L1_PCMEM at a4_gobj_emit (r0: the state's first 0x40 bytes) */
__attribute__((noinline)) void a4_gobj_emit(const void *st) { __asm__ volatile("" : : "r"(st) : "memory"); }
#endif
#ifdef A4_GPUOBJ
/* a frame whose list is empty but whose objects the GPU drew: the grid holds the objects alone, and it is a mesh
 * frame (MESH_ON: the table's classes tested as in a list frame) -- before round 60's phone round it was not, and
 * the table painted untested over the objects */
#ifdef A4_COVREDRAW
#define CVR_LEMPTY() do { for (uint32_t j_ = 0; j_ < MESH_GW * MESH_GH; j_++) CVR->lgrid[j_] = 0xFFFFu; \
                          CVR->lframe = s->frames; } while (0)
#else
#define CVR_LEMPTY() do { } while (0)
#endif
#define GOBJ_ONLY() do { uint16_t *g_ = (uint16_t *)m->grid;                                    \
                         for (uint32_t j_ = 0; j_ < MESH_GW * MESH_GH; j_++) g_[j_] = 0xFFFFu;   \
                         CVR_LEMPTY();                                                            \
                         m->active = gobj_grid(s, g_) != 0u; } while (0)
#else
#define GOBJ_ONLY() do { } while (0)
#endif
static void mesh_draw(volatile struct glr *s, uint32_t *gctx)
{
    volatile struct mesh *m = MESH;
    m->active = 0;
    m->gctx = (uint32_t)(uintptr_t)gctx;            /* for the next frame's fallback tests */
    uint32_t n = m->n;
    if (m->frame != s->frames) {
        /* Round 34: a list gathered before a present and not drawn since is this walk's (its
         * faces were taken from the game: the table no longer holds them). Until now it was
         * dropped -- the scenery and the list's car parts missing for that frame, a candidate
         * for the owner's empty frame and the crash camera's car in pieces (a guess; the lossy
         * frame recorder, A4_SLOWREC, says whether it happens). A list with no inserts since
         * the last walk (drawn already, or empty) is no list. */
        if (m->drawn || !n) { m->frame = s->frames; m->n = 0; m->drawn = 1; GOBJ_ONLY(); return; }
        m->frame = s->frames; m->stale++;
    }
    if (m->drawn) return;
    m->drawn = 1;
    if (!n) { GOBJ_ONLY(); return; }
    uint32_t t0 = a4_ntick(), nobj = 0;
    const uint16_t *m1map = (const uint16_t *)gctx[0x5c / 4];
    const uint16_t *m1tab = m1_table(gctx);
    uint32_t kid[MESH_NK];
    uint8_t kws[MESH_NK], khs[MESH_NK];
    uint32_t nk = 0, lastw = 0xFFFFFFFFu, lastk = 0xFFu, lost = 0;
    uint8_t *K = MESH_K;
    const uint32_t *T = MESH_T;
    for (uint32_t i = 0; i < n; i++) {               /* each triangle's texture, now (ctx as the table's draw sees it) */
        uint32_t w = T[i] & ~2u;                     /* (texz is the run's, not the texture's) */
        if (w != lastw) {
            uint32_t id; int wsh, hsh;
            lastw = w; lastk = 0xFFu;
            DARKPATH(6u);
            if (tri_tex(s, KIND_TEX, (int)(w & 1u), w & ~3u, m1map, m1tab, &id, &wsh, &hsh) >= 0) {
                uint32_t k = 0;
                while (k < nk && kid[k] != id) k++;
                if (k == nk && nk < MESH_NK) { kid[k] = id; kws[k] = (uint8_t)wsh; khs[k] = (uint8_t)hsh; nk++; }
                if (k < nk) lastk = k;
            }
        }
        K[i] = (uint8_t)lastk;
        if (lastk == 0xFFu) lost++;
    }
#ifdef A4_BBSINK
    {   volatile uint32_t *k = (volatile uint32_t *)0x00454100u;   /* bench: [47] frames with the near cut, [63] list frames */
        k[63]++; if (m->nearf && s->frames - (m->nearf - 1u) < MESH_NEARF) k[47]++; }
#endif
    {   /* the tile grid of nearest list buckets, for the table's untested classes (lean_conv) */
        uint16_t *g = (uint16_t *)m->grid;
        const int16_t *B = MESH_B;
        const uint16_t *Q = MESH_Q;
        for (uint32_t j = 0; j < MESH_GW * MESH_GH; j++) g[j] = 0xFFFFu;
        for (uint32_t i = 0; i < n; i++) {
            if (K[i] == 0xFFu) continue;
            const int16_t *b = B + i * 4u;
            if (b[0] > b[2]) continue;               /* off screen */
            uint32_t q = Q[i];
            for (int32_t ty = b[1] >> 4; ty <= (b[3] >> 4); ty++)
                for (int32_t tx = b[0] >> 4; tx <= (b[2] >> 4); tx++)
                    if (q < g[ty * MESH_GW + tx]) g[ty * MESH_GW + tx] = (uint16_t)q;
        }
#ifdef A4_FRC3
        {   /* round 76: the list's own tiles before the GPU's objects join them ('GRD1', its frame, the grid's size;
             * a4_tel.c writes it with a capture, the merged grid after it) -- where a building is missing, whether the
             * list drew anything there */
            volatile uint32_t *G = (volatile uint32_t *)A4_GL_GRD;
            G[0] = 0x31445247u; G[1] = s->frames; G[2] = MESH_GW | MESH_GH << 16; G[3] = n;
            for (uint32_t j = 0; j < MESH_GW * MESH_GH; j++) ((volatile uint16_t *)(G + 4))[j] = g[j];
        }
#endif
#ifdef A4_COVREDRAW
        {   volatile struct cvr *v = CVR;               /* round 78: the list's own tiles, before the GPU's items */
            for (uint32_t j = 0; j < MESH_GW * MESH_GH; j++) v->lgrid[j] = g[j];
            v->lframe = s->frames;
        }
#endif
#ifdef A4_GPUOBJ
        nobj = gobj_grid(s, g);                      /* and the GPU's objects (round 60's phone round) */
#endif
    }
    /* Table order: buckets far to near; in a bucket the last inserted first (+349B0 pushes
     * on the bucket's head and the walk starts there). A counting sort, the counts in the
     * index area (rewritten below). */
    {   uint16_t *c = MESH_I, *ord = MESH_ORD;
        const uint16_t *Q = MESH_Q;
        /* over the buckets the frame's faces use (mesh_take keeps the range): the same order */
        const int32_t qlo = m->qlo, qhi = m->qhi;
        for (int32_t b = qlo; b <= qhi; b++) c[b] = 0;
        for (uint32_t i = 0; i < n; i++) c[Q[i]]++;
        uint32_t o = 0;
        for (int32_t b = qhi; b >= qlo; b--) { uint32_t k = c[b]; c[b] = (uint16_t)o; o += k; }
        for (int32_t i = (int32_t)n - 1; i >= 0; i--) ord[c[Q[i]]++] = (uint16_t)i;
#ifdef A4_LISTCHECK
        {   /* bench (round 50): the order against the full 4,096-bucket sort, made in the grid's spare
             * 0x460000 area, and each kept ZW range against the corners -- census [74] faces whose place
             * differs, [75] ranges that differ, [76] lists checked */
            volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
            uint16_t *c2 = (uint16_t *)0x00460000u, *o2 = (uint16_t *)0x00462000u;
            for (uint32_t b = 0; b < 4096u; b++) c2[b] = 0;
            for (uint32_t i = 0; i < n; i++) c2[Q[i]]++;
            uint32_t oo = 0;
            for (int32_t b = 4095; b >= 0; b--) { uint32_t k = c2[b]; c2[b] = (uint16_t)oo; oo += k; }
            for (int32_t i = (int32_t)n - 1; i >= 0; i--) o2[c2[Q[i]]++] = (uint16_t)i;
#ifdef A4_LISTCHECK_MUTANT
            if (n > 1) { uint16_t t = o2[0]; o2[0] = o2[1]; o2[1] = t; MESH_Z[0] ^= 1u; }
#endif
            for (uint32_t i = 0; i < n; i++) {
                if (o2[i] != ord[i]) ck[74]++;
                const int16_t *fv = MESH_V + i * 18u;
                int32_t fl = -fv[2], fh = -fv[2];
                if (-fv[8] < fl) fl = -fv[8];
                if (-fv[8] > fh) fh = -fv[8];
                if (-fv[14] < fl) fl = -fv[14];
                if (-fv[14] > fh) fh = -fv[14];
                if (fl != (int32_t)MESH_Z[2u * i] || fh != (int32_t)MESH_Z[2u * i + 1u]) ck[75]++;
            }
            ck[76]++;
        }
#endif
    }
#ifdef A4_LISTDUMP
    if ((s->frames & 63u) == 0u) {
        int32_t hdr[8 + 2 * MESH_NK / 4];           /* (filled word by word: an initialiser would call memclr) */
        hdr[0] = 0x5453494C; hdr[1] = (int32_t)n; hdr[2] = (int32_t)m->F; hdr[3] = *(const int32_t *)gctx[0x40110 / 4] >> 1;
        hdr[4] = *(const int32_t *)gctx[0x40114 / 4] >> 1; hdr[5] = (int32_t)s->zbits; hdr[6] = (int32_t)s->frames; hdr[7] = (int32_t)nk;
        {   uint8_t *hb = (uint8_t *)(hdr + 8);     /* then each key's texture size, log2 width and height */
            for (uint32_t j = 0; j < MESH_NK; j++) { hb[j] = j < nk ? kws[j] : 0; hb[MESH_NK + j] = j < nk ? khs[j] : 0; } }
        a4_list_emit(hdr, MESH_V, MESH_T, MESH_Z);
        a4_list_emit2((const void *)A4_MEMO_TABLE);   /* round 60: each face's mesh call (uint16) */
    }
#endif
    int32_t F = (int32_t)m->F;
    if (F < 1) F = 1;
    if (F > 16383) F = 16383;                        /* F << 17 in int32 */
    int32_t cx = *(const int32_t *)gctx[0x40110 / 4] >> 1, cy = *(const int32_t *)gctx[0x40114 / 4] >> 1;
    int P[16];                                       /* column-major GL_FIXED (no memset: no libgcc) */
    for (int i = 0; i < 16; i++) P[i] = 0;
    P[0] = (F << 17) / VP_W;
    P[5] = (F << 17) / VP_H;
    P[8] = FX - (cx << 17) / VP_W;
    P[9] = (cy << 17) / VP_H - FX;
    P[8] += (2 * PX_OFF_ALL) / VP_W; P[9] += (2 * PX_OFF_ALL) / VP_H;   /* the 2D projection's offset (PX_OFF) */
    P[11] = -FX;
    P[14] = ZK * FX - ((ZK * FX) >> 6);              /* 1/64 farther than the table's ZK/ZW: a
                                                      * face the table draws in the same plane
                                                      * (a lit sign, a decal) wins the tie, as it
                                                      * did in painter's order (round 26) */
    gl_matrixmode(GL_PROJECTION); gl_loadmatrixx(P);
    gl_matrixmode(GL_TEXTURE);
    /* Painted as the game paints them -- in table order, the perspective span's faces tested
     * (GEQUAL) and the others not -- all writing depth, which the table's own triangles then
     * test against (draw_run). */
    gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_ALWAYS); gl_enable(GL_CULL_FACE);
    gl_vertexptr(3, GL_SHORT, 12, MESH_V);
    gl_texcoordptr(2, GL_SHORT, 12, MESH_V + 3);
    int TM[16];
    for (int i = 0; i < 16; i++) TM[i] = 0;
    TM[10] = FX; TM[15] = FX;
    int lw = -1, lh = -1;
    uint32_t calls = 0, lastid = 0xFFFFFFFFu, lastz = 0;   /* depth func ALWAYS set above */
    /* Runs of one texture in table order; a triangle joins an earlier run of its texture when
     * its box misses every run it passes (the reorder's rule, the same picture as drawing in
     * order). Drawn whenever MESH_NR runs are held, and at the end. */
    struct mrun *R = MESH_R;
    uint16_t *NX = MESH_NX, *I = MESH_I;
    const uint16_t *ord = MESH_ORD;
    const int16_t *B = MESH_B;
    uint32_t nr = 0, t = 0;
    while (t <= n) {
        int flush = t == n;
        if (!flush) {
            uint32_t i = ord[t], k = K[i];
            if (k != 0xFFu) {
                k |= (T[i] & 2u) << 7;               /* run key: texture slot | texz << 8 */
                const int16_t *b = B + i * 4u;
                int32_t r = (int32_t)nr - 1, found = -1;
#ifdef A4_MESHZ
                /* The face's ZW range (its corners' -z'; window depth falls as ZW grows). Every
                 * face of the list writes depth; the perspective class (texz) tests GEQUAL,
                 * the rest are painted (ALWAYS). Where boxes meet, drawing a face before a run
                 * leaves the same colour and depth when: both are tested and their ranges are
                 * apart (the nearer wins either way); the face is tested and wholly farther
                 * than a painted run (the run covers it either way); the face is painted and a
                 * tested run is wholly farther (the face covers it either way). Two painted
                 * ones keep their order. "Apart" with a margin of 1/256 of ZW, many times the
                 * 24-bit buffer's step, so the depths cannot tie once quantised (r50: the list
                 * made 209 draws a render, ~6 faces each, 10.9 ms on the N95 model). */
                const int32_t fl = MESH_Z[2u * i], fh = MESH_Z[2u * i + 1u];   /* mesh_take's */
                const uint32_t tz = (k >> 8) & 1u, zok = s->zbits >= 24u;
#define MESHZ_FARTHER(a, b) ((int32_t)(a) - (int32_t)(b) > ((int32_t)(b) >> 8) + 1)
#endif
                for (uint32_t steps = 0; r >= 0 && steps <= REO_SCAN; r--, steps++) {
                    if (R[r].kslot == k) { found = r; break; }
                    const int16_t *rb = R[r].box;
                    if (b[2] < rb[0] || rb[2] < b[0] || b[3] < rb[1] || rb[3] < b[1]) continue;   /* apart */
#ifdef A4_MESHZ
                    if (zok) {
                        const uint32_t rz = R[r].kslot >> 8;
                        if (tz && rz && (MESHZ_FARTHER(fl, R[r].zhi) || MESHZ_FARTHER(R[r].zlo, fh))) continue;
                        if (tz && !rz && MESHZ_FARTHER(fl, R[r].zhi)) continue;
                        if (!tz && rz && MESHZ_FARTHER(R[r].zlo, fh)) continue;
                    }
#endif
                    break;                          /* shares pixels: stays after it */
                }
                if (found < 0) {
                    if (nr == MESH_NR) { flush = 1; goto draw; }   /* draw what is held, then retake this one */
                    found = (int32_t)nr++;
                    R[found].kslot = (uint16_t)k; R[found].head = R[found].tail = (uint16_t)i; R[found].cnt = 0;
                    R[found].box[0] = b[0]; R[found].box[1] = b[1]; R[found].box[2] = b[2]; R[found].box[3] = b[3];
#ifdef A4_MESHZ
                    R[found].zlo = (int16_t)fl; R[found].zhi = (int16_t)fh;
#endif
                } else {
#ifdef A4_MESHZ
                    if (fl < R[found].zlo) R[found].zlo = (int16_t)fl;
                    if (fh > R[found].zhi) R[found].zhi = (int16_t)fh;
#endif
                    NX[R[found].tail] = (uint16_t)i; R[found].tail = (uint16_t)i;
                    int16_t *rb = R[found].box;
                    if (b[0] < rb[0]) rb[0] = b[0];
                    if (b[1] < rb[1]) rb[1] = b[1];
                    if (b[2] > rb[2]) rb[2] = b[2];
                    if (b[3] > rb[3]) rb[3] = b[3];
                }
                R[found].cnt++;
            }
            t++;
            continue;
        }
draw:
        {   uint32_t o = 0;
            for (uint32_t r = 0; r < nr; r++) {
                uint32_t i = R[r].head, first = o;
                for (uint32_t c = R[r].cnt; c; c--) {
                    I[o] = (uint16_t)(i * 3u); I[o + 1] = (uint16_t)(i * 3u + 1u); I[o + 2] = (uint16_t)(i * 3u + 2u);
                    o += 3u; i = NX[i];
                }
                uint32_t k = R[r].kslot & 0xFFu, z = R[r].kslot >> 8;
#ifdef A4_GPUOBJ
                z = 1u;                                  /* round 60: every list face depth-tested (the GPU's objects) */
#endif
                if (z != lastz) { lastz = z; gl_depthfunc(z ? GL_GEQUAL : GL_ALWAYS); }
                if (kws[k] != lw || khs[k] != lh) {
                    lw = kws[k]; lh = khs[k];
                    TM[0] = 4096 >> lw; TM[5] = 4096 >> lh;  /* (texels * 16) / (16 * size), GL_FIXED */
                    gl_loadmatrixx(TM);
                }
                if (kid[k] != lastid) { lastid = kid[k]; gl_bindtex(GL_TEXTURE_2D, kid[k] & 0x0FFFFFFFu); }
#ifdef MESH_VIS
                gl_disable(GL_TEXTURE_2D);              /* bench: the list's faces flat, by class */
                if (z) gl_color4x(FX, 0, 0, FX); else gl_color4x(0, FX, 0, FX);   /* texz red, painted green */
#endif
                gl_drawelements(GL_TRIANGLES, (int)(o - first), GL_UNSIGNED_SHORT, I + first);
                calls++;
            }
            nr = 0;
            if (t == n) break;                       /* the end */
        }
    }
#ifdef MESH_VIS
    gl_enable(GL_TEXTURE_2D); gl_color4x(FX, FX, FX, FX);
#endif
    gl_loadidentity();                               /* the texture matrix */
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(PX_OFF_ALL, VP_W*FX + PX_OFF_ALL, VP_H*FX - PX_OFF_ALL, -PX_OFF_ALL, -FX, FX);      /* bring-up's */
    gl_matrixmode(GL_MODELVIEW);
    gl_depthfunc(GL_GEQUAL);                         /* bring-up's */
    gl_disable(GL_CULL_FACE); gl_disable(GL_DEPTH_TEST);
    m->active = n > lost || nobj;
    m->nk = nk;
#ifdef A4_ROWSTAT
    {   /* bench (round 50): census [70] the list's texture keys (texture x texz) a frame, [71] its draw
         * calls, [72] frames, [73] faces drawn */
        volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
        uint32_t keys = 0, seen[2 * MESH_NK / 32];
        for (uint32_t j = 0; j < 2 * MESH_NK / 32; j++) seen[j] = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (K[i] == 0xFFu) continue;
            uint32_t k = K[i] | ((T[i] & 2u) << 6);
            if (!(seen[k >> 5] & (1u << (k & 31u)))) { seen[k >> 5] |= 1u << (k & 31u); keys++; }
        }
        ck[70] += keys; ck[71] += calls; ck[72]++; ck[73] += n - lost;
    }
#endif
    s->prims += n - lost;                            /* the frame has begun: no second clear */
    s->miny = 0; s->maxy = VP_H - 1;                 /* rows unknown without projecting: all */
    A4_PERF[PF_MESH] += n - lost; A4_PERF[PF_MKEYS] += calls; A4_PERF[PF_MLOST] += lost;
#if defined(A4_RUNDIAG) || defined(A4_TEL)
    ((volatile uint32_t *)0x00412000u)[4] += calls;  /* draw calls this frame */
#endif
    A4_PERF[PF_MDRAW] += a4_ntick() - t0;
}
#endif

static void quad_push(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                      int32_t S0, int32_t T0, int32_t S1, int32_t T1, uint32_t id, int32_t zw);
#ifdef A4_GPUSKY
/* Round 54: the backdrop on the GPU. The sky routine +35FDA (the game's own math, unchanged) draws a top
 * fill, the band (a memmove a row from a 512 x 128 image, two where it wraps) and, when its flag is set,
 * a bottom fill. a4_tramp.s sends its stores here: the first store of a frame decides (sky_decide);
 * recording, each store is kept and skipped (a4_sky_*: 1), and at the frame's first triangle, after the
 * clear, sky_frame_begin draws them on the GPU -- the image as a 565 texture 1:1 (NEAREST, texel edges on
 * pixel edges), the fills flat -- before the mesh list. Any store or layout it cannot draw replays what
 * was recorded in software (sky_replay) and the frame is software's, as before; so does anything that
 * would draw into the surface in software before a GPU frame began (the hook, a billboard, a fill, the
 * flush). In a GPU frame a triangle left to software forces the composite first (as a billboard left to
 * software does), so it lands on the GPU's picture. A4_SKYCHECK (bench): the routine's stores run too,
 * the GPU's backdrop is read back and compared with them, and the surface's rows are hashed at the
 * frame's first triangle and again at its composite (what software drew in between would be lost).
 * Census 0x412D00: [67] frames with the GPU's backdrop, [68] frames whose sky stayed software (decided or
 * replayed), [69] composites forced by a triangle left to software, [58] texture uploads, [59] of them the
 * same image's pixels changed, [62] the image's pixels, [63] the surface. */
#ifdef A4_SKYCEN
#error "A4_GPUSKY counts at 0x412D00 [58..63], A4_SKYCEN's words"
#endif
#if defined(A4_SKYPUTCHECK) && (!defined(A4_SKYCHECK) || !defined(A4_SKYSTORESKIP))
#error "A4_SKYPUTCHECK: A4_SKYCHECK's comparison of the skipped stores as sky_put writes them (with A4_SKYSTORESKIP)"
#endif
#if defined(A4_SKYCHECK) && !defined(A4_SKYPUTCHECK)
#define SKY_SKIP 0
#elif defined(A4_SKYCHECK)
#define SKY_SKIP 1                                  /* bench (round 89): the stores skipped and put by sky_put at the check */
#endif
#ifdef A4_SKYCHECK
#if defined(A4_SKYCEN) || defined(A4_MESHMEMO)
#error "A4_SKYCHECK keeps its row hashes at 0x460000 (A4_SKYCEN's bitmap, the memo's home) and counts at 0x412D00 [50..57]"
#endif
#define SKYRH ((volatile uint32_t *)0x00460000u)    /* 240 row hashes and the armed word */
#elif defined(A4_SKYSTORESKIP)
/* Round 89 (C98): the routine's stores skipped again (round 88's first C89 did, as a bench switch then). The rows they
 * fill are the GPU's backdrop rows, all overwritten by the composite; since A4_M1SKY the player's paint is made once
 * (its reflection captured from the composite), so its table no longer reads them every frame (m1_rebakes 0 with the
 * skip; the read watch from the first store to the composite, rg97 / rg97at / rg98rev: only pixel blends that write
 * back what they read, none above row 79 in night Paris, none at all on the six career tracks). The one
 * reader left, a mode-1 bake on the screen's table (the near-cut paint faces in reverse), gets the stores put first
 * (sky_due). The three band memmoves (+36124 / +36152 / +3615E, euser's block copy) were 4% of the frame. */
#define SKY_SKIP 1
#else
/* Round 88: the routine's own stores run as well (as A4_SKYCHECK's do). The screen's top rows are a table the game
 * reads in the frame: the player's car paint is a 256 x 256 mode-1 texture whose table is the screen surface itself
 * (entries 0x33..0x5338, rows 0-66 -- its reflection of the sky). With the stores skipped those rows held the last
 * frame's composited picture, HUD and all: the reflection wrong and the texture baked again every few frames (C89's
 * texture uploads, m1_rebakes 0 -> 165, mw88). The GPU still draws the backdrop, and the copies within its rows stay
 * skipped: the composite overwrites the rows with the GPU's pixels, the same as the routine's. */
#define SKY_SKIP 0
#endif
#define SKYCK2 ((volatile uint32_t *)0x00412D00u)
void a4_gl_flush(void);
static uint32_t sky_udiv(uint32_t a, uint32_t b, uint32_t *rem)
{
    uint32_t q = 0, r = 0;
    for (int i = 31; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1u);
        if (r >= b) { r -= b; q |= 1u << i; }
    }
    if (rem) *rem = r;
    return q;
}
static void sky_decide(const uint32_t *rsp)
{
    volatile struct skys *k = SKYS;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    const uint32_t *ctx = (const uint32_t *)rsp[0x54 / 4], *arg0 = (const uint32_t *)rsp[0x4c / 4];
    const uint32_t *scr = (const uint32_t *)rsp[0x48 / 4];          /* the screen's width and height words */
    k->fb = ctx[0x4c / 4]; k->hdr = arg0[8 / 4]; k->flag = rsp[0x70 / 4];
    k->top_b = 0; k->bot_b = 0; k->nrun = 0; k->yb = 0;
#if SKY_SKIP
    k->put = 0;
#endif
    const uint16_t *hd = (const uint16_t *)k->hdr;
    uint32_t why = 0;
    if (a4_gl_iat_ptr()[0] < 0x10000u || s->up != A4_GL_MAGIC) why = 1;      /* no GL */
    else if (s->prims != 0) why = 2;                                          /* inside a GPU frame */
    else if (k->fb != *(volatile uint32_t *)A4_GL_BB) why = 3;                /* not the surface composited into */
    else if (!s->abits) why = 4;                                              /* no drawn-mask to composite by */
    else if (*(const uint32_t *)scr[0x10 / 4] != VP_W || *(const uint32_t *)scr[0x14 / 4] != VP_H) why = 5;
    else if (!hd || ((uint32_t)(uintptr_t)hd & 3u) || hd[0] < 2u || hd[0] > 1024u || (hd[0] & 1u) || !hd[1]
             || hd[1] > 1024u || !((const uint32_t *)hd)[4] || (((const uint32_t *)hd)[4] & 3u)) why = 6;
#ifdef A4_ABCYCLE14
    else if (!(s->fmode & AB_GPUSKY)) why = 7;                                 /* this window's baseline */
#endif
    /* round 88: +3059E (Dubai's sun and its flare) is drawn by software under the GPU's picture, where only the sky
     * shows it -- under the GPU's own sky it would be hidden: the sky stays software for 128 frames after a call
     * (the first frame of a sun coming into view still loses it) */
    else if (k->bb2n && s->frames - k->bb2f < 128u) why = 8;
    k->why = why;
    k->state = why ? SK_SW : SK_REC;
#ifdef A4_SKYRGATE
    /* bench (round 89): the EKA2L1_WATCHGATE word open from the frame's first recorded sky store to the composite (or
     * the stores' replay), so an EKA2L1_RWATCH over the surface names every read of the rows the skipped stores leave
     * holding the last frame (A4_SKYSTORESKIP) */
    if (!why) *(volatile uint32_t *)0x005C30F0u = 1u;
#endif
    if (why) SKYCK2[68]++;
    if (why == 8) SKYCK2[64]++;                  /* census [64]: frames whose sky stayed software for a sun (why 8) */
}
#if SKY_SKIP
#ifdef A4_SKYPUTMUTANT
#define SKY_PUT_ROWS(k, i) ((k)->rows[i] - ((SKYCK2[50] & 63u) == 7u && (i) == 0u ? 1u : 0u))   /* bench: the put check's own test */
#else
#define SKY_PUT_ROWS(k, i) ((k)->rows[i])
#endif
/* a band row as the routine's memmove copies it: n bytes (a multiple of 4), both ends halfword-aligned -- by words
 * where the two agree mod 4 (round 89: the halfword loop made a replay ~0.2% of pf98's frame) */
static void sky_put_row(uint32_t d, uint32_t q, uint32_t n)
{
    if (((d ^ q) & 3u) == 0u) {
        if (d & 2u) { *(volatile uint16_t *)d = *(const uint16_t *)q; d += 2u; q += 2u; n -= 2u; }
        for (; n >= 4u; n -= 4u, d += 4u, q += 4u) *(volatile uint32_t *)d = *(const uint32_t *)q;
        if (n) *(volatile uint16_t *)d = *(const uint16_t *)q;
    } else
        for (; n; n -= 2u, d += 2u, q += 2u) *(volatile uint16_t *)d = *(const uint16_t *)q;
}
/* the stores recorded so far, in software (in the routine's order: top fill, band, bottom fill) */
static void sky_put(volatile struct skys *k)
{
    if (k->top_b) for (volatile uint32_t *p = (volatile uint32_t *)k->top_a; p < (volatile uint32_t *)k->top_b; p++) *p = k->top_c;
    for (uint32_t i = 0; i < k->nrun; i++)
        for (uint32_t r = 0; r < SKY_PUT_ROWS(k, i); r++) sky_put_row(k->dst[i] + r * 2u * VP_W, k->src[i] + r * k->sst[i], k->n[i]);
    if (k->bot_b) for (volatile uint32_t *p = (volatile uint32_t *)k->bot_a; p < (volatile uint32_t *)k->bot_b; p++) *p = k->bot_c;
    k->put = 1;
#ifdef A4_SKYRGATE
    *(volatile uint32_t *)0x005C30F0u = 0u;          /* bench: the rows are the routine's again */
#endif
}
#endif
static void sky_replay(volatile struct skys *k)
{
#if SKY_SKIP
    if (!k->put) sky_put(k);
#endif
    k->state = SK_SW;
    SKYCK2[68]++;
}
#ifdef SKY_DUE
/* Round 89. A mode-1 bake (tex_make, or the re-bake's signature) is about to read the screen's back buffer as its table
 * -- the reflection's source rows 0-66, the game's near-cut paint faces in reverse (A4_M1HOOK leaves them var 1) -- in
 * a frame whose sky stores were skipped: those rows still hold the last frame's picture, HUD and all (round 88's
 * C89). In a GPU frame the recorded stores are put first, once a frame (census 0x412D00 [75]); before one began,
 * the sky goes software as for any software write then ([76]). A software write into those rows between the
 * routine and the bake (the composite overwrites them all the same) is put over -- the table holds the routine's sky
 * where SKY_SKIP 0's held that write. After a flush the rows are the composite's, as they were. */
static void sky_due(void)
{
    volatile struct skys *k = SKYS;
    if (k->put || ((volatile struct glr *)A4_GL_SCRATCH)->flushed) return;
    if (k->state == SK_GPU) { sky_put(k); SKYCK2[75]++; }
    else if (k->state == SK_REC) { sky_replay(k); SKYCK2[76]++; }
}
#endif
int a4_sky_top(const uint32_t *blk)                 /* r0 the fill's end, r1 its colour pair, r4 its start */
{
    volatile struct skys *k = SKYS;
    if (k->state == SK_NONE) sky_decide(blk + 8);
    if (k->state != SK_REC) return 0;
    if (k->top_b || k->nrun || k->bot_b) { sky_replay(k); return 0; }   /* a second top fill: not this layout */
    k->top_a = blk[4]; k->top_b = blk[0]; k->top_c = blk[1];
    return SKY_SKIP;
}
int a4_sky_bot(const uint32_t *blk)                 /* r0 the fill's end, r1 its colour pair, r4 its start */
{
    volatile struct skys *k = SKYS;
    if (k->state == SK_NONE) sky_decide(blk + 8);
    if (k->state != SK_REC) return 0;
    if (k->bot_b) { sky_replay(k); return 0; }
    k->bot_a = blk[4]; k->bot_b = blk[0]; k->bot_c = blk[1];
    return SKY_SKIP;
}
int a4_sky_mv(const uint32_t *blk)                  /* memmove(r0, r1, r2), from the call at lr */
{
    volatile struct skys *k = SKYS;
    if (k->state == SK_NONE) sky_decide(blk + 8);
    if (k->state != SK_REC) return 0;
    uint32_t dst = blk[0], src = blk[1], n = blk[2], lr = blk[7], i;
    if (k->bot_b) { sky_replay(k); return 0; }      /* a band row after the bottom fill: not this layout */
    for (i = 0; i < k->nrun; i++) if (k->lr[i] == lr) break;
    if (i == k->nrun) {
        if (i == 3u || !n || (n & 3u)) { sky_replay(k); return 0; }
        k->lr[i] = lr; k->dst[i] = dst; k->src[i] = src; k->n[i] = n; k->rows[i] = 1; k->sst[i] = 0;
        k->nrun = i + 1u;
        return SKY_SKIP;
    }
    uint32_t r = k->rows[i];
    if (r == 1u) k->sst[i] = src - k->src[i];
    if (n != k->n[i] || dst != k->dst[i] + r * 2u * VP_W || src != k->src[i] + r * k->sst[i] || r >= VP_H) {
        sky_replay(k); return 0;
    }
    k->rows[i] = r + 1u;
    return SKY_SKIP;
}
/* the image as a texture (a power of two each way, the image in its corner), uploaded when its pixels,
 * size or a sample of 64 of its texels changed */
static int sky_tex(volatile struct skys *k)
{
    const uint16_t *hd = (const uint16_t *)k->hdr;
    uint32_t w = hd[0], h = hd[1], pix = ((const uint32_t *)hd)[4], wh = w | (h << 16);
    const uint16_t *px = (const uint16_t *)(uintptr_t)pix;
    uint32_t hs = 0x811C9DC5u, tot = w * h, step = (tot >> 6) | 1u;
    for (uint32_t i = 0; i < tot; i += step) hs = (hs ^ px[i]) * 16777619u;
    if (k->tex && k->tpix == pix && k->twh == wh && k->thash == hs) return 1;
    SKYCK2[58]++;                                   /* uploads; [59] of them the same image changed */
    if (k->tex && k->tpix == pix && k->twh == wh) SKYCK2[59]++;
    SKYCK2[62] = pix;
    uint32_t lw = 0, lh = 0, id = k->tex;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    if (!id) { gl_gentex(1, &id); if (!id) return 0; k->tex = id; }
    for (int e = 0; e < 8 && gl_geterror(); e++) {}
    gl_bindtex(GL_TEXTURE_2D, id);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    gl_teximage(GL_TEXTURE_2D, 0, GL_RGB, (int)(1u << lw), (int)(1u << lh), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 0);
    gl_texsubimage(GL_TEXTURE_2D, 0, 0, 0, (int)w, (int)h, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, px);
    if (gl_geterror()) { k->twh = 0; return 0; }
    k->tw2 = lw; k->th2 = lh; k->tpix = pix; k->twh = wh; k->thash = hs;
    return 1;
}
struct skq { int32_t x0, y0, x1, y1, S0, T0, S1, T1; uint32_t id; };
/* the recorded stores as quads (at most 4), or -1 when they are not the routine's layout: the top fill
 * from the surface's start to the band, the band's runs side by side across whole rows, the bottom fill
 * (when its flag is set) from there to the surface's end */
static int sky_layout(volatile struct skys *k, struct skq *q)
{
    const uint32_t fb = k->fb, RB = 2u * VP_W;
    const uint16_t *hd = (const uint16_t *)k->hdr;
    const uint32_t w = hd[0], h = hd[1], pix = ((const uint32_t *)hd)[4];
    uint32_t t = 0, rem, R = 0, x = 0;
    int nq = 0;
    if (k->top_b) {
        if (k->top_a != fb || k->top_b < fb || (k->top_c >> 16) != (k->top_c & 0xFFFFu)) return -1;
        t = sky_udiv(k->top_b - fb, RB, &rem);
        if (rem || t > VP_H) return -1;
        if (t) q[nq++] = (struct skq){ 0, 0, VP_W, (int32_t)t, 0, 0, 0, 0, (KIND_FLAT << 28) | (k->top_c & 0xFFFFu) };
    }
    for (uint32_t i = 0; i < k->nrun; i++) {
        uint32_t np = k->n[i] / 2u;
        if (k->dst[i] != fb + t * RB + x * 2u) return -1;
        if (i == 0) R = k->rows[0]; else if (k->rows[i] != R) return -1;
        if ((R > 1u && k->sst[i] != 2u * w) || k->src[i] < pix) return -1;
        uint32_t ir = sky_udiv(k->src[i] - pix, 2u * w, &rem), ic = rem / 2u;
        if ((rem & 1u) || ic + np > w || ir + R > h || x + np > VP_W) return -1;
        q[nq++] = (struct skq){ (int32_t)x, (int32_t)t, (int32_t)(x + np), (int32_t)(t + R),
                                (int32_t)(ic << (16u - k->tw2)), (int32_t)(ir << (16u - k->th2)),
                                (int32_t)((ic + np) << (16u - k->tw2)), (int32_t)((ir + R) << (16u - k->th2)),
                                (KIND_TEX << 28) | k->tex };
        x += np;
    }
    if (k->nrun && x != VP_W) return -1;
    uint32_t yb = t + R;
    if (yb > VP_H) return -1;
    if (k->flag) {
        if (k->bot_b != fb + VP_H * RB || k->bot_a != fb + yb * RB || (k->bot_c >> 16) != (k->bot_c & 0xFFFFu)) return -1;
        if (yb < VP_H) q[nq++] = (struct skq){ 0, (int32_t)yb, VP_W, VP_H, 0, 0, 0, 0, (KIND_FLAT << 28) | (k->bot_c & 0xFFFFu) };
        yb = VP_H;
    } else if (k->bot_b) return -1;
    k->yb = yb;
    return nq;
}
#ifdef A4_SKYCHECK
static uint32_t sky_rowhash(const volatile uint16_t *r)
{
    uint32_t hs = 0x811C9DC5u;
    for (int x = 0; x < VP_W; x++) hs = (hs ^ r[x]) * 16777619u;
    return hs;
}
/* the GPU's backdrop read back against the routine's own stores ([50] frames, [51] pixels differing,
 * [52] frames with any, [53] the first one's x | y << 16 | 1 << 31, [54] backdrop pixels left without
 * the drawn mask, [57] mutant flips), then the surface's rows hashed */
static void sky_check_begin(volatile struct skys *k)
{
    volatile uint32_t *ck = SKYCK2;
    volatile uint16_t *fb = (volatile uint16_t *)k->fb;
    uint32_t *rb = (uint32_t *)A4_GL_READBUF, bad = 0, unc = 0;
#ifdef A4_SKYPUTCHECK
    if (!k->put) sky_put(k);                        /* bench (round 89): the skipped stores as sky_due would put them */
#endif
#ifdef A4_SKYCHECK_MUTANT
    if ((ck[50] & 63u) == 7u) { fb[100 * VP_W + 5] ^= 0x0020u; ck[57]++; }   /* the check's own test */
#endif
    for (int y0 = 0; y0 < VP_H; y0 += STRIP) {
        gl_readpixels(0, y0, VP_W, STRIP, GL_RGBA, GL_UNSIGNED_BYTE, rb);
        for (int sy = 0; sy < STRIP; sy++) {
            int y = VP_H - 1 - (y0 + sy);
            if ((uint32_t)y >= k->yb) continue;
            const uint32_t *src = rb + sy * VP_W;
            for (int x = 0; x < VP_W; x++) {
                uint32_t p = src[x];
                if ((p >> 24) < 0x80u) { unc++; continue; }
                uint32_t c = ((p & 0xF8u) << 8) | ((p >> 5) & 0x07E0u) | ((p >> 19) & 0x1Fu);
                if (c != fb[y * VP_W + x]) {
                    if (!ck[51] && !bad) ck[53] = (uint32_t)x | ((uint32_t)y << 16) | 0x80000000u;
                    bad++;
                }
            }
        }
    }
    ck[50]++; ck[51] += bad; if (bad) ck[52]++; ck[54] += unc;
    for (int y = 0; y < VP_H; y++) SKYRH[y] = sky_rowhash(fb + y * VP_W);
    for (int i = 0; i < 8; i++) SKYRH[VP_H + 1 + i] = 0;
    SKYRH[VP_H] = 1;
#ifdef A4_SKYTRACE
    for (int i = 0; i < VP_H * 10; i++) {
        uint32_t hs = 0x811C9DC5u;
        for (int x = 0; x < 32; x++) hs = (hs ^ fb[(i / 10) * VP_W + (i % 10) * 32 + x]) * 16777619u;
        ((volatile uint32_t *)0x00461000u)[i] = hs;
    }
#ifndef A4_SKYTRACE_EVERY
#define A4_SKYTRACE_EVERY 16u                      /* bench: trace one checked frame in this many (1: every one) */
#endif
    ((volatile uint32_t *)0x00460400u)[0] = (ck[50] % (A4_SKYTRACE_EVERY)) == 0u;
    ((volatile uint32_t *)0x00460400u)[2] = 0;
#endif
}
/* at the composite, before it writes: [55] rows software changed since the first triangle (other than
 * the rows of its copies kept by design), [56] frames */
static void sky_check_end(uint32_t bb)
{
    volatile uint32_t *ck = SKYCK2;
    if (!SKYRH[VP_H]) return;
    SKYRH[VP_H] = 0;
    volatile uint16_t *fb = (volatile uint16_t *)bb;
#ifdef A4_SKYCHECK_MUTANT
    if ((ck[50] & 63u) == 9u) { fb[60 * VP_W + 7] ^= 0x0001u; ck[57]++; }
#endif
    uint32_t ch = 0;
    for (int y = 0; y < VP_H; y++)
        if (!(SKYRH[VP_H + 1 + (y >> 5)] & (1u << (y & 31)))) ch += SKYRH[y] != sky_rowhash(fb + y * VP_W);
    ck[55] += ch; if (ch) ck[56]++;
#ifdef A4_SKYTRACE
    ((volatile uint32_t *)0x00460400u)[0] = 0;
#endif
}
#ifdef A4_SKYTRACE
/* Bench: in every 16th checked frame, the backdrop's rows hashed again at every hook (1 the draw hook's
 * entry, info its flags; 2 its exit, flags | r << 31; 3 a billboard, its mode; 5 a fill; 6 the flush):
 * a change since the last one is software drawing between the two. 0x412D00 [40] intervals with a
 * change, [41] the first one's previous hook (kind << 24 | info; 0x800000: the hook returned 0), [42]
 * its next, [43] its first row | rows << 16, [44] rows changed in all, [45..49] intervals by the
 * previous hook (entry, exit, billboard, fill, flush). The rows of copies kept by design are left out,
 * as at the composite. */
#ifndef A4_SKYCHECK
#error "A4_SKYTRACE is part of A4_SKYCHECK"
#endif
static void sky_trace(uint32_t kind, uint32_t info)
{
    volatile uint32_t *t = (volatile uint32_t *)0x00460400u, *ck = SKYCK2;
    if (!t[0] || !SKYRH[VP_H] || SKYS->state != SK_GPU) return;
    volatile uint16_t *fb = (volatile uint16_t *)SKYS->fb;
    uint32_t yb = SKYS->yb, first = 0xFFFFu, n = 0;
    for (uint32_t y = 0; y < yb; y++) {
        if (SKYRH[VP_H + 1 + (y >> 5)] & (1u << (y & 31))) continue;
        uint32_t h = sky_rowhash(fb + y * VP_W);
        if (h != SKYRH[y]) { if (first == 0xFFFFu) first = y; n++; SKYRH[y] = h; }
    }
    if (n) {
        /* the change's shape: 32-pixel segments of the changed rows. [36] the first event's box (x0 | x1 << 8
         * in segments, y0 << 16 | y1 << 24), [37] its segments changed, [38] [39] every event's box, union */
        volatile uint32_t *sg = (volatile uint32_t *)0x00461000u;
        uint32_t bx0 = 99, bx1 = 0, by0 = 999, by1 = 0, nseg = 0;
        for (uint32_t y = 0; y < yb; y++) {
            if (SKYRH[VP_H + 1 + (y >> 5)] & (1u << (y & 31))) continue;
            for (uint32_t g = 0; g < 10u; g++) {
                uint32_t hs = 0x811C9DC5u;
                for (int x = 0; x < 32; x++) hs = (hs ^ fb[y * VP_W + g * 32u + (uint32_t)x]) * 16777619u;
                if (hs != sg[y * 10u + g]) {
                    sg[y * 10u + g] = hs; nseg++;
                    if (g < bx0) bx0 = g; if (g > bx1) bx1 = g; if (y < by0) by0 = y; if (y > by1) by1 = y;
                }
            }
        }
        if (!ck[40]) { ck[36] = bx0 | (bx1 << 8) | (by0 << 16) | (by1 << 24); ck[37] = nseg; ck[38] = ck[36]; ck[39] = 0; }
        else {
            uint32_t u = ck[38];
            if (bx0 < (u & 0xFFu)) u = (u & ~0xFFu) | bx0;
            if (bx1 > ((u >> 8) & 0xFFu)) u = (u & ~0xFF00u) | (bx1 << 8);
            if (by0 < ((u >> 16) & 0xFFu)) u = (u & ~0xFF0000u) | (by0 << 16);
            if (by1 > (u >> 24)) u = (u & 0x00FFFFFFu) | (by1 << 24);
            ck[38] = u;
        }
        ck[39] += nseg;
        if (!ck[40]) { ck[41] = t[2]; ck[42] = (kind << 24) | (info & 0xFFFFFFu); ck[43] = first | (n << 16); }
        ck[40]++; ck[44] += n;
        uint32_t pk = t[2] >> 24;                   /* [45] after the hook's entry, [46] its exit, [47] a billboard, [48] a fill, [49] the flush */
        if (pk >= 1u && pk <= 3u) ck[44 + pk]++; else if (pk == 5u || pk == 6u) ck[43 + pk]++;
    }
    t[2] = (kind << 24) | (info & 0xFFFFFFu) | (kind == 2u && (info >> 31) ? 0x800000u : 0u);
}
#endif
#endif
/* at the frame's first triangle, after the clear: the recorded backdrop drawn, before the mesh list */
static void sky_frame_begin(volatile struct glr *s)
{
    volatile struct skys *k = SKYS;
    if (k->state != SK_REC) return;
    struct skq q[4];
    int nq;
    if (k->fb != *(volatile uint32_t *)A4_GL_BB || !sky_tex(k) || (nq = sky_layout(k, q)) < 0) { sky_replay(k); return; }
    for (int i = 0; i < nq; i++) quad_push(s, q[i].x0, q[i].y0, q[i].x1, q[i].y1, q[i].S0, q[i].T0, q[i].S1, q[i].T1, q[i].id, 0);
    { uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0; }
    s->bfill = 0;
    k->state = SK_GPU;
    SKYCK2[67]++; SKYCK2[63] = k->fb;
#ifdef A4_SKYDIMCEN
    {   /* bench (round 88, the reflection on the GPU): TIM2 [26] the image's w | h << 16, [27] the texture's log2 w |
         * log2 h << 8 | runs << 16 | quads << 24, [28..30] each run's screen x | width << 16, [31..33] its image column
         * | row << 16, [34] the band's first screen row | its rows << 16, [35] frames, [36] frames whose runs do not
         * wrap at the image's width (run 2's column 0 at run 1's end) */
        volatile uint32_t *T = tim2();
        const uint16_t *hd = (const uint16_t *)k->hdr;
        T[26] = hd[0] | (uint32_t)hd[1] << 16; T[27] = k->tw2 | k->th2 << 8 | k->nrun << 16 | (uint32_t)nq << 24;
        for (uint32_t i = 0; i < k->nrun && i < 3u; i++) {
            const struct skq *qq = 0;
            for (int j = 0; j < nq; j++) if ((q[j].id >> 28) == KIND_TEX && qq == 0) { int c = 0; for (int m = 0; m < j; m++) c += (q[m].id >> 28) == KIND_TEX; if ((uint32_t)c == i) qq = &q[j]; }
            if (!qq) continue;
            T[28 + i] = (uint32_t)qq->x0 | (uint32_t)(qq->x1 - qq->x0) << 16;
            T[31 + i] = ((uint32_t)qq->S0 >> (16u - k->tw2)) | ((uint32_t)qq->T0 >> (16u - k->th2)) << 16;
            T[34] = (uint32_t)qq->y0 | (uint32_t)(qq->y1 - qq->y0) << 16;
        }
        T[35]++;
        if (k->nrun == 2u && ((T[32] & 0xFFFFu) != 0u || (T[29] & 0xFFFFu) != (T[28] >> 16))) T[36]++;
    }
#endif
#ifdef A4_SKYCHECK
    sky_check_begin(k);
#endif
#ifdef A4_SKYGATE
    /* bench (round 88): the emulator's EKA2L1_WATCHGATE word -- open from here to the composite, so a watch on
     * the backdrop's rows names what software writes there in a GPU frame (FRC4's spare words, 0x5C30F0) */
    *(volatile uint32_t *)0x005C30F0u = 1u;
#endif
}
/* the hook left a triangle to software (r 0); took: the GPU drew it too (a blended copy kept below the
 * backdrop's rows) */
static void sky_sw_draw(const uint32_t *gctx, int took)
{
    volatile struct skys *k = SKYS;
    if (k->state == SK_REC) { sky_replay(k); return; }      /* no GPU frame began: the backdrop first */
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (k->state == SK_GPU && !took && !s->flushed && gctx[0x4c / 4] == *(volatile uint32_t *)A4_GL_BB) {
        SKYCK2[69]++;
        a4_gl_flush();                              /* onto the GPU's picture, and software from here */
    }
}
#endif
#ifdef A4_GLDYN
extern const int32_t a4_rlib_load, a4_rlib_lookup;   /* a4_gl.s: (the game's import slot) - (the word) */
typedef int (*gld_load_fn)(void *, const void *, const void *);   /* RLibrary::Load(const TDesC &, const TDesC &) */
typedef void *(*gld_lookup_fn)(const void *, int);                /* RLibrary::Lookup(TInt) const */
struct gld_des { uint32_t len; const void *p; };      /* a TPtrC16: EPtrC (1) << 28 | length, the text */
/* once, at the hook's first triangle: libgles_cm loaded and a4_gl_iat's ordinals resolved into GLD, or nothing */
static void gl_dyn_link(void)
{
    volatile uint32_t *G = GLD;
    G[0] = 0x31444C47u; G[1] = 2u;                  /* 'GLD1'; failed until every slot is resolved */
    gld_load_fn load = *(gld_load_fn const *)((uint32_t)(uintptr_t)&a4_rlib_load + (uint32_t)a4_rlib_load);
    gld_lookup_fn lookup = *(gld_lookup_fn const *)((uint32_t)(uintptr_t)&a4_rlib_lookup + (uint32_t)a4_rlib_lookup);
#ifdef A4_GLDYN_FAIL
    const char *c = "libgles_xx.dll";               /* bench: a library no phone has */
#else
    const char *c = "libgles_cm.dll";
#endif
    uint16_t nm[16]; int n = 0;
    while (c[n] && n < 16) { nm[n] = (uint16_t)(uint8_t)c[n]; n++; }
    struct gld_des dn = { (1u << 28) | (uint32_t)n, nm }, dp = { 1u << 28, nm };   /* the name; an empty path */
    uint32_t lib = 0;
    const int r = load(&lib, &dn, &dp);
    if (r) { G[3] = (uint32_t)r; return; }
    G[2] = lib;
    const volatile uint32_t *ord = (a4_gl_iat_ptr)();   /* the ordinals, as a4_gl.s holds them */
    for (uint32_t i = GLD_N; i-- > 0u; ) {          /* [0] last: until then every GL path reads "no GL" */
#ifdef A4_GLDYN_MISSORD
        void *f = lookup(&lib, i == (A4_GLDYN_MISSORD) ? 999 : (int)ord[i]);   /* bench: one slot asks an ordinal past
                                                                                * the library's 175 */
#else
        void *f = lookup(&lib, (int)ord[i]);
#endif
        if (!f) { G[3] = 0x10000u | i; for (uint32_t k = i + 1u; k < GLD_N; k++) G[4u + k] = 0; return; }
        G[4u + i] = (uint32_t)(uintptr_t)f;
    }
    G[1] = 1u;
}
#endif
static int draw_prim_take(uint32_t *gctx, uint32_t *desc, uint32_t flags)
{
#ifdef A4_GLDYN
    if (GLD[1] == 0u || GLD[0] != 0x31444C47u) gl_dyn_link();   /* the library, once: before the first "no GL" test */
#endif
    volatile uint32_t *iat = a4_gl_iat_ptr();
#ifdef A4_FLAGHIST
    /* mode census: every draw_primitive by (flags, ctx[0x64] -- the per-object span
     * mode the transparent/opaque spans switch on). Table at 0x412D00 (clear of the
     * telemetry's draw-call census at 0x412000; a4_tel.c appends it to each capture):
     * [0]=n, then n entries (flags, mode, count), max 40; [121] = calls that found the
     * table full. Counted before anything else, so taken and software calls alike. */
    {
        volatile uint32_t *fh = (volatile uint32_t *)0x00412D00u;
        uint32_t md = gctx[0x64 / 4], nn = fh[0], i;
        for (i = 0; i < nn; i++) if (fh[1+i*3] == flags && fh[2+i*3] == md) break;
        if (i == nn) { if (nn < 40u) { fh[1+i*3] = flags; fh[2+i*3] = md; fh[3+i*3] = 0; fh[0] = nn + 1; } else i = 99; }
        if (i < 40u) fh[3+i*3]++; else fh[121]++;
    }
#endif
    if (iat[0] < 0x10000u) return 0;
#ifdef A4_PLD
    /* round 23: the hook's phone time is mostly its first touch of the game's per-triangle
     * data (round 22). Ask for the three vertex records and the texture descriptor at once,
     * so their misses overlap; desc+0x30 may be a flat colour (PLD never faults). */
    if (((volatile struct glr *)A4_GL_SCRATCH)->fmode & AB_PLD) {
        __builtin_prefetch((const void *)desc[3]); __builtin_prefetch((const void *)desc[6]);
        __builtin_prefetch((const void *)desc[9]); __builtin_prefetch((const void *)desc[12]);
    }
#endif
    /* Which rasterizer the game would use: draw_primitive (0x300AE) tests flags in the
     * order 0x2, 0x1, 0x8, 0x10, 0x20, 0x40, 0x100, else the default (MBX.md). Anything
     * left to software is drawn ON TOP of the previous frame's GPU image (it lands after
     * the composite), whatever the game's draw order says -- so every class taken here
     * is one less source of things showing through walls. */
    uint32_t kind;
    int m1 = 0;                                     /* default span in its mode 1 (tex_index) */
    if (flags & 2u) {
        /* 0x2fbdc: untextured, the colour in desc+0x30 (its low half; a zero word draws
         * nothing). Solid when neither 0x4 nor 0x8 (span 0x33b46); 0x4 is a 50% blend
         * (0x33b86), 0x8 a stipple (0x33c44) -- those two stay software: blending on the
         * GPU would mix with the sentinel where the GPU drew nothing. A race uses only
         * the solid one (0x20002, 1.6% of calls: the grey/khaki "slabs", round 9). */
#ifdef A4_TAKEFLAT
        if (flags & 0xCu) return 0;
        kind = KIND_FLAT;
#else
        return 0;
#endif
    } else if (flags & 1u) {
        /* 0x2f6fc, perspective textured. Its span depth-tests (see A4_ZBUF); the other
         * classes neither test nor write the game's 1/z buffer. */
#ifdef A4_ZBUF
        kind = KIND_TEXZ;
        if (persp_fallback(gctx, desc)) { kind = KIND_TEX; m1 = gctx[0x64 / 4] == 1u; A4_PERF[PF_AFFINE]++; }
#ifdef A4_MESHCHECK
        {   /* bench: mesh_fallback's verdict at the insert against this one at the draw --
             * A4_PERF [60] compared, [61] differing (must be 0), [62] fallbacks among them
             * (past PF_N; a4_tel.c puts them in header words 60-62 in a check build) */
            uint32_t p = (uint32_t)(uintptr_t)desc, j = mesh_hslot(p);
            while (MESH_FH[j] && MESH_FH[j] != p) j = (j + 1u) & (MESH_HN - 1u);
            if (MESH_FH[j] == p) {
                volatile uint32_t *ck = A4_PERF + 60 - 96;
                int fb = kind == KIND_TEX;
                ck[96]++; if ((MESH_FV[j] - 1) != fb) ck[97]++; if (fb) ck[98]++;
            }
        }
#endif
#else
        kind = KIND_TEX;
#endif
    } else if (flags & 8u) {
        /* 0x2f358 -> span 0x33d18: affine textured, dst + texel per channel, saturating
         * (0x10008, 0.2%: glows). GL_ONE/GL_ONE is the same sum -- but over the sentinel
         * (pixels whose content is the software layer, e.g. the sky) it adds to magenta. */
#ifdef A4_TAKEADD
        kind = KIND_ADD;
#else
        return 0;
#endif
    } else if ((flags & 0x30u) == 0x20u) {
        /* 0x2ecb4 -> span 0x33f8c: shadows, dst*12/16 (22% of calls). The span keeps a
         * screen-sized byte map so an overlap darkens once; GL_ZERO/GL_SRC_ALPHA at alpha
         * 12/16 darkens again where two shadow triangles overlap. */
#ifdef A4_TAKESHADOW
        kind = KIND_SHAD;
#ifdef A4_SHADSINK
        shad_sink(gctx, desc);
#endif
#else
        return 0;
#endif
    } else if ((flags & 0x150u) == 0x100u) {
        /* 0x2e56c -> span 0x33ea8: affine textured, dst + (T - dst) * a/16 with a the top
         * nibble of a byte alpha map at desc+0x2c (per texel; no colour key). 0x14100,
         * 1.1% of a full race (the short round-9 census missed it): the roadside chevron
         * boards. RGBA8888 with alpha a*16 and SRC_ALPHA blending -- over the sentinel a
         * part-transparent texel mixes with magenta (leak.py measures it). */
#ifdef A4_TAKEALPHA
        kind = KIND_ALPHA;
#else
        return 0;
#endif
    } else if (flags & 0x150u) {
#ifdef A4_F40CEN
        {   /* bench (round 88, the black props): the 0x10 / 0x40 classes left to software -- CRK1 [40] calls with 0x40,
             * [41] with 0x10, [42] the last one's texture descriptor, [43] its +0x28 byte | w << 8 | h << 20 (w, h - 1),
             * [44] the last flags word, [45] the last span mode ctx[0x64] */
            volatile uint32_t *C = crk_get();
            const uint32_t d_ = desc[12];
            C[(flags & 0x40u) ? 40 : 41]++; C[42] = d_; C[44] = flags; C[45] = gctx[0x64 / 4];
            if (d_ && !(d_ & 3u)) C[43] = GO8(d_ + 0x28u) | (GO32(d_ + 4u) & 0xFFFu) << 8 | (GO32(d_ + 8u) & 0xFFFu) << 20;
        }
#endif
        return 0;                                    /* 0x10/0x40: none in a race */
    } else {
#ifdef A4_TAKEDEF
        /* The game's DEFAULT rasterizer (0x2e1c8): 0x4000, 0x104000, 0x20000, 0x10000 --
         * ~47% of all triangles in a race. Its span (0x33964) is a colour key -- texel 0
         * leaves the pixel -- which the 5551 upload + alpha test already reproduce; span
         * mode 1 (ctx[0x64]==1) also adds 1/4 of a per-scanline table colour indexed by a
         * second map, not reproduced (drawn as the plain key). Same descriptor layout as
         * flags 1. Mode 1 (ctx[0x64] == 1) is baked into its texture (m1_texel). */
        kind = KIND_TEX;
        m1 = gctx[0x64 / 4] == 1u;
#else
        return 0;
#endif
    }
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (++s->seen < START_AFTER) return 0;           /* past the intro video + menu */
    if (s->up != A4_GL_MAGIC) {
#ifdef A4_GPUCHECK
        /* round 89: no PowerVR -> the game's own renderer for the session; a bring-up that failed otherwise is tried
         * again after GPU_RETRY triangles, not at every triangle (each attempt makes EGL objects) */
        if (s->up == A4_GL_NEVER || s->seen < s->retry) return 0;
        {   const int b = bringup(s);
            if (b < 0) { s->up = A4_GL_NEVER; return 0; }
            if (!b) { s->retry = s->seen + GPU_RETRY; return 0; } }
#else
        if (!bringup(s)) return 0;                   /* glr is bss-zeroed */
#endif
        s->up = A4_GL_MAGIC;
#ifndef A4_IMM
        s->dual = 1;                                 /* see the return below */
#endif
    }
#ifdef A4_COPYCEN
    /* bench (round 89): CRK1 [44] alpha triangles reaching the take, [47] of them drawn after the composite (low half)
     * and on a second 3D target (high half); the rest of [44] less [40] left the take before lean_tail_cv's census */
    if (kind == KIND_ALPHA) {
        volatile uint32_t *C = crk_get();
        C[44]++;
        if (s->flushed) C[47]++;
        else if (s->prims != 0 && gctx[0x4c / 4] != *(volatile uint32_t *)A4_GL_BB) C[47] += 0x10000u;
    }
#endif
#ifdef A4_IMM
    /* the frame was composited already (a4_gl_hud: a billboard or the HUD has begun): a
     * triangle now is drawn after it, and the GPU's image of this frame is spent --
     * software, in the game's own order (~25 a frame: shadows and sparks among the
     * billboards, round 12) */
#ifdef A4_FLUSHPROBE
    if (s->flushed) fp_ev(4u, flags);
#endif
    if (s->flushed) { A4_PERF[PF_LATE]++; return 0; }
#endif
    if (s->prims != 0 && gctx[0x4c / 4] != *(volatile uint32_t *)A4_GL_BB) {
        A4_PERF[PF_SURF]++;                             /* a second 3D target in one frame: software */
        return 0;
    }
    if (s->prims == 0) {                                /* first prim of the frame */
#ifdef A4_FLUSHPROBE
        fp_ev(1u, s->frames);
#endif
        s->flushed = 0;
        /* The surface this frame's 3D renders into (ctx[0x4c], what the software span
         * reads): the composite writes there. It was taken only from the span itself
         * (a4_cachebb_tramp), which the GPU path stops running -- so after a race the
         * menus' garage, rendered offscreen and copied onto the screen at the start of
         * the next frame, was composited onto the SCREEN, over the 2D drawn before it
         * (round 13-14: the HOME panel and the garage's stats box and bar). */
        *(volatile uint32_t *)A4_GL_BB = gctx[0x4c / 4];
#ifdef A4_BLENDCEN
        blend_reset();                                  /* bench: a frame with no composite leaves nothing behind */
#endif
        A4_PERF[PF_MFIRST] = a4_ntick();                /* the 3D pass begins */
#ifdef A4_AGG
        agg_render(A4_PERF[PF_MFIRST]);
#endif
#if defined(A4_TEL) && defined(A4_ABCYCLE17)
        /* round 83: a4_tel.c alternates AB_MSKIP (bit 21) per window; the rest is A4_ABMODE */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~AB_MSKIP;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE16)
        /* round 57: a4_tel.c alternates AB_IDLE (bit 20, the census counting) per window; the rest is A4_ABMODE */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~1048576u;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE15)
        /* round 55: a4_tel.c steps route B's probe variant (AB_RBVAR, bits 18-19) per window; the rest is the
         * build's own A4_ABMODE (the first rb55a set PF_MODE to A4_ABMODE here, every frame: variant 0 only) */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~(3u * AB_RBVAR);
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE14)
        /* round 54: a4_tel.c alternates AB_GPUSKY per window; the rest is the build's own A4_ABMODE (the
         * frame's sky was decided at its first store, by the mode then: a window's first frame may be the
         * last one's) */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~AB_GPUSKY;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE13)
        /* round 53: a4_tel.c steps AB_FRONT x AB_MEMO per window; the rest is the build's own A4_ABMODE */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~(AB_FRONT | AB_MEMO);
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE12)
        /* round 51: a4_tel.c alternates AB_ZSKIP per window; the rest is the build's own A4_ABMODE */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~AB_ZSKIP;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE11)
        /* round 50: a4_tel.c steps AB_PX6 x AB_PXPLD per window; the rest is the build's own A4_ABMODE
         * (r49's 3118 keeps AB_HSPEC, the half-step frames, on) */
        A4_PERF[PF_MODE] |= (uint32_t)(A4_ABMODE) & ~(AB_PX6 | AB_PXPLD);
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE10)
        /* round 31: a4_tel.c alternates AB_HSPEC per window; native, skip, reorder, lean, list on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER | AB_LEAN | AB_MESH;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE9)
        /* round 26: a4_tel.c alternates AB_MESH per window; native, skip, reorder, lean on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER | AB_LEAN;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE8)
        /* round 24: a4_tel.c alternates AB_ATLAS per window; native, skip, reorder, lean on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER | AB_LEAN;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE7)
        /* round 23: a4_tel.c steps AB_PLD x AB_BIGSTRIP per window; native, skip, reorder, lean on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER | AB_LEAN;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE6)
        /* round 22: a4_tel.c alternates AB_DEFER per capture window; native, skip, reorder, lean on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER | AB_LEAN;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE5)
        /* round 21: a4_tel.c alternates AB_LEAN per capture window; native, skip, reorder on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE4)
        /* round 20: a4_tel.c alternates AB_INDEXED per capture window; native, skip, reorder on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_SKIPREP | AB_REORDER;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE3)
        /* round 19: a4_tel.c alternates AB_SKIPREP per capture window; native, reorder on */
        A4_PERF[PF_MODE] |= AB_NATIVE | AB_REORDER;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE2)
        /* a4_tel.c steps AB_SKIPREP x AB_REORDER per capture window; native readback always */
        A4_PERF[PF_MODE] |= AB_NATIVE;
        s->fmode = A4_PERF[PF_MODE];
#elif defined(A4_TEL) && defined(A4_ABCYCLE)
        s->fmode = A4_PERF[PF_MODE];                   /* a4_tel.c steps it per capture window */
#elif defined(A4_ABFRAME)
        /* bench: AB_MESH flips every A4_ABFRAME frames (from the next frame's inserts; this
         * frame draws whatever list its inserts made), for side-by-side frames of a video */
        {   uint32_t m = A4_ABMODE & ~AB_MESH;
            if ((s->frames / A4_ABFRAME) & 1u) m |= AB_MESH;
            s->fmode = m; A4_PERF[PF_MODE] = m; }
#else
        s->fmode = A4_ABMODE;
        A4_PERF[PF_MODE] = A4_ABMODE;                  /* so the capture header names it */
#endif
        s->miny = VP_H; s->maxy = 0;                    /* empty drawn-row extent */
#ifdef A4_COVREDRAW
        {   volatile struct cvr *v = CVR;               /* round 78: nothing pending from a frame cut short */
            v->pend = 0; v->cb = 0; v->magic = 0x31525643u;   /* 'CVR1', for a4_tel.c */
            for (uint32_t j = 0; j < 6u; j++) v->ob[j] = 0;
        }
#endif
#ifdef A4_SHADBATCH
        SHB->cand = 0;                                  /* round 84: no shadow bucket open (the scratch is not cleared at boot) */
#endif
#ifdef A4_ROWCHECK
        rc_miny = VP_H;
#endif
        /* Composite the previous frame's GPU image NOW, before this frame's
         * software draws (the car, the trees, the HUD) land on top of it in
         * painter's order. The old 3D->2D boundary was the frame's first
         * translucent fill, which a race frame does not have (draw-order trace,
         * MBX.md): the flush fell to the frame end and overwrote the car and
         * the bottom HUD -- the device glitch. The pbuffer still holds the
         * frame drawn at the previous frame's end. */
#ifndef A4_IMM
        { uint32_t t0 = a4_ntick(); composite_prev(s); A4_PERF[PF_COMP] += a4_ntick() - t0; }
#endif
        /* Clear for THIS frame now, after the readback of the previous one, so a
         * batch drawn mid-frame (when the batch buffers fill) is kept. The clear used
         * to be at the frame end, which erased every triangle past the batch size.
         * Alpha 0: with dst alpha (A4_IMM) only an opaque triangle sets it, so it marks
         * what the GPU covered (see composite). */
        gl_clearcolorx(FX, 0, FX, 0);                    /* magenta sentinel (see SENTINEL_*) */
        gl_clear(clear_bits(s));
        s->bfill = 0;
#ifdef A4_M1HOOK
        if (M1S->magic == M1S_MAGIC) M1S->hn = 0;      /* round 89: the second pass's list goes with the batch */
#endif
#ifdef A4_GPUSKY
        sky_frame_begin(s);                             /* the backdrop, before the list and the table */
#endif
#ifdef A4_BBRECTS
        *(volatile uint32_t *)0x00412E00u = 0;          /* a new frame's sprite rectangles */
#endif
#ifdef A4_GPUOBJ
#ifdef A4_PHTIMERS
        uint32_t tf0 = a4_ntick();
#endif
        {   TIM2_SNAP(v6); gobj_flush(s, gctx); TIM2_ADD(v6, 6u); }   /* round 60: the GPU's objects, before the list */
#ifdef A4_PHTIMERS
        {   /* round 86: CRK1 [62] the objects' flush (low 16 bits) and the cars' (high 16), ticks mod 65,536 */
            const uint32_t tf1 = a4_ntick();
            volatile uint32_t *C = crk_get();
            C[62] = (C[62] & 0xFFFF0000u) | ((C[62] + (tf1 - tf0)) & 0xFFFFu);
            tf0 = tf1;
        }
#endif
#ifdef A4_GPUCAR
        {   TIM2_SNAP(v10); gcar_flush(s, gctx); TIM2_ADD(v10, 10u); }   /* round 67: the cars, after the objects */
#ifdef A4_PHTIMERS
        {   volatile uint32_t *C = crk_get();
            C[62] += (a4_ntick() - tf0) << 16; }
#endif
#endif
#ifdef A4_BBCOV
        if ((s->frames & 255u) == 0u) a4_gobj_emit((const void *)0x00454100u);   /* bench: the sprite covers' counters */
#else
        if ((s->frames & 255u) == 0u) a4_gobj_emit((const void *)GOBJ);   /* bench: the counters */
#endif
#endif
#ifdef A4_MESH
        {   TIM2_SNAP(v18); mesh_draw(s, gctx); TIM2_ADD(v18, 18u); }   /* before any of the table's triangles */
#ifdef A4_ABFRAME
        if (MESH_ON()) quad_push(s, 0, 0, 8, 8, 0, 0, 0, 0, (KIND_FLAT << 28) | 0x07E0u, 0);   /* bench: a list frame's mark */
#endif

        /* A4_ABMARK's square is no longer pushed here: see mark_draw (a4_gl_frame) */
#endif
#ifdef A4_GPUSKY
        SKYS->p0 = s->prims;
#endif
    }

#ifdef A4_MESHCHECK
#ifdef A4_MESHSTATE
    if (MESH_ON()) {
        uint32_t p = (uint32_t)(uintptr_t)desc, j = mesh_hslot(p);
        while (MESH_H[j] && MESH_H[j] != p) j = (j + 1u) & (MESH_HN - 1u);
        if (MESH_H[j] == p) {
            volatile uint32_t *c = MESH_SC;
            uint32_t n = MESH_HX[j] & 0x7FFFu;
            const int16_t *cv = MESH_V + n * 18u;
            c[0]++;
            {   uint32_t md = gctx[0x64 / 4];       /* the span mode the table draws it in */
                c[12 + (md < 3u ? md : 3u)]++;
                if (md && c[48] < 7u) { c[49 + c[48] * 2] = p | (md & 3u); c[50 + c[48] * 2] = desc[12]; c[48]++; } }
            if (MESH_HX[j] & 0x8000u) c[9]++;       /* the walk drew it already this frame */
            else { MESH_HX[j] |= 0x8000u; c[11]++; }  /* distinct faces the walk drew */
            uint32_t tw = MESH_T[n] & ~3u;
            if (desc[12] != tw) { c[1]++; mesh_sc_case(p, 1u, tw, desc[12]); }
            if (desc[1] != 0x4001u && desc[1] != 0x4000u && desc[1] != 0x104000u) { c[4]++; mesh_sc_case(p, 4u, 0, desc[1]); }
            for (uint32_t k = 0; k < 3u; k++) {
                const int32_t *v = (const int32_t *)desc[3 + k * 3];
                if ((int16_t)desc[4 + k * 3] != cv[k * 6 + 3] || (int16_t)desc[5 + k * 3] != cv[k * 6 + 4]) {
                    c[2]++; mesh_sc_case(p, 2u | (k << 8), (uint16_t)cv[k * 6 + 3] | ((uint32_t)(uint16_t)cv[k * 6 + 4] << 16), (desc[4 + k * 3] & 0xFFFFu) | (desc[5 + k * 3] << 16));
                    break;
                }
                if ((int16_t)v[3] != cv[k * 6] || (int16_t)v[4] != cv[k * 6 + 1] || (int16_t)v[5] != cv[k * 6 + 2]) {
                    c[3]++; mesh_sc_case(p, 3u | (k << 8), (uint16_t)cv[k * 6 + 2], (uint32_t)v[5]);
                    break;
                }
            }
        }
    }
#endif
    if (MESH_ON() && MESH->n && mesh_has((uint32_t)(uintptr_t)desc)) return 0;   /* the list drew it on the GPU
                                                                         * (an object-only frame: its hash is stale) */
#endif
#ifdef A4_SWONLY
    /* reference build: GL up and the frame counted (so telemetry captures it), but
     * nothing drawn on the GPU -- every triangle is the game's own software, i.e. the
     * stock picture, for comparing captures against */
    s->prims++;
    return 0;
#endif
    uint32_t tsaddr = desc[0x30 / 4];               /* texture descriptor, or flat colour */
    if (!tsaddr && kind != KIND_SHAD) return 0;
#ifdef A4_SHADBATCH
    const int shad = kind == KIND_SHAD;             /* round 84: the class, before a bench colour replaces it */
#endif
#ifdef A4_SHADVIS
    if (kind == KIND_SHAD) { kind = KIND_FLAT; tsaddr = 0x07E0u; }   /* bench (round 83): the shadow class solid green */
#endif
#ifdef A4_GLOWVIS
    if (kind == KIND_ADD) { kind = KIND_FLAT; tsaddr = 0x07FFu; }    /* bench (round 89, r91m): the game's additive triangles cyan */
#endif
#ifdef A4_CLASSVIS
    /* bench (round 83): the stream's classes by colour -- 0x20000 green, 0x20002 blue, the near clip's (bit 27) red,
     * the shadows (0x20) yellow */
    if (flags == 0x20000u) { kind = KIND_FLAT; tsaddr = 0x07E0u; }
    else if (flags == 0x20002u) { kind = KIND_FLAT; tsaddr = 0x001Fu; }
    else if (flags & 0x08000000u) { kind = KIND_FLAT; tsaddr = 0xF800u; }
    else if (kind == KIND_SHAD) { kind = KIND_FLAT; tsaddr = 0xFFE0u; }
#endif
#if defined(A4_DEFER) && !defined(A4_M1VIS) && !defined(A4_SEQDUMP) && !defined(A4_VTXDUMP)
    if ((s->fmode & (AB_DEFER | AB_REORDER)) == (AB_DEFER | AB_REORDER)) return defer_take(s, gctx, desc, kind, m1, tsaddr);
#endif
#ifdef A4_CARSOLO
    s->prims++; s->miny = 0; s->maxy = VP_H - 1;    /* bench (round 84, Dubai): the stream left to software -- the frame */
    return 0;                                       /* begun once, every row composited: the GPU's own picture */
#endif
#ifdef A4_SHADBATCH
    if (shad && (s->fmode & AB_LEAN)) {
#ifdef A4_SHADCHECK
        shb_check(s, desc);                         /* bench: the list's record against the game's draw */
#else
#ifdef A4_PHTIMERS
        const uint32_t ts0 = a4_ntick();
#endif
        TIM2_SNAP(v22);
        const int r = shb_draw(s, gctx, desc, kind, tsaddr);   /* round 84: a shadow bucket's trigger draws the bucket */
        TIM2_ADD(v22, 22u);
#ifdef A4_PHTIMERS
        if (r >= 0) crk_get()[63] += a4_ntick() - ts0;  /* round 86: CRK1 [63] the shadow's draws, ticks */
#endif
        if (r >= 0) return r;
#ifdef A4_SHADLATE
        if (shs_take_face(s, desc)) return 1;     /* r91j: a face the insert left to the table, into the span shadow */
#endif
#endif
    }
#endif
#ifdef A4_SHADLATECHK
    shlk_face(s, desc, kind, flags);                /* bench: a face after a held-back sprite, over it */
#endif
#if defined(A4_LEAN) && !defined(A4_M1VIS) && !defined(A4_SEQDUMP) && !defined(A4_VTXDUMP)
#ifdef A4_DUALCAP
    if (s->fmode & AB_LEAN) { lean_tail(s, gctx, desc, kind, m1, tsaddr); return 0; }   /* software draws it all */
#else
    if (s->fmode & AB_LEAN) return lean_tail(s, gctx, desc, kind, m1, tsaddr);
#endif
#endif
    int wsh = 0, hsh = 0;
    uint32_t id;                                    /* the triangle's TEXID word */
#ifdef A4_M1VIS
    /* diagnosis: mode-1 triangles of a texture of 64K texels or more, flat red */
    if (m1 && (((uint32_t *)tsaddr)[1] + 1) * (((uint32_t *)tsaddr)[2] + 1) >= 65536u) kind = KIND_FLAT, tsaddr = 0xF800u;
#endif
    if (kind == KIND_SHAD) {
        id = KIND_SHAD << 28;                       /* desc+0x30 unused by 0x33f8c */
    } else if (kind == KIND_FLAT) {
        id = (KIND_FLAT << 28) | (tsaddr & 0xFFFFu);
    } else {
        uint32_t *ts = (uint32_t *)tsaddr;
        uint32_t tw = ts[1] + 1, th = ts[2] + 1;
        wsh = tw ? 31 - __builtin_clz(tw) : 0;      /* floor(log2), as the shift loops it replaces */
        hsh = th ? 31 - __builtin_clz(th) : 0;
        DARKPATH(7u);
        int ti = tex_index(s, tsaddr, m1 && kind != KIND_ALPHA ? (const uint16_t *)gctx[0x5c / 4] : 0,
                           m1 && kind != KIND_ALPHA ? m1_table(gctx) : 0, kind == KIND_ALPHA ? 2 : m1);
        if (ti < 0) return 0;
        /* colorkey sprites are GPU-drawn with alpha test (5551 upload), so no software
         * fallback -- s->cache_tr is kept for diagnostics only. */
        id = (kind << 28) | s->cache_id[ti];
    }

    int16_t p[6];
    int32_t uv[3 * UVC];
    const uint32_t voff[3] = { 0x0C, 0x18, 0x24 };
    for (int i = 0; i < 3; i++) {
        uint32_t *vp = (uint32_t *)desc[voff[i] / 4];
        p[i*2]   = (int16_t)(int32_t)vp[0];
        p[i*2+1] = (int16_t)(int32_t)vp[1];
        int32_t un = 0, vn = 0;                     /* flat/shadow triangles sample nothing */
        if (kind == KIND_TEX || kind == KIND_TEXZ || kind == KIND_ADD || kind == KIND_ALPHA) {
            un = ((int32_t)desc[voff[i]/4 + 1] * 4096) >> wsh;      /* U_norm * 65536 */
            vn = ((int32_t)desc[voff[i]/4 + 2] * 4096) >> hsh;      /* V_norm * 65536 */
        }
#if defined(A4_PERSP) && !defined(A4_HPERSP)
        /* q = 1/w (ZW is w: it grows with distance, measured on road triangles --
         * MBX.md "Measured the perspective input"). s = U_norm*q, t = V_norm*q
         * (GL_FIXED); a GL that divides (s/q, t/q) PER FRAGMENT is then
         * perspective-correct. The absolute scale of q cancels in the division, so any
         * fixed multiple of 1/ZW works; 2^22 keeps q and s*q in range for ZW in
         * ~[8, 2^16]. (Round 7 briefly used vp[2] directly as q on a sky/building
         * sample that does not track depth -- wrong; reverted.) */
        int32_t zw = (int32_t)vp[2];
        uint32_t iw = a4_udiv(1u << 22, (uint32_t)(zw > 0 ? zw : 1));
        uv[i*UVC + 0] = (int32_t)(((int64_t)un * (int32_t)iw) >> 16);
        uv[i*UVC + 1] = (int32_t)(((int64_t)vn * (int32_t)iw) >> 16);
        uv[i*UVC + 2] = 0;
        uv[i*UVC + 3] = (int32_t)iw;
#else
        uv[i*UVC + 0] = un;
        uv[i*UVC + 1] = vn;
#endif
    }
    /* grow the frame's drawn-row extent, so the readback covers only the rows
     * the GPU touched (the readback, not the blit, is the composite's cost). */
    {
        int32_t ylo = p[1], yhi = p[1];
        for (int i = 1; i < 3; i++) {
            if (p[i*2+1] < ylo) ylo = p[i*2+1];
            if (p[i*2+1] > yhi) yhi = p[i*2+1];
        }
        if (ylo < 0) ylo = 0; else if (ylo >= VP_H) ylo = VP_H - 1;
        if (yhi < 0) yhi = 0; else if (yhi >= VP_H) yhi = VP_H - 1;
        if ((uint32_t)ylo < s->miny) s->miny = (uint32_t)ylo;
        if ((uint32_t)yhi > s->maxy) s->maxy = (uint32_t)yhi;
    }

#ifdef A4_HPERSP
    /* homogeneous positions (x*W, y*W, 0, W), W proportional to ZW. One shift for the
     * whole triangle -- the perspective weighting depends only on the ratios of W
     * across it -- chosen so |x|*W, |y|*W < 2^26 (GL_FIXED, headroom for a fixed-point
     * vertex pipeline). Bit lengths, not a 64-bit multiply: the blob has no libgcc. */
    int32_t P[12];
    {
        uint32_t zw[3], zmax = 1, m = 1;
        for (int i = 0; i < 3; i++) {
            int32_t z = (int32_t)((uint32_t *)desc[voff[i] / 4])[2];
            zw[i] = (uint32_t)(z > 0 ? z : 1);
            if (zw[i] > zmax) zmax = zw[i];
            uint32_t ax = (uint32_t)(p[i*2]   < 0 ? -p[i*2]   : p[i*2]);
            uint32_t ay = (uint32_t)(p[i*2+1] < 0 ? -p[i*2+1] : p[i*2+1]);
            if (ax > m) m = ax;
            if (ay > m) m = ay;
        }
        int shift = (26 - bitlen(m)) - bitlen(zmax);
        /* depth (A4_ZBUF, flags 1 only): z_ndc = ZK/ZW, the game's 1/z up to scale. The
         * ortho maps z_clip = -z, so z = -ZK*2^shift over w = ZW*2^shift; clamped to w so
         * z_ndc <= 1 and no vertex is ever clipped by the depth range (a near vertex just
         * saturates). Window depth is interpolated linearly on screen, as 1/z is. */
        int32_t zq = 0;
        if (kind == KIND_TEXZ) zq = shift >= 0 ? (ZK << shift) : (ZK >> -shift);
        for (int i = 0; i < 3; i++) {
            int32_t W = (int32_t)(shift >= 0 ? (zw[i] << shift) : (zw[i] >> -shift));
            if (W < 1) W = 1;
            P[i*4+0] = (int32_t)p[i*2]   * W;
            P[i*4+1] = (int32_t)p[i*2+1] * W;
            P[i*4+2] = -(zq < W ? zq : W);
            P[i*4+3] = W;
        }
    }
#endif
#ifdef A4_VTXDUMP
    /* perspective diagnosis: record each triangle's 3 (screen-y, vp[2]) pairs so we can
     * see offline whether vp[2] grows or shrinks toward the bottom of the screen (z vs
     * 1/z). Table at 0x400B00: [0]=count, then count*6 words (y0,zw0,y1,zw1,y2,zw2).
     * Reset at the frame's first prim (prims==0). Read via MEMSNAP. */
    {
        volatile uint32_t *vt = (volatile uint32_t *)0x00400B00u;
        uint32_t vn2 = vt[0];                /* accumulate across frames: catches ground tris */
        if (vn2 < 80u) {
            for (int i = 0; i < 3; i++) {
                uint32_t *vpd = (uint32_t *)desc[voff[i] / 4];
                vt[1 + vn2*6 + i*2 + 0] = (uint32_t)(int32_t)(int16_t)(int32_t)vpd[1];
                vt[1 + vn2*6 + i*2 + 1] = vpd[2];
            }
            vt[0] = vn2 + 1;
        }
    }
#endif
#ifdef A4_SEQDUMP
    {
        int32_t x0 = p[0], x1 = p[0], y0 = p[1], y1 = p[1];
        uint32_t inr = 1, tw = 0, th = 0;
        for (int i = 1; i < 3; i++) {
            if (p[i*2] < x0) x0 = p[i*2]; if (p[i*2] > x1) x1 = p[i*2];
            if (p[i*2+1] < y0) y0 = p[i*2+1]; if (p[i*2+1] > y1) y1 = p[i*2+1];
        }
        for (int i = 0; i < 3; i++)
            if (uv[i*UVC] < 0 || uv[i*UVC] > 65536 || uv[i*UVC+1] < 0 || uv[i*UVC+1] > 65536) inr = 0;
        if (kind != KIND_SHAD && kind != KIND_FLAT) { tw = ((uint32_t *)tsaddr)[1] + 1; th = ((uint32_t *)tsaddr)[2] + 1; }
        else inr = 0;
        seq_add(id, x0, y0, x1, y1, inr | (tw << 1) | (th << 12));
    }
#endif
    if (s->bfill >= MAXT) {                         /* batch full: draw it, then refill */
        uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0;
        s->bfill = 0;
    }
    uint32_t n = s->bfill;
    uint32_t vb = n * 3;                            /* first vertex of this triangle */
#ifdef A4_REORDER
    {
        int32_t x0 = p[0], x1 = p[0], y0 = p[1], y1 = p[1];
        for (int i = 1; i < 3; i++) {
            if (p[i*2] < x0) x0 = p[i*2];
            if (p[i*2] > x1) x1 = p[i*2];
            if (p[i*2+1] < y0) y0 = p[i*2+1];
            if (p[i*2+1] > y1) y1 = p[i*2+1];
        }
        tbox_set(n, x0, y0, x1, y1);
    }
#endif
#ifdef A4_HPERSP
    int32_t  *POS = (int32_t  *)A4_GL_POS;
    for (int k = 0; k < 12; k++) POS[vb*4 + k] = P[k];
#else
    int16_t  *POS = (int16_t  *)A4_GL_POS;
    for (int k = 0; k < 6; k++) POS[vb*2 + k] = p[k];
#endif
    int32_t  *UV  = (int32_t  *)A4_GL_UV;
    uint32_t *TEXID = (uint32_t *)A4_GL_TEXID;
    for (uint32_t k = 0; k < 3u*UVC; k++) UV[vb*UVC + k] = uv[k];
    TEXID[n] = id;
    s->bfill = n + 1;
    s->prims++;                                     /* the frame's total (not capped) */
#if defined(A4_LEANCHECK) && defined(A4_LEAN)
    {   /* bench check: the lean path's words for this triangle against what this path just
         * wrote into slot n. 0x412D00 [106] triangles differing, [107] checked, [108] the
         * first differing word's index (0-11 pos, 12-17 uv, 18 id, 19-22 box, 23-24 rows) */
        volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
        int32_t lp[12], lu[6], yr[2]; uint32_t lid = 0; int16_t lb[4];
        int ok = lean_conv(s, gctx, desc, kind, m1, tsaddr, lp, lu, &lid, lb, yr, 0 M1H_ARG(M1H_NONE));
        const int16_t *ob = (const int16_t *)A4_GL_TBOX + n * 4u;
        int bad = -1;
        for (int k = 0; k < 12 && bad < 0; k++) if (lp[k] != POS[vb*4 + k]) bad = k;
        for (int k = 0; k < 6 && bad < 0; k++) if (lu[k] != UV[vb*UVC + k]) bad = 12 + k;
        if (bad < 0 && lid != id) bad = 18;
        for (int k = 0; k < 4 && bad < 0; k++) if (lb[k] != ob[k]) bad = 19 + k;
        if (bad < 0 && ((uint32_t)yr[0] < s->miny || (uint32_t)yr[1] > s->maxy)) bad = 23;
        if (!ok) bad = 99;
        if (bad >= 0) { if (!ck[106]) ck[108] = (uint32_t)bad; ck[106]++; }
        ck[107]++;
    }
#endif
    if (kind == KIND_FLAT) A4_PERF[PF_FLAT]++;
    else if (kind == KIND_ADD) A4_PERF[PF_ADD]++;
    else if (kind == KIND_SHAD) A4_PERF[PF_SHAD]++;
    /* The first GPU frame has no previous GPU image to composite, so its GPU-taken
     * triangles would be missing for a frame (the countdown flash: 76% of the scene,
     * round 9). Let software draw that frame as well; the GPU still draws it, and the
     * next frame composites it as usual. */
#ifdef A4_DUALCAP
    return 0;                                       /* bench instrument: software draws it all */
#elif defined(A4_IMM)
    /* Blended classes are drawn by software as well: the GPU's version is right where it
     * blends over GPU-drawn pixels, software's where it blends over the backdrop -- the
     * composite takes the GPU's only where an opaque GPU triangle set dst alpha (the
     * blends keep it, draw_run). */
    return (kind == KIND_ADD || kind == KIND_ALPHA) ? 0 : 1;
#else
    return s->dual ? 0 : 1;
#endif
}

int a4_gl_draw_prim(uint32_t *gctx, uint32_t *desc, uint32_t flags)
{
#ifdef A4_BLDEFER
    if (DEF[5] != DEF_MAGIC) def_init();
    if (DEF[2]) return 0;                           /* round 89: a listed copy drawn again -- the game's own path */
    DEF[3] = flags; DEF[4]++;
#endif
#ifdef A4_GPUSKY
    const uint32_t p0 = ((volatile struct glr *)A4_GL_SCRATCH)->prims;
#endif
#if defined(A4_FLAREFLUSH) && defined(A4_SKYCHECK)
    if (SKYCK2[73] == ((volatile struct glr *)A4_GL_SCRATCH)->frames + 1u) SKYCK2[70]++;   /* bench: after the flare's composite */
#endif
#ifdef A4_SKYTRACE
    sky_trace(1u, flags);
#endif
#ifdef A4_TEL
    /* every 4th call timed (NTickCount is 1 ms: summed over many calls the count of ticks
     * crossed is an unbiased measure of the time inside), x4 */
    int r;
#ifdef A4_FRC4
    /* round 87: the frame's first triangle carries the objects', cars' and list's draws -- timed exactly, not one
     * frame in four x 4 (a render's own hook time, FRC4, was dominated by that sampling) */
    if (((volatile struct glr *)A4_GL_SCRATCH)->prims == 0 && ((volatile struct glr *)A4_GL_SCRATCH)->up == A4_GL_MAGIC) {
        uint32_t t0 = a4_ntick();
        r = draw_prim_take(gctx, desc, flags);
        A4_PERF[PF_HOOK] += a4_ntick() - t0;
    } else
#endif
    if ((++A4_PERF[PF_HOOKN] & 3u) == 0 && ((volatile struct glr *)A4_GL_SCRATCH)->up == A4_GL_MAGIC) {
        uint32_t t0 = a4_ntick();
        r = draw_prim_take(gctx, desc, flags);
        A4_PERF[PF_HOOK] += (a4_ntick() - t0) * 4u;
    } else
        r = draw_prim_take(gctx, desc, flags);
#else
    int r = draw_prim_take(gctx, desc, flags);
#endif
#ifdef A4_GPUSKY
    if (!r) {
        volatile struct glr *sc = (volatile struct glr *)A4_GL_SCRATCH;
        sky_sw_draw(gctx, sc->prims > (p0 ? p0 : SKYS->p0) && sc->prims != 0);
    }
#endif
#ifdef A4_BLDEFER
    /* software draws this one into the frame before the composite: the listed copies first, as their turn was */
    if (!r && DEF[1] && gctx[0x4c / 4] == *(volatile uint32_t *)A4_GL_BB && !((volatile struct glr *)A4_GL_SCRATCH)->flushed)
        def_flush(1u);
#endif
#ifdef A4_SKYTRACE
    sky_trace(2u, flags | (r ? 0u : 0x80000000u));
#endif
#ifdef A4_SKYCEN
    {   /* [65] non-blended triangles left to software in a GPU frame begun, [66] before one began (GL up) */
        volatile struct glr *sc = (volatile struct glr *)A4_GL_SCRATCH;
        int blended = !(flags & 3u) && ((flags & 8u) || (flags & 0x150u) == 0x100u);
        if (!r && !blended && sc->up == A4_GL_MAGIC) { if (sc->prims) SKYCK[65]++; else SKYCK[66]++; }
    }
#endif
#ifdef A4_ZSKIP
    /* a perspective triangle (flags bit 0, not the flat class's bit 1) left to software: its span
     * (+333F4) may write the 1/w buffer, so the next begin-frame clears it (a4_zclr_skip) */
    if (!r && (flags & 3u) == 1u) ((volatile struct glr *)A4_GL_SCRATCH)->zclean = 0;
#endif
#ifdef A4_SWHIST
    /* diagnosis: the census of the calls left to SOFTWARE (returned 0), by (flags,
     * ctx[0x64]), in A4_FLAGHIST's table format at 0x412D00 -- under A4_IMM what software
     * draws before the composite is overwritten wherever the GPU drew. The blended
     * classes (0x8, 0x100) are there too: software draws them by design. */
    if (!r && ((volatile struct glr *)A4_GL_SCRATCH)->up == A4_GL_MAGIC) {   /* in the race */
        volatile uint32_t *fh = (volatile uint32_t *)0x00412D00u;
        uint32_t md = gctx[0x64 / 4], nn = fh[0], i;
        for (i = 0; i < nn; i++) if (fh[1+i*3] == flags && fh[2+i*3] == md) break;
        if (i == nn) { if (nn < 40u) { fh[1+i*3] = flags; fh[2+i*3] = md; fh[3+i*3] = 0; fh[0] = nn + 1; } else i = 99; }
        if (i < 40u) fh[3+i*3]++; else fh[121]++;
    }
#endif
    return r;
}

#ifdef A4_FLARECEN
/* bench (round 89, r91m: which flares end up on a car's body). Each additive sprite (the blit's mode 2) whose box meets a
 * GPU car's, against the met car of the nearest bucket: FLCN[0..7] 16 counters, two a word -- the flags' bits 13, 16,
 * 17 (index 1, 2, 4), +8 if a cell of it was drawn untested; FLCN[8] lo / hi, [9] lo: of the untested ones, the sprite's
 * own bucket (its distance >> 3, no nudge) nearer than the car's nearest, within its range, beyond its farthest;
 * [10] the sum of qn - sb (the nudged bucket) and [11] of own - qn over them, signed. Copied to CRK1 [40..51] at the
 * flush's end (the shadow's census words there overwritten: a bench of its own). */
#define FLCN ((volatile int32_t *)0x005C8100u)
#define FLCN_MAGIC 0x4E434C46
static void flarecen(volatile struct glr *s, uint32_t fl, int32_t bbzd, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int unt)
{
    const volatile struct gcstate *c = GCAR;
    if (c->magic != GCAR_MAGIC || c->frame != s->frames) return;
    int32_t qn = 0x7FFFFFFF, qf = 0;
    for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
        const volatile struct gcitem *it = &c->it[i];
        if (it->box[0] > it->box[2] || it->box[2] < x0 || it->box[0] > x1 || it->box[3] < y0 || it->box[1] > y1) continue;
        if ((int32_t)it->qn < qn) { qn = (int32_t)it->qn; qf = (int32_t)it->qf; }
    }
    if (qn == 0x7FFFFFFF) return;
    volatile int32_t *W = FLCN;
    if (W[15] != FLCN_MAGIC) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = FLCN_MAGIC; }
    const uint32_t k = ((fl >> 13) & 1u) | ((fl >> 15) & 2u) | ((fl >> 15) & 4u) | (unt ? 8u : 0u);
    W[k >> 1] += (k & 1u) ? 0x10000 : 1;
    if (unt) {
        int32_t sb = (bbzd - ((fl >> 13) & 1u ? 0x20 : 0)) >> 3;
        if (fl & 0x10000u) sb -= 16;
        if (fl & 0x20000u) sb += 16;
        const int32_t rb = bbzd >> 3;
        const uint32_t pos = rb < qn ? 0u : rb <= qf ? 1u : 2u;
        W[8 + (pos >> 1)] += (pos & 1u) ? 0x10000 : 1;
        W[10] += qn - sb; W[11] += rb - qn;
    }
}
#endif
#ifdef A4_FLARECEN4
/* bench (round 89, r91o: "are you 100% sure"). What a fix leaves: every additive quad (KIND_ADD) put in the batch, against
 * each GPU car whose box meets it, its own sprite's bucket (distance >> 3, FLC4D) behind that car's nearest -- so the
 * car may be in front of part of it. A flagged one (its own depth written) is covered only if the car is drawn again
 * after it: a car's bit and count kept from such a quad until cvr_redraw_f draws the car; at the frame's end
 * (a4_gl_flush) what is left is counted. "Behind" is split by the game's own order: the sprite's nudged bucket (sb, as
 * mesh_bb_cells) beyond the car's nearest -- some of the car's faces sort after it and cover it -- or not (within the
 * nudge: the game paints it over the whole car). FLC4W: [0] flagged quads behind a car by the game's order left with
 * no redraw after them, [1] car-frames with any, [2] such flagged quads (all), [3] untested ones (never covered: no
 * depth), [4] quads before every car they meet, [5] tested ones behind; within the nudge: [6] untested, [7] flagged,
 * [8] flagged left with no redraw after, [9] car-frames with any. CRK1 [40..49]. */
static void fl4_push(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t id, int32_t zw)
{
    if ((id >> 28) != KIND_ADD || !MESH_ON()) return;
    const volatile struct gcstate *c = GCAR;
    if (c->magic != GCAR_MAGIC || c->frame != s->frames) return;
    volatile int32_t *W = FLC4W;
    volatile uint32_t *S = FLC4S;
    if (W[15] != 0x34434C46) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = 0x34434C46; }
    if (S[0] != s->frames) { S[0] = s->frames; S[1] = 0; S[18] = 0; for (uint32_t i = 0; i < GCAR_NI; i++) { S[2 + i] = 0; S[19 + i] = 0; } }
    const int32_t own = (FLC4D[0] & 0xFFFF) >> 3, sb = (int32_t)((uint32_t)FLC4D[0] >> 16);   /* own, nudged buckets */
    if (own <= 0) return;
    const int32_t bx0 = x0 < x1 ? x0 : x1, bx1 = (x0 < x1 ? x1 : x0) - 1, by0 = y0 < y1 ? y0 : y1, by1 = (y0 < y1 ? y1 : y0) - 1;
    const uint32_t cls = (id & CVR_FLAG) ? 0u : zw > 0 && zw < 32768 ? 1u : 2u;
    for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++) {
        const volatile struct gcitem *it = &c->it[i];
        if (it->box[0] > it->box[2] || it->box[2] < bx0 || it->box[0] > bx1 || it->box[3] < by0 || it->box[1] > by1) continue;
        if (own < (int32_t)it->qn) { W[4]++; continue; }
        if (sb > (int32_t)it->qn) {                 /* the game's own order puts some of the car after it */
            if (cls == 0u) { S[1] |= 1u << i; S[2 + i]++; W[2]++; }
            else if (cls == 2u) W[3]++;
            else W[5]++;
        } else {                                    /* within the nudge: the game paints it over the whole car */
            if (cls == 0u) { S[18] |= 1u << i; S[19 + i]++; W[7]++; }
            else if (cls == 2u) W[6]++;
        }
    }
}
static void fl4_drawn(volatile struct glr *s, uint32_t i)
{
    volatile uint32_t *S = FLC4S;
    if (S[0] != s->frames) return;
    S[1] &= ~(1u << i); S[2 + i] = 0; S[18] &= ~(1u << i); S[19 + i] = 0;
}
static void fl4_end(volatile struct glr *s)
{
    volatile int32_t *W = FLC4W;
    volatile uint32_t *S = FLC4S;
    if (W[15] != 0x34434C46) return;
    if (S[0] == s->frames)
        for (uint32_t i = 0; i < GCAR_NI; i++) {
            if (S[1] & (1u << i)) { W[0] += (int32_t)S[2 + i]; W[1]++; }
            if (S[18] & (1u << i)) { W[8] += (int32_t)S[19 + i]; W[9]++; }
        }
    S[1] = 0; S[18] = 0;
    for (uint32_t i = 0; i < GCAR_NI; i++) { S[2 + i] = 0; S[19 + i] = 0; }
    volatile uint32_t *C = crk_get();
    for (uint32_t j = 0; j < 15u; j++) C[40u + j] = (uint32_t)W[j];
}
#endif
/* A screen rectangle [x0,x1) x [y0,y1) into the frame's batch as two triangles, after
 * whatever came before it -- the 2D things the game draws into its surface (billboards,
 * fills) keep their place among the triangles. (S0,T0) at (x0,y0) to (S1,T1) at (x1,y1),
 * normalised GL_FIXED texcoords; a flat id ignores them. */
static void quad_push(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                      int32_t S0, int32_t T0, int32_t S1, int32_t T1, uint32_t id, int32_t zw) __attribute__((unused));
static void quad_push(volatile struct glr *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                      int32_t S0, int32_t T0, int32_t S1, int32_t T1, uint32_t id, int32_t zw)
{
    /* zw: the quad's distance (a TBillboard's, a4_gl_bb), 0 for none. In a mesh frame a quad
     * with one tests it -- positions (x zw, y zw, -min(ZK, zw), zw): depth ZK/zw, no divide,
     * the same w at all four corners so the texture stays affine -- and one without sits at
     * window depth 1, passing every test as it was drawn untested before. */
#ifdef A4_BBFLAT2
    /* bench (round 89, r91l): A4_BBFLAT's box magenta where it takes its own depth over a nearer GPU item (CVR_FLAG),
     * cyan where it is drawn untested */
    if (id == ((KIND_FLAT << 28) | 0xF81Fu)) id = (KIND_FLAT << 28) | 0x07FFu;
#endif
#ifdef A4_BBFLAT3
    /* bench (round 89, r91m): A4_BBFLAT's box by its depth class -- blue its own depth over a nearer GPU item (CVR_FLAG),
     * yellow tested at a cover's depth, cyan untested (window depth, no write) */
    if ((id & ~CVR_FLAG) == ((KIND_FLAT << 28) | 0xF81Fu))
        id = (id & CVR_FLAG) | (KIND_FLAT << 28) | ((id & CVR_FLAG) ? 0x001Fu : zw > 0 && zw < 32768 ? 0xFFE0u : 0x07FFu);
#endif
#ifdef A4_SHADLATE
    {   volatile struct shl *L = SHL;          /* round 89: a sprite over the frame's shadow, held back (shl_replay) */
        if (L->rec && L->magic == SHL_MAGIC && L->frame == s->frames) {
            if (L->n < SHL_N) {
#ifdef A4_SHADLATECHK
                SHLK[2 + L->n] = SHLK[0];
#endif
#ifdef A4_FLARECEN2
                FLC2D[2 + L->n] = FLC2D[0];
#endif
#ifdef A4_FLARECEN4
                FLC4D[2 + L->n] = FLC4D[0];
#endif
                volatile int32_t *q = L->q[L->n++];
                q[0] = (int32_t)(((uint32_t)x0 & 0xFFFFu) | ((uint32_t)y0 << 16));
                q[1] = (int32_t)(((uint32_t)x1 & 0xFFFFu) | ((uint32_t)y1 << 16));
                q[2] = S0; q[3] = T0; q[4] = S1; q[5] = T1; q[6] = (int32_t)id; q[7] = zw;
                return;
            }
            L->ovf++;                               /* full: drawn in place */
        }
#ifdef A4_SHADLATECHK
        shlk_quad(s, x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, x0 < x1 ? x1 : x0, y0 < y1 ? y1 : y0, id);
#endif
    }
#endif
#if defined(A4_COVREDRAW) && defined(A4_MESH)
    /* round 78: a quad over an item the redraw will draw again and not marked by a4_gl_bb: one tested at a list face's
     * depth writes it (CVR_WRITE); a fill (no depth of its own) or a fade (KIND_ADDF, whose TEXID's top byte is the
     * fade) draws the batch and the redraw first */
    if (CVR->pend && MESH_ON() && ((id >> 28) == KIND_ADDF || !(id & CVR_FLAG)) && (id >> 28) != KIND_TEXZ
        && cvr_hits(x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, (x0 < x1 ? x1 : x0) - 1, (y0 < y1 ? y1 : y0) - 1)) {
        if ((id >> 28) != KIND_ADDF && zw > 0 && zw < 32768) { id |= CVR_WRITE; CVR->k[1]++; }   /* tested: writes */
        else { cvr_flush(s); CVR->k[2]++; }                   /* a fill (no depth of its own), a fade */
    }
#endif
#ifdef A4_FLARECEN4
    fl4_push(s, x0, y0, x1, y1, id, zw);
#endif
    int32_t qw = 4096, qz = 0;
#ifdef A4_MESH
    if (MESH_ON()) {
        if (zw > 0 && zw < 32768) { qw = zw; qz = -(zw < ZK ? zw : ZK); }
        else qz = -4096;
    }
#else
    (void)zw;
#endif
    (void)qw; (void)qz;                             /* used by the A4_HPERSP positions only */
    int32_t vx[4] = { x0, x1, x1, x0 }, vy[4] = { y0, y0, y1, y1 };
    int32_t vs[4] = { S0, S1, S1, S0 }, vt[4] = { T0, T0, T1, T1 };
    int ord[6] = { 0, 1, 2, 0, 2, 3 };
    for (int t = 0; t < 2; t++) {
        if (s->bfill >= MAXT) {
            uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0;
            s->bfill = 0;
        }
        uint32_t n = s->bfill, vb = n * 3;
#ifdef A4_DEFER
        if ((s->fmode & (AB_DEFER | AB_REORDER)) == (AB_DEFER | AB_REORDER)) {   /* batch_draw converts only under the reorder */
            uint32_t *r = DEFR(n);
            int32_t bx0 = x0 < x1 ? x0 : x1, by0 = y0 < y1 ? y0 : y1;
            int32_t bx1 = (x0 < x1 ? x1 : x0) - 1, by1 = (y0 < y1 ? y1 : y0) - 1;
            r[0] = DEF_QUAD; r[1] = id;
            r[2] = ((uint32_t)bx0 & 0xFFFFu) | ((uint32_t)by0 << 16); r[3] = ((uint32_t)bx1 & 0xFFFFu) | ((uint32_t)by1 << 16);
            for (int k = 0; k < 3; k++) {
                int q = ord[t * 3 + k];
                r[4 + k * 2] = (uint32_t)vx[q]; r[5 + k * 2] = (uint32_t)vy[q];
                r[10 + k * 2] = (uint32_t)vs[q]; r[11 + k * 2] = (uint32_t)vt[q];
            }
#ifdef A4_DEFERCHECK
            {   uint32_t *sh = (uint32_t *)0x00423000u + n * 24u;
                for (int k = 0; k < 3; k++) {
                    int q = ord[t * 3 + k];
                    sh[k*4] = (uint32_t)(vx[q] * 4096); sh[k*4+1] = (uint32_t)(vy[q] * 4096); sh[k*4+2] = 0; sh[k*4+3] = 4096;
                    sh[12 + k*2] = (uint32_t)vs[q]; sh[13 + k*2] = (uint32_t)vt[q];
                }
                sh[18] = id; sh[19] = 1; tbox_calc((int16_t *)(sh + 20), bx0, by0, bx1, by1); sh[22] = 0; sh[23] = 0; }
#endif
            s->bfill = n + 1;
            s->prims++;
            continue;
        }
#endif
#ifdef A4_REORDER
        /* the quad covers [x0, x1) x [y0, y1); every caller has x0 < x1, y0 < y1, but a
         * reversed quad still draws, and a box read as empty would let it pass anything */
        tbox_set(n, x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, (x0 < x1 ? x1 : x0) - 1, (y0 < y1 ? y1 : y0) - 1);
#endif
        for (int k = 0; k < 3; k++) {
            int q = ord[t * 3 + k];
#ifdef A4_HPERSP
            int32_t *POS = (int32_t *)A4_GL_POS;                /* (x*W, y*W, 0, W), W = 4096 */
            POS[(vb + k) * 4 + 0] = vx[q] * qw; POS[(vb + k) * 4 + 1] = vy[q] * qw;
            POS[(vb + k) * 4 + 2] = qz;         POS[(vb + k) * 4 + 3] = qw;
#else
            int16_t *POS = (int16_t *)A4_GL_POS;
            POS[(vb + k) * 2 + 0] = (int16_t)vx[q]; POS[(vb + k) * 2 + 1] = (int16_t)vy[q];
#endif
            int32_t *UV = (int32_t *)A4_GL_UV;
            UV[(vb + k) * UVC + 0] = vs[q]; UV[(vb + k) * UVC + 1] = vt[q];
#if UVC == 4
            UV[(vb + k) * UVC + 2] = 0; UV[(vb + k) * UVC + 3] = FX;
#endif
        }
        ((uint32_t *)A4_GL_TEXID)[n] = id;
        s->bfill = n + 1;
        s->prims++;
    }
#ifdef A4_SEQDUMP
    seq_add(id, x0, y0, x1 - 1, y1 - 1, 0u);        /* one entry, two triangles in the batch */
    seq_add(id, x0, y0, x1 - 1, y1 - 1, 0u);
#endif
    int32_t ya = y0 < 0 ? 0 : y0, yb = y1 > VP_H ? VP_H - 1 : y1 - 1;
    if ((uint32_t)ya < s->miny) s->miny = (uint32_t)ya;
    if (yb >= 0 && (uint32_t)yb > s->maxy) s->maxy = (uint32_t)yb;
}

/* The billboard blit's texture (sprite +0x10: 565 texels, rows of 1 << sprite[0x1c]
 * texels, the row index masked by sprite[8]): cached under sprite|3 (descriptors are
 * word aligned and keyed |0 |1 |2), uploaded by tex_upload through a made-up
 * descriptor -- 5551 with alpha 0 on texel 0 when it has any (mode 0 keys it out; the
 * additive modes add nothing for it either way). -1: software draws it. */
static int bb_tex(volatile struct glr *s, const uint32_t *spr) __attribute__((unused));
static int bb_tex(volatile struct glr *s, const uint32_t *spr)
{
    uint32_t key = (uint32_t)(uintptr_t)spr | 3u;
    uint32_t vsh = spr[0x1c / 4], rows = spr[8 / 4] + 1u;
    const uint16_t *px = (const uint16_t *)spr[0x10 / 4];
    if (!px || vsh > 10u || rows > 1024u || (rows & (rows - 1u))) return -1;
    uint32_t pitch = 1u << vsh, total = pitch * rows;
    uint32_t fd[5] = { 0, pitch - 1u, rows - 1u, 0, (uint32_t)(uintptr_t)px };
    for (uint32_t k = 0; k < s->ntex; k++)
        if (s->cache_ptr[k] == key && TX->src[k] == fd[4]) {      /* the texels' address keys it too */
            if (TX->wh[k] != (fd[1] | (fd[2] << 16))
                || (TX->lu[k] != s->frames && TX->hs[k] != tex_hash(px, total, 0))) {
                tex_make(s, (int)k, s->cache_id[k], fd, 0, 0, 0);    /* another sprite here now */
                A4_PERF[PF_TEXRE]++;
            }
            TX->lu[k] = s->frames;
            return (int)k;
        }
    uint32_t id;
    int idx = cache_slot(s, &id);
    if (idx < 0) return -1;
    s->cache_ptr[idx] = key; s->cache_tab[idx] = 0;
    tex_make(s, idx, id, fd, 0, 0, 0);
    return idx;
}

void a4_gl_flush(void);

/* The scaled billboard blit (+3015E) at +30252 (a4_bbq_tramp): r = r0..r7 there, f = its
 * sp. Its clip is done: the screen rectangle is [f+0x34, r4) x [r6, f+0x30); u starts at
 * r0 and steps r5 a pixel, v starts at r1 and steps -[f+0x28] a row (8.8 texels); the
 * mode is stack argument 1 (f+0x94: 0 key copy, 1 stipple, 2 saturating add, 3 add at
 * a/16 with a stack argument 2, f+0x98); the surface is ctx[0x4c] (ctx = f+0x6c), its
 * width f+0x64. Queued as a quad in the frame's batch -- so in draw order with the
 * triangles around it -- and 1 returned (the blit returns at once), or 0 (it runs). */
#if defined(A4_MESH) && defined(A4_TAKEBB)
/* The depth a TBillboard drawn over [x0, x1) x [y0, y1) is tested at, or 0 (untested):
 * the game paints it after every face of a farther bucket and under every face of a nearer
 * one. Its bucket as +349B0 takes it (key +31368: bb+0x18, less 0x20 for flag bit 13; key
 * >> 3, -16 for flag 0x10000, +16 for 0x20000); the list's faces of strictly nearer buckets
 * (a tie's order is the insertion's, unknown here) are its tail in table order (MESH_ORD,
 * back to front), found by binary search, and those whose box (MESH_B, padded) meets the
 * rectangle cover it. None: 0. Some: the far edge of the deepest such bucket -- every
 * covering face is nearer than that, while the road behind them, which a test at the
 * sprite's own distance lost to, mostly is not (round 28). b1 = bb + 0x10. */
#ifdef A4_SPRCEN
/* bench: a tested sprite's record, 32 words, a ring of 64 at 0x5A2000 handed to a4_camp_emit -- [0] frame, [1] mode,
 * [2] flags (bb + 4), [3] texture, [4] distance, [5] bucket, [6] [7] its rectangle, [8] the depth used, [9] the list
 * face (index, or -1), [10] its bucket, [11] [12] its box, [13..17] its corners (x y z, int16), [18] the GPU item
 * (class << 16 | index, or -1), [19] its depth bucket, [20] [21] its box, [22] its qn | qf << 16, [23] the list's F,
 * [24] cx | cy << 16 */
static void spr_rec(volatile struct glr *s, const int32_t *b1, uint32_t mode, uint32_t tex, int32_t x0, int32_t y0,
                    int32_t x1, int32_t y1, int32_t bbzd, int32_t bbz);
#endif
static int32_t mesh_bb_depth(const int32_t *b1, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    uint32_t fl = (uint32_t)b1[-3];
    int32_t sb = (b1[2] - ((fl >> 13) & 1u ? 0x20 : 0)) >> 3;
    if (fl & 0x10000u) sb -= 16;
    if (fl & 0x20000u) sb += 16;
    if (sb <= 0) return 0;                          /* nothing nearer than bucket 0 */
    {   /* the tile grid first (mesh_draw): no tile under the rectangle holds a nearer list
         * bucket, no cover -- most sprites, without walking the list's tail */
        if (x1 <= 0 || y1 <= 0 || x0 >= VP_W || y0 >= VP_H) return 0;
        int32_t tx0 = x0 < 0 ? 0 : x0 >> 4, tx1 = x1 > VP_W ? MESH_GW - 1 : (x1 - 1) >> 4;
        int32_t ty0 = y0 < 0 ? 0 : y0 >> 4, ty1 = y1 > VP_H ? MESH_GH - 1 : (y1 - 1) >> 4;
        const uint16_t *g = (const uint16_t *)MESH->grid;
        int near = 0;
        for (int32_t ty = ty0; ty <= ty1 && !near; ty++)
            for (int32_t tx = tx0; tx <= tx1; tx++)
                if ((int32_t)g[ty * MESH_GW + tx] < sb) { near = 1; break; }
        if (!near) return 0;
    }
    const uint16_t *ord = MESH_ORD, *Q = MESH_Q;
    const uint8_t *K = MESH_K;
    const int16_t *B = MESH_B;
    uint32_t n = MESH->n, lo = 0, hi = n;
    while (lo < hi) {                               /* the first face of a bucket below sb */
        uint32_t mid = (lo + hi) >> 1;
        if ((int32_t)Q[ord[mid]] >= sb) lo = mid + 1; else hi = mid;
    }
    int32_t deep = -1;                              /* the deepest covering bucket */
    for (uint32_t t = lo; t < n; t++) {
        uint32_t i = ord[t];
        if (K[i] == 0xFFu) continue;                /* not drawn (its texture failed) */
        const int16_t *b = B + i * 4u;
        if (b[2] < x0 || b[0] >= x1 || b[3] < y0 || b[1] >= y1) continue;
#ifdef A4_BBSINK
        {   /* bench: the covers found -- 0x454100 [48] count, then 3 of (bucket | sprite bucket
             * << 16, flags, face box x0 y0, x1 y1) */
            volatile uint32_t *k = (volatile uint32_t *)0x00454100u;
            uint32_t c = k[48];
            if (c < 3u) { k[49 + c * 4] = Q[i] | ((uint32_t)sb << 16); k[50 + c * 4] = fl;
                          k[51 + c * 4] = (uint16_t)b[0] | ((uint32_t)(uint16_t)b[1] << 16); k[52 + c * 4] = (uint16_t)b[2] | ((uint32_t)(uint16_t)b[3] << 16); }
            k[48] = c + 1u;
        }
#endif
        deep = Q[i];                                /* the tail runs deep to near: the first */
#ifdef A4_SPRCEN
        spr_lf = (int32_t)i;
#endif
        break;                                      /* cover found is the deepest */
    }
#ifdef A4_GPUOBJ
    {   const int32_t od = gobj_bb_deep(sb, x0, y0, x1, y1);   /* the GPU's objects cover a sprite too */
        if (od > deep) deep = od; }
#endif
    return deep < 0 ? 0 : (deep + 1) * 8;
}
#endif
#ifdef A4_SPRCEN
static void spr_rec(volatile struct glr *s, const int32_t *b1, uint32_t mode, uint32_t tex, int32_t x0, int32_t y0,
                    int32_t x1, int32_t y1, int32_t bbzd, int32_t bbz)
{
    extern void a4_camp_emit(const void *);
    volatile uint32_t *rg = (volatile uint32_t *)0x005A2000u;
    const uint32_t i = rg[0] & 63u, fl = (uint32_t)b1[-3];
    volatile uint32_t *e = rg + 4u + 32u * i;
    int32_t sb = (b1[2] - ((fl >> 13) & 1u ? 0x20 : 0)) >> 3;
    if (fl & 0x10000u) sb -= 16;
    if (fl & 0x20000u) sb += 16;
    for (uint32_t k = 0; k < 32u; k++) e[k] = 0;
    e[0] = s->frames; e[1] = mode; e[2] = fl; e[3] = tex; e[4] = (uint32_t)bbzd; e[5] = (uint32_t)sb;
    e[6] = ((uint32_t)x0 & 0xFFFFu) | (uint32_t)y0 << 16; e[7] = ((uint32_t)x1 & 0xFFFFu) | (uint32_t)y1 << 16;
    e[8] = (uint32_t)bbz; e[9] = (uint32_t)spr_lf;
    if (spr_lf >= 0) {
        const uint16_t *bx = (const uint16_t *)(MESH_B + (uint32_t)spr_lf * 4u);
        const uint16_t *v = (const uint16_t *)(MESH_V + (uint32_t)spr_lf * 18u);
        e[10] = MESH_Q[spr_lf]; e[11] = bx[0] | (uint32_t)bx[1] << 16; e[12] = bx[2] | (uint32_t)bx[3] << 16;
        e[13] = v[0] | (uint32_t)v[1] << 16; e[14] = v[2] | (uint32_t)v[6] << 16; e[15] = v[7] | (uint32_t)v[8] << 16;
        e[16] = v[12] | (uint32_t)v[13] << 16; e[17] = v[14];
    }
    e[18] = (uint32_t)spr_oc; e[19] = (uint32_t)spr_od;
#ifdef A4_GPUOBJ
    if (spr_oc >= 0) {
        const uint32_t ix = (uint32_t)spr_oc & 0xFFFFu;
        const volatile int16_t *bx = (spr_oc >> 16) == 1 ? GOBJ->it[ix].box : GCAR->it[ix].box;
        const uint32_t qn = (spr_oc >> 16) == 1 ? GOBJ->it[ix].qn : GCAR->it[ix].qn;
        const uint32_t qf = (spr_oc >> 16) == 1 ? GOBJ->it[ix].qf : GCAR->it[ix].qf;
        e[20] = (uint16_t)bx[0] | (uint32_t)(uint16_t)bx[1] << 16; e[21] = (uint16_t)bx[2] | (uint32_t)(uint16_t)bx[3] << 16;
        e[22] = qn | qf << 16;
    }
#endif
    e[23] = MESH->F;
    {   const uint32_t *gc = (const uint32_t *)MESH->gctx;
        if (gc) e[24] = ((uint32_t)(*(const int32_t *)gc[0x40110 / 4] >> 1) & 0xFFFFu) | (uint32_t)(*(const int32_t *)gc[0x40114 / 4] >> 1) << 16; }
    rg[0] = i + 1u;
    if (((i + 1u) & 63u) == 0u) a4_camp_emit((const void *)(rg + 4u));
}
#endif
#if defined(A4_MESH) && defined(A4_TAKEBB) && defined(A4_BBCELL)
#if !defined(A4_TAKE2)
#error "A4_BBCELL projects the list's faces with A4_TAKE2's mesh_scr_i"
#endif
/* Round 74 (phone rounds 70-73: "the pickups and helicopter light are still clipping"; tk75 / tk77: the police
 * searchlight's disk on the road cut flat along a row, where stock -- the game's own picture, st74pa -- draws it
 * whole). mesh_bb_depth tests the whole sprite at one depth when any cover meets its rectangle, so the road (the
 * faces the game paints BEFORE the sprite, which it paints over) cuts it wherever the road is nearer than that
 * depth. The searchlight's rectangle (80 x 80 at its distance) is wider than its disk, and a road face wholly in
 * front of it (the game paints that one after the sprite) met only a transparent corner (A4_SPRCEN: 595 of the
 * 1,303 list covers met the rectangle itself, 708 only by their box). So the cover is decided per cell, a 4 x 4
 * grid of the rectangle: a cell no nearer list face meets -- the face's own triangle, projected as the game
 * projects it, not its box -- and no GPU item's box meets is not tested (painted over everything, as the game
 * paints it); a covered cell is tested as before, at its own deepest cover. The sprite is drawn as one quad per
 * run of equal cells in a row, its texture continuous across them. cd[]: per cell the covering bucket or -1. */
#define BBC_L 2u                                   /* log2 of the cells a side */
#define BBC_N (1u << BBC_L)
static int bbc_tri_meets(const int32_t *px, const int32_t *py, int32_t ax0, int32_t ay0, int32_t ax1, int32_t ay1)
{
    /* the triangle against the box [ax0, ax1] x [ay0, ay1] (inclusive): the box's axes, then each edge's */
    int32_t xl = px[0], xh = px[0], yl = py[0], yh = py[0];
    for (int k = 1; k < 3; k++) {
        if (px[k] < xl) xl = px[k];
        if (px[k] > xh) xh = px[k];
        if (py[k] < yl) yl = py[k];
        if (py[k] > yh) yh = py[k];
    }
    if (xh < ax0 || xl > ax1 || yh < ay0 || yl > ay1) return 0;
    for (int k = 0; k < 3; k++) {
        const int32_t a = k, b = k == 2 ? 0 : k + 1, c = k == 0 ? 2 : k - 1;
        const int64_t ex = (int64_t)px[b] - px[a], ey = (int64_t)py[b] - py[a];
        const int64_t sc = ex * ((int64_t)py[c] - py[a]) - ey * ((int64_t)px[c] - px[a]);
        if (sc == 0) continue;
        int out = 1;
        for (int q = 0; q < 4 && out; q++) {
            const int64_t qx = (q & 1) ? ax1 : ax0, qy = (q & 2) ? ay1 : ay0;
            const int64_t e = ex * (qy - py[a]) - ey * (qx - px[a]);
            if ((e > 0 && sc > 0) || (e < 0 && sc < 0) || e == 0) out = 0;
        }
        if (out) return 0;                          /* every corner outside this edge: apart */
    }
    return 1;
}
#ifdef A4_FRC3
/* Round 76: a TBillboard sprite into the render's list (A4_GL_SPL: [0] 'SPL1', [1] sprites in it, [2] seen, [3] [4]
 * mesh_bb_cells's list cells and bucket for the last; 16 entries from [8], the largest kept): its rectangle as bytes
 * (x / 2 + 64, y / 2 + 64), the list's cells | all covered cells << 16, its bucket | the nearest cover's << 16, its
 * texture's w | h << 8 | its distance << 16 */
static uint32_t frc3_b(int32_t v) { v = v / 2 + 64; return (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void frc3_spr(int32_t x0, int32_t y0, int32_t x1, int32_t y1, const int32_t *cd, uint32_t wh, int32_t bbzd)
{
    volatile uint32_t *L = (volatile uint32_t *)A4_GL_SPL;
    uint32_t am = 0u, k, i, n = L[1];
    int32_t nc = 0xFFFF;
    for (k = 0; k < BBC_N * BBC_N; k++) if (cd[k] >= 0) { am |= 1u << k; if (cd[k] < nc) nc = cd[k]; }
#ifdef A4_COVREDRAW
        else if (cd[k] == -2) am |= 1u << k;          /* round 78: GPU items only (redrawn over it); nc stays the list's */
#endif
    const uint32_t area = (uint32_t)(x1 - x0) * (uint32_t)(y1 - y0);
    L[2]++;
    if (n < SPL_N) i = n++;
    else {                                          /* full: in place of the smallest, if this one is larger */
        uint32_t sa = 0xFFFFFFFFu; i = SPL_N;
        for (k = 0; k < SPL_N; k++) {
            const volatile uint32_t *q = L + 8u + 4u * k;
            const uint32_t a = (((q[0] >> 16) & 255u) - (q[0] & 255u)) * ((q[0] >> 24) - ((q[0] >> 8) & 255u)) * 4u;
            if (a < sa) { sa = a; i = k; }
        }
        if (area <= sa) return;
    }
    volatile uint32_t *q = L + 8u + 4u * i;
    q[0] = frc3_b(x0) | frc3_b(y0) << 8 | frc3_b(x1) << 16 | frc3_b(y1) << 24;
    q[1] = (L[3] & 0xFFFFu) | am << 16;
    q[2] = (L[4] & 0xFFFFu) | (uint32_t)nc << 16;
    q[3] = (wh & 0xFFu) | ((wh >> 16) & 0xFFu) << 8 | (uint32_t)(bbzd < 0 ? 0 : bbzd > 65535 ? 65535 : bbzd) << 16;
    L[1] = n;
}
#endif
#if defined(A4_COVREDRAW)
/* round 78b: the cells no list face meets (cd -1) that a GPU item's box meets, the item's nearest bucket nearer than
 * the sprite's (sb): -2, and those items pending (cvr_add's rule) -- in one walk of the items a sprite, each item first
 * tested against the sprite's whole box. r78 called cvr_add for each of the 16 cells, each a walk of every object
 * and car: on the phone 3-4 ms a render in LA's centre. */
static void cvr_cells(int32_t sb, const int32_t *ex, const int32_t *ey, int32_t *cd)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile struct cvr *v = CVR;
    int32_t x0[BBC_N * BBC_N], y0[BBC_N * BBC_N], x1[BBC_N * BBC_N], y1[BBC_N * BBC_N];
    uint32_t open = 0, c;
    for (c = 0; c < BBC_N * BBC_N; c++) {
        x0[c] = ex[c & (BBC_N - 1u)]; x1[c] = ex[(c & (BBC_N - 1u)) + 1u] - 1;
        y0[c] = ey[c >> BBC_L];       y1[c] = ey[(c >> BBC_L) + 1u] - 1;
        if (cd[c] == -1 && x1[c] >= x0[c] && y1[c] >= y0[c]) open |= 1u << c;
    }
    if (!open) return;
    const int32_t sx0 = ex[0], sx1 = ex[BBC_N] - 1, sy0 = ey[0], sy1 = ey[BBC_N] - 1;   /* the cells' hull */
    const volatile struct gstate *g = GOBJ;
    if (g->magic == GOBJ_MAGIC && g->frame == s->frames && g->drawn)
        for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++) {
            const volatile struct gitem *it = &g->it[i];
            if ((int32_t)it->qn >= sb) continue;
            const int32_t b0 = it->box[0], b1 = it->box[1], b2 = it->box[2], b3 = it->box[3];
            if (b0 > b2 || b1 > b3 || b2 < sx0 || b0 > sx1 || b3 < sy0 || b1 > sy1) continue;
            uint32_t hit = 0;
            for (c = 0; c < BBC_N * BBC_N; c++)
                if ((open & (1u << c)) && !(b2 < x0[c] || b0 > x1[c] || b3 < y0[c] || b1 > y1[c])) { cd[c] = -2; hit = 1; }
            if (hit && !(v->ob[i >> 5] & (1u << (i & 31u)))) { v->ob[i >> 5] |= 1u << (i & 31u); cvr_box(it->box); }
#ifdef A4_SHLREDRAW
            if (hit) SHL->sob[i >> 5] |= 1u << (i & 31u);
#endif
        }
    const volatile struct gcstate *gc = GCAR;
    if (gc->magic == GCAR_MAGIC && gc->frame == s->frames)
        for (uint32_t i = 0; i < gc->n && i < GCAR_NI; i++) {
            const volatile struct gcitem *it = &gc->it[i];
            if ((int32_t)it->qn >= sb) continue;
            const int32_t b0 = it->box[0], b1 = it->box[1], b2 = it->box[2], b3 = it->box[3];
            if (b0 > b2 || b1 > b3 || b2 < sx0 || b0 > sx1 || b3 < sy0 || b1 > sy1) continue;
            uint32_t hit = 0;
            for (c = 0; c < BBC_N * BBC_N; c++)
                if ((open & (1u << c)) && !(b2 < x0[c] || b0 > x1[c] || b3 < y0[c] || b1 > y1[c])) { cd[c] = -2; hit = 1; }
            if (hit && !(v->cb & (1u << i))) { v->cb |= 1u << i; cvr_box(it->box); }
#ifdef A4_SHLREDRAW
            if (hit) SHL->scb |= 1u << i;
#endif
        }
}
#endif
static int mesh_bb_cells(const int32_t *b1, const int32_t *ex, const int32_t *ey, int32_t *cd, int cvr)
{
    const int32_t x0 = ex[0], x1 = ex[BBC_N], y0 = ey[0], y1 = ey[BBC_N];
    uint32_t fl = (uint32_t)b1[-3], open = 0, c;
    int32_t sb = (b1[2] - ((fl >> 13) & 1u ? 0x20 : 0)) >> 3;
    if (fl & 0x10000u) sb -= 16;
    if (fl & 0x20000u) sb += 16;
    for (c = 0; c < BBC_N * BBC_N; c++) cd[c] = -1;
#ifdef A4_FRC3
    ((volatile uint32_t *)A4_GL_SPL)[3] = 0u; ((volatile uint32_t *)A4_GL_SPL)[4] = (uint32_t)sb;   /* round 76: for the list */
#endif
    if (sb <= 0) return 0;
    if (x1 <= 0 || y1 <= 0 || x0 >= VP_W || y0 >= VP_H) return 0;
    {   /* the tile grid: a cell with no nearer list bucket in its tiles needs no face scan */
        const uint16_t *g = (const uint16_t *)MESH->grid;
        for (c = 0; c < BBC_N * BBC_N; c++) {
            const int32_t cx0 = ex[c & (BBC_N - 1u)], cx1 = ex[(c & (BBC_N - 1u)) + 1u], cy0 = ey[c >> BBC_L], cy1 = ey[(c >> BBC_L) + 1u];
            if (cx1 <= cx0 || cy1 <= cy0 || cx1 <= 0 || cy1 <= 0 || cx0 >= VP_W || cy0 >= VP_H) continue;
            int32_t tx0 = cx0 < 0 ? 0 : cx0 >> 4, tx1 = cx1 > VP_W ? MESH_GW - 1 : (cx1 - 1) >> 4;
            int32_t ty0 = cy0 < 0 ? 0 : cy0 >> 4, ty1 = cy1 > VP_H ? MESH_GH - 1 : (cy1 - 1) >> 4;
            for (int32_t ty = ty0; ty <= ty1 && !(open & (1u << c)); ty++)
                for (int32_t tx = tx0; tx <= tx1; tx++)
                    if ((int32_t)g[ty * MESH_GW + tx] < sb - BBC_MARGIN) { open |= 1u << c; break; }
        }
    }
    if (open) {
        const uint16_t *ord = MESH_ORD, *Q = MESH_Q;
        const uint8_t *K = MESH_K;
        const int16_t *B = MESH_B;
        const uint32_t *gx = (const uint32_t *)(uintptr_t)MESH->gctx;
        const int32_t F = (int32_t)MESH->F;           /* as the insert projected them (mesh_take) */
        const int32_t pcx = *(const int32_t *)gx[0x40110 / 4] >> 1, pcy = *(const int32_t *)gx[0x40114 / 4] >> 1;
        uint32_t n = MESH->n, lo = 0, hi = n;
        while (lo < hi) {                           /* the first face of a bucket below sb */
            uint32_t mid = (lo + hi) >> 1;
            if ((int32_t)Q[ord[mid]] >= sb - BBC_MARGIN) lo = mid + 1; else hi = mid;   /* round 77: nearer by the margin */
        }
        for (uint32_t t = lo; t < n && open; t++) {   /* deep to near: a cell's first cover is its deepest */
            uint32_t i = ord[t];
            if (K[i] == 0xFFu) continue;
            const int16_t *b = B + i * 4u;
            if (b[2] < x0 || b[0] >= x1 || b[3] < y0 || b[1] >= y1) continue;
            int32_t px[3], py[3], have = 0;
            for (c = 0; c < BBC_N * BBC_N; c++) {
                if (!(open & (1u << c))) continue;
                const int32_t cx0 = ex[c & (BBC_N - 1u)], cx1 = ex[(c & (BBC_N - 1u)) + 1u], cy0 = ey[c >> BBC_L], cy1 = ey[(c >> BBC_L) + 1u];
                if (b[2] < cx0 || b[0] >= cx1 || b[3] < cy0 || b[1] >= cy1) continue;
                if (!have) {
                    const int16_t *v = MESH_V + i * 18u;
                    for (int k = 0; k < 3; k++) mesh_scr_i(gx, F, pcx, pcy, v[6 * k], v[6 * k + 1], v[6 * k + 2], &px[k], &py[k]);
                    have = 1;
                }
                if (bbc_tri_meets(px, py, cx0 - 1, cy0 - 1, cx1, cy1)) { cd[c] = Q[i]; open &= ~(1u << c); }
            }
        }
    }
#ifdef A4_FRC3
    {   uint32_t lm = 0u;                           /* round 76: the cells a list face covers */
        for (c = 0; c < BBC_N * BBC_N; c++) if (cd[c] >= 0) lm |= 1u << c;
        ((volatile uint32_t *)A4_GL_SPL)[3] = lm;
    }
#endif
#if defined(A4_COVREDRAW)
    /* round 78: a cell no nearer list face meets but a GPU item's box does (its nearest bucket nearer than the
     * sprite's): -2, drawn at the sprite's own depth and written, those items drawn again after it (cvr_redraw) --
     * their pixels in front of the sprite land, the road never does. Replaces the items' boxes as covers -- but not
     * for a fade (mode 3, KIND_ADDF: its TEXID cannot carry the mark), which keeps round 77's rule */
    if (!cvr) {
#ifdef A4_GPUOBJ
        gobj_bb_cells(sb, ex, ey, cd);
#endif
        for (c = 0; c < BBC_N * BBC_N; c++) if (cd[c] >= 0) return 1;
        return 0;
    }
    cvr_cells(sb, ex, ey, cd);                      /* round 78b: one walk of the items, not one a cell */
    for (c = 0; c < BBC_N * BBC_N; c++) if (cd[c] != -1) return 1;
    return 0;
#else
#ifdef A4_GPUOBJ
    gobj_bb_cells(sb, ex, ey, cd);                  /* the GPU's objects and cars, by their boxes */
#endif
    for (c = 0; c < BBC_N * BBC_N; c++) if (cd[c] >= 0) return 1;
    return 0;
#endif
}
#endif
#ifdef A4_BBREMARK
/* Round 89 (phone round r91n: the opponents' headlights "still showing through the cars"; mark 4's frame held no
 * sprite back). A sprite drawn in place over an item its cells flag (cvr_cells: the item nearer than it, marked
 * pending) has A4_BBREDRAWFIRST draw the batch and the redraw first -- the redraw that mark asked for, made BEFORE the
 * sprite, and the mark cleared with it; the sprite's flagged quads then take their own depth over the body and nothing
 * after them draws it again: a far lamp's glow on the car's cabin, since C99 wherever the car is not one of the span
 * shadow's cars (shs_draw's redraw comes last). Now the items this sprite's own cells met (A4_SHLREDRAW's sob / scb,
 * set by cvr_cells for this sprite) are marked pending again after that flush: drawn once more after it (cvr_redraw,
 * GREATER: only where nearer than the depth it wrote), as before C99 -- and the flush before it still clears what an
 * untested element drew on them. */
static void bb_remark(volatile struct glr *s)
{
    const volatile struct shl *L = SHL;
    const volatile struct gstate *g = GOBJ;
    const volatile struct gcstate *c = GCAR;
    volatile struct cvr *v = CVR;
    if (g->magic == GOBJ_MAGIC && g->frame == s->frames && g->drawn)
        for (uint32_t i = 0; i < g->n && i < GOBJ_NI; i++)
            if (L->sob[i >> 5] & (1u << (i & 31u))) { v->ob[i >> 5] |= 1u << (i & 31u); cvr_box(g->it[i].box); }
    if (c->magic == GCAR_MAGIC && c->frame == s->frames)
        for (uint32_t i = 0; i < c->n && i < GCAR_NI; i++)
            if (L->scb & (1u << i)) { v->cb |= 1u << i; cvr_box(c->it[i].box); }
}
#endif
int a4_gl_bb(const uint32_t *r, const uint32_t *f)
{
#ifdef A4_GPUSKY
    if (SKYS->state == SK_REC) sky_replay(SKYS);     /* blitted before a GPU frame began: the backdrop first */
#endif
#if defined(A4_FLAREFLUSH) && defined(A4_SKYCHECK)
    if (SKYCK2[73] == ((volatile struct glr *)A4_GL_SCRATCH)->frames + 1u) SKYCK2[71]++;   /* bench: after the flare's composite */
#endif
#ifdef A4_SKYTRACE
    sky_trace(3u, f[0x94 / 4]);
#endif
    const uint32_t *spr = (const uint32_t *)r[7];
    int32_t x0 = (int32_t)f[0x34 / 4], x1 = (int32_t)r[4], y0 = (int32_t)r[6], y1 = (int32_t)f[0x30 / 4];
    uint32_t mode = f[0x94 / 4], fade = f[0x98 / 4];
#ifdef A4_BBPROBE
    {   /* diagnosis, 0x412D00 (A4_FLAGHIST's tail): [0] sprites seen, [1] calls, [2..5]
         * calls by mode 0-3, [6] another surface or width, [7] empty rectangles, [8] [9]
         * widest and tallest rectangle; then 12 sprites of 9 words: address, w | h << 16,
         * u mask (+4), v mask (+8), row shift (+0x1c), texels (+0x10), mode | a << 8,
         * calls, the size shifts +0x14 | +0x18 << 16 -- only sprites drawn in a mode
         * other than 2 (round 16: all 9,566 bench calls were mode 2); [120] composites
         * forced by a billboard left to software, [121] outlined fills drawn on the GPU */
        volatile uint32_t *bp = (volatile uint32_t *)0x00412D00u;
        const uint32_t *ctx = (const uint32_t *)f[0x6c / 4];
        bp[1]++; if (mode < 4u) bp[2 + mode]++;
        if (ctx[0x4c / 4] != *(volatile uint32_t *)A4_GL_BB || f[0x64 / 4] != (uint32_t)VP_W) bp[6]++;
        if (x0 >= x1 || y0 >= y1) bp[7]++;
        if ((uint32_t)(x1 - x0) > bp[8] && x1 > x0) bp[8] = (uint32_t)(x1 - x0);
        if ((uint32_t)(y1 - y0) > bp[9] && y1 > y0) bp[9] = (uint32_t)(y1 - y0);
        uint32_t nn = bp[0], i;
        for (i = 0; i < nn; i++) if (bp[10 + i*9] == (uint32_t)(uintptr_t)spr) break;
        if (i == nn && nn < 12u && mode != 2u) {
            volatile uint32_t *e = bp + 10 + i*9;
            e[0] = (uint32_t)(uintptr_t)spr; e[1] = spr[0]; e[2] = spr[1]; e[3] = spr[2];
            e[4] = spr[7]; e[5] = spr[4]; e[6] = mode | (fade << 8); e[7] = 0; e[8] = spr[5] | (spr[6] << 16);
            bp[0] = nn + 1;
        }
        if (i < nn) bp[10 + i*9 + 7]++;
    }
#endif
#ifdef A4_TAKEBB
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (s->up != A4_GL_MAGIC || s->prims == 0) return 0;      /* no GPU frame begun */
#ifdef A4_FLUSHPROBE
    if (s->flushed) fp_ev(5u, 1u);
#endif
    if (s->flushed) { A4_PERF[PF_BBSW]++; return 0; }          /* composited already: software, in order */
    const uint32_t *ctx = (const uint32_t *)f[0x6c / 4];
    if (ctx[0x4c / 4] != *(volatile uint32_t *)A4_GL_BB || f[0x64 / 4] != (uint32_t)VP_W
        || x0 >= x1 || y0 >= y1) {
#ifdef A4_BLDEFER
        /* round 89: into the 3D surface all the same at another row length -- its rows are not the screen's: the list
         * whole first */
        if (ctx[0x4c / 4] == *(volatile uint32_t *)A4_GL_BB && x0 < x1 && y0 < y1 && def_n()) def_flush(6u);
#endif
        A4_PERF[PF_BBSW]++; return 0;                       /* not into this frame's 3D */
    }
    DARKPATH(8u);
    int ti = (mode == 0u || mode == 2u || mode == 3u) ? bb_tex(s, spr) : -1;
    if (ti < 0) {
        /* Drawn by software into the 3D surface (mode 1, the stipple, or a texture the
         * cache refused): composite first, so it lands on the frame's GPU image instead
         * of under it -- before, it survived only where the GPU drew nothing (the sky:
         * round 15's band at the lap line, inferred). What follows is software, in order. */
        A4_PERF[PF_BBSW]++;
#ifdef A4_FLUSHPROBE
        fp_ev(5u, 3u);
#endif
#ifdef A4_BBPROBE
        ((volatile uint32_t *)0x00412D00u)[120]++;
#endif
#ifdef A4_IMM
        a4_gl_flush();
#endif
        return 0;
    }
    /* The blit's caller: TBillboard's draw (+312E6) returns to +31364, and passed r1 =
     * bb + 0x10, whose bb[0x18] is its distance (its sort key, +31368; ZW units, MBX.md
     * round 26). The blit pushed {r0-r7, lr} under its frame: r1 at f+0x70, lr at f+0x8C.
     * Other callers' quads keep no depth. */
    int32_t bbz = 0, bbzd = 0;                     /* the depth used, the TBillboard's (detected) */
#ifdef A4_SHLREDRAW
    {   volatile struct shl *L = SHL; for (uint32_t j = 0; j < 6u; j++) L->sob[j] = 0; L->scb = 0; }
#endif
#if defined(A4_MESH) && defined(A4_BBCELL)
    int32_t bbc_x[BBC_N + 1u], bbc_y[BBC_N + 1u], bbc_d[BBC_N * BBC_N];
    int bbcell = 0;                                 /* round 74: drawn cell by cell (mesh_bb_cells) */
#endif
#ifdef A4_FLARECEN
    uint32_t fcn_fl = 0xFFFFFFFFu; int fcn_unt = 0;   /* bench: the sprite's flags (none read yet); a cell untested */
#endif
#if defined(A4_MESH)
    {   extern const int32_t a4_bbret;
        if (f[0x8c / 4] == (uint32_t)(uintptr_t)&a4_bbret + (uint32_t)a4_bbret) {
            const int32_t *b1 = (const int32_t *)f[0x70 / 4];   /* bb + 0x10 */
            bbzd = b1[2];
#ifdef A4_FLARECEN
            fcn_fl = (uint32_t)b1[-3];
#endif
            if (bbzd < MESH_NEAR + 16 * 8) MESH->nearf = s->frames + 1u;   /* a near sprite (its bucket may
                                                     * be up to 16 farther, flag 0x20000): the near cut on */
#ifndef MESH_NOBBZ                                  /* MESH_NOBBZ: bench, round 26's sprites (no depth) */
            /* Round 28: the game paints a sprite over everything drawn before it, and its
             * distance word is not where it shows -- the nitro flame is a trail of quads at
             * 191-230 over road rows far nearer (MBX.md). Tested, it sank into the table's
             * road, which writes depth in a list frame. So test it only where the game would
             * cover it: a list face of a nearer bucket over its rectangle (round 26's car
             * lights); otherwise window depth 1, untested, as in a frame without the list. */
#ifdef MESH_BBALL
            bbz = bbzd;                             /* bench: round 27's rule, every sprite tested */
#else
            if (MESH_ON()) {
#ifdef A4_BBCELL
                for (uint32_t k = 0; k <= BBC_N; k++) {
                    bbc_x[k] = x0 + (int32_t)(((uint32_t)(x1 - x0) * k) >> BBC_L);
                    bbc_y[k] = y0 + (int32_t)(((uint32_t)(y1 - y0) * k) >> BBC_L);
                }
                bbcell = mesh_bb_cells(b1, bbc_x, bbc_y, bbc_d, mode != 3u);
                if (bbcell) bbz = bbzd;                 /* (a tested sprite, for the census below) */
#ifdef A4_FRC3
                frc3_spr(x0, y0, x1, y1, bbc_d, spr[0], bbzd);
#endif
            }
            if (0) {
#endif
#ifdef A4_SPRCEN
                spr_lf = spr_oc = spr_od = -1;
#endif
                int32_t dz = mesh_bb_depth(b1, x0, y0, x1, y1);
                if (dz) bbz = dz < bbzd ? dz : bbzd;
#ifdef A4_SPRCEN
                if (bbz) spr_rec(s, b1, mode, (uint32_t)(uintptr_t)spr, x0, y0, x1, y1, bbzd, bbz);
#endif
            }
#endif
#endif
        }
    }
#endif
    (void)bbzd;
#ifdef A4_BBSINK
    if (bbzd > 0 && bbzd < 32768) {
        /* bench (check build: software draws the frame, its 1/z buffer holds every
         * perspective face drawn so far): the sprite's opaque pixels where something drawn
         * BEFORE it is nearer than its depth -- the game paints a sprite over all of that, a
         * depth-tested quad loses there. [0] sprites, [1] opaque pixels, [2..6] hidden at
         * depth zw * (1 - f), f = 0, 1/16, 1/8, 1/4, 1/2; [7] rows counted, [8..11] hidden
         * at f = 0 by quarter of the sprite's height, top to bottom; then 8 sprites of
         * (texture, opaque, hidden at 0, opaque of the depth-tested ones); [44..46] the
         * depth-tested sprites, their opaque pixels, those hidden at f = 0 */
        volatile uint32_t *k = (volatile uint32_t *)0x00454100u;
        const uint32_t *gc = (const uint32_t *)MESH->gctx;
        const int32_t *zb = gc ? (const int32_t *)gc[0x40118 / 4] : 0;
        if (zb) {
            const int32_t *rt = (const int32_t *)((uintptr_t)gc + 0x8Cu);
            int32_t zt[5];
            for (int q = 0; q < 5; q++) {
                int32_t w = q == 0 ? bbzd : q == 1 ? bbzd - (bbzd >> 4) : q == 2 ? bbzd - (bbzd >> 3)
                          : q == 3 ? bbzd - (bbzd >> 2) : bbzd - (bbzd >> 1);
                zt[q] = rt[w < 1 ? 1 : w];
            }
            const uint16_t *tex = (const uint16_t *)spr[0x10 / 4];
            uint32_t um = spr[4 / 4], vm = spr[8 / 4], vs = spr[0x1c / 4];
            int32_t uu0 = (int32_t)r[0], vv0 = (int32_t)r[1], ddu = (int32_t)r[5], ddv = (int32_t)f[0x28 / 4];
            int32_t cx0 = x0 < 0 ? 0 : x0, cx1 = x1 > VP_W ? VP_W : x1, cy0 = y0 < 0 ? 0 : y0, cy1 = y1 > VP_H ? VP_H : y1;
            uint32_t op = 0, hid0 = 0, hid2 = 0, h = (uint32_t)(y1 - y0);
            k[0]++;
            for (int32_t y = cy0; y < cy1; y++) {
                int32_t v = vv0 - (y - y0) * ddv;
                uint32_t dy4 = (uint32_t)(y - y0) * 4u;  /* the quarter, without a divide */
                uint32_t qr = (dy4 >= h) + (dy4 >= 2u * h) + (dy4 >= 3u * h);
                for (int32_t x = cx0; x < cx1; x++) {
                    int32_t u = uu0 + (x - x0) * ddu;
                    if (!tex[(((uint32_t)v >> 8) & vm) << vs | (((uint32_t)u >> 8) & um)]) continue;
                    int32_t z = zb[y * VP_W + x];
                    op++;
                    for (int q = 0; q < 5; q++) if (z > zt[q]) k[2 + q]++;
                    if (z > zt[0]) { hid0++; if (qr < 4u) k[8 + qr]++; }
                    (void)hid2;
                }
            }
            k[1] += op;
            if (bbz) {                              /* depth-tested ones: hidden at the depth used */
                int32_t zu = rt[bbz < 1 ? 1 : bbz > 32767 ? 32767 : bbz];
                uint32_t hu = 0;
                for (int32_t y = cy0; y < cy1; y++) {
                    int32_t v = vv0 - (y - y0) * ddv;
                    for (int32_t x = cx0; x < cx1; x++) {
                        int32_t u = uu0 + (x - x0) * ddu;
                        if (tex[(((uint32_t)v >> 8) & vm) << vs | (((uint32_t)u >> 8) & um)] && zb[y * VP_W + x] > zu) hu++;
                    }
                }
                k[44]++; k[45] += op; k[46] += hu;
                if (bbzd < 512) { k[60]++; k[61] += op; k[62] += hu; }   /* the near ones (the flame) */
            }
            uint32_t i;
            for (i = 0; i < 8u; i++) if (k[12 + i * 4] == (uint32_t)(uintptr_t)tex || !k[12 + i * 4]) break;
            if (i < 8u) { k[12 + i * 4] = (uint32_t)(uintptr_t)tex; k[13 + i * 4] += op; k[14 + i * 4] += hid0; if (bbz) k[15 + i * 4] += op; }
        }
    }
#endif
#ifdef A4_BBRECTS
    {   /* bench: this frame's TBillboard sprites, for comparing the two pictures inside them --
         * 0x412E00: [0] count, then up to 31 of (x0 | y0 << 16, x1 | y1 << 16, zw, mode) */
        volatile uint32_t *br = (volatile uint32_t *)0x00412E00u;
        uint32_t nb = br[0];
        if (bbzd > 0 && nb < 31u) {
            br[1 + nb * 4] = ((uint32_t)x0 & 0xFFFFu) | ((uint32_t)y0 << 16);
            br[2 + nb * 4] = ((uint32_t)x1 & 0xFFFFu) | ((uint32_t)y1 << 16);
            br[3 + nb * 4] = (uint32_t)bbzd; br[4 + nb * 4] = mode;
            br[0] = nb + 1;
        }
    }
#endif
    uint32_t kind = mode == 0u ? KIND_TEX : mode == 2u ? KIND_ADD : KIND_ADDF;
    uint32_t id = (kind << 28) | s->cache_id[ti];
    if (kind == KIND_ADDF) id |= (fade > 16u ? 16u : fade) << 20;
#ifdef A4_BBFLAT
    if (kind == KIND_ADD) id = (KIND_FLAT << 28) | 0xF81Fu;   /* bench (round 89, r91l): an additive sprite a solid magenta box */
#endif
#ifdef A4_GLOWVIS
    if (kind == KIND_ADDF) id = (KIND_FLAT << 28) | 0x07E0u;  /* bench (round 89, r91m): a fading sprite (mode 3) a green box */
#endif
#if defined(A4_BBFLAT2) && !defined(A4_BBFLAT)
#error "A4_BBFLAT2 splits A4_BBFLAT's boxes"
#endif
#if defined(A4_FLARECEN) && (defined(A4_SHADLATECHK) || !defined(A4_GPUCAR) || !defined(A4_BBCELL) || !defined(A4_LINEFILL))
#error "A4_FLARECEN uses SHLK's words and CRK1 [40..51], and the cells and cars"
#endif
#if defined(A4_BBFLAT3) && (!defined(A4_BBFLAT) || defined(A4_BBFLAT2))
#error "A4_BBFLAT3 colours A4_BBFLAT's boxes by class, alone"
#endif
    /* u at pixel x0 + k is u0 + k*du; v at row y0 + j is v0 - j*dv (the sprite runs
     * bottom-up). GL samples at pixel centres, so the quad's edges sit half a step out;
     * plus 1/32 texel, so a texel boundary floors as the blit's >> 8 does. Normalised
     * GL_FIXED: c(8.8) * 65536 / (256 * size) = c * 2^(8 - log2 size). */
    int32_t u0 = (int32_t)r[0], v0 = (int32_t)r[1], du = (int32_t)r[5], dv = (int32_t)f[0x28 / 4];
    int32_t sl = u0 - du / 2 + 8, sr = sl + (x1 - x0) * du;
    int32_t tt = v0 + dv / 2 + 8, tb = tt - (y1 - y0) * dv;
    int wl = (int)spr[0x1c / 4], hl = 0;
    for (uint32_t k = spr[8 / 4] + 1u; k > 1u; k >>= 1) hl++;
    int32_t S0 = wl <= 8 ? sl * (1 << (8 - wl)) : sl >> (wl - 8), S1 = wl <= 8 ? sr * (1 << (8 - wl)) : sr >> (wl - 8);
    int32_t T0 = hl <= 8 ? tt * (1 << (8 - hl)) : tt >> (hl - 8), T1 = hl <= 8 ? tb * (1 << (8 - hl)) : tb >> (hl - 8);
#ifdef A4_SHADLATECHK
    SHLK[0] = bbzd;                                 /* bench: the distance of the sprite whose quads may be held */
#endif
#ifdef A4_FLARECEN2
    FLC2D[0] = bbzd;
#endif
#ifdef A4_FLARECEN4
    {   /* the sprite's distance (low 16 bits) and its nudged bucket (mesh_bb_cells' sb) above */
        int32_t sb4 = 0;
        extern const int32_t a4_bbret;
        if (f[0x8c / 4] == (uint32_t)(uintptr_t)&a4_bbret + (uint32_t)a4_bbret) {
            const int32_t *b1 = (const int32_t *)f[0x70 / 4];
            const uint32_t fl = (uint32_t)b1[-3];
            sb4 = (b1[2] - ((fl >> 13) & 1u ? 0x20 : 0)) >> 3;
            if (fl & 0x10000u) sb4 -= 16;
            if (fl & 0x20000u) sb4 += 16;
            if (sb4 < 0) sb4 = 0;
        }
        FLC4D[0] = (int32_t)(((uint32_t)bbzd & 0xFFFFu) | ((uint32_t)sb4 << 16));
    }
#endif
#ifdef A4_SHADLATE
    const int shl_late = shl_wants(s, x0, y0, x1 - 1, y1 - 1);   /* round 89: drawn after the shadow (shl_replay) */
#endif
#if defined(A4_BBREDRAWFIRST) && defined(A4_COVREDRAW) && defined(A4_MESH)
    /* Round 89 (the owner: "Shadows in the brake lights when braking with the nissan"). A sprite over items the redraw
     * will draw again kept its own depth, written over its whole quad (round 78), so the redraw leaves it -- and leaves
     * whatever an untested element drew on those items before the sprite: the player's shadow, which the GPU draws
     * after the car (the game before it), stayed on the car's rear inside each brake-light glow's rectangle (sh_z350:
     * the shadow tinted, exactly those rectangles). Now such a sprite draws the batch and the redraw first, as a fill
     * or a fade does (quad_push): the items are whole again under it, and it still writes its depth over them. A
     * fade (KIND_ADDF) is quad_push's own case. */
#ifdef A4_SHADLATE
    if (!shl_late)                                  /* held back: drawn after everything, no flush needed */
#endif
#ifdef A4_BBREMARK
    if (kind != KIND_ADDF && MESH_ON() && cvr_hits(x0, y0, x1 - 1, y1 - 1)) {
        cvr_flush(s); CVR->k[2]++;
#ifdef A4_BBREMARKAB
        if (!((s->frames >> 6) & 1u))           /* bench: on in the red-marked frames, off (as C109) in the green */
#endif
        bb_remark(s);                               /* round 89 (r91n): and drawn again after it */
    }
#elif defined(A4_FLARECEN3)
    if (kind != KIND_ADDF && MESH_ON() && cvr_hits(x0, y0, x1 - 1, y1 - 1)) {
        cvr_flush(s); CVR->k[2]++;
        /* bench (round 89, r91n): [0] additive sprites flushed first, [1] of them whose cells flagged a car (redrawn
         * before them, its mark cleared), [2] of those a car not among the span shadow's cars so far (nothing after
         * them draws it unless a later sprite marks it), [3] additive sprites drawn in place, [4] held */
        if (kind == KIND_ADD) {
            volatile int32_t *W = FLC3W;
            const struct shb *h = SHB;
            const uint32_t sc = h->magic == SHB_MAGIC && h->frame == s->frames ? h->scars : 0u;
            if (W[15] != 0x33434C46) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = 0x33434C46; }
            W[0]++; if (SHL->scb) W[1]++; if (SHL->scb & ~sc) W[2]++;
        }
    }
#else
    if (kind != KIND_ADDF && MESH_ON() && cvr_hits(x0, y0, x1 - 1, y1 - 1)) { cvr_flush(s); CVR->k[2]++; }
#endif
#endif
#ifdef A4_FLARECEN3
    if (kind == KIND_ADD && MESH_ON()) {
        volatile int32_t *W = FLC3W;
        if (W[15] != 0x33434C46) { for (uint32_t j = 0; j < 15u; j++) W[j] = 0; W[15] = 0x33434C46; }
        if (shl_late) W[4]++; else W[3]++;
    }
#endif
#if defined(A4_SHADLATE)
    if (shl_late) SHL->rec = 1;
#ifdef A4_SHLREDRAW
    if (shl_late) {   /* round 89 (r91l): the items its quads take their own depth over -- its cells' and those pending now */
        volatile struct shl *L = SHL;
        const volatile struct cvr *v = CVR;
        for (uint32_t j = 0; j < 6u; j++) L->hob[j] |= L->sob[j] | (v->pend ? v->ob[j] : 0u);
        L->hcb |= L->scb | (v->pend ? v->cb : 0u);
    }
#endif
#elif defined(A4_SHADSPAN)
    if (MESH_ON() && shs_hits(x0, y0, x1 - 1, y1 - 1)) shs_exclude(x0, y0, x1 - 1, y1 - 1);
#endif
#if defined(A4_MESH) && defined(A4_BBCELL)
    if (bbcell) {
        /* each row of cells, one quad per run of equal covers: its texture from the same lines as the whole
         * quad's (sl + (x - x0) du, tt - (y - y0) dv), so the runs meet without a seam */
        for (uint32_t ry = 0; ry < BBC_N; ry++) {
            const int32_t ya = bbc_y[ry], yb = bbc_y[ry + 1u];
            if (yb <= ya) continue;
            const int32_t ta = tt - (ya - y0) * dv, tb2 = tt - (yb - y0) * dv;
            const int32_t Ta = hl <= 8 ? ta * (1 << (8 - hl)) : ta >> (hl - 8), Tb = hl <= 8 ? tb2 * (1 << (8 - hl)) : tb2 >> (hl - 8);
            uint32_t cx = 0;
            while (cx < BBC_N) {
                const int32_t d = bbc_d[ry * BBC_N + cx];
                uint32_t ce = cx + 1u;
                while (ce < BBC_N && bbc_d[ry * BBC_N + ce] == d) ce++;
                const int32_t xa = bbc_x[cx], xb = bbc_x[ce];
                if (xb > xa) {
                    const int32_t sa = sl + (xa - x0) * du, sb2 = sl + (xb - x0) * du;
                    const int32_t Sa = wl <= 8 ? sa * (1 << (8 - wl)) : sa >> (wl - 8), Sb = wl <= 8 ? sb2 * (1 << (8 - wl)) : sb2 >> (wl - 8);
#ifdef A4_COVREDRAW
                    if (d == -2 || (d == -1 && mode != 3u && cvr_hits(xa, ya, xb - 1, yb - 1))) {
                        /* round 78: GPU items only, or none but over an item the redraw will draw again -- its own
                         * depth, written */
                        quad_push(s, xa, ya, xb, yb, Sa, Ta, Sb, Tb, id | CVR_FLAG, bbzd);
                        CVR->k[3]++;
                    } else
#endif
                    {
                    const int32_t z = d < 0 ? 0 : ((d + 1) * 8 < bbzd ? (d + 1) * 8 : bbzd);
#ifdef A4_FLARECEN
                    if (d < 0) fcn_unt = 1;
#endif
                    quad_push(s, xa, ya, xb, yb, Sa, Ta, Sb, Tb, id, z);
                    }
                }
                cx = ce;
            }
        }
    } else
#endif
#if defined(A4_COVREDRAW) && defined(A4_MESH)
    if (!bbz && bbzd > 0 && bbzd < 32768 && (id >> 28) != KIND_ADDF && cvr_hits(x0, y0, x1 - 1, y1 - 1)) {
        quad_push(s, x0, y0, x1, y1, S0, T0, S1, T1, id | CVR_FLAG, bbzd);   /* round 78: its own depth, written */
        CVR->k[3]++;
    } else
#endif
    quad_push(s, x0, y0, x1, y1, S0, T0, S1, T1, id, bbz);
#ifdef A4_FLARECEN
    if (mode == 2u && fcn_fl != 0xFFFFFFFFu && MESH_ON()) flarecen(s, fcn_fl, bbzd, x0, y0, x1 - 1, y1 - 1, bbcell ? fcn_unt : !bbz);
#endif
#ifdef A4_SHADLATE
    SHL->rec = 0;
#endif
    A4_PERF[PF_BB]++;
#ifdef A4_DUALCAP
    return 0;                                       /* bench instrument: software draws it all */
#endif
    /* the additive modes are drawn by software too, as KIND_ADD triangles are: its glow
     * is the one that stays where the GPU drew nothing (the sky) */
#ifdef A4_GPUSKY
#ifdef A4_SKYCHECK
    if (mode != 0u && sky_rows(s) && y1 > (int32_t)sky_rows(s)) sky_check_expect(y0, y1 - 1);
#endif
#ifdef A4_BLDEFER
#ifdef A4_BLDEFERCHK
    uint32_t dfk_banded = 0;
#endif
    if (mode != 0u && y1 > (int32_t)sky_rows(s) && def_n() && def_over(x0, y0, x1 - 1, y1 - 1)) {
        def_band(y0, y1 - 1, 2u);
#ifdef A4_BLDEFERCHK
        dfk_banded = 0x80000000u;
#endif
    }
#ifdef A4_BLDEFERCHK
    if (mode != 0u && def_n() && y1 > (int32_t)sky_rows(s)) dfk_wlog(x0, y0, x1 - 1, y1 - 1);
    if (mode != 0u && def_n()) {   /* bench: every software blit while copies are listed (bit 31: it banded; 30: above the sky) */
        const uint32_t b = DFK_BBL[0];
        if (b < 64u) {
            volatile uint32_t *r = DFK_BBL + 1u + b * 3u;
            r[0] = (DEF[4] & 0x3FFFFFFFu) | dfk_banded | (y1 <= (int32_t)sky_rows(s) ? 0x40000000u : 0u);
            r[1] = (uint32_t)x0 | (uint32_t)y0 << 16; r[2] = (uint32_t)x1 | (uint32_t)y1 << 16;
        }
        DFK_BBL[0] = b + 1u;
    }
#endif
#endif
#ifdef A4_DEFERCEN
    if (mode != 0u && y1 > (int32_t)sky_rows(s) && SKYS->state == SK_GPU) {
        volatile uint32_t *C = crk_get();
        C[44]++;
        if (DFC[0] == s->frames) {
            uint32_t hit = 0;
            for (uint32_t k = 0; k < DFC[1]; k++) {
                volatile uint32_t *e = DFC + 16u + k * 4u;
                const int32_t ey0 = (int32_t)(e[0] & 0xFFFFu), ey1 = (int32_t)(e[0] >> 16);
                const int32_t ex0 = (int32_t)(e[1] & 0xFFFFu), ex1 = (int32_t)(e[1] >> 16);
                if (y0 <= ey1 && y1 - 1 >= ey0 && x0 <= ex1 && x1 - 1 >= ex0) { e[2] |= 0x100u; hit = 1; }
            }
            C[45] += hit;
        }
    }
#endif
    return (mode == 0u || y1 <= (int32_t)sky_rows(s)) ? 1 : 0;   /* within the GPU's backdrop: the GPU's alone */
#else
    return mode == 0u ? 1 : 0;
#endif
#else
    (void)spr; (void)x0; (void)x1; (void)y0; (void)y1; (void)mode; (void)fade;
    return 0;
#endif
}

/* The game's rectangle fill (+2AB08: surface, x, y, w, h, colour, border; 0x1000 is
 * "none"), at +2AB0C (a4_fill_tramp), f = its sp: f[1..4] = r0..r3 as pushed, f[10..12]
 * the three stack arguments. The takedown and race-end letterbox bars are its solid
 * black fills (+125EA, +127EE), drawn after the 3D pass and before the HUD -- so before
 * the composite, which covered them wherever the GPU drew (round 12: the bars only over
 * the sky). A fill into this frame's 3D surface goes to the batch as flat quads and
 * returns 1 (the fill returns at once); another surface, or a fill after the composite,
 * 0 (it runs). No clip: the fill has none either. */
int a4_gl_fill(const uint32_t *f)
{
#ifdef A4_GPUSKY
    if (SKYS->state == SK_REC) sky_replay(SKYS);     /* filled before a GPU frame began: the backdrop first */
#endif
#ifdef A4_SKYTRACE
    sky_trace(5u, 0u);
#endif
#ifdef A4_TAKEFILL
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (s->up != A4_GL_MAGIC || s->prims == 0 || s->flushed) return 0;
    const uint32_t *surf = (const uint32_t *)f[1];
    int32_t x = (int32_t)f[2], y = (int32_t)f[3], w = (int32_t)f[4], h = (int32_t)f[10];
    uint32_t col = f[11], border = f[12];
    if (surf[1] != *(volatile uint32_t *)A4_GL_BB || ((const uint16_t *)surf)[4] != (uint16_t)VP_W
        || w <= 0 || h <= 0 || (border == 0x1000u && col == 0x1000u)) {
#ifdef A4_BLDEFER
        if (surf[1] == *(volatile uint32_t *)A4_GL_BB && w > 0 && h > 0 && def_n()) def_flush(7u);   /* round 89: the list first */
#endif
        return 0;
    }
    if (border == 0x1000u) {
        quad_push(s, x, y, x + w, y + h, 0, 0, 0, 0, (KIND_FLAT << 28) | (col & 0xFFFFu), 0);
    } else {
        /* the outlined fill (+2AB50): its edge pixels in the border colour, the inside in
         * the fill colour unless that is "none" -- as four edge quads and one inner one,
         * so it keeps its place among the triangles too (software drew it before the
         * composite, which covered it wherever the GPU drew) */
        uint32_t bid = (KIND_FLAT << 28) | (border & 0xFFFFu);
        int32_t x1 = x + w, y1 = y + h;
        quad_push(s, x, y, x1, y + 1, 0, 0, 0, 0, bid, 0);
        if (h > 1) quad_push(s, x, y1 - 1, x1, y1, 0, 0, 0, 0, bid, 0);
        if (h > 2) {
            quad_push(s, x, y + 1, x + 1, y1 - 1, 0, 0, 0, 0, bid, 0);
            if (w > 1) quad_push(s, x1 - 1, y + 1, x1, y1 - 1, 0, 0, 0, 0, bid, 0);
            if (w > 2 && col != 0x1000u)
                quad_push(s, x + 1, y + 1, x1 - 1, y1 - 1, 0, 0, 0, 0, (KIND_FLAT << 28) | (col & 0xFFFFu), 0);
        }
#ifdef A4_BBPROBE
        ((volatile uint32_t *)0x00412D00u)[121]++;
#endif
    }
    A4_PERF[PF_FILL]++;
#ifdef A4_DUALCAP
    return 0;                                       /* bench instrument: software draws it all */
#endif
    return 1;
#else
    (void)f;
    return 0;
#endif
}

/* The blit's two-scale sibling (+3059E, a4_bb2_tramp; "two-depth" until round 84: it takes an x and a y scale where
 * +3015E takes one): not reproduced, and never called in LA or Paris. Until round 84 its first call composited the
 * frame -- what followed went to software, in order. Dubai calls it in the middle of the 3D pass (the sun and its
 * flare, ~114 triangles in: dbfp, MBX.md round 84), and the software road then painted over the composited cars (the
 * owner's vanishing cars). Now the sprite is left to the software blit under the GPU's picture: it shows wherever the
 * GPU draws nothing (the sky), and the frame stays on the GPU. Lost: the glow over GPU-drawn pixels it would cover
 * (far buildings under the sun). The calls are counted for the capture header. A4_BB2FLUSH (bench): the old rule. */
void a4_gl_bb2(void)
{
#ifdef A4_BLDEFER
    if (def_n() && !((volatile struct glr *)A4_GL_SCRATCH)->flushed) def_flush(3u);   /* its software blit comes next */
#endif
    if (((volatile struct glr *)A4_GL_SCRATCH)->up == A4_GL_MAGIC) A4_PERF[PF_BB2]++;
#ifdef A4_GPUSKY
    {   volatile struct glr *s_ = (volatile struct glr *)A4_GL_SCRATCH;
        SKYS->bb2f = s_->frames; SKYS->bb2n++;
        /* census [65] calls, [66] of them in a frame whose backdrop the GPU drew, before its composite (the sun
         * lost under the GPU's sky: the first frame of one coming into view) -- A4_SKYCEN's words, not built with it */
        SKYCK2[65]++; if (SKYS->state == SK_GPU && !s_->flushed) SKYCK2[66]++; }
#endif
#if defined(A4_IMM) && defined(A4_BB2FLUSH)
    a4_gl_flush();
#endif
}

/* Shadows once a pixel without a stencil (the N95 has none, round 10): depth-test them
 * NOTEQUAL and let them write. Their z is 0, window depth 0.5, a value no flags-1
 * triangle has (theirs are 0.5 + ZK/ZW/2 > 0.5) and the clear (0) is not: the first
 * shadow at a pixel passes and stamps 0.5, the next fails. The cost: a later flags-1
 * triangle there passes GEQUAL against 0.5 where the game's buffer still held the
 * road's 1/z (the shadow span does not write it). */
static int shad_zstamp(void)
{
#ifdef A4_SHADZ
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return s->sbits == 0 && s->zbits != 0;
#else
    return 0;
#endif
}

/* Undo what entering a kind changed, back to the bring-up state (KIND_TEX). */
static void kind_leave(uint32_t st)
{
    if (st == KIND_FLAT || st == KIND_SHAD) gl_enable(GL_TEXTURE_2D);
    if (st == KIND_FLAT || st == KIND_SHAD || st == KIND_ADD || st == KIND_ADDF) gl_color4x(FX, FX, FX, FX);
    if (st == KIND_ADD || st == KIND_ADDF) { gl_texenvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); gl_enable(GL_ALPHA_TEST); }
    if (st == KIND_ADD || st == KIND_ADDF || st == KIND_SHAD || st == KIND_ALPHA) gl_disable(GL_BLEND);
#ifdef A4_MESH
    if (MESH_ON()) {                                /* mesh_enter's: every class tested, only TEXZ writing */
        if (st != KIND_TEXZ) gl_depthmask(1);
        gl_disable(GL_DEPTH_TEST);
        return;                                     /* no stencil or depth stamp in a mesh frame */
    }
#endif
    if (st == KIND_TEXZ) gl_disable(GL_DEPTH_TEST);
    if (st == KIND_SHAD && ((volatile struct glr *)A4_GL_SCRATCH)->sbits) gl_disable(GL_STENCIL_TEST);
    if (st == KIND_SHAD && shad_zstamp()) { gl_depthfunc(GL_GEQUAL); gl_disable(GL_DEPTH_TEST); }
}

#ifdef A4_MESH
/* A mesh frame: the list's faces are in the depth buffer before the table draws, so every
 * class of the table tests its true depth (tri_conv; a quad sits at window depth 1, as
 * untested), and writes it only where the game's own span does (KIND_TEXZ): painter's
 * among themselves as before, hidden behind a nearer list face, drawn over a farther one. */
static void mesh_enter(uint32_t kind)
{
#ifdef A4_SHADNODEPTH
    /* bench (round 37, the owner: the stock game draws the car's shadow whole): shadows
     * untested in a list frame, painted over whatever is there as the game paints them */
    if (kind == KIND_SHAD) { gl_disable(GL_DEPTH_TEST); gl_depthmask(0); return; }
#endif
    gl_enable(GL_DEPTH_TEST);
    if (kind != KIND_TEXZ) gl_depthmask(0);
}
#endif

/* One run of equal TEXID words: switch GL state if its kind differs from the
 * previous run's (*st), then draw. The state left between runs is the kind's own;
 * batch_draw restores KIND_TEX (the bring-up state) when it is done. */
static void draw_run(uint32_t mat, uint32_t first, uint32_t count, uint32_t *st, const uint16_t *ix)
{
#ifdef A4_COVREDRAW
    /* round 78: a run of elements the redraw must not cover, or under items it will draw again: every test passed,
     * its depth written (CVR_FLAG never set on KIND_ADDF, whose top byte is its fade) */
    const uint32_t cvf = (mat >> 28) != KIND_ADDF && (mat & CVR_FLAG) && MESH_ON();
    const uint32_t cvw = (mat >> 28) != KIND_ADDF && (mat & CVR_WRITE) && MESH_ON();
    if ((mat >> 28) != KIND_ADDF) mat &= ~(CVR_FLAG | CVR_WRITE);
#endif
    uint32_t kind = mat >> 28;
    if (kind == KIND_TEXZ && !((volatile struct glr *)A4_GL_SCRATCH)->zbits)
        kind = KIND_TEX;                            /* no depth buffer: draw untested */
#ifdef A4_KINDVIS
    /* diagnosis: flat triangles bright green, additive ones bright cyan, shadows bright
     * red, all opaque and untextured, so a capture shows which class an object is */
    if (kind == KIND_FLAT || kind == KIND_ADD || kind == KIND_ADDF || kind == KIND_SHAD || kind == KIND_ALPHA) {
        kind_leave(*st);
        gl_disable(GL_TEXTURE_2D);
        *st = KIND_FLAT;
        if (kind == KIND_FLAT) gl_color4x(0, FX, 0, FX);
        else if (kind == KIND_ALPHA) gl_color4x(FX, FX, 0, FX);   /* alpha-map class yellow */
        else if (kind == KIND_ADD || kind == KIND_ADDF) gl_color4x(0, FX, FX, FX);
        else gl_color4x(FX, 0, 0, FX);                 /* shadows red */
        if (ix) gl_drawelements(GL_TRIANGLES, (int)(count*3), GL_UNSIGNED_SHORT, ix + first*3);
        else gl_drawarrays(GL_TRIANGLES, (int)(first*3), (int)(count*3));
        return;
    }
#endif
    if (kind != *st) {
        kind_leave(*st);
        /* Each blended class leaves dst alpha (the drawn-mask: 1 where an opaque class
         * drew, 0 elsewhere) as it found it by its own blend, without glColorMask -- a
         * masked channel was the round-11 slowdown on the N95 (MBX.md). */
        if (kind == KIND_FLAT) gl_disable(GL_TEXTURE_2D);
        else if (kind == KIND_TEXZ) gl_enable(GL_DEPTH_TEST);
        else if (kind == KIND_ADD || kind == KIND_ADDF) {
            /* fragment alpha 0 (MODULATE by a colour of alpha 0), so ONE/ONE adds the
             * texel to RGB and nothing to alpha; the alpha test is off for it, and the key
             * texels, 0, add nothing. KIND_ADDF's colour is its run's a/16 (below). */
            gl_disable(GL_ALPHA_TEST);
            gl_texenvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            gl_color4x(FX, FX, FX, 0);
            gl_enable(GL_BLEND); gl_blendfunc(GL_ONE, GL_ONE);
        }
        else if (kind == KIND_ALPHA) {
            /* premultiplied texels (tex_upload_alpha), weighted by dst alpha: T*a + dst*(1-a)
             * where an opaque class drew (alpha 1), the backdrop untouched in alpha (0) for
             * software's own drawing of it; alpha out = da*a + da*(1-a) = da */
            gl_enable(GL_BLEND); gl_blendfunc(GL_DST_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
#ifdef A4_MESH
        else if (kind == KIND_SHAD && MESH_ON()) {
            /* The shadow's once-a-pixel stamp in dst alpha instead of depth (which now holds
             * the list's faces, and a depth stamp would pass over them): DST_COLOR /
             * ONE_MINUS_DST_ALPHA with src 3/4 gives rgb * (3/4 + 1 - a), alpha * (3/4 + 1 -
             * a) * a... = dst * 3/4 where alpha is 1 (drawn, not yet darkened), dst where it
             * is 3/4 (darkened once: alpha stays 3/4), and alpha 0 (the backdrop) stays 0. */
            gl_disable(GL_TEXTURE_2D); gl_enable(GL_BLEND); gl_blendfunc(GL_DST_COLOR, GL_ONE_MINUS_DST_ALPHA);
#ifdef A4_SHADTINT
            gl_color4x(0, 0, FX, (FX * 12) / 16);  /* bench (round 89, the brake lights): where the shadow lands, blue only */
#else
            gl_color4x((FX * 12) / 16, (FX * 12) / 16, (FX * 12) / 16, (FX * 12) / 16);
#endif
        }
#endif
        else if (kind == KIND_SHAD) {
            /* dst * 12/16 in RGB, alpha * 1 */
            gl_disable(GL_TEXTURE_2D); gl_enable(GL_BLEND); gl_blendfunc(GL_ZERO, GL_SRC_COLOR);
#ifdef A4_SHADTINT
            gl_color4x(0, 0, FX, FX);              /* bench (round 89): blue only */
#else
            gl_color4x((FX * 12) / 16, (FX * 12) / 16, (FX * 12) / 16, FX);
#endif
            /* once a pixel a frame (the span's stamp map): pass where the stencil is 0,
             * then INCR it (func/op set at bring-up, cleared with the frame); without a
             * stencil, the depth stamp (shad_zstamp) */
            if (((volatile struct glr *)A4_GL_SCRATCH)->sbits) gl_enable(GL_STENCIL_TEST);
            else if (shad_zstamp()) { gl_enable(GL_DEPTH_TEST); gl_depthfunc(GL_NOTEQUAL); }
        }
#ifdef A4_MESH
        if (MESH_ON()) mesh_enter(kind);
#endif
        *st = kind;
    }
    if (kind == KIND_FLAT) {
        /* RGB565 -> GL_FIXED, c*FX/31 (or /63) without a divide; exact at both ends */
        uint32_t r = (mat >> 11) & 31u, g = (mat >> 5) & 63u, b = mat & 31u;
        gl_color4x(r == 31u ? FX : (int)(r * 2114u), g == 63u ? FX : (int)(g * 1040u + (g >> 2)),
                   b == 31u ? FX : (int)(b * 2114u), FX);
    } else if (kind == KIND_ADDF) {
        /* the billboard's mode 3: dst + (sat(dst + T) - dst) * a/16 -- dst + T*a/16 here,
         * the same short of saturation */
        int a = (int)((mat >> 20) & 0xFFu) * (FX / 16);
        gl_color4x(a, a, a, 0);
        gl_bindtex(GL_TEXTURE_2D, mat & 0xFFFFFu);
    } else if (kind != KIND_SHAD) {
        gl_bindtex(GL_TEXTURE_2D, mat & 0x0FFFFFFFu);
    }
#ifdef A4_COVREDRAW
    if (cvf) { gl_depthfunc(GL_ALWAYS); gl_depthmask(1); }
    else if (cvw) gl_depthmask(1);
#endif
    /* an index list (AB_INDEXED): the run's triangles where they sit in the batch, in run
     * order -- the same triangles in the same order as the copy draws */
    if (ix) gl_drawelements(GL_TRIANGLES, (int)(count*3), GL_UNSIGNED_SHORT, ix + first*3);
    else gl_drawarrays(GL_TRIANGLES, (int)(first*3), (int)(count*3));
#ifdef A4_COVREDRAW
    if (cvf) { gl_depthfunc(GL_GEQUAL); gl_depthmask(kind == KIND_TEXZ ? 1 : 0); }   /* mesh_enter's */
    else if (cvw) gl_depthmask(kind == KIND_TEXZ ? 1 : 0);
#endif
}

#ifdef A4_M1HOOK
/* round 89: the batch's reflecting paint triangles again (m1h_note), over the last capture at their points -- as m1s_pass
 * draws the GPU car's: (1 - dst alpha, 1), so a reflecting texel (alpha 0x80) gets 0.498 of twice the quarter, any other
 * none, and the first reflection at a pixel leaves it 0xFF; nearest first (the table is drawn far to near), so where two
 * such faces overlap the one on top reflects. The table's own depth state and the batch's own corners: where the
 * triangle drew, its copy passes. vp, up: the arrays the batch left set. */
static void m1h_pass(uint32_t nt, const void *vp, const void *up)
{
    volatile struct m1sky *S = M1S;
    if (S->magic != M1S_MAGIC || !S->hn) return;
    const uint32_t n = S->hn;
    S->hn = 0;
    if (!S->mi || S->hlast >= nt || !S->cur) return;
    uint16_t *ix = (uint16_t *)(uintptr_t)S->hix;
    for (uint32_t i = 0, j = n - 1u; i < j; i++, j--)
        for (uint32_t k = 0; k < 3u; k++) { const uint16_t t = ix[3u * i + k]; ix[3u * i + k] = ix[3u * j + k]; ix[3u * j + k] = t; }
    int TM[16];
    for (int i = 0; i < 16; i++) TM[i] = 0;
    TM[0] = 12; TM[5] = 64; TM[10] = FX; TM[15] = FX;   /* x16 screen points to the capture (m1s_pass) */
    gl_matrixmode(GL_TEXTURE); gl_loadmatrixx(TM);
    gl_bindtex(GL_TEXTURE_2D, S->cur);
    gl_vertexptr(4, GL_FIXED, 0, (const void *)A4_GL_POS);
    gl_texcoordptr(2, GL_SHORT, 0, (const void *)(uintptr_t)S->tc);
#ifdef A4_MESH
    if (MESH_ON()) mesh_enter(KIND_TEX);
#endif
    gl_enable(GL_BLEND); gl_blendfunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE);
    gl_drawelements(GL_TRIANGLES, (int)(3u * n), GL_UNSIGNED_SHORT, ix);
    gl_disable(GL_BLEND);
    kind_leave(KIND_TEX);
    gl_loadidentity(); gl_matrixmode(GL_MODELVIEW);
    gl_vertexptr(4, GL_FIXED, 0, vp);
    gl_texcoordptr((int)UVC, GL_FIXED, 0, up);
    tim2()[39]++;
}
#endif
/* Draw the accumulated frame in arrival order, one glDrawArrays per run of
 * consecutive equal TEXID words (same texture or colour, same kind). Identical
 * pixels to the per-triangle path; just fewer GL calls. No depth, no sort. */
static void BATCH_DRAW_FN(uint32_t nt)
{
    if (nt == 0) return;
    if (nt > MAXT) nt = MAXT;
#ifdef A4_LINEREC
    lte_take(nt);
#endif
    uint32_t *TEXID = (uint32_t *)A4_GL_TEXID;
#ifdef A4_REORDER
    if (((volatile struct glr *)A4_GL_SCRATCH)->fmode & AB_REORDER) {
    uint32_t t0 = a4_ntick();
    struct reo *ro = RO;
    const int16_t *tb = (const int16_t *)A4_GL_TBOX;
#ifdef A4_DEFER
    volatile struct glr *sg = (volatile struct glr *)A4_GL_SCRATCH;
    int defer = (sg->fmode & AB_DEFER) != 0;
    if (defer) {
        /* pass 1: each record's texture (TEXID) and box (TBOX), and the frame's drawn rows */
        int16_t *tbw = (int16_t *)A4_GL_TBOX;
        uint32_t miny = sg->miny, maxy = sg->maxy, nflat = 0, nadd = 0, nshad = 0;
        for (uint32_t t = 0; t < nt; t++) {
            const uint32_t *r = DEFR(t);
            if (r[0] == DEF_QUAD) {
                TEXID[t] = r[1];
                tbox_calc(tbw + t * 4u, (int16_t)(r[2] & 0xFFFFu), (int16_t)(r[2] >> 16), (int16_t)(r[3] & 0xFFFFu), (int16_t)(r[3] >> 16));
                continue;
            }
            uint32_t kind = r[0] & 15u, id; int wsh, hsh;
            if (tri_tex(sg, kind, (int)((r[0] >> 4) & 1u), r[1], (const uint16_t *)r[2], (const uint16_t *)r[3], &id, &wsh, &hsh) == -1) {
                TEXID[t] = DEF_DROP; tbox_calc(tbw + t * 4u, 0x4000, 0x4000, -0x4000, -0x4000);   /* empty: passes everything */
                ((volatile uint32_t *)0x00412D00u)[109]++;                 /* taken, then lost (expect 0) */
                continue;
            }
            TEXID[t] = id;
            int32_t ylo, yhi, xlo, xhi;
            ext3((int16_t)(r[4] & 0xFFFFu), (int16_t)(r[5] & 0xFFFFu), (int16_t)(r[6] & 0xFFFFu), &xlo, &xhi);
            ext3((int16_t)(r[4] >> 16), (int16_t)(r[5] >> 16), (int16_t)(r[6] >> 16), &ylo, &yhi);
            tbox_calc(tbw + t * 4u, xlo, ylo, xhi, yhi);
            int32_t a = ylo < 0 ? 0 : ylo >= VP_H ? VP_H - 1 : ylo, b = yhi < 0 ? 0 : yhi >= VP_H ? VP_H - 1 : yhi;
            if ((uint32_t)a < miny) miny = (uint32_t)a;
            if ((uint32_t)b > maxy) maxy = (uint32_t)b;
            if (kind == KIND_FLAT) nflat++; else if (kind == KIND_ADD) nadd++; else if (kind == KIND_SHAD) nshad++;
        }
        sg->miny = miny; sg->maxy = maxy;
        A4_PERF[PF_FLAT] += nflat; A4_PERF[PF_ADD] += nadd; A4_PERF[PF_SHAD] += nshad;
    }
#endif
    uint32_t nr = 0, runs0 = 1;
    for (uint32_t t = 0; t < nt; t++) {
        uint32_t key = TEXID[t];
        if (t && key != TEXID[t - 1]) runs0++;
        int32_t x0 = tb[t*4], y0 = tb[t*4+1], x1 = tb[t*4+2], y1 = tb[t*4+3];
        int r = (int)nr - 1, found = -1;
        for (uint32_t steps = 0; r >= 0 && steps <= REO_SCAN; r--, steps++) {
            if (ro->key[r] == key) { found = r; break; }
            const int16_t *rb = &ro->box[r * 4];
            if (x1 < rb[0] || rb[2] < x0 || y1 < rb[1] || rb[3] < y0) continue;   /* apart: pass it */
            break;                                  /* shares pixels: t stays after it */
        }
        int16_t *b;
        if (found < 0) {
            found = (int)nr++;
            ro->key[found] = key; ro->head[found] = (uint16_t)t; ro->cnt[found] = 0;
            b = &ro->box[found * 4];
            b[0] = (int16_t)x0; b[1] = (int16_t)y0; b[2] = (int16_t)x1; b[3] = (int16_t)y1;
        } else {
            ro->next[ro->tail[found]] = (uint16_t)t;
            b = &ro->box[found * 4];
            if (x0 < b[0]) b[0] = (int16_t)x0;
            if (y0 < b[1]) b[1] = (int16_t)y0;
            if (x1 > b[2]) b[2] = (int16_t)x1;
            if (y1 > b[3]) b[3] = (int16_t)y1;
        }
        ro->tail[found] = (uint16_t)t; ro->cnt[found]++;
    }
    uint16_t *ix = 0;
#ifdef A4_DEFER
    if (defer) {
        /* pass 3: each run's records converted straight into the arrays the GL reads */
        int32_t *po = ro->pos, *uo = ro->uv;
        for (uint32_t r = 0; r < nr; r++) {
            uint32_t t = ro->head[r];
            if (ro->key[r] == DEF_DROP) { ro->cnt[r] = 0; continue; }   /* drawn as nothing */
            for (uint32_t c = ro->cnt[r]; c; c--) {
                const uint32_t *d = DEFR(t);
                if (d[0] == DEF_QUAD) {
                    for (int k = 0; k < 3; k++) {
                        po[k*4] = (int32_t)d[4 + k*2] * 4096; po[k*4+1] = (int32_t)d[5 + k*2] * 4096;
                        po[k*4+2] = 0; po[k*4+3] = 4096;
                        uo[k*2] = (int32_t)d[10 + k*2]; uo[k*2+1] = (int32_t)d[11 + k*2];
                    }
                } else {
                    uint32_t kind = d[0] & 15u;
                    int wsh = 0, hsh = 0;
                    if (kind != KIND_SHAD && kind != KIND_FLAT) {
                        const uint32_t *ts = (const uint32_t *)d[1];
                        uint32_t tw = ts[1] + 1, th = ts[2] + 1;
                        wsh = tw ? 31 - __builtin_clz(tw) : 0; hsh = th ? 31 - __builtin_clz(th) : 0;
                    }
                    int32_t x0 = (int16_t)(d[4] & 0xFFFFu), y0 = (int16_t)(d[4] >> 16);
                    int32_t x1 = (int16_t)(d[5] & 0xFFFFu), y1 = (int16_t)(d[5] >> 16);
                    int32_t x2 = (int16_t)(d[6] & 0xFFFFu), y2 = (int16_t)(d[6] >> 16);
                    int32_t xlo, xhi, ylo, yhi;
                    ext3(x0, x1, x2, &xlo, &xhi); ext3(y0, y1, y2, &ylo, &yhi);
                    tri_conv(kind, wsh, hsh, x0, y0, x1, y1, x2, y2, (int32_t)d[7], (int32_t)d[8], (int32_t)d[9], d + 10,  /* fb 0 */
                             xlo, xhi, ylo, yhi, po, uo, 0);
                }
#ifdef A4_DEFERCHECK
                {   /* bench: these words against the lean path's at the hook (0x412D00 [110]
                     * triangles differing, [111] checked, [112] the first's word) */
                    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
                    const uint32_t *sh = (const uint32_t *)0x00423000u + t * 24u;
                    int bad = -1;
                    if (!sh[19]) bad = 98;
                    for (int k = 0; k < 12 && bad < 0; k++) if ((uint32_t)po[k] != sh[k]) bad = k;
                    for (int k = 0; k < 6 && bad < 0; k++) if ((uint32_t)uo[k] != sh[12 + k]) bad = 12 + k;
                    if (bad < 0 && TEXID[t] != sh[18]) bad = 18;
                    if (bad < 0 && (tb[t*4] != ((const int16_t *)(sh + 20))[0] || tb[t*4+1] != ((const int16_t *)(sh + 20))[1]
                                    || tb[t*4+2] != ((const int16_t *)(sh + 20))[2] || tb[t*4+3] != ((const int16_t *)(sh + 20))[3])) bad = 20;
                    if (bad >= 0) { if (!ck[110]) ck[112] = (uint32_t)bad; ck[110]++; }
                    ck[111]++;
                }
#endif
                po += 3u * POSC; uo += 3u * UVC;
                t = ro->next[t];
            }
        }
    } else
#endif
    if (((volatile struct glr *)A4_GL_SCRATCH)->fmode & AB_INDEXED) {
        /* the index list in run order, in the copy's place (nothing is copied in this mode):
         * 3 * 512 indices < 2^16 */
        ix = (uint16_t *)ro->pos;
        uint32_t o = 0;
        for (uint32_t r = 0; r < nr; r++) {
            uint32_t t = ro->head[r];
            for (uint32_t c = ro->cnt[r]; c; c--) {
                ix[o] = (uint16_t)(t * 3u); ix[o + 1] = (uint16_t)(t * 3u + 1u); ix[o + 2] = (uint16_t)(t * 3u + 2u);
                o += 3u; t = ro->next[t];
            }
        }
    } else
    {   /* the vertices in run order */
        const int32_t *P = (const int32_t *)A4_GL_POS, *U = (const int32_t *)A4_GL_UV;
        int32_t *po = ro->pos, *uo = ro->uv;
        for (uint32_t r = 0; r < nr; r++) {
            uint32_t t = ro->head[r];
            for (uint32_t c = ro->cnt[r]; c; c--) {
                /* doublewords (every block is 8-aligned: 48 and 24 bytes a triangle from
                 * aligned bases), and the next triangle's source asked for ahead: the
                 * batch was written well before, so its lines are mostly out of the cache */
                const uint64_t *ps = (const uint64_t *)(P + t * (3u * POSC)), *us = (const uint64_t *)(U + t * (3u * UVC));
                uint32_t nx = ro->next[t];             /* garbage on a run's last: PLD never faults */
                __builtin_prefetch(P + nx * (3u * POSC)); __builtin_prefetch(U + nx * (3u * UVC));
                uint64_t *pd = (uint64_t *)po, *ud = (uint64_t *)uo;
                for (uint32_t k = 0; k < 3u * POSC / 2u; k++) pd[k] = ps[k];
                for (uint32_t k = 0; k < 3u * UVC / 2u; k++) ud[k] = us[k];
                po += 3u * POSC; uo += 3u * UVC;
                t = nx;
            }
        }
    }
    A4_PERF[PF_REO] += a4_ntick() - t0;
    A4_PERF[PF_RUNS0] += runs0;
#ifdef A4_REOCHECK
    {   /* bench check of the invariant: every pair the reorder put out of input order has
         * disjoint boxes. 0x412D00 [100] pairs violating it, [101] batches checked,
         * [102] pairs out of order (that the reorder did anything) */
        volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
        uint32_t viol = 0, inv = 0, o = 0;
        uint16_t *in = (uint16_t *)A4_GL_READBUF;   /* free between composites */
        for (uint32_t r = 0; r < nr; r++) {
            uint32_t t = ro->head[r];
            for (uint32_t c = ro->cnt[r]; c; c--) { in[o++] = (uint16_t)t; t = ro->next[t]; }
        }
        for (uint32_t i = 0; i < o; i++)
            for (uint32_t j = i + 1; j < o; j++)
                if (in[i] > in[j]) {
                    const int16_t *a = &tb[in[i] * 4], *b = &tb[in[j] * 4];
                    inv++;
                    if (!(a[2] < b[0] || b[2] < a[0] || a[3] < b[1] || b[3] < a[1])) viol++;
                }
        ck[100] += viol; ck[101]++; ck[102] += inv;
        if (o != nt) ck[103]++;                     /* lost or doubled triangles */
    }
#endif
    gl_vertexptr(4, GL_FIXED, 0, ix ? (const void *)A4_GL_POS : (const void *)ro->pos);
    gl_texcoordptr((int)UVC, GL_FIXED, 0, ix ? (const void *)A4_GL_UV : (const void *)ro->uv);
    uint32_t st = KIND_TEX, first = 0;
#ifdef A4_MESH
    if (MESH_ON()) mesh_enter(KIND_TEX);            /* the state the runs start from */
#endif
    for (uint32_t r = 0; r < nr; r++) {
        if (!ro->cnt[r]) continue;                  /* a deferred run whose texture failed */
        draw_run(ro->key[r], first, ro->cnt[r], &st, ix);
        first += ro->cnt[r];
    }
    kind_leave(st);
#if defined(A4_RUNDIAG) || defined(A4_TEL)
    ((volatile uint32_t *)0x00412000u)[4] += nr;     /* draw calls this frame */
#endif
#ifdef A4_M1HOOK
    m1h_pass(nt, ix ? (const void *)A4_GL_POS : (const void *)ro->pos, ix ? (const void *)A4_GL_UV : (const void *)ro->uv);
#endif
    return;
    }
#endif
#ifdef A4_HPERSP
    gl_vertexptr(4, GL_FIXED, 0, (const void *)A4_GL_POS);
#else
    gl_vertexptr(2, GL_SHORT, 0, (const void *)A4_GL_POS);
#endif
    gl_texcoordptr((int)UVC, GL_FIXED, 0, (const void *)A4_GL_UV);

    uint32_t run_start = 0, st = KIND_TEX;
    uint32_t cur = TEXID[0];
#ifdef A4_MESH
    if (MESH_ON()) mesh_enter(KIND_TEX);            /* the state the runs start from */
#endif
    for (uint32_t t = 1; t < nt; t++) {
        if (TEXID[t] != cur) {
            draw_run(cur, run_start, t - run_start, &st, 0);
            run_start = t;
            cur = TEXID[t];
        }
    }
    draw_run(cur, run_start, nt - run_start, &st, 0);  /* final run */
    kind_leave(st);
#ifdef A4_M1HOOK
    m1h_pass(nt, (const void *)A4_GL_POS, (const void *)A4_GL_UV);
#endif
#if defined(A4_RUNDIAG) || defined(A4_TEL)
    {   /* draw calls this frame (one per same-texture run); folded at flush */
        uint32_t runs = 1; for (uint32_t t = 1; t < nt; t++) if (TEXID[t] != TEXID[t-1]) runs++;
        ((volatile uint32_t *)0x00412000u)[4] += runs;
        A4_PERF[PF_RUNS0] += runs;                   /* = the calls: nothing grouped */
    }
#endif
}

/* Read back the GPU image of rows [miny, maxy] and write the pixels the GPU drew into the
 * game's surface. Which pixels: with dst alpha (A4_IMM and abits) those an opaque triangle
 * covered (alpha set; the clear leaves 0 and each blended class's blend keeps it), so a
 * blend over the backdrop is left to software's own drawing of it; without, every pixel
 * that is not the magenta sentinel -- nor the sentinel with a glow added to it (R and B
 * saturated, G short of full: additive over the backdrop), so pure pinks are lost there.
 * Read in the implementation's own pair when AB_NATIVE says so (BGRA on the N95). */
uint32_t a4_comp_row(uint32_t *d32, const uint32_t *src, const uint32_t *end);   /* a4_px.s; round 83: 1 if any pixel was undrawn */
uint32_t a4_comp_row_pld(uint32_t *d32, const uint32_t *src, const uint32_t *end);
#ifdef A4_LINEREC
#if !(defined(A4_FRAMEREC) && defined(A4_ENG3) && defined(A4_MESH) && defined(A4_GPUOBJ) && defined(A4_REORDER)) || defined(A4_DEFER)
#error "A4_LINEREC records the line counter's hits (A4_FRAMEREC with A4_ENG3) with the list's faces, the GPU objects and the stream's triangles (A4_REORDER's boxes, positions not A4_DEFER's records)"
#endif
/* Round 77 (phone round 76: the grey lines are back; Paris counted one -- row 88, 67 px undrawn): each line the
 * counter finds, with what borders it. A ring of 8 at 0x5BA000 ('LIN1', the hits, 0, 0), 48 words each: [0] the frame |
 * the row << 16, [1] its undrawn pixels, [2] the first and last undrawn x (x0 | x1 << 16), [3] the rows above and
 * below: undrawn (to 255) | (above << 8) | list faces recorded << 16 | GPU items << 24; then up to 6 list faces whose
 * screen box starts or ends within a row of it and meets the run (6 words each: their three corners as the list
 * holds them, camera space, int16 -- x0 | y0 << 16, z0 | x1 << 16, y1 | z1 << 16, x2 | y2 << 16, z2 | bucket << 16 --
 * and box top | box bottom << 12 | key << 24; the six whose box spans the row, nearest box edge first); then up to 3
 * GPU items whose box spans it (box x0 | y0 << 16,
 * x1 | y1 << 16); [46] the focal F, [47] the projection's centre (pcx | pcy << 16); [48..113] the stream's triangles
 * whose box ends / begins on rows y-1, y, y+1 (lte_take, 11 words each, 0 where none this frame). Undrawn: no opaque GPU class
 * drew the pixel (alpha's top bit), so the software layer under the composite shows -- the grey. */
#define A4_GL_LINREC 0x005BA000u
#define LIN_W 114u                                      /* 48 + rows y-1..y+1 x (ending, beginning) x LTE_W */
_Static_assert(16u + 8u * LIN_W * 4u <= 0x1000u, "LIN1 past 0x5BB000");
static void line_rec(volatile struct glr *s, int y, const uint8_t *lc_u, uint32_t xr)
{
    volatile uint32_t *R = (volatile uint32_t *)A4_GL_LINREC;
    if (R[0] != 0x314E494Cu) { R[0] = 0x314E494Cu; R[1] = 0; R[2] = 0; R[3] = 0; }   /* 'LIN1' */
    volatile uint32_t *e = R + 4u + (R[1] & 7u) * LIN_W;
    uint32_t k, nf = 0, ng = 0;
    for (k = 0; k < LIN_W; k++) e[k] = 0u;
    e[0] = (s->frames & 0xFFFFu) | (uint32_t)y << 16; e[1] = lc_u[y];
    e[3] = (uint32_t)lc_u[y + 1] | (uint32_t)lc_u[y - 1] << 8;
    e[2] = xr;                                       /* the run: the row's first and last undrawn x */
    if (MESH->frame == s->frames) {
        const int16_t *B = MESH_B, *V = MESH_V;
        const uint16_t *Q = MESH_Q;
        const uint8_t *K = MESH_K;
        const int32_t gy = VP_H - 1 - y;   /* the list's boxes are in the game's rows: top-down, as the screen's */
        (void)gy;
        /* (m77a: a 72 px line had no face whose box edge was within a row of it -- the boxes are padded, a seam
         * lies inside both faces' boxes) the six faces whose box spans the row over the run, the nearest box edge
         * first */
        uint32_t pick[6]; int32_t pd[6];
        for (uint32_t i = 0; i < MESH->n; i++) {
            const int16_t *b = B + i * 4u;
            if (K[i] == 0xFFu || b[0] > b[2]) continue;
            if (b[1] > y + 1 || b[3] < y - 1) continue;
            if (b[2] < (int32_t)(xr & 0xFFFFu) || b[0] > (int32_t)(xr >> 16)) continue;   /* not over the run */
            const int32_t d1 = b[1] - y < 0 ? y - b[1] : b[1] - y, d3 = b[3] - y < 0 ? y - b[3] : b[3] - y;
            const int32_t dd = d1 < d3 ? d1 : d3;
            uint32_t j = nf < 6u ? nf++ : 6u;
            if (j == 6u) { j = 0; for (uint32_t q = 1; q < 6u; q++) if (pd[q] > pd[j]) j = q; if (dd >= pd[j]) continue; }
            pick[j] = i; pd[j] = dd;
        }
        for (uint32_t q = 0; q < nf; q++) {
            const uint32_t i = pick[q];
            const int16_t *b = B + i * 4u, *v = V + i * 18u;
            volatile uint32_t *f = e + 4u + q * 6u;
            f[0] = (uint16_t)v[0] | (uint32_t)(uint16_t)v[1] << 16; f[1] = (uint16_t)v[2] | (uint32_t)(uint16_t)v[6] << 16;
            f[2] = (uint16_t)v[7] | (uint32_t)(uint16_t)v[8] << 16; f[3] = (uint16_t)v[12] | (uint32_t)(uint16_t)v[13] << 16;
            f[4] = (uint16_t)v[14] | (uint32_t)Q[i] << 16;
            f[5] = ((uint32_t)b[1] & 0xFFFu) | ((uint32_t)b[3] & 0xFFFu) << 12 | (uint32_t)K[i] << 24;
        }
    }
    {   const volatile struct gstate *g = GOBJ;
        if (g->magic == GOBJ_MAGIC && g->frame == s->frames)
            for (uint32_t i = 0; i < g->n && i < GOBJ_NI && ng < 3u; i++) {
                const volatile int16_t *b = g->it[i].box;
                if (b[1] > y + 1 || b[3] < y - 1) continue;              /* its box spans the row */
                if (b[2] < (int32_t)(xr & 0xFFFFu) || b[0] > (int32_t)(xr >> 16)) continue;
                e[40u + 2u * ng] = (uint16_t)b[0] | (uint32_t)(uint16_t)b[1] << 16;
                e[41u + 2u * ng] = (uint16_t)b[2] | (uint32_t)(uint16_t)b[3] << 16;
                ng++;
            }
    }
    e[3] |= nf << 16 | ng << 24;
    {   /* the stream's triangles whose box ends or begins on rows y-1, y, y+1 this frame (lte_take) */
        const volatile uint32_t *T = (const volatile uint32_t *)A4_GL_LTE;
        for (int32_t r = -1; r <= 1; r++) {
            if (y + r < 0 || y + r >= VP_H) continue;
            for (uint32_t q = 0; q < 2u; q++) {
                const volatile uint32_t *src = T + ((uint32_t)(y + r) * 2u + q) * LTE_W;
                volatile uint32_t *dst = e + 48u + ((uint32_t)(r + 1) * 2u + q) * LTE_W;
                if (src[0] != s->frames) continue;
                for (k = 0; k < LTE_W; k++) dst[k] = src[k];
            }
        }
    }
#ifdef A4_LINEMARK
    /* bench (round 77): a line asks for a mark, as a press of C would -- its picture at the next present */
    ((volatile uint32_t *)0x005B0000u)[16] = a4_ntick(); (*(volatile uint32_t *)0x005B0000u)++;
#endif
    {   const uint32_t *gx = (const uint32_t *)(uintptr_t)MESH->gctx;
        e[46] = MESH->F;
        if (gx) e[47] = ((uint32_t)(*(const int32_t *)gx[0x40110 / 4] >> 1) & 0xFFFFu) | (uint32_t)(*(const int32_t *)gx[0x40114 / 4] >> 1) << 16;
    }
    R[1]++;
}
#endif
#ifdef A4_LINEFILL
#if !(defined(A4_FRAMEREC) && defined(A4_ENG3) && defined(A4_PX6))
#error "A4_LINEFILL fills in the N95's composite (A4_PX6's rows), beside the line counter (A4_FRAMEREC, A4_ENG3)"
#endif
/* Round 81 (the owner: "add the recorder"): the crack recorder. Every run of 16 or more pixels the fill finds -- one
 * row (kind 2) or two (kind 3, the upper row) -- is counted here, and the first two a frame are recorded in LIN1's ring
 * as a line is (line_rec: the run, the list's faces, the GPU items' boxes and the stream's triangles at its rows; the
 * frame number joins it to FRC1's speed and camera), its kind in e[1] bits 8-15. 'CRK1' at 0x5C0800 (a4_tel.c writes
 * it after CVR1): [1] one-row runs, [2] two-row runs, [3] runs of 64 or more, [4] their pixels (all >= 16), [5..19]
 * runs by 16-row band of the screen, [20] the longest run, [21] its row | the frame (16 bits) << 16, [22] the focal
 * then (MESH->F), [23] runs recorded in LIN1; round 82: [24] runs of gaps 3-6 rows thick (kind 4, not filled; the
 * thickness in e[1] bits 16-23), [25] those of 64+, [26] automatic marks asked, [27] the last one's tick, [28] the
 * thickest gap; [29] triangles cut (A4_CLIPG), [30] pieces drawn, [31] the farthest corner; round 82e: [32] list faces,
 * [33] GPU objects, [34] GPU cars handed back to the game for a corner (a box corner) beyond the band; round 82f: [35]
 * corners whose true position was past int16 (the game's projection wrapped; undone), [36] corners whose recomputed
 * position disagreed with the game's word (left as read), [37] list faces and [38] objects / cars handed back by the
 * exact test alone, [39] corners projected again; [40..44] the bench's wrap probe. 'CUT1' at 0x5C0900: the last 16
 * triangles cut. Totals from the boot. */
/* (A4_GL_CRK 0x5C0800 is defined beside A4_GL_CVR) */
#ifdef A4_COVREDRAW
_Static_assert(A4_GL_CVR + sizeof(struct cvr) <= A4_GL_CRK, "the crack counters over the cover redraw's state");
#endif
_Static_assert(A4_GL_CRK + CRK_N * 4u <= A4_GL_CUT, "the crack counters over the cut ring");
_Static_assert(A4_GL_CUT + (2u + CUT_N * CUT_W) * 4u <= 0x005C1000u, "the cut ring past the scratch");
static void crk_run(volatile struct glr *s, const uint8_t *lc_u, int row, int32_t x0, int32_t x1, uint32_t kind,
                    uint32_t *nrec)
{
    const uint32_t len = (uint32_t)(x1 - x0 + 1), kd = kind & 0xFFu, th = kind >> 8;
    if (x0 < 0 || len < 16u) return;
    volatile uint32_t *C = crk_get();
    if (kd == 4u) {                                 /* round 82: 3-6 rows, not filled */
        C[24]++; if (len >= 64u) C[25]++;
        if (th > C[28]) C[28] = th;
    } else {
        C[kd == 3u ? 2 : 1]++;
        if (len >= 64u) C[3]++;
        C[4] += len;
    }
    if (row >= 0 && row < VP_H) C[5u + ((uint32_t)row >> 4)]++;
    if (len > C[20]) { C[20] = len; C[21] = (uint32_t)row | (s->frames & 0xFFFFu) << 16; C[22] = MESH->F; }
#if defined(A4_TELMARK) && defined(A4_AUTOMARK)   /* round 83: the automatic marks bench-only (a capture stalls ~80 ms) */
    if (len >= 64u && C[26] < 5u) {
        /* round 82: a gap of 64 px or more asks for a mark of this very frame (a press of C lands ~1 s late): the
         * capture at this frame's present, as a press is taken -- at most 5 a session, 3 s apart (C[26], C[27]); in a
         * race only -- the frame record's last entry under a second old and in the chase camera (mode 2), so the HOME
         * screen's garage (a crack every frame) cannot spend them */
        const uint32_t now = a4_ntick();
        const volatile uint32_t *FR = (const volatile uint32_t *)A4_GL_FREC;
        const volatile uint32_t *fe = FR + 4u + ((FR[1] - 1u) % FREC_N) * 8u;
        const int racing = FR[0] == 0x31435246u && FR[1] && now - fe[0] < 1000u && ((fe[2] >> 20) & 0xFFu) == 2u;
        if (racing && (!C[26] || now - C[27] >= 3000u)) {
            ((volatile uint32_t *)A4_MARK_STATE)[16] = now; (*(volatile uint32_t *)A4_MARK_STATE)++;
            C[26]++; C[27] = now;
        }
    }
#endif
#ifdef A4_LINEREC
    if (*nrec >= 2u) return;
    (*nrec)++; C[23]++;
    line_rec(s, row, lc_u, (uint32_t)x0 | (uint32_t)x1 << 16);
    volatile uint32_t *R = (volatile uint32_t *)A4_GL_LINREC;
    R[4u + ((R[1] - 1u) & 7u) * LIN_W + 1u] |= kd << 8 | th << 16;
#else
    (void)lc_u; (void)nrec;   /* round 83: the phone's build counts the runs, records none */
#endif
}
#endif
#ifdef A4_MSKIP_PROF
#if !defined(A4_MSKIP_ALT) || !defined(A4_LINEFILL)
#error "A4_MSKIP_PROF splits A4_MSKIP_ALT's mask pass by frame parity (A4_LINEFILL)"
#endif
#define MASK_ROW_BODY \
    static const uint8_t pc4[16] = { 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4 }; \
    uint32_t d = 0; \
    for (uint32_t w = 0; w < VP_W / 32; w++) { \
        uint32_t b = 0; \
        for (uint32_t q = 0; q < 32; q += 4, p += 4) { \
            const uint32_t t = (p[0] >> 31) | (p[1] >> 31) << 1 | (p[2] >> 31) << 2 | (p[3] >> 31) << 3; \
            b |= t << q; d += pc4[t]; \
        } \
        m[w] = b; \
    } \
    return d;
__attribute__((noinline)) static uint32_t mask_row_odd(const uint32_t *p, uint32_t *m) { MASK_ROW_BODY }
__attribute__((noinline)) static uint32_t mask_row_even(const uint32_t *p, uint32_t *m) { MASK_ROW_BODY }
#endif
#ifdef A4_PROFSYM
__attribute__((noinline))   /* bench (round 83): its own symbol in a cycle profile */
#endif
static void composite_rows(volatile struct glr *s, uint32_t miny, uint32_t maxy)
{
#ifdef A4_DEFERGATE
    *(volatile uint32_t *)0x005C30F0u = 0u;          /* bench: the gate shut before the composite writes */
#endif
#if defined(A4_SKYGATE) || defined(A4_SKYRGATE)
    *(volatile uint32_t *)0x005C30F0u = 0u;          /* bench: the watch's gate closed before the composite writes */
#endif
#ifdef A4_DUALCAP
    return;                                         /* the game's own picture stays untouched */
#endif
#if !defined(A4_NO_BLIT) && !defined(A4_WINDOW)
    uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
#ifdef A4_BLDEFER
    if (!bb || miny > maxy) def_flush(4u);           /* no composite: the copies whole, where they were */
#endif
#if defined(A4_SKYCEN) || defined(A4_SKYSKIP) || defined(A4_GPUSKY)
    if (!bb || miny > maxy) { sky_frame_end(); return; }
#endif
#ifdef A4_SKYCHECK
    sky_check_end(bb);
#endif
#ifdef A4_SKYCEN
    const uint32_t sky_b = sky_row();
    uint32_t sky_lost = 0, sky_below = 0;
    if (A4_GL_SKY[0] && A4_GL_SKY[1] != bb) SKYCK[56]++;
#endif
    if (!bb || miny > maxy) return;
    uint32_t *rb = (uint32_t *)A4_GL_READBUF;
    int sh = STRIP;
#if defined(A4_BIGSTRIP) && defined(A4_REORDER)
    /* round 23: 24-row strips (10 reads a frame, not 15) through the reorder's arrays, free
     * once the frame's batches are drawn (36 KB; a strip is 30 KB) */
    if (s->fmode & AB_BIGSTRIP) { sh = 24; rb = (uint32_t *)RO->pos; }
#endif
    volatile uint16_t *fb = (volatile uint16_t *)bb;
    /* strips covering only the rows drawn. Screen rows are top-down, GL rows bottom-up:
     * screen [miny,maxy] -> GL [H-1-maxy, H-1-miny]. y0 steps on STRIP multiples and VP_H
     * is one, so a strip never over-reads. */
    int gl_lo = VP_H - 1 - (int)maxy; if (gl_lo < 0) gl_lo = 0;
    int gl_hi = VP_H - 1 - (int)miny; if (gl_hi > VP_H - 1) gl_hi = VP_H - 1;
    int nat = (s->fmode & AB_NATIVE) != 0, amask = s->abits != 0;
    int r565 = nat && !amask && s->rdfmt == GL_RGB && s->rdtype == GL_UNSIGNED_SHORT_5_6_5;
    int bgra = nat && s->rdfmt == GL_BGRA && s->rdtype == GL_UNSIGNED_BYTE;
    int rsh = bgra ? 16 : 0, bsh = bgra ? 0 : 16;   /* where R and B sit in a read word */
    /* the strip holding gl_lo (VP_H is a multiple of sh): gl_lo / sh * sh without a divide
     * (the blob has no __aeabi_uidiv; (x * 2731) >> 16 is x / 24 for every x in 0..239) */
    int ystart = sh == 24 ? (int)((((uint32_t)gl_lo * 2731u) >> 16) * 24u) : (gl_lo / STRIP) * STRIP;
#if defined(A4_FRAMEREC) && defined(A4_ENG3)
    /* Round 72 (phone round 70: grey horizontal lines "popping in and out randomly, sometimes alone, sometimes in
     * groups"; the owner's photo: one whole screen row of a bluish grey across the 3D picture, not over the car).
     * The guess: a row the GPU left undrawn (alpha clear), so the composite keeps the software layer's pixel there.
     * Every 16th composite of the N95's path each row's undrawn pixels are counted (~1 ms that frame); a row with 64
     * or more where the rows two above and below have under 16 is a line: the frame record's header [2] counts them,
     * [3] holds the last -- its row | undrawn pixels (8 bits) << 8 | the frame's number (16 bits) << 16. */
    uint8_t lc_u[VP_H];
#ifdef A4_LINEREC
    uint32_t lc_x[VP_H];                            /* round 77: each row's first and last undrawn x (x0 | x1 << 16) */
#endif
#ifdef A4_LINEALL
    const int lc_on = bgra && amask && PX6_ON(s->fmode);   /* round 77: every composite (phone round 76: a line lives a frame or two) */
#else
    const int lc_on = (s->frames & 15u) == 0u && bgra && amask && PX6_ON(s->fmode);
#endif
    if (lc_on) for (int y = 0; y < VP_H; y++) lc_u[y] = 0;
#endif
#ifdef A4_LINEFILL
    /* round 81: each composited row's drawn-mask (bit x: the GPU drew pixel x opaque), the last four rows kept --
     * cm[0] this row, cm[1] the one below it on screen, ... -- and how many consecutive rows are in them */
    uint32_t cm[8][VP_W / 32], cmn = 0, ch = 0, cf_rows = 0, cf_px = 0, crk_n = 0;
#ifdef A4_BLDEFER
    /* round 89: the listed copies' rows -- a row's holes kept (undrawn, then less what the crack fill writes) */
    uint32_t dq = def_n() != 0u, def_yt = (uint32_t)VP_H;
    if (dq && !(bgra && amask && !((uintptr_t)fb & 3u) && PX6_ON(s->fmode))) { def_flush(4u); dq = 0; }   /* not this path */
    if (dq) for (uint32_t k = 8u; k < 16u; k++) DEF[k] = 0;
#ifdef A4_BLDEFERCHK
    if (dq) {
        {   const volatile uint16_t *fbp = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
            for (uint32_t i = 0; i < (uint32_t)VP_H * FB_STRIDE; i++) DFK_PRE[i] = fbp[i]; }   /* the screen before */
        for (uint32_t i = 0; i < (uint32_t)VP_H * (VP_W / 32u); i++) DFK_CHG(0)[i] = 0;
        for (uint32_t k = 0, n = def_n(); k < n; k++)
            if (dfk_box(DEF_E(k)) != DFK_B[k]) { if (DEF_BAND[0]) def_dr(k); else for (uint32_t w = 0; w < 8u; w++) DEF_DR[w] = 0; (void)dfk_diff(k, 1); }
    }
#endif
#endif
#define CMR(j) cm[(ch + (j)) & 7u]   /* round 82: a ring of 8 rows -- CMR(0) this row, CMR(1) the one below it, ... */
    _Static_assert(VP_W % 32 == 0, "the drawn-mask's words");
#endif
    for (int y0 = ystart; y0 <= gl_hi; y0 += sh) {
        uint32_t t0 = a4_ntick();
#ifdef A4_IDLECEN
        const uint32_t ic0 = IDL->cnt;
#endif
        if (r565)      gl_readpixels(0, y0, VP_W, sh, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, rb);
        else if (bgra) gl_readpixels(0, y0, VP_W, sh, GL_BGRA, GL_UNSIGNED_BYTE, rb);
        else           gl_readpixels(0, y0, VP_W, sh, GL_RGBA, GL_UNSIGNED_BYTE, rb);
        A4_PERF[PF_READ] += a4_ntick() - t0;
#ifdef A4_PHTIMERS
        {   /* round 86: the first strip waits for the GPU's tile render; the rest only copy (CRK1 [58] / [59], [60]) */
            volatile uint32_t *C = crk_get();
            C[y0 == ystart ? 58 : 59] += a4_ntick() - t0;
            if (y0 == ystart) C[60]++;
        }
#endif
#ifdef A4_IDLECEN
        if (IDL_LIVE()) { IDL->rdc += IDL->cnt - ic0; IDL->rdms += a4_ntick() - t0; }
#endif
#ifdef A4_ROWSTAT
        {   /* bench (round 50): which rows read back hold a drawn pixel -- census [80] rows read with
             * none, [81] rows read, [82] the sum of each frame's first drawn screen row, [83] of its
             * last, [84] frames (a composite reading from row 0) */
            volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
            volatile int32_t *fr = (volatile int32_t *)(ck + 85);   /* [85]/[86] this frame's first and last */
            if (y0 == ystart) { fr[0] = 9999; fr[1] = -1; }
            for (int sy = 0; sy < sh; sy++) {
                int screen_y = VP_H - 1 - (y0 + sy);
                const uint32_t *src = rb + sy * VP_W;
                uint32_t any = 0, none = 0;
                for (int x = 0; x < VP_W; x++) { any |= amask ? src[x] : 0x80000000u; none += amask && (int32_t)src[x] >= 0; }
#ifdef A4_SKYCEN
                {
                    const volatile uint32_t *bm = SKYBM + screen_y * 10;
                    for (int x = 0; x < VP_W; x++) {
                        if (screen_y >= CLIP_TOP && !(amask && (int32_t)src[x] >= 0)) continue;   /* covered */
                        if ((uint32_t)screen_y < sky_b) { ck[49]++; continue; }
                        ck[47]++; sky_below++;
                        if (bm[x >> 5] & (1u << (x & 31))) { ck[52]++; sky_lost++; }
                    }
                }
#endif
                ck[77] += none;                      /* [77] pixels no opaque GPU class drew, [78] frames */
                ck[81]++;
                if (!(any & 0x80000000u)) { ck[80]++; continue; }
                if (screen_y < fr[0]) fr[0] = screen_y;
                if (screen_y > fr[1]) fr[1] = screen_y;
            }
            if (y0 + sh > gl_hi && fr[1] >= 0) { ck[82] += (uint32_t)fr[0]; ck[83] += (uint32_t)fr[1]; ck[84]++; }
            if (y0 + sh > gl_hi) ck[78]++;
#ifdef A4_SKYCEN
            if (y0 + sh > gl_hi) {
                if (sky_b < VP_H) { ck[40]++; ck[43] += sky_b; if (sky_b > ck[46]) ck[46] = sky_b; } else ck[41]++;
                if (sky_below) ck[48]++;
                if (sky_lost) ck[53]++;
            }
#endif
        }
#endif
#ifdef A4_READBACK_ONLY
        continue;                                        /* measurement: readback cost without the blit */
#endif
        if (r565) {
            const uint16_t *rb16 = (const uint16_t *)rb;
            for (int sy = 0; sy < sh; sy++) {
                int screen_y = VP_H - 1 - (y0 + sy);
                if (screen_y < CLIP_TOP) continue;
                const uint16_t *src = rb16 + sy * VP_W;
                volatile uint16_t *dstrow = fb + screen_y * FB_STRIDE;
                for (int x = 0; x < VP_W; x++) {
                    uint32_t px = src[x];
                    if ((px & 0xF81Fu) == 0xF81Fu && (px & 0x07E0u) != 0x07E0u) continue;   /* sentinel (+glow) */
                    dstrow[x] = (uint16_t)px;
                }
            }
            continue;
        }
#ifndef A4_SLOWBLIT
        if (bgra && amask && !((uintptr_t)fb & 3u)) {
            /* the N95's case (round 18): BGRA words, alpha bit 7 the drawn-mask; two pixels
             * a step, one word store when both are drawn (VP_W is even and rows are word
             * aligned). The same pixels as the general loop below: 565 from the top bits,
             * drawn iff alpha >= 0x80. */
            /* round 50: the masks held in registers (the compiler rebuilt all three every pair, short of
             * registers) and the walk by pointer -- 24 instructions a pair to ~17; the same pixels */
#ifdef A4_PX6
            /* round 50: the same pixels in ARMv6 (a4_px.s: PKHBT/PKHTB put two pixels through each
             * mask and shift) -- 22 instructions for four pixels against the loop below's 42 */
            _Static_assert(VP_W % 4 == 0 && FB_STRIDE % 2 == 0, "a4_comp_row takes rows of 4n pixels, word aligned");
            if (PX6_ON(s->fmode)) {
#ifdef A4_CEIL_COMP
            continue;                                   /* bench ceiling (round 67): no composite rows -- never a phone build */
#endif
            uint32_t (*const row)(uint32_t *, const uint32_t *, const uint32_t *) = PX6_PLD(s->fmode) ? a4_comp_row_pld : a4_comp_row;
            for (int sy = 0; sy < sh; sy++) {
                int screen_y = VP_H - 1 - (y0 + sy);
                if (screen_y < CLIP_TOP) continue;
                const uint32_t *src = rb + sy * VP_W;
#if defined(A4_FRAMEREC) && defined(A4_ENG3)
#ifdef A4_LINETEST
                /* bench (round 72): the test's own case -- on a sampled frame screen row 120 read back as undrawn */
                if (lc_on && screen_y == 120) for (int x = 0; x < VP_W; x++) ((uint32_t *)rb)[sy * VP_W + x] &= 0x7FFFFFFFu;
#endif
#ifdef A4_LINETEST2
                /* bench (round 81): a two-row gap, rows 130-131, and a short one, row 100 x 40..71 (32 px) */
                if (lc_on && (screen_y == 130 || screen_y == 131)) for (int x = 0; x < VP_W; x++) ((uint32_t *)rb)[sy * VP_W + x] &= 0x7FFFFFFFu;
                if (lc_on && screen_y == 100) for (int x = 40; x < 72; x++) ((uint32_t *)rb)[sy * VP_W + x] &= 0x7FFFFFFFu;
#endif
#ifdef A4_LINETEST3
                /* bench (round 82): a four-row gap, rows 150-153 x 20..299 -- recorded as kind 4, not filled; asks marks */
                if (lc_on && screen_y >= 150 && screen_y <= 153) for (int x = 20; x < 300; x++) ((uint32_t *)rb)[sy * VP_W + x] &= 0x7FFFFFFFu;
#endif
#endif
                /* round 83 (the owner: the frame rate regressed since r80; the composite's loop 3.2 -> 4.3 ms since
                 * round 81): the row composited first -- the ARMv6 routine says whether any four-pixel group was not
                 * all drawn (one instruction on its slow path), and a row with none has an all-ones drawn-mask without
                 * the 320-pixel pass below (most rows of the 3D picture) */
#ifdef A4_COMPALL
                /* bench (round 84, the owner's Dubai): every pixel of the GPU's picture composited, drawn or not -- the
                 * screen shows what the GPU holds (its clear, magenta, where it drew nothing) */
                for (int x = 0; x < VP_W; x++) ((uint32_t *)rb)[sy * VP_W + x] |= 0x80000000u;
#endif
                const uint32_t undrawn = row((uint32_t *)((uint16_t *)fb + screen_y * FB_STRIDE), src, src + VP_W);
#ifdef A4_DEFERCEN
                if (undrawn && DFC[0] == s->frames) DFC[2u + ((uint32_t)screen_y >> 5)] |= 1u << ((uint32_t)screen_y & 31u);
#endif
#ifdef A4_COPYCEN
                {   /* bench (round 89): CRK1 [45] rows with an undrawn pixel at or below the GPU backdrop's covered rows
                     * (where a blended triangle's software copy can show), [46] rows composited there */
                    const uint32_t sr = SKYS->state == SK_GPU ? SKYS->yb : 0u;
                    if ((uint32_t)screen_y >= sr) { crk_get()[46]++; if (undrawn) crk_get()[45]++; }
                }
#endif
#ifdef A4_BLENDCEN
                {   /* bench: the row's drawn-mask for the blended copies' census (a read word's bit 31: drawn) */
                    volatile uint32_t *m = BLM + (uint32_t)screen_y * (VP_W / 32u);
                    for (uint32_t w = 0; w < VP_W / 32u; w++) {
                        uint32_t b = 0;
                        for (uint32_t q = 0; q < 32u; q++) b |= (src[w * 32u + q] >> 31) << q;
                        m[w] = b;
                    }
                }
#endif
                uint32_t dcount = VP_W;                     /* the row's drawn pixels, when counted */
#ifdef A4_LINEFILL
                {   /* round 81: the row's drawn-mask, the count from it (four pixels a step, a nibble's bits by table);
                     * round 83: every composite (the fill's), not only the counter's */
                    ch = (ch - 1u) & 7u;              /* the ring turns: the row below is now CMR(1) */
                    if (!undrawn && MSKIP_ON(s->fmode)) {
                        for (uint32_t w = 0; w < VP_W / 32; w++) CMR(0)[w] = 0xFFFFFFFFu;
#ifdef A4_MASKCHECK
                        {   /* bench: the skipped row's mask computed anyway -- CRK1 [45] rows whose mask was not all
                             * ones (must stay 0), [46] rows skipped */
                            volatile uint32_t *C = crk_get();
                            uint32_t all = 0xFFFFFFFFu;
                            for (uint32_t x = 0; x < VP_W; x++) all &= src[x];
                            if ((int32_t)all >= 0) C[45]++;
                            C[46]++;
                        }
#endif
                    } else {
#ifdef A4_MSKIP_PROF
                        /* bench (round 83): the same pass in one of two identical copies by frame parity -- the cycle
                         * profile credits each its own, on alternate frames of one run */
                        const uint32_t d = (s->frames & 1u) ? mask_row_odd(src, CMR(0)) : mask_row_even(src, CMR(0));
#else
                        static const uint8_t pc4[16] = { 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4 };
                        const uint32_t *p = src;
                        uint32_t d = 0;
                        for (uint32_t w = 0; w < VP_W / 32; w++) {
                            uint32_t b = 0;
                            for (uint32_t q = 0; q < 32; q += 4, p += 4) {
                                const uint32_t t = (p[0] >> 31) | (p[1] >> 31) << 1 | (p[2] >> 31) << 2 | (p[3] >> 31) << 3;
                                b |= t << q; d += pc4[t];
                            }
                            CMR(0)[w] = b;
                        }
#endif
                        dcount = d;
#ifdef A4_MASKCHECK
                        if (!undrawn && d != VP_W) crk_get()[47]++;   /* bench: the routine said all drawn and was wrong */
#endif
                    }
                    cmn++;
#ifdef A4_BLDEFER
                    if (dq) {
                        def_yt = (uint32_t)screen_y;               /* the composite's top row so far */
                        if (undrawn) {
                            volatile uint32_t *hm = DEF_HM(screen_y);
                            for (uint32_t w = 0; w < VP_W / 32; w++) hm[w] = ~CMR(0)[w];
                            DEF[8u + ((uint32_t)screen_y >> 5)] |= 1u << ((uint32_t)screen_y & 31u);
                        }
                    }
#endif
                }
#endif
#if defined(A4_FRAMEREC) && defined(A4_ENG3)
                if (lc_on) {   /* round 72: this row's pixels no opaque GPU class drew (alpha's top bit clear) */
                    uint32_t u;
#ifndef A4_LINEFILL
                    if (undrawn) {   /* round 77: the drawn bits summed four a step, no branch */
                        uint32_t d = 0;
                        for (const uint32_t *p = src, *pe = src + VP_W; p < pe; p += 4)
                            d += (p[0] >> 31) + (p[1] >> 31) + (p[2] >> 31) + (p[3] >> 31);
                        dcount = d;
                    }
#endif
                    u = (uint32_t)VP_W - dcount;
#ifdef A4_LINEREC
                    {   uint32_t x0_ = 0, x1_ = 0;
                        if (u >= 64u) {
                            while ((int32_t)src[x0_] < 0) x0_++;               /* u > 0: an undrawn pixel ends it */
                            x1_ = (uint32_t)VP_W - 1u;
                            while ((int32_t)src[x1_] < 0) x1_--;
                        }
                        lc_x[screen_y] = x0_ | x1_ << 16;
                    }
#endif
                    lc_u[screen_y] = (uint8_t)(u > 255u ? 255u : u);
                }
#endif
#ifdef A4_LINEFILL
                if (cmn >= 3u) {   /* round 83: every composite (was the counter's frames: every one under A4_LINEALL) */
                    /* round 81 (phone round 80: grey lines still, and none the >= 64 px counter caught): every pixel the
                     * GPU left undrawn between two drawn ones a row above and below -- a one-row crack, any length --
                     * and every pair of undrawn rows between drawn ones (two rows, each from its nearer drawn row), a
                     * one-row crack from the pixel below; rows y+1 (and y+2) here, this row y the one above them, all
                     * already composited. A texture's one-row hole over the sky (a far rail) closes too. */
                    volatile uint16_t *r0 = fb + screen_y * FB_STRIDE, *r1 = r0 + FB_STRIDE, *r2 = r1 + FB_STRIDE, *r3 = r2 + FB_STRIDE;
                    (void)r0; (void)r2; (void)r3;   /* (A4_LINEFILLVIS, bench, paints instead) */
                    uint32_t n1 = 0, n2 = 0;
                    int32_t a0 = -1, al = -2, b0 = -1, bl = -2;   /* round 81: the current one- and two-row runs */
                    int32_t t0 = -1, tl = -2; uint32_t tk = 0;     /* round 82: the current run of thicker gaps, its rows */
                    for (uint32_t w = 0; w < VP_W / 32; w++) {
                        uint32_t c1 = CMR(0)[w] & ~CMR(1)[w] & CMR(2)[w];                              /* row y+1 alone */
                        uint32_t c2 = cmn >= 4u ? CMR(0)[w] & ~CMR(1)[w] & ~CMR(2)[w] & CMR(3)[w] : 0u;   /* rows y+1, y+2 */
                        /* round 82: gaps of 3 to 6 rows between drawn rows -- recorded (kind 4 and the thickness), not
                         * filled; th[x] would be the thickness, kept as the thickness at the run's first pixel */
                        uint32_t ct = 0, k3 = 0;
                        {   uint32_t open = CMR(0)[w] & ~CMR(1)[w] & ~CMR(2)[w];   /* (0 on almost every word: done) */
                            for (uint32_t k = 3; open && k <= 6u && cmn >= k + 2u; k++) {
                                open &= ~CMR(k)[w];
                                const uint32_t bk = CMR(0)[w] & open & CMR(k + 1u)[w];
                                if (bk && !k3) k3 = k;
                                ct |= bk;
                            }
                        }
                        for (uint32_t x = w * 32u, c = ct; c; c >>= 1, x++) if (c & 1u) {
                            if ((int32_t)x != tl + 1) { crk_run(s, lc_u, screen_y + 1, t0, tl, 4u | tk << 8, &crk_n); t0 = (int32_t)x; tk = k3; }
                            tl = (int32_t)x;
                        }
                        for (uint32_t x = w * 32u; c1; c1 >>= 1, x++) if (c1 & 1u) {
#ifdef A4_LINEFILLVIS
                            r1[x] = 0xF81Fu;          /* bench (round 81): one-row fills magenta */
#else
                            r1[x] = r2[x];
#endif
                            n1++;
                            if ((int32_t)x != al + 1) { crk_run(s, lc_u, screen_y + 1, a0, al, 2u, &crk_n); a0 = (int32_t)x; }
                            al = (int32_t)x;
                        }
                        for (uint32_t x = w * 32u; c2; c2 >>= 1, x++) if (c2 & 1u) {
#ifdef A4_LINEFILLVIS
                            r2[x] = 0x07FFu; r1[x] = 0x07FFu;   /* two-row fills cyan */
#else
                            r2[x] = r3[x]; r1[x] = r0[x];       /* each from its nearer drawn row */
#endif
                            n2 += 2u;
                            if ((int32_t)x != bl + 1) { crk_run(s, lc_u, screen_y + 1, b0, bl, 3u, &crk_n); b0 = (int32_t)x; }
                            bl = (int32_t)x;
                        }
                    }
                    crk_run(s, lc_u, screen_y + 1, a0, al, 2u, &crk_n);
                    crk_run(s, lc_u, screen_y + 1, b0, bl, 3u, &crk_n);
                    crk_run(s, lc_u, screen_y + 1, t0, tl, 4u | tk << 8, &crk_n);
                    if (n1) { cf_rows++; cf_px += n1; }
                    if (n2) { cf_rows += 2u; cf_px += n2; }
                }
#endif
#ifdef A4_BLITCHECK_MUTANT
                if ((int32_t)src[0] < 0) ((uint16_t *)fb)[screen_y * FB_STRIDE] ^= 1u;   /* the check's own test */
#endif
            }
            } else
#endif
            {
            uint32_t mR = 0xF800u, mG = 0x07E0u, mB = 0x001Fu;
            __asm__("" : "+r"(mR), "+r"(mG), "+r"(mB));
            for (int sy = 0; sy < sh; sy++) {
                int screen_y = VP_H - 1 - (y0 + sy);
                if (screen_y < CLIP_TOP) continue;
                const uint32_t *src = rb + sy * VP_W, *const end = src + VP_W;
                uint32_t *d32 = (uint32_t *)((uint16_t *)fb + screen_y * FB_STRIDE);
                do {
                    const uint32_t a = src[0], b = src[1];
                    src += 2;
                    const uint32_t ca = ((a >> 8) & mR) | ((a >> 5) & mG) | ((a >> 3) & mB);
                    const uint32_t cb = ((b >> 8) & mR) | ((b >> 5) & mG) | ((b >> 3) & mB);
                    if (__builtin_expect((int32_t)(a & b) < 0, 1)) *d32 = ca | (cb << 16);
                    else {
                        if ((int32_t)a < 0) ((uint16_t *)d32)[0] = (uint16_t)ca;
                        if ((int32_t)b < 0) ((uint16_t *)d32)[1] = (uint16_t)cb;
                    }
                    d32++;
                } while (src != end);
#ifdef A4_BLITCHECK_MUTANT
                if ((int32_t)src[-VP_W] < 0) ((uint16_t *)fb)[screen_y * FB_STRIDE] ^= 1u;   /* the check's own test */
#endif
            }
            }
#ifdef A4_BLITCHECK
            /* bench check: the general loop's answer for the same strip, against what the
             * fast loop wrote (0x412D00 [104] pixels differing, [105] strips checked) */
            {
                volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
                for (int sy = 0; sy < sh; sy++) {
                    int screen_y = VP_H - 1 - (y0 + sy);
                    if (screen_y < CLIP_TOP) continue;
                    const uint32_t *src = rb + sy * VP_W;
                    volatile uint16_t *dstrow = fb + screen_y * FB_STRIDE;
                    for (int x = 0; x < VP_W; x++) {
                        uint32_t px = src[x];
                        uint32_t r = (px >> rsh) & 0xFF, g = (px >> 8) & 0xFF, b = (px >> bsh) & 0xFF;
                        if ((px >> 24) < 0x80u) continue;
                        if (dstrow[x] != (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3))) ck[104]++;
                    }
                }
                ck[105]++;
            }
#endif
            continue;
        }
#endif
        for (int sy = 0; sy < sh; sy++) {
            int screen_y = VP_H - 1 - (y0 + sy);
            if (screen_y < CLIP_TOP) continue;           /* leave the HUD banner to software */
            const uint32_t *src = rb + sy * VP_W;
            volatile uint16_t *dstrow = fb + screen_y * FB_STRIDE;
            for (int x = 0; x < VP_W; x++) {
                uint32_t px = src[x];
                uint32_t r = (px >> rsh) & 0xFF, g = (px >> 8) & 0xFF, b = (px >> bsh) & 0xFF;
                if (amask ? (px >> 24) < 0x80u : (r == 0xFFu && b == 0xFFu && g != 0xFFu)) {
#ifdef A4_SENTINEL_VIS
                    /* diagnosis: paint GPU-didn't-draw (software-kept) pixels bright
                     * green, so the retained software region is visible in the capture. */
                    dstrow[x] = (uint16_t)0x07E0;
#endif
                    continue;                           /* GPU drew nothing (opaque) here */
                }
                dstrow[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            }
        }
    }
#if defined(A4_STRIPCHECK) && defined(A4_BIGSTRIP)
    if (sh == 24 && bgra && amask) {
        /* bench: the same rows read back again in 16-row strips, against what the 24-row
         * composite wrote (0x412D00 [113] drawn pixels differing, [114] strips) */
        volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
        uint32_t *rb16 = (uint32_t *)A4_GL_READBUF;
        int y16 = (gl_lo >> 4) << 4;
        for (; y16 <= gl_hi; y16 += 16) {
            gl_readpixels(0, y16, VP_W, 16, GL_BGRA, GL_UNSIGNED_BYTE, rb16);
            for (int sy = 0; sy < 16; sy++) {
                int screen_y = VP_H - 1 - (y16 + sy);
                if (screen_y < CLIP_TOP) continue;
                const uint32_t *src = rb16 + sy * VP_W;
                volatile uint16_t *dstrow = fb + screen_y * FB_STRIDE;
                for (int x = 0; x < VP_W; x++) {
                    uint32_t px = src[x];
                    if ((px >> 24) < 0x80u) continue;
                    if (dstrow[x] != (uint16_t)(((px >> 8) & 0xF800u) | ((px >> 5) & 0x07E0u) | ((px >> 3) & 0x001Fu))) ck[113]++;
                }
            }
            ck[114]++;
        }
    }
#endif
#if defined(A4_FRAMEREC) && defined(A4_ENG3)
    if (lc_on) {   /* round 72: a line -- a row with many undrawn pixels between rows with few */
        volatile uint32_t *F = (volatile uint32_t *)A4_GL_FREC;
        const int lo = (int)miny + 2 > 2 ? (int)miny + 2 : 2, hi = (int)maxy - 2 < VP_H - 3 ? (int)maxy - 2 : VP_H - 3;
        for (int y = lo; y <= hi; y++)
            if (lc_u[y] >= 64u && lc_u[y - 2] < 16u && lc_u[y + 2] < 16u) {
                if (F[0] == 0x31435246u) {
                    F[2]++;
                    F[3] = (uint32_t)y | (uint32_t)lc_u[y] << 8 | (s->frames & 0xFFFFu) << 16;
#if defined(A4_LINEREC) && !defined(A4_LINEFILL)
                    line_rec(s, y, lc_u, lc_x[y]);   /* with A4_LINEFILL its crack runs are recorded instead */
#endif
                }
#ifdef A4_LINEFILL
                (void)0;   /* round 81: filled pixel by pixel in the composite (above); round 80's run copy is gone */
#endif
            }
    }
#endif
#ifdef A4_LINEFILL
    if (cf_rows) {
#ifdef A4_LINEREC
        {   /* LIN1's [2] the rows filled, [3] their pixels (both totals) */
            volatile uint32_t *R = (volatile uint32_t *)A4_GL_LINREC;
            if (R[0] != 0x314E494Cu) { R[0] = 0x314E494Cu; R[1] = 0; R[2] = 0; R[3] = 0; }
            R[2] += cf_rows; R[3] += cf_px;
        }
#endif
        volatile uint32_t *C = crk_get();           /* round 83: CRK1 [48] the rows filled, [49] their pixels (totals) */
        C[48] += cf_rows; C[49] += cf_px;
    }
#endif
#ifdef A4_BLDEFER
    if (dq) {                                        /* round 89: the listed copies, where a hole shows them */
#ifdef A4_BLDEFERCHK
        for (uint32_t y = 0; y < (uint32_t)VP_H; y++)   /* (no divide in the blob) */
            for (uint32_t w = 0; w < VP_W / 32u; w++) DFK_HM0[y * (VP_W / 32u) + w] = def_u(y, w);
#endif
        if (def_yt < (uint32_t)VP_H) def_holes(def_yt, (uint32_t)(VP_H - 1 - ystart));
#ifdef A4_BLDEFERCHK
        if (def_yt < (uint32_t)VP_H) {   /* bench: the holes against what the composite and the fill wrote */
            const volatile uint16_t *fbp = (const volatile uint16_t *)(uintptr_t)*(volatile uint32_t *)A4_GL_BB;
            dfk_note_init();
            for (uint32_t y = def_yt; y <= (uint32_t)(VP_H - 1 - ystart); y++)
                for (uint32_t x = 0; x < (uint32_t)VP_W; x++) {
                    const uint32_t hole = ((DEF[8u + (y >> 5)] >> (y & 31u)) & 1u) && ((DEF_HM(y)[x >> 5] >> (x & 31u)) & 1u);
                    const uint32_t und = (DFK_HM0[y * (VP_W / 32u) + (x >> 5)] >> (x & 31u)) & 1u;
                    const uint32_t same = fbp[y * FB_STRIDE + x] == DFK_PRE[y * FB_STRIDE + x];
                    if (hole && !same) DFK_NOTE[119]++;            /* a hole the composite or the fill wrote */
                    if (und && !hole && same) DFK_NOTE[120]++;     /* undrawn, taken as filled, left as it was */
                }
        }
#endif
        def_replay();
    }
#endif
#ifdef A4_DEFERCEN
    if (DFC[0] == s->frames && DFC[1]) {
        volatile uint32_t *C = crk_get();
        C[47]++;
        for (uint32_t k = 0; k < DFC[1]; k++) {
            volatile uint32_t *e = DFC + 16u + k * 4u;
            const uint32_t ey0 = e[0] & 0xFFFFu, ey1 = e[0] >> 16;
            uint32_t rows = 0, holes = 0;
            for (uint32_t y = ey0; y <= ey1 && y < (uint32_t)VP_H; y++) {
                rows++; holes += (DFC[2u + (y >> 5)] >> (y & 31u)) & 1u;
            }
            if ((e[2] & 0xFFu) == KIND_ALPHA) { C[40]++; C[41] += rows; C[42] += holes; } else C[43]++;
            if (e[2] & 0x100u) C[46]++;
        }
        DFC[1] = 0;
    }
#endif
#if defined(A4_SKYCEN) || defined(A4_SKYSKIP) || defined(A4_GPUSKY)
    sky_frame_end();
#endif
#else
    (void)s; (void)miny; (void)maxy;
#endif /* !A4_NO_BLIT && !A4_WINDOW */
}

#if defined(A4_PX6) && !defined(A4_PX6_NOCVT)
/* Round 50: the runtime's 565 -> 32-bit convert, done by our ARMv6 rows. ngibackbuffer's present
 * (+34A4) calls [bb+0xC]->vtable[2](conv, dst, src) -- +CB70, ~13.9% of the race's modelled cycles
 * (pct19), 20 instructions a pixel pair. The converter's vtable is the runtime's (read-only code);
 * the object is ours to point at a copy of it whose [2] is cvt_fast, which does what +CB70 does
 * (the same offsets, the same clipped size, the same rows) and hands anything but the plain case
 * back to +CB70 itself. Found from the game's own buffer: the back-buffer object sits right before
 * its pixels (bb = buffer - 0xC0: bb[8] the pixels, bb[9]/bb[10] 320x240, bb[3] the converter,
 * whose [1] is bb again), and +CB70's 112 words hash to CVT_HASH -- every link checked before it
 * is followed, so another runtime build is left alone (CVT[0] says why). */
void a4_cvt565_run(uint32_t *d, const uint32_t *s, const uint32_t *e);   /* a4_px.s */
void a4_cvt565_run_pld(uint32_t *d, const uint32_t *s, const uint32_t *e);
#define CVT ((volatile uint32_t *)0x00412100u)  /* [0] 0 untried, 1 installed, 3+ refused (the step that failed; also
                                                 * census [89], captured; [88] the hash a refused +CB70 gave)
                                                 * [1] the converter, [2] its own vtable, [3] +CB70, [4..10] our
                                                 * vtable: its two words before (offset, typeinfo) and five entries,
                                                 * [11] +CB70's import stub +5EC8: WS32 387, RWindowBase::Size() */
#define CVT_WORDS 112u
#define CVT_HASH 0x31323FE4u
typedef void (*cvt_fn)(uint32_t *self, uint32_t dst, uint32_t src);
typedef void (*cvt_size_fn)(int32_t *size, const void *window);   /* TSize returned through r0, this in r1 */
#define CVT_STUB_OFF (0xCB70u - 0x5EC8u)       /* +CB70's bl to the stub: inside the hashed words */

#ifdef A4_RESTTIME
/* Round 88: CRK1 [14] our convert's ticks (all of it, the window-size calls included), [15] converts, [18] the ticks of
 * its window-size calls (RWindowBase::Size, a round trip to the window server each), [19] converts that asked */
#define cvt_fast cvt_fast_body
#define CVT_SIZE_T0() const uint32_t tsz0_ = a4_ntick()
#define CVT_SIZE_T1() { volatile uint32_t *C_ = crk_get(); C_[18] += a4_ntick() - tsz0_; C_[19]++; }
#else
#define CVT_SIZE_T0()
#define CVT_SIZE_T1()
#endif
static void cvt_fast(uint32_t *self, uint32_t dst, uint32_t src)
{
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;   /* [91] fast, [92] handed back, [93]/[94] the check */
    if (!PX6_ON(A4_PERF[PF_MODE])) {                /* the window's A/B mode (A4_ABCYCLE11): the runtime's own, */
        ck[95]++;                                   /* before any work of ours (its window-size calls are not doubled) */
        ((cvt_fn)(uintptr_t)CVT[3])(self, dst, src);
        return;
    }
    const uint32_t *X = (const uint32_t *)(uintptr_t)self[1];
    const uint32_t *X10 = (const uint32_t *)(uintptr_t)X[0x10 / 4];
    const int32_t y = (int32_t)self[3], x = (int32_t)self[2];
    const uint32_t sstr = X[0x40 / 4], dstr = X10[0xB4 / 4];
    uint32_t sp = src, dp = dst;
    if (y <= 0) sp -= (sstr * (uint32_t)y) << 2; else dp += (dstr * (uint32_t)y) << 2;
    if (x > 0) dp += (uint32_t)x << 2; else sp -= (uint32_t)((x + (int32_t)((uint32_t)x >> 31)) >> 1) << 2;
    int32_t w = (int32_t)X[0x24 / 4], h = (int32_t)X[0x28 / 4];
    /* the window's size, asked of the window server as +CB70 asks it: once for the width and once
     * for the height, and again for whichever is smaller than the buffer's (RWindowBase::Size()) */
    const void *win = (const void *)((uintptr_t)X10 + 0x28u);
    const cvt_size_fn size = (cvt_size_fn)(uintptr_t)CVT[11];
    int32_t sz[2];
    CVT_SIZE_T0();
    size(sz, win);
    if (sz[0] < w) { size(sz, win); w = sz[0]; }
    size(sz, win);
    if (sz[1] < h) { size(sz, win); h = sz[1]; }
    CVT_SIZE_T1();
    if (h == 0 || (w == 0 && h > 0)) return;         /* +CB70 writes nothing either */
    int fast = h > 0 && h <= 4096 && w > 0 && w <= 4096 && !(w & 3) && !((sp | dp) & 3u)
        && sstr * 2u >= (uint32_t)w && sstr <= 4096u && dstr >= (uint32_t)w && dstr <= 4096u;
    uint32_t se = 0, de = 0;
    if (fast) {
        se = sp + ((uint32_t)(h - 1) * sstr) * 4u + (uint32_t)w * 2u;
        de = dp + ((uint32_t)(h - 1) * dstr) * 4u + (uint32_t)w * 4u;
        const uint32_t xa = (uint32_t)(uintptr_t)X, xb = (uint32_t)(uintptr_t)X10;
        fast = se > sp && de > dp && (se <= dp || de <= sp)                         /* source and target apart */
            && (xa + 0x44u <= dp || xa >= de) && (xb + 0xB8u <= dp || xb >= de);  /* and what +CB70 re-reads a row */
    }
    if (!fast) { ck[92]++; ((cvt_fn)(uintptr_t)CVT[3])(self, dst, src); return; }
    ck[91]++;
#ifdef A4_CEIL_CVT
    return;                                           /* bench ceiling (round 67): no present convert -- never a phone build */
#endif
    void (*const run)(uint32_t *, const uint32_t *, const uint32_t *) = PX6_PLD(A4_PERF[PF_MODE]) ? a4_cvt565_run_pld : a4_cvt565_run;
#ifdef A4_CVTCHECK
    /* bench check: +CB70's own answer goes to the screen; each row of ours, made into a spare row,
     * against it ([93] words differing, [94] converts compared) */
    ((cvt_fn)(uintptr_t)CVT[3])(self, dst, src);
    {
        uint32_t *tmp = (uint32_t *)0x00460000u;
        for (int32_t r = 0; r < h; r++) {
            const uint32_t *so = (const uint32_t *)(uintptr_t)(sp + (uint32_t)r * sstr * 4u);
            const uint32_t *dr = (const uint32_t *)(uintptr_t)(dp + (uint32_t)r * dstr * 4u);
            a4_cvt565_run(tmp, so, so + w / 2);
#ifdef A4_CVTCHECK_MUTANT
            if (r == h / 2) tmp[w / 2] ^= 0x80u;           /* the check's own test: one word a convert */
#endif
            for (int32_t k = 0; k < w; k++) if (tmp[k] != dr[k]) ck[93]++;
        }
        ck[94]++;
    }
    return;
#endif
    if (sstr * 2u == (uint32_t)w && dstr == (uint32_t)w) {
        run((uint32_t *)(uintptr_t)dp, (const uint32_t *)(uintptr_t)sp, (const uint32_t *)(uintptr_t)se);
        return;                                       /* the rows contiguous: one run */
    }
    for (int32_t r = 0; r < h; r++, sp += sstr * 4u, dp += dstr * 4u)
        run((uint32_t *)(uintptr_t)dp, (const uint32_t *)(uintptr_t)sp, (const uint32_t *)(uintptr_t)(sp + (uint32_t)w * 2u));
}
#ifdef A4_RESTTIME
#undef cvt_fast
static void cvt_fast(uint32_t *self, uint32_t dst, uint32_t src)   /* round 88: the convert timed (CRK1 [14] [15]) */
{
    const uint32_t t0 = a4_ntick();
    cvt_fast_body(self, dst, src);
    volatile uint32_t *C = crk_get();
    C[14] += a4_ntick() - t0; C[15]++;
}
#endif

/* At every present: the converter pointed at our vtable, once its object is found and checked. */
static void cvt_install(void)
{
    if (CVT[0] >= 2u) return;                        /* refused: not this runtime */
    const uint32_t buf = *(volatile uint32_t *)A4_GL_BB;
    if (!buf || (buf & 3u) || (buf & 0xFFFu) < 0xC0u) return;   /* bb on buf's own page, or nothing read */
    const uint32_t *bb = (const uint32_t *)(uintptr_t)(buf - 0xC0u);
    /* Not the screen's buffer: this frame's 3D went to another target (the garage's car renders
     * offscreen). Not a refusal -- tried again at the next present ([87] counts these); a refusal
     * here kept the converter off for good when the garage came before the first race frame. */
    if (bb[8] != buf || bb[9] != 320u || bb[10] != 240u) { ((volatile uint32_t *)0x00412D00u)[87]++; return; }
    uint32_t *conv = (uint32_t *)(uintptr_t)bb[3];
    if (!conv || ((uintptr_t)conv & 3u) || conv[1] != (uint32_t)(uintptr_t)bb) { CVT[0] = 3u; ((volatile uint32_t *)0x00412D00u)[89] = 3u; return; }
    volatile uint32_t *our = CVT + 4;
    const uint32_t vt = conv[0];
    if (vt == (uint32_t)(uintptr_t)(our + 2)) return;              /* ours already */
    if (vt != CVT[2]) {                                            /* a vtable not yet checked */
        if (!vt || (vt & 3u)) { CVT[0] = 4u; ((volatile uint32_t *)0x00412D00u)[89] = 4u; return; }
        const uint32_t *v = (const uint32_t *)(uintptr_t)vt;
        const uint32_t f = v[2];
        if (!f || (f & 3u)) { CVT[0] = 5u; ((volatile uint32_t *)0x00412D00u)[89] = 5u; return; }
        const uint32_t *fw = (const uint32_t *)(uintptr_t)f;
        uint32_t hsh = 0;
        for (uint32_t i = 0; i < CVT_WORDS; i++) hsh = ((hsh << 5) | (hsh >> 27)) ^ fw[i];
        if (hsh != CVT_HASH) { CVT[0] = 6u; ((volatile uint32_t *)0x00412D00u)[89] = 6u; ((volatile uint32_t *)0x00412D00u)[88] = hsh; return; }
        if (*(const uint32_t *)(uintptr_t)(f - CVT_STUB_OFF) != 0xE51FF004u) { CVT[0] = 7u; ((volatile uint32_t *)0x00412D00u)[89] = 7u; return; }   /* ldr pc, [pc, #-4] */
        CVT[11] = f - CVT_STUB_OFF;
        for (int i = 0; i < 7; i++) our[i] = v[i - 2];
        our[4] = (uint32_t)(uintptr_t)cvt_fast;
        CVT[2] = vt; CVT[3] = f;
    }
    CVT[1] = (uint32_t)(uintptr_t)conv;
    conv[0] = (uint32_t)(uintptr_t)(our + 2);
    CVT[0] = 1u;
    ((volatile uint32_t *)0x00412D00u)[90]++;      /* census: installs (a refusal leaves CVT[0] >= 2) */
}
#endif

#ifdef A4_ZSKIP
/* Round 51: the begin-frame's clear of the game's per-pixel 1/w buffer (a4_zclr_tramp at +31CC0, the call
 * of +2DEF4: euser memset of w*h words). The buffer is read and written only by the perspective span
 * (+333F4: bench watch zw2, every PC that touched it in a race), which runs only for the triangles
 * a4_gl_draw_prim leaves to software -- those mark it (zclean = 0). So while this context's buffer is
 * still all zero since its last clear, the clear is skipped. Census [79] skipped, [99] cleared. */
#if defined(A4_ZCHECK) && defined(A4_CVTCHECK)
#error "A4_ZCHECK counts in census words 93/94, which A4_CVTCHECK uses"
#endif
#ifdef A4_ABCYCLE12
#define ZSKIP_ON(mode) (((mode) & AB_ZSKIP) != 0u)
#else
#define ZSKIP_ON(mode) 1
#endif
int a4_zclr_skip(uint32_t ctx);
int a4_zclr_skip(uint32_t ctx)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    volatile uint32_t *ck = (volatile uint32_t *)0x00412D00u;
    if (ctx && s->zclean == ctx && s->up == A4_GL_MAGIC && ZSKIP_ON(A4_PERF[PF_MODE])) {
        ck[79]++;
#ifdef A4_ZCHECK
        {   /* bench check: the skipped buffer is all zero ([93] skips that found a word set, [94] checked) */
            const uint32_t *z = (const uint32_t *)(uintptr_t)ctx + 0x40100u / 4u;
            uint32_t *buf = (uint32_t *)(uintptr_t)z[0x18 / 4];
            const uint32_t n = *(const uint32_t *)(uintptr_t)z[0x10 / 4] * *(const uint32_t *)(uintptr_t)z[0x14 / 4];
#ifdef A4_ZCHECK_MUTANT
            if ((ck[94] & 63u) == 32u) buf[n / 2] = 1u;      /* the check's own test: it must see this */
#endif
            uint32_t bad = 0;
            for (uint32_t i = 0; i < n; i++) bad |= buf[i];
            if (bad) ck[93]++;
            ck[94]++;
#ifdef A4_ZCHECK_MUTANT
            buf[n / 2] = 0u;
#endif
        }
#endif
        return 1;
    }
    ck[99]++;
    s->zclean = ctx;                                /* the game's clear, about to run, leaves it all zero */
    return 0;
}
#endif

/* the pipelined composite: the previous frame's image, at this frame's first triangle */
static void composite_prev(volatile struct glr *s) __attribute__((unused));
static void composite_prev(volatile struct glr *s)
{
    composite_rows(s, s->pminy, s->pmaxy);
}

void a4_gl_flush(void)
{
#ifdef A4_FLUSHPROBE
    fp_ev(3u, (uint32_t)(uintptr_t)__builtin_return_address(0) - 0x70000000u);
    {   volatile struct glr *s0 = (volatile struct glr *)A4_GL_SCRATCH;
        fp_ev(7u, s0->prims | (s0->flushed ? 0x800000u : 0u)); }
#endif
#ifdef A4_GPUSKY
    /* the frame's 2D or its present with the backdrop recorded and no GPU frame begun: in software, now */
    if (SKYS->state == SK_REC) sky_replay(SKYS);
#endif
#ifdef A4_SKYTRACE
    sky_trace(6u, 0u);
#endif
    volatile uint32_t *iat = a4_gl_iat_ptr();
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (iat[0] < 0x10000u || s->up != A4_GL_MAGIC || s->prims == 0 || s->flushed) {
#ifdef A4_GPUSKY
        if (!s->flushed || iat[0] < 0x10000u) SKYS->state = SK_NONE;   /* no composite to end the frame's sky */
#endif
        return;
    }
#if defined(A4_GOBJ_AB) && defined(A4_GPUOBJ)
    /* bench: the objects' frames marked by the last 3D quad (over all 3D, at window depth 1), top middle under "lap" */
    if (GOBJ->drawn && GOBJ->n && GOBJ->frame == s->frames)
        quad_push(s, 152, 60, 168, 68, 0, 0, 0, 0, (KIND_FLAT << 28) | 0xFFE0u, 0);
#endif
    s->flushed = 1;
    s->last_prims = s->prims;                            /* frame's prim count (device probe) */
    uint32_t tf0 = a4_ntick();
    A4_PERF[PF_T3D] += tf0 - A4_PERF[PF_MFIRST];

    /* PIPELINED (no A4_IMM): this frame's primitives are drawn now, at the frame's end,
     * and read back at the NEXT frame's first primitive (composite_prev) -- one frame of
     * latency for the GPU world against the software layers. IMMEDIATE (A4_IMM): drawn
     * and composited here, at the frame's first billboard or HUD call (a4_gl_hud) or the
     * present.
     * Draw the rest of THIS frame (the clear was at its first primitive, and any full
     * batch was drawn as it filled). */
    { uint32_t t0 = a4_ntick(); batch_draw(s->bfill); A4_PERF[PF_DRAW] += a4_ntick() - t0; }
    s->bfill = 0;
#ifdef A4_COVREDRAW
    { uint32_t t0 = a4_ntick(); cvr_redraw(s); CVR->k[6] += a4_ntick() - t0; }   /* round 78: the covers, again */
#ifdef A4_SHADSPAN
    {   uint32_t t0 = a4_ntick(); shs_draw(s);                                     /* round 89: the shadow, once a pixel */
        const uint32_t dt = a4_ntick() - t0; CVR->k[6] += dt;
#if defined(A4_PHTIMERS) && defined(A4_SHADSPANWALK)
        crk_get()[63] += dt;                        /* the phone's FRC4: the shadow's draws (round 86), now this */
#endif
    }
#ifdef A4_SHADLATE
    shl_replay(s);                                  /* round 89 (r91j): the sprites over the shadow, after it */
#endif
#endif
#ifdef A4_FLARECEN
    if (FLCN[15] == FLCN_MAGIC) { volatile uint32_t *C = crk_get(); for (uint32_t j = 0; j < 12u; j++) C[40u + j] = (uint32_t)FLCN[j]; }
#endif
#ifdef A4_FLARECEN2
    if (FLC2W[15] == 0x32434C46) { volatile uint32_t *C = crk_get(); for (uint32_t j = 0; j < 8u; j++) C[40u + j] = (uint32_t)FLC2W[j]; }
#endif
#ifdef A4_FLARECEN3
    if (FLC3W[15] == 0x33434C46) { volatile uint32_t *C = crk_get(); for (uint32_t j = 0; j < 5u; j++) C[40u + j] = (uint32_t)FLC3W[j]; }
#endif
#ifdef A4_FLARECEN4
    fl4_end(s);
#endif
#ifdef A4_CARLATE
    gcar_flush(s, (uint32_t *)(uintptr_t)MESH->gctx);  /* bench (round 84, Dubai): the cars again, just before the read */
#endif
#endif
#if defined(A4_CVRAB) || defined(A4_SHLAB) || defined(A4_SHLREDRAWAB) || defined(A4_SHLREDRAWSAB) || defined(A4_BBREMARKAB)
    {   /* bench: which test this frame's cover redraw took, over everything -- left edge, green GREATER, red GEQUAL
         * (A4_SHLAB: green the sprites over the shadow drawn in place, red held back as C106 does) */
        quad_push(s, 0, 150, 6, 170, 0, 0, 0, 0, (KIND_FLAT << 28) | (((s->frames >> 6) & 1u) ? 0x07E0u : 0xF800u), 0);
        batch_draw(s->bfill); s->bfill = 0; }
#endif
    if (s->fmode & AB_FLUSH) {
        /* A tile renderer (the MBX) renders nothing until something makes it: without
         * this the frame is only rendered when composite_prev's first glReadPixels asks,
         * and the pipelining buys nothing. */
        uint32_t t0 = a4_ntick(); gl_flush(); A4_PERF[PF_GLFLUSH] += a4_ntick() - t0;
    }
    if (s->dual) { s->dual = 0; A4_PERF[PF_DUAL]++; }
#ifdef A4_IMM
    /* IMMEDIATE: composite this frame's own image now -- at its first billboard blit or
     * HUD painter call (a4_gl_hud), else at the present. No frame of latency between the
     * GPU's objects and what software draws over them (billboards, tags, HUD, the blended
     * classes); and nothing software drew before this point may sit where the GPU drew,
     * or the composite covers it. */
#if defined(A4_ROWCHECK) && defined(A4_FRAMEREC)
    {   volatile uint32_t *F = (volatile uint32_t *)A4_GL_FREC;
        if (F[0] == 0x31435246u && F[1]) F[4u + ((F[1] - 1u) % FREC_N) * 8u + 6u] = s->miny | rc_miny << 16;
    }
#endif
    { uint32_t t0 = a4_ntick();
#ifdef A4_MSKIP_ALT
      const uint32_t r0_ = A4_PERF[PF_READ], odd_ = s->frames & 1u;
#endif
      composite_rows(s, s->miny, s->maxy); A4_PERF[PF_COMP] += a4_ntick() - t0;
#ifdef A4_SHADSPANVIS
      shs_vis(s);                                       /* bench: the solid shadow's pixels that passed, counted */
#endif
#ifdef A4_M1LIVE
      m1l_refresh(s);                                   /* round 88: the paint's reflection from the frame just composited */
#endif
#ifdef A4_M1SKY
      m1s_capture(s);                                   /* round 88, after r91b: the next frame's reflection, this frame */
#endif
#ifdef A4_SPINCHECK
      spc_read(s);                                      /* bench: the wheels' hubs in the frame just composited */
#endif
#ifdef A4_WHEELSHOW
#ifndef A4_WHEELDESC
#error "A4_WHEELSHOW reads A4_WHEELDESC's record"
#endif
      {   /* bench (round 89, the owner: "the wheels don't spin"): the player's two tyre frames (car+180[1], [2]) drawn
           * into the frame after the composite, at (96, 112) and (160, 112), each at most 64 x 64 -- what each frame
           * of the tyre's texture holds, in every shot */
          const volatile uint32_t *U = (const volatile uint32_t *)A4_GL_CUT;   /* A4_WHEELDESC's: the car with +1A8 set */
          const uint32_t bb = *(volatile uint32_t *)A4_GL_BB, car = U[0] == 0x31534457u ? U[2] : 0u;
#ifdef A4_SPINCHECK
          if (car && bb && GO32(car + 0x1A8u) && !GO32(car + 0x66Cu))   /* with the check: only standing (the start) */
#else
          if (car && bb && GO32(car + 0x1A8u))
#endif
              for (uint32_t f = 1; f <= 2u; f++) {
                  const uint32_t d = GO32(car + 0x180u + 4u * f);
                  if (!d) continue;
                  const uint32_t tw = GO32(d + 4u) + 1u, th = GO32(d + 8u) + 1u, px = GO32(d + 4u * TS_PIX);
                  if (!px || tw > 1024u || th > 1024u) continue;
                  for (uint32_t y = 0; y < th && y < 64u; y++)
                      for (uint32_t x = 0; x < tw && x < 64u; x++)
                          ((volatile uint16_t *)bb)[(112u + y) * VP_W + 32u + 64u * f + x] = ((const volatile uint16_t *)(uintptr_t)px)[y * tw + x];
              }
      }
#endif
#ifdef A4_PROF2D
#ifdef A4_PROFSEG
#error "A4_PROF2D and A4_PROFSEG drive the same gate"
#endif
      a4_pg_on();                                       /* bench (round 88): the 2D phase's profile gate, to the present */
#endif
#ifdef A4_BLENDCEN
      blend_census();                                   /* bench: after the composite, outside its timer */
#endif
#ifdef A4_MSKIP_ALT
      {   volatile uint32_t *C = crk_get();
          C[40u + odd_] += (a4_ntick() - t0) - (A4_PERF[PF_READ] - r0_); C[42u + odd_]++; }
#endif
    }
#endif
#if defined(A4_RUNDIAG) || defined(A4_TEL)
    {   /* 0x412000: [0] frames [1] draw calls [2] triangles [3] max calls in a frame
         * [5] calls in the last frame (a4_tel.c writes these into the capture header) */
        volatile uint32_t *rd = (volatile uint32_t *)0x00412000u;
        A4_PERF[PF_CALLS] += rd[4]; A4_PERF[PF_TRIS] += s->prims;
        rd[0]++; rd[1] += rd[4]; rd[2] += s->prims; if (rd[4] > rd[3]) rd[3] = rd[4]; rd[5] = rd[4]; rd[4] = 0;
    }
#endif
    A4_PERF[PF_RENDERS]++;
    { uint32_t e = gl_geterror(); if (s->errc == 0) s->errc = e; }  /* catch a draw GL error */
    { uint32_t tf1 = a4_ntick(); A4_PERF[PF_TFLUSH] += tf1 - tf0; A4_PERF[PF_MFLEND] = tf1; A4_PERF[PF_FLAGS] |= PFF_2D; }

#ifdef A4_ATLAS
    atl_flush_pending(s);                           /* round 25: the atlas copies, after the readback */
#endif
    /* this frame's drawn extent is what composite_prev reads back next frame */
    s->pminy = s->miny; s->pmaxy = s->maxy;
#ifdef A4_SEQDUMP
    seq_frame_done();
#endif
}

/* Every call of the HUD sprite painter (a4_hud_tramp, +2973A) and of the two scaled
 * billboard blits (a4_bb_tramp +3015E, a4_bb2_tramp +3059E). A race frame draws ~1400
 * triangles, then its billboards (glows, the nitro flame, pickups) among its last ~25
 * triangles, then the HUD (round 12's order trace), so under A4_IMM the frame is drawn
 * out and composited at the first of these, before software draws over it. A no-op in a
 * frame with nothing drawn on the GPU or once done. */
void a4_gl_hud(void)
{
#ifdef A4_IMM
    a4_gl_flush();
#endif
}

#ifdef A4_FLAREFLUSH
/* Round 88: the scene's last call, +37FA4 (the lifted +D3BA at +ECFE, when [+0x38] is 1 or 3 -- LA and New York),
 * counts how many of 14 screen pixels around the sun's projection carry the sky's 0x20 bit (7 across, 7 down), fades
 * the sun by it and draws the sun and its lens flare into the 565 screen (the flare additive, +37E86/+37EEA ->
 * +2C572). It ran before the composite: the test saw no GPU-drawn object (the sun never hidden by a building), and
 * the composite then painted the GPU's frame over the flare, which showed over the software sky alone -- and under the
 * GPU's sky not at all (wg88b). The frame composited first: the test reads the frame's own picture, as stock's did,
 * and the sun and flare land on top of it. Nothing GPU-drawn follows it in the frame (the scene returns; the blur at
 * +12A12 and the HUD composite anyway). */
void a4_gl_flare_pre(void)
{
#ifdef A4_IMM
    a4_gl_flush();
#endif
#ifdef A4_SKYCHECK
    /* bench: census [72] flare composites, [73] the frame's number + 1 (the hooks count what still comes after it: [70]
     * triangles, [71] billboards) */
#ifdef A4_ROWSTAT
#error "A4_FLAREFLUSH's bench census uses 0x412D00 [70..73], A4_ROWSTAT's words"
#endif
    SKYCK2[72]++; SKYCK2[73] = ((volatile struct glr *)A4_GL_SCRATCH)->frames + 1u;
#endif
}
#endif

#ifdef A4_NITROBLUR
/* Round 88 (phone round r87a: every nitro boost ~17 ms a render longer, MBX.md): the game's radial blur +1054C, which
 * the render +12992 calls at +12A12 while a boost is on, smears the 565 screen toward its centre -- and it ran before
 * the composite, which then painted the GPU's frame over it: 17 ms a render on a picture nobody saw. The bl at +12A12
 * now comes here: the GPU's frame composited first (as the HUD's first call would), then the same blur -- +1054C's
 * order and arithmetic exactly (read instruction by instruction, MBX.md round 88) -- in ARM code with its state in
 * registers: the blur seen again, as on stock, for a fraction of the time. */
extern const int32_t a4_g_base;
#define BLUR_GBASE ((uint32_t)(uintptr_t)&a4_g_base + (uint32_t)a4_g_base)
static uint32_t blur_udiv(uint32_t n, uint32_t d)          /* n / d, shift and subtract (the blob has no divide) */
{
    uint32_t q = 0, r = 0;
    for (int b = 31; b >= 0; b--) { r = (r << 1) | ((n >> b) & 1u); if (r >= d) { r -= d; q |= 1u << b; } }
    return q;
}
static inline int32_t blur_sqrt(const int32_t *T, int32_t x)   /* +313AA: the game's square root, by its own table */
{
    if (x < 0) return 1;
    if ((uint32_t)x >> 16) {
        if ((uint32_t)x >> 24) return T[x >> 20];
        return T[x >> 12] >> 4;
    }
    if (((uint32_t)x << 16) >> 28) return T[x >> 4] >> 8;
    return T[x] >> 10;
}
#ifdef A4_BLURC
static inline void blur_px(uint16_t *p, uint32_t q, uint32_t k) /* p toward q by k/32, two lanes of packed 565 */
{
    const uint32_t M = 0x07E0F81Fu, a = *p;
    const uint32_t P = (a | (a << 16)) & M, Q = (q | (q << 16)) & M;
    const uint32_t o = ((((Q - P) * k) >> 5) + P) & M;
    *p = (uint16_t)(o | (o >> 16));
}
#endif
/* +1054C(fb, intensity, ctx): W, H at ctx+0x1104 / +0x1108; four pointers out from the centre, handled in the game's
 * order (up-left, down-left, up-right, down-right); a pixel blends with its neighbour nearer the centre, across when
 * i + j is odd, along the column when even -- already blurred, so the smear runs outward */
void a4_blur_row(uint16_t *p6, uint16_t *p7, uint16_t *p5, uint16_t *p4, const uint8_t *kbuf, uint32_t cols,
                 uint32_t w2, uint32_t odd);   /* a4_px.s: one row's pixels, the strengths given */
#ifdef A4_BLURFAST2
void a4_blur_row2(uint16_t *p6, uint16_t *p7, uint16_t *p5, uint16_t *p4, const uint8_t *kbuf, uint32_t cols,
                  uint32_t w2, uint32_t odd);  /* a4_px.s: the same past a row's first step, two pixels at once */
#endif
/* the blur's distance table (0x460000-0x464000: free in a phone build; the bench's censuses there are excluded) */
#if defined(A4_BLENDCEN) || defined(A4_SKYCEN) || defined(A4_MESHMEMO) \
    || defined(A4_LIFTCHECK) || defined(A4_BBCHECK) || defined(A4_MEMOCHECK) || defined(A4_PAINTCHECK_BIG) || defined(A4_CECHECK)
#error "A4_NITROBLUR keeps its distance table at 0x460000, which these bench switches use"
#endif
#if defined(A4_SKYCHECK) || defined(A4_SKYTRACE)
/* bench: the sky check's row hashes are at 0x460000 -- the table past the scratch's usual end instead */
#define BLS_HDR   ((volatile uint32_t *)0x005C4000u)
#define BLS_TAB   ((uint8_t *)0x005C4010u)
#else
#define BLS_HDR   ((volatile uint32_t *)0x00460000u)
#define BLS_TAB   ((uint8_t *)0x00460010u)
#endif
#define BLS_BYTES (0x4000u - 0x10u)
#ifndef A4_BLURC
/* the row's strengths in C (the square roots: one a row, then one a column with bit 3 set), its pixels in ARM code
 * (a4_blur_row): the same order and arithmetic as the C loop below, kept as A4_BLURC for the bench's comparison */
static void blur_run(uint16_t *fb, int32_t I, uint32_t ctx, const int32_t *T)
{
    const int32_t W = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1104u);
    const int32_t H = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1108u);
    if (W <= 0 || H <= 0) return;
    uint16_t *c = fb + ((H + (int32_t)((uint32_t)H >> 31)) >> 1) * W;
    uint16_t *c4 = c + (((uint32_t)W + ((uint32_t)W >> 31)) >> 1);
    const int32_t rows = H >> 1, cols = W >> 1;
    if (cols > 512) return;
    /* the distances depend on W and H alone: worked out at the first blur (and whenever the size or the table moves)
     * into BLS -- a row's s for its first steps, then the s of each step with bit 3 set (8 of every 16) */
    const uint32_t per = 1u + (((uint32_t)cols + 15u) >> 4) * 8u;
    if ((uint32_t)rows * per > BLS_BYTES) return;
    volatile uint32_t *bh = BLS_HDR;
    uint8_t *const st = BLS_TAB;
    if (bh[0] != 0x31534C42u || bh[1] != (uint32_t)W || bh[2] != (uint32_t)H || bh[3] != (uint32_t)(uintptr_t)T) {
        const int32_t ys = (int32_t)blur_udiv(0xCC000u, (uint32_t)H), xs = (int32_t)blur_udiv(0xB0000u, (uint32_t)W);
        for (int32_t j = 0; j < rows; j++) {
            const int32_t dy = (ys * j) >> 12, d2 = dy * dy;
            uint8_t *r = st + (uint32_t)j * per;
            const int32_t s0 = (((uint32_t)d2 << 16) >> 28) ? (blur_sqrt(T, d2 >> 4) >> 1) : (blur_sqrt(T, d2) >> 4);
            if (s0 < 0 || s0 > 255) return;
            r[0] = (uint8_t)s0;
            for (int32_t i = 8; i < cols; i += 16)
                for (int32_t q = 0; q < 8 && i + q < cols; q++) {
                    const int32_t dx = ((i + q) * xs) >> 12, sv = blur_sqrt(T, (dx * dx + d2) >> 4);
                    if (sv < 0 || sv > 255) return;
                    r[1 + ((uint32_t)i >> 4) * 8u + (uint32_t)q] = (uint8_t)sv;
                }
        }
        bh[1] = (uint32_t)W; bh[2] = (uint32_t)H; bh[3] = (uint32_t)(uintptr_t)T; bh[0] = 0x31534C42u;   /* 'BLS1' */
    }
    uint8_t kb[512];
    for (int32_t j = 0; j < rows; j++) {
        const uint8_t *r = st + (uint32_t)j * per;
        int32_t s = r[0];
        for (int32_t i = 0; i < cols; i++) {
            if (i & 8) s = r[1 + ((uint32_t)i >> 4) * 8u + ((uint32_t)i & 7u)];   /* else the last one stands */
            const int32_t k = (s * I) >> 8;
            kb[i] = (uint8_t)(k <= 5 ? 0 : k > 32 ? 32 : k);
        }
        uint16_t *p4 = c4 + j * W, *p7 = p4 - 1, *p5 = c4 - W - j * W, *p6 = p5 - 1;
#ifdef A4_BLURFAST2
        /* round 88: past the first row and the first step the four quadrants never meet -- two pixels at once there */
        if (j == 0 || cols < 2) a4_blur_row(p6, p7, p5, p4, kb, (uint32_t)cols, 2u * (uint32_t)W, (uint32_t)j & 1u);
        else {
            a4_blur_row(p6, p7, p5, p4, kb, 1u, 2u * (uint32_t)W, (uint32_t)j & 1u);
            a4_blur_row2(p6 - 1, p7 - 1, p5 + 1, p4 + 1, kb + 1, (uint32_t)cols - 1u, 2u * (uint32_t)W, ((uint32_t)j & 1u) ^ 1u);
        }
#else
        a4_blur_row(p6, p7, p5, p4, kb, (uint32_t)cols, 2u * (uint32_t)W, (uint32_t)j & 1u);
#endif
    }
}
#else
static void blur_run(uint16_t *fb, int32_t I, uint32_t ctx, const int32_t *T)
{
    const int32_t W = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1104u);
    const int32_t H = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1108u);
    if (W <= 0 || H <= 0) return;
    uint16_t *c = fb + ((H + (int32_t)((uint32_t)H >> 31)) >> 1) * W;
    uint16_t *r4 = c + (((uint32_t)W + ((uint32_t)W >> 31)) >> 1);
    uint16_t *r5 = r4 - W, *r6 = r5 - 1, *r7 = r4 - 1;
    const int32_t rows = H >> 1, cols = W >> 1;
    const int32_t ys = (int32_t)blur_udiv(0xCC000u, (uint32_t)H), xs = (int32_t)blur_udiv(0xB0000u, (uint32_t)W);
    for (int32_t j = 0; j < rows; j++) {
        const int32_t dy = (ys * j) >> 12, d2 = dy * dy;
        int32_t s = (((uint32_t)d2 << 16) >> 28) ? (blur_sqrt(T, d2 >> 4) >> 1) : (blur_sqrt(T, d2) >> 4);
        for (int32_t i = 0; i < cols; i++) {
            if (i & 8) { const int32_t dx = (i * xs) >> 12; s = blur_sqrt(T, (dx * dx + d2) >> 4); }
            int32_t k = (s * I) >> 8;
            if (k > 5) {
                if (k > 32) k = 32;
                if ((i + j) & 1) {
                    blur_px(r6, r6[1], (uint32_t)k); blur_px(r7, r7[1], (uint32_t)k);
                    blur_px(r5, r5[-1], (uint32_t)k); blur_px(r4, r4[-1], (uint32_t)k);
                } else {
                    blur_px(r6, r6[W], (uint32_t)k); blur_px(r7, r7[-W], (uint32_t)k);
                    blur_px(r5, r5[W], (uint32_t)k); blur_px(r4, r4[-W], (uint32_t)k);
                }
            }
            r6--; r5++; r4++; r7--;
        }
        r6 -= cols; r5 -= W + cols; r4 += cols; r7 += W + cols;
    }
}
#endif
#ifdef A4_BLURCHECK
/* bench: the game's +1054C on the screen, ours on a copy of the same frame (0x5C4000, A4_SCRATCH_SIZE 0x1E9000), every
 * pixel compared -- CRK1 [40] blurs, [41] pixels differing, [42] blurs with any, [43] the screen not the composite's
 * surface; [44] the square root's replica against +313AA over 0..65,535 (once), [45] its mismatches */
#define BLUR_COPY ((uint16_t *)0x005C4000u)
#endif
void a4_nitro_blur(uint32_t fbp, uint32_t I, uint32_t ctx)
{
#ifdef A4_IMM
    a4_gl_flush();                                  /* the GPU's frame into the screen first, as stock blurs its picture */
#endif
    const int32_t *T = (const int32_t *)(uintptr_t)*(const volatile uint32_t *)(uintptr_t)(BLUR_GBASE + 0x31494u);
#ifdef A4_BLURCHECK
    {
        volatile uint32_t *C = crk_get();
        if (!C[44]) {
            int32_t (*gs)(int32_t) = (int32_t (*)(int32_t))(uintptr_t)(BLUR_GBASE + 0x313AAu + 1u);
            for (int32_t x = 0; x < 65536; x++) if (gs(x) != blur_sqrt(T, x)) C[45]++;
            C[44] = 65536u;
        }
        const int32_t W = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1104u);
        const int32_t H = *(const volatile int32_t *)(uintptr_t)(ctx + 0x1108u);
        if (W <= 0 || H <= 0 || W * H > 320 * 240) return;
        const uint16_t *f = (const uint16_t *)(uintptr_t)fbp;
#ifdef A4_BLURI
        I = (A4_BLURI);                             /* bench: the strength the phone's boosts reach (300 at ~530 km/h) */
#endif
        for (int32_t k = 0; k < W * H; k++) BLUR_COPY[k] = f[k];
        /* [46] the game's blur's ticks, [47] ours, [48] the strengths summed (the crack fill's [48] in this build) */
        const uint32_t t0 = a4_ntick();
        ((void (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)(BLUR_GBASE + 0x1054Cu + 1u))(fbp, I, ctx);
        const uint32_t t1 = a4_ntick();
        blur_run(BLUR_COPY, (int32_t)I, ctx, T);
        const uint32_t t2 = a4_ntick();
        C[46] += t1 - t0; C[47] += t2 - t1; C[48] += I;
        uint32_t d = 0;
        for (int32_t k = 0; k < W * H; k++) d += f[k] != BLUR_COPY[k];
        C[40]++; C[41] += d; C[42] += d != 0;
        if (fbp != *(volatile uint32_t *)A4_GL_BB) C[43]++;
        return;
    }
#endif
    blur_run((uint16_t *)(uintptr_t)fbp, (int32_t)I, ctx, T);
}
#endif

/* Formerly the 3D->2D boundary (the frame's first translucent fill). A race
 * frame has no such fill, so the boundary is now the frame's first primitive
 * (composite_prev) and the frame end (a4_gl_frame). Kept for patch/fill.c. */
void a4_gl_fill_hook(void *fill_pixels)
{
    (void)fill_pixels;
}

/* GL bring-up state, for the on-screen diagnostic in a measurement build:
 *   0 = libGLES_CM did not link; 1 = linked, bring-up never entered;
 *   2..6 = bring-up reached this EGL step; 7 = up and running. */
int a4_gl_state(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return 1 + (int)s->bstep;
}

#ifdef A4_DUALCAP
/* Bench instrument (round 10): the GPU's picture of the frame just drawn, read back now
 * (the pbuffer holds it until the next frame's first triangle) as top-down RGB565 rows,
 * the sentinel as 0xF81F, handed to wr() strip by strip -- a4_tel.c appends it to the
 * capture, beside the software picture of the same frame (A4_DUALCAP makes software draw
 * every triangle as well). */
void a4_gl_dumpgpu(void (*wr)(int pos, const void *p, int len), int base)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (s->up != A4_GL_MAGIC) return;
    uint32_t *rb = (uint32_t *)A4_GL_READBUF;   /* the strip buffer is exactly one RGBA strip */
    for (int y0 = 0; y0 < VP_H; y0 += STRIP) {
        gl_readpixels(0, y0, VP_W, STRIP, GL_RGBA, GL_UNSIGNED_BYTE, rb);
        for (int sy = STRIP - 1; sy >= 0; sy--) {     /* GL rows bottom-up -> screen rows */
            const uint32_t *src = rb + sy * VP_W;
            uint16_t *out = (uint16_t *)src;            /* in place: 2 bytes out per 4 read, forward */
            for (int x = 0; x < VP_W; x++) {
                uint32_t px = src[x], r = px & 0xFF, g = (px >> 8) & 0xFF, b = (px >> 16) & 0xFF;
                out[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
#ifdef A4_DUALALPHA
                if ((px >> 24) < 0x80u) out[x] = 0xF81Fu;   /* bench: what the composite would not take */
#endif
            }
            int screen_y = VP_H - 1 - (y0 + sy);
            wr(base + screen_y * VP_W * 2, out, VP_W * 2);
        }
    }
}
#endif

#if defined(A4_MESHDUMP) && defined(A4_MESHCHECK)
/* bench: the frame's list for offline study, after the capture's other blocks: 16 words
 * (n, F, cx, cy, frame, 'MDMP'), then per triangle 64 bytes: x' y' z' u v (int16) x3,
 * texture word, the face's flags now, texture w | h << 16, its texels' address, the
 * texel at the texcoord centroid, bucket, box x0 y0 x1 y1, face address */
void a4_gl_meshdump(void (*wr)(int pos, const void *p, int len), int base)
{
    volatile struct mesh *m = MESH;
    const uint32_t *gctx = (const uint32_t *)m->gctx;
    uint32_t n = m->n, hd[16];
    for (int i = 0; i < 16; i++) hd[i] = 0;
    if (!gctx) n = 0;
    hd[0] = n; hd[1] = m->F; hd[4] = m->frame; hd[5] = 0x504D444Du;
    if (gctx) { hd[2] = (uint32_t)(*(const int32_t *)gctx[0x40110 / 4] >> 1); hd[3] = (uint32_t)(*(const int32_t *)gctx[0x40114 / 4] >> 1); }
    wr(base, hd, 64);
    uint32_t rec[16 * 16];
    for (uint32_t i0 = 0; i0 < n; i0 += 16) {
        uint32_t k = 0;
        for (uint32_t i = i0; i < n && i < i0 + 16u; i++, k++) {
            uint32_t *r = rec + k * 16;
            const int16_t *c = MESH_V + i * 18u;
            int16_t *rc = (int16_t *)r;
            for (int j = 0; j < 3; j++) for (int q = 0; q < 5; q++) rc[j * 5 + q] = c[j * 6 + q];
            rc[15] = 0;
            const uint32_t *ts = (const uint32_t *)(MESH_T[i] & ~3u);
            const uint32_t *face = (const uint32_t *)MESH_D[i];
            r[8] = MESH_T[i]; r[9] = face ? face[1] : 0; r[10] = ts[1] | (ts[2] << 16); r[11] = ts[TS_PIX];
            {   /* the centroid: a third by multiply (no divide in the blob) */
                int32_t u = (int32_t)(((int64_t)((int32_t)c[3] + c[9] + c[15]) * 21846) >> 16) >> 4;
                int32_t v = (int32_t)(((int64_t)((int32_t)c[4] + c[10] + c[16]) * 21846) >> 16) >> 4;
                uint32_t w = ts[1] + 1u, h = ts[2] + 1u;
                u &= (int32_t)(w - 1u); v &= (int32_t)(h - 1u);
                r[12] = ((const uint16_t *)ts[TS_PIX])[(uint32_t)v * w + (uint32_t)u] | ((uint32_t)MESH_Q[i] << 16); }
            const int16_t *b = MESH_B + i * 4u;
            r[13] = (uint16_t)b[0] | ((uint32_t)(uint16_t)b[1] << 16); r[14] = (uint16_t)b[2] | ((uint32_t)(uint16_t)b[3] << 16);
            r[15] = (uint32_t)(uintptr_t)face;
        }
        wr(base + 64 + (int)i0 * 64, rec, (int)k * 64);
    }
}
#endif

/* Bring-up facts for the telemetry header: 0/1/2 the OES_read_format probe (format,
 * type, its error), 3 the pbuffer config, 4 its depth bits. */
uint32_t a4_gl_rdinfo(int k)
{
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    switch (k) {
    case 0: return s->rdfmt;
    case 1: return s->rdtype;
    case 2: return s->rderr;
    case 3: return s->zcfg;
    case 4: return s->zbits;
    case 6: return s->sbits;
    case 7: return s->abits;
    default: return s->ntex;
    }
}

/* Device probe accessors (read by a4_fps.c's -DA4_GAUGE gauge). */
int a4_gl_prims(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return (int)s->last_prims;
}
int a4_gl_errc(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return (int)s->errc;
}
int a4_gl_depthcfg(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return (int)s->depthcfg;
}
int a4_gl_pixmapcap(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    return (int)s->pixmapcap;
}

/* A4_WINDOW diagnostic: how far window bring-up got. 0 = not entered; 7 = the
 * EGL window surface is up; 0xC0..0xC3 = a bring-up step bailed (cone Static
 * missing / no session found / no group found); see bringup(). */
int a4_gl_winstep(void)
{
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (s->up != A4_GL_MAGIC && s->winstep == 0) return 0;
    return (int)s->winstep;
}

#ifdef A4_WINDOW
/* The fps bar as GL: untextured quads along the top rows of the window, the
 * same scale as the software bar (4 px per fps, red tick at 30, white at 15
 * and 45), because the software buffer is not presented while the GPU is. */
static void bar_quad(int x0, int y0, int x1, int y1, int r, int g, int b)
{
    int16_t q[12] = { (int16_t)x0,(int16_t)y0, (int16_t)x1,(int16_t)y0, (int16_t)x1,(int16_t)y1,
                      (int16_t)x0,(int16_t)y0, (int16_t)x1,(int16_t)y1, (int16_t)x0,(int16_t)y1 };
    gl_color4x(r, g, b, FX);
    gl_vertexptr(2, GL_SHORT, 0, q);
    gl_drawarrays(GL_TRIANGLES, 0, 6);
}
static void bar_draw(uint32_t fps)
{
    if (fps > 60u) fps = 60u;
    gl_disable(GL_TEXTURE_2D);
    bar_quad(0, 0, 240, 8, FX/4, FX/4, FX/4);               /* 0..60 reference, dim */
    bar_quad(0, 0, (int)fps * 4, 8, 0, FX, 0);              /* length = fps, green */
    bar_quad(120, 0, 122, 8, FX, 0, 0);                     /* 30 */
    bar_quad(60, 0, 61, 8, FX, FX, FX);                     /* 15 */
    bar_quad(180, 0, 181, 8, FX, FX, FX);                   /* 45 */
    gl_color4x(FX, FX, FX, FX);
    gl_enable(GL_TEXTURE_2D);
}
#endif

#if defined(A4_ABMARK) && !defined(A4_ABFRAME)
/* The A/B mark: a green square in the top-right corner, written into the game's surface at
 * the present, after the frame's HUD, so the owner can say which half of the A/B a report is
 * about. Rounds 28 and 31 pushed a 4x4 quad at (0,0) with the 3D instead; the HUD, drawn
 * after the composite, covered three of its four columns and the phone showed a strip one
 * pixel wide (the owner, round 31: "around 1x3 pixels on the top left"; the bench's r31cm
 * screenshot, measured: 3 x 11 window pixels = 1 x 4 game pixels left green). Owner: a
 * proper square, 4x4, top right. Round 32, owner: "please make the green box bigger (16x16
 * maybe?)" -- A4_MARK_W 16. */
#ifndef A4_MARK_W
#define A4_MARK_W 16
#endif
static void mark_draw(void)
{
#ifdef A4_ABCYCLE10
    if (!(A4_PERF[PF_MODE] & AB_HSPEC)) return;     /* round 31: the half-step frames on */
#elif defined(A4_MESH)
    if (!MESH_ON()) return;                         /* round 28: a list frame */
#endif
#if !defined(A4_DUALCAP) && !defined(A4_WINDOW)
    uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
    if (!bb) return;
    for (int y = 0; y < A4_MARK_W; y++) {
        volatile uint16_t *row = (volatile uint16_t *)bb + y * FB_STRIDE;
        for (int x = VP_W - A4_MARK_W; x < VP_W; x++) row[x] = (uint16_t)0x07E0;
    }
#endif
}
#endif

#ifdef A4_SLOWREC
/* Round 34 (owner: "the crashes and takedowns are still sluggish"; round 33's speculation is
 * 6 ms at most and the logic small, so the time is in the frame): the race's 16 slowest frames,
 * each split by phase, and the last 8 frames in which list triangles went undrawn (a candidate
 * for the owner's empty frame). At each 3D present, the phase counters' growth since the last
 * one. 0x455800: [0] 'SLW1', [1] frames seen, [2] the last present's tick, [3..15] the counters
 * then; 0x455880: 16 slowest; 0x455C80: 8 lossy (a ring, [3] its next slot). An entry: frame ms,
 * 3D, hook, composite, 2D, present, logic, speculation, the render call, its part before the
 * first triangle, the frame's triangles, list triangles drawn, list triangles lost (texture
 * failures, and a list never drawn by the present), mode (low 16) | never drawn (10 bits) <<
 * 16 | stale lists drawn (6 bits) << 26, frame number, the previous 3D frame's triangles.
 * Round 36 (the owner's empty frame, "almost always going up the hill before the pavement
 * surrounded by cones", not reproduced on the bench, screenshots every 0.25 s through it):
 * the second ring also takes a frame with half the triangles of the 3D frame before it or
 * fewer (from more than 600), [18] counts them. */
#define A4_GL_SLOW 0x00455800u
_Static_assert(A4_GL_SLOW >= 0x00455000u + (16u * 25u + 20u + 1u) * 4u, "the slow frames over the bitmaps");
_Static_assert(A4_GL_SLOW + 0x680u <= 0x00460000u, "the slow frames past 0x460000");
static uint32_t slow_d(volatile uint32_t *was, uint32_t now) { uint32_t d = now >= *was ? now - *was : now; *was = now; return d; }
static void slow_rec(uint32_t had)
{
    volatile uint32_t *S = (volatile uint32_t *)A4_GL_SLOW, *pf = A4_PERF;
    uint32_t now = a4_ntick();
    if (S[0] != 0x31574C53u) { for (uint32_t i = 0; i < 0x680u / 4u; i++) S[i] = 0; S[0] = 0x31574C53u; S[2] = now; return; }
    uint32_t e[16];
    e[0] = now - S[2]; S[2] = now;
    e[1] = slow_d(S + 3, pf[PF_T3D]);   e[2] = slow_d(S + 4, pf[PF_HOOK]);  e[3] = slow_d(S + 5, pf[PF_TFLUSH]);
    e[4] = slow_d(S + 6, pf[PF_T2D]);   e[5] = slow_d(S + 7, pf[PF_TPRES]);
#ifdef A4_STEPTIME
    e[6] = slow_d(S + 8, pf[PF_TLOGIC]); e[7] = slow_d(S + 9, pf[PF_TSPEC]);
    e[8] = slow_d(S + 10, STEPB[28]);   e[9] = slow_d(S + 11, STEPB[29]);
#else
    e[6] = e[7] = e[8] = e[9] = 0;
#endif
    e[10] = had;
#ifdef A4_MESH
    e[11] = slow_d(S + 12, pf[PF_MESH]); e[12] = slow_d(S + 13, pf[PF_MLOST]);
#else
    e[11] = e[12] = 0;
#endif
    e[13] = pf[PF_MODE] & 0xFFFFu;
#ifdef A4_MESH
    {   volatile struct mesh *m = MESH;
        uint32_t nd = (m->frame == ((volatile struct glr *)A4_GL_SCRATCH)->frames && !m->drawn) ? m->n : 0u;
        uint32_t st = slow_d(S + 16, m->stale);
        e[13] |= (nd > 0x3FFu ? 0x3FFu : nd) << 16 | (st > 63u ? 63u : st) << 26;   /* never drawn | stale lists */
        e[12] += nd; S[13] += nd;   /* a4_gl_frame adds nd to PF_MLOST after this: not the next frame's */
    }
#endif
    e[14] = ((volatile struct glr *)A4_GL_SCRATCH)->frames;
    e[15] = S[17];                                  /* round 36: the previous 3D frame's triangles */
    S[1]++;
    if (!had) return;
    uint32_t drop = S[17] > 600u && had * 2u < S[17];   /* round 36: half the triangles of the frame before or fewer */
    S[17] = had;
    volatile uint32_t *R = S + 32;                  /* the 16 slowest: replace the quickest */
    uint32_t lo = 0;
    for (uint32_t i = 1; i < 16u; i++) if (R[i * 16] < R[lo * 16]) lo = i;
    if (e[0] > R[lo * 16]) for (uint32_t k = 0; k < 16u; k++) R[lo * 16 + k] = e[k];
    if (drop) S[18]++;                              /* drop frames (total) */
    uint32_t gdrop = 0;
#ifdef A4_GPUOBJ
    {   /* round 71: the GPU's scenery is not in the frame's triangles -- a frame whose objects were taken and never
         * drawn, or whose objects fell to under half of the 3D frame before's (from over 16), is recorded too */
        const volatile struct gstate *go = GOBJ;
        volatile struct glr *gs = (volatile struct glr *)A4_GL_SCRATCH;
        const uint32_t on = go->magic == GOBJ_MAGIC && go->frame == gs->frames ? go->n : 0u;
        gdrop = (on && !go->drawn) || (gs->gobjprev > 16u && on * 2u < gs->gobjprev);
#ifdef A4_GDROPMARK
        /* bench (round 71, "the scenery keeps disappearing"): a frame whose objects fell is marked on screen -- a
         * magenta 16 x 16 square at the top middle for this present and the next three -- so a video finds it */
        if (gdrop) *(volatile uint32_t *)0x00454140u = 4u;
#endif
        gs->gobjprev = on;
    }
#endif
    if (e[12] || drop || gdrop) {                   /* list triangles lost, or a sudden drop in triangles (or objects) */
        volatile uint32_t *L = S + 32 + 256;
        uint32_t j = S[15] & 7u; S[15]++;
        for (uint32_t k = 0; k < 16u; k++) L[j * 16 + k] = e[k];
        ((volatile struct glr *)A4_GL_SCRATCH)->droprec = j + 1u;   /* A4_DROPHOLD adds its verdict */
    }
}
#endif

/* Present detour (once per frame): draw the frame's captured primitives on the
 * GPU, then start the next frame. Returns 1 when the GPU presented the frame
 * itself (A4_WINDOW), so the detour skips the game's own present -- the 565 ->
 * 32-bit convert into the hardware bitmap that would paint over the window. */

#ifdef A4_RBPROBE
/* Route B's probe, second form (round 56; MBX.md, phone round 55). The runtime presents by DSA: the framework's
 * post (+606 -> +6B4, ngibackbuffer +3178) converts the 565 frame into the screen's own memory and Updates the
 * DSA's region. DoPresent (+1CE, where a4_gl_frame runs) is NOT a present: it is the runtime's yield (runtime
 * +16BC: RTimer::After(ms) and the active scheduler run until it fires) -- the only place the race loop lets
 * the window server's events (the keys, the pause menu) through. Round 55's probe skipped it while it owned the
 * screen and the keys queued until the runtime had it back. This one never changes whether DoPresent's call is
 * made. Per variant (AB_RBVAR, stepped every RB_WINS telemetry windows by A4_ABCYCLE15):
 *   0  the runtime presents, every post timed (white bar, top left, drawn into the frame);
 *   1  each new 3D frame (3D and HUD, as the runtime would convert it) uploaded into a texture of a context of
 *      our own and drawn into an EGL window surface on the runtime's own window (X10 + 0x28), swap interval 1,
 *      a red bar over it, swapped; the framework's posts skipped while we own the screen;
 *   2  as 1 at swap interval 0 (libGLES_CM 133 = libimgegl 32, clamped by the config's EGL_MIN/MAX_SWAP_
 *      INTERVAL, which are recorded), a blue bar;
 *   3  the runtime presents, but a post with no new frame since the last post made is skipped while a race is
 *      running (3D within RB_IDLE_MS) -- the game posts every loop iteration, several times a render (yellow).
 * The screen is given back after RB_IDLE_MS with no 3D (a menu), at a variant change, at a 3D frame drawn to
 * another target (the garage) and when a swap fails. X10 is checked before its window is used (bb as
 * cvt_install checks it; X10's vtable at ngibackbuffer +23C3C, the observer vtable 0x28 after it, two of its
 * entries and their code hashed) and a failed check refuses the probe for the session (state = the step).
 * A4_RBCHECK (bench): the frame's hash at each skipped post against the one on the screen (the last upload, or
 * the last post made). Telemetry: RBP below ('RBP2'), per variant, in every capture (a4_tel.c). Probe builds
 * only: not a candidate. */
#if !defined(A4_TEL) || !defined(A4_DROPHOLD) || !defined(A4_ABCYCLE15) || defined(A4_WINDOW)
#error "A4_RBPROBE needs A4_TEL (its record), A4_DROPHOLD (the framework's post) and A4_ABCYCLE15 (its variants), not A4_WINDOW"
#endif
#ifndef GL_TRIANGLE_STRIP
#define GL_TRIANGLE_STRIP 0x0005
#endif
#ifndef EGL_WINDOW_BIT                  /* (A4_WINDOW's, defined only there) */
#define EGL_WINDOW_BIT 0x0004
#define EGL_BUFFER_SIZE 0x3020
#define EGL_ALPHA_SIZE 0x3021
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#define EGL_MIN_SWAP_INTERVAL 0x303B
#define EGL_MAX_SWAP_INTERVAL 0x303C
#define RB_MAGIC 0x32504252u       /* 'RBP2' */
#define RB_VAR(m) (((m) >> 18) & 3u)
#define RB_IDLE_MS 400u            /* no 3D frame for this long: a menu (the screen given back; v3 posts everything) */
#define RB_VT_OFF 0x23C3Cu         /* X10's vtable in ngibackbuffer's text */
#define RB_STOP_OFF 0x597Cu        /* [7] and [6]: checked as the runtime's (hashed), not called */
#define RB_RESTART_OFF 0x567Cu
#define RB_STOP_HASH 0x98EED16Du   /* 25 words from +597C */
#define RB_RESTART_HASH 0xCF0BA489u /* 64 words from +567C */
struct rbv {                       /* one variant's totals */
    uint32_t egl, swfail, swt, swmax;      /* frames swapped through EGL, swaps failed, ticks in draw + swap, the longest */
    uint32_t upt, upmax, mct, rt;          /* ticks uploading, the longest; ticks in the two make-currents; new frames the runtime posted */
    uint32_t fwskip, take, give, n3d;      /* framework posts skipped; screen taken, given back; presents with 3D */
    uint32_t posts, postt, postmax, siok;  /* framework posts made, their ticks, the longest; swap intervals set */
    uint32_t sifail, chkeq, chkne, ccflip; /* swap intervals refused; skipped posts whose frame was / was not the one shown (A4_RBCHECK); [X10+0xCC] changes */
    uint32_t cc0, idlegive, pad0, pad1;    /* owned frames with the runtime's DSA off; screen given back for no 3D */
};
struct rbp {
    uint32_t magic, state, why, var;       /* 'RBP2'; 0 untried, 1 up, 2+ refused at that step; the detail; the variant applied */
    uint32_t disp, pbuf, ctx, wcfg;        /* the frame's own EGL objects (bring-up); our window config */
    uint32_t wctx, wsurf, wtex, x10;       /* our context, window surface, texture; the runtime's X10 */
    uint32_t base, owns, newframe, sicur;  /* ngibackbuffer's text; we own the screen; a new frame not yet posted; interval set (~0 none) */
    uint32_t lastcc, minsi, maxsi, mcerr;  /* [X10+0xCC] last seen; the config's swap interval range; make-currents failed */
    uint32_t attrerr, ncfg, last3d, postt0;/* config attributes refused; configs matched; when the last 3D frame came; a post's start */
    uint32_t posthash, uphash;             /* A4_RBCHECK: the frame at the last post made, at the last upload */
    uint32_t lpn, lpheld, lpfire, pad[3];  /* A4_LONGPRESS: long-press drops counted, held back, run out (the N-Gage application) */
    struct rbv v[4];
};
#define RBP ((volatile struct rbp *)0x00412A00u)
_Static_assert(sizeof(struct rbp) <= 0x200u, "the probe's record past A4_PERF (0x412C00)");

static int  rb_window_surface(int d, uint32_t c, void *win, const int *a){ return ((int(*)(int,uint32_t,void*,const int*))F(30))(d, c, win, a); }
static int  rb_swap(int d, int sf){ return ((int(*)(int,int))F(31))(d, sf); }
static int  rb_swap_interval(int d, int i){ return ((int(*)(int,int))F(44))(d, i); }               /* ord 133 */
static int  rb_config_attrib(int d, uint32_t c, int a, int *v){ return ((int(*)(int,uint32_t,int,int*))F(45))(d, c, a, v); }   /* ord 9 */

void a4_rb_note(int disp, int pbuf, int ctx)
{
    volatile struct rbp *r = RBP;
    if (r->magic != RB_MAGIC) {
        for (uint32_t i = 0; i < sizeof(struct rbp) / 4u; i++) ((volatile uint32_t *)r)[i] = 0;
        r->magic = RB_MAGIC; r->sicur = ~0u; r->minsi = ~0u; r->maxsi = ~0u;
    }
    r->disp = (uint32_t)disp; r->pbuf = (uint32_t)pbuf; r->ctx = (uint32_t)ctx;
}

static uint32_t rb_hash(uint32_t a, uint32_t n)
{
    const uint32_t *w = (const uint32_t *)(uintptr_t)a; uint32_t h = 0;
    for (uint32_t i = 0; i < n; i++) h = ((h << 5) | (h >> 27)) ^ w[i];
    return h;
}

static int rb_refuse(uint32_t step, uint32_t why) { RBP->state = step; RBP->why = why; return 0; }

/* This frame's buffer is the screen's (the garage renders elsewhere: then not now, not a refusal), and the
 * runtime is the one this probe knows. */
static int rb_x10(void)
{
    volatile struct rbp *r = RBP;
    const uint32_t buf = *(volatile uint32_t *)A4_GL_BB;
    if (!buf || (buf & 3u) || (buf & 0xFFFu) < 0xC0u) return 0;
    const uint32_t *bb = (const uint32_t *)(uintptr_t)(buf - 0xC0u);
    if (bb[8] != buf || bb[9] != 320u || bb[10] != 240u) return 0;
    if (r->x10) return bb[4] == r->x10 ? 1 : rb_refuse(9, bb[4]);
    const uint32_t x = bb[4];
    if (!x || (x & 3u)) return rb_refuse(3, x);
    const uint32_t *X = (const uint32_t *)(uintptr_t)x;
    const uint32_t vt = X[0], base = vt - RB_VT_OFF;
    if (!vt || (vt & 3u)) return rb_refuse(4, vt);
    if (X[0x1C / 4] != vt + 0x28u) return rb_refuse(5, X[0x1C / 4]);
    const uint32_t *v = (const uint32_t *)(uintptr_t)vt;
    if (v[6] != base + RB_RESTART_OFF || v[7] != base + RB_STOP_OFF) return rb_refuse(6, v[7]);
    uint32_t h;
    if ((h = rb_hash(base + RB_STOP_OFF, 25u)) != RB_STOP_HASH) return rb_refuse(7, h);
    if ((h = rb_hash(base + RB_RESTART_OFF, 64u)) != RB_RESTART_HASH) return rb_refuse(8, h);
    r->x10 = x; r->base = base;
    return 1;
}

/* Once: an opaque 565 window config (the N95 dithers a window with alpha, round 1), its swap interval range,
 * a context of our own on it, the window surface on the runtime's RWindow, one 512x256 565 texture. */
static int rb_up(void)
{
    volatile struct rbp *r = RBP;
    const int d = (int)r->disp;
    int ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5,
                 EGL_ALPHA_SIZE, 0, EGL_BUFFER_SIZE, 16, EGL_NONE };
    uint32_t cfg = 0; int n = 0;
    if (!d || !r->pbuf || !r->ctx) return rb_refuse(10, 0);
    if (!egl_choose_config(d, ca, &cfg, 1, &n) || n < 1) return rb_refuse(11, (uint32_t)n);
    r->wcfg = cfg; r->ncfg = (uint32_t)n;
    {   int lo = -1, hi = -1;
        if (rb_config_attrib(d, cfg, EGL_MIN_SWAP_INTERVAL, &lo)) r->minsi = (uint32_t)lo; else r->attrerr++;
        if (rb_config_attrib(d, cfg, EGL_MAX_SWAP_INTERVAL, &hi)) r->maxsi = (uint32_t)hi; else r->attrerr++; }
    const int wctx = egl_context(d, cfg, 0, 0);
    if (!wctx) return rb_refuse(12, 0);
    const int ws = rb_window_surface(d, cfg, (void *)(uintptr_t)(r->x10 + 0x28u), 0);
    if (!ws) return rb_refuse(13, 0);
    r->wctx = (uint32_t)wctx; r->wsurf = (uint32_t)ws;
    lz_flush();                                   /* the frame context's pending state, applied there */
    if (!egl_make_current(d, ws, ws, wctx)) { egl_make_current(d, (int)r->pbuf, (int)r->pbuf, (int)r->ctx); return rb_refuse(14, 0); }
    gl_viewport(0, 0, VP_W, VP_H);
    gl_matrixmode(GL_PROJECTION); gl_loadidentity();
    gl_orthox(0, VP_W * FX, VP_H * FX, 0, -FX, FX);
    gl_matrixmode(GL_MODELVIEW); gl_loadidentity();
    gl_enable_now(GL_TEXTURE_2D);
    gl_texenvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    gl_enableclient(GL_VERTEX_ARRAY);
    gl_enableclient(GL_TEXTURE_COORD_ARRAY);
    uint32_t t = 0;
    gl_gentex(1, &t);
    gl_bindtex(GL_TEXTURE_2D, t);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_texparamx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_teximage(GL_TEXTURE_2D, 0, GL_RGB, 512, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 0);
    r->wtex = t;
    const uint32_t e = gl_geterror();
    egl_make_current(d, (int)r->pbuf, (int)r->pbuf, (int)r->ctx);
    if (e) return rb_refuse(15, e);
    r->state = 1;
    return 1;
}

static void rb_give(volatile struct rbp *r)
{
    if (!r->owns) return;
    r->owns = 0; r->v[r->var].give++;
}

/* The finished frame (3D and HUD, as the runtime would convert it) through the window surface. */
static int rb_present(volatile struct rbp *r, volatile struct rbv *v)
{
    const int d = (int)r->disp, ws = (int)r->wsurf;
    const uint32_t buf = *(volatile uint32_t *)A4_GL_BB;
    static const int16_t q[8] = { 0, 0, VP_W, 0, 0, VP_H, VP_W, VP_H };
    static const int32_t tc[8] = { 0, 0, (VP_W << 16) / 512, 0, 0, (VP_H << 16) / 256, (VP_W << 16) / 512, (VP_H << 16) / 256 };
    static const int16_t bar[8] = { 0, 0, 48, 0, 0, 6, 48, 6 };
    const uint32_t t0 = a4_ntick();
    lz_flush();
    if (!egl_make_current(d, ws, ws, (int)r->wctx)) { r->mcerr++; return 0; }
    {   const uint32_t want = r->var == 2u ? 0u : 1u;   /* the interval belongs to the surface: set while it is current */
        if (r->sicur != want) { if (rb_swap_interval(d, (int)want)) v->siok++; else v->sifail++; r->sicur = want; } }
    const uint32_t t1 = a4_ntick();
    gl_texsubimage(GL_TEXTURE_2D, 0, 0, 0, VP_W, VP_H, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, (const void *)(uintptr_t)buf);
    const uint32_t t2 = a4_ntick();
#ifdef A4_RBCHECK
    r->uphash = rb_hash(buf, VP_W * VP_H / 2u);
#endif
    gl_vertexptr(2, GL_SHORT, 0, q);
    gl_texcoordptr(2, GL_FIXED, 0, tc);
    gl_drawarrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_disable_now(GL_TEXTURE_2D);
    if (r->var == 2u) gl_color4x(0, 0, FX, FX); else gl_color4x(FX, 0, 0, FX);
    gl_vertexptr(2, GL_SHORT, 0, bar);
    gl_drawarrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_color4x(FX, FX, FX, FX);
    gl_enable_now(GL_TEXTURE_2D);
    const uint32_t t2b = a4_ntick();
    const int ok = rb_swap(d, ws);
    const uint32_t t3 = a4_ntick();
    egl_make_current(d, (int)r->pbuf, (int)r->pbuf, (int)r->ctx);
    const uint32_t t4 = a4_ntick();
    (void)t2b;
    v->upt += t2 - t1; if (t2 - t1 > v->upmax) v->upmax = t2 - t1;
    v->swt += t3 - t2; if (t3 - t2 > v->swmax) v->swmax = t3 - t2;
    v->mct += (t1 - t0) + (t4 - t3);
    if (!ok) { v->swfail++; return 0; }
    v->egl++;
    return 1;
}

/* At every DoPresent, after the existing decisions. Never changes them: DoPresent's call (the yield) is made or
 * not exactly as without the probe. */
static int rb_frame(uint32_t had, int presented)
{
    volatile struct rbp *r = RBP;
    if (r->magic != RB_MAGIC) return presented;
    const uint32_t want = RB_VAR(A4_PERF[PF_MODE]);
    if (want != r->var) { rb_give(r); r->var = want; }
    volatile struct rbv *v = &r->v[r->var];
    const uint32_t now = a4_ntick();
    if (had) { v->n3d++; r->last3d = now; }
    if (r->x10) {                                  /* the runtime's DSA as this present finds it */
        const uint32_t cc = ((const uint32_t *)(uintptr_t)r->x10)[0xCC / 4] != 0;
        if (cc != r->lastcc) { v->ccflip++; r->lastcc = cc; }
        if (r->owns && !cc) v->cc0++;
    }
    if (presented) return presented;               /* held, or a re-present skipped: this frame does not go out */
    if ((r->var == 1u || r->var == 2u) && r->state < 2u) {
        if (had) {
            if (!rb_x10()) { rb_give(r); goto runtime; }   /* 3D to another target (the garage), or refused */
            if (!r->owns) {
                if (r->state == 0u && !rb_up()) goto runtime;
                r->owns = 1; v->take++;
            }
            if (rb_present(r, v)) return presented;
            rb_give(r);                            /* a failed swap: the runtime's again */
            goto runtime;
        }
        if (r->owns && now - r->last3d > RB_IDLE_MS) { rb_give(r); v->idlegive++; }   /* a menu */
        return presented;
    }
runtime:
    if (had) {                                     /* the runtime will post a new frame: a white (yellow in v3) bar */
        v->rt++; r->newframe = 1;
        const uint32_t buf = *(volatile uint32_t *)A4_GL_BB;
        const uint16_t c = r->var == 3u ? 0xFFE0u : 0xFFFFu;
        if (buf) for (int y = 0; y < 6; y++) {
            volatile uint16_t *row = (volatile uint16_t *)(uintptr_t)buf + y * FB_STRIDE;
            for (int x = 0; x < 48; x++) row[x] = c;
        }
    }
    return presented;
}

/* a4_fw_hold, for every framework post: 1 skips it. While we own the screen (v1, v2) every post is skipped (the
 * EGL frame is what shows); in v3 one with no new frame since the last post made, while a race runs. */
static int rb_post(void)
{
    volatile struct rbp *r = RBP;
    if (r->magic != RB_MAGIC) return 0;
    volatile struct rbv *v = &r->v[r->var];
    int skip = 0;
    if (r->owns) skip = 1;
    else if (r->var == 3u) {
        if (r->newframe) r->newframe = 0;
        else if (a4_ntick() - r->last3d <= RB_IDLE_MS) skip = 2;
    }
#ifdef A4_RBCHECK
    {   const uint32_t buf = *(volatile uint32_t *)A4_GL_BB;
        if (buf && !(buf & 3u)) {
            const uint32_t h = rb_hash(buf, VP_W * VP_H / 2u);
            if (skip == 1) { if (h == r->uphash) v->chkeq++; else v->chkne++; }
            else if (skip == 2) { if (h == r->posthash) v->chkeq++; else v->chkne++; }
            else r->posthash = h;
        } }
#endif
    if (skip) { v->fwskip++; return 1; }
    r->postt0 = a4_ntick();
    return 0;
}

/* a4_fwpost_tramp, after a post it made: its time. Returns its argument (the post's result, unread). */
uint32_t a4_fw_done(uint32_t ret)
{
    volatile struct rbp *r = RBP;
    if (r->magic == RB_MAGIC) {
        volatile struct rbv *v = &r->v[r->var];
        const uint32_t dt = a4_ntick() - r->postt0;
        v->posts++; v->postt += dt; if (dt > v->postmax) v->postmax = dt;
    }
    return ret;
}
#endif
#ifdef A4_LONGPRESS
/* round 56: the pause key's long press. The key-down handler (+1326) arms a count of 24 at [r6+0xE94] for the
 * left softkey (the game's key bit 0x1000) and the key-up handler (+13A8) disarms it (-1); the race state's
 * update (+9A46 for state 12, racing; +9A7E for state 25) drops it by one each race-loop iteration and, when it
 * runs out, sets the request (+9A60) that the loop turns into the N-Gage application (+AA2: the game services'
 * event 0, PlayServer 0x400003). So a long press is 25 iterations, not a time: about 0.3 s on the N95 when every
 * iteration posts a frame (round 55's runtime windows: 3,577 posts in ~45 s), but an iteration whose post is
 * skipped (route B: we own the screen, or a re-post dropped) costs a few ms, and a tap became a long press -- the
 * bench, round 56: a pause key tapped in an EGL stretch opened the N-Gage application in about half the runs.
 * a4_lp_tramp (a4_tramp.s, at the two drops +9A4C and +9A84) asks here whether this iteration's drop counts:
 * at most one per A4_LP_MS, which is the runtime's own iteration, so the press keeps its stock length. */
#ifndef A4_LP_MS
#define A4_LP_MS 12u
#endif
uint32_t a4_lp_count(uint32_t cnt)
{
    volatile struct glr *g = (volatile struct glr *)A4_GL_SCRATCH;
    const uint32_t now = a4_ntick();
    const uint32_t counts = now - g->lpt >= A4_LP_MS;
    if (counts) g->lpt = now;
#ifdef A4_RBPROBE
    if (RBP->magic == RB_MAGIC) {
        if (!counts) RBP->lpheld++;
        else { RBP->lpn++; if (cnt == 0u) RBP->lpfire++; }
    }
#else
    (void)cnt;
#endif
    return counts;
}
#endif
#ifdef A4_DROPHOLD
/* round 37: called when a frame is held back -- a fixed block entry for the bench's
 * EKA2L1_PCTRACE_DUMPAT (its address: A4_PRINTSYMS=a4_drop_mark at build time) */
__attribute__((noinline)) void a4_drop_mark(uint32_t had, uint32_t prev)
{
    __asm__ volatile("" : : "r"(had), "r"(prev) : "memory");
}

/* round 37: how long a hold may last, in a4_ntick() ticks (1 ms on the N95): until a
 * render brings a frame of its own, at most this long. The empty render is quick (15-19
 * ms against ~70), so the race loop comes round before the next half-step is due and
 * iterates with no render, and a held present skips the present's pacing: r37i's
 * count-bounded hold (8) ran out within one 56 ms post interval and the frame went out. */
#define DROPHOLD_TICKS 250u
static int hold_live(void)
{
    if (!A4_PERF[PF_HOLDCALL]) return 0;
    if (a4_ntick() - A4_PERF[PF_HOLDT] < DROPHOLD_TICKS) return 1;
    A4_PERF[PF_HOLDCALL] = 0;
    A4_PERF[PF_PREVHAD] = 0;   /* timed out: the hold is over for good (r38m: without this the
                                * next sparse render began a fresh hold, again and again) */
    return 0;
}

/* round 37: a4_fwpost_tramp (a4_tramp.s, at the framework's post +6B2) asks whether a
 * frame is held: 1 skips the framework's post. The bench's trace at a held frame:
 * DoPresent's present skipped, then the framework routine +606 posted the back buffer
 * itself (+6AC/+6B4), and again after the next present that brought no render -- so the
 * held frame reached the screen twice anyway. */
int a4_fw_hold(void)
{
    if (hold_live()) {
        A4_PERF[PF_FWHELD]++;
#ifdef A4_RBPROBE
        if (RBP->magic == RB_MAGIC) RBP->v[RBP->var].fwskip++;
#endif
        return 1;
    }
#ifdef A4_RBPROBE
    return rb_post();
#elif defined(A4_IDLECEN)
    IDL->pc0 = IDL->cnt; IDL->pt0 = a4_ntick();
    return 0;
#elif defined(A4_RESTTIME)
    crk_get()[61] = a4_ntick();                     /* round 88: the post's start (a4_fw_done) */
    return 0;
#else
    return 0;
#endif
}
#if defined(A4_RESTTIME) && !defined(A4_IDLECEN) && !defined(A4_RBPROBE)
/* Round 88 (phone r87a: ~8.5 ms a render outside every timer): a4_fwpost_tramp, after a post it made -- CRK1 [12] the
 * framework's posts' ticks (the lock, our convert, the unlock's CFbsScreenDevice::Update and pacing timer), [13] posts */
uint32_t a4_fw_done(uint32_t ret)
{
    volatile uint32_t *C = crk_get();
    C[12] += a4_ntick() - C[61]; C[13]++;
    return ret;
}
#endif
#ifdef A4_IDLECEN
/* a4_fwpost_tramp, after a post it made (round 57: the census's span; round 56's probe has its own) */
uint32_t a4_fw_done(uint32_t ret)
{
    if (IDL_LIVE()) { volatile struct idl *I = IDL; I->poc += I->cnt - I->pc0; I->poms += a4_ntick() - I->pt0; I->pon++; }
    return ret;
}
#endif
#endif
#ifdef A4_FRAMEMARK
/* round 37, bench only (needs A4_DROPHOLD): called for every present that brought 3D or
 * goes out, for EKA2L1_PCTRACE_REGS -- r0 = the 3D triangles since the last present, r1 =
 * the 3D frame's before, r2 = the present count, r3 = 1 when the present is not made */
__attribute__((noinline)) void a4_frame_mark(uint32_t had, uint32_t prev, uint32_t frames, uint32_t skipped)
{
    __asm__ volatile("" : : "r"(had), "r"(prev), "r"(frames), "r"(skipped) : "memory");
}
/* round 41, bench only: called just before a present that is made, r0 = the real time
 * (a4_ntick, 1 ms) -- when the player sees the frame, not when its render began */
__attribute__((noinline)) void a4_present_mark(uint32_t t)
{
    __asm__ volatile("" : : "r"(t) : "memory");
}
#endif

int a4_gl_frame(uint32_t fps)
{
    (void)fps;
#ifdef A4_PROF2D
    a4_pg_off();                                        /* bench (round 88): the 2D phase's gate closed at the present */
#endif
    volatile uint32_t *iat = a4_gl_iat_ptr();
    if (iat[0] < 0x10000u) return 0;
    volatile struct glr *s = (volatile struct glr *)A4_GL_SCRATCH;
    if (s->up != A4_GL_MAGIC) return 0;
    uint32_t had = s->prims;
#ifdef A4_PRESENTDIAG
    /* choppy/wobble diagnosis: count presents that carried new geometry vs presents
     * with none (a re-present of the same world). depthcfg/pixmapcap are unused in
     * the blit build; read them back via MEMSNAP (g[9]=empty, g[10]=real). */
    if (had) s->pixmapcap++; else s->depthcfg++;
#endif
#ifdef A4_LRCAP
    /* histogram the DoPresent caller (stashed at 0x400840 by a4_fps_tramp) split by
     * whether 3D geometry was drawn this frame (had). Table at 0x400A00:
     * [0]=n, then n entries of (caller, real_count, empty_count). MEMSNAP reads it. */
    {
        uint32_t caller = *(volatile uint32_t *)0x00400840u;
        volatile uint32_t *tab = (volatile uint32_t *)0x00400A00u;
        uint32_t n = tab[0], i;
        for (i = 0; i < n; i++) if (tab[1 + i*3] == caller) break;
        if (i == n && n < 40u) { tab[1 + i*3] = caller; tab[1 + i*3 + 1] = 0; tab[1 + i*3 + 2] = 0; tab[0] = n + 1; }
        if (i < 40u) { if (had) tab[1 + i*3 + 1]++; else tab[1 + i*3 + 2]++; }
    }
#endif
    if (A4_PERF[PF_FLAGS] & PFF_2D) A4_PERF[PF_T2D] += a4_ntick() - A4_PERF[PF_MFLEND];
#if defined(A4_PX6) && !defined(A4_PX6_NOCVT)
    if (had) cvt_install();                             /* the runtime's convert, ours from now on: only in a
                                                         * frame that drew 3D, whose first triangle set
                                                         * A4_GL_BB -- a 2D present after the garage would read
                                                         * the page of a buffer the game may have freed */
#endif
    a4_gl_flush();                                      /* draw this frame on the GPU */
#ifdef A4_FLUSHPROBE
    {   fp_ev(6u, 0u);
        volatile uint32_t *U = (volatile uint32_t *)A4_GL_CUT, *b = FPB;
        const uint32_t n = b[0] < 255u ? b[0] : 255u;
        if (n > 4u) {                               /* a frame with something in it: kept for the telemetry */
            U[0] = 0x31545543u; U[1] = n;
            for (uint32_t k = 0; k < n && k < 380u; k++) U[2u + k] = b[1u + k];
        }
        b[0] = 0;
    }
#endif
    A4_PERF[PF_FLAGS] &= ~PFF_2D;                       /* a composite inside it has no 2D after */
#if defined(A4_ABMARK) && !defined(A4_ABFRAME)
    if (had) mark_draw();                               /* after the flush's composite and the HUD */
#endif
#ifdef A4_SLOWREC
    slow_rec(had);
#endif
#ifdef A4_GDROPMARK
    {   volatile uint32_t *gm = (volatile uint32_t *)0x00454140u;
        const uint32_t bb = *(volatile uint32_t *)A4_GL_BB;
        if (*gm && *gm <= 4u && bb && had) {
            for (int y = 2; y < 18; y++) {
                volatile uint16_t *row = (volatile uint16_t *)bb + y * FB_STRIDE;
                for (int x = VP_W / 2 - 8; x < VP_W / 2 + 8; x++) row[x] = (uint16_t)0xF81Fu;
            }
            (*gm)--;
        }
    }
#endif
    int presented = 0;
#ifdef A4_WINDOW
    if (s->surf) {
        void *appsess = (void *)s->appsess, *win = (void *)A4_WS_OBJ;
        /* The present hook fires more than once a game frame (the runtime's
         * cadence, ~1.5x in the profile), so a hook with no primitives is not a
         * 2D frame; only a run of them is (a menu). While our window is up the
         * game's present is skipped every time, or a software frame reaches
         * the panel between two of ours. */
        if (had) {                                      /* a 3D frame: the GPU presents */
            s->idle2d = 0;
            if (!s->wvis) { rw_setvisible(win, 1); ws_flush(appsess); s->wvis = 1; }
            bar_draw(fps);
            egl_swap((int)s->disp, (int)s->surf);
        } else if (++s->idle2d > 30u && s->wvis) {       /* 2D for a while (menu): the game presents */
            rw_setvisible(win, 0); ws_flush(appsess); s->wvis = 0;
        }
        presented = (int)s->wvis;
    }
#else
    (void)had;
#endif
#ifdef A4_SKIPREPRES
    /* The race loop (+808) presents three times an iteration: +950 and +97E re-post the
     * previous frame, +9A6 the new one (MBX.md, the lr-capture). Each present call stretches
     * to a fixed period (round 16's timers: the frame pinned at 85.0 ms, the slack inside the
     * present calls), so the two re-posts cap the render rate. Skipped here -- the screen
     * already shows that frame -- and only from those two sites: menus present from
     * elsewhere. DoPresent's caller return is stashed at 0x400840 by a4_fps_tramp. */
    {   extern const int32_t a4_rep1, a4_rep2;
        uint32_t caller = *(volatile uint32_t *)0x00400840u;
        uint32_t r1 = (uint32_t)(uintptr_t)&a4_rep1 + (uint32_t)a4_rep1;
        uint32_t r2 = (uint32_t)(uintptr_t)&a4_rep2 + (uint32_t)a4_rep2;
        if ((A4_PERF[PF_MODE] & AB_SKIPREP) && (caller == r1 || caller == r2)) { presented = 1; A4_PERF[PF_SKIPPED]++; }
#ifdef A4_FRAMEMARK
        uint32_t frame_prev0 = A4_PERF[PF_PREVHAD];
#endif
#ifdef A4_DROPHOLD
        /* round 37: the empty frame (the owner's photo 7; the bench's posts 1205-1206 of
         * glpd): on the LA hill one render in about two laps draws the car, the road and the
         * backdrop and none of the terrain -- 2 to 78 triangles against 1,300 to 1,700 in
         * the frames either side, the game's own render call short (15-19 ms, its part
         * before the first triangle 2-4 ms), with the speculation on and off alike. Its
         * cause is NOT found: the theory is the game's own visibility failing for a camera
         * inside a narrow stretch (under one frame's travel: never two empty renders in a
         * row), which a faster frame rate samples more often; the stock game passed the
         * hill 3 times on the bench without one, which does not exclude it at its rate.
         * Whatever the cause, a real present whose 3D collapsed below a half of the last
         * 3D frame that went out (from over 400), with the camera where it was, is not
         * made: the screen keeps the last frame until a render brings one of its own, at
         * most DROPHOLD_TICKS.
         * The game also presents from the same site with no render since the last present
         * (159 times in r37d's race, a render the half-step skipped), posting the back
         * buffer again -- which still holds the held frame: r37d held it and posted it
         * twice that way (posts 1146-1147). So the presents after a hold that bring no
         * render are held too, from that call site only (a menu presents from elsewhere
         * and is never held), until a render brings a frame of its own -- and with them
         * the framework's own post after each (a4_fw_hold); for at most DROPHOLD_TICKS. */
        if (!presented) {
            uint32_t rendered = s->rendered, camok = s->camok;
            s->rendered = 0; s->camok = 0;
            if (had || rendered) {
                /* a render's present: compared with the last frame that went out (PF_PREVHAD
                 * is not moved by a held one), so a collapse over two renders (r37n: 1,398 ->
                 * 178 -> 68) and a render with no 3D at all (r37m: 0) are held as one; under a
                 * sixth (178 of 1,398 was 0.127; every legitimate cut seen 0.33 or more); and
                 * never longer than DROPHOLD_TICKS from the hold's start, renders included,
                 * so a real cut to a sparse view goes out at most that late */
                uint32_t prev = A4_PERF[PF_PREVHAD], now = a4_ntick();
                uint32_t holding = A4_PERF[PF_HOLDCALL] != 0;
                /* round 38: the ratio alone could not part the empty render from a camera cut
                 * (the phone's last-lap empty render 0.1668, its cuts 0.23 and up; the bench's
                 * crash close-up 148 of 2,250). A cut moves the camera off its place behind
                 * the car; the empty render leaves it there. So: under a quarter, from a race
                 * render whose camera-to-car offset is within 96 units on each axis of the
                 * last frame that went out. */
                uint32_t dev = 0x7FFFu;
                if (rendered && camok) {
                    dev = 0;
                    for (int i = 0; i < 3; i++) { int32_t d = s->camoff[i] - s->goodoff[i]; uint32_t a = (uint32_t)(d < 0 ? -d : d); if (a > dev) dev = a; }
                    if (dev > 0x7FFFu) dev = 0x7FFFu;
                }
                /* round 39: the phone's empty renders drew 146-280 triangles, 0.19-0.30 of the
                 * frame before, over r38's quarter, and Paris's frames before them ~650; the
                 * camera test parts the cuts, so: under a half, from over 400 */
                /* and the last frame shown was the chase camera's: r39m's crash close-up (the
                 * camera ~830 units ahead, looking back) kept its offset within 96 too while its
                 * triangles halved, and was held ~300 ms. Over a whole LA race the chase camera
                 * sat 200-300 units from the car on the ground (4,481 of 4,595 renders) and
                 * 75-175 above it. Another camera view the player picks is not held. */
                /* round 40: the chase camera is the running average of the offset (r39's fixed
                 * 150-350/50-200 came from the bench car and missed the owner's camera) */
                int32_t gd = (int32_t)isqrt64((int64_t)s->goodoff[0] * s->goodoff[0] + (int64_t)s->goodoff[2] * s->goodoff[2]) - s->chaseavg[0] / 16;
                int32_t gy = s->goodoff[1] - s->chaseavg[1] / 16;
                uint32_t chase = s->chaseinit && gd <= 64 && gd >= -64 && gy <= 64 && gy >= -64;
                uint32_t steady = dev <= 96u && chase;
                uint32_t hold = prev > 400u && had * 2u < prev && steady && !(holding && now - A4_PERF[PF_HOLDT] >= DROPHOLD_TICKS);
#ifdef A4_SLOWREC
                if (s->droprec) {   /* the record's drop entry for this frame: lost | camera deviation << 16 | held << 31 */
                    volatile uint32_t *le = (volatile uint32_t *)0x00455800u + 32 + 256 + (s->droprec - 1u) * 16u + 12u;
                    *le = (*le & 0xFFFFu) | dev << 16 | hold << 31;
                    /* round 71 (phone round 70b: "the top half of the screen stopped rendering the scenery and only
                     * the skybox was visible", twice; 5 drop frames that race, 3 not held): what the frame's count
                     * leaves out -- the GPU's scenery and cars draw no table triangles -- and where the camera stood.
                     * Word 7 (the speculation's time, 0 since round 63): the camera's segment (12 bits) | the
                     * objects taken (8) << 12 | drawn << 20 | taken this frame << 21 | the cars taken (5) << 22 |
                     * this frame << 27 | the camera's direction word set << 28 | the engine's substep (2) << 29 |
                     * 1 << 31 (the word holds this) */
                    uint32_t w7 = ((uint32_t)rendered && camok ? (uint32_t)s->chaseavg[2] & 0xFFFu : 0xFFFu) | 0x80000000u;
                    if (rendered && camok) w7 |= ((uint32_t)s->chaseavg[2] >> 12 & 7u) << 28;   /* direction, substep (2) */
#ifdef A4_GPUOBJ
                    {   const volatile struct gstate *go = GOBJ;
                        if (go->magic == GOBJ_MAGIC)
                            w7 |= (go->n > 255u ? 255u : go->n) << 12 | (go->drawn ? 1u : 0u) << 20 | (go->frame == s->frames ? 1u : 0u) << 21; }
#ifdef A4_GPUCAR
                    {   const volatile struct gcstate *gc = GCAR;
                        if (gc->magic == GCAR_MAGIC)
                            w7 |= (gc->n > 31u ? 31u : gc->n) << 22 | (gc->frame == s->frames ? 1u : 0u) << 27; }
#endif
#endif
                    le[7 - 12] = w7;
                }
#endif
                if (hold) {
                    presented = 1; A4_PERF[PF_HELD]++;
                    if (!holding) { A4_PERF[PF_HOLDCALL] = caller; A4_PERF[PF_HOLDT] = now; a4_drop_mark(had, prev); }
                } else {
                    A4_PERF[PF_PREVHAD] = had;
                    A4_PERF[PF_HOLDCALL] = 0;
                    if (rendered && camok) for (int i = 0; i < 3; i++) s->goodoff[i] = s->camoff[i];
                }
            } else if (hold_live()) {
                if (caller == A4_PERF[PF_HOLDCALL]) { presented = 1; A4_PERF[PF_HELD] += 0x10000u; }
                else A4_PERF[PF_HOLDCALL] = 0;
            }
        }
#endif
#ifdef A4_PACE
        if (!presented && HP->pc_on == PACE_MAGIC && HP->pc_t && !HP->pc_p) HP->pc_p = a4_ntick();   /* round 59 */
#endif
#ifdef A4_FRAMEREC
        if (!presented) {   /* round 41: the frame record -- when the last render's frame went out */
            volatile uint32_t *F = (volatile uint32_t *)A4_GL_FREC;
            if (F[0] == 0x31435246u && F[1]) {
                volatile uint32_t *e = F + 4u + ((F[1] - 1u) % FREC_N) * 8u;
                if (!e[1]) e[1] = a4_ntick();
            }
        }
#endif
#ifdef A4_FRAMEMARK
        if (!presented) a4_present_mark(a4_ntick());
        if (had || !presented) {
            a4_frame_mark(had, frame_prev0, s->frames, (uint32_t)presented);
            /* and the present count stamped in the bottom row's first 32 pixels (white = 1),
             * so each post in an EKA2L1_POSTDUMP names its present */
            volatile uint16_t *fb = (volatile uint16_t *)*(volatile uint32_t *)A4_GL_BB;
            if (fb) for (uint32_t k = 0; k < 32u; k++) fb[(VP_H - 1u) * FB_STRIDE + k] = ((s->frames >> k) & 1u) ? 0xFFFFu : 0u;
        }
#endif
#ifdef A4_SLOWREC
        {   /* round 35 (the owner's empty frame on the hill; the bench's presented frames show a
             * fresh backdrop over the last frame, the top HUD gone): the game's presents that
             * reach the screen with no render since the last one, and their callers. 0x455800
             * [20] real presents, [21] of them with no render since the last real one, [22]
             * with no 3D, [23] presents skipped, [24] renders, [25] renders skipped (half-step),
             * [26..29] two (caller, count) of the no-render real presents, [30] A4_DROPHOLD's
             * frames held back, [31] its framework posts held (round 37; a third caller before) */
            volatile uint32_t *S = (volatile uint32_t *)0x00455800u;
#ifdef A4_DROPHOLD
            S[30] = A4_PERF[PF_HELD];   /* round 37: frames held back (words 30-31 were a third caller) */
            S[31] = A4_PERF[PF_FWHELD]; /* round 37: framework posts held */
#endif
            if (presented) S[23]++;
            else {
                S[20]++;
                if (!had) S[22]++;
                if (!S[19]) {
                    S[21]++;
                    uint32_t k;
                    for (k = 0; k < 2u; k++) if (S[26 + 2 * k] == caller || !S[26 + 2 * k]) break;
                    if (k < 2u) { S[26 + 2 * k] = caller; S[27 + 2 * k]++; }
                }
                S[19] = 0;
            }
        }
#endif
    }
#endif
#ifdef A4_RBPROBE
    presented = rb_frame(had, presented);
#endif
    s->droprec = 0;
    s->prims = 0;
    s->flushed = 0;
#ifdef A4_MESH
    if (MESH->frame == s->frames && !MESH->drawn && MESH->n) A4_PERF[PF_MLOST] += MESH->n;  /* taken, never drawn */
    MESH->active = 0;
#endif
    s->frames++;
#ifdef A4_TEL
    a4_tel_tick(had);   /* on-device capture: C:\a4telN.dat; had = 3D prims this present */
#endif
    A4_PERF[PF_MPRES] = a4_ntick(); A4_PERF[PF_FLAGS] |= PFF_PRES;   /* the game's present call next */
#ifdef A4_IDLECEN
    IDL->yc0 = IDL->cnt; IDL->yt0 = A4_PERF[PF_MPRES];
#endif
    return presented;
}

/* After the game's present call (+1EE, a4_pres_tramp): its time, the runtime's 565 to
 * 32-bit convert and the post, every present (re-presents included). */
void a4_gl_presented(void)
{
    if (A4_PERF[PF_FLAGS] & PFF_PRES) {
        A4_PERF[PF_TPRES] += a4_ntick() - A4_PERF[PF_MPRES]; A4_PERF[PF_FLAGS] &= ~PFF_PRES;
#ifdef A4_IDLECEN
        if (IDL_LIVE()) {
            volatile struct idl *I = IDL;
            const uint32_t dc = I->cnt - I->yc0, dt = a4_ntick() - I->yt0;
            I->yic += dc; I->yims += dt; I->yin++;
            if (dt >= 5u && (uint64_t)dc * I->maxt >= (uint64_t)I->maxc * dt) { I->maxc = dc; I->maxt = dt; }
        }
#endif
    }
    A4_PERF[PF_NPRES]++;
}
