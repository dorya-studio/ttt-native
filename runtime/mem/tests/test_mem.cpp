// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_mem tests: the address map, mirrors, MMIO dispatch, latches, faults and DMA addressing.
// Synthetic values only.

#include "rt_mem.h"
#include "rt_test.h"

#include <memory>
#include <vector>

namespace {

struct MemDeleter {
	void operator()(RtMem *m) const { rt_mem_destroy(m); }
};
using MemPtr = std::unique_ptr<RtMem, MemDeleter>;

MemPtr make() { return MemPtr(rt_mem_create()); }

} // namespace

RT_TEST(translate_table) {
	struct Row {
		uint32_t vaddr, region, offset;
	};
	static const Row rows[] = {
		{0x00000000u, RT_MEM_RAM, 0x00000000u},
		{0x00100010u, RT_MEM_RAM, 0x00100010u},
		{0x01FFFFFCu, RT_MEM_RAM, 0x01FFFFFCu},
		{0x02000000u, RT_MEM_UNMAPPED, 0},           // past 32 MiB
		{0x80100000u, RT_MEM_RAM, 0x00100000u},      // KSEG0
		{0xA0100000u, RT_MEM_RAM, 0x00100000u},      // KSEG1
		{0x20100000u, RT_MEM_RAM, 0x00100000u},      // uncached mirror
		{0x30100000u, RT_MEM_RAM, 0x00100000u},      // uncached accelerated mirror
		{0x21FFFFF0u, RT_MEM_RAM, 0x01FFFFF0u},
		{0x22000000u, RT_MEM_UNMAPPED, 0},
		{0x70000000u, RT_MEM_SPR, 0x0000u},
		{0x70003FF0u, RT_MEM_SPR, 0x3FF0u},
		{0x70004000u, RT_MEM_UNMAPPED, 0},
		{0x10008000u, RT_MEM_IO, 0x10008000u},
		{0xB000E010u, RT_MEM_IO, 0x1000E010u},       // KSEG1 view of the IO window
		{0x1000FFFCu, RT_MEM_IO, 0x1000FFFCu},
		{0x10010000u, RT_MEM_UNMAPPED, 0},
		{0x12000000u, RT_MEM_GSPRIV, 0x12000000u},
		{0x12001080u, RT_MEM_GSPRIV, 0x12001080u},
		{0x12002000u, RT_MEM_UNMAPPED, 0},
		{0x11000010u, RT_MEM_VU0_CODE, 0x010u},
		{0x11003010u, RT_MEM_VU0_CODE, 0x010u},      // VU0 code mirrored 4x
		{0x11004020u, RT_MEM_VU0_DATA, 0x020u},
		{0x11007020u, RT_MEM_VU0_DATA, 0x020u},      // VU0 data mirrored 4x
		{0x11008030u, RT_MEM_VU1_CODE, 0x030u},
		{0x1100FFF0u, RT_MEM_VU1_DATA, 0x3FF0u},
		{0x1FC00000u, RT_MEM_UNMAPPED, 0},           // BIOS: never mapped
		{0xBFC00000u, RT_MEM_UNMAPPED, 0},
		{0xC0000000u, RT_MEM_UNMAPPED, 0},           // KSEG2
	};
	for (const Row &r : rows) {
		const RtMemTarget t = rt_mem_translate(r.vaddr);
		RT_CHECK_EQ(t.region, r.region);
		if (r.region != RT_MEM_UNMAPPED) RT_CHECK_EQ(t.offset, r.offset);
	}
}

RT_TEST(mirrors_share_ram) {
	MemPtr m = make();
	rt_mem_write(m.get(), 0x00123450u, 4, 0xDEADBEEFu);
	static const uint32_t views[] = {0x00123450u, 0x80123450u, 0xA0123450u, 0x20123450u, 0x30123450u};
	for (uint32_t v : views) RT_CHECK_EQ(rt_mem_read(m.get(), v, 4), 0xDEADBEEFu);
	rt_mem_write(m.get(), 0x30123454u, 2, 0x1234u);
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x80123450u, 8), 0x00001234DEADBEEFull);
}

