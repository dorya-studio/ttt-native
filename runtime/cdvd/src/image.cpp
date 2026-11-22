// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_cdvd image reader and ISO 9660 path lookup (runtime/cdvd/README.md).
//
// Written for this project from:
//   - ECMA-119 (ISO 9660), 4th edition: the volume descriptor at logical sector 16 (8.4: type
//     byte, "CD001", the root directory record at byte 156, the volume space size at byte 80,
//     both-endian fields 7.2.3/7.3.3) and the directory record (9.1: length, extent at +2, data
//     length at +10, recording date at +18, flags at +25 with bit 1 = directory, identifier
//     length at +32, identifier at +33; records never cross a logical sector, 6.8.1.1);
//   - ECMA-130 (CD-ROM): the 2352-byte sector, 12 sync bytes, a 4-byte header (BCD minute,
//     second, frame, mode), Mode 1 user data at +16, Mode 2 with the 8-byte XA subheader
//     (two equal copies) and Form 1 user data at +24; MSF = LSN + 150;
//   - the CUE sheet format (FILE, TRACK, INDEX 01 mm:ss:ff at 75 frames per second) and the
//     cdrdao TOC format (DATAFILE, // comments), as tools/census/rccensus/disc.py reads them;
//   - this runtime's own header (include/rt_cdvd/cdvd.h), README and tests.
// No emulator source was consulted.
#include "rt_cdvd/cdvd.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace rt::cdvd {

namespace {

constexpr uint8_t kSync[12] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
constexpr uint32_t kMaxDepth = 32;

uint32_t le32(const uint8_t *p) {
	return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

bool is_cd001(const uint8_t *id) { return std::memcmp(id, "CD001", 5) == 0; }

char upper(char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }

// One path component or record name without its ";version" suffix.
std::string_view strip_version(std::string_view s) {
	const size_t semi = s.find(';');
	return semi == std::string_view::npos ? s : s.substr(0, semi);
}

bool same_name(std::string_view a, std::string_view b) {
	a = strip_version(a);
	b = strip_version(b);
	// A file identifier without an extension may be recorded with a trailing '.' (ECMA-119 7.5.1).
	if (!a.empty() && a.back() == '.') a.remove_suffix(1);
	if (!b.empty() && b.back() == '.') b.remove_suffix(1);
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (upper(a[i]) != upper(b[i])) return false;
	return true;
}

uint8_t to_bcd(uint32_t v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }

bool ends_with_ci(std::string_view s, std::string_view suffix) {
	if (s.size() < suffix.size()) return false;
	return same_name(s.substr(s.size() - suffix.size()), suffix);
}

// The folder part of a path, with its trailing separator ("" when there is none).
std::string folder_of(std::string_view path) {
	const size_t cut = path.find_last_of("/\\");
	return cut == std::string_view::npos ? std::string() : std::string(path.substr(0, cut + 1));
}

bool is_absolute(std::string_view p) {
	if (!p.empty() && (p[0] == '/' || p[0] == '\\')) return true;
	return p.size() >= 2 && p[1] == ':' && std::isalpha(static_cast<unsigned char>(p[0]));
}

std::string_view trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return s;
}

// The first word of a line, upper-cased, and the rest after it.
std::string_view keyword(std::string_view line, std::string &up) {
	size_t n = 0;
	while (n < line.size() && !std::isspace(static_cast<unsigned char>(line[n]))) ++n;
	up.assign(line.substr(0, n));
	for (char &c : up) c = upper(c);
	return trim(line.substr(n));
}

// A quoted or bare file name at the start of `rest`.
std::string file_argument(std::string_view rest) {
	if (!rest.empty() && rest[0] == '"') {
		const size_t close = rest.find('"', 1);
		return std::string(rest.substr(1, close == std::string_view::npos ? std::string_view::npos : close - 1));
	}
	size_t n = 0;
	while (n < rest.size() && !std::isspace(static_cast<unsigned char>(rest[n]))) ++n;
	return std::string(rest.substr(0, n));
}

// "mm:ss:ff" -> frames (75 per second); false when malformed.
bool parse_msf(std::string_view s, uint32_t &frames) {
	uint32_t part[3] = {0, 0, 0};
	int idx = 0, digits = 0;
	for (char c : s) {
		if (c >= '0' && c <= '9') {
			part[idx] = part[idx] * 10 + uint32_t(c - '0');
			if (++digits > 3) return false;
		} else if (c == ':' && idx < 2 && digits > 0) {
			++idx;
			digits = 0;
		} else {
			return false;
		}
	}
	if (idx != 2 || digits == 0 || part[1] > 59 || part[2] > 74) return false;
	frames = (part[0] * 60 + part[1]) * 75 + part[2];
	return true;
}

int seek64(std::FILE *f, uint64_t off) {
#if defined(_WIN32)
	return _fseeki64(f, static_cast<long long>(off), SEEK_SET);
#else
	return fseeko(f, static_cast<off_t>(off), SEEK_SET);
#endif
}

uint64_t file_size(std::FILE *f) {
#if defined(_WIN32)
	if (_fseeki64(f, 0, SEEK_END) != 0) return 0;
	const long long n = _ftelli64(f);
#else
	if (fseeko(f, 0, SEEK_END) != 0) return 0;
	const off_t n = ftello(f);
#endif
	return n > 0 ? static_cast<uint64_t>(n) : 0;
}

} // namespace

