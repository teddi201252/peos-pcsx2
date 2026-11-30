# PCSX2 on PeOS (PlayStation 2)

The port of [PCSX2](https://github.com/PCSX2/pcsx2) 2.8.2, the PlayStation 2
emulator, to [PeOS](https://github.com/teddi201252). Its interface is
PCSX2's own Big Picture, in a Starlight window. It plays **your own** games
with **your own** PS2 BIOS: neither comes with it.

**State** (2026-11-30): a game plays at full speed (50 of 50 frames a
second, PAL) on a MacBook Pro (Intel GPU, OpenGL through Mesa) and in QEMU
(virgl), with the keyboard or a game controller (an Xbox controller on its
cable, others through PeOS's controllers), sound through SDL3. The
recompilers (EE, IOP, VU, VIF) run: PeOS is W^X, so each one's code area is
writable only while it writes its code and executable before the code runs,
never both at once.

How it gets your files: put your BIOS dump (its folder) and your games (ISO
or CHD) on a USB stick. In Big Picture, the BIOS settings ask for the BIOS
folder (the stick is `/media1`, `/media2`...); then start a game from the
stick. Settings, memory cards and save states go to
`/starlight/config/pcsx2`.

A controller is put on pad 1 by itself when it comes (pad 1 starts on the
keyboard: the arrows, K the cross, L the circle, J the square, I the
triangle, Return Start, Backspace Select; Esc PCSX2's menu). Caps+S pastes
the clipboard into Big Picture's text fields.

How to build it: [docs/BUILDING.md](docs/BUILDING.md).

| File or folder | What it is |
| --- | --- |
| `build.sh` | fetches PCSX2 2.8.2 (SHA-256), patches it, builds the core, its unit tests and the host with CMake; `app` makes `pcsx2.app`, with the games' patches (`patches.zip`, from PCSX2's own repository at a fixed commit) |
| `host/` | the host: Big Picture in a Starlight window (the window's pixels, the keyboard, the mouse and its wheel, the controllers, the clipboard), the CPU thread, OpenGL through PeOS's Mesa |
| `bundle/` | the Starlight bundle: `app.ini` (capabilities, the folders it may read), the icon, the host's texts (Italian, English) |
| `patches/0001`-`0003` | PeOS as a platform for CMake, cpuinfo and PCSX2's common library (files, threads, memory, the clock) |
| `patches/0004`, `0008` | W^X: the code area reserved writable, and every place a recompiler writes code (`CodeWX.h`) |
| `patches/0005`, `0006` | the core and the third-party libraries on PeOS (no network adapters, no Discord, no D-Bus) |
| `patches/0007` | the host in PCSX2's tree, OpenGL on PeOS (`GLContextPeOS`), Big Picture drawing only while something moves |
| `patches/0009` | the file selector starts from the places the app may read (the USB sticks), not from `/` |
| `patches/0010` | a read of the game's disc image of 50 ms or more is said in the log |
| `pcsx2tests.c` | runs PCSX2's unit tests (`common_test`, `core_test`) inside PeOS |
| `docs/BUILDING.md` | how to build it with a PeOS checkout, and try it in QEMU |

What PeOS gives it, in PeOS's tree: the real SDL3 with PeOS's video, audio
and controller drivers (`userland/ports/sdl3`), Mesa with PeOS's OpenGL
(`userland/ports/mesa`), FreeType and the libraries PCSX2 needs
(`userland/ports/pcsx2libs`).

## License

PCSX2 is free software under the **GNU General Public License, version 3
or later**; so is this port, its host included: see [LICENSE](LICENSE).
The games' patches (`patches.zip`) are PCSX2's, fetched from
[pcsx2_patches](https://github.com/PCSX2/pcsx2_patches) as PCSX2 does. No
BIOS, game or log is in this repository, nor in the app.
