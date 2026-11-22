<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_vu: the VU1 micro-mode interpreter (temporary)

`rt_vu` runs VU1 microprograms (upper and lower instruction pairs) where VU AOT does not
replace it. It is a **temporary emulated device**: correct enough for the runtime's
other devices to be tested end to end, not a reference. The reference emulator ARMSX2 (tag
2.8.4) is the specification; lines are cited against its `pcsx2/` folder. The code is
re-implemented, not copied.

## API (`include/rt_vu/vu.h`)

- `rt::vu::Vu1(VuHost&, micro, data, mem_size, regs)`: micro and data memory of `mem_size` bytes
  each (16 KiB for VU1, `kVu0MemSize` 4 KiB for VU0 micro mode, with that unit's address wrap),
  from rt_mem (`rt_mem_region(m, RT_MEM_VU1_CODE / RT_MEM_VU1_DATA, ...)`) or owned when
  `nullptr`; `regs` is an `RcEe` whose `vu0` is the register file, used in place (rt_host passes
  the EE context for VU0), or owned when `nullptr`. `reset()` touches only `RcEe::vu0`.
- `start(pc)` with an instruction index (as VIF MSCAL passes it) or `kContinue` (MSCNT),
  `run(max_cycles)` returns a `Stop` (`Ebit`, `Dbit`, `Tbit`, `Budget`, `Unknown`, `Idle`).
- `VuHost`: `xgkick(qwords, n)` receives one complete PATH1 packet (feed it to
  `rt::gif::GifUnit::push(Path::P1, ...)`, test `xgkick_rt_gif`); `vif_top()` / `vif_itop()`
  answer XTOP / XITOP from rt_vif's TOP / ITOP; `interrupt(tbit)` for a D/T stop.
- `regs()` is rc_abi.h's `RcVu0` (VF, ACC, VI0-15, control registers in PCSX2 `REG_*` order:
  16 STATUS, 17 MAC, 18 CLIP, 20 R, 21 I, 22 Q, 23 P, 26 TPC).

## Shared arithmetic

The FMAC ops (every ADD/SUB/MUL/MADD/MSUB form, bc/i/q/A, OPMULA/OPMSUB), MAX/MINI, ABS,
ITOF/FTOI, CLIP, DIV/SQRT/RSQRT, MOVE/MR32/MTIR/MFIR and the R ops call the translator's
Tier A helpers in `recomp/include/rc_helpers/vu0.h` on an internal `RcEe` whose `vu0` is the
VU1 register file, so VU0 macro mode and VU1 micro mode compute the same bits, MAC and
STATUS included [V recomp/include/rc_helpers/vu0.h:187-360]. The EFU (ESADD, ERSADD, ELENG,
ERLENG, ESUM, ERCPR, ESQRT, ERSQRT, EATAN, EATANxy, EATANxz, ESIN, EEXP) is
`recomp/include/rc_helpers/vu_efu.h`, shared with the translator's VU1 helpers: the VU User's
Manual's definitions, series and coefficients on `rc_fpu_mul` / `rc_fpu_addsub` /
`rc_fpu_divide` / `rc_fpu_sqrt_bits`.

## Tier C (`set_tier(Tier::C)`, rt-boot `--vu-tier c`)

The design allows VU hot paths in host SIMD (Tier C) with a measured mismatch rate. Tier A
(the default, and what every test but the `tier_c_*` ones runs) is the shared arithmetic above.
Tier C changes only the arithmetic; decode, pairing, branches, Q/P latency and XGKICK are the
same code:

