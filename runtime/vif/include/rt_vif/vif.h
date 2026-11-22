// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vif: the VIF0/VIF1 command interpreter of the native runtime.
//
// A Vif takes the quadwords DMAC channel 0 or 1 delivers (rt_dmac's RtDmacDevice.accept, with
// TTE tags) or the CPU writes to the VIF FIFO, decodes VIFcodes and their data, and acts only
// through a VifHost: VU micro and data memory (pointers the host lends, normally rt_mem's VU
// regions), MPG uploads (reported with address and size for the later VU AOT step), MSCAL /
// MSCALF / MSCNT start requests, the VU-busy query of FLUSHE/FLUSH/FLUSHA/MSCAL*/MPG, PATH2
// packets (DIRECT/DIRECTHL) and MSKPATH3 for rt_gif, and the VIF interrupt. No VU executes here.
//
// Stalls: when the VIF cannot go on (a VU or GIF wait, the i-bit interrupt, STOP, ForceBreak)
// accept() returns how many quadwords it consumed completely. A quadword it consumed only in
// part is remembered by its word offset and skipped on the next accept(), which rt_dmac makes
// with the same quadword (as ARMSX2's irqoffset, pcsx2/Vif_Transfer.cpp:58-110).
// Partial packets resume across calls: a VIFcode's data, an UNPACK or a DIRECT may be split
// over any number of transfers.
//
// Thread rule RT3/RT4: the guest thread owns the object; nothing here locks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "rt_dmac.h"
#include "rt_gif/gif.h"
#include "rt_mem.h"

namespace rt::host {
struct SnapAccess;
}

