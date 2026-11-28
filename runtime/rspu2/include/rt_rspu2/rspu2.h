// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_rspu2 -- an HLE of the RSPU2DRV sound-and-file RPC server (runtime/rspu2/README.md).
// The protocol (bind id, command numbers, argument layouts, status bits, the TEKKEN.BIN row
// biases) is documented in the project's analysis notes rspu2drv.md and tekken-bin.md (game
// analysis, not part of this source tree); every constant below names its section there. The
// library itself holds no game data: it serves file reads from
// whatever rt_cdvd image the host inserts, reads the driver's own movie table from the
// driver's file on that image, and plays the sound commands on an attached SPU2 limb
// (runtime/limbs/spu2).
//
// Two ways in:
//   Driver::rpc(fno, buf, ssize)   the server function (what the IRX's dispatch 0x0d0 does);
//   Driver::register_with(iop)     registers it as an rt_sif RPC server (IopSifCmd).
// The worker (the IRX's timer thread) is Driver::tick(); by default every status poll (0x2030)
// runs one tick after computing its answer, so the game's per-frame poll drives the reads.
#ifndef RT_RSPU2_RSPU2_H
#define RT_RSPU2_RSPU2_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <vector>

#include "rt_cdvd/cdvd.h"
#include "rt_spu2/spu2.h"

namespace rt::sif {
class IopSifCmd;
}

namespace rt::host {
struct SnapAccess;
}

