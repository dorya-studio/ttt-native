<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_gs_hw: the GS-thread host, and an optional reference build on ARMSX2's GS

In the default build (the only one in the releases) `rt_gs_hw` is the **GS-thread host** of our
renderer: the ring, the GS thread, the input seams and the present hooks that feed
`runtime/render/` (rt-boot `--gs metal` on macOS, `--gs d3d11` on Windows, `--render native`).
It compiles no third-party source (`RT_GS_HW_PIN=0`).

The rest of this folder is an **opt-in reference build for development comparisons**: the GS core
of ARMSX2, a PCSX2 fork (`pcsx2/GS`: `GSState`, `GSRendererHW`, the texture cache, `GSDeviceMTL`
or `GSDevice11` and their shaders), compiled in place from an external ARMSX2 checkout given as
`RT_GS_PIN_DIR` ("the pin": one pinned ARMSX2 revision with a few local patches, numbered
0005-0008 below, applied to that checkout) behind rt_gif's
seams (`GsRawSink` for the GIF packets themselves, `GsSink` for the privileged writes and, in the
old mode, decoded writes). That checkout is **not part of this repository**, its code is never
compiled into a release; without it `-DRT_GS_PIN_METAL=ON` falls back to the default build and
`-DRT_GS_PIN_D3D11=ON` leaves `rt_gs_hw` out (keep both off, the default). The files that only that build compiles are ours (they call into the
reference emulator's GS), and they are kept for comparisons. Paths such as `GSState.cpp:1432` below
are relative to that checkout's `pcsx2/`. Evidence tags: [V] verified, [I] inference, [T]
training knowledge, [?] unknown.

| File | In which build | What |
|---|---|---|
| `src/gs_hw_ring.cpp` | both | the ring, the GS thread, the input seams, the display-buffer remap (`--gs-display-fbp`), the frame records, the dispatch of each command to the tap (rt_render) and to the core (`core_*`) |
| `src/gs_hw_present.h`, `src/gs_hw_present_metal.mm`, `src/gs_hw_present_win.cpp` | both | the GS thread's name and priority, the present hooks on the window's drawables (`--pace display`, `--present-log`, `--gs-drawables`, the latency probe) |
| `src/gs_hw_nopin.cpp` | default (`RT_GS_PIN_METAL=OFF`) | no core: `PinGsHw::open` requires `HwOptions::pin_off`; the native producers' batches, HUD sprites, stage streams and asset notes go to the tap; `has_pin()` false, `RT_GS_HW_PIN=0` |
| `src/gs_hw.cpp`, `src/gs_hw_metal.mm`, `src/gs_hw_d3d11.cpp`, the drawers, `src/asset_map.cpp`, `src/pin_stubs.cpp` | reference (`RT_GS_PIN_METAL=ON`, or `RT_GS_PIN_D3D11=ON`, with `RT_GS_PIN_DIR`) | the reference core; `--render pin` and `--render auto` work, `RT_GS_HW_PIN=1` |

The default build (`cmake -S runtime -B build/rt`, no `RT_GS_PIN_DIR` needed) compiles no
`pcsx2/GS` file: SoftGs and rt_render's shadow memory take the swizzle from
`runtime/limbs/gs/src/swizzle.cpp` (ours; checked against the reference emulator's addresses by
`rt_gs.swizzle_tables_match_pin` where its sources are present).

## 1. Build and run (the reference build; needs an external ARMSX2 checkout)

```sh
cmake -S runtime -B build/rt-metal -G Ninja -DCMAKE_BUILD_TYPE=Release -DRT_SANITIZE=OFF \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DRT_GS_PIN_METAL=ON -DRT_GS_PIN_DIR=/path/to/armsx2-checkout
cmake --build build/rt-metal -j8
build/rt-metal/host/tools/rt-boot ... --gs metal [--trace-speed]
```

Needs SDL2 (rt-boot's window), and from Homebrew zstd, libpng, jpeg-turbo, webp and freetype
(ARMSX2's macOS build links the same). Nothing is fetched: fmt, imgui, vixl, lzma, plutovg and
plutosvg are the checkout's own `3rdparty/` sources, compiled in place. The library takes about two
minutes on an M1 (8 jobs). `cmake -S runtime/limbs/gs-pin -B build/gs-pin -DRT_GS_PIN_DIR=...`
builds it alone, with its tests.

## 2. How it is wired

| Piece | What it does |
|---|---|
| `CMakeLists.txt` | the pin's GS source list (`pcsx2/CMakeLists.txt` `pcsx2GSSources`, `pcsx2GSSourcesUnshared`, the Apple Metal files, the arm64 SW JIT), the `common/` files the GS links against, the pin's 3rdparty; `Pcsx2Config::GSOptions` cut out of the pin's `Pcsx2Config.cpp` at configure time by two text markers into the build folder (that file also holds every other subsystem's options) |
| `src/pin_stubs.cpp` | the emulator layer the GS calls, answered with fixed settings: `Host::` (no settings store, OSD text to stderr, the render window), `VMManager::`, `MTGS::` (runs on the caller's thread), `PerformanceMetrics::`, `EmuFolders::`, GS dumps and the driver report off, `EmuConfig` as storage of the right size with only `.GS` constructed, a minimal ImGui context (the Metal device ends and renders an ImGui frame every present; nothing is drawn into it) |
| `src/gs_hw.mm` | `rt::gs::PinGsMetal`: raw mode (default in rt-boot): rt_gif's arbitrated GIF packets (`GsRawSink::gs_raw`, section 2.1) go to `GSState::Transfer` with one GIF path state per PATH; old mode (`--gs-repack`): rt_gif's decoded writes re-packed as A+D PACKED GIF packets (one tag per flush, flushed at each packet end, IMAGE chunk and privileged write) and IMAGE data as IMAGE packets. Privileged writes into the 8 KiB register block given to `GSopen`, CSR through `GSwriteCSR`; `vsync(field)` = `GSvsync`. Everything after `open` runs on the GS thread (section 2.2) or, with `HwOptions::threaded` false (`--gs-sync`), on the caller's. Fixed options: Metal, native resolution (`UpscaleMultiplier` 1), no shader disk cache |
| shaders | the eight `.metal` files flattened by the host preprocessor into one text (`build/.../shaders/rt_gs_hw.metal`, `__METAL_VERSION__` 230 = the pin's Metal23 library) and compiled at run time with `newLibraryWithSource` (the text is read from `rt_gs_hw.metal` next to the executable when that file exists, else from the build folder's copy: an installed rt-boot carries its shader file beside it); the device class's `newLibraryWithFile:error:` is replaced for one marker folder (`EmuFolders::Resources`), because `GSMTLDeviceInfo.mm` only loads a metallib file |
| rt-boot | `--gs metal` opens an SDL window with `SDL_WINDOW_METAL` and `SDL_Metal_CreateView`; `GSDeviceMTL` puts its own CAMetalLayer on that view; one `vsync` per VBLANK. `--trace-speed` prints the wall time every 100 VBLANKs |

### 2.1 Raw GIF packets

The old seam decoded every GS write in rt_gif and re-packed it as an A+D qword, which the pin
then decoded again one register at a time (`TYPE_ADONLY`), so the pin's fused PACKED handlers
(`GIFPackedRegHandlerSTQRGBAXYZF2` and the vertex kick behind it) never ran. Now rt_gif's
`GifUnit` keeps the arbitration (PATH1 > PATH2 > PATH3 at packet ends, PATH3 masking by M3R and
MSKPATH3, IMT slices, PSE, BUSDIR), SIGNAL stalls, FINISH and LABEL (with their CSR bits and
interrupts in `GsPrivRegs`, which the EE polls: the pin's own SIGNAL/FINISH/LABEL handlers are
null, `GSState.cpp:1432-1434` [V]) and hands the packets as they came to `PinGsMetal::gs_raw`.
The pin parses them with one `GIFPath` state per PATH:

| PATH | `GSState::Transfer<index>` | Why |
|---|---|---|
| PATH2 (VIF1 DIRECT/DIRECTHL) | 1 | as `GSgifTransfer2` |
| PATH3 (GIF DMA) | 2 | as `GSgifTransfer3`; an IMAGE interrupted by an IMT slice resumes in its own state |
| PATH1 (XGKICK) | 3 | the generic index: index 0 (`GSgifTransfer1`) stops at EOP and drops an unfinished tag at the end of a call (the BIOS hackfix, `GSState.cpp:5313-5335` [V]), which would break a PATH1 packet split by a SIGNAL stall |

Decoding in rt_gif stays on when something reads decoded writes: `--hash-vsyncs` (the GS write
hash) and `--tex-log`; with `--gs metal` alone the CountingSink's `gs writes` line reads 0.
Local-to-host transfers (VIF1 downloads, `GSreadFIFO`) are not wired in the runtime yet (the VIF1
FIFO read is a stub), so there is no GS readback for the EE to wait on.

### 2.2 The GS thread

`open` runs `GSopen` on the caller's thread (`GSDeviceMTL` attaches its layer with a
`dispatch_sync` to the main thread, `GSDeviceMTL.mm:1127-1164`, so opening from a thread the
main thread waits on would hang), then starts the GS thread `rt-gs` (user-interactive QoS).
Every later call is a command in a single-producer, single-consumer ring (32 MiB, the PCSX2
MTGS model): `Transfer` (index and qwords), a privileged write, a CSR write, `GSvsync` (with
its own autorelease pool), a call (GPU timing on/off). The guest thread copies a packet span
into the ring and goes on; it waits only when the ring is full, when it is more than
`max_vsyncs_ahead` (2) VBLANKs ahead of the GS thread's presentation, and in `sync()`, which
`read_frame` (`--frames`, `--png`) and `input_hash` call. The GS thread spins briefly when the
ring is empty, then sleeps; the guest wakes it only after 64 KiB or at a VBLANK, a sync or a
full ring (a wake per XGKICK would cost a system call each). The privileged register block the
pin reads at VBLANK is written only on the GS thread, in ring order. `close` queues an exit,
joins and runs `GSclose` on the caller's thread. `gpu_ms` is an atomic the GS thread adds to.

What the EE polls never needs the GS thread: CSR, IMR and SIGLBLID live in rt_gif's
`GsPrivRegs`, updated in GIF order on the guest thread. `--gs-sync` keeps everything on the
guest thread (debugging, profiles that attribute the pin to the caller). `--gs-hash` hashes on
the GS thread everything handed to the pin (Transfer index and qwords, privileged and CSR
writes, VBLANKs) and prints it at the end: the threaded and synchronous runs must agree.

SMODE1 is preset to the NTSC value the console's SetGsCrt leaves (`0x740834504` [T]): the pin
takes the video mode from `SMODE1.CMOD` (`GSState.cpp:1493-1519`) and rt_kernel's SetGsCrt HLE
does not write the GS, so without it every frame was black. SYNCV is preset the same way
(`0xC7800601A01801` [T], VFP 1): the pin calls the output interlaced only when `SYNCV.VFP` is odd
and `SMODE1.CMOD` is set (`GSState.cpp` `isReallyInterlaced`), and only then runs the
deinterlacer. Without it each field was presented as drawn and TTT's still main menu alternated
between two pictures every VBLANK (the window shook by a line at 59.94 Hz). The deinterlace
setting stays the pin's default, `GSInterlaceMode::Automatic` (FFMD field mode: the blend/MAD
pass, `GSInterlaceModePolicy.h`). rt-boot passes the field as the pin's MTGS does: CSR.FIELD
read at VBLANK start, 0 when set (`MTGS.cpp:522`).

Readback: `PinGsMetal::read_frame` is `GSSaveSnapshotToMemory(0, 0, ...)`, the current
presented texture at its own size (RGBA8, about 1.6 ms a frame at 640x448 on an M1); rt-boot
uses it for `--frames` and `--png` under `--gs metal`.

### 2.3 Upscaling, replacement textures, the dump mode

`HwOptions` (rt-boot `--gs-*`, `runtime/host/README.md`) sets the pin's own options; the
defaults are the native renderer's, and with them `--gs metal` frames are byte-identical to the
build before (36 frames, VBLANK 100-3600 of the fight script, compared with `cmp`) [V].

| Option | Pin setting | Note |
|---|---|---|
| `upscale` (`--gs-scale F`) | `UpscaleMultiplier` | any factor up to the device's limit (16384 / 1024); `read_frame` returns the picture at F times the size (4: 2560x1792, 5.625: 3600x2520). Changed while open by `set_output(w, h, F)` (`--gs-scale auto`, `--gs-rescale`): a GS-thread call between two VBLANKs that resizes the surface (`GSResizeDisplayWindow`, the layer's drawable size) and passes the new multiplier through `GSUpdateConfig`, as the pin's own upscale hotkey does: render fixes and the cull grid are re-derived, the texture and hash caches are kept, and each render target is stretched to the new scale by `GSTextureCache::LookupTarget` at its next use |
| `align_sprite` | `UserHacks_AlignSpriteX` | the game database's only fix for TTT (`alignSprite: 1` for SCPS-56002, SLPS-20015, SLUS-20001, SCES-50001 in PCSX2 v2.7.462's `GameIndex.yaml` [V]; the fetched pin has no `GameIndex.yaml`); acts only on upscaled targets (`GSRendererHW::CorrectSpriteCoverageForUpscale`); no CRC hack for TTT in `GSHwHack.cpp` [V] |
| `half_pixel_offset`, `round_sprite`, `native_scaling`, `texture_filtering` | `UserHacks_HalfPixelOffset`, `UserHacks_RoundSprite`, `UserHacks_NativeScaling`, `TextureFiltering` | pin defaults unless set; at 4x the fight, the menus and the character select look right with the defaults (faint horizontal seams in the snow floor remain, not chased yet) |
| `textures_dir` (`--gs-textures`) | `LoadTextureReplacements`, async, no precache; `EmuFolders::Textures` | the pin loads `<dir>/<serial>/replacements/**.png` on its worker thread when a texture is first drawn; `textures_sync` (`--gs-textures-sync`) on the GS thread at that draw instead, at most `textures_sync_ms` (8) of such loads a VBLANK (local patch 0008 `SetSyncLoadBudget`; later ones load in the background) |
| `dump_dir` (`--gs-dump-textures`) | `DumpReplaceableTextures` (direct and paletted, no mips) | `close` drains the pin's worker queue before `GSclose`, which cancels queued dumps (a movie's frames queue first: without the drain most dumps of a run were lost) |
| `serial` | `VMManager::GetDiscSerial` | reported only while textures or dumps are on |
| `estimate_region` | `UserHacks_EstimateTextureRegion` | on with textures or dumps: TTT's 2D sprites use TW = TH = 1024; the hash then covers the UV rectangle only, so names are stable and replacements small. It changes a few character-select frames slightly, which is why it is off without textures |
| `display_fbp`, `display_fbp_from` (`--gs-display-fbp FROM:TO`) | none (our `gs_priv_write`) | while an enabled read circuit's DISPFB has FBP `from`, it gets FBP `to` and SMODE2.FFMD is cleared; PMODE, SMODE2 and DISPFB1/2 are kept as the game wrote them and all four re-sent on each write. TTT (`0x8c:0`): each frame is drawn 640x448 into FBP 0 and copied at the start of the next one, two sprites per 64x8 strip (one a texel lower, one 50% blended), into the 224-line buffer 0x8c it displays; showing FBP 0 keeps every line and one VBLANK. The movies display FBP 0 / 0x46 by field and pass through |

