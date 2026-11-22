/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rc_run: the tiny host test runner (see rc_run.h). POSIX (dlopen); Linux and macOS.
 *
 * With RC_RUN_FREESTANDING defined it compiles with no C library and no libc header (the
 * freestanding cross-architecture runner, not in the public source): the includer then
 * provides memcpy, memset, memcmp, calloc and free, there is no rc_run_load_module (the module
 * is linked in: rc_run_attach_module) and no rc_run_load_elf (the image is in memory:
 * rc_run_load_image), and error messages are the format strings unformatted. */
#ifndef RC_RUN_FREESTANDING
#define _POSIX_C_SOURCE 200809L
#endif

#include "rc_run.h"

#include "rc_abi_layout.h" /* rc-codegen's ABI asserts: this host compiles the same layout */

#ifdef RC_RUN_FREESTANDING
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int v, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *calloc(size_t n, size_t size);
void free(void *p);
#else
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#include "rc_events.h"

#define PAGES (1u << 20)

struct RcRun {
	RcEe c;
	RcHostApi api;
	uint8_t *ram;
	uint8_t spr[16384];
	uint32_t mmio[1024];
	uint8_t vu0_micro[4096];   /* VU0 micro and data memory, as rc-oracle's map */
	uint8_t vu0_data[4096];
	uint8_t **vtab_r;
	uint8_t **vtab_w;
	void *dl;
	const RcModule *mod;
	uint32_t entry;
	uint32_t text_lo[16], text_hi[16];
	unsigned n_text;
	RcEvents ev;                /* COP0 and the event sources (rc_events.h) */
	const RcRunConfig *cfg;
	RcRunResult *res;
	int64_t refilled;
	int stop;
	char err[512];
};

static RcRun *run_of(RcEe *c) { return (RcRun *)c->host; }

static void set_error(RcRun *r, const char *f, ...)
{
#ifdef RC_RUN_FREESTANDING
	size_t i = 0;
	while (f[i] != '\0' && i + 1 < sizeof r->err) {
		r->err[i] = f[i];
		++i;
	}
	r->err[i] = '\0';
#else
	va_list ap;
	va_start(ap, f);
	vsnprintf(r->err, sizeof r->err, f, ap);
	va_end(ap);
#endif
}

static void stop(RcEe *c, int reason)
{
	RcRun *r = run_of(c);
	if (!r->stop) {
		r->stop = 1;
		r->res->reason = reason;
	}
	c->pc |= RC_PC_UNWIND;
}

/* ---- host function table --------------------------------------------------------------- */

static int in_mmio(uint32_t a) { return (a & ~0xFFFu) == RC_RUN_MMIO_BASE; }

static int64_t quantum_of(const RcRun *r) { return r->cfg->quantum ? r->cfg->quantum : (1 << 20); }

/* Budget consumed so far: exact inside every host call. */
static uint64_t consumed(const RcRun *r) { return (uint64_t)(r->refilled + quantum_of(r) - r->c.budget); }

static uint64_t h_mem_read(RcEe *c, uint32_t a, uint32_t size)
{
	RcRun *r = run_of(c);
	uint64_t v = 0;
	r->res->slow_reads++;
	r->res->slow_cycles8 = consumed(r);
	if (rc_ev_mmio_hit(a, size)) {  /* the event host's test registers: not page storage */
		r->res->mmio_reads++;
		return rc_ev_mmio_read(&r->ev, a, size, consumed(r));
	}
	if (in_mmio(a) && in_mmio(a + size - 1)) {
		memcpy(&v, (uint8_t *)r->mmio + (a & 0xFFFu), size);
		r->res->mmio_reads++;
		return v;
	}
	/* Byte by byte through the page table (generated accesses are aligned and never cross a
	 * page; this also serves the 128-bit pair). */
	for (uint32_t k = 0; k < size; ++k) {
		const uint8_t *p = r->vtab_r[(a + k) >> 12];
		if (p == NULL)
			return 0;
		v |= (uint64_t)p[(a + k) & 0xFFFu] << (8 * k);
	}
	return v;
}

