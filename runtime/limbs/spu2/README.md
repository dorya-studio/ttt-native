<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_spu2: the SPU2 limb

A native model of the PS2 sound processor's voice path, written for this project from public
descriptions of the PlayStation SPU voice unit, which the SPU2 keeps (no emulator source was used):
the ADPCM block format and its five prediction filters, the ADSR registers and the envelope step
(step value shifted by 11 - shift, one step per 2^(shift - 11) ticks counted in a 15-bit
accumulator that never counts by less than 1, exponential increase four times slower above 0x6000,
exponential decrease scaled by the level), pitch stepping (0x1000 = 48 kHz, at most 0x3fff) and a
mixer that outputs 48 kHz stereo, signed 16-bit. The rewrite was held against the previous
implementation as a black box: every ADSR1 and ADSR2 value, all 256 ADPCM header bytes and random
whole-mixer runs give identical levels, phases, samples and key status.

- `Spu2::write_ram`, `set_voice_attr` (libspu2's 64-byte `SpuVoiceAttr`, parsed by
  `VoiceAttr::parse`), `key_on`, `key_off`, `active_mask`, `key_status` (libspu2's key-on bit and
  ENVX as 0x6418 reports them: 0 off, 1 on, 2 releasing, 3 keyed but silent): 2 cores x 24 voices on 2 MiB of RAM;
  block flags loop start / loop end / repeat.
- `stream_push` / `stream_set` / `stream_clear`: a stereo ADPCM stream (left and right in
  0x400-byte chunks) at the stream pitch (0xeb3 = 44.1 kHz), standing in for libspu2's SpuSt on
  voices 22/23 of core 0, which is how the game's RSPU2DRV.IRX plays BGM and movie audio. `mono` mixes both sides into both channels (the IRX's `Q` mode; it
  starts in stereo). The IRX's resident BGM (row type 2) uses the real voices 22/23 of core 0
  instead (`set_voice_attr`, `key_on`).
- `render(out, frames)`; `stats()` (frames, key-ons, stream bytes and frames, underruns, ADPCM
  blocks with a filter id above 4, clipping, peak, key-ons per voice, `restarts`: key-ons over a
  voice still sounding) and `rms(ch)`.

Driven by `rt_rspu2` (`Driver::attach_spu2`, `audio_tick`); `rt-boot --wav FILE` writes the
output, and `--window` plays it through SDL2 audio.

Not modelled yet [I]: reverb, noise, pitch modulation, IRQ address, Gaussian interpolation (linear
here), volume slides, DMA timing, the ENDX/voice status that 0x6418 returns.

Tests: `rt_spu2_tests` (ctest `rt_spu2.*`), hand-made ADPCM blocks only.
