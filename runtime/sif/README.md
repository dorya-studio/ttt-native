<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_sif: the EE<->IOP SIF transport skeleton (first slice)

`runtime/sif/` is a game-free static library, C++20, with a C++ interface (`include/rt_sif.hpp`)
because its IOP side is meant to be swapped: a fake IOP in tests today, the planned `rt_iop`
later. It links `rt_mem` and `rt_dmac` and nothing else. Evidence tags: [V] verified (file:line,
command run), [I] inference, [T] background knowledge, [?] unknown. The `pcsx2/...` `file:line`
citations below are of the reference emulator ARMSX2 (tag 2.8.4) [V]. The behaviour was written
into our own code from those lines and from the SIF protocol as it is commonly described [T]. No
ARMSX2, Play!, ps2sdk or gsKit code was copied. Play! (`Source/ee/SIF.cpp`,
`Source/iop/Iop_SifMan*.cpp`) was not fetched for this slice, so every claim about the
command and RPC packet layouts is [T] and must be checked against it (planned).

## 1. Layers

| Layer | What it does |
|---|---|
| `Transport` | The SIF registers at `0x1000F200`-`0x1000F26F` (mapped through `rt_mem_map_io`), seen from both sides, and DMAC channels 5 (SIF0, IOP->EE) and 6 (SIF1, EE->IOP) as `RtDmacDevice`s. |
| `EeSifCmd` | Host HLE of the EE library: `init_cmd` (sceSifInitCmd), `send_cmd` (sceSifSendCmd), `add_cmd_handler` (sceSifAddCmdHandler), `get_sreg`/`set_sreg`, `init_rpc`, `bind_rpc`, `call_rpc` (blocking or `kRpcNowait`, with an end function), `check_stat_rpc`. Every packet moves through the DMAC; nothing is passed host-side. |
| `IopSifCmd` | A reference IOP side behind the `IopPort` interface: an IOP RAM of 2 MiB, the command buffer it publishes in SMCOM, the system commands, RPC servers that whoever plays the IOP registers (`register_server`), user command handlers, IOP->EE `send_cmd`, and `run()` (its SIFCMD thread: received packets are queued and handled only when `run()` is called, which is what makes `NOWAIT` testable). |

## 2. Registers

| Register | EE side | IOP side | Source |
|---|---|---|---|
| MSCOM `F200` | plain store | read-only | `pcsx2/HwWrite.cpp:159-162`, `pcsx2/IopMem.cpp:532-533` [V] |
| SMCOM `F210` | read-only [I] | plain store | `pcsx2/IopMem.cpp:535-537` [V] |
| MSFLG `F220` | write ORs | write clears | `pcsx2/HwWrite.cpp:164-166`, `pcsx2/IopMem.cpp:539-541` [V] |
| SMFLG `F230` | write clears | write ORs | `pcsx2/HwWrite.cpp:168-170`, `pcsx2/IopMem.cpp:543-545` [V] |
| CTRL `F240` | bit 8 follows the value; reads OR `0xF0000102` | bits 4-7 toggle as a group, bit 5 or 7 forces bits 12-15 to `0x2000`; reads OR `0xF0000002` | `pcsx2/HwWrite.cpp:172-194`, `pcsx2/HwRead.cpp:153`, `pcsx2/IopMem.cpp:547-562, 349` [V] |
| BD6 `F260` | plain store; reset `0x1D000060` | write clears | `pcsx2/HwWrite.cpp:199-203`, `pcsx2/Hw.cpp:35`, `pcsx2/IopMem.cpp:564-566` [V] |

The EE CTRL actions (bit 18 raises the IOP interrupt, bit 19 resets the IOP,
`pcsx2/HwWrite.cpp:173-190` [V]) are not modelled: they belong to `rt_iop` (planned).

## 3. DMA

- SIF1 (channel 6): source chain with CHCR.TTE; the upper 64 bits of each EE tag are the IOP
  tag: word 0 is the IOP address (bits 0-23) with IRQ (bit 31) and ERT (bit 30), word 1 the
  word count, masked to whole quadwords (`pcsx2/Sif1.cpp:85-89, 108-122`) [V]. A block whose
  IOP tag has IRQ or ERT ends with `IopPort::sif1_block_end` (`pcsx2/Sif1.cpp:122`) [V]. Data
  without a tag (TTE clear) is counted in `sif1_untagged` and dropped [I].