// ---- sheets --------------------------------------------------------------------------------

bool parse_sheet(std::string_view text, std::string_view sheet_path, Sheet &out) {
	Sheet s;
	s.container = ends_with_ci(sheet_path, ".toc") ? Container::Toc : Container::Cue;
	std::string current, data, up;
	bool in_data_track = false;
	size_t pos = 0;
	while (pos <= text.size()) {
		size_t end = text.find('\n', pos);
		if (end == std::string_view::npos) end = text.size();
		std::string_view line = text.substr(pos, end - pos);
		pos = end + 1;
		if (s.container == Container::Toc) {
			const size_t c = line.find("//");
			if (c != std::string_view::npos) line = line.substr(0, c);
		}
		line = trim(line);
		if (line.empty()) continue;
		const std::string_view rest = keyword(line, up);
		if (up == "FILE" || up == "DATAFILE") {
			current = file_argument(rest);
			if (s.container == Container::Toc && data.empty()) data = current;
		} else if (up == "TRACK") {
			++s.tracks;
			in_data_track = false;
			// cue: "TRACK nn MODE2/2352"; toc: "TRACK MODE2_RAW" (the number is optional).
			std::string_view mode = rest;
			if (!mode.empty() && std::isdigit(static_cast<unsigned char>(mode[0]))) {
				size_t n = 0;
				while (n < mode.size() && !std::isspace(static_cast<unsigned char>(mode[n]))) ++n;
				mode = trim(mode.substr(n));
			}
			if (s.container == Container::Cue && data.empty() && !current.empty() && mode.size() >= 4 &&
			    same_name(mode.substr(0, 4), "MODE")) {
				data = current;
				in_data_track = true;
			}
		} else if (up == "INDEX" && in_data_track) {
			std::string idx_word;
			const std::string_view msf = keyword(rest, idx_word);
			const size_t nz = idx_word.find_first_not_of('0');
			uint32_t frames = 0;
			if (nz != std::string::npos && idx_word.substr(nz) == "1" && parse_msf(msf, frames)) {
				s.lead = frames;
				in_data_track = false;
			}
		}
		if (end == text.size()) break;
	}
	if (data.empty()) return false;
	s.data_file = is_absolute(data) ? data : folder_of(sheet_path) + data;
	out = std::move(s);
	return true;
}

// ---- the image -----------------------------------------------------------------------------

Image::~Image() { close(); }

void Image::close() {
	if (fh_) std::fclose(fh_);
	fh_ = nullptr;
	mem_.reset();
	size_ = base_ = 0;
	sector_size_ = kSector;
	data_offset_ = sectors_ = lead_ = volume_space_ = 0;
	format_ = SectorFormat::Iso2048;
	container_ = Container::Image;
}

bool Image::raw_at(uint64_t off, uint8_t *out, size_t n) const {
	if (n == 0) return true;
	if (off > size_ || n > size_ - off) return false;
	if (mem_) {
		std::memcpy(out, mem_->data() + off, n);
		return true;
	}
	if (!fh_) return false;
	std::lock_guard<std::mutex> hold(io_);
	return seek64(fh_, off) == 0 && std::fread(out, 1, n, fh_) == n;
}

