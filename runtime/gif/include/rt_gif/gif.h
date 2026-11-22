// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gif: the GIF unit and the GS privileged register file of the native runtime.
//
// The GIF takes GS packets from PATH1 (VU1 XGKICK), PATH2 (VIF1 DIRECT/DIRECTHL) and PATH3
// (GIF DMA channel 2), arbitrates between them at packet boundaries (and, in intermittent
// mode, inside PATH3 IMAGE data), parses GIFtags (PACKED, REGLIST, IMAGE, and the disabled
// mode that behaves like IMAGE), expands PACKED data into GS register writes and hands the
// result to a GsSink: a stream of decoded register writes and image transfer chunks. The sink
// is the seam to the GS limb (limb `gs`, `GsBackend`); nothing here
// rasterises. GsPrivRegs is the 0x12000000 window (PMODE ... BGCOLOR, CSR, IMR, BUSDIR,
// SIGLBLID) with CSR's write-1-to-clear semantics and the GS interrupt.
//
// Besides the decoded stream, the unit can hand a GsRawSink the arbitrated packets themselves
// (tags and data qwords as the paths delivered them, in the order the GIF moves them): a GS that
// parses GIF packets itself (ARMSX2's GSState::Transfer in the development-only rt_gs_hw,
// runtime/limbs/gs-pin) takes those
// instead of re-packed writes. With decoding off the unit only walks the tags (arbitration,
// PATH3 masking and slicing, SIGNAL/FINISH/LABEL and their CSR effects) and emits no GsWrite.
//
// Thread rule RT3/RT4: the guest thread owns both objects and is the only producer of GS
// packets; nothing here locks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace rt::host {
struct SnapAccess;
}

