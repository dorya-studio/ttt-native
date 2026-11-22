// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_dmac tests: synthetic chains only. Every data quadword carries its own address in its
// low 64 bits, so a sink's log is the list of addresses the DMAC read, in order.

#include "rt_dmac.h"
#include "rt_test.h"

#include <climits>
#include <vector>

namespace {

constexpr uint32_t kSprV = RT_MEM_SPR_BASE; // EE view of the scratchpad

struct Rec {
	int ch;
	uint64_t lo, hi;
	uint32_t flags;
};

struct Env {
	RtMem *mem = rt_mem_create();
	RtDmac *d = rt_dmac_create(mem);
	std::vector<Rec> got;
	uint32_t budget = UINT32_MAX; // quadwords the sink still accepts
	std::vector<int> irq_levels;
	std::vector<int> ends;

	static uint32_t accept(void *u, int ch, const uint8_t *data, uint32_t qwc, uint32_t flags) {
		auto *e = static_cast<Env *>(u);
		const uint32_t n = qwc < e->budget ? qwc : e->budget;
		if (e->budget != UINT32_MAX) e->budget -= n;
		for (uint32_t i = 0; i < n; ++i) {
			uint64_t lo, hi;
			std::memcpy(&lo, data + 16 * i, 8);
			std::memcpy(&hi, data + 16 * i + 8, 8);
			e->got.push_back({ch, lo, hi, flags});
		}
		return n;
	}
	static void irq(void *u, int level) { static_cast<Env *>(u)->irq_levels.push_back(level); }
	static void end(void *u, int ch) { static_cast<Env *>(u)->ends.push_back(ch); }

	Env() {
		RT_CHECK(rt_dmac_attach(d) == 0);
		const RtDmacDevice dev = {&Env::accept, nullptr, this};
		for (int ch : {RT_DMAC_VIF0, RT_DMAC_VIF1, RT_DMAC_GIF, RT_DMAC_TO_IPU, RT_DMAC_SIF1})
			rt_dmac_set_device(d, ch, &dev);
		const RtDmacHooks hooks = {&Env::irq, &Env::end, this};
		rt_dmac_set_hooks(d, &hooks);
		wr(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
	}
	~Env() {
		rt_dmac_destroy(d);
		rt_mem_destroy(mem);
	}
	Env(const Env &) = delete;
	Env &operator=(const Env &) = delete;

	// Registers go through the memory map, as generated code reaches them.
	void wr(uint32_t a, uint32_t v) { rt_mem_write(mem, a, 4, v); }
	uint32_t rd(uint32_t a) { return static_cast<uint32_t>(rt_mem_read(mem, a, 4)); }
	void chreg(uint32_t base, uint32_t off, uint32_t v) { wr(base + off, v); }
	uint32_t chrd(uint32_t base, uint32_t off) { return rd(base + off); }

	void qw(uint32_t va, uint64_t lo, uint64_t hi = 0) {
		const uint64_t v[2] = {lo, hi};
		rt_mem_write128(mem, va, v);
	}
	void mark(uint32_t va, uint32_t n) {
		for (uint32_t i = 0; i < n; ++i) qw(va + 16 * i, va + 16 * i, 0x5A5A0000u + i);
	}
	void tag(uint32_t va, uint32_t id, uint32_t qwc, uint32_t addr = 0, int irq_bit = 0, uint64_t hi = 0) {
		qw(va, rt_dmac_tag(id, qwc, addr, irq_bit), hi);
	}
	std::vector<uint64_t> data(int ch) const {
		std::vector<uint64_t> v;
		for (const Rec &r : got)
			if (r.ch == ch && !(r.flags & RT_DMAC_XFER_TAG)) v.push_back(r.lo);
		return v;
	}
	void start(uint32_t base, uint32_t mode, uint32_t extra = 0) {
		chreg(base, RT_DMAC_CHCR, RT_DMAC_CHCR_DIR | (mode << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR | extra);
	}
	bool busy(uint32_t base) { return (chrd(base, RT_DMAC_CHCR) & RT_DMAC_CHCR_STR) != 0; }
};

void check_seq(const std::vector<uint64_t> &got, const std::vector<uint64_t> &want, const char *what) {
	if (got != want) {
		std::fprintf(stderr, "  %s: got", what);
		for (uint64_t v : got) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(v));
		std::fprintf(stderr, "; want");
		for (uint64_t v : want) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(v));
		std::fprintf(stderr, "\n");
	}
	RT_CHECK(got == want);
}

} // namespace

RT_TEST(normal_mode) {
	Env e;
	e.mark(0x1000, 3);
	e.wr(RT_DMAC_D_STAT, 1u << (RT_DMAC_STAT_CIM_SHIFT + RT_DMAC_GIF)); // unmask GIF
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x1000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 3);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
	check_seq(e.data(RT_DMAC_GIF), {0x1000, 0x1010, 0x1020}, "normal");
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_MADR), 0x1030u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_QWC), 0u);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & 0x3FFu, 1u << RT_DMAC_GIF);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 1);
	RT_CHECK(e.ends == std::vector<int>{RT_DMAC_GIF});
	// Writing 1 to CIS clears it and drops the line.
	e.wr(RT_DMAC_D_STAT, 1u << RT_DMAC_GIF);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 0);
	RT_CHECK(e.irq_levels == (std::vector<int>{1, 0}));
}

