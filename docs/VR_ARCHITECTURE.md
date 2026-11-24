# VR architecture

The goal is a miniature world. The level and Mario sit on a play table in front of you, each eye gets a real 3D render from the head's pose, game logic stays at 30 Hz, and the headset runs at 90 or 120 Hz. This doc covers what the code does today (facts with references, verified 2026-11-24 unless noted), what I'd build, and what's still open.

Reference roots: `cw/` is Clockwork `3047d9e` (`runtime/src/...`), `alon/` is the 60 fps patch `eab11f6` (`patch/...`), and bare paths are this repo. EUR addresses are given where the relocation maps them (`tools/relocate_alon.py:57-66`: text +8, except `0x11abf8` → `0x11abfc`).

## Short answer

Per-eye 3D rendering doesn't need a rewrite. Every triangle reaches the host GPU as clip-space vertices, and the projection that produced them sits in a fixed uniform block, so each draw's clip space can be undone and re-projected per eye with one 4x4 matrix in the vertex shader. The hard parts are elsewhere: what the game culls, interpolating retained frames to headset rate, getting SDL_GPU onto an OpenXR swapchain, and CPU vertex shading cost on the Frame.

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
- So eye-space positions can be recovered per draw from what the runtime already has: `eye_game = P⁻¹ · clip`, with P read from `c0..c3` at the draw. With the game camera's view `V` (the 3x4 at `cam+4`), `world = V⁻¹ · eye_game`.

### The game's own stereo

- The game builds its left and right eye cameras from the central LookAt camera in USA `0x265b88` / EUR `0x265b90`, which takes the camera and the separation parameters (`alon/research/camera_stereo_helper.py:1-5`, `render-patch.arm.s:508-517`). The patch replays that call after blending, so both eyes follow the interpolated camera.
- It's two full draw passes, each with its own PICA stream. `camera_thunk` at USA `0x162e80` / EUR `0x162e88` sits in a two-iteration eye loop, and the left draw starts at USA `0x11abf8` / EUR `0x11abfc`. The port's GSP code already tells the right-eye display transfer apart from the left one and keeps it off screen (the `DisplayTransfer` replacement in `tools/prepare_runtime.py`, `hidden_eye`).
- The config block for the stereo camera is filled with defaults (`cw/hle/cfg.cpp:53`). What the eye separation and focal parameters mean inside `0x265b90` hasn't been disassembled yet.

### Camera

- Active camera: `*(*(*(*0x3e23c4+0x54)+0x20))`, accepted with vtable `0x3d9628` (LookAtCamera), view 3x4 at `+0x04`, pos/at/up at `+0x34/+0x40/+0x4c` (`render-patch.arm.s:171-251`). The patch's data addresses aren't relocated, and the EUR build works with them, so they hold for EUR.
- The patch's research builds shifted the camera's position and target only during the render stage, then called LookAt and the stereo setup again (`alon/research/camera_helper.py:84-93`). That's a working precedent for a render-only camera that logic never sees.
- Near, far, FOV and the projection's source fields haven't been located yet.

## 2. Culling

