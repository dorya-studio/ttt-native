// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vif glue: the DMAC device for channels 0 and 1, the register and FIFO windows in rt_mem,
// and BasicHost on rt_mem's VU regions and rt_gif.
#include <cstring>

#include "rt_vif/vif.h"

namespace rt::vif {

namespace {

uint32_t dmac_accept(void* user, int ch, const uint8_t* data, uint32_t qwc, uint32_t flags) {
	auto* port = static_cast<DmacPort*>(user);
	if (ch != RT_DMAC_VIF0 && ch != RT_DMAC_VIF1) return 0;
	Vif* v = port->vif[ch];
	return v ? v->accept(data, qwc, (flags & RT_DMAC_XFER_TAG) != 0) : 0;
}

uint32_t base_of(const Vif& v) { return v.unit() ? kVif1Base : kVif0Base; }

uint64_t reg_read(void* user, uint32_t paddr, uint32_t size) {
	const auto* v = static_cast<const Vif*>(user);
	const uint32_t off = paddr - base_of(*v);
	const uint32_t byte = off & 0xf;
	if (byte >= 4) return 0;  // registers are 32 bits wide in a 16-byte slot
	const uint64_t r = uint64_t(v->read32(off & ~0xfu)) >> (8 * byte);
	return size >= 4 ? r : r & ((uint64_t(1) << (8 * size)) - 1);
}

void reg_write(void* user, uint32_t paddr, uint32_t size, uint64_t value) {
	auto* v = static_cast<Vif*>(user);
	const uint32_t off = paddr - base_of(*v);
	const uint32_t byte = off & 0xf;
	if (byte >= 4) return;
	uint32_t val = uint32_t(value);
	if (size < 4) {  // merge a byte or halfword store into the 32-bit register
		const uint32_t mask = ((1u << (8 * size)) - 1) << (8 * byte);
		val = (v->read32(off & ~0xfu) & ~mask) | ((uint32_t(value) << (8 * byte)) & mask);
	}
	v->write32(off & ~0xfu, val);
}

uint64_t fifo_read(void*, uint32_t, uint32_t) { return 0; }  // VIF1 downloads: planned
void fifo_write(void* user, uint32_t paddr, uint32_t size, uint64_t value) {
	if (size != 8) return;  // the FIFO takes 64-bit halves or a 128-bit store
	static_cast<Vif*>(user)->fifo_write64((paddr & 8) != 0, value);
}
void fifo_read128(void*, uint32_t, uint64_t out[2]) { out[0] = out[1] = 0; }
void fifo_write128(void* user, uint32_t, const uint64_t value[2]) {
	static_cast<Vif*>(user)->fifo_write(value);
}

}  // namespace

RtDmacDevice make_dmac_device(DmacPort& port) {
	RtDmacDevice d{};
	d.accept = &dmac_accept;
	d.produce = nullptr;  // VIF1 to memory (STAT.FDR) is planned
	d.user = &port;
	return d;
}

int attach_mmio(RtMem* mem, Vif& vif) {
	static const RtMmioOps reg_ops = {&reg_read, &reg_write, nullptr, nullptr};
	static const RtMmioOps fifo_ops = {&fifo_read, &fifo_write, &fifo_read128, &fifo_write128};
	const int u = vif.unit();
	if (rt_mem_map_io(mem, u ? kVif1Base : kVif0Base, 0x400, &reg_ops, &vif) != 0) return -1;
	if (rt_mem_map_io(mem, u ? kVif1Fifo : kVif0Fifo, 16, &fifo_ops, &vif) != 0) return -1;
	return 0;
}

uint8_t* BasicHost::vu_memory(int unit, VuMem m, uint32_t& size) {
	size = 0;
	if (!mem_) return nullptr;
	const RtMemRegion r = unit ? (m == VuMem::Code ? RT_MEM_VU1_CODE : RT_MEM_VU1_DATA)
	                           : (m == VuMem::Code ? RT_MEM_VU0_CODE : RT_MEM_VU0_DATA);
	return rt_mem_region(mem_, r, &size);
}

size_t BasicHost::gif_path2(const rt::gif::Qword* q, size_t n, bool hl) {
	if (!gif_) return n;
	gif_->push(rt::gif::Path::P2, q, n, hl);
	gif_->run();
	return n;
}

bool BasicHost::gif_busy(uint32_t paths) {
	if (!gif_) return false;
	using rt::gif::Path;
	const Path ps[3] = {Path::P1, Path::P2, Path::P3};
	for (uint32_t k = 0; k < 3; ++k) {
		if (!(paths & (1u << k))) continue;
		if (gif_->pending(ps[k]) != 0 || gif_->active() == ps[k]) return true;
	}
	return false;
}

void BasicHost::mskpath3(bool on) {
	if (!gif_) return;
	gif_->set_mskpath3(on);
	gif_->run();  // releasing the mask lets queued PATH3 data through
}

}  // namespace rt::vif