RT_TEST(sizes_and_endianness) {
	MemPtr m = make();
	rt_mem_write(m.get(), 0x1000u, 8, 0x0807060504030201ull);
	struct Row {
		uint32_t addr, size;
		uint64_t want;
	};
	static const Row rows[] = {
		{0x1000u, 1, 0x01u}, {0x1001u, 1, 0x02u}, {0x1002u, 2, 0x0403u}, {0x1004u, 4, 0x08070605u},
		{0x1000u, 8, 0x0807060504030201ull},
	};
	for (const Row &r : rows) RT_CHECK_EQ(rt_mem_read(m.get(), r.addr, r.size), r.want);
	uint64_t q[2] = {0x1111111111111111ull, 0x2222222222222222ull}, o[2];
	rt_mem_write128(m.get(), 0x70000100u, q);
	rt_mem_read128(m.get(), 0x70000100u, o);
	RT_CHECK_EQ(o[0], q[0]);
	RT_CHECK_EQ(o[1], q[1]);
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x70000108u, 4), 0x22222222u);
}

namespace {

struct Recorder {
	struct Access {
		int write;
		uint32_t addr, size;
		uint64_t value;
	};
	std::vector<Access> log;
	uint64_t next_read = 0;
	static uint64_t rd(void *u, uint32_t a, uint32_t s) {
		auto *r = static_cast<Recorder *>(u);
		r->log.push_back({0, a, s, 0});
		return r->next_read;
	}
	static void wr(void *u, uint32_t a, uint32_t s, uint64_t v) {
		static_cast<Recorder *>(u)->log.push_back({1, a, s, v});
	}
};

struct Faults {
	int n = 0;
	uint32_t last = 0;
	int last_write = -1;
	static void hook(void *u, uint32_t v, uint32_t, int w) {
		auto *f = static_cast<Faults *>(u);
		++f->n;
		f->last = v;
		f->last_write = w;
	}
};

} // namespace

RT_TEST(mmio_dispatch_and_latch) {
	MemPtr m = make();
	Recorder io, gs;
	const RtMmioOps ops = {&Recorder::rd, &Recorder::wr, nullptr, nullptr};
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x10003000u, 0x100u, &ops, &io), 0);
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x12001000u, 0x10u, &ops, &gs), 0);
	// Refused: overlap, misaligned, outside both windows, past a window's end.
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x100030F0u, 0x20u, &ops, &io), -1);
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x10004008u, 0x10u, &ops, &io), -1);
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x00100000u, 0x10u, &ops, &io), -1);
	RT_CHECK_EQ(rt_mem_map_io(m.get(), 0x1000FFF0u, 0x20u, &ops, &io), -1);

	io.next_read = 0xABCDu;
	RT_CHECK_EQ(rt_mem_read(m.get(), 0xB0003010u, 4), 0xABCDu); // via KSEG1
	rt_mem_write(m.get(), 0x10003020u, 8, 0x0102030405060708ull);
	RT_CHECK_EQ(io.log.size(), 2u);
	RT_CHECK_EQ(io.log[0].addr, 0x10003010u);
	RT_CHECK_EQ(io.log[1].write, 1);
	RT_CHECK_EQ(io.log[1].value, 0x0102030405060708ull);
	// 128-bit without read128/write128: two 64-bit accesses, low half first.
	const uint64_t q[2] = {1u, 2u};
	rt_mem_write128(m.get(), 0x10003040u, q);
	RT_CHECK_EQ(io.log.size(), 4u);
	RT_CHECK_EQ(io.log[2].addr, 0x10003040u);
	RT_CHECK_EQ(io.log[3].addr, 0x10003048u);
	RT_CHECK_EQ(io.log[3].value, 2u);
	// GS privileged window.
	rt_mem_write(m.get(), 0x12001000u, 8, 0x55u);
	RT_CHECK_EQ(gs.log.size(), 1u);
	RT_CHECK_EQ(gs.log[0].addr, 0x12001000u);
	// Unclaimed slots latch what was written, and are counted.
	const uint64_t before = rt_mem_unclaimed_count(m.get());
	rt_mem_write(m.get(), 0x1000F000u, 4, 0x12345678u);
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x1000F000u, 4), 0x12345678u);
	rt_mem_write(m.get(), 0x12000080u, 8, 0x77u);
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x12000080u, 8), 0x77u);
	RT_CHECK_EQ(rt_mem_unclaimed_count(m.get()) - before, 4u);
}

