<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_pad: libpad and libmtap HLE

`include/rt_pad/pad.h`, `src/pad.cpp`, `tests/test_pad.cpp` (7 ctest entries `rt_pad.<name>`).
The translated game's `scePad*` and `sceMtap*` calls are forwarded to an `rt::pad::Pad` instead
of libpad's SIF RPC to padman. Nothing here reads guest memory except through the DMA buffer
pointer the stub passes to `PortOpen` (a host pointer to the game's 256-byte buffer). No stubs
or syscall wiring exist yet (planned with the IOP/SIF layer).

## Behaviour and evidence

- **Port state** (`GetState`): `PortOpen` puts the slot in FINDPAD (1); the next `Vsync()`
  makes it STABLE (6) when a pad is connected, else DISCONN (0). Hot-unplug goes to DISCONN,
  re-plug goes FINDPAD then STABLE. State values [T libpad.h]; STABLE = 6
  [V Play! `Source/iop/Iop_PadMan.cpp` PDF_InitializeStruct0, `SetState(6)`; Play! read
  2026-10-31 at commit 1f272327].
- **Commands** `SetMainMode`, `SetActAlign`, `EnterPressMode`, `ExitPressMode` need STABLE, set
  EXECCMD (5) and request state BUSY (2), and complete at the next `Vsync()` (COMPLETE 0, or
  FAILED 1 if the pad left). Real pads take a few frames [I]; one vsync keeps tests exact.
  `lock == 3` records the lock; there is no analog button to lock yet.
- **Modes**: a DualShock 2 starts digital (0x41) [I]; analog 0x73; analog with pressure 0x79
  [V ARMSX2 `pcsx2/SIO/Pad/PadTypes.h:35-39`]. `InfoMode`: CURID = mode >> 4 (4 or
  7), CUREXID = 4 or 7, CUROFFS = 0 or 1, TABLE with offs -1 = 2 modes, 0 = 4, 1 = 7
  [T libpad.h terms]. `EnterPressMode` is refused in digital mode [I].
- **Data** (`Read`, 32 bytes, returns 4/8/20 valid bytes = 2 + 2 x (mode & 0xF) [I]):
  `[0]` 0, `[1]` mode byte, `[2..3]` buttons active low (game mask = `~(d[2] | d[3] << 8)`),
  `[4..7]` rx, ry, lx, ly [V Play! `Iop_PadMan.cpp` PDF_SetAxisState, axisIndex {6, 7, 4, 5}
  for ljoy_h, ljoy_v, rjoy_h, rjoy_v]; `[8..19]` pressures in the order right, left, up, down,
  triangle, circle, cross, square, L1, R1, L2, R2, zero unless the button is pressed
  [V ARMSX2 `pcsx2/SIO/Pad/PadDualshock2.cpp:279-302`; poll byte n lands in data
  n-1, buttons are poll bytes 3-4 at `:219-222`]. Button bit order [V `PadDualshock2.h`
  bitmaskMapping]; masks [T libpad.h].
- **DMA buffer**: both 128-byte halves are written in the libpad 2.x ("EX") layout
  [V Play! `Source/iop/Iop_PadMan.h:72-95`, PADDATAEX]: data at 0x00, mode table 0x50, frame
  0x58, length 0x60, mode ok 0x64, current mode 0x65, number of modes 0x68, current offset
  0x69, state 0x70, request state 0x71, ok 0x72. Both halves carry the same frame [I]; the
  older 64-byte layouts (Play! PADDATA, PADDATA80) are not written [?: which one the game's
  libpad uses is a question for the analyzer, not for this library].
- **Rumble**: `InfoAct(-1)` = 2 motors; motor 0 is on/off, motor 1 takes a byte (ACTSIZE 0/1,
  ACTCURR 10/20) [T]. `SetActDirect` maps bytes through the `SetActAlign` table (0 = small,
  1 = large, 0xFF = unused) and calls the callback only on change; the small motor is on/off
  [V `PadDualshock2.cpp` Poll, "Small motor on the PS2 is either on full power or zero
  power"]. `PortClose` and unplug stop both motors.
- **Multitap**: no multitap is ever connected. `MtapInit` and `MtapPortOpen` succeed,
  `MtapGetConnection` = 0, `GetSlotMax` = 1, and slots 1-3 still open (return 1) and stay
  DISCONN, so a game that opens (0,0), (1,0), (0,1), (0,2), (0,3) and exits on any failure
  keeps running [I; tested by `multitap_slots`].

## Planned

- The `scePad*` and `sceMtap*` stubs over rc_abi (argument registers, guest addresses).
- The analog button and its lock, multi-frame command latency, the older buffer layouts.
