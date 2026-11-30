# Building pcsx2.app

The port builds against **PeOS's tree** (private): its cross toolchain
(`x86_64-peos-gcc`, `x86_64-peos-g++`), its C library and the libraries
already ported there (SDL3 with PeOS's drivers, Mesa with PeOS's OpenGL,
FreeType, and the libraries PCSX2 needs).

**PeOS's own repository is private, and stays private.** What is public:
PeOS's C library and its headers, in the
[Starlight App Kit](https://github.com/teddi201252/starlight-app-kit)
(`sdk/`), and the toolchain's recipe (in
[peos-d2d](https://github.com/teddi201252/peos-d2d), `toolchain/`). The
ported libraries this port links are planned to come with the kit ("the
ports' SDK"). Until they do, the build below needs PeOS's private tree, and
this repository is to read: how a big C++20 program (an emulator with
recompilers, OpenGL and SDL3) becomes a PeOS app. With PeOS's tree:

## 1. PeOS

```
cd peos
make                                             # the kernel and the system
tools/peos-toolchain/build.sh all                # the x86_64-peos toolchain and its sysroot
bash userland/ports/sdl3/build.sh all            # SDL3 with PeOS's video, audio and controller drivers
bash userland/ports/freetype/build.sh fetch build install
make pcsx2-libs                                  # zlib, libpng, libjpeg-turbo, libwebp, lz4, zstd, plutovg, plutosvg, rapidyaml
bash userland/ports/mesa/build.sh all            # Mesa: libGL-peos.a and libdrm.a for apps
```

Inside PeOS this port is `userland/ports/pcsx2`. This repository has the
same files at its top: next to a PeOS checkout (`../peos`), or with
`PEOS_DIR`:

```
PEOS_DIR=/path/to/peos ./build.sh
```

## 2. PCSX2

Your computer needs CMake (and Ninja, if you have it), curl and Python 3.

```
./build.sh fetch    # PCSX2 2.8.2 (SHA-256), with patches/ applied in order
./build.sh build    # the core (common/, pcsx2/), its unit tests and the host
./build.sh app      # pcsx2.app: the host, PCSX2's resources, patches.zip; no BIOS, no game
```

or `./build.sh` for all three. The work goes to `build/pcsx2` in the PeOS
checkout (`PCSX2_WORK` to choose another folder); nothing is written here.
`patches.zip` (the games' patches) is made from
[pcsx2_patches](https://github.com/PCSX2/pcsx2_patches) at a fixed commit,
checked with its SHA-256.

## 3. Your BIOS and your games

PCSX2 needs a PS2 BIOS, dumped from your own console, and your own games
(ISO or CHD). Put the BIOS's folder and the games on a USB stick (FAT32 or
exFAT). In Big Picture, the BIOS settings ask for the BIOS folder (the
stick is `/media1`, `/media2`...); then start a game from the stick.

## 4. Trying it in QEMU (in PeOS's tree)

OpenGL needs QEMU's `virtio-vga-gl` (virgl). The tests:

```
make test-pcsx2-unit                              # PCSX2's unit tests inside PeOS
make test-pcsx2-app                               # Big Picture: drawn, the BIOS settings, the controller on pad 1,
                                                  # the file selector, the wheel, Caps+S, at rest when idle
make test-pcsx2-bios PCSX2_BIOS_DIR=<your BIOS folder>
make test-pcsx2-game PCSX2_BIOS_DIR=<your BIOS folder> PCSX2_GAME=<your disc image>
```

The last two copy your files to a stick image in `/tmp`, made for the run
and removed at the end; without them they say SKIP. `test-pcsx2-game`
plays four minutes, presses keys on the way, pauses the game at the end
(the CPU must rest) and saves the window every 15 s.
