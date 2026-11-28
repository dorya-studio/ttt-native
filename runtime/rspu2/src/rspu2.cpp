// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_rspu2: the RSPU2DRV RPC server as host HLE (runtime/rspu2/README.md). Section numbers in
// comments are those of the analysis notes rspu2drv.md (not in this source tree) unless another
// file is named.

#include "rt_rspu2/rspu2.h"

#include <algorithm>
#include <cstring>

#include "rt_sif.hpp"

namespace rt::rspu2 {

namespace {

constexpr std::size_t kLogCap = 1u << 16;
constexpr uint32_t kMaxRetries = 8; // the IRX retries a failed chunk forever; we give up [I]
constexpr size_t kBgmLead = 44100;  // stream frames kept queued ahead (about a second)
constexpr size_t kMovieWaitCap = 0x80000; // the IRX's ring (0xaf40-0x8af40); FUN_00002c6c drops what does not fit

uint32_t word(const uint8_t *p, uint32_t ssize, uint32_t i) {
	if (!p || 4 * i + 4 > ssize) return 0;
	uint32_t v;
	std::memcpy(&v, p + 4 * i, 4);
	return v;
}

uint32_t le32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24));
}
uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

// Byte-code lengths (section 3, "0x7f0f byte-code"); 0 = not a command.
uint32_t op_len(uint8_t op) {
	switch (op) {
	case 0x40: case 0x45: case 0x5C: return 2;
	case 0x44: return 3;
	case 0x43: case 0x50: case 0x51: case 0x5D: return 1;
	default: return 0;
	}
}

// The first byte offset in b whose 16-byte ADPCM block names a filter above 4: not sound (the
// movie stream's head sectors after the audio's end hold other data). b.size() if none.
size_t first_non_adpcm(std::span<const uint8_t> b) {
	for (size_t o = 0; o + 16 <= b.size(); o += 16)
		if ((b[o] >> 4) > 4) return o;
	return b.size();
}

} // namespace

Driver::Driver(EeSink ee)
    : ee_(std::move(ee)), staging_(kStagingBytes, 0),
      drive_([this](uint32_t off, std::span<const uint8_t> b) {
	      // The IRX's own sceCdRead target: one IOP staging buffer (section 2).
	      if (off > staging_.size() || b.size() > staging_.size() - off) return false;
	      std::memcpy(staging_.data() + off, b.data(), b.size());
	      return true;
      }),
      spu_(kSpuRamBytes) {
	drive_.set_sectors_per_service(kChunkSectors);
}

uint64_t Driver::count(uint32_t fno) const {
	auto it = counts_.v.find(fno);
	return it == counts_.v.end() ? 0 : it->second;
}

void Driver::put_reply_word(int32_t r) {
	const uint32_t u = static_cast<uint32_t>(r);
	std::memcpy(reply_.data(), &u, 4);
}

uint32_t Driver::status() const {
	uint32_t s = 0;
	if (rd_.active) s |= kStReadActive;
	if (!stream_active_) s |= kStStreamIdle;
	if (stream_active_ && feed_done_) s |= kStFeedDone;
	if (bgm_ready_status_ && cued_) s |= kStBgmReady;
	return s;
}

int32_t Driver::driver_init(uint32_t magic, uint32_t notify) {
	if (magic != kInitMagic) return -1;
	// The IRX's 0xee4: sceCdDiskReady(0) until 1, sceCdMmode(DVD), then sceCdSearchFile until
	// it succeeds (section 2). The HLE asks once and fails instead of spinning [I].
	drive_.sceCdInit(rt::cdvd::k::InitInit);
	drive_.sceCdMmode(rt::cdvd::k::MmodeDvd);
	if (drive_.sceCdDiskReady(0) != rt::cdvd::k::Complete) return -1;
	rt::cdvd::CdlFile f;
	if (!drive_.sceCdSearchFile(&f, kDataFile)) return -1;
	data_lsn_ = f.lsn;
	notify_ = notify;
	inited_ = true;
	read_movie_table();
	return 0; // the IRX's success value is [?]; io_init does not test it [I]
}

