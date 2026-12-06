# PC port: native Linux build of the game code

This directory builds the decompiled game C (MAIN plus OV01, OV02, OV10, OV11
and OV12: 348 TUs) as **one native 32-bit Linux executable**,
`build-pc/xenosaga`. It is completely separate from the PS2 matching build:

- it reads `src/` and `include/` and writes only `build-pc/` (ignored by git);
- the few source edits it needs are inside `#ifdef XENO_PC` / `#ifndef
  XENO_PC`, so the PS2 preprocessed output is unchanged and `ninja gate`
  still passes;
- most EE-vs-i386 differences are handled by rewriting each preprocessed TU
  (`tools/pcfix.py`), not by editing the sources.

Status: the game boots from your disc image, runs its threads, shows the
boot memory-card check and the **title screen**, and with New Game loads the
opening scene, whose 3D models render correctly (textured, lit, z-buffered)
through an emulated PS2 graphics path. Sound plays through the game's own
IOP sound driver (`src/audio`) on an emulated SPU2. Full-screen movies play
through `ffmpeg` and can be replaced with your own MP4s (see "Movies"); with
them the opening plays through to the game proper: New Game reaches the
first field (the Virtual Tutorial), where Shion walks and runs under player
control. It runs at full speed (30 frames per second) in the opening 3D
scene.

How it works, in one paragraph: the game's own C runs natively; EE kernel
threads are cooperative ucontexts (`pc_kernel.c`); a host "device" thread
plays the asynchronous hardware -- vsync, the DMAC (`pc_device.c`,
`pc_ps2dma.c`), VIF1 and a VU1 interpreter running the game's own VU1
microcode (`pc_vu1.c`), the GIF and a multi-threaded software GS
(`pc_gs.c`) -- and an SDL2 window shows the frame buffer the GS display
registers point at (`pc_video.c`). The SDK libraries the game drew its packets
and display set-up from (libvifpk, libgraph) are translated instruction by
instruction from the retail binary, so the packets are byte-identical to the
PS2 build's.

## Build

Needs gcc with 32-bit support (`lib32-glibc`; `gcc -m32`), ninja, Python 3,
binutils (`ld`, `objcopy`, `readelf`), 32-bit SDL2, and at run time the
`ffmpeg` and `ffprobe` commands for movies. The link glue reads the PS2 build's
ELFs and alias scripts, so build the PS2 side once first (`./configure.py &&
ninja`).

```bash
python3 pc/configure.py
ninja -f build-pc/build.ninja
./build-pc/xenosaga
```

Runtime environment variables:

