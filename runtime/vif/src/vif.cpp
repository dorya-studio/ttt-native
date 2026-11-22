// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vif: the VIF0/VIF1 command interpreter (see include/rt_vif/vif.h). Written for this
// runtime against the behaviour of the reference emulator ARMSX2 (cited as
// pcsx2/<file>:<line>); no code is copied from it.
#include "rt_vif/vif.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace rt::vif {

namespace {

// Bytes of source data per UNPACK element, by bits 3:0 of the command
// [V pcsx2/Vif_Unpack.cpp:268-285]. 0 = no such format.
constexpr uint8_t kGsize[16] = {4, 2, 1, 0, 8, 4, 2, 0, 12, 6, 3, 0, 16, 8, 4, 2};

constexpr uint32_t kStoredStat = stat::kMrk | stat::kDbf | stat::kVss | stat::kVfs | stat::kVis |
                                 stat::kInt | stat::kEr0 | stat::kEr1 | stat::kFdr;

uint32_t load32(const uint8_t* p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}
uint16_t load16(const uint8_t* p) {
	uint16_t v;
	std::memcpy(&v, p, 2);
	return v;
}

// Which commands a VIF knows. VIF1-only codes are unknown to VIF0, and 0x67, 0x77, 0x7B are
// not UNPACKs [V Vif_Codes.cpp:17-21, 765-803].
bool known(int unit, uint8_t c) {
	switch (c) {
		case cmd::kNop: case cmd::kStcycl: case cmd::kItop: case cmd::kStmod: case cmd::kMark:
		case cmd::kFlushe: case cmd::kMscal: case cmd::kMscalf: case cmd::kMscnt:
		case cmd::kStmask: case cmd::kStrow: case cmd::kStcol: case cmd::kMpg:
			return true;
		case cmd::kOffset: case cmd::kBase: case cmd::kMskpath3: case cmd::kFlush:
		case cmd::kFlusha: case cmd::kDirect: case cmd::kDirecthl:
			return unit == 1;
		default:
			return c >= 0x60 && c != 0x67 && c != 0x77 && c != 0x7b;
	}
}

}  // namespace

Vif::Vif(int unit, VifHost& host) : unit_(unit & 1), host_(&host) { reset(); }

void Vif::reset() {
	stat_ = err_ = mark_ = cl_ = wl_ = mode_ = num_ = mask_ = code_ = 0;
	itops_ = base_ = ofst_ = tops_ = itop_ = top_ = 0;
	std::fill(std::begin(row_), std::end(row_), 0u);
	std::fill(std::begin(col_), std::end(col_), 0u);
	state_ = St::Idle;
	stall_ = Stall::None;
	stop_pending_ = false;
	cmd_ = 0;
	ibit_ = false;
	left_ = pos_ = start_ = 0;
	data_phase_ = false;
	skip_ = 0;
	up_addr_ = up_num_ = up_elems_ = 0;
	up_buf_.clear();
	dq_n_ = 0;
	direct_out_.clear();
	direct_sent_ = 0;
	direct_hl_ = false;
	fifo_.clear();
	stats_ = VifStats{};
}

uint32_t Vif::mem_mask(VuMem m) const {
	(void)m;
	return unit_ ? 0x3fffu : 0x0fffu;
}

// --- input -------------------------------------------------------------------------------

uint32_t Vif::accept(const uint8_t* data, uint32_t qwc, bool tag) {
	if (qwc == 0 || !run()) return 0;
	if (tag) {
		// TTE: the VIF sees the upper 64 bits of the tag only [V Vif1_Dma.cpp:166-199].
		uint32_t w[4];
		std::memcpy(w, data, 16);
		const uint32_t st = std::max(2u, skip_);
		const size_t used = process(w + st, 4 - st);
		if (st + used == 4) {
			skip_ = 0;
			return 1;
		}
		skip_ = uint32_t(st + used);
		return 0;
	}
	uint32_t taken = 0;
	while (taken < qwc) {
		const uint32_t chunk = std::min(qwc - taken, 256u);
		scratch_.resize(size_t(chunk) * 4);
		std::memcpy(scratch_.data(), data + size_t(taken) * 16, size_t(chunk) * 16);
		const size_t st = skip_;
		const size_t total = st + process(scratch_.data() + st, size_t(chunk) * 4 - st);
		taken += uint32_t(total / 4);
		skip_ = uint32_t(total % 4);
		if (total < size_t(chunk) * 4) break;
	}
	return taken;
}

