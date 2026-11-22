/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_run: the tiny host test runner. It loads a game module built from
 * one of OUR test programs, gives it a flat 32 MiB RAM, the 16 KiB scratchpad, a fake MMIO page
 * and VU0's micro and data memory (plain blocks, as rc-oracle's), gives VU0 ARMSX2's reset
 * state (VF0 = (0, 0, 0, 1.0)), implements the host function table with the smallest possible
 * kernel (the Exit and GetMemorySize syscalls), and runs it to the end. COP0 and O1b-lite's
 * synthetic event sources (test registers at 0x10003F00-0x10003F13 of the MMIO page; events
 * delivered only at checkpoints) are rc_events.h's model, which rc-oracle shares. COP2's
 * host part keeps TPC, FBRST, VPU_STAT and CMSAR1 in RcEe.vu0.vi[26, 28, 29, 31] and runs
 * no VU micro program: VCALLMS, VCALLMSR and the VU1 kick stop the run, as in rc-oracle.
 *
 * (rc-oracle, a reference-interpreter runner for differential tests, is not in the public
 * source.) It is a test tool for generated fixtures, not the runtime: no threads, no real
 * interrupt sources, no real kernel. Never point it at a game module.
 */
#ifndef RC_RUN_H
#define RC_RUN_H

#include <stddef.h>
#include <stdint.h>

#include "rc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RC_RUN_RAM_SIZE (32u << 20)
#define RC_RUN_SPR_BASE 0x70000000u
#define RC_RUN_MMIO_BASE 0x10003000u   /* one 4 KiB page of plain registers, slow path only */
#define RC_RUN_VU0_MICRO_BASE 0x11000000u /* VU0 micro memory: 4 KiB, mirrored four times */
#define RC_RUN_VU0_DATA_BASE 0x11004000u  /* VU0 data memory: 4 KiB, mirrored four times */
#define RC_RUN_EXIT_PC 0x7FFF0000u      /* initial $ra: returning there ends the run */

enum {
	RC_RUN_EXIT = 1,         /* Exit syscall ($v1 = 0x04); exit_code = $a0 */
	RC_RUN_RETURN = 2,       /* the entry function returned to RC_RUN_EXIT_PC */
	RC_RUN_MISS = 3,         /* the miss trap fired */
	RC_RUN_FATAL = 4,        /* RcHostApi.fatal */
	RC_RUN_LIMIT = 5,        /* max_checkpoints reached */
	RC_RUN_BAD_SYSCALL = 6,  /* a syscall the runner does not implement */
};

/* Fatal codes of the runner's own COP2 stops (rc-oracle stops with the same codes), where a VU micro program would run: VCALLMS and
 * VCALLMSR (fatal_aux = the start address they give), and the VU1 kick of CTC2 to CMSAR1 (after
 * VI31 is written; fatal_aux = the low 16 bits of rt). Generated code itself stops with
 * RC_FATAL_VU1_WINDOW (0x202, rc_abi.h), fatal_aux = the VU address. */
#define RC_RUN_FATAL_VU0_MICRO 0x200u
#define RC_RUN_FATAL_VU1_MICRO 0x201u

typedef struct RcRunConfig {
	int64_t quantum;            /* budget refill per checkpoint, 1/8-cycle units (0: 1 << 20) */
	uint32_t max_checkpoints;   /* stop after this many (0: no limit) */
	int unwind_every_checkpoint;/* unwind to the dispatcher at every checkpoint (tests) */
	int protect_text;           /* vtab_w NULL for executable pages: stores take the slow path */
	int cpcond0;                /* value returned for BC0F/BC0T */
	uint32_t sp;                /* initial $sp (0: 0x01FF0000) */
	uint32_t cop0_read_stop;    /* bit rd set: an MFC0 of COP0 register rd stops the run inside
	                               cop0_read (fatal 0x200 | rd; tests) */
	int vu1_kick_noop;          /* CTC2 to CMSAR1 writes VI31, counts the kick and goes on
	                               instead of stopping (the ps2autotests transfer test) */
	uint32_t vpu_stat;          /* nonzero: VI29 (VPU_STAT) at the start (tests; bit 8 is the
	                               BC2x condition CPCOND2) */
	uint32_t cop2_stop;         /* bit n set: a CFC2 of VI n (26, 28, 29, 31) stops the run inside
	                               cop2_read, and CTC2 to VI n (28, 31) inside cop2_op, with fatal
	                               0x300 | n; bit 0: BC2x stops inside cpcond2 (fatal 0x300) (tests) */
} RcRunConfig;