- **FMAC** (every form `classify_upper` lists: ADD/SUB/MUL/MADD/MSUB and their bc/i/q/A forms,
  OPMULA/OPMSUB) as plain float32x4 in the compiler's vector types (NEON on arm64, SSE on
  x86-64). `run()` sets the host to round toward zero with denormals flushed (FPCR RMode=RZ and
  FZ on arm64, MXCSR RC/FTZ/DAZ on x86-64) and restores the mode on return and around every
  call out to the host (XGKICK, the D/T interrupt): XGKICK draws on SoftGs synchronously, and a
  first measurement that left SoftGs under round-toward-zero changed about 30% of the fight's
  pixels and lost the floor shadows. So the host's
  rounding is the EE adder/multiplier's chop and its flush. Operands of exponent field 255 (an
  ordinary binade on the VU, Inf/NaN on the host) are clamped to +-FLT_MAX first; an overflow
  under round-toward-zero is +-FLT_MAX, so no Inf or NaN is formed. MADD/MSUB round the product
  before the add (`fp contract(off)`). Every add first masks the smaller operand the way the
  EE adder aligns it (one guard bit, `rc_fpu_guard_mask`), so with round-toward-zero ADD/SUB
  give Tier A's words for normal operands and results (test `tier_c_add_matches_a`).
  Differences from Tier A that remain [I]: the multiplier's one-ULP deficit is not modelled
  (a last-bit difference in some products); overflow gives 0x7F7FFFFF, not 0x7FFFFFFF;
  MADD's product-stage sticky bits are not set.
- **Lazy MAC/STATUS:** an FMAC records its result words and dest (`PendingFlags`) instead of
  computing the flags. They are computed when an instruction reads them (FMAND/FMEQ/FMOR,
  FSAND/FSEQ/FSOR/FSSET, a Q result landing in STATUS) and whenever `run()` returns (so the
  EE sees current VU0 flags after a micro call). Z and S per selected lane, O for a lane at
  +-FLT_MAX, no U. The pair merge keeps the pending record aside like the registers (the lower
  op sees the flags from before the pair; the upper FMAC's flags win). STATUS's sticky field
  still gains every FMAC's Z/S/O: each FMAC ORs its per-lane cause bits into the pending
  record (three vector compares), reduced only when the flags are computed.
- **DIV/SQRT/RSQRT** by host divide and square root under the same modes, the D/I flags and
  the zero-divisor cases as `rc_vu0_fdiv`, with +-FLT_MAX for 0x7FFFFFFF. **EFU:** ESADD,
  ERSADD, ELENG, ERLENG, ESUM, ESQRT, ERSQRT, ERCPR on the host; EATAN, ESIN, EEXP keep the
  series.
- MAX/MINI, ITOF/FTOI, ABS, CLIP and the moves stay Tier A (integer work already).

The decode cache (both tiers): one `Decoded` entry per pair (E/D/T/I bits, the NOP and branch
tests, the FMAC kind, target, operand and registers), filled on first use and refilled when the
pair's two code words differ from the cached ones. An MPG upload (or an EE write to micro
memory) therefore re-decodes exactly the pairs it changed, with no hook into rt_vif; a hit costs
one two-word compare. `VuStats::decodes` counts the misses.

## AOT (`run_aot`)

`Vu1::run_aot(fn, max_cycles)` runs a function of a VU1 module (rc-vucodegen,
`recomp/include/rc_vu1_aot.h`) after `start()`: the function works
on this unit's registers and memories and takes and gives back the Q, P and deferred-flag state,
under Tier C's FP mode (XGKICK, XTOP and XITOP call back into this object, which switches the mode
around the host call as `run()` does). A function that ends at the E bit returns `Ebit`; one that
leaves early (`RC_VU1_EXIT`: the cycle budget at a backward branch, a JR to a pair it has no label
for) leaves TPC at the next pair and the interpreter runs the rest of `max_cycles`
(`VuStats::aot_exits`). `aot_usable()`: Tier C, FBRST.DE/TE off; the function must come from a
module for the unit's memory size (VU1: `rc_vu1_table`; VU0: `rc-vucodegen --vu0`'s
`rc_vu0_table`, 4 KiB, on the EE context's registers in place). rt_host picks the function
(`runtime/host/README.md`).

`run_aot_on(fn, s, max_cycles)` (VU0 micro mode) is the same on a state the caller keeps
between calls (`aot_state(s)` makes one): `s` holds Q, P, the deferred flags and the cycle and
pair counts while the unit is idle, the function runs on it in place, and only an early exit
hands it to the interpreter (`load_pipe`, `run`, `save_pipe`; `run_on(s, n)` is the interpreter
alone on such a state). The caller holds Tier C's FP mode (`fp_mode_enter`/`fp_mode_leave`);
nothing is copied and the mode is not switched per call. `rt_vu_aot.vu0_programs` runs its 300
programs this way too, with the full budget and with a 40-cycle one.

