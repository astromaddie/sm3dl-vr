# VR architecture

The goal is a miniature world. The level and Mario sit on a play table in front of you, each eye gets a real 3D render from the head's pose, game logic stays at 30 Hz, and the headset runs at 90 or 120 Hz. This doc covers what the code does today (facts with references, verified 2026-11-24 unless noted), what I'd build, and what's still open.

Reference roots: `cw/` is Clockwork `3047d9e` (`runtime/src/...`), `alon/` is the 60 fps patch `eab11f6` (`patch/...`), and bare paths are this repo. EUR addresses are given where the relocation maps them (`tools/relocate_alon.py:57-66`: text +8, except `0x11abf8` → `0x11abfc`).

## Short answer

Per-eye 3D rendering doesn't need a rewrite. Every triangle reaches the host GPU as clip-space vertices, and the projection that produced them sits in a fixed uniform block (`c0..c3` on the title, `c86..c89` in 1-1, one P for the whole frame), so each draw's clip space can be undone and re-projected per eye with one 4x4 matrix in the vertex shader. The hard parts are elsewhere: what the game culls, interpolating retained frames to headset rate, getting SDL_GPU onto an OpenXR swapchain, and CPU vertex shading cost on the Frame.

## 1. How a frame is produced

### Logic and render cadence

- The 60 fps patch hooks the game's root at USA `0x3187b4`. It runs the native root, which is the 30 Hz logic tick, only on every other call. It also forces a byte that makes the main loop and draw run every VBlank (`alon/source/render-patch.arm.s:25-71`). The patch never issues GPU commands. The game's own draw code runs at 60 Hz on edited matrices.
- What it blends at render time: the active camera's 9 floats (position, target, up at `cam+0x34`), after which it rebuilds the view with the game's LookAt at USA `0x36de80` (`render-patch.arm.s:207-251`), and the final skinning palettes at `skel+0x50` (3x4 per bone, up to 128). The blend is a plain `(prev+cur)/2`. Rigid non-skeletal models and effects aren't blended, so they still move at 30 Hz.
- Even dispatches show the midpoint (N-1, N), odd ones show N. Output lags the simulation by half a tick.
- The port presents one guest-drawn top frame per VBlank from a short queue (`tools/alon_runtime.py`, `alon_native_scanout`). With the patch on, the port's own synthetic midpoints are off.

### Per draw

- The runtime decodes PICA command lists and shades every vertex on the CPU, running the game's vertex shader through the port's xbyak JIT or an interpreter (`cw/video/pica.cpp:231-236` and the `shade()` replacement in `tools/prepare_runtime.py`). Triangles go to SDL_GPU in clip space (`cw/video/gpu/gpu.h:2-4`, `cw/video/gpu/gpu.cpp:1348-1406`).
- The GPU vertex is `pos[4], color[4], tc01[4], tc2w[4], quat[4], view[4]` (`cw/video/gpu/gpu.cpp:52-54`). `quat` and `view` are the PICA fragment-lighting normal quaternion and view vector, in the game camera's eye space.
- Float uniforms are kept CPU-side in `vs.f[0..95]` as they're uploaded (`cw/video/pica.cpp:126-142`), so the full uniform file is available at every draw.
- Matrix layout, measured. I dumped `vs.f` plus one input and output vertex for 400 perspective draws on the title screen and solved for the local position. Every draw fits `clip = P · MV · p` with a max residual of 6e-4. Here P is `c0..c3` (a 4x4, stored w,z,y,x in `vs.f`) and MV is `c32..c34` (3x4).
  - P already includes the 3DS's 90° screen rotation (clip x comes from eye y, clip y from eye -x) and PICA's depth convention.
  - The title's P is a 45° layout camera at distance 289.7, with a translation folded into P.
  - All 400 draws used shader entry 0 (one uber-shader).
  - The probe code was a throwaway; the method is in Open questions.
- So eye-space positions can be recovered per draw from what the runtime already has: `eye_game = P⁻¹ · clip`. With the game camera's view `V` (the 3x4 at `cam+4`), `world = V⁻¹ · eye_game`.
- Courses use a different layout (1-1, measured 2026-11-24 with the `SM3DL_VR` capture, section 6). `c0..c3` holds constants there, not a projection. P sits in `c86..c89` instead: cot 22.5° (2.414) on the rotated axis, the 5:3 aspect, the 90° screen rotation and PICA depth (`z = 1.00114 z_eye + 100.1`, so near 100). Every perspective draw of the frame shares that one P: 116 world and shadow-volume draws plus the 2 sky draws invert to eye-space `w = 1` within 1e-3.
- In courses the model-view isn't a fixed block. For none of the 128 3D draws does any contiguous 3x4 in the uniform file take the first vertex's input to its eye position, so positions go through indexed or scaled matrices (skinning palettes and similar). The design doesn't need MV: `E` only uses P from the uniforms and V from the camera.
- Finding P without knowing the layout: take the 4 rows whose inverse maps every clip vertex of the draw to `w = 1` (`find_p` in `tools/vr_analyze.py`). It finds `c0` on the title and `c86` in 1-1.

### The game's own stereo

- The game builds its left and right eye cameras from the central LookAt camera in USA `0x265b88` / EUR `0x265b90`, which takes the camera and the separation parameters (`alon/research/camera_stereo_helper.py:1-5`, `render-patch.arm.s:508-517`). The patch replays that call after blending, so both eyes follow the interpolated camera.
- It's two full draw passes, each with its own PICA stream. `camera_thunk` at USA `0x162e80` / EUR `0x162e88` sits in a two-iteration eye loop, and the left draw starts at USA `0x11abf8` / EUR `0x11abfc`. The port's GSP code already tells the right-eye display transfer apart from the left one and keeps it off screen (the `DisplayTransfer` replacement in `tools/prepare_runtime.py`, `hidden_eye`).
- The config block for the stereo camera is filled with defaults (`cw/hle/cfg.cpp:53`). What the eye separation and focal parameters mean inside `0x265b90` hasn't been disassembled yet.
- In practice the port gets no right-eye pass in 1-1. Two captured frames each held one bottom and two left top transfers and no right-eye transfer, also with `SM3DL_VR_SLIDER=1` (3D_SLIDERSTATE 1.0 and the LED bit in the shared page from boot). So the second eye iteration doesn't run here, and the right-eye reference test is still open.

### Camera

- Active camera: `*(*(*(*0x3e23c4+0x54)+0x20))`, accepted with vtable `0x3d9628` (LookAtCamera), view 3x4 at `+0x04`, pos/at/up at `+0x34/+0x40/+0x4c` (`render-patch.arm.s:171-251`). The patch's data addresses aren't relocated, and the EUR build works with them, so they hold for EUR.
- Reading that chain from the runtime during a 1-1 draw gave nothing. The patch's own copy of the pointer at `0x432e00` (control block `+0xe00`) works: vtable `0x3d9628`, the view stored as a row-major 3x4 (`V · pos` lands 8.5e-5 from the origin), and the camera's target projects to NDC (0, 0) through the captured P. In the 1-1 frame the camera sits 1000 units from its target, pitched 15° down.
- The patch's research builds shifted the camera's position and target only during the render stage, then called LookAt and the stereo setup again (`alon/research/camera_helper.py:84-93`). That's a working precedent for a render-only camera that logic never sees.
- Near, far, FOV and the projection's source fields haven't been located yet.

## 2. Culling

- Measured in 1-1 (one frame at the start of the course, replayed from yaw 90° and 180° around the camera target and from a small head move). 72% of the world vertices the game submits lie outside the original view frustum, so it culls in big pieces, not per object at the screen edge. Around the anchor nothing visible is cut in the side and back views: the path, blocks, walls and Mario are complete. The drawn world spans about -19k to +12k units sideways and -56k to +0.6k along the view (5th to 95th percentile, relative to the target), and the far scenery 50k to 100k out is drawn whole. Behind the camera it stops at the course's starting wall, which is level geometry, so this frame can't tell distance culling from the level's edge. The sky dome is partial: from behind, the top 16% of the view is the clear colour.
- That sky line was a misread: the 16% is clear colour only in the no-sky image. Milestone 2 rechecked it (section 7), and the dome is whole.
- Milestone 2 answered the rest (section 7). There are two kinds of culling, and only one of them matters:
  - Level geometry isn't culled to the view in any way I could find. The capture camera (3x the distance, 50° up, 70° FOV) adds no level geometry at any of four points along 1-1: world draws and vertices match the game camera's within the frame-to-frame noise (animated water and shadow volumes), and 40 to 60 of the game camera's own draws lie wholly outside its frustum, up to 9k units away.
  - Actors are clipped per actor, against the real camera, in the logic tick. That's the actor clipping judge, which looks like the same design as Galaxy's ClippingJudge. An actor out of range is taken off both the scene (movement and animation) and the draw, so it neither moves nor draws. The capture camera never reaches it, which is why the logic check passes and why the capture camera shows no extra actors.
- The clipping code, EUR:
  - Range tests: `0x33013c` checks a sphere (position, radius) against the judge's view frustum, with a far distance in `s2` (-1 for none). `0x330134` is the same with the judge's own far distance at `judge+0x58` (2000 units in 1-1); the recompiler inlined it, so both need hooking. Callers: the single-actor judge at `0x331464` and the group judge at `0x3313c4` (from the group loop at `0x1dc368`). Which test an actor gets depends on its clipping info (`+0x14` level, `+0x18`), set up from its `InitClipping` and `GroupClipping` parameters in `0x2417e8` (radius through `0x27fd10`, near distance through `0x1dbfa0`, and a flag that turns clipping off for the actor through `0x28065c`).
  - The judge's camera: position at `judge+0x24`, basis vectors at `+0x00/+0x0c/+0x18`, frustum terms at `+0x30..+0x50`. With `SM3DL_VR_CLIP=log` it matches the real camera's position to the decimal on every check, and every call comes from the logic tick, none from a render stage.
  - Clipped state: actor `+0x55` (`startClipped` at `0x2795c0`, `endClipped` at `0x2797f4`, virtual slots `+0x28` and `+0x2c`). `+0x54` is dead (`makeActorDead` `0x27d250`, `makeActorAppeared` `0x27ea40`), `+0x56` marks clipping invalidated (`0x1dbe4c`), and `+0x59` keeps the model hidden.
  - What `startClipped` does, in order: sets `+0x55`; calls `0x129360` on `+0x28`; unless `+0x57` is set, invalidates the hit sensors in `+0x30` and stops what virtual `+0x3c` and `+0x40` return (`0x24adcc` stops effect emitters, `0x24ad94`); `0x1c1f50` for `+0x44`; then the two requests that matter here, scene disconnect (`0x252b04`) and draw disconnect (`0x250f94`, only when the actor has draw info at `*(actor+0x18)+0x18`); then the same for child actors at `+0x50`. `endClipped` mirrors it: sensors back (`0x24b900`) with their positions refreshed (`0x26e13c`), scene connect (`0x24b938`), draw connect (`0x250f7c`, unless `+0x59`).
  - The `+0x30` list isn't executors. It's the hit sensor keeper: `{?, count, array}` of sensors, each with a host (`+0x28`), a followed position or matrix (`+0x2c`, `+0x30`), an offset (`+0x34`), a valid flag (`+0x24`), and a sensor group at `+0x20` that it's linked into and out of (`0x1cb5d4`, `0x1cb5ec`). `0x1eba8c` recomputes a sensor's centre from its host. It's Galaxy's HitSensor layout. Unhooking it stops collision with a clipped actor and has nothing to do with drawing.
  - Scene and draw membership go through one request queue: `*(*(actor+0x18))` holds four sets, and `0x252b1c(queue, actor, kind)` moves the actor into set `kind` and out of its opposite (0 scene connect, 1 scene disconnect, 2 draw connect, 3 draw disconnect). `0x252b04` is kind 1, `0x24b938` kind 0, `0x250f7c` kind 2, `0x250f94` kind 3. A connect and a disconnect cancel in the queue, so a pair of requests that's never made leaves the draw exactly as it was.
