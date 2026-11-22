// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_mem: the EE physical memory map (rt_mem.h).
// Written from the address map as documented in public sources (the EE memory map summarised
// in ARMSX2's pcsx2/Memory.cpp:5-22 and :570-603, the DMA addressing of pcsx2/Dmac.cpp:149-170);
// no code is taken from them.

#include "rt_snap.hpp"
#include "rt_mem.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace {

constexpr uint32_t kIoSlots = RT_MEM_IO_SIZE / RT_MEM_IO_GRAIN;         // 4096
constexpr uint32_t kGsSlots = RT_MEM_GSPRIV_SIZE / RT_MEM_IO_GRAIN;     // 512
constexpr uint8_t kNoHandler = 0xFF;

struct Handler {
	RtMmioOps ops;
	void *user;
};

bool valid_size(uint32_t size) { return size == 1 || size == 2 || size == 4 || size == 8; }

uint64_t load(const uint8_t *p, uint32_t size) {
	uint64_t v = 0;
	std::memcpy(&v, p, size); // little-endian host
	return v;
}

void store(uint8_t *p, uint32_t size, uint64_t v) { std::memcpy(p, &v, size); }

} // namespace

struct RtMem {
	// Main RAM: our own zeroed block, or the caller's (rt_mem_create_on: the snapshot ring's
	// tracked memory).
	uint8_t *ram = nullptr;
	bool own_ram = true;
	alignas(64) std::array<uint8_t, RT_MEM_SPR_SIZE> spr;
	alignas(16) std::array<uint8_t, RT_MEM_VU0_SIZE> vu0_code;
	alignas(16) std::array<uint8_t, RT_MEM_VU0_SIZE> vu0_data;
	alignas(16) std::array<uint8_t, RT_MEM_VU1_SIZE> vu1_code;
	alignas(16) std::array<uint8_t, RT_MEM_VU1_SIZE> vu1_data;
	// Latches for slots no handler claims (games poll registers they wrote).
	alignas(16) std::array<uint8_t, RT_MEM_IO_SIZE> io_latch;
	alignas(16) std::array<uint8_t, RT_MEM_GSPRIV_SIZE> gs_latch;
	std::array<uint8_t, kIoSlots> io_slot;
	std::array<uint8_t, kGsSlots> gs_slot;
	std::vector<Handler> handlers;
	RtMemFaultFn fault = nullptr;
	void *fault_user = nullptr;
	uint64_t unclaimed = 0;
	uint64_t faults = 0;

	explicit RtMem(uint8_t *ext) : ram(ext ? ext : alloc_ram()), own_ram(ext == nullptr) {
		reset();
		io_slot.fill(kNoHandler);
		gs_slot.fill(kNoHandler);
	}
	// A copy owns its RAM; with_ram false leaves it zero (the snapshot ring keeps RAM by pages).
	RtMem(const RtMem &o, bool with_ram) : ram(alloc_ram()), own_ram(true) {
		copy_except_ram(o);
		if (ram && with_ram) std::memcpy(ram, o.ram, RT_MEM_RAM_SIZE);
	}
	RtMem(const RtMem &) = delete;
	RtMem &operator=(const RtMem &o) {
		if (this != &o) {
			copy_except_ram(o);
			std::memcpy(ram, o.ram, RT_MEM_RAM_SIZE);
		}
		return *this;
	}
	~RtMem() {
		if (own_ram) std::free(ram);
	}
	// calloc: large blocks come as untouched zero pages.
	static uint8_t *alloc_ram() { return static_cast<uint8_t *>(std::calloc(1, RT_MEM_RAM_SIZE)); }

	void copy_except_ram(const RtMem &o) {
		spr = o.spr;
		vu0_code = o.vu0_code;
		vu0_data = o.vu0_data;
		vu1_code = o.vu1_code;
		vu1_data = o.vu1_data;
		io_latch = o.io_latch;
		gs_latch = o.gs_latch;
		io_slot = o.io_slot;
		gs_slot = o.gs_slot;
		handlers = o.handlers;
		fault = o.fault;
		fault_user = o.fault_user;
		unclaimed = o.unclaimed;
		faults = o.faults;
	}

	void reset() {
		std::memset(ram, 0, RT_MEM_RAM_SIZE); spr.fill(0);
		vu0_code.fill(0); vu0_data.fill(0); vu1_code.fill(0); vu1_data.fill(0);
		io_latch.fill(0); gs_latch.fill(0);
		unclaimed = faults = 0;
	}

	void on_fault(uint32_t vaddr, uint32_t size, int is_write) {
		++faults;
		if (fault) fault(fault_user, vaddr, size, is_write);
	}