void Driver::read_movie_table() {
	// The IRX carries its movie table in its own data (module address kMovieTableAddr); the
	// HLE reads it from the driver's file on the inserted disc, so it holds no game data. The
	// file is an IOP module: an ELF whose PT_LOAD segment holds the module image.
	movie_audio_len_.fill(0);
	movie_vol_.fill(0);
	rt::cdvd::CdlFile f;
	if (!drive_.sceCdSearchFile(&f, kDriverFile) || f.size < 0x34) return;
	const uint32_t sectors = std::min<uint32_t>((f.size + rt::cdvd::kSector - 1) / rt::cdvd::kSector,
	                                            kStagingBytes / rt::cdvd::kSector);
	const rt::cdvd::ReadMode m{};
	drive_.sceCdRead(f.lsn, sectors, 0, m);
	drive_.sceCdSync(0);
	if (drive_.sceCdGetError() != rt::cdvd::k::ErNo) return;
	const uint8_t *p = staging_.data();
	const uint32_t n = std::min<uint32_t>(f.size, sectors * rt::cdvd::kSector);
	if (std::memcmp(p, "\x7f" "ELF", 4) != 0 || p[4] != 1 || p[5] != 1) return; // ELF32, little endian
	const uint32_t phoff = le32(p + 0x1C), phent = le16(p + 0x2A), phnum = le16(p + 0x2C);
	if (phent < 32) return;
	for (uint32_t i = 0; i < phnum; ++i) {
		const uint64_t ph = uint64_t(phoff) + uint64_t(i) * phent;
		if (ph + 32 > n) return;
		const uint8_t *h = p + ph;
		if (le32(h) != 1) continue; // PT_LOAD
		const uint32_t off = le32(h + 4), vaddr = le32(h + 8), filesz = le32(h + 16);
		if (kMovieTableAddr < vaddr || kMovieTableAddr - vaddr >= filesz) continue;
		const uint64_t at = uint64_t(off) + (kMovieTableAddr - vaddr);
		for (uint32_t r = 0; r < kMovieRows; ++r) {
			const uint64_t o = at + uint64_t(r) * 12u;
			if (o + 12 > n || o + 12 > uint64_t(off) + filesz) break;
			const uint32_t w0 = le32(p + o), stream = le32(p + o + 4), audio = le32(p + o + 8);
			if (w0 == 0 && stream == 0 && audio == 0) break; // the table's end
			if (audio > stream) break;                       // not this table
			movie_vol_[r] = static_cast<uint16_t>(w0 & 0xFFFFu);
			movie_audio_len_[r] = audio;
			++stats_.movie_rows;
		}
		return;
	}
}

int32_t Driver::start_read(bool spu, uint32_t a0, uint32_t a1, uint32_t a2) {
	// Handler 0x2dec (section 2; tekken-bin.md section 1).
	if (rd_.active || !inited_) return -1;
	int32_t bytes = spu ? static_cast<int32_t>((a2 - kSpuSizeBias) & ~0x3Fu) : static_cast<int32_t>(a2 - kSizeBias);
	if (bytes < 0) bytes = 0; // an empty row (size field 0x3509, size -1)
	rd_ = Read{};
	rd_.spu = spu;
	rd_.lsn = data_lsn_ + a0 - kSectorBias;
	rd_.left = static_cast<uint32_t>(bytes);
	rd_.dest = spu ? a1 : (a1 & 0x1FFFFFFFu);
	rd_.active = rd_.left > 0;
	abort_ = false;
	if (read_fn_ && rd_.active) read_fn_(spu, a0 - kSectorBias, rd_.dest, rd_.left);
	return 0;
}

int32_t Driver::stream_start(uint32_t a0, uint32_t id, uint32_t head, uint32_t body) {
	// Handler 0x2600: only from idle (0x11b5f2 == 1) and with no file read active; the stream
	// reads TEKKEN.BIN sequentially from sector a0 - bias. The IRX bounds it by the size in its
	// own table 0x9e94[a1]; the EE stops feeding at its own byte count first [V movie_stream_loop
	// 0x39f200, movie_audio_feed 0x39f860], so the HLE needs no bound but the image's end [I].
	// The file is interleaved in blocks of a2 + a3 sectors: the reader 0x27ec reads one block
	// per sceCdRead into an IOP buffer, gives the first a2 sectors to the SPU2 side (0x2c6c) and
	// queues the a3 sectors after them (0x11b6c4 = buffer + a2 * 0x800, 0x11b6c0 = a3) for the
	// EE feeds. a3 == 0 is taken as "no interleave" [I].
	if (!inited_ || rd_.active || stream_active_) return -1;
	stream_active_ = true;
	stream_stop_ = false;
	feed_done_ = false; // 0x11b5f6 is set only by the worker after a feed (0x2a58)
	stream_lsn_ = data_lsn_ + a0 - kSectorBias;
	stream_head_ = body ? head : 0;
	stream_body_ = body;
	stream_pos_ = 0;
	++stats_.stream_starts;
	if (spu2_) {
		// FUN_00002600 stops the BGM (0x63e) and resets the ring (0xe9c); the head sectors fill
		// it from now on, SpuSt starts playing them with '\' (FUN_00001d58). The volume is the
		// movie table's for id a1 (0x6d8), 0x3333 without one (FUN_0000181c state 3).
		bgm_stop();
		movie_audio_ = true;
		movie_started_ = false;
		movie_bounded_ = false;
		movie_left_ = 0;
		movie_wait_.clear();
		movie_id_ = id;
		spu2_->stream_clear();
		apply_stream_volume();
	}
	return 0;
}

