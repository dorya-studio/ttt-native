// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's asset tracker (asset_track.h).
#include "asset_track.h"

#include <algorithm>
#include <cstring>

namespace rt::boot {

namespace {

// TEKKEN.BIN's directory table in the boot ELF.
constexpr uint32_t kTable = 0x00506640u;
constexpr uint32_t kRows = 748;
constexpr uint32_t kSectorBias = 0x4820u;
constexpr uint32_t kSizeBias = 0x350Au;
constexpr int32_t kUnscrambled = 0x2c;  // the one file io_task leaves as read
constexpr uint32_t kSector = 2048;

uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// Bits per pixel of a host-local transfer (GS User's Manual, BITBLTBUF; the Z formats as their
// colour equivalents). 0: not a format the GS transfers.
uint32_t xfer_bpp(uint32_t psm) {
	switch (psm) {
		case 0x00: case 0x30: return 32;
		case 0x01: case 0x31: return 24;
		case 0x02: case 0x0a: case 0x32: case 0x3a: return 16;
		case 0x13: case 0x1b: return 8;
		case 0x14: case 0x24: case 0x2c: return 4;
		default: return 0;
	}
}

// io_task's descramble of a whole file read.
void descramble(int32_t id, uint8_t* d, size_t size) {
	if (id == kUnscrambled) return;
	uint64_t k = uint64_t(int64_t(id)) * 0x354cfull + uint64_t(int64_t(id)) * 0x1234567ull - 0x3b9a060567ull;
	const size_t n = std::min<size_t>(size, 0x800) / 4;
	for (size_t i = 0; i < n; ++i) {
		uint32_t w = rd32(d + 4 * i) ^ uint32_t(k);
		std::memcpy(d + 4 * i, &w, 4);
		k = k * 0x71c3ab9ull + 0x3941ull;
	}
}

}  // namespace

AssetTracker::AssetTracker(rt::gif::GsRawSink* next) : next_(next) {}

uint32_t runtime_key(const uint8_t* data, size_t bytes) {
	uint64_t h = 0xcbf29ce484222325ull;
	size_t i = 0;
	for (; i + 8 <= bytes; i += 8) {
		uint64_t w;
		std::memcpy(&w, data + i, 8);
		h = (h ^ w) * 0x100000001b3ull;
	}
	for (; i < bytes; ++i) h = (h ^ data[i]) * 0x100000001b3ull;
	h ^= bytes;
	h *= 0x100000001b3ull;
	return uint32_t(h ^ (h >> 32));
}
AssetTracker::~AssetTracker() = default;

void AssetTracker::set_log(FILE* f) {
	log_ = f;
	if (log_)
		std::fprintf(log_,
		             "seq\tvblank\tpath\tdir\tdbp\tdbw\tdpsm\tdsax\tdsay\tw\th\tqwords\tea\tcontiguous\tfile\tfile_off\t"
		             "verified\tfnv\tsbp\tsbw\tspsm\tssax\tssay\truntime_key\n");
}

void AssetTracker::load_table() {
	if (table_ || !mem_) return;
	uint32_t size = 0;
	const uint8_t* ram = rt_mem_region(mem_, RT_MEM_RAM, &size);
	if (!ram || kTable + kRows * 16 > size) return;
	table_ = true;
	rows_.resize(kRows);
	for (uint32_t i = 0; i < kRows; ++i) {
		const uint8_t* r = ram + kTable + 16 * i;
		rows_[i] = {rd32(r) - kSectorBias, rd32(r + 4) - kSizeBias};
	}
}

int32_t AssetTracker::row_of(uint32_t sector, uint32_t* row_sector) const {
	for (uint32_t i = 0; i < rows_.size(); ++i) {
		const auto [s, z] = rows_[i];
		if (int32_t(z) <= 0) continue;
		if (sector >= s && sector < s + (z + kSector - 1) / kSector) {
			*row_sector = s;
			return int32_t(i);
		}
	}
	return -1;
}

void AssetTracker::insert_load(uint32_t start, const Load& l) {
	const uint32_t end = l.end;
	// Older loads under the new range are gone; the parts around it stay.
	auto it = loads_.lower_bound(start);
	if (it != loads_.begin()) --it;
	while (it != loads_.end() && it->first < end) {
		const uint32_t s = it->first;
		Load old = it->second;
		if (old.end <= start) {
			++it;
			continue;
		}
		it = loads_.erase(it);
		if (s < start) {
			Load a = old;
			a.end = start;
			loads_.emplace(s, a);
		}
		if (old.end > end) {
			Load b = old;
			b.file_off = old.file_off + (end - s);
			loads_.emplace(end, b);
		}
	}
	loads_.emplace(start, l);
}

const AssetTracker::Load* AssetTracker::load_at(uint32_t ea, uint32_t* off_in_load) const {
	auto it = loads_.upper_bound(ea);
	if (it == loads_.begin()) return nullptr;
	--it;
	if (ea >= it->second.end) return nullptr;
	*off_in_load = ea - it->first;
	return &it->second;
}

void AssetTracker::on_read(bool spu, uint32_t file_sector, uint32_t dest, uint32_t bytes) {
	if (spu || bytes == 0) return;
	load_table();
	++st_.loads;
	st_.load_bytes += bytes;
	Load l;
	l.end = dest + bytes;
	l.dest = dest;
	uint32_t rs = 0;
	l.file = row_of(file_sector, &rs);
	l.file_off = l.file >= 0 ? (file_sector - rs) * kSector : file_sector * kSector;
	l.row_read = l.file >= 0 && file_sector == rs && bytes == rows_[size_t(l.file)].second;
	l.copy = std::make_shared<std::vector<uint8_t>>(bytes);
	l.got = std::make_shared<uint32_t>(0);
	insert_load(dest, l);
}

void AssetTracker::on_ee_chunk(uint32_t pa, std::span<const uint8_t> bytes) {
	uint32_t off = 0;
	const Load* l = load_at(pa, &off);
	if (!l) return;
	const uint32_t at = pa - l->dest;
	if (at >= l->copy->size()) return;
	const size_t n = std::min(bytes.size(), l->copy->size() - at);
	std::memcpy(l->copy->data() + at, bytes.data(), n);
	*l->got += uint32_t(n);
	if (l->row_read && *l->got >= l->copy->size()) descramble(l->file, l->copy->data(), l->copy->size());
}

void AssetTracker::on_gif_dma(uint32_t addr, uint32_t qwc) {
	p3_in_.push_back(Span{p3_in_count_, qwc, addr});
	p3_in_count_ += qwc;
}

uint32_t AssetTracker::p3_addr(uint64_t index) {
	while (!p3_in_.empty() && p3_in_.front().first + p3_in_.front().n <= index) p3_in_.pop_front();
	if (p3_in_.empty() || p3_in_.front().first > index) {
		++st_.p3_unmatched_qwords;
		return 0xffffffffu;
	}
	const Span& s = p3_in_.front();
	if (s.addr == 0xffffffffu || (s.addr & 0x80000000u)) return 0xffffffffu;  // scratchpad or unknown
	return s.addr + uint32_t(index - s.first) * 16u;
}

void AssetTracker::ad_write(uint8_t reg, uint64_t v) {
	switch (reg) {
		case 0x50: bitbltbuf_ = v; return;
		case 0x51: trxpos_ = v; return;
		case 0x52: trxreg_ = v; return;
		case 0x53: break;
		default: return;
	}
	finish();  // a transfer cut short by the next one
	const uint32_t xdir = uint32_t(v & 3);
	if (xdir != 0 && xdir != 2) return;
	AssetUpload u;
	u.seq = ++seq_;
	u.vblank = vblank_;
	u.dir = uint8_t(xdir);
	u.sbp = uint32_t(bitbltbuf_ & 0x3fff);
	u.sbw = uint32_t((bitbltbuf_ >> 16) & 0x3f);
	u.spsm = uint32_t((bitbltbuf_ >> 24) & 0x3f);
	u.dbp = uint32_t((bitbltbuf_ >> 32) & 0x3fff);
	u.dbw = uint32_t((bitbltbuf_ >> 48) & 0x3f);
	u.dpsm = uint32_t((bitbltbuf_ >> 56) & 0x3f);
	u.ssax = uint32_t(trxpos_ & 0x7ff);
	u.ssay = uint32_t((trxpos_ >> 16) & 0x7ff);
	u.dsax = uint32_t((trxpos_ >> 32) & 0x7ff);
	u.dsay = uint32_t((trxpos_ >> 48) & 0x7ff);
	u.w = uint32_t(trxreg_ & 0xfff);
	u.h = uint32_t((trxreg_ >> 32) & 0xfff);
	cur_ = u;
	if (xdir == 2) {
		++st_.moves;
		active_ = true;
		finish();
		return;
	}
	const uint32_t bpp = xfer_bpp(u.dpsm);
	bytes_left_ = (uint64_t(u.w) * u.h * bpp + 7) / 8;
	if (bytes_left_ == 0) return;
	active_ = true;
	data_.clear();
	cur_.fnv = 0xcbf29ce484222325ull;
}

// n IMAGE qwords of path p whose EE addresses are ea, ea + 16, ... (ea ~0: unknown); the transfer in
// progress (if any) ends at the last of them at the earliest (gs_raw cuts the runs so).
void AssetTracker::image_qwords(rt::gif::Path p, const rt::gif::Qword* q, uint32_t n, uint32_t ea) {
	if (!active_ || cur_.dir != 0 || bytes_left_ == 0 || n == 0) return;
	if (cur_.qwords == 0) {
		cur_.path = uint8_t(p);
		cur_.ea = ea;
		cur_.contiguous = ea != 0xffffffffu;
	} else if (ea == 0xffffffffu || ea != next_ea_) {
		cur_.contiguous = false;
	}
	next_ea_ = ea == 0xffffffffu ? ea + 16u : ea + 16u * n;
	const size_t at = data_.size();
	data_.resize(at + size_t(16) * n);
	uint8_t* d = data_.data() + at;
	for (uint32_t k = 0; k < n; ++k) {
		std::memcpy(d + 16 * k, &q[k].lo, 8);
		std::memcpy(d + 16 * k + 8, &q[k].hi, 8);
	}
	if (log_)  // (only the log reads it; byte by byte it was most of the tracker's time on the guest thread)
		for (size_t k = 0; k < size_t(16) * n; ++k) cur_.fnv = (cur_.fnv ^ d[k]) * 0x100000001b3ull;
	cur_.qwords += n;
	bytes_left_ -= std::min<uint64_t>(bytes_left_, uint64_t(16) * n);
	if (bytes_left_ == 0) finish();
}

// The qwords of PATH3 output index `index` on that share one input span (at least 1, at most max).
uint32_t AssetTracker::p3_run(uint64_t index, uint32_t max) const {
	if (p3_in_.empty() || p3_in_.front().first > index) return 1;  // (unmatched: one at a time)
	const Span& s = p3_in_.front();
	return uint32_t(std::min<uint64_t>(max, s.first + s.n - index));
}

void AssetTracker::finish() {
	if (!active_) return;
	active_ = false;
	AssetUpload& u = cur_;
	if (u.dir == 0) {
		++st_.uploads;
		if (u.dpsm == 0 && ((u.w == 8 && u.h == 2) || (u.w == 16 && u.h == 16))) ++st_.clut_uploads;
		if (u.contiguous) {
			++st_.with_ea;
			uint32_t off = 0;
			const Load* l = load_at(u.ea, &off);
			if (l && l->file >= 0 && u.ea + data_.size() <= l->end) {
				u.file = l->file;
				u.file_off = l->file_off + off;
				++st_.in_file;
				const uint32_t at = u.ea - l->dest;
				const bool complete = *l->got >= l->copy->size();
				u.verified = complete && at + data_.size() <= l->copy->size() &&
				             std::memcmp(l->copy->data() + at, data_.data(), data_.size()) == 0;
				if (u.verified) ++st_.verified;
			}
		}
		if (u.file < 0 && (key_runtime_ || log_) && !data_.empty() && data_.size() <= kRuntimeMaxBytes) {
			u.runtime = true;
			u.runtime_key = runtime_key(data_.data(), data_.size());
		}
	}
	log(u);
	done_.push_back(u);
}

void AssetTracker::log(const AssetUpload& u) {
	if (!log_) return;
	std::fprintf(log_, "%llu\t%u\t%u\t%u\t0x%x\t%u\t0x%x\t%u\t%u\t%u\t%u\t%u\t", static_cast<unsigned long long>(u.seq), u.vblank,
	             u.path, u.dir, u.dbp, u.dbw, u.dpsm, u.dsax, u.dsay, u.w, u.h, u.qwords);
	if (u.ea == 0xffffffffu) std::fprintf(log_, "-\t");
	else std::fprintf(log_, "0x%x\t", u.ea);
	std::fprintf(log_, "%d\t%d\t0x%x\t%d\t%016llx\t0x%x\t%u\t0x%x\t%u\t%u\t", u.contiguous ? 1 : 0, u.file, u.file_off,
	             u.verified ? 1 : 0, static_cast<unsigned long long>(u.fnv), u.sbp, u.sbw, u.spsm, u.ssax, u.ssay);
	if (u.runtime) std::fprintf(log_, "%x\n", u.runtime_key);  // (the pack's f4095-<key>)
	else std::fprintf(log_, "-\n");
}

void AssetTracker::gs_raw(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) {
	const int pi = int(p) - 1;
	if (pi < 0 || pi > 2) {
		if (next_) next_->gs_raw(p, data, qwords);
		return;
	}
	PathState& s = ps_[pi];
	size_t start = 0;
	for (size_t i = 0; i < qwords; ++i) {
		const rt::gif::Qword& q = data[i];
		if (s.in_tag && s.flg >= 2) {
			// IMAGE (and the disabled format, read as IMAGE): a run of the tag's qwords at once, cut
			// where the PATH3 input span changes and where the transfer in progress ends (its upload
			// note goes out after its last qword, below).
			uint32_t n = uint32_t(std::min<uint64_t>(s.loop_left, qwords - i));
			if (active_ && cur_.dir == 0 && bytes_left_ != 0) n = uint32_t(std::min<uint64_t>(n, (bytes_left_ + 15) / 16));
			uint32_t ea = 0xffffffffu;
			if (p == rt::gif::Path::P3) {
				ea = p3_addr(p3_out_);
				n = p3_run(p3_out_, n);
				p3_out_ += n;
			}
			image_qwords(p, &q, n, ea);
			s.loop_left -= n;
			if (s.loop_left == 0) s.in_tag = false;
			i += n - 1;
			if (!done_.empty() && on_upload) {
				if (next_) next_->gs_raw(p, data + start, i + 1 - start);
				start = i + 1;
				for (const AssetUpload& u : done_) on_upload(u);
				done_.clear();
			}
			continue;
		}
		if (p == rt::gif::Path::P3) p3_addr(p3_out_++);  // (the spans before it go)
		if (!s.in_tag) {
			const uint32_t nloop = uint32_t(q.lo & 0x7fff);
			s.flg = uint8_t((q.lo >> 58) & 3);
			s.nreg = uint32_t((q.lo >> 60) & 0xf);
			if (s.nreg == 0) s.nreg = 16;
			for (uint32_t r = 0; r < 16; ++r) s.regs[r] = uint8_t((q.hi >> (4 * r)) & 0xf);
			s.reg_idx = 0;
			s.loop_left = s.flg == 1 ? nloop * s.nreg : nloop;  // REGLIST counts 64-bit words
			s.in_tag = s.loop_left != 0;
		} else if (s.flg == 0) {  // PACKED
			if (s.regs[s.reg_idx] == 0xe) ad_write(uint8_t(q.hi & 0xff), q.lo);
			if (++s.reg_idx == s.nreg) {
				s.reg_idx = 0;
				if (--s.loop_left == 0) s.in_tag = false;
			}
		} else {  // REGLIST: two words a qword (the last one may be padding); IMAGE is above
			s.loop_left -= std::min<uint32_t>(s.loop_left, 2);
			if (s.loop_left == 0) s.in_tag = false;
		}
		if (!done_.empty() && on_upload) {
			if (next_) next_->gs_raw(p, data + start, i + 1 - start);
			start = i + 1;
			for (const AssetUpload& u : done_) on_upload(u);
			done_.clear();
		}
	}
	if (!on_upload) done_.clear();
	if (next_ && start < qwords) next_->gs_raw(p, data + start, qwords - start);
}

}  // namespace rt::boot