namespace rt::vif {

enum class VuMem : uint8_t { Code = 0, Data = 1 };
enum class Start : uint8_t { Mscal = 0, Mscalf = 1, Mscnt = 2 };

// GIF paths a FLUSH-type command waits for.
enum PathMask : uint32_t { kPath1 = 1u << 0, kPath2 = 1u << 1, kPath3 = 1u << 2 };

// The seam to the rest of the runtime. Defaults: no VU memory (writes dropped), VU never busy,
// GIF never busy, PATH2 takes everything.
class VifHost {
public:
	virtual ~VifHost() = default;
	// The VU memory the VIF writes (VU0 code/data 4 KiB, VU1 16 KiB). nullptr drops writes.
	virtual uint8_t* vu_memory(int unit, VuMem m, uint32_t& size) {
		(void)unit; (void)m; size = 0;
		return nullptr;
	}
	// An MPG finished: `bytes` bytes of micro code were written from byte address `addr`
	// (wrapping at the end of micro memory). Reported once per MPG command.
	virtual void mpg_upload(int unit, uint32_t addr, uint32_t bytes) { (void)unit; (void)addr; (void)bytes; }
	// VU0 for VIF0, VU1 for VIF1: running or stopped by a T bit (both make the VIF wait,
	// pcsx2/Vif0_Dma.cpp:13-23, Vif1_Dma.cpp:14-23).
	virtual bool vu_busy(int unit) { (void)unit; return false; }
	// Start the micro program at instruction index `pc` (byte address pc * 8); MSCNT passes
	// kContinue (the VU continues at its TPC).
	virtual void vu_start(int unit, Start kind, uint32_t pc) { (void)unit; (void)kind; (void)pc; }
	// An UNPACK finished: its command byte (0x60-0x7f: m, vn, vl), the first VU data byte
	// address written and the vector count NUM. For profiling (rt-boot --vu1-profile).
	virtual void unpack_done(int unit, uint8_t cmd, uint32_t addr, uint32_t num) {
		(void)unit; (void)cmd; (void)addr; (void)num;
	}
	// DIRECT/DIRECTHL data for GIF PATH2. Returns the qwords taken; fewer stalls the VIF (VGW)
	// and the rest is offered again on the next accept() or run().
	virtual size_t gif_path2(const rt::gif::Qword* q, size_t n, bool hl) { (void)q; (void)hl; return n; }
	// True while any path in `paths` has a packet queued or in progress.
	virtual bool gif_busy(uint32_t paths) { (void)paths; return false; }
	virtual void mskpath3(bool on) { (void)on; }
	// The VIF interrupt (INTC line 4 for VIF0, 5 for VIF1).
	virtual void irq(int unit) { (void)unit; }
	// A stall was cancelled by a register write (FBRST.STC): the owner should run the DMAC.
	virtual void resume(int unit) { (void)unit; }
};

inline constexpr uint32_t kContinue = 0xffffffffu;

// Why the VIF does not move.
enum class Stall : uint8_t {
	None = 0,
	WaitVu,      // FLUSHE/FLUSH/FLUSHA/MSCAL/MSCALF/MSCNT/MPG: the VU is busy (STAT.VEW)
	WaitGif,     // FLUSH/FLUSHA/MSCALF waiting for paths, or PATH2 took less (STAT.VGW)
	Irq,         // the i bit: STAT.VIS until FBRST.STC
	Stop,        // FBRST.STP: STAT.VSS until FBRST.STC
	ForceBreak,  // FBRST.FBK: STAT.VFS until FBRST.STC
};

// Register offsets inside a VIF's window (VIF0 0x10003800, VIF1 0x10003C00)
// [V pcsx2/Hw.h:125-168].
namespace reg {
inline constexpr uint32_t kStat = 0x000, kFbrst = 0x010, kErr = 0x020, kMark = 0x030,
                          kCycle = 0x040, kMode = 0x050, kNum = 0x060, kMask = 0x070,
                          kCode = 0x080, kItops = 0x090, kBase = 0x0a0, kOfst = 0x0b0,
                          kTops = 0x0c0, kItop = 0x0d0, kTop = 0x0e0, kR0 = 0x100, kR1 = 0x110,
                          kR2 = 0x120, kR3 = 0x130, kC0 = 0x140, kC1 = 0x150, kC2 = 0x160,
                          kC3 = 0x170;
}  // namespace reg

inline constexpr uint32_t kVif0Base = 0x10003800u, kVif1Base = 0x10003c00u;
inline constexpr uint32_t kVif0Fifo = 0x10004000u, kVif1Fifo = 0x10005000u;

// VIFn_STAT bits [V pcsx2/Vif.h:29-47, 85-103].
namespace stat {
inline constexpr uint32_t kVpsMask = 3u, kVew = 1u << 2, kVgw = 1u << 3, kMrk = 1u << 6,
                          kDbf = 1u << 7, kVss = 1u << 8, kVfs = 1u << 9, kVis = 1u << 10,
                          kInt = 1u << 11, kEr0 = 1u << 12, kEr1 = 1u << 13, kFdr = 1u << 23,
                          kFqcShift = 24;
}
// VIFn_FBRST and VIFn_ERR bits [V Vif.h:116-154].
namespace fbrst {
inline constexpr uint32_t kRst = 1u << 0, kFbk = 1u << 1, kStp = 1u << 2, kStc = 1u << 3;
}
namespace err {
inline constexpr uint32_t kMii = 1u << 0, kMe0 = 1u << 1, kMe1 = 1u << 2;
}

// VIFcode command numbers (bits 30:24) [V pcsx2/Vif_Codes.cpp:765-803].
namespace cmd {
inline constexpr uint8_t kNop = 0x00, kStcycl = 0x01, kOffset = 0x02, kBase = 0x03,
                         kItop = 0x04, kStmod = 0x05, kMskpath3 = 0x06, kMark = 0x07,
                         kFlushe = 0x10, kFlush = 0x11, kFlusha = 0x13, kMscal = 0x14,
                         kMscalf = 0x15, kMscnt = 0x17, kStmask = 0x20, kStrow = 0x30,
                         kStcol = 0x31, kMpg = 0x4a, kDirect = 0x50, kDirecthl = 0x51,
                         kUnpack = 0x60;
}

// Builds a VIFcode (tests and synthetic streams).
constexpr uint32_t code(uint8_t command, uint32_t num = 0, uint32_t imm = 0, bool irq = false) {
	return (irq ? 0x80000000u : 0u) | (uint32_t(command & 0x7f) << 24) | ((num & 0xffu) << 16) |
	       (imm & 0xffffu);
}
// UNPACK: vn 0-3 (S, V2, V3, V4), vl 0-3 (32, 16, 8, 5), masked (m), unsigned (usn), flg.
constexpr uint32_t unpack(uint32_t vn, uint32_t vl, uint32_t num, uint32_t addr, bool usn = false,
                          bool flg = false, bool masked = false, bool irq = false) {
	return code(uint8_t(0x60 | (masked ? 0x10 : 0) | ((vn & 3) << 2) | (vl & 3)), num,
	            (addr & 0x3ff) | (usn ? 0x4000u : 0u) | (flg ? 0x8000u : 0u), irq);
}

struct VifStats {
	uint64_t codes = 0;       // VIFcodes decoded
	uint64_t unpacks = 0;     // UNPACKs completed
	uint64_t qw_written = 0;  // VU data qwords written by UNPACK (protected lanes included)
	uint64_t mpg_bytes = 0;
	uint64_t direct_qw = 0;   // qwords handed to PATH2
	uint64_t vu_starts = 0;
	uint64_t errors = 0;      // unknown VIFcodes (ER1)
	uint64_t irqs = 0;
};

class Vif {
public:
	Vif(int unit, VifHost& host);  // unit 0 (VIF0) or 1 (VIF1)
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	Vif(const Vif&) = default;
	Vif& operator=(const Vif&) = default;

public:

