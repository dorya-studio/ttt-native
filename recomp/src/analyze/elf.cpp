// SPDX-License-Identifier: GPL-3.0-or-later
#include "elf.h"

#include <fstream>
#include <iterator>

namespace rc {

namespace {

constexpr std::uint32_t kPtLoad = 1;
constexpr std::uint16_t kEtExec = 2;
constexpr std::uint16_t kEmMips = 8;
constexpr std::uint32_t kShtSymtab = 2;

std::uint16_t rd16(const std::vector<std::uint8_t> &b, std::size_t o)
{
	return static_cast<std::uint16_t>(b[o] | (b[o + 1] << 8));
}

std::uint32_t rd32(const std::vector<std::uint8_t> &b, std::size_t o)
{
	return static_cast<std::uint32_t>(b[o]) | (static_cast<std::uint32_t>(b[o + 1]) << 8) |
	       (static_cast<std::uint32_t>(b[o + 2]) << 16) | (static_cast<std::uint32_t>(b[o + 3]) << 24);
}

bool in_file(const std::vector<std::uint8_t> &b, std::uint64_t off, std::uint64_t len)
{
	return off <= b.size() && len <= b.size() - off;
}

}  // namespace

bool ElfImage::read32(std::uint32_t a, std::uint32_t &out) const
{
	for (const Segment &s : segments) {
		if (!s.contains(a, 4))
			continue;
		const std::uint32_t off = a - s.vaddr;
		std::uint32_t w = 0;
		for (std::uint32_t k = 0; k < 4; ++k) {
			const std::uint32_t o = off + k;
			const std::uint32_t byte = o < s.data.size() ? s.data[o] : 0u;
			w |= byte << (8 * k);
		}
		out = w;
		return true;
	}
	return false;
}

bool ElfImage::is_text(std::uint32_t a) const
{
	bool any_x = false;
	for (const Segment &s : segments)
		any_x = any_x || s.exec();
	for (const Segment &s : segments)
		if ((s.exec() || !any_x) && s.contains(a, 4))
			return true;
	return false;
}

const Symbol *ElfImage::find_symbol(const std::string &name) const
{
	for (const Symbol &s : symbols)
		if (s.name == name)
			return &s;
	return nullptr;
}

bool load_elf(const std::vector<std::uint8_t> &b, ElfImage &out, std::string &err)
{
	out = ElfImage{};
	if (b.size() < 52 || b[0] != 0x7F || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') {
		err = "not an ELF file";
		return false;
	}
	if (b[4] != 1 || b[5] != 1) {
		err = "not ELF32 little-endian";
		return false;
	}
	const std::uint16_t type = rd16(b, 16), machine = rd16(b, 18);
	if (machine != kEmMips) {
		err = "not a MIPS ELF (e_machine " + std::to_string(machine) + ")";
		return false;
	}
	if (type != kEtExec) {
		err = "not an executable (e_type " + std::to_string(type) + "; IRX and relocatable modules are not supported yet)";
		return false;
	}
	out.entry = rd32(b, 24);
	out.e_flags = rd32(b, 36);
	const std::uint32_t phoff = rd32(b, 28), shoff = rd32(b, 32);
	const std::uint16_t phentsize = rd16(b, 42), phnum = rd16(b, 44);
	const std::uint16_t shentsize = rd16(b, 46), shnum = rd16(b, 48);

	if (phnum == 0 || phentsize < 32 || !in_file(b, phoff, static_cast<std::uint64_t>(phentsize) * phnum)) {
		err = "bad program header table";
		return false;
	}
	for (std::uint16_t i = 0; i < phnum; ++i) {
		const std::size_t p = phoff + static_cast<std::size_t>(i) * phentsize;
		if (rd32(b, p) != kPtLoad)
			continue;
		Segment s;
		const std::uint32_t off = rd32(b, p + 4), filesz = rd32(b, p + 16);
		s.vaddr = rd32(b, p + 8);
		s.memsz = rd32(b, p + 20);
		s.flags = rd32(b, p + 24);
		if (filesz > s.memsz || !in_file(b, off, filesz) ||
		    static_cast<std::uint64_t>(s.vaddr) + s.memsz > 0x100000000ull) {
			err = "bad PT_LOAD segment " + std::to_string(i);
			return false;
		}
		s.data.assign(b.begin() + off, b.begin() + off + filesz);
		if (s.memsz != 0)
			out.segments.push_back(std::move(s));
	}
	if (out.segments.empty()) {
		err = "no PT_LOAD segment";
		return false;
	}

	// Section headers (optional; rc-analyze reports them, nothing depends on them).
	if (shoff != 0 && shnum != 0 && shentsize >= 40 && in_file(b, shoff, static_cast<std::uint64_t>(shentsize) * shnum)) {
		const std::uint16_t shstrndx = rd16(b, 50);
		std::uint32_t stroff = 0, strsize = 0;
		if (shstrndx < shnum) {
			const std::size_t sh = shoff + static_cast<std::size_t>(shstrndx) * shentsize;
			stroff = rd32(b, sh + 16);
			strsize = rd32(b, sh + 20);
			if (!in_file(b, stroff, strsize))
				strsize = 0;
		}
		for (std::uint16_t i = 0; i < shnum; ++i) {
			const std::size_t sh = shoff + static_cast<std::size_t>(i) * shentsize;
			Section s;
			const std::uint32_t nm = rd32(b, sh);
			for (std::uint32_t c = stroff + nm; nm < strsize && c < stroff + strsize && b[c] != 0; ++c)
				s.name.push_back(static_cast<char>(b[c]));
			s.type = rd32(b, sh + 4);
			s.flags = rd32(b, sh + 8);
			s.addr = rd32(b, sh + 12);
			s.size = rd32(b, sh + 20);
			out.sections.push_back(std::move(s));
		}
	}

	// Symbols (optional): the first SHT_SYMTAB and its string table.
	if (shoff != 0 && shnum != 0 && shentsize >= 40 && in_file(b, shoff, static_cast<std::uint64_t>(shentsize) * shnum)) {
		for (std::uint16_t i = 0; i < shnum; ++i) {
			const std::size_t sh = shoff + static_cast<std::size_t>(i) * shentsize;
			if (rd32(b, sh + 4) != kShtSymtab)
				continue;
			const std::uint32_t off = rd32(b, sh + 16), size = rd32(b, sh + 20);
			const std::uint32_t link = rd32(b, sh + 24), entsize = rd32(b, sh + 36);
			if (link >= shnum || entsize < 16 || !in_file(b, off, size))
				break;
			const std::size_t strh = shoff + static_cast<std::size_t>(link) * shentsize;
			const std::uint32_t stroff = rd32(b, strh + 16), strsize = rd32(b, strh + 20);
			if (!in_file(b, stroff, strsize))
				break;
			for (std::uint32_t k = 0; k + entsize <= size; k += entsize) {
				const std::size_t e = off + k;
				const std::uint32_t nm = rd32(b, e), value = rd32(b, e + 4), sz = rd32(b, e + 8);
				const std::uint8_t st_type = b[e + 12] & 15u;
				const std::uint16_t shndx = rd16(b, e + 14);
				if (nm == 0 || nm >= strsize || shndx == 0 || st_type > 2)
					continue;
				std::string name;
				for (std::uint32_t c = stroff + nm; c < stroff + strsize && b[c] != 0; ++c)
					name.push_back(static_cast<char>(b[c]));
				if (name.empty())
					continue;
				out.symbols.push_back(Symbol{name, value, sz, st_type == 2});
			}
			break;
		}
	}
	out.file = b;
	return true;
}

bool load_elf_file(const std::string &path, ElfImage &out, std::string &err)
{
	std::ifstream f(path, std::ios::binary);
	if (!f) {
		err = "cannot open " + path;
		return false;
	}
	std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	return load_elf(bytes, out, err);
}

}  // namespace rc