// Is the primary volume descriptor at LSN 16 when the data starts `lead` sectors into the file?
// Tries 2048-byte sectors, then raw 2352-byte (Mode 1 or Mode 2 Form 1), then 2336-byte Mode 2.
bool Image::probe(uint32_t lead) {
	uint8_t buf[kRaw];
	if (raw_at(uint64_t(lead + 16) * kSector, buf, kSector) && is_cd001(buf + 1)) {
		sector_size_ = kSector;
		data_offset_ = 0;
		format_ = SectorFormat::Iso2048;
	} else if (raw_at(uint64_t(lead + 16) * kRaw, buf, kRaw) && std::memcmp(buf, kSync, 12) == 0 &&
	           (buf[15] == 1 || buf[15] == 2) && is_cd001(buf + (buf[15] == 1 ? 16 : 24) + 1)) {
		sector_size_ = kRaw;
		data_offset_ = buf[15] == 1 ? 16 : 24;
		format_ = buf[15] == 1 ? SectorFormat::Raw2352Mode1 : SectorFormat::Raw2352Mode2;
	} else if (raw_at(uint64_t(lead + 16) * kMode2, buf, kMode2) && std::memcmp(buf, buf + 4, 4) == 0 &&
	           is_cd001(buf + 8 + 1)) {
		sector_size_ = kMode2;
		data_offset_ = 8;
		format_ = SectorFormat::Mode2_2336;
	} else {
		return false;
	}
	lead_ = lead;
	base_ = uint64_t(lead) * sector_size_;
	sectors_ = static_cast<uint32_t>(std::min<uint64_t>((size_ - base_) / sector_size_, UINT32_MAX));
	return true;
}

OpenError Image::detect(uint32_t sheet_lead) {
	const uint32_t leads[3] = {sheet_lead, 0, kPregap};
	for (int i = 0; i < 3; ++i) {
		if ((i == 1 && leads[1] == leads[0]) || (i == 2 && (leads[2] == leads[0] || leads[2] == leads[1]))) continue;
		if (probe(leads[i])) {
			uint8_t pvd[kSector];
			if (!read_user(16, pvd)) break;
			volume_space_ = le32(pvd + 80);
			return OpenError::None;
		}
	}
	close();
	return OpenError::NotIso9660;
}

OpenError Image::open(const std::string &path) {
	close();
	std::string data_path = path;
	uint32_t sheet_lead = 0;
	Container container = Container::Image;
	if (ends_with_ci(path, ".cue") || ends_with_ci(path, ".toc")) {
		std::FILE *sf = std::fopen(path.c_str(), "rb");
		if (!sf) return OpenError::NotFound;
		std::string text;
		char chunk[4096];
		size_t got;
		// A sheet is a few lines; anything over 1 MiB is not one.
		while ((got = std::fread(chunk, 1, sizeof chunk, sf)) > 0 && text.size() < (1u << 20)) text.append(chunk, got);
		std::fclose(sf);
		Sheet sheet;
		if (!parse_sheet(text, path, sheet)) return OpenError::SheetNoDataFile;
		data_path = sheet.data_file;
		sheet_lead = sheet.lead;
		container = sheet.container;
		std::FILE *probe_f = std::fopen(data_path.c_str(), "rb");
		if (!probe_f) return OpenError::SheetFileMissing;
		std::fclose(probe_f);
	}
	fh_ = std::fopen(data_path.c_str(), "rb");
	if (!fh_) return OpenError::NotFound;
	size_ = file_size(fh_);
	container_ = container;
	const OpenError e = detect(sheet_lead);
	if (e == OpenError::None) container_ = container;
	return e;
}

OpenError Image::open_memory(std::shared_ptr<const std::vector<uint8_t>> bytes) {
	close();
	if (!bytes) return OpenError::Io;
	mem_ = std::move(bytes);
	size_ = mem_->size();
	return detect(0);
}

bool Image::read_user(uint32_t lsn, uint8_t *out) const {
	if (!is_open() || lsn >= sectors_) return false;
	return raw_at(base_ + uint64_t(lsn) * sector_size_ + data_offset_, out, kSector);
}