Replacement images are sampled like the texels they replace: alpha 0x80 is opaque (PNG alpha
255 would be read as 2.0). `tools/ttt_tex/pin_pack.py` writes them that way.

Cost on an M1 iMac, unpaced to VBLANK 3600 while Real-ESRGAN shared the GPU: the GPU
time per VBLANK in the fight was about 1.6-2.5 ms at 1x, 6-13 ms at 4x and 11-18 ms at 5.625x
(the pin's `gpu_ms`); the wall time of the run did not change measurably (the guest's CPU time
bounds it), and the frame readback (`--frames`) grows from 16 to 30-60 ms a frame [V].

### 2.3a Asset-keyed replacement textures (`asset_textures_dir`, local patch 0006)

`HwOptions::asset_textures_dir` (rt-boot `--gs-asset-textures DIR`) finds replacements by where
each upload's data came from instead of by the hash of local memory. The guest side (rt-boot's
`runtime/host/tools/asset_track.h`) tells the GS thread about every upload whose data are a file's
bytes: `PinGsHw::asset_note(AssetNote)` queues a ring command (`kAsset`) right after the upload's
last qword, so the GS thread applies it in stream order. `src/asset_map.cpp` (GS thread):

- keeps the uploads (format, DBP, DBW, rectangle, file, offset; the newest 8192) with a hash of
  their texels per 16x16 cell, taken when the note arrives (the data are in local memory then);
