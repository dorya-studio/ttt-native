/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rt_ipu.h -- the IPU (image processing unit) of the host runtime as a temporary device
 * (runtime/ipu/README.md). C++20 inside, this C ABI at the edge.
 *
 * Written from ISO/IEC 13818-2 and the public IPU description: the registers IPU_CMD, IPU_CTRL,
 * IPU_BP and IPU_TOP, the input FIFO fed by DMA channel 4 (toIPU) or by 128-bit writes to
 * 0x10007010, the output FIFO drained by DMA channel 3 (fromIPU) or 128-bit reads of
 * 0x10007000, and the commands BCLR, IDEC, BDEC (intra and non-intra macroblocks), VDEC, FDEC, SETIQ, SETVQ,
 * CSC, PACK and SETTH.
 *
 * Commands run on the caller's thread. A command that needs more input than the FIFO holds
 * waits (IPU_CTRL.BUSY stays set) and resumes when DMA or a FIFO write brings data; one that
 * has output waits until the output is drained.
 */
#ifndef RT_IPU_H
#define RT_IPU_H

#include <stdint.h>

#include "rt_dmac.h"
#include "rt_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register addresses (physical). The IPU registers repeat every 0x100 in 0x10002000. */
#define RT_IPU_CMD  0x10002000u
#define RT_IPU_CTRL 0x10002010u
#define RT_IPU_BP   0x10002020u
#define RT_IPU_TOP  0x10002030u
#define RT_IPU_OUT_FIFO 0x10007000u
#define RT_IPU_IN_FIFO  0x10007010u

/* Command codes (IPU_CMD bits 28-31). */
enum {
	RT_IPU_BCLR = 0, RT_IPU_IDEC = 1, RT_IPU_BDEC = 2, RT_IPU_VDEC = 3, RT_IPU_FDEC = 4,
	RT_IPU_SETIQ = 5, RT_IPU_SETVQ = 6, RT_IPU_CSC = 7, RT_IPU_PACK = 8, RT_IPU_SETTH = 9
};

/* IPU_CTRL fields. */
#define RT_IPU_CTRL_ECD  0x00004000u
#define RT_IPU_CTRL_SCD  0x00008000u
#define RT_IPU_CTRL_IDP_SHIFT 16
#define RT_IPU_CTRL_AS   0x00100000u
#define RT_IPU_CTRL_IVF  0x00200000u
#define RT_IPU_CTRL_QST  0x00400000u
#define RT_IPU_CTRL_MP1  0x00800000u
#define RT_IPU_CTRL_PCT_SHIFT 24
#define RT_IPU_CTRL_RST  0x40000000u
#define RT_IPU_CTRL_BUSY 0x80000000u

/* The input FIFO's depth in quadwords (8 in the FIFO plus the 2-quadword internal buffer). */
#define RT_IPU_IN_DEPTH 10u

typedef struct RtIpuHooks {
	void (*irq)(void *user);          /* INTC_IPU raised (command finished, BCLR, SETTH, reset) */
	/* Output became available while the IPU was fed from inside a DMAC device callback; the
	 * caller should call rt_dmac_run() once the current DMAC call has returned. */
	void (*output_ready)(void *user);
	void *user;
} RtIpuHooks;

typedef struct RtIpuStats {
	uint64_t commands;
	uint64_t macroblocks;   /* IDEC and BDEC macroblocks decoded */
	uint64_t starved;       /* times a command waited for input */
	uint32_t grown;         /* times the input buffer grew past RT_IPU_IN_DEPTH (README) */
	uint32_t unsupported;   /* macroblocks the device cannot decode (none at present) */
	uint64_t non_intra;     /* non-intra BDEC macroblocks (coded block pattern, residual output) */
	uint64_t out_hash;      /* a hash over every output quadword in order (0 before any output) */
} RtIpuStats;

typedef struct RtIpu RtIpu;

RtIpu *rt_ipu_create(void);
void rt_ipu_destroy(RtIpu *ipu);
/* The in-process machine snapshot (rt::host::Host::save_state): a copy of the whole state (the
   handlers, devices and hooks too: for the same process only) and its assignment back. */
RtIpu *rt_ipu_clone(const RtIpu *ipu);
void rt_ipu_assign(RtIpu *to, const RtIpu *from);
void rt_ipu_reset(RtIpu *ipu); /* power-on state; hooks stay */
void rt_ipu_set_hooks(RtIpu *ipu, const RtIpuHooks *hooks);

/* Register access (paddr in 0x10002000-0x100020FF). */
uint32_t rt_ipu_read32(RtIpu *ipu, uint32_t paddr);
uint64_t rt_ipu_read64(RtIpu *ipu, uint32_t paddr);
void rt_ipu_write32(RtIpu *ipu, uint32_t paddr, uint32_t value);
void rt_ipu_write64(RtIpu *ipu, uint32_t paddr, uint64_t value);

/* FIFO access by the CPU: push one quadword (returns 0 when the FIFO is full) or pop one
 * (returns 0 when the output FIFO is empty). */
int rt_ipu_fifo_push(RtIpu *ipu, const uint8_t qw[16]);
int rt_ipu_fifo_pop(RtIpu *ipu, uint8_t qw[16]);

/* The two DMAC devices: channel 4 accepts into the input FIFO, channel 3 produces output. */
void rt_ipu_dmac_devices(RtIpu *ipu, RtDmacDevice *to_ipu, RtDmacDevice *from_ipu);

/* Maps the registers and the FIFO windows into mem and sets the DMAC devices of channels 3
 * and 4 when dmac is not NULL. Returns 0, or -1 if a range is taken. */
int rt_ipu_attach(RtIpu *ipu, RtMem *mem, RtDmac *dmac);

void rt_ipu_stats(const RtIpu *ipu, RtIpuStats *out);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
/* The state as bytes (rt_snap.hpp): the core, the FIFOs and buffers; not the hooks. */
namespace rt::snap {
class Archive;
}
void rt_ipu_snap(RtIpu *ipu, rt::snap::Archive &a);
#endif

#endif /* RT_IPU_H */
