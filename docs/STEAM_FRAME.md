# Steam Frame build

Current state of the Frame port: which route I'm taking, what builds today, and what the boot probe showed. Facts carry a date and a reference. Anything I haven't checked is marked as a guess.

The VR design lives in [VR_ARCHITECTURE.md](VR_ARCHITECTURE.md).

## What the port is made of

- Game code: Clockwork (`watchmakerers/clockwork` at `3047d9e`) statically recompiles the European `code.bin` into portable C17. Its own header says so: no inline asm, a guest address is a plain offset (`runtime/include/recomp.h:5`). I checked on 2026-11-24 that the 44 generated files have no x86 intrinsics or asm.
- The 60 fps ARM patch (`AlonBorodAHub/mario-3d-land-60fps` at `eab11f6`) is relocated to EUR by `tools/relocate_alon.py` and compiled along with the game code. At runtime it's just guest code.
- Runtime: Clockwork's HLE kernel and services plus its PICA200 GPU. Command lists, vertex shading and primitive assembly run on the CPU (`runtime/src/video/gpu/gpu.h:2-4`). Triangles reach SDL_GPU (Vulkan) already in clip space.
- `tools/prepare_runtime.py` and `tools/alon_runtime.py` patch the pinned runtime source at configure time. Most of this port's own behaviour lives there and in `src/*.inc`.
- SDL 3.4.0 (static on Linux), xbyak `df11286`, DXC 1.8.2505.1 (a prebuilt x86_64 host tool that compiles `src/*.hlsl` at build time).

## x86-only pieces a Frame build has to replace

| Piece | Where | What the Frame needs |
|---|---|---|
| Host check | `CMakeLists.txt:14-17`, `tools/build_linux.py:195` | Allow `aarch64` for a cross build |
| PICA vertex shader JIT (xbyak, x86-64 only) | `src/pica_shader_jit.cpp:24-54`, xbyak include in `CMakeLists.txt` | Interpreter first (`SM3DL_INTERPRET_VERTEX` already forces it, `tools/prepare_runtime.py:1699`), then an AArch64 JIT if the interpreter is too slow |
| SSE/SSSE3 shader arithmetic (`_mm_shuffle_epi8` and friends) | `src/pica_shader_arithmetic.h:6-154` | A NEON or scalar version of the same few ops (or sse2neon as a first pass) |
| SSE in the triangle path | `tools/prepare_runtime.py` (the `_mm_storeu_ps` replacement in `gpu()`), `src/transform_coherent_gpu.inc` | Scalar or NEON |
| Profiler that reads `REG_RIP` | Clockwork `runtime/src/main.cpp:88` | Already guarded by `__x86_64__`, so it just drops out |
| Updater asset names | Clockwork `runtime/src/frontend/updater.cpp:41-46` | Guarded, not in this build's source list |
| DXC, Rust tools (`ctrx`, `recomp`) | build host | Run on the x86_64 build host; their output is portable |

Guest memory is one 4 GB reservation with 4 KB pages (`runtime/src/memory.cpp:35`, `memory.h:8`). Linux on the Frame uses 4 KB pages, so that should carry over unchanged. I haven't checked it on the device yet.

## Route for the Frame

Linux ARM64, cross-compiled on this PC with clang-18 and lld against the Steam Runtime sniper ARM64 sysroot, launched through `SteamLinuxRuntime_4-arm64`. That's the Star Fox Enhanced setup (toolchain file, sysroot prep script, ELF validator) from the `steam-frame-porting` playbook. Reasons:

- The generated code and the runtime are already portable C and C++. Only the shader JIT and a handful of SSE helpers stop an aarch64 build.
- The Rust and DXC tools only run on the build host, so the existing `build_linux.py` stages (download, extract, relocate, recompile) stay as they are. Only the CMake stage needs a toolchain file.
- WSL already has clang-18, lld and `aarch64-linux-gnu-gcc`.

Risks:

- Vertex shading cost on the Frame's CPU. Every vertex goes through the PICA shader on the CPU, and the AArch64 build loses the JIT. The title screen costs about 6 ms of shading per second (8,000 vertices a second, 2026-11-24 probe). A course will be much heavier, and I haven't measured one yet. If the interpreter can't keep 60 guest frames a second, a NEON JIT becomes part of the critical path.
- SDL_GPU and OpenXR. SDL 3.4.0's GPU API has no OpenXR entry point (checked `include/SDL3/SDL_gpu.h`, 2026-11-24). The VR renderer needs the runtime's swapchain images, so either SDL's Vulkan backend gets a small pinned patch (create the instance and device through `XR_KHR_vulkan_enable2`, wrap swapchain `VkImage`s as GPU textures), or the VR pass moves onto its own Vulkan device with shared images. I'd start with the SDL patch.
- GCC 10 headers in the sniper sysroot lack some C++20 library pieces (`std::bit_cast` at least, per the playbook). The runtime uses C++20, so expect a few compat shims.
- Turnip and SDL_GPU: the desktop path relies on SDL_GPU Vulkan features that lavapipe in WSL doesn't offer (see the probe). I haven't seen this renderer on Turnip yet.

Docker native arm64 (the F-Zero X route) works too, but it runs under qemu on this x86 PC and the game code is 108 MB of C. Cross-compiling is the better fit here.

## x86_64 Linux build in WSL (2026-11-24)

The ROM is the user's EUR dump, `Super Mario 3D Land (Europe) (En,Fr,De,Es,It,Nl,Pt,Ru) (Rev 2).3ds` (No-Intro calls it Rev 2). The repo's own checks accept it: product `CTR-P-AREP`, title `0004000000053F00`, not encrypted, ExHeader and ExeFS SHA-256 verified, and the unpacked `code.bin` matches the supported hash `e1d7e188...` (`tools/build_linux.py:132`). The relocator reports 16 IPS blocks for EUR, and recomp wrote 18,777 functions in 44 files (108.8 MB).

WSL was missing a few things, and I couldn't use sudo, so I installed them into a local prefix under `~/build/sm3dl-triage`:

- Rust: rustup with `RUSTUP_HOME` and `CARGO_HOME` under that directory (cargo 1.100.0).
- `libssl-dev`, `libxtst-dev` and `python3-png`: `apt download` plus `dpkg -x` into `sysdeps/`. I symlinked `libcrypto.so` to the system `libcrypto.so.3` in `sysdeps/usr/lib`, then set `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH`, `CPATH` and `PYTHONPATH` to point there.
- `python3-venv` isn't installed, which is why the png module comes from a .deb.

The build ran from a `git archive` copy of the worktree on the WSL filesystem, because git inside WSL can't follow this worktree's Windows-path `.git` file:

```bash
B=~/build/sm3dl-triage
export RUSTUP_HOME=$B/rustup CARGO_HOME=$B/cargo PATH=$B/cargo/bin:$PATH
export PYTHONPATH=$B/sysdeps/usr/lib/python3/dist-packages
export OPENSSL_ROOT_DIR=$B/sysdeps/usr CMAKE_PREFIX_PATH=$B/sysdeps/usr
export CPATH=$B/sysdeps/usr/include:$B/sysdeps/usr/include/x86_64-linux-gnu
export CMAKE_BUILD_PARALLEL_LEVEL=12
cd $B/repo && bash build.sh --cartridge "<rom>.3ds" --language en
```

Result: built and packaged in 2 min 11 s. All 7 ctest checks passed (`cartridge_integrity`, `native_startup_routine`, `etc1a4_texture_updates`, `native_display_colors`, `gamepad_mapping`, `display_aspect_ratios`, `mystery_box_applet_wrap`). Output: `dist/linux-x64/SuperMario3DLandRecompiled`.

