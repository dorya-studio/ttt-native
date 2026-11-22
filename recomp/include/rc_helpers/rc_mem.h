/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_mem.h -- guest memory access for generated code.
 *
 * Fast path: c->vtab_r / c->vtab_w map each 4 KiB guest page to host memory. A NULL entry takes
 * the host's slow path (RcHostApi.mem_read / mem_write), which handles MMIO, unmapped addresses
 * and stores into pages of translated code. Host and guest are both little-endian.
 *
 * Every access made here is naturally aligned, so none crosses a page end:
 * - The generated code tests the alignment of LH/LHU/LW/LWU/LD/SH/SW/SD/LWC1/SWC1 first and
 *   stops with RC_FATAL_ADDRESS when it fails. The console raises an address error there; the
 *   ARMSX2 interpreter cancels the instruction instead (pcsx2/R5900OpcodeImpl.cpp:516-523,
 *   FPU.cpp:1275, 1282). Both skip the access (a documented difference).
 * - LQ/SQ align down to 16 bytes (R5900OpcodeImpl.cpp:756-763, :881-888).
 * - LWL/LWR/LDL/LDR/SWL/SWR/SDL/SDR read the aligned word or doubleword and merge
 *   (:636-754, :797-879).
 *
 * pend is the cost (1/8 cycles) not yet charged to c->budget: the instructions run since the
 * last charge point, the accessing one included. The generated code passes
 * it as a constant. Only the slow path uses it, charging it around the host call, so every host
 * call sees an exact budget while the fast path costs nothing extra.
 */
#ifndef RC_MEM_H
#define RC_MEM_H

#include "rc_base.h"

typedef uint16_t rc_una16 __attribute__((aligned(1), may_alias));
typedef uint32_t rc_una32 __attribute__((aligned(1), may_alias));
typedef uint64_t rc_una64 __attribute__((aligned(1), may_alias));

#define RC_PAGE_SHIFT 12u
#define RC_PAGE_MASK 0xFFFu

/* ---- slow paths: the budget is exact inside the host call ------------------------------- */

RC_INLINE uint64_t rc_slow_read(RcEe *c, uint32_t a, uint32_t size, uint32_t pend)
{
	c->budget -= (int64_t)pend;
	const uint64_t v = c->api->mem_read(c, a, size);
	c->budget += (int64_t)pend;
	return v;
}

RC_INLINE void rc_slow_write(RcEe *c, uint32_t a, uint32_t size, uint64_t v, uint32_t pend)
{
	c->budget -= (int64_t)pend;
	c->api->mem_write(c, a, size, v);
	c->budget += (int64_t)pend;
}

/* ---- raw accesses: a is naturally aligned (2, 4, 8 or 16) -------------------------------- */

RC_INLINE uint32_t rc_read8(RcEe *c, uint32_t a, uint32_t pend)
{
	uint8_t *p = c->vtab_r[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0))
		return p[a & RC_PAGE_MASK];
	return (uint32_t)rc_slow_read(c, a, 1, pend);
}

RC_INLINE uint32_t rc_read16(RcEe *c, uint32_t a, uint32_t pend)
{
	uint8_t *p = c->vtab_r[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0))
		return *(const rc_una16 *)(p + (a & RC_PAGE_MASK));
	return (uint32_t)rc_slow_read(c, a, 2, pend);
}

RC_INLINE uint32_t rc_read32(RcEe *c, uint32_t a, uint32_t pend)
{
	uint8_t *p = c->vtab_r[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0))
		return *(const rc_una32 *)(p + (a & RC_PAGE_MASK));
	return (uint32_t)rc_slow_read(c, a, 4, pend);
}

RC_INLINE uint64_t rc_read64(RcEe *c, uint32_t a, uint32_t pend)
{
	uint8_t *p = c->vtab_r[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0))
		return *(const rc_una64 *)(p + (a & RC_PAGE_MASK));
	return rc_slow_read(c, a, 8, pend);
}

RC_INLINE void rc_read128(RcEe *c, uint32_t a, rc_u128 *out, uint32_t pend)
{
	uint8_t *p = c->vtab_r[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		out->lo = *(const rc_una64 *)(p + (a & RC_PAGE_MASK));
		out->hi = *(const rc_una64 *)(p + (a & RC_PAGE_MASK) + 8u);
		return;
	}
	c->budget -= (int64_t)pend;
	c->api->mem_read128(c, a, out);
	c->budget += (int64_t)pend;
}

RC_INLINE void rc_write8(RcEe *c, uint32_t a, uint32_t v, uint32_t pend)
{
	uint8_t *p = c->vtab_w[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		p[a & RC_PAGE_MASK] = (uint8_t)v;
		return;
	}
	rc_slow_write(c, a, 1, (uint8_t)v, pend);
}

