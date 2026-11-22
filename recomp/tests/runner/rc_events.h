/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_events: the synthetic event host of O1b-lite and the COP0 model of the tiny host runner.
 * One C model, compiled into rc_run (the tiny
 * runner and so rc-run, rc_tests and rc-trace-run) and into rc-oracle, so both sides of an O1
 * comparison deliver events by the same rules. Its functions take only a PC and the budget
 * consumed (1/8 cycles), never a register file, so neither side needs a bridge between its
 * registers and the other's.
 *
 * COP0: Status (12; IE bit 0, EXL bit 1, EIE bit 16), Cause (13; ExcCode bits 2-6), EPC (14),
 * Count (9: reads the budget consumed in whole cycles, writes are kept but never read back),
 * Compare (11; plain storage: the COP0 timer interrupt is N3's) and every other register as
 * plain storage. EI and DI set and clear Status.EIE; ERET returns to EPC and clears EXL.
 *
 * Events: a periodic and a one-shot source and a handler address, set through test registers in
 * the runner's MMIO page (aligned 32-bit accesses; not syscalls, whose numbers are 8 bits on
 * both sides, R5900OpcodeImpl.cpp:921-924):
 *   0x10003F00 TIME       read: the budget consumed / 8, low 32 bits (writes ignored)
 *   0x10003F04 HANDLER    the handler's address (0: no delivery)
 *   0x10003F08 PERIOD     cycles between periodic events (0: off); the first falls one period
 *                         after the write
 *   0x10003F0C ONESHOT    one event this many cycles after the write (0: cancel)
 *   0x10003F10 DELIVERED  read: the events delivered so far, low 32 bits (writes ignored)
 * HANDLER, PERIOD and ONESHOT read back the last value written. Any other access that overlaps
 * 0x10003F00-0x10003F13 (another size, a misaligned address, 64 and 128 bits) reads 0 and writes
 * nothing. The registers are not page storage on either side, so the MMIO page's hash covers the
 * same bytes on both.
 *
 * Delivery happens only inside a checkpoint, when a source is due
 * (the budget consumed at or past its due time), Status.IE and Status.EIE are set, Status.EXL is
 * clear and a handler is set: EPC = the continuation, Cause.ExcCode = 0, Status.EXL set, and the
 * guest goes on at the handler. The earlier due source is delivered (the one-shot on a tie); a
 * periodic source then moves to its first due time after now, so periods missed while masked or
 * in a long handler give one event, as a level-triggered line would.
 *
 * The deadline rule: with no source armed the refill is the runner's (add the quantum until the
 * budget is not negative), so every earlier program keeps its checkpoint stream. With a source
 * armed the budget is also capped, after a refill and after a test-register write, so that the
 * first checkpoint site at or after the due time calls the host; while a source is due but
 * masked, the very next site does. So where an event is delivered does not depend on the quantum.
 *
 * Test-only (H2): never link this into a product target.
 */
#ifndef RC_EVENTS_H
#define RC_EVENTS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RC_EV_REG_FIRST 0x10003F00u
#define RC_EV_REG_LAST 0x10003F13u
enum {
	RC_EV_TIME = 0x10003F00u,
	RC_EV_HANDLER = 0x10003F04u,
	RC_EV_PERIOD = 0x10003F08u,
	RC_EV_ONESHOT = 0x10003F0Cu,
	RC_EV_DELIVERED = 0x10003F10u
};

#define RC_EV_STATUS_IE 0x00000001u
#define RC_EV_STATUS_EXL 0x00000002u
#define RC_EV_STATUS_EIE 0x00010000u
#define RC_EV_CAUSE_EXCCODE 0x0000007Cu

/* What rc_ev_cop0_op did. */
enum { RC_EV_OP_UNKNOWN = 0, RC_EV_OP_DONE = 1, RC_EV_OP_JUMP = 2 };

typedef struct RcEvents {
	uint32_t cop0[32];        /* COP0 registers (9 is computed on read) */
	uint32_t handler;
	uint32_t period, oneshot; /* the last values written, in cycles */
	uint64_t period_due8;     /* periodic source: next due time, 1/8 cycles (period != 0) */
	uint64_t oneshot_due8;    /* one-shot source: its due time (oneshot_armed) */
	int oneshot_armed;
	uint64_t delivered;
} RcEvents;

void rc_ev_init(RcEvents *e);

/* MFC0/MTC0 of register rd; EI (funct 0x38), DI (0x39), ERET (0x18). rc_ev_cop0_op returns
 * RC_EV_OP_JUMP for ERET with *pc = EPC, RC_EV_OP_DONE for EI and DI, RC_EV_OP_UNKNOWN for
 * anything else (the TLB instructions: the caller stops). */
uint32_t rc_ev_cop0_read(const RcEvents *e, unsigned rd, uint64_t consumed8);
void rc_ev_cop0_write(RcEvents *e, unsigned rd, uint32_t value);
int rc_ev_cop0_op(RcEvents *e, uint32_t funct, uint32_t *pc);

/* Whether an access of size bytes at addr overlaps the test registers; if so it belongs to
 * rc_ev_mmio_read/_write, never to the MMIO page's storage. After a write the caller caps its
 * budget with rc_ev_cap (a source may have been armed). */
int rc_ev_mmio_hit(uint32_t addr, uint32_t size);
uint64_t rc_ev_mmio_read(const RcEvents *e, uint32_t addr, uint32_t size, uint64_t consumed8);
void rc_ev_mmio_write(RcEvents *e, uint32_t addr, uint32_t size, uint64_t value, uint64_t consumed8);

/* Inside a checkpoint (the budget below zero at a site), with *pc = the continuation: delivers a
 * due event if it may (then *pc = the handler) and returns 1, else returns 0. */
int rc_ev_checkpoint(RcEvents *e, uint32_t *pc, uint64_t consumed8);

/* The budget after a checkpoint's refill: the quantum added until it is not negative, then
 * rc_ev_cap. */
int64_t rc_ev_refill(const RcEvents *e, int64_t budget, int64_t quantum, uint64_t consumed8);
/* The deadline rule: budget, lowered (with a source armed) so that the first site at or after
 * the next due time finds it below zero, and to -1 while a source is due. */
int64_t rc_ev_cap(const RcEvents *e, int64_t budget, uint64_t consumed8);

#ifdef __cplusplus
}
#endif

#endif /* RC_EVENTS_H */
