<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_ipu: the IPU as a temporary device

`rt_ipu` models the EE's image processing unit (MPEG-1/2 intra decode and colour conversion)
as a temporary emulated device. It is written for this project from
ISO/IEC 13818-2 (the Annex B tables in `src/vlc.h`, DC/AC decoding, dequantisation, the scans and
the inverse DCT of Annex A in `src/idct.h`), IEEE Std 1180-1990 (the IDCT's accuracy test) and
the public description of the IPU's registers and commands; behaviours the documents leave open
were taken from the previous device's outputs used as a black box (no source read). Public API:
`include/rt_ipu.h`. Tests: `tests/test_ipu.cpp` (`ctest -R rt_ipu`), synthetic bitstreams only.

**Equivalence status:** register traffic (IPU_CMD, IPU_CTRL, IPU_BP, IPU_TOP,
including the latched and stale values below), VDEC (every prefix of every table and picture
type), FDEC, SETIQ/SETVQ, CSC (all 2^24 YCbCr values, RGB32, dithered RGB16, thresholds), PACK
(RGB16, INDX4) and the scheduling of BDEC/IDEC (per-push and DMAC-level traces: BP, IFC/OFC, CBP,
ECD/SCD, BUSY, IRQ, channel registers) are identical to the previous device on black-box
harnesses. **The IDCT is not**, by design: `src/idct.h` is a separable
even/odd matrix transform from the definition, 16-bit weights, rounded once; it passes IEEE
1180's limits with a margin (overall mean square error about 0.0017 against the limit 0.02, test
`idct_ieee1180`) and is closer to the exact transform than the previous one (on IEEE 1180's input
0.17% of pixels off by one from the exact rounded result, the previous one 1.3%). Movie frames
therefore differ slightly from the previous build's (the game's own motion compensation carries
the difference through each group of pictures: in a recorded replay's title movie about 40% of
the channels differ, mean 0.6 and at most 23 of 255, invisible side by side), and so do state
hashes from the first decoded picture (VBLANK 180) and the guest clock from VBLANK 1779. The
simulation profile has the key `ipu=d102` so that builds before and after refuse to match
online. Streams the game never sends (an invalid macroblock address increment inside IDEC) may
also end differently from the previous device.

## What exists

- Registers at 0x10002000 (repeating every 0x100): `IPU_CMD` (DATA, and BUSY in bit 63 of a
  64-bit read while a VDEC/FDEC result is pending; for other commands a read shows the next 32
  stream bits), `IPU_CTRL` (writable mask `0x47f30000`, IDP 3 becomes 1, RST resets the device;
  IFC, OFC and CBP are computed on read; IDEC sets PCT to 1 and, at the slice end, CBP to 0x3F),
  `IPU_BP` (BP, IFC, FP), `IPU_TOP` (and its busy bit 63).
- FIFOs: channel 4 (toIPU) and channel 3 (fromIPU) as `RtDmacDevice`s (`rt_ipu_dmac_devices`,
  or `rt_ipu_attach`, which also maps the registers and the FIFO windows 0x10007000 (out) and
  0x10007010 (in) into `rt_mem`).
- Commands: BCLR, SETTH, IDEC (macroblock
  type, quantiser scale code, six intra blocks, CSC, optional dither to RGB16, address
  increments with escape and stuffing, end-of-slice start-code scan, TOP), BDEC (intra
  macroblocks: the 16-bit YCbCr output; non-intra macroblocks: the coded block pattern, the
  non-intra matrix and the residual as 16-bit values; the end-of-slice test is a step of its own
  after the output is drained), VDEC (all four tables: address increment, macroblock
  type for I/P/B/D pictures, motion code, dual-prime vector), FDEC, SETIQ (intra and non-intra
  matrices), SETVQ, CSC (RGB32 or dithered RGB16), PACK (RGB16 or INDX4 through the VQ CLUT).
- The decode path: the VLC tables (`src/vlc.h`, from Annex B), our integer IDCT, DC prediction,
  dequantisation of the signed value (an arithmetic shift) with the weight of each scan position,
  MPEG-1 oddification and escapes (MPEG-1 streams use table zero only), saturation, the zig-zag
  and alternate scans, BT.601 integer CSC (luma below 16 is black), the alpha thresholds and the
  4x4 dither.
- IRQ: the `irq` hook raises INTC_IPU (command end, BCLR, SETTH, reset).

## Scheduling

Each command runs in units (one macroblock, one CSC/PACK block, or a whole short command). A
unit is a transaction: the state is copied first; if the unit runs out of input it is restored
and the command waits with BUSY set; the next FIFO push or DMA transfer retries it. Running out
is a flag, not an exception: reads past the input see zero bits, the unit runs on to its end
(or returns early after a block, a CSC/PACK read or the end-of-slice scan) and `step()` then
restores the state, the output and the counts. A thrown exception per starved unit (about
three per movie macroblock) had cost about a fifth of the title movie's wall time. The
end-of-slice scan skips runs of zero bytes at once instead of one `dump(8)` each; byte-aligned
CSC/PACK/SETIQ/SETVQ reads are one copy. `RtIpuStats::out_hash` hashes every output quadword
in order (rt-boot prints it), so a change can be checked for identical decoded output. A unit
whose output is pending waits until channel 3 or FIFO reads have drained it, which stands in
for the hardware's wait on the output FIFO. Draining runs the next unit at once; the `output_ready` hook then asks the caller
to call `rt_dmac_run()` once the current DMAC call has returned.

Deviations [I]:
- The input buffer is 10 quadwords (FIFO 8 plus the internal 2). Since a unit is atomic, a
  macroblock longer than that would deadlock, so a starved unit with a full buffer grows the
  buffer to 8 quadwords past what it holds (`RtIpuStats.grown` counts it), and channel 4 keeps
  feeding it within the same transfer. The growth lasts only for that unit: once it ends, the
  limit is 10 again, so what is left fits the FIFO and the stream position the EE computes from
  channel 4's MADR and IPU_BP (IFC, FP, BP) is exact. A buffer that stayed grown (up to 26
  quadwords, IFC clamped at 15) put that position off by whole quadwords; the game's movie
  library reads IPU_BP about five times a macroblock, and its P/B pictures showed blocks from
  wrong places (test `bdec_long_mb_bp_position`).
- The FB bit skip happens inside the command's first unit, not at the command write.
- SGN biases the whole macroblock's RGB32 output.
- This device has no cycle model: commands run as their input arrives.
- Register values the documents leave open, as the previous device showed them (black box):
  IPU_TOP is latched, not live: a command's end sets it to the next 32 stream bits (missing bits
  read as zero) with bit 63 clear; a command that waits for input sets bit 63 and keeps the old
  word; a command between units (a macroblock or CSC/PACK block done, the next pending) shows 0
  with bit 63 set; BCLR and FIFO writes leave it alone. IPU_CMD (outside VDEC/FDEC) shows the next
  32 stream bits when that many are buffered, else the last word it showed or DATA.
- VDEC ends only with 32 bits buffered behind the decoded code (else it waits with BUSY); the
  slice-end test of BDEC and IDEC looks at 8 zero bits, not 23 (equal on valid streams, where
  no address increment starts with eight zeros).

## Left

- NEON for the IDCT and the CSC; after the changes above they are a few
  per cent of the movie, behind SoftGs's sprite drawing.
- Wiring into the runtime's INTC once that exists (the hook is there).
