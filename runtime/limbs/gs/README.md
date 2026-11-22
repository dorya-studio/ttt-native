<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_gs: SoftGs, the software GS, and the shared local memory

A headless software GS (the reference our GPU renderer, `runtime/render/`, is checked against)
and `rt_gs_mem`, the local memory both use. Evidence tags: [V] verified (file:line), [I]
inference, [T] training knowledge, [?] unknown. Paths such as `GSState.cpp:3079` name files of
PCSX2/ARMSX2's GS (`pcsx2/GS/`), which served as a behavioural reference; none of its code is in
this folder. "The pin" is the pinned ARMSX2 revision used for those comparisons.

## 1. What exists

- `rt_gs_mem` (static): the local memory, transfers, CLUT loads and texel decoding
  (`include/rt_gs/local_memory.h`, `src/local_memory.cpp`), addressed by our own swizzle
  (`src/swizzle.{h,cpp}`, built from the GS User's Manual's description of local memory).
- `rt_gs_pin` (static, tests only, built only when `RT_GS_PIN_DIR` names an external ARMSX2
  checkout, which is not part of this repository): the checkout's `pcsx2/GS/GSTables.cpp`
  compiled in place, plus `src/pin_swizzle.cpp` (ours), which exports that checkout's
  `pixel_address` / `block_number` so the test `swizzle_tables_match_pin` can compare our
  swizzle with it. Nothing ships with it.
- `rt_gs` (static): `rt::gs::SoftGs`, an `rt::gif::GsSink`.
  - Local memory: 4 MiB, every read and write addressed by the swizzle (`swizzle.h`); CT32, CT24 (top
    byte kept), CT16/16S, T8, T4 (low nibble first), T8H/T4HL/T4HH and the Z modes by address.
    The rasteriser reads the swizzle tables once per mode (`swz::swizzle`, the column
    and row offset tables) and adds them inline (`swz::table_address`) instead of a call per
    pixel; `swizzle_tables_match_pin` checks them against the reference emulator's addresses
    for every mode where its sources are present.
  - Registers: PRIM, RGBAQ, XYZ2/XYZF2 (kick), XYZ3/XYZF3 (no kick), XYOFFSET_n, PRMODECONT,
    PRMODE, SCISSOR_n, TEST_n, FRAME_n (FBP, FBW, PSM, FBMSK), BITBLTBUF, TRXPOS, TRXREG,
    TRXDIR, and the privileged PMODE/DISPFB_n/DISPLAY_n through `gs_priv_write`.
  - Primitives (our own code): points, sprites (pixel `p`
    covered when `16p` is in `[x0, x1)` in 12.4) [T], triangles, strips and fans with
    integer-position sampling and a top-left rule [T]; colour flat from the kicking vertex or
    Gouraud (IIP), Z and fog linear, ST/Q perspective-correct, UV affine; attributes are
    interpolated from the vertices sorted by (y, x), so a redrawn triangle gets the same Z.
    Speed without a change of output: the pixel-pipeline state is decoded once per primitive
    (`setup_draw`), one address serves each buffer's read and write, a triangle row's covered
    pixels are solved as one interval from the integer edge functions (no bounding-box scan),
    the barycentric numerators are exact integers, Z and fog are interpolated only when the
    depth test or fog reads them, and a sprite's per-column texture coordinate is computed
    once per sprite with the same float expression.
  - Texturing: TEX0/TEX1/TEX2/CLAMP per context, TEXA; CT32, CT24, CT16/16S, T8, T4, T8H,
    T4HL, T4HH; CLUT loads by rt_gif's `kClutLoad` (CLD rule of `GSState.cpp:3079-3096`), CSM1
    (index bits 3/4 swapped for 256 entries) and CSM2, CT32 and CT16/16S CLUTs, CSA; the four
    wrap modes; nearest, or bilinear when TEX1.MMAG; TFX modulate, decal, highlight,
    highlight2 with TCC.
  - The pixel pipeline in `GSDrawScanline`'s order: fog (`(F*C + (256-F)*FOGCOL) >> 8`,
    `GSDrawScanline.cpp:1806-1836`), alpha test with AFAIL (`:769-834`), depth test GEQUAL /
    GREATER on Z32/24/16/16S with ZMSK and no Z write without ZTE (`:1120-1121`,
    `GSRendererSW.cpp:978`), destination alpha test (DATE/DATM), blending `((A-B)*C>>7)+D` with
    PABE, COLCLAMP, FBA; scissor, FBMSK (32-bit modes, and CT16 by the packed mask).
  - IMAGE host->local transfers for CT32, CT24, CT16/16S, T8 and T4, continuing across tags;
    local->local (TRXDIR 2) through a temporary. The 32-bit modes (CT32, Z32) store each word
    through the swizzle tables with the row base computed once per row instead of one
    `write_pixel` per pixel (the movie's frame uploads; test `image_ct32_fast_path`).
  - `read_frame(line_double)`: the PCRTC output of circuit 1 and circuit 2 from DISPFB (FBP,
    FBW, PSM, DBX, DBY) and DISPLAY (DX, DY, DW, DH, MAGH, MAGV); with both enabled, circuit 1
    merged over circuit 2 or BGCOLOR (SLBG) by ALP (MMOD) or its pixel alpha; field mode
    (SMODE2 INT and FFMD) read at half height (`GSState.cpp:9572-9573`), line-doubled on
    request. RGBA8, alpha 0xff; CT16 expands 5 to 8 bits by bit replication.
  - Threads: the guest thread decodes the registers and queues each primitive with its decoded
    state (`Draw`, `Tex`, a snapshot of the CLUT buffer when the texture is indexed); batches of
    up to 1,024 primitives are drawn by `set_threads(n)` band workers (default `RT_GS_THREADS`,
    else the hardware concurrency capped at 8), each worker the rows `(y >> 3) % n == band`, in
    primitive order, while the guest thread queues the next batch. The result is the same as
    drawing every primitive at its kick (`set_threads(1)`, which does exactly that) because a
    batch only holds primitives whose pixels in different rows share no written byte: frame and
    Z writes of one layout (base, width, swizzle) or page-disjoint layouts, no texture page that
    the batch writes, and no written row past its buffer's width (it would alias a row further
    down). `submit()` checks this on conservative page ranges and otherwise starts a new batch;
    a primitive that reads its own frame or Z pages, or could alias rows, is drawn alone on the
    guest thread after the queue drains (`serial_prims()`). IMAGE transfers, TRXDIR 2, the
    readback and the accessors wait for the queue; a CLUT load waits only when a queued
    primitive may write its pages. `threads_identical` checks the rule against single-thread
    drawing on random scenes; with the rule disabled it fails.
  - `unsupported()` counts what it saw but does not do (lines, AA1, frame modes other than
    CT32/24/16/16S, texture modes without a texel path, TRXDIR 1, transfer modes);
    `stats()` counts primitives by feature and the rasteriser's wall time.