// Source chain tag kinds, table-driven: each row lays out tags in RAM and lists the data
// addresses the device must see, the final TADR and whether ASP ends at 0.
RT_TEST(source_chain_tag_kinds) {
	struct Tag {
		uint32_t at, id, qwc, addr;
	};
	struct Row {
		const char *name;
		int ch;
		std::vector<Tag> tags;
		std::vector<uint64_t> want;
		uint32_t tadr;
	};
	using namespace std;
	const Row rows[] = {
		{"refe", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_REFE, 2, 0x8000}}, {0x8000, 0x8010}, 0x1010},
		{"cnt+end", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_CNT, 2, 0}, {0x1030, RT_DMAC_TAG_END, 1, 0}},
		 {0x1010, 0x1020, 0x1040}, 0x1030},
		{"next", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_NEXT, 1, 0x2000}, {0x2000, RT_DMAC_TAG_END, 1, 0}},
		 {0x1010, 0x2010}, 0x2000},
		{"ref", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_REF, 2, 0x8000}, {0x1010, RT_DMAC_TAG_END, 0, 0}},
		 {0x8000, 0x8010}, 0x1010},
		{"refs without stall control", RT_DMAC_GIF,
		 {{0x1000, RT_DMAC_TAG_REFS, 1, 0x8000}, {0x1010, RT_DMAC_TAG_REFE, 1, 0x9000}}, {0x8000, 0x9000}, 0x1020},
		{"call/call/ret/ret", RT_DMAC_VIF1,
		 {{0x1000, RT_DMAC_TAG_CALL, 1, 0x3000},
		  {0x3000, RT_DMAC_TAG_CALL, 1, 0x4000},
		  {0x4000, RT_DMAC_TAG_RET, 1, 0},
		  {0x3020, RT_DMAC_TAG_RET, 1, 0},
		  {0x1020, RT_DMAC_TAG_END, 1, 0}},
		 {0x1010, 0x3010, 0x4010, 0x3030, 0x1030}, 0x1020},
		{"call overflow ends", RT_DMAC_VIF0,
		 {{0x1000, RT_DMAC_TAG_CALL, 1, 0x3000}, {0x3000, RT_DMAC_TAG_CALL, 1, 0x4000},
		  {0x4000, RT_DMAC_TAG_CALL, 1, 0x5000}, {0x5000, RT_DMAC_TAG_END, 1, 0}},
		 {0x1010, 0x3010, 0x4010}, 0x4000},
		{"ret on an empty stack ends", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_RET, 1, 0}}, {0x1010}, 0x1000},
		{"call without a stack (toIPU) ends", RT_DMAC_TO_IPU,
		 {{0x1000, RT_DMAC_TAG_CALL, 1, 0x3000}, {0x3000, RT_DMAC_TAG_END, 1, 0}}, {0x1010}, 0x1000},
		{"zero-length cnt", RT_DMAC_GIF, {{0x1000, RT_DMAC_TAG_CNT, 0, 0}, {0x1010, RT_DMAC_TAG_END, 1, 0}},
		 {0x1020}, 0x1010},
	};
	static const uint32_t base[RT_DMAC_NCH] = {RT_DMAC_CH_VIF0, RT_DMAC_CH_VIF1, RT_DMAC_CH_GIF, RT_DMAC_CH_FROM_IPU,
	                                            RT_DMAC_CH_TO_IPU};
	for (const Row &r : rows) {
		Env e;
		for (uint32_t blk : {0x1000u, 0x2000u, 0x3000u, 0x4000u, 0x5000u, 0x8000u, 0x9000u}) e.mark(blk, 8);
		for (const Tag &t : r.tags) e.tag(t.at, t.id, t.qwc, t.addr);
		const uint32_t b = base[r.ch];
		e.chreg(b, RT_DMAC_QWC, 0);
		e.chreg(b, RT_DMAC_TADR, 0x1000);
		e.start(b, RT_DMAC_MODE_CHAIN);
		check_seq(e.data(r.ch), r.want, r.name);
		RT_CHECK(!e.busy(b));
		RT_CHECK_EQ(e.chrd(b, RT_DMAC_TADR), r.tadr);
		RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & 0x3FFu, 1u << r.ch);
	}
}