	void reset();  // power-on: every register and internal state zeroed

	// DMA input: qwc quadwords at data (16 bytes each, little-endian words). `tag` = the DMAtag
	// of a TTE transfer: only its upper 64 bits (words 2 and 3) are VIF data. Returns the
	// quadwords consumed completely (0..qwc); fewer means the VIF stalled.
	uint32_t accept(const uint8_t* data, uint32_t qwc, bool tag = false);
	// CPU write to the VIF FIFO (0x10004000 / 0x10005000). Queued while stalled; run() drains.
	void fifo_write(const uint64_t q[2]);
	// The same as two 64-bit stores, low half (high = false) first.
	void fifo_write64(bool high, uint64_t v) {
		if (!high) {
			fifo_lo_ = v;
		} else {
			const uint64_t q[2] = {fifo_lo_, v};
			fifo_write(q);
		}
	}
	// Re-check wait stalls (VU done, GIF drained), flush pending PATH2 data and drain queued
	// FIFO writes. Returns true when the VIF can take data.
	bool run();

	uint32_t read32(uint32_t offset) const;  // offset inside the window (reg::k*)
	void write32(uint32_t offset, uint32_t v);

	int unit() const { return unit_; }
	Stall stall() const { return stall_; }
	bool stalled() const { return stall_ != Stall::None; }
	uint32_t stat() const;
	uint32_t row(int i) const { return row_[i & 3]; }
	uint32_t col(int i) const { return col_[i & 3]; }
	uint32_t pending_offset() const { return skip_; }  // words of the next qword already consumed
	bool busy() const { return state_ != St::Idle; }   // a VIFcode is in progress
	const VifStats& stats() const { return stats_; }

	// The registers, for a second unit that continues this one's stream elsewhere (rt-boot
	// --native-stage runs a copy of VIF1 on a worker thread). Only meaningful while idle (no
	// VIFcode in progress); set_regs leaves the decoder idle, with `skip` words of the next
	// offered qword taken as consumed (a stream entered in the middle of a qword).
	struct Regs {
		uint32_t stat = 0, err = 0, mark = 0, cl = 0, wl = 0, mode = 0, num = 0, mask = 0, code = 0;
		uint32_t itops = 0, base = 0, ofst = 0, tops = 0, itop = 0, top = 0;
		uint32_t row[4] = {}, col[4] = {};
		uint32_t skip = 0;
	};
	Regs regs() const;
	void set_regs(const Regs& r);

private:
	enum class St : uint8_t { Idle, Run };
	size_t process(const uint32_t* w, size_t n);
	bool step(const uint32_t* w, size_t n, size_t& i);  // true = command done
	void begin(uint32_t c);
	void finish();
	bool hard_stalled() const {
		return stall_ == Stall::Irq || stall_ == Stall::Stop || stall_ == Stall::ForceBreak;
	}
	bool wait_vu();
	bool wait_gif(uint32_t paths);
	bool flush_direct();
	void exec_micro(Start kind, uint32_t pc);
	void unpack_run();
	void write_lane(uint32_t& dest, uint32_t lane, uint32_t cycle, uint32_t data, bool masked, uint32_t mode);
	uint32_t mem_mask(VuMem m) const;

