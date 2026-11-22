// SPDX-License-Identifier: GPL-3.0-or-later
//
// A small ISO 9660 reader for local translation: rc-build-module and rt-boot's setup read
// the boot ELF and SYSTEM.CNF straight from the player's disc image, so nothing is extracted by
// hand. Plain 2048-byte images (.iso) and raw 2352-byte images (.bin, Mode 1 or Mode 2 Form 1)
// are recognised by where the primary volume descriptor's "CD001" lies. Read only; no Joliet,
// no multi-extent files (a PS2 disc's boot files need neither).
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace rc::build {

class IsoImage {
public:
	IsoImage() = default;
	IsoImage(const IsoImage &) = delete;
	IsoImage &operator=(const IsoImage &) = delete;
	~IsoImage();

	// false with err: not readable, or no ISO 9660 volume in any known sector layout.
	bool open(const std::string &path, std::string &err);
	// A file by its path on the disc ("SYSTEM.CNF", "\\SCPS_560.02;1", "IRX/FOO.IRX"): '\\' or
	// '/' separate folders, case does not matter, a missing ";1" version is accepted. false with
	// err when it is not there.
	bool read_file(const std::string &path, std::vector<uint8_t> &out, std::string &err) const;
	// One 2048-byte user sector.
	bool read_sector(uint32_t lsn, uint8_t *out) const;
	uint32_t sector_size() const { return sector_; }

private:
	struct Rec {
		uint32_t lsn = 0, size = 0;
		bool dir = false;
	};
	bool find(const Rec &dir, const std::string &name, Rec &out) const;
	std::FILE *f_ = nullptr;
	uint32_t sector_ = 2048, offset_ = 0;  // bytes per sector on file, user data offset in it
	Rec root_;
};

// SYSTEM.CNF's BOOT2 line as a disc path ("cdrom0:\\SCPS_560.02;1" -> "SCPS_560.02;1") and VER;
// false when there is no BOOT2.
bool parse_system_cnf(const std::vector<uint8_t> &cnf, std::string &boot_path, std::string &version);

}  // namespace rc::build
