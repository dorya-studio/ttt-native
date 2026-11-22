// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gif: the GIF unit and the GS privileged registers (see include/rt_gif/gif.h). Written for
// this runtime against the behaviour of the reference emulator ARMSX2 (cited as
// pcsx2/<file>:<line>); no code is copied from it.
#include "rt_gif/gif.h"

#include <algorithm>

namespace rt::gif {

// --- GIFtag ------------------------------------------------------------------------------

GifTag GifTag::parse(const Qword& q) {
	GifTag t;
	t.nloop = uint32_t(q.lo & 0x7fff);
	t.eop = (q.lo >> 15) & 1;
	t.pre = (q.lo >> 46) & 1;
	t.prim = uint32_t((q.lo >> 47) & 0x7ff);
	t.flg = uint8_t((q.lo >> 58) & 3);
	const uint32_t n = uint32_t((q.lo >> 60) & 0xf);
	t.nreg = n == 0 ? 16 : n;  // [V Gif_Unit.h:85: ((NREG - 1) & 0xf) + 1]
	t.regs = q.hi;
	return t;
}

Qword GifTag::make(uint32_t nloop, bool eop, uint8_t flg, uint32_t nreg, uint64_t regs, bool pre,
                   uint32_t prim) {
	Qword q;
	q.lo = uint64_t(nloop & 0x7fff) | (uint64_t(eop) << 15) | (uint64_t(pre) << 46) |
	       (uint64_t(prim & 0x7ff) << 47) | (uint64_t(flg & 3) << 58) | (uint64_t(nreg & 0xf) << 60);
	q.hi = regs;
	return q;
}

uint32_t GifTag::data_qwords() const {
	switch (flg) {
		case kPacked: return nloop * nreg;
		case kReglist: return (nloop * nreg + 1) / 2;
		default: return nloop;
	}
}

// (PACKED expansion: expand_packed, inline in gif.h)

// --- GS privileged registers -------------------------------------------------------------

GsPrivRegs::GsPrivRegs(GsSink* sink) : sink_(sink) {
	reset();
}

void GsPrivRegs::reset() {
	// CSR.RESET: every privileged register to 0, IMR to all masks, the SIGNAL queue and FINISH
	// state dropped [V GS.cpp:34-46].
	std::fill(std::begin(regs_), std::end(regs_), 0);
	csr_ = 0;
	imr_ = kImrReset;
	busdir_ = 0;
	siglblid_ = 0;
	sig_queued_ = false;
	finish_pending_ = false;
	finish_fired_ = true;
}

uint64_t GsPrivRegs::csr() const {
	const uint64_t fifo = fifo_empty_ ? 1 : 0;  // CSR_FIFO_EMPTY = 1 [V GS.h:16-22]
	return (csr_ & (kSignal | kFinish | kHsint | kVsint | kEdwint | kField)) | (fifo << 14) |
	       (uint64_t(kRev) << 16) | (uint64_t(kId) << 24);
}

void GsPrivRegs::raise(uint64_t bit, uint32_t mask_bit) {
	csr_ |= bit;
	if (!(imr_ & mask_bit)) {
		++irqs_;
		if (irq_)
			irq_();
	}
}

uint64_t GsPrivRegs::read64(uint32_t addr) const {
	// Only CSR and SIGLBLID read back; every other address mirrors CSR [V GS.cpp:306-318].
	const uint32_t off = addr & 0x13f0;
	if (off == kSiglblid)
		return siglblid_;
	return csr();
}

uint32_t GsPrivRegs::read32(uint32_t addr) const {
	const uint64_t v = read64(addr);
	return (addr & 4) ? uint32_t(v >> 32) : uint32_t(v);
}

void GsPrivRegs::write32(uint32_t addr, uint32_t v) {
	// A 32-bit store to the upper half keeps the lower half (only the CSR control bits and
	// IMR mask bits live in the low word, so their upper-half writes have no effect).
	const uint32_t off = addr & 0x13f8;
	if (addr & 4) {
		if (off < 0x1000)
			write64(addr & ~4u, (regs_[(off >> 4) & 0xf] & 0xffffffffull) | (uint64_t(v) << 32));
		else if ((off & 0x13f0) == kSiglblid)
			siglblid_ = (siglblid_ & 0xffffffffull) | (uint64_t(v) << 32);
		return;
	}
	if (off < 0x1000) {
		write64(addr, (regs_[(off >> 4) & 0xf] & ~0xffffffffull) | v);
		return;
	}
	write64(addr, v);
}

void GsPrivRegs::write64(uint32_t addr, uint64_t v) {
	const uint32_t off = addr & 0x13f0;
	if (off < 0x1000) {
		if (off <= kBgcolor) {
			regs_[off >> 4] = v;
			if (sink_)
				sink_->gs_priv_write(off, v);
		}
		return;
	}
	switch (off) {
		case kCsr: {
			// [V GS.cpp:32-86, gsCSRwrite]
			if (v & kReset)
				reset();
			if (v & kSignal) {
				const bool was_stalled = sig_queued_;
				if (sig_queued_) {
					// The queued SIGNAL takes effect now; CSR.SIGNAL stays set.
					const uint32_t id = uint32_t(sig_data_), mask = uint32_t(sig_data_ >> 32);
					siglblid_ = (siglblid_ & ~uint64_t(mask)) | (id & mask);
					sig_queued_ = false;
					raise(kSignal, 1u << 8);
				} else {
					csr_ &= ~kSignal;
				}
				if (was_stalled && on_release_)
					on_release_();
			}
			if (v & kFinish) {
				csr_ &= ~kFinish;
				finish_fired_ = false;
				finish_pending_ = false;
			}
			if (v & kHsint)
				csr_ &= ~kHsint;
			if (v & kVsint)
				csr_ &= ~kVsint;
			if (v & kEdwint)
				csr_ &= ~kEdwint;
			return;
		}
		case kImr: {
			// Unmasking a pending interrupt raises it; bits 13-14 always read 1 [V GS.cpp:88-96].
			const uint32_t nv = uint32_t(v);
			if ((csr_ & 0x1f) & ((~nv & imr_) >> 8)) {
				++irqs_;
				if (irq_)
					irq_();
			}
			imr_ = (nv & 0x1f00) | 0x6000;
			return;
		}
		case kBusdir:
			busdir_ = v;
			if (on_busdir_)
				on_busdir_(v & 1);  // GIF_STAT.DIR [V GS.cpp:206-219]
			return;
		case kSiglblid:
			siglblid_ = v;
			return;
		default:
			return;
	}
}

void GsPrivRegs::vsync(uint8_t field) {
	// [V Counters.cpp:564-581]: FIELD first, then VSINT on its rising edge only.
	csr_ = (csr_ & ~kField) | (field & 1 ? kField : 0);
	if (!(csr_ & kVsint))
		raise(kVsint, 1u << 11);
}

void GsPrivRegs::hsync() {
	if (!(csr_ & kHsint))  // [V Counters.cpp:688-695]
		raise(kHsint, 1u << 10);
}

void GsPrivRegs::edw() {
	if (!(csr_ & kEdwint))
		raise(kEdwint, 1u << 12);
}

bool GsPrivRegs::signal(uint32_t id, uint32_t mask) {
	// [V Gif_Unit.cpp:59-80]
	if (csr_ & kSignal) {
		if (!sig_queued_) {
			sig_queued_ = true;
			sig_data_ = uint64_t(id) | (uint64_t(mask) << 32);
		}
		return false;
	}
	siglblid_ = (siglblid_ & ~uint64_t(mask)) | (id & mask);
	raise(kSignal, 1u << 8);
	return true;
}

void GsPrivRegs::finish() {
	finish_fired_ = false;  // [V Gif_Unit.cpp:81-86]
	finish_pending_ = true;
}

void GsPrivRegs::gif_idle() {
	// [V Gif_Unit.cpp:185-197, Gif_FinishIRQEvent]
	if (finish_pending_) {
		csr_ |= kFinish;
		finish_pending_ = false;
	}
	if ((csr_ & kFinish) && !(imr_ & (1u << 9)) && !finish_fired_) {
		++irqs_;
		if (irq_)
			irq_();
		finish_fired_ = true;
	}
}

void GsPrivRegs::label(uint32_t id, uint32_t mask) {
	// LBLID = (LBLID & ~mask) | (id & mask) [V Gif_Unit.cpp:87-91]
	const uint64_t lbl = siglblid_ >> 32;
	siglblid_ = (siglblid_ & 0xffffffffull) | (((lbl & ~uint64_t(mask)) | (id & mask)) << 32);
}

// --- GIF unit ----------------------------------------------------------------------------

GifUnit::GifUnit(GsSink& sink, GsPrivRegs& priv) : sink_(&sink), priv_(&priv) {
	// A CSR.SIGNAL write that releases a stalled SIGNAL resumes the transfer
	// [V GS.cpp:70-71]; BUSDIR sets GIF_STAT.DIR.
	priv_->set_on_signal_release([this] { run(); });
	priv_->set_on_busdir([this](bool d) { dir_ = d; });
}

void GifUnit::reset_unit() {
	for (PathState& p : paths_)
		p = PathState{};
	apath_ = 0;
	ip3_ = false;
	mode_ = 0;
	ctrl_ = 0;
	q_latch_ = 0x3f800000u;
}

void GifUnit::Fifo::append(const Qword* d, size_t n) {
	if (head_ != 0 && head_ * 2 >= buf_.size()) {
		// Drop the consumed front once it is at least half of the buffer (amortised O(1)).
		buf_.erase(buf_.begin(), buf_.begin() + std::ptrdiff_t(head_));
		head_ = 0;
	}
	buf_.insert(buf_.end(), d, d + n);
}

void GifUnit::Fifo::pop(size_t n) {
	head_ += n;
	if (head_ >= buf_.size())
		clear();  // keeps the capacity
}

void GifUnit::push(Path p, const Qword* data, size_t qwords, bool hl) {
	if (p == Path::None)
		return;
	PathState& s = path(p);
	s.q.append(data, qwords);
	if (p == Path::P2)
		s.hl = hl;
}

bool GifUnit::can_run() const {
	// [V Gif_Unit.h:935, CanDoGif]: PSE, DIR (GS->EE) and a stalled SIGNAL stop the GIF.
	return !(ctrl_ & kPse) && !dir_ && !priv_->signal_stalled();
}

bool GifUnit::p3_masked() const {
	// Masking stops the next PATH3 packet, never one in progress [V Gif_Unit.h:936-937].
	return ((mode_ & kM3r) || m3p_) && path(Path::P3).st == St::Idle;
}

bool GifUnit::wants(Path p) const {
	const PathState& s = path(p);
	return !s.q.empty();
}

bool GifUnit::idle() const {
	if (apath_ != 0 || ip3_)
		return false;
	for (const PathState& p : paths_)
		if (!p.q.empty() || p.st != St::Idle)
			return false;
	return true;
}

void GifUnit::emit(Path p, uint8_t r, uint64_t v, uint32_t flags) {
	// The TEX0/TEX2 CLUT side effect [V GS/GSClut.cpp:147-185; GSState.cpp:3268-3280: TEX2 is
	// a masked write of TEX0's CLUT fields].
	if (r == reg::kTex0_1 || r == reg::kTex0_2 || r == reg::kTex2_1 || r == reg::kTex2_2) {
		const int ctx = (r == reg::kTex0_2 || r == reg::kTex2_2) ? 1 : 0;
		uint64_t tex0 = v;
		if (r == reg::kTex2_1 || r == reg::kTex2_2) {
			constexpr uint64_t kTex2Mask = 0xFFFFFFE003F00000ull;
			tex0 = (tex0_[ctx] & ~kTex2Mask) | (v & kTex2Mask);
		}
		tex0_[ctx] = tex0;
		const uint32_t psm = uint32_t((tex0 >> 20) & 0x3f), cbp = uint32_t((tex0 >> 37) & 0x3fff),
		               cld = uint32_t((tex0 >> 61) & 7);
		bool load = false;
		if ((psm & 7) >= 3) {  // indexed formats only
			switch (cld) {
				case 1: load = true; break;
				case 2: load = true; cbp_[0] = cbp; break;
				case 3: load = true; cbp_[1] = cbp; break;
				case 4: load = cbp_[0] != cbp; cbp_[0] = cbp; break;
				case 5: load = cbp_[1] != cbp; cbp_[1] = cbp; break;
				default: break;  // 0, 6, 7: no load
			}
		}
		if (load)
			flags |= kClutLoad;
	}
	sink_->gs_write(GsWrite{r, v, p, flags});
}

GifUnit::Step GifUnit::step(Path p, size_t& consumed) {
	// The path's data is read in place (d[0..avail)); `i` counts the qwords moved. They go to
	// the raw sink as one span and leave the FIFO when the step returns, so every sink call
	// made inside step_body still sees valid data.
	PathState& s = path(p);
	const Qword* d = s.q.data();
	const size_t avail = s.q.size();
	size_t i = 0;
	const Step r = step_body(p, s, d, avail, i);
	if (i != 0) {
		if (raw_)
			raw_->gs_raw(p, d, i);
		s.q.pop(i);
		consumed += i;
	}
	if (r == Step::Done) {
		++s.packets;
		sink_->gs_packet_end(p);
	}
	return r;
}

GifUnit::Step GifUnit::step_body(Path p, PathState& s, const Qword* d, size_t avail, size_t& i) {
	for (;;) {
		if (s.st == St::Idle) {
			if (i >= avail)
				return Step::NeedData;
			const Qword tq = d[i++];
			s.tag = GifTag::parse(tq);
			tag_[0] = uint32_t(tq.lo);
			tag_[1] = uint32_t(tq.lo >> 32);
			tag_[2] = uint32_t(tq.hi);
			tag_[3] = uint32_t(tq.hi >> 32);
			s.loop_left = s.tag.nloop;
			s.reg_idx = 0;
			s.slice = 0;
			// "When NLOOP is 0, the GIF does not output anything, and values other than the
			// EOP field are disregarded" (EE User's Manual 7.2.2, quoted at GSState.cpp:5113-5115).
			if (s.tag.nloop == 0) {
				if (s.tag.eop)
					return Step::Done;
				continue;
			}
			q_latch_ = 0x3f800000u;  // Q = 1.0 at every tag with data [V GSState.cpp:5118]
			if (decode_ && s.tag.pre && s.tag.flg == GifTag::kPacked)  // [V GSState.cpp:5122-5123]
				emit(p, reg::kPrim, s.tag.prim, kFromPre);
			switch (s.tag.flg) {
				case GifTag::kPacked: {
					s.st = St::Packed;
					s.has_ad = false;
					for (uint32_t k = 0; k < s.tag.nreg; ++k)
						if (s.tag.reg(k) == desc::kAd)
							s.has_ad = true;
					break;
				}
				case GifTag::kReglist:
					s.st = St::Reglist;
					s.values_left = uint64_t(s.tag.nloop) * s.tag.nreg;
					break;
				default: s.st = St::Image; break;  // IMAGE, and disabled (FLG 3) like IMAGE [V Gif_Unit.h:96-101]
			}
			continue;
		}
		if (i >= avail)
			return Step::NeedData;

		bool finished = false;
		bool stalled = false;
		if (s.st == St::Packed && !decode_ && !s.has_ad) {
			// Raw only, no A+D in this tag: nothing here has a GIF-side effect, so the rest of
			// the tag (or what has arrived of it) moves at once.
			const uint64_t left = uint64_t(s.loop_left) * s.tag.nreg - s.reg_idx;
			const size_t n = size_t(std::min<uint64_t>(left, avail - i));
			i += n;
			const uint64_t pos = uint64_t(s.reg_idx) + n;
			s.loop_left -= uint32_t(pos / s.tag.nreg);
			s.reg_idx = uint32_t(pos % s.tag.nreg);
			finished = s.loop_left == 0;
		} else if (s.st == St::Packed) {
			const Qword q = d[i++];
			const uint8_t dsc = s.tag.reg(s.reg_idx);
			if (dsc == desc::kAd) {
				const uint8_t r = uint8_t(q.hi & 0xff);
				if (r == reg::kSignal) {
					if (priv_->signal(uint32_t(q.lo), uint32_t(q.lo >> 32))) {
						if (decode_)
							emit(p, r, q.lo, kFromAd);
					} else {
						stalled = true;
					}
				} else {
					if (r == reg::kFinish)
						priv_->finish();
					else if (r == reg::kLabel)
						priv_->label(uint32_t(q.lo), uint32_t(q.lo >> 32));
					if (decode_)
						emit(p, r, q.lo, kFromAd);
				}
			} else if (decode_ && dsc != desc::kNop) {
				uint8_t r;
				uint64_t v;
				if (expand_packed(dsc, q, q_latch_, r, v))
					emit(p, r, v, kFromPacked);
			}
			if (++s.reg_idx >= s.tag.nreg) {
				s.reg_idx = 0;
				--s.loop_left;
			}
			finished = s.loop_left == 0;
		} else if (s.st == St::Reglist) {
			// Two 64-bit words per qword; descriptors name the register directly; A+D, NOP and
			// 0x0b write nothing; an odd count leaves the last upper half unused
			// [V GSState.cpp:5259-5276].
			if (!decode_) {
				const size_t n = size_t(std::min<uint64_t>((s.values_left + 1) / 2, avail - i));
				i += n;
				const uint64_t vals = std::min<uint64_t>(2 * uint64_t(n), s.values_left);
				s.values_left -= vals;
				s.reg_idx = uint32_t((s.reg_idx + vals) % s.tag.nreg);
			} else {
				const Qword q = d[i++];
				for (int half = 0; half < 2 && s.values_left > 0; ++half) {
					const uint8_t dsc = s.tag.reg(s.reg_idx);
					const uint64_t v = half ? q.hi : q.lo;
					if (dsc != desc::kAd && dsc != desc::kNop && dsc != desc::kInvalid)
						emit(p, dsc, v, kFromReglist);
					--s.values_left;
					if (++s.reg_idx >= s.tag.nreg)
						s.reg_idx = 0;
				}
			}
			s.loop_left = uint32_t((s.values_left + s.tag.nreg - 1) / s.tag.nreg);
			finished = s.values_left == 0;
		} else {  // Image
			size_t n = std::min<size_t>(s.loop_left, avail - i);
			const bool slicing = p == Path::P3 && (mode_ & kImt);
			if (slicing)
				n = std::min<size_t>(n, 8 - s.slice);  // IMT: 8-qword slices [I; EE User's Manual GIF_MODE.IMT]
			if (decode_)
				sink_->gs_image(p, d + i, n);
			i += n;
			s.loop_left -= uint32_t(n);
			finished = s.loop_left == 0;
			if (slicing && !finished) {
				s.slice += uint32_t(n);
				if (s.slice >= 8) {
					s.slice = 0;
					// PATH1, or PATH2 unless DIRECTHL, may take the bus now [V Gif_Unit.h:812-838, 914-927].
					if (wants(Path::P1) || (wants(Path::P2) && !path(Path::P2).hl))
						return Step::Slice;
				}
			}
		}
		if (finished) {
			s.st = St::Idle;
			if (s.tag.eop)
				return Step::Done;
		}
		if (stalled)
			return Step::Stalled;
	}
}

size_t GifUnit::run() {
	size_t consumed = 0;
	while (can_run()) {
		if (apath_ != 0) {
			const Step r = step(Path(apath_), consumed);
			if (r == Step::Done) {
				apath_ = 0;
				continue;
			}
			if (r == Step::Slice) {
				ip3_ = true;  // PATH3 interrupted inside IMAGE [V Gif_Unit.h:815-821]
				apath_ = 0;
				continue;
			}
			break;  // NeedData or Stalled: the packet stays open on this path
		}
		// Priority PATH1 > PATH2 > PATH3 [V Gif_Unit.h:850-870]. An interrupted PATH3 resumes
		// once PATH1 and PATH2 have nothing more.
		if (wants(Path::P1)) {
			apath_ = 1;
		} else if (wants(Path::P2) && !(ip3_ && path(Path::P2).hl)) {
			apath_ = 2;
		} else if (wants(Path::P3) && !p3_masked()) {
			apath_ = 3;
			ip3_ = false;
		} else {
			break;
		}
	}
	priv_->set_fifo_empty(path(Path::P3).q.empty());
	if (apath_ == 0 && !ip3_ && can_run())
		priv_->gif_idle();  // FINISH completes when no path is busy [V Gif_Unit.h:903-904]
	return consumed;
}

uint32_t GifUnit::stat() const {
	uint32_t s = 0;
	if (mode_ & kM3r) s |= kM3r;
	if (m3p_) s |= kM3p;
	if (mode_ & kImt) s |= kImt;
	if (ctrl_ & kPse) s |= kPse;
	if (ip3_) s |= kIp3;
	if (apath_ != 3 && (wants(Path::P3) || ip3_)) s |= kP3q;
	if (apath_ != 2 && wants(Path::P2)) s |= kP2q;
	if (apath_ != 1 && wants(Path::P1)) s |= kP1q;
	if (apath_ != 0) s |= kOph;
	s |= uint32_t(apath_) << kApathShift;
	if (dir_) s |= kDir;
	s |= uint32_t(std::min<size_t>(16, path(Path::P3).q.size())) << kFqcShift;  // FQC [I]
	return s;
}

uint32_t GifUnit::read32(uint32_t addr) const {
	switch (addr & ~0xfu) {
		case kCtrl: return 0;  // write-only [I]
		case kMode: return 0;  // write-only [I]
		case kStat: return stat();
		case kTag0: return tag_[0];
		case kTag1: return tag_[1];
		case kTag2: return tag_[2];
		case kTag3: return tag_[3];
		case kCnt: {
			const PathState& s = paths_[apath_ ? apath_ - 1 : 2];
			return (s.loop_left & 0x7fff) | ((s.reg_idx & 0xf) << 16);
		}
		case kP3cnt: return path(Path::P3).loop_left & 0x7fff;
		case kP3tag: {
			const PathState& s = path(Path::P3);
			return (s.tag.nloop & 0x7fff) | (uint32_t(s.tag.eop) << 15);
		}
		default: return 0;
	}
}

void GifUnit::write32(uint32_t addr, uint32_t v) {
	switch (addr & ~0xfu) {
		case kCtrl:
			if (v & 1) {  // RST
				reset_unit();
				return;
			}
			ctrl_ = v & kPse;
			return;
		case kMode:
			mode_ = v & (kM3r | kImt);  // GIF_STAT.M3R and IMT follow [V HwWrite.cpp:104-117]
			return;
		default:
			return;
	}
}

}  // namespace rt::gif