- is the pin's external replacement (local patch 0006, `GSTextureCache::SetExternalReplacement`): for a
  texture the hash cache does not hold it takes the palette's asset (the newest CLUT upload at
  CBP, CSA 0, still as uploaded) and every asset of the same format and buffer width a whole
  number of pages from TBP0 that reaches into the texture's rectangle and still holds its texels
  in at least one cell, and looks up `<dir>/f<file>-<offset>-c<clut file>-<clut offset>.png`
  (paletted) or `f<file>-<offset>.png`, else its parts `...-r<x0>-<y0>-<x1>-<y1>.png`, else (via
  `palettes.tsv`) an image of the same asset whose palette has the same colours (XXH3 of the CLUT
  as the pin hashes it);
- composes the texture: the native texels (read as the dump mode reads them) scaled up nearest to
  the largest image's scale (at most 8192 a side), each image pasted over its asset's cells that
  still hold the upload's texels, in upload order. The result is a pack texture for the pin (hash
  cache, paltex off); without an image the pin's own lookup goes on (`textures_dir` too).

Where the work runs (local patch 0007). The GS
thread reads what the composition needs from local memory (the assets in the rectangle and their
unchanged cells, the native texels) into a job at the lookup; decoding and composing need nothing
of the GS:

- default: the job goes to worker threads (`asset_workers`, 3) and the lookup answers `Pending`:
  the native texels are drawn, and at each VBLANK the GS thread uploads finished results in row
  bands, 24 MiB a VBLANK, into a texture of their own and swaps each in when it is complete (the
  pin's `InjectHashCacheTexture`), so nothing pops into wrong data and a 127 MiB result (a whole
  1024x1024 page at 5.625) is spread over six VBLANKs instead of costing one 20-75 ms; a result
  whose hash cache entry is gone (local patch 0008 `GetHashCacheAge` -1) is dropped. A lookup whose
  images are all decoded already is composed at once when the result has at most 4M pixels (a
  texture whose palette changes every frame, the character select's lightning, gets a new key per
  frame, and a result a VBLANK late would never be drawn);
