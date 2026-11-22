// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --asset-log / --gs-asset-textures (TTT SCPS-56002):
// where each GS image upload comes from. Every game file is a row of TEKKEN.BIN's directory
// table (EE 0x506640) read through the RSPU2DRV HLE into EE RAM; the GIF
// DMA channel then sends texture and CLUT uploads straight out of the loaded files (prebuilt GIF
// packets). The tracker records the loads (EE range -> file id and offset,
// with a copy of the bytes for checking), the PATH3 DMA spans (their EE addresses), and parses
// the GIF packets in the order the GS gets them (it sits between rt_gif's raw output and the
// GS), so each host-to-local transfer gets the EE address of its data and from that the file
// and the offset in it. A transfer is "verified" when its data equal the loaded file's bytes.
#pragma once

#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "rt_gif/gif.h"
#include "rt_mem.h"

namespace rt::boot {

// One GS transfer (TRXDIR written) as the GS sees it.
struct AssetUpload {
	uint64_t seq = 0;      // transfers so far
	uint32_t vblank = 0;
	uint8_t path = 0;      // the path of its first IMAGE qword (0: none, a local-to-local move)
	uint8_t dir = 0;       // TRXDIR.XDIR: 0 host to local, 2 local to local
	uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, w = 0, h = 0;
	uint32_t sbp = 0, sbw = 0, spsm = 0, ssax = 0, ssay = 0;  // a move's source
	uint32_t qwords = 0;   // IMAGE qwords that went into it
	uint32_t ea = 0xffffffffu;  // EE physical address of its first data qword (PATH3; else unknown)
	bool contiguous = false;    // all its data came from one EE range in order
	int32_t file = -1;          // TEKKEN.BIN row holding the data, -1 unknown
	uint32_t file_off = 0;      // byte offset of the data in that file
	bool verified = false;      // the data equal the file's bytes there
	uint64_t fnv = 0;           // FNV-1a 64 of the data qwords (computed only with a log)
	// A run-time image (no file holds its data: the boot logos' textures and CLUTs): with
	// set_key_runtime, its content key (runtime_key of the data), named in a pack as
	// f<kRuntimeFile>-<key>.
	bool runtime = false;
	uint32_t runtime_key = 0;
};

// The pack's file id of the run-time images (TEKKEN.BIN has fewer rows).
inline constexpr int32_t kRuntimeFile = 4095;
// The content key of a run-time image's data: FNV-1a 64 over its 64-bit words, folded to 32 bits.
uint32_t runtime_key(const uint8_t* data, size_t bytes);

class AssetTracker final : public rt::gif::GsRawSink {
public:
	explicit AssetTracker(rt::gif::GsRawSink* next);
	void set_mem(RtMem* mem) { mem_ = mem; }  // the host's (before the first load)
	~AssetTracker() override;

	// TSV of every transfer (header first); nullptr: none. Not owned.
	void set_log(FILE* f);
	void set_vblank(uint32_t v) { vblank_ = v; }
	// Key the uploads no file holds by their content (AssetUpload::runtime), up to kRuntimeMaxBytes.
	void set_key_runtime(bool on) { key_runtime_ = on; }
	static constexpr size_t kRuntimeMaxBytes = 256 * 1024;
	// Called after each finished transfer, before the GS gets anything after it (the asset map).
	std::function<void(const AssetUpload&)> on_upload;

	// rt::rspu2::Driver::set_read_fn and its EE sink.
	void on_read(bool spu, uint32_t file_sector, uint32_t dest, uint32_t bytes);
	void on_ee_chunk(uint32_t pa, std::span<const uint8_t> bytes);
	// HostConfig::on_gif_dma.
	void on_gif_dma(uint32_t addr, uint32_t qwc);

	void gs_raw(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;

	struct Stats {
		uint64_t loads = 0, load_bytes = 0, uploads = 0, moves = 0, with_ea = 0, in_file = 0, verified = 0,
		         clut_uploads = 0, p3_unmatched_qwords = 0;
	};
	const Stats& stats() const { return st_; }

private:
	struct Load {
		uint32_t end;       // EE end (exclusive)
		int32_t file;       // row, -1 when the sector is in no row
		uint32_t file_off;  // offset in the file of the load's first byte
		uint32_t dest;      // EE start of the whole load (copy index base)
		std::shared_ptr<std::vector<uint8_t>> copy;  // the bytes as read (first 2 KiB descrambled once complete)
		std::shared_ptr<uint32_t> got;               // bytes received so far
		bool row_read = false;  // a whole row from its start (the game descrambles it)
	};
	struct PathState {
		uint32_t loop_left = 0;  // tag loops left (PACKED, REGLIST, IMAGE)
		uint32_t nreg = 0, reg_idx = 0;
		uint8_t regs[16] = {};
		uint8_t flg = 0;
		bool in_tag = false;
		bool half = false;  // REGLIST: an odd register count leaves a padding word
	};
	void load_table();
	int32_t row_of(uint32_t sector, uint32_t* row_sector) const;
	void insert_load(uint32_t start, const Load& l);
	const Load* load_at(uint32_t ea, uint32_t* off_in_load) const;
	uint32_t p3_addr(uint64_t index);  // EE address of PATH3 output qword `index`, ~0 unknown
	void ad_write(uint8_t reg, uint64_t v);
	void image_qwords(rt::gif::Path p, const rt::gif::Qword* q, uint32_t n, uint32_t ea);
	uint32_t p3_run(uint64_t index, uint32_t max) const;
	void finish();
	void log(const AssetUpload& u);

	rt::gif::GsRawSink* next_;
	RtMem* mem_ = nullptr;
	FILE* log_ = nullptr;
	bool key_runtime_ = false;
	uint32_t vblank_ = 0;
	Stats st_;
	std::vector<std::pair<uint32_t, uint32_t>> rows_;  // (sector, size) per row; size -1: empty
	bool table_ = false;
	std::map<uint32_t, Load> loads_;  // by EE start; ranges never overlap
	// PATH3 input spans in order: (first output index, qwords, EE address).
	struct Span {
		uint64_t first;
		uint32_t n, addr;
	};
	std::deque<Span> p3_in_;
	uint64_t p3_in_count_ = 0, p3_out_ = 0;
	PathState ps_[3];
	// The GS's transfer registers and the transfer in progress.
	uint64_t bitbltbuf_ = 0, trxpos_ = 0, trxreg_ = 0;
	bool active_ = false;
	AssetUpload cur_;
	uint64_t bytes_left_ = 0;
	uint32_t next_ea_ = 0;
	std::vector<uint8_t> data_;  // the transfer's data (for the check against the file)
	uint64_t seq_ = 0;
	std::vector<AssetUpload> done_;  // finished transfers waiting for on_upload (after their qwords reach the GS)
};

}  // namespace rt::boot
