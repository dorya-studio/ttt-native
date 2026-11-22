/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mmi_qemu_main.c -- a freestanding AArch64 Linux program (no libc) that checks the NEON MMI
 * backend on a machine without AArch64 hardware. test_mmi.cpp (test mmi.neon) compiles the
 * generated MMI statements twice for aarch64, the scalar reference as rc_mmi_exec_ref and the
 * NEON backend as rc_mmi_exec_alt, writes the console rows it read from ARMSX2's tables into
 * mmi_rows.h, links this file with both objects and runs the program under qemu-aarch64. It
 * prints one line,
 *
 *   MMI-QEMU rd=N hl=N sa=N fail_ref=N fail_alt=N mismatch=N first_bad=N digest=HEX digest_alt=HEX
 *
 * and exits with 0 when no row failed and the two backends agreed everywhere. The digest is
 * compared with the host's scalar digest of the same states (mmi_selftest.h).
 */
#include <stddef.h>
#include <stdint.h>

#include "rc_abi.h"
#include "mmi_selftest.h"
#include "mmi_rows.h"

void rc_mmi_exec_ref(RcEe *c, unsigned k);
void rc_mmi_exec_alt(RcEe *c, unsigned k);

/* The compiler may still emit calls to these for aggregate moves; nothing else from libc. */
void *memset(void *d, int v, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);

void *memset(void *d, int v, size_t n)
{
	volatile unsigned char *p = (volatile unsigned char *)d;
	while (n--)
		*p++ = (unsigned char)v;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	volatile unsigned char *p = (volatile unsigned char *)d;
	const unsigned char *q = (const unsigned char *)s;
	while (n--)
		*p++ = *q++;
	return d;
}

void *memmove(void *d, const void *s, size_t n)
{
	volatile unsigned char *p = (volatile unsigned char *)d;
	const unsigned char *q = (const unsigned char *)s;
	if (p < q) {
		while (n--)
			*p++ = *q++;
	} else {
		while (n--)
			p[n] = q[n];
	}
	return d;
}

static long rc_sys3(long nr, long a, long b, long c)
{
	register long x8 __asm__("x8") = nr;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
	return x0;
}

static char rc_out[256];
static unsigned rc_len;

static void rc_put(const char *s)
{
	while (*s && rc_len < sizeof rc_out - 1u)
		rc_out[rc_len++] = *s++;
}

static void rc_put_hex(uint64_t v)
{
	char b[17];
	int i;
	for (i = 15; i >= 0; --i) {
		b[i] = "0123456789abcdef"[v & 15u];
		v >>= 4;
	}
	b[16] = 0;
	rc_put(b);
}

static void rc_put_dec(uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		b[--i] = (char)('0' + v % 10u);
		v /= 10u;
	} while (v && i > 0);
	rc_put(b + i);
}

static RcEe rc_a, rc_b, rc_base;

static void rc_set(RcEe *c, unsigned r, const uint64_t v[2])
{
	c->gpr[r].lo = v[0];
	c->gpr[r].hi = v[1];
}

/* One row: the state from the row, the statement, then the checks. Returns 1 when it failed. */
static int rc_rd_row(rc_mmi_exec_fn fn, const rc_row_rd_t *w)
{
	RcEe *c = &rc_a;
	rc_set(c, 0, rc_zero2);
	rc_set(c, 1, w->rs);
	rc_set(c, 2, w->rt);
	rc_set(c, 3, w->pre);
	c->hi.lo = rc_mark[0];
	c->hi.hi = rc_mark[1];
	c->lo.lo = rc_mark[2];
	c->lo.hi = rc_mark[3];
	c->sa = 0u;
	fn(c, w->k);
	return c->gpr[3].lo != w->want[0] || c->gpr[3].hi != w->want[1] || c->hi.lo != rc_mark[0] ||
	       c->hi.hi != rc_mark[1] || c->lo.lo != rc_mark[2] || c->lo.hi != rc_mark[3];
}