- a texture of at least 512x512 texels (TEX0, palette address, rectangle) queued with new texels
  in more than 3 VBLANKs in a row gets no more jobs while that goes on; the last key's job is
  queued once the texture has stayed for 2 VBLANKs (the fight's round banner, a whole T4HL page at TBP 0, gave 32 jobs of 127 MiB in
  32 VBLANKs, every result too late);
- prefetch: an upload with at most 4 images in the pack is decoded on the workers when it is
  noted, and a palette upload the image pairing it with a texture uploaded in the last 2 VBLANKs.
  For a 2D image (`kinds.tsv` of the pack) of the latter, the draw waits for the decode, at most
  `asset_wait_ms` (100) per VBLANK, within 30 VBLANKs of that palette upload (the VS screen draws
  its portraits into the frame once, so a portrait swapped in later would never show; marked for
  good, the round banner's text waited the whole 100 ms at a fight's start for an image prefetched
  at boot and since dropped from the cache). An image dropped from the cache is prefetched again;
- `asset_sync` (`--gs-asset-sync`): everything on the GS thread at the first draw, as before.

Images are `.png` or `.zst` (one zstd frame: a 16-byte header `RTA1`, width, height, 0, then the
RGBA8 rows; about 2.4 times faster to decode on one thread than the pack's PNGs and 10% smaller;
`asset_pack.py --format zst`, `--from-pack` converts a PNG pack); `.zst` wins over a `.png` of the
same name. An LRU keeps 3 GiB of decoded images. `RT_GS_ASSET_DEBUG=FILE` writes one line per
lookup (`composed`, `queued`, `volatile`, `queued-quiet`, `injected`, `gone`, `peek` with the wait, `lookup_ms` with its GS-thread time, `prefetch`, each with its VBLANK)
and a `missing` line per asset and palette without an image (input for
`tools/ttt_tex/extract.py --pairs`). With the option off no callback is installed and nothing
changes.