	int unit_;
	VifHost* host_;  // (a pointer: the snapshot assigns a Vif)
	// Registers.
	uint32_t stat_ = 0;  // MRK, DBF, VSS, VFS, VIS, INT, ER0, ER1, FDR (VPS/VEW/VGW/FQC computed)
	uint32_t err_ = 0, mark_ = 0, cl_ = 0, wl_ = 0, mode_ = 0, num_ = 0, mask_ = 0, code_ = 0;
	uint32_t itops_ = 0, base_ = 0, ofst_ = 0, tops_ = 0, itop_ = 0, top_ = 0;
	uint32_t row_[4] = {}, col_[4] = {};
	// Decoder state.
	St state_ = St::Idle;
	Stall stall_ = Stall::None;
	bool stop_pending_ = false;
	uint8_t cmd_ = 0;
	bool ibit_ = false;
	uint32_t left_ = 0;   // words of data still to come for the command in progress
	uint32_t pos_ = 0;    // STROW/STCOL lane; MPG byte address; UNPACK words buffered
	uint32_t start_ = 0;  // MPG start address
	bool data_phase_ = false;
	uint32_t skip_ = 0;   // words of the next offered qword already consumed
	// UNPACK.
	uint32_t up_addr_ = 0, up_num_ = 0, up_elems_ = 0;
	std::vector<uint8_t> up_buf_;
	// DIRECT.
	uint32_t dq_words_[4] = {};
	uint32_t dq_n_ = 0;
	std::vector<rt::gif::Qword> direct_out_;
	size_t direct_sent_ = 0;
	bool direct_hl_ = false;
	std::vector<uint32_t> fifo_;  // queued FIFO words (whole qwords)
	uint64_t fifo_lo_ = 0;
	std::vector<uint32_t> scratch_;
	VifStats stats_;
};

// ---------------------------------------------------------------------------------------
// Glue (src/glue.cpp): rt_dmac, rt_mem and rt_gif.

// One RtDmacDevice for channels 0 and 1 (either Vif may be null). Keep the port alive while
// the DMAC holds the device.
struct DmacPort {
	Vif* vif[2] = {nullptr, nullptr};
};
// An RtDmacDevice whose accept() feeds port.vif[ch] (RT_DMAC_XFER_TAG = the TTE tag).
RtDmacDevice make_dmac_device(DmacPort& port);

// Maps the VIF register window (0x400 bytes) and its FIFO (16 bytes) into `mem`. Returns 0, or
// -1 when a range is taken.
int attach_mmio(RtMem* mem, Vif& vif);

// A ready host on rt_mem's VU regions and rt_gif PATH2/MSKPATH3; the VU side through
// std::function hooks (empty = not busy / ignored).
class BasicHost : public VifHost {
public:
	BasicHost(RtMem* rt_mem, rt::gif::GifUnit* gif) : mem_(rt_mem), gif_(gif) {}
	std::function<bool(int)> on_vu_busy;
	std::function<void(int, Start, uint32_t)> on_vu_start;
	std::function<void(int, uint32_t, uint32_t)> on_mpg;
	std::function<void(int, uint8_t, uint32_t, uint32_t)> on_unpack;
	std::function<void(int)> on_irq, on_resume;

	uint8_t* vu_memory(int unit, VuMem m, uint32_t& size) override;
	void mpg_upload(int unit, uint32_t addr, uint32_t bytes) override {
		if (on_mpg) on_mpg(unit, addr, bytes);
	}
	bool vu_busy(int unit) override { return on_vu_busy && on_vu_busy(unit); }
	void unpack_done(int unit, uint8_t cmd, uint32_t addr, uint32_t num) override {
		if (on_unpack) on_unpack(unit, cmd, addr, num);
	}
	void vu_start(int unit, Start kind, uint32_t pc) override {
		if (on_vu_start) on_vu_start(unit, kind, pc);
	}
	size_t gif_path2(const rt::gif::Qword* q, size_t n, bool hl) override;
	bool gif_busy(uint32_t paths) override;
	void mskpath3(bool on) override;
	void irq(int unit) override {
		if (on_irq) on_irq(unit);
	}
	void resume(int unit) override {
		if (on_resume) on_resume(unit);
	}

private:
	RtMem* mem_;
	rt::gif::GifUnit* gif_;
};

}  // namespace rt::vif