RT_TEST(asr_stack_registers) {
	Env e;
	e.mark(0x1000, 4);
	e.mark(0x3000, 4);
	e.mark(0x4000, 4);
	e.tag(0x1000, RT_DMAC_TAG_CALL, 2, 0x3000); // pushes 0x1030
	e.tag(0x3000, RT_DMAC_TAG_CALL, 0, 0x4000); // pushes 0x3010
	e.tag(0x4000, RT_DMAC_TAG_CNT, 1, 0, 1);    // IRQ: stop here with TIE
	e.tag(0x4020, RT_DMAC_TAG_RET, 0);
	e.tag(0x3010, RT_DMAC_TAG_RET, 0);
	e.tag(0x1030, RT_DMAC_TAG_END, 0);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, 0x1000);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN, RT_DMAC_CHCR_TIE);
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	const uint32_t chcr = e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_CHCR);
	RT_CHECK_EQ((chcr & RT_DMAC_CHCR_ASP_MASK) >> RT_DMAC_CHCR_ASP_SHIFT, 2u);
	RT_CHECK_EQ(chcr >> 16, (rt_dmac_tag(RT_DMAC_TAG_CNT, 1, 0, 1) & 0xFFFF0000u) >> 16); // CHCR.TAG
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_ASR0), 0x1030u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_ASR1), 0x3010u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), 0x4020u);
	// Restart with QWC 0 and the stack intact: both rets pop, then the end tag.
	e.wr(RT_DMAC_D_STAT, 0x3FF);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN,
	        RT_DMAC_CHCR_TIE | (chcr & RT_DMAC_CHCR_ASP_MASK));
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK_EQ((e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_CHCR) & RT_DMAC_CHCR_ASP_MASK), 0u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), 0x1030u);
	check_seq(e.data(RT_DMAC_VIF1), {0x1010, 0x1020, 0x4010}, "asr");
}

RT_TEST(tag_transfer_enable) {
	Env e;
	e.mark(0x1000, 4);
	e.tag(0x1000, RT_DMAC_TAG_CNT, 1, 0, 0, 0x1111222233334444ull);
	e.tag(0x1020, RT_DMAC_TAG_END, 0, 0, 0, 0x5555666677778888ull);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, 0x1000);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN, RT_DMAC_CHCR_TTE);
	RT_CHECK_EQ(e.got.size(), 3u);
	if (e.got.size() == 3) {
		RT_CHECK_EQ(e.got[0].flags, RT_DMAC_XFER_TAG);
		RT_CHECK_EQ(e.got[0].hi, 0x1111222233334444ull);
		RT_CHECK_EQ(e.got[0].lo, 0u); // VIF: the DMAtag half is zeroed
		RT_CHECK_EQ(e.got[1].flags, 0u);
		RT_CHECK_EQ(e.got[1].lo, 0x1010u);
		RT_CHECK_EQ(e.got[2].flags, RT_DMAC_XFER_TAG);
		RT_CHECK_EQ(e.got[2].hi, 0x5555666677778888ull);
	}
	// Without TTE no tag reaches the device.
	Env f;
	f.mark(0x1000, 4);
	f.tag(0x1000, RT_DMAC_TAG_END, 1);
	f.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, 0x1000);
	f.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	RT_CHECK_EQ(f.got.size(), 1u);
}

RT_TEST(irq_and_tie) {
	struct Row {
		bool tie;
		std::vector<uint64_t> first;
		bool busy_after_first;
	};
	const Row rows[] = {
		{true, {0x1010}, false},          // IRQ with TIE stops after the tag's data
		{false, {0x1010, 0x1030}, false}, // without TIE the IRQ bit is ignored
	};
	for (const Row &r : rows) {
		Env e;
		e.mark(0x1000, 4);
		e.tag(0x1000, RT_DMAC_TAG_CNT, 1, 0, 1);
		e.tag(0x1020, RT_DMAC_TAG_END, 1);
		e.chreg(RT_DMAC_CH_GIF, RT_DMAC_TADR, 0x1000);
		e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_CHAIN, r.tie ? RT_DMAC_CHCR_TIE : 0);
		check_seq(e.data(RT_DMAC_GIF), r.first, r.tie ? "tie" : "no tie");
		RT_CHECK_EQ(e.busy(RT_DMAC_CH_GIF), r.busy_after_first);
		RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & (1u << RT_DMAC_GIF), 1u << RT_DMAC_GIF);
		if (r.tie) {
			RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_TADR), 0x1020u); // cnt: TADR after the data
			e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_CHAIN, RT_DMAC_CHCR_TIE);  // resume
			check_seq(e.data(RT_DMAC_GIF), {0x1010, 0x1030}, "tie resumed");
			RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
		}
	}
}

RT_TEST(interleave_to_and_from_spr) {
	Env e;
	e.mark(0x1000, 16);
	e.wr(RT_DMAC_D_SQWC, (2u << 16) | 1u); // TQWC 2, SQWC 1
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_MADR, 0x1000);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_SADR, 0x100);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_QWC, 6);
	e.start(RT_DMAC_CH_TO_SPR, RT_DMAC_MODE_INTERLEAVE);
	RT_CHECK(!e.busy(RT_DMAC_CH_TO_SPR));
	const uint64_t want[] = {0x1000, 0x1010, 0x1030, 0x1040, 0x1060, 0x1070};
	for (uint32_t i = 0; i < 6; ++i) RT_CHECK_EQ(rt_mem_read(e.mem, kSprV + 0x100 + 16 * i, 8), want[i]);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_TO_SPR, RT_DMAC_SADR), 0x160u);
	// fromSPR: contiguous scratchpad, skipping on the memory side.
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_MADR, 0x6000);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_SADR, 0x100);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_QWC, 4);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_CHCR, (RT_DMAC_MODE_INTERLEAVE << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6000, 8), 0x1000u);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6010, 8), 0x1010u);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6020, 8), 0u); // skipped
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6030, 8), 0x1030u);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6040, 8), 0x1040u);
}

