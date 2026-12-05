@ a4_gl.s -- the libGLES_CM import address table for the MBX pbuffer spike.
@
@ These .word slots sit in .text (not .data, which the injector forbids). Each
@ holds a libGLES_CM ordinal; the injector appends an import entry whose import
@ blocks point at these code offsets, and the Symbian loader overwrites each
@ word in place with the resolved function address -- exactly as the game's own
@ IAT (also in its code section) is fixed up. a4_gl.c reads them back as
@ function pointers. The order here is the index order a4_gl.c expects, and the
@ injector reads the same order from GL_IMPORT_ORDINALS; the two must agree.
        .syntax unified
        .arm
        .text
        .global a4_gl_iat
        .align  2
a4_gl_iat:
        .word   14      @ [0]  eglGetDisplay
        .word   17      @ [1]  eglInitialize
        .word   4       @ [2]  eglCreatePbufferSurface
        .word   3       @ [3]  eglCreateContext
        .word   18      @ [4]  eglMakeCurrent
        .word   132     @ [5]  glViewport
        .word   33      @ [6]  glClearColorx
        .word   31      @ [7]  glClear
        .word   58      @ [8]  glFinish
        .word   108     @ [9]  glReadPixels
        .word   67      @ [10] glGenTextures
        .word   29      @ [11] glBindTexture
        .word   125     @ [12] glTexImage2D
        .word   127     @ [13] glTexParameterx
        .word   56      @ [14] glEnable
        .word   90      @ [15] glMatrixMode
        .word   82      @ [16] glLoadIdentity
        .word   99      @ [17] glOrthox
        .word   57      @ [18] glEnableClientState
        .word   131     @ [19] glVertexPointer
        .word   120     @ [20] glTexCoordPointer
        .word   39      @ [21] glColor4x
        .word   54      @ [22] glDrawArrays
        .word   116     @ [23] glShadeModel
        .word   123     @ [24] glTexEnvx
        .word   68      @ [25] glGetError
        .word   1       @ [26] eglChooseConfig  (batched renderer: depth config)
        .word   55      @ [27] glDrawElements   (batched indexed draw)
        .word   48      @ [28] glDepthFunc
        .word   35      @ [29] glClearDepthx
        .word   6       @ [30] eglCreateWindowSurface (A4_WINDOW: the GPU presents)
        .word   22      @ [31] eglSwapBuffers
        .word   52      @ [32] glDisable (was 36 = glClearStencil until round 10; only the
                        @      unshipped A4_WINDOW fps bar used it; flat prims need it now)
        .word   28      @ [33] glAlphaFuncx (A4_TEL colorkey: GPU alpha test for sprites)
        .word   128     @ [34] glTexSubImage2D (A4_TEL colorkey: strip-upload 5551 any size)
        .word   30      @ [35] glBlendFunc   (additive prims; between 29 glBindTexture and
                        @      31 glClear, both proven on the N95 -- the only GL ES 1.1 name there)
        .word   59      @ [36] glFlush       (kick the tile renderer at the frame end)
        .word   69      @ [37] glGetIntegerv (the implementation's read format, OES_read_format)
        .word   117     @ [38] glStencilFunc  (shadows darken a pixel once a frame, as the
        .word   119     @ [39] glStencilOp     game's per-frame stamp map does)
        .word   36      @ [40] glClearStencil
        .word   40      @ [41] glColorMask    (round 11: blended classes leave dst alpha alone)
        .word   84      @ [42] glLoadMatrixx  (A4_MESH: the frame's projection, a key's texcoord scale)
        .word   49      @ [43] glDepthMask    (A4_MESH: the ordering table's classes test, not write)
        .word   133     @ [44] eglSwapInterval    (round 56; on the RM-320 ROM a forwarder to libimgegl 32,
                        @      the last of EGL 1.1's four -- 173-175 go to 29-31 -- taking two arguments)
        .word   9       @ [45] eglGetConfigAttrib (ROM: libimgegl 9; 1-25 map one to one)
#ifdef A4_M1SKY
        .word   47      @ [46] glDeleteTextures (round 88, after r91b: the reflection's captures; the alphabetical
                        @      def's slot before glDepthFunc 48, as 48/49/52/55 are on the phone)
#endif
#ifdef A4_GPUCHECK
        .word   70      @ [47] glGetString (round 89: the renderer's name. The RM-320 ROM's export 70 compares its
                        @      argument with 0x1F00 / 0x1F01 / 0x1F02 and returns "Nokia" / "1.2.19.1 HW PowerVR MBX
                        @      with VGP" / "OpenGL ES-CM 1.1" -- read from the firmware, not the def)
#endif
        .global a4_gl_iat_end
a4_gl_iat_end:

@ ws32 import address table (A4_WINDOW): the window the GPU presents into is our
@ own -- a session, a window group that declines focus, a full-screen window --
@ so nothing of the runtime's has to be found. Ordinals from the window server's
@ eabi def (WS322U.DEF); the N-Gage DLLs import the same numbers (runtime.dll
@ 70/76, ngidisplay 81/99/211/277), which is the check that they are 9.2's.
        .global a4_ws_iat
        .align  2
a4_ws_iat:
        .word   76      @ [0]  RWsSession::RWsSession()
        .word   70      @ [1]  RWsSession::Connect()
        .word   69      @ [2]  RWsSession::Flush()
        .word   158     @ [3]  RWindowGroup::RWindowGroup(RWsSession&)
        .word   157     @ [4]  RWindowGroup::Construct(TUint32, TBool)
        .word   148     @ [5]  RWindowGroup::EnableReceiptOfFocus(TBool)
        .word   211     @ [6]  RWindowTreeNode::SetOrdinalPosition(TInt)
        .word   278     @ [7]  RWindow::RWindow(RWsSession&)
        .word   275     @ [8]  RWindow::Construct(const RWindowTreeNode&, TUint32)
        .word   277     @ [9]  RWindow::SetExtent(const TPoint&, const TSize&)
        .word   107     @ [10] RWindowBase::Activate()
        .word   81      @ [11] RWindowBase::SetVisible(TBool)
        .word   99      @ [12] RWindowBase::SetRequiredDisplayMode(TDisplayMode)
        .word   268     @ [13] RWindow::SetNonTransparent()
        .word   212     @ [14] RWindowTreeNode::SetOrdinalPosition(TInt, TInt): position AND priority
        .word   197     @ [15] RBackedUpWindow::Construct(parent, TDisplayMode, TUint32)
        .global a4_ws_iat_end
a4_ws_iat_end:
@ cone import address table (A4_WINDOW): CCoeEnv::Static() and RootWin() give the
@ app's own window-server session and root window group, so the EGL window is
@ created in the session libGLES_CM uses internally (CCoeEnv::Static()->WsSession),
@ which a second session is not -- the device's WSERV 6 (invalid window handle).
        .global a4_cone_iat
        .align  2
a4_cone_iat:
        .word   182     @ [0] CCoeEnv::Static()   (RootWin 717 removed: absent on S60 3.1, breaks the device loader)
        .global a4_cone_iat_end
a4_cone_iat_end:

@ efsrv import address table (A4_TEL): the build has no efsrv of its own, so the
@ injector adds one to write the telemetry files the owner retrieves. Ordinals
@ from the fileserver eabi def; all <= the N95 efsrv.dll's 351 exports, so the
@ same functions there (ordinals are append-only). RFs::Close (390) is past that
@ count and is NOT used -- the files stay open and are flushed after each write.
        .global a4_efs_iat
        .align  2
a4_efs_iat:
        .word   68      @ [0] RFs::Connect(TInt)
        .word   108     @ [1] RFile::Replace(RFs&, const TDesC16&, TUint)
        .word   101     @ [2] RFile::Write(TInt aPos, const TDesC8&)  (positioned, sync)
        .word   96      @ [3] RFile::Flush()
        .global a4_efs_iat_end
a4_efs_iat_end:
        .global a4_efs_iat_ptr
        .align  2
a4_efs_iat_ptr:
        ldr     r0, 8f
7:      add     r0, pc, r0          @ pc here = 7b + 8 (ARM)
        bx      lr
8:      .word   a4_efs_iat - (7b + 8)

        .global a4_cone_iat_ptr
        .align  2
a4_cone_iat_ptr:
        ldr     r0, 6f
5:      add     r0, pc, r0          @ pc here = 5b + 8 (ARM)
        bx      lr
6:      .word   a4_cone_iat - (5b + 8)

        .global a4_ws_iat_ptr
        .align  2
a4_ws_iat_ptr:
        ldr     r0, 4f
3:      add     r0, pc, r0          @ pc here = 3b + 8 (ARM)
        bx      lr
4:      .word   a4_ws_iat - (3b + 8)

@ a4_gl_iat_ptr() -> &a4_gl_iat, computed pc-relatively so the blob stays fully
@ position independent. A C `extern a4_gl_iat[]` reference compiles to an
@ absolute literal-pool address that nothing relocates (the injector appends the
@ blob as-is), which faults at runtime; this getter is the fix.
        .global a4_gl_iat_ptr
        .align  2
a4_gl_iat_ptr:
        ldr     r0, 1f
0:      add     r0, pc, r0          @ pc here = 0b + 8 (ARM)
        bx      lr
1:      .word   a4_gl_iat - (0b + 8)

@ a4_ntick() -> User::NTickCount(), the nanokernel tick (its period on the N95 is not
@ known -- a4_tel.c records it beside User::TickCount so the pair calibrates it), for
@ timing the GL phases on the phone. Called as its fast exec directly, so no import is added: euser's own export
@ (RM-320 ordinal 2103, read off the ROM -- the Thumb export at 0x803a855a BLXes the
@ ARM stub at 0x8039fb18, `swi 0x800010; bx lr`) is exactly this. Fast exec 0x0F
@ (ordinal 584, FastCounter) is NOT used: it answers a constant on the N95
@ (DEVICES.md, round 152). ARM state: EKA2 reads a 24-bit SWI number only from an
@ ARM SWI.
        .global a4_ntick
        .align  2
a4_ntick:
        swi     0x800010
        bx      lr

@ A4_MESH: where the game's code is, from here -- each word is patched by the injector
@ to (target link address) - (the word's own link address), so &word + word is the
@ target at run time wherever the image loads (a4_gl.c adds them).
        .global a4_otins, a4_tfvt, a4_bbret, a4_tfzvt
        .align  2
a4_otins:
        .word   0xDEADBEEF          @ patched: (code+0x349B0 | 1) - (this word): the ordering-table insert
a4_tfvt:
        .word   0xDEADBEEF          @ patched: (code+0xB08EC) - (this word): TFace's vtable
a4_bbret:
        .word   0xDEADBEEF          @ patched: (code+0x31364 | 1) - (this word): TBillboard's blit call returns here
a4_tfzvt:
        .word   0xDEADBEEF          @ patched: (code+0xB08CC) - (this word): TFakeZFace's vtable (its key is 1)

#ifdef A4_BLDEFER
@ Round 89 (a4_gl.c A4_BLDEFER): draw_primitive, to draw a listed copy again, and the two spans the filtered call
@ sites (a4_span_a / a4_span_d) pass through to -- each word patched to (target | 1) - (this word).
        .global a4_dprim, a4_spana, a4_spand, a4_aaln
        .align  2
a4_aaln:
        .word   0xDEADBEEF          @ patched: (code+0x2BC9A | 1) - (this word): the anti-aliased line
a4_dprim:
        .word   0xDEADBEEF          @ patched: (code+0x300AE | 1) - (this word): draw_primitive
a4_spana:
        .word   0xDEADBEEF          @ patched: (code+0x33EA8 | 1) - (this word): the alpha class's span
a4_spand:
        .word   0xDEADBEEF          @ patched: (code+0x33D18 | 1) - (this word): the additive class's span
#endif

#if defined(A4_SPANACHK) && !defined(A4_BLDEFER)
@ bench (round 89, A4_SPANACHK): the game's own alpha span, to run beside a4_spana_fast -- patched to (+33EA8 | 1) - (this word)
        .global a4_spana
        .align  2
a4_spana:
        .word   0xDEADBEEF
#endif
#ifdef A4_SPANAFAST
@ Round 89 step 5 (the grind; pf115 / pf119: the game's biggest block is +33F10, the alpha-mapped span's pixel loop, 4-5%
@ of the frame in night Paris; Thumb, ~42 instructions a pixel, six of them stack loads).
@ void a4_spana_fast(uint32_t ctx, int32_t y, const int32_t *e, int32_t xe) -- +33EA8 in ARM, called at its four call
@ sites in +2E56C (the injector's BLX). The same reads and the same arithmetic, in the game's order:
@   the row: [ctx+0x4C] + 2 y [[ctx+0x40100+0x10]]; the end (+50FEE): row + 2 min(W, xe), W = [[ctx+0x40100+0xC]+0x1104]
@   (signed); xs = (e[0] + 0x7FFF) asr 16, u = e[2], v = e[3], du = [ctx+0x7C], dv = [ctx+0x80]; xs < 0: u += du (-xs),
@   v += dv (-xs), from the row's start, else from row + 2 xs. The texture [ctx+0x54]: texels +0x10, u mask +4, v mask +8,
@   v shift +0x1C, alpha bytes +0x2C. A pixel: i = (u asr 16 & um) | (v asr 16 & vm) << vs (a shift of 32 or more is 0,
@   as Thumb's LSL by a register), a = alpha[i] >> 4, t = texels[i], d the pixel; T = (t & 0xF81F) | (t & 0x7E0) << 16,
@   D likewise, r = (T - D) a + (D << 4), the pixel ((r & 0xF81F0) >> 4) | ((r & 0x7E000000) >> 20). The first pixel is
@   drawn before the end is tested (a do-while), then u += du, v += dv. One difference, not seen: a pixel whose alpha is
@   0 is not stored -- its r is D << 4, which stores d back unchanged.
        .global a4_spana_fast
        .align  2
a4_spana_fast:
        push    {r4-r11, lr}
        sub     sp, sp, #8
        mov     r10, r0                     @ ctx
        add     r12, r10, #0x40000
        add     r12, r12, #0x100            @ ctx + 0x40100
        ldr     r4, [r10, #0x4C]            @ the frame
        ldr     r5, [r12, #0x10]
        ldr     r5, [r5]                    @ its row, in pixels
        mul     r6, r5, r1
        add     r4, r4, r6, lsl #1          @ the row
        ldr     r5, [r12, #0xC]
        add     r5, r5, #0x1100
        ldr     r5, [r5, #4]                @ W
        cmp     r5, r3
        movge   r5, r3                      @ W >= xe: xe
        add     r5, r4, r5, lsl #1          @ the end
        str     r5, [sp]
        ldr     r6, [r2]                    @ e[0]
        ldr     r0, [r2, #8]                @ u
        ldr     r1, [r2, #0xC]              @ v
        add     r6, r6, #0x7F00
        add     r6, r6, #0xFF
        movs    r6, r6, asr #16             @ xs
        ldr     r2, [r10, #0x7C]            @ du
        ldr     r3, [r10, #0x80]            @ dv
        bpl     1f
        rsb     r6, r6, #0
        mla     r0, r2, r6, r0              @ u += du (-xs)
        mla     r1, r3, r6, r1              @ v += dv (-xs)
        b       2f
1:      add     r4, r4, r6, lsl #1          @ from row + 2 xs
2:      ldr     r12, [r10, #0x54]           @ the texture
        ldr     r5, [r12, #0x10]            @ texels
        ldr     r7, [r12, #4]               @ u mask
        ldr     r8, [r12, #8]               @ v mask
        ldr     r9, [r12, #0x1C]            @ v shift
        ldr     r6, [r12, #0x2C]            @ alpha bytes
3:      and     r10, r7, r0, asr #16
        and     r11, r8, r1, asr #16
        orr     r10, r10, r11, lsl r9       @ the texel
        ldrb    r11, [r6, r10]
        movs    r11, r11, lsr #4            @ its alpha
        beq     4f
        add     r10, r5, r10, lsl #1
        ldrh    r10, [r10]                  @ t
        ldrh    r12, [r4]                   @ d
        and     lr, r10, #0x7E0
        bic     r10, r10, #0x7E0
        orr     r10, r10, lr, lsl #16       @ T
        and     lr, r12, #0x7E0
        bic     r12, r12, #0x7E0
        orr     r12, r12, lr, lsl #16       @ D
        sub     r10, r10, r12
        mov     r12, r12, lsl #4
        mla     r10, r11, r10, r12          @ r = (T - D) a + (D << 4)
        mov     r12, r10, lsr #4
        bic     r12, r12, #0x7E0            @ (r & 0xF81F0) >> 4 in the halfword stored
        and     r10, r10, #0x7E000000
        orr     r12, r12, r10, lsr #20
        strh    r12, [r4]
4:      add     r4, r4, #2
        ldr     r12, [sp]
        cmp     r4, r12
        bhs     5f
        add     r0, r0, r2
        add     r1, r1, r3
        b       3b
5:      add     sp, sp, #8
        pop     {r4-r11, pc}
#endif
#if defined(A4_SPANDCHK) && !defined(A4_BLDEFER)
@ bench (round 89, A4_SPANDCHK): the game's own additive span -- patched to (+33D18 | 1) - (this word)
        .global a4_spand
        .align  2
a4_spand:
        .word   0xDEADBEEF
#endif
#ifdef A4_SPANDFAST
@ Round 89 step 5: void a4_spand_fast(ctx, y, e, xe) -- +33D18, the additive class's span (pf119 1.1% of the frame), in ARM
@ at its four call sites in +2F358. Its row, end, xs, u, v and texel index as +33EA8's (a4_spana_fast above); no alpha
@ plane. A pixel: s = t + d, xx = t ^ d; c = (s ^ xx) & 0x20, s -= c; c2 = (s ^ xx) & 0x800, s -= c2; C = c | c2 |
@ (s & 0x10000); the pixel s | (C - (C asr 4)) -- each 565 channel saturating, as the game computes it (bb_row2's add).
@ One difference, not seen: a texel of 0 is not stored (s = d, no carry: d stored back unchanged).
        .global a4_spand_fast
        .align  2
a4_spand_fast:
        push    {r4-r11, lr}
        sub     sp, sp, #8
        mov     r10, r0
        add     r12, r10, #0x40000
        add     r12, r12, #0x100
        ldr     r4, [r10, #0x4C]
        ldr     r5, [r12, #0x10]
        ldr     r5, [r5]
        mul     r6, r5, r1
        add     r4, r4, r6, lsl #1          @ the row
        ldr     r5, [r12, #0xC]
        add     r5, r5, #0x1100
        ldr     r5, [r5, #4]                @ W
        cmp     r5, r3
        movge   r5, r3
        add     r5, r4, r5, lsl #1          @ the end
        str     r5, [sp]
        ldr     r6, [r2]
        ldr     r0, [r2, #8]                @ u
        ldr     r1, [r2, #0xC]              @ v
        add     r6, r6, #0x7F00
        add     r6, r6, #0xFF
        movs    r6, r6, asr #16             @ xs
        ldr     r2, [r10, #0x7C]            @ du
        ldr     r3, [r10, #0x80]            @ dv
        bpl     1f
        rsb     r6, r6, #0
        mla     r0, r2, r6, r0
        mla     r1, r3, r6, r1
        b       2f
1:      add     r4, r4, r6, lsl #1
2:      ldr     r12, [r10, #0x54]
        ldr     r5, [r12, #0x10]            @ texels
        ldr     r7, [r12, #4]               @ u mask
        ldr     r8, [r12, #8]               @ v mask
        ldr     r9, [r12, #0x1C]            @ v shift
3:      and     r10, r7, r0, asr #16
        and     r11, r8, r1, asr #16
        orr     r10, r10, r11, lsl r9
        add     r10, r5, r10, lsl #1
        ldrh    r10, [r10]                  @ t
        cmp     r10, #0
        beq     4f
        ldrh    r11, [r4]                   @ d
        eor     r12, r11, r10               @ xx
        add     r10, r11, r10               @ s
        eor     r11, r10, r12
        and     r11, r11, #0x20             @ c
        sub     r10, r10, r11
        eor     lr, r10, r12
        and     lr, lr, #0x800              @ c2
        sub     r10, r10, lr
        orr     r11, r11, lr
        and     lr, r10, #0x10000
        orr     r11, r11, lr                @ C
        sub     r11, r11, r11, asr #4
        orr     r10, r10, r11
        strh    r10, [r4]
4:      add     r4, r4, #2
        ldr     r12, [sp]
        cmp     r4, r12
        bhs     5f
        add     r0, r0, r2
        add     r1, r1, r3
        b       3b
5:      add     sp, sp, #8
        pop     {r4-r11, pc}
#endif
#if defined(A4_IDLECEN) || defined(A4_GLDYN)
@ Round 57 (a4_gl.c A4_IDLECEN; round 89, A4_GLDYN: libgles_cm loaded at run time): the game's own import slots for RLibrary::Load (euser 1308, code+0x50FA8) and
@ RLibrary::Lookup (euser 1838, code+0x50FB8), patched by the injector to (the slot) - (this word): the census
@ looks up the thread calls by ordinal at run time instead of adding an euser import block.
        .global a4_rlib_load, a4_rlib_lookup
        .align  2
a4_rlib_load:
        .word   0xDEADBEEF          @ patched: (code+0x50FA8) - (this word)
a4_rlib_lookup:
        .word   0xDEADBEEF          @ patched: (code+0x50FB8) - (this word)
#endif

@ a4_gcall1(fn, a0): call a game function with one argument and keep r4-r11 across it. The
@ span trampolines (a4_tramp.s) run inside the game's render and use r8-r11 without saving
@ them -- the game's Thumb code never holds those across a span, but our ARM code that calls
@ the render does (round 31: a4_step_render's fp came back as 0xAAACC and its epilogue took
@ the stack with it). 10 words pushed: the stack stays 8-aligned.
        .global a4_gcall1
        .align  2
a4_gcall1:
        push    {r3, r4, r5, r6, r7, r8, r9, r10, r11, lr}
        mov     r12, r0
        mov     r0, r1
        blx     r12
        pop     {r3, r4, r5, r6, r7, r8, r9, r10, r11, pc}

@ A4_STEPTIME (round 30): the race update's callees, patched the same way in every GL build
        .global a4_stepcnt, a4_stepmain, a4_stepcam, a4_steprend
        .align  2
a4_stepcnt:
        .word   0xDEADBEEF          @ patched: (code+0x15B1C | 1) - (this word): the step count
a4_stepmain:
        .word   0xDEADBEEF          @ patched: (code+0x15A52 | 1) - (this word): called once a step
a4_stepcam:
        .word   0xDEADBEEF          @ patched: (code+0x12D5A | 1) - (this word): called before the render
a4_steprend:
        .word   0xDEADBEEF          @ patched: (code+0x12992 | 1) - (this word): the render
        .global a4_stepfill
a4_stepfill:
        .word   0xDEADBEEF          @ patched: (code+0x1300C | 1) - (this word): the between-steps fill (round 73)

@ A4_HALFMOTION (round 31): the step's car calls, patched the same way in every GL build
        .global a4_hc_1de78, a4_hc_1f1f8, a4_hc_1ea64, a4_hc_1fd5c
a4_hc_1de78:
        .word   0xDEADBEEF          @ patched: (code+0x1DE78 | 1) - (this word): a car's physics
a4_hc_1f1f8:
        .word   0xDEADBEEF          @ patched: (code+0x1F1F8 | 1) - (this word): its other physics
a4_hc_1ea64:
        .word   0xDEADBEEF          @ patched: (code+0x1EA64 | 1) - (this word): a car's movement
a4_hc_1fd5c:
        .word   0xDEADBEEF          @ patched: (code+0x1FD5C | 1) - (this word): its other movement
        .global a4_hc_1fd0e
a4_hc_1fd0e:
        .word   0xDEADBEEF          @ patched: (code+0x1FD0E | 1) - (this word): a car's physics in the +691E mode
        .global a4_hc_fb12
a4_hc_fb12:
        .word   0xDEADBEEF          @ patched: (code+0xFB12 | 1) - (this word): the traffic's step (round 41)
        .global a4_hc_25e8
a4_hc_25e8:
        .word   0xDEADBEEF          @ patched: (code+0x25E8 | 1) - (this word): the key handler
        .global a4_hc_12dec
a4_hc_12dec:
        .word   0xDEADBEEF          @ patched: (code+0x12DEC | 1) - (this word): the camera's update

#ifdef A4_BLURFAST2
@ void a4_blur_row2(uint16_t *p6, uint16_t *p7, uint16_t *p5, uint16_t *p4, const uint8_t *kbuf, uint32_t cols,
@                   uint32_t w2, uint32_t odd)
@ Round 88 (A4_BLURFAST2): a4_blur_row for a row's steps after its first, in a row after the first (j >= 1, i >= 1).
@ There each of the four pixels blends with a neighbour of its own quadrant already done (the row before, or its own
@ previous step) -- the quadrants meet only at the first row and the first column -- so a step's four are
@ independent and two are worked at once (p6 with p7, then p5 with p4): the same arithmetic, the loads' and the
@ multiply's latencies under the other pixel's work.
        .macro  BLUR2   pa, pb, oa, ob
        ldrh    r9, [\pa]
        ldrh    r12, [\pb]
        ldrh    r10, [\pa, \oa]
        ldrh    lr, [\pb, \ob]
        orr     r9, r9, r9, lsl #16
        orr     r12, r12, r12, lsl #16
        and     r9, r9, r7
        and     r12, r12, r7
        orr     r10, r10, r10, lsl #16
        orr     lr, lr, lr, lsl #16
        and     r10, r10, r7
        and     lr, lr, r7
        sub     r10, r10, r9
        sub     lr, lr, r12
        mul     r10, r10, r8
        mul     lr, lr, r8
        add     r9, r9, r10, lsr #5
        add     r12, r12, lr, lsr #5
        and     r9, r9, r7
        and     r12, r12, r7
        orr     r9, r9, r9, lsr #16
        orr     r12, r12, r12, lsr #16
        strh    r9, [\pa]
        strh    r12, [\pb]
        .endm
        .global a4_blur_row2
a4_blur_row2:
        push    {r4-r11, lr}
        ldr     r4, [sp, #36]                   @ kbuf
        ldr     r5, [sp, #40]                   @ cols
        ldr     r6, [sp, #44]                   @ w2
        ldr     r11, [sp, #48]                  @ the first step's parity
        mov     r7, #0x1F
        orr     r7, r7, #0xF800
        orr     r7, r7, #0x7E00000
        cmp     r5, #0
        beq     9f
        rsb     r6, r6, #0                      @ r6 = -w2 (the row above, for p7 and p4)
1:      ldrb    r8, [r4], #1
        cmp     r8, #0
        beq     4f
        cmp     r11, #0
        bne     3f
        rsb     r6, r6, #0                      @ +w2
        BLUR2   r0, r2, r6, r6                  @ even: p6 and p5 from the row below
        rsb     r6, r6, #0                      @ -w2
        BLUR2   r1, r3, r6, r6                  @ p7 and p4 from the row above
        b       4f
3:      BLUR2   r0, r1, #2, #2                  @ odd: p6 and p7 from the right
        BLUR2   r2, r3, #-2, #-2                @ p5 and p4 from the left
4:      sub     r0, r0, #2
        sub     r1, r1, #2
        add     r2, r2, #2
        add     r3, r3, #2
        eor     r11, r11, #1
        subs    r5, r5, #1
        bne     1b
9:      pop     {r4-r11, pc}
#endif