### 2.4 External draws: TTT's fighters

Local patch 0005 gives `GSState` an external draw: an A+D write to one
otherwise unused register (rt_native's `kMarkerReg`, 0x7e) draws what is pending, then calls a
function with the `GSState` at that point of the GIF stream, on the GS thread.
`HwOptions::native_chars` installs `native_draw_marker` (`src/native_draw_metal.mm`) before
`GSopen`; rt-boot's `--native-chars` queues one `NativeBatch` per `skin_mesh_draw` call with
`native_push` and sends the call's marker stream in place of its packets. Each marker draws one run
of the batch:

1. the run's state is the pin's own (`m_env`: PRIM or PRMODE by PRMODECONT, the context's FRAME,
   ZBUF, TEST, TEX0, TEX1, CLAMP, ALPHA, SCISSOR, XYOFFSET; TEXA, COLCLAMP), left by the stream's
   writes, which also loaded the CLUT;
2. targets: `GSTextureCache::GetExactTarget` for FRAME and ZBUF, else `LookupDrawTarget`, else
   `CreateTarget` (the character select draws into FBP 0 before anything of the frame does);
3. the texture: `GSClut::Read32` and `LookupSource`, as `GSRendererHW::Draw` does, so replacement
   and upscaled textures apply; a source of its own native size is read texel by texel with the GS
   wrap modes and bilinear filter, any other (replaced, scaled, compressed) is sampled;
4. the pass: `GSDeviceMTL::BeginRenderPass` on the targets (the pin's open encoder when they are
   the same), our pipeline and depth state, the vertex shader of the batch (GPU skinning, or
   pre-skinned vertices), the fragment shader with the GS pixel pipeline and the destination read
   as `[[color(0)]]`; depth Z * 2^-32 in Depth32Float, written from the fragment as the pin's
   shaders do on Apple GPUs; the alpha test's fail action as a second draw;
5. after it: the pin's cached encoder state is reset (its next draw binds everything again), the
   targets get `UpdateValidity`, `UpdateDrawn` and `m_last_draw`, overlapping sources are
   invalidated (`InvalidateVideoMem(..., false)`) and the temporary source dropped.

Positions follow `GSRendererHW::DetermineVSConfig` (XYOFFSET, the half-pixel offset modes, the
target's scale and `OffsetHack_modxy`); at a target scale above 1, X and Y stay floats instead of
FTOI4's 1/16 steps. Batches whose markers never arrive are dropped (`missing_batch`). The D3D11
backend has no drawer (`native_draw_none.cpp`): `native_enabled()` is false and rt-boot keeps the
packets. Debugging: `RT_NATIVE_DEBUG=N` prints the state of the first N runs,
`RT_NATIVE_SAVE=SEQ RT_NATIVE_SAVE_DIR=DIR` saves the source textures of batch SEQ,
`RT_NATIVE_CHARS_QUANTIZE=1` keeps 1/16 steps when upscaled. The test `external_draw` draws a
batch's triangle through a marker on a surfaceless device (and nothing with the option off).

### 2.5 PATH1 packets made off the guest thread: TTT's stage

`HwOptions::native_stage` puts the same register to a second use: a marker whose value carries
magic 0xa6 (`stage_marker_value(seq)`; the fighters' markers carry 0xa5) hands the packets of a
`NativeStream` to the pin's PATH1 parser (`GSState::Transfer` on the generic index, as `execute`
does for PATH1) at that point of the stream, nested inside the PATH2 transfer that carried the
marker. rt-boot's `--native-stage` pushes one stream per replaced VU1 mesh (`stage_push`, in
sequence order) and sends its marker; worker threads fill the stream's parts with the XGKICK
packets of a second VIF1/VU1 (`runtime/host/tools/native_stage.h`) and count them done
(`NativeStream::part_done`). The GS thread waits at the marker until every part is done (`waits`,
`wait_ms`), then transfers them in order (`transfer_ms`); a stream whose marker never arrived is
dropped when a later marker comes (`missing`). `stage_stats()` gives the counters. The test
`stage_stream` draws a sprite whose packet a thread finishes 20 ms after its marker was queued,
and drops a stream without a marker.

### 2.6 HUD sprites drawn natively: TTT's fight HUD

`HwOptions::native_hud` gives the register a third use: a marker with magic 0xa7
(`hud_marker_value(seq)`) draws one queued `HudSprite` (`hud_push`, guest thread; a ring of 8,192
kept by sequence, so a list flushed twice draws twice and a sprite whose marker never comes costs
nothing) with the GS state the stream left: PRIM (context 2 for TTT's 2D), TEX0 after its CLUT
load, ALPHA, TEST with its fail action, TEX1, CLAMP, FBMSK, the targets of FRAME/ZBUF looked up as
section 2.4 does. The drawer is `src/native_hud_metal.mm` (kept apart from the fighters' file): the
sprite's corners as floats (moved toward the sprite's anchor by `hud_squeeze`: left items keep
their distance to the left edge times K, right items to the right edge, centre items to the
centre; full-width sprites stay), UV interpolated as the GS does (U0 at X0, U1 at X1), the
texture from the pin's cache looked up as the emulated draw looks it up, so replacement textures
apply: with `estimate_region` the marker's sprites get `GSRendererHW::Draw`'s estimated region
clamp (0, 0 to the largest UV, plus half a texel when bilinear), since a replacement's name is the
hash of that region. A region the pack was not dumped at (a life bar's follows the life) moves to
the smallest region of the same texture in the pack that covers the sprites and whose hash names
a pack file (at most 8 hashed per texture and frame; `gs-hud ... replaced N estimated N refit N`).
(Passing the game's CLAMP instead would hash the whole 1024x1024 page and find none of the HUD's
replacements.) `RT_NATIVE_HUD_LOG=FILE` writes each texture name the HUD looks up, once. The
pixel pipeline of `native_draw_metal.mm` in its own shader. Text glyphs (`kHudGlyph`
on the T4HL page at TBP 0 within the top 240 rows: the 1024x240 font sheet) take their shape from
`hud_font`'s source instead of the page: `bitmap` (`hud_font_dir/font.png`, an upscaled copy of
the sheet, e.g. an ESRGAN one; with the sheet's own CLUT, recognised from
`hudfont_palette.txt`, its colours are drawn as they are) or `sdf` (`hudfont_sdf.png`: distances to
the glyphs' silhouette and fill made by `tools/ttt_tex/hudfont.py` from traced outlines or a TTF).
The colours come from the live texture of the draw, per pixel from the sheet texels of its class
(fill or outline, `hudfont_class.png`) on the two nearest rows, so a recoloured string (the purple
"STAGE", the yellow clock) keeps its CLUT. With `hud_font_dir/font_map.png`
(`tools/ttt_tex/hudfont_map.py`, the size of `font.png`) the bitmap source recolours by texel
pairs instead (`glyph_mapped`): each map pixel names two sheet texels in the 5x5 around its own
and their mix, and the same two texels of the live page give its colour, so the upscaled shading
carries over to any CLUT. The class rule guessed fill or outline from the upscaled colour's
distance to the outline colour; the large font's dark bevel rows are almost that colour, so
recoloured text (the red K.O.) had dark specks along its lower edges. `hud_stats()` counts pushes, markers, draws, glyphs,
font draws and misses; the test `hud_sprite` draws an untextured sprite over the left half, and
over the left quarter with `hud_squeeze` 0.5 and a left anchor.

### 2.7 Without a window: one frame's work per command buffer

A surfaceless device (`rt-boot --gs-offscreen`) never presents, and the pin's
`GSDeviceMTL::DoBeginPresent` then skips the frame without ending its command buffer: an unpaced
offscreen run put all its frames into one buffer until the driver failed (`Failed to allocate
IOGPUDeviceShmem`, about VBLANK 4000 of a replayed play-through; the step-3 benchmarks stopped at
3600). After each VBLANK the GS thread now submits the frame (`FlushEncoders`) and waits for the
frame two back to finish on the GPU (`backend::vsync_done`, `native_draw_metal.mm`; D3D11: nothing),
as a window's drawable queue would. With a window nothing changes. `PinGsHw::busy_ms()` reports the
GS thread's time from the first command it finds until its ring is empty (waits for stage workers
and for the GPU included), for `--trace-speed`.

### 2.9 The per-VBLANK profile (`profile_path`, rt-boot `--gs-profile FILE`)

At each VBLANK, right after `GSvsync`, the GS thread writes one line for the VBLANK just ended
(the commands since the previous one and this `GSvsync`). Columns (milliseconds unless named):
`vsync`; `wall_ms` since the previous line; `busy_ms`, the GS thread's busy time; `gsvsync_ms`
(merge, present, the drawable wait); `asset_lookup_ms` (asset textures: lookups, compositions at
the lookup, waits) and `inject_ms` (their uploads and swaps), `injected` (swaps) and `inject_mb`;
`queued` and `composed_now` (asset lookups that made a job, or composed at once); `pack_loads` and
`pack_load_ms` (the hash pack's synchronous loads; inside the stage or draw time of the packet
that drew them); `uploads`, `upload_ms`, `upload_mb` (every `CreateReplacementTexture`: the pack's,
the pin's async loads, the asset textures composed at the lookup); `pipelines`, `pipeline_ms` (Metal
pipeline compiles, from the pin's compile indicator); `chars_ms` and `hud_ms` (the native
drawers' marker handlers), `stage_wait_ms` and `stage_xfer_ms` (stage markers: waiting for the
workers, the pin parsing their packets); `guest_ms` (the guest thread's time from the previous
`vsync()` call to this one) and `guest_wait_ms` (its wait for the GS thread in that call). What
`busy_ms` holds beyond the named parts is the pin's own drawing (the texture cache, draws, GPU
waits). The load and upload times come from local patch 0008 (`GSTextureReplacements::s_load_times`).
`tools/gs_profile.py` sums a file by VBLANK window.

### 2.8 The stage drawn from a static form on the GPU

`HwOptions::native_stage_gpu` (rt-boot `--native-stage-gpu`) lets a `NativeStream` carry a
`StageGpuBatch` instead of packet parts: a VU1 mesh's static form (`rt_native/stage_gpu.h`, built by
rt-boot once per mesh), the VU1 registers of the call (656 bytes), the output VU1 held from before
the mesh and the GS's ST/RGBAQ after it. The drawer (`src/native_draw_metal.mm`, `stage_compute`,
`stage`):