| Variable | Meaning |
| --- | --- |
| `XENO_GAME_DIR` | extracted disc for `sceOpen("cdrom0:...")` (default `game/extracted-iso`) |
| `XENO_ISO` | raw image of your disc for `sceCdRead` sector reads (optional) |
| `XENO_PC_TRACE=1` | log every stub call, not just the first per function |
| `XENO_PC_WIDESCREEN=1` | Hor+ 16:9 (see "Widescreen") |
| `XENO_PC_BUTTONS=ps\|xbox\|switch` | controller layout, overriding `controller.txt` (see "Controller layout") |
| `XENO_PC_CONTROL=<file>` | lines written to it act in the running game: `record <name> <frames>` (GS replay to `<name>.gif`), `shot <name>`, button names; the AppImage uses `~/.local/share/xenosaga-pc/control` |
| `XENO_PC_FULLSCREEN=1` | start fullscreen (F11 or Alt+Enter toggles; Escape leaves fullscreen; closing the window quits) |
| `XENO_PC_SCALE=<n>` | initial window scale (default 2: 1280x960, or 1708x960 in widescreen) |
| `XENO_PC_RENDERER=gl` | GS on the GPU (OpenGL 4.3) instead of the software rasterizer threads; see "GPU GS" |
| `XENO_PC_GL_SCALE=<n>` | with `gl`: internal resolution n x 512x448 (`auto`, the default: the desktop height / 448, at most 3; 1 headless) |
| `XENO_PC_MODS_DIR=<dir>` | the mods folder (default `mods`): replacement and converted movies and music, see "Mods folder" |
| `XENO_PC_ORIGINAL=0` | ignore `mods/Original` (the launcher's conversions): the disc's own movies and streams play |
| `XENO_PC_LANG=<code>` | language label for the startup log (for example `de`) |
| `XENO_PC_LANG_DIR=<dir>` | applied pack's loose archive files, relative to the archive root |
| `XENO_PC_LANG_PACK=<dir>` | language pack directory containing `strings.json` and/or `movies.json` |
| `XENO_PC_LANG_LOG=1` | log replacement archive files, unapplied program strings, and loaded and shown movie subtitle cues |

## Run

```bash
ln -s "/path/to/your/Xenosaga Episode I.iso" game/disc.iso   # or set XENO_ISO
./build-pc/xenosaga
```

Keyboard: arrows = d-pad, Enter = Start, Backspace = Select, Z/X/A/S =
Cross/Circle/Square/Triangle, Q/W = L1/R1, 1/2 = L2/R2, IJKL = left stick,
Esc quits; a game controller works too. The game confirms with Circle or
Start. Saves go to `~/.local/share/xenosaga-pc/memcard0` (`XENO_SAVE_DIR`).
Message-window text types out 3x faster than on the PS2;
`XENO_PC_TEXT_SPEED=<1..16>` sets the factor (1 = original). Voiced cutscene
subtitles keep their timing.

Debugging switches (environment): `XENO_PC_TRACE=1` (every stub call, thread
switches, RPCs), `XENO_PC_HEADLESS=1` (no window), `XENO_PC_SHOT_DIR` /
`XENO_PC_SHOT_EVERY` (PPM frame dumps), `XENO_PC_AUTOPAD="2100:START,2400:CIRCLE"`
(scripted input by frame number), `XENO_PC_GSSTAT=1` (per-second DMA/VU1/GS
counters and timing), `XENO_PC_TRACE_FRAME=<n>` (log every primitive of frame
n), `XENO_PC_SHOW_FBP=<fbp>` (show another frame buffer),
`XENO_PC_GS_THREADS=<n>` (rasterizer workers; default half the CPUs the process may use, max 14; 0 = everything single-threaded),
`XENO_PC_GS_BAND_LINES=<n>` (height of each worker's interleaved bands; default 8),
`XENO_PC_GIF_RECORD=<file>` with `XENO_PC_GIF_RECORD_FRAME` / `_FRAMES` / `_MOVIE`
(record the GIF stream for `gsreplay`, see "Software GS"),
`XENO_PC_NO_GIF_THREAD=1`, `XENO_PC_GL_SHOT_DIR=<dir>` / `XENO_PC_GL_SHOT_EVERY` (GPU GS: every
n-th (300) frame at the drawing resolution, as stored, also headless), `XENO_PC_PROFILE=<file>` (sampling profiler; symbolize the
raw instruction pointers with `addr2line -f`), `XENO_PC_DEBUG_NOFADE=1` (drop
full-screen fade sprites),
`XENO_PC_DUMP_AFTER=<s>` / `SIGUSR1` (scheduler state + backtrace),
`XENO_PC_NO_AUDIO=1` (no audio device; sound timing follows the wall clock),
`XENO_PC_IEEE=1` (plain IEEE floats on the game thread instead of PS2 float rules, see
`pc_fpu.c`), `XENO_PC_FPE_LOG=1` (log each new place a PS2 float result or an unaligned
16-byte move is substituted), `XENO_PC_CONTROL=<file>` (test control channel: lines of
pad buttons `NAME[+NAME][/frames]`, `shot NAME`, `fight` (a battle with the first field enemy that has monster sets), `gameover` (the battle-lost menu on its own), `trace [N]`, `record NAME [frames]` (GIF stream for `gsreplay` into `NAME.gif`, from the next frame, default 300 frames); `<file>.frame` holds the frame count),
`XENO_PC_AUDIO_DUMP=<file>` (copy of the output as raw s16le 48 kHz stereo),
`XENO_PC_AUDIO_STATS=1` (logs device underruns, IOP-thread stalls over 20 ms, stream
half-buffers the EE did not fill in time, and per second: key-ons, voices sounding,
hard voice cuts, routing, peak levels and core volumes; times are on the SPU2 sample clock).

## Launcher and AppImage

`pc/tools/appimage/make_appimage.sh` packs the game, the settings launcher
(`pc/launcher`), their 32-bit runtime and a 64-bit ffmpeg into
`dist/Xenosaga-PC-<commit>-x86_64.AppImage` (no game data: it reads your own
disc image). Starting it opens the launcher every time:

- **Disc**: the first time, it lists the Xenosaga Episode I (USA) images it
  finds in your home, `Games`, `Downloads`, `Desktop` and `Documents` folders
  and next to the AppImage, with a file browser for anything else. The choice
  is remembered.
- **First-run setup**: copies the few loose files the game opens by name
  (overlays, IOP modules) to `~/.local/share/xenosaga-pc/game/extracted-iso`,
  creates `mods/Original` and `mods/Replacements` (`mods` sits next to the
  AppImage, or in `~/.local/share/xenosaga-pc` when that folder is
  read-only), and converts the disc's 110 full-screen movies to
  `mods/Original/movies/<NAME>.mp4` and its 148 audio streams to
  `mods/Original/music/<name>.ogg` with a progress bar (about 2 minutes on
  an 8-core desktop; 6 GB, almost all of it the movies, whose MPEG-2 video
  is copied as it is). Options can be changed meanwhile; **Launch** unlocks
  when it is done. Each start checks that every converted file is there and
  converts only what is missing (delete a file to have it redone).
- **Options**: Renderer (OpenGL / Software: `XENO_PC_RENDERER`), Display
  (Fullscreen / Window: `XENO_PC_FULLSCREEN`), Widescreen
  (`XENO_PC_WIDESCREEN`), Internal resolution 1x-6x of 512x448 with the
  screen size each suits (`XENO_PC_GL_SCALE`; the first default follows the
  desktop height), Disc image. Saved in `~/.config/xenosaga-pc/launcher.ini`.
  **Launch** starts the game with them; output goes to
  `~/.local/share/xenosaga-pc/last-run.log`.

Gamepad: d-pad or left stick moves, left/right (or L1/R1) changes a value, A
selects, B goes to Quit (B again quits), Start launches. Keyboard: arrows,
Enter, Escape, F11 or Alt+Enter for fullscreen. Mouse: click a row; click the
arrows to step a value; right click is Back. The launcher goes fullscreen with
the Display setting, so a Steam (Big Picture) launch with a controller never
needs the mouse. `XENO_PC_NO_LAUNCHER=1` starts the game straight away with
the saved settings when there is nothing to set up.

On NVIDIA hybrid laptops the AppImage turns on PRIME render offload; when the
32-bit NVIDIA GL library is missing (Pop!_OS / Ubuntu: `sudo apt install
libnvidia-gl-<driver version>:i386`) the launcher says so under Renderer, and
the game falls back to the software renderer.

Build the launcher alone with `pc/launcher/build.sh` (32-bit, against the
same SDL2 as the game; its font atlas is baked from Noto Sans with Pillow). Run
it outside the AppImage as `build-pc/launcher/xenosaga-launcher -- build-pc/xenosaga`;
`XENO_PC_DATA_DIR`, `XENO_PC_MODS_DIR`, `XENO_LAUNCHER_CONFIG_DIR` and
`XENO_FFMPEG` move its folders and pick its ffmpeg. Testing hooks:
`XENO_LAUNCHER_SCRIPT="down,ok,wait,..."` feeds actions and
`XENO_LAUNCHER_SHOT_DIR=<dir>` saves each frame (works with
`SDL_VIDEODRIVER=offscreen SDL_RENDER_DRIVER=software`). The Windows version
is planned in `pc/windows/README.md`.

## Mods folder

The game looks for each movie and music file in this order
(`pc/src/pc_mods.c`; `<mods>` is `XENO_PC_MODS_DIR`, default `mods` in the
directory it runs from):

1. `<mods>/Replacements/movies/` and `<mods>/Replacements/music/`: your files;
2. `<mods>/movies/` and `<mods>/music/`: the older flat layout, still read;
3. `<mods>/Original/movies/`: the launcher's conversions of the disc's
   movies (`<mods>/Original/music/` only with `XENO_PC_ORIGINAL_MUSIC=1`, see
   below);
4. the disc.

`XENO_PC_MOVIE_DIR` / `XENO_PC_MUSIC_DIR` replace the list with one folder.
HD textures are separate (`XENO_PC_TEXTURE_DIR`); the launcher points it at
`<mods>/Replacements/textures` (or the older `<mods>/textures` when only that
one has files).

## Language packs

The trilogy launcher applies an `a2t-langpack` to the player's own disc and
passes the two language folders to the game. A different pack needs no rebuild.

**No game data:** a pack holds only the translation and instructions for
changing the original files (BPS patches, `strings.json`, `movies.json`);
every byte of the game comes from the player's own disc. Nothing in this
repository or in a pack is taken from the game, and the files made from a
pack stay on the player's machine: share the pack, never those files.

For a manual launch, run the following command after applying a pack.

```bash
env XENO_ISO="/path/to/disc.iso" XENO_PC_LANG=de \
    XENO_PC_LANG_DIR="/path/to/applied/data" XENO_PC_LANG_PACK="/path/to/pack" \
    ./build-pc/xenosaga
```

`XENO_PC_LANG_DIR` contains archive paths such as `scene/ST0010.evt`,
`umn/0040.uml`, and `font0.tex`. With `a2t pack-apply --out`, point it
at the output's `data/` subdirectory. The PC port patches its copy of the
archive directories on both DVD layers. Loose replacements that fit use the
original sectors, and larger ones use virtual sectors past the end of the
image. It never writes to the ISO or loads patched PS2 executables, overlays,
or packed archive entries.

`strings.json` supplies text for menus, items and battles. The loader
checks the source key, byte offset, original CRC and available space before
writing. Missing or oversized translations leave the original text in place.
The loader runs before overlay data is snapshotted, so an overlay reload
does not undo a translation. Both language folders are optional and can be
used independently.

`movies.json` covers the English subtitles burned into full-screen movies
with a blurred, darkened patch and translated game-font text. It works in
the story and Event Theatre, not for in-scene texture movies. A missing
file or movie entry leaves that movie unchanged.

```json
{
  "format": "a2t-movie-subs",
  "version": 1,
  "fps": "30000/1001",
  "movies": {
    "1003B2": [
      {"start": 60, "end": 481, "box": [118, 338, 394, 396],
       "data": "707223336366656e", "text": "prüfen"}
    ]
  }
}
```

Keys are uppercase movie basenames without path or extension. `start` is
the first ffmpeg output frame showing the cue, counted from zero with no
frame duplication, and `end` is exclusive. `box` is the English text
rectangle with a 4-pixel margin, in 512x448 video pixels. Right and bottom
are exclusive. `data` is hex-encoded game text without a terminator. Use
ASCII, font escapes such as `#23` (ä) and `#3c` (ü), or EUC-JP glyph pairs.
Use byte `0a` between rows. `text` is optional human-readable UTF-8.

The port uses the box's vertical extent, recenters it horizontally and
widens it to fit the longest measured row plus 16 reference pixels, at most
the picture width. It blurs only that box, darkens it by 45%, and centers the
outlined text in it. Invalid cues are skipped. The overlay follows the
video's size and aspect in both renderers, including the GS pause-screen
copy. Replacement movies can be any resolution, but must keep the original
frame sequence and normalized subtitle position for the same cues to line
up. A cropped, reframed, or edited replacement may need its own timings or
boxes. `XENO_PC_LANG_LOG=1` logs the valid cue count and each cue when shown.

## Movies

The game's full-screen movies (`\DATA\MOVIE\MPEG2\<NAME>.PSS` on the
disc: `PROLOGUE`, `10OP`, ...; and the two boot logos, `namco.ipu` and
`logo_msi.ipu`) are decoded by an `ffmpeg` process
(`pc_movie.c`) and drawn straight into the window at the video's own
resolution and aspect ratio. To replace one, put a video named after it in
`mods/Replacements/movies/` (see "Mods folder"):

    mods/Replacements/movies/PROLOGUE.mp4      # also .mkv .webm .mov .m4v .avi; any case

Anything ffmpeg plays works, at any resolution or frame rate; its sound
replaces the movie's. The game's own logic is unchanged: pause (START), skip
(Triangle on the pause screen) and captions still work, and the GS picture
behind the pause screen gets a 512x448 copy of the current frame
(letterboxed for wide videos). Without a replacement the original PSS is
read from the disc image; its PS2 ADPCM sound, which ffmpeg does not
recognise in PSS files, is demuxed and decoded in `pc_movie.c`.
The launcher's first run puts MP4 copies of all of them in
`mods/Original/movies` (MPEG-2 video copied, sound as AAC; the logos as
H.264), which the game then plays. To make H.264 copies by hand instead (to
edit, or to line upscaled versions up against):

    pc/tools/pss2mp4.py game/disc.iso mods/movies     # H.264 CRF 14 + AAC, ~10x real time
    pc/tools/pss2mp4.py game/disc.iso --list          # names and sizes only
    pc/tools/pss2mp4.py game/disc.iso mods/movies --only PROLOGUE,10OP --copy   # MPEG-2 kept as is

It finds them in the game's archive directories (`XENOSAGA.n0` on both
layers) and as loose files, takes the PS2 ADPCM sound out of each program
stream (ffmpeg reads it as `ads` once separated), and writes `<NAME>.mp4`
tagged 4:3, so the game plays them instead of the PSS files.
`XENO_PC_MOVIE_LOG=1` logs the ffmpeg input; with `XENO_PC_SHOT_DIR` set,
the movie is also dumped periodically at full size, with any language-pack
subtitles (`movie_NNNNN.ppm`, named by decoded frame index).