typedef struct RcRunResult {
	int reason;                 /* RC_RUN_* */
	uint32_t exit_code;
	uint32_t miss_target, miss_from, miss_kind;
	uint32_t fatal_pc, fatal_code;
	uint32_t fatal_aux;         /* the COP2 stops' address (RC_RUN_FATAL_VU0_MICRO,
	                               RC_RUN_FATAL_VU1_MICRO, RC_FATAL_VU1_WINDOW); else 0 */
	uint32_t syscall_number;
	uint64_t cycles8;           /* budget consumed, in 1/8 cycles */
	uint32_t checkpoints, syscalls, dispatches;
	uint32_t slow_reads, slow_writes, text_stores, mmio_reads, mmio_writes;
	uint64_t slow_cycles8;      /* budget consumed as the last memory slow path saw it */
	uint32_t trace_blocks;      /* trace_block calls (modules built with -DRC_TRACE=1) */
	uint32_t unwinds;           /* dispatches that returned with RC_PC_UNWIND while the run went
	                               on: a call past RC_MAX_DEPTH, an unwinding checkpoint, ERET,
	                               an event delivered */
	uint32_t events;            /* events delivered at checkpoints (rc_events.h) */
	uint32_t cop2_calls;        /* cop2_read, cop2_op and cpcond2 calls */
	uint32_t vu1_kicks;         /* CTC2 to CMSAR1 under vu1_kick_noop, and the last address */
	uint32_t vu1_kick_addr;
} RcRunResult;

typedef struct RcRun RcRun;

RcRun *rc_run_create(void);
void rc_run_destroy(RcRun *r);
/* Each returns 0 on success, otherwise a negative value and a message in rc_run_error(). */
int rc_run_load_module(RcRun *r, const char *path);
int rc_run_load_elf(RcRun *r, const char *path);
/* The two loads' cores, also in the freestanding build (RC_RUN_FREESTANDING, rc_run.c): a module
 * linked into the program (its init function), and an ELF image already in memory. NAME only
 * labels the error message. */
int rc_run_attach_module(RcRun *r, RcModuleInit init, const char *name);
/* 0 when m's entry table keeps the entry rule, else -1; both loads
 * refuse a module that breaks it. */
int rc_run_check_entries(const RcModule *m);
int rc_run_load_image(RcRun *r, const uint8_t *image, size_t size, const char *name);
const char *rc_run_error(const RcRun *r);
RcEe *rc_run_ctx(RcRun *r);
const RcModule *rc_run_module(const RcRun *r);
uint32_t rc_run_entry(const RcRun *r);
/* Guest memory access for test checks (RAM, scratchpad and the MMIO page). */
int rc_run_read(RcRun *r, uint32_t vaddr, void *out, uint32_t n);
int rc_run_write(RcRun *r, uint32_t vaddr, const void *in, uint32_t n);
uint32_t *rc_run_mmio(RcRun *r);
/* The budget consumed so far in 1/8 cycles, exact inside every host call,
 * also across the event model's refills and caps; 0 before the first rc_run_go. */
uint64_t rc_run_consumed(const RcRun *r);
/* Runs from the ELF entry point (or c->pc if start_pc is nonzero) until a stop reason. */
int rc_run_go(RcRun *r, const RcRunConfig *cfg, uint32_t start_pc, RcRunResult *res);

#ifdef __cplusplus
}
#endif

#endif /* RC_RUN_H */
