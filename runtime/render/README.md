<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_render: our own renderer for TTT

Our own GS renderer: it draws the game's GIF stream on the GPU (Metal on macOS, Direct3D 11 on
Windows) and is the only renderer of the releases. It replaced, in stages, a build that drew with
the GS of a reference emulator (ARMSX2, "the pin"; still selectable in a development build that
needs an external ARMSX2 checkout, see `runtime/limbs/gs-pin/README.md`). The stage names R1 (the
core), R2 (2D scenes), R3 (movies), R4 (the fight), R6/R6b (scaled output), R7/R7b (D3D11) mark
where a feature came in. Evidence tags: [V] verified, [I] inference, [T] training knowledge, [?]
unknown.

## 1. Targets

| Target | Platforms | What |
|---|---|---|
| `rt_render` | all (it needs `rt_gs_mem`) | `include/rt_render/render.h` (`Renderer`, an `rt::gif::GsSink`), `include/rt_render/frontend.h` (`PacketFrontEnd`), `src/core.cpp`, `src/frontend.cpp`, the movies' fields `src/movie.h`/`movie.cpp` (R3), the replacement pack `src/asset_pack.{h,cpp}` (R2; zstd when the system has it), the backend boundary `src/backend.h` with the null backend `src/backend_null.cpp`; the Metal backend `src/backend_metal.mm` with `RT_RENDER_METAL` (default on Apple); R7: the D3D11 backend `src/backend_d3d11.cpp` and its HLSL `src/backend_d3d11_hlsl.h` with `RT_RENDER_D3D11` (default on Windows); R7b: the queued backend `src/backend_queue.cpp` (any backend's calls on a render thread; D3D11's always) |
| `rt_render_tests` | all (GPU cases run on Metal or D3D11, `skip` without a device) | ctest `rt_render.*`, synthetic streams only (section 5) |
| `rt-render-replay` | all (`--backend gpu` the platform's, `metal`, `d3d11`, `null`) | the offline check of an `rt-boot --gs soft --n12a-capture` capture against SoftGs (section 4) |
| `runtime/render/tools/frames_compare.py` | all | the in-game check: two `rt-boot --frames` folders compared pixel by pixel (section 4) |

`rt_gs_mem` (`runtime/limbs/gs/include/rt_gs/local_memory.h`) is the shadow memory: SoftGs's
local memory, transfers, CLUT loads and texel decoding moved into a library both use.

## 2. What it does

- **Input.** GIF packets per path through the packet front end (`PacketFrontEnd`: rt_gif's
  `GifTag::parse` and `expand_packed`, the Q latch, PRE, A+D, REGLIST, IMAGE and the CLUT-load
  flag by CLD with CBP0/CBP1, exactly as rt_gif's decoder; test `frontend_matches_rt_gif`), or
  decoded writes (`gs_write`, `gs_image`, `gs_priv_write`; the offline tool). Arbitration, PATH3
  masking and SIGNAL/FINISH/LABEL stay in rt_gif on the guest side.
- **Registers and kicks** as SoftGs: both contexts, PRMODECONT/PRMODE, XYOFFSET, the vertex queue
  (XYZ2/XYZF2 draw, XYZ3/XYZF3 do not, PRIM restarts), strips and fans. R4: a triangle with the
  last one's PRIM attributes and no state register, transfer, marker or VBLANK since takes the last
  one's set-up (targets, texture, pixel state) again (`Stats::setup_reused`).
- **Native producers (R2).** A marker write (register 0x7e) calls the marker
  handler (`set_marker_handler`) in stream order with the GS state the stream left. The handler
  (rt-boot's `render_tap.h`) draws through:
  - `draw_skinned`: a run of a fighter's triangles (`--native-chars`, `rt_native/chars_gpu.h`)
    from the list's static arrays, the batch's bones and its pass constants. The Metal vertex stage
    `vs_skin` runs the skinning of `native_draw_metal.mm`'s `vs_gpu` (the three VU0 programs'
    ports) for the three vertices of its triangle, takes the GS's packet values from it (X, Y, Z
    after FTOI4, RGBAQ, S/T/Q) and builds SoftGs's triangle record, passed flat to the fragment
    stage: the fighters are shaded exactly as the same triangles sent as packets (test
    `metal_skinned_matches_packets`). Above scale 1 the edges take the positions before FTOI4.
  - `draw_sprites`: the HUD's sprites (`--native-hud`; TTT's character select timer is one) through
    the sprite path, as their packets would be drawn. R4: a sprite marked as a glyph of the HUD's
    text (the 1024x240 font sheet at the top of the T4HL UI page) is drawn from our font source when
    `Options::hud_font` asks (rt-boot `--hud-font bitmap|sdf`, `--hud-font-dir`; the pin drawer's
    rule from `native_hud_metal.mm`): the shape from `font.png` or the SDF atlas, the colours from
    the live texels of the draw's palette by class (`hudfont_class.png`), the bitmap's own colours
    where the CLUT is the sheet's own (`hudfont_palette.txt`), `font_map.png` recolouring. The images
    are read with ImageIO (`Backend::decode_image`).
  - `packets(3, ...)`: a stage stream's PATH1 packets (`--native-stage` workers), as the pin's
    handler hands them to its parser. The streams of `--native-stage-gpu` are not drawn (R4).
