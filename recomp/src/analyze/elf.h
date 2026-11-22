// SPDX-License-Identifier: GPL-3.0-or-later
//
// ELF32 little-endian MIPS executable loader. Reads the program
// headers (PT_LOAD) and, when present, the function symbols of .symtab. It never executes or
// relocates anything; IRX (e_type 0xFF80) and SNR2 modules are N4 work and are refused.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rc {

struct Segment {
	std::uint32_t vaddr = 0;
	std::uint32_t memsz = 0;
	std::uint32_t flags = 0;               // PF_X = 1, PF_W = 2, PF_R = 4
	std::vector<std::uint8_t> data;        // p_filesz bytes; the rest of memsz is zero
	bool exec() const { return (flags & 1u) != 0; }
	bool contains(std::uint32_t a, std::uint32_t n = 1) const
	{
		return a >= vaddr && static_cast<std::uint64_t>(a) + n <= static_cast<std::uint64_t>(vaddr) + memsz;
	}
};

struct Symbol {
	std::string name;
	std::uint32_t value = 0;
	std::uint32_t size = 0;
	bool func = false;
};

struct Section {
	std::string name;
	std::uint32_t type = 0;   // sh_type (SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_NOBITS = 8, ...)
	std::uint32_t flags = 0;  // sh_flags (SHF_ALLOC = 2, SHF_EXECINSTR = 4)
	std::uint32_t addr = 0;
	std::uint32_t size = 0;
};

struct ElfImage {
	std::uint32_t entry = 0;
	std::uint32_t e_flags = 0;
	std::vector<Segment> segments;      // PT_LOAD only, in file order
	std::vector<Section> sections;      // every section header when present (none when stripped of them)
	std::vector<Symbol> symbols;        // STT_FUNC and STT_NOTYPE/OBJECT symbols with a name
	std::vector<std::uint8_t> file;     // the whole file (for hashing)

	// The 32-bit word at a, from any PT_LOAD segment (bytes past p_filesz read as zero).
	bool read32(std::uint32_t a, std::uint32_t &out) const;
	// True when a lies in an executable PT_LOAD segment. When no segment carries PF_X, every
	// PT_LOAD segment counts as executable (some linkers emit RWX-less segments).
	bool is_text(std::uint32_t a) const;
	const Symbol *find_symbol(const std::string &name) const;
};

// Parses an ELF32 LE EM_MIPS ET_EXEC file. Returns false with a message in err otherwise.
bool load_elf(const std::vector<std::uint8_t> &bytes, ElfImage &out, std::string &err);
bool load_elf_file(const std::string &path, ElfImage &out, std::string &err);

}  // namespace rc