## Boot probe in WSL (2026-11-24)

`tools/boot_probe.py` only works on Windows (it uses `ctypes.WinDLL` and `.exe`). I ran its environment by hand: `SM3DL_DATA_DIR=<fresh dir> SM3DL_NO_DIALOG=1 SM3DL_FPS=1 SM3DL_ALON_TRACE=1`, plus `SM3DL_HEADLESS=1` or `SM3DL_TEST_HIDDEN=1` with `SM3DL_WINDOW_SCREENSHOT=<prefix>:600:450:6`, each under `timeout`.

- Headless, 40 s: boots, loads the game, the EUR-relocated patch reports itself, and it runs until killed. No faults.
- Graphics, 60 s, under WSLg: `no GPU device for the GPU renderer (No supported SDL_GPU backend found!)`, so it falls back to the CPU rasterizer. Forcing lavapipe (`VK_ICD_FILENAMES=.../lvp_icd.json`) gives the same message. The window screenshots show the title screen drawn correctly.
- On the CPU rasterizer the guest runs at about 23 frames a second, with about 11.8 logic updates a second (`alon:` lines). Rasterizing takes about 910 ms of every second, so this run says nothing about real speed.
- Scripted presses (`SM3DL_PRESS=a@150,...`) didn't get past the title in a 150 s run. I didn't find out why, so course-level evidence still needs a machine with a working SDL_GPU Vulkan device, or the Windows build.

## Windows build on a real GPU (2026-11-24)

WSLg has no SDL_GPU backend, so real-GPU runs happen on Windows. This PC has an RTX 5080 and the repo's portable build uses Vulkan.

- `build.cmd -Portable -Cartridge <rom> -Language en` from the worktree. Everything it downloads (LLVM-MinGW, CMake, Ninja, Python, Rust) lands in `build/p`, sources in `build/upstream`, the build in `build/windows-Portable-Release`, the game in `dist`. Nothing goes to C:.
- Run it from PowerShell with `C:\Windows\System32` first on `PATH`. Under a Git Bash `PATH`, `tar` resolves to Git's tar, which reads `D:` as a remote host and fails to unpack the toolchain.
- All 7 tests passed. The game runs at 59.8 fps on the GPU renderer.
- The VR research build is a second tree with `-DSM3DL_VR=ON` (same CMake arguments as `Build-Sm3dlPortable` in `scripts/common.ps1`, here `build/windows-vr`). Copy its exe next to the usual `dist` files in a separate folder.

## Getting into a course unattended (2026-11-24)

`SM3DL_CONTROL=<dir>` drives the game from a command file (`hold`, `tap`, `wait`, `shot`), and `SM3DL_TEST_HIDDEN=1` keeps the window hidden while the GPU renderer still runs. `tools/vr_capture.sh <game dir> <work dir> [seed userdata]` does the whole route plus a VR capture.