namespace rt::rspu2 {

// ---- protocol constants (rspu2drv.md) ----

constexpr uint32_t kSid = 0x80000601u; // section 1 (sceSpu2RemoteInit) and 2 (sceSifRegisterRpc)

namespace cmd { // section 3, the command table
constexpr uint32_t SpuInit = 0x0001u;
constexpr uint32_t SetCore = 0x0002u;
constexpr uint32_t SetKey = 0x0005u;
constexpr uint32_t DriverInit = 0x2000u;
constexpr uint32_t Status = 0x2030u;
constexpr uint32_t ReadSpu = 0x2045u;
constexpr uint32_t ReadEe = 0x204Eu;
constexpr uint32_t Abort = 0x2050u;
constexpr uint32_t Barrier = 0x2051u;
constexpr uint32_t StreamStart = 0x2058u;
constexpr uint32_t StreamFeed = 0x2059u;
constexpr uint32_t StreamStop = 0x205Au;
constexpr uint32_t StreamTable = 0x205Eu;
constexpr uint32_t VoiceStatus = 0x6418u;
constexpr uint32_t CommonAttr = 0x7128u;
constexpr uint32_t SetVoiceAttr = 0x7240u; // SpuSetVoiceAttr without a key-on (not reverb)
constexpr uint32_t VoiceAttr = 0x7440u;
constexpr uint32_t ByteCode = 0x7F0Fu;
constexpr uint32_t CallbackThread = 0xE621u; // not in the dispatch: logged as unknown
} // namespace cmd

constexpr uint32_t kInitMagic = 0x2237u;      // 0x2000 a0; a wrong magic returns -1 (section 3)
constexpr uint32_t kSectorBias = 0x4820u;     // row +0 = sector + bias (tekken-bin.md section 1)
constexpr uint32_t kSizeBias = 0x350Au;       // row +4 = size + bias
constexpr uint32_t kSpuSizeBias = 0x34CBu;    // 0x2045: (a2 - bias) & ~0x3f, size rounded to 64
constexpr uint32_t kChunkSectors = 0x80u;     // the worker reads at most 0x80 sectors a step (section 2)
constexpr uint32_t kStagingBytes = 0x48000u;  // each of the IRX's two IOP read buffers
constexpr const char *kDataFile = "\\TEKKEN.BIN;1"; // the only file the IRX opens (section 2)

// 0x2030 status bits (section 2, "File reads").
constexpr uint32_t kStReadActive = 0x01u;
constexpr uint32_t kStStreamError = 0x04u;
constexpr uint32_t kStStream10 = 0x10u;  // the BGM player's state 0x11b5f8 == 3: a cued track ready
constexpr uint32_t kStBgmReady = kStStream10;
constexpr uint32_t kStStreamEnded = 0x20u; // stream active and the last 0x2059 feed delivered (IRX 0x11b5f6)
constexpr uint32_t kStFeedDone = kStStreamEnded;
constexpr uint32_t kStStreamIdle = 0x40u;

// Buffers (section 1, marshalling): the EE sends 0x40 bytes; the reply is 0x10 bytes (0x40
// for the 0x6xxx class). Word 0 of the request is the EE packet address, words 1-6 a0..a5;
// word 0 of the reply is the result.
constexpr uint32_t kPacketBytes = 0x40u;
constexpr uint32_t kReplyBytes = 0x10u;
constexpr uint32_t kReplyBytes6 = 0x40u;
constexpr uint32_t kSpuRamBytes = 2u * 1024u * 1024u;
constexpr uint32_t kStreamRows = 32u; // the EE sends indices 0-27; the IRX table's length is [?]

// The BGM player (section 4, "BGM types"). A 0x205e row's byte +0 is the track's type:
//   1  streamed from TEKKEN.BIN into the IRX's ring, played by SpuSt on voices 22/23 of core 0;
//   2  resident: the EE uploaded it to SPU2 RAM (0x2045) beforehand; voices 22/23 of core 0 play
//      it in place from fixed addresses (left, right), looping by the ADPCM flags;
//   3  resident in EE RAM: the IRX asks the EE for each chunk (SIF command 1 with a 16-byte
//      request DMA'd to the 0x2000 notify area), the EE answers with sceSifSendCmd(0, ...) and
//      the chunk DMA'd into the ring; played like type 1;
//   4  the movie's audio ('\' with a movie id), from the movie stream's head sectors.
constexpr uint32_t kBgmVoices = 0x00C00000u;   // voices 22 and 23 (FUN_0000181c, FUN_000012f0)
constexpr uint32_t kResidentLeft = 0x00128040u;  // type 2 voice 22 start address (FUN_000012f0)
constexpr uint32_t kResidentRight = 0x0018A290u; // type 2 voice 23 start address
constexpr uint32_t kEeChunkSectors = 0x40u;     // one type-3 request (FUN_00002490)
constexpr uint32_t kEeCmdRequest = 1u;          // IOP -> EE: "send me this chunk" (FUN_00002490)
constexpr uint32_t kEeCmdAnswer = 0u;           // EE -> IOP: the chunk is in (io_send_pending_sifcmd)
constexpr uint32_t kEeBgmIopBuf = 0x00100000u;  // where the HLE lets the EE DMA a type-3 chunk
// The IRX's own movie table (module address 0x9e90, 12-byte rows: u16 volume, stream bytes,
// audio bytes; ends with a zero row). The HLE reads it from the driver's file on the disc.
constexpr const char *kDriverFile = "\\IRX\\RSPU2DRV.IRX;1";
constexpr uint32_t kMovieTableAddr = 0x9E90u;
constexpr uint32_t kMovieRows = 8u;
constexpr uint32_t kMovieAudioStep = 0x800u; // SpuSt's step: 0x400 bytes per voice (FUN_00000fc0)

// Where 0x204e chunks go: an EE physical address (the 0x20000000 uncached bit and the kseg
// bits are masked off) and the bytes. Return false when the range is not writable.
using EeSink = std::function<bool(uint32_t ee_paddr, std::span<const uint8_t> bytes)>;
// The IRX follows each EE chunk with SIF user command 0 to the EE (section 2); the host wires
// this to rt_sif if it wants that notification.
using ChunkFn = std::function<void(uint32_t ee_paddr, uint32_t bytes)>;
// A read of TEKKEN.BIN accepted by handler 0x2dec (EE or SPU2 RAM): its first sector inside
// the file (row +0 minus kSectorBias), the destination (EE physical address, or SPU2 RAM
// offset) and the bytes. For provenance logs (rt-boot --asset-log); the data follows by chunks.
using ReadFn = std::function<void(bool spu, uint32_t file_sector, uint32_t dest, uint32_t bytes)>;

struct LogEntry {
	uint32_t cmd = 0;
	uint32_t a[6] = {};
	int32_t result = 0;
};

struct StreamRow { // 0x205e: a1..a5 as sent (tekken-bin.md section 3)
	bool set = false;
	uint32_t a1 = 0, a2 = 0, sector = 0, size = 0, a5 = 0;
};

struct ByteOp { // one 0x7f0f byte command (rspu2drv.md section 3, byte-code)
	uint8_t op = 0, b1 = 0, b2 = 0;
};

struct Stats {
	uint64_t chunks = 0, bytes_ee = 0, bytes_spu = 0, read_errors = 0, sink_errors = 0,
	         clipped = 0, unknown = 0, bad_bytecode = 0, log_dropped = 0;
	// The movie stream (0x2058-0x205a): starts, feeds, sectors and bytes delivered to the EE,
	// feeds refused (no stream, or the previous one still pending), feeds cut short by a read
	// error or a sink error.
	// stream_skipped counts the per-block head sectors (the interleaved audio part) passed over.
	uint64_t stream_starts = 0, stream_feeds = 0, stream_sectors = 0, stream_bytes = 0, stream_refused = 0,
	         stream_errors = 0, stream_skipped = 0;
	// Sound (with an attached SPU2 limb): 0x7440 key-ons, 0x0005 key-offs, stream audio sectors
	// handed to the limb, BGM tracks started ('@'), BGM sectors read, tracks of a type not played.
	uint64_t voice_keyons = 0, voice_keyoffs = 0, audio_sectors = 0, bgm_starts = 0, bgm_sectors = 0,
	         bgm_unplayed = 0, bgm_loops = 0;
	uint64_t voice_polls = 0; // 0x6418 (the EE's voice allocator polls once a frame)
	uint64_t voice_attrs = 0; // 0x7240 (SpuSetVoiceAttr without key-on: volume updates, the bank defaults)
	// BGM by type (starts of type 2 and 3), type-3 requests sent to the EE and answers taken
	// (answers without a request are counted as stray); the movie's audio: rows read from the
	// driver's table, bytes played and bytes held back (past the movie's audio length, or not
	// ADPCM), and cuts by a stream stop.
	uint64_t bgm_resident = 0, bgm_ee = 0, ee_requests = 0, ee_answers = 0, ee_stray = 0, movie_rows = 0,
	         movie_audio_bytes = 0, movie_audio_cut = 0, movie_audio_stops = 0;
};

class Driver {
public:
	explicit Driver(EeSink ee);
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	Driver(const Driver&) = default;
	Driver& operator=(const Driver&) = default;

public:

