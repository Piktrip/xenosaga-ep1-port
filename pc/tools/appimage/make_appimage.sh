#!/bin/bash
# Builds dist/Xenosaga-PC-<commit>-x86_64.AppImage from build-pc/xenosaga and
# the settings launcher (pc/launcher/build.sh, run from here).
# Needs appimagetool (APPIMAGETOOL=path, or on PATH) and the AppImage runtime
# (RUNTIME=path to runtime-x86_64, passed to appimagetool --runtime-file).
# No game data goes in: the AppRun reads the user's own disc image.
set -euo pipefail
cd "$(dirname "$0")/../../.."
ROOT="$PWD"
APPDIR="${APPDIR:-$ROOT/build-pc/AppDir}"
OUT="$ROOT/dist"
TOOL="${APPIMAGETOOL:-appimagetool}"
VER="$(git rev-parse --short HEAD)"

[ -x build-pc/xenosaga ] || { echo "build build-pc/xenosaga first" >&2; exit 1; }
pc/launcher/build.sh >/dev/null           # build-pc/launcher/xenosaga-launcher
rm -rf "${APPDIR:?}"
mkdir -p "$APPDIR"/{lib32,lib64,usr/bin,usr/libexec/xenosaga-pc,usr/share/xenosaga-pc} "$OUT"

# libs_of <loader-ldd> <file>...: the shared objects ldd resolves for the files.
copy_deps() {        # <dest> <exclude-regex> <file>...
    local dest=$1 skip=$2; shift 2
    ldd "$@" 2>/dev/null | awk '/=> \//{print $3} /^\t\/.*ld-linux/{print $1}' | sort -u | while read -r lib; do
        [[ "$(basename "$lib")" =~ $skip ]] && continue
        cp -Ln "$lib" "$dest/" 2>/dev/null || true
    done
}

# Never bundled: the GL/Vulkan/driver stack must match the host's driver.
DRIVER='^(libGL|libGLX|libEGL|libGLdispatch|libOpenGL|libvulkan|libnvidia|libcuda|libOpenCL|libdrm|libgbm|libva|libvdpau)'

# ---- the game (32-bit) ----
cp build-pc/xenosaga build-pc/launcher/xenosaga-launcher "$APPDIR/usr/bin/"
strip --strip-debug "$APPDIR/usr/bin/xenosaga" "$APPDIR/usr/bin/xenosaga-launcher"
SDL_EXTRA=(libSDL3.so.0 libX11.so.6 libX11-xcb.so.1 libxcb.so.1 libXext.so.6 libXcursor.so.1 libXi.so.6 libXfixes.so.3
           libXrandr.so.2 libXss.so.1 libXinerama.so.1 libXrender.so.1 libXtst.so.6 libXau.so.6 libXdmcp.so.6
           libxkbcommon.so.0 libwayland-client.so.0 libwayland-egl.so.1 libwayland-cursor.so.0
           libpulse.so.0 libpulse-simple.so.0 libasound.so.2 libudev.so.1 libdbus-1.so.3)
files=(build-pc/xenosaga build-pc/launcher/xenosaga-launcher)
for l in "${SDL_EXTRA[@]}"; do [ -e "/usr/lib32/$l" ] && files+=("/usr/lib32/$l"); done
copy_deps "$APPDIR/lib32" "$DRIVER" "${files[@]}"
for l in "${SDL_EXTRA[@]}"; do [ -e "/usr/lib32/$l" ] && cp -Ln "/usr/lib32/$l" "$APPDIR/lib32/" 2>/dev/null || true; done
cp -L /usr/lib32/ld-linux.so.2 "$APPDIR/lib32/ld-linux.so.2"

# ---- ffmpeg / ffprobe (64-bit, own glibc and loader) ----
cp /usr/bin/ffmpeg /usr/bin/ffprobe "$APPDIR/lib64/"
copy_deps "$APPDIR/lib64" '^(libGL|libGLX|libEGL|libvulkan|libnvidia|libcuda|libOpenCL)' /usr/bin/ffmpeg /usr/bin/ffprobe
cp -L /usr/lib64/ld-linux-x86-64.so.2 "$APPDIR/lib64/ld-linux-x86-64.so.2"
for t in ffmpeg ffprobe; do
    cat > "$APPDIR/usr/libexec/xenosaga-pc/$t" <<EOF
#!/bin/sh
d="\$(dirname "\$(readlink -f "\$0")")/../../../lib64"
exec "\$d/ld-linux-x86-64.so.2" --library-path "\$d" "\$d/$t" "\$@"
EOF
    chmod +x "$APPDIR/usr/libexec/xenosaga-pc/$t"
done

# the launcher's font is Noto Sans (SIL Open Font License)
cp /usr/share/licenses/noto-fonts/LICENSE "$APPDIR/usr/share/xenosaga-pc/NotoSans-LICENSE.txt" 2>/dev/null || true

# ---- AppRun, desktop entry, icon ----
# Event Theatre previews and the editable scene names list
cp pc/data/theatre.pak pc/data/theatre_names.txt "$APPDIR/usr/share/xenosaga-pc/"
cp pc/tools/appimage/AppRun "$APPDIR/AppRun"; chmod +x "$APPDIR/AppRun"
cat > "$APPDIR/xenosaga-pc.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Xenosaga Episode I (PC port)
Exec=xenosaga
Icon=xenosaga-pc
Categories=Game;
Terminal=false
EOF
python3 - "$APPDIR/xenosaga-pc.png" <<'EOF'
import struct, sys, zlib
w = h = 256
rows = b"".join(b"\x00" + bytes((30 + y // 4, 40 + y // 3, 90 + y // 2, 255)) * w for y in range(h))
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
open(sys.argv[1], "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                              + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))
EOF

echo "AppDir: $(du -sh "$APPDIR" | cut -f1), $(ls "$APPDIR/lib32" | wc -l) 32-bit libs, $(ls "$APPDIR/lib64" | wc -l) 64-bit files"
ARCH=x86_64 "$TOOL" ${RUNTIME:+--runtime-file "$RUNTIME"} --comp zstd "$APPDIR" "$OUT/Xenosaga-PC-$VER-x86_64.AppImage"
ls -la "$OUT/Xenosaga-PC-$VER-x86_64.AppImage"
