// SPDX-License-Identifier: GPL-3.0-or-later
#include "support/mips_asm.h"

#include <stdexcept>

namespace mipsasm {

void Asm::label(const std::string &name)
{
	if (!labels_.emplace(name, pc()).second)
		throw std::runtime_error("duplicate label " + name);
}

std::uint32_t Asm::addr(const std::string &name) const
{
	const auto it = labels_.find(name);
	if (it == labels_.end())
		throw std::runtime_error("unknown label " + name);
	return it->second;
}

void Asm::branch(std::uint32_t word, const std::string &target)
{
	fixups_.push_back(Fixup{words_.size(), target, Fix::Branch});
	w(word);
}

void Asm::j(const std::string &l)
{
	fixups_.push_back(Fixup{words_.size(), l, Fix::Jump});
	w(2u << 26);
}

void Asm::jal(const std::string &l)
{
	fixups_.push_back(Fixup{words_.size(), l, Fix::Jump});
	w(3u << 26);
}

void Asm::la(unsigned rt, const std::string &l)
{
	fixups_.push_back(Fixup{words_.size(), l, Fix::Hi});
	lui(rt, 0);
	fixups_.push_back(Fixup{words_.size(), l, Fix::Lo});
	ori(rt, rt, 0);
}

std::vector<std::uint32_t> Asm::finish() const
{
	std::vector<std::uint32_t> out = words_;
	for (const Fixup &f : fixups_) {
		const std::uint32_t target = addr(f.label);
		const std::uint32_t at = base_ + static_cast<std::uint32_t>(4 * f.index);
		std::uint32_t &w = out[f.index];
		switch (f.kind) {
		case Fix::Branch: {
			const std::int64_t off = (static_cast<std::int64_t>(target) - (static_cast<std::int64_t>(at) + 4)) / 4;
			if (off < -32768 || off > 32767)
				throw std::runtime_error("branch out of range: " + f.label);
			w = (w & 0xFFFF0000u) | (static_cast<std::uint32_t>(off) & 0xFFFFu);
			break;
		}
		case Fix::Jump:
			if (((at + 4) & 0xF0000000u) != (target & 0xF0000000u))
				throw std::runtime_error("jump out of region: " + f.label);
			w = (w & 0xFC000000u) | ((target >> 2) & 0x03FFFFFFu);
			break;
		case Fix::Hi: w = (w & 0xFFFF0000u) | (target >> 16); break;
		case Fix::Lo: w = (w & 0xFFFF0000u) | (target & 0xFFFFu); break;
		}
	}
	return out;
}

std::vector<std::uint8_t> to_bytes(const std::vector<std::uint32_t> &words)
{
	std::vector<std::uint8_t> b;
	for (std::uint32_t x : words)
		for (int k = 0; k < 4; ++k)
			b.push_back(static_cast<std::uint8_t>(x >> (8 * k)));
	return b;
}

namespace {

void put16(std::vector<std::uint8_t> &b, std::size_t o, std::uint32_t v)
{
	b[o] = static_cast<std::uint8_t>(v);
	b[o + 1] = static_cast<std::uint8_t>(v >> 8);
}

void put32(std::vector<std::uint8_t> &b, std::size_t o, std::uint32_t v)
{
	for (int k = 0; k < 4; ++k)
		b[o + k] = static_cast<std::uint8_t>(v >> (8 * k));
}

}  // namespace

std::vector<std::uint8_t> make_elf(std::uint32_t entry, const std::vector<ElfSeg> &segs)
{
	const std::size_t phoff = 52, phsize = 32;
	std::size_t off = phoff + phsize * segs.size();
	off = (off + 15) & ~std::size_t{15};
	std::vector<std::uint8_t> b(off, 0);
	b[0] = 0x7F; b[1] = 'E'; b[2] = 'L'; b[3] = 'F';
	b[4] = 1;  // ELFCLASS32
	b[5] = 1;  // little-endian
	b[6] = 1;  // EV_CURRENT
	put16(b, 16, 2);   // ET_EXEC
	put16(b, 18, 8);   // EM_MIPS
	put32(b, 20, 1);
	put32(b, 24, entry);
	put32(b, 28, static_cast<std::uint32_t>(phoff));
	put32(b, 36, 0x20920025u);  // e_flags of our F0 fixtures (R5900, n32)
	put16(b, 40, 52);
	put16(b, 42, static_cast<std::uint32_t>(phsize));
	put16(b, 44, static_cast<std::uint32_t>(segs.size()));
	put16(b, 46, 40);
	for (std::size_t i = 0; i < segs.size(); ++i) {
		const ElfSeg &s = segs[i];
		const std::size_t ph = phoff + phsize * i;
		put32(b, ph + 0, 1);  // PT_LOAD
		put32(b, ph + 4, static_cast<std::uint32_t>(b.size()));
		put32(b, ph + 8, s.vaddr);
		put32(b, ph + 12, s.vaddr);
		put32(b, ph + 16, static_cast<std::uint32_t>(s.bytes.size()));
		put32(b, ph + 20, s.memsz ? s.memsz : static_cast<std::uint32_t>(s.bytes.size()));
		put32(b, ph + 24, s.flags);
		put32(b, ph + 28, 16);
		b.insert(b.end(), s.bytes.begin(), s.bytes.end());
		while (b.size() % 16)
			b.push_back(0);
	}
	return b;
}

}  // namespace mipsasm