static void h_mem_write(RcEe *c, uint32_t a, uint32_t size, uint64_t v)
{
	RcRun *r = run_of(c);
	r->res->slow_writes++;
	r->res->slow_cycles8 = consumed(r);
	if (rc_ev_mmio_hit(a, size)) {
		/* A source may have been armed: the deadline rule caps the budget now, so the first
		 * checkpoint site at or after its due time calls the host (rc_events.h). The budget is
		 * exact here; the slow-path helper adds back only its own
		 * uncharged cost after the call. */
		const uint64_t now = consumed(r);
		rc_ev_mmio_write(&r->ev, a, size, v, now);
		const int64_t b = rc_ev_cap(&r->ev, c->budget, now);
		r->refilled += b - c->budget;
		c->budget = b;
		r->res->mmio_writes++;
		return;
	}
	if (in_mmio(a) && in_mmio(a + size - 1)) {
		memcpy((uint8_t *)r->mmio + (a & 0xFFFu), &v, size);
		r->res->mmio_writes++;
		return;
	}
	for (uint32_t k = 0; k < size; ++k) {
		uint8_t *p = r->vtab_r[(a + k) >> 12];  /* vtab_r maps text pages too */
		if (p == NULL)
			return;
		if (r->vtab_w[(a + k) >> 12] == NULL && k == 0)
			r->res->text_stores++;
		p[(a + k) & 0xFFFu] = (uint8_t)(v >> (8 * k));
	}
}

static void h_mem_read128(RcEe *c, uint32_t a, rc_u128 *out)
{
	out->lo = h_mem_read(c, a, 8);
	out->hi = h_mem_read(c, a + 8, 8);
}

static void h_mem_write128(RcEe *c, uint32_t a, const rc_u128 *v)
{
	h_mem_write(c, a, 8, v->lo);
	h_mem_write(c, a + 8, 8, v->hi);
}

/* A checkpoint (budget below zero at a site, c->pc = the continuation): deliver a due event
 * (then the guest goes on at the handler, through the dispatcher) and refill, both by the event
 * model's rules (rc_events.h): with no source armed the refill adds the quantum until the budget
 * is not negative. */
static void h_checkpoint(RcEe *c)
{
	RcRun *r = run_of(c);
	const uint64_t now = consumed(r);
	uint32_t pc = c->pc;
	r->res->checkpoints++;
	const int delivered = rc_ev_checkpoint(&r->ev, &pc, now);
	const int64_t b = rc_ev_refill(&r->ev, c->budget, quantum_of(r), now);
	r->refilled += b - c->budget;
	c->budget = b;
	if (delivered) {
		r->res->events++;
		c->pc = pc | RC_PC_UNWIND;
	}
	if (r->cfg->max_checkpoints && r->res->checkpoints >= r->cfg->max_checkpoints) {
		stop(c, RC_RUN_LIMIT);
		return;
	}
	if (r->cfg->unwind_every_checkpoint)
		c->pc |= RC_PC_UNWIND;  /* resume at the same pc from the dispatcher */
}

static void h_syscall(RcEe *c, uint32_t pc)
{
	RcRun *r = run_of(c);
	const int32_t v1 = (int32_t)(uint32_t)c->gpr[3].lo;
	/* The call number as R5900OpcodeImpl.cpp:921-924 reads it. */
	const uint32_t call = v1 < 0 ? (uint8_t)(-v1) : (uint8_t)v1;
	(void)pc;
	r->res->syscalls++;
	r->res->syscall_number = call;
	if (call == 0x04u) {  /* Exit(status) */
		r->res->exit_code = (uint32_t)c->gpr[4].lo;
		stop(c, RC_RUN_EXIT);
		return;
	}
	if (call == 0x7Fu) {  /* GetMemorySize: v0.UL[0] = 32 MiB (R5900OpcodeImpl.cpp:1224-1229) */
		c->gpr[2].lo = (c->gpr[2].lo & 0xFFFFFFFF00000000ull) | RC_RUN_RAM_SIZE;
		return;           /* continue at pc + 4 */
	}
	stop(c, RC_RUN_BAD_SYSCALL);
}