- Presses: the game logic runs at 30 Hz and only sees a press edge on its own tick. A single tap lands about half the time, and holds of 20 frames or more weren't seen at all. Two 1-frame taps 3 frames apart work. The script also re-presses while the screen doesn't change.
- From an empty save: three OK dialogs, then B on "Would you like to activate StreetPass", OK on "did not activate", the title (A), file A, the substitute Mii note, about eight A presses through the opening, Right onto the 1-1 node, A. The save is formatted at the file select.
- The first-run part isn't reliable unattended. In 2 of 4 attempts the game sat on the title with a blank lower screen after the StreetPass prompt and never took input again, once even with no presses at all during the blank phase. I don't know why yet.
- So pass a seed: the `userdata` of a run that reached the World 1 map (made once, by hand or by a lucky script run). From a seed the route is the title, file A, the opening again (the save doesn't record it yet), the map and 1-1, and that worked both times I ran it.
- `tools/vr_wide.sh` (milestone 2) uses the same route from a seed, but waits for the World 1 map camera to show up in the log instead of counting presses through the opening, and checks that 1-1's camera appeared before going on. All 7 of my runs with it on 2026-11-24 got into 1-1. It makes the game dir absolute so its cleanup finds the right exe; with a relative path the game kept running after the script ended.
- `SM3DL_FPS=1` lines and `shot` screenshots are enough to follow it. For a stuck guest, a thread dump (`kernel::dump_threads`) showed the main thread in IPC and nothing blocked.

## AArch64 cross build (2026-11-24)

`tools/steam_frame/build.sh` builds the Frame package from WSL. The host stages (Rust tools, ROM extraction, recompiling, font and Mii archive) run through `tools/build_linux.py --prepare-only` exactly as on x86_64 Linux, and only the CMake build is cross-compiled: clang-18 and lld with `cmake/toolchains/linux-arm64-steamrt-sniper.cmake` against the sniper ARM64 SDK sysroot (snapshot `3.0.20260415.224995`, pinned by SHA-256, the same one the Gridrunner port uses). SDL 3.4.0 is static with Wayland off, and libcrypto comes from sniper's static `libcrypto.a`, because SLR4 has no `libcrypto.so.1.1`.

```bash
# same environment as the x86_64 build above (Rust, sysdeps), the first time:
bash tools/steam_frame/build.sh --cartridge "<rom>.3ds" ~/build/sm3dl-frame
# later builds reuse generated/ and extracted/:
SM3DL_QEMU=<path>/qemu-aarch64-static bash tools/steam_frame/build.sh ~/build/sm3dl-frame
```

With `qemu-aarch64-static` (from `apt download qemu-user-static` plus `dpkg -x`, no sudo needed) the 7 ctest checks run on the AArch64 binary under qemu, and they all pass. The ELF check:

```
SuperMario3DLandRecompiled: AArch64, interp /lib/ld-linux-aarch64.so.1, GLIBC 2.30, GLIBCXX 3.4.26,
NEEDED libm.so.6 libpthread.so.0 libdl.so.2 libstdc++.so.6 libgcc_s.so.1 libc.so.6 ld-linux-aarch64.so.1: ok
```

The package (`<work>/package/SM3DLFrame`) holds the binary, the launcher, licences and the game files made from your ROM (`SM3DL-EUR.cxi`, `shared-font.bcfnt`, `mii.romfs`). It's for your own device only and never goes in the repo. The launcher keeps saves and settings in `$XDG_DATA_HOME/SM3DLFrame/userdata` and the log in `.../SM3DLFrame/logs/run.log`, and writes `language=1` on first run.

How the x86-only pieces went:

- Host checks: `CMakeLists.txt` takes `aarch64` Linux. `build_linux.py` still needs an x86_64 host, since it runs the Rust tools.
- The xbyak JIT: `src/pica_shader_jit.cpp` only builds its emitter on x86-64. The first Frame build sent every vertex through the interpreter; since the speed path below, `src/pica_shader_jit_arm64.cpp` is the AArch64 JIT.
- SSE: `src/sm3dl_simd.h` is `<immintrin.h>` on x86 and NEON versions of the 25 intrinsics the runtime uses on AArch64. `pica_shader_arithmetic.h` and the `prepare_runtime.py` edits (triangle path, colour clamp, coherent midpoint) include it instead.
- Same results: `tools/steam_frame/simd_check.cpp` runs 200,000 random shader instructions (every opcode, random swizzles, NaNs, infinities, denormals) and the helper ops, built for both and hashed. Every value matches except the sign and payload of a NaN made from non-NaN inputs (x86 gives `0xFFC00000`, ARM `0x7FC00000`; NaN-ness itself always matches). The first runs found three real differences, now fixed: MOVA of an out-of-range float (FCVTZS saturates, CVTTSS2SI gives `INT32_MIN`), and LLVM turning MINPS/MAXPS-style selects and LIT's `fmax` into FMINNM/FMAXNM, which quiet a signalling NaN that x86 passes through. The whole build also uses `-ffp-contract=off` (x86 never fuses `a*b+c`) and `-fsigned-char`.
- GCC 10's libstdc++ (sniper) has no `std::bit_cast` and no atomic `wait`/`notify`: `src/sniper_compat.h` is force-included for the first, and `src/sm3dl_atomic_wait.h` gives the vertex workers a short spin and a futex.

The x86_64 Linux build from the same tree still builds and passes its 7 tests.

## On the Frame (2026-11-24)

`tools/steam_frame/frame.sh` does the device side with the shared booking: `install PACKAGE` (rsync to `~/devkit-game/SM3DLFrame`, a devkit Steam shortcut on `SteamLinuxRuntime_4-arm64`, a hash check of the installed copy), then `claim`, `start [seed]`, `cmd` and `sample`, `stop` and `release` for a run. `start` launches through Steam with a one-shot `diag.env` that points the game at a test save in `~/.local/share/SM3DLFrame/test` (never the real userdata), turns on `SM3DL_CONTROL` and `SM3DL_FPS`, and wraps the game in `timeout` so it stops on its own.

What I saw:

- Page size on the Frame is 4096, so the guest memory layout carries over as is.
- It runs as a flat window under gamescope. SDL_GPU comes up on Vulkan: `gpu: Turnip Adreno (TM) 750 (turnip Mesa driver 26.99.99)`, `window: gpu renderer, 1.91x scale, 119.93 Hz`. Shaders and presentation were fine, and the screenshots from the game's own `shot` command show the title, the file select, the opening, the World 1 map and 1-1 drawn correctly.
- One gotcha: the seed save came from Windows with CRLF lines, and the settings parser then reads every switch as off, so the first launch used the software renderer. `frame.sh start` strips the CRs now.
- Input: below 30 Hz logic, 1-frame taps get missed. 6-frame holds work. Route from `seed-w1`: A at the title, Start on the controls screen, A on file A, about eight A presses through the opening, then Right and A into 1-1.

Speed, from `SM3DL_FPS` lines (5 s windows) and `perf`:

| Scene | Guest frames/s | Logic updates/s | Command thread ms per s | Vertex shading ms per s | Vertices/s |
|---|---|---|---|---|---|
| Title attract scene | 34 to 38 | 17 to 19 | 918 | 660 | 3.9 M |
| File select | 59 | 29.9 | 620 to 670 | 460 to 500 | 2.6 M |
| 1-1, running right | 24.7 to 25.1 | 12.4 to 12.6 | 935 | 670 to 678 | 4.8 M |

So the flat game doesn't hold 30 Hz logic in a course on the Frame yet: 1-1 runs at about 12.5 logic updates and 25 guest frames a second, which is 40% speed. The GPU isn't the problem (raster 11 ms a second, presentation steady at 59.8/s).

Where the time goes in 1-1 (`perf record -g`, 10 s, 8,738 samples):

- `pica::run_shader`, the vertex shader interpreter, is 74% of all samples. Draw setup and vertex fetch (`draw(bool)` and its lambda, `shade_mapped`) are another 6%, `gpu::triangle` and `begin_draw` about 3.5%, and the recompiled game code itself is under 2%.
- About 193k vertices are shaded per guest frame, and the command thread spends 675 ms of every second waiting on shading plus 230 ms on draw setup.
- The process only uses about 1.7 cores of the five Steam gives it (cpu3-7). `top -H` shows two threads at about 41% and the other vertex workers at 13 to 29%. Draws under 384 vertices run on the command thread alone, and the rest fork and join per draw.

## Speed path: AArch64 vertex JIT (2026-11-24)

`src/pica_shader_jit_arm64.cpp` is the AArch64 counterpart of the xbyak JIT. It runs the same flow code (`pica_shader_flow.h`) and emits NEON through a small hand-written encoder, about 45 instruction forms. I went with a hand emitter over oaknut because that's all it needs, it adds no third-party code, and oaknut's C++20 library use is a risk against sniper's GCC 10 libstdc++. PICA temporaries live in v16-v31, so only inputs, uniforms and outputs touch memory. It covers what the x86 JIT does plus LIT; EX2, LG2, BREAK and some loop and call mixes still go to the interpreter, per program.

Matching the interpreter bit for bit:

- Every step is the interpreter's instruction in the interpreter's operand order: FMUL plus the 0 * inf mask, MIN/MAX as compare and select (never FMINNM/FMAXNM), LIT's NaN rule as FMAXNM plus a NaN select, MOVA's FCVTZS fixed up to `INT32_MIN` for NaN and out of range, no fused multiply-add.
- LLVM treats `fadd` and `fmul` as commutative, which changes which NaN comes out when two meet. Clang had compiled the dot product as `p2 + (p0 + p1)`, then `w + sum`. On AArch64 `pica_shader_arithmetic.h` now pins that order (and the vector FMUL/FADD order) with asm, so the interpreter gives what it gave before, and the JIT emits the same order.
- `SuperMario3DLandRecompiled --verify-shader-jit [programs] [seed]` (also a ctest, 4000 programs) runs random programs through the interpreter and the JIT and compares every output bit. Programs mix every arithmetic op, random swizzles and masks, relative addressing, NaNs, infinities and denormals, and the flow the JIT compiles (IFU, IFC, CALL, CALLC, CALLU, JMPC, JMPU, LOOP). A mismatch is minimised and printed. Under qemu: 100,000 programs, 50,067 compiled, 400,536 vertices, no differences. On the Frame: 200,000 programs, 100,487 compiled, 803,896 vertices, no differences.
- `SM3DL_VERIFY_VERTEX=1` on the Frame from boot through the opening, the World 1 map and into 1-1: about 550 M vertices drawn (most of them through compiled code, each of those compared against the interpreter), no differences.

The game rewrites shader code 350 to 550 times a second in 1-1, mostly switching between the same few programs. Flushing the cache on every change cost 460 to 800 compiles and 25 to 42 ms a second per command thread, so the cache is keyed by the program's code and swizzle words (hashed, then compared in full). After the first seconds nothing recompiles. With `SM3DL_FPS` a `jit:` line every 5 s shows draws through compiled code and through the interpreter, compiles and shader revisions. About 17% of draws on one of the two command threads still use the interpreter; `run_shader` is under 0.5% of samples now.

1-1, running right from the start, same build and route, `SM3DL_FPS` 5 s windows:

| Build | Guest frames/s | Logic updates/s | Command thread ms per s | Draw setup ms per s | Vertex ms per s | Vertices/s |
|---|---|---|---|---|---|---|
| Interpreter (`SM3DL_INTERPRET_VERTEX=1`) | 24.1 to 27.7 | 12.0 to 13.8 | 931 to 940 | 227 to 248 | 651 to 681 | 4.4 to 4.9 M |
| JIT | 40.5 to 43.9 | 20.1 to 22.1 | 887 to 893 | 378 to 408 | 439 to 462 | 7.5 to 8.2 M |

Standing at the start of 1-1 the JIT build holds 29.9 logic updates a second at 50 to 58 guest frames, with the command thread at 595 to 780 ms a second. Running right through the opening stretch it doesn't yet: about 21 updates a second, 1.7x the interpreter. Per vertex the command thread's shading time went from about 140 ns to 58 ns.

Where it goes now (`perf`, 10 s while running right): JIT'd code is 41% of all samples, spread over the vertex workers. On the command side `draw`'s fetch lambda is 6.7%, `shade_mapped` 4.7%, `gpu::triangle` 4.2%, `begin_draw` 3.3%. `top -H` shows the two busiest threads at about 42% each, so the command thread spends more than half of its 890 ms waiting, on the vertex workers' fork and join and on GPU fences in draw setup.

## Speed path: the command thread (2026-11-24)

The JIT notes above guessed the command thread spent half its time waiting. It didn't. There are two command threads (two guest threads that take turns under gsp's `gx_lock`), and each sat at about 42%, so together they were busy most of the time. With `SM3DL_FPS` a `cmd:` line every 5 s now splits it up (`tools/frame_speed.py`, `src/sm3dl_cmd_stats.h`): CPU time inside command lists, waking the vertex lanes, waiting for them, assembly, texture lookups, batch flushes (why, and their upload, record, submit and fence time) and table swaps.