static int rc_hl_row(rc_mmi_exec_fn fn, const rc_row_hl_t *w)
{
	RcEe *c = &rc_a;
	rc_set(c, 0, rc_zero2);
	rc_set(c, 1, w->rs);
	rc_set(c, 2, w->rt);
	rc_set(c, 3, w->pre);
	c->hi.lo = rc_hl_pre[0];
	c->hi.hi = rc_hl_pre[1];
	c->lo.lo = rc_hl_pre[2];
	c->lo.hi = rc_hl_pre[3];
	c->sa = 0u;
	fn(c, w->k);
	if (c->hi.lo != w->hi || c->hi.hi != w->hi1 || c->lo.lo != w->lo || c->lo.hi != w->lo1)
		return 1;
	if (w->check_rd)
		return c->gpr[3].lo != w->want[0] || c->gpr[3].hi != w->want[1];
	return c->gpr[3].lo != w->pre[0] || c->gpr[3].hi != w->pre[1];
}

static int rc_sa_row(rc_mmi_exec_fn fn, const rc_row_sa_t *w)
{
	RcEe *c = &rc_a;
	rc_set(c, 0, rc_zero2);
	rc_set(c, 1, rc_q_rs);
	rc_set(c, 2, rc_q_rt);
	rc_set(c, 3, rc_zero2);
	c->sa = w->sa;
	fn(c, w->k);
	return c->gpr[3].lo != w->want[0] || c->gpr[3].hi != w->want[1];
}

static int rc_main(void)
{
	unsigned fail_ref = 0u, fail_alt = 0u, i, mismatch = 0u, first_bad = 0u, m2 = 0u, f2 = 0u;
	uint64_t digest, digest_alt;
	for (i = 0u; i < RC_ROWS_RD; ++i) {
		fail_ref += (unsigned)rc_rd_row(rc_mmi_exec_ref, &rc_rows_rd[i]);
		fail_alt += (unsigned)rc_rd_row(rc_mmi_exec_alt, &rc_rows_rd[i]);
	}
	for (i = 0u; i < RC_ROWS_HL; ++i) {
		fail_ref += (unsigned)rc_hl_row(rc_mmi_exec_ref, &rc_rows_hl[i]);
		fail_alt += (unsigned)rc_hl_row(rc_mmi_exec_alt, &rc_rows_hl[i]);
	}
	for (i = 0u; i < RC_ROWS_SA; ++i) {
		fail_ref += (unsigned)rc_sa_row(rc_mmi_exec_ref, &rc_rows_sa[i]);
		fail_alt += (unsigned)rc_sa_row(rc_mmi_exec_alt, &rc_rows_sa[i]);
	}
	digest = rc_mmi_selftest(rc_mmi_exec_ref, rc_mmi_exec_alt, RC_MMI_COUNT, RC_MMI_ITERS, RC_MMI_SEED, &rc_a,
	                         &rc_b, &rc_base, &mismatch, &first_bad);
	digest_alt = rc_mmi_selftest(rc_mmi_exec_alt, 0, RC_MMI_COUNT, RC_MMI_ITERS, RC_MMI_SEED, &rc_a, &rc_b,
	                             &rc_base, &m2, &f2);
	rc_put("MMI-QEMU rd=");
	rc_put_dec(RC_ROWS_RD);
	rc_put(" hl=");
	rc_put_dec(RC_ROWS_HL);
	rc_put(" sa=");
	rc_put_dec(RC_ROWS_SA);
	rc_put(" fail_ref=");
	rc_put_dec(fail_ref);
	rc_put(" fail_alt=");
	rc_put_dec(fail_alt);
	rc_put(" mismatch=");
	rc_put_dec(mismatch);
	rc_put(" first_bad=");
	rc_put_dec(first_bad);
	rc_put(" digest=");
	rc_put_hex(digest);
	rc_put(" digest_alt=");
	rc_put_hex(digest_alt);
	rc_put("\n");
	rc_sys3(64, 1, (long)rc_out, (long)rc_len);
	return (fail_ref || fail_alt || mismatch || digest != digest_alt) ? 1 : 0;
}

void _start(void) __attribute__((noreturn));
void _start(void)
{
	rc_sys3(94, rc_main(), 0, 0); /* exit_group */
	for (;;) {
	}
}