void Vif::fifo_write(const uint64_t q[2]) {
	fifo_.push_back(uint32_t(q[0]));
	fifo_.push_back(uint32_t(q[0] >> 32));
	fifo_.push_back(uint32_t(q[1]));
	fifo_.push_back(uint32_t(q[1] >> 32));
	run();
}

bool Vif::run() {
	if (hard_stalled()) return false;
	if (!fifo_.empty()) {
		const size_t used = process(fifo_.data(), fifo_.size());
		fifo_.erase(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(used));
		if (!fifo_.empty()) return false;
	}
	process(nullptr, 0);  // lets a waiting command re-check its condition
	return !stalled();
}

// Words in, words consumed; stops at a stall or when the input runs out
// [V Vif_Transfer.cpp:13-56].
size_t Vif::process(const uint32_t* w, size_t n) {
	size_t i = 0;
	for (;;) {
		if (hard_stalled()) break;
		if (state_ == St::Idle) {
			if (stop_pending_) {  // FBRST.STP takes effect at the VIFcode boundary
				stop_pending_ = false;
				stall_ = Stall::Stop;
				break;
			}
			if (i == n) break;
			begin(w[i++]);
		}
		if (!step(w, n, i)) break;
		finish();
	}
	return i;
}

void Vif::begin(uint32_t c) {
	code_ = c;
	cmd_ = uint8_t((c >> 24) & 0x7f);
	// ERR.MII masks the i bit [V Vif_Transfer.cpp:27-33].
	ibit_ = (c >> 31) != 0 && !(err_ & err::kMii);
	state_ = St::Run;
	data_phase_ = false;
	left_ = pos_ = 0;
	++stats_.codes;
}

// The i bit: STAT.INT (unless ER1) and the interrupt; STAT.VIS stalls the VIF until FBRST.STC,
// except after MARK [V Vif1_Dma.cpp:345-370, Vif0_Dma.cpp:188-205].
void Vif::finish() {
	state_ = St::Idle;
	data_phase_ = false;
	if (!ibit_) return;
	ibit_ = false;
	if (!(stat_ & stat::kEr1)) stat_ |= stat::kInt;
	++stats_.irqs;
	if (cmd_ != cmd::kMark) {
		stat_ |= stat::kVis;
		stall_ = Stall::Irq;
	}
	host_->irq(unit_);
}

bool Vif::wait_vu() {
	if (host_->vu_busy(unit_)) {
		stall_ = Stall::WaitVu;
		return false;
	}
	if (stall_ == Stall::WaitVu) stall_ = Stall::None;
	return true;
}

bool Vif::wait_gif(uint32_t paths) {
	if (host_->gif_busy(paths)) {
		stall_ = Stall::WaitGif;
		return false;
	}
	if (stall_ == Stall::WaitGif) stall_ = Stall::None;
	return true;
}

bool Vif::flush_direct() {
	while (direct_sent_ < direct_out_.size()) {
		const size_t want = direct_out_.size() - direct_sent_;
		const size_t k = std::min(want, host_->gif_path2(direct_out_.data() + direct_sent_, want, direct_hl_));
		stats_.direct_qw += k;
		direct_sent_ += k;
		if (k == 0) {  // PATH2 is busy: STAT.VGW [V Vif_Codes.cpp:156-174]
			stall_ = Stall::WaitGif;
			return false;
		}
	}
	direct_out_.clear();
	direct_sent_ = 0;
	if (stall_ == Stall::WaitGif) stall_ = Stall::None;
	return true;
}