- How much it hides: in a 1-1 course tick the judge runs about 180 range tests, and about 160 say out of range. With the tests forced to "in range" (`SM3DL_VR_CLIP=off`, diagnostic only because it changes logic), one capture had 314 actor-sized draws reaching 16.6k units from the camera, the whole course. The same spot with clipping on had 43 reaching 3.3k. Coins, blocks, enemies and moving platforms all count as actors here, so the far part of the course is mostly missing its props and platforms.
- What it would take for presentation only. Widening the judge itself (a bigger far distance, a wider frustum, or the capture camera put into the judge) is a logic change: clipped actors mostly don't move, so enemies and platforms further out would start moving earlier, the same as a ~2,000-unit activation radius getting bigger. The user picked the presentation-only route (2026-11-24): keep the judge as it is and keep clipped actors drawn, frozen in their last pose. That's built now (section 9). VR builds drop `startClipped`'s draw disconnect request and `endClipped`'s matching reconnect, and leave everything else (scene, sensors, effects) to the game. Since milestone 4 a frozen actor is drawn from a cache of one of its own frames, so it costs no vertex shading while it stays frozen (section 9).
- 2026-11-25: the user reversed that. After wearing it, frozen enemies were "very obvious and jarring", and they asked for everything shown to move. The judge is widened now: its range tests also say "in range" within the play area's outer fade radius around the camera's target, plus a margin (section 11, "The play area"). So enemies and platforms wake earlier than the game would wake them, on purpose, and the frozen path is off by default.
- Actors that start clipped didn't need a pose calculation in 1-1. No kept actor's draw sits at the origin, and the far coins, blocks, Goombas and platforms in the captures are in their resting poses (section 9). They seem to be posed once when they're placed, before the judge first runs. Other courses could still have an actor that isn't.
- Inside the patch: it touches no culling code (`alon/research/build_glove_scale_candidate.py:178` is only a risk note).
- In the runtime: the triangle path drops back faces by screen-space winding before upload (`cw/video/gpu/gpu.cpp:1376-1385`, plus the port's visible-part variant in `tools/prepare_runtime.py`). Seen from another eye that test is wrong, so the replay has to redo the cull on the GPU after the eye transform, and the CPU cull has to be skipped for captured draws.
- 21:9 widening is clip-space only. Draws to a wider shadow target get their clip y scaled (`cw/video/widescreen.cpp:1-9`, `cw/video/gpu/gpu.cpp:1353-1371`). It never changes what the game submits, so it's no help for off-view geometry.
- What the tabletop needs: the game must submit everything on the table, not just what its camera sees. I expected a render-only capture camera to be the lever, and it exists now (section 7), but in 1-1 it changes nothing that matters: level geometry was never cut, and actors are clipped in logic where it can't reach. So the lever for the table is the actor clipping above, and the capture camera stays as a tool (and a fallback if another course turns out to cull geometry by view).

## 3. Timing today and what it means for 90/120 Hz

- Logic: 30 Hz (`root_entry` gate). Render: 60 guest frames a second with blended camera and skeletons.
- Clockwork's own interpolation (`cw/video/gpu/gpu.cpp:874-1040`) works in clip space. It matches draws across frames by a key (target, texture, triangle count, pipeline, shader entry), picks the nearest centroid among equal keys, matches triangles by their index before culling, lerps per vertex, and treats big screen jumps as cuts. The port's coherent variant (`src/transform_coherent_gpu.inc`, `tools/prepare_runtime.py` `transform_coherent_draws`) keeps stencil shadow volumes and solid geometry in the same phase. Both are off while the 60 fps patch drives frames.
- For VR, clip-space lerping is only right while the camera is fixed. Interpolation has to happen in table space: undo each frame's own `P⁻¹ V⁻¹`, then lerp. The matching machinery (keys, `tri_ids`, centroid tiebreak, jump cut) can be reused as is.
- Guest frames come at 60 Hz, so headset frames at 90 or 120 Hz fall between two retained guest frames. A display-time scheduler picks the pair and t (playbook `architecture-and-timing.md`, the F-Zero X scheduler). The head pose is applied per headset frame, so head motion never waits on the game.

## 4. Proposal

### 4.1 Pipeline

1. Render-only capture camera. In the patch's camera hook (after its blend, before LookAt and the stereo call), swap in a table camera: centred on the play area, pulled back and up, with a wide FOV, so culling keeps everything on the table. (Built in milestone 2. In 1-1 it turned out not to be needed for level geometry, and actors need the clipping work in section 2 instead.) Logic, input direction and the game's camera AI still see the real camera, because the hook restores it at stage 0 of the next dispatch, the same way the patch restores its midpoint. Keep the right-eye pass off (feed zero separation, or skip the second eye iteration) so we don't pay for two CPU-shaded passes.
2. Capture. For each guest top-screen frame, keep the whole workload the GPU path already builds (`DrawRec` batches, clip-space vertices, `tri_ids`, render-target chain). Add each draw's `c0..c3` and the frame's camera snapshot (view, P, tick and dispatch stamp from `0x432008`). Tag each draw:
   - world 3D: perspective, drawn to the top colour target with the main P
   - 2D: `w == 1`
   - render-to-texture: other targets
   - stencil shadow volume: already detected in `transform_shadows`
   - sky: a camera-centred draw, found by its key or its depth range
   - bottom screen: 320-row target
3. Replay per eye at headset rate. World draws get `pos' = E · pos` in a replay vertex shader, with `E = P_eye · V_eye · T_table · V_cap⁻¹ · P_cap⁻¹`, one matrix per eye per P group. Back-face culling happens on the GPU after `E`. Depth uses a normal Vulkan range with a per-eye near plane, and anything computed from z/w (fog) gets remapped (playbook `stereo-and-rendering.md`).
   - Render-to-texture passes are replayed once per guest frame, untouched. Their output is eye-independent.
   - Stencil shadow volumes are geometry and take the same `E`.
   - The sky is drawn from the head's centre at infinity.
   - 2D draws go to the HUD target.
4. Interpolation. Convert both retained frames to table space with their own capture matrices and lerp matched vertices by display-time t. Unmatched or jumped draws show the newer frame. Because rigid props are interpolated here, the 30 Hz rigid motion the patch leaves behind goes away too.
5. Table transform `T_table`: scale (game units to roughly 1/40 to 1/100, to tune), plus an anchor that follows the logic camera's target with heavy smoothing, so the table scrolls under you as the course goes on. Yaw comes from the course, and you can rotate the table yourself. Recentring and camera cuts mark an interpolation cut.

Why this route over the others:

- Driving the game's own stereo with a wide, head-tracked baseline gives each eye only the game camera's projection, at 60 Hz, with head latency of a guest frame or more, and it doubles CPU shading. It's fine as a reference, not as the product.
- Running the game's draw at headset rate (more phases in the patch) costs one CPU-shaded pass per eye per headset frame. That's out of reach on the Frame.

The game's right-eye pass is still useful as a free correctness check. Replay the left capture with the game's own right-eye matrices (from `0x265b90`) and diff the result against the game's right-eye image.

### 4.2 Things that look different from a free view

- Billboards, particles and impostors face the capture camera. That's fine from a nearby head pose. Re-orienting them is later work, if it shows.
- Lighting: `view` and `quat` stay in capture-camera space, so specular follows the capture camera, not your head. That's subtle at table scale, and I'd leave it.
- LOD is picked from the capture camera, so a pulled-back capture camera may pick lower LODs. Check it against a capture at the game's own camera.
- Depth-of-field or post passes, if the game has any, need the draw inventory before they get a rule.

### 4.3 HUD and menus

- Course HUD (coins, timer, score, lives, plus the port's Star Medal and reserve row from `src/course_hud_gpu.inc`): the game's own HUD sprites float over the table's far edge in a few small groups, at its depth, facing you. No monitor, no backing. Built in section 11, "The floating HUD".
- Menus, the world map, cutscenes and the title: mono, on a flat panel in front of the table (the playbook's `StereoWanted` rule), with a one-shot log line naming why a scene went flat.

### 4.4 The touch screen: three options

How it works today: the game draws the bottom screen through the same PICA path into a 320-row target (`cw/video/gpu/gpu.cpp:994` keeps the 320-row target out of interpolation). The frontend shows it as an LCD texture. Touch reaches the game through HID shared memory as one x,y point plus a pressed flag (`cw/hle/hid.cpp:76-84`). The port maps D-pad Up to a tap on the reserve item slot during a course (`src/course_touch.h:57-61`), and its pause menu has a controller path (`src/course_pause_menu.h`).

A. A handheld screen on the left controller. The bottom screen sits on a small tilted panel just above the left hand, like holding the lower half of the handheld. The right hand taps it with a fingertip poke or a short ray. This is the most direct and always there, and it fits the toy-world feel. It costs a glance down and a two-handed tap. It suits occasional use, which matches this game.

B. A console strip on the near edge of the table. The touch screen lies as a panel along the edge closest to you, angled up, like a control deck on a diorama. Tap it with a ray from either hand. It's always in your peripheral view and needs nothing in your hands, but it takes up table space in front of the level, and reaching it means pointing downward.

C. No permanent screen. The panel appears only when the game needs touch: a pause or menu scene, or any non-course scene with bottom-screen draws (the port already scans for these, `src/course_touch_scan.inc`). It shows in front of the table and goes away afterwards. Everything else stays on buttons: the reserve item on D-pad Up, which already exists. This is the cleanest view, but it depends on the scene detection being right, and anything that needs a tap mid-course has to have a button.

Decided (2026-11-24): C, with A as a toggle. The touch panel shows only when the game needs touch; a setting moves it onto the left controller instead. The gameplay information the bottom screen carries during a course (reserve item, coins, lives, Star Medals and the like) moves up onto a floating HUD in the play space, so nothing needs a glance down in play.

My lean is C with A as the fallback toggle, but this is the user's call.

### 4.5 Build order

1. Desktop capture and replay with no headset. Done for 1-1 on 2026-11-24, except the right-eye diff (no right-eye pass, section 1). Numbers and how to run it are in section 6.
2. Capture camera in the patch hook. Done on 2026-11-24 (section 7): logic is unchanged with it, level geometry isn't culled by view, and actors are clipped per actor in logic (section 2). Clipped actors now stay drawn and frozen (section 9), the user's pick over widening activation.
3. Table-space interpolation with the scheduler, measured at 120 Hz with a synthetic head path: per-frame step evenness, matched and jumped counts.
4. aarch64 Frame build (see [STEAM_FRAME.md](STEAM_FRAME.md)) and flat performance in a course.
5. OpenXR on the Frame: SDL_GPU on the runtime's Vulkan device, per-eye replay into swapchain images, table anchor and recentre.
6. HUD panel, mono scenes, the touch screen option the user picks.

Hard pieces, roughly in order of risk: CPU vertex shading speed on the Frame without the x86 JIT; culling inside game code; SDL_GPU and OpenXR; draw matching for interpolation when the capture camera itself moves.

## 5. Draw and camera inventory (as far as known)

| Thing | Where it comes from | Current screen rule | VR rule | Verified by |
|---|---|---|---|---|
| World geometry, skinned and rigid | Title: P `c0..c3`, MV `c32..c34`. 1-1: P `c86..c89`, MV not a fixed block; shader entries 0, 389, 403, 416 | Game camera | Raw triangles through `E` per eye, back faces culled on the GPU after `E` | Title dump (400 draws); 1-1 capture: 82 draws, one shared P, identity replay exact |
| Mario's gloves | "Hand" skeletons, patch's rigid palette and normaliser | Blended at 60 Hz | Same as world | Patch tests only |
| Stencil shadow volumes | Stencil test on, colour writes off, same P | Port keeps them in phase with receivers | Replay with `E`, stencil intact, no play area clip | 1-1: 34 draws, identity exact, shadows stay in place in the desktop replay's orbit views |
| Shadow darkening quads | 2D, w == 1, the stencil test on, right after each group of volumes (section 11, "Shadows in the eyes") | Drawn over the scene | Drawn in the eye in frame order, stretched over the whole eye (since 2026-11-25; before that they went to the HUD atlas and the eyes had no shadows) | Frame runs `s1`, `s2` |
| Sky | The first 2 draws of the pass (80 triangles): unlit, no fog, same P. A closed sphere of radius 83,300 that follows the camera, its centre about 930 units above it | Game camera | `E` without its translation (at infinity) | 1-1, 8 captures: rays from the camera hit it in every direction, and no orbit view shows the clear colour |
| Actors (enemies, coins, blocks, moving platforms) | World draws, per actor: `0x32fcec(draw object)` writes each actor's models into the frame's command buffer | Clipped in logic by the judge's frustum and a 2,000-unit far distance from the real camera (section 2); a clipped actor neither moves nor draws | Since 2026-11-25 the judge also wakes every actor within the play area's outer fade radius (plus a margin) of the camera's target, so everything drawn moves; actors past it are clipped by the game and not drawn. Before that, clipped actors stayed drawn, frozen, from a cache (`SM3DL_VR_FROZEN=1` still does that) | 1-1, four points: 80 to 122 world draws (79k to 88k vertices) without it, 339 to 360 (188k to 191k) with it; logic identical; the cache takes the shading back to the plain course's (section 9) |
| Particles and billboards | Not identified | Face the game camera | Keep, check visually | Open |
| Course HUD | 2D draws, w == 1 (5 in 1-1) | Port's widescreen HUD layout | HUD panel at table edge | 1-1 capture |
| HUD at stereo depth | Flat untextured blended quads, one clip w per draw (285 to 288), depth test off, no P in the uniforms (10 in 1-1) | Drawn over the scene | HUD panel; skipped in the eye passes | 1-1 capture |
| Pause menu and dialogs | 2D on top, touch on bottom | Port centres them in widescreen | Flat panel, mono | Code reading |
| Bottom screen | 320-row target, LCD texture | Stacked or inset | Section 4.4 | Code reading |
| Right-eye pass | Second iteration of the eye loop | Hidden transfer | Turn off; use as test reference | Not drawn in 1-1, even with the slider state set |
| Bottom screen | 24 to 28 draws into the shared 400-row target, then its own transfer | Stacked or inset | Section 4.4; replayed as drawn | 1-1 capture |

## 6. Desktop capture and replay (milestone 1)

Build with `-DSM3DL_VR=ON` in its own build tree; the default build doesn't change. `tools/vr_runtime.py` adds the hooks at configure time, the capture and replay live in `src/vr_replay_gpu.inc`, and the eye-transform vertex stage is `src/vr_replay.hlsl`. `tools/vr_capture.sh` plays from an empty save into 1-1, captures a frame, replays it and diffs it. The Windows build and the way into the course are in [STEAM_FRAME.md](STEAM_FRAME.md).

What a capture holds, per draw: the batched `DrawRec` (pipeline, targets, textures, samplers, fragment uniforms, viewport, scissor), its pipeline key, the PICA cull mode, the viewport refit, all 96 vertex uniforms, the first vertex's 16 input registers and its output, every triangle before the CPU back-face cull ("raw"), the vertices as uploaded ("final"), and a copy of its batch's lighting and fog LUT texture. Also memory fills, LCD transfers with copies of the game's images, first-touch copies of the targets, and the patch's camera per pass. The replay runs right after the capture in the same process, against copies of the targets. Each draw is replayed as drawn, as raw triangles through `E` with the PICA cull mode done by the GPU, or skipped.

Draw classes in the 1-1 frame (291 draws over 3 passes; the left pass that gets replayed has 133): 82 world, 34 stencil shadow volumes, 2 sky, 10 HUD at stereo depth, 5 2D HUD. The other passes are the previous frame's left pass and the bottom screen.

| Test | Result | Evidence |
|---|---|---|
| Identity, the game's own vertices | 0 of 96,000 pixels differ (max 0) | `identity_final.png` against `ref_2.png` |
| Identity, raw triangles, `E = I`, back faces culled on the GPU | 0 differ (max 0). The other winding gives mean 99, so the cull mapping is pinned down | `identity_raw_w0.png`, `identity_raw_w1.png` |
| Same, before the LUT texture was copied per batch | 45,500 differ, mean 6.5, max 136, all on lit and fogged surfaces. The runtime has one LUT texture and reloads it per batch | first capture |
| Orbit: yaw 0, 90, 180 and a head move of 8% of the camera distance sideways and 4% up; P unchanged, sky at infinity | Coherent views, no inside-out faces, shadows in place (this replay draws the 2D darkening quads into the same target; the live eye replay didn't until 2026-11-25, section 11), Mario at the anchor. The top 16% from behind is clear colour only in the no-sky image; with the sky it's covered (rechecked in milestone 2, section 7) | `yaw0_w0.png`, `yaw90_w0.png`, `yaw180_w0.png`, `translated_w0.png`, `*_nosky_w0.png` |
| Uniform layout | One P (`c86..c89`) for all 118 perspective draws; no fixed MV block; the 10 HUD-depth draws have no P | `summary.json` |
| Right-eye diff | Not run: the game draws no right eye here | |

Learned on the way: a press has to be a 1-frame tap, sent twice 3 frames apart, for the 30 Hz logic to see it reliably. First-touch target copies plus the recorded fills reproduce the frame exactly, depth targets included (SDL_GPU's texture copy handles the depth-stencil format).

## 7. Capture camera and culling (milestone 2)

The VR build wraps the 60 fps patch's `camera_entry` (EUR `0x3a19bc`; `tools/vr_wrap.py` renames the recompiled function and `src/vr_camera.cpp` takes its name). After each render stage it swaps in a capture camera and puts the real camera back before the next stage 0, so the logic tick never sees it.

- `SM3DL_VR_WIDE=dist=<k>,pitch=<deg>,fov=<deg>[,file=<path>]`. Same target and heading as the game camera, `k` times its distance, `pitch` degrees above the target, and a vertical FOV written into the projection the stereo setup reads (`cam+0xb0`, a 4x4 at `+8`). Then it calls the game's LookAt (`0x36de88`) and the stereo setup (`0x265b90`). With `file=` it's on only while that file exists. I used `dist=3,pitch=50,fov=70`.
- `SM3DL_VR_SCRIPT` drives the pad by logic tick from the course camera's first tick, and `SM3DL_VR_STATE` logs Mario, the real camera, the course timer and a hash and count of the xorshift RNG (`0x24b12c`) calls per tick.
- `SM3DL_VR_CLIP=log|off` probes the actor clipping judge (section 2). `off` changes logic and is only for measuring.
- `tools/vr_wide.sh capture|logic <game dir> <work dir> <seed>` runs the route into 1-1 and either captures four points along the course (start, after a walk right, after a jump, near the first bridge with a Goomba and a Cheep Cheep), each with the game camera and then the capture camera, or runs the logic script. `vr_analyze.py views` replays both kinds of capture from the same eye poses around the real camera.

| Test | Result | Evidence |
|---|---|---|
| Logic with the capture camera on all along, 622 scripted ticks in 1-1 (walk, jumps, a fall and respawn at tick 449) | 6 runs, 3 with each camera: Mario, the real camera, the timer and the logic RNG hash and count are identical on ticks 1 to 448 and 506 to 621 in every pair. Ticks 449 to 505 (the respawn) come out one of two ways from run to run with either camera (logic RNG calls on the respawn tick, the camera's stored position until it settles), and both ways happen without the capture camera too | `logic*/state.csv` |
| Replay identity, game camera and capture camera captures | 0 differing pixels in all 24 captures (three capture runs with clipping on) | `report.log` per capture |
| Level geometry, game camera vs capture camera, four points | Same draws within frame-to-frame noise (start 119 vs 121 world draws, 85.9k vs 86.0k vertices; far point 159 vs 159). 43 to 59 of the game camera's own draws lie wholly outside its frustum, up to 8.4k units away (55k for backdrop pieces). Orbit views (yaw 0, 90, 180, above at 45°, a head move, a table view at 3x) look the same from both | `sheet_<point>.png`, `drawdiff` output |
| Actors | Actor-sized draws (under 600 units across) reach 2.4k to 3.6k units from the camera at every point, with either camera. The judge's camera is the real camera on every check, all in the logic tick | `game.log` clip lines |
| Actors with clipping forced off (diagnostic) | Far point: 314 actor-sized draws reaching 16.6k, against 43 reaching 3.3k | `clipping_topdown.png` |
| Sky | 80 triangles, a sphere of radius 83,300 whose centre sits about 930 units above the camera at every point. Rays from the camera in 2,592 directions all hit it, and no orbit view with the sky has a clear-colour pixel (without it, up to 17%) | `skycover.py` output |

The sky needs nothing more: it's a whole dome around the camera, and drawing it from the head's centre without translation (as the replay does) already puts it at infinity around the table.

LOD: the capture camera picked the same draws as the game camera, so no lower LOD showed up at 3x the distance in 1-1.

## 8. Open questions

- Frozen actors that move anyway (section 9). A few actors keep going while clipped: the Cheep Cheeps on loop rails, the birds, some coins. The cache leaves them to the game, so they still cost shading. Freezing them too would save that, but they'd jump to where the game has them when they wake (up to 1,100 units for a Cheep Cheep). Which way to go is a call for the user once it's wearable.
- Animation in place on frozen actors (coins turning, flags waving, grass swaying) stops in the cache, where the game would keep it going while drawing them live. It matches the rest of the frozen table (Goombas standing still), but it's a look the user hasn't seen yet.
- The cache in other courses. It relies on `0x32fcec` being the actor model draw and on P in `c86..c89` (it leaves an actor to the game when a draw has no P there). Both are likely game-wide, and neither is checked outside 1-1.
- What the cache's own work costs. With it, shading is back to the plain course's, but command processing is still 1 to 3 ms a guest frame over plain (draw setup 8 to 11 ms), and guest frames are 7 to 14% down. I haven't profiled where it goes: the span lookup and lock on every draw, the inserts (about 260 `DrawRec`s a run) and the checks are the candidates. It also holds every cached triangle twice, in a GPU buffer and in RAM for the checks and captures: about 370k vertices of 96 bytes in 1-1, so 35 MB each. That matters more on the Frame.
- Lighting on cached actors keeps the `view` and `quat` of the frame they were cached from, so their specular follows that camera, not the current one. The same is true of every replayed draw seen from another eye (section 4.2), so it'll matter about as much.

- Why the game draws no right eye in the port. Setting the shared page's slider state wasn't enough. What I found so far: the eye draw is `0x162e34` with the eye in `r1`, reached as two virtual methods, the left one through `0x163b84` and the right one at `0x162e2c` (`r1 = 1`, in the vtable at `0x3cb11c`). They hang off sead's `Right*Draw` layers, which a framework setter at `0x2df9f8` (virtual, vtable entry at `0x3da104`) switches between display mode 3 and 0. So the right pass runs only when sead thinks stereo output is on. Next, find who calls that setter and what it reads. Without a right pass, the right-eye check has to call the stereo camera setup `0x265b90` directly.
- Whether frozen actors look right once worn: far enemies stand still until you get near. The user chose to try it and see.
- Other courses may have actors that need a pose before their first draw, or that use clipping to hide something on purpose. 1-1 has neither as far as the captures show, but it does draw an off-course area (a dark slab with a chequered object, south-west of the course in the top-down views) that's normally out of range and never seen.
- Whether other courses cull level geometry by view. 1-1 doesn't.
- What does `0x265b90` do with its separation arguments?
- Vertex shading time per course frame on the Frame with the interpreter.
- SDL_GPU and OpenXR: patch SDL's Vulkan backend, or run a separate Vulkan device with shared images.
- Table scale and anchor feel. These are taste calls for the user once a build is wearable.
- Scripted presses that didn't leave the title in WSL: single taps are seen only about half the time by the 30 Hz logic and long holds not at all; two 1-frame taps 3 frames apart work (`tools/vr_capture.sh`). Not rechecked in WSL.

## 9. Frozen clipped actors (milestones 3 and 4)

Off by default since 2026-11-25, when the play area started waking every actor it draws (section 11, "The play area"); `SM3DL_VR_FROZEN=1` brings it back. What follows is how it worked while it was on.

VR builds kept clipped actors drawn, frozen in their last pose (section 2 has the code). The wrapper is in `src/vr_camera.cpp`: `tools/vr_wrap.py` renames `0x250f94` (draw disconnect request) and `0x250f7c` (draw connect request), and the host versions drop the disconnect when its return address is `startClipped`'s (`0x27968c`, the same in every inlined copy), remember the actor, and drop that actor's next reconnect from `endClipped` (return `0x2798c0`). Any other draw request for a remembered actor goes through and forgets it. Scene, sensors and effects are left to the game, so a clipped actor still doesn't collide, and most don't move or animate (a few do anyway, see the cache below). `SM3DL_VR_FROZEN=0` turns it off, and `SM3DL_VR_FROZEN=log` logs each kept actor once with its placement name.

In 1-1 it keeps about 185 actors drawn, mostly `Coin`, `BlockBrickCoin`, `BlockQuestionCoin`, grass and flowers, blocks, `Kuribo` (Goombas), `KuriboTail`, lifts, ropes, pipes, the goal pole and the castle flags. No other draw request ever touched a kept actor. The remembered list also keeps actors from the title and the map (about 90) after they're gone; that's harmless, since an entry only matters when the same address gets clipped and unclipped again.

| Test | Result | Evidence |
|---|---|---|
| Logic, the 622-tick script (Mario, real camera, timer, logic RNG hash and count) | Two frozen runs against two plain runs. Each frozen run matches one plain run on ticks 1 to 621. Ticks 449 to 505 (the respawn) come out one of two ways in both plain and frozen runs, as before. Tick 0 splits the course load's 3,492 RNG calls 1/3,491 or 0/3,492 between logic and load in plain runs too (milestone 2's plain runs had 0/3,492); it's load timing, not logic | `logic_*/state.csv` |
| Logic with captures, a second script that stops at four points | Frozen and plain identical on all 623 ticks | `pts_*/state_final.csv` |
| Replay identity, game camera | 0 differing pixels at all four points, frozen and plain | `report.json` per point |
| World draws and vertices at the four points (start, after a walk, after a jump, at the bridge) | Plain: 80, 84, 85, 122 draws; 79k, 79k, 78k, 88k vertices. Frozen: 339, 354, 343, 360 draws; 191k, 192k, 188k, 190k vertices | `views.json` per point |
| Looks | Far coins, blocks, Goombas, lifts, ropes and pipes are on the table in resting poses, with textures. Nothing sits at the origin or in a bind pose. The game camera's own view near Mario is the same as without it. The "3D" icons at the start of play are the game's own (a plain run shows them too). The one thing the table shows that the player never sees is an off-course area to the south-west | `points_<point>.png` |
| Cost per guest frame on this PC (i9-9900K, x86 JIT), in the course | Plain: 130k vertices, 11.8 ms shading, 19 ms of command processing, 42 guest frames a second. Frozen: 340k vertices, 28 to 33 ms shading, 45 to 55 ms of command processing, 19 to 22 guest frames a second | `fps:` lines in `game.log` |
| Popping when a frozen actor wakes | Not shown yet. The frozen game runs at about 20 guest frames a second here, so my screenshot bursts covered only a few seconds of play and no actor near the edge of the judge's range woke in them | |

It doesn't look odd in the stills: the far half of the course has its coins, blocks and enemies, which is what a table view needs. The cost was the problem. Frozen actors added about 210k vertices of CPU shading per guest frame, 2.6 times the plain course, and on this PC that alone took the game from 42 to about 20 guest frames a second. The Frame's CPU is slower and loses the x86 JIT, so that wouldn't hold 30 there, let alone 60. Milestone 4 below fixes it.

### The frozen-actor cache (milestone 4)

A frozen actor doesn't change, so it gets shaded once and kept. That needed the replay to know whose draw is whose, which it couldn't before.

Finding whose draw is whose. I logged every guest call and every draw the runtime processed for a few frames (`SM3DL_VR_PROBE`, which hooks the recompiler's per-call trace entry). What it showed:

- The frame's 3D commands are written by the draw walk between camera stages 1 and 2 into one of two command buffers that alternate (`0x1498db90` and `0x14a8f7f0` in 1-1), and the runtime runs them after stage 2. Each buffer gets run twice before it's written again (after stage 2 and after the next stage 0), with different lists around it.
- The write pointer is a static word, `0x3e2e30`. Commands get there through small copy helpers (`0x292354` is a memcpy into it).
- Each actor's models are drawn by `0x32fcec(draw object)`, called from `0x3369c8`. The draw object is the one at `*(actor+0x18)+0x18`. It loops over the actor's models (`+0x28` count, `+0x2c` array) and calls `0x32f44c` for each. In the walk I looked at, 321 of the 323 draws written to the frame buffer came right after a `0x32fcec` call on a kept actor's draw object. The other 2 came from `0x24d530`.
- About 50 draws a frame run from command lists outside the frame buffers (`0x1755xxxx` to `0x1772xxxx`, the same addresses every frame). The frame buffer jumps into them. They're the game's own cached command lists.

So the VR build wraps `0x32fcec`, reads the write pointer before and after it, and hands that span and the actor to the replay (per model since 2026-11-24, see below: the draw object turned out to be the class's). The runtime records the guest address of each command word it processes. A draw belongs to the span holding the command that started it, or, for a draw in one of those cached lists, to the span holding the jump into it. Spans are kept for the last two walks, which covers both runs of a buffer.

The cache:

- An actor freezes when its draw disconnect is dropped, as before. For two more walks the game draws it normally (that lets the 60 fps patch's skeleton blend settle). On the next run of its span, the replay keeps every draw of it: the `DrawRec` (pipeline key, textures, samplers, fragment uniforms, viewport, scissor, depth map), the PICA cull mode, the viewport refit, every triangle before the CPU cull, a copy of the batch's lighting and fog LUT, its P (`c86..c89`) and the walk's camera view. The raw triangles go into a GPU buffer of their own the first time they're drawn.
- From then on the wrapper skips the actor's `0x32fcec` call, so the game writes and shades nothing for it, and tells the replay the write pointer at that point. Scene, sensors and effects are untouched, so logic sees exactly what it did with the frozen rule.
- When the runtime reaches the first draw at or past that point in a run, it puts the actor's cached draws into the batch first, through the replay vertex stage with `E = refit · P_now · V_now · V_cap⁻¹ · P_cap⁻¹` and the PICA cull mode done by the GPU. Inserts left after the buffer's last draw go in at the end of the run, into the last draw's targets. In a capture they're recorded as raw draws already moved to the current camera (`cached` in `capture.jsonl`), and `vr_analyze.py` replays them as raw in every job.
- When the actor wakes (`endClipped`'s reconnect), the cache is dropped and the game draws it again from the next walk. Its first live draws get checked against the cache it had.
- A cache is dropped and the actor left to the game when one of its textures is gone, or when a draw has no P in `c86..c89`.
- Every fresh freeze starts the actor's cache over. Actor addresses get reused between scenes, and before that rule a coin in 1-1 could pick up the cache of whatever had lived at its address on the map.
- `SM3DL_VR_FROZEN=live` keeps the game drawing frozen actors every frame (milestone 3), and `SM3DL_VR_FROZEN=check` builds the caches but keeps drawing live, checking every live draw against the cache.

What makes a frozen actor change, and what the cache does about it. The premise held for most of 1-1 but not all of it, which the check mode showed. The check compares each live draw with its cached one, vertex by vertex in world space (through each one's own P and V), plus texture coordinates and colour. Static actors come out within about 4 units, a fraction of a percent of their distance from the camera. I haven't pinned down how much of that is float precision and how much is the walk's view snapshot being a hair off what the draws used; it's under a pixel at those distances, and the one-pixel outlines in the comparison below are probably it.

| Kind | Actors in 1-1 | What the check saw | What the cache does |
|---|---|---|---|
| Static | Blocks, bricks, pipes, lifts, ropes, Goombas (`Kuribo`, `KuriboTail`), signs, the goal pole, walls, trees | Within about 4 units; texture coordinates and colour identical | Cached |
| Moves while clipped | `PukupukuLoopRail` (Cheep Cheeps on loop rails), `BirdOneUp` | The actor's centre moves while it's frozen (a Cheep Cheep by up to 2,200 units): the game keeps them going without the scene | Left to the game: every cached actor is drawn live once 6 walks after it froze and every 30 walks after that, and one whose centre has gone more than 20 units (or a quarter of its size) is drawn live from then on |
| Draws change while clipped | `BlockQuestionLongCoin`, some `Coin`s | The live draws stop lining up with the cached ones (other meshes or another order: centres thousands of units apart, texture coordinates and colours that don't match) | The same check catches them, so they're left to the game too |
| Animates in place | `Coin` (turning, texture coordinates up to 0.65 apart), `FirstCastleFlag` (waving, up to 17 units), `Grass` | Vertices or texture coordinates move, the centre stays | Cached, so it stands still like the other frozen actors |
| Billboards facing the camera | The check can't tell one from animation in place, since the camera moves all the time. Grass and flowers could be either | | Cached: it keeps facing the camera of the frame it was cached from |
| Shadows | None of the 262 cached draws in a 1-1 frame is a stencil volume, so the stencil shadows aren't drawn by `0x32fcec` | | Unchanged, the game draws them as before |

| Test | Result | Evidence |
|---|---|---|
| Attribution | A cached frame and a live one at the same tick hold the same world draws and vertices (below), so every draw of a frozen actor went to its span and came back as an insert, and nothing else did. In the start frame 262 of the 338 world draws are cached; the 76 the game still draws are about the plain course's count. No insert was missed or skipped for a target or texture mismatch in any run | `views.json` per point, `frozen cache tick` lines |
| Logic, the 622-tick script | Plain against live: identical on ticks 0 to 613. Plain against cached (six runs over the builds above, the last three with the mover checks): identical on ticks 1 to 448 and 506 on. Tick 0 is load timing, as before. The respawn ticks 449 to 505 come out one of two ways from run to run, the same two ways plain runs show | `logic_*/state_final.csv` |
| Cost per guest frame on this PC, the same script (median of the 5 s windows in the course) | Plain: 170k vertices, 15.3 ms shading, 24.4 ms of command processing, 37 guest frames a second. Frozen and live: 413k, 33.6 ms, 52.4 ms, 18. Frozen and cached: 176k, 14.9 ms, 27.6 ms, 32. Cached without the mover checks: 159k, 13.4 ms, 24.5 ms, 35. The shading is back to the plain course's; the rest is the cache's own work per draw (draw setup goes from 8 to 11 ms) and the movers the game still draws. Runs vary by about 5% | `fps:` lines in `game.log` |
| Wake-up | The first live draws after a cached actor wakes against its cache: static actors within 0.6 units (a `BlockQuestionCoin`, a lift, the goal pole, `FirstWallA`, a pipe, a note block), so there's nothing to see. The castle flag picks up its wave about 22 units off. A Cheep Cheep that was still cached when it woke jumped 1,106 units, because the game had moved it while it was clipped; that's what the mover check is for. With checks every 90 walks it missed one in one run, so they're every 30 walks now | `vr: woke` lines |
| Wake-up, pictures | A burst of 90 screenshots through the wake ticks (72 on, about 7 s of course time) with the capture camera on. With the cache the game runs fast enough to cover the wakes at ticks 82 to 144 now, but at this size a pop under a few units can't be seen anyway, so the numbers above are the real check | `burst_sheet.png` |
| Replay identity, game camera, cached run | 0, 1, 3 and 1 differing pixels at the four points (start at tick 100, mid 130, ahead 240, far 370). The few pixels are on cached draws, which the capture keeps as raw triangles moved to the camera on the CPU where the frame drew them through `E` on the GPU | `report.json` per point |
| Cached against live, same tick (`SM3DL_VR_CAPTURE_AT`, so both runs capture the same frame) | Same number of world draws and vertices at start and mid (338 and 348; 190,713 and 192,045), and within one draw at ahead and far. In the game camera's view and the orbit views 0.01 to 2.2% of the pixels differ by more than 8 levels. What differs: coins (they keep turning when drawn live and stand still in the cache, so a frozen coin can sit edge-on), one-pixel outlines on a few props, and the far waving flag | `cmp_<point>.png` (live, cached, difference x4) |

### Per model, not per class (2026-11-24)

On the Frame, actors near Mario didn't change on the table: coins stayed after they were collected, blocks didn't break, Goombas stood still. The cache was keyed by the wrong thing. The draw object at `*(actor+0x18)+0x18` belongs to the class, not the actor. One `0x32fcec` call draws every connected instance of a class: in 1-1 one call covers 32 `BlockBrickCoin`s, 20 `BlockQuestionCoin`s, 24 of each flower, and all the coins, signs and Goombas. A kept actor was mapped to its class's draw object, so once one instance of a class was cached, every call for that class was skipped and replaced by that one instance's frozen snapshot. Awake instances next to Mario vanished or froze, on the game's own screen as well as on the table, and a check every 30 walks drew the whole class live for one frame, so they flickered back now and then. That's also what the odd log lines were: a "Coin" whose span held 330 draws from many coins with centres 695 units apart, and `PukupukuLoopRail` "moving while frozen" because its awake siblings were.

How the class draw is laid out: the draw object holds a list of material lists (`+0x28` count, `+0x2c` array), each with entries for every instance (`+0x0c` count, `+0x10` array). An entry's first word is the instance's own model, and `0x32f44c` draws each entry through `0x190f58(shape, model)`. A kept actor's model is the word in its `actor+0x14` block that's also in its class's lists (at `+0x58` to `+0x6c` in 1-1's classes); I found it by scanning both while the game ran (`SM3DL_VR_PROBE_MODELS`, a throwaway probe that's not in the build).

The fix wraps `0x190f58` as well. Inside a class call, a kept actor's shapes get spans of their own and the rest of the call gets actor 0. Once its cache is ready its shapes are skipped and the cached draws go in where its first shape would have been. Each actor decides once per walk whether it's cached, checked or live, so its shapes can't split between live and cached within a frame. Two smaller things on the way: waking forgot only one of an actor's entries, and kept addresses from earlier scenes could point at a new, awake actor. Kept actors from two scenes back (the active camera counts scenes; a course's actors freeze while it loads, still under the map's camera) and kept addresses that now hold another class are forgotten.

| Test | Result | Evidence |
|---|---|---|
| Whose draws are whose | The probe listed the class lists of 17 draw objects in 1-1 and the kept actors on each: every kept actor's model was in its class's lists, through its `actor+0x14` block | `game.log` of the probe run |
| Pictures, the same input script on the old and new build, capture camera on (dist 1.6, pitch 40), screenshots every 30 ticks | Old: the arrow signs, the ? block, the brick blocks, the Goomba beside them and the coins in the stream are missing from the screen around Mario; the bricks flash in at one check frame and go again. New: all of them are there, the Goomba walks, the coins drift down the stream | `cmp_pts1.png`, `cmp_pts2.png`, `new_coin_sheet.png` |
| Logic, the 622-tick script | New build against the plain course (`logic_0b`): identical on ticks 0 to 622 except 449 and 450, the respawn that comes out one of two ways anyway. The old build's run against the plain course: identical | `state_final.csv` |
| Cache stats in 1-1 | 163 to 183 actors cached (234 to 266 draws), about 250 shapes skipped and 6 drawn live a walk, no inserts missed, nothing without P | `frozen cache tick` lines |
| Cost, the 622-tick script on an idle PC, wall time over the same ticks (the `input script done` line) | Plain VR build (`SM3DL_VR_FROZEN=0`): 22.5 s, 27.6 logic ticks a second, about 137k vertices, 12 ms of command processing a frame. Cached per model: 27.1 s, 22.9 ticks a second, about 176k vertices, 16 ms. Emitting the cached draws costs about 0.2 ms a frame (`ms emitting` in the cache line). The 30-walk checks draw every cached actor live now and then; without them (`SM3DL_VR_DIAG_NOCHECK`, measuring only) it's 25.8 s and 164k vertices, so they're about a quarter of the gap. Most of the rest is frozen actors the cache never takes: 11 to 15 kept actors have no model in a class list (`FirstStepC`, `FirstStepD`, `TrickRoomA`, `SignBoard` in 1-1, plus map leftovers) and are drawn live every frame. My first numbers for this build (20 to 23 guest frames a second) were taken while another session ran a 12-job batch on the PC and aren't comparable | `p_plain4`, `p_diag`, `p_nocheck` `game.log` |
| Kept actors with their own draw object | Most of the no-model actors in 1-1 have a different kind of draw object (vtable `0x3d7054`), drawn through `0x335704`, with room for one instance at +0x24 and allocated with the actor's own draw info. Those calls are the actor's alone, so they're cached and skipped as a whole now. In 1-1 that takes 4 actors (`FirstStepC`, `FirstStepD`, `TrickRoomA`, `SignBoard`); the 11 still listed are map leftovers not drawn in the course. Course time 26.9 s before, 26.7 s after, about 7k fewer vertices a frame; captures at the points-script ticks identical | `q_base`, `q_fix1b`, `pic_*` |
| One check a walk in turn instead of every actor every 30 walks (not merged) | Course time 26.4 s, but the captures at three of the points-script ticks lost a grass tuft near the start (185 pixels at most, max difference 216), and the stats show no actor went live for moving, so I don't know why yet. Left out until that's understood | `pair_fix2_zoom.png` |

## 10. Fragment shader variants and the per-eye GPU budget (2026-11-24)

The integration merge (`c095052`) put the Frame speed work and the frozen-actor cache together without a textual conflict, but it wasn't sound as merged. The VR build stopped configuring: `vr_runtime.py` still looked for the old `{lut_tex, nearest_clamp}` binding that `frame_speed.py` had rewritten to the draw's own table texture. And the frozen cache copied its lighting and fog tables from `lut_tex`, the old single shared table, which with pooled per-version table textures is whatever version happened to be current at the flush, not the one the cached draw read. Both fixed in `f3e0580` (cached draws copy their own `DrawRec::lut`). Rechecked after the fix:

| Test | Result |
|---|---|
| Replay identity, game camera, cache on | 1, 10, 1 and 4 differing pixels at the four points (before: 0, 1, 3, 1). The mid point's 10 are isolated pixels on one cached actor, one of them 142 levels off, the rest 2 to 4 |
| Replay identity, cache off (`SM3DL_VR_FROZEN=live`) | 0 at all four points |
| Cached against live, same ticks | 0.6 to 3.3% of pixels differ, 0.5 to 2.1% by more than 8 levels; a turning coin, outlines, an animating item. Cached actors are lit like live ones |
| Check mode (`SM3DL_VR_FROZEN=check`) | Static actors within 0.4 units of their cache, movers caught (a Cheep Cheep 6,500 units off), as before |
| Logic, the 622-tick script | Cached against plain: identical except tick 0 (load timing) and 449 (one of the two respawn outcomes). Check mode against plain: identical except 449 to 505, the respawn split. Same pattern as before |

The fragment shader variants (STEAM_FRAME.md, "Speed path: fragment shader variants") serve the replay too: `replay_pipeline` takes the draw's variant from its pipeline key, so each eye's draws run the same specialised shaders as the flat frame, and the frozen cache's inserted draws keep the variant of the draw they were cached from. The comparison against the uber shader used exactly this path: the frame drawn with variants against its replay with `SM3DL_VR_REPLAY_UBER=1`, 0 differing pixels at the four points at 1x and 3x. The replay still builds its variant pipelines in place (they pair with the replay vertex stage), so a setup new to the replay stalls it once for about 95 ms on the Frame.

What the eyes can cost. On the Frame, with variants, 1-1's main passes cost about 1.04 ms per guest frame at 240x400 and 5.0 ms at 720x1200 (STEAM_FRAME.md). As a line that's about 0.55 ms per frame plus 5.2 ns per pixel. The flat game's own GPU work is about 140 ms a second, which leaves about 850 ms a second for the eyes if the GPU runs flat out. If an eye frame shades like the flat frame per pixel:

| Eye rate | Eye frames/s (two eyes) | GPU per eye frame | Pixels per eye | Square eye |
|---|---|---|---|---|
| 120 Hz | 240 | 3.5 ms | 0.57 M | 760x760 |
| 90 Hz | 180 | 4.7 ms | 0.80 M | 890x890 |
| 72 Hz | 144 | 5.9 ms | 1.03 M | 1,010x1,010 |
| 60 Hz, reprojected to 120 | 120 | 7.1 ms | 1.25 M | 1,120x1,120 |

A full-size eye (around 2,160 square, 4.7 M pixels) would be about 25 ms per eye frame, 6 s of GPU a second at 120 Hz, so the eyes won't fit at panel resolution even with the variants. That estimate is optimistic in one way and pessimistic in another. The table view draws more than the game camera: with frozen actors 1-1 has 340 to 360 world draws against about 80, and from above less of it is hidden, so overdraw goes up. On the other hand the 5.2 ns includes the flat frame's HUD and lower-screen passes, which the eyes don't redraw.

What would make it fit, best first:

- Render the eyes at about 760 to 890 pixels square and upscale. That's 6 to 8 times the 3DS's top screen per eye, close to the pixel count of the 3x desktop mode, and it fits 120 or 90 Hz on these numbers.
- Render the eyes at 60 Hz (the game makes 60 guest frames, logic is 30) and let the compositor reproject to 120. That doubles the budget per eye frame, to about 1,100 square.
- Fixed foveation. Adreno has fragment density maps, but SDL_GPU doesn't expose them, so it'd be a Vulkan-level patch under SDL. At a typical 30 to 50% fewer shaded pixels it buys about one step in the table above, not panel resolution.

I'd measure the replay itself next (two eyes at 760 square on the Frame, through the same trace), since the overdraw of the table view is the biggest unknown here.

## Eye budget decision (2026-11-24)

Option A: the title asks for 90 Hz (its per-app SteamVR rate, set before launch) and draws both eyes every display frame, with no every-other-frame reprojection. The eye size comes from what the replay really costs on the Frame, measured in 1-1 with the table view below (section 11):

| Eye size | GPU per eye pass | GPU busy | fps, missed |
|---|---|---|---|
| 1,120 standing | 1.37 ms | 33% | 90.0, 0 |
| 1,120 running | 1.34 ms | 32% | 90.0, 0 |
| 1,728 standing | 2.00 ms | 45% | 90.0, 0 |
| 1,728 running, leaning in | 2.00 ms | 44% | 90.0, 0 |

So the eyes are 1,728 square, the runtime's recommended size. That's about 5 ms of an 11.1 ms frame on the GPU, game included, which leaves about 55% free. The table view is much cheaper than the section 10 estimate because the cut table and the sky cover most of each eye, and the sky is cheap. Going above 1,728 would still fit on these numbers (about 2.6 ms an eye at 2,160), but that's past what the runtime asks for, so I'd only try it if the picture looks soft. `eye_size` changes it on the next launch.

## 11. The table on the Frame (2026-11-24)

The first headset build put the eye inside the level: 0.45 m per 1000 units made 1-1 room-sized. Now it's a miniature on a table in front of a seated player.

Since 2026-11-25 the square table below is gone: the level fades out with distance around Mario instead, and every actor in the drawn area is awake ("The play area", next). The rest of this list is the table as it was, kept for the history.

- The table is a 0.7 m square. Its top is 0.5 m below the recentred head and its centre 0.6 m in front, so you look down on it at about 40 degrees.
- The level sits on it at 0.25 m per 1000 units, centred on the game camera's target. About 2,800 units around the target fit on the table, which in 1-1 is the stretch the game camera shows plus a bit. Mario is about 2.5 cm tall.
- Past the table's sides, and more than 0.15 m below its top, the level is cut. The replay vertex stage gets five more clip distances, the four sides and the floor as planes, composed with each draw's way back to world space, so each is one dot product with the captured vertex. Planes are exact under clip-distance interpolation, so large ground triangles get a straight cut, which a radius test per vertex wouldn't give. A plain dark base fills the cut, so the cut reads as the edge of a model rather than a hole.
- Why cut rather than fade: a fade would need the alpha in every fragment variant and would still show the rest of the level as a ghost around the table. Keeping only the sky gives a clean silhouette and costs nothing in the fragment stage.
- The sky is the game's own dome, drawn from the head's centre at infinity. Everything else more than 30,000 units from the camera (the backdrop hills, distant clouds, a far flock of birds) is left out: drawn around the head at infinity it hung over the table as giant green pillars and a pink cluster. The dome is told apart by its centroid, which sits near the camera (a sphere around it), where backdrop pieces sit off to one side. Behind everything each course eye starts with a fill of the game's sky colour, the average of the top screen's top row eased in over about 2 s, so a gap in the dome never shows the clear colour.
- The square stays put in the play space and the level turns and scrolls under it, following the camera's heading and target (smoothed as before).
- The course HUD floats over the far edge (below). The old top-screen monitor, 24 cm wide on the far rim, is still there as `hud_mode=monitor`.

What the stray HUD pieces were. The coin and timer counters on the ground near Mario are the course's 3D HUD: perspective draws with no depth target, drawn from outside any camera walk (the log's `src=3`), at the top corners of the game's screen. Their c86..c89 still holds a perspective P, so they passed as world geometry. Perspective draws without a depth test are their own kind now (overlay), kept in the frame and never drawn on the table; 5 to 15 a frame in 1-1. The dark translucent rectangle in the older dumps was the empty HUD-only panel with its dark backing (`hud_panel=2`). It was empty because it only took the 2D draws, and the counters aren't 2D (next section).

The pale translucent sheet over the near ground was fog. The eyes take the fog's depth from the game's own camera (zs / w per vertex, vr_replay.hlsl), and the table draws raw triangles the game clipped, some with vertices behind its camera (w <= 0), where zs / w is garbage and whole triangles fog up white. Those vertices take the near plane's depth now. It wasn't any of the blended draws without depth writes: the f3 dumps drew each of those alone and none was the sheet.

Every world draw, translucent ones included, gets the four sides, the floor and a ceiling (`table_ceiling`, 0.6 m above the top). A dump from 1.5 m straight above shows nothing past the table. What looks like overhang at the near corners in the seated dumps is walls cut flush at the table's edge, seen in perspective from above.

2026-11-25: the frozen cache's draws get the same cut. They're `WORLD` draws whose way back to world space is the cache's `(P_cap V_cap)^-1`, and `draw_list` composes the planes with it like any other draw. I checked it because the step walls at the start of 1-1, the slab past the left side and the ? block off the right side looked like they hung over. The first dump of a run now also writes the left eye with only the cached draws (`yaw0_cached.png`) and with only the live ones (`yaw0_live.png`). In 1-1's start frame the walls and the slab are live; the cache holds the ? block and a grass tuft. A dump from 1 m straight above with the cut on and off (`above`, `abovenoedge`, view `0:-90:0:0.5:-0.6`) shows the cut working: off, the left walls reach about 0.1 m further out and the rest of the course runs on past the square. On, what's left past the square is the walls' height in perspective. They're about 20 cm tall, cut flush at the side plane, and their tops are nearer the eye than the table top, so from the seat they lean out past the edge. The ? block floats above the right edge, inside the square. Nothing changed in the cut. A lower `table_ceiling` would cut tall walls lower, but that changes the look, so I've left it at 0.6.

### The play area: a fade instead of the table's cut (2026-11-25)

After wearing the square table the user asked for a bigger playfield, above all one that doesn't cut off the ground below Mario when he's up high, and for everything that's drawn to move: "If you're going to restrict how much of the playfield is shown, you might as well have all the enemies on-screen moving." They picked no cut at the sides: the level runs on past the table and fades out with distance. That replaces the square, its floor and ceiling cuts and the dark base, and it reverses the 2026-11-24 choice to keep the judge and freeze clipped actors (section 2 and section 9).

What it is now (`src/vr_xr.cpp`, `src/vr_live_gpu.inc`, `src/vr_fade.hlsl`):

- The play area is centred 0.7 m in front of the recentred head (`table_distance`, 0.6 before), its top 0.5 m below the head, at 0.25 m per 1000 units as before.
- The level is drawn in full out to 0.7 m from the centre (`view_radius`, 2,800 units) and fades into the sky over the next 0.25 m (`fade_width`), so it's gone by 0.95 m (3,800 units). That's 1.4 m across in full and 1.9 m with the fade, against the old 0.7 m square (2,800 units across). It was 0.5 and 0.2 until it was widened later on 2026-11-25 ("Wider, and courses with no sky", below).
- The fade is horizontal, a cylinder, so nothing below or above Mario is cut. The level also fades below 0.6 m under the table top (`view_below`, 2,400 units) and above 0.4 m over it (`view_above`, just under eye height), over the same width. Pits read as deep, and nothing tall comes up into your face.
- Nothing past the fade is drawn. Six clip planes make a hexagon just outside the outer radius (planes cut big ground triangles exactly; a radius per vertex would cut them along chords inside the circle), and a draw whose world-space bounds lie wholly outside it, or wholly past the vertical fades, is skipped. The bounds come from each draw's raw vertices through its way back to world space, worked out once per new game frame on the headset thread. In 1-1 that skips about 5% of the world draws; most of the level's big pieces reach into the play area.
- No base, no slab. There's no table edge for one to belong to any more, and a dark shape under the play area would show through pits as a slab. The level just ends in sky.

How the fade is done, and why this way. One fullscreen pass per eye after the level: it reads the eye's depth, puts each pixel back in the play space, and blends the sky over it by how far out it is (smoothstep from the full radius to the outer one). The sky it blends in is the eye's own sky, the game's dome and its two cloud layers drawn alone into a quarter-size picture just before the eye (it's soft anyway). So the level fades into the sky behind it, like fog, with no blending or discard in the level's draws:

- Fog to a flat colour in the fragment variants would mean rebuilding every variant's SPIR-V and the uber shader with a new input, and the flat fill colour shows as a band against the dome's gradient.
- A screen-door dither needs discard in the variants, which turns Adreno's early depth test off (STEAM_FRAME.md, the 85% lesson), and a dither crawls in stereo.
- Real alpha needs sorting and a blend in every variant, and shows the far level as a ghost.
- The pass is per pixel from depth, so each eye fades the same world point by the same amount and there's nothing to shimmer. The quarter-size sky is a little softer than the full-size one where they meet, which doesn't show against clouds this soft.
- What it can't do: a faded wall in front of something nearer the centre hides it behind sky, as fog would. In 1-1 the near-side fade band is the ground under the front of the play area, so it doesn't come up.
- My first version redrew the sky draws over the level with the destination alpha as the blend factor. The sky is three draws, a dome and two blended cloud layers, and redrawn that way each layer replaced the one under it instead of compositing, so the sky behind the fade turned pale yellow (run `p2`). The sky picture replaced it.
- The grass rims along every ledge and the tree's foliage are blended draws that don't write depth. Where one hangs out over the sky, the depth under it is the sky's, so the fade left it at full colour: a one-pixel green line along a faded ledge and a few specks by the tree's foot. Those draws go once more at the end of the eye's pass (2026-11-25), with colour writes off and a depth write on, through a copy of each one's own pipeline key and its usual depth test, so the fade sees their depth. Draws wholly inside `view_radius` less 5 cm are skipped. Their clear parts write depth too, which over the sky only fades sky into sky. A first try drew them into a separate depth-only target with a new empty fragment shader (`p5`), and every blended draw in the game came out with its alpha wrong, the flat screen included, from the moment the eyes started drawing in the course. The build was fine (same sources, same shaders, same configure as the clean run), so it was something at runtime about that extra pass that I didn't pin down. The version that shipped adds no shader, target or pass.

The HUD stayed where the fade couldn't reach it: its groups sat over the far side with their outer corners 2 cm inside `view_radius`, depth-tested against the level. Since 2026-11-25 it floats in front of the level instead and doesn't depend on the play area at all ("The HUD in front", below).

The height follows the ground (`table_transform`). The anchor's height was the camera's target smoothed over 1.2 s, and the table cut the level 0.15 m below it, so up on the step walls at the start of 1-1 the ground below Mario was cut away. Now the anchor's height is the lowest the target has been over the last 2 s, eased in over 1.5 s. A jump is up and down well inside 2 s, so the world doesn't bob; climbing onto a wall or a lift moves it down slowly once Mario has stayed up there, and a drop moves it at once. In 1-1 the game's camera target doesn't even rise with a plain jump (the dumps' `target height` stays at -1000 through a burst of six jumps), so the envelope mostly matters for walls, lifts and slopes. With no floor cut the ground below Mario is always there anyway; the envelope keeps it from sliding around.

Everything drawn moves. The clipping judge's range tests (`0x33013c`, and `0x330134`, which the recompiler inlined) also answer "in range" for an actor within a cylinder around the game camera's target: the outer fade radius in game units plus 600 units for the anchor's lag behind the target, 4,400 units at the defaults (3,400 before the widening), and 6,000 units up or down (`src/vr_camera.cpp`, `in_play_area`). The test reads the actor's position from `r1` (the range test passes it straight to `0x27cb64` with the judge's camera position) and the target from the active camera, in the logic tick, so it doesn't depend on the headset's timing. It's OR'd with the game's own test, so the game's camera and its own reach are unchanged, and actors past the cylinder are clipped as the game does it. The radius follows `view_radius`, `fade_width` and `table_scale` (`xr_wake_units`), so changing the size in the headset changes how far out things wake. `SM3DL_VR_WAKE=0` turns it off and `=<units>` fixes the radius.

| Test (7152eae on the Frame, 1-1) | Result | Evidence |
|---|---|---|
| Logic, the 622-tick script, flat (`SM3DL_VR_XR=0`), with the play area waking actors and without (`SM3DL_VR_WAKE=0`) | Both play through: Mario's position, the camera and the course timer are identical on every tick from 0 to 621, the fall and respawn at 449 included. The logic RNG first differs at tick 82 and differs on 60 of the 623 ticks; the woken run makes 113 calls over the script against 66 without, which is woken enemies doing their own thing. No crash, no stall: 29.6 and 29.8 logic ticks a second over the script | `runs/l1`, `runs/l0` `state.csv` |
| Judge | 10 to 23 range tests a tick answered "in range" by the play area that the game's own test had out, at a 3,400-unit radius | `play area tick` and `clip tick` lines |
| Moving actors near the fade | Six dumps a second apart: the Goomba by the ? blocks walks and turns, the coins in the stream drift down it, a Cheep Cheep leaps | `g1` to `g6`, `g_sheet.png` |
| Mario in the air | Ten dumps 0.3 s apart through a run of jumps: Mario at the top of a jump and the ground under him. Correction (2026-11-25): the eyes drew no shadows at all then, Mario's included, so the shadow in this line was wrong (see "Shadows in the eyes" below) | `j0` to `j9`, `jm_sheet.png` |
| Fade all round, both eyes | Seated at yaw 0 and plus or minus 30, leaning in, from 0.9 m above (`above`), from behind and above (`behind`), and with the fade off (`abovenofade`, the hexagon's cut alone) and everything drawn (`abovenoedge`). Both eyes fade the same places; no ghost of the far level | `runs/p4/dumps` |
| Silhouettes in the fade | Before taking the nearest depth of each pixel and its neighbours, a faded tree left a one-pixel dotted outline in the sky (its edge pixels carry its colour but the sky's depth). After, the outline is gone; a couple of two-pixel specks remain near its foot | `tree_zoom.png` (p3) against `edge_check.png` (p4) |
| Rims over the sky (89ed5fe) | The lean view's green line and the specks at the tree's foot are gone in both eyes. Rim and foliage coloured pixels sitting in the sky, over every dump: 5,876 before, 79 after, and the 79 are level edges that are the same with the fade off. GPU per eye 2.38 ms against 2.36 before, from the trace's eye passes; both runs after the fix had the headset in standby at 10 Hz, so that's a pass time, not a 90 Hz figure | `line_p8_4x.png`, `treefoot_p8_4x.png` (p6 against p8) |

The frozen path is off by default now (`SM3DL_VR_FROZEN=1` brings it back for comparison). With everything in the drawn area awake, a clipped actor is past the fade and isn't drawn, so there's nothing left to freeze, and the cache's own costs (the span bookkeeping, the checks, the second copy of each cached triangle) go with it. The code is still there behind the switch; the draw walk's camera, which the replay needs for every draw's way back to world space, is recorded either way now (it used to be the cache's).

### Wider, and courses with no sky (2026-11-25)

After wearing it the user said 1-2 had no edge fade, and asked for a wider play area for more draw distance.

1-2 starts in stone halls: no sky dome, no backdrop. Its dumps log `0 sky` draws, and the eye pass only turned the fade on when the frame had a sky to fade into, so the perf lines said `faded=0` and what showed at the edge was the hexagon's hard cut, the side walls and the dark block under the floor sliced off on straight lines (run `b1`). The fade now runs whenever the play area does. With no dome, the picture it fades into is just the sky fill, the average of the game's own top row, which in 1-2 is the dark blue of the walls. That's already what the eye shows around the level there, so the level fades into its own surroundings, and there's no gradient for a flat colour to band against. I didn't add a separate colour for interiors: the fill follows the game's view, so a course that goes from halls to open sky gets the dome as soon as one is drawn. Only 1-1 and 1-2 are open in the save I had, so World 1's castle isn't checked; 1-2 is the no-sky case.

The radius, measured in 1-1 with the same route and forced window at three sizes (runs `r50`, `r70`, `r90` of 521fec9, size set with `SM3DL_VR_VIEW_RADIUS` and `SM3DL_VR_FADE_WIDTH`):

| view_radius, fade_width | Gone by | Wake radius | GPU per eye standing | GPU per eye running | Command thread standing | Command thread running | Logic |
|---|---|---|---|---|---|---|---|
| 0.5 m, 0.2 m | 0.7 m | 3,400 units | 2.97 ms | 3.54 ms | 468 to 487 ms/s (5.9 M vertices/s) | 478 to 540 (6.5 M) | 29.9 |
| 0.7 m, 0.25 m | 0.95 m | 4,400 | 3.18 ms | 3.57 ms | 543 to 559 (6.8 M) | 569 to 604 (7.4 M) | 29.9 |
| 0.9 m, 0.3 m | 1.2 m | 5,400 | 3.20 ms | 3.58 ms | 630 to 643 (7.9 M) | 648 to 720 (9.1 M) | 29.9 |

GPU per eye is the level, the fade and the quarter-size sky picture, all the eye's passes, from the trace. The headset was in standby at about 10 Hz in every run (vrserver.txt logged standby the whole time), so these are pass times at standby clocks, not 90 Hz figures, and none of the runs could show eyes at 90 or missed frames. They're higher than the earlier tables' numbers because those took the median eye pass (the level alone); the same figure here is 2.05 ms standing at 0.5.

The GPU hardly cares about the radius: what's added is small and far out in each eye. The command thread does. Every woken actor is drawn by the game and shaded on the CPU, and the wake radius grows with the outer fade radius, so 0.9 m puts it at 720 ms/s running towards the first bridge, against 540 at 0.5. Logic held 29.9 at all three. I took 0.7 m with a 0.25 m fade: 40% more radius and twice the area in full, and it keeps the command thread at about the 600 ms/s it already reached near the bridge at the old size, where 0.9 leaves too little for a busier course. A projection to 90 Hz from the standby pass times (eye work times 90 plus the game's own passes as measured) gives 20% of the GPU free running at 0.5 and at 0.7 alike, and 19% at 0.9; the real 90 Hz run at 0.5 (7152eae) had 37 to 40% free, so standby clocks make the projection pessimistic, and the radius doesn't change it either way.

At the new default with no overrides (3efa3ec, runs `f1` in 1-1 and `f2` in 1-2): 1-1 per eye 2.98 ms standing and 3.51 running, command thread 548 to 554 ms/s standing and 561 to 597 running, logic 29.9, standby again. 1-2 fades in both eyes (`faded` about 190 per 10 s against 0 before) at 2.26 ms per eye. Dumps: 1-2 before and after in `b1` and `a1` (yaw 0, lean, above, plus and minus 30, and further along in `later`), and the new default in `f1` (yaw 0, plus and minus 30, lean, above, running) and `f2`.

### Shadows in the eyes (2026-11-25)

Until 65b419e the eyes drew no shadows, from the first OpenXR replay (a5826ba) on. The game draws its shadows with the stencil: each group of shadow volumes (world draws with no colour writes, depth test on and no depth write, the front and back passes as separate draws) is followed by full-screen quads at w == 1. The volumes reached the eyes and marked each eye's stencil, but the quads, being flat, were classed as HUD and went into the HUD atlas, where the stencil is always 0. So nothing ever read the eye's stencil. The flat game was never affected.

What the quads do, from the draw log's stencil fields (`[vr-draw]`, run `s1`, 1-1):

- The volumes are zpass: depth func greater (the game's depth is reversed), stencil always, increment on the front pass and decrement on the back. Four more draws in the first group (Mario's model, 132 to 894 vertices) use depth func less with increment on depth fail.
- The darkening quad: depth test off, blended, stencil not-equal 0 with the ref 0, keep everywhere. It darkens every marked pixel.
- After the first group, a reset quad: stencil never, replace with 0 on fail, so it clears the whole stencil before the next group.
- Then the quad that looked like a reset (draws 206 and 322 in `f6`): depth func never with depth write on, stencil always and keep on every op. It can't change colour, depth or stencil, so it does nothing at all, here or in the flat game. It sits in a small box partly off the top of the screen.

The fix: a flat draw with the stencil test on is its own kind, `SHADE`. It gets an eye pipeline (no culling), goes into the eye's list right after its volumes, and is drawn with a matrix that stretches its screen box over the whole eye, with no play area planes and no fog. The volumes skip the play area's clip planes, since a cut volume is open and marks the wrong pixels; whole volumes past the outer fade radius are still culled. Plain 2D draws stay HUD, so the HUD atlas doesn't change. The rims' depth pass still comes last.

Mario's shadow when he's high in a jump: in 1-1 the game's own frame shows none on the ground under him at the top of a jump, only the faint jump streak, and the dark shadow at his feet on takeoff and landing. The eyes match. His volumes are long columns in the air (about 1,000 to 4,400 units from the camera in `s2`'s `j2` frame), so this is the game's choice, not something lost in the replay.

| Test (Frame, 1-1, forced render) | Result | Evidence |
|---|---|---|
| Blocks, signs, enemies, Mario | The ? block's shadow on the grass below it, the brick row's, the sign's, the Goomba's and Mario's at his feet, all absent before | `look1.png` (s1 against p8, `j3`) |
| Both eyes | The same shadows at the same spots in the scene in both eyes, through the jump burst | `eyes_j1.png`, `eyes_j6.png` |
| Darkness against the game | The ? block's shadow on grass: green at 0.515 of the grass beside it in the left eye, 0.52 in the game's own frame | `runs/s2/flat/fw.png` |
| Fade edge and the fade off | No darkening in the sky past the cut or in the fade band | `edge_yaw0.png`, `nofade.png` |
| HUD atlas | Unchanged apart from the timer and coin digits | `*_hud.png`, s1 against p8 |
| Cost | Eye passes at 1728 (level plus fade, from the GPU trace): 2.42 ms per eye standing and 2.60 running on 87b5c67 (`s3`), against 2.38 and 2.38 on 89ed5fe (`p8`). All three runs had the headset in standby at about 10 Hz, so these are pass times, not 90 Hz figures. Logic held 29.9 updates a second | `runs/s3` |

### Game frames in VR (2026-11-24)

The first builds drew all 60 guest frames a second in VR, and the game couldn't keep up: in 1-1 with the eyes on it ran 40 to 43 dispatches and 20 to 21.5 logic updates a second, 70% speed, where the flat build holds 59.8 and 29.9. One run took it apart in the same scene (10 s windows):

| What ran | Logic updates/s |
|---|---|
| Eyes and the live capture | 17.9 to 20.3 |
| Eyes, no capture | 20.5 to 22.7 |
| Capture, no eyes | 24.5 |
| Neither | 28.9 |

Both halves cost a lot, and even with neither the VR build sits below 30, because the frozen actors stay drawn. The capture adds about 3 ms of assembly a guest frame on the command thread (the 9 MB raw-triangle copy), and the eyes add about 130 ms a second of end-of-list flush time (the shared queue and SDL's submit lock), with no GPU fence waits behind it. Trimming those wouldn't have reached 30 with headroom.

So in VR the game draws 30 frames a second (`game_frames`, default 30). The 60 fps patch alternates a logic frame and a blended in-between frame; the eyes redraw the newest frame at 90 Hz anyway, so the in-between one buys nothing on the table. Every other top frame is skipped on the GX stream: its command lists are acknowledged without drawing and its memory fills are left out, so its top transfer copies the last drawn frame again and the guest gets its interrupts as before. Counting frames at the top display transfer keeps each frame whole; reading the dispatch and logic counters on the command thread didn't, because it runs behind the game thread.

| 1-1, eyes on at 1728 and 90 Hz | Dispatches/s | Logic updates/s | Commands + list-end flush | Eye fps, missed |
|---|---|---|---|---|
| 60 game frames | 53 to 57 | 26.5 to 28.3 | about 870 ms/s | 90.0, 0 |
| 30 game frames, standing | 59.8 | 29.9 | about 510 ms/s | 90.0, 0 |
| 30 game frames, running | 59.8 | 29.9 | about 510 ms/s | 90.0, 0 |

Exactly 599 top frames drawn and 599 skipped every 10 s. Logic with the 622-tick input script (SM3DL_VR_SCRIPT, the state log keyed by tick from the script's start): 30 against 60 game frames, identical on every tick except 0 and 1, the course timer at load, the same split as section 10. The table's motion is 30 Hz now; head motion stays at 90. (2026-11-25: not so. The eyes still get 60 frames a second; see the next section.)

### Motion between game frames (2026-11-25)

Jumps looked choppy. Measuring it showed the eyes get a new game frame every 16.7 ms, not every 33: with `game_frames` 30 the replay is still fed 60 frames a second (the frames' publish times in the motion log, median gap 16.69 ms, and Mario's position changes on every one of them while he moves). The skip counts two top transfers a dispatch (599 drawn and 599 skipped in 10 s at 59.8 dispatches), so it looks like it leaves out the second of each pair rather than every other frame; I haven't looked at what that second transfer is. It still saves the command thread about 230 ms/s and logic holds 29.9, so I've left it alone; the row above that says the table's motion is 30 Hz is wrong. 60 frames on a 90 Hz display is the choppiness: each game frame shows for two eye frames, then one, then two, so a third of the eye frames repeat the last one and Mario's steps come unevenly.

Drawing more game frames doesn't help and isn't affordable anyway: `game_frames` 60 on the current build drops logic to 20 to 23 updates a second in 1-1 (run `base60`, command thread 775 to 790 ms/s against about 550).

So the eyes blend now (`motion_interp`, default 1, `src/vr_live_gpu.inc`). Each eye frame shows the scene at one time a game frame and a small margin behind now, between the two frames around that time:

- Every world draw of the newer frame is paired with the same draw in the frame before: the same vertex and index buffers, shader, pipeline state, texture and vertex count, and among several instances of one model (the coins, the Goombas) the nearest, paired closest first over all of them. Each frame's vertices are already turned back into world space for the play area's bounds, so pairing costs about 0.4 ms a frame.
- A paired draw gets the frame before's vertices as a second vertex stream and the matrix from that draw's captured clip space to this one's, and `vr_replay.hlsl` blends the two in world space before anything else. Draws that aren't paired (something new, gone or changed) show the newer frame as it is.
- A paired draw whose vertices moved more than 400 units between the two frames, or more than 200 apart from the draw's own move, snaps to the newer frame instead (both scale with the time between them). The restart after a fall goes through frames with no world draws, so there's nothing to pair across it. The table's anchor and heading come from the game camera and blend the same way unless it jumped.
- The shown time runs on a smoothed copy of the frames' publish times, which jitter with the command thread's load. The margin follows how late frames have come lately (each eye frame, how long the next one has been due), falls back 1 ms a second and stays between 2 and 12 ms. The first version had a fixed 4 ms, and frames arrive up to about 8 ms after their place on the smoothed clock: one eye frame in six ran out of frame to blend into and showed the newest as it was (run3, `late`), which is a step again. Now it's 0.2 to 0.3%.
- Both eyes draw the same blend, so there's nothing between them to swim.

How it was measured: the headset was in standby in every run, so the eyes ran at about 9 Hz and I couldn't get real 90 Hz numbers. `SM3DL_VR_MOTION_LOG` writes a row for every game frame (with the motion log on, the eyes take every published frame even in standby) and one for every eye frame; `tools/vr_motion_replay.py RUN_DIR` replays the eye loop at 90 Hz over the logged frames with the same rule, checks the rule against the eye frames the headset really drew, and writes the plots. Same inputs with the blend off and then on in one run (`SM3DL_VR_MOTION_FILE`: the blend is on only while that file exists): four standing jumps (`hold a 10;wait 40` four times), a run forward with two jumps (`hold cup 60;hold cup+a 15;hold cup 45;hold cup+a 15;hold cup 45`) that ends in the pit ahead, and the restart. A pass is no repeated eye frames while Mario moves with the blend on, a step unevenness near 1 unit against about 10 off, and no eye frame blending him across more than 400 units.

| 1-1, Mario through four jumps and a run (90 Hz replay of the logged frames, `run6`) | Blend off | Blend on |
|---|---|---|
| Eye frames in motion that repeat the one before | 33% | 0% |
| How unevenly Mario moves: each eye frame's step against its neighbours' mean | 9.7 units | 1.1 units |
| How old the shown scene is, on average | 8.5 ms | 22.5 ms |

`run5` gave the same picture (32% and 0%, 9.6 and 0.6 units, 8.5 and 20.6 ms). The plots are `motion-height.png` (the whole stretch, off above on) and `motion-jump-zoom.png` (one jump's rise, every eye frame) in each run.

| What | Result | Evidence |
|---|---|---|
| The rule against the drawn eye frames | the 294 blended eye frames the headset drew in `run6` show Mario where the rule puts him to 0.001 units (p99); the two that differ are the log following a different part of Mario between the two frames, not the blend | `motion.csv` |
| Latency | the blend shows the scene 12 to 14 ms later on average (the margin 3.5 to 5.4 ms of it) | `run5`, `run6` |
| Snaps | the fall into the pit and the restart: the frames with no world draws between them leave nothing to pair, and Mario appears at the start without a frame in between. No eye frame blended Mario across more than 400 units. The per-draw snap fires 35 to 140 times per 10 s in 1-1 (`snapped=`) | `run4`, `run5` |
| In-between dumps | both eyes mid-jump (blend 0.43), landing (0.67), running (0.61 and 0.22), standing after the restart (0.80), turned 30 degrees and leaning in: Mario, his shadow and the dust whole and the same in both eyes, the Goombas, the coins and the Cheep Cheep whole, no stretched triangles | `run4/dumps`, `crop_mario_jumps.png`, `crop_right_side.png` |
| Logic and the command thread | 29.9 updates a second, 546 to 565 ms/s, the same with the blend off and on (29.3 to 29.5 in the 10 s with the restart, both ways) | `run4` |
| Headset thread CPU | about 2.0 to 2.2 ms for each new frame (its bounds, world positions, upload and the 0.4 to 0.6 ms pairing) and about 1 ms to record the eyes; at 90 Hz with 60 frames a second that's about 3 ms on two eye frames in three and 1 ms on the third, against 11.1 | `run4`, `run6`, `ingest=` and `record=` |
| GPU per eye at 1728 | `run4` standing 3.28 ms off, 3.17 on, running 2.58 off, 2.61 on; `run6` standing 2.98 and 2.98, running 2.54 and 2.78. Standby clocks, so pass times rather than 90 Hz figures; the blend costs between nothing and a quarter of a millisecond an eye while things move | `run4`, `run6` traces |

What's left: real 90 Hz numbers need the headset worn. The blend is linear, so a jump's top is a little flatter than the game's curve between two frames, which at 60 frames a second is under a unit. HUD, sky and the theatre aren't blended, and the cached frozen actors (`SM3DL_VR_FROZEN=1`) aren't either.

2026-11-25: 60 again, after a CPU profile per thread (STEAM_FRAME.md, "Speed path: where the CPU goes in VR, and the big core"). The command lists and the game's own code form one serial chain on two guest threads, and that chain is what limits logic, not the vertex lanes. With the lists held on the Frame's Cortex-X4, 60 game frames in 1-1 went from 45 to 46 dispatches and 23 logic updates a second to 52 to 54 and 26 to 27 standing, and 48.5 to 53 and 24 to 26.5 running. Still short of 29.9, so `game_frames` stays 30. At 30 the same change takes the command lists from about 555 to about 455 ms a second standing, so there's more room for the play area. `SM3DL_VR_GAME_FRAMES_FILE` (diagnostic runs) switches to 60 while that file exists.

### The floating HUD (2026-11-24)

The monitor was a poor stand-in for a HUD, so the course HUD now floats over the table's far edge as the game's own sprites, in small groups with no panel or frame behind them, like a scoreboard over a diorama.

Why the HUD-only picture was empty. It only took the frame's 2D draws (w == 1), and in 1-1 there are only five of those: three full-screen quads at the screen's centre with no depth test (fades) and two strips at the edge. The coin counter and the timer are overlay draws, 10 perspective sprites at the top corners (the f6 draw log, `[vr-draw] ... overlay ... ndc=0.86 ±0.7`). So the HUD texture now takes the overlay draws and the 2D draws.

How it's built (`vr_live_begin`, `src/vr_live_gpu.inc`):

- One atlas, 1200x840, made once per new game frame while a course shows. Its top 1200x720 is the top screen's overlay and 2D draws re-rendered at 3x in the game's own clip space (a quarter turn to upright, as the 2D draws had), so the sprites are rasterised at 3x, not scaled up from 400x240.
- Under it, 882x120, is the lower screen's course strip that the widescreen layout already builds (`course_hud_gpu.inc`: Star Medals, the reserve item with its 3D model, lives, the level label), turned upright. The headset turns the strip on (`enable_course_hud`) every frame in floating mode. The strip only publishes on lower-screen frames that drew it, so the last one is held for 0.3 s.
- Into the transparent atlas the sprites blend with a source alpha factor of one, so it comes out premultiplied, like the strip.
- It has mipmaps and the HUD quads sample it trilinearly. Each eye has about 600 pixels per radian at its centre (10.5 per degree), so from the seat a 3x texel is smaller than an eye pixel; without mips the digits would shimmer.

The groups, cropped from the atlas by 3DS pixel rectangles (`vr_xr.cpp`, render_eyes):

| Group | Crop | Size at hud_scale 1 | Centre x |
|---|---|---|---|
| Left: coins, lives under them | top: the coin counter's overlay draws (4,0 64x33 in 1-1); strip 140,0 78x40 | 9.8 x 9.1 cm | -0.281 m |
| Middle: Star Medals and the reserve item | strip 0,0 134x40 | 16.8 x 5.0 cm | 0 |
| Right: timer | top: the timer's overlay draws (313,0 86x33 in 1-1) | 10.8 x 4.1 cm | +0.276 m |

The top crops follow the counters (2026-11-25). Each frame, every overlay draw's extent on the screen goes through the atlas pass's quarter turn, and the small ones near the top are taken, left half for the coins and right half for the timer, with a pixel of margin. When the game hides the coin counter, as it does while Mario runs, the left group is just the lives. The strip crops stay fixed, since `course_hud_gpu.inc` puts each part at a fixed place along the strip (in 1-1 the medals are at 5 to 78, the reserve slot at 96 to 126, the lives at 157 to 208 and the level label at 225 to 286).

What was wrong before 2026-11-25. The first build's groups took the lower screen's green bar and its level label, and the middle group never showed:

- The lower screen draws into the same 400-row target as the top screen, so its draws came along with the top frame's (30 "hud" draws a frame instead of 5). The atlas drew the whole lower screen, stretched to 400 wide, under the counters, and the fixed crops cut "W1-1" and its bar in half. Draws whose viewport is the lower screen's are dropped from the frame now. That also keeps the reserve item's model, which is drawn on the lower screen, off the table.
- The strip never reached the atlas. With `game_frames` 30 the skipped frame's lower transfer publishes no strip (nothing was drawn) a moment after the drawn one publishes it, before the headset reads it. The strip is taken at the transfer that publishes it (`vrl_lcd`) and held for 0.3 s.
- Once it did, the atlas pass's scissor still cut it off: `draw_list` leaves it at the top screen's 720 rows. The strip draw sets its own now.

Evidence: run `h2` of 1843f31, the atlas (`yaw0_hud.png`) and the HUD cropped from every eye dump at full resolution (`crops/`). A dump line gives the crops and whether the strip was in (`[vr-dump] <name>: hud strip 1, coins crop ...`).

Where it sat until 2026-11-25 (it's in front of the level now, next section):

- 1.25 mm per 3DS pixel (`hud_scale` 1). The counters' digits are about 17 pixels tall, 21 mm, about 1.1 degrees from the seat, and a line of the counter is about 2.2 degrees. The floor I aimed for was 0.5 degrees a line.
- The groups' top edges sit 0.14 m above the table top (`hud_height`), 0.03 m behind the far edge (`hud_distance`), so they're at the far edge's depth and don't fight the stereo. Each group turns about world up to face the head and leans back to face it (about 20 degrees at the default table). From the seat their lower edge is about 3 degrees above the far edge, clear of the table top; only scenery taller than about 14 cm right at the far edge sits behind them.
- The groups go with the table (its distance, height and size), not with the head. The level near the far edge still depth-tests against them.
- The quads are drawn with the panel pipeline after the table, with no backing (`min_alpha` 0).

`hud_mode=monitor` brings back the old monitor and `hud_mode=off` shows none. Menus, the pause and the course map stay on the flat panels.

### The HUD in front (2026-11-25)

After wearing the play area the user said the HUD "should be seen between you and the play space, not behind it, because it gets frequently covered that way", that it "has clipped background elements that should be made transparent", and that there was no way to use the reserve item.

Where it is now (`vr_xr.cpp`, render_eyes, and `vr_live_eye` in `src/vr_live_gpu.inc`):

- The groups float 0.6 m from the recentred head (`hud_range`) with their top edges 12 degrees below straight ahead (`hud_pitch`), so about 0.13 m below eye height and 0.59 m out. In the room that's above the near half of the play area; from the seat it's over the sky past the far side. For comparison, the far edge of the full radius is 22.6 degrees down, the fade's outer edge 19.7 and Mario at the centre 35.5. The groups reach 2.5 to 4.6 degrees below their top edge (the coins with the lives under them is the tallest).
- They're laid out by angle: the outer edges 15.5 degrees either side, each group turned to face the head as before. `hud_scale` 1 is 1.1 mrad per 3DS pixel, the size they had from the seat over the far edge (0.66 mm a pixel at 0.6 m). Nothing about them depends on `view_radius`, `table_distance` or `table_height` any more, so a wider or moved play area leaves them where they are.
- They're drawn last, in the fade's own pass, with no depth test (a copy of the panel pipeline without a depth target). The level can't cover them and the fade can't touch them. They're nearer than anything they cover, so the stereo agrees with the overlap. It adds no pass.
- Lean right up to them and they fade out, from 0.3 m to 0.18 m between the eye and a group, so they never fill your view. The lean dump (0.15 m in, 0.08 m down) is about 0.44 m away, so it's untouched.

The reserve slot was the clipped background. With an item in the box, the strip's slot is copied from the lower screen's finished picture (so the model keeps its depth and animation) inside a radius of 65 lower-screen pixels. That's an opaque disc of the lower screen's white backdrop, and the slot's ring runs out to about 72 (the grey edge at 66 to 72 in a flat screenshot), so the cut went through the ring. With the floating HUD on, the copy stops at a radius of 54, just inside the ring (its inner shadow starts at 56.5 to 59), so the ring always comes from its own sprite, white or gold, and the copy only carries the model. Inside that, a backdrop pixel (all channels above about 0.93 and within about 0.04 of each other; the backdrop is 247 to 255 with a faint dot pattern) goes transparent only if the backdrop runs unbroken from it out to the copy's edge, checked every 2 pixels along the line from the slot's centre, premultiplied. So white that the item surrounds, like a spot in the middle of the Super Mushroom's cap, stays. White that touches the item's outline still goes, since nothing in the flat picture tells it from the backdrop. The flat widescreen layout keeps its disc. `SM3DL_VR_SLOT_TEST=1` copies the empty slot through the key too (2026-11-25: the key, its radius and the test are in `.claude/scratch/r6/vr-hudfront/scripts/keysim.py`, which runs the old and new key on a real lower-screen frame and a painted stand-in item; nobody has a real filled-slot frame yet). The rest of the groups had nothing cut off: the counters and the strip's sprites are already transparent around them (`*_hud.png`).

The reserve item button. D-pad Up was bound on the Frame profile (the runtime accepted all 20 bindings, D-pad included) and the tap path works in the headset build: 24 `pad-up` presses a run found the slot ready every time, before and after, and the press goes through the same `ReserveTap` as the flat port's D-pad Up, a touch on the slot for 110 ms. I didn't find anything broken there. It's just awkward, the left thumb has to leave the stick. The right bumper uses the reserve item now, with a 25 ms tick on the right hand. The 3DS game has no ZR, so nothing's lost, and D-pad Up still works.

| Test (Frame, 1-1, forced render; `b1` is 851acbb, `a2` is 0ece20b with `SM3DL_VR_SLOT_TEST=1`) | Result | Evidence |
|---|---|---|
| Covered | Before, the yellow block near the far side covers the timer in `run` and `after`. After, nothing covers any group in any dump: they sit over the sky above the level's far side | `runs/b1/sheet_crops.png` against `runs/a2/sheet_crops.png` |
| Both eyes, yaw 0 and plus or minus 30 | All three groups whole and on the same row in both eyes, the right eye's about 116 pixels left of the left's (they're at 0.6 m, the level further) | `a2/crops/*_hud.png`, `yaw0_eye1_hud_box2.png` |
| Lean and above | Leaning in, the groups are at the top of the view, clear of Mario. From straight above they're edge-on and nothing of the level is hidden | `a2/lean_above_b1_a2.png` |
| The reserve slot's key | The first key (radius 74, colour only) left a doubled grey outline around the empty slot and would have cleared every white part of an item. Replaced on 2026-11-25 by the radius 54 copy with the connected key above | `a2/slot_both.png` (b1 on top), `r6/vr-hudfront/k/` |
| Reserve tap | `pad-up` 24 of 24 ready in both runs. The new binding: the Frame profile took all 20 suggestions (bumpers included). Nobody pressed the bumper, and I couldn't get an item into the box, so the drop itself is for the wear test | `vr-lines.txt` |
| Cost | Fade pass, where the HUD now draws: 0.20 to 0.22 ms standing, 0.22 to 0.24 running. The level pass, which lost the HUD's quads, went from 2.48 to 2.61 and 2.71 to 2.93 between the two runs, which I read as run-to-run spread. Per eye 2.68 to 2.84 ms standing, 2.92 to 3.16 running. Both runs had the headset in standby at about 9 Hz, so these are pass times, not 90 Hz figures. Logic held 29.9 updates a second | `trace-*.json.gz` |

### The theatre: 3D scenes that aren't play (2026-11-25)

After wearing it the user said the world map was janky and that cinematics should play on a 3D theatre screen instead of as the table. Until now every frame with a camera and 20 or more world draws went to the table, so the title screen and the world map were drawn as a miniature anchored to whatever their camera did.

What the map looked like on the table (run `r1`, `maptab1..3`): the map has no sky dome, only a green clear colour, so the room filled with flat green, and the map itself was a thin checkerboard strip about 1.4 m across with Mario, the level nodes and the signs a few millimetres tall. Its labels (W1-1, the lives) are overlay draws, so they were left off. Nothing was broken in the replay; it's a scene laid out for one fixed side-on camera, and as a miniature it has nothing to show. On the theatre it's the game's own picture, labels and background included, with depth. I didn't build a steady miniature of the map: it would still lose the labels and the background, and it's one camera shot by design.

How it works (`src/vr_xr.cpp` render_eyes, `vr_live_theatre` in `src/vr_live_gpu.inc`):

- Each game frame is flat (no camera, or under 20 world draws: menus, the course card), play (the table), or a 3D scene that isn't play (the theatre). The view changes after three game frames of the same answer (ten for flat, as before). Every change goes black for 0.25 s and fades in over 0.35 s, drawn over each eye last.
- The screen is 3.6 m wide (5:3, the top screen's shape) at 3 m, straight ahead at eye height in the play space: about 62 by 39 degrees from the seat. The rest of the eye is the flat panels' dark grey.
- Each eye gets its own 800x480 picture, replayed from the newest game frame: every kind of draw in frame order (world, sky, backdrop, the shadow volumes and quads, overlay and 2D), turned upright as the HUD atlas is. World, sky and backdrop draws go through `E = S R P T P^-1`: the draw's own P (kept per draw now), an eye offset T in the game's view space, the quarter turn R, and a sideways shift S of the picture. The 2D draws, the overlay draws (counters, the game's own fades) and the shadow quads stay on the screen plane, so the game's fades and HUD show as the game drew them.
- The pair: far away the two pictures are `cinema_separation` (64 mm) apart on the screen, so the horizon looks far away; T brings them together at half the game camera's distance to its target (eased over 0.5 s through cuts). So Mario and nearly everything else sit behind the screen, as the playbook asks (positive parallax only). On the map that's 375 units, on the title 4,750.
- The sign: my first version moved the left eye's points toward the picture's +x, and the right picture came out 14 px left of the left one at the horizon, which puts the scene in front of the screen (`r1` dumps). The pair is swapped against the replay's NDC x now.
- Why not the game's own stereo: the second eye iteration (the 3D slider path) doesn't run in this port (section 1), and if it did it would be a second guest draw pass on the CPU, which already sets the 30 Hz budget. The replayed pair costs nothing on the guest side.

Telling play from the rest is game state, not a heuristic: whether the course timer is running. That's the word at `+0x18` of `*0x3e23c4`, `+0x14`, `+0x1c`, `+0x90`, `+0x1b0`, `+0x24`, the chain the state log already reads the course timer through (`log_tick`). The chain resolves in every scene, but the word is 0 on the title, the world map and the menus, and non-zero from 1-1's first frame on. It's read at the top of each dispatch (`vr_play_state`, `src/vr_camera.cpp`). So play means "a course is running": the course start, the pause and anything else inside a course stay on the table, as before. The table only gives way to the theatre after 3 s of "not play" (90 game frames, against 3 for the other changes), in case the timer reaches 0 a moment before a course ends (the time bonus at the goal).

Two signals I tried first and dropped. Call probes (every guest call for four dispatches, `SM3DL_VR_TRIGGER_DIR` with a `calls_<name>` file) at the title, the map and four points of 1-1 found 208 functions that ran at all four 1-1 points and at neither the title nor the map. I took `0x26df08`, once a logic tick; in `r2` it stopped for about 4 s while Mario ran (ticks 5975 to 6100) and the view went to the theatre mid-play. Then the timer object's pointer itself, which turned out to be non-null on the title too (`r3` put everything on the table). The heap dumps (`heap_<name>` files) also show game globals that are 0 outside a course and set inside it (`0x3ef688`, `0x3f388c`), but they look like statics set the first time a course loads, so I didn't trust them to go back to 0 on the map.

What's there to show, and what I couldn't reach:

- 1-1 has no intro flyover in this build with this save. Entering it shows the 2D "WORLD 1-1" card (flat panel), then play starts with the timer running: 498 at the first course frame (`r1` screenshots `i1` to `i16`).
- The title screen is a 3D scene and goes to the theatre.
- The opening story and the Bowser and castle scenes aren't reachable unattended from the W1 seed save. By the rule, a scene that runs outside a course goes to the theatre and one that plays inside a running course stays on the table. Neither is verified.
- The flagpole isn't reached by any script yet. It's inside the course, so by the rule it stays on the table, with the 3 s hold for the time bonus; unverified.

| Test (Frame, forced render from a synthetic seated head, headset in standby at about 10 Hz) | Result | Evidence |
|---|---|---|
| The map on the table, before | A flat green void with a thin checkerboard strip; the labels left off | `r1/dumps/maptab1_eye0.png` |
| Title and map on the theatre, both eyes | The game's own picture on the screen, labels and background in | `r4/dumps/title_eye*.png`, `map_eye*.png`, `*_screen*.png` |
| Stereo on the screen (`disp.py`, both pictures per band of rows) | Map: far rows 13 px apart (64 mm is 14.2 px), the rows nearest the camera 0 to 7, the right picture to the right. Title, all at the camera's target: 7 px everywhere | `r4/dumps/map_screen*.png`, `title_screen*.png` |
| Mode switches, title to map into 1-1 (f0529bd) | Theatre (title), flat (menus), theatre (map), flat (course card), table from the first course frame, then no change through standing, running, three jumps, the pause and after it | `r4/vr-lines.txt` |
| Course timer word per logic tick | 0 on every tick before 1-1, never 0 after | `r4/dumps/state.csv` |
| Logic | 29.9 updates a second in 43 of 47 windows, 29.7 or 28.8 in the others (loads and dump windows) | `r4/vr-lines.txt` |
| GPU per eye at 1728, theatre (map) | 1.72 ms for the eye's picture plus 0.31 ms for the eye pass | `r4/trace-map.json.gz` |
| GPU per eye at 1728, 1-1 table | 2.95 ms standing, 3.38 running (level plus fade). The same script on hudfront's base run gives 2.67 and 2.94, my r1 2.61 and 3.14: the table path is unchanged and runs differ by about 10% | `r4/trace-standing.json.gz`, `trace-running.json.gz` |

These are standby pass times at about 10 Hz, not 90 Hz figures.

Diagnostics added for this: `SM3DL_VR_DUMP_FILE=<path>` (a dump of both eyes when the file appears, named by its first line, `<name> [yaw pitch x y z]` for the synthetic head; in the theatre the two pictures too, as `<name>_screen0/1.png`), `SM3DL_VR_THEATRE_FILE=<path>` (3D frames go to the theatre while the file exists) and `SM3DL_VR_TRIGGER_DIR=<dir>` (`heap_<name>`: the guest's globals and heaps, committed pages, into the dump dir; `calls_<name>`: the call probe for four dispatches).

### Keys and defaults

In `<data dir>/vr.ini`, each overridable with `SM3DL_VR_<KEY>`:

| Key | Default | What it does |
|---|---|---|
| table_distance | 0.7 | metres from the head to the play area's centre (0.6 before 2026-11-25) |
| table_height | -0.5 | metres from the head to the table top (the ground Mario's been on) |
| table_scale | 0.25 | metres per 1000 game units |
| view_radius | 0.7 | metres from the centre the level is drawn in full (2,800 units; 0.5 before the widening on 2026-11-25) |
| fade_width | 0.25 | metres it fades into the sky (or the course's background colour) over, past view_radius and the two below (0.2 before) |
| view_below | 0.6 | metres under the table top before the level starts to fade |
| view_above | 0.4 | metres over the table top before it starts to fade |
| view_fade | 1 | 1 fades the level out past those, 0 draws all of it (diagnostics) |
| table_yaw | 0 | degrees on top of the camera's heading |
| (retired) | | table_size, table_depth, table_ceiling and table_edge went with the square table on 2026-11-25; an old vr.ini that still has them is fine, they're ignored |
| eye_size | 1728 | eye pixels, square (next launch) |
| eye_rate | 0 | 0 draws every frame; 60 draws every other frame at 120 Hz |
| game_frames | 30 | guest frames drawn a second while the headset is on (30 or 60) |
| motion_interp | 1 | 1 blends scene motion between game frames at the eyes' rate (Mario, enemies, the table's anchor), 12 to 14 ms behind; 0 shows each game frame as it comes. Added 2026-11-25 |
| snap_angle | 30 | degrees per table snap turn |
| snap_ease | 0.08 | seconds: a table turn starts at full speed and eases into place over about three times this (0.25 s); 0 snaps at once as before. Added 2026-11-25 |
| move_relative | 1 | 1: the left stick moves Mario relative to where you stand (from your head toward the play area's centre, or your facing when you lean over the middle); 0: relative to the game camera, as on the 3DS. Added 2026-11-25 |
| hud_mode | floating | floating: the course HUD in front of the play area; monitor: the whole top screen on a small monitor on its far side; off |
| hud_range | 0.6 | metres from the recentred head to the floating HUD. Added 2026-11-25 |
| hud_pitch | 12 | degrees below straight ahead to the HUD's top edge. Added 2026-11-25 |
| hud_scale | 1.0 | 1 is 1.1 mrad per 3DS pixel (0.66 mm at hud_range 0.6), the counters' digits about 1.1 degrees tall |
| (retired) | | hud_height and hud_distance went on 2026-11-25 when the HUD moved in front; an old vr.ini that still has them is fine, they're ignored |
| cutscenes | cinema | cinema: 3D scenes that aren't play (the title, the world map, scenes outside a course) on the theatre screen; immersive: on the table as before. Added 2026-11-25 |
| cinema_distance | 3.0 | metres from the head to the theatre screen |
| cinema_width | 3.6 | metres, the theatre screen's width (its height follows the top screen's 5:3) |
| cinema_separation | 0.064 | metres apart the two eyes' pictures sit on the screen for things far away; 0 is a flat picture |

### Controls

| Frame controller | 3DS or table |
|---|---|
| Left stick | Circle Pad |
| A, B | B, A (jump) |
| X, Y | Y, X (run and grab) |
| Left trigger | L (crouch) |
| Right trigger or right grip | R (crouch) |
| Left bumper | ZL |
| Right bumper | Reserve item, with a short tick (2026-11-25; the 3DS game has no ZR) |
| Menu | Start |
| View, short press | Select |
| View, hold 1 s | Recentre |
| D-pad | D-pad; Up also uses the reserve item |
| Right stick left or right | Turn the table by snap_angle, easing into place |
| Left grip held, right stick left or right | Table scale |
| Left grip held, right stick up or down | Table higher and farther, or lower and nearer |

Changes from the right stick are saved to `vr.ini` a second after you let go.

### Wear test

Seated, about 10 minutes in 1-1 (2026-11-25, the play area):

1. Launch SM3DLFrameVR, sit, and hold View for a second once the course shows to recentre.
2. Check the play area: the level around Mario should be drawn in full about half a metre each way and fade into the sky past that, with no edge, no slab under it and nothing hanging in the sky past the fade. Turn your head and lean in: the fade should stay put on the level and look the same in both eyes, with no shimmer or crawl.
3. Climb the step walls at the start of 1-1 and stand on top for a few seconds, then jump off. The ground below should stay in view the whole time. The world should sink slowly once you've stood up there for a couple of seconds, and not bob with each jump.
4. Look for shadows: under the ? blocks and the floating brick rows, under Mario when he stands and as he lands, and under the Goombas. They should sit on the ground in the same place in both eyes, about as dark as on the 3DS.
5. Watch the enemies and coins near the fade: the Goombas should walk and the coins in the stream drift. Nothing on the table should stand still in a pose and then jump when you get near.
6. Play the first half of 1-1. Note anything that pops, flickers or behaves oddly now that enemies wake earlier (a Goomba walking off somewhere strange, a lift out of step), and anything tall that comes up too close to your face near the front.
7. Try the left grip with the right stick for scale and height, and snap turns. Say whether the drawn area feels big enough and the fade wide enough (`view_radius`, `fade_width` in `vr.ini`; a bigger scale wakes things further out too).
8. Check the HUD (2026-11-25): it floats in front of the play area, above its far side from the seat, with coins and lives on the left, Star Medals and the reserve item in the middle, the timer on the right. Nothing in the level should ever cover it. Lean in over the play area and it should stay clear of Mario. Say whether the numbers read at a glance and whether it sits at a comfortable height and distance (`hud_range`, `hud_pitch` and `hud_scale` in `vr.ini`).
9. Get a power-up into the reserve box, then press the right bumper: you should feel a tick and the item should drop. The slot should show just its rim and the item, no white disc, and the item's white parts (the mushroom's spots) should be whole.
10. The theatre (2026-11-25): from the title and on the world map you should see the game's own picture on a big screen about 3 m ahead, with depth behind it, and a short fade through black whenever the view changes (title, menus, map, the course card, the course). Walk Mario around the map for a bit. Then play into 1-1 and on to the flagpole: the table should stay through the whole course, the goal and the time bonus included, and only go back to the screen on the map. Say whether the screen's size and distance feel right and whether the depth is comfortable (`cinema_width`, `cinema_distance`, `cinema_separation`; `cutscenes=immersive` turns the theatre off).
11. Motion (2026-11-25): jump on the spot and run, and watch Mario, the Goombas and the coins. Motion should be even, with no stutter in a jump's rise and fall. Then set `motion_interp=0` in `vr.ini`, relaunch, do the same and say which is better and whether the blend's slight lag (12 to 14 ms) shows. Fall into a pit once: the restart should cut straight to Mario at the start with nothing sliding across.