1-1, running right from the start, same route and seed as before, 5 s windows, before any change: 734 ms of CPU a second inside command lists out of 887 ms wall. Of the wait, fork was 35 ms, join 70 ms and the retirement fence 10 ms. The real cost was batch flushes, 5,600 a second and 370 ms of draw setup's 420: Mario's materials change the lighting and fog tables almost every draw, and `update_luts` sent the batch to the GPU before each change. 96% of all flushes were that. Nothing else in draw setup was big (texture lookups 24 ms).

What I changed, each measured on the Frame in the same scene:

- Table textures. Each version of the tables a batch uses gets its own texture from a small pool, and `DrawRec` remembers which one, so a change no longer flushes. The VR capture copies each version it sees. A frame now goes out in 5 batches instead of 133.
- Lane fork and join. Lanes spin for 50 us (`SM3DL_VERTEX_SPIN_US`) before they sleep, and nobody makes a futex wake for a thread that isn't asleep. A draw is handed out in chunks from a shared counter; a lane that hasn't woken by the time the chunks are gone is told to skip, so the command thread only waits for chunks already being shaded, never for a lane to wake up.
- The retirement fence is only waited on when it hasn't signalled. It made no difference: the waits that are left are real.
- EX2 and LG2 in the JIT (a call to the same `std::exp2`/`std::log2` the interpreter uses). Bit for bit under qemu, 200,000 programs, 102,062 compiled, no differences. In 1-1 it doesn't change the interpreter's share: the 2,300 to 2,900 draws a second that still fall back are something else (BREAK, or a loop and call mix).
- `SM3DL_PARALLEL_MIN` lets draws from that many vertices use the lanes (default 512, as before). At 128 nothing got faster (47.3 to 50.5 guest frames), so the default stays.
- `SM3DL_VERTEX_GROUP` at 1024 instead of 192 traded 75 ms of fork and join for slower shading and came out even (41.7 to 44.7 guest frames against 41.1 to 44.1).

| Build | Guest frames/s | Logic updates/s | Commands ms/s (CPU) | Draw setup | Vertices | Fork + join | List end (flush) | Fence |
|---|---|---|---|---|---|---|---|---|
| Start (86099b9 plus counters) | 41.1 to 44.1 | 20.5 to 21.9 | 881 to 887 (733 to 734) | 416 to 436 | 402 to 421 | 102 to 107 | 21 | 10 to 12 |
| Table textures | 51.5 to 53.6 | 25.7 to 28.7 | 660 to 691 (561 to 601) | 89 to 100 | 512 to 532 | 102 to 104 | 145 to 158 | 25 to 84 |
| Plus spinning lanes | 48.9 to 50.7 | 25.4 to 27.7 | 597 to 626 (582 to 603) | 81 to 87 | 458 to 488 | 81 to 95 | 152 to 166 | 128 to 156 |
| Plus chunks, fence check, EX2/LG2 (19d3893) | 49.3 to 50.9 | 26.3 to 28.1 | 570 to 607 (546 to 577) | 85 to 88 | 428 to 463 | 35 to 40 | 162 to 169 | 122 to 143 |

Same results: on the Frame with 19d3893, `--verify-shader-jit 100000 7` compiled 51,059 programs and compared 408,472 vertices with no differences, and `SM3DL_VERIFY_VERTEX=1` from boot through the opening, the World 1 map and into 1-1, running right, drew about 710 M vertices with no differences. The 8 ctest checks pass under qemu, and the VR-prepared `gpu.cpp` and `pica.cpp` compile for AArch64. The table change only changes when tables reach the GPU, and the 1-1 screenshots look as before.

Standing at the start of 1-1 the final build holds 29.9 logic updates at 59.2 to 59.6 guest frames, with the command threads at 337 to 388 ms a second (505 before).

Guest frames move a few per second between runs of the same build, so the spinning-lanes row being below the one above it is mostly that. Command lists plus the list-end flush went from about 905 ms a second to about 760, and draw setup plus fork and join from about 530 to 125. The guest still doesn't hold 60 frames running right, because the list-end flush now waits on the GPU: 9 to 12 fence waits a second at about 12 ms each, on a fence 64 submissions old. `SDL_QueryGPUFence` says it hasn't signalled, so the GPU really is that far behind at those moments. Before the change the same wait was 10 ms a second. My guess is the 7,000 table uploads a second (51 KB each, with their barriers) now sit in a few big command buffers, but I haven't measured GPU time yet.

## Speed path: the GPU (2026-11-24)

SDL_GPU has no timestamp queries, but Turnip has Mesa's u_trace: `MESA_GPU_TRACES=print_json MESA_GPU_TRACEFILE=<file>` in `diag.env` writes GPU start and end times for every command buffer, render pass, tile and copy, read back when each submission retires, so nothing waits. With it on, the game ran at the same speed as without. I cut the 30 s running stretch out of the file by byte offset and summed the events.

What the GPU was doing in 1-1, running right, on 19d3893:

| GPU work | ms per s | count per s | each |
|---|---|---|---|
| Busy (union of command buffers) | 996 | 766 command buffers | |
| 240x400 render passes (the top screen) | 906 | 696 | 1.3 ms average |
| of those, passes over 2 ms | 804 | 124 | 6.9 ms median |
| Vertex copies (`copy_buffer`) | 34 | 283 | 121 us |
| Table uploads (`copy_buffer_to_image`, R32G32) | 34 | 7,037 | 4.8 us |
| Binning | 28 | 186 | |
| Presentation (765x918) | 2 | 15 | |

The GPU clock sat at 903 MHz, its top step (devfreq `trans_stat`). So the GPU was the cap, standing as well as running (995 ms a second standing too), and the list-end fence waits were the command thread catching up with it. Uploads and barriers were under a tenth of it. Nearly all of it was the main passes, around 17 ms of GPU per guest frame for a 240x400 target.

To find out what in those passes, a diagnostic build swapped the fragment shader at run time (a mode file the game polled twice a second, with a run of empty 8x8 passes as a marker in the trace), standing at the start of 1-1:

- A shader that only outputs the vertex colour: 157 ms a second. So about 85% of GPU time is the PICA fragment shader (`pica.frag`, one shader for every draw: 2,844 Adreno instructions, 16 registers, no spills, 12 waves).
- The shader without lighting for unlit draws, and versions with the TEV stage count fixed at compile time (lit and unlit): no change. The instruction count wasn't what costs.
- The shader without its alpha test `discard`, for draws with the alpha test off: 995 down to about 850. A shader that can discard makes Adreno run the depth test after the fragment shader, so every hidden fragment of every draw was shaded in full. Without the discard the early depth test throws them away first. The discard never runs when the alpha test is off, so the picture is the same.

What I changed, in `tools/frame_speed.py`:

- Table textures by content. When the game writes a lighting table, `pica.cpp` marks it; `update_luts` gives each table's content an id (hashed, then compared in full against the stored copy), and the 24 lighting ids plus the fog id pick a cached texture. A texture is only uploaded the first time its content turns up. A cached texture never changes while a draw in the batch being built reads it: only textures no draw in this batch uses are evicted (384 at most), and the GPU runs batches in order. Rewrites of the same content don't even switch textures now. In 1-1 that's 0 uploads a second after the course loads (from about 7,000), and 4,700 to 5,500 switches.
- One vertex buffer kept across batches and uploaded with SDL's cycling, instead of one created and released per flush. It didn't move anything I could measure (CPU upload time 35 to 42 ms a second either way, once the table uploads were gone), but it's less churn.
- `tools/pica_variants.py` builds `src/sm3dl_pica_variants.inc`, SPIR-V of `pica.frag` without the alpha test line (and its w-buffer version), with `glslc -O` like upstream's `shaders.inc`. Draws with the alpha test off get those (`PipelineKey::opaque`). The prepare step checks the `pica.frag` hash recorded in the `.inc`, so an upstream shader change fails the build until the variants are rebuilt. My glslc is newer than upstream's, so the SPIR-V isn't byte for byte what upstream's would be; the 1-1 screenshots look the same as 8482576's. The VR replay kept using the original shaders (it uses the variants below now).

1-1, running right, same route and seed, 5 s windows, all with u_trace on (19d3893 without it was 49.3 to 50.9 guest frames and 26.3 to 28.1 updates last round):

| Build | Guest frames/s | Logic updates/s | Commands ms/s (CPU) | Fence ms/s (waits/s) | Upload ms/s | Table uploads/s | GPU busy ms/s |
|---|---|---|---|---|---|---|---|
| 19d3893 | 49.5 to 56.8 | 25.7 to 28.9 | 574 to 679 (542 to 651) | 0 to 166 (0 to 10) | 67 to 104 | 6,600 to 7,800 | 996 |
| Table cache | 47.0 to 54.2 | 26.6 to 29.9 | 552 to 650 (527 to 622) | 0 to 193 (0 to 12) | 38 to 59 | 0 | |
| Plus vertex buffer and no-discard shader (56b463c) | 53.8 to 58.6 | 28.9 to 29.9 | 385 to 649 (335 to 608) | 0 to 6 (0 to 1) | 22 to 42 | 0 | 848 |

On its own the table cache barely moved the frame rate, because the GPU was still full. With the no-discard shader the fence waits are gone and five of six windows hold 29.9 logic updates (the other 28.9). Standing at the start of 1-1: 59.6 to 59.8 guest frames, 29.9 logic updates, command threads at 547 to 554 ms a second, GPU busy 877 ms a second.

Same results: on the Frame with 56b463c, `--verify-shader-jit 100000 7` compiled 51,059 programs and compared 408,472 vertices with no differences, and `SM3DL_VERIFY_VERTEX=1` from boot through the opening, the World 1 map and into 1-1, running right, drew about 718 M vertices with no differences. The 8 ctest checks pass under qemu, and the VR-prepared `gpu.cpp` and `pica.cpp` compile for AArch64.

Headroom is thin. The GPU is still about 85% busy at 30 logic updates, and the heavy passes are still 4.3 ms median (6.9 before). The 240x400 passes are 782 ms of the 848.

## Speed path: fragment shader variants (2026-11-24)

The uber fragment shader was about 85% of the GPU's time. Now each draw setup gets its own shader. `tools/pica_spec.py` rewrites `pica.frag` so everything that steers it per draw is a SPIR-V specialization constant (116 of them): the TEV stage count, each stage's sources, operands, ops and shifts, the buffer bits, the alpha test, the flags, the border modes, the lighting setup and which tables it reads, and per light its number, geometric factor, two-sided and directional bits. The stage and light loops are unrolled into calls with those constants as arguments. Colours, constants, positions, scales and the alpha reference stay uniforms, so one variant serves every draw with the same setup. The arithmetic is `pica.frag`'s, in the same order.

Run time, not ahead of time. SDL_GPU 3.4 takes no specialization info, but a spec constant without it takes its default value, so the runtime writes a setup's values into the defaults in a copy of the SPIR-V (`OpDecorate SpecId`, then `OpSpecConstant`) and makes a shader from that. Turnip folds the constants and drops what a variant doesn't use. Every setup the game uses gets a variant the first time it turns up, so there's no recorded list to keep complete, and the uber shader stays the fallback (a blob without its constants, a failed shader, and while a variant builds). I'd have needed a list from every course for ahead-of-time variants; this needs none. Four blobs (with and without the alpha test, each with and without the w-buffer depth write) are in `src/sm3dl_pica_spec.inc`, 270 KB of SPIR-V; the prepare step checks the `pica.frag` hash recorded there.

How many: the key zeroes what a draw doesn't read (stages past the count, lighting when it's off), so draws that only differ there share one. From boot through the opening, the World 1 map and into 1-1: 160 variants on the Frame route and 175 on the Windows route (it runs further into the course), 192 pipelines with the fixed-function state. I couldn't get past 1-1 unattended, so other courses are still unseen; they'll just get their variants when they first draw.