- **Shadow memory.** Every transfer goes to `rt_gs_mem` (host-to-local, local-to-local); TEX0/TEX2
  CLUT loads read it; each transfer stamps the 8 KiB pages it may write. Nothing is rendered into
  it. R4: a piece of an upload's data that changes a byte stamps the pages again (a texture decoded
  between TRXDIR and the data is not kept), and an upload that wrote only the bytes memory held
  gives the pages their stamps back (`LocalMemory::Stats::unchanged`; TTT uploads each fighter's
  textures again for every pass); 16-, 8- and 4-bit uploads are stored through the swizzle tables
  a row at a time (as CT32's); a CLUT load from pages not written since the same load is replayed
  from its copy; a CLUT load ends a batch only when the buffer's contents change.
- **Targets.** A table of logical targets keyed by (FBP, FBW, layout family: CT24 = CT32, Z24 =
  Z32), each a GPU texture at the output scale (`scale_x`, `scale_y` independent): RGBA8Uint for
  colour (CT16/16S stored expanded), R32Uint for depth (the integer Z). A target is created from
  the shadow memory's pixels, grows by whole pages up to the next target in memory, and is
  aliased by page rows (a FRAME at FBP 0x46 draws into FB0 at row 224). R4: a target growing over
  a target of the same buffer (same layout and width, on a page row) takes its picture; a frame
  and its Z buffer each cover the rows their draws reach and only their textures are made one size
  (a render pass's attachments); an upload in another layout past the rows draws have reached
  shrinks the target's extent instead of dropping it (TTT's Z buffer used to grow to its frame's
  512 rows, over the textures uploaded after it, and lose its contents to them every VBLANK). An upload over a target
  updates it (same layout) or drops it (another layout); the H formats (TTT's UI page in FB0's top
  byte) touch neither, as CT24 draws never read or write that byte.
- **Textures.** From the shadow memory: the rectangle the wrap modes can reach, decoded once into
  an index texture (R8Uint: T8, T4, T8H, T4HL, T4HH) or a raw colour texture (R32Uint: CT32,
  CT24, CT16, CT16S), cached by (TBP, TBW, PSM, rectangle) and invalidated by the page stamps; the
  palette is resolved per draw (CSM1/CSM2 already in the CLUT buffer, CSA, CT32 or CT16 with TEXA)
  and passed with the draw. R2: a written page is checked against what the entry was decoded from
  (TTT uploads a fighter's textures again for every pass): the same bytes decode nothing
  (`tex_same`); a window of 64K texels or more (TTT's 1024x1024 2D windows) keeps a hash per page
  tile and decodes again only the tiles whose bytes changed (`tex_tile_updates`). A texture inside
  a target samples the target (TTT's shadow texture 0x1ca, the fighter material that samples
  FB0), through a copy when the draw writes the same target: R4, a copy of only the rectangle the
  wrap modes reach, and above 1x one copy a VBLANK (each copy ends the render pass).
- **Replacements by asset (R2).** `Options::asset_dir` (rt-boot
  `--gs-asset-textures`): the pack's `f<file>-<offset>-c<file>-<offset>[-r...]` images
  (`.zst`; `asset_pack.h`). An upload noted from a file asset (rt-boot's `asset_track.h`) with an
  image in the pack, or a palette pairing one, is remembered with its texels' hash and checked
  again when a page under it is written. A draw's texture window lists the images of its assets
  (origin by whole pages from TBP0, as the pin's asset map finds them; the palette asset at CBP,
  still as uploaded); each primitive samples the image whose rectangle holds the centre of its
  texel rectangle, mapped into that rectangle with the draw's filter (the hardware's bilinear, or
  nearest), texels outside it native. Nothing is composed into pages. Images are decoded on worker
  threads; the 2D images (`kinds.tsv`; by file and offset, the order the game first draws them in) are decoded in the
  background from `open()` on (`asset_prefetch_mb`, default 1536 MB of RGBA8, held as GPU textures
  until drawn; below the game's threads, on all workers but one), so a picture drawn once and kept
  (the VS portraits) is ready at its first draw, during the boot, the title movie or an online
  match's lobby; a 2D image still being decoded is waited for within `asset_wait_ms` per VBLANK
  (default 20; rt-boot: 0 online), others are drawn native until ready
  (`RT_RENDER_2DLOG=FILE`: each 2D image's first request, ready or not); uploads to the
  GPU are budgeted per VBLANK (`asset_upload_bytes`). Up to 8 images per draw batch
  (`kMaxReps`); a fighter's run takes the image at the centre of its texture's reach. The pin's
  by-colour palette fallback (`palettes.tsv`) and the hash-named pack (`--gs-textures`) are not
  used. R4: the same asset noted again at the same place keeps its record (no new candidate
  lists); an asset whose pages were not written since it was last valid is valid without a hash.
- **The pixel pipeline** (`backend_metal.mm`): one fragment shader with programmable blending
  (Apple GPUs order attachment reads and writes per pixel), SoftGs's order and arithmetic: the
  texture (wrap, nearest or bilinear after the palette, or a replacement image), TFX/TCC, fog, the
  alpha test with KEEP/FB_ONLY/ZB_ONLY/RGB_ONLY, the depth test against the Z attachment, the
  blend `((A - B) * C >> 7) + D`, COLCLAMP, FBA, FBMSK, CT16 packing. Triangle attributes are
  SoftGs's: per triangle a record (`TriRec`, read by `[[primitive_id]]`, or flat from `vs_skin`)
  and per pixel the barycentric numerators in 64-bit integers from the pixel's GS position, so
  colour, Z, fog and UV are exact rationals (S/T/Q in float); sprites compute their texture
  coordinate with SoftGs's per-pixel float expression. Hardware rasterisation at the pixel centres
  with the top-left rule covers the same pixels as SoftGs at 1x. The per-frame vertex arena comes
  from a pool of buffers returned when their command buffer finishes. R2: each draw state (its
  flags, texture kind, TFX, the tests, the blend selectors) gets a variant of the shader specialised
  by Metal function constants, compiled asynchronously (the generic shader draws until it is ready;
  `RT_RENDER_GENERIC=1` keeps it); sprites skip the 64-bit barycentrics; draws without Z use a
  memoryless depth attachment.
- **Above scale 1 (R4).** Exactness is SoftGs's at 1x only; above it the shader takes the cheaper
  forms: the attributes (colour, Z, fog, S/T/Q) interpolated by the hardware from per-vertex values
  (`FastVtx`, `vs_fast`/`vs_skin_fast`, `fs_fast`) instead of SoftGs's barycentrics from a triangle
  record; an indexed texture (at most 512x512, not a REGION_REPEAT other than a 2^k block) sampled
  from its colours under the draw's palette (RGBA8 made on first use per palette, `DrawU::kRgba`)
  with the hardware's filter; a render target used as a texture read at the pixel under the
  coordinate. The depth test runs before the texture at every scale (GSDrawScanline's order); the
  glyph and replacement paths are only in the shader variants that use them (`kFont`, `kRep`); the
  encoder sends only the state that changed.
- **Above scale 1 (R6).** A GS position x maps to x * scale (GS pixel i covers [i, i + 1) of the
  picture, as the presenter shows it); R4's x + 0.5 left the first 3 columns and rows of every
  target at 5.625 undrawn (the frame's left and top edges showed old pixels, and the shadow
  target's edge, which the stage's shadow receivers clamp to, gave hatched stage shadows). The
  attributes (Z, fog, S/T/Q) of a primitive are moved by half a GS pixel so they are still taken
  where the GS samples them (`emit_fast`); the skinned fighters take them at the pixel centre.
  An FST sprite's texture coordinates are then held inside its own texel rectangle (`FastVtx`
  `clamp_u`/`clamp_v`, `fast_attrs`): the shift put the output pixels in the left and top half of
  its first GS column and row half a texel before its first texel, which the GS never samples
  there; with REPEAT at U 0 that was the far edge of the page (TTT's font sheet: a vertical line
  of the page's last column beside C, O, 0 and ! in the menus, LOADING and the HUD), elsewhere a
  sliver of the neighbouring cell or tile (bar caps, portrait frames).
  An opaque draw (no blend, no alpha test that can fail, no FBMSK, no depth test) reads no
  attachment (`fs_fast_op`); a draw that clears a whole target is not drawn but becomes the
  load action of the target's next pass; indexed windows of 64K texels or more (page tiles, up to
  512x512) are sampled from their colours too (`kRgba`), their indices refreshed with the tiles.
  `RT_RENDER_CLASS=1` prints the pixels drawn per class of draw state every 100 frames.
- **Above scale 1 (R6b).** The pipelines above scale 1 come from a second copy of the shader
  library compiled with fast math (`set_fast_scaled`; scale 1 keeps the exact library): IEEE
  division and rounding were a third of the fight's GPU time at 5.625. In that library a pixel of a
  CT24 target that the blend leaves as it was (C = As at 0, D = Cd) and that writes no Z is
  discarded (`RT_RENDER_NO_NOOP=1` keeps it). `Options::exact_scaled` (rt-boot `--render-exact`,
  `RT_RENDER_EXACT_SCALED=1`) keeps R6's path. Hardware depth and hardware blending were built and
  measured and did not pay on Apple's GPU.
- **D3D11 (R7; `src/backend_d3d11.cpp`).** The same pipeline in HLSL (Shader Model 5.0,
  compiled at run time by the OS's `D3DCompiler_47`; variants by preprocessor macros on worker
  threads, the generic shader until they are ready; bytecode cached in
  `%LOCALAPPDATA%\rt-render\d3d11` or `RT_RENDER_SHADER_CACHE`). D3D11 has no framebuffer fetch,
  so the pipeline's end is the hardware's: colour targets are RGBA8 UNORM render targets (sampled
  through an RGBA8 UINT view, the same bytes as Metal's), the blend is fixed-function with
  dual-source blending (the shader gives Cs's share of `((A - B) * C >> 7) + D`, exact where Cd's
  coefficient is 0 or 1, and C / 128 as the second source's alpha; the hardware adds Cd's share,
  rounded where the GS floors; Cd C with C above 0x80 takes Cd as the first source's factor),
  Z is a D32_FLOAT depth buffer holding z * 2^-32 (exact for Z16 and
  Z24) written with SV_Depth and tested by the hardware, depth uploads and copies are passes that
  write SV_Depth. AFAIL is two passes (the passing pixels with the state's writes, then the failing
  ones with AFAIL's); on a CT24 target with no blend or (Cs - Cd) As + Cd the first pass also
  records the last passing primitive per pixel (an R32_UINT order buffer as a second target, written
  only where the depth test passed, numbered per draw, so never cleared per draw; the pass blends
  without a second source, the factor in the colour's alpha, which a CT24 target does not keep)
  and the second does not draw a failing pixel under a later passing one: the GS's primitive order
  where it shows (the stage backdrops, the fighters' alpha-tested edges). The passing pixels of an
  alpha test GEQUAL 0x80 under (Cs - Cd) As + Cd all have As of 0x80 or more: that pass subtracts
  Cd (As - 1), the GS's 2 Cs - Cd at As 0xff. At 1x SoftGs's barycentric numerators are exact in doubles (`D3D11_FEATURE_DOUBLES`,
  no division: a float quotient corrected; Metal uses 64-bit integers), as are sprites' FST
  coordinates; above 1x the R4 float forms. The fixed-function blend is the only deliberate
  difference from Metal at 1x. Present: a flip-model DXGI swap chain on rt-boot's HWND (tearing
  when unpaced), the 4:3 picture as on Metal; images (the pack's, the HUD font's PNGs) decoded with
  WIC. `RT_RENDER_D3D11_DEBUG=1` (the debug layer's messages to stderr), `RT_RENDER_D3D11_WARP=1`,
  `RT_RENDER_D3D11_NO_EXACT=1`, `RT_RENDER_D3D11_NO_ORDER=1`, `RT_RENDER_D3D11_TRACE=1` (every
  draw), `RT_RENDER_D3D11_DEFINE=NAME` (a macro for shader debugging).
- **D3D11, R7b.** The backend's calls run on a render thread of their own (`src/backend_queue.cpp`,
  `make_queued_backend`; `Options::queued` queues any backend, `RT_RENDER_D3D11_SYNC=1` calls the
  context on the GS thread as R7 did): the GS thread records each call into a batch (the draw's
  vertices, palette and the fighter batch's bones copied once into the batch's bytes, a fighter
  list's static arrays copied once per list), the batch is handed over at each present (at most two
  wait: the GS thread runs at most two frames ahead) and a render thread executes the batches in
  order; texture ids are the queue's, mapped to the backend's on the render thread; a read waits
  until everything recorded is executed. A draw's vertex or primitive vector changes hands with a
  plain swap; a command slot keeps at most 64 KiB of each for its next use (reserving every slot
  to the caller's largest capacity cost tens of GB of commit, then `std::bad_alloc` on the GS
  thread). When the caller's primitive
  vector is full (`Backend::grow_raw`), its primitives move into a larger vector of the next 16
  unused slots of the batch, or, past 64 KiB, of a pool of at most 64 vectors and 64 MiB that the
  executed big draws leave (the largest kept), so a batch no longer grows by doubling from a small
  vector each time (`RT_RENDER_PASSLOG` prints its counts). The driver's share of the GS thread (a sixth of a fight
  VBLANK on an RX 580 PC) moved to the render thread. Above scale 1 the vertex and pixel
  shaders of the scaled path are compiled without `D3DCOMPILE_IEEE_STRICTNESS`, with the no-op
  discard (`NOOP`: a CT24 pixel whose blend is `(A - B) As + Cd` at As 0 and that writes no Z;
  `RT_RENDER_NO_NOOP=1` keeps it) and with hardware depth (`HWZ`: no SV_Depth, the vertex stage puts
  Z, clamped at ZMAX, in the position, so the hardware tests depth before shading;
  `RT_RENDER_D3D11_NO_HWZ=1` keeps SV_Depth); AFAIL's two passes there go without the order buffer,
  the failing pixels first and the passing ones over them (its two target switches per draw were
  most of the RX 580's time at 3.214; `RT_RENDER_D3D11_SCALED_ORDER=1` keeps it). Scale 1 and
  `--render-exact` keep R7's strict shaders, SV_Depth and the order buffer. An "over" draw
  (`(Cs - Cd) As + Cd` whose passing pixels have As of 0x80 or more, or FIX above 0x80) whose source
  alpha can pass 0x80 (its vertices' alphas, the indexed texture's palette; or FIX) is blended in the
  shader from a copy of the target (`dcopy`, t15), the hardware's Cd share made 0 (one blend state
  cannot give Cs C / 128 - Cd (C / 128 - 1) and Cs C / 128 + Cd (1 - C / 128), and the hardware clamps
  Cs C / 128 above 255 before a subtraction: stage 5's sky and hit sparks). At 1x such a draw is drawn
  in the GS's order, a triangle at a time with its passes, each after a copy of the triangle's
  rectangle (no order buffer: its passing pixels' 2 Cs - Cd depend on what earlier triangles left),
  every pixel from the copy; above 1x one copy of the draw's rectangle before each pass, the
  pixels with C up to 0x80 blended by the hardware (Cs C / 128 + Cd (1 - C / 128)) and the others from
  the copy (`RT_RENDER_D3D11_NO_OVERCOPY=1`: R7's drawing). `RT_RENDER_PASSLOG=1` counts these copies.
- **D3D11, the draw cost.** Three
  changes, each with the same calls' result: (1) `draw()` records its context calls (targets,
  views, shaders, states, clears, copies, draws) and writes vertices and constants straight into the
  arena and a 4 MiB constant ring (D3D11.1 constant-buffer offsets, `VSSetConstantBuffers1` /
  `PSSetConstantBuffers1`), both mapped `NO_OVERWRITE` once per chunk of up to 1,024 draws; the chunk
  is flushed (unmapped, then the calls made in order) at every other entry point. Without the
  device's `ConstantBufferOffsetting` and NO_OVERWRITE maps of dynamic buffers each constant slot is
  written with `Map(DISCARD)` at its turn, as before (`RT_RENDER_D3D11_NO_RING=1`; `RT_RENDER_D3D11_NO_RECORD=1`:
  a chunk per draw). (2) Above scale 1 an AFAIL draw that would use the order buffer goes without it
  when no hardware sample lies in two of its triangles (an exact test on the positions snapped to
  1/256 pixel, at most 256 triangles; `RT_RENDER_D3D11_ALWAYS_ORDER=1`): its first pass is the ordered
  one without the second target, its second without the buffer's test. (3) The queue
  (`backend_queue.cpp`) draws raw-primitive draws (above scale 1) of one state as one draw when no draw
  in between meets them (boxes of their vertices, a GS pixel wider; nothing across another command or a
  draw into another target; alpha-tested ones also apart from their group's; not the "over" blends,
  possible clears or a target sampled by its own draw; `RT_RENDER_NO_MERGE=1`). `RT_RENDER_PASSLOG=1`
  also prints the render thread's time per command kind, the merges, the record and flush times.
- **The GS thread, R7b (all backends).** The packet front end hands a PACKED tag's whole loops to
  the renderer when its descriptors are only vertex registers (`PackedVertexSink`; the same writes,
  without a call per register; `RT_RENDER_NO_BULK=1` keeps the per-register path); a texture
  window's candidate list is kept for a strip's triangles, the pack's names are looked up by the
  assets' numbers, and a texture asset index by format spares a scan of every asset; `hash_bytes`
  runs four lanes; a CLUT memo hit compares and copies only the entries it writes; a triangle that
  reuses the pending batch's own set-up skips the header copy and comparison; above 1x with the
  queue, primitives are recorded as the GS gave them (`RawPrim`) and made into vertices on the render
  thread (`RT_RENDER_NO_RAW=1`: on the GS thread). rt-boot's stage workers' packet buffers are
  handed back by the GS thread and reused (`rt::gs::qword_pool`).
- **The presenter.** The display registers (PMODE, SMODE2, DISPFB, DISPLAY): where the game shows
  its 224-line filtered copy (FBP 0x8c, `Options::copy_fbp`), the 448-line frame FB0 is shown
  progressively, and draws into 0x8c are not made at all; otherwise the
  displayed buffer's target, in field mode at half height line-doubled. Both read circuits on the
  same buffer (TTT's PMODE 0x7f67) are one picture.
- **Movies (R3, `src/movie.h`).** TTT uploads each decoded movie frame whole (640x448 CT32 at TBP
  0x2300) and draws its even lines into FB0 rows 0-223 and its odd lines into rows 224-447 with one
  DECAL sprite per VBLANK (V step 2); the display reads one half by field. `MovieFields` recognises
  that sprite, keeps a copy of the progressive frame it samples for the half it filled, and the
  presenter shows that frame whenever the display reads the half: one picture per movie frame,
  scaled once (bilinear) to the output, the same on both VBLANKs (no jitter, no deinterlacer). Any
  other draw into the half, an upload over it or the target's end drops the record, and the field
  is shown as above. `read_frame` returns a movie frame as presented, at the target scale
  (`Backend::read_picture`). The picture is the largest 4:3 rectangle of
  the drawable; `auto_scale` gives the target scale that maps it 1:1 (rt-boot `--gs-scale auto`).
  R2: `set_present_hook` reports each presented frame and its command buffer's GPU end (rt-boot's
  frame records: `--pace display`, the latency probe).
- **Refusals.** GS state outside the supported subset is not drawn and is counted
  per scene key with the reason (`print_stats`: `render refusal scene 0x... REASON N`): points,
  lines, DATE, dithering, SCANMSK, a frame PSM without a colour path, mipmaps (MXL > 0), a texture
  PSM without a path, a texture inside a target in another layout, a texture in the display copy,
  a Z buffer at another offset than its frame, local-to-host transfers, a marker without a handler
  (`native_marker`), a skinned run whose PRIM is not a triangle (`skin_prim`), two different
  pictures for the merge circuit (a circuit whose DISPFB.FBW is 0 or whose display area is one
  pixel adds nothing and is not counted: TTT's first VBLANKs).

## 3. rt-boot `--render pin|native|auto`

`runtime/host/tools/render_tap.h`: with `--gs metal`, rt_render is a consumer of the pin's
GS-thread ring (`rt::gs::RingTap`, `PinGsHw::set_tap`): every GIF packet, privileged write,
VBLANK and asset note reaches the Renderer on the GS thread, in ring order; the native producers'
batches, HUD sprites and stage streams reach the tap as they are queued (`tap_native`, `tap_hud`,
`tap_stage`) and are drawn at their markers.

R7: on Windows the same with `--gs d3d11` (or `hw`): the default Windows build has no pin either
(`runtime/limbs/gs-pin/src/gs_hw_present_win.cpp`), rt_render presents through its own swap chain
on the SDL window's HWND (`RT_BOOT_FULLSCREEN` as on macOS); `--pace display` stays Metal's
(Windows paces with the default pacer and the swap chain's vsync).

R6: the default build has no pin (the GS-thread host alone, `runtime/limbs/gs-pin/README.md`), so
`native` is its default and `pin` and `auto` are refused there. R6b: rt_render holds the paced 60
VBLANK/s at 5.625 in the fight, so the reference build (`-DRT_GS_PIN_METAL=ON`, the player's build
with the fallback) defaults to `native` too (R6: `auto` with the fight on the pin); `auto` and
`pin` stay selectable there, and `auto`'s default list now holds the fight (`--render-scenes
nofight` leaves it to the pin). `auto` runs both renderers on the GS thread (the hidden one draws
too), which costs the fight its 60 at 5.625. In `native`
the pin-only flags are said once
and dropped: `--native-stage-gpu` (the stage's worker packets are drawn instead), `--hud-squeeze`,
`--gs-textures`, `--gs-dump-textures`, the pin's hardware fixes (`--gs-hpo`, `--gs-round-sprite`,
`--gs-native-scaling`, `--gs-filter`, `--gs-no-align-sprite`, `--gs-estimate-region`,
`--gs-textures-sync`) and `--gs-profile`. `--native-chars`, `--native-stage`, `--native-vu1x`,
`--native-hud`, `--hud-font`, `--gs-asset-textures`, `--pace`, `--gs-scale` (and `auto`) and
`--gs-display-fbp` are rt_render's or the host's and behave as before.

- `pin`: unchanged; rt_render is not created (reference build).
- `native` (the default): rt_render presents every VBLANK (in a window in the SDL view's CAMetalLayer;
  `--frames` reads its picture). R2: the pin takes nothing from the ring (`HwOptions::pin_off`:
  no parse, no draw, no present, its packs not loaded), so the GS thread's time is rt_render's;
  the present hooks follow rt_render's drawables (`HwOptions::present_hooks`), so `--pace display`
  (the default in a paced window), `--present-log`, `--gs-drawables`, `--gs-queue` and the latency
  probe work as with the pin; `--gs-asset-textures` is rt_render's (section 2).
- `auto` (reference build): the pin presents in the window as with `pin`, rt_render on a
  layer of its own stacked over it, shown for the VBLANKs whose scene key is on `--render-scenes`
  and hidden otherwise. The default list (`kRenderAutoScenes`) holds the scenes R1 and R2 passed
  on replay 184306 and R3's movies: the boot logos (0x0200, 0x0300, 0x0500), the loads (0x0001,
  0x0a01, 0x0003, 0x0004, 0x0005, 0x0205, 0x0305, 0x0104), the main menu (0x0103, 0x0303, 0x0403),
  the character select (0x0405, 0x0505), the VS screen (0x0304, 0x0404) and 0x10000, which stands
  for every movie key (0x5f34c0 neither 1 nor the 0 it holds before the game sets it; the title
  movie is 0x10202), and R4's fight (`kRenderFightScenes`: the stage load and fight intro 0x0204,
  0x0604, 0x0704, the fight 0x0804, its round and match end 0x0904), which R6 left to the pin and
  R6b put back (rt-boot adds it unless `--render-scenes nofight`).
  While rt_render presents, the pin (hidden) draws at scale 1 and its own native drawers consume
  their markers without drawing (`PinGsHw::set_native_skip`); its scale is restored when it
  presents again. `--pace display` needs `pin` or `native`.

The key is the census's (0x5f2420's scene id | substate << 8, 0x10000 while a movie plays), sent
on the ring when it changes. `--gs-scale F` sets both scales to F; `--gs-scale auto` maps the 4:3
picture 1:1 onto the window's drawable and follows resizes. rt-boot prints `render ...` and
`render-tap ...` counters at the end.

## 4. Checks

```sh
# offline, one captured VBLANK against SoftGs (writes soft.png, render.png, diff.png)
rt-boot ... --gs soft --vsyncs 602 --replay input-184306.txt --n12a-capture CAP@600
rt-render-replay CAP OUT [--scale S] [--upto N --pixel X,Y] [--repeat N]
# in the game: the same replay twice, frames compared
rt-boot ... --gs metal --gs-offscreen --unpaced --gs-display-fbp 0x8c:0 --render pin    --frames REF ...
rt-boot ... --gs metal --gs-offscreen --unpaced --gs-display-fbp 0x8c:0 --render native --frames NAT ...
python3 -I runtime/render/tools/frames_compare.py REF NAT --ranges 15-175,411-731
```

`--upto N` replays only the first N records and `--pixel X,Y` prints both pictures there: a
bisection of a difference. `--repeat N` (R4) replays the records N times more on the warm renderer
and prints the CPU and wall time a VBLANK takes (`RT_RENDER_PASSLOG=1`: render passes and what
ended them). `RT_RENDER_TEXLOG=FILE` writes one line per texture decode; `RT_RENDER_DRAWLOG=FILE@V`
every draw of VBLANK V (in the game and offline, to compare the two; with `RT_RENDER_DRAWLOG_IDS=1` also each
draw's texture ids, palette hash and vertex box); `RT_RENDER_FBLOG=1` the
feedback copies; `RT_RENDER_TEXFRESH=1` keeps no texture past a VBLANK and `RT_RENDER_GIFDECODE=1`
(rt-boot) decodes the ring's packets with an rt_gif GifUnit instead of the front end (both for
bisecting).

## 5. Tests (`tests/test_render.cpp`)

`frontend_matches_rt_gif` and `frontend_split_spans` (the front end against rt_gif's decoder, whole
and in random pieces), `null_counts_and_drops_copy`, `refusals_by_scene`, `targets_and_feedback`,
`texture_cache_stamps`, `markers_and_sprites`, `texture_tiles` (the CPU half on the null backend),
`movie_fields_recorded` (the movie sprites recorded, the fallback after another draw),
`metal_movie_frame` (a 128x64 movie through SoftGs and rt_render: both fields read back as the
progressive frame, exact at 1x and identical at 2.5), `metal_feedback_region` (R4: sprites that sample
FB0 inside a region clamp and draw into it, each reading what the one before drew: exact at 1x, one
shared copy above 1x), `metal_matches_softgs` (a scene with a T8
texture and CT32 CLUT, bilinear blended sprites, Gouraud strips with fog and a Z test, an
alpha-tested UV strip and a CT16S target read back as a texture, through a real GifUnit into
SoftGs and through the front end into rt_render: at least 99.9% within 8 and exact),
`metal_scaled_frame` (2x), `metal_queued_matches_direct` (R7b: the test scene through the queued backend
and directly, equal pictures at 1x and 2.5) and, where `rt_native` is built, `metal_skinned_matches_packets` (a
skinned run against the same triangles as packets made by `rt_native::skin_gpu_vertex`: equal
pictures).

## 6. Not yet

The movie frame taken from the IPU's output instead of the shadow memory (R3 decodes TBP 0x2300's
1024x1024 rectangle once per movie frame, about 2.3 ms); the GPU stage path's streams
(`--native-stage-gpu`: drawn by the pin only; rt_render counts them as `stage_gpu`); the HUD's
anchors (`--hud-squeeze`) for 16:9; the scenes not in the replays (R5); on D3D11 the early depth
test above 1x (SV_Depth makes every depth test late) and the RT_RENDER_CLASS diagnostics.
