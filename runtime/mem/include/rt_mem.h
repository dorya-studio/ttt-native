/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rt_mem.h -- the EE physical memory map of the host runtime. C++20 inside, this C ABI at the
 * edge, in the style of recomp/include/rc_abi.h.
 *
 * What it models:
 *   - 32 MiB of main RAM at physical 0x00000000, seen through kuseg 0x00000000, KSEG0
 *     0x80000000, KSEG1 0xA0000000 and the kernel's uncached (0x20000000) and uncached
 *     accelerated (0x30000000) mirrors;
 *   - the 16 KiB scratchpad at virtual 0x70000000 (no physical address; DMA reaches it through
 *     bit 31 of a DMA address, see rt_mem_dma_span);
 *   - the IO register window 0x10000000-0x1000FFFF and the GS privileged window
 *     0x12000000-0x12001FFF, both dispatched at 16-byte granularity to registered handlers;
 *     an access no handler claims reads back the last value stored there and is counted;
 *   - VU0 code and data (4 KiB each, mirrored four times in their 16 KiB windows at
 *     0x11000000 and 0x11004000) and VU1 code and data (16 KiB each at 0x11008000 and
 *     0x1100C000) as plain memory.
 * Everything else (the BIOS window included: the product reads no BIOS) is unmapped: reads
 * return 0, writes are dropped, and the fault hook is called.
 *
 * The host is little-endian (arm64, x86-64), like the EE. Accesses are naturally aligned, as in
 * rc_abi.h's mem_read/mem_write; a misaligned access is a fault.
 */
#ifndef RT_MEM_H
#define RT_MEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT_MEM_RAM_SIZE      0x02000000u /* 32 MiB */
#define RT_MEM_SPR_BASE      0x70000000u /* virtual only */
#define RT_MEM_SPR_SIZE      0x00004000u /* 16 KiB */
#define RT_MEM_IO_BASE       0x10000000u
#define RT_MEM_IO_SIZE       0x00010000u
#define RT_MEM_GSPRIV_BASE   0x12000000u
#define RT_MEM_GSPRIV_SIZE   0x00002000u
#define RT_MEM_VU0_CODE_BASE 0x11000000u
#define RT_MEM_VU0_DATA_BASE 0x11004000u
#define RT_MEM_VU1_CODE_BASE 0x11008000u
#define RT_MEM_VU1_DATA_BASE 0x1100C000u
#define RT_MEM_VU0_SIZE      0x00001000u /* code and data, each */
#define RT_MEM_VU1_SIZE      0x00004000u /* code and data, each */
#define RT_MEM_IO_GRAIN      16u         /* handler ranges are multiples of this */
#define RT_MEM_PAGE_SIZE     0x1000u

typedef enum RtMemRegion {
	RT_MEM_UNMAPPED = 0,
	RT_MEM_RAM,
	RT_MEM_SPR,
	RT_MEM_IO,
	RT_MEM_GSPRIV,
	RT_MEM_VU0_CODE,
	RT_MEM_VU0_DATA,
	RT_MEM_VU1_CODE,
	RT_MEM_VU1_DATA
} RtMemRegion;

/* Where an EE virtual address lands: region and offset inside it. For RT_MEM_IO and
 * RT_MEM_GSPRIV the offset is the physical address itself (what handlers receive). */
typedef struct RtMemTarget {
	uint32_t region; /* RtMemRegion */
	uint32_t offset;
} RtMemTarget;

/* A register handler. size is 1, 2, 4 or 8; values are zero-extended; paddr is the physical
 * address (0x10000000-based or 0x12000000-based), naturally aligned. read128 and write128 are
 * optional: without them a 128-bit access becomes two 64-bit accesses, low half first. */
typedef struct RtMmioOps {
	uint64_t (*read)(void *user, uint32_t paddr, uint32_t size);
	void (*write)(void *user, uint32_t paddr, uint32_t size, uint64_t value);
	void (*read128)(void *user, uint32_t paddr, uint64_t out[2]);
	void (*write128)(void *user, uint32_t paddr, const uint64_t value[2]);
} RtMmioOps;