RT_TEST(spr_normal_and_chains) {
	Env e;
	// toSPR in source chain mode: cnt + refe.
	e.mark(0x1000, 4);
	e.mark(0x8000, 2);
	e.tag(0x1000, RT_DMAC_TAG_CNT, 1);
	e.tag(0x1020, RT_DMAC_TAG_REFE, 2, 0x8000);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_TADR, 0x1000);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_SADR, 0x3FF0); // wraps at 16 KiB
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_CHCR, (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
	RT_CHECK(!e.busy(RT_DMAC_CH_TO_SPR));
	RT_CHECK_EQ(rt_mem_read(e.mem, kSprV + 0x3FF0, 8), 0x1010u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kSprV + 0x0000, 8), 0x8000u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kSprV + 0x0010, 8), 0x8010u);
	// fromSPR in destination chain mode: cnt to 0x5000, end to 0x6000.
	e.qw(kSprV + 0x200, rt_dmac_tag(RT_DMAC_DTAG_CNT, 2, 0x5000, 0));
	e.qw(kSprV + 0x210, 0xA1);
	e.qw(kSprV + 0x220, 0xA2);
	e.qw(kSprV + 0x230, rt_dmac_tag(RT_DMAC_DTAG_END, 1, 0x6000, 0));
	e.qw(kSprV + 0x240, 0xA3);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_SADR, 0x200);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_CHCR, (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
	RT_CHECK(!e.busy(RT_DMAC_CH_FROM_SPR));
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x5000, 8), 0xA1u);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x5010, 8), 0xA2u);
	RT_CHECK_EQ(rt_mem_read(e.mem, 0x6000, 8), 0xA3u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_FROM_SPR, RT_DMAC_SADR), 0x250u);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & 0x3FFu, (1u << RT_DMAC_TO_SPR) | (1u << RT_DMAC_FROM_SPR));
}

namespace {

// Puts a quadword list in the scratchpad at off and runs fromSPR normal mode into madr.
void spr_feed(Env &e, uint32_t off, uint32_t madr, const std::vector<std::pair<uint64_t, uint64_t>> &qws) {
	for (size_t i = 0; i < qws.size(); ++i) e.qw(kSprV + off + 16 * static_cast<uint32_t>(i), qws[i].first, qws[i].second);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_SADR, off);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_MADR, madr);
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_QWC, static_cast<uint32_t>(qws.size()));
	e.chreg(RT_DMAC_CH_FROM_SPR, RT_DMAC_CHCR, RT_DMAC_CHCR_STR);
}

void mfifo(Env &e, uint32_t mfd, uint32_t rbor, uint32_t rbsr) {
	e.wr(RT_DMAC_D_RBOR, rbor);
	e.wr(RT_DMAC_D_RBSR, rbsr);
	e.wr(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE | (mfd << RT_DMAC_CTRL_MFD_SHIFT));
}

using QW = std::pair<uint64_t, uint64_t>;
QW T(uint32_t id, uint32_t qwc, uint32_t addr = 0) { return {rt_dmac_tag(id, qwc, addr, 0), 0}; }
QW D(uint64_t v) { return {v, 0}; }

} // namespace

RT_TEST(mfifo_wraparound) {
	Env e;
	const uint32_t base = 0x300000, rbsr = 0xFF0; // a 4 KiB ring
	mfifo(e, 2, base, rbsr);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, base + 0xF00);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF1), RT_DMAC_WAIT_MFIFO);
	// cnt 20 + 20 data + end 0 = 22 quadwords from ring offset 0xF00: 16 to the end, 6 wrapped.
	std::vector<QW> q = {T(RT_DMAC_TAG_CNT, 20)};
	for (uint64_t i = 0; i < 20; ++i) q.push_back(D(0xD00 + i));
	q.push_back(T(RT_DMAC_TAG_END, 0));
	spr_feed(e, 0x0, base + 0xF00, q);
	std::vector<uint64_t> want;
	for (uint64_t i = 0; i < 20; ++i) want.push_back(0xD00 + i);
	check_seq(e.data(RT_DMAC_VIF1), want, "wrap");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_FROM_SPR, RT_DMAC_MADR), base + 0x060u); // wrapped write pointer
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), base + 0x050u);     // at the end tag
	RT_CHECK_EQ(rt_mem_read(e.mem, base + 0x000, 8), 0xD00u + 15u);        // first wrapped quadword
	RT_CHECK_EQ(rt_mem_read(e.mem, base + 0x1000, 8), 0u);                 // nothing past the ring
	// A ref tag in the ring reads its data outside the ring, without a limit.
	e.mark(0x8000, 2);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, base + 0x060);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	spr_feed(e, 0x400, base + 0x060, {T(RT_DMAC_TAG_REFE, 2, 0x8000)});
	const std::vector<uint64_t> all = e.data(RT_DMAC_VIF1);
	RT_CHECK_EQ(all.size(), 22u);
	if (all.size() == 22) check_seq(std::vector<uint64_t>(all.end() - 2, all.end()), {0x8000, 0x8010}, "refe in ring");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
}