bool Image::read_raw_tail(uint32_t lsn, uint32_t from, uint8_t *out, uint32_t n) const {
	if (!is_open() || lsn >= sectors_ || (from != 12 && from != 24)) return false;
	const uint64_t sector = base_ + uint64_t(lsn) * sector_size_;
	switch (format_) {
	case SectorFormat::Iso2048:
		return false;
	case SectorFormat::Raw2352Mode1:
		if (from == 24) return false;  // the subheader exists only in Mode 2
		[[fallthrough]];
	case SectorFormat::Raw2352Mode2:
		if (n > kRaw - from) return false;
		return raw_at(sector + from, out, n);
	case SectorFormat::Mode2_2336: {
		// No sync or header on disk: 24 is the data after the subheader; 12 rebuilds the 4-byte
		// header (BCD MSF of LSN + 150, mode 2) in front of the stored subheader and data.
		if (from == 24) {
			if (n > kMode2 - 8) return false;
			return raw_at(sector + 8, out, n);
		}
		if (n > kMode2 + 4) return false;
		const uint32_t a = lsn + kPregap;
		const uint8_t hdr[4] = {to_bcd(a / 4500), to_bcd((a / 75) % 60), to_bcd(a % 75), 2};
		const uint32_t h = std::min<uint32_t>(n, 4);
		std::memcpy(out, hdr, h);
		return raw_at(sector, out + h, n - h);
	}
	}
	return false;
}

// ---- ISO 9660 lookup -----------------------------------------------------------------------

namespace {

struct Record {
	uint32_t lsn = 0, size = 0;
	bool dir = false;
	std::string_view name;
	const uint8_t *date = nullptr;  // 7 bytes, ECMA-119 9.1.5
};

// Finds `want` among the records of the directory at (lsn, size).
bool find_in_dir(const Image &img, uint32_t lsn, uint32_t size, std::string_view want, Record &found,
                 std::vector<uint8_t> &keep) {
	const uint32_t count = (size + kSector - 1) / kSector;
	keep.resize(kSector);
	for (uint32_t s = 0; s < count; ++s) {
		if (!img.read_user(lsn + s, keep.data())) return false;
		uint32_t off = 0;
		while (off + 33 <= kSector) {
			const uint8_t *r = keep.data() + off;
			const uint32_t len = r[0];
			if (len < 33 || off + len > kSector) break;  // padding to the end of this sector
			const uint32_t nlen = r[32];
			if (33 + nlen <= len) {
				const std::string_view name(reinterpret_cast<const char *>(r + 33), nlen);
				const bool special = nlen == 1 && (r[33] == 0 || r[33] == 1);  // "." and ".."
				if (!special && same_name(name, want)) {
					found.lsn = le32(r + 2);
					found.size = le32(r + 10);
					found.dir = (r[25] & 0x02) != 0;
					found.name = name;
					found.date = r + 18;
					return true;
				}
			}
			off += len;
		}
	}
	return false;
}

} // namespace

bool search_file(const Image &img, std::string_view path, CdlFile &out, bool *is_dir) {
	uint8_t pvd[kSector];
	if (!img.read_user(16, pvd) || !is_cd001(pvd + 1)) return false;
	const uint8_t *root = pvd + 156;
	uint32_t lsn = le32(root + 2), size = le32(root + 10);

	std::vector<std::string_view> parts;
	size_t i = 0;
	while (i < path.size()) {
		while (i < path.size() && (path[i] == '\\' || path[i] == '/')) ++i;
		size_t j = i;
		while (j < path.size() && path[j] != '\\' && path[j] != '/') ++j;
		if (j > i) {
			const std::string_view part = path.substr(i, j - i);
			if (part != "." && part != "..") parts.push_back(part);
		}
		i = j;
	}
	if (parts.empty() || parts.size() > kMaxDepth) return false;

	std::vector<uint8_t> sector;
	Record rec;
	for (size_t k = 0; k < parts.size(); ++k) {
		if (!find_in_dir(img, lsn, size, parts[k], rec, sector)) return false;
		if (k + 1 < parts.size() && !rec.dir) return false;  // a file used as a directory
		lsn = rec.lsn;
		size = rec.size;
	}

	CdlFile f;
	f.lsn = rec.lsn;
	f.size = rec.size;
	const std::string_view nm = rec.dir ? strip_version(rec.name) : rec.name;
	std::memcpy(f.name, nm.data(), std::min<size_t>(nm.size(), sizeof f.name - 1));
	// sceCdlFILE.date: [1] second, [2] minute, [3] hour, [4] day, [5] month, [6..7] year (LE).
	const uint8_t *d = rec.date;
	const uint32_t year = 1900u + d[0];
	f.date[0] = 0;
	f.date[1] = d[5];
	f.date[2] = d[4];
	f.date[3] = d[3];
	f.date[4] = d[2];
	f.date[5] = d[1];
	f.date[6] = static_cast<uint8_t>(year & 0xFF);
	f.date[7] = static_cast<uint8_t>(year >> 8);
	out = f;
	if (is_dir) *is_dir = rec.dir;
	return true;
}

} // namespace rt::cdvd
