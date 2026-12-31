#!/usr/bin/env bash
# PCSX2 for PeOS (docs/pcsx2-port-plan.md, phases 3 and 4): PCSX2 2.8.2's
# core (common/, pcsx2/), its unit tests and our host (host/: Big Picture in
# a Starlight window), built static with the x86_64-peos toolchain against
# the ports' sysroot. The sources are fetched at the fixed
# version, checked (SHA-256) and patched (patches/, in order) under
# build/pcsx2/ (never in git).
#
#   userland/ports/pcsx2/build.sh fetch   PCSX2's sources, checked and patched
#   userland/ports/pcsx2/build.sh build   configure (CMake) and build the core, the tests and the host
#   userland/ports/pcsx2/build.sh app     build/pcsx2/pcsx2.app, the app's bundle
#   userland/ports/pcsx2/build.sh all     all of them
#
# The core needs, in the sysroot: SDL3 (userland/ports/sdl3), FreeType
# (userland/ports/freetype), zlib, and libpng, libjpeg-turbo, libwebp, lz4,
# zstd, plutovg, plutosvg, rapidyaml (make pcsx2-libs,
# userland/ports/pcsx2libs); for the host Mesa's libGL-peos.a and libdrm.a
# (userland/ports/mesa).
#
# The options (phase 0): no Qt, no Vulkan, no X11, no Wayland, no
# libbacktrace; DISABLE_ADVANCE_SIMD=ON (the GS for SSE4.1, AVX and AVX2,
# chosen at start-up). No libcurl, libpcap, D-Bus, udev or Fontconfig on
# PeOS (the patches leave them out). The tests: build/pcsx2/build/bin/
# {common_test,core_test}. The host is copied into PCSX2's tree as
# pcsx2-peos/ (patches/0007 builds it), and is GPL-3.0+ as PCSX2.
#
# The same script is the public copy's (the peos-pcsx2 repository, the
# port's files at its top): there PEOS_DIR names a PeOS checkout (or one
# next to it, ../peos).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
if [ -n "${PEOS_DIR:-}" ]; then
    ROOT="$(cd "$PEOS_DIR" && pwd)"
elif [ -f "$HERE/../../../kernel/main.c" ]; then
    ROOT="$(cd "$HERE/../../.." && pwd)"
else
    ROOT="$(cd "$HERE/../peos" 2>/dev/null && pwd)" || { echo "pcsx2: no PeOS checkout: set PEOS_DIR"; exit 1; }
fi
W="${PCSX2_WORK:-$ROOT/build/pcsx2}"
SYSROOT="$ROOT/build/peos-sysroot"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"

VER=2.8.2
SRC=pcsx2-$VER
SHA256=8d1762d568c92198e61a284064d0e5c0d2c6ab1c5bac60ef1330dd0fe44d10a7
URL=https://github.com/PCSX2/pcsx2/archive/refs/tags/v$VER.tar.gz

# The games' patches (widescreen, fixes: PCSX2's resources/patches.zip, made
# by PCSX2 from this repository of its own), at a fixed commit
GPATCH_COMMIT=835dc05900b9d2360eaccda5f7d75e94ed1241a3
GPATCH_SHA256=d58272a598ae567aa799df1c9ef0ae831ab679af8a9d76e9edba26516fd5fd5c
GPATCH_URL=https://github.com/PCSX2/pcsx2_patches/archive/$GPATCH_COMMIT.tar.gz

sha256_check() {
    if command -v shasum >/dev/null; then shasum -a 256 -c -; else sha256sum -c -; fi
}