RT_TEST(faults) {
	MemPtr m = make();
	Faults f;
	rt_mem_set_fault(m.get(), &Faults::hook, &f);
	struct Row {
		uint32_t addr, size;
		int write;
	};
	static const Row rows[] = {
		{0x1FC00000u, 4, 0}, // BIOS
		{0x02000000u, 4, 1}, // past RAM
		{0x00001002u, 4, 0}, // misaligned
		{0x00001000u, 3, 1}, // bad size
		{0xC0000000u, 8, 0}, // KSEG2
	};
	int n = 0;
	for (const Row &r : rows) {
		if (r.write)
			rt_mem_write(m.get(), r.addr, r.size, 1);
		else
			RT_CHECK_EQ(rt_mem_read(m.get(), r.addr, r.size), 0u);
		++n;
		RT_CHECK_EQ(f.n, n);
		RT_CHECK_EQ(f.last, r.addr);
		RT_CHECK_EQ(f.last_write, r.write);
	}
	uint64_t o[2];
	rt_mem_read128(m.get(), 0x00001008u, o); // 128-bit needs 16-byte alignment
	RT_CHECK_EQ(f.n, n + 1);
	RT_CHECK_EQ(rt_mem_fault_count(m.get()), static_cast<uint64_t>(n + 1));
}

RT_TEST(pages_and_regions) {
	MemPtr m = make();
	uint32_t size = 0;
	uint8_t *ram = rt_mem_region(m.get(), RT_MEM_RAM, &size);
	RT_CHECK_EQ(size, RT_MEM_RAM_SIZE);
	RT_CHECK(rt_mem_page(m.get(), 0x80101234u) == ram + 0x101000u);
	RT_CHECK(rt_mem_page(m.get(), 0x20101234u) == ram + 0x101000u);
	uint8_t *spr = rt_mem_region(m.get(), RT_MEM_SPR, &size);
	RT_CHECK_EQ(size, RT_MEM_SPR_SIZE);
	RT_CHECK(rt_mem_page(m.get(), 0x70002010u) == spr + 0x2000u);
	RT_CHECK(rt_mem_page(m.get(), 0x10008000u) == nullptr);
	RT_CHECK(rt_mem_page(m.get(), 0x11004000u) == nullptr);
	RT_CHECK(rt_mem_page(m.get(), 0x1FC00000u) == nullptr);
	uint8_t *vu1 = rt_mem_region(m.get(), RT_MEM_VU1_DATA, &size);
	RT_CHECK_EQ(size, RT_MEM_VU1_SIZE);
	rt_mem_write(m.get(), 0x1100C010u, 4, 0xCAFEu);
	RT_CHECK_EQ(vu1[0x10], 0xFEu);
	rt_mem_reset(m.get());
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x1100C010u, 4), 0u);
}

RT_TEST(dma_addressing) {
	MemPtr m = make();
	uint32_t n;
	uint8_t *ram = rt_mem_region(m.get(), RT_MEM_RAM, &n);
	uint8_t *spr = rt_mem_region(m.get(), RT_MEM_SPR, &n);
	uint8_t *vu0 = rt_mem_region(m.get(), RT_MEM_VU0_DATA, &n);
	uint8_t *vu1 = rt_mem_region(m.get(), RT_MEM_VU1_DATA, &n);
	struct Row {
		uint32_t addr;
		uint8_t *want;
		uint32_t contig;
	};
	const Row rows[] = {
		{0x00100000u, ram + 0x100000u, RT_MEM_RAM_SIZE - 0x100000u},
		{0x0010000Fu, ram + 0x100000u, RT_MEM_RAM_SIZE - 0x100000u}, // low bits ignored
		{0x20100000u, ram + 0x100000u, RT_MEM_RAM_SIZE - 0x100000u}, // & 0x1FFFFFF0
		{0x80000100u, spr + 0x100u, RT_MEM_SPR_SIZE - 0x100u},       // bit 31 = SPR
		{0x80007FF0u, spr + 0x3FF0u, 16u},                           // wraps at 16 KiB
		{0x11004010u, vu0 + 0x10u, RT_MEM_VU0_SIZE - 0x10u},
		{0x11005010u, vu0 + 0x10u, RT_MEM_VU0_SIZE - 0x10u},         // VU0 data mirror
		{0x1100C100u, vu1 + 0x100u, RT_MEM_VU1_SIZE - 0x100u},
		{0x02000000u, nullptr, 0},
		{0x10008000u, nullptr, 0},
	};
	for (const Row &r : rows) {
		uint32_t contig = 0xFFFFFFFFu;
		RT_CHECK(rt_mem_dma_span(m.get(), r.addr, &contig) == r.want);
		RT_CHECK_EQ(contig, r.contig);
	}
}