static void h_miss(RcEe *c, uint32_t target, uint32_t from, uint32_t kind)
{
	RcRun *r = run_of(c);
	r->res->miss_target = target;
	r->res->miss_from = from;
	r->res->miss_kind = kind;
	stop(c, RC_RUN_MISS);
}

static uint32_t vu1_window_addr(RcRun *r, uint32_t pc);

static void h_fatal(RcEe *c, uint32_t pc, uint32_t code)
{
	RcRun *r = run_of(c);
	r->res->fatal_pc = pc;
	r->res->fatal_code = code;
	if (code == RC_FATAL_VU1_WINDOW)
		r->res->fatal_aux = vu1_window_addr(r, pc);
	stop(c, RC_RUN_FATAL);
}

static uint32_t h_cop0_read(RcEe *c, uint32_t insn)
{
	RcRun *r = run_of(c);
	const unsigned rd = (insn >> 11) & 31u;
	if ((r->cfg->cop0_read_stop >> rd) & 1u) {
		/* A host that stops inside cop0_read (tests): c->pc is pc + 4, or the address after the
		 * slot in a delay slot, so pc - 4 is the MFC0. Generated code must not write the value
		 * returned here to rt. */
		r->res->fatal_pc = c->pc - 4u;
		r->res->fatal_code = 0x200u | rd;
		stop(c, RC_RUN_FATAL);
		return 0xDEADBEEFu;
	}
	return rc_ev_cop0_read(&r->ev, rd, consumed(r));  /* Count: the cycles consumed so far */
}

static void h_cop0_write(RcEe *c, uint32_t insn, uint32_t value)
{
	rc_ev_cop0_write(&run_of(c)->ev, (insn >> 11) & 31u, value);
}

/* EI, DI and ERET by the event model (ERET: to EPC, EXL cleared); a TLB instruction stops the
 * run with fatal code 0x100 | funct. */
static void h_cop0_op(RcEe *c, uint32_t insn, uint32_t pc)
{
	RcRun *r = run_of(c);
	uint32_t to = 0;
	switch (rc_ev_cop0_op(&r->ev, insn & 63u, &to)) {
	case RC_EV_OP_DONE:
		break;
	case RC_EV_OP_JUMP:
		c->pc = to | RC_PC_UNWIND;
		break;
	default:
		r->res->fatal_pc = pc;
		r->res->fatal_code = 0x100u | (insn & 63u);
		stop(c, RC_RUN_FATAL);
		break;
	}
}

static int h_cpcond0(RcEe *c) { return run_of(c)->cfg->cpcond0; }

/* ---- COP2's host part (rc_abi.h) -------------------------------------
 * TPC, FBRST, VPU_STAT and CMSAR1 live in c->vu0.vi[26, 28, 29, 31], where the trace reads them.
 * No VU micro program runs here, as in rc-oracle (o1_vu0.cpp), so TPC stays 0 and VPU_STAT's
 * run bits stay clear unless a test sets them (cfg->vpu_stat). */

static void cop2_stop(RcEe *c, uint32_t pc, uint32_t code, uint32_t aux)
{
	RcRun *r = run_of(c);
	r->res->fatal_pc = pc;
	r->res->fatal_code = code;
	r->res->fatal_aux = aux;
	stop(c, RC_RUN_FATAL);
}

static uint32_t h_cop2_read(RcEe *c, uint32_t insn)
{
	RcRun *r = run_of(c);
	const unsigned fs = (insn >> 11) & 31u;
	r->res->cop2_calls++;
	if ((r->cfg->cop2_stop >> fs) & 1u) {
		/* c->pc is pc + 4 (or the address after the slot): pc - 4 is the CFC2 */
		cop2_stop(c, c->pc - 4u, 0x300u | fs, 0);
		return 0xDEADBEEFu;
	}
	return c->vu0.vi[fs];
}