void Driver::movie_push(std::span<const uint8_t> b) {
	if (!movie_audio_) return;
	if (!movie_started_) {
		const size_t room = kMovieWaitCap - std::min(kMovieWaitCap, movie_wait_.size());
		const size_t n = std::min(room, b.size());
		movie_wait_.insert(movie_wait_.end(), b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n));
		stats_.movie_audio_cut += b.size() - n;
		return;
	}
	size_t n = b.size();
	if (movie_bounded_) n = static_cast<size_t>(std::min<uint64_t>(n, movie_left_));
	// Past the audio the head sectors hold other data; never decode that as sound.
	const size_t sound = first_non_adpcm(b.first(n));
	if (sound < n) {
		n = sound & ~size_t(kMovieAudioStep - 1);
		movie_bounded_ = true;
		movie_left_ = n;
	}
	if (n) spu2_->stream_push(b.first(n));
	if (movie_bounded_) movie_left_ -= n;
	stats_.movie_audio_bytes += n;
	stats_.movie_audio_cut += b.size() - n;
}

void Driver::movie_audio_begin(uint32_t id) {
	// '\' id (FUN_00001d58): type 4, loop count 1, and 0x648 = the table's audio bytes for id,
	// which FUN_00000fc0 counts down by 0x800 per SpuSt step until the stream stops. Without a
	// table the audio plays until its data stops being ADPCM.
	if (!spu2_ || !movie_audio_ || movie_started_) return;
	movie_started_ = true;
	const uint32_t len = id < kMovieRows ? movie_audio_len_[id] : 0;
	if (len) {
		movie_bounded_ = true;
		movie_left_ = (uint64_t(len) + kMovieAudioStep - 1) & ~uint64_t(kMovieAudioStep - 1);
	}
	std::vector<uint8_t> w;
	w.swap(movie_wait_);
	movie_push(w);
	apply_stream_volume();
}

void Driver::movie_audio_end() {
	// A stop (0x205a, 'C', ']') sets 0x63e; the next SpuSt step stops voices 22/23 (FUN_00000fc0),
	// so what is still queued is not played.
	if (!movie_audio_) return;
	if (spu2_ && spu2_->stream_playing()) ++stats_.movie_audio_stops;
	if (spu2_) spu2_->stream_clear();
	movie_audio_ = false;
	movie_started_ = false;
	movie_wait_.clear();
}

int32_t Driver::stream_feed(uint32_t ee_dest, uint32_t sectors) {
	// Handler 0x2f48 queues `sectors` sectors for EE address ee_dest; the worker 0x2a58 sends
	// them from its IOP double buffer with sceSifSendCmd(0, ..., ee_dest, n << 11) (a SIF DMA to
	// the EE plus user command 0) and then sets 0x11b5f6, i.e. status bit 0x20. A stop request
	// (0x205a(0), 0x11b6d4) makes the next feed end at once. The HLE delivers the whole feed
	// here, synchronously: the EE polls 0x2030 once a VBLANK until bit 0x20 is up [V 0x39f8e0-
	// 0x39f920], so finishing early is never observable as anything but a fast drive [I].
	if (!stream_active_) {
		++stats_.stream_refused;
		return -1;
	}
	feed_done_ = false;
	++stats_.stream_feeds;
	const uint32_t dest0 = ee_dest & 0x1FFFFFFFu;
	uint32_t dest = dest0;
	const uint32_t step = kStagingBytes / rt::cdvd::kSector;
	while (sectors > 0 && !stream_stop_) {
		if (stream_body_ && stream_pos_ == 0 && stream_head_) {
			// The block's head sectors: the SPU2 side's (FUN_00002c6c copies them into the
			// IRX's audio ring, which SpuSt plays on voices 22/23 of core 0). Without a limb they
			// are skipped.
			bool fed = false;
			if (spu2_) {
				const rt::cdvd::ReadMode hm{};
				drive_.sceCdRead(stream_lsn_, stream_head_, 0, hm);
				drive_.sceCdSync(0);
				if (drive_.sceCdGetError() == rt::cdvd::k::ErNo) {
					movie_push(std::span<const uint8_t>(staging_.data(), stream_head_ * rt::cdvd::kSector));
					stats_.audio_sectors += stream_head_;
					fed = true;
				}
			}
			if (!fed) stats_.stream_skipped += stream_head_;
			stream_lsn_ += stream_head_;
		}
		uint32_t n = std::min(sectors, step);
		if (stream_body_) n = std::min(n, stream_body_ - stream_pos_);
		const rt::cdvd::ReadMode mode{};
		drive_.sceCdRead(stream_lsn_, n, 0, mode);
		drive_.sceCdSync(0);
		if (drive_.sceCdGetError() != rt::cdvd::k::ErNo) {
			++stats_.stream_errors; // past the image: the feed ends short [I]
			break;
		}
		const uint32_t bytes = n * rt::cdvd::kSector;
		if (!ee_ || !ee_(dest, std::span<const uint8_t>(staging_.data(), bytes))) {
			++stats_.sink_errors;
			++stats_.stream_errors;
			break;
		}
		if (chunk_) chunk_(dest, bytes);
		stream_lsn_ += n;
		if (stream_body_) stream_pos_ = (stream_pos_ + n) % stream_body_;
		dest += bytes;
		sectors -= n;
		stats_.stream_sectors += n;
		stats_.stream_bytes += bytes;
	}
	feed_done_ = true;
	return 0;
}