// MSCAL/MSCALF/MSCNT: ITOP from ITOPS; on VIF1 TOP from TOPS and the double buffer flips
// [V Vif_Codes.cpp:72-122].
void Vif::exec_micro(Start kind, uint32_t imm) {
	itop_ = itops_ & (unit_ ? 0x3ffu : 0xffu);
	if (unit_) {
		top_ = tops_ & 0x3ff;
		if (stat_ & stat::kDbf) {
			tops_ = base_;
			stat_ &= ~stat::kDbf;
		} else {
			tops_ = base_ + ofst_;
			stat_ |= stat::kDbf;
		}
	}
	const uint32_t pc = kind == Start::Mscnt ? kContinue : (imm & (unit_ ? 0x7ffu : 0x1ffu));
	++stats_.vu_starts;
	host_->vu_start(unit_, kind, pc);
}

// One VIFcode, from where it left off. Returns true when it is done.
bool Vif::step(const uint32_t* w, size_t n, size_t& i) {
	const uint32_t c = code_;
	if (!known(unit_, cmd_)) {
		// Unknown: ER1 unless ERR.ME1, a one-word no-op, and the i bit is dropped
		// [V Vif_Codes.cpp:552-576].
		if (!(err_ & err::kMe1)) {
			stat_ |= stat::kEr1;
			++stats_.errors;
		}
		ibit_ = false;
		return true;
	}
	if (cmd_ >= cmd::kUnpack) {
		const uint32_t gsize = kGsize[cmd_ & 0xf];
		if (!data_phase_) {
			// [V Vif_Unpack.cpp:184-250]
			up_num_ = ((c >> 16) & 0xff) ? ((c >> 16) & 0xff) : 256;
			num_ = up_num_;
			const uint32_t wl = wl_ ? wl_ : 256;
			if (wl <= cl_)
				up_elems_ = up_num_;  // skipping write
			else
				up_elems_ = cl_ * (up_num_ / wl) + std::min(up_num_ % wl, cl_);  // filling write
			left_ = (up_elems_ * gsize + 3) / 4;
			uint32_t a = c & 0x3ff;
			if (unit_ && ((c >> 15) & 1)) a += tops_;
			up_addr_ = (a << 4) & (unit_ ? 0x3ff0u : 0xff0u);
			up_buf_.assign(size_t(left_) * 4 + 32, 0);
			pos_ = 0;
			data_phase_ = true;
		}
		if (left_ && i < n) {
			const uint32_t k = uint32_t(std::min<size_t>(left_, n - i));
			std::memcpy(up_buf_.data() + size_t(pos_) * 4, w + i, size_t(k) * 4);
			pos_ += k;
			left_ -= k;
			i += k;
			if (left_ && gsize) {
				// NUM counts down as data arrives [V Vif_Unpack.cpp:372-393].
				const uint32_t e = pos_ * 4 / gsize;
				const uint32_t wl = wl_ ? wl_ : 256;
				const uint32_t writes = (wl <= cl_ || cl_ == 0) ? e : e + (e / cl_) * (wl - cl_);
				num_ = up_num_ - std::min(writes, up_num_);
			}
		}
		if (left_) return false;
		unpack_run();
		num_ = 0;
		up_buf_.clear();
		++stats_.unpacks;
		return true;
	}
	switch (cmd_) {
		case cmd::kNop:
			return true;
		case cmd::kStcycl:  // [V Vif_Codes.cpp:674-686]
			cl_ = c & 0xff;
			wl_ = (c >> 8) & 0xff;
			return true;
		case cmd::kOffset:  // [V Vif_Codes.cpp:578-591]
			stat_ &= ~stat::kDbf;
			ofst_ = c & 0x3ff;
			tops_ = base_;
			return true;
		case cmd::kBase:  // [V Vif_Codes.cpp:128-139]
			base_ = c & 0x3ff;
			return true;
		case cmd::kItop:  // [V Vif_Codes.cpp:284-294]
			itops_ = c & 0x3ff;
			return true;
		case cmd::kStmod:  // [V Vif_Codes.cpp:708-718]
			mode_ = c & 3;
			return true;
		case cmd::kMskpath3:  // [V Vif_Codes.cpp:510-528]
			host_->mskpath3(((c >> 15) & 1) != 0);
			return true;
		case cmd::kMark:  // [V Vif_Codes.cpp:296-308]
			mark_ = c & 0xffff;
			stat_ |= stat::kMrk;
			return true;
		case cmd::kFlushe:  // [V Vif_Codes.cpp:264-282]
			return wait_vu();
		case cmd::kFlush:  // VU, then PATH1/PATH2 [V Vif_Codes.cpp:199-228]
			return wait_vu() && wait_gif(kPath1 | kPath2);
		case cmd::kFlusha:  // VU, then every path [V Vif_Codes.cpp:230-261]
			return wait_vu() && wait_gif(kPath1 | kPath2 | kPath3);
		case cmd::kMscal:  // [V Vif_Codes.cpp:420-449]
			if (!wait_vu()) return false;
			exec_micro(Start::Mscal, c & 0xffff);
			return true;
		case cmd::kMscalf:  // [V Vif_Codes.cpp:451-479]
			if (!wait_vu() || !wait_gif(kPath1 | kPath2)) return false;
			exec_micro(Start::Mscalf, c & 0xffff);
			return true;
		case cmd::kMscnt:  // [V Vif_Codes.cpp:481-507]
			if (!wait_vu()) return false;
			exec_micro(Start::Mscnt, 0);
			return true;
		case cmd::kStmask:  // [V Vif_Codes.cpp:688-706]
			if (i == n) return false;
			mask_ = w[i++];
			return true;
		case cmd::kStrow:
		case cmd::kStcol: {  // [V Vif_Codes.cpp:593-672]
			if (!data_phase_) {
				left_ = 4;
				pos_ = 0;
				data_phase_ = true;
			}
			uint32_t* dst = cmd_ == cmd::kStrow ? row_ : col_;
			while (left_ && i < n) {
				dst[pos_++] = w[i++];
				--left_;
			}
			return left_ == 0;
		}
		case cmd::kMpg: {  // [V Vif_Codes.cpp:310-418]
			if (!data_phase_) {
				if (!wait_vu()) return false;
				const uint32_t num = (c >> 16) & 0xff;
				left_ = (num ? num : 256) * 2;
				start_ = pos_ = (c << 3) & mem_mask(VuMem::Code) & ~7u;
				data_phase_ = true;
			}
			uint32_t size = 0;
			uint8_t* mem = host_->vu_memory(unit_, VuMem::Code, size);
			while (left_ && i < n) {
				if (mem && pos_ + 4 <= size) std::memcpy(mem + pos_, &w[i], 4);
				pos_ = (pos_ + 4) & mem_mask(VuMem::Code);
				++i;
				--left_;
			}
			if (left_) return false;
			const uint32_t num = (c >> 16) & 0xff;
			const uint32_t bytes = (num ? num : 256) * 8;
			stats_.mpg_bytes += bytes;
			host_->mpg_upload(unit_, start_, bytes);
			return true;
		}
		case cmd::kDirect:
		case cmd::kDirecthl: {  // [V Vif_Codes.cpp:141-197]
			if (!data_phase_) {
				const uint32_t imm = c & 0xffff;
				left_ = (imm ? imm : 65536) * 4;
				direct_hl_ = cmd_ == cmd::kDirecthl;
				dq_n_ = 0;
				data_phase_ = true;
			}
			if (!flush_direct()) return false;
			while (left_ && i < n) {
				dq_words_[dq_n_++] = w[i++];
				--left_;
				if (dq_n_ == 4) {
					rt::gif::Qword q;
					q.lo = uint64_t(dq_words_[0]) | (uint64_t(dq_words_[1]) << 32);
					q.hi = uint64_t(dq_words_[2]) | (uint64_t(dq_words_[3]) << 32);
					direct_out_.push_back(q);
					dq_n_ = 0;
				}
			}
			if (!flush_direct()) return false;
			return left_ == 0;
		}
		default:
			return true;
	}
}