static void h_cop2_op(RcEe *c, uint32_t insn, uint32_t pc)
{
	RcRun *r = run_of(c);
	const uint32_t v = (uint32_t)c->gpr[(insn >> 16) & 31u].lo;
	r->res->cop2_calls++;
	if (((insn >> 21) & 31u) == 6u) {  /* CTC2 */
		const unsigned fs = (insn >> 11) & 31u;
		if ((r->cfg->cop2_stop >> fs) & 1u) {
			cop2_stop(c, pc, 0x300u | fs, 0);
			return;
		}
		if (fs == 28u) {
			/* FBRST (VU0.cpp:234-250): the value & 0x0C0C, then the resets clear the VU0 and VU1
			 * bytes of VPU_STAT and FBRST (vu0ResetRegs, vu1ResetRegs: VU0micro.cpp:15-20,
			 * VU1micro.cpp:17-22); the force-break bits only log in ARMSX2. */
			c->vu0.vi[28] = v & 0x0C0Cu;
			if (v & 0x2u) {
				c->vu0.vi[29] &= ~0xFFu;
				c->vu0.vi[28] &= ~0xFFu;
			}
			if (v & 0x200u) {
				c->vu0.vi[29] &= ~0xFF00u;
				c->vu0.vi[28] &= ~0xFF00u;
			}
			return;
		}
		if (fs == 31u) {
			/* CMSAR1, kept for CFC2, then the VU1 kick (VU0.cpp:255-260). */
			c->vu0.vi[31] = v & 0xFFFFu;
			if (r->cfg->vu1_kick_noop) {
				r->res->vu1_kicks++;
				r->res->vu1_kick_addr = v & 0xFFFFu;
				return;
			}
			cop2_stop(c, pc, RC_RUN_FATAL_VU1_MICRO, v & 0xFFFFu);
			return;
		}
	} else if ((insn & 0xFE00003Fu) == 0x4A000038u) {  /* VCALLMS (COP2.cpp:15-20) */
		cop2_stop(c, pc, RC_RUN_FATAL_VU0_MICRO, (insn >> 6) & 0x7FFFu);
		return;
	} else if ((insn & 0xFE00003Fu) == 0x4A000039u) {  /* VCALLMSR, at CMSAR0 (:22-27) */
		cop2_stop(c, pc, RC_RUN_FATAL_VU0_MICRO, c->vu0.vi[27] & 0xFFFFu);
		return;
	}
	set_error(r, "cop2_op called for 0x%08x at 0x%08x", insn, pc);
	cop2_stop(c, pc, RC_FATAL_UNIMPLEMENTED, 0);
}

static int h_cpcond2(RcEe *c)
{
	RcRun *r = run_of(c);
	r->res->cop2_calls++;
	if (r->cfg->cop2_stop & 1u) {
		cop2_stop(c, c->pc - 4u, 0x300u, 0);  /* c->pc is the branch's pc + 4 */
		return 0;
	}
	return (int)((c->vu0.vi[29] >> 8) & 1u);  /* CP2COND: VPU_STAT bit 8 (COP2.cpp:11) */
}

/* The VU address of the VU memory op at pc that stopped with RC_FATAL_VU1_WINDOW, from its word
 * and the VI registers, which the stop left unchanged (rc_abi.h). */
static uint32_t vu1_window_addr(RcRun *r, uint32_t pc)
{
	uint32_t w = 0;
	if (rc_run_read(r, pc, &w, 4) != 0)
		return 0;
	const uint32_t *vi = r->c.vu0.vi;
	const uint32_t is = vi[(w >> 11) & 15u] & 0xFFFFu, it = vi[(w >> 16) & 15u] & 0xFFFFu;
	switch ((w & 3u) | ((w >> 4) & 0x7Cu)) {  /* Int_COP2SPECIAL2PrintTable (VU0.cpp:57) */
	case 0x34u: case 0x3Eu: case 0x3Fu: return is * 16u;               /* VLQI, VILWR, VISWR */
	case 0x35u: return it * 16u;                                         /* VSQI */
	case 0x36u: return ((is - 1u) & 0xFFFFu) * 16u;                       /* VLQD */
	case 0x37u: return ((it - 1u) & 0xFFFFu) * 16u;                       /* VSQD */
	default: return 0;
	}
}

static void h_trace_block(RcEe *c, uint32_t pc)
{
	(void)pc;
	run_of(c)->res->trace_blocks++;
}