	// Host pointer of a plain-memory target, or nullptr for IO/GS/unmapped.
	uint8_t *plain(const RtMemTarget &t) {
		switch (t.region) {
		case RT_MEM_RAM: return ram + t.offset;
		case RT_MEM_SPR: return spr.data() + t.offset;
		case RT_MEM_VU0_CODE: return vu0_code.data() + t.offset;
		case RT_MEM_VU0_DATA: return vu0_data.data() + t.offset;
		case RT_MEM_VU1_CODE: return vu1_code.data() + t.offset;
		case RT_MEM_VU1_DATA: return vu1_data.data() + t.offset;
		default: return nullptr;
		}
	}

	// The handler of an IO/GS physical address, or nullptr (then *latch is the latch byte).
	const Handler *mmio(const RtMemTarget &t, uint8_t **latch) {
		uint8_t idx;
		if (t.region == RT_MEM_IO) {
			uint32_t off = t.offset - RT_MEM_IO_BASE;
			idx = io_slot[off / RT_MEM_IO_GRAIN];
			*latch = io_latch.data() + off;
		} else {
			uint32_t off = t.offset - RT_MEM_GSPRIV_BASE;
			idx = gs_slot[off / RT_MEM_IO_GRAIN];
			*latch = gs_latch.data() + off;
		}
		if (idx == kNoHandler) {
			++unclaimed;
			return nullptr;
		}
		return &handlers[idx];
	}
};

