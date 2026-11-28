# Windows build: plan and scaffold

Goal: a Windows folder (zip) with the same launcher and features as the
AppImage: `Xenosaga.exe` (the launcher) next to `xenosaga-game.exe` (the game; a different name because Windows file names ignore case),
`SDL2.dll`, `ffmpeg.exe`, `ffprobe.exe` and a `mods` folder. Double-click
`Xenosaga.exe` (or add it to Steam as a non-Steam game): the same
gamepad-friendly launcher, first-run conversion into `mods\Original`, and
Launch.

## What is ready

| Piece | State |
| --- | --- |
| Launcher UI, disc reader, first-run conversion (`pc/launcher/launcher.c`, `disc.c`, `convert.c`) | Portable C + SDL2, shared with Linux. |
| Launcher OS layer for Windows (`pc/launcher/lplat_win32.c`) | Folders, `CreateProcess` with pipes for ffmpeg (each child inherits only its own three handles), drive list for the file browser, portable layout: settings, saves and `convert.log` in `user\` and mods in `mods\` next to the exe when that folder is writable, else `%APPDATA%` / `%LOCALAPPDATA%`. |
| Launcher build | `TARGET=win32 SDL2_MINGW=build-win/sdk/sdl2/SDL2-2.32.10 pc/launcher/build.sh` → `build-win/launcher/xenosaga-launcher.exe`. **32-bit**, like the game, so one `SDL2.dll` serves both exes. Needs only Windows 10+ system DLLs (UCRT) and `SDL2.dll`. |
| UTF-8 paths, DPI | `launcher.manifest` sets the process code page to UTF-8 (so `fopen` / `-A` APIs take UTF-8 paths, Windows 10 1903+) and per-monitor DPI awareness; `build.sh` links it in through `launcher.rc`. |
| Package | `pc/windows/make_zip.sh` → `dist/Xenosaga-PC-<commit>-windows.zip` (folder `Xenosaga-PC\`: `Xenosaga.exe` = launcher, `SDL2.dll`, BtbN ffmpeg 8.1 win64 GPL `ffmpeg.exe`/`ffprobe.exe`, licenses, `README.txt`). Adds `xenosaga-game.exe` from `GAME_EXE` (default `build-win/xenosaga-game.exe`) once it exists. |
| Tested in Wine (11, Xvfb, scripted pad input) | Finds the disc through Wine's `Documents` folder, converts all 110 movies and 148 streams with the Windows ffmpeg, unlocks Launch, and tries to start `xenosaga-game.exe` (fails cleanly while it does not exist). Not yet run on real Windows. |
| Game's mods lookup (`pc/src/pc_mods.c`) | Portable already (`Replacements` → `mods\<kind>` → `Original` → disc). |

The launcher hands the game everything through environment variables
(`XENO_ISO`, `XENO_GAME_DIR`, `XENO_PC_MODS_DIR`, `XENO_PC_RENDERER`,
`XENO_PC_FULLSCREEN`, `XENO_PC_WIDESCREEN`, `XENO_PC_GL_SCALE`,
`XENO_PC_TEXTURE_DIR`) and waits for it, so the Windows game build only has
to read the same variables the Linux build already reads. The game's own
ffmpeg calls should look for `ffmpeg.exe` next to the exe first.

The SDKs (not in git) live in `build-win/sdk/`: `sdl2/SDL2-2.32.10` (from
`SDL2-devel-2.32.10-mingw.tar.gz`, github.com/libsdl-org/SDL/releases) and
`ffmpeg/ffmpeg-n8.1-latest-win64-gpl-8.1` (github.com/BtbN/FFmpeg-Builds).
Compilers: `mingw-w64-gcc` (installed).

## What is left: the game itself (the real work)

The game binary (`xenosaga-game.exe` on Windows) is `gcc -m32` ELF code that relies on Linux in a handful of
well-contained places. A Windows build is **i686-w64-mingw32** (32-bit: the
game keeps 32-bit pointers in its data). By file:

1. **Fixed memory windows** (`pc_memory.c`): the PS2's EE RAM is mapped at
   its own addresses, `0x00100000-0x02000000`, plus `0x10000000`,
   `0x11000000`, `0x12000000`, `0x70000000`. On Windows the exe's default
   image base (`0x00400000`) sits inside the EE RAM window, so link with
   `-Wl,--image-base,0x30000000` (or another free range) and reserve the
   windows with `VirtualAlloc(base, size, MEM_RESERVE | MEM_COMMIT,
   PAGE_READWRITE)` from a TLS callback or the very first constructor, before
   the CRT heap and thread stacks take low addresses. Check with VMMap that
   nothing (ASLR'd DLLs: SDL2, the GL driver) lands there; `--disable-dynamicbase`
   on the exe helps.
2. **Game threads** (`pc_kernel.c`, `pc_iop_kernel.c`, also `pc_core.c`,
   `pc_fpu.c`): cooperative threads are `ucontext` (`makecontext` /
   `swapcontext`). Windows Fibers are the exact equivalent:
   `ConvertThreadToFiber` once per host thread, `CreateFiber(stack, fn)`,
   `SwitchToFiber`. Thread stacks from `mmap` become `VirtualAlloc`, or let
   `CreateFiber` allocate them.
3. **ffmpeg subprocesses** (`pc_movie.c`, `pc_audio_mods.c`, `pc_core.c`):
   `fork` + `execvp` + pipes become `CreatePipe` + `CreateProcess` (see
   `lp_spawn` in `lplat_win32.c`, which can be shared), `waitpid` becomes
   `WaitForSingleObject`, `kill` becomes `TerminateProcess`. The movie
   reader threads read the pipes with `ReadFile`.
4. **Signals** (`pc_core.c`, `pc_fpu.c`, `pc_iop_kernel.c`, `pc_gs_gl.inc`,
   `pc_gs_hdtex.inc`): `SIGFPE`/`SIGSEGV` handlers used for PS2 float rules
   and unaligned 16-byte moves (`XENO_PC_FPE_LOG`) need a vectored exception
   handler (`AddVectoredExceptionHandler`) with the same fix-ups on
   `CONTEXT.Eip`; `SIGUSR1` / dump-after timers become a watchdog thread or
   go away; `SIGPIPE` does not exist.
5. **Small things**: `/proc/self/exe` (`pc_core.c`) → `GetModuleFileNameW`;
   CPU affinity (`sched_*`, `cpu_set_t` in `pc_graphics.c`, `pc_gs.c`) →
   `SetThreadAffinityMask` / `GetActiveProcessorCount`; `clock_gettime`,
   `pthread_*` and `opendir` come from MinGW's winpthreads and dirent;
   `$HOME`/XDG save folder (`pc_input_mc.c`) → `%LOCALAPPDATA%\xenosaga-pc`
   or the launcher's `XENO_SAVE_DIR`.
6. **Build pipeline** (`pc/configure.py`, `pc/tools/link_glue.py`): today
   it pre-links overlays with `ld -r`, localizes symbols with `objcopy`, and
   defines PS2 absolute symbols with a GNU ld script
   (`build-pc/ovl/abs_syms.ld`). MinGW's binutils do all of that on COFF,
   but **i686 MinGW prefixes C symbols with `_`**: every symbol name the
   glue writes (ld scripts, `--keep-global-symbol`, `--redefine-sym`) needs
   the prefix, and code using `asm("name")` labels too. Add a
   `--target win32` switch to `configure.py` that sets the compiler to
   `i686-w64-mingw32-gcc`, the prefix to `_`, and the output to
   `xenosaga-game.exe`. The token rewriter (`pcfix.py`) and the VU1 translator
   are target-independent.
7. **Graphics and sound** need nothing new: SDL2 (window, input, audio) and
   OpenGL 4.3 through SDL work the same on Windows. The GL loader already
   goes through `SDL_GL_GetProcAddress`. Hybrid laptops: export
   `NvOptimusEnablement = 1` and `AmdPowerXpressRequestHighPerformance = 1`
   from the exe so the discrete GPU is used (the Linux AppRun's PRIME
   offload equivalent).
8. **Package**: a `pc/windows/make_zip.sh` that collects `xenosaga-game.exe`,
   the launcher (renamed `Xenosaga.exe`), `SDL2.dll`, a static
   `ffmpeg.exe`/`ffprobe.exe` (GPL builds from gyan.dev or BtbN; both
   include libvorbis, libx264 and the `ipu`/`ads` decoders the conversion
   uses), the Noto Sans license and a `README.txt`, then zips it. An
   Inno Setup installer is optional; the portable folder already keeps
   saves and mods next to the exe.

Order of work: 6 (get it linking, stubs for the rest) → 1 and 2 (boot to the
title screen) → 3 (movies, music) → 4, 5 → 8. Test in Wine first, then on a
real Windows machine with an NVIDIA GPU.

## Things to check on Windows

- ffmpeg's `subfile,,start,N,end,M,,:C:\path\disc.iso` input (used by the
  game and the conversion) with drive-letter paths and non-ASCII folder
  names.
- The launcher's `lp_exec` waits for the game and returns its exit code, so
  Steam sees one process for the whole session.
- Controller: SDL2's game controller database covers XInput and DualShock /
  DualSense; Steam Input works either way.