// One lane of an UNPACK write: the write mask chooses data (with MODE), ROW, COL or nothing
// [V Vif_Unpack.cpp:24-59].
void Vif::write_lane(uint32_t& dest, uint32_t lane, uint32_t cycle, uint32_t data, bool masked,
                     uint32_t mode) {
	const uint32_t cy = std::min(cycle, 3u);
	const uint32_t m = masked ? (mask_ >> (cy * 8 + lane * 2)) & 3 : 0;
	switch (m) {
		case 0:
			switch (mode) {
				case 1: dest = data + row_[lane]; break;            // offset
				case 2: row_[lane] += data; dest = row_[lane]; break;  // difference
				case 3: row_[lane] = data; dest = data; break;      // ARMSX2's mode 3
				default: dest = data; break;
			}
			break;
		case 1: dest = row_[lane]; break;
		case 2: dest = col_[cy]; break;
		default: break;  // write protect
	}
}

// Writes an UNPACK whose data has all arrived [V Vif_Unpack.cpp:63-107, 455-525].
void Vif::unpack_run() {
	const uint32_t vn = (cmd_ >> 2) & 3, vl = cmd_ & 3;
	const uint32_t gsize = kGsize[cmd_ & 0xf];
	if (gsize == 0) return;  // vl = 5 with vn != 3: writes nothing [V Vif_Unpack.cpp:109-112]
	const bool v45 = vl == 3;
	const bool masked = (cmd_ & 0x10) != 0;
	const bool usn = ((code_ >> 14) & 1) != 0;
	const uint32_t mode = v45 ? 0 : mode_;  // V4-5 ignores MODE [V Vif_Unpack.cpp:97-107]
	const uint32_t wl = wl_ ? wl_ : 256;
	const bool fill = cl_ < wl;
	const uint32_t amask = unit_ ? 0x3ff0u : 0xff0u;
	uint32_t size = 0;
	uint8_t* mem = host_->vu_memory(unit_, VuMem::Data, size);
	auto comp = [&](const uint8_t* src, uint32_t k) -> uint32_t {
		switch (vl) {
			case 0: return load32(src + 4 * k);
			case 1: {
				const uint16_t v = load16(src + 2 * k);
				return usn ? v : uint32_t(int32_t(int16_t(v)));
			}
			default: {
				const uint8_t v = src[k];
				return usn ? v : uint32_t(int32_t(int8_t(v)));
			}
		}
	};
	host_->unpack_done(unit_, uint8_t(cmd_), up_addr_, up_num_);
	uint32_t addr = up_addr_, cycle = 0, elem = 0;
	for (uint32_t k = 0; k < up_num_; ++k) {
		// A fill slot (cycle >= CL) reads the next, unconsumed element, as ARMSX2 does; past
		// the end of the data the buffer reads zero.
		const uint8_t* src = up_buf_.data() + size_t(std::min(elem, up_elems_)) * gsize;
		uint32_t v[4];
		if (v45) {
			const uint32_t d = load16(src);
			v[0] = (d & 0x001f) << 3;
			v[1] = (d & 0x03e0) >> 2;
			v[2] = (d & 0x7c00) >> 7;
			v[3] = (d & 0x8000) >> 8;
		} else if (vn == 0) {
			v[0] = v[1] = v[2] = v[3] = comp(src, 0);
		} else if (vn == 1) {  // x y x y [V Vif_Unpack.cpp:74-83]
			v[0] = v[2] = comp(src, 0);
			v[1] = v[3] = comp(src, 1);
		} else {  // V3 reads a fourth component like V4 [V Vif_Unpack.cpp:85-95]
			for (uint32_t j = 0; j < 4; ++j) v[j] = comp(src, j);
		}
		uint32_t d[4] = {};
		const bool in = mem && addr + 16 <= size;
		if (in) std::memcpy(d, mem + addr, 16);
		for (uint32_t lane = 0; lane < 4; ++lane) write_lane(d[lane], lane, cycle, v[lane], masked, mode);
		if (in) std::memcpy(mem + addr, d, 16);
		++stats_.qw_written;
		addr = (addr + 16) & amask;
		++cycle;
		if (fill) {
			if (cycle <= cl_)
				++elem;
			else if (cycle == wl)
				cycle = 0;
		} else {
			++elem;
			if (cycle >= wl) {
				addr = (addr + (cl_ - wl) * 16) & amask;
				cycle = 0;
			}
		}
	}
}