void Driver::tick() {
	// The worker's states 4/5/6 (0x1eb0): one chunk, then hand it on.
	if (!rd_.active) return;
	if (abort_) { // 0x2050: honoured after the current chunk
		rd_.active = false;
		abort_ = false;
		return;
	}
	const uint32_t sectors = std::min(kChunkSectors, (rd_.left + rt::cdvd::kSector - 1) / rt::cdvd::kSector);
	const rt::cdvd::ReadMode mode{};
	drive_.sceCdRead(rd_.lsn, sectors, 0, mode);
	drive_.sceCdSync(0);
	if (drive_.sceCdGetError() != rt::cdvd::k::ErNo) {
		++stats_.read_errors;
		if (++rd_.retries > kMaxRetries) rd_.active = false;
		return; // retry the chunk on the next tick
	}
	rd_.retries = 0;
	const uint32_t n = std::min(rd_.left, sectors * rt::cdvd::kSector);
	if (rd_.spu) {
		// sceSpu2SetTransferStartAddr + sceSpu2Write (section 2): clipped to SPU2 RAM.
		uint32_t m = 0;
		if (rd_.dest < kSpuRamBytes) m = std::min(n, kSpuRamBytes - rd_.dest);
		if (m < n) ++stats_.clipped;
		if (m) std::memcpy(spu_.write() + rd_.dest, staging_.data(), m);
		if (m && spu2_) spu2_->write_ram(rd_.dest, std::span<const uint8_t>(staging_.data(), m));
		stats_.bytes_spu += n;
	} else {
		if (!ee_ || !ee_(rd_.dest, std::span<const uint8_t>(staging_.data(), n))) ++stats_.sink_errors;
		stats_.bytes_ee += n;
		if (chunk_) chunk_(rd_.dest, n);
	}
	++stats_.chunks;
	rd_.lsn += sectors;
	rd_.dest += n;
	rd_.left -= n;
	if (rd_.left == 0) rd_.active = false;
}

void Driver::resident_voices(bool key) {
	// FUN_000012f0's type-2 branch, then FUN_0000181c state 3's SpuSetKey(1, 0xc00000): voices
	// 22 and 23 of core 0 play the two halves in SPU2 RAM at 44.1 kHz, attribute mask 0xff93
	// (volume, pitch, start address, the ADSR modes and rates: attack linear 0, sustain level
	// 0xf, sustain linear-increase 0, release linear-decrease 3). The loop comes from the
	// ADPCM block flags.
	const int32_t v = static_cast<int32_t>((master_ * bgm_.row_vol * fade_) >> 14);
	const int16_t full = static_cast<int16_t>(std::min<int32_t>(v, 0x3FFF));
	const int16_t mono = static_cast<int16_t>(full * 0x41 / 100);
	rt::spu2::VoiceAttr a;
	a.mask = 0xFF93u;
	a.pitch = rt::spu2::kPitch441;
	a.a_mode = 1;
	a.s_mode = 1;
	a.r_mode = 3;
	a.rr = 3;
	a.sl = 0xF;
	a.voice = 1u << 22;
	a.addr = kResidentLeft;
	a.vol_l = stereo_ ? full : mono;
	a.vol_r = stereo_ ? int16_t(0) : mono;
	spu2_->set_voice_attr(0, a);
	a.voice = 1u << 23;
	a.addr = kResidentRight;
	a.vol_l = stereo_ ? int16_t(0) : mono;
	a.vol_r = stereo_ ? full : mono;
	spu2_->set_voice_attr(0, a);
	if (key) spu2_->key_on(0, kBgmVoices);
}