	void insert(rt::cdvd::Image *img) { drive_.insert(img); }
	void set_chunk_fn(ChunkFn fn) { chunk_ = std::move(fn); }
	void set_read_fn(ReadFn fn) { read_fn_ = std::move(fn); }
	void set_auto_tick(bool on) { auto_tick_ = on; }
	// 0x6418 answers every voice idle, as before the limb's key status (a comparison only).
	void set_voices_idle(bool on) { voices_idle_ = on; }
	// 0x2030's bit 4 (kStBgmReady) while a cued BGM track waits for its start, as the IRX (state 3
	// of 0x181c). Off by default: the bit was never set before, and the game polls it (the ending's
	// and the attract demo's waits, FUN_0039ac20), so turning it on changes the simulation there.
	void set_bgm_ready_status(bool on) { bgm_ready_status_ = on; }
	// Sound: with a limb attached, SPU2 uploads, the voice commands, the movie stream's head
	// sectors and the BGM player (0x7f0f '@' with the 0x205e rows) drive it. audio_tick() is the
	// IRX's sound tick (0x181c): call it once a VBLANK; it refills the BGM stream and runs fades.
	void attach_spu2(rt::spu2::Spu2 *s) { spu2_ = s; }
	void audio_tick();
	// Type-3 BGM (EE-resident): how the IRX's request reaches the EE. register_with() installs
	// the real path (the request words written to the notify area, SIF command 1 to the EE,
	// and the EE's answer, SIF command 0 with the chunk DMA'd to iop_buf); a host without an
	// IOP can set its own and answer with ee_chunk(). words = {sector, iop address, sectors, 0}.
	using EeRequestFn = std::function<void(const std::array<uint32_t, 4> &words)>;
	void set_ee_request_fn(EeRequestFn fn) { ee_req_ = std::move(fn); }
	// The EE's answer to the pending type-3 request: the chunk's bytes.
	void ee_chunk(std::span<const uint8_t> bytes);
	bool ee_request_pending() const { return ee_pending_ != 0; }
	uint32_t notify_addr() const { return notify_; }
	int bgm_track() const { return bgm_.active ? bgm_.track : -1; }
	int bgm_type() const { return bgm_.active ? static_cast<int>(bgm_.type) : 0; }
	bool movie_audio() const { return movie_audio_; }
	// The BGM player as a host-side copy follows it (rt-boot --bgm-host): read-only, nothing changes.
	struct BgmView {
		uint64_t epoch = 0;          // tracks started so far (stats().bgm_starts): a new number, a new start
		int track = -1;
		uint32_t type = 0;           // the row's type (1 disc, 2 SPU2 RAM, 3 EE RAM); 0 none
		bool active = false, held = false, movie = false, stereo = true;
		bool loop = false;           // the row loops (else the track ends after its last sector)
		// Type 1: the track's sectors on the image (absolute LSNs): the first, how many, where a loop goes
		// back to and how many it plays from there. left: the sectors the player has not read yet.
		uint32_t first_lsn = 0, sectors = 0, loop_lsn = 0, loop_sectors = 0, left = 0;
		int16_t vol = 0;             // the level the player sets (master * row * fade >> 14, at most 0x3fff)
	};
	BgmView bgm_view() const;