// --- registers ---------------------------------------------------------------------------

uint32_t Vif::stat() const {
	uint32_t s = stat_ & kStoredStat;
	if (state_ == St::Run) s |= stall_ != Stall::None ? 2u : 1u;  // decoding : waiting for data
	if (stall_ == Stall::WaitVu) s |= stat::kVew;
	if (stall_ == Stall::WaitGif) s |= stat::kVgw;
	const uint32_t fqc = std::min<uint32_t>(uint32_t(fifo_.size() / 4) + (skip_ ? 1u : 0u), unit_ ? 16u : 8u);
	s |= fqc << stat::kFqcShift;
	if (!unit_) s &= ~(stat::kVgw | stat::kDbf | stat::kFdr);
	return s;
}

uint32_t Vif::read32(uint32_t offset) const {
	switch (offset & 0x3f0) {
		case reg::kStat: return stat();
		case reg::kErr: return err_;
		case reg::kMark: return mark_;
		case reg::kCycle: return cl_ | (wl_ << 8);
		case reg::kMode: return mode_;
		case reg::kNum: return num_ & 0xff;  // 256 reads as 0
		case reg::kMask: return mask_;
		case reg::kCode: return code_;
		case reg::kItops: return itops_;
		case reg::kBase: return unit_ ? base_ : 0;
		case reg::kOfst: return unit_ ? ofst_ : 0;
		case reg::kTops: return unit_ ? tops_ : 0;
		case reg::kItop: return itop_;
		case reg::kTop: return unit_ ? top_ : 0;
		case reg::kR0: return row_[0];
		case reg::kR1: return row_[1];
		case reg::kR2: return row_[2];
		case reg::kR3: return row_[3];
		case reg::kC0: return col_[0];
		case reg::kC1: return col_[1];
		case reg::kC2: return col_[2];
		case reg::kC3: return col_[3];
		default: return 0;  // FBRST reads 0
	}
}