Measured on TTT (an M1, rt-boot Release, a scripted run into a fight)
[V command runs]: `--vu1-dump` over boot, movie, menus and the fight to VBLANK 3700 saw 16 VIF1
MPG uploads, each once (11,496 bytes, one micro image) and 8 start PCs; rc-vucodegen translated
all 8 (792 pairs, no rt_vu merge needed, 79 dead flag records). With the module, the
`--hash-vsyncs 3600 --vu-tier c` GS write hash is identical to rt_vu Tier C's
(0x7afa5ecb6eb0eef7), with 607,088 VU1 starts through AOT and 0 fallbacks or exits. `--gs metal`
fight, VBLANK 3300-3700: 12.8 VBLANK/s with rt_vu Tier C, 20.1 with AOT. What remains of VU
time in the fight is VU0 micro mode (VCALLMS, about 11 million calls to VBLANK 3700), still on
this interpreter at the time of that measurement.

**VU0 micro mode AOT** (measured on the same machine, build and script) [V command runs]:
`--vu0-dump` to VBLANK 3700 saw VU0's code arrive by VIF0 MPG only (4,200 uploads of 6 kinds,
3,080,304 bytes, the same overlays again and again; no image change without an MPG, so no EE
stores into VU0 micro memory), 2 micro images and 3 start PCs in each (0x0000, 0x0250, 0x0c30;
11,253,083 VCALLMS/VCALLMSR). `rc-vucodegen --vu0` translated all 6 (4 distinct functions after
the (hash, PC) merge, 487 pairs, no rt_vu merge needed, 43 dead flag records). With VU1 AOT on,
the `--gs count --vu-tier c --hash-vsyncs 3600` GS write hash is the same with and without the
VU0 module (0x7afa5ecb6eb0eef7, also rt_vu Tier C's), with 9,424,583 VU0 calls through AOT and
0 fallbacks, 0 exits, 5 verifies. `--gs metal --unpaced` fight, VBLANK 3300-3700: 18.8 VBLANK/s
with VU1 AOT only, 23.8 with VU0 AOT as well; all 11,253,083 calls to VBLANK 3700 through AOT,
0 fallbacks. In an 8 s sample of the main thread at VBLANK 3400 the translated VU1 code and its
helpers are about 22%, the GIF unit 10%, the translated VU0 code about 11%, VIF unpack 5%,
macro-mode COP2 (`rc_vu0_fmac` in the EE module) 4%, `run_aot`'s per-call set-up (state copy, FP
mode switch) 3% and `memcmp` (the per-call code check among others) 2%.

## GPU (an experiment, `gpu/`)