/* An access to an unmapped or misaligned address. is_write is 0 or 1. */
typedef void (*RtMemFaultFn)(void *user, uint32_t vaddr, uint32_t size, int is_write);

typedef struct RtMem RtMem;

RtMem *rt_mem_create(void);     /* zeroed memory, no handlers; NULL when out of memory */
void rt_mem_destroy(RtMem *m);
/* The in-process machine snapshot (rt::host::Host::save_state): a copy of the whole state (the
   handlers, devices and hooks too: for the same process only) and its assignment back. */
RtMem *rt_mem_clone(const RtMem *m);
void rt_mem_assign(RtMem *to, const RtMem *from);
void rt_mem_reset(RtMem *m);    /* zero every memory and latch; handlers stay registered */
/* The incremental snapshot ring (rt_host's PageRing): main RAM in the caller's block of
   RT_MEM_RAM_SIZE bytes (zeroed here; it must outlive the RtMem: tracked memory, rt_os
   WriteTrack), and a copy and an assignment of everything but main RAM (a clone's RAM is zero). */
RtMem *rt_mem_create_on(uint8_t *ram);
RtMem *rt_mem_clone_except_ram(const RtMem *m);
void rt_mem_assign_except_ram(RtMem *to, const RtMem *from);

RtMemTarget rt_mem_translate(uint32_t vaddr);

/* Registers ops for [paddr, paddr + size) inside the IO or the GS privileged window. paddr and
 * size must be multiples of RT_MEM_IO_GRAIN and the range must not overlap one already
 * registered. Returns 0, or -1 when the range is refused. At most 254 ranges. */
int rt_mem_map_io(RtMem *m, uint32_t paddr, uint32_t size, const RtMmioOps *ops, void *user);
void rt_mem_set_fault(RtMem *m, RtMemFaultFn fn, void *user);

uint64_t rt_mem_read(RtMem *m, uint32_t vaddr, uint32_t size);
void rt_mem_write(RtMem *m, uint32_t vaddr, uint32_t size, uint64_t value);
void rt_mem_read128(RtMem *m, uint32_t vaddr, uint64_t out[2]);          /* 16-aligned */
void rt_mem_write128(RtMem *m, uint32_t vaddr, const uint64_t value[2]); /* 16-aligned */

/* The host pointer of the 4 KiB page holding vaddr when that page is plain RAM or scratchpad
 * (generated code's vtab fast path), else NULL (IO, VU, unmapped: the slow path). */
uint8_t *rt_mem_page(RtMem *m, uint32_t vaddr);

/* The backing store of a memory region (RAM, SPR, VU0/VU1 code/data) and its size. */
uint8_t *rt_mem_region(RtMem *m, RtMemRegion region, uint32_t *size);

/* DMA addressing (physical, quadword-aligned): bit 31 set selects the scratchpad (offset
 * addr & 0x3FF0); otherwise addr & 0x1FFFFFF0 selects RAM below 32 MiB, VU0 data
 * (0x11004000-0x11007FFF, 4 KiB mirrored) or VU1 data (0x1100C000-0x1100FFFF). Returns the
 * host pointer and, in *contig, the bytes that stay contiguous from there (to the end of the
 * region; the scratchpad wraps at 16 KiB). NULL = bus error. */
uint8_t *rt_mem_dma_span(RtMem *m, uint32_t dma_addr, uint32_t *contig);

/* Accesses that hit a 16-byte slot of the IO or GS privileged window no handler claims. */
uint64_t rt_mem_unclaimed_count(const RtMem *m);
uint64_t rt_mem_fault_count(const RtMem *m);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
/* The state as bytes (rt_snap.hpp): the memories, latches and counters; not the handlers. */
namespace rt::snap {
class Archive;
}
void rt_mem_snap(RtMem *m, rt::snap::Archive &a);
#endif

#endif /* RT_MEM_H */