void Vif::write32(uint32_t offset, uint32_t v) {
	switch (offset & 0x3f0) {
		case reg::kStat:  // only FDR, and only on VIF1 [V Vif.cpp:238-293, 363-368]
			if (unit_) stat_ = (stat_ & ~stat::kFdr) | (v & stat::kFdr);
			return;
		case reg::kFbrst: {  // FBK, STP, STC, then RST [V Vif.cpp:67-236]
			if (v & fbrst::kFbk) {
				stat_ |= stat::kVfs;
				stall_ = Stall::ForceBreak;
			}
			if (v & fbrst::kStp) {
				stat_ |= stat::kVss;
				if (state_ == St::Idle && !hard_stalled())
					stall_ = Stall::Stop;
				else if (!hard_stalled())
					stop_pending_ = true;
			}
			if (v & fbrst::kStc) {
				const bool cancel = hard_stalled() || stop_pending_;
				stat_ &= ~(stat::kVss | stat::kVfs | stat::kVis | stat::kInt | stat::kEr0 | stat::kEr1);
				stop_pending_ = false;
				if (hard_stalled()) stall_ = Stall::None;
				if (cancel) {
					run();
					host_->resume(unit_);
				}
			}
			if (v & fbrst::kRst) {
				// ROW and COL survive; the decoder, ERR and STAT are cleared (VIF1 also lifts
				// MSKPATH3) [V Vif.cpp:110-139, 209-235].
				state_ = St::Idle;
				stall_ = Stall::None;
				stop_pending_ = false;
				ibit_ = false;
				cmd_ = 0;
				left_ = pos_ = 0;
				data_phase_ = false;
				skip_ = 0;
				up_buf_.clear();
				dq_n_ = 0;
				direct_out_.clear();
				direct_sent_ = 0;
				fifo_.clear();
				err_ = 0;
				if (unit_) {
					stat_ = 0;
					host_->mskpath3(false);
				} else {
					stat_ &= ~(stat::kInt | stat::kVss | stat::kVis | stat::kVfs);
				}
			}
			return;
		}
		case reg::kErr: err_ = v & 7; return;
		case reg::kMark:  // [V Vif.cpp:350-354]
			mark_ = v & 0xffff;
			stat_ &= ~stat::kMrk;
			return;
		// ARMSX2 stores CPU writes to the other registers as they are [V Vif.cpp:344-412].
		case reg::kCycle: cl_ = v & 0xff; wl_ = (v >> 8) & 0xff; return;
		case reg::kMode: mode_ = v & 3; return;
		case reg::kNum: num_ = v & 0xff; return;
		case reg::kMask: mask_ = v; return;
		case reg::kCode: code_ = v; return;
		case reg::kItops: itops_ = v & 0x3ff; return;
		case reg::kBase: if (unit_) base_ = v & 0x3ff; return;
		case reg::kOfst: if (unit_) ofst_ = v & 0x3ff; return;
		case reg::kTops: if (unit_) tops_ = v & 0x3ff; return;
		case reg::kItop: itop_ = v & 0x3ff; return;
		case reg::kTop: if (unit_) top_ = v & 0x3ff; return;
		case reg::kR0: row_[0] = v; return;
		case reg::kR1: row_[1] = v; return;
		case reg::kR2: row_[2] = v; return;
		case reg::kR3: row_[3] = v; return;
		case reg::kC0: col_[0] = v; return;
		case reg::kC1: col_[1] = v; return;
		case reg::kC2: col_[2] = v; return;
		case reg::kC3: col_[3] = v; return;
		default: return;
	}
}

}  // namespace rt::vif

