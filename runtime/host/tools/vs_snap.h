// SPDX-License-Identifier: GPL-3.0-or-later
//
// The VS-select snapshot file. An online match
// starts at VS character select from this file instead of the boot and the autopilot (O3b): the
// machine as it is at the first VBLANK after the autopilot is done (O3d's "select" start point),
// written once by `rt-boot ... --make-vs-snapshot FILE` and read at the first start of a lobby
// run. The file is game-derived data (guest memory): it stays beside the game's files, never in
// git.
//
// Identity: a file is used only by the rt-boot build that made it (the binary's hash), for the same
// simulation profile (sim_profile.h: module, ELF, the options that change guest state) and file
// format, and only when its body is whole (a check over the bytes) and, once read, its state hash
// is the header's. The peers still agree on the start point by that hash (protocol 2's offers): a
// file-loaded "VS select" is the same state, with the same hash, as one made by booting with the
// canonical input delay (kCanonDelay; the autopilot's presses land `delay` VBLANKs later, so the
// state at select depends on it).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "rt_cdvd/cdvd.h"
#include "rt_host/host.h"
#include "rt_rspu2/rspu2.h"
#include "rt_snap.hpp"
#include "rt_spu2/spu2.h"
#include "state_hash.h"

namespace rt::host {

// runtime/host/src/snap_file.cpp
template <>
void SnapAccess::io<rt::cdvd::Drive>(rt::snap::Archive& a, rt::cdvd::Drive& d);

// rt-boot's own parts of the machine: the sound driver HLE and the SPU2 limb (not the callbacks
// they were wired with, nor the disc image).
template <>
inline void SnapAccess::io<rt::spu2::Spu2>(rt::snap::Archive& a, rt::spu2::Spu2& s) {
	a.tag("SPU2");
	rt::snap::fields(a, s.ram_.vec(), s.voices_, s.keyed_, s.sfifo_, s.spend_, s.s_inter_, s.s_counter_, s.s_pitch_, s.s_vol_l_,
	                 s.s_vol_r_, s.s_mono_, s.s_prev_, s.s_cur_, s.s_last_, s.sq_, s.stats_);
}

template <>
inline void SnapAccess::io<rt::rspu2::Driver>(rt::snap::Archive& a, rt::rspu2::Driver& d) {
	a.tag("RSPU");
	rt::snap::fields(a, d.bgm_, d.movie_audio_, d.stereo_, d.master_, d.fade_, d.fade_from_, d.fade_to_, d.fade_len_,
	                 d.fade_left_, d.movie_wait_, d.movie_started_, d.movie_bounded_, d.movie_left_, d.movie_audio_len_,
	                 d.movie_vol_, d.movie_id_, d.ee_pending_, d.ee_discard_, d.ee_buf_, d.staging_);
	io(a, d.drive_);
	rt::snap::fields(a, d.spu_.vec(), d.reply_, d.rd_, d.auto_tick_, d.abort_, d.inited_, d.voices_idle_, d.stream_active_,
	                 d.stream_stop_, d.feed_done_, d.stream_lsn_, d.stream_head_, d.stream_body_, d.stream_pos_,
	                 d.data_lsn_, d.notify_, d.core_, d.volume_, d.track_, d.last_, d.rows_, d.ops_.v, d.log_.v, d.counts_.v,
	                 d.stats_);
}

}  // namespace rt::host

namespace rt::boot::vssnap {

constexpr uint32_t kFormat = 1;
constexpr int kCanonDelay = 2;  // the lobby's default input delay (lobby.h)
constexpr char kMagic[8] = {'T', 'T', 'T', 'V', 'S', 'S', 'N', 'P'};
constexpr const char* kFileName = "vs-select.snap";

struct Header {
	char magic[8];
	uint32_t format, header_bytes;
	uint64_t build_id, profile_id;
	uint64_t state_hash;  // the whole state hash (state_hash.h, not guest_only) at the snapshot
	uint64_t frame;       // the start point (the snapshot's VBLANK + 1)
	uint64_t vblank;
	uint64_t body_bytes, body_check;
	uint32_t delay, reserved;
};
static_assert(sizeof(Header) == 80, "the header's layout");

inline uint64_t body_check(const std::vector<uint8_t>& b) {
	return rt::boot::StateHash::mix_block(b.data(), b.size(), 0x4f33675f736e6170ull);
}

// Writes header + body (FILE.tmp, then renamed over FILE: a reader never sees half a file).
inline bool write(const std::string& path, Header h, const std::vector<uint8_t>& body, std::string* err) {
	std::memcpy(h.magic, kMagic, 8);
	h.format = kFormat;
	h.header_bytes = sizeof(Header);
	h.body_bytes = body.size();
	h.body_check = body_check(body);
	const std::string tmp = path + ".tmp";
	std::FILE* f = std::fopen(tmp.c_str(), "wb");
	if (!f) {
		if (err) *err = "cannot write " + tmp;
		return false;
	}
	bool ok = std::fwrite(&h, sizeof h, 1, f) == 1 && (body.empty() || std::fwrite(body.data(), 1, body.size(), f) == body.size());
	ok = std::fclose(f) == 0 && ok;
	std::error_code ec;
	if (ok) std::filesystem::rename(tmp, path, ec);
	if (!ok || ec) {
		std::filesystem::remove(tmp, ec);
		if (err) *err = "cannot write " + path;
		return false;
	}
	return true;
}

// Reads FILE and checks what can be checked before the machine runs: the magic, the format, the
// build, the profile and the body's bytes. The state hash is checked once the body is read into a
// snapshot (rt_boot.cpp).
inline bool read(const std::string& path, uint64_t build_id, uint64_t profile_id, Header* h, std::vector<uint8_t>* body,
                 std::string* why) {
	why->clear();
	std::FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) {
		*why = "missing";
		return false;
	}
	Header x{};
	bool ok = std::fread(&x, sizeof x, 1, f) == 1;
	if (!ok || std::memcmp(x.magic, kMagic, 8) != 0) *why = "not a VS-select snapshot";
	else if (x.format != kFormat || x.header_bytes != sizeof(Header)) *why = "another file format";
	else if (x.build_id != build_id) *why = "made by another rt-boot build";
	else if (x.profile_id != profile_id) *why = "another simulation profile";
	else if (x.body_bytes > (uint64_t(1) << 30)) *why = "damaged (size)";
	if (why->empty()) {
		body->resize(size_t(x.body_bytes));
		if (std::fread(body->data(), 1, body->size(), f) != body->size() || std::fgetc(f) != EOF) *why = "damaged (size)";
		else if (body_check(*body) != x.body_check) *why = "damaged (check)";
	}
	std::fclose(f);
	if (!why->empty()) return false;
	*h = x;
	return true;
}

// The default place: beside the rt-boot binary, or in its parent folder (a portable folder keeps
// the binary in bin\).
inline std::string default_path(const std::string& exe_dir) {
	namespace fs = std::filesystem;
	std::error_code ec;
	fs::path d = fs::path(exe_dir);
	if (d.filename().empty()) d = d.parent_path();  // "...\bin\" as SDL_GetBasePath gives it
	const fs::path a = d / kFileName, b = d.parent_path() / kFileName;
	if (fs::exists(a, ec)) return a.string();
	if (fs::exists(b, ec)) return b.string();
	return a.string();
}

}  // namespace rt::boot::vssnap
