# Asphalt 4 on the N95: the current picture

The one page to read first. MBX.md is the full record (every round, every run, in order); this file is what
is true now -- how a frame is made, where the phone's time goes, and the plan. Keep it current: when a step
lands, change the numbers and the plan here in the same commit as its MBX.md entry.

Owner's goals: 30 fps on the Nokia N95 8GB, real frames only, physics as stock, fixes that hold everywhere.
Owner's rule for this stretch (after phone round r87a): **do the whole reverse engineering on the bench, take
the gains, then one phone round** -- no build per finding.

## How a frame is made (C89, round 88)

The game is the N-Gage 2.0 binary, unchanged on disk except what tools/injector.py adds: a blob of our code
(renderer/*.c, *.s, the lifted engine renderer/eng/lifted.c) and hooks into the game's own functions.

- **Logic** -- the 3x engine (a4_eng.h, ENGINE.md): the game's step run at three substeps a render, so motion
  is the game's own at the phone's frame rate.
- **The scene** (+12992 -> +12952 -> +D3BA, lifted as engi_0D3BA):
  - the scenery walk (+CE8C per object): a static object whose textures are plain is **taken** (a4_obj_take):
    its mesh baked once into the object store (GOBJ, up to 20 texture groups since r87), drawn on the GPU with
    the camera's matrix -- the game's per-vertex transform and per-face work skipped. Anything else (alpha-map
    textures, too near, moved, out of range) goes the game's way;
  - the cars (+34AEA -> +349F8): the same for car meshes (GCAR), taken before the transform when certainly
    visible (r86b);
  - the game's own per-face path for what is left: +349F8's transform, cull and insert (+349B0) -> our list
    (a4_mesh_insert, mesh_take), or the game's ordering table (OT) for classes the list does not take;
  - the shadow's faces (+2732E) batched (A4_SHADBATCH);
  - **the table's draw** (+31CC6): the OT walked in order; every triangle reaches our hook (a4_gl_draw_prim ->
    draw_prim_take), which batches it for the GPU. At the frame's first triangle the GPU objects, cars and the
    list are drawn (gobj_flush, gcar_flush, mesh_draw).
- **The composite** (A4_IMM, a4_gl_flush): at the first billboard or HUD call the GPU's frame is drawn out,
  read back in strips (glReadPixels; the first read waits for the MBX's tile render) and written into the game's
  565 screen wherever the GPU drew. Since C126 (A4_YIELDWAIT) the render is started with glFlush first and the
  runtime's yield (the thread's ready active objects: window-server events, timers, the mixer) runs in its wait;
  the race loop's own yield keeps what arrives later.
- **2D and the present**: the game's HUD and sprites in software over it, then its present (the runtime's
  convert and post).
- Blended classes (alpha-map, additive) are drawn twice: on the GPU and by the game's span, whose copy shows only
  where no GPU class drew. Since C89 the sky is the GPU's too (the routine +35FDA's stores recorded and drawn as
  textured quads at the first triangle, pixel-exact; the stores still run, since the player's car paint reads the
  screen's top rows as its reflection table), so copies within the sky's rows are skipped; Dubai's sun
  (+3059E) keeps the sky in software for 128 frames after it is drawn.
- The scene's last call, +37FA4, tests the sun's visibility on the screen's pixels and draws its lens flare: since
  C89 the GPU's frame is composited before it (A4_FLAREFLUSH), as stock's order.

## Where the phone's time goes (r87a, Paris, FRC4 -- every render split, ms)

| block | light segments | Montmartre (30-70) | nitro boost |
|---|---|---|---|
| **a render** | **51-54** | **61-68** | **+17** |
| before the 3D: logic (game steps) | 3.1-3.4 | 3.5-4.1 | |
| before the 3D: scenery walk | 0.9-1.2 | 3.3-4.4 | |
| before the 3D: shadow insert, +31A26/50, cars | 3.5 | 3.5 | |
| before the 3D: not yet attributed | ~8 | ~8-11 | |
| table's draw: our hook (GL submission) | 12-14 | 15-19 | |
| table's draw: the game's own walk | ~6 | ~9 | |
| after the table (the nitro blur, +1054C) | 0 | 0 | **17** |
| composite (reads 7 of it) | 10 | 11 | |
| 2D + present | 6 | 6 | |

GL a render: ~155-200 draws, 135-150 binds, ~85 matrix, ~170 other calls; 9-13k corners.

Corrections this table carries: the r86c reading "the game's side is +20 ms in Montmartre" was mostly nitro
(the owner marks where it drops, and it drops in boosts); without boosts Montmartre's extra is ~14 ms, spread
over the walk, our hook and the game's walk of the table. The bench "not reproducing the phone" was largely the
bench never boosting at speed (its car reached 327 km/h, the phone's boosts run at 360-534).

## The phone with r90b (Paris two races, New York, LA; MBX.md "Phone round r90b")

| map | renders under 60 ms | 75 ms or more | boosted | its own cost |
|---|---|---|---|---|
| Paris | 67% (r87a 47%) | 3.7% (9.9%) | 36% | the paint re-bakes: ~30 ms in 2% of renders |
| New York | 52% | 1.2% | 23% | the snow: ~5 ms every render (the 2D phase) |
| LA | 72% | 0.2% | 39% | none |

An unboosted render ~51-54 ms (~19 fps), a boosted one ~60 (+8-9 ms: our blur).

Paris in detail:

- Renders under 60 ms 67% (r87a 47%), 75 ms or more 3.7% (9.9%); Montmartre (segments 30-99) 49-67 ms a render
  (r87a 60-68), its 75 ms-plus renders about halved. The game's own part of the 3D pass 6-8 ms (r87a up to 27).
- Per render, light renders: 3D 16.1 (our hook 10.4), composite 10.1 (read 7.5: ~5.5 of it the GPU's tile render),
  2D 4.4, yield 2.2, the rest 14.4 = logic 2.7 + walk 1.4 + cars 0.3 + shadow insert 1.4 + +31A26/50 1.5 + **the
  runtime's post ~2.8 (our convert ~2.5)** + ~4 unnamed.
- **Boosts: ~8.4 ms a boosted render** (our blur; the game's was ~17) -- 36% of the owner's renders boosted.
- **Hitches: ~30 ms re-bakes of the car paint texture** (its table is the screen's top rows), 2% of renders.

## The plan (the RE program, bench only, then one phone round)

Ordered by size and certainty. Each step: read it from the binary, make it exact, check it on the bench (a
check build comparing against the game's own result where possible), log it, update this table.

1. **Nitro's radial blur** (+1054C, MBX.md round 87): today the game spends ~17 ms a boosted render on it and the
   composite paints over it, so it is never seen. Our own exact routine (same order, same arithmetic) run after
   the composite at +12A12: the blur visible again, ~3-4 ms instead of 17. First, a bench that boosts at speed.
2. **The whole frame by cycles** (done, MBX.md round 88 step 2): the blended classes' and additive billboards'
   software copies are the largest block of the game's own work in the table; within the sky's rows the GPU's sky
   (round 54's A4_GPUSKY, exact) makes them unnecessary. Found on the way: +37FA4, the scene's last call, draws the
   sun's lens flare into the screen before the composite (now after it: A4_FLAREFLUSH).
3. **Our GL submission** (done, read): the phone's own FRC4 (r87a, 1,865 renders) fits ~47 us a draw + ~0.9 us a
   corner, but the cars' flush (1.7 ms for a few thousand corners) bounds the driver's per-corner cost well below
   that -- the corners carry our own per-triangle work. Indexed draws (meshes share 1.8x / 3.2x corners) would save
   little: dropped. The shadow (~290 faces a render) looked like 4.9 ms of draws + 1.7 of insert on the phone, but
   FRC4's "shadow draws" timer also holds the table's batch flush that falls inside a shadow bucket (56 of the
   batch's 80 draws a scene): the shadow's own CPU is ~1-2 ms there. Its dedicated exact path (A4_SHADFAST) trims part
   of it; the rest is memory (each face's list record a cache miss; the N95 has no L2).
4. **The game's walk of the table** (answered by step 2): its cost was the blended copies, not the walk (0.7 ms).
5. **The composite and present** (read): the read-back already uses the phone's native BGRA; its wait is the MBX's
   tile render; the present's convert is hand-tuned (~2.4 ms on the phone); the yield is FRC4's "pres". **Round 89
   step 8: the yield moved into the tile render's wait (A4_YIELDWAIT, C126): -2.05 ms a render on the six
   destinations' bench, -2.78 on night Paris, no lag; the one-render-late 3D dropped (it could win only the ~0.9 ms
   bench wait left). Whether glFlush starts the MBX's render on the phone is the open question (round 10).**
6. **The alpha-map objects** (answered by step 2): their ~330 software copies a render in Montmartre lay within the
   sky's rows -- under the GPU sky they are GPU-only (bc88d: 0.27 copies a composite left, ~0% over holes).

## Progress

| step | state | gain (bench) | notes |
|---|---|---|---|
| r86: objects' sort and box, cars before the transform | on the phone (r86c) | ~3 ms in heavy LA | |
| r87: meshes of up to 20 texture groups on the GPU | on the phone (r87a) | phone: Montmartre ~72 -> ~66 ms | |
| 1. nitro blur (A4_NITROBLUR, C88) | done, bench | ~8.5 ms a boosted render (15.2 -> 6.7 on the model); exact, 0 px of 351 blurs | the blur visible again |
| 2. the GPU's sky (A4_GPUSKY) + the flare composited first (A4_FLAREFLUSH), C89 | done, bench | night Paris ~4-5 ms a render (segments 100-119: 44.5 -> 40.4, 46.2 -> 41.5) | exact: 0 px differing on all six tracks; the sky routine's stores kept (the car paint's reflection reads them); the flare now over the 3D, as stock |
| 3. indexed draws | dropped | | the driver's per-corner cost is small on the phone |
| 4/6. the alpha copies left below the sky | dropped | | ~none left under the GPU sky, Montmartre included |
| 3'. the shadow's per-face path (A4_SHADFAST), C90 | done, bench | ~0.2 ms a render on the model | exact: 190,026 faces, 0 records differing; the "6.6 ms" was mostly the table's batch flush timed inside it |
| r89a (C89) | battery passed, not sent | | superseded by r90a |
| r90a (C90 = C89 + A4_SHADFAST) | battery passed, not sent | Paris 400 s by segment vs r87a's run: 3-10 ms a render lower through Montmartre and after | the kept version without probes |
| **r90b (C91 = C90 + A4_RESTTIME)** | **sent** (round 88) | as r90a | the phone round reads the post, the convert, the shadow's nested flush |
| wheels (A4_CARANIM), for the next candidate | done, bench | none (a correctness fix) | the owner: "check and make sure the cars wheels are actually spinning" -- they were not: the GPU car's bake froze the player's tyres (+1B084's two frames), steer and bounce; exact now, 0 of 4,229 takes differing from the game's mesh |
| the reflection (A4_M1LIVE) | done, bench | Paris's ~30 ms re-bake hitches gone (0 re-bakes); costs ~1.65 ms a refresh on the model, paced to 0.75 ms a render | the stock arithmetic on the paint's reflective texels (7,618 in 4 rectangles) from the frame just composited, one frame late; the phone's upload cost is the unknown (TIM2 [40..48]) |
| the painter's rows (A4_PAINTFWD) | done, bench | the 2D phase -0.5 to -0.7 ms on every map (model) | exact: 174,914 calls against the game's painter, 0 px |
| New York's snow (A4_SNOWFAST) | done, bench | New York's 2D phase -0.9 to -1.1 ms with the above (model) | exact: 193 renders against the game's +286A4, 0 flake bytes, 0 px; 63% of flake pieces skipped (clipped) |
| the blur two pixels at once (A4_BLURFAST2) | dropped | none on the model | exact, but the blur is memory-bound |
| **r91a (C92 = C91 + A4_CARANIM, A4_M1LIVE, A4_PAINTFWD, A4_SNOWFAST)** | **sent** (round 88; sha256 a9006828e0088011..., 1,015,124 bytes) | Instant Play 2,446 frames in 300 s (r90b's battery 2,379); renders about even, New York ~0.5 ms better; the reflection ~0.4 ms a render on the model | the next phone round: the tyres, the reflection's cost and look, New York's 2D phase |
| phone round r91a (LA, Mini Cooper) | logged | LA unboosted 49.7 ms a render (r90b 53.1), the 2D phase 2.39 ms (3.6); but 75 ms or more 4.4% (0.2%) | the tyres spin; the reflection's refresh cost the phone 18.2 ms of uploads (the MBX ~2.3 ms a call), so it stepped every 8th render -- the owner's "every half a second" -- and each step was a slow render; the opponents' wheels are stock (the game animates the player's only) |
| the reflection on the GPU (A4_M1SKY) | done, bench | no texture changed during a race; one-time at a race's start: a point table (36 ms on the model) and the half sky (~48 ms of uploads on the phone, by r91a's price) | the player's car's 56 reflecting faces drawn again over a half-value sky at each corner's screen point (a least-squares plane of the game's map, 2.79 px a texel off it); mapped every frame on all six maps (Dubai's from the sky routine's own copies); off after 8 frames with no sky |
| **r91b (C93 = C91 + A4_CARANIM, A4_M1SKY, A4_PAINTFWD, A4_SNOWFAST)** | **sent** (round 88, after r91a's round; battery bat93) | six maps 5,682 frames, Paris 400 s 3,675 (pa91b 3,667); Instant Play 2,312 / 2,415 in two runs of different scene weight (m91b 2,446) | sha256 539751517cf14cb7..., 1,021,832 bytes; the next phone round: the reflection's look and its pass cost, the one-time start (TIM2 [49]), no 75 ms steps |
| phone round r91b (LA) | logged | renders as r91a (75 ms or more 4.0%: the race's start and boosted heavy scenes, none the reflection); the pass ~0.5 ms a scene | "glides through the window smoothly", but reflects one texture -- the panorama -- not the scenery; an upload into a fresh texture is cheap on the phone (the half sky 256 KB in 11 ms), rewriting a drawn one is what costs 2.3 ms a call |
| the reflection from the frame (A4_M1SKY, second form) | done, bench | ~1.5 ms a render on the model (one capture) | each composite's top rows into a fresh 256x64 texture (glDeleteTextures imported, ord 47), sampled by the pass at each corner's screen point: stock's source, one render late; a white/black mutant flips the car's window every post |
| **r91c (C93, the second form)** | **sent** (round 88, after r91b's round; battery bat93c) | six maps 5,639 frames, Instant Play 2,422, Paris 3,486 | sha256 eb1526dbf07bc0a0..., 1,020,896 bytes; the next phone round: the scenery in the reflection, the capture's cost (TIM2 [46]), the names recycled (TIM2 [45]) |
| phone round r91c (LA, Paris, New York) | logged | the capture 1.10-1.17 ms a render on the phone; Paris marks unboosted 52-61 ms, New York 58.5 (2D 6.1, r90b 7-12), 75 ms or more 5.4% there (r90b 1.2%, another route); texture names recycled (ordinal 47 is glDeleteTextures, settled) | the reflection "shows accordingly and smoothly" -- r91c is the build to keep for it; new: Montmartre's bicycles black |
| black props (Montmartre's bicycles) | done, bench | none (nothing changed) | **the game's own asset**: tracks\track02\2149_bicycle.rle is a one-colour black silhouette as shipped (palette 0-254 black, 255 the key; inflated from tracksc.bar by zlib, identical to what the game loads); the stock game draws it black; of 1,087 textures only it and Cars\black.RLE are all black; Monaco's tyres a real dark texture |
| the 30 fps ceilings (bench, r91c, Paris 400 s, by segment) | done, bench | upper bounds: no GPU wait -3.9 ms, no draw/bind cost -2.2 to -6.1, no copy/convert -4.8 to -9.0, all three -9.5 to -13 | the bench at its ceiling ~26-31 ms; on the phone, with the caveats (MBX.md: the model overstates the copy/convert ~3x, a third of triangles cannot share an atlas, hiding the GPU wait puts the 3D a frame late), a realistic ~7-12 ms: Montmartre ~20-23 fps, elsewhere ~24-26; **30 fps also needs the game's own per-frame work cut** (~19 ms on the phone) |
| the front windshield in reverse (A4_CARNEARBOX) | done, bench | none (the reverse view now the GPU's, cheaper) | the owner: no reflection on the front windshield reversing. The GPU cars' near-plane test used the bounding sphere; at the car's front the camera is close enough for it to reach the plane, the game drew the car from the paint baked once, and the live reflection never ran. The test now on the mesh's box (every vertex inside): the windshield reflects as stock's (srv) |
| **r91d (C94 = C93 + A4_CARNEARBOX)** | **sent** (round 88, after r91c's round; battery bat94) | six maps 5,645 frames, Instant Play 2,386, Paris 3,587, reversing on the exact binary: the windshield reflecting; garage posts identical to r91c's | sha256 d8d6da2eea769e66..., 1,021,108 bytes; the next phone round: the front windshield reversing |
| the ceilings' firm-up (bench) | done | noise ~1-2 ms a segment; the GPU wait not priceable on the bench (the host's own GL surfaces once the modelled wait is gone) -- 5.5-6.5 ms by the phone's own measure; one texture sheet: 135.5 -> 76.1 draws a frame at most (66% of textured draws inside one copy) | revised: ~8-12 ms realistic, Montmartre ~21-23 fps, lighter ~24-26; 30 fps needs the game's own work cut |
| phone round r91d (the Mini Cooper reversing) | logged | the owner's videos, every frame: stock's windshield dark glass with the scenery moving in it, r91d's flat light blue; r91d took no capture in reverse (573 scenes, 1 capture) | **not fixed for every car**: the Mini's front really is nearer the camera than the GPU's near plane, so the game draws that car itself, its paint a bake of a table with no picture |
| the reflection on the car the game draws (A4_M1HOOK) | done, bench | reverse on one route (autopilot A/B): 30.0 -> 30.9 ms a render on the bench -- the capture the chase view already pays (on the phone 1.07-1.18 ms), the paint's re-bakes gone; forward unchanged; the Ducati (no texel to reflect) now skips the capture, pass and point table it paid since r91b | the game's own paint triangles matched to their faces (~145 a render, 0 unmatched), drawn as var 3, the reflecting ones (~68) drawn again over the capture at the face's points; the Mini's windshield and roof windows as stock's (h95 / s95, rv95); the Veyron unchanged (rvv95) |
| **r91e (C95 = C94 + A4_M1HOOK)** | **sent** (round 89; battery bat95; every unlocked car checked, cen7) | six maps 5,641 frames, Instant Play 2,314, Paris 3,560, the Mini and the Veyron reversing and the Ducati on the exact binary, the boot fault only; garage posts identical to r91d's | sha256 992b6b369dc1c7b9..., 1,026,300 bytes; the next phone round: the windshield reversing on any car, the frame rate reversing |
| **r91f (C96 = C95 + A4_GPUCHECK, START_AFTER 1, A4_GLDYN)** | **sent** (round 89; batteries bat96, bat96c; a missing function simulated, gd96m) | six maps 5,704 frames, Instant Play 2,436, Paris 3,619, the Mini reversing, the boot fault only; the menus byte-identical to r91e's until the garage, whose car is now the GPU's; a refused GL and a missing GL library both play the whole session on the game's own renderer | sha256 47a0f91a50cf46f0..., 1,025,816 bytes; the GPU only on a PowerVR, from the first triangle; libgles_cm loaded at run time, so a phone without it still starts |
| phone round r91f | logged | the owner: "all good" (no telemetry with it) | r91f is the build to keep |
| phone round r91f, second report | logged (round 89) | three bugs: 350Z / 599 GTB wheels do not spin; Z1000 tank drawn over the rider's back at times; a pale patch over the 350Z's tail lights while braking (check every car and bike) | the fixes go on C96; C97 / C98 and pipelining pinned |
| C99 = C96 + A4_CARDEFORM + A4_BBREDRAWFIRST | bench (round 89; not sent) | brake lights: the shadow no longer left on the car inside the brake glows' quads (bfs_z350; lamps as stock); bike: a mesh the game moves after its bake (the Ducati's rider, 217 of 4,808 takes) goes to the game's own draw that render; cars unaffected (350Z, Veyron: 0 moved) | all 28 vehicles run on the bench (C99): cars 0 moved meshes, every bike's rider handed to the game, no shadow on any car braking; the Z1000's tank over the rider shown on C96 and gone on C99; wheels: the game flips the tyre frame once a render in stock and C99 alike (watch), only faster with the faster render -- the owner's call |
| the owner on the wheels (r91f) | logged (round 89) | front wheels spin, rear wheels do not (350Z, 599 GTB; seen steering hard so the camera shows the sides); check every vehicle and fix | -- |
| **r91g (C100 = C99 + A4_CARTWIN)** | **sent** (round 89, unbaked 78c79060...; no battery run first, the owner's call) | rear wheels: each animated tyre face of the 350Z / 599 GTB has a still twin (frame-0 image) the GPU drew over it; every car face lying on a lower-index face is now left out at the bake, as the game's table hides it (350Z 848 of 1,792 faces, 599 GTB 818 of 1,692: the tyres' twins, the steered treads' still copies, ~720 faces of a second copy with other texels) | all 28 vehicles on the bench (tinted, then per wheel: each wheel's hub read back every render, its colour by tyre frame -- every wheel of every car shows the render's own frame whenever it faces the camera squarely; before, C99, the 599's rear wheels never and the 350Z's in 2-3 pixels; the Monster 696 has animated faces on one side only, as the game): front and rear tyres show the animated faces on every one; only the 350Z and 599 GTB had twins; bikes and other cars 0-2 faces left out; C90-C99 rebuild to their bytes |
| phone round r91g | logged (round 89) | the owner: all good except the Z1000 -- the brake-light shadow still there, and its brake light does not light | -- |
| **r91h (C101 = C100 + A4_LAMPFIX)** | **sent** (round 89, unbaked fb7c27f7...; after bat101: the boot fault only) | the Z1000's brake light: its model lists no lamp vertices, so all six lamp slots (car+80) were vertex 0, inside the bike -- the glow hidden but for a slab beside the wheel; given its own head and tail lamp | the Z1000 braking: the tail lamp glows red as the other bikes'; the Monster and the 350Z unchanged |
| phone round r91h | logged (round 89) | the owner: the Z1000's ground shadow in pieces in four photos of five (night Paris, the tunnel and the embankment); the last one fine | -- |
| C102 = C101 + A4_SHADZFAR=3 | bench (round 89; in r91i) | the shadow's holes: a face only GPU objects cover, away from every car, nudged 1/8 nearer (was 1/64), so a raised GPU road's cover redraw no longer lands on it; in r91f too (zp96) | zf3: the Z1000's shadow solid on the embankment, as stock's; the 350Z's edges and shadow as C101's |
| **r91i (C103 = C102 + A4_SHADZCEN)** | **sent** (round 89, unbaked 6f79622e...; after bat103: the boot fault only) | the shadow census for the phone: which depth rule each shadow face took (CRK1 [40..47]), nothing drawn differently | -- |
| phone round r91i | logged (round 89) | the owner: the shadow still breaks up "pretty much anywhere", and looks "too blocky on the back"; measured on a4mark3: road 232, shadow 176 and 128 -- one layer and two (the MBX does not keep the dst-alpha stamp) | -- |
| C104 = C102 + A4_SHADSPAN + A4_SHADSPANCEN | bench (round 89; not sent) | the shadow once a pixel after the frame's cover redraw: faces rasterised in software into a map, a run of a row one quad, GEQUAL at the run's nearest depth nudged 1/8, no depth written; the cars it meets drawn again over it; sprites over those cars keep the shadow out of their quads | one shade, solid (the emulator's MBX model EKA2L1_GLES_KEEPDSTALPHA reproduces the phone's two shades on C103 and none on C104); braking glows clean; but Instant Play's frames 8% lower (the raster ~2 ms a render) |
| **r91j (C105 = C104 + A4_SHADSPANWALK)** | **sent** (round 89, unbaked a87d02cf...; after bat105: the boot fault only) | C104's picture at less cost: the raster split at each face's middle corner, two edges a row; the map filled by words; FRC4's shadow ticks (CRK1 [63]) now count the span shadow | exact to C104's raster (chk106: 0 of 19.7 M map pixels differ); bat105 level with C101/C103 (Instant Play 2,296 frames: C101 2,325, C103 2,231, C104 2,138); the boot fault only |
| phone round r91j | logged (round 89) | the owner: the shadow still breaks up in tunnels; it now breaks up with the turbo; it still looks blocky next to the motorcycle | -- |
| **r91k (C106 = C105 + A4_SHADLATE)** | **sent** (round 89, unbaked c057e075...; after bat106: the boot fault only) | tunnels: frames whose list is empty left every shadow face to the old per-face path (two shades on the MBX) -- those faces now taken at their draw into the span shadow; turbo: the exclusion cut the flame's quads out of the shadow -- sprites over the shadow are now held back and drawn after it, nothing cut | t106: no face the old way all race (shad_tris 0), the LA tunnel one shade and whole; nitro ~20 quads held a frame, none past the list; tv106: no depth hole; braking rears clean as C104 (bk_106_2m, bk_106_12m); bat106 level with bat105 (at 5,574 / IP 2,183 / Paris 3,394 / reverse 1,977), shad_tris 0 but Instant Play's one bring-up render; the sprites' reorder measured: every overlap it makes is additive over additive (k106c, k106d). "Blocky": stock (st0) has the same stepped outline, hidden by its dithered road -- left as stock |
| phone round r91k | logged (round 89) | the owner: all good (the shadow); new: Paris at night on the Z1000, the yellow/red chevron rail before THE BANKS loses parts at moments (also seen with cars before, the owner says) | -- |
| **r91l (C107 = C106 + A4_CVRGREATER)** | **sent** (round 89, unbaked 3ac7d084...; after bat107: the boot fault only) | the chevron rail before THE BANKS cut at a moving point: the cover redraw (round 78) repainted a GPU object made pending by a sprite over whatever had been drawn on it without depth -- the rail's boards, a tree; it now tests GREATER (an item lands only over a farther written depth), the span shadow's cars keeping GEQUAL | one standstill, the test alternating every 64 frames (A4_CVRAB): GEQUAL frames the rail broken at a moving point (the Z1000) and cut by bands (the 350Z), GREATER frames whole; braking as C106; bat107 level with bat106 |
| phone round r91l | logged (round 89) | the owner: the rail fixed; new: opponents' headlights show through their cars and look misplaced depending on the car's position to the camera (Paris at night, the Veyron) | -- |
| **r91m (C108 = C107 + A4_SHLREDRAW)** | **sent** (round 89, unbaked fb697775...; after bat108: the boot fault only) | opponents' headlights through their cars: C106's held-back sprites were drawn after the cover redraw that puts a nearer car's body over a far lamp's glow; the cars and objects a held sprite took its own depth over are now drawn again after the replay | sprites as boxes, the fix alternating every 64 frames: off -- the far lamp's box over the car's rear and roof; on -- the body in front of it, as C105; braking as C107; bat108 level |
| phone round r91m | logged (round 89) | the owner: the headlights "still show" (opponents ahead at night, the Veyron in Paris); then: "the original game is not drawing the headlights to show through the car's body" | -- | my first reading (stock shows them the same) was from thumbnails and wrong; at full size stock shows only faint glows at the cars' top corners
| **r91n (C109 = C108 + A4_SHLREDRAWS)** | **sent** (round 89, unbaked 8a11629c...; after bat109: the boot fault only) | the r91m remainder: a held flare quad flagged over one of the span shadow's cars (cvr_hits) whose car was never in C108's redraw set -- 887 of 1,991 held quads behind a car's nearest point in hl118's census; the shadow's cars join the set (GREATER: only where nearer than the quad's depth) | boxed A/B: the bodies over the far-lamp boxes in the fix frames; corner flares kept; braking clean (no bq104 blocks); bat109 level, the boot fault only; awaiting the phone |
| phone round r91n | logged (round 89) | the owner: the shadow and the guardrail fixed; the headlights still show through the cars (mark 4: a glow on the silver car's cabin, its frame holding no sprite back) | -- | in-place flares: A4_BBREDRAWFIRST redraws the car before the sprite and clears its mark, nothing after |
| **r91o (C110 = C109 + A4_BBREMARK)** | **sent** (round 89, unbaked 79ef110d...; after bat110 and hl122-hl125: 0 flares left behind a car by the game's order) | the r91n remainder: a sprite drawn in place had A4_BBREDRAWFIRST redraw the car its cells flagged BEFORE it and clear the mark, so its flagged quads lay on the body with nothing after -- 5,894 of 8,376 in-place flares in hl121's census; the items its cells met are marked again after the flush (drawn once more, GREATER) | boxed A/B: the body over the box in the fix frames, boxes over bodies in C109's; braking clean; bat110 level (pa110's second fault the known EXIT GAME teardown); awaiting the phone |
| phone round r91o | logged (round 89) | the owner: headlights, braking, shadow and the Paris rail all good; frame rate down, more with slower cars, also in the garage | -- | the cover redraw +1.0-1.3 ms a render on the phone (CVR1); the garage capture runs none of the new code |
| **r91p (C112 = C109 + A4_BBLATE)** | **sent** (round 89, unbaked fb706bcb...; after bat112 and perf126-perf128) | r91o's frame rate: C110 +4.0% a post (Veyron) / +3.1% (350Z) at the N95 model; no flush before an in-place sprite (it has cleared nothing since C107), the items drawn once after it | 172.9 / 178.8 ms a post against C109's 186.4 / 196.6; census 0 left behind a car; braking clean; bat112 more frames than bat109; the garage unchanged in every build; unbaked fb706bcb22ad613b..., awaiting the phone |
| phone round r91p | logged (round 89) | the owner: frame rate a bit better; the garage still slow scrolling slow cars (the 350Z); new: the player's car darker than the other cars | -- | measured (perf129): the darker player car is the untouched game's own look (the same paint in stock, C92, C93, C112), also in r91o; the garage 147 ms a post scrolling against stock's 258, each car change ~0.5 s in every build, stock too |
| **r91q (C115 = C112 + A4_GARCVT, A4_CARPOST, A4_CARCLIPCLS, A4_ZKVAR)** | **sent** (round 89, unbaked 1caa72f3...; after bat115 and perf132) | the garage: our present convert there too (C113, -5%), its car drawn whole on the GPU (after the list, offscreen frames only; the mode-6 class; the near plane 32 in offscreen frames): -22% a post at the N95 model, pictures equal but for sub-pixel edges; the race unchanged (perf132 188.8 vs 188.6) | the garage's feel on the phone; a garage capture |
| phone round r91q | logged (round 89) | the owner: "garage is much snappier. Vehicles look the same. race looks the same" (no captures) | C115 the base |
| **r91r (C116 = C115 + A4_ABCYCLE18, a probe)** | **sent** (round 89, unbaked b573e90a...; after ds116 and ds115) | the draw-call price: by window each draw whole, in halves, or in halves with a bind; the picture the same; the phone counts the added draws (116 a render on the bench) and binds | a race of 5+ min; a4tel*.dat -> ms a draw and a bind -> build the texture sheet or not |
| phone round r91r | logged (round 89) | a draw call ~8 us, a bind call ~7 us of CPU on the phone (FRC4, the same scenes); the GPU's wait unchanged; a texture sheet <= ~1.2 ms a render | texture sheet not built; step 3 closed |
| **r91s (C118 = C115 + A4_SKYSTORESKIP)** | **sent** (round 89 step 5, unbaked 3124f5e0...; after sk116 and bat116s) | C98's sky-band skip on today's base: the sky routine's band copies (euser's memcpy, the frame's biggest copy) not run in a GPU-sky frame; put check 0 pixels everywhere; -3.0-3.3 ms a render on the bench at the same scene | frame rate felt; the sky on each destination; reversing; a4tel*.dat |
| phone round r91s | logged (round 89) | -1.4 to -3.0 ms a render against r91r at the same scene (2-5%); the one-frame freezes are our telemetry's capture writes (136-158 ms, one a window); the turbo moments the nitro blur (~8 ms a render) | the freezes: A4_TELSPREAD (C119) |
| **r91t (C119 = C118 + A4_TELSPREAD)** | held (round 89; after tsc119 and at119; unbaked ae753ca6...; the owner: a build only with a substantially bigger change) | each ring capture written 4 KB a present instead of 225 KB in one render; the bench's spread captures byte for byte the ones written at once; the pump's cost recorded in the next capture | the one-frame freezes gone or not; a4tel*.dat (their TELSPREAD line: the phone's write and flush cost) |
| **r91u (C126 = C119 + the grind's four + A4_YIELDWAIT)** | held (the owner: the next cut first; round 89 step 8; unbaked 27664524...; after ab126, ab126c, pr126, rv126, gy126/gv126, v126: the boot fault only) | the shadow's rows, the see-through spans in ARM, CARDEFORM's hash cheaper (~1-1.5 ms a render on the bench), the yield in the GPU's wait inside races (-1.8 to -2.1 ms a render, six destinations; the garage as c123); r91t's freeze fix with them | YWT1 (yields at the merge, ticks each) against FRC4's read: whether glFlush starts the MBX's render; the frame rate; the one-frame freezes gone or not |
| **r91v (C128 = C126 + round 89 step 9's eight exact cuts)** | held (the owner: keep grinding; unbaked b74fef21..., staged outside the repository; after ckA128, ckB128, hc128, pr128, gs128, rv128: the boot fault only; at_C128: -1.06 ms a render against c127f) | r91u's, and: the HUD painters, the frame pointer freed, the crack fill's crack-free rows passed over, the item box in 32 bits, the game's mixer a channel at a time, its list iterator's one walk, the minimap's fade two pixels a word, the painters' tables not zeroed -- ~-1.7 ms a render against C126 on the bench, every piece checked against the code it replaces | YWT1 against FRC4's read (glFlush and the MBX, still open from r91u); the frame rate against r91t; the sound unchanged (the mixer's loop is ours) |
| **r91w (C132 = C128 + A4_STKMARGIN + A4_INSFAST + A4_GCAFAST)** | staged (the owner: prepare r91w; unbaked 176e774e..., 1,049,032 bytes; battery on the restored bench: ckA132, ckB132, ckC132, night Paris, pause / resume, the garage, LA reversing with the front windshield reflecting (b132f_rv) -- the boot fault only) | r91v's, and: the lifted engine's stack margin not zeroed, the ordering table's insert by hand, the car mesh refresh's bounds in registers -- ~1.05% of the frame on the bench over r91v, ~5% since r91t | the frame rate against r91t; FRC4's timers (where the phone's frame goes after steps 7-9); YWT1 |
| the see-through copies after the composite (A4_BLDEFER, C97) | bench (round 89, toward 30 fps; not on the phone) | the game's alpha span 4.8% -> 0.2% of the frame (pf97b); the frame ~3.6% cheaper on the bench, ~1.4 ms of ~39 (route-dependent: 1-3.6% over three profiles); the check (A4_BLDEFERCHK) finds no difference | night scenes only (Instant Play's night Paris): the six career destinations keep no copy below the GPU sky (atcc), so nothing to defer there; bands for lines are the next cost to cut |
| the sky band's row copies skipped (A4_SKYSTORESKIP, C98 = C97 + it) | bench (round 89, toward 30 fps; not on the phone) | euser's block copy 4.9% -> 0.2% of the frame (pf98); mean render ~1.7-1.9 ms faster on the bench (~5%; the same drive 38.9 -> 37.3 ms); no read of the skipped rows but pixel blends the composite overwrites (read watch, night Paris and six destinations); the stores put back for a mode-1 bake on the screen table (sky_due), checked against the GPU backdrop: 0 pixels differ | every destination; the near-cut reverse face (sky_due) never reached on the bench |

## Versions kept (the owner, round 88: "keep track of this version and the redesign one ... I don't want to lose this one")

The incremental line ends here as **r90**; any redesign is a separate line and must never cost it.

| version | flags | what | sha256 (unbaked) | bytes |
|---|---|---|---|---|
| **r90b** (sent in round 88) | flags/C91.flags | C90 + A4_RESTTIME (phone timers for the post, the convert, the shadow's nested flushes) | 93391d95d55aa6e2e34e5481203b7a75ca8f13e6f0b30b53c1cd0149180bbb2a | 1,006,472 |
| r90a | flags/C90.flags | the same without those timers | 6ebb8ba608ae307b06ae7f46de64422ea28b7cdb54fba480c5efd70d70bf8f36 | 1,004,860 |
| r91a (sent in round 88, after r90b) | flags/C92.flags | C91 + A4_CARANIM, A4_M1LIVE, A4_PAINTFWD, A4_SNOWFAST | a9006828e00880117e141a95acb0e6eb7938c09de5fca9718ed16cb79a3a861a | 1,015,124 |

- **r91a's tree**: commit `548bc6c` (built there); r90a, r90b and r91a all rebuild to the bytes above from the r91b
  work's tree too (checked after each change of round 88's reflection work, MBX.md).

- **Tree**: commit `7fe92d3b42dfa3b8b859aca8611057dcc35d5992` on the fork's `ngage-port` (both build from it; the branch
  is never rewritten). `git checkout 7fe92d3` gives the exact sources.
- **Recipe** (from `.claude/ngage-port/asphalt4`): `A4_THIRDSTEP=1 A4_SCRATCH_SIZE=0x1C3000 A4_EXTRA_CFLAGS="$(cat
  flags/C91.flags)" python3 tools/injector.py <baseline> a4_r90b.exe --gl --capture` (C90.flags for r90a). Toolchain:
  clang/ld.lld/llvm-objcopy as the injector calls them; the emulator for the bench from this repository.
- **Inputs not in git** (the owner's, from the handoff zip): the baseline `asphalt4_ngi.exe` sha256
  4baef63ac70f7a46c08689dc614d0ce3b752298d495241aca01145d111b2aa06 (765,940 bytes; the injector refuses the pristine
  image); the guard DLL and make_loader_hashes.py -- the owner bakes every phone build.
- **The guarantee**: every redesign change goes behind its own flags; after each redesign commit C90 and C91 are
  rebuilt and must give the bytes above (sha256), and that check is logged in MBX.md. If a redesign ever has to
  touch shared code in a way that changes them, it goes on a branch of its own instead (the owner's OK first).
- The record of how r90 was reached: MBX.md rounds 84-88; this file's tables above.

## Where things are

- Code: renderer/ (a4_gl.c the renderer and its instruments, a4_eng.h the engine, a4_tel.c the telemetry,
  eng/ the lifted functions and their edits), tools/injector.py (the build), flags/CNN.flags (each round's set,
  README there), tools/frec3.py (reads the captures: modes phase, steps, obj, gob, timers, ...).
- The record: MBX.md (rounds, runs, results), ENGINE.md (the engine read from the binary), EMU_PATCHES.md at the
  repository root (every emulator switch the bench uses). Older overviews (NOTES.md, PATCHING.md, FINISH.md) are
  history from rounds A1-A5.
- Rules: ../CLAUDE.md (the four rules; print them in every reply that reports a result or asks for a phone round).