RT_TEST(mfifo_resume_after_empty) {
	Env e;
	const uint32_t base = 0x300000, rbsr = 0x3FFF0; // 256 KiB, as measured in the game
	mfifo(e, 2, base, rbsr);
	e.wr(RT_DMAC_D_STAT, RT_DMAC_STAT_MEIM | (1u << (RT_DMAC_STAT_CIM_SHIFT + RT_DMAC_VIF1)));
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, base);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF1), RT_DMAC_WAIT_MFIFO);
	RT_CHECK(e.rd(RT_DMAC_D_STAT) & RT_DMAC_STAT_MEIS);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 1);
	e.wr(RT_DMAC_D_STAT, RT_DMAC_STAT_MEIS);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 0);
	// The tag and one of its three quadwords: the drain moves one and waits at the write pointer.
	spr_feed(e, 0x0, base, {T(RT_DMAC_TAG_CNT, 3), D(0xA0)});
	check_seq(e.data(RT_DMAC_VIF1), {0xA0}, "partial");
	RT_CHECK(e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF1), RT_DMAC_WAIT_MFIFO);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_QWC), 2u);
	RT_CHECK(e.rd(RT_DMAC_D_STAT) & RT_DMAC_STAT_MEIS);
	// The rest, and an end tag with one more quadword, in two more SPR transfers.
	spr_feed(e, 0x100, base + 0x20, {D(0xA1), D(0xA2)});
	check_seq(e.data(RT_DMAC_VIF1), {0xA0, 0xA1, 0xA2}, "resumed");
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF1), RT_DMAC_WAIT_MFIFO);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), base + 0x40u); // the drain's own cursor
	spr_feed(e, 0x200, base + 0x40, {T(RT_DMAC_TAG_END, 1), D(0xA3)});
	check_seq(e.data(RT_DMAC_VIF1), {0xA0, 0xA1, 0xA2, 0xA3}, "ended");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK(e.rd(RT_DMAC_D_STAT) & (1u << RT_DMAC_VIF1));
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), base + 0x40u); // end: TADR stays
	RT_CHECK(rt_dmac_irq_level(e.d) == 1);
}

// As measured in the game: it feeds a
// VIF1 ring at 0x300000 and a GIF ring at 0x200000 in the same frame, switching D_CTRL.MFD and
// RBOR/RBSR in between. Each drain keeps the ring it latched when it was kicked.
RT_TEST(mfifo_ring_switching) {
	Env e;
	const uint32_t vring = 0x300000, vmsk = 0x3FFF0, gring = 0x200000, gmsk = 0xFFFF0;
	// VIF1 ring: a cnt tag with one of its two quadwords.
	mfifo(e, 2, vring, vmsk);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, vring);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	spr_feed(e, 0x0, vring, {T(RT_DMAC_TAG_CNT, 2), D(0x7001)});
	// Switch to the GIF ring: a whole chain.
	mfifo(e, 3, gring, gmsk);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_TADR, gring);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_CHAIN);
	spr_feed(e, 0x100, gring, {T(RT_DMAC_TAG_CNT, 2), D(0x6001), D(0x6002), T(RT_DMAC_TAG_END, 0)});
	check_seq(e.data(RT_DMAC_GIF), {0x6001, 0x6002}, "gif ring");
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
	// The VIF1 drain did not touch the GIF ring and still waits on its own.
	check_seq(e.data(RT_DMAC_VIF1), {0x7001}, "vif1 while gif ran");
	RT_CHECK(e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF1), RT_DMAC_WAIT_MFIFO);
	// Back to the VIF1 ring: the rest of its chain.
	mfifo(e, 2, vring, vmsk);
	spr_feed(e, 0x200, vring + 0x20, {D(0x7002), T(RT_DMAC_TAG_END, 1), D(0x7003)});
	check_seq(e.data(RT_DMAC_VIF1), {0x7001, 0x7002, 0x7003}, "vif1 ring");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	check_seq(e.data(RT_DMAC_GIF), {0x6001, 0x6002}, "gif untouched");
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF1, RT_DMAC_TADR), vring + 0x30u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_TADR), gring + 0x30u);
}