namespace rt::gif {

struct Qword {
	uint64_t lo = 0, hi = 0;
};

enum class Path : uint8_t { None = 0, P1 = 1, P2 = 2, P3 = 3 };

// GS general register addresses (GS User's Manual; [V pcsx2/GS/GSRegs.h:85-139]).
namespace reg {
inline constexpr uint8_t kPrim = 0x00, kRgbaq = 0x01, kSt = 0x02, kUv = 0x03, kXyzf2 = 0x04,
                         kXyz2 = 0x05, kTex0_1 = 0x06, kTex0_2 = 0x07, kClamp1 = 0x08,
                         kClamp2 = 0x09, kFog = 0x0a, kXyzf3 = 0x0c, kXyz3 = 0x0d,
                         kTex2_1 = 0x16, kTex2_2 = 0x17, kTexflush = 0x3f, kBitbltbuf = 0x50,
                         kTrxpos = 0x51, kTrxreg = 0x52, kTrxdir = 0x53, kHwreg = 0x54,
                         kSignal = 0x60, kFinish = 0x61, kLabel = 0x62;
}  // namespace reg

// PACKED register descriptors (the REGS nibbles); 0x0-0xd name the register of the same
// address except 0x0b, which writes nothing [V GS/GSRegs.h:50-65, GSState.cpp:1352-1364].
namespace desc {
inline constexpr uint8_t kAd = 0x0e, kNop = 0x0f, kInvalid = 0x0b;
}

// How a write came about.
enum WriteFlags : uint32_t {
	kFromPacked = 1u << 0,   // a PACKED expansion of a descriptor other than A+D
	kFromAd = 1u << 1,       // PACKED A+D: address in bits 71:64
	kFromReglist = 1u << 2,  // REGLIST: the 64-bit word unchanged
	kFromPre = 1u << 3,      // the tag's PRIM field (PRE = 1 in PACKED mode)
	// TEX0_n / TEX2_n side effect: by CLD (and CBP0/CBP1) the GS reloads the CLUT buffer from
	// CBP [V GS/GSClut.cpp:147-185, GSState.cpp:3079-3096, 3268-3280]. The flag reports what
	// the write implies; the limb performs the load.
	kClutLoad = 1u << 4,
};

struct GsWrite {
	uint8_t reg = 0;
	uint64_t value = 0;
	Path path = Path::None;
	uint32_t flags = 0;
};

// The consumer seam (limb `gs`). Default methods do nothing.
class GsSink {
public:
	virtual ~GsSink() = default;
	virtual void gs_write(const GsWrite& w) = 0;
	// IMAGE (and disabled-mode) data: `qwords` 128-bit words for the host->local transfer
	// that BITBLTBUF/TRXPOS/TRXREG/TRXDIR set up. Chunks of one tag arrive in order.
	virtual void gs_image(Path p, const Qword* data, size_t qwords) = 0;
	// The tag with EOP = 1 of a packet finished on `p`.
	virtual void gs_packet_end(Path p) { (void)p; }
	// A privileged register write (offset within the 0x12000000 window, e.g. 0x0070 DISPFB1).
	virtual void gs_priv_write(uint32_t offset, uint64_t value) { (void)offset; (void)value; }
};

// The raw packet seam: qwords of one path exactly as the GIF moved them to the GS, tags
// included. Spans of one path arrive in order; a packet may be split across calls (an open
// packet waiting for data, a SIGNAL stall, a PATH3 IMAGE slice), and spans of different paths
// interleave only where the GIF arbitrates. The pointer is valid only during the call.
class GsRawSink {
public:
	virtual ~GsRawSink() = default;
	virtual void gs_raw(Path p, const Qword* data, size_t qwords) = 0;
};

// A GIFtag (EE User's Manual, GIF; [V pcsx2/Gif_Unit.h:28-105]).
struct GifTag {
	enum Flg : uint8_t { kPacked = 0, kReglist = 1, kImage = 2, kDisabled = 3 };
	uint32_t nloop = 0;  // bits 14:0
	bool eop = false;    // bit 15
	bool pre = false;    // bit 46
	uint32_t prim = 0;   // bits 57:47
	uint8_t flg = 0;     // bits 59:58
	uint32_t nreg = 16;  // bits 63:60, 0 means 16
	uint64_t regs = 0;   // bits 127:64, four bits per descriptor
	uint8_t reg(uint32_t i) const { return uint8_t((regs >> (4 * (i & 15))) & 0xf); }
	static GifTag parse(const Qword& q);
	static Qword make(uint32_t nloop, bool eop, uint8_t flg, uint32_t nreg, uint64_t regs,
	                  bool pre = false, uint32_t prim = 0);
	// Data qwords that follow the tag: PACKED nloop*nreg, REGLIST ceil(nloop*nreg/2),
	// IMAGE nloop [V Gif_Unit.h:82-104].
	uint32_t data_qwords() const;
};

// PACKED expansion of one data qword for descriptor `d` (not A+D or NOP). Returns false when
// the descriptor writes nothing (0x0b). `q_latch` is the GS-internal Q: ST stores it and
// RGBAQ outputs it; the GIF sets it to 1.0f at every tag with NLOOP > 0
// [V GS/GSState.cpp:2106-2210, 5114-5123].
// (Inline: the render front end expands every vertex qword through it.)
inline bool expand_packed(uint8_t d, const Qword& in, uint32_t& q_latch, uint8_t& out_reg, uint64_t& out_value) {
	const uint64_t lo = in.lo, hi = in.hi;
	auto bits = [](uint64_t w, int at, int n) { return (w >> at) & ((n == 64) ? ~0ull : ((1ull << n) - 1)); };
	switch (d) {
		case 0x00:  // PRIM: bits 10:0
			out_reg = reg::kPrim;
			out_value = lo & 0x7ff;
			return true;
		case 0x01: {  // RGBA: R 7:0, G 39:32, B 71:64, A 103:96; Q from the latch [V GSState.cpp:2110-2118]
			const uint64_t r = bits(lo, 0, 8), g = bits(lo, 32, 8), b = bits(hi, 0, 8), a = bits(hi, 32, 8);
			out_reg = reg::kRgbaq;
			out_value = r | (g << 8) | (b << 16) | (a << 24) | (uint64_t(q_latch) << 32);
			return true;
		}
		case 0x02:  // STQ: S 31:0, T 63:32 to ST; Q 95:64 to the latch [V GSState.cpp:2120-2142]
			out_reg = reg::kSt;
			out_value = lo;
			q_latch = uint32_t(hi);
			return true;
		case 0x03:  // UV: U 13:0, V 45:32 [V GSState.cpp:2144-2149]
			out_reg = reg::kUv;
			out_value = bits(lo, 0, 14) | (bits(lo, 32, 14) << 16);
			return true;
		case 0x04:    // XYZF2: X 15:0, Y 47:32, Z 91:68, F 107:100; ADC (bit 111) -> XYZF3
		case 0x0c: {  // [V GSState.cpp:2161-2178, 5694-5697; GSRegs.h:1070]
			const bool adc = d == 0x0c || ((hi >> 47) & 1);
			out_reg = adc ? reg::kXyzf3 : reg::kXyzf2;
			out_value = bits(lo, 0, 16) | (bits(lo, 32, 16) << 16) | (bits(hi, 4, 24) << 32) |
			            (bits(hi, 36, 8) << 56);
			return true;
		}
		case 0x05:    // XYZ2: X 15:0, Y 47:32, Z 95:64; ADC (bit 111) -> XYZ3
		case 0x0d: {  // [V GSState.cpp:2180-2194]
			const bool adc = d == 0x0d || ((hi >> 47) & 1);
			out_reg = adc ? reg::kXyz3 : reg::kXyz2;
			out_value = bits(lo, 0, 16) | (bits(lo, 32, 16) << 16) | (bits(hi, 0, 32) << 32);
			return true;
		}
		case 0x06: case 0x07: case 0x08: case 0x09:  // TEX0_1/2, CLAMP_1/2: the low 64 bits
			out_reg = d;
			out_value = lo;
			return true;
		case 0x0a:  // FOG: F 107:100 to FOG 63:56 [V GSState.cpp:2196-2199]
			out_reg = reg::kFog;
			out_value = bits(hi, 36, 8) << 56;
			return true;
		default:  // 0x0b writes nothing; A+D and NOP are handled by the caller
			return false;
	}
}

// ---------------------------------------------------------------------------------------
// GS privileged registers (the 0x12000000 window), [V pcsx2/GS.h:25-213,
// GS.cpp:32-331, Hw.h:333-353].
class GsPrivRegs {
public:
	// The snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