## 2. Build

From the runtime's top level (it is `add_subdirectory(limbs/gs)` there); it needs nothing outside
this repository. `-DRT_GS_PIN_DIR=<an ARMSX2 checkout>` adds the comparison test above; without it
that test reports "skipped".

## 3. What is not done (counted in `unsupported()` where it can be seen)

Lines; AA1; mipmapping (LOD, MIPTBP; level 0 only) and MMIN (the filter follows MMAG);
dithering (DTHE); SCANMSK; frame modes other than CT32/24/16/16S (Z formats as a frame);
local->host transfers and TRXPOS.DIR; the interlace field offset; frame pacing and
presentation (done by `runtime/render/`). Rounding of the interpolated attributes (doubles,
truncated) differs from the reference emulator's fixed-point walk, so pixel-exact agreement with
its GSRendererSW is not verified [?].

## 4. Tests (`tests/test_gs.cpp`, ctest `rt_gs.*`)

All streams are synthetic, built in the test and fed through a real `GifUnit` and
`GsPrivRegs`. Expected frames come from an independent rectangle painter in the test and are
compared by FNV-1a 64 hash; `scene_golden` alone pins a recorded hash (a triangle fan the
painter cannot express).

| Test | What it checks |
|---|---|
| `swizzle_layout` | addresses against the CT32 and CT16 page and block layouts; round trips |
| `clear_and_sprites` | clear, sprites, scissor clipping, frame hash, pixel count, PMODE via `GsPrivRegs` |
| `triangle_fill` | top-left rule edges, XYZ3 not kicking, a strip quad covering 256 pixels exactly once |
| `image_upload_ct32` | IMAGE upload split across two tags, frame hash |
| `image_upload_small_modes` | CT24 (top byte kept), T4 nibble order, T8, TRXDIR 2 counted |
| `image_ct32_fast_path` | CT32/Z32 uploads at offsets (one wrapping at x = 2048), uneven chunks, words past the end, against `pixel_address` over all of VRAM |
| `frame_ct16` | CT16 frame drawing and readback, the A bit |
| `frame_mask_and_scissor` | FBMSK, a scissor window, XYOFFSET |
| `scene_golden` | a recorded hash of a mixed scene |
| `texture_ct32_tfx` | CT32 texture, DECAL and MODULATE, texel alpha kept |
| `texture_clut` | CLUT8 CSM1 layout (bits 3/4), CLUT4 with CSA, CT16 CLUT with TEXA and AEM, blending, REPEAT |
| `pipeline_tests` | Z GEQUAL/GREATER, ZMSK, alpha test KEEP/FB_ONLY, FBA and DATE, PABE, Gouraud, fog, TRXDIR 2 |
| `texture_bilinear` | TEX1.MMAG bilinear at and between texel centres |
| `crtc_merge_field` | both circuits merged by ALP and over BGCOLOR, field mode half height and line doubling |
| `multipass_z_equal` | a Gouraud, Z triangle redrawn in another kick order passes ZTST GEQUAL on every pixel |
| `swizzle_tables_match_pin` | our `swz::table_address` equals the reference emulator's `PixelAddress*` for every mode (only with `RT_GS_PIN_DIR`; a corner exhaustively, 200,000 random bases, widths and positions each) |
| `triangle_span_matches_edges` | the per-row span solver covers exactly the pixels a direct top-left edge evaluation covers (60 random sub-pixel triangles, both windings, scissored) |
| `threads_identical` | 12 random scenes (render to texture, CLUT loads and uploads between primitives, CT16 and CT32 frames, Z, scissors past the width) give the same local memory, pixel and primitive counts with 1, 3 and 8 threads |
