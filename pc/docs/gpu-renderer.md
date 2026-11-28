# GPU renderer: design and staged plan

Goal: a locked 30 game fps on a 4-core/8-thread CPU with a GTX 930-class GPU
(Maxwell GM108: 384 cores, 2 GB DDR3 on a 64-bit bus, about 14 GB/s), and
rendering at 1080p. Today the KOS-MOS scene after movie 1001_1 runs at 21-26
game fps on 8 pinned threads. The CPU time goes to two places:

| Where | Cost now | What replaces it |
| --- | --- | --- |
| Software GS: 4 rasterizer workers + the GIF thread (`pc_gs.c`) | 4 threads almost fully busy (`gsreplay kosmos.gif`, 4 workers: 34 presents/s; self-feedback draws are ~15% of it) | stage 1: GS on the GPU (this document) |
| VU1 microcode on the device thread (`pc_vu1.c`, AOT C) | ~3.4 Gcyc per 60 vsyncs; the device thread is the critical path | stage 2: faster/parallel VU1, then optionally the GPU |

Stage 1 frees 4 threads and makes 1080p possible. Stage 2 is what actually
reaches 30 fps on a 4C/8T CPU, because the scene is VU1-bound once the GS is
off the CPU.

## What the game sends the GS (measured)

From `kosmos.gif` (first 60,000 draws, about three frames, `XENO_PC_GS_THREADS=0` trace):

- About 19-20 k primitives per frame (1.1-1.2 M per 60 presents). Almost all
  are triangles (lists, strips and fans after assembly); a few sprites for
  clears, fades and the full-screen glow pass. No lines or points in this scene.
- Frame buffers: PSMCT32, two buffers (FBP 3584 / 7168), FBMSK usually
  `0x80000000` (keep the alpha MSB) or 0. Z: Z test GEQUAL, Z write toggling
  per mesh (opaque vs. translucent passes).
- Textures: mostly **PSMT8 with a CLUT** (uploaded as PSMCT32 and sampled as
  PSMT8, so the swizzle must be exact), the rest PSMCT32 (the glow pass
  samples the frame buffer itself). Texture function MODULATE.
- Blending: `(Cs - 0) * FIX(128) + Cd` (additive) and `(Cs - Cd) * As + Cd`
  (normal alpha). Alpha test GEQUAL/LEQUAL 117 with AFAIL KEEP. No DATE seen.
- Uploads: about 60 textures (~3.6 MB) per frame, through GIF IMAGE, into
  PSMCT32/T8/T4 regions. No local-to-local copies in this window.
- State changes: about 13 k per 60 k primitives (one per ~4.6 primitives).
  The cause is opaque and translucent sub-meshes taking turns (`abe`, `zmsk`,
  `tme` flipping together), not texture changes. That order cannot be
  changed, so the GPU path should expect **~4 k draw calls per frame** and
  keep each one cheap. Texture changes must not split batches (see "Batching").

Other scenes (battles, menus, field maps) will add formats and modes. The
design therefore handles every GS feature somehow (a fast GPU path, or a
slower exact fallback) and **counts** every use of a fallback, so the next
fast path to write is the one that shows up in the counters.

## API: OpenGL 4.3 core (4.5 features used if present)

Choice: **OpenGL 4.3 core profile**, with the functions loaded through
`SDL_GL_GetProcAddress` by a small loader generated from `<GL/glcorearb.h>`.
No new link dependencies: SDL2 is already linked, and libGL is loaded at run time.

Why not Vulkan:
- A single GS thread issues the commands, so Vulkan's multi-threaded command
  recording buys nothing. Its explicit synchronization and memory management
  would cost far more code than the renderer itself needs.
- The executable is 32-bit. 32-bit GL drivers ship everywhere the port runs
  (lib32-mesa, lib32-nvidia-utils). 32-bit Vulkan ICDs exist but are installed
  less often.
- SDL2 (2.0.x, already used) handles the GL context, swap interval and window
  sizing.

Why 4.3 and not 3.3: the design needs **compute shaders and SSBOs** (GS local
memory lives in a GPU buffer, see below), `glCopyImageSubData` and texture views.
The GTX 930 (Maxwell) has GL 4.6 on NVIDIA's driver; any Mesa driver from the
last several years has 4.5/4.6. Optional extras, used when present:
`ARB_texture_barrier` (4.5; exact programmable blending), `ARB_buffer_storage`
(4.4; persistently mapped stream buffers), `ARB_get_program_binary`
(shader cache on disk), `KHR_debug`.