`rc-vucodegen --gpu` writes the GPU form of a VU1 module over
`recomp/include/rc_vu1_gpu.h`, Tier C on a GPU (round toward zero and flush emulated from exact
errors, so the results are rt_vu Tier C's bits). `gpu/vu_gpu.h` is the backend-neutral interface
(compile a source; run a batch of starts, one per thread, or a lifted loop, one iteration per
thread), `gpu/vu_gpu_metal.mm` the Metal backend. `rt-vu1-gpu-bench CAPTURE_DIR VU1_MODULE
GPU_MODULE` (Apple builds) replays an `rt-boot --vu1-capture` on the CPU (`run_aot`, which must
reproduce the capture), on the GPU, and compares registers, data memory and XGKICK packets word
for word; `--lift FILE` runs a lifted loop (a work-folder file defining `rc_lift_vertex`; the
module must export `rc_loop_hook_fn`, called where the loop is entered); the live-in test reruns
every start with the float, then the integer registers replaced by garbage; `--outline` keeps the
large helpers out of line (fast pipeline compile, slower code); `--cpu-only`, `--no-livein`,
`--only PC`, `--repeat N`. On TTT's fight VBLANK all 1,601 starts and 49,224 lifted-loop vertices
were bit-exact. The bench has no ctest entry (it needs a capture); `rt_vu_aot.gpu_programs`
checks the GPU form on the 300 random programs of `random_programs` (Metal builds; elsewhere it
passes without running): all programs without an EFU series op equal rt_vu Tier C.

**VU0 micro mode**: `rc-vucodegen
--vu0 --gpu` writes the GPU form of a VU0 module (dispatcher `rc_vu0_gpu_call`; the host defines
`RC_VU1_DMASK 0xff0u` before the helper header). `gpu/vu0_gpu.h` is a batch of VU0 calls, one per
thread and all in one dispatch, each on a 4 KiB data image shared by index (or one per call for
a program that stores); what crosses is chosen by register slot lists (41 qwords per file: VF0-31,
ACC, VI0-31 four to a qword; the other slots come from one base file). `gpu/vu0_gpu_metal.mm` is
the Metal backend (buffers kept between runs). `rt-vu0-gpu-bench CAPTURE_DIR VU0_MODULE
GPU_MODULE` (Apple builds) reads an `rt-boot --vu0-capture`: it prints how the calls are grouped
(sites, data images, VU1 starts and SPR_FROM transfers between calls), replays every call on the
CPU (`run_aot_on` on a kept state under Tier C's FP mode, as rt_host runs VU0) against the
capture, runs the same calls on 2-4 worker threads, finds per function the live-in registers
(garbage in one register at a time; whether the EE-visible outputs, `--outputs 20,22,24`, depend
on it, and whether its value is what the previous call wrote) and the written ones, then runs the
batch on the GPU with whole register files and with only the live-in slots up and the EE-visible
ones back, compared word for word (`--outline`, `--sort` by function, `--no-livein`, `--repeat
N`). On TTT's fight VBLANKs all 18,285 calls were bit-exact in both modes. `rt_vu_aot.gpu_vu0_programs`
runs `vu0_programs`' random programs through the VU0 GPU form (Metal builds): all without an EFU
series op equal rt_vu Tier C.

The GPU helpers rebuild round-toward-zero from the exact rounding error of each product and sum;
near the bottom of the range that error is subnormal and an M1 flushes it, so there the operands
are scaled by 2^64 and the result scaled back (`rc_g_mul`, `rc_g_add`; found on TTT's VU0
skinning, one unit in the last place in 9 of 18,285 calls before the fix).

## Behaviour and evidence

| Feature | Model | Evidence |
|---|---|---|
| Decode | `_UPPER_OPCODE`, `_UPPER_FD_xx`, `_LOWER_OPCODE`, `LowerOP`, `LowerOP_T3_xx` tables | [V VUops.cpp:3769-3929] |
| Pair order | upper and lower both read the pre-pair registers; a VF/ACC/flag both write keeps the upper result | [V VU1microInterp.cpp:92-160] |
| I bit | upper runs, then I = lower word | [V VU1microInterp.cpp:78-91] |
| Branches | target = TPC(+8) + imm11 * 8, one delay slot; a branch in a delay slot is queued as ARMSX2 does | [V VUops.cpp:1524-1543; VU1microInterp.cpp:184-198] |
| BAL/JALR link | (TPC + 8) / 8, or the first target + 8 inside a delay slot | [V VUops.cpp:1667-1703] |
| E bit | the next pair (delay slot) runs, then stop; Q and P are flushed | [V VU1microInterp.cpp:47-50, 200-216] |
| D / T bits | stop after this pair when FBRST.DE / TE (`set_debug_enables`) is set, one pair later on a branch; `interrupt()` | [V VU1microInterp.cpp:51-68, 178-182] |
| M bit | ignored (VU0/COP2 interlock only) | [T] |
| Q (FDIV) | result after 7 (DIV, SQRT) or 13 (RSQRT) cycles; WAITQ or a new divide stalls until it lands; STATUS D/I land with it | [V VUops.cpp:2489-2526] |
| P (EFU) | result after ARMSX2's per-op cycles (ESADD 11 ... EATAN 54); WAITP or a new EFU op stalls | [V VUops.cpp:2987-2999] |
| Loads/stores | LQ/SQ/LQI/SQI/LQD/SQD/ILW/ISW/ILWR/ISWR, addresses `& 0x3fff`, LQD through VI0 decrements the address | [V VUops.cpp:1204-1341] |
| Flag ops | FSAND/FSEQ/FSOR/FSSET, FMAND/FMEQ/FMOR, FCAND/FCEQ/FCOR/FCSET/FCGET | [V VUops.cpp:1416-1522] |
| XGKICK | `(VI[is] & 0x3ff) * 16`; tags walked to EOP with the 16 KiB wrap, sent at once | [V VUops.cpp:2067-2086] |
| XTOP / XITOP | from the host (rt_vif) | [V VUops.cpp:1965-1974, 2088-2097] |

## Simplifications (TEMPORARY)

- **FMAC pipeline:** results and MAC/STATUS/CLIP are visible to the next pair; ARMSX2 delays
  the flag registers by the 4-stage FMAC pipeline (`_vuTestPipes`, `fmacwritepos`) and stalls
  on read-after-write [V VU1microInterp.cpp:216-218]. Programs that read flags 1-3 pairs after
  the FMAC that set them, or rely on stall timing, differ. [I]
- **Cycles:** one pair = one cycle plus Q/P stalls; no FMAC hazard stalls, no XGKICK transfer
  timing (ARMSX2 moves 1 qword / 2 cycles in parallel, so data stored after an XGKICK can
  still reach the GS there, not here). [I]
- **VI backup:** ARMSX2's VI_BACKUP (a branch reading a VI written in the previous pair sees
  the old value) is not modelled. [I]
- **Merge:** the upper-wins rule compares register values, so an upper write of an unchanged
  value does not override a lower write of the same register; ARMSX2 also skips the lower
  op's other side effects (a store) on such a conflict. [I]
- **VU0:** micro mode runs on this interpreter (or its AOT, above) with 4 KiB memories in place
  (rt_host); the VU0 window onto VU1 registers (0x4000) is not here. XGKICK on VU0 (not a VU0
  instruction on the hardware) reads VU0's own 4 KiB with that wrap.
- **Speed:** the pair merge keeps aside only what an upper op can write (VF[fd], VF[ft], ACC,
  MAC, STATUS, CLIP), a pair with an upper or lower NOP skips it, and XGKICK reuses one packet
  buffer; the decode cache and Tier C are above.
- Not bit-checked against ARMSX2 by a reference run yet: the tests are hand-assembled
  synthetic microprograms with hand-computed results [?].

## Tests (`tests/test_vu.cpp`, ctest `rt_vu.*`)

vector_transform (MULA/MADDA/MADD chain), loop_branches (IBNE with delay slot), flags_mac_status,
clip_fcand, xgkick_packet (two tags, the 16 KiB wrap), xgkick_rt_gif (into a real GifUnit),
ebit_delay_slot, q_latency (DIV, WAITQ, MULq, divide by zero), efu_p (ESUM, ERCPR, ESADD,
MFP, WAITP), ibit_immediate, pair_read_old, xtop_itop, dbit_tbit, unknown_opcode, bal_jr, pair_merge_targets (the upper-wins merge on
fd, ft and unchanged values), vu0_in_place (4 KiB wrap, attached registers, reset scope);
Tier C: tier_c_fmac (the transform chain, the clamp rules, the chop, the host mode restored),
tier_c_host_mode_in_xgkick (the XGKICK callback runs in the host's mode),
tier_c_add_matches_a (500 random ADD/SUB vectors equal to Tier A), tier_c_lazy_flags (flags
where read, the pair merge, sticky bits of unread FMACs in both tiers), tier_c_div (DIV, RSQRT, divide by zero,
ESQRT, ERCPR), decode_cache (hits, a changed pair re-decoded, both tiers).

AOT (`tests/test_vu_aot.cpp`, ctest `rt_vu_aot.*`, generated C and modules under the build
folder's `vu/test-work/`): random_programs, vu0_programs (the random programs on VU0, across the
4 KiB code wrap, registers in place), hand_programs, code_hash.