void Driver::apply_stream_volume() {
	// FUN_000012f0: vol = master (0x608, 'E') * row volume (0x60a) * fade (0x60c) >> 14; in
	// stereo (0x5f0 = 1) voice 22 plays left only and voice 23 right only; in mono both voices
	// play on both sides at 65 %. Type 2 sets the voices themselves.
	if (!spu2_) return;
	if (!movie_audio_ && bgm_.active && bgm_.type == 2) {
		if (!bgm_.held) resident_voices(false);
		return;
	}
	uint32_t row = bgm_.row_vol;
	if (movie_audio_) row = movie_id_ < kMovieRows && movie_vol_[movie_id_] ? movie_vol_[movie_id_] : 0x3333u;
	const int32_t v = static_cast<int32_t>((master_ * row * fade_) >> 14);
	const int16_t vol = static_cast<int16_t>(std::min<int32_t>(v, 0x3FFF));
	if (stereo_) spu2_->stream_set(rt::spu2::kPitch441, vol, vol, 0x400, false);
	else spu2_->stream_set(rt::spu2::kPitch441, static_cast<int16_t>(vol * 0x41 / 100), 0, 0x400, true);
}

Driver::BgmView Driver::bgm_view() const {
	BgmView b;
	b.epoch = stats_.bgm_starts;
	b.track = bgm_.track;
	b.type = bgm_.type;
	b.active = bgm_.active;
	b.held = bgm_.held;
	b.movie = movie_audio_;
	b.stereo = stereo_;
	b.loop = bgm_.loop;
	b.left = bgm_.left;
	b.vol = static_cast<int16_t>(std::min<int32_t>(static_cast<int32_t>((master_ * bgm_.row_vol * fade_) >> 14), 0x3FFF));
	// The plan bgm_start made of the row (the same arithmetic).
	if (bgm_.type == 1 && bgm_.track >= 0 && static_cast<uint32_t>(bgm_.track) < kStreamRows) {
		const StreamRow &r = rows_[static_cast<uint32_t>(bgm_.track)];
		const int32_t size = static_cast<int32_t>(r.size - kSizeBias);
		b.first_lsn = data_lsn_ + r.sector - kSectorBias;
		b.sectors = size > 0 ? (static_cast<uint32_t>(size) + rt::cdvd::kSector - 1) / rt::cdvd::kSector : 0;
		const uint32_t loop_off = static_cast<int32_t>(r.a5) < 0 ? 0 : r.a5;
		b.loop_lsn = b.first_lsn + loop_off;
		b.loop_sectors = b.sectors > loop_off ? b.sectors - loop_off : 0;
	}
	return b;
}

void Driver::bgm_stop() {
	if (bgm_.active && spu2_) {
		if (bgm_.type == 2) spu2_->key_off(0, kBgmVoices); // FUN_0000181c state 4
		else if (!movie_audio_) spu2_->stream_clear();
	}
	if (ee_pending_) ee_discard_ = true;
	bgm_.active = false;
	bgm_.held = false;
}

void Driver::bgm_start(int track, bool cue) {
	// FUN_00001694 with the row FUN_00003100 stored: byte +0 type (0x634), signed byte +1 loop
	// (< 0 loops, 0x636), +2 volume (0x60a), +8 sector, +0xc size (+0x350a), +0x10 the loop
	// point in sectors (negative = 0). Type 1 streams from TEKKEN.BIN; type 2 is already in SPU2
	// RAM; type 3 has no sector (0x62c = 0x630 = 0): it is read from the EE's copy, sectors
	// counted from its start, and loops back to sector 0. Bit 7 of '@' (0x63c) cues the track:
	// prepared, started by a later '@' of the same track without the bit.
	bgm_stop();
	if (!spu2_ || track < 0 || static_cast<uint32_t>(track) >= kStreamRows) return;
	const StreamRow &r = rows_[static_cast<uint32_t>(track)];
	const uint32_t type = r.a1 & 0xFFu;
	const int32_t size = static_cast<int32_t>(r.size - kSizeBias);
	if (!r.set || type < 1 || type > 3 || (type != 2 && size <= 0) || (type == 3 && !ee_req_)) {
		++stats_.bgm_unplayed;
		return;
	}
	bgm_.active = true;
	bgm_.held = cue;
	bgm_.track = track;
	bgm_.type = type;
	bgm_.loop = static_cast<int8_t>(r.a1 >> 8) < 0;
	bgm_.row_vol = static_cast<uint16_t>(r.a2 & 0xFFFFu);
	fade_ = 0x80;
	fade_len_ = -1;
	movie_audio_ = false;
	++stats_.bgm_starts;
	if (type == 2) {
		++stats_.bgm_resident;
		if (!cue) resident_voices(true);
		return;
	}
	if (type == 3) ++stats_.bgm_ee;
	const uint32_t first = type == 3 ? 0 : data_lsn_ + r.sector - kSectorBias;
	bgm_.lsn = first;
	bgm_.left = (static_cast<uint32_t>(size) + rt::cdvd::kSector - 1) / rt::cdvd::kSector;
	const uint32_t loop_off = static_cast<int32_t>(r.a5) < 0 ? 0 : r.a5;
	bgm_.loop_lsn = type == 3 ? 0 : first + loop_off;
	bgm_.loop_left = bgm_.left > loop_off ? bgm_.left - loop_off : 0;
	spu2_->stream_clear();
	apply_stream_volume();
}

