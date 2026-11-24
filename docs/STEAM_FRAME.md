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

## Next steps for the Frame build

1. Add an `aarch64` cross toolchain file and sysroot prep (copy the Star Fox Enhanced pieces), and allow the arch in `CMakeLists.txt`.
2. Make the shader path build without xbyak (interpreter only), and give `pica_shader_arithmetic.h` and the SSE triangle code NEON or scalar versions. Check them against x86 output with the existing `SM3DL_VERIFY_VERTEX` mode.
3. Validate the ELF's ABI floor, then run a flat build on the Frame and measure guest fps and vertex shading time in a course before any VR work depends on it.