	static constexpr uint32_t kBase = 0x12000000u;
	enum Offset : uint32_t {
		kPmode = 0x0000, kSmode1 = 0x0010, kSmode2 = 0x0020, kSrfsh = 0x0030, kSynch1 = 0x0040,
		kSynch2 = 0x0050, kSyncv = 0x0060, kDispfb1 = 0x0070, kDisplay1 = 0x0080,
		kDispfb2 = 0x0090, kDisplay2 = 0x00a0, kExtbuf = 0x00b0, kExtdata = 0x00c0,
		kExtwrite = 0x00d0, kBgcolor = 0x00e0, kCsr = 0x1000, kImr = 0x1010, kBusdir = 0x1040,
		kSiglblid = 0x1080,
	};
	// CSR bits.
	static constexpr uint64_t kSignal = 1u << 0, kFinish = 1u << 1, kHsint = 1u << 2,
	                          kVsint = 1u << 3, kEdwint = 1u << 4, kFlush = 1u << 8,
	                          kReset = 1u << 9, kNfield = 1u << 12, kField = 1u << 13;
	static constexpr uint32_t kRev = 0x1b, kId = 0x55;  // [V GS.h:141-146]
	static constexpr uint32_t kImrReset = 0x7f00;       // masks set, bits 13-14 read 1