RT_TEST(enabler_readback_and_suspend) {
	Env e;
	RT_CHECK_EQ(e.rd(RT_DMAC_D_ENABLER), RT_DMAC_ENABLE_RESET);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_ENABLEW), RT_DMAC_ENABLE_RESET);
	struct Row {
		uint32_t write;
	};
	static const Row rows[] = {{0x1201u | RT_DMAC_ENABLE_CPND}, {0x1201u}, {0x00010000u}, {0u}};
	for (const Row &r : rows) {
		e.wr(RT_DMAC_D_ENABLEW, r.write);
		RT_CHECK_EQ(e.rd(RT_DMAC_D_ENABLER), r.write); // the game's poll, as measured
	}
	// D_ENABLER itself is read-only.
	e.wr(RT_DMAC_D_ENABLER, 0xFFFFFFFFu);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_ENABLER), 0u);
	// Suspend with CPND (a byte store to bit 16, as "sb" would do it), kick, then release.
	rt_mem_write(e.mem, RT_DMAC_D_ENABLEW + 2, 1, 1);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_ENABLER), RT_DMAC_ENABLE_CPND);
	e.mark(0x1000, 2);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x1000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 2);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
	RT_CHECK(e.data(RT_DMAC_GIF).empty());
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_GIF), RT_DMAC_WAIT_DISABLED);
	e.wr(RT_DMAC_D_ENABLEW, 0x1201u);
	check_seq(e.data(RT_DMAC_GIF), {0x1000, 0x1010}, "released");
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

RT_TEST(dmae_and_pcr_gate_channels) {
	struct Row {
		const char *name;
		uint32_t ctrl, pcr;
		bool moves;
	};
	static const Row rows[] = {
		{"DMAE clear", 0u, 0u, false},
		{"DMAE set", RT_DMAC_CTRL_DMAE, 0u, true},
		{"PCE without GIF's CDE", RT_DMAC_CTRL_DMAE, 0x80000000u | (1u << 16), false},
		{"PCE with GIF's CDE", RT_DMAC_CTRL_DMAE, 0x80000000u | (1u << (16 + RT_DMAC_GIF)), true},
	};
	for (const Row &r : rows) {
		Env e;
		e.wr(RT_DMAC_D_CTRL, r.ctrl);
		e.wr(RT_DMAC_D_PCR, r.pcr);
		e.mark(0x1000, 1);
		e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x1000);
		e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 1);
		e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
		RT_CHECK_EQ(e.data(RT_DMAC_GIF).size(), r.moves ? 1u : 0u);
		if (!r.moves) {
			e.wr(RT_DMAC_D_PCR, 0);
			e.wr(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
			RT_CHECK_EQ(e.data(RT_DMAC_GIF).size(), 1u); // enabling resumes it
		}
	}
}

RT_TEST(stall_control) {
	Env e;
	// Source fromSPR (STS 2), drain GIF (STD 2), normal mode on both sides.
	e.wr(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE | (2u << RT_DMAC_CTRL_STS_SHIFT) | (2u << RT_DMAC_CTRL_STD_SHIFT));
	e.wr(RT_DMAC_D_STADR, 0x7000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x7000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 4);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_GIF), RT_DMAC_WAIT_STALL);
	RT_CHECK(e.rd(RT_DMAC_D_STAT) & RT_DMAC_STAT_SIS);
	spr_feed(e, 0x0, 0x7000, {D(0xB0), D(0xB1)});
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STADR), 0x7020u);
	check_seq(e.data(RT_DMAC_GIF), {0xB0, 0xB1}, "first half");
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_GIF), RT_DMAC_WAIT_STALL);
	spr_feed(e, 0x100, 0x7020, {D(0xB2), D(0xB3)});
	check_seq(e.data(RT_DMAC_GIF), {0xB0, 0xB1, 0xB2, 0xB3}, "second half");
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STADR), 0x7040u);
	RtDmacStats s;
	rt_dmac_stats(e.d, &s);
	RT_CHECK_EQ(s.stalls, 2u);

	// Chain mode: only refs tags stall; ref passes D_STADR.
	Env f;
	f.wr(RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE | (2u << RT_DMAC_CTRL_STS_SHIFT) | (1u << RT_DMAC_CTRL_STD_SHIFT));
	f.wr(RT_DMAC_D_STADR, 0x8010);
	f.mark(0x8000, 4);
	f.tag(0x1000, RT_DMAC_TAG_REF, 2, 0x8000);
	f.tag(0x1010, RT_DMAC_TAG_REFS, 2, 0x8000);
	f.tag(0x1020, RT_DMAC_TAG_END, 0);
	f.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, 0x1000);
	f.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	check_seq(f.data(RT_DMAC_VIF1), {0x8000, 0x8010, 0x8000}, "refs stalls");
	RT_CHECK_EQ(rt_dmac_channel_state(f.d, RT_DMAC_VIF1), RT_DMAC_WAIT_STALL);
	f.wr(RT_DMAC_D_STADR, 0x9000);
	check_seq(f.data(RT_DMAC_VIF1), {0x8000, 0x8010, 0x8000, 0x8010}, "refs released");
	RT_CHECK(!f.busy(RT_DMAC_CH_VIF1));
}