For a direct preview, set `XENO_PC_MOVIE_TEST=1003B2` (or another basename)
to play that movie once at startup after the boot logos, using the Event
Theatre playback path. START or SELECT ends the preview and goes to the title.
The usual disc, movie replacement and language pack settings apply.

### 16:9 HD movies

`pc/tools/movies_16x9.py` turns the 4:3 movies into 1920x1080 16:9
replacements: each frame is upscaled 4x with an AI upscaler (Upscayl's
`upscayl-bin`, model `upscayl-lite-4x` by default; `realesrgan-ncnn-vulkan`
works too), scaled to 1440x1080 and centred unstretched, its left and right
edges blended over 5 pixels into a heavily blurred, dimmed copy of the same
frame that fills the sides. Every frame is kept at the original rate and the
sound is copied, so captions and timing are unchanged.

    pc/tools/movies_16x9.py --mods mods                 # mods/Original/movies -> mods/Replacements/movies
    pc/tools/movies_16x9.py --mods mods --only 1005 --seconds 10 --out /tmp/t   # a test clip
    pc/tools/movies_16x9.py --mods mods --list          # what is done / left

It skips movies already in the output folder (rerun to resume) and keeps its
frames in `movies_16x9_work/` next to `mods/` (a few GB at a time). On an RTX
3080 it runs at ~11 frames/s: about 12 hours for all 110 movies (4.5 hours of
video, ~490,000 frames), ~17 GB of H.264 (CRF 18). `upscayl-standard-4x`
(Real-ESRGAN x4plus) is sharper but 1.3 frames/s (~100 hours).

## Screen replacements (optional)

Some screens are one picture the game uploads whole into the frame buffer
every frame, with 2D drawn over it: the title screen (its background, logo
and copyright; "New Game / Continue" and the twinkling particles are drawn
on top). In widescreen such a picture is pillarboxed. A file in
`mods/Replacements/screens/` replaces it (`pc/src/pc_fbimg.c`):

    mods/Replacements/screens/907032dcefb90a50-16x9.png   # the title, 16:9
    mods/Replacements/screens/907032dcefb90a50-4x3.png    # the title, 4:3 mode

The name starts with the XXH3-64 of the uploaded pixels (16 hex digits; the
rest is free); any size, anything ffmpeg reads. A 16:9 picture (wider than
1.55:1) fills the widescreen frame and is not used in 4:3 mode; a 4:3 one is
used in both (pillarboxed in widescreen). With the GPU GS
(`XENO_PC_RENDERER=gl`) it is drawn at the drawing resolution (3x at 1080p),
so it is as sharp as the file; GS memory and the software GS get it scaled
to 512x448. `XENO_PC_SCREEN_DUMP=<dir>` saves every picture uploaded this
way as `<dir>/<hash>.png` (and logs its hash); `XENO_PC_SCREEN_DIR` replaces
the folder list. `pc/tools/title_16x9.py <dump.png>` makes both title files:
upscaled with Upscayl (`digital-art-4x` for the logo, `high-fidelity-4x` for
the small copyright lines, whose letters the other models garble) and widened
by stretching only the smooth gradient bands at the sides, so the logo and the
particles drawn over the bands stay where they are.