// Main RAM in the caller's block, and the copies with and without main RAM.
RT_TEST(ram_on_and_copies_except_ram) {
	std::vector<uint8_t> block(RT_MEM_RAM_SIZE, 0xAB);
	MemPtr m(rt_mem_create_on(block.data()));
	RT_CHECK(m != nullptr);
	if (!m) return;
	RT_CHECK_EQ(block[123], 0u);  // zeroed
	uint32_t n = 0;
	RT_CHECK(rt_mem_region(m.get(), RT_MEM_RAM, &n) == block.data());
	RT_CHECK(rt_mem_page(m.get(), 0x80001000u) == block.data() + 0x1000);
	rt_mem_write(m.get(), 0x00100000u, 4, 0x11223344u);
	rt_mem_write(m.get(), RT_MEM_SPR_BASE + 0x20, 4, 0x55667788u);
	rt_mem_write(m.get(), RT_MEM_VU1_DATA_BASE + 0x40, 4, 0x99aabbccu);
	MemPtr full(rt_mem_clone(m.get()));
	MemPtr small(rt_mem_clone_except_ram(m.get()));
	RT_CHECK(full && small);
	if (!full || !small) return;
	RT_CHECK(rt_mem_region(full.get(), RT_MEM_RAM, &n) != block.data());
	RT_CHECK_EQ(rt_mem_read(full.get(), 0x00100000u, 4), 0x11223344u);
	RT_CHECK_EQ(rt_mem_read(small.get(), 0x00100000u, 4), 0u);  // RAM left out
	RT_CHECK_EQ(rt_mem_read(small.get(), RT_MEM_SPR_BASE + 0x20, 4), 0x55667788u);
	RT_CHECK_EQ(rt_mem_read(small.get(), RT_MEM_VU1_DATA_BASE + 0x40, 4), 0x99aabbccu);
	// Changed after the copies; back with the assignment without RAM: RAM keeps the change.
	rt_mem_write(m.get(), 0x00100000u, 4, 1u);
	rt_mem_write(m.get(), RT_MEM_SPR_BASE + 0x20, 4, 2u);
	rt_mem_write(m.get(), RT_MEM_VU1_DATA_BASE + 0x40, 4, 3u);
	rt_mem_assign_except_ram(m.get(), small.get());
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x00100000u, 4), 1u);
	RT_CHECK_EQ(rt_mem_read(m.get(), RT_MEM_SPR_BASE + 0x20, 4), 0x55667788u);
	RT_CHECK_EQ(rt_mem_read(m.get(), RT_MEM_VU1_DATA_BASE + 0x40, 4), 0x99aabbccu);
	RT_CHECK(rt_mem_region(m.get(), RT_MEM_RAM, &n) == block.data());  // still the caller's block
	rt_mem_assign(m.get(), full.get());
	RT_CHECK_EQ(rt_mem_read(m.get(), 0x00100000u, 4), 0x11223344u);
	RT_CHECK_EQ(block[0x100000], 0x44u);
	m.reset();
	RT_CHECK_EQ(block[0x100000], 0x44u);  // the caller's block outlives the RtMem
}

RT_TEST_MAIN()