/* ---- setup ------------------------------------------------------------------------------- */

RcRun *rc_run_create(void)
{
	RcRun *r = (RcRun *)calloc(1, sizeof *r);
	if (r == NULL)
		return NULL;
	r->ram = (uint8_t *)calloc(1, RC_RUN_RAM_SIZE);
	r->vtab_r = (uint8_t **)calloc(PAGES, sizeof(uint8_t *));
	r->vtab_w = (uint8_t **)calloc(PAGES, sizeof(uint8_t *));
	if (r->ram == NULL || r->vtab_r == NULL || r->vtab_w == NULL) {
		rc_run_destroy(r);
		return NULL;
	}
	/* RAM and its mirrors (kuseg, uncached, UCAB, kseg0, kseg1; R2 4.2), and the scratchpad. */
	static const uint32_t mirrors[] = {0x00000000u, 0x20000000u, 0x30000000u, 0x80000000u, 0xA0000000u};
	for (unsigned m = 0; m < sizeof mirrors / sizeof mirrors[0]; ++m)
		for (uint32_t p = 0; p < RC_RUN_RAM_SIZE >> 12; ++p)
			r->vtab_r[(mirrors[m] >> 12) + p] = r->vtab_w[(mirrors[m] >> 12) + p] = r->ram + (p << 12);
	for (uint32_t p = 0; p < 4; ++p)
		r->vtab_r[(RC_RUN_SPR_BASE >> 12) + p] = r->vtab_w[(RC_RUN_SPR_BASE >> 12) + p] = r->spr + (p << 12);
	/* VU0 micro and data memory: 4 KiB each, mirrored four times across 16 KiB, plain storage
	 * (ARMSX2's Memory.cpp:562-577 maps them so; rc-oracle's o1_host.cpp the same). */
	for (uint32_t p = 0; p < 4; ++p) {
		r->vtab_r[(RC_RUN_VU0_MICRO_BASE >> 12) + p] = r->vtab_w[(RC_RUN_VU0_MICRO_BASE >> 12) + p] = r->vu0_micro;
		r->vtab_r[(RC_RUN_VU0_DATA_BASE >> 12) + p] = r->vtab_w[(RC_RUN_VU0_DATA_BASE >> 12) + p] = r->vu0_data;
	}
	/* VU0's reset state: VF0 = (0, 0, 0, 1.0), every other VF, VI and ACC zero (ARMSX2's
	 * VUmicroMem.cpp:37-44). */
	r->c.vu0.vf[0].hi = (uint64_t)0x3F800000u << 32;

	rc_ev_init(&r->ev);
	r->api.abi = RC_ABI_VERSION;
	r->api.size = sizeof(RcHostApi);
	r->api.mem_read = h_mem_read;
	r->api.mem_write = h_mem_write;
	r->api.mem_read128 = h_mem_read128;
	r->api.mem_write128 = h_mem_write128;
	r->api.checkpoint = h_checkpoint;
	r->api.syscall = h_syscall;
	r->api.miss = h_miss;
	r->api.fatal = h_fatal;
	r->api.cop0_read = h_cop0_read;
	r->api.cop0_write = h_cop0_write;
	r->api.cop0_op = h_cop0_op;
	r->api.cpcond0 = h_cpcond0;
	r->api.cop2_read = h_cop2_read;
	r->api.cop2_op = h_cop2_op;
	r->api.cpcond2 = h_cpcond2;
	r->api.trace_block = h_trace_block;

	r->c.vtab_r = (uint8_t *const *)r->vtab_r;
	r->c.vtab_w = (uint8_t *const *)r->vtab_w;
	r->c.api = &r->api;
	r->c.host = r;
	return r;
}

void rc_run_destroy(RcRun *r)
{
	if (r == NULL)
		return;
#ifndef RC_RUN_FREESTANDING
	if (r->dl != NULL)
		dlclose(r->dl);
#endif
	free(r->ram);
	free(r->vtab_r);
	free(r->vtab_w);
	free(r);
}