A variant pipeline takes Turnip about 95 ms to build, because the whole template goes through the compiler before the constants fold away. Built in place, the first entry into 1-1 stalled for 5.2 s (50 pipelines in one command list). So variants are built on a worker thread (SDL's Vulkan pipeline creation only shares a locked layout cache) and a draw uses the uber shader's pipeline until its variant is ready. Both give the same picture. With Mesa's shader cache off, so every variant built cold, every 5 s window in 1-1 held 29.5 to 29.9 logic updates. `SM3DL_PICA_SPEC=0` turns variants off, `=sync` builds them in place.

Same picture. On this PC, the VR build drew 1-1 with variants and replayed the same captured frames with the uber shader (`SM3DL_VR_REPLAY_UBER=1`, frozen cache off so the replay is exact): 0 differing pixels at all four points (start, mid, ahead, far), at 1x (240x400) and at 3x (720x1200). On the Frame the 1-1 screenshots with and without variants look the same.

1-1 on the Frame, same binary and route, `SM3DL_PICA_SPEC=0` against variants, Mesa's GPU trace, standing 10 s at the start and then 30 s running right:

| Build | GPU busy standing (ms/s) | GPU busy running | 240x400 passes running (ms/s, each) | Guest frames/s running | Logic updates/s running | Command threads CPU ms/s |
|---|---|---|---|---|---|---|
| Uber shader | 902 | 859 | 792 (1.0 ms) | 54.6 to 59.2 | 28.7 to 29.9 | 454 to 605 |
| Variants, built in place | 105 | 117 | 58 (0.08 ms) | 46.9 to 59.8 (one window with pipeline builds) | 24.1 to 29.9 | 223 to 647 |
| Variants, background builds, shader cache off | 134 | 140 | 68 | 54.2 to 58.2 | 29.5 to 29.9 | 468 to 611 |
| Variants, 3x (720x1200), background builds | 321 | 365 | 275 at 720x1200 (0.35 ms) | 53.0 to 59.8 | 29.7 to 29.9 | 523 to 610 |

The uber shader at 3x didn't give a number: in that run the guest stopped at 0 frames a second right after boot (presentation kept going, GPU idle), and I didn't chase it. At 1x the variants cut the main passes by about 13x and GPU busy by about 7x. They come in under the 157 ms a second the pass-through colour shader took last round, I think because that test shader kept the discard and so the late depth test.

Going from 1x to 3x (9x the pixels) took the main passes from about 1.04 to 5.0 ms per guest frame, so as a line: about 0.55 ms per frame plus 5.2 ns per pixel. The VR estimate in VR_ARCHITECTURE.md section 10 uses that.

Same results: `--verify-shader-jit` under qemu (20,000 programs, 0 mismatches), the 8 ctest checks under qemu and on Windows.

## Speed path: where the CPU goes in VR, and the big core (2026-11-25)

The question was whether VR can draw the game's own 60 frames a second (`game_frames` 60) and keep 30 logic updates. So I measured the CPU per thread first. Threads have names now: guest threads are `g<entry address>`, the vertex lanes `lane1` to `lane4`, and SDL's thread that runs the game's main thread is `game`. The numbers come from `/proc/<pid>/task/*/stat` over 10 s windows plus `perf record -g` over 8 s, in 1-1 on the VR build with forced render (the headset in standby, so the eyes run at about 10 Hz, not 90). `SM3DL_VR_GAME_FRAMES_FILE` switches 30 and 60 game frames with a file, so both are measured standing at the same spot in one run.

Which thread does what:

- The command lists run on two guest threads that take turns under gsp's `gx_lock`: `game` (the main thread) and `g001073b8`. At 30 game frames `game` runs nearly all of them; at 60 they split about evenly.
- A thread that runs a command list is blocked on it, and the game's logic waits for the lists. So the lists and the guest code form one serial chain. At 60 game frames standing: lists about 880 ms a second (790 inside the list, 90 in the end-of-list flush) and about 100 to 200 ms of guest code. The recompiled game code itself is only about 15% of the `game` thread (about 100 ms a second at 30 game frames, about 1.7 ms a dispatch).
- The lanes aren't the limit. All the threads together use about 1.4 cores at 30 and 1.9 at 60 out of the 5 Steam gives the game, and about 40% of the lanes' samples are their 50 us spin.

So the chain on the list threads limits logic at 60, and most of it is command lists: shading the thread's own share and the small draws, assembly, and the per-draw setup.

The Frame's cores aren't equal. Steam gives the game cpu3-7: four Cortex-A720s (`cpu_capacity` 855 and 803) and one Cortex-X4, cpu7 (1024). The lists landed wherever the scheduler put them, and the spinning lanes sat on the X4 as often as anything. Now a thread running a command list is held on the core with the highest capacity (when one is alone at the top) and the lanes stay off it (`src/sm3dl_big_core.h`, `pica_big_core` in `tools/frame_speed.py`). It's on by default; `SM3DL_BIG_CORE=0` turns it off and `SM3DL_BIG_CORE_FILE` switches it with a file for diagnostic runs. On other machines with no single biggest core it does nothing.

For a few hours on 2026-11-25 it was off by default: on the merged VR build (4a8d2b4, run `c1`) every eye dump came out with corrupt textures, the level a flat pale blue and the sky in scrambled blocks, and the flat picture was the same. The big core wasn't the cause. SDL_GPU's Vulkan backend defragments its memory inside whichever thread's submit comes next, which here is the LCD present at VBlank. It makes a new image for every texture in a fragmented allocation, copies the old one in and points the texture at the copy. If the command thread is still recording into a command buffer at that moment, its uploads into a texture it just made go to the old image, which then gets thrown away, and the texture keeps a copy of memory nobody had written yet (old render targets: hence the sky colour). The hash still matches afterwards, so it's never uploaded again. Course loads make lots of new textures and free old ones, so that's where it hit. The patched SDL (`tools/sdl_xr.py`, now used by the flat build too) doesn't defragment; `SM3DL_SDL_DEFRAG=1` turns it back on and logs `sm3dl: SDL moves an allocation` for each pass.

How it showed up: with Mesa's GPU trace on (`MESA_GPU_TRACES`, which our diagnostic runs use for the per-eye GPU times) and the big core on, 3 of 4 launches into 1-1 came out corrupt. With the trace off and the big core on, 4 of 4 were clean (plain, `SM3DL_VERIFY_VERTEX=1`, no lanes, flat). With the trace on and the big core off, 2 of 2 were clean. The trace's queue thread and the lists held on one core just change the timing of the same race; it was there before. With `SM3DL_SDL_DEFRAG=1` SDL moved allocations five times as 1-1 started, twice at the title and twice later in the course. With the patched SDL, the trace on and the big core on, the launches into 1-1 came out clean, and the vertex checks (`--verify-shader-jit 100000 7`: 0 mismatches; `SM3DL_VERIFY_VERTEX=1` through the 1-1 load: none) still pass with the big core on.

Per thread, CPU ms a second (`game` + `g001073b8` are the list threads), 1-1, same route and spots:

| Build, window | game | g001073b8 | lanes | Dispatches/s | Logic updates/s | Commands ms/s |
|---|---|---|---|---|---|---|
| Before (1d605a3), 30, standing | 670 | 91 | 529 | 59.8 | 29.9 | 553 to 559 |
| Before, 30, running | 653 | 91 | 515 | 59.8 | 29.9 | 486 to 590 |
| Before, 60, standing | 481 | 492 | 768 | 45.1 to 46.3 | 22.5 to 23.1 | 784 to 787 |
| Before, 60, running | 482 | 495 | 759 | 41.9 to 46.5 | 20.9 to 23.1 | 784 to 785 |
| Big core off (same run as on), 30, standing | 660 | 91 | 534 | 59.8 | 29.9 | 552 to 559 |
| Big core on, 30, standing | 560 | 76 | 521 | 59.8 | 29.9 | 453 |
| Big core off, 60, standing | 480 | 496 | 784 | 46.3 | 23.1 | 790 |
| Big core on, 60, standing | 478 | 475 | 883 | 52.0 to 53.6 | 26.1 to 26.7 | 766 to 773 |
| Big core on, 60, running | 486 | 480 | 856 | 48.5 to 53.0 | 24.1 to 26.5 | 766 to 774 |
| Big core on, 30, running back | 564 | 75 | 509 | 59.8 | 29.9 | 399 to 489 |

The off and on rows come from one run of c39802e, switched with the file. In that run the first list ran with the file absent, so the lanes were counted from all five cores. Without the file the first list already has the big core alone when the first draw counts the lanes, and the game got one lane: no parallel shading at all, the `game` thread at about 690 ms a second at 30 game frames and 42 dispatches a second at 60 (a run of 0fc50d5). The lanes are counted from the process's cores now, and the shader variant builder, which also starts inside a list, takes its cores back off the big core (0834ab5). That's the same placement as the "on" rows. That build also had the game code at -O2, which I tried first and took back out: the game code is too small a part of the chain to show (60 game frames standing stayed at 46.3 dispatches, and the `game` thread at 30 went from 670 to 660 ms a second, inside the noise).

At 30 game frames the big core takes the command lists from about 555 to about 455 ms a second standing, so there's more room at the 30 we ship. At 60 it takes logic from 23 to about 26.5 updates a second standing and 24 to 26.5 running. That isn't enough: a dispatch at 60 is 16.7 ms, and the chain is still about 19 ms (lists about 16, guest code about 3). The lists would have to get about 15% shorter again. The biggest piece left that isn't shading is assembly at about 165 to 185 ms a second at 60, and about half of that is the VR capture's per-triangle copy (`vrl_triangle`, `vr_raw_triangle`, `vr_cache_triangle`, about 80 ms a second on the list threads at 60). The rest is `gpu::triangle` (culling and the vertex copy, about 110 ms). Doing both per chunk on the lanes, as the shading already is, is the next step; it means the live capture taking its triangles per chunk too, so it belongs with the capture queue's owner.

Same results: logic with the 622-tick script (`SM3DL_VR_SCRIPT`, state log per tick) on 0fc50d5 against 46e8206 is identical on ticks 0 to 448 and 506 to 621; 449 to 505 are the respawn that comes out one of two ways from run to run, as before. On the Frame with 0fc50d5, `--verify-shader-jit 100000 7` compiled 51,059 programs and compared 408,472 vertices with no differences, and `SM3DL_VERIFY_VERTEX=1` from boot through the opening, the World 1 map and into 1-1 with the script found none. Placement doesn't touch what's computed, only where.

## Speed path: slow motion with the eyes at 90 Hz (2026-11-25)

Wearing 1938253 at 90 Hz, 1-1 ran normally at first, then for about 40 s after it started it ran at 55 to 75% speed (556, 335, 449, 414 and 561 top frames per 10 s against 599). The eyes held 90 the whole time. In those windows the eye thread's `wait` (xrWaitFrame) fell from about 7 ms to 0.4 to 4 ms, but its CPU per frame only went from about 3 to 3.5 ms. So about 6 ms of every 11.1 ms frame went into the runtime's calls. xrBeginFrame, xrEndFrame and the swapchain acquire and release run under SDL's submit lock, because the runtime uses SDL's queue. While the eye thread holds it, nothing else can submit, and the game's list ends wait.

No earlier run had the eyes' real 90 Hz load while logic was measured: forced-render runs get the headset's standby at about 10 Hz. `SM3DL_VR_FORCE_HZ=90` paces the eye pass from our own clock in forced standby, the same recording and submits into textures of their own (2 s of passes after each standby frame, about 86 Hz). `SM3DL_VR_FORCE_HZ_FILE` switches it with a file. It doesn't have the compositor's GPU work or the runtime's waits, so it's a floor for the worn load, not the same thing. The headset thread is called `xr-eyes` now.

What that showed in 1-1 with the user's table settings (runs r1 to r3, big core and motion blend on unless noted):

| Window | Eyes | Eye draws per frame | Logic/s | Commands cpu ms/s | Game submit ms/s | GPU busy |
|---|---|---|---|---|---|---|
| Start, standby eyes | 9.4 | 250 | 29.9 | 356 | 1.9 | |
| Start, paced 66 Hz | 66 | 250 | 29.9 | 366 | 1.9 | 59% |
| A few steps in, paced | 86 | 270 | 29.9 | 363 | 1.9 | 70% |
| Same, big core off | 86 | 270 | 29.9 | 427 | 4.0 | 70% |
| Same, blend off | 86 | 270 | 29.9 | 360 | 1.9 | 69% |
| Running, paced | 86 | 375 | 29.9 | 405 | 2.0 | 72% |
| Further in, paced, runtime-like wait under the lock | 86 | 380 | 29.5 to 29.7 | 405 to 409 | 17 to 29 | |
| Same, with the fix | 86 | 380 | 29.9 | 408 to 412 | 1.9 | |

The CPU isn't short: the whole process uses about 1.3 of its 5 cores with the eyes paced, and the eye thread about 160 ms a second (about 2 ms a frame). The GPU is: the eyes alone take about 6.5 ms of GPU a frame at this spot (the main eye pass is 2.96 ms per eye, 9 bins of 576 by 576), 70% busy before the compositor's own work. The user's heavy view had about twice the eye draws (500 to 650 a frame), so there the GPU was full, and the runtime waits for it inside those calls. I can't see which call it is without the headset on, so `[vr-perf]` now times them: `q_wait` (waiting for the lock), `q_hold=begin/end/acquire/release` (holding it, ms per eye frame), `swait` (swapchain image waits) and `gwait` (the fix's wait).

To check the mechanism I made the paced passes wait for the pass before them while holding the lock (`SM3DL_VR_FORCE_RUNTIME_FILE`). At about 0.9 ms held per frame, the game's submits went from 2 to 17 to 29 ms a second and logic lost a few percent. The worn windows held it about 6 ms a frame.

The fix: the eye thread takes a fence on its submit and waits for it before the next xrBeginFrame, outside the lock. If the runtime is waiting for our last frame's GPU work, it's already done by the time we call in. With the runtime-like wait on, that took the game's submits back to 1.9 ms a second and logic to 29.9, with 0 missed frames. The eye thread waits 0.5 to 1.1 ms a frame there instead. `SM3DL_VR_EYE_FENCE=0` turns it off; `SM3DL_VR_EYE_FENCE_FILE` switches it with a file in diagnostic runs. Eye dumps after the fix are the same 1-1 picture in both eyes (r3 `yaw0`, `lean`).

What's left here: if the runtime waits on the compositor rather than on our work, the fence won't cover it, and `q_hold` in a worn run will show it. The eye pass itself is the GPU's biggest cost. The game's course HUD target (160 by 1176) also takes about 1.4 ms of GPU on every game frame, about 100 ms a second, which is a lot for what it draws.

## What's left on the speed path

- The GPU has room now in the flat game (about 120 to 140 ms a second of 1,000 in 1-1). The per-eye replay is the next GPU cost (VR_ARCHITECTURE.md section 10).
- Variant build time: 95 ms each on Turnip. Mesa's disk cache hides it after the first run; a smaller template (fewer unrolled lights) would cut it too.
- Assembly and triangle setup, 84 to 94 ms a second on the command thread after shading in the flat game, and 165 to 185 at 60 game frames in VR with the capture's copy in it (2026-11-25, above). It could run per chunk on the lanes for list draws.
- The 2,300 to 2,900 interpreted draws a second on one command thread: find which flow construct they use. In VR at 30 game frames the `jit:` lines put them on the quieter of the two list threads (about 1,700 compiled and 2,100 interpreted draws a second against 11,700 and none), and `run_shader` is under 0.5% of samples, so they're not worth chasing yet.
- The VR replay builds its variant pipelines in place (they use their own vertex stage), so a new setup in the replay still stalls. Same worker thread when the replay runs on the Frame.

## What an AArch64 speed path needed (before the JIT)

To reach 30 Hz logic with the 60 fps patch on, the command thread has to do the same work in about 40% of the time (from 935 ms a second at 25 frames to about 15 ms a frame at 60).

1. An AArch64 vertex JIT. The x86 one is about 500 lines of xbyak on top of `pica_shader_flow.h`, which already does the arch-neutral part (uniform branches resolved per draw state, the specialised instruction stream). An AArch64 back end can reuse that and emit NEON with oaknut (header-only, MIT) or a small hand emitter. Every SSE op it uses has a direct NEON equivalent, and the MIN/MAX, MOVA and NaN rules above apply. It needs `__builtin___clear_cache` after writing code, and the existing `SM3DL_VERIFY_VERTEX` mode checks it against the interpreter bit for bit. Interpreter to JIT is the 74% part.
2. Better use of the cores. Only 1.7 of 5 are busy. Shading smaller draws in parallel, or overlapping draw setup for the next draw with shading of the current one, attacks the same critical path from the other side.
3. If both fall short, render the game at 30 guest frames a second on the Frame (logic is 30 Hz anyway) and let the VR side interpolate, which halves the shading work.

I don't think a NEON-tuned interpreter alone closes a 2.5x gap, since `run_shader` already does its arithmetic in NEON. I haven't split its time between decode, dispatch and maths yet (`perf annotate` on `run_shader` would).

## The VR build on the Frame (2026-11-24)

The VR build is its own Steam title, `SM3DLFrameVR` (app id 2623355626), built with `SM3DL_FRAME_VR=1 tools/steam_frame/build.sh` and installed with `FRAME_TITLE=SM3DLFrameVR tools/steam_frame/frame.sh install <package>`. Set its per-app rate to 90 before launch with `frame.sh refresh 90`. It draws both eyes every frame at 1,728 square. The table, its keys, the control map and the wear test are in VR_ARCHITECTURE.md (Eye budget decision and section 11).

2026-11-24: the course HUD floats over the table's far edge now, as the game's own sprites in three groups, and the top-screen monitor is gone from the default (`hud_mode` floating, monitor or off; `hud_height`, `hud_distance`, `hud_scale` in `vr.ini`). How it's built is in VR_ARCHITECTURE.md, section 11, "The floating HUD". The atlas is one extra 1200x840 pass per new game frame (30 a second) plus its mip chain.

2026-11-25: the HUD groups show what they should now: coins with lives under them, the Star Medals with the reserve slot, and the timer (VR_ARCHITECTURE.md, "The floating HUD", has what was wrong). GPU per eye pass at 1,728 in 1-1, from the same run script's traces:

| Build | Standing | Running |
|---|---|---|
| 0579724 (HUD with the lower screen in it, no strip) | 2.28 ms | 2.26 ms |
| 1843f31 | 2.10 ms | 2.14 ms |

Logic held 29.9 updates a second in both. One run each, so I wouldn't read much into the 0.1 to 0.2 ms between them; the fix didn't add anything to the eye passes. Both are above the 2.00 ms measured at 4343691 before the floating HUD and the per-model cache went in, and I haven't split that up.

1-1 on the Frame with 4343691, forced eyes from a synthetic seated head (nobody wearing it), 10 s windows:

| Eye size | Where | fps | Missed | GPU per eye | CPU record |
|---|---|---|---|---|---|
| 1,120 | standing | 90.0 | 0 | 1.37 ms | 2.37 ms (max 8.8) |
| 1,120 | running | 90.0 | 0 | 1.34 ms | 2.34 ms (max 4.7) |
| 1,728 | standing | 90.0 | 0 | 2.00 ms | 2.30 ms (max 6.2) |
| 1,728 | running, leaning in | 90.0 | 0 | 2.00 ms | 2.32 ms (max 5.7) |

Frames are missed in the windows with an eye dump (each one waits on a fence) and while the replay builds its first pipelines, about 85 ms each on a worker.

2026-11-25: the square table is gone. The level fades into the sky past `view_radius` (0.5 m, 2,000 units) over `fade_width` (0.2 m), the anchor's height follows the ground, and the clipping judge wakes every actor in the drawn area, so the frozen cache is off by default. This reverses the 2026-11-24 "frozen, presentation only" choice at the user's request. How it works, the keys and the wear test are in VR_ARCHITECTURE.md, section 11, "The play area". Numbers in 1-1 with the same run script (forced render, synthetic seated head, 10 s windows outside the dump windows):

| Build | GPU per eye standing | GPU per eye running | GPU busy | Logic updates/s | Eyes | Command thread CPU ms/s |
|---|---|---|---|---|---|---|
| 1843f31 (square table, frozen cache) | 2.10 ms | 2.14 ms | 55% | 29.9 | 90.0, 0 missed | about 470 |
| 7152eae (play area) | 2.40 ms | 2.60 ms | 60 to 63% | 29.9 | 90.0, 0 missed | 466 to 496 standing, 479 to 550 running, up to about 600 near the bridge |

The eye now has three passes: the quarter-size sky picture (0.05 ms), the level and the fade (2.35 ms together standing). The level's pass costs about what the whole square table did, because more of each eye is level and less is sky. The command thread works harder because more actors are awake and drawn live: about 5.9 M vertices a second standing at the start against 5.4 M before, and up to 7.1 M near the first bridge with the Goombas, coins and Cheep Cheeps there all awake. Logic held 29.9 updates a second throughout, but that is less headroom on the command thread than before, so a busier course could be where it runs out first.

2026-11-25: the play area is wider (`view_radius` 0.7 m, `fade_width` 0.25 m), and it fades in courses with no sky too, like 1-2. At 0.5, 0.7 and 0.9 m the eyes' GPU time hardly changed; the command thread went from 540 to 604 to 720 ms/s running in 1-1, because more actors are awake. Logic held 29.9 at all three. The table and why 0.7 are in VR_ARCHITECTURE.md, section 11, "Wider, and courses with no sky". All of those runs had the headset in standby, so there's no new 90 Hz figure.

2026-11-25: the eyes draw the game's stencil shadows now. The volumes always reached the eyes, but the full-screen quads that darken the marked pixels were going to the HUD atlas, so the eyes had no shadows at all. Details in VR_ARCHITECTURE.md, section 11, "Shadows in the eyes".

2026-11-25: the HUD floats in front of the play area now (`hud_range` 0.6 m, `hud_pitch` 12 degrees; `hud_height` and `hud_distance` are retired) and is drawn over the level, the right bumper uses the reserve item, and the reserve slot loses the lower screen's white backdrop (the key keeps white that the item surrounds and leaves the ring to its own sprite). VR_ARCHITECTURE.md, "The HUD in front", has the details and numbers.

In VR the game draws 30 frames a second (`game_frames`), which holds 29.9 logic updates a second standing and running in 1-1 with the eyes at 1728 and 90 Hz. Drawing all 60 left it at 20 to 28, slow motion; the measurements and how the skip works are in VR_ARCHITECTURE.md (Game frames in VR).

2026-11-25: the eyes blend scene motion between game frames (`motion_interp`, default 1), so Mario and everything else move evenly at the eyes' rate instead of 60 frames a second stepping 2, 1, 2 on a 90 Hz display. It shows the scene 12 to 14 ms later, costs the headset thread about 2 ms per game frame (most of which was there already), up to a quarter of a millisecond an eye on the GPU while things move, and nothing on the command thread. VR_ARCHITECTURE.md, "Motion between game frames", has how and the numbers.

Two things from the first build's profile:

- Upload. Each new guest frame's vertices go up once, about 9 MB, so at 60 guest frames that's about 550 to 700 MB a second whatever the headset rate (the `upload=` field counts 10 s). It's the raw triangles before the CPU cull at 96 bytes a vertex, which the eyes need for their own culling. The upload now reuses one cycled transfer buffer instead of making a 9 MB one per frame. Shrinking it further means a smaller vertex format for the replay, which I've left.
- `__kernel_clock_gettime` at 16% of the process. perf's call graph puts all of it in the vertex lanes' spin: `sm3dl_spin_wait` reads `steady_clock` every 32 spins for up to 50 us before a lane sleeps (`SM3DL_VERTEX_SPIN_US`). It's time spent waiting, not work, and it's the flat build's tuned setting, so I've left it. If the headset thread ever gets short of CPU, a shorter spin is the first thing to try.