namespace rt::vif {

Vif::Regs Vif::regs() const {
	Regs r;
	r.stat = stat_;
	r.err = err_;
	r.mark = mark_;
	r.cl = cl_;
	r.wl = wl_;
	r.mode = mode_;
	r.num = num_;
	r.mask = mask_;
	r.code = code_;
	r.itops = itops_;
	r.base = base_;
	r.ofst = ofst_;
	r.tops = tops_;
	r.itop = itop_;
	r.top = top_;
	r.skip = skip_;
	for (int i = 0; i < 4; ++i) {
		r.row[i] = row_[i];
		r.col[i] = col_[i];
	}
	return r;
}

void Vif::set_regs(const Regs& r) {
	stat_ = r.stat;
	err_ = r.err;
	mark_ = r.mark;
	cl_ = r.cl;
	wl_ = r.wl;
	mode_ = r.mode;
	num_ = r.num;
	mask_ = r.mask;
	code_ = r.code;
	itops_ = r.itops;
	base_ = r.base;
	ofst_ = r.ofst;
	tops_ = r.tops;
	itop_ = r.itop;
	top_ = r.top;
	for (int i = 0; i < 4; ++i) {
		row_[i] = r.row[i];
		col_[i] = r.col[i];
	}
	state_ = St::Idle;
	stall_ = Stall::None;
	stop_pending_ = false;
	left_ = pos_ = 0;
	data_phase_ = false;
	skip_ = r.skip & 3u;
	dq_n_ = 0;
	direct_out_.clear();
	direct_sent_ = 0;
	fifo_.clear();
}

}  // namespace rt::vif