const char *rc_run_error(const RcRun *r) { return r->err; }
RcEe *rc_run_ctx(RcRun *r) { return &r->c; }
const RcModule *rc_run_module(const RcRun *r) { return r->mod; }
uint32_t rc_run_entry(const RcRun *r) { return r->entry; }
uint32_t *rc_run_mmio(RcRun *r) { return r->mmio; }
uint64_t rc_run_consumed(const RcRun *r) { return r->cfg != NULL ? consumed(r) : 0; }

/* The entry rule as a host sees it: pcs strictly ascending (one row per
 * pc, so the dispatcher's binary search has one answer), each unit index valid and holding one
 * 16 KiB window only, units in window order, and each unit's local numbers 1..n in pc order. */
int rc_run_check_entries(const RcModule *m)
{
	if (m->n_entries != 0 && (m->entries == NULL || m->units == NULL))
		return -1;
	uint32_t *next = (uint32_t *)calloc(m->n_units ? m->n_units : 1u, sizeof *next);
	if (next == NULL)
		return -1;
	int bad = 0;
	for (uint32_t k = 0; k < m->n_entries && !bad; ++k) {
		const RcEntry *e = &m->entries[k];
		if (e->unit >= m->n_units || e->entry != next[e->unit] + 1u || (e->pc & 3u) != 0)
			bad = 1;
		else if (k > 0) {
			const RcEntry *p = &m->entries[k - 1];
			if (e->pc <= p->pc || ((e->pc >> 14) == (p->pc >> 14)) != (e->unit == p->unit) || e->unit < p->unit)
				bad = 1;
		}
		if (!bad)
			next[e->unit]++;
	}
	free(next);
	return bad ? -1 : 0;
}

int rc_run_attach_module(RcRun *r, RcModuleInit init, const char *name)
{
	r->mod = init(&r->api);
	if (r->mod == NULL || r->mod->abi != RC_ABI_VERSION) {
		r->mod = NULL;
		set_error(r, "%s: ABI mismatch", name);
		return -1;
	}
	if (rc_run_check_entries(r->mod) != 0) {
		r->mod = NULL;
		set_error(r, "%s: entry table breaks the entry rule", name);
		return -1;
	}
	return 0;
}

#ifndef RC_RUN_FREESTANDING
int rc_run_load_module(RcRun *r, const char *path)
{
	r->dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (r->dl == NULL) {
		set_error(r, "dlopen: %s", dlerror());
		return -1;
	}
	RcModuleInit init;
	void *sym = dlsym(r->dl, RC_MODULE_INIT_SYMBOL);
	memcpy(&init, &sym, sizeof init);
	if (init == NULL) {
		set_error(r, "%s has no %s", path, RC_MODULE_INIT_SYMBOL);
		return -1;
	}
	return rc_run_attach_module(r, init, path);
}
#endif

static uint32_t rd32le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int rc_run_write(RcRun *r, uint32_t a, const void *in, uint32_t n)
{
	const uint8_t *s = (const uint8_t *)in;
	for (uint32_t k = 0; k < n; ++k) {
		uint8_t *p = r->vtab_r[(a + k) >> 12];
		if (p == NULL)
			return -1;
		p[(a + k) & 0xFFFu] = s[k];
	}
	return 0;
}

int rc_run_read(RcRun *r, uint32_t a, void *out, uint32_t n)
{
	uint8_t *d = (uint8_t *)out;
	for (uint32_t k = 0; k < n; ++k) {
		const uint32_t x = a + k;
		if (in_mmio(x)) {
			d[k] = ((uint8_t *)r->mmio)[x & 0xFFFu];
			continue;
		}
		const uint8_t *p = r->vtab_r[x >> 12];
		if (p == NULL)
			return -1;
		d[k] = p[x & 0xFFFu];
	}
	return 0;
}

/* Zero n bytes of guest memory from a (a segment's part past its file size). */
static int zero_fill(RcRun *r, uint32_t a, uint32_t n)
{
	for (uint32_t k = 0; k < n; ++k) {
		uint8_t *p = r->vtab_r[(a + k) >> 12];
		if (p == NULL)
			return -1;
		p[(a + k) & 0xFFFu] = 0;
	}
	return 0;
}

