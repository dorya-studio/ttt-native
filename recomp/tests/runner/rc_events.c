/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rc_events: O1b-lite's synthetic event host and the COP0 model (see rc_events.h). */
#include "rc_events.h"

/* No libc header: the freestanding cross-architecture runner compiles this file too. */
void rc_ev_init(RcEvents *e)
{
	static const RcEvents zero;
	*e = zero;
}

uint32_t rc_ev_cop0_read(const RcEvents *e, unsigned rd, uint64_t consumed8)
{
	if ((rd & 31u) == 9u)  /* Count: cycles consumed so far (whole cycles) */
		return (uint32_t)(consumed8 >> 3);
	return e->cop0[rd & 31u];
}

void rc_ev_cop0_write(RcEvents *e, unsigned rd, uint32_t value) { e->cop0[rd & 31u] = value; }

int rc_ev_cop0_op(RcEvents *e, uint32_t funct, uint32_t *pc)
{
	switch (funct & 63u) {
	case 0x38: e->cop0[12] |= RC_EV_STATUS_EIE; return RC_EV_OP_DONE;   /* EI */
	case 0x39: e->cop0[12] &= ~RC_EV_STATUS_EIE; return RC_EV_OP_DONE;  /* DI */
	case 0x18:                                                         /* ERET */
		e->cop0[12] &= ~RC_EV_STATUS_EXL;
		*pc = e->cop0[14];
		return RC_EV_OP_JUMP;
	default:
		return RC_EV_OP_UNKNOWN;
	}
}

int rc_ev_mmio_hit(uint32_t addr, uint32_t size)
{
	const uint64_t lo = addr, hi = (uint64_t)addr + (size ? size : 1u) - 1u;
	return lo <= RC_EV_REG_LAST && hi >= RC_EV_REG_FIRST;
}

uint64_t rc_ev_mmio_read(const RcEvents *e, uint32_t addr, uint32_t size, uint64_t consumed8)
{
	if (size != 4u || (addr & 3u) != 0)
		return 0;
	switch (addr) {
	case RC_EV_TIME: return (uint32_t)(consumed8 >> 3);
	case RC_EV_HANDLER: return e->handler;
	case RC_EV_PERIOD: return e->period;
	case RC_EV_ONESHOT: return e->oneshot;
	case RC_EV_DELIVERED: return (uint32_t)e->delivered;
	default: return 0;
	}
}

void rc_ev_mmio_write(RcEvents *e, uint32_t addr, uint32_t size, uint64_t value, uint64_t consumed8)
{
	if (size != 4u || (addr & 3u) != 0)
		return;
	const uint32_t v = (uint32_t)value;
	switch (addr) {
	case RC_EV_HANDLER:
		e->handler = v;
		break;
	case RC_EV_PERIOD:
		e->period = v;
		e->period_due8 = consumed8 + ((uint64_t)v << 3);
		break;
	case RC_EV_ONESHOT:
		e->oneshot = v;
		e->oneshot_armed = v != 0;
		e->oneshot_due8 = consumed8 + ((uint64_t)v << 3);
		break;
	default:  /* TIME and DELIVERED are read only */
		break;
	}
}

/* The next due time of an armed source: 0 when none is armed. */
static int next_due(const RcEvents *e, uint64_t *due8)
{
	int any = 0;
	if (e->period != 0) {
		*due8 = e->period_due8;
		any = 1;
	}
	if (e->oneshot_armed && (!any || e->oneshot_due8 <= *due8)) {
		*due8 = e->oneshot_due8;
		any = 1;
	}
	return any;
}

int rc_ev_checkpoint(RcEvents *e, uint32_t *pc, uint64_t consumed8)
{
	uint64_t due8 = 0;
	const uint32_t st = e->cop0[12];
	if (!next_due(e, &due8) || due8 > consumed8)
		return 0;
	if ((st & RC_EV_STATUS_IE) == 0 || (st & RC_EV_STATUS_EIE) == 0 || (st & RC_EV_STATUS_EXL) != 0 ||
	    e->handler == 0)
		return 0;
	if (e->oneshot_armed && e->oneshot_due8 == due8) {
		e->oneshot_armed = 0;
	} else {
		/* The periodic source: one event for every period that passed (a level-triggered line). */
		while (e->period_due8 <= consumed8)
			e->period_due8 += (uint64_t)e->period << 3;
	}
	e->cop0[14] = *pc;                     /* EPC: the continuation */
	e->cop0[13] &= ~RC_EV_CAUSE_EXCCODE;   /* ExcCode 0: an interrupt */
	e->cop0[12] |= RC_EV_STATUS_EXL;
	e->delivered++;
	*pc = e->handler;
	return 1;
}

int64_t rc_ev_cap(const RcEvents *e, int64_t budget, uint64_t consumed8)
{
	uint64_t due8 = 0;
	if (!next_due(e, &due8))
		return budget;
	/* budget < 0 at a later site exactly when the budget consumed there reaches due8. */
	const int64_t limit = due8 > consumed8 ? (int64_t)(due8 - 1u - consumed8) : -1;
	return budget < limit ? budget : limit;
}

int64_t rc_ev_refill(const RcEvents *e, int64_t budget, int64_t quantum, uint64_t consumed8)
{
	while (budget < 0)
		budget += quantum;
	return rc_ev_cap(e, budget, consumed8);
}
