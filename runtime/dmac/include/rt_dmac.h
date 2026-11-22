/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rt_dmac.h -- the EE DMA controller of the host runtime. C++20 inside, this C ABI at the edge.
 *
 * An "instant" DMAC: a register write that starts or resumes a transfer runs
 * it to completion, or until it has to wait, before the write returns; completions and the
 * interrupt line are reported through callbacks on the caller's (the guest) thread. The
 * library holds no VIF, GIF, GS, IPU or SIF code: every peripheral is an RtDmacDevice whose
 * callbacks receive or produce quadwords.
 *
 * Modes: normal, source chain (refe, cnt, next, ref, refs, call, ret, end; the two-entry
 * ASR0/ASR1 stack; TTE; IRQ with TIE), destination chain (cnt, cnts, end) and interleave (the
 * scratchpad channels). The scratchpad channels 8 (fromSPR) and 9 (toSPR) are internal.
 * MFIFO (D_CTRL.MFD = 2 for VIF1, 3 for GIF), stall control (D_CTRL.STS, STD, D_STADR),
 * D_ENABLEW/D_ENABLER, D_PCR's channel enables and D_STAT's CIS/CIM, SIS/SIM, MEIS/MEIM and
 * BEIS. The rules and their sources are cited in src/rt_dmac.cpp.
 */
#ifndef RT_DMAC_H
#define RT_DMAC_H

#include <stdint.h>

#include "rt_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Channels, in D_STAT.CIS bit order. */
enum {
	RT_DMAC_VIF0 = 0,
	RT_DMAC_VIF1 = 1,
	RT_DMAC_GIF = 2,
	RT_DMAC_FROM_IPU = 3,
	RT_DMAC_TO_IPU = 4,
	RT_DMAC_SIF0 = 5,
	RT_DMAC_SIF1 = 6,
	RT_DMAC_SIF2 = 7,
	RT_DMAC_FROM_SPR = 8,
	RT_DMAC_TO_SPR = 9,
	RT_DMAC_NCH = 10
};

/* Register addresses (physical). A channel's registers are at its base plus these offsets. */
#define RT_DMAC_CH_VIF0     0x10008000u
#define RT_DMAC_CH_VIF1     0x10009000u
#define RT_DMAC_CH_GIF      0x1000A000u
#define RT_DMAC_CH_FROM_IPU 0x1000B000u
#define RT_DMAC_CH_TO_IPU   0x1000B400u
#define RT_DMAC_CH_SIF0     0x1000C000u
#define RT_DMAC_CH_SIF1     0x1000C400u
#define RT_DMAC_CH_SIF2     0x1000C800u
#define RT_DMAC_CH_FROM_SPR 0x1000D000u
#define RT_DMAC_CH_TO_SPR   0x1000D400u
#define RT_DMAC_CHCR 0x00u
#define RT_DMAC_MADR 0x10u
#define RT_DMAC_QWC  0x20u
#define RT_DMAC_TADR 0x30u
#define RT_DMAC_ASR0 0x40u
#define RT_DMAC_ASR1 0x50u
#define RT_DMAC_SADR 0x80u
#define RT_DMAC_D_CTRL    0x1000E000u
#define RT_DMAC_D_STAT    0x1000E010u
#define RT_DMAC_D_PCR     0x1000E020u
#define RT_DMAC_D_SQWC    0x1000E030u
#define RT_DMAC_D_RBSR    0x1000E040u
#define RT_DMAC_D_RBOR    0x1000E050u
#define RT_DMAC_D_STADR   0x1000E060u
#define RT_DMAC_D_ENABLER 0x1000F520u
#define RT_DMAC_D_ENABLEW 0x1000F590u

/* CHCR fields. */
#define RT_DMAC_CHCR_DIR      0x00000001u /* 1 = from memory */
#define RT_DMAC_CHCR_MOD_SHIFT 2
#define RT_DMAC_CHCR_MOD_MASK 0x0000000Cu /* 0 normal, 1 chain, 2 interleave */
#define RT_DMAC_CHCR_ASP_SHIFT 4
#define RT_DMAC_CHCR_ASP_MASK 0x00000030u
#define RT_DMAC_CHCR_TTE      0x00000040u
#define RT_DMAC_CHCR_TIE      0x00000080u
#define RT_DMAC_CHCR_STR      0x00000100u
#define RT_DMAC_MODE_NORMAL 0u
#define RT_DMAC_MODE_CHAIN  1u
#define RT_DMAC_MODE_INTERLEAVE 2u

/* D_CTRL fields. */
#define RT_DMAC_CTRL_DMAE 0x00000001u
#define RT_DMAC_CTRL_RELE 0x00000002u
#define RT_DMAC_CTRL_MFD_SHIFT 2  /* 0 off, 2 VIF1, 3 GIF */
#define RT_DMAC_CTRL_STS_SHIFT 4  /* 0 none, 1 SIF0, 2 fromSPR, 3 fromIPU */
#define RT_DMAC_CTRL_STD_SHIFT 6  /* 0 none, 1 VIF1, 2 GIF, 3 SIF1 */

/* D_STAT fields (bits 0-15 clear on writing 1, bits 16-31 toggle on writing 1). */
#define RT_DMAC_STAT_SIS  0x00002000u
#define RT_DMAC_STAT_MEIS 0x00004000u
#define RT_DMAC_STAT_BEIS 0x00008000u
#define RT_DMAC_STAT_CIM_SHIFT 16
#define RT_DMAC_STAT_SIM  0x20000000u
#define RT_DMAC_STAT_MEIM 0x40000000u