- SIF0 (channel 5): destination chain. `Transport::iop_send` queues one EE destination tag
  (END with IRQ for a command packet, CNT for data a packet will follow) plus the data, runs
  the DMAC, then calls `deliver()`, which hands finished END blocks to the EE listener outside
  the DMAC callbacks (the integrator wires `RtDmacHooks.channel_end` to
  `Transport::dmac_channel_end`). The EE re-arms channel 5 before each handler runs.
- The real FIFO sizes, the IOP DMA channels 9 and 10 and their timing are not
  modelled: the transfer is instant [I].

## 4. Command and RPC packets [T]

A packet is 16 to 112 bytes in whole quadwords and starts with a 16-byte header: psize (bits
0-7) and the extra data size (bits 8-31), the extra data's destination, the command id, an
option word. System ids `0x80000000`-`0x8000000F` index a 16-entry table, other ids a user
table (32 entries by default). Implemented system commands: CHANGE_SADDR (`0x80000000`, the
EE's receive buffer, sent by `init_cmd`), SET_SREG (`0x80000001`, IOP->EE), RESET
(`0x80000003`, counted by the IOP side, then passed to a handler added with `add_cmd_handler`:
`runtime/iop/README.md`'s reboot), RPC_END (`0x80000008`), RPC_BIND (`0x80000009`) and
RPC_CALL (`0x8000000A`). INIT_CMD (`0x80000002`) and RPC_RDATA (`0x8000000C`) have ids only.
The payload layouts after the header are ours (documented in `src/sif.cpp`), not yet checked
against Play! or ARMSX2.

- **The console's layouts** (checked against the game's own libsif at 0x406a08
  `_request_end`, 0x406d78 `sceSifBindRpc`, 0x406f48 `sceSifCallRpc` [V]): after the header,
  `rec_id`, `pkt_addr`, `rpc_id` (+16, +20, +24), then BIND: client +28, sid +32; CALL: client
  +28, fno +32, ssize +36, receive +40, rsize +44, mode +48, server +52; END: client +28, the cid
  answered +32, server +36, buff +40, cbuff +44 (the IOP echoes the request's first three words).
  INIT_CMD (`0x80000002`) with opt 0 carries the EE receive buffer at +16 (as CHANGE_SADDR, which
  `sceSifInitCmd` sends after an IOP reboot); with opt 1 (`sceSifInitRpc`) the IOP answers
  SET_SREG index 0 = 1, which the EE polls [V 0x406038, 0x406708; T for the IOP side].
- `IopSifCmd::binds()` and `rpc_calls()` count bind requests (and unbound answers) per server and
  calls per server and function, for reports.
- `init_cmd` returns -1 until the IOP has set SMFLG.CMDINIT (`0x20000`); it then reads the
  IOP's command buffer from SMCOM and sets MSFLG.CMDINIT.
- `bind_rpc` answers with server 0 while the server is not registered, so the game's own loop
  (bind, check `server`, delay, bind again) works (test `bind_retries_until_registered`).
- A blocking call drives `set_wait_hook` (the IOP's thread in tests) up to 1024 times and
  returns -1 if nobody answers. Real `sceSifBindRpc`/`sceSifCallRpc` block on a semaphore; with
  `rt_kernel` that becomes a guest wait (planned).
- Client state lives host-side in `RpcClient`; mirroring it into the guest's
  `SifRpcClientData` in EE memory (what translated code reads) is planned.

## 5. Tests

`tests/test_sif.cpp`, 9 ctest entries (`rt_sif.*`), synthetic payloads only: register
semantics from both sides, init waiting for the IOP, SREG get/set over SET_SREG, user command
handlers both ways with extra data, bind and call of a fake server, bind retries until the
server registers, NOWAIT calls with end functions and two clients in flight, a blocking bind
with no IOP, the RESET command. Run on macOS arm64 (Apple clang) with ASan and UBSan: 9 of 9 [V].

## 6. Left (planned)

- `rt_iop` behind `IopPort`; the CTRL reset and interrupt actions; the IOP DMA channels.
- Guest-memory `SifRpcClientData`/`SifRpcServerData` and semaphores through `rt_kernel`.
- RPC_RDATA (sceSifGetOtherData), INIT_CMD semantics, sceSifRemoveCmdHandler, SIF2.
- Packet layouts checked against Play! (`Source/ee/SIF.cpp`) with file:line evidence.
- A blocking request made from inside an EE command handler while `deliver()` is running
  cannot complete (the outer loop owns delivery) [I].