Development box: RTX 3080, NVIDIA 620.70, 32-bit GL libraries present. The
GTX 930 limits (bandwidth, 384 cores) are what count for performance; test
with resolution scale and accuracy settings, not just on the 3080.

## Threads and where the backend plugs in

```
EE (game) -> device thread: DMAC, VIF1, VU1 --gq ring--> GIF thread (parse, assemble prims)
                                                          |-- sw:  GsCmd ring -> N raster workers (unchanged)
                                                          '-- gl:  gsgl_* calls -> GL context (same thread)
```

The **GIF thread owns the GL context** and issues GL directly from the front
end, at the points where it now creates worker commands:

| Front end (`pc_gs.c`) | GL backend (`pc_gsgl.c`) |
| --- | --- |
| `submit_draw` (after state decode, widescreen squeeze, scissor reject) | `gsgl_draw(type, &DrawState, v[3])` |
| `submit_clut` | `gsgl_clut(tex0, texclut)` |
| `trx_emit` / direct transfers | `gsgl_upload(&TrxState, bytes, n, ws_squeeze)` |
| local->local `CMD_COPY` | `gsgl_copy(bitbltbuf, trxpos, trxreg)` |
| `gs_capture_now` (GQ_CAPTURE) | `gsgl_present(pmode, dispfb, display)` |

Primitive assembly, register state, `DrawState` decoding, widescreen squeeze
and the recorder are shared, so the two backends cannot drift apart in how
they read the GIF stream. The GL thread is the GIF thread, so no extra thread
or queue is needed. The 16 MiB `gq` ring already buffers the device thread
from GS stalls. If driver time on the GIF thread becomes the bottleneck, a
later step can move GL behind its own ring (the GsCmd ring already carries
everything it needs).

`XENO_PC_RENDERER` picks the backend:

| Value | Behaviour |
| --- | --- |
| `sw` (default until GL is verified in game) | today's path, unchanged |
| `gl` | GL only: no raster workers, GIF thread created anyway |
| `both` | debugging: software workers **and** GL from the same stream; at each present, both displayed frames are compared (see "Verification") |

The window: with `gl`, `pc_video_init` creates the SDL window with
`SDL_WINDOW_OPENGL` (device thread). The GL context is created and made
current on the GIF thread. Presentation (`SDL_GL_SwapWindow`) also happens on
the GIF thread, at `gsgl_present`, which is already in GIF order right
after the frame's last primitive. The device thread keeps the vsync clock
and SDL events and never waits for the GPU. The swap interval is 0 (the
device thread paces the game); `XENO_PC_VSYNC=1` can turn on adaptive vsync later.
Full-screen movies (`pc_movie_present`, now drawn with SDL_Renderer) get a GL
path: the GIF thread uploads the newest decoded frame to a texture and draws
it instead of the GS picture.

## GS local memory on the GPU

**GS local memory is a 4 MiB SSBO** (`uint gsmem[1048576]`), with the real
swizzled layout. The GLSL addressing functions are line-for-line ports of
`addr32/addr16/addr8/addr4` and the block/column tables (in a UBO), so a
texel fetch from the SSBO equals `read_raw()` in `pc_gs.c`.

- **Uploads** (host->local): the transfer bytes go into a streaming buffer,
  and a compute shader (one invocation per pixel) writes them into `gsmem`
  with the destination's swizzle. PSMCT32/Z32 are plain stores. 24/16/8/4-bit
  formats use `atomicAnd`/`atomicOr` on the containing word, because several
  invocations share one word. The game uploads mostly CT32, so this is the hot
  path. The widescreen squeeze of full-width frame-buffer uploads is a second
  compute pass over the rectangle (same arithmetic as `ws_squeeze_rect`).
- **CLUT loads** run in a compute shader that reads 16/256 entries from `gsmem`
  (CSM1/CSM2, CSA, CT32/CT16) into the next row of a CLUT ring (an SSBO of
  512-entry rows). The CLD/CBP0/CBP1 caching rules run on the GIF thread,
  exactly as in `clut_load`, so a reload happens only when the GS would do one.
  Every draw records the CLUT row it uses.
- **Local->local copies** run in a compute shader `gsmem -> gsmem` through a
  temporary buffer (the GS copies via a buffer too, so overlapping copies keep
  the software path's result).
- **Readback to the CPU** is never needed on the normal path: the display
  reads the GPU directly. `glGetBufferSubData` remains for `--both`
  comparisons, `gsreplay --gl --hash`, frame dumps (async via PBO) and a
  future `sceGsExecStoreImage`.

**Texture sampling reads `gsmem` in the fragment shader.** The fragment
shader fetches texels from `gsmem` with the texture's own PSM (CT32/24/16,
T8/T4/T8H/T4HL/T4HH through the CLUT row, TEXA alpha expansion), applies
the wrap modes (REPEAT, CLAMP, REGION_CLAMP, REGION_REPEAT) on integer texel
coordinates and does nearest or bilinear filtering by hand (4 fetches, the
8-bit weights of `tex_axis`). So:

- T8/T4 textures uploaded as CT32 work with no texture cache, no decode, and
  no invalidation logic. The swizzle is the cache key.
- Texture parameters (TEX0, CLAMP, TEX1, TEXA, CLUT row) are **per-draw data**,
  not GL texture bindings, so they never split a batch.
- The cost is about 4-8 SSBO loads per textured pixel with integer address
  math. At 1080p with ~4x overdraw that is about 1 G loads/s at 30 fps, within
  a GM108's budget. The loads are cache-friendly because the swizzle keeps
  2D neighbours in one block. If profiling says otherwise, a decode cache (hot
  CT32 textures decoded to GL textures for hardware bilinear) can come later
  without changing anything else.

## Render targets (and why they are not in the SSBO)

At 1x, drawing straight into `gsmem` (compute rasterization, like the
software GS) would be exact. But upscaling needs frame buffers bigger than
local memory, and fixed-function depth testing and blending are much
faster on a GM108 than a compute rasterizer. So:

- Every FRAME / ZBUF the game draws to becomes a **target**: a GL texture at
  `scale x` the GS size, keyed by `(bp, bw, psm)` and sized to the largest
  scissor/height seen. Colour is RGBA8; depth is DEPTH32F (see "Depth").
- **Page ownership.** Each 8 KiB page has an owner: the SSBO (`gsmem` is
  current) or a target (the target holds newer pixels). This is the same page
  granularity as the software GS's dependency tracking (`page_rows`,
  `layout_key`), and the same helpers compute it.
  - A draw into a target makes its pages target-owned. If the target has
    stale pages (an upload landed there since), they are first **reloaded**
    from `gsmem`: a shader reads them with the target's swizzle and writes
    the target at scale with nearest filtering.
  - An upload, copy or CLUT load touching target-owned pages first
    **resolves** those pages: a compute pass downsamples the target to 1x and
    writes it swizzled into `gsmem`. Then the operation runs on `gsmem` and
    the target's copy of those pages is marked stale.
  - A draw **sampling** target-owned pages:
    - Fast path: the texture is the target's own layout (CT32/CT24 at the same
      `bp`/`bw`, which is how the glow pass and render-to-texture sample). The
      shader samples the target texture directly at full resolution, so
      upscaled post effects stay sharp.
    - Anything else (a target read as T8, a Z buffer read as colour, another
      width): resolve the pages to `gsmem` and sample the SSBO at 1x. This is
      exact and slower, and it is counted per kind in `XENO_PC_GSSTAT`.
- **Display**: `gsgl_present` reads DISPFB/DISPLAY like `gs_capture_now`. If
  the displayed pages belong to a current target, that target is drawn to the
  window (scaled, keeping 4:3 or stretching to 16:9 with
  `XENO_PC_WIDESCREEN`). Otherwise the rectangle is decoded from `gsmem`. The
  window path then does no CPU copy at all (today: a 1 MB readout per flip
  plus `SDL_UpdateTexture`).

**Feedback** (a draw sampling the target it draws into: the glow pass, which
copies the buffer onto itself with a half-pixel bilinear offset). Before the
draw, the sampled rectangle is copied (`glCopyImageSubData`) into a scratch
texture, and the draw samples the copy. That is the "every texel from before
the draw" semantics. The software GS instead defines it as sequential raster
order (texels the same sprite already wrote are read back), which the real GS
does not do exactly either, since its texture cache buffers pages. The
difference is at most the half-pixel blend of one pass. Under `both` it shows
as a known small difference on those frames, and the comparison tool reports
it separately. If an effect ever depends on it, a draw can be split into
8-line bands with a copy before each band.

## Pixel pipeline mapping

Vertices come from the front end as `GsVertex` (window coordinates with
XYOFFSET already subtracted, Z as a double holding the 32-bit integer, RGBA,
fog, STQ, UV). Per-vertex layout in the stream buffer (36 bytes): `x, y`
(float), `z` (uint), `rgba` (4 x u8), `fog` (u8), `s, t, q` (float),
`u, v` (float), and a `draw index` (uint, flat), which selects the per-draw
record in an SSBO (TEX0/CLAMP/TEX1/TEXA, CLUT row, FOGCOL, alpha reference,
FIX, FBA...).