- Inside the game: not located yet. The patch touches no culling code (`alon/research/build_glove_scale_candidate.py:178` is only a risk note). The README says 21:9 "can reveal scenery edges or objects outside the original camera view", which tells us the game culls to its own view.
- Guess: models are frustum-tested against the logic camera, and some actors may also stop updating or drawing out of view or by distance. That's common in this engine family, but I haven't checked it for this game.
- In the runtime: the triangle path drops back faces by screen-space winding before upload (`cw/video/gpu/gpu.cpp:1376-1385`, plus the port's visible-part variant in `tools/prepare_runtime.py`). Seen from another eye that test is wrong, so the replay has to redo the cull on the GPU after the eye transform, and the CPU cull has to be skipped for captured draws.
- 21:9 widening is clip-space only. Draws to a wider shadow target get their clip y scaled (`cw/video/widescreen.cpp:1-9`, `cw/video/gpu/gpu.cpp:1353-1371`). It never changes what the game submits, so it's no help for off-view geometry.
- What the tabletop needs: the game must submit everything on the table, not just what its camera sees. The lever I'd use is a render-only capture camera set through the same hook the patch uses (section 4). A wider, pulled-back camera changes the game's own culling and its projection together. The replay inverts whatever projection was used, so a wider P costs nothing downstream.

## 3. Timing today and what it means for 90/120 Hz

- Logic: 30 Hz (`root_entry` gate). Render: 60 guest frames a second with blended camera and skeletons.
- Clockwork's own interpolation (`cw/video/gpu/gpu.cpp:874-1040`) works in clip space. It matches draws across frames by a key (target, texture, triangle count, pipeline, shader entry), picks the nearest centroid among equal keys, matches triangles by their index before culling, lerps per vertex, and treats big screen jumps as cuts. The port's coherent variant (`src/transform_coherent_gpu.inc`, `tools/prepare_runtime.py` `transform_coherent_draws`) keeps stencil shadow volumes and solid geometry in the same phase. Both are off while the 60 fps patch drives frames.
- For VR, clip-space lerping is only right while the camera is fixed. Interpolation has to happen in table space: undo each frame's own `P⁻¹ V⁻¹`, then lerp. The matching machinery (keys, `tri_ids`, centroid tiebreak, jump cut) can be reused as is.
- Guest frames come at 60 Hz, so headset frames at 90 or 120 Hz fall between two retained guest frames. A display-time scheduler picks the pair and t (playbook `architecture-and-timing.md`, the F-Zero X scheduler). The head pose is applied per headset frame, so head motion never waits on the game.

## 4. Proposal

### 4.1 Pipeline

1. Render-only capture camera. In the patch's camera hook (after its blend, before LookAt and the stereo call), swap in a table camera: centred on the play area, pulled back and up, with a wide FOV, so culling keeps everything on the table. Logic, input direction and the game's camera AI still see the real camera, because the hook restores it at stage 0 of the next dispatch, the same way the patch restores its midpoint. Keep the right-eye pass off (feed zero separation, or skip the second eye iteration) so we don't pay for two CPU-shaded passes.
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

- Course HUD (coins, timer, score, lives, plus the port's Star Medal and reserve row from `src/course_hud_gpu.inc`): the 2D draws of the top frame go to a HUD texture, shown on a slim panel standing at the far edge of the table and facing you. It stays readable without covering the level. The port already separates and arranges these draws for widescreen (`course_hud.h`, `course_hud_gpu.inc`), so the classifier exists.
- Menus, the world map, cutscenes and the title: mono, on a flat panel in front of the table (the playbook's `StereoWanted` rule), with a one-shot log line naming why a scene went flat.

### 4.4 The touch screen: three options

How it works today: the game draws the bottom screen through the same PICA path into a 320-row target (`cw/video/gpu/gpu.cpp:994` keeps the 320-row target out of interpolation). The frontend shows it as an LCD texture. Touch reaches the game through HID shared memory as one x,y point plus a pressed flag (`cw/hle/hid.cpp:76-84`). The port maps D-pad Up to a tap on the reserve item slot during a course (`src/course_touch.h:57-61`), and its pause menu has a controller path (`src/course_pause_menu.h`).

A. A handheld screen on the left controller. The bottom screen sits on a small tilted panel just above the left hand, like holding the lower half of the handheld. The right hand taps it with a fingertip poke or a short ray. This is the most direct and always there, and it fits the toy-world feel. It costs a glance down and a two-handed tap. It suits occasional use, which matches this game.

B. A console strip on the near edge of the table. The touch screen lies as a panel along the edge closest to you, angled up, like a control deck on a diorama. Tap it with a ray from either hand. It's always in your peripheral view and needs nothing in your hands, but it takes up table space in front of the level, and reaching it means pointing downward.

C. No permanent screen. The panel appears only when the game needs touch: a pause or menu scene, or any non-course scene with bottom-screen draws (the port already scans for these, `src/course_touch_scan.inc`). It shows in front of the table and goes away afterwards. Everything else stays on buttons: the reserve item on D-pad Up, which already exists. This is the cleanest view, but it depends on the scene detection being right, and anything that needs a tap mid-course has to have a button.

My lean is C with A as the fallback toggle, but this is the user's call.

### 4.5 Build order

1. Desktop capture and replay with no headset. On the x86 build with a real Vulkan GPU, capture one course frame and replay it offscreen. First with `E = identity`: it must match the game's image pixel for pixel. Then with a synthetic orbiting eye, yawing 0/90/180° around the table anchor. This is the first milestone. It proves eye-space recovery, the draw classification, GPU back-face culling and how much the game culls, all as images. Also diff against the game's right-eye pass.
2. Capture camera in the patch hook. Widen and pull back, then repeat the yaw captures to see what's still missing. If the game culls by distance or by actor, find that code next.
3. Table-space interpolation with the scheduler, measured at 120 Hz with a synthetic head path: per-frame step evenness, matched and jumped counts.
4. aarch64 Frame build (see [STEAM_FRAME.md](STEAM_FRAME.md)) and flat performance in a course.
5. OpenXR on the Frame: SDL_GPU on the runtime's Vulkan device, per-eye replay into swapchain images, table anchor and recentre.
6. HUD panel, mono scenes, the touch screen option the user picks.

Hard pieces, roughly in order of risk: CPU vertex shading speed on the Frame without the x86 JIT; culling inside game code; SDL_GPU and OpenXR; draw matching for interpolation when the capture camera itself moves.

## 5. Draw and camera inventory (as far as known)

| Thing | Where it comes from | Current screen rule | VR rule | Verified by |
|---|---|---|---|---|
| World geometry, skinned and rigid | Shader entry 0, P `c0..c3`, MV `c32..c34` | Game camera, both eyes from `0x265b90` | Replay with `E` per eye, table space | Title-screen uniform dump (400 draws); course not yet |
| Mario's gloves | "Hand" skeletons, patch's rigid palette and normaliser | Blended at 60 Hz | Same as world | Patch tests only |
| Stencil shadow volumes | Detected in `transform_shadows` | Port keeps them in phase with receivers | Replay with `E`, stencil intact | Code reading |
| Sky | Not identified | Game camera | Head-centred at infinity | Open |
| Particles and billboards | Not identified | Face the game camera | Keep, check visually | Open |
| Course HUD | 2D draws, w == 1 | Port's widescreen HUD layout | HUD panel at table edge | Code reading |
| Pause menu and dialogs | 2D on top, touch on bottom | Port centres them in widescreen | Flat panel, mono | Code reading |
| Bottom screen | 320-row target, LCD texture | Stacked or inset | Section 4.4 | Code reading |
| Right-eye pass | Second iteration of the eye loop | Hidden transfer | Turn off; use as test reference | Code reading |

## 6. Open questions

- Does a course use the same layout (P in `c0..c3`, MV in `c32..c34`), and does every world draw share the main P? To check, re-add the env-gated dump in `draw()` (log `vs.f` and one input and output vertex for N perspective draws), then solve `clip = P · MV · p` per draw. It took about 15 minutes on the title screen.
- Where does the game cull, and does it stop updating actors out of view? Widen the render camera through the patch hook and compare captures.
- What does `0x265b90` do with its separation arguments, and does the current runtime pay for a right-eye pass every frame? Count transfers flagged as the hidden eye with `SM3DL_FPS`.
- Vertex shading time per course frame on the Frame with the interpreter.
- SDL_GPU and OpenXR: patch SDL's Vulkan backend, or run a separate Vulkan device with shared images.
- Table scale and anchor feel. These are taste calls for the user once a build is wearable.
- Why scripted presses didn't leave the title in WSL. Course probes need input scripting that works, or the Windows build.