The menu words on top ("New Game / Continue", one 120x72 32-bit texture)
are an HD texture (`mods/Replacements/textures/pc-port/dfcfe0e7983acfa4-r120x72-00002640.dds`):
the HD texture loader (`pc_gs_hdtex.inc`) also looks up 32-bit (PSMCT32)
textures, named `<texhash>[-r<w>x<h>]-<bits>.dds` with the texels as the
game stores them (alpha 0x80 = opaque). A 32-bit texture without a CLAMP
region is hashed over the last upload to its address when that is smaller
than the texture (PCSX2 would hash the whole texture). For 32-bit textures
the region comes from the game's own CLAMP register, so widescreen (which
narrows each squeezed sprite's clamp to its texels) hashes them as 4:3 does.
Paletted ones keep the narrowed clamp: widescreen then matches a few
textures of the SLUS-20469 pack fewer than 4:3, and those (the camp menu's
portrait and digits) come out discoloured in 4:3 anyway.
`XENO_PC_TEXTURE_DUMP=<dir>` saves each 32-bit texture drawn as
`<name>.png` under the name its replacement needs, and
`pc/tools/hdtex_upscale.py <dump.png>...` turns dumps into upscaled DDS files
(Upscayl `ultrasharp-4x`, which keeps the words' weight and grey).

**HD fonts.** The game's text (message windows, menus, in-engine subtitles)
comes from two font files, each two PSMT4 textures (640x768 of a 1024x1024
texture at blocks 15360 and 14368) drawn through two palettes, one per 2-bit
half of each texel. All eight sheets are HD replacements in
`mods/Replacements/textures/pc-port/` (`<texhash>-<palhash>-r640x768-00002a94.dds`,
2560x3072, Upscayl `ultrasharp-4x` on colour and alpha, glyphs in the same
places). Paletted files in a `pc-port` folder are hashed over the region of
the game's CLAMP register (else the memory the last upload to the base
filled), not over each squeezed sprite's texels as widescreen narrows them,
and are tried only when the usual lookup finds nothing, so the pack's matches
do not change. To make them again: `XENO_PC_TEXTURE_DUMP=<dir>
XENO_PC_TEXTURE_DUMP_PAL=1 XENO_PC_TEXTURE_DUMP_TBP=15360
XENO_PC_TEXTURE_DUMP_ALSO=14368` (a paletted dump also saves its indices,
`.idx.png`, and its palette, `.pal`), then `pc/tools/hdtex_palettes.py <dir>
-o sheets` (every texture with every palette) and `hdtex_upscale.py
sheets/*.png --alpha ai`. They are drawn in the style of the upscaled movies'
subtitles (`pc/tools/font_hd.py`): a smooth white fill with no dark rim (the
font's anti-aliasing levels become coverage, where the game draws them as
opaque greys) and a soft drop shadow. The sheets sit in a `soft-shadow`
folder, `mods/Replacements/textures/pc-port/soft-shadow/` (BC3, 10 MB each with mips): draws of them in
a dark vertex colour (the game's shadow and outline copies) sample two mip
levels down (`hd_sample`). The font blends by the destination's alpha and only
alpha-tests its own, which would draw every texel of a soft edge at full
strength, so for these sheets the texture's alpha is applied as coverage over
the destination (`hdcov`). While they are loaded the game draws a
text outline as one shadow copy down and right instead of copies all around
(`xgl_font.c`, `pc_font_soft_shadow`). In-engine cutscenes do not show them sharp yet:
their frames are drawn off-screen (block 10752) and copied to the display
buffer at 1x (and squeezed to 4:3 in widescreen).

## Controller layout

Button prompts and the face-button mapping follow one of three layouts:
PlayStation (the original), Xbox, or Nintendo Switch. It is a global
setting, not a per-save one, because the title and memory card screens and
the pad mapping need it before a save is loaded. It is chosen in the
launcher (Controller row) or in the game's Mod Options page (Controller row,
Triangle on the Configuration list) and kept in `controller.txt` next to the
memory card folder (`~/.local/share/xenosaga-pc/controller.txt`, one word:
`ps`, `xbox` or `switch`). The launcher passes it to the game as
`XENO_PC_BUTTONS`, which also works on its own for testing.

