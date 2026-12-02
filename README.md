# Super Mario 3D Land VR

This is a VR port of Super Mario 3D Land (Nintendo 3DS, 2011) for the Valve Steam Frame. It's a personal project, shared in case it's useful to someone else.

## Install

Grab `SM3DLVR-v0.1.0-SteamFrame-install.zip` from the [latest release](https://github.com/astromaddie/sm3dl-vr/releases/latest). It's experimental. The zip has the source and two scripts, not the game: the script builds the game from your ROM. You need your own decrypted European ROM (`CTR-P-AREP`, as `.3ds`, `.cci` or `.cxi`), an x86-64 Linux PC or WSL with about 6 GB free, and SSH access to your Frame. Unzip it on the PC and run this from WSL or Linux:

```bash
./build-sm3dl-vr.sh "YourRom.3ds" --frame steamos@frame.local
```

It builds the game on the PC (about 20 minutes on mine), copies it to the Frame and adds Super Mario 3D Land VR to your Steam library at 90 Hz. The release notes have the rest.

The level and Mario sit on a miniature table in front of you. Each eye gets a real 3D render from your head pose, so you can lean in and look around the course. Game logic stays at the original 30 Hz and the headset runs at 90 Hz.

## What it's built on

It's a fork of [Okxmir/super-mario-3d-land-recompiled](https://github.com/Okxmir/super-mario-3d-land-recompiled), a native PC port of the game. That project uses [Clockwork](https://github.com/watchmakerers/clockwork) to statically recompile the 3DS ARM code into C, and its runtime emulates the 3DS services and the PICA200 GPU. It also pulls in the 60 fps ARM patch from [AlonBorodAHub/mario-3d-land-60fps](https://github.com/AlonBorodAHub/mario-3d-land-60fps). Thanks to all of them. The original README is in [docs/UPSTREAM_README.md](docs/UPSTREAM_README.md).

## What the VR port does

- Builds for the Steam Frame as a Linux ARM64 binary, cross-compiled on a PC, with an AArch64 vertex shader JIT and NEON versions of the x86 SIMD code.
- Replays each game frame's triangles once per eye, so you get real depth and head tracking instead of a flat screen.
- Draws the play area as a miniature around Mario. The level fades into the sky past a set distance, and the game's shadows show in the eyes.
- Floats the course HUD (coins, lives, Star Medals, the reserve item and the timer) in front of the play area.
- Shows the title, the world map and other scenes that aren't play on a big theatre screen.
- Blends motion between game frames so it looks even at the headset's rate.
- Maps the Frame controller to the 3DS buttons. The right stick snap-turns the table, and the left grip with the right stick changes its scale and height.
- Keeps its settings in a `vr.ini` file. [docs/VR_ARCHITECTURE.md](docs/VR_ARCHITECTURE.md) lists every key.

The regular PC build from upstream still works too, on Windows x64 and Linux x86-64.

## What you need

- Your own decrypted European ROM of Super Mario 3D Land (`CTR-P-AREP`, in `.3ds`, `.cci` or `.cxi` format). The build checks it. No ROM or game data is in this repo.
- For the Frame build, a Windows or Linux x86-64 PC with WSL (or Linux) to build on. The Rust tools that unpack and recompile the game only run on x86-64.
- A Steam Frame that you can reach over SSH.

## Building by hand

The release ZIP above does all of this. It offers to apt install any build tools you're missing, fetches the pinned pieces, builds the game from your ROM and adds "Super Mario 3D Land VR" to the Frame's library as a normal entry. Steam on the headset restarts once while it does that. The same two scripts are in `tools/steam_frame/` (`build-sm3dl-vr.sh` and `install-sm3dl-vr.sh`), and `package_release.sh` makes the ZIP.

The manual way, from WSL on the build PC:

```bash
SM3DL_FRAME_VR=1 bash tools/steam_frame/build.sh --cartridge "YourRom.3ds" ~/build/sm3dl-frame
FRAME_TITLE=SM3DLFrameVR bash tools/steam_frame/frame.sh install ~/build/sm3dl-frame/package/SM3DLFrameVR
bash tools/steam_frame/frame.sh refresh 90
```

The package holds game files made from your ROM, so it's for your own device only. Don't share it.

The details, including the toolchain, the sysroot and how I set up the build environment, are in [docs/STEAM_FRAME.md](docs/STEAM_FRAME.md). `tools/steam_frame/frame.sh` is written for my own setup (a shared Frame with a booking script), so you'll probably want to adapt it. How the VR renderer works is in [docs/VR_ARCHITECTURE.md](docs/VR_ARCHITECTURE.md).

For the desktop builds, see [BUILD.md](BUILD.md).

## Controls

| Frame controller | 3DS or table |
|---|---|
| Left stick | Circle Pad |
| A, B | B, A (jump) |
| X, Y | Y, X (run and grab) |
| Left trigger | L (crouch) |
| Right trigger or right grip | R (crouch) |
| Left bumper | ZL |
| Right bumper | Reserve item |
| Menu | Start |
| View, short press | Select |
| View, hold for 1 s | Recentre |
| D-pad | D-pad. Up also uses the reserve item. |
| Right stick left or right | Snap-turn the table |
| Left grip held, right stick left or right | Table scale |
| Left grip held, right stick up or down | Table higher and farther, or lower and nearer |

Changes you make with the right stick are saved to `vr.ini`.

## Known gaps

- Only course 1-1 and the title and map scenes have had real attention. Other courses might have actors that behave oddly, or level geometry that gets culled by view.
- A new run from an empty save can stall on the title screen after the StreetPass prompt. Declining StreetPass and starting from an existing save avoids it.
- In VR the game draws 30 frames a second instead of 60. Drawing all 60 slowed the game down.
- The command thread has little spare time in busy scenes, because every actor in the drawn area stays awake. Widening the play area makes it worse.
- Only the European ROM is supported.
- The Frame build is a cross build, so you need an x86-64 Linux PC or WSL to make it, and the first build takes a while.

## Support

I made this for myself, so I'm not promising support or fixes. Issues and pull requests are welcome, but I might not get to them.

## License

MIT, same as upstream. See [LICENSE](LICENSE) for the project and [licenses/](licenses/) for the third-party notices (CityHash, Clockwork and Luigi's Mansion 2 Recompiled). Super Mario 3D Land belongs to Nintendo. This project doesn't include any of its code or assets.
