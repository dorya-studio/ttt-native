// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_cdvd -- the disc side for the EE (runtime/cdvd/README.md): a disc image reader
// (.iso/.cdr 2048-byte sectors, raw .bin 2352/2336-byte sectors, .cue/.toc sheets), an
// ISO 9660 path lookup with sceCdSearchFile's semantics, and an HLE model of the libcdvd
// calls (sceCdInit, sceCdMmode, sceCdDiskReady, sceCdSearchFile, sceCdRead, sceCdSync,
// sceCdGetError, sceCdStatus, sceCdTrayReq, sceCdGetDiskType) as a C++ API the kernel host
// binds. No SIF yet: the host calls Drive directly and supplies the EE memory sink.
#ifndef RT_CDVD_CDVD_H
#define RT_CDVD_CDVD_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rt::host {
struct SnapAccess;
}

namespace rt::cdvd {

constexpr uint32_t kSector = 2048;
constexpr uint32_t kRaw = 2352;
constexpr uint32_t kMode2 = 2336;
constexpr uint32_t kPregap = 150;

enum class SectorFormat : uint8_t { Iso2048, Raw2352Mode1, Raw2352Mode2, Mode2_2336 };
enum class Container : uint8_t { Image, Cue, Toc };
enum class OpenError : uint8_t { None, NotFound, SheetNoDataFile, SheetFileMissing, NotIso9660, Io };

// A read-only disc image. Detection probes the primary volume descriptor at LSN 16 (ECMA-119
// 8.4) in 2048-, 2352- and 2336-byte sectors (ECMA-130), like tools/census/rccensus/disc.py
// (_probe/_detect). Reads are safe from several threads (one lock around the file).
class Image {
public:
	Image() = default;
	~Image();
	Image(const Image &) = delete;
	Image &operator=(const Image &) = delete;

	OpenError open(const std::string &path);
	// Open from bytes in memory (tests; a format is detected the same way).
	OpenError open_memory(std::shared_ptr<const std::vector<uint8_t>> bytes);
	void close();
	bool is_open() const { return fh_ != nullptr || mem_ != nullptr; }

	SectorFormat format() const { return format_; }
	Container container() const { return container_; }
	uint32_t sector_count() const { return sectors_; }
	uint32_t lead() const { return lead_; }  // sectors before LSN 0 (cue INDEX 01 or a pregap)
	uint32_t volume_space_size() const { return volume_space_; }  // PVD offset 80

	// 2048 user-data bytes of one LSN; false outside the image or on an I/O error.
	bool read_user(uint32_t lsn, uint8_t *out) const;
	// The bytes of a raw sector from offset `from` (12: header onwards = 2340 bytes;
	// 24: subheader skipped = 2328 bytes, Mode 2 only). False for 2048-byte images.
	bool read_raw_tail(uint32_t lsn, uint32_t from, uint8_t *out, uint32_t n) const;

private:
	bool raw_at(uint64_t off, uint8_t *out, size_t n) const;
	bool probe(uint32_t lead);
	OpenError detect(uint32_t sheet_lead);