RT_TEST(device_backpressure) {
	Env e;
	e.budget = 1;
	e.mark(0x1000, 3);
	e.chreg(RT_DMAC_CH_VIF0, RT_DMAC_MADR, 0x1000);
	e.chreg(RT_DMAC_CH_VIF0, RT_DMAC_QWC, 3);
	e.start(RT_DMAC_CH_VIF0, RT_DMAC_MODE_NORMAL);
	check_seq(e.data(RT_DMAC_VIF0), {0x1000}, "one accepted");
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF0), RT_DMAC_WAIT_DEVICE);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF0, RT_DMAC_MADR), 0x1010u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_VIF0, RT_DMAC_QWC), 2u);
	e.budget = UINT32_MAX;
	rt_dmac_run(e.d);
	check_seq(e.data(RT_DMAC_VIF0), {0x1000, 0x1010, 0x1020}, "rest");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF0));
	// A channel with no device waits.
	rt_dmac_set_device(e.d, RT_DMAC_VIF0, nullptr);
	e.chreg(RT_DMAC_CH_VIF0, RT_DMAC_QWC, 1);
	e.start(RT_DMAC_CH_VIF0, RT_DMAC_MODE_NORMAL);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF0), RT_DMAC_WAIT_DEVICE);
	// The CPU stops it by clearing STR: no interrupt.
	e.wr(RT_DMAC_D_STAT, 0x3FF);
	e.chreg(RT_DMAC_CH_VIF0, RT_DMAC_CHCR, 0);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_VIF0), RT_DMAC_IDLE);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & 0x3FFu, 0u);
}

RT_TEST(stat_bits_and_bus_error) {
	Env e;
	// The upper half toggles on 1; the lower half clears on 1.
	e.wr(RT_DMAC_D_STAT, 0x03FF0000u);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT), 0x03FF0000u);
	e.wr(RT_DMAC_D_STAT, 0x01000000u);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT), 0x02FF0000u);
	// A bus error (MADR past RAM) sets BEIS, stops the channel and raises the line unmasked.
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x02000000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 1);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
	RT_CHECK(e.rd(RT_DMAC_D_STAT) & RT_DMAC_STAT_BEIS);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & (1u << RT_DMAC_GIF), 0u);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 1);
	// A byte store into D_STAT's byte 1 clears only BEIS (bit 15).
	rt_mem_write(e.mem, RT_DMAC_D_STAT + 1, 1, 0x80);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT) & RT_DMAC_STAT_BEIS, 0u);
	RT_CHECK_EQ(e.rd(RT_DMAC_D_STAT), 0x02FF0000u);
	RT_CHECK_EQ(rt_dmac_irq_level(e.d), 0);
}

RT_TEST(byte_store_starts_a_channel) {
	Env e;
	e.mark(0x1000, 1);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x1000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 1);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_CHCR, RT_DMAC_CHCR_DIR);
	rt_mem_write(e.mem, RT_DMAC_CH_GIF + 1, 1, 1); // STR is bit 8: byte 1, bit 0
	check_seq(e.data(RT_DMAC_GIF), {0x1000}, "sb kick");
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

RT_TEST(runaway_chain_does_not_hang) {
	Env e;
	e.tag(0x1000, RT_DMAC_TAG_NEXT, 0, 0x1000); // next -> itself, no data
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_TADR, 0x1000);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_CHAIN);
	RT_CHECK_EQ(rt_dmac_channel_state(e.d, RT_DMAC_GIF), RT_DMAC_WAIT_RUNAWAY);
	RT_CHECK(e.busy(RT_DMAC_CH_GIF));
	// The CPU breaks the loop by rewriting the tag, then the next run ends it.
	e.tag(0x1000, RT_DMAC_TAG_END, 0);
	rt_dmac_run(e.d);
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

// A game kicks prebuilt chains from its DMAC completion handler: VIF1, then GIF, switching
// D_CTRL.MFD on each step. The completion hook fires synchronously, in order, once per end.
namespace {
struct Sequencer {
	Env *e = nullptr;
	int step = 0;
	std::vector<int> order;
	static void end(void *u, int ch) {
		auto *s = static_cast<Sequencer *>(u);
		s->order.push_back(ch);
		Env &e = *s->e;
		if (ch == RT_DMAC_FROM_SPR || s->step >= 3) return; // only the drains' ends kick
		++s->step;
		const bool vif = (s->step % 2) == 0;
		const uint32_t ring = vif ? 0x300000u : 0x200000u;
		mfifo(e, vif ? 2u : 3u, ring, 0xFFF0u);
		const uint32_t b = vif ? RT_DMAC_CH_VIF1 : RT_DMAC_CH_GIF;
		const uint32_t at = ring + 0x100u * static_cast<uint32_t>(s->step);
		e.chreg(b, RT_DMAC_TADR, at);
		e.start(b, RT_DMAC_MODE_CHAIN);
		spr_feed(e, 0x400u * static_cast<uint32_t>(s->step), at,
		         {T(RT_DMAC_TAG_END, 1), D(0xC000u + static_cast<uint32_t>(s->step))});
	}
};
} // namespace