int rc_run_load_image(RcRun *r, const uint8_t *b, size_t size, const char *name)
{
	if (size < 52 || memcmp(b, "\x7f" "ELF", 4) != 0 || b[4] != 1 || b[5] != 1) {
		set_error(r, "%s: not an ELF32 LE file", name);
		return -1;
	}
	r->entry = rd32le(b + 24);
	const uint32_t phoff = rd32le(b + 28);
	const unsigned phentsize = b[42] | (b[43] << 8), phnum = b[44] | (b[45] << 8);
	for (unsigned i = 0; i < phnum; ++i) {
		const uint8_t *ph = b + phoff + (size_t)i * phentsize;
		if ((size_t)(ph - b) + 32 > size || rd32le(ph) != 1u)
			continue;
		const uint32_t off = rd32le(ph + 4), vaddr = rd32le(ph + 8), filesz = rd32le(ph + 16);
		const uint32_t memsz = rd32le(ph + 20), flags = rd32le(ph + 24);
		if ((uint64_t)off + filesz > (uint64_t)size || filesz > memsz) {
			set_error(r, "%s: bad segment", name);
			return -1;
		}
		if (rc_run_write(r, vaddr, b + off, filesz) != 0 || zero_fill(r, vaddr + filesz, memsz - filesz) != 0) {
			set_error(r, "%s: segment outside RAM", name);
			return -1;
		}
		if ((flags & 1u) && r->n_text < 16) {
			r->text_lo[r->n_text] = vaddr;
			r->text_hi[r->n_text] = vaddr + memsz;
			r->n_text++;
		}
	}
	return 0;
}

#ifndef RC_RUN_FREESTANDING
int rc_run_load_elf(RcRun *r, const char *path)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		set_error(r, "cannot open %s", path);
		return -1;
	}
	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = (uint8_t *)malloc(size > 0 ? (size_t)size : 1u);
	const int ok = b != NULL && size >= 52 && fread(b, 1, (size_t)size, f) == (size_t)size;
	fclose(f);
	if (!ok) {
		free(b);
		set_error(r, "%s: not an ELF32 LE file", path);
		return -1;
	}
	const int rc = rc_run_load_image(r, b, (size_t)size, path);
	free(b);
	return rc;
}
#endif

int rc_run_go(RcRun *r, const RcRunConfig *cfg, uint32_t start_pc, RcRunResult *res)
{
	static const RcRunConfig defaults;
	RcEe *c = &r->c;
	memset(res, 0, sizeof *res);
	r->cfg = cfg ? cfg : &defaults;
	r->res = res;
	r->stop = 0;
	r->refilled = 0;
	if (r->mod == NULL) {
		set_error(r, "no module loaded");
		return -1;
	}
	if (r->cfg->protect_text) {
		for (unsigned t = 0; t < r->n_text; ++t)
			for (uint32_t a = r->text_lo[t] & ~0xFFFu; a < r->text_hi[t]; a += 0x1000u)
				r->vtab_w[a >> 12] = NULL;
	}
	const int64_t q = quantum_of(r);
	c->budget = q;
	if (r->cfg->vpu_stat)
		c->vu0.vi[29] = r->cfg->vpu_stat;
	if (start_pc == 0) {
		c->gpr[29].lo = r->cfg->sp ? r->cfg->sp : 0x01FF0000u;
		c->gpr[31].lo = RC_RUN_EXIT_PC;
		c->pc = r->entry;
	} else {
		c->pc = start_pc;
	}
	while (!r->stop) {
		c->pc &= ~RC_PC_UNWIND;
		if (c->pc == RC_RUN_EXIT_PC) {
			res->reason = RC_RUN_RETURN;
			break;
		}
		c->xfer_from = c->pc;
		res->dispatches++;
		r->mod->dispatch(c, (uint16_t)RC_XFER_RESUME, 0);
		if ((c->pc & RC_PC_UNWIND) && !r->stop)
			res->unwinds++;
	}
	res->cycles8 = (uint64_t)(r->refilled + q - c->budget);
	return 0;
}