	// The server function: buf holds ssize bytes of request. Returns the result word; the
	// reply (word 0 = result, or the 0x40 bytes of a 0x6xxx answer) is in reply().
	int32_t rpc(uint32_t fno, const uint8_t *buf, uint32_t ssize);
	// Convenience for hosts and tests: builds the request packet from a0..a5.
	int32_t call(uint32_t fno, std::array<uint32_t, 6> a = {});
	const std::array<uint8_t, kReplyBytes6> &reply() const { return reply_; }

	// Registers kSid on the reference IOP: requests land at buff, replies are written at
	// reply (both IOP RAM, 16-aligned, kReplyBytes6 bytes apart at least).
	// It also adds the type-3 BGM path (SIF commands 1 and 0, chunks DMA'd to ee_buf).
	void register_with(rt::sif::IopSifCmd &iop, uint32_t buff = 0x00040000u, uint32_t reply = 0x00040100u,
	                   uint32_t ee_buf = kEeBgmIopBuf);

	// One worker step: at most kChunkSectors of the active read.
	void tick();

	uint32_t status() const;
	bool initialised() const { return inited_; }
	bool read_active() const { return rd_.active; }
	bool stream_active() const { return stream_active_; }
	// The stream's next sector (absolute LSN on the image) and whether 0x205a(0) asked it to stop.
	uint32_t stream_lsn() const { return stream_lsn_; }
	bool stream_stop_requested() const { return stream_stop_; }
	uint32_t data_lsn() const { return data_lsn_; }
	uint32_t core() const { return core_; }
	int track() const { return track_; }
	uint32_t stream_volume() const { return volume_; }
	// 'P' / 'Q' set the IRX's 0x5f0: stereo (voice 22 left, 23 right) or mono (both voices on
	// both sides at 65 %); 0x2000 starts in stereo.
	bool stereo() const { return stereo_; }
	// The driver's movie table (kMovieTableAddr) as read from the disc: audio bytes per id.
	uint32_t movie_audio_len(uint32_t id) const { return id < kMovieRows ? movie_audio_len_[id] : 0; }
	const StreamRow &stream_row(uint32_t i) const { return rows_[i < kStreamRows ? i : 0]; }
	const std::vector<ByteOp> &bytecode() const { return ops_.v; }
	const std::vector<LogEntry> &log() const { return log_.v; }
	uint64_t count(uint32_t fno) const;
	const Stats &stats() const { return stats_; }
	const std::vector<uint8_t> &spu_ram() const { return spu_.vec(); }

private:
	struct Read {
		bool active = false, spu = false;
		uint32_t lsn = 0, left = 0, dest = 0, retries = 0;
	};
	int32_t start_read(bool spu, uint32_t a0, uint32_t a1, uint32_t a2);
	int32_t driver_init(uint32_t magic, uint32_t notify);
	int32_t stream_start(uint32_t a0, uint32_t id, uint32_t head, uint32_t body);
	int32_t stream_feed(uint32_t ee_dest, uint32_t sectors);
	void run_bytecode(const uint8_t *p, uint32_t n);
	void put_reply_word(int32_t r);
	void bgm_start(int track, bool cue);
	void bgm_stop();
	void bgm_release();
	void bgm_next_chunk(uint32_t sectors);
	void resident_voices(bool key_on);
	void apply_stream_volume();
	void read_movie_table();
	void movie_audio_begin(uint32_t id);
	void movie_audio_end();
	void movie_push(std::span<const uint8_t> b);
	struct Bgm {
		bool active = false, held = false; // held: cued by '@' with bit 7, not started yet
		int track = -1;
		// Type 1: absolute LSNs; type 3: sectors from the start of the EE copy.
		uint32_t lsn = 0, left = 0, loop_lsn = 0, loop_left = 0;
		bool loop = false;
		uint32_t type = 0;
		uint16_t row_vol = 0x3333;
	};
	rt::spu2::Spu2 *spu2_ = nullptr;
	Bgm bgm_;
	// 0x2000 sets 0x5f0 = 1 (stereo) [V FUN_00000890].
	bool movie_audio_ = false, stereo_ = true;
	uint32_t master_ = 0x80, fade_ = 0x80, fade_from_ = 0x80, fade_to_ = 0x80;
	int32_t fade_len_ = -1, fade_left_ = 0;
	// The movie's audio: before '\' the head sectors wait here (the IRX's ring fills from the
	// stream start; SpuSt starts with '\'); after it at most movie_left_ bytes are played.
	std::vector<uint8_t> movie_wait_;
	bool movie_started_ = false, movie_bounded_ = false;
	uint64_t movie_left_ = 0;
	std::array<uint32_t, kMovieRows> movie_audio_len_{};
	std::array<uint16_t, kMovieRows> movie_vol_{};
	uint32_t movie_id_ = 0;
	EeRequestFn ee_req_;
	uint32_t ee_pending_ = 0; // sectors asked of the EE and not answered yet
	bool ee_discard_ = false;  // the track stopped while a request was out: drop its answer
	uint32_t ee_buf_ = kEeBgmIopBuf;