extern "C" {

namespace {
RtMem *checked(RtMem *m) {
	if (m && !m->ram) {
		delete m;
		return nullptr;
	}
	return m;
}
} // namespace

RtMem *rt_mem_create(void) { return checked(new (std::nothrow) RtMem(nullptr)); }

RtMem *rt_mem_create_on(uint8_t *ram) { return ram ? new (std::nothrow) RtMem(ram) : nullptr; }

void rt_mem_destroy(RtMem *m) { delete m; }

RtMem *rt_mem_clone(const RtMem *m) { return checked(new (std::nothrow) RtMem(*m, true)); }

RtMem *rt_mem_clone_except_ram(const RtMem *m) { return checked(new (std::nothrow) RtMem(*m, false)); }

void rt_mem_assign(RtMem *to, const RtMem *from) { *to = *from; }

void rt_mem_assign_except_ram(RtMem *to, const RtMem *from) {
	if (to != from) to->copy_except_ram(*from);
}

void rt_mem_reset(RtMem *m) { m->reset(); }

RtMemTarget rt_mem_translate(uint32_t v) {
	RtMemTarget t{RT_MEM_UNMAPPED, 0};
	uint32_t p;
	const uint32_t seg = v >> 29;
	if (seg == 4 || seg == 5) {
		p = v & 0x1FFFFFFFu; // KSEG0, KSEG1: unmapped segments onto physical memory
	} else if (v >= RT_MEM_SPR_BASE && v < RT_MEM_SPR_BASE + RT_MEM_SPR_SIZE) {
		t.region = RT_MEM_SPR;
		t.offset = v - RT_MEM_SPR_BASE;
		return t;
	} else if ((v >> 28) == 2 || (v >> 28) == 3) {
		// The kernel's TLB mirrors of RAM: uncached (0x2...) and uncached accelerated (0x3...).
		uint32_t off = v & 0x0FFFFFFFu;
		if (off < RT_MEM_RAM_SIZE) {
			t.region = RT_MEM_RAM;
			t.offset = off;
		}
		return t;
	} else if (v < 0x20000000u) {
		p = v; // kuseg below 512 MiB: the kernel maps it 1:1
	} else {
		return t;
	}
	if (p < RT_MEM_RAM_SIZE) {
		t.region = RT_MEM_RAM;
		t.offset = p;
	} else if (p >= RT_MEM_IO_BASE && p < RT_MEM_IO_BASE + RT_MEM_IO_SIZE) {
		t.region = RT_MEM_IO;
		t.offset = p;
	} else if (p >= RT_MEM_GSPRIV_BASE && p < RT_MEM_GSPRIV_BASE + RT_MEM_GSPRIV_SIZE) {
		t.region = RT_MEM_GSPRIV;
		t.offset = p;
	} else if (p >= RT_MEM_VU0_CODE_BASE && p < RT_MEM_VU0_DATA_BASE) {
		t.region = RT_MEM_VU0_CODE;
		t.offset = p & (RT_MEM_VU0_SIZE - 1);
	} else if (p >= RT_MEM_VU0_DATA_BASE && p < RT_MEM_VU1_CODE_BASE) {
		t.region = RT_MEM_VU0_DATA;
		t.offset = p & (RT_MEM_VU0_SIZE - 1);
	} else if (p >= RT_MEM_VU1_CODE_BASE && p < RT_MEM_VU1_DATA_BASE) {
		t.region = RT_MEM_VU1_CODE;
		t.offset = p & (RT_MEM_VU1_SIZE - 1);
	} else if (p >= RT_MEM_VU1_DATA_BASE && p < RT_MEM_VU1_DATA_BASE + RT_MEM_VU1_SIZE) {
		t.region = RT_MEM_VU1_DATA;
		t.offset = p & (RT_MEM_VU1_SIZE - 1);
	}
	return t;
}

int rt_mem_map_io(RtMem *m, uint32_t paddr, uint32_t size, const RtMmioOps *ops, void *user) {
	if (!ops || !ops->read || !ops->write || size == 0) return -1;
	if ((paddr % RT_MEM_IO_GRAIN) != 0 || (size % RT_MEM_IO_GRAIN) != 0) return -1;
	if (m->handlers.size() >= kNoHandler - 1) return -1;
	uint8_t *slots;
	uint32_t first;
	if (paddr >= RT_MEM_IO_BASE && size <= RT_MEM_IO_SIZE && paddr - RT_MEM_IO_BASE <= RT_MEM_IO_SIZE - size) {
		slots = m->io_slot.data();
		first = (paddr - RT_MEM_IO_BASE) / RT_MEM_IO_GRAIN;
	} else if (paddr >= RT_MEM_GSPRIV_BASE && size <= RT_MEM_GSPRIV_SIZE &&
	           paddr - RT_MEM_GSPRIV_BASE <= RT_MEM_GSPRIV_SIZE - size) {
		slots = m->gs_slot.data();
		first = (paddr - RT_MEM_GSPRIV_BASE) / RT_MEM_IO_GRAIN;
	} else {
		return -1;
	}
	const uint32_t n = size / RT_MEM_IO_GRAIN;
	for (uint32_t i = 0; i < n; ++i)
		if (slots[first + i] != kNoHandler) return -1;
	const auto idx = static_cast<uint8_t>(m->handlers.size());
	m->handlers.push_back(Handler{*ops, user});
	for (uint32_t i = 0; i < n; ++i) slots[first + i] = idx;
	return 0;
}

void rt_mem_set_fault(RtMem *m, RtMemFaultFn fn, void *user) {
	m->fault = fn;
	m->fault_user = user;
}

uint64_t rt_mem_read(RtMem *m, uint32_t vaddr, uint32_t size) {
	if (!valid_size(size) || (vaddr & (size - 1)) != 0) {
		m->on_fault(vaddr, size, 0);
		return 0;
	}
	const RtMemTarget t = rt_mem_translate(vaddr);
	if (uint8_t *p = m->plain(t)) return load(p, size);
	if (t.region == RT_MEM_IO || t.region == RT_MEM_GSPRIV) {
		uint8_t *latch;
		if (const Handler *h = m->mmio(t, &latch)) return h->ops.read(h->user, t.offset, size);
		return load(latch, size);
	}
	m->on_fault(vaddr, size, 0);
	return 0;
}

void rt_mem_write(RtMem *m, uint32_t vaddr, uint32_t size, uint64_t value) {
	if (!valid_size(size) || (vaddr & (size - 1)) != 0) {
		m->on_fault(vaddr, size, 1);
		return;
	}
	const RtMemTarget t = rt_mem_translate(vaddr);
	if (uint8_t *p = m->plain(t)) {
		store(p, size, value);
		return;
	}
	if (t.region == RT_MEM_IO || t.region == RT_MEM_GSPRIV) {
		uint8_t *latch;
		if (const Handler *h = m->mmio(t, &latch))
			h->ops.write(h->user, t.offset, size, value);
		else
			store(latch, size, value);
		return;
	}
	m->on_fault(vaddr, size, 1);
}

void rt_mem_read128(RtMem *m, uint32_t vaddr, uint64_t out[2]) {
	out[0] = out[1] = 0;
	if ((vaddr & 15u) != 0) {
		m->on_fault(vaddr, 16, 0);
		return;
	}
	const RtMemTarget t = rt_mem_translate(vaddr);
	if (uint8_t *p = m->plain(t)) {
		std::memcpy(out, p, 16);
		return;
	}
	if (t.region == RT_MEM_IO || t.region == RT_MEM_GSPRIV) {
		uint8_t *latch;
		if (const Handler *h = m->mmio(t, &latch)) {
			if (h->ops.read128) {
				h->ops.read128(h->user, t.offset, out);
			} else {
				out[0] = h->ops.read(h->user, t.offset, 8);
				out[1] = h->ops.read(h->user, t.offset + 8, 8);
			}
		} else {
			std::memcpy(out, latch, 16);
		}
		return;
	}
	m->on_fault(vaddr, 16, 0);
}

void rt_mem_write128(RtMem *m, uint32_t vaddr, const uint64_t value[2]) {
	if ((vaddr & 15u) != 0) {
		m->on_fault(vaddr, 16, 1);
		return;
	}
	const RtMemTarget t = rt_mem_translate(vaddr);
	if (uint8_t *p = m->plain(t)) {
		std::memcpy(p, value, 16);
		return;
	}
	if (t.region == RT_MEM_IO || t.region == RT_MEM_GSPRIV) {
		uint8_t *latch;
		if (const Handler *h = m->mmio(t, &latch)) {
			if (h->ops.write128) {
				h->ops.write128(h->user, t.offset, value);
			} else {
				h->ops.write(h->user, t.offset, 8, value[0]);
				h->ops.write(h->user, t.offset + 8, 8, value[1]);
			}
		} else {
			std::memcpy(latch, value, 16);
		}
		return;
	}
	m->on_fault(vaddr, 16, 1);
}

uint8_t *rt_mem_page(RtMem *m, uint32_t vaddr) {
	const RtMemTarget t = rt_mem_translate(vaddr & ~(RT_MEM_PAGE_SIZE - 1));
	if (t.region == RT_MEM_RAM) return m->ram + t.offset;
	if (t.region == RT_MEM_SPR) return m->spr.data() + t.offset;
	return nullptr;
}

uint8_t *rt_mem_region(RtMem *m, RtMemRegion region, uint32_t *size) {
	uint8_t *p = nullptr;
	uint32_t n = 0;
	switch (region) {
	case RT_MEM_RAM: p = m->ram; n = RT_MEM_RAM_SIZE; break;
	case RT_MEM_SPR: p = m->spr.data(); n = RT_MEM_SPR_SIZE; break;
	case RT_MEM_VU0_CODE: p = m->vu0_code.data(); n = RT_MEM_VU0_SIZE; break;
	case RT_MEM_VU0_DATA: p = m->vu0_data.data(); n = RT_MEM_VU0_SIZE; break;
	case RT_MEM_VU1_CODE: p = m->vu1_code.data(); n = RT_MEM_VU1_SIZE; break;
	case RT_MEM_VU1_DATA: p = m->vu1_data.data(); n = RT_MEM_VU1_SIZE; break;
	default: break;
	}
	if (size) *size = n;
	return p;
}

uint8_t *rt_mem_dma_span(RtMem *m, uint32_t a, uint32_t *contig) {
	uint32_t off;
	uint8_t *p = nullptr;
	uint32_t n = 0;
	if (a & 0x80000000u) {
		off = a & 0x3FF0u;
		p = m->spr.data() + off;
		n = RT_MEM_SPR_SIZE - off;
	} else {
		a &= 0x1FFFFFF0u;
		if (a < RT_MEM_RAM_SIZE) {
			p = m->ram + a;
			n = RT_MEM_RAM_SIZE - a;
		} else if (a >= RT_MEM_VU0_DATA_BASE && a < RT_MEM_VU1_CODE_BASE) {
			off = a & (RT_MEM_VU0_SIZE - 1);
			p = m->vu0_data.data() + off;
			n = RT_MEM_VU0_SIZE - off;
		} else if (a >= RT_MEM_VU1_DATA_BASE && a < RT_MEM_VU1_DATA_BASE + RT_MEM_VU1_SIZE) {
			off = a & (RT_MEM_VU1_SIZE - 1);
			p = m->vu1_data.data() + off;
			n = RT_MEM_VU1_SIZE - off;
		}
	}
	if (contig) *contig = n;
	return p;
}

uint64_t rt_mem_unclaimed_count(const RtMem *m) { return m->unclaimed; }
uint64_t rt_mem_fault_count(const RtMem *m) { return m->faults; }

} // extern "C"

// The state as bytes (outside the C linkage: a C++ archive).
void rt_mem_snap(RtMem *m, rt::snap::Archive &a) {
	a.tag("MEM0");
	a.raw(m->ram, RT_MEM_RAM_SIZE); // as the std::array of 32 MiB it was (the same bytes)
	rt::snap::fields(a, m->spr, m->vu0_code, m->vu0_data, m->vu1_code, m->vu1_data, m->io_latch, m->gs_latch,
	                 m->unclaimed, m->faults);
	// The handler slots are the live object's (attached at the host's set-up): the same table.
	a.same(uint64_t(m->handlers.size()), "the memory's handler table");
}