RT_TEST(completion_hook_kicks_next_chain) {
	Env e;
	Sequencer s;
	s.e = &e;
	const RtDmacHooks hooks = {nullptr, &Sequencer::end, &s};
	rt_dmac_set_hooks(e.d, &hooks);
	mfifo(e, 2, 0x300000, 0xFFF0);
	e.chreg(RT_DMAC_CH_VIF1, RT_DMAC_TADR, 0x300000);
	e.start(RT_DMAC_CH_VIF1, RT_DMAC_MODE_CHAIN);
	spr_feed(e, 0x3000, 0x300000, {T(RT_DMAC_TAG_END, 1), D(0xC000)});
	// Ends: fromSPR and the drain alternate; the drains end VIF1, GIF, VIF1, GIF.
	std::vector<int> drains;
	for (int ch : s.order)
		if (ch != RT_DMAC_FROM_SPR) drains.push_back(ch);
	RT_CHECK(drains == (std::vector<int>{RT_DMAC_VIF1, RT_DMAC_GIF, RT_DMAC_VIF1, RT_DMAC_GIF}));
	check_seq(e.data(RT_DMAC_VIF1), {0xC000, 0xC002}, "vif1 steps");
	check_seq(e.data(RT_DMAC_GIF), {0xC001, 0xC003}, "gif steps");
	RT_CHECK(!e.busy(RT_DMAC_CH_VIF1));
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

// ---- review probes ---------------------------------------------------------------------------

// R1: writing CHCR with STR = 0 to a running channel clears only STR; MOD, TIE, TAG and the
// rest stay [V pcsx2/Dmac.cpp:219-248].
RT_TEST(review_stop_write_clears_only_str) {
	Env e;
	e.budget = 0; // the sink refuses: the chain waits on the device
	e.tag(0x2000, RT_DMAC_TAG_CNT, 1);
	e.mark(0x2010, 1);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_TADR, 0x2000);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_CHAIN, RT_DMAC_CHCR_TIE);
	RT_CHECK(e.busy(RT_DMAC_CH_GIF));
	const uint32_t before = e.chrd(RT_DMAC_CH_GIF, RT_DMAC_CHCR);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_CHCR, 0);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_CHCR), before & ~RT_DMAC_CHCR_STR);
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

// R2: CHCR.MOD = 3 is taken as chain [V pcsx2/Dmac.cpp:256-266].
RT_TEST(review_mod3_is_chain) {
	Env e;
	e.tag(0x2000, RT_DMAC_TAG_END, 1);
	e.mark(0x2010, 1);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_TADR, 0x2000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 0);
	e.start(RT_DMAC_CH_GIF, 3u);
	check_seq(e.data(RT_DMAC_GIF), {0x2010}, "mod3 chain");
	RT_CHECK_EQ((e.chrd(RT_DMAC_CH_GIF, RT_DMAC_CHCR) & RT_DMAC_CHCR_MOD_MASK) >> RT_DMAC_CHCR_MOD_SHIFT,
	            RT_DMAC_MODE_CHAIN);
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

// R3: normal mode started with QWC 0 moves 0x10000 quadwords (QWC underflows), as tested on
// hardware [V pcsx2/Dmac.cpp:268-271].
RT_TEST(review_normal_qwc0_moves_64k) {
	Env e;
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_MADR, 0x100000);
	e.chreg(RT_DMAC_CH_GIF, RT_DMAC_QWC, 0);
	e.start(RT_DMAC_CH_GIF, RT_DMAC_MODE_NORMAL);
	RT_CHECK_EQ(e.data(RT_DMAC_GIF).size(), size_t{0x10000});
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_MADR), 0x200000u);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_GIF, RT_DMAC_QWC), 0u);
	RT_CHECK(!e.busy(RT_DMAC_CH_GIF));
}

// R4: toSPR source chain with TTE writes the tag quadword into the scratchpad at SADR before
// its data [V pcsx2/SPR.cpp:451-456, 348-358].
RT_TEST(review_tte_to_spr_writes_tag) {
	Env e;
	e.tag(0x3000, RT_DMAC_TAG_END, 1, 0, 0, 0x1234ABCDull);
	e.mark(0x3010, 1);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_TADR, 0x3000);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_SADR, 0x200);
	e.chreg(RT_DMAC_CH_TO_SPR, RT_DMAC_QWC, 0);
	e.start(RT_DMAC_CH_TO_SPR, RT_DMAC_MODE_CHAIN, RT_DMAC_CHCR_TTE);
	RT_CHECK(!e.busy(RT_DMAC_CH_TO_SPR));
	uint64_t t[2], d[2];
	rt_mem_read128(e.mem, kSprV + 0x200, t);
	rt_mem_read128(e.mem, kSprV + 0x210, d);
	RT_CHECK_EQ(t[0], rt_dmac_tag(RT_DMAC_TAG_END, 1, 0, 0));
	RT_CHECK_EQ(t[1], 0x1234ABCDull);
	RT_CHECK_EQ(d[0], 0x3010ull);
	RT_CHECK_EQ(e.chrd(RT_DMAC_CH_TO_SPR, RT_DMAC_SADR), 0x220u);
}

RT_TEST_MAIN()
