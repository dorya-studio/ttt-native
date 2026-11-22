// SPDX-License-Identifier: GPL-3.0-or-later
#include "iso9660.h"

#include <cctype>
#include <cstring>
#include <filesystem>

#include "proc.h"

namespace rc::build {

namespace {

uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

std::string upper(std::string s) {
	for (char &c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
	return s;
}

bool seek(std::FILE *f, uint64_t off) {
#ifdef _WIN32
	return _fseeki64(f, int64_t(off), SEEK_SET) == 0;
#else
	return fseeko(f, off_t(off), SEEK_SET) == 0;
#endif
}

}  // namespace

IsoImage::~IsoImage() {
	if (f_) std::fclose(f_);
}

bool IsoImage::read_sector(uint32_t lsn, uint8_t *out) const {
	if (!f_ || !seek(f_, uint64_t(lsn) * sector_ + offset_)) return false;
	return std::fread(out, 1, 2048, f_) == 2048;
}

// A .cue sheet's first FILE (quoted or not), relative to the sheet's folder; "" when none.
static std::string cue_data_file(const std::string &cue) {
	std::vector<uint8_t> b;
	if (!read_whole(cue, b) || b.size() > 65536) return std::string();
	const std::string t(b.begin(), b.end());
	size_t at = 0;
	while (at < t.size()) {
		size_t e = t.find('\n', at);
		if (e == std::string::npos) e = t.size();
		std::string line = t.substr(at, e - at);
		at = e + 1;
		size_t i = line.find_first_not_of(" \t");
		if (i == std::string::npos || upper(line.substr(i, 5)) != "FILE ") continue;
		line = line.substr(i + 5);
		std::string name;
		if (!line.empty() && line[0] == '"') {
			const size_t q = line.find('"', 1);
			name = line.substr(1, q == std::string::npos ? std::string::npos : q - 1);
		} else {
			name = line.substr(0, line.find_first_of(" \t"));
		}
		const std::filesystem::path p = fs_path(name);
		return p.is_absolute() ? name : utf8_path(fs_path(cue).parent_path() / p);
	}
	return std::string();
}

bool IsoImage::open(const std::string &path_in, std::string &err) {
	if (f_) std::fclose(f_);
	std::string path = path_in;
	if (path.size() > 4 && upper(path.substr(path.size() - 4)) == ".CUE") {
		path = cue_data_file(path_in);
		if (path.empty()) {
			err = path_in + " names no data file";
			return false;
		}
	}
	f_ = open_file(path, "rb");
	if (!f_) {
		err = "cannot open " + path;
		return false;
	}
	// The primary volume descriptor is sector 16: "\1CD001" at the start of its user data.
	static const struct {
		uint32_t sector, offset;
	} kLayouts[] = {{2048, 0}, {2352, 24}, {2352, 16}, {2336, 8}};
	uint8_t pvd[2048];
	for (const auto &l : kLayouts) {
		sector_ = l.sector;
		offset_ = l.offset;
		if (read_sector(16, pvd) && pvd[0] == 1 && std::memcmp(pvd + 1, "CD001", 5) == 0) {
			const uint8_t *r = pvd + 156;  // the root directory record
			root_.lsn = le32(r + 2);
			root_.size = le32(r + 10);
			root_.dir = true;
			return true;
		}
	}
	std::fclose(f_);
	f_ = nullptr;
	err = path + " is not a disc image (no ISO 9660 volume)";
	return false;
}

bool IsoImage::find(const Rec &dir, const std::string &name, Rec &out) const {
	const std::string want = upper(name);
	const std::string want_v = want.find(';') == std::string::npos ? want + ";1" : want;
	uint8_t sec[2048];
	for (uint32_t done = 0; done < dir.size; done += 2048) {
		if (!read_sector(dir.lsn + done / 2048, sec)) return false;
		for (uint32_t at = 0; at < 2048;) {
			const uint8_t len = sec[at];
			if (len == 0) break;  // the rest of this sector is padding
			if (at + len > 2048 || len < 34) break;
			const uint8_t nlen = sec[at + 32];
			if (33u + nlen <= len) {
				const std::string n = upper(std::string(reinterpret_cast<const char *>(sec + at + 33), nlen));
				if (n == want || n == want_v) {
					out.lsn = le32(sec + at + 2);
					out.size = le32(sec + at + 10);
					out.dir = (sec[at + 25] & 2) != 0;
					return true;
				}
			}
			at += len;
		}
	}
	return false;
}

bool IsoImage::read_file(const std::string &path, std::vector<uint8_t> &out, std::string &err) const {
	Rec cur = root_;
	std::string part;
	std::vector<std::string> parts;
	for (char c : path) {
		if (c == '\\' || c == '/') {
			if (!part.empty()) parts.push_back(part);
			part.clear();
		} else {
			part += c;
		}
	}
	if (!part.empty()) parts.push_back(part);
	for (size_t i = 0; i < parts.size(); ++i) {
		Rec next;
		if (!find(cur, parts[i], next) || (i + 1 < parts.size()) != next.dir) {
			err = "the disc has no " + path;
			return false;
		}
		cur = next;
	}
	if (cur.dir) {
		err = path + " is a folder";
		return false;
	}
	out.assign(cur.size, 0);
	uint8_t sec[2048];
	for (uint32_t done = 0; done < cur.size; done += 2048) {
		if (!read_sector(cur.lsn + done / 2048, sec)) {
			err = "cannot read " + path + " from the disc image";
			return false;
		}
		const uint32_t n = cur.size - done < 2048 ? cur.size - done : 2048;
		std::memcpy(out.data() + done, sec, n);
	}
	return true;
}

bool parse_system_cnf(const std::vector<uint8_t> &cnf, std::string &boot_path, std::string &version) {
	const std::string t(cnf.begin(), cnf.end());
	boot_path.clear();
	version.clear();
	size_t at = 0;
	while (at < t.size()) {
		size_t e = t.find('\n', at);
		if (e == std::string::npos) e = t.size();
		std::string line = t.substr(at, e - at);
		at = e + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
		const size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string key = line.substr(0, eq), val = line.substr(eq + 1);
		while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
		while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
		key = upper(key);
		if (key == "BOOT2") {
			const size_t colon = val.find(':');
			boot_path = colon == std::string::npos ? val : val.substr(colon + 1);
			while (!boot_path.empty() && (boot_path.front() == '\\' || boot_path.front() == '/')) boot_path.erase(boot_path.begin());
		} else if (key == "VER") {
			version = val;
		}
	}
	return !boot_path.empty();
}

}  // namespace rc::build