	explicit GsPrivRegs(GsSink* sink = nullptr);
	void reset();
	// Raises INTC line 0 (GS). Called once per interrupt edge that IMR does not mask.
	void set_irq(std::function<void()> fn) { irq_ = std::move(fn); }
	// Called when a CSR.SIGNAL write releases a stalled GIF.
	void set_on_signal_release(std::function<void()> fn) { on_release_ = std::move(fn); }
	// Called on a BUSDIR write with its bit 0 (GIF_STAT.DIR).
	void set_on_busdir(std::function<void(bool)> fn) { on_busdir_ = std::move(fn); }

	uint64_t read64(uint32_t addr) const;
	uint32_t read32(uint32_t addr) const;
	void write64(uint32_t addr, uint64_t v);
	void write32(uint32_t addr, uint32_t v);

	// From the timing model (rt_time): the GS vsync with the field it reports, HBLANK start.
	void vsync(uint8_t field);
	void hsync();
	// From the limb: rectangle area write termination.
	void edw();
	// From the GIF (A+D SIGNAL/FINISH/LABEL). signal() returns false when CSR.SIGNAL is still
	// set: the GIF stalls until the CPU writes CSR.SIGNAL = 1 [V Gif_Unit.cpp:59-80].
	bool signal(uint32_t id, uint32_t mask);
	void finish();     // FINISH written: CSR.FINISH rises when the GIF goes idle
	void gif_idle();   // the GIF has no packet in progress
	void label(uint32_t id, uint32_t mask);
	bool signal_stalled() const { return sig_queued_; }
	void set_fifo_empty(bool e) { fifo_empty_ = e; }

	uint64_t csr() const;
	uint32_t imr() const { return imr_; }
	uint64_t siglblid() const { return siglblid_; }
	uint64_t display_reg(uint32_t offset) const { return regs_[(offset >> 4) & 0xf]; }
	uint32_t irq_count() const { return irqs_; }

private:
	void raise(uint64_t bit, uint32_t mask_bit);
	GsSink* sink_;
	std::function<void()> irq_, on_release_;
	std::function<void(bool)> on_busdir_;
	uint64_t regs_[16] = {};
	uint64_t csr_ = 0;  // SIGNAL..EDWINT, FIELD
	uint32_t imr_ = kImrReset;
	uint64_t busdir_ = 0;
	uint64_t siglblid_ = 0;  // SIGID bits 31:0, LBLID 63:32
	bool sig_queued_ = false;
	uint64_t sig_data_ = 0;
	bool finish_pending_ = false;
	bool finish_fired_ = false;
	bool fifo_empty_ = true;
	uint32_t irqs_ = 0;
};

// ---------------------------------------------------------------------------------------
// The GIF unit. Registers at 0x10003000 (EE User's Manual, GIF; [V pcsx2/Gif.h:85-281]).
class GifUnit {
public:
	enum Addr : uint32_t {
		kCtrl = 0x10003000, kMode = 0x10003010, kStat = 0x10003020, kTag0 = 0x10003040,
		kTag1 = 0x10003050, kTag2 = 0x10003060, kTag3 = 0x10003070, kCnt = 0x10003080,
		kP3cnt = 0x10003090, kP3tag = 0x100030a0,
	};
	// GIF_STAT bits [V Gif.h:125-142].
	static constexpr uint32_t kM3r = 1u << 0, kM3p = 1u << 1, kImt = 1u << 2, kPse = 1u << 3,
	                          kIp3 = 1u << 5, kP3q = 1u << 6, kP2q = 1u << 7, kP1q = 1u << 8,
	                          kOph = 1u << 9, kApathShift = 10, kDir = 1u << 12, kFqcShift = 24;