void Driver::bgm_release() {
	if (!bgm_.active || !bgm_.held) return;
	bgm_.held = false;
	if (bgm_.type == 2) resident_voices(true);
}

void Driver::bgm_next_chunk(uint32_t sectors) {
	bgm_.lsn += sectors;
	bgm_.left -= std::min(bgm_.left, sectors);
	stats_.bgm_sectors += sectors;
}

void Driver::ee_chunk(std::span<const uint8_t> bytes) {
	// The EE's sceSifSendCmd(0, ...) after the chunk's DMA (io_send_pending_sifcmd 0x39a120);
	// the IRX's next step (FUN_00002490 state 2) advances by the chunk.
	if (!ee_pending_) {
		++stats_.ee_stray;
		return;
	}
	const uint32_t n = ee_pending_;
	ee_pending_ = 0;
	++stats_.ee_answers;
	if (ee_discard_) {
		ee_discard_ = false;
		return;
	}
	if (!spu2_ || !bgm_.active || bgm_.type != 3) return;
	const size_t m = std::min<size_t>(bytes.size(), size_t(n) * rt::cdvd::kSector);
	spu2_->stream_push(bytes.first(m));
	bgm_next_chunk(n);
}

void Driver::audio_tick() {
	if (!spu2_) return;
	// 'D' fades (FUN_000015d4): linear from the old to the new level over b2 * 4 ticks; a fade
	// down that reaches below 5 while a track plays stops it (0x63e).
	if (fade_len_ > 0) {
		--fade_left_;
		fade_ = static_cast<uint32_t>((static_cast<int32_t>(fade_from_) * fade_left_ +
		                               static_cast<int32_t>(fade_to_) * (fade_len_ - fade_left_)) / fade_len_);
		if (fade_left_ <= 0) fade_len_ = -1;
		apply_stream_volume();
		if (fade_to_ < fade_from_ && fade_ < 5) {
			if (movie_started_) movie_audio_end();
			else if (bgm_.active && !bgm_.held) bgm_stop();
		}
	}
	if (movie_audio_ && !stream_active_ && !spu2_->stream_playing()) movie_audio_end();
	// The BGM refill (FUN_0000113c): 0x40 sectors at a time while the ring has room; here,
	// while less than a second is queued. Type 1 reads the disc (not while a file read is
	// active: one drive); type 3 asks the EE (FUN_00002490), one request at a time.
	if (!bgm_.active || bgm_.held || bgm_.type == 2 || movie_audio_) return;
	if (bgm_.type == 1 && rd_.active) return;
	for (int guard = 0; guard < 4 && spu2_->stream_queued() < kBgmLead && !ee_pending_; ++guard) {
		if (bgm_.left == 0) {
			if (!bgm_.loop || bgm_.loop_left == 0) {
				bgm_.active = false;
				return;
			}
			bgm_.lsn = bgm_.loop_lsn;
			bgm_.left = bgm_.loop_left;
			++stats_.bgm_loops;
		}
		if (bgm_.type == 3) {
			const uint32_t n = std::min(bgm_.left, kEeChunkSectors);
			ee_pending_ = n;
			ee_discard_ = false;
			++stats_.ee_requests;
			ee_req_({bgm_.lsn, ee_buf_, n, 0});
			return; // the answer comes through ee_chunk()
		}
		const uint32_t n = std::min<uint32_t>(bgm_.left, 0x40u);
		const rt::cdvd::ReadMode m{};
		drive_.sceCdRead(bgm_.lsn, n, 0, m);
		drive_.sceCdSync(0);
		if (drive_.sceCdGetError() != rt::cdvd::k::ErNo) {
			++stats_.read_errors;
			bgm_.active = false;
			return;
		}
		spu2_->stream_push(std::span<const uint8_t>(staging_.data(), n * rt::cdvd::kSector));
		bgm_next_chunk(n);
	}
}

