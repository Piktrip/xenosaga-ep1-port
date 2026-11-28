# HD texture packs (GPU renderer)

With `XENO_PC_RENDERER=gl`, the port loads PCSX2-format texture packs and
draws each replacement at its own resolution in place of the game's
texture. Code: `pc/src/pc_gs_hdtex.inc`, included by `pc_gs_gl.inc`.

## Using it

- Put the pack's `.dds` files (the contents of PCSX2's
  `textures/SLUS-20469/replacements/` folder, subfolders included) in
  `mods/textures/` next to the AppImage, or point `XENO_PC_TEXTURE_DIR` at
  them. The AppImage's `AppRun` sets the variable to `mods/textures`.
- Needs `GL_ARB_bindless_texture` (NVIDIA, Mesa radeonsi/iris). Without it,
  the log says so and the game's own textures are drawn.
- `XENO_PC_TEXTURE_MB` caps the GPU memory used by replacements (default
  1024). The least recently drawn ones are freed above it.
- `XENO_PC_NO_TEXTURES=1` turns it off.
- Debugging:
  - `XENO_PC_TEXTURE_STATS=1` logs counters every 300 frames.
  - `XENO_PC_TEXTURE_LOG=1` logs each match, and each texture the pack has
    with a different palette.
  - `XENO_PC_TEXTURE_SHOT=<dir>` (with `XENO_PC_TEXTURE_SHOT_EVERY`, default
    300) dumps the shown frame at the GL scale, with or without a pack. The
    usual frame dumps are 1x readbacks and don't show the HD detail.
  - `XENO_PC_TEXTURE_TINT=1` draws replacements tinted red, to see which
    textures are replaced.

## How a texture is matched (PCSX2 compatibility)

The names and hashes come from PCSX2's `GSTextureReplacements.cpp` and
`GSTextureCache.cpp` (`HashCacheKey::Create`, `HashTextureLevel`,
`SourceRegion::Create`, `GSClut::Read32`).

- **Name:** `<texhash>-<cluthash>[-r<region>]-<bits>.dds`.
  - `bits` is PSM, TW and TH. Bit 14 (the old TCC) is ignored.
  - `region` is either the old 64-bit form (minX, maxX, minY, maxY in 16 bits
    each) or `r<w>x<h>`. Only its width and height are part of the key.
- **Region:** comes from CLAMP. With REGION_CLAMP it is MINU..MAXU+1 when that
  is narrower than the texture (or reaches past it). With REGION_REPEAT it is
  derived from MSK/FIX. With CLAMP on both axes and no region, PCSX2 guesses
  one from a recent upload to the same base. The port tries the page-aligned
  sizes its rule can produce, but only sizes the pack contains.
- **Texture hash:** XXH3-64.
  - Whole blocks with no X region and no Y offset: the GS memory blocks as
    stored, in block order.
  - Otherwise: the texels unswizzled to one byte each (palette indices, PSMT4
    too), row by row over the region.
- **Palette hash:** XXH3-64 of the 16 or 256 palette entries expanded to
  32 bits (16-bit entries with TEXA's TA0/TA1/AEM). CSA is applied as PCSX2
  does.

Every replacement in the Xenosaga pack (25,697 files, all DXT5) is PSMT8 or
PSMT4, so only paletted textures are looked up.

## Cost

The GPU GS keeps local memory on the GPU, so hashing needs a CPU copy. With a
pack loaded, `gs_mem` (unused by the GPU GS otherwise) mirrors it:

- Host uploads are written to it. That includes 32-bit uploads, because the
  game uploads its palette textures as PSMCT32.
- Local copies of uploaded data are copied in it too.
- Blocks a GPU target draws into, or a copy of such blocks, are marked as not
  replaceable.

Without a pack, none of this runs. The draw shader is unchanged apart from a
state field that stays 0.

- The mirror has its own thread. The GIF thread copies each upload's bytes
  into a 16 MB ring, hashes them, and goes on. The mirror thread writes them
  (and local copies) into `gs_mem` in order, with block-row fast paths for
  PSMT8/PSMT4. The GIF thread waits for it (`hd_msync`) only before reading
  `gs_mem`.
- Each block (256 bytes) has a write serial, and a log keeps the block span
  of recent writes. A cached texture stays valid until a write touches its
  blocks.
- When one upload wrote all of a texture's blocks, the texture is identified
  by that upload's hash and place (`hd_sig`). Results are cached by it, so
  the textures the game cycles through one upload area every frame are
  recognised without reading memory. The same applies to CLUTs.
- An upload identical to the last one to the same rectangle changes nothing:
  no mirror write and no invalidation. Otherwise, when the game rewrites the
  same data, a cheap hash of the raw blocks shows nothing changed, and the
  PCSX2 hash is not recomputed.
- The palette is only built and hashed for textures whose hash is in the
  pack. CLUT loads are queued and read lazily: the KOS-MOS scene does about
  1,600 CLUT loads per frame.
- `.dds` files are read on a loader thread. The GIF thread uploads at most
  48 MB of them per frame, compressed (BC1/2/3/4/5/7, or RGBA8 for
  uncompressed DDS). Until a replacement is resident, the game's own texture
  is drawn.

Measured with `gsreplay kosmos.gif --gl` (the KOS-MOS cutscene, 61
replacements in use), the replay hashes each texture's content about once
(208 hashes in 360 presents). About one revalidation per frame waits for the
mirror thread. Without a pack the replay is unchanged, hashes and timing.

## Drawing

- A draw whose texture has a resident replacement gets the replacement's
  bindless handle and the texels it covers in its state record (`S_HD`,
  `S_HDLO/HI`, `S_HDX0/Y0/W/H`). The batch key includes the cache entry, so
  draws with different replacements don't merge.
- The fragment shader keeps the texel coordinate from before the 1x
  nearest-sampling snap. It applies the wrap mode (REPEAT, CLAMP,
  REGION_CLAMP, REGION_REPEAT), maps the coordinate onto the replacement, and
  samples it with trilinear filtering through `textureGrad`. The texel feeds
  TFX/TCC, the alpha test and blending exactly as a GS texel would.
  Replacement alpha is the PS2 range (0x80 = opaque), as in PCSX2 dumps.
- `gsreplay` calls `gsgl_hdtex_frame()` at every present, so
  `XENO_PC_TEXTURE_DIR=... gsreplay rec.gif --gl` times the whole path.
  `--both` (the comparison) never loads a pack.

## Limits

- Only PSMT8/PSMT4 replacements; mipmapped (LOD) draws are hashed at the base
  level only.
- A texture first used in the same frame it is uploaded to a place it wasn't
  in the pack before may show its replacement one frame late.
- Textures the game renders on the GPU (render targets) are never replaced,
  as in PCSX2.