| GS | GPU |
| --- | --- |
| triangles, strips, fans | triangle list (assembled on the GIF thread already) |
| sprite | two triangles; flat attributes from the second vertex (as `draw_sprite`) |
| lines, points | `GL_LINES` / `GL_POINTS`; width scaled with resolution later |
| pixel centre at integer coordinates | vertices shifted by +0.5 px, so GL's pixel centres line up with the GS sample points; top-left fill rule as in `draw_triangle` |
| IIP=0 flat shading | `flat` colour; GL's default provoking vertex is the last one, the same as the GS |
| Gouraud, STQ, UV, fog | `noperspective` varyings (the GS interpolates linearly in screen space and divides S/Q per pixel, as `shade()` does) |
| texture functions (MODULATE/DECAL/HIGHLIGHT/HIGHLIGHT2), TCC, fog, COLCLAMP | fragment shader, **integer arithmetic copied from `shade_tex` and `draw_pixel`** (`(v*t)>>7`, clamp) |
| alpha test, AFAIL KEEP | `discard` |
| AFAIL FB_ONLY / ZB_ONLY / RGB_ONLY | two draws: pass 1 = test passes, normal masks; pass 2 = test fails, with Z write off / colour mask off / RGB-only mask (exact) |
| FBMSK | `glColorMask` when the mask is per-channel (0, 0xFF000000, ...); a bit-level mask (0x80000000 is the common one) is done in the shader with blending/barrier, see below |
| scissor | `glScissor` (scaled), plus the per-draw rectangle the front end already clips to |
| DATE | stencil: before the draw, a pass copies the destination alpha MSB of the drawn area into the stencil buffer, and the draw tests it |
| PABE, FBA | in the shader |
| ZTST NEVER/ALWAYS/GEQUAL/GREATER, ZMSK | `glDepthFunc`, `glDepthMask` |

**Blending.** The GS computes `((A - B) * C >> 7) + D` with A/B/D in
{Cs, Cd, 0} and C in {As, Ad, FIX}, where 128 means 1.0 and C can reach 255
(about 2.0). GL clamps blend factors to [0, 1] on UNORM targets, so the
modes split into three tiers:

1. **Exact with fixed-function blending.** Additive `(Cs-0)*FIX+Cd` with FIX
   ≤ 128: the shader outputs `Cs*FIX>>7` (integer, exact), then `ONE, ONE`
   with clamping, which equals COLCLAMP=1. Also every mode without Cd
   (A, B, D ∈ {Cs, 0}): computed in the shader. These are most of the scene's
   blended draws.
2. **Near-exact with dual-source blending** (`ARB_blend_func_extended`,
   core in 3.3): `(Cs-Cd)*As+Cd` becomes `Cs*k + Cd*(1-k)` with `k = As/128`
   for As ≤ 128. For As > 128 the factor would exceed 1, so the shader
   pre-multiplies (`Cs*k` computed in the shader can exceed 1 only before the
   clamp, and the case is rare). The result can be 1 LSB off the GS's
   truncating `>>7`.
3. **Exact programmable blending** (C = Ad, results that wrap with COLCLAMP=0,
   bit-level FBMSK, and the "exact" accuracy setting): the shader reads the
   destination pixel (`texelFetch` on the bound target, with `glTextureBarrier`
   between overlapping primitives). The GIF thread splits batches where a
   primitive's bounding box overlaps earlier primitives of the same batch (a
   coarse 8x8-pixel tile bitmap per batch). Programmable blending is then
   exact by construction: the same integer code as `draw_pixel`.

`XENO_PC_GL_BLEND=fast|exact` chooses between tier 2 and tier 3 for the
modes tier 2 can do. The default is decided after measuring the cost of
tier 3 on the GTX 930 (it depends on how often the splits happen).

FBMSK `0x80000000` (the common mask: keep the destination alpha MSB): the
alpha channel writes `(As & 0x7F) | (Ad & 0x80)`. When the drawn alpha
never sets bit 7 and the destination's bit 7 is known to be clear (the
frame was cleared with alpha < 128 and nothing else wrote it), that
equals a plain write. The renderer tracks this per target ("alpha MSB
clear") and uses tier 3 only when it is unknown. Only DATE and FBA read
that bit, and in this scene nothing does.

**Depth.** The frame Z buffer is PSMZ24. DEPTH32F stores every 24-bit
integer exactly (24-bit mantissa), so `depth = Z / 2^24` gives an exact
compare and an exact stored value. The vertex shader computes depth from the
uint Z. Interpolation in float can differ from the software GS's double at
the last bit along edges of coplanar geometry; this is expected, and it shows
up in the comparison. Fragment Z above the buffer's range (the font draws at
0xFFFFFFFF, `xglRenderClear` at 0x40000000, both GREATER/GEQUAL): the GS
compares the full Z but stores it masked. The GIF thread detects such draws
(every vertex Z ≥ 2^24), sets the depth function to ALWAYS for them, and
writes the masked value through `gl_FragDepth`. That is exact for the
constant-Z sprites the game uses; mixed-range triangles are counted. Z32
buffers lose the low 8 bits in DEPTH32F (counted; an R32UI depth emulated in
the shader is the exact fallback). Z16 maps exactly.