patches_sum() {   # the patches the tree was made with: changed, the tree is made again
    cat "$HERE"/patches/*.patch | cksum
}

fetch() {
    mkdir -p "$W/dl"
    local f="$W/dl/$SRC.tar.gz"
    [ -f "$f" ] || { curl -sSLf "$URL" -o "$f.part" && mv "$f.part" "$f"; }
    echo "$SHA256  $f" | sha256_check >/dev/null || { rm -f "$f"; echo "pcsx2: wrong SHA-256 (removed)"; exit 1; }
    rm -rf "${W:?}/$SRC"
    tar -xf "$f" -C "$W"
    for p in "$HERE"/patches/*.patch; do
        patch -d "$W/$SRC" -p1 --quiet < "$p" || { echo "pcsx2: $p does not apply"; exit 1; }
    done
    patches_sum > "$W/$SRC/.peos-patches"
    echo "pcsx2: $SRC fetched and patched in $W"
}

need_libs() {   # say which library is missing, not a CMake error 200 lines long
    local miss=()
    for l in libSDL3.a libfreetype.a libz.a libpng16.a libjpeg.a libwebp.a liblz4.a libzstd.a \
             libplutovg.a libplutosvg.a libryml.a; do
        [ -f "$SYSROOT/usr/lib/$l" ] || miss+=("$l")
    done
    [ ${#miss[@]} -eq 0 ] || { echo "pcsx2: missing in $SYSROOT/usr/lib: ${miss[*]}"; exit 1; }
}

build() {
    [ -d "$W/$SRC" ] && [ "$(cat "$W/$SRC/.peos-patches" 2>/dev/null)" = "$(patches_sum)" ] || fetch
    need_libs
    # the host, into the tree (times kept: only what changed is rebuilt)
    rm -rf "$W/$SRC/pcsx2-peos"
    cp -Rp "$HERE/host" "$W/$SRC/pcsx2-peos"
    local gen=()
    command -v ninja >/dev/null && [ ! -f "$W/build/Makefile" ] && gen=(-G Ninja)
    # pkg-config (FindWebP, FindLZ4...) looks only in the sysroot
    PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR="$SYSROOT" \
    cmake -S "$W/$SRC" -B "$W/build" ${gen[@]+"${gen[@]}"} -Wno-dev \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/userland/ports/d2decomped/toolchain-peos.cmake" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SYSROOT/usr" \
        -DENABLE_QT_UI=OFF -DUSE_VULKAN=OFF -DX11_API=OFF -DWAYLAND_API=OFF -DUSE_BACKTRACE=OFF \
        -DDISABLE_ADVANCE_SIMD=ON -DENABLE_TESTS=ON -DPOSITION_INDEPENDENT_CODE=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=OFF -DBUNDLE_EMOJI_FONT=OFF -DTHREADS_HAVE_PTHREAD_ARG=OFF \
        >"$W/configure.log" 2>&1 ||
        { tail -40 "$W/configure.log"; echo "pcsx2: configure failed ($W/configure.log)"; exit 1; }
    cmake --build "$W/build" -j"$JOBS" --target common PCSX2 common_test core_test pcsx2-peos >"$W/build.log" 2>&1 ||
        { grep -B2 -A8 -m10 "error" "$W/build.log" || tail -40 "$W/build.log"; echo "pcsx2: build failed ($W/build.log)"; exit 1; }
    local t
    for t in "$W/build/bin/common_test" "$W/build/bin/core_test" "$W/build/bin/pcsx2-peos"; do
        [ -x "$t" ] || { echo "pcsx2: $t not built"; exit 1; }
    done
    echo "pcsx2: core, unit tests and host built in $W/build"
}

game_patches() {   # $1: patches.zip, the .pnach files at its root (as Patch.cpp looks them up)
    mkdir -p "$W/dl"
    local f="$W/dl/pcsx2_patches-$GPATCH_COMMIT.tar.gz" d="$W/gpatches"
    [ -f "$f" ] || { curl -sSLf "$GPATCH_URL" -o "$f.part" && mv "$f.part" "$f"; }
    echo "$GPATCH_SHA256  $f" | sha256_check >/dev/null || { rm -f "$f"; echo "pcsx2: patches: wrong SHA-256 (removed)"; exit 1; }
    rm -rf "$d" && mkdir -p "$d" && tar -xf "$f" -C "$d"
    python3 - "$d/pcsx2_patches-$GPATCH_COMMIT/patches" "$1" <<'PY'
import os, sys, zipfile
src, out = sys.argv[1], sys.argv[2]
names = sorted(n for n in os.listdir(src) if n.endswith('.pnach'))
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
    for n in names:
        info = zipfile.ZipInfo(n, date_time=(2026, 1, 1, 0, 0, 0))   # the same zip each time
        info.compress_type = zipfile.ZIP_DEFLATED
        with open(os.path.join(src, n), 'rb') as fh:
            z.writestr(info, fh.read())
print(f"pcsx2: patches.zip: {len(names)} games' patches")
PY
    rm -rf "$d"
}

app() {   # the bundle: the host, PCSX2's resources (fonts, shaders, the game database) and ours
    local app="$W/pcsx2.app" bin="$W/build/bin/pcsx2-peos"
    [ -x "$bin" ] || { echo "pcsx2: build the host first (build)"; exit 1; }
    rm -rf "$app" && mkdir -p "$app/resources"
    "$ROOT/build/toolchain/peos/bin/x86_64-peos-strip" -o "$app/app.bin" "$bin"
    cp "$HERE/bundle/app.ini" "$app/app.ini"
    cp -R "$W/$SRC/bin/resources/." "$app/resources/"
    cp -R "$HERE/bundle/resources/." "$app/resources/"
    cp "$W/$SRC/COPYING.GPLv3" "$app/LICENSE"
    game_patches "$app/resources/patches.zip"
    echo "pcsx2: $app ($(du -sh "$app" | cut -f1), app.bin $(du -h "$app/app.bin" | cut -f1))"
}

case "${1:-all}" in
    fetch) fetch ;;
    build) build ;;
    app) app ;;
    all) fetch; build; app ;;
    *) echo "usage: $0 fetch|build|app|all"; exit 2 ;;
esac