	GifUnit(GsSink& sink, GsPrivRegs& priv);  // registers callbacks on `priv`
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	GifUnit(const GifUnit&) = default;
	GifUnit& operator=(const GifUnit&) = default;

public:

	// Producers queue data on a path; run() moves it to the sink. PATH1 data is one XGKICK
	// packet; `hl` marks VIF1 DIRECTHL, which never takes a PATH3 IMAGE slice.
	void push(Path p, const Qword* data, size_t qwords, bool hl = false);
	// Arbitrate and process until nothing can move. Returns the qwords consumed.
	size_t run();

	// The raw packet output (nullptr: none) and whether the decoded stream (GsSink::gs_write,
	// gs_image) is produced as well. Default: no raw output, decoding on. gs_packet_end and the
	// privileged writes reach the GsSink either way.
	void set_output(GsRawSink* raw, bool decode) {
		raw_ = raw;
		decode_ = decode;
	}
	bool decoding() const { return decode_; }

	// VIF1 MSKPATH3 (GIF_STAT.M3P) [V Vif_Codes.cpp:516].
	void set_mskpath3(bool on) { m3p_ = on; }
	void set_dir(bool gs_to_ee) { dir_ = gs_to_ee; }

	uint32_t read32(uint32_t addr) const;
	void write32(uint32_t addr, uint32_t v);
	uint32_t stat() const;

	size_t pending(Path p) const { return path(p).q.size(); }
	bool idle() const;              // no packet in progress, nothing queued
	Path active() const { return Path(apath_); }
	uint64_t packets(Path p) const { return path(p).packets; }

private:
	enum class St : uint8_t { Idle, Packed, Reglist, Image };
	enum class Step : uint8_t { Done, NeedData, Stalled, Slice };
	// A FIFO of qwords in one vector: data() is contiguous, so spans reach the sinks as they are.
	class Fifo {
	public:
		size_t size() const { return buf_.size() - head_; }
		bool empty() const { return head_ == buf_.size(); }
		const Qword* data() const { return buf_.data() + head_; }
		void append(const Qword* d, size_t n);
		void pop(size_t n);
		void clear() {
			buf_.clear();
			head_ = 0;
		}

	private:
		std::vector<Qword> buf_;
		size_t head_ = 0;
	};
	struct PathState {
		Fifo q;
		St st = St::Idle;
		GifTag tag;
		uint32_t loop_left = 0;
		uint32_t reg_idx = 0;
		uint64_t values_left = 0;  // REGLIST 64-bit words left
		uint32_t slice = 0;        // PATH3 IMAGE qwords since the last arbitration point
		bool has_ad = false;       // a PACKED tag with an A+D descriptor among its NREG
		bool hl = false;
		uint64_t packets = 0;
	};
	PathState& path(Path p) { return paths_[uint8_t(p) - 1]; }
	const PathState& path(Path p) const { return paths_[uint8_t(p) - 1]; }
	bool can_run() const;
	bool p3_masked() const;
	bool wants(Path p) const;
	Step step(Path p, size_t& consumed);
	Step step_body(Path p, PathState& s, const Qword* d, size_t avail, size_t& i);
	void emit(Path p, uint8_t r, uint64_t v, uint32_t flags);
	void reset_unit();

	GsSink* sink_;  // (pointers: the snapshot assigns a GifUnit)
	GsPrivRegs* priv_;
	GsRawSink* raw_ = nullptr;
	bool decode_ = true;
	PathState paths_[3];
	uint8_t apath_ = 0;
	bool ip3_ = false;
	uint32_t ctrl_ = 0, mode_ = 0;
	bool m3p_ = false, dir_ = false;
	uint32_t q_latch_ = 0x3f800000u;  // 1.0f
	uint32_t tag_[4] = {};
	// CLUT side-effect bookkeeping (TEX0 shadows per context, CBP0/CBP1).
	uint64_t tex0_[2] = {};
	uint32_t cbp_[2] = {};
};

}  // namespace rt::gif
