<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_rspu2: the RSPU2DRV RPC server as host HLE

`runtime/rspu2/` is a game-free static library, C++20 (`include/rt_rspu2/rspu2.h`). It answers
the EE's RSPU2DRV RPC (bind id `0x80000601`) without an IOP: TTT's file reads from its data
file are served from an `rt_cdvd` image, and the sound commands drive an attached SPU2 limb
(`runtime/limbs/spu2/`). It links `rt_cdvd`, `rt_sif` and `rt_spu2`.
Evidence tags: [V] verified, [I] inference, [T] background knowledge, [?] unknown.

The protocol is the one the project's analysis notes `rspu2drv.md` (sections 1-4) and
`tekken-bin.md` (sections 1, 3, 4) document from the game's EE client and IRX server [V there];
those notes are game analysis and are not part of this source tree. The
constants in the header (command numbers, the init magic, the row biases, the status bits,
the buffer sizes, the IRX's fixed SPU2 addresses of the resident track) are protocol constants
that name their section; the library holds no game data (the driver's movie table is read from
`\IRX\RSPU2DRV.IRX;1` on the inserted disc at `0x2000`), and its tests use a generated ISO (a
root directory, one counter-pattern file and, for the movie table, a made-up IOP module) and
made-up command sequences only.

## 1. API

| Call | What |
|---|---|
| `Driver(EeSink)` | the server; the sink receives each EE read chunk at its physical address (the `0x20000000` uncached bit and kseg bits masked) |
| `insert(Image *)` | the disc; `0x2000` looks up `\TEKKEN.BIN;1` on it through an internal `rt_cdvd::Drive` |
| `rpc(fno, buf, ssize)` | the dispatch (IRX 0x0d0): returns the result word, `reply()` holds the reply (word 0 = result; the 64 bytes of a 0x6xxx answer) |
| `call(fno, {a0..a5})` | builds the packet as `sceSpu2Remote` does (word 0 the packet address, words 1-6 `a0..a5`) and calls `rpc` |
| `register_with(IopSifCmd &, buff, reply, ee_buf)` | registers `kSid` on the reference IOP of `rt_sif`; replies are written to `reply` in IOP RAM; also the type-3 BGM path: a request goes to the EE as SIF command 1 (its four words written to the `0x2000` notify area), the EE's command 0 answers with the chunk DMA'd to `ee_buf` (default 0x100000) |
| `attach_spu2(Spu2 *)`, `audio_tick()` | the SPU2 limb (section 2a); `audio_tick()` once a VBLANK |
| `set_ee_request_fn`, `ee_chunk(bytes)` | the type-3 path without an IOP (other hosts): the request words out, the EE's chunk in |
| `tick()` | one worker step (IRX 0x1eb0): at most 0x80 sectors of the active read |
| `set_auto_tick(bool)` | default on: each `0x2030` poll runs one `tick()` after computing its answer, so the game's per-frame poll drives the reads and bit 0 is seen set at least once per read |
| `set_chunk_fn` | called after each EE chunk (the IRX's SIF user command 0 to the EE); the host wires it to `rt_sif` if it wants it |
| `log()`, `count(fno)`, `stats()`, `spu_ram()`, `stream_row(i)`, `bytecode()`, `track()`, `bgm_track()`, `bgm_type()`, `movie_audio()`, `stereo()`, `movie_audio_len(id)` | what was accepted, for tests and diagnostics (`rt-boot --trace-sound` prints the byte-code and the player's state per VBLANK) |

## 2. Commands

| Cmd | HLE |
|---|---|
| `0x0001` | resets the selected core; 0 |
| `0x0002` | selects the core, returns the previous one |
| `0x0005` | key on/off accepted; 0 |
| `0x2000` | magic `0x2237` else -1; `sceCdInit`, `sceCdMmode(DVD)`, `sceCdDiskReady(0)`, `sceCdSearchFile`; no disc or no file returns -1 (the IRX spins forever instead) [I]; 0 on success (the IRX's value is [?]) |
| `0x2030` | status: bit 0 a read is active, bit 5 a stream is active and its last feed is delivered, bit 6 no stream; bit 2 stays 0; bit 4 (the IRX's BGM state 3: a track cued by `@` with bit 7 and not yet started or stopped) only with `set_bgm_ready_status` (`rt-boot --sound-bgm-ready`, off by default: the game's ending and attract demo wait for it, so it changes the simulation there) |
| `0x204e` | read `a2 - 0x350a` bytes from sector `a0 - 0x4820` of the data file to EE `a1`; -1 while a read is active or before `0x2000`, else 0 |
| `0x2045` | the same into the internal 2 MiB SPU2 RAM at `a1`, size `(a2 - 0x34cb) & ~0x3f`; writes past 2 MiB are clipped and counted |
| `0x2050` | abort after the current chunk; 0 |
| `0x2051` | barrier; 0 |
| `0x2058` | starts the stream at sector `a0 - 0x4820` of the data file, interleaved in blocks of `a2` head sectors (audio, the SPU2 side's) and `a3` body sectors (the EE's); `a1` is the movie id (the table's volume); stops the BGM; -1 before `0x2000`, while a read is active or while a stream runs; `a3 = 0` means no interleave [I] |
| `0x2059` | delivers the next `a1` body sectors of the stream to EE `a0` (head sectors skipped) and sets bit 5; -1 without a stream; after a stop request it delivers nothing and sets bit 5. Synchronous: the IRX's worker sends them by SIF DMA and the EE polls bit 5 once a VBLANK, so finishing at once only looks like a fast drive [I] |
| `0x205a` | `a0 = 0`: stop request, 0; otherwise the stream goes idle and the answer is 1; both drop the movie audio still queued (0x63e) |
| `0x205e` | stores row `a0` (`a1..a5`) of the stream table (32 rows; the EE sends 0-27) |
| `0x6418` | the limb's key status of core 1's 24 voices, a byte each (libspu2 `SpuGetAllKeysStatus`, the IRX's FUN_00005610): 0 off, 1 keyed and sounding, 2 released but still sounding, 3 keyed but silent (the sample ended); the EE's voice allocator frees 0 and 3. Without a limb (or with `set_voices_idle`, `rt-boot --sound-voices-idle`) 64 zero bytes: every voice idle |
| `0x7128` | the common attributes (master volume, reverb): accepted and logged |
| `0x7240` | `SpuSetVoiceAttr` without a key-on on the current core: the bank's defaults (every voice) and the per-frame volume of a stage's ambient loop (sound ids 0x323/0x324, e.g. the street stage's train); voices 22/23 of core 0 are left to the BGM player |
| `0x7440` | `SpuSetVoiceAttr` and a key-on on core 1 (a sound starts) |
| `0x7f0f` | the byte-code (`@ C D E P Q \ ]`, 0xff ends) drives the BGM player (section 2a); an unknown byte stops the parse and is counted |
| others (`0xe621` too) | counted as unknown, the old result is returned (the IRX's behaviour) |

The sectors go through `rt_cdvd::Drive::sceCdRead` into a 0x48000-byte staging buffer (the
IRX's IOP buffer) and then to the EE sink or SPU2 RAM. A failed chunk is retried on the next
tick, 8 times at most (the IRX retries forever) [I]; then the read ends and `stats()` counts it.

## 2a. Sound (with `attach_spu2`)

`rspu2drv.md` section 3 ("BGM player", "The movie table") has the IRX's behaviour this
follows. `audio_tick()` is the IRX's sound tick (0x181c); rt-boot calls it once a VBLANK.

- Uploads (`0x2045`) reach the limb's RAM; `0x7440` sets voice attributes and keys on (core 1);
  `0x0005` keys on/off on the selected core.
- `@ t` starts row `t` of the `0x205e` table by its type: **1** streams it from the data file
  into the limb's stereo stream (voices 22/23 of core 0, 0x400-byte halves, 44.1 kHz; refilled
  0x40 sectors at a time while less than a second is queued, relooping from the row's loop
  point); **2** keys voices 22 and 23 of core 0 on at the IRX's fixed addresses 0x128040 and
  0x18a290 in the limb's RAM (the EE uploaded the track there; its ADPCM flags loop it); **3**
  asks the EE for each chunk (at most 0x40 sectors, one request at a time; sector 0 is the
  start of the EE's copy, the loop goes back to 0) and streams the answers like type 1. The
  playing track is not restarted; bit 7 cues a track until `@ t` without it; `@` is ignored
  while the movie stream runs. Other types are counted as `bgm_unplayed`, and so is type 3
  without a way to the EE.
- `C` and `]` stop (type 2 by key-off), `D` fades (a fade down below 5 stops), `E` sets the
  master level, `P`/`Q` stereo (voice 22 left, 23 right; the start state) / mono (both sides at
  65 %); the volume is `master * row volume * fade >> 14`.
- The movie (`0x2058`): the head sectors are held until `\ id`, then played, at most the
  table's audio bytes for `id` rounded up to 0x800 (without a table: until the first block
  that is not ADPCM); the stream stop `0x205a` drops what is still queued. The table's volume
  for the stream's id (0x3333 without one).

## 3. Tests

`rt_rspu2_tests` (ctest `rt_rspu2.*`): init magic, lookup, no disc and missing file; an EE
read in two chunks with a partial last sector and a guard byte after it; the status poll
loop as `io_task` runs it; SPU2 reads with the 64-byte rounding, an empty row and clipping;
abort; a read past the image; the sound commands; the byte-code and the stream commands; the
movie stream (`stream_feeds_ring`: 7 + 0x80 interleave, feeds across a block edge, a feed
past the image, a stop request, no interleave);
unknown commands; an end-to-end bind and calls through `rt_sif` (DMAC channels 5 and 6); the
limb driven by uploads, 0x7440, 0x0005 and a type-1 row (`sound_drives_limb`); a type-2 row
(`bgm_resident_type2`: voices, addresses, stereo/mono volumes, no restart, stop, cue, a movie
stopping it); a type-3 row end to end through `rt_sif` (`bgm_ee_type3`: the request words in the
notify area, SIF command 1 to the EE, the EE's `sceSifSendCmd(0, ...)` with the chunk, two
requests per pass, the loop to sector 0, a stray answer, an answer after a stop); and the
movie's audio (`movie_audio_bounded`: the table read from a made-up module on the disc, held
until `\`, 44.1 kHz, the bound, the stop, and the non-ADPCM end without a table).

## 4. Left

- 0x7128's common attributes (master volume, reverb), status bit 2; bit 4 on by default (a decision still open: it changes the simulation of the ending and the attract demo).
- The ring's own limits: types 1/3 keep about a second queued instead of the IRX's 512 KiB ring;
  the movie's head sectors wait for `\` in a buffer of that size.
- The stream's own end (the IRX's size table 0x9e94): the EE stops feeding at its own count.
- The IOP-to-EE callbacks (`_spuCB`).
- The EE side's local commands 0x8100-0x8600 and the 0x6xxx/0x7xxx buffer classes are the
  client's job (the host's `sceSpu2Remote`); this library only sees what reaches the server.
- Wiring into `rt_host` and real timing (chunks per frame) once the host integrates SIF.