**Shaders.** One fragment program per pipeline key (texture on/off, PSM
class, filter, TFX/TCC, fog, alpha-test mode, blend tier, FBMSK mode, feedback
source), generated from one GLSL source with `#define`s, compiled on first
use and stored with `glGetProgramBinary` under
`~/.cache/xenosaga-pc/shaders/`, so later runs do not hitch. Values that vary
often (alpha reference, FIX, fog colour, texture registers) stay per-draw data,
not part of the key.

## Batching

A batch is a run of primitives with the same **pipeline state**: target pair,
program key, depth/blend/mask/stencil state and scissor. Texture registers,
CLUT row, alpha reference and colours live in the per-draw record and never
break a batch. The GIF thread appends vertices to a persistently mapped
stream buffer (triple-buffered, fenced) and emits `glDrawArrays` when the
state changes, before uploads/copies/CLUT loads that touch pages the batch
reads, and at present. Expected cost for this scene: ~4 k draws per frame
with small state deltas (depth mask and blend enable flipping), about 4-8 ms
of driver time on the GIF thread at 30 fps. NVIDIA's threaded optimisation
(or Mesa's glthread) moves part of that off the thread.

## Upscaling

`XENO_PC_GL_SCALE=<n>` (integer, default 1 in stage 1, later `auto` from the
window height). Targets are `n x` the GS size. Positions are scaled in the
vertex shader. Texture coordinates sampling a target stay in GS texel units,
so post-processing (glow, blur, screen copies) samples the upscaled target
at its own resolution. Textures from `gsmem` are by nature 1x (game art).

1080p: the 4:3 picture is 1440x1080, so scale 3 (1536x1344 for the 512x448
buffer) supersamples slightly. In widescreen (anamorphic 512 wide stretched
to 1920) scale 3 or 4. On a GTX 930 the budget is bandwidth: an RGBA8 +
D32F 1536x1344 pair is ~16 MB, so ~5x overdraw at 30 fps is about 5 GB/s
of read+write, inside 14 GB/s but not by a lot. Scale 2 is the fallback
setting for weak GPUs.

Implemented (2026-11-19). Targets, viewport, scissor and the reload are
scaled; a resolve reads the fragment at each GS pixel's sample point (the
centre of its block: exact at odd scales; even scales read a quarter pixel
off, which `--both` shows as 6-20% of pixels off by >8 against 0.7% at 1x and
3). Sampling a target still resolves it to 1x first (about 1.2 resolves per
presented frame in the KOS-MOS scene, none in battle), so only effects that
read the frame back run at 1x. A nearest-filtered texture is sampled at the
block centre on all fragments of a GS pixel (texture coordinate minus its
screen derivatives times the fragment's offset): without that, the left
third of each pixel at 3x read the neighbouring texel and the drop shadow,
which tests the frame's alpha read back as a texture, left vertical lines
under Shion. A draw sampling the frame it draws into (CT32/CT24 at the same
base and width: the drop shadow's front faces test the alpha MSB its back
faces cleared) does not resolve it to 1x when upscaled: the part its
texture coordinates reach, after the sampler's clamp (REGION_CLAMP pulls in
the strips with a leftover Q), is copied to a snapshot texture and each
fragment reads its own place in the texel's block, so the mask matches at
3x (a 1x mask left a speckle along the shadow's edges). Each such primitive
gets its own copy, as each got its own resolve before (about 2 per game
frame in the KOS-MOS scene, ~230 in the shadow recording's frames, all
small). `--both` (downsampled) at 3x: KOS-MOS 0.72%, opening 0.07%, shadow
0.04% (as 1x), battle 1.16% against 0.52% at 1x (the small HUD portraits,
minified textures, pick other texels). GS points and lines are drawn
`scale` pixels wide (wide lines where the driver has them). Presenting: the window's own GL context shares the GS
context's objects; `gp_publish` (GIF thread, at each capture) copies the
shown rectangle into one of three frame textures behind a fence and
`gsgl_present_draw` (window thread) waits on it on the GPU, draws it
letterboxed and swaps (swap interval 0: the game's vsync clock paces).

`XENO_PC_GL_SCALE` default (`auto`): desktop height / 448, at most 3. GPU
draw time per game frame (GL timer queries around the draws, RTX 3080),
in the heaviest recording (KOS-MOS, many alpha passes):

| scale | 1 | 3 | 4 | 5 |
| --- | --- | --- | --- | --- |
| KOS-MOS | 0.37 ms | 1.47 | 2.29 | 3.37 |
| battle | 0.37 | 0.82 | 1.15 | 1.63 |
| bridge (holo) | 0.28 | 0.91 | 1.54 | 2.14 |

A GTX 1050 Ti has about a tenth of that throughput (FP32 14x, bandwidth
7x less), so scale 3 is ~15 ms of its 33 ms frame in the worst scene and 4
would be ~23-32 ms; hence the cap at 3. The GIF thread's CPU time does not
change with the scale (replay: 141-144 presents/s at 1-5).

Known upscaling artifacts to handle as they appear (each with a counter or
a switch): half-pixel offsets in full-screen passes (sample at the texel
centre of the upscaled target), seams between 2D sprites (round sprite
edges to whole GS pixels at scale), and passes that rely on exact 1x
texels (draw those at 1x into a 1x scratch target). A target resolved to
`gsmem` loses resolution, so the resolve counters say which effect needs
a fast path.

## Software reference and verification

- The software path stays the default and the reference. The GL hooks are
  `if (gs_gl)` branches in the front end, so with `XENO_PC_RENDERER=sw` the
  code that runs is unchanged. Check: `gsreplay --hash` on
  `kosmos.gif`/`kosmos2.gif`/`opening.gif` gives the same hashes before and
  after each GL commit, with 4 workers and with `XENO_PC_GS_THREADS=0`.
- `gsreplay --gl`: replays a recording through the GL backend alone (hidden
  SDL window). `--gl --hash` reads back `gsmem` after resolving all targets,
  for GL-vs-GL regression checks; GL is not bit-identical to software.
- `gsreplay --both` (= `XENO_PC_RENDERER=both`): runs both backends from the
  same stream. At every present it compares the displayed frame (GL read back
  at 1x) with the software frame and prints, per present: the number of
  pixels differing by more than 0/2/8 per channel, the maximum difference, and
  the PSNR. The worst frames are dumped side by side
  (`XENO_REPLAY_DIFF_DIR`). This is the stage 1 acceptance metric: every
  present above an agreed PSNR, and every difference above a small threshold
  explained (feedback semantics, edge interpolation).
- In game: the same scenes, A/B screenshots via `XENO_PC_CONTROL` `shot`
  with both renderers. The user checks the build on the real scene.

## Staged plan

### Stage 1: GS on the GPU (`XENO_PC_RENDERER=gl`)

Status: 1a and 1b are in `pc/src/pc_gs_gl.inc`, reachable only from `gsreplay
--gl/--both`. The in-game switch arrives with 1d, when the window moves to GL.
Measured with `--both` on `kosmos.gif`: GPU memory equals the software GS's on
every page no draw touched (176 of 512 per present), and all 576,102 CLUT loads
agree. The scene makes ~1,600 CLUT loads and ~60 uploads per present, each
now its own compute dispatch. CLUT loads should be batched before 1e.
Local copies (opening.gif has two) and the widescreen upload squeeze are
covered by `XENO_REPLAY_SELFTEST=1`. All bit-exact.

1b is in as well (still `gsreplay` only). It draws at 1x into one target per
FRAME/ZBUF, with page ownership (reload/resolve), alpha test with
two-pass AFAIL, depth (Z24 exact in DEPTH32F, the 2^24-and-up font/clear Z
through `gl_FragDepth`), blend tiers 1-2 (dual-source) and the alpha-MSB
tracking for FBMSK `0x80000000`. Texturing and CLUTs read local memory in the
fragment shader. So 1c's ownership and "sample the target via memory"
fallback are already in; 1c still needs the target-sampling fast path, DATE
and blend tier 3. Fill rule: with `glClipControl(GL_UPPER_LEFT,
GL_ZERO_TO_ONE)` and vertices shifted by half a pixel, sprite and triangle
edges match the software GS.

`gsreplay --both` (displayed frame buffers, RGB):

| Recording | Frames | Mean PSNR | Worst | Pixels off by >8 |
| --- | --- | --- | --- | --- |
| opening | 198 | 71 dB | 49 dB | 0 (max difference 1) |
| kosmos | 180 | 44.4 dB | 37.6 dB | 0.73% |
| kosmos2 | 126 | 44.9 dB | 43.3 dB | 0.62% |

(After the two software GS fixes below; before them kosmos was 44 dB mean,
28 dB worst.)

Explained differences:
- **Glow pass feedback.** The full-screen blur samples the buffer it draws
  into. The GPU reads the pre-draw copy; the software GS reads texels the
  same sprite already wrote. With a software variant that also reads a
  snapshot (experiment, not committed), kosmos goes to 53 dB mean, 0.05% of
  pixels off by more than 8.
- **Message-window Z mask (the 3 kosmos frames at 28-30 dB; both causes fixed
  in the software GS's `draw_triangle`).** The fading window's background
  writes Z under an alpha test (A > 0) with the same vertex alpha on all three
  vertices.
  1. Interpolation was `v0*wa + v1*wb + v2*wc` with float weights that do not
     add up to exactly 1. At vertex alpha 1 that gave 0.99..., which truncated
     to 0, so the mask got holes (a dot pattern changing every frame) and 3D
     showed through the message box. It now interpolates from the first vertex
     (`v0 + (v1-v0)*wb + (v2-v0)*wc`: exact for constant attributes, as with
     the GS's DDA).
  2. The top-left rule's tie-break for horizontal edges was inverted: a
     triangle with an exactly horizontal edge lost its top row and drew its
     bottom row, so the top line of the mask let 3D through as well.
  After both, the box matches the GPU and the worst kosmos frame is 37.6 dB.
- Blend rounding (dual-source vs. `>>7`), edge interpolation: ±1-2.

Speed, first pass (1e): batches are recorded and sent to GL at once
(`gl_submit`) before anything changes local memory or reads a target, with
GL state cached (FBO attachments, scissor, depth, blend, masks, uniforms).
CLUT loads are queued and built in one dispatch per submit: each queued row
records which load last wrote each of its 16-entry blocks, so the rows are
built in parallel and stay exact. KOS-MOS replay through the GPU path alone
went from 21.9 to 96 presents/s on 4C/8T (software GS, 4 workers: 32.8), with
the output unchanged (same memory hash, same `--both` numbers).

In game (1d, first step): `XENO_PC_RENDERER=gl`. The window code creates the
context on a hidden window at start-up, the GIF thread takes it over and
reads the shown frame back at each flip into the existing snapshots (window,
movies, frame dumps unchanged; native resolution). In the KOS-MOS cutscene
after movie 1001_1 on 4C/8T, headless: software GS 9-16 game fps (the 4
workers saturated, the GIF thread and the device thread waiting on full
queues), GPU GS a locked 30 fps (VU1 2.65 Gcyc per 60 vsyncs).

Second speed pass (2026-11-19). In the KOS-MOS recording the game interleaves
two passes per strip (a textured pass writing Z, then an additive or blended
untextured pass with Z masked over the same vertices), so batches were about
3,700 per frame, one or two primitives each, and the driver was ~22% of the
game's CPU samples. Now:
- Per-batch shader state is a record in an SSBO (binding 6), indexed by a
  per-vertex state id; the alpha-test pass flag is the one uniform left.
- Every blend mode except the subtracted ones uses ADD / ONE /
  ONE_MINUS_SRC1_COLOR, with the shader choosing o1 (1 for Cd*0, 0 for Cd*1,
  k, or 1-k); ABE off is o1 = 1. All exact in float.
- A Z-masked batch whose vertices (x, y, z) equal those of the batch before
  it, which wrote Z on every covered pixel (no alpha test, no destination
  test), may write Z: it only passes GEQUAL where the buffer already holds its
  own Z, so the write is a no-op and the two batches can share state.
- Consecutive single-pass batches with the same fixed-function state are one
  `glDrawArrays`: 1.35 M batches over 360 presents became 8,672 draws (~24 per
  frame), with `--both` results identical to before on every recording.
- The shown frame is read back behind a fence (three staging buffers) and
  published when the GPU is done; the GIF thread polls while idle.
- gsgl_draw caches everything derived from the DrawState per decoded state
  (ds_serial), so unchanged state costs no key copy or full compare.
- The GIF ring is filled with memcpy instead of per-qword stores.
`gsreplay --gl` on kosmos: 93 -> 144 presents/s. In game on 4C/8T over 20 s
of the scene: 115% of one core, against 127% with the old readback and one
draw per batch. Still to do: present from the GPU (upscaling) and the
frame-buffer formats/masks the counters list.

1a. Skeleton. The GL loader, context on the GIF thread, `gsmem` SSBO, uploads
   (compute swizzle), CLUT loads, copies, display from `gsmem`, `gsreplay --gl`
   with `--hash` against software memory **before any drawing** (uploads
   alone must give bit-identical `gsmem`). The transfer swizzle code is checked
   exactly here.
1b. Drawing at 1x, one target per FRAME/ZBUF, untextured and textured
   triangles/sprites, alpha test, depth, blend tiers 1-2, feedback copies.
   `gsreplay --both` on the three recordings.
1c. Page ownership (reload/resolve), render-to-texture fast path, AFAIL
   two-pass, DATE, FBMSK modes, blend tier 3. `--both` diff driven to
   explained-only.
1d. In game: window presentation on GL, movies, frame dumps, GSSTAT counters.
   The KOS-MOS scene and the opening, with the user's test.
1e. Upscaling (`XENO_PC_GL_SCALE`), the shader binary cache, the stream
   buffer with fences, and performance work on the GIF thread. The GTX 930
   budget is checked at scale 2/3.

Done when: `gl` renders the opening, the tutorial field and the KOS-MOS scene
like `sw` (per the `--both` metrics and the user's eye), the GIF thread plus
driver stays under a frame budget of 33 ms at 30 fps on 8 pinned threads, and
the 4 raster worker threads are gone from the profile.

### Stage 2: VU1 off the critical path

Once the GS is on the GPU, the device thread (VU1) sets the frame rate.
In order of payoff per effort:

2a. **Measure per program** (`pc_vu1_prog_report`): which of the seven
   microcode packets and entry points take the 3.4 Gcyc.
2b. **AOT v2 with static timing.** The translator keeps the interpreter's
   cycle model at run time (lazy Q/P pipelines, flag histories, per-register
   ready cycles). For straight-line code the stalls, the Q/P arrival cycles and
   the flag visibility are fixed at translation time. Compute them per basic
   block (with a fixpoint over the CFG, and the dynamic model kept at merges
   where incoming states differ), compute MAC/clip flags only where an
   instruction reads them, and emit plain SSE code. `XENO_PC_VU1_CHECK=1`
   still compares every program with the interpreter. Expected 2-4x on
   transform loops.
2c. **Parallel VU1 programs.** With 4 raster threads gone, run independent
   MSCALs on 2-3 helper threads. Translation-time liveness tells whether an
   entry point reads VF/VI registers left by an earlier program. For those
   that do not (typical transform/skinning loops that load everything from
   memory), the device thread does the VIF unpack into a per-call copy of the
   input buffer (TOPS double buffer + the constant area, tracked by the
   VIF-written ranges since the last snapshot). A helper runs the program and
   buffers its XGKICK packets, and the packets go to the GIF in call order.
   Programs with live-in registers stay on the device thread. The check mode
   compares against sequential execution.
2d. **(Optional) GPU vertex processing** for the dominant program if 2b+2c
   are not enough: a GLSL port of that microcode's per-vertex loop as a
   compute pass, writing GS vertices straight into the stream buffer. That
   takes the GIF stream out of the loop for those meshes, so it needs a
   GIF-equivalent recorder path for `--both`. Only for programs whose output
   order and culling can be reproduced exactly.

Done when: the KOS-MOS scene holds 30 game fps under
`taskset -c 0-3,12-15` (4C/8T on the 5900X topology, with the SMT siblings)
with the GL renderer, and stays there in battles and the tutorial field.

## Risks

- **GL from the GIF thread blocks it** (driver flushes, shader compiles).
  The gq ring absorbs short stalls. Shader compiles go through the binary
  cache plus a warm-up list recorded from previous runs. If needed, GL moves
  behind its own ring.
- **Per-pixel SSBO texturing is too slow on GM108 at scale 3.** The decode
  cache is the fallback (hot CT32/T8 textures turned into GL textures, keyed
  by page versions and CLUT row).
- **Ownership bugs** (stale target vs. `gsmem`) are the classic HW-renderer
  failure. `--both` catches them on recordings. `XENO_PC_GL_RESOLVE_ALL=1`
  (resolve after every draw, sample only from `gsmem`) is the "slow but
  exact" mode for bisecting them.
- **A GS rasterization bug shared by both paths** (the other session is
  chasing black lower halves in attack close-ups): the GL path inherits
  the front end (primitive assembly, state decoding), not the software
  rasterizer, so `--both` on a recording of that scene also tells front-end
  bugs from rasterizer bugs.
