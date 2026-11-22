// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --n12a-capture DIR@V:
// what a native renderer of VBLANK V needs, for offline work (rt-n12a-chars) and checks.
//
//   gs.bin       every GS write of VBLANK V in order (GsLogRec), preceded by the GS register
//                state at its start (kind kState: the last value of every register written since
//                boot, kPriv for the privileged registers); IMAGE chunks carry their qwords
//   ee_begin.bin EE main memory (32 MiB) at the start of V; ee_end.bin at its end
//   vram_begin.bin, vram_end.bin  the SoftGs local memory (4 MiB) at both ends (--gs soft only)
//   calls.bin, data.bin, micro.bin  Host::vu0_capture_begin's files for the same VBLANK
//
// Everything written is game-derived: keep DIR in the work folder, outside every git work tree.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "rt_gif/gif.h"

namespace rt::boot {

// One record of gs.bin (16 bytes, little-endian), followed for kImage by `n` qwords.
struct GsLogRec {
	enum Kind : uint8_t { kWrite = 0, kImage = 1, kPacketEnd = 2, kPriv = 3, kState = 4, kVblank = 5 };
	uint8_t kind = 0;
	uint8_t reg = 0;   // kWrite/kState: the GS register; kImage/kPacketEnd: unused
	uint8_t path = 0;  // rt::gif::Path
	uint8_t flags = 0;  // kWrite: rt::gif::GsWrite::flags (kClutLoad...)
	uint32_t n = 0;    // kImage: qwords that follow; kPriv: the register offset
	uint64_t value = 0;
};
static_assert(sizeof(GsLogRec) == 16, "gs.bin records are 16 bytes");

// A pass-through sink: always keeps the last value of every GS register (cheap), and while a
// file is open logs every call.
class GsLog final : public rt::gif::GsSink {
public:
	explicit GsLog(rt::gif::GsSink* next) : next_(next) {}
	~GsLog() override { close(); }
	GsLog(const GsLog&) = delete;
	GsLog& operator=(const GsLog&) = delete;

	bool open(const char* path) {
		close();
		f_ = std::fopen(path, "wb");
		if (!f_) return false;
		for (unsigned r = 0; r < 256; ++r)
			if (seen_[r]) put(GsLogRec{GsLogRec::kState, uint8_t(r), 0, 0, 0, last_[r]});
		for (unsigned i = 0; i < 16; ++i)
			if (priv_seen_[i]) put(GsLogRec{GsLogRec::kPriv, 0, 0, 0, i << 4, priv_[i]});
		return true;
	}
	void close() {
		if (f_) std::fclose(f_);
		f_ = nullptr;
	}
	bool active() const { return f_ != nullptr; }

	void gs_write(const rt::gif::GsWrite& w) override {
		last_[w.reg] = w.value;
		seen_[w.reg] = true;
		if (f_) put(GsLogRec{GsLogRec::kWrite, w.reg, uint8_t(w.path), uint8_t(w.flags), 0, w.value});
		if (next_) next_->gs_write(w);
	}
	void gs_image(rt::gif::Path p, const rt::gif::Qword* d, size_t n) override {
		if (f_) {
			put(GsLogRec{GsLogRec::kImage, 0, uint8_t(p), 0, uint32_t(n), 0});
			std::fwrite(d, sizeof(rt::gif::Qword), n, f_);
		}
		if (next_) next_->gs_image(p, d, n);
	}
	void gs_packet_end(rt::gif::Path p) override {
		if (f_) put(GsLogRec{GsLogRec::kPacketEnd, 0, uint8_t(p), 0, 0, 0});
		if (next_) next_->gs_packet_end(p);
	}
	void gs_priv_write(uint32_t offset, uint64_t value) override {
		priv_[(offset >> 4) & 15u] = value;
		priv_seen_[(offset >> 4) & 15u] = true;
		if (f_) put(GsLogRec{GsLogRec::kPriv, 0, 0, 0, offset, value});
		if (next_) next_->gs_priv_write(offset, value);
	}

private:
	void put(const GsLogRec& r) { std::fwrite(&r, sizeof r, 1, f_); }
	rt::gif::GsSink* next_;
	std::FILE* f_ = nullptr;
	uint64_t last_[256] = {};
	bool seen_[256] = {};
	uint64_t priv_[16] = {};
	bool priv_seen_[16] = {};
};

inline bool write_file(const std::string& path, const void* data, size_t bytes) {
	std::FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(data, 1, bytes, f) == bytes;
	return std::fclose(f) == 0 && ok;
}

}  // namespace rt::boot