1. at the first stage marker that finds batches queued, one compute command buffer runs the records
   of every queued batch not run yet (one command buffer per mesh exhausts the queue while the GPU
   runs frames behind): one kernel per vertex mode of VU1 0x0280's records (the stage vertex program
   `runtime/native/src/stage_vertex.inc` on `rc_vu1_gpu.h`, compiled at open on a thread of its own,
   one `MTLLibrary` per mode), one thread per vertex (the state the vertex inherits rebuilt from the
   vertices before it, only its own qwords stored) into an output ring of 64 MiB (a region is reused once the pin's draw that read it has
   finished; `RT_NATIVE_STAGE_GPU_EXACT=1` keeps the exact Tier C arithmetic, the default rounds
   products and sums to nearest: `RC_GPU_FAST`);
2. at the batch's marker: the pending output goes to the pin's PATH1 parser, then each run's state
   writes (an A+D packet: ALPHA, CLAMP, TEX0 with its CLUT load, PRIM) and the run's triangles drawn
   with steps 2-5 of section 2.4 by `vs_stage` (the packet qwords the kernel wrote, read as the GS
   reads PACKED ST, RGBAQ, XYZF2: the last vertex's ADC bit decides the triangle) and a fragment
   shader specialised per state with function constants (`fs_stage_fast`, `fs_stage_fast_dst` when
   it blends or masks: the GS's floored blend through the destination read). As the pin's own
   shaders do on Apple GPUs when they need no Z clamp, floor or software depth, the vertex shader
   adds a 2^-32 bias and the hardware's depth is kept (`RT_NATIVE_STAGE_SHADER_DEPTH=1`: written from
   the fragment shader, the bias taken off, `[[depth(less)]]`); a filtered texel is truncated
   (`trunc(t * 255 + 0.05)`); a whole REPEAT or
   CLAMP texture, or a REGION_CLAMP one whose source is the clamp rectangle, is filtered by the
   sampler; an alpha test the run's alpha range decides (the vertex alpha range of the reference run,
   the texture's from the CLUT or the source, through TFX) is dropped or turned into a colour-only
   pass, the others draw their two passes strip by strip; the targets' bookkeeping (validity, drawn
   area, invalidation) happens once per mesh;
