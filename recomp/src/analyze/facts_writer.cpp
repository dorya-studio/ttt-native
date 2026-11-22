// SPDX-License-Identifier: GPL-3.0-or-later
#include "facts_writer.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "sha256.h"

namespace rc {

namespace {

constexpr std::size_t kMarkerEvery = 32;  // markers at lines 1, 33, 65, ...

std::string addr(std::uint32_t a)
{
	char b[16];
	std::snprintf(b, sizeof b, "0x%08x", a);
	return b;
}

}  // namespace

std::string facts_marker_line()
{
	std::string s = "# PS2RC-";
	s += "GENERATED: game-derived, never commit";
	return s;
}

std::string facts_text(const ElfImage &elf, const Discovery &d)
{
	std::vector<std::string> c;  // content lines, no markers
	auto kv = [&](const char *k, const std::string &v) { c.push_back(std::string(k) + " = " + v); };
	auto num = [](long long v) { return std::to_string(v); };
	auto str = [](const std::string &v) { return "\"" + v + "\""; };
	auto header = [&](const char *h) {
		c.emplace_back();
		c.emplace_back(h);
	};

	kv("format", str("ps2rc-facts"));
	kv("schema", num(1));
	kv("tool", str("rc-analyze"));
	kv("tool_version", str(kAnalyzeVersion));

	header("[elf]");
	const auto h = sha256(elf.file.data(), elf.file.size());
	kv("sha256", str(hex(h.data(), h.size())));
	kv("size", num(static_cast<long long>(elf.file.size())));
	kv("entry", addr(elf.entry));

	std::vector<const Segment *> segs;
	for (const Segment &s : elf.segments)
		segs.push_back(&s);
	std::stable_sort(segs.begin(), segs.end(), [](const Segment *a, const Segment *b) { return a->vaddr < b->vaddr; });
	for (const Segment *s : segs) {
		header("[[segment]]");
		kv("vaddr", addr(s->vaddr));
		kv("memsz", num(s->memsz));
		kv("filesz", num(static_cast<long long>(s->data.size())));
		kv("flags", num(s->flags & 7u));
	}

	header("[analysis]");
	kv("rounds", num(d.heuristics().rounds));
	kv("unresolved_jr", num(d.unresolved_jr()));
	kv("unresolved_jalr", num(d.unresolved_jalr()));

	for (const Function &f : d.functions()) {
		header("[[function]]");
		kv("address", addr(f.address));
		kv("size", num(f.size));
		kv("origin", str(origin_name(f.origin)));
	}
	for (const JumpTable &j : d.jump_tables()) {
		header("[[jump_table]]");
		kv("site", addr(j.site));
		kv("table", addr(j.table));
		kv("count", num(j.count));
	}
	for (const auto &s : d.syscalls()) {
		header("[[syscall]]");
		kv("number", num(s.first));
		kv("sites", num(std::min<std::uint32_t>(s.second, 65535u)));
	}

	const std::string marker = facts_marker_line();
	std::string out;
	std::size_t lines = 0;
	for (const std::string &l : c) {
		if (lines % kMarkerEvery == 0) {
			out += marker;
			out += '\n';
			++lines;
		}
		out += l;
		out += '\n';
		++lines;
	}
	return out;
}

}  // namespace rc