	EeSink ee_;
	ChunkFn chunk_;
	ReadFn read_fn_;
	std::vector<uint8_t> staging_;
	rt::cdvd::Drive drive_;
	rt::spu2::SnapBytes spu_;  // (SPU2 RAM as the driver wrote it)
	std::array<uint8_t, kReplyBytes6> reply_{};
	Read rd_;
	bool auto_tick_ = true, abort_ = false, inited_ = false, voices_idle_ = false, bgm_ready_status_ = false;
	bool stream_active_ = false, stream_stop_ = false, feed_done_ = false;
	uint32_t stream_lsn_ = 0, stream_head_ = 0, stream_body_ = 0, stream_pos_ = 0;
	uint32_t data_lsn_ = 0, notify_ = 0, core_ = 0, volume_ = 0x80;
	int track_ = -1;
	bool cued_ = false;  // the last '@' had bit 7 and nothing started or stopped it since
	int32_t last_ = 0;
	std::array<StreamRow, kStreamRows> rows_{};
	rt::spu2::SnapDiag<std::vector<ByteOp>> ops_;
	rt::spu2::SnapDiag<std::vector<LogEntry>> log_;
	rt::spu2::SnapDiag<std::map<uint32_t, uint64_t>> counts_;
	Stats stats_;
};

} // namespace rt::rspu2

#endif