void Driver::run_bytecode(const uint8_t *p, uint32_t n) {
	for (uint32_t i = 0; i < n && p[i] != 0xFF;) {
		const uint32_t len = op_len(p[i]);
		if (len == 0 || i + len > n) {
			++stats_.bad_bytecode;
			return;
		}
		ByteOp o{p[i], len > 1 ? p[i + 1] : uint8_t(0), len > 2 ? p[i + 2] : uint8_t(0)};
		ops_.v.push_back(o);
		if (ops_.v.size() > kLogCap) ops_.v.erase(ops_.v.begin(), ops_.v.begin() + kLogCap / 2);
		switch (o.op) {
		case 0x40: {
			// '@' (FUN_00000c34, then FUN_00001694 on the worker): the track already playing is
			// not restarted ('@' of it without bit 7 starts it if it was cued); another track
			// stops the current one and starts (bit 7: cues) the new one. While the movie stream
			// runs the request is dropped (0x5f2 == 3).
			const int t = o.b1 & 0x7F;
			const bool cue = (o.b1 & 0x80) != 0;
			track_ = t;
			if (stream_active_) break;
			// The cue as the IRX's player holds it (state 3 until '@' of the track without bit 7),
			// kept without the audio device too: the status bit must not depend on it.
			cued_ = cue;
			if (bgm_.active && bgm_.track == t) {
				if (!cue) bgm_release();
			} else {
				bgm_start(t, cue);
			}
			break;
		}
		case 0x43: // 'C': stop, and forget the request (0x63e = 1, 0x63a = -1)
			track_ = -1;
			cued_ = false;
			bgm_stop();
			if (movie_started_) movie_audio_end();
			break;
		case 0x5D: // ']': the stop request flag 0x63e; the selection stays
			cued_ = false;
			bgm_stop();
			if (movie_started_) movie_audio_end();
			break;
		case 0x5C: movie_audio_begin(o.b1); break; // '\' movie id (FUN_00001d58)
		case 0x44:
			volume_ = o.b1;
			if (o.b2 == 0) {
				fade_ = o.b1;
				fade_len_ = -1;
			} else {
				fade_from_ = fade_;
				fade_to_ = o.b1;
				fade_len_ = fade_left_ = o.b2 << 2;
			}
			apply_stream_volume();
			break;
		case 0x45: volume_ = o.b1; master_ = std::min<uint32_t>(o.b1, 0x80); apply_stream_volume(); break;
		// 'P'/'Q' set 0x5f0, which FUN_000012f0 reads as stereo (1) or mono (0).
		case 0x50: stereo_ = true; apply_stream_volume(); break;
		case 0x51: stereo_ = false; apply_stream_volume(); break;
		default: break;
		}
		i += len;
	}
}

int32_t Driver::rpc(uint32_t fno, const uint8_t *buf, uint32_t ssize) {
	LogEntry e;
	e.cmd = fno;
	// The 0x7xxx class sends the parameter block itself; the others the packet (word 0 = its
	// EE address, words 1-6 = a0..a5). For 0x7xxx the log holds the block's first words.
	const bool block = (fno & 0xF000u) == 0x7000u;
	for (uint32_t i = 0; i < 6; ++i) e.a[i] = word(buf, ssize, block ? i : i + 1);
	const uint32_t *a = e.a;
	reply_.fill(0);
	int32_t r = 0;
	bool tick_after = false;
	switch (fno) {
	case cmd::SpuInit: core_ = 0; break;
	case cmd::SetCore: r = static_cast<int32_t>(core_); core_ = a[0]; break;
	case cmd::SetKey:
		// SpuSetKey(on, mask) (0x46b0) on the current core.
		if (spu2_) {
			if (a[0]) spu2_->key_on(core_ & 1, a[1] & 0xFFFFFFu);
			else spu2_->key_off(core_ & 1, a[1] & 0xFFFFFFu);
		}
		++(a[0] ? stats_.voice_keyons : stats_.voice_keyoffs);
		break;
	case cmd::DriverInit: r = driver_init(a[0], a[1]); break;
	case cmd::Status:
		r = static_cast<int32_t>(status());
		tick_after = auto_tick_;
		break;
	case cmd::ReadSpu: r = start_read(true, a[0], a[1], a[2]); break;
	case cmd::ReadEe: r = start_read(false, a[0], a[1], a[2]); break;
	case cmd::Abort: if (rd_.active) abort_ = true; break;
	case cmd::Barrier: break;
	case cmd::StreamStart: r = stream_start(a[0], a[1], a[2], a[3]); break;
	case cmd::StreamFeed: r = stream_feed(a[0], a[1]); break;
	case cmd::StreamStop:
		// Handler 0x2718: a0 = 0 requests a stop (0x11b6d4) and returns 0; a0 != 0 waits for
		// the drive, returns the stream to idle and answers 1. Both set 0x63e, which stops the
		// movie's audio at the next SpuSt step.
		movie_audio_end();
		if (a[0] == 0) {
			stream_stop_ = true;
		} else {
			stream_active_ = false;
			stream_stop_ = false;
			feed_done_ = false;
			r = 1;
		}
		break;
	case cmd::StreamTable:
		if (a[0] < kStreamRows) rows_[a[0]] = StreamRow{true, a[1], a[2], a[3], a[4], a[5]};
		break;
	case cmd::VoiceStatus:
		// 0x56f8 on core 1: SpuGetAllKeysStatus(0, 23, reply), one byte a voice (0 off, 1 on,
		// 2 releasing, 3 keyed but silent; the IRX's FUN_00005610). The EE's voice allocator
		// (0x376268) frees the voices that answer 0 or 3, so a voice still playing must answer 1
		// or 2, or the next sound takes it (rspu2drv.md section 3). Without a limb every
		// voice is idle.
		if (spu2_ && !voices_idle_)
			for (uint32_t v = 0; v < rt::spu2::kVoices; ++v) reply_[v] = spu2_->key_status(1, v);
		++stats_.voice_polls;
		break;
	case cmd::CommonAttr: break;
	case cmd::SetVoiceAttr:
		// 0x6b2c: SpuSetVoiceAttr(block) on the current core, no key-on (rspu2drv.md
		// section 3). TTT sends it for the bank's defaults (snd_bank_load 0x375dc0: every voice
		// of both cores) and, every frame, for the volume of a stage's ambient loop (snd_param_set
		// 0x3771d0: sound ids 0x323/0x324, mask 3, e.g. the street stage's train, attenuated by its
		// distance and panned). Ignored, the loop played at its full key-on volume all the time.
		// Voices 22/23 of core 0 belong to the IRX's BGM player (rspu2drv.md, "BGM player"), which
		// sets them itself.
		if (spu2_ && buf && ssize >= kPacketBytes) {
			rt::spu2::VoiceAttr va = rt::spu2::VoiceAttr::parse(buf);
			if ((core_ & 1) == 0) va.voice &= ~kBgmVoices;
			spu2_->set_voice_attr(core_ & 1, va);
		}
		++stats_.voice_attrs;
		break;
	case cmd::VoiceAttr:
		// 0x4960: SpuSetVoiceAttr(block) then SpuSetKey(1, block.voice), on core 1.
		if (spu2_ && buf && ssize >= kPacketBytes) {
			const rt::spu2::VoiceAttr va = rt::spu2::VoiceAttr::parse(buf);
			spu2_->set_voice_attr(1, va);
			spu2_->key_on(1, va.voice & 0xFFFFFFu);
		}
		++stats_.voice_keyons;
		break;
	case cmd::ByteCode: run_bytecode(buf, buf ? std::min(ssize, kPacketBytes) : 0); break;
	default:
		// "SPU driver error: unknown command" and the old result (section 2).
		++stats_.unknown;
		r = last_;
		break;
	}
	if ((fno & 0xF000u) != 0x6000u) put_reply_word(r);
	last_ = r;
	e.result = r;
	if (log_.v.size() < kLogCap) log_.v.push_back(e);
	else ++stats_.log_dropped;
	++counts_.v[fno];
	if (tick_after) tick();
	return r;
}