- **Pad** (`pc_video.c`, `pc_buttons_pad_map`): with Xbox and Switch, the
  button labelled A confirms (the game's Circle) and B cancels (Cross); SDL
  reports Nintendo pads by label (`SDL_GAMECONTROLLER_USE_BUTTON_LABELS`),
  so that is A on the east of a Switch pad and on the south of an Xbox pad.
  Xbox Y/X are Triangle/Square, Switch X/Y are Triangle/Square. PlayStation
  keeps positions (south = Cross). Through Steam Input the labels depend on
  Steam's own "Nintendo button layout" setting. The keyboard is unchanged.
- **Button mapping** (`pc_buttons.c`, `pc_buttons_read`): every PS2 button
  is fed by one controller control and one key. The launcher's Controls
  screen (Controller row, A/Enter) writes `<data>/<ep>/controls.txt` and
  passes it as `XENO_PC_CONTROLS` (default: `controls.txt` next to the memory
  card folder): one line per button that differs from its default, e.g.
  `CROSS pad=b key=Z` (SDL controller button names, `lefttrigger` /
  `righttrigger`, SDL key names, or `none`). Defaults follow the layout, so a
  layout change still moves untouched face buttons. Prompts follow the
  mapping: the glyph, symbol or name shown for a PS2 button is the one of the
  control it is mapped to (in the PlayStation layout too, once something is
  remapped); a control with no glyph (D-pad, stick click) keeps the original.
- **Glyphs** (`pc_buttons.c`): 20 button glyphs (Xbox A/B/X/Y, LB/RB/LT/RT,
  Menu/View; Switch A/B/X/Y, L/R/ZL/ZR, +/−) are drawn into free font cells
  3717-3736 (placeholder squares after the last level-1 kanji, EUC
  `CFD4`-`CFE7`) of both fonts every time the font is uploaded. They are
  vector shapes from `pc/tools/button_glyphs.py inc` (writes
  `pc_buttons_glyphs.inc`): a dark button body (grey level 1), a rim
  (level 2) and the letter (level 3), so the text colour tints the letter.
  The patch does not depend on the layout, so one set of HD sheets fits
  every layout: the two sheets of each font's second texture block got new
  hashes and new HD files (`pc/tools/button_glyphs.py sheets`, from a dump of
  the old and the patched font; grey bodies, BC3 with mips, in
  `mods/Replacements/textures/pc-port/soft-shadow/`).
- **Where they appear**: `xglFontFlushCore` draws the EUC controller symbols
  ○ × △ □ (menu strings, battle help, scene and U.M.N. text) as the
  layout's glyph in its colour (Xbox: green A, red B, blue X, yellow Y);
  `pc_buttons_text` rewrites "L1/R1/L2/R2 ... Button", "START/SELECT Button"
  and "Triangle/Circle/Cross/Square Button" (ASCII or full-width) in every
  string the font draws or measures, never making it longer; `e_message.c`
  draws its button icons (codes 0-3 and 27-30) as the glyphs; the battle key
  guide (`keyGideDisp`) and the "L1 CHANGE / BOOST R1" footer in
  `src/ov01/menu.c` print the glyphs over the stat sheet.

## Music and stream replacement (optional)

Put audio files in `mods/Replacements/music/` (see "Mods folder") to play
them instead of the game's own music or streamed audio. Without a file the original plays; nothing changes unless
you add one. Formats: anything ffmpeg decodes (`.flac`, `.wav`, `.ogg`,
`.opus`, `.mp3`, `.m4a`); files are decoded once into memory at 48 kHz stereo
by an `ffmpeg` process when the game loads the music.

- **Sequenced music** (battle, field and most event music: SMD files played by
  the SSD driver) is named after the SMD file, e.g. `BATTLE1.flac`. Sequences
  the game loads out of packed archives have no file name and are named
  `seq<id>` (e.g. `seq2.flac` for the Virtual Tutorial field). These loop: the
  whole file by default, or from `<start>` to `<end>` seconds given in
  `<NAME>.loop` (`2.5 95.0`, or just `2.5`); `once` in that file plays it once.
- **Streams** (`data\sound\vda\s<id>.vds`/`.vdm` and the game-over stream:
  cutscene soundtracks, which mix music, voices and effects, and voice lines)
  are named after the stream file, e.g. `s191000.flac` for the KOS-MOS scene
  after movie 1001_1. They play once, unless `<NAME>.loop` says `loop` or
  gives loop points. The launcher converts every stream to
  `mods/Original/music/<name>.ogg` (decoded from PS2 ADPCM at the driver's
  48 kHz) as a starting point for replacements. The game does not play them:
  they are the disc's own audio, which the sound driver plays in step with
  the scene, while a replacement only starts, fades and stops with the muted
  stream and keeps its own clock (cutscene voices drifted from the picture on
  a 4-core laptop). `XENO_PC_ORIGINAL_MUSIC=1` plays them anyway, at the
  game's own level (not scaled by `XENO_PC_MUSIC_VOLUME`) and at the rate the
  game asks for the stream. Sequenced music is synthesized by the
  driver as it plays, so it has no original file; it can only be replaced.

Every music load is logged with the name to use (`music: sequence BATTLE2;
replace it with mods/Replacements/music/BATTLE2.flac`); `XENO_PC_MUSIC_LOG=1` also logs each
stream. The original keeps running muted underneath, so the replacement
starts, fades, pauses and stops with it, and the game's timing is unchanged
(a replacement longer than a stream is cut off when the stream ends).
`XENO_PC_MUSIC_VOLUME` scales replacements (default `0.5`: mastered
soundtrack files are much louder than the game's own mix). Sound effects
cannot be replaced.

## Pipeline

Per game TU (`pc/configure.py` writes the ninja rules):

1. `gcc -m32 -E -DXENO_PC -DSKIP_ASM -include pc/include/pc_prelude.h` —
   `SKIP_ASM` drops the INCLUDE_ASM scaffolding.
2. `pc/tools/pcfix.py` rewrites the preprocessed tokens that came from
   `src/` or `include/` (never system or `pc/` headers):
   - EE `long` is 64-bit: a lone `long` becomes `long long`;
   - `mode(TI)` 128-bit integers (not available on i386) become 16-byte GCC
     vectors (`vector_size(16)`: same size and alignment); `q = 0` and
     `(Quadword)0x...` literals on them are rewritten;
   - `extern T x;` followed by `static T x = ...;` and `extern char x[]`
     next to `const char x[16]` (GCC 2.96 accepted both) are reconciled;
   - the EE `va_start` idiom (`__builtin_next_arg` / `__builtin_args_info`)
     becomes `__builtin_va_start`;
   - identifiers that clash with glibc (`dprintf`) or take newlib types
     (`vfprintf`, `_impure_ptr`) are renamed; a TU that declares a
     soft-double routine returning `unsigned long long` (raw IEEE bits; the
     same ABI as `double` on the EE, not on i386) calls `NAME__u64`;
   - narrow character strings in `src/` with at least two consecutive ASCII
     letters get language registry records when their storage is known
     (`pc/tools/lstr.py`). Named file-scope character arrays and provable
     file-scope array elements keep their initializer and layout. Literals
     that decay to pointers move to a separate writable buffer section, with
     space rounded up to eight bytes plus eight more. The rewriter leaves `sizeof`, asm,
     attributes, block-scope character arrays, and unproven contexts alone.
     The `pc_lstr` records survive the unit link and overlay rename;
     `pc_lang.c` reads them between the linker's start and stop symbols.
   - **every R5900/VU0 inline-asm statement (1,025 after macro expansion,
     338 distinct templates, 0 left untranslated) is replaced by C**
     (`pc/tools/asm2c.py`) operating on the emulated EE state in
     `pc/include/pc_ps2.h`: the VU0 register file `pc_vu0` (vf/vi, ACC, Q,
     I, R, clip flags, CMSAR0; global, because the game keeps values in VU0
     registers across statements) and statement-local 128-bit GPR / FPU
     temporaries. Covered: VU0 macro mode (lqc2/sqc2, qmtc2/qmfc2,
     ctc2/cfc2, add/sub/mul/madd/msub/max/mini with broadcast, Q and I
     forms, opmula/opmsub, div/sqrt/rsqrt, itof/ftoi, move/mr32, clipw,
     rinit/rnext, mfir, iaddi, vcallms/vcallmsr), 128-bit loads/stores, MMI
     (pextlw/uw/lh, pcpyld/ud, pcgth, pmaxw/pminw, ppach/ppacb, pexew, pxor),
     FPU (mtc1/mfc1, li.s, mul.s, c.lt/le.s, bc1t/f, cvt.w.s) and integer
     ops, with labels as C labels and branch delay slots honoured in
     `.set noreorder` regions.
     Each TU's `build-pc/obj/<unit>/<tu>.pc.i.json` reports what changed.
3. `gcc -m32 -O1 -fno-strict-aliasing -fwrapv -fcommon -malign-double
   -fpermissive -fno-pie` (`-malign-double` gives `u64`/`double` struct
   members their EE 8-byte alignment).

Then per unit `ld -r -d`, and `pc/tools/link_glue.py` joins the six PS2
images, which are linked separately on the PS2 (overlays at the same
address, units reaching each other by absolute address):

- **address aliases** (32): a name that is an offset inside another object
  on the PS2 (`cullingExistFlag` = a word inside `s_inCulling`,
  `UmnDataBaseStateData = SaveData + 66140`) is located in the PS2 ELF and
  added to the PC object at the same symbol + offset;
- **MAIN to overlay calls** (75): MAIN calls overlay code by address
  (`func_00A1A2E8` is OV01's `dataCidGet`); single targets become alias
  symbols, shared addresses get a dispatcher on `pc_ovl_current`
  (`func_A22668`: OV01 `battleProc` or OV12 `_FindEntry`);
- **absolute** (36): VU micro-memory entry labels (`Vu0Call*`, `NewVu1*`)
  and integers spelled as symbols (`gameEntrySelection`, `D_8000`);
- **copied from the PS2 image** (19): data only the PS2 image holds (the
  seven VU1 microcode DMA packets, anonymous `.sdata` strings), byte for byte;
- **missing code** (2): debug-only calls into addresses where no retail
  overlay has a function (`func_00A0A5F0` from ytachi_test.c,
  `func_00A103C8` from srs.c) get logging stubs.

`build-pc/ovl/link_glue.json` lists all of them.

To verify language support without PS2 ELFs, build `game-objs` and check the
registry reports against a pack. Coverage by key does not prove a runtime
match. The optional source fingerprints flag likely byte mismatches.

```bash
python3 pc/configure.py
ninja -f build-pc/build.ninja game-objs
python3 pc/tools/lstr_coverage.py /path/to/pack/strings.json --fingerprints
python3 pc/tests/lang_rewrite.py
python3 pc/tests/lang_strings.py
python3 pc/tests/lang_disc.py /path/to/disc.iso /path/to/applied/data
```

### Absolute PS2 addresses

The game hard-codes PS2 addresses (documentation/architecture/memory.md):
the work area at 0x00A80000, packet buffers at 0x00C00000, upper memory up to
`EE_RAM_END`, thread stacks at 0x001E5000, the scratchpad
(`SCRATCHPAD_BASE`, ~330 uses), VU0 data memory, and the EE and GS hardware
registers that xgl programs directly (DMAC in xgl_dma.c, timer 0, IPU, GS
DISPFB2/DISPLAY2/CSR). Instead of rewriting them, the executable is non-PIE
(loaded at 0x08048000) and `pc/src/pc_memory.c` maps the same windows at the
same addresses before `main()`:

| Window | Size | Use |
| --- | --- | --- |
| 0x00100000 | 31 MiB | EE RAM (fixed buffers, heaps, stacks) |
| 0x10000000 | 64 KiB | EE registers — plain memory for now |
| 0x11000000 | 64 KiB | VU0/VU1 micro and data memory |
| 0x12000000 | 8 KiB | GS privileged registers — plain memory for now |
| 0x70000000 | 16 KiB | scratchpad |

## Widescreen

`XENO_PC_WIDESCREEN=1` shows the 3D in Hor+ 16:9 (same vertical view,
4/3 more horizontally) and keeps 2D at 4:3 proportions, pillarboxed. It is
**anamorphic**: the game keeps its 512x448 frame buffer (and the whole GS
memory layout: two frame buffers, Z, textures; a 16:9 buffer would not fit
in the 4 MiB with the same layout) and the display stretches it to 16:9.

- **3D** (`src/main/xgl_camera.c`, `xglCameraViewTravel`, XENO_PC only):
  the camera frustum is made 4/3 wider. The projection matrix
  (`xglCameraViewVolume`) is built from that frustum, so the scene is
  squeezed into the unchanged buffer, and the view-volume planes the culling
  uses (`planeSet` = `StudioCamera.clipMatrices`) come from the same frustum,
  so culling widens with it (no popping at the new edges).
- **2D** (`pc/src/pc_gs.c`, `ws_squeeze`): primitives drawn into the
  displayed frame buffers through VIF1 DIRECT or GIF DMA (not VU1 XGKICK) are
  squeezed by 3/4 about the centre. Left alone: depth-tested ones (3D
  effects projected on the EE), untextured ones spanning the whole width
  and the whole height, or opaque at the top/bottom edge (fades, clears,
  letterbox bars: they cover all of 16:9; a textured draw whose colour is 0
  under MODULATE counts as untextured), ones that sample a frame buffer
  (blur/feedback passes, screen copies) or a full-screen copy of one made
  with a local transfer (the shop's open/close effect), and anything drawn elsewhere
  (render-to-texture). Full-width image uploads into the frame buffer (the
  title picture; movie frames uploaded the same way) are squeezed after
  they land (`ws_squeeze_rect`), black at the sides. The game's own 2D is
  told apart by its Z: 0, or 0xF00000 and up (every recording checked).
  Depth-tested primitives there count as 2D (dialogue and menu windows at
  the top of the range, all vertices >= 0xFFFF00; the camp menu's windows
  and help text flat at 0xF000Fx), and flat ones on the screen's half-pixel
  grid at any depth (the Tech Attacks / Skills character card at Z ~32526;
  projected 3D lands anywhere on the 1/16 grid); ones without a depth test but at a scene
  depth in between were projected on the EE and are left alone (the field
  save point's hologram icon, a billboard drawn without a Z test). The scissor
  is squeezed with the primitive, so 2D parked just off the 4:3 screen
  (panels slid out of the save and battle-results screens) stays hidden
  instead of showing in the side areas. Translucent textured layers that
  reach past all four edges of the screen (the battle's screen tints and
  glows) are squeezed less the bigger they are, none at 4/3 of the width,
  and keep the game's scissor, so they cover the whole 16:9 without a size
  jump. The field radar is moved to the 16:9 corner: `game.c` brackets it
  with GS NOP writes carrying a marker, and `ws_squeeze` shifts what lies
  between them. Squeezed 2D is sampled bilinearly
  (nearest at 3/4 drops whole texel columns of the glyphs), clamped to the
  primitive's own texel rectangle so atlas neighbours do not bleed in; a
  primitive whose state this changes gets a new `ds_serial`, so the GPU GS
  does not merge it with differently sampled neighbours.
- **3D-anchored 2D** (`src/ov01/gr_gp_init.c`, `grBBCalc`, XENO_PC only):
  the battle target arrow, damage numbers and ally marker are sprites drawn
  around a projected point. The projection already puts that point in the
  squeezed buffer, so the anchor is moved out by 4/3 about the centre
  before the 2D squeeze brings it back.
- **Display** (`pc/src/pc_video.c`): logical output 854x480 instead of
  640x480; SDL letterboxes/pillarboxes any other window shape, also in the
  default 4:3 mode. `XENO_PC_SHOT_DIR` dumps are written as displayed
  (854x480) in widescreen.

Limits: 2D that the game draws through VU1 programs would stay stretched
(none seen on the title or in the opening scene); 2D drawn with a depth test
below Z 0xF00000 is treated as 3D, and 3D-projected 2D placed by code other
than `grBBCalc` (or the Z rule above) gets squeezed toward the centre.

## Software GS

`pc_gs.c` parses the GIF stream on its own thread and rasterizes on up to 14
worker threads. Every worker runs every command in order but draws only its
own interleaved 8-line bands, so a pixel always sees the same order as a
single thread. Where workers would see each other's pixels:

- **Page dependencies.** The GIF thread tracks, per 8 KiB page, the last
  command writing it (with its base/width/format, i.e. its pixel-to-worker
  mapping) and the last one reading it. A command reading pages other workers
  draw (render-to-texture, a CLUT from a target), overwriting pages they may
  still read (a texture upload into a slot just drawn from), or writing with
  another layout waits until every worker has finished that earlier command.
  Nothing drains the whole pipeline.
- **Uploads** (the KOS-MOS scene streams ~60 textures, ~3.6 MB, per frame) are
  written whole by every worker, the same bytes, so drawing from a texture
  right after its upload needs no wait.
- **Self-feedback draws** (the full-screen glow pass samples the buffer it
  draws into, offset by half a pixel, reading texels it already wrote) run
  behind a barrier. Bands or 8-column strips are chosen from the exact texel
  footprint so that every written texel a pixel reads comes from its own
  worker, and texels not reached yet come from a snapshot. Before this the
  rows at band edges raced (±1 LSB, different every run).
- **Display.** The snapshot of each flipped buffer is a command in the GIF
  stream too (`gs_capture_request`), copied by the workers once the draws into
  it are done; the device thread (which also runs VU1) never waits for the GS.

The result is bit-identical to `XENO_PC_GS_THREADS=0` and deterministic.
`XENO_PC_GSSTAT` reports per-worker idle / dependency / barrier time.

**Replay.** `XENO_PC_GIF_RECORD=<file>` records local memory, the GS registers
and every GIF transfer from presented frame `XENO_PC_GIF_RECORD_FRAME` (with
`XENO_PC_GIF_RECORD_MOVIE=<n>`, counted from the end of the n-th movie) for
`XENO_PC_GIF_RECORD_FRAMES` frames. `pc/tools/gsreplay.c` plays it through the
GS alone:

```bash
gcc -m32 -no-pie -O2 -msse2 -mfpmath=sse -Ipc/include -Ipc/src -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -o build-pc/gsreplay pc/tools/gsreplay.c pc/src/pc_fbimg.c pc/src/pc_mods.c -lm -lpthread -lSDL2
build-pc/gsreplay rec.gif           # wall time (60 presents/s = real time)
build-pc/gsreplay rec.gif --hash    # hash of local memory at every present
XENO_PC_GS_THREADS=0 build-pc/gsreplay rec.gif --both   # GPU GS vs. software GS
```

Compare `--hash` output between builds, or against `XENO_PC_GS_THREADS=0`, to
check that a rasterizer change is bit-exact. `XENO_PC_PROFILE=<file>` samples
(ip, thread) pairs, which `pc/tools/profsum.py build-pc/gsreplay <file>` sums.

**GPU GS (`XENO_PC_RENDERER=gl`, in progress, `pc/docs/gpu-renderer.md`).**
In the game, the GIF thread runs it instead of the rasterizer workers: the GL
context is created by the window code at start-up (a hidden window) and moves
to the GIF thread. It draws at `XENO_PC_GL_SCALE` x the GS resolution (1080p:
3, so 1536x1344). The window has a GL context of its own sharing the GS's
objects: at every flip the GIF thread copies the shown rectangle of the target
into a frame texture behind a fence, and the window draws it scaled to its size
and swaps, so no frame goes through the CPU (CPU time is the same at every
scale). A shown buffer no target holds falls back to the 1x readback; movies
are drawn from `pc_movie.c`; frame dumps and control-file shots still read
back at 1x (only when `XENO_PC_SHOT_DIR` is set).
`XENO_PC_GL_READBACK=1` keeps the old path (1x readback into an SDL renderer).
The window's context lives on its own present thread, which swaps with vsync
(swap interval 1), so the picture does not tear; the game keeps its own clock
and only hands that thread its newest frame (`XENO_PC_NO_VSYNC=1`: no vsync).
Upscaled, a nearest-filtered texture is sampled at each GS pixel's own point on
all its fragments, and a draw sampling the frame it draws into reads a
full-resolution snapshot of it, so masks the game reads back from the frame
(Shion's drop shadow) line up; GS points and lines are drawn `n` pixels wide. Without a usable context
it falls back to the software GS. GIF
recordings (`XENO_PC_GIF_RECORD`, `record`) work with it too: at the start the
GIF thread copies GPU local memory back for the snapshot. Draws that need the
destination pixel (blending by destination alpha, partial FBMSK bits, DATE,
COLCLAMP off, PABE) read the render target in the shader, one primitive per
`glTextureBarrier` (GL 4.5 or NV_texture_barrier; without it they are
approximated; `XENO_PC_GL_NOFETCH=1` forces that). Each batch's shader state
is a record in a storage buffer, indexed per vertex, and nearly all blend
modes share one GL blend setup, so neighbouring batches that differ only in
shader state are one draw call (about 24 per frame in the KOS-MOS scene,
from about 3,700; `XENO_PC_GL_NOMERGE=1` draws each batch alone). Batches
with different HD replacements are not merged except on NVIDIA: the bindless
handle must be the same across a draw call, and AMD drivers (Steam Deck) mix
up the textures otherwise (`XENO_PC_GL_HDSPLIT=0/1` overrides). The shown
frame is read back behind a fence and handed over when the GPU is done
(`XENO_PC_GL_SYNC_READ=1` waits instead). `pc/src/pc_gs_gl.inc`
(included by `pc_gs.c`) keeps GS local memory in an OpenGL 4.3 storage buffer
and runs uploads, local copies and CLUT loads as compute shaders on it; it
draws at 1x into render targets kept coherent with that memory. It is
reachable only from `gsreplay`: `--gl` runs it alone (`--gl --hash` hashes its
memory), and `--both` runs it next to the software GS and compares, at every
present, the memory on pages no draw touched, every CLUT load, a display decode
and every drawn frame buffer as an image (pixels off by >0/2/8, PSNR;
`XENO_REPLAY_DIFF_DIR=<dir>` writes software | GPU | 8x difference images,
`XENO_REPLAY_DIFF_AT=<present>` just that one). `XENO_PC_GL_WATCH=x,y,bp,present[,1]`
logs every draw that changes that pixel (`,1`: of the Z buffer) in either GS.
Both need `XENO_PC_GS_THREADS=0`. Results and the known differences are in
`pc/docs/gpu-renderer.md`.
`XENO_PC_GL_DEBUG=1` logs GL errors. The window goes through X11 by default:
under Wayland, a 32-bit NVIDIA driver without its egl-wayland library falls back
to Mesa's software rasterizer, which `gsgl` warns about.

## VU1 ahead-of-time translation

The seven VU1 microcode packets the game uploads (`PacketDataNewVu1*MicroCode`,
linked from the retail data) are turned into C at build time:
`build-pc/gen/vu1gen` is `pc/src/pc_vu1.c` built with `-DVU1_GEN`; it replays
each packet's MPG chunks into a code-memory image, decodes every pair with the
interpreter's own decoder and writes `build-pc/gen/vu1_aot.inc` (about 8000
pairs). Each pair becomes the interpreter's `pair_body()` with a constant
decoded instruction, so the compiler folds the dispatch away, and the
interpreter's sequencing (delay slots, E bit, the timing model) is kept;
branches are direct `goto`s, `JR` uses a label table. At run time every MPG
upload is matched against the images (source packet and bytes); a program runs
translated when its whole image is resident, otherwise, or when control leaves
the image, the interpreter takes over at that pair. vu1gen also drops work
nothing can observe: a MAC flag write that a later write hides (4 or more
pairs before every flag read it could reach; ends and `JR`/`JALR` count as
reads) is not computed, which removes about 93% of them, and a register read
whose last write is at least 4 pairs back on every path skips the stall
check. Together that cut VU1 time by about a third (1.96 to 1.25 Gcyc per
second in the KOS-MOS scene). The game's microcode only tests the status S
bit; if an image ever read the sticky bits, every MAC write would be kept.
`XENO_PC_VU1_CHECK=1` runs
every program both ways from the same state and compares registers, VU1 memory
and every XGKICK packet (0 mismatches over 14 million programs through the
title and the opening scene, 0 over 5 million more through the KOS-MOS scene
after the flag and stall pruning; the MAC history and sticky bits are compared
only as the value later programs start from); `XENO_PC_NO_VU1_AOT=1` disables the translation.
Compiling the generated file takes about five minutes.

## Source edits (all `XENO_PC`-guarded)

| File | Why |
| --- | --- |
| `src/main/matrix_print.c` | `acos`/`fptodp` declared with two different soft-double signatures in one TU |
| `src/main/call_java_method.h` | array of a still-incomplete struct type (`enepc`) |
| `src/main/xgl_font.c` | varargs read as 8-byte EE slots; `FS` reached through the neighbouring print queue; `ascii2euc` reached by indexing past `KanjiClutEnv`; the 24-bit callback address in font commands |
| `src/main/xgl_sound.c` | `xglMakeSePacket` reads varargs as 8-byte EE register slots |
| `src/main/xgl_mc.c` | `mw`/`mapNameBuffer`/`savedMcRequest` read as one block; `mcMainStatus` is an alias of `mw.state.status` |
| `src/main/control_entry.c` | `Title()` returns overlay<<24 \| PS2 code address: mapped to the PC function (`pc_code_ptr`) |
| `src/main/sef.c`, `src/main/menu_item.c`, `src/ov01/m_mv.c` | hard-coded PS2 data addresses (`sefAtanTbl`, menu label strings, `sRender`) |
| `src/main/xgl_camera.c` | widescreen: 4/3 wider camera frustum when `XENO_PC_WIDESCREEN=1` (not a fix) |
| `src/main/xgl_1.c` | full-screen movies go to `pc_movie.c`; `xglMpeg2Open` relied on the movie name still in `$a1`; `UNCACHED()` is the identity |
| `src/main/game_movie.c`, `src/main/xgl_font.c`, `src/ov02/title.c` | full-screen language-pack movie subtitles use the game caption font, pause with the story movie, and have a title-screen preview hook |
| `src/main/ssd_1.c` | `SsdSpuDmaCompleted` yields (its callers spin while the RPC server thread clears the flag) |
| `src/main/jnt.c`, `act_2.c`, `near_dir.c`, `msg_init.c` | callbacks called only if their address is in the PS2 code range: `PC_IS_CODE_ADDRESS` (joint production, actor sequences, draw hooks, message handlers) |
| `src/main/jni.c`, `init_map_door.c`, `enemy_1.c`, `xgl_sound.c`, `src/ov01/snd.c`, `src/ov01/battle_init.c` | calls with fewer arguments than the callee takes, which on the PS2 got the caller's leftover argument registers: the value the register held is passed (checked against the PS2 disassembly) |
| `src/ov01/snd.c` | battle SE banks: `sndUnitSeBaseName` is a one-entry table indexed by character id; on the PS2 the index runs into the player, AGWS and enemy name tables behind it in `.data`, so the PC build looks the name up in those tables (without this no character's SE bank loaded and attacks were silent) |
| `src/main/xgl_cd.c`, `src/main/xgl_sound.c` | tell `pc_audio_mods.c` where SMD files are read to and which stream file is opened (names for music replacement) |
| `src/audio/ssd/ssd_musc.c`, `ssd_vag.c` | music replacement: a replaced sequence or stream runs muted and its play state and volume drive the replacement |
| `src/audio/rssd/rssdstrm.c` | `XENO_PC_AUDIO_STATS`: reports stream half-buffers the EE did not fill in time |
| `src/main/xgl_font.c`, `src/main/e_message.c`, `src/ov01/menu.c` | controller layout glyphs and button names (see "Controller layout"; not a fix) |

The recurring patterns behind these: code that relies on where the retail
linker put one static relative to another, on a PS2 address being below 16
MiB or inside the PS2 code range, or on the MIPS calling convention (argument
registers left over from the caller; float and integer arguments in separate
register files). Expect more of them as more of the game runs.

Two of those are checked mechanically by `pc/tools/sigscan.py` over the
preprocessed TUs:

- prototypes that order float and integer parameters differently from the
  definition: fixed automatically by `pcfix.py` (from `build-pc/sigdb.json`);
- `--short-calls`: calls passing fewer arguments than the definition takes.
  Each needs a look at the PS2 disassembly (what the register held), so they
  are fixed at the site; the remaining ones are harmless (the callee ignores
  or overwrites the parameter):

      python3 pc/tools/sigscan.py --short-calls build-pc/obj/*/*.i

## Platform layer (`pc/src`)

| File | Subsystem | State |
| --- | --- | --- |
| `pc_core.c` | runtime, diagnostics, overlay data reset | done |
| `pc_memory.c` | PS2 address windows (EE RAM, registers, VU memory, scratchpad) | done |
| `pc_kernel.c` | EE threads (strict priority, cooperative ucontexts), semaphores, sleep/wakeup, i* calls | done |
| `pc_device.c` | 59.94 Hz vsync + callback, DMAC completion, SPR->MFIFO | done |
| `pc_ps2dma.c` | DMA source chains for VIF1/GIF, MFIFO drain | done |
| `pc_vu1.c` | VIF1 (all unpacks, masks, modes, MPG, DIRECT, MSCAL) + VU1 micro-mode interpreter (decode cache, SSE lanes, lazy Q/P/flag pipelines) | done; the main CPU cost now |
| `pc_gs.c` | GIF on its own thread + software GS (swizzled memory, transfers, CLUT, all primitives, texturing, tests, blending) on worker threads ordered by page dependencies (see "Software GS"); GIF stream recorder | done; no AA/dither/mipmaps |
| `pc_vifpk.c` | libvifpk, `sceGsSetDefLoadImage` (from the retail code) | done |
| `pc_graphics.c` | libgraph display/draw env, sync (from the retail code); MPEG/IPU | libgraph done; MPEG/IPU stubs (full-screen movies go through `pc_movie.c`) |
| `pc_video.c` | SDL2 window, keyboard/controller as DualShock 2, frame dumps, scripted input | done |
| `pc_vu0_micro.c` | the resident VU0 microprogram in C | done |
| `pc_softfloat.c` | EE soft-double | done |
| `pc_iop.c` | SIF RPC (real EE-side servers, thread-safe for IOP calls), overlay "loading", module loading starts the IOP | done |
| `pc_iop_kernel.c` | the IOP on a host thread: runs `src/audio` (SSD + RSSD, built unchanged with an `iop_` symbol prefix) with its kernel (cooperative threads, semaphores, sysmem), hard timer and SIF RPC; time = the SPU2 sample clock | done |
| `pc_movie.c` | full-screen movies via an `ffmpeg` process: disc PSS (own PS2 ADPCM demuxer) or MP4s from the mods folders (`pc_mods.c`); window overlay, audio into the SPU2 mix, 512x448 copy for the game's GS upload | done |
| `pc_spu2.c` | libsd + SPU2: 2 x 24 voices, ADPCM, loop flags, ADSR, volumes, noise, pitch modulation, IRQA, voice DMA, block-transfer PCM input; SDL audio. No reverb yet | partial |
| `pc_audio_mods.c` | optional music/stream replacement from the mods folders (see "Music and stream replacement") | done |
| `pc_mods.c` | the mods folders searched for movies and music: Replacements, the old flat layout, Original | done |
| `pc_cdvd.c` | ISO 9660 on both disc layers, sector reads, streaming | done |
| `pc_fileio.c` | `sceOpen` & co. on host files; HDD "not present" | done |
| `pc_input_mc.c` | pad from `pc_video.c`; memory card 1 in a host directory | done |

## What remains

- **Play past the tutorial.** Only the opening and the first field have been
  run; battles, menus, saving and later areas are untried and will surface
  more of the bug classes above.

- **Sound gaps.** SPU2 reverb, noise and pitch modulation; volume sweeps are
  approximated.
- **Speed.** Full speed (28-31 game fps, 1.0 s per 60 vsyncs) in the opening
  scene and in the in-engine KOS-MOS scene after the `1001_1` movie on a
  Ryzen 9 5900X. The VU1 microprograms are translated to C at
  build time (see "VU1 ahead-of-time translation"); slower CPUs will feel
  the single device thread first.
- **In-scene movies.** The full-screen movies (GameMpeg2Play) are done; the
  other movie path (xglMovieOpen/xglMoviePlay, movies drawn into a scene)
  still goes through the libmpeg/IPU stubs.
- **More layout aliases.** See "Source edits"; each shows up as a crash or a
  wrong value and is fixed at the site.
- **GS gaps.** No antialiasing, dithering, mipmapping, field interlace or
  texture-cache effects; `sceGsExecStoreImage` (screenshots) is a stub.
- **Inline-asm caveats.** VU0 macro-mode pipeline timing is not modelled;
  `ldl`/`ldr` are assumed paired; game `%ld` formats may misprint.