#define RT_DMAC_ENABLE_CPND 0x00010000u /* D_ENABLER/W bit 16: every channel suspended */
#define RT_DMAC_ENABLE_RESET 0x00001201u

/* Source and destination tag IDs (bits 28-30 of a DMAtag). */
enum {
	RT_DMAC_TAG_REFE = 0, RT_DMAC_TAG_CNT = 1, RT_DMAC_TAG_NEXT = 2, RT_DMAC_TAG_REF = 3,
	RT_DMAC_TAG_REFS = 4, RT_DMAC_TAG_CALL = 5, RT_DMAC_TAG_RET = 6, RT_DMAC_TAG_END = 7,
	/* destination chain */
	RT_DMAC_DTAG_CNT = 0, RT_DMAC_DTAG_CNTS = 1, RT_DMAC_DTAG_END = 7
};

/* Builds the low 64 bits of a DMAtag (tests and synthetic chains). */
static inline uint64_t rt_dmac_tag(uint32_t id, uint32_t qwc, uint32_t addr, int irq) {
	return (uint64_t)(qwc & 0xFFFFu) | ((uint64_t)(id & 7u) << 28) | ((uint64_t)(irq ? 1u : 0u) << 31) |
	       ((uint64_t)addr << 32);
}

/* The flag of RtDmacDevice.accept when the quadword is the DMAtag itself (CHCR.TTE set). The
 * consumer decides what it uses (VIF uses the upper 64 bits); the DMAC sends the whole qword. */
#define RT_DMAC_XFER_TAG 1u

typedef struct RtDmacDevice {
	/* Memory to device: qwc quadwords (16 bytes each) at data. Returns how many it took
	 * (0..qwc). Fewer means the device is busy: the channel waits until rt_dmac_run(). */
	uint32_t (*accept)(void *user, int ch, const uint8_t *data, uint32_t qwc, uint32_t flags);
	/* Device to memory: writes up to qwc quadwords to out; returns how many it produced. */
	uint32_t (*produce)(void *user, int ch, uint8_t *out, uint32_t qwc);
	void *user;
} RtDmacDevice;

typedef struct RtDmacHooks {
	void (*irq)(void *user, int level);     /* the DMAC interrupt line changed (INT1 of COP0) */
	void (*channel_end)(void *user, int ch); /* a channel finished: STR cleared, CIS set */
	void *user;
} RtDmacHooks;

/* Why a started channel does not move. */
enum {
	RT_DMAC_IDLE = 0,       /* STR clear */
	RT_DMAC_READY,          /* can move: rt_dmac_run() will move it */
	RT_DMAC_WAIT_DEVICE,    /* its device took fewer quadwords than offered, or has none */
	RT_DMAC_WAIT_MFIFO,     /* MFIFO drain caught up with the fromSPR write pointer */
	RT_DMAC_WAIT_STALL,     /* stall control: the drain reached D_STADR */
	RT_DMAC_WAIT_DISABLED,  /* DMAE clear, CPND set, or D_PCR disables the channel */
	RT_DMAC_WAIT_RUNAWAY    /* more than RT_DMAC_TAG_BUDGET tags in one run; resumes next run */
};

#define RT_DMAC_TAG_BUDGET 65536u

typedef struct RtDmacStats {
	uint64_t qwords[RT_DMAC_NCH]; /* data quadwords moved (tags not included) */
	uint64_t tags[RT_DMAC_NCH];   /* tags read */
	uint32_t mfifo_empty;          /* times a drain found its ring empty (MEIS raised) */
	uint32_t stalls;               /* times a drain stalled on D_STADR (SIS raised) */
	uint32_t bus_errors;
} RtDmacStats;

typedef struct RtDmac RtDmac;

RtDmac *rt_dmac_create(RtMem *mem);
void rt_dmac_destroy(RtDmac *d);
/* The in-process machine snapshot (rt::host::Host::save_state): a copy of the whole state (the
   handlers, devices and hooks too: for the same process only) and its assignment back. */
RtDmac *rt_dmac_clone(const RtDmac *d);
void rt_dmac_assign(RtDmac *to, const RtDmac *from);
void rt_dmac_reset(RtDmac *d); /* registers to their reset values; devices and hooks stay */

/* Registers the DMAC's register windows with mem (the channels, 0x1000E000-0x1000E06F,
 * D_ENABLER and D_ENABLEW). Returns 0, or -1 if a range is taken. */
int rt_dmac_attach(RtDmac *d);
void rt_dmac_set_device(RtDmac *d, int ch, const RtDmacDevice *dev); /* NULL detaches */
void rt_dmac_set_hooks(RtDmac *d, const RtDmacHooks *hooks);

/* Register access (paddr as above). A write may run transfers before it returns. */
uint32_t rt_dmac_read32(RtDmac *d, uint32_t paddr);
void rt_dmac_write32(RtDmac *d, uint32_t paddr, uint32_t value);

/* Moves every channel that can move (call after a device that returned short frees up). */
void rt_dmac_run(RtDmac *d);

int rt_dmac_irq_level(const RtDmac *d);
uint32_t rt_dmac_channel_state(const RtDmac *d, int ch);
void rt_dmac_stats(const RtDmac *d, RtDmacStats *out);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
/* The state as bytes (rt_snap.hpp): registers, channels, rings; not the devices or hooks. */
namespace rt::snap {
class Archive;
}
void rt_dmac_snap(RtDmac *d, rt::snap::Archive &a);
#endif

#endif /* RT_DMAC_H */
