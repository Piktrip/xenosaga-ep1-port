#!/bin/bash
# Builds the settings launcher: build-pc/launcher/xenosaga-launcher (Linux,
# 32-bit like the game, so the AppImage's bundled 32-bit SDL serves both), or
# with TARGET=win32 build-win/launcher/xenosaga-launcher.exe (32-bit for the
# same reason: one SDL2.dll next to both exes; MinGW-w64 and the SDL2 MinGW
# development package, SDL2_MINGW=<its folder>; see pc/windows/README.md).
#
# The font atlas is baked from Noto Sans (FONT / FONT_BOLD override) with
# Pillow into the build folder.
set -euo pipefail
cd "$(dirname "$0")/../.."
TARGET="${TARGET:-linux32}"
FONT="${FONT:-/usr/share/fonts/noto/NotoSans-Regular.ttf}"
FONT_BOLD="${FONT_BOLD:-/usr/share/fonts/noto/NotoSans-Bold.ttf}"
SRC=pc/launcher
case "$TARGET" in
linux32)
    OUT=build-pc/launcher
    mkdir -p "$OUT"
    CC="${CC:-gcc}"
    CFLAGS=(-m32 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-format-truncation
            -D_FILE_OFFSET_BITS=64 $(PKG_CONFIG_PATH=/usr/lib32/pkgconfig pkg-config --cflags sdl2))
    LIBS=($(PKG_CONFIG_PATH=/usr/lib32/pkgconfig pkg-config --libs sdl2) -lm -lpthread)
    PLAT=$SRC/lplat_posix.c
    BIN=$OUT/xenosaga-launcher
    ;;
win32)
    OUT=build-win/launcher
    mkdir -p "$OUT"
    CC="${CC:-i686-w64-mingw32-gcc}"
    SDL2_MINGW="${SDL2_MINGW:?set SDL2_MINGW to the SDL2 MinGW package folder (SDL2-2.x.y)}"
    CFLAGS=(-O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-format-truncation
            -I"$SDL2_MINGW/i686-w64-mingw32/include/SDL2" -D__USE_MINGW_ANSI_STDIO=1 -Dmain=SDL_main)
    "${WINDRES:-i686-w64-mingw32-windres}" -I pc/windows pc/windows/launcher.rc -O coff -o "$OUT/launcher.res.o"
    LIBS=("$OUT/launcher.res.o" -L"$SDL2_MINGW/i686-w64-mingw32/lib" -static-libgcc -lmingw32 -lSDL2main -lSDL2 -mwindows -lshell32)
    PLAT=$SRC/lplat_win32.c
    BIN=$OUT/xenosaga-launcher.exe
    ;;
*) echo "TARGET is linux32 or win32" >&2; exit 1 ;;
esac
if [ ! -f "$OUT/font_atlas.h" ] || [ "$SRC/mkfont.py" -nt "$OUT/font_atlas.h" ]; then
    python3 "$SRC/mkfont.py" "$FONT" "$FONT_BOLD" "$OUT/font_atlas.h" 64
fi
"$CC" "${CFLAGS[@]}" -I"$OUT" -I"$SRC" -o "$BIN" \
    "$SRC/launcher.c" "$SRC/disc.c" "$SRC/convert.c" "$PLAT" "${LIBS[@]}"
echo "$BIN"