RC_INLINE void rc_write16(RcEe *c, uint32_t a, uint32_t v, uint32_t pend)
{
	uint8_t *p = c->vtab_w[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		*(rc_una16 *)(p + (a & RC_PAGE_MASK)) = (uint16_t)v;
		return;
	}
	rc_slow_write(c, a, 2, (uint16_t)v, pend);
}

RC_INLINE void rc_write32(RcEe *c, uint32_t a, uint32_t v, uint32_t pend)
{
	uint8_t *p = c->vtab_w[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		*(rc_una32 *)(p + (a & RC_PAGE_MASK)) = v;
		return;
	}
	rc_slow_write(c, a, 4, v, pend);
}

RC_INLINE void rc_write64(RcEe *c, uint32_t a, uint64_t v, uint32_t pend)
{
	uint8_t *p = c->vtab_w[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		*(rc_una64 *)(p + (a & RC_PAGE_MASK)) = v;
		return;
	}
	rc_slow_write(c, a, 8, v, pend);
}

RC_INLINE void rc_write128(RcEe *c, uint32_t a, const rc_u128 *v, uint32_t pend)
{
	uint8_t *p = c->vtab_w[a >> RC_PAGE_SHIFT];
	if (RC_LIKELY(p != 0)) {
		*(rc_una64 *)(p + (a & RC_PAGE_MASK)) = v->lo;
		*(rc_una64 *)(p + (a & RC_PAGE_MASK) + 8u) = v->hi;
		return;
	}
	c->budget -= (int64_t)pend;
	c->api->mem_write128(c, a, v);
	c->budget += (int64_t)pend;
}

/* ---- loads: return the new low 64 bits of rt (a aligned as the generated code checked) ---- */

RC_INLINE uint64_t rc_lb(RcEe *c, uint32_t a, uint32_t pend) { return rc_sx8(rc_read8(c, a, pend)); }
RC_INLINE uint64_t rc_lbu(RcEe *c, uint32_t a, uint32_t pend) { return rc_read8(c, a, pend); }
RC_INLINE uint64_t rc_lh(RcEe *c, uint32_t a, uint32_t pend) { return rc_sx16(rc_read16(c, a, pend)); }
RC_INLINE uint64_t rc_lhu(RcEe *c, uint32_t a, uint32_t pend) { return rc_read16(c, a, pend); }
RC_INLINE uint64_t rc_lw(RcEe *c, uint32_t a, uint32_t pend) { return rc_sx32(rc_read32(c, a, pend)); }
RC_INLINE uint64_t rc_lwu(RcEe *c, uint32_t a, uint32_t pend) { return rc_read32(c, a, pend); }
RC_INLINE uint64_t rc_ld(RcEe *c, uint32_t a, uint32_t pend) { return rc_read64(c, a, pend); }

/* LWL: merge the aligned word into the high bytes of rt; the result is sign-extended. */
RC_INLINE uint64_t rc_lwl(RcEe *c, uint32_t a, uint64_t old, uint32_t pend)
{
	static const uint32_t mask[4] = {0x00FFFFFFu, 0x0000FFFFu, 0x000000FFu, 0x00000000u};
	static const uint32_t shift[4] = {24u, 16u, 8u, 0u};
	const uint32_t k = a & 3u;
	const uint32_t mem = rc_read32(c, a & ~3u, pend);
	return rc_sx32(((uint32_t)old & mask[k]) | (mem << shift[k]));
}

/* LWR: merge into the low bytes; only offset 0 sign-extends, otherwise bits 32-63 stay. */
RC_INLINE uint64_t rc_lwr(RcEe *c, uint32_t a, uint64_t old, uint32_t pend)
{
	static const uint32_t mask[4] = {0x00000000u, 0xFF000000u, 0xFFFF0000u, 0xFFFFFF00u};
	static const uint32_t shift[4] = {0u, 8u, 16u, 24u};
	const uint32_t k = a & 3u;
	const uint32_t mem = rc_read32(c, a & ~3u, pend);
	const uint32_t w = ((uint32_t)old & mask[k]) | (mem >> shift[k]);
	if (k == 0u)
		return rc_sx32(w);
	return (old & 0xFFFFFFFF00000000ull) | w;
}

RC_INLINE uint64_t rc_ldl(RcEe *c, uint32_t a, uint64_t old, uint32_t pend)
{
	static const uint64_t mask[8] = {
		0x00FFFFFFFFFFFFFFull, 0x0000FFFFFFFFFFFFull, 0x000000FFFFFFFFFFull, 0x00000000FFFFFFFFull,
		0x0000000000FFFFFFull, 0x000000000000FFFFull, 0x00000000000000FFull, 0x0000000000000000ull};
	static const uint32_t shift[8] = {56u, 48u, 40u, 32u, 24u, 16u, 8u, 0u};
	const uint32_t k = a & 7u;
	const uint64_t mem = rc_read64(c, a & ~7u, pend);
	return (old & mask[k]) | (mem << shift[k]);
}