	std::FILE *fh_ = nullptr;
	mutable std::mutex io_;
	std::shared_ptr<const std::vector<uint8_t>> mem_;
	uint64_t size_ = 0;
	uint64_t base_ = 0;
	uint32_t sector_size_ = kSector;
	uint32_t data_offset_ = 0;
	uint32_t sectors_ = 0;
	uint32_t lead_ = 0;
	uint32_t volume_space_ = 0;
	SectorFormat format_ = SectorFormat::Iso2048;
	Container container_ = Container::Image;
};

// A .cue (FILE/TRACK/INDEX 01) or cdrdao .toc (DATAFILE) sheet, as rccensus parse_sheet.
struct Sheet {
	std::string data_file;  // resolved against the sheet's folder
	Container container = Container::Cue;
	uint32_t lead = 0;      // INDEX 01 of the data track, in sectors (75 per second)
	uint32_t tracks = 0;
};
bool parse_sheet(std::string_view text, std::string_view sheet_path, Sheet &out);

// sceCdlFILE as libcdvd lays it out [T]: lsn, size, name[16], date[8].
struct CdlFile {
	uint32_t lsn = 0;
	uint32_t size = 0;
	char name[16] = {};
	uint8_t date[8] = {};
};
static_assert(sizeof(CdlFile) == 32);

// ISO 9660 lookup of "\\DIR\\FILE;1" (either slash, leading slashes ignored, the ";n" version
// ignored on both sides, case-insensitive; README.md, "Path lookup").
// Returns false when a component is missing, a directory is a file, or the image is unreadable.
bool search_file(const Image &img, std::string_view path, CdlFile &out, bool *is_dir = nullptr);

// libcdvd constants (the error, disc-type and status numbers are public libcdvd knowledge [T]).
namespace k {
constexpr int InitInit = 0x00, InitNoInit = 0x01, InitExit = 0x05;
constexpr int MmodeCd = 1, MmodeDvd = 2;
constexpr int Complete = 0x02, NotReady = 0x06;
constexpr int ErNo = 0x00, ErAbrt = 0x01, ErNoDisc = 0x12, ErNoRdy = 0x13, ErPrm = 0x23,
              ErRead = 0x30, ErTrmOpn = 0x31, ErEom = 0x32;
constexpr int StatStop = 0x00, StatShellOpen = 0x01, StatSpin = 0x02, StatRead = 0x06,
              StatPause = 0x0A, StatSeek = 0x12, StatEmg = 0x20;
constexpr int TrayOpen = 0, TrayClose = 1, TrayCheck = 2;
constexpr int DiskNoDisc = 0x00, DiskPs2Cd = 0x12, DiskPs2Dvd = 0x14;
constexpr int Pattern2048 = 0, Pattern2328 = 1, Pattern2340 = 2;
constexpr int FuncRead = 1;
} // namespace k

struct ReadMode {
	uint8_t trycount = 0;
	uint8_t spindlctrl = 0;
	uint8_t datapattern = 0;  // k::Pattern*
	uint8_t pad = 0;
};

// Where sceCdRead's sectors go: the kernel host maps an EE address to its memory.
// Return false when the range is not writable (the read then ends with ErRead).
using MemSink = std::function<bool(uint32_t ee_addr, std::span<const uint8_t> bytes)>;
// sceCdCallback: called with k::FuncRead when an async read ends (successfully or not).
using Callback = std::function<void(int reason)>;

// The HLE drive. Reads are asynchronous: sceCdRead queues one, service() moves up to
// sectors_per_service sectors each call (the host calls it from its event loop), sceCdSync(0)
// drains it, sceCdSync(1) reports whether it is still busy.
class Drive {
	// The snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

public:
	explicit Drive(MemSink sink) : sink_(std::move(sink)) {}

	void insert(Image *img) { img_ = img; tray_open_ = false; }  // nullptr = no disc
	void set_sectors_per_service(uint32_t n) { per_service_ = n ? n : 1; }

	int sceCdInit(int mode);
	int sceCdMmode(int media);
	int sceCdDiskReady(int mode);
	int sceCdGetDiskType() const;
	int sceCdSearchFile(CdlFile *out, std::string_view name);
	int sceCdRead(uint32_t lsn, uint32_t sectors, uint32_t ee_buf, const ReadMode &mode);
	int sceCdSync(int mode);
	int sceCdSyncS(int mode) { return sceCdSync(mode); }  // the same wait on the EE side [I]
	int sceCdGetError() const { return error_; }
	int sceCdStatus() const;
	int sceCdTrayReq(int param, uint32_t *traychk);
	Callback sceCdCallback(Callback cb);

	bool busy() const { return pending_ > 0; }
	void service();  // one step of the in-flight read

private:
	bool ready() const { return img_ != nullptr && !tray_open_; }
	void finish(int err);

	MemSink sink_;
	Image *img_ = nullptr;
	Callback cb_;
	bool inited_ = false;
	bool tray_open_ = false;
	bool tray_changed_ = false;
	int media_ = k::MmodeDvd;
	int error_ = k::ErNo;
	uint32_t per_service_ = 16;
	uint32_t lsn_ = 0, pending_ = 0, addr_ = 0, unit_ = kSector;
};

} // namespace rt::cdvd

#endif