int32_t Driver::call(uint32_t fno, std::array<uint32_t, 6> a) {
	uint8_t pkt[kPacketBytes] = {};
	for (uint32_t i = 0; i < 6; ++i) std::memcpy(pkt + 4 * (i + 1), &a[i], 4);
	return rpc(fno, pkt, kPacketBytes);
}

void Driver::register_with(rt::sif::IopSifCmd &iop, uint32_t buff, uint32_t reply, uint32_t ee_buf) {
	iop.register_server(kSid, buff, [this, &iop, reply](uint32_t fno, uint8_t *buf, uint32_t ssize) {
		rpc(fno, buf, ssize);
		std::memcpy(iop.ram() + reply, reply_.data(), reply_.size());
		return reply;
	});
	// Type-3 BGM (FUN_00002490): sceSifSendCmd(1, hdr, 0x10, request, notify area, 0x10), i.e.
	// the four request words DMA'd to the EE's notify area (0x2000 a1) and command 1, whose EE
	// handler (0x39a190) flags io_task; the EE answers with command 0 after DMAing the chunk to
	// the IOP address in the request (io_send_pending_sifcmd 0x39a120).
	ee_buf_ = ee_buf;
	ee_req_ = [this, &iop](const std::array<uint32_t, 4> &w) {
		uint8_t b[16];
		for (uint32_t i = 0; i < 4; ++i)
			for (uint32_t k = 0; k < 4; ++k) b[4 * i + k] = static_cast<uint8_t>(w[i] >> (8 * k));
		if (ee_) ee_(notify_ & 0x1FFFFFFFu, std::span<const uint8_t>(b, sizeof b));
		iop.send_cmd(kEeCmdRequest, b, 0);
	};
	iop.add_cmd_handler(kEeCmdAnswer, [this, &iop](const uint8_t *, uint32_t) {
		const uint32_t cap = rt::sif::IopSifCmd::kRamSize;
		const uint32_t at = std::min(ee_buf_, cap);
		const uint32_t n = std::min(ee_pending_ * rt::cdvd::kSector, cap - at);
		ee_chunk(std::span<const uint8_t>(iop.ram() + at, n));
	});
}

} // namespace rt::rspu2