RC_INLINE uint64_t rc_ldr(RcEe *c, uint32_t a, uint64_t old, uint32_t pend)
{
	static const uint64_t mask[8] = {
		0x0000000000000000ull, 0xFF00000000000000ull, 0xFFFF000000000000ull, 0xFFFFFF0000000000ull,
		0xFFFFFFFF00000000ull, 0xFFFFFFFFFF000000ull, 0xFFFFFFFFFFFF0000ull, 0xFFFFFFFFFFFFFF00ull};
	static const uint32_t shift[8] = {0u, 8u, 16u, 24u, 32u, 40u, 48u, 56u};
	const uint32_t k = a & 7u;
	const uint64_t mem = rc_read64(c, a & ~7u, pend);
	return (old & mask[k]) | (mem >> shift[k]);
}

/* LQ: the whole 128-bit register. */
RC_INLINE void rc_lq(RcEe *c, uint32_t a, rc_u128 *out, uint32_t pend) { rc_read128(c, a & ~15u, out, pend); }

/* ---- stores ---------------------------------------------------------------------------- */

RC_INLINE void rc_sb(RcEe *c, uint32_t a, uint64_t v, uint32_t pend) { rc_write8(c, a, (uint32_t)v, pend); }
RC_INLINE void rc_sh(RcEe *c, uint32_t a, uint64_t v, uint32_t pend) { rc_write16(c, a, (uint32_t)v, pend); }
RC_INLINE void rc_sw(RcEe *c, uint32_t a, uint64_t v, uint32_t pend) { rc_write32(c, a, (uint32_t)v, pend); }
RC_INLINE void rc_sd(RcEe *c, uint32_t a, uint64_t v, uint32_t pend) { rc_write64(c, a, v, pend); }
RC_INLINE void rc_sq(RcEe *c, uint32_t a, const rc_u128 *v, uint32_t pend) { rc_write128(c, a & ~15u, v, pend); }

RC_INLINE void rc_swl(RcEe *c, uint32_t a, uint64_t v, uint32_t pend)
{
	static const uint32_t mask[4] = {0xFFFFFF00u, 0xFFFF0000u, 0xFF000000u, 0x00000000u};
	static const uint32_t shift[4] = {24u, 16u, 8u, 0u};
	const uint32_t k = a & 3u;
	const uint32_t mem = rc_read32(c, a & ~3u, pend);
	rc_write32(c, a & ~3u, ((uint32_t)v >> shift[k]) | (mem & mask[k]), pend);
}

RC_INLINE void rc_swr(RcEe *c, uint32_t a, uint64_t v, uint32_t pend)
{
	static const uint32_t mask[4] = {0x00000000u, 0x000000FFu, 0x0000FFFFu, 0x00FFFFFFu};
	static const uint32_t shift[4] = {0u, 8u, 16u, 24u};
	const uint32_t k = a & 3u;
	const uint32_t mem = rc_read32(c, a & ~3u, pend);
	rc_write32(c, a & ~3u, ((uint32_t)v << shift[k]) | (mem & mask[k]), pend);
}

RC_INLINE void rc_sdl(RcEe *c, uint32_t a, uint64_t v, uint32_t pend)
{
	static const uint64_t mask[8] = {
		0xFFFFFFFFFFFFFF00ull, 0xFFFFFFFFFFFF0000ull, 0xFFFFFFFFFF000000ull, 0xFFFFFFFF00000000ull,
		0xFFFFFF0000000000ull, 0xFFFF000000000000ull, 0xFF00000000000000ull, 0x0000000000000000ull};
	static const uint32_t shift[8] = {56u, 48u, 40u, 32u, 24u, 16u, 8u, 0u};
	const uint32_t k = a & 7u;
	const uint64_t mem = rc_read64(c, a & ~7u, pend);
	rc_write64(c, a & ~7u, (v >> shift[k]) | (mem & mask[k]), pend);
}

RC_INLINE void rc_sdr(RcEe *c, uint32_t a, uint64_t v, uint32_t pend)
{
	static const uint64_t mask[8] = {
		0x0000000000000000ull, 0x00000000000000FFull, 0x000000000000FFFFull, 0x0000000000FFFFFFull,
		0x00000000FFFFFFFFull, 0x000000FFFFFFFFFFull, 0x0000FFFFFFFFFFFFull, 0x00FFFFFFFFFFFFFFull};
	static const uint32_t shift[8] = {0u, 8u, 16u, 24u, 32u, 40u, 48u, 56u};
	const uint32_t k = a & 7u;
	const uint64_t mem = rc_read64(c, a & ~7u, pend);
	rc_write64(c, a & ~7u, (v << shift[k]) | (mem & mask[k]), pend);
}

#endif /* RC_MEM_H */