3. the GS's ST, Q and RGBAQ are set as the mesh's last vertex left them.

`StageStats::gpu_*` count streams, compute passes and their GPU time, records, runs, draws,
triangles, uploads and ring waits. Debugging aids: `RT_NATIVE_STAGE_GPU_READBACK=N` (every Nth
batch waits for its pass and compares the output with the CPU twin), `RT_NATIVE_STAGE_PROBE=X,Y`
(the CPU twin's triangles over a pixel of the stage mesh), `RT_NATIVE_STAGE_SKIP=A-B` (runs not
drawn), `RT_NATIVE_SAVE_STAGE=RUN` with `RT_NATIVE_SAVE_DIR` (a run's source texture),
`RT_NATIVE_STAGE_HW_BLEND`, `RT_NATIVE_STAGE_MANUAL_FILTER`, `RT_NATIVE_STAGE_GENERAL_SHADER`,
`RT_NATIVE_STAGE_NO_ALPHA_RANGES`, `RT_NATIVE_STAGE_FAIL_PER_RUN`, `RT_NATIVE_STAGE_SHADER_DEPTH`, `RT_NATIVE_STAGE_GPU_EXACT` (the earlier or exact forms of 1-2; `RT_NATIVE_STAGE_PROBE` and `_SKIP` cover meshes of more than 50,000 output qwords). The test
`stage_gpu` draws a batch's pending output at its marker once the kernels are compiled. The D3D11
backend has no drawer: `stage_gpu_ready()` stays false and rt-boot keeps the workers.

## 3. Blockers met and how each was passed (file, symbol, dependency)

| Blocker | Where | Resolution |
|---|---|---|
| no Metal compiler (`xcrun metal`: "missing Metal Toolchain"; `xcodebuild -downloadComponent MetalToolchain` fails to load `IDESimulatorFoundation`, needs `xcodebuild -runFirstLaunch` by an admin) | `pcsx2/CMakeLists.txt:2121-2147` `generateMetallib` | run-time compile of the flattened source (above). With the toolchain installed, a real `Metal23.metallib` in `EmuFolders::Resources` would be the cleaner path (planned) |
| `GSDumpBundle.cpp` includes `zip.h` (libzip) | `GS/GSDumpBundle.cpp:11` | left out; `GSDumpBundle::Pack/ZipPath` stubbed (dumps are off) |
| `Pcsx2Config::GSOptions` lives in `Pcsx2Config.cpp` with pads, USB, memory cards | `Pcsx2Config.cpp:660-699, 713-1375` | cut out at configure time (markers checked, configure fails if they move) |
| `EmuConfig` (`Pcsx2Config`) has no standalone constructor | `GS/GS.cpp:1513-1557` reads `EmuConfig.GS` | storage with only `.GS` constructed (`pin_stubs.cpp`) |
| ImGui context required by `GSDeviceMTL::DoBeginPresent/EndPresent` | `GSDeviceMTL.mm:1795, 1855` | minimal context; the pin's imconfig enables FreeType + plutosvg, so imgui_freetype, plutovg, plutosvg and Homebrew freetype are built |
| `GSRendererHWMultiISA.cpp` needs the SW rasteriser (`GSSingleRasterizer`) and the arm64 JIT | `GS/Renderers/HW/GSRendererHWMultiISA.cpp` | the pin's SW renderer and `vixl` built (no simulator/debugger) |
| `cpuinfo_initialize` | `cpuinfo` (pin 3rdparty, its own CMake) | stubbed to true; nothing else of cpuinfo is linked |
| ARC vs the pin's manual retain/release on the replaced `newLibraryWithFile:` | `GSDeviceMTL::Destroy` crashed in `objc_release` | the replacement is `ns_returns_retained` |

## 4. Tests (`tests/test_gs_hw.cpp`, ctest `rt_gs_hw.*`, only with `RT_GS_PIN_METAL=ON`)

Synthetic only, surfaceless Metal device: `open_surfaceless` (open, display registers,
two VBLANKs, close), `sprite_and_image` (a full-screen sprite and a 16x16 IMAGE upload: A+D and
IMAGE qword counts, transfers, close), `readback_still` (a clear and a sprite redrawn every
field, half a line lower on odd fields, interlaced FFMD: `read_frame` gives blue in the middle
and VBLANKs 3-7 equal their predecessors). That scene is steady with or without the SYNCV
preset; the game check is TTT's main menu (VBLANK 2700-2760 after Start at 2650, `--frames
--frame-every 1`): before, every frame differed from its predecessor and equalled the one two
back (two pictures alternating); after, 52 of 60 equal their predecessor and the rest differ in
about 0.2% of samples (the menu's own animation, every 24 VBLANKs).

`external_draw`: section 2.4. `stage_stream`: section 2.5. `hud_sprite`: section 2.6. `raw_and_threaded`: one scene (a PACKED A+D set-up, a PACKED {RGBA, XYZ2} sprite with PRE, a
REGLIST Gouraud triangle on PATH1, an IMAGE upload on PATH3, a textured PACKED {UV, XYZ2}
sprite on PATH2) through a real `GifUnit` three ways, six VBLANKs each: decoded and re-packed
on the caller's thread, raw on the caller's thread, raw on the GS thread. All 18 pictures equal
their counterparts, and the two raw runs give the same input hash. `ring_stress`: 24,000 raw
packets (16 MB) through a 1 MiB ring with VBLANKs between (wrap-around, full waits): the input
hash equals the synchronous run's. `upscale_dump_replace`: a 64x64 CT32 texture drawn at
scale 2 reads back at 1280x896, the dump mode writes it as `<hash>-00001980.png`, and that file
in the replacement folder is indexed and loaded on a second open. `asset_replace`: the same
texture told to be asset `f7-100` (`asset_note` after its upload) is drawn from the folder's
`f7-100.png` (green) at the first frame with `asset_sync`; not told, or with the option off, it
keeps its texels; on the workers, with a 2080x2080 `f7-100.zst` (blue) next to the PNG, the first
frame keeps the native texels and a later one shows the `.zst` image.

The game check: the fight script
to VBLANK 4300 with `--frames --frame-every 100` gives 43 PNGs byte-identical between the old
seam (the build before), raw on the GS thread and raw synchronously, and the same input hash
threaded and synchronous.

## 5. Not done (reference build)

- No pixel comparison with SoftGs yet: the readback exists (`read_frame`); frame hashes against
  SoftGs on synthetic scenes are the next step.
- `--gs metal` always opens a window (paced, rt-boot `--window`; `--unpaced` for benchmarks).
  The pin's settings UI, the OSD and the pin's own back thread (Vulkan only,
  `GSBackThreadPolicy.h`; our GS thread runs the whole pin instead) are off; upscaling and
  replacement textures are options (section 2.3). The window keeps its `--scale` size unless
  `--gs-scale auto` makes it resizable (section 2.3).
- Local-to-host transfers (`GSInitAndReadFIFO`) wait for VIF1 downloads in the runtime; when
  they come, they must `sync()` the GS thread first.
- A new window (`GSUpdateDisplayWindow`) would make the device re-attach its layer on the main
  thread (`dispatch_sync`), so the GS thread never asks for one; a resize (`set_output`) only sets
  the layer's drawable size, which any thread may do.
- The pin's own `PrecompiledHeader.h` is used as a PCH; the pin code is built with `-w`.
- PAL: SMODE1 is preset to NTSC; a SetGsCrt hook into the sink would set it per game.
