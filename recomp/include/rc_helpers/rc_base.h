/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc_base.h -- common definitions for generated code: inlining, tail calls, sign extension,
 * the control-flow macros of the call and unwind protocol and
 * the timing model (4.5).
 *
 * Freestanding C11 for clang (GCC 15 works too). Every operation is written on unsigned types
 * with explicit sign extension and masked shifts, so generated code has no undefined
 * behaviour. Two implementation-defined conversions are relied on, as clang and GCC define
 * them on every target we build: unsigned to signed conversion wraps modulo 2^N, and >> of a
 * negative signed value is an arithmetic shift.
 */
#ifndef RC_BASE_H
#define RC_BASE_H

#include "../rc_abi.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "rc_helpers: the host must be little-endian, like the EE"
#endif

#define RC_INLINE static inline __attribute__((always_inline))
#define RC_LIKELY(x) __builtin_expect(!!(x), 1)
#define RC_UNLIKELY(x) __builtin_expect(!!(x), 0)

/* A guaranteed tail call between functions of type RcUnit (checked: a real tail jump on
 * arm64 macOS, x64 Windows and Linux). Without musttail the call still works, but each
 * cross-unit jump then keeps a native frame until the next return. */
#if defined(__has_attribute)
#if __has_attribute(musttail)
#define RC_TAILCALL(f, c, e, d) __attribute__((musttail)) return (f)((c), (e), (d))
#endif
#endif
#ifndef RC_TAILCALL
#define RC_TAILCALL(f, c, e, d) return (f)((c), (e), (d))
#endif

/* The module marker is defined by generated code itself, never
 * here: the rc tools and the runtime must not contain its bytes. */

RC_INLINE uint64_t rc_sx8(uint32_t x) { return (uint64_t)(int64_t)(int8_t)(uint8_t)x; }
RC_INLINE uint64_t rc_sx16(uint32_t x) { return (uint64_t)(int64_t)(int16_t)(uint16_t)x; }
RC_INLINE uint64_t rc_sx32(uint32_t x) { return (uint64_t)(int64_t)(int32_t)x; }

/* A fatal diagnostic: generated code charges the budget first and returns right after this. */
RC_INLINE void rc_fatal(RcEe *c, uint32_t pc, uint32_t code)
{
	c->pc = pc | RC_PC_UNWIND;
	c->api->fatal(c, pc, code);
}

/* Checkpoint: before a backward branch edge, a call, every JR (jr $ra
 * included) and JALR, and the transfer that ends a branch-in-slot pair. target is the guest PC
 * execution continues at. The host may unwind by changing c->pc. */
#define RC_CHECKPOINT(c, target)                                                    \
	do {                                                                            \
		if ((c)->budget < 0) {                                                      \
			(c)->pc = (target);                                                     \
			(c)->api->checkpoint(c);                                                \
			if ((c)->pc != (uint32_t)(target))                                      \
				return;                                                             \
		}                                                                           \
	} while (0)

/* A direct call of a translated function: unit function u, unit-local entry e, guest target
 * address t, return address r. After the callee returns, execution continues here only if
 * the guest returned to r (jr $ra with the expected link); otherwise the frame unwinds. */
#define RC_CALL(c, u, e, t, r, depth)                                               \
	do {                                                                            \
		if ((depth) >= RC_MAX_DEPTH) {                                              \
			(c)->pc = (t) | RC_PC_UNWIND;                                           \
			return;                                                                 \
		}                                                                           \
		u((c), (e), (depth) + 1u);                                                  \
		if ((c)->pc != (uint32_t)(r))                                               \
			return;                                                                 \
	} while (0)

/* A call through the module dispatcher (JALR, or JAL to an address that is not code). */
#define RC_CALL_DISPATCH(c, disp, t, from, r, depth)                                \
	do {                                                                            \
		(c)->pc = (t);                                                              \
		(c)->xfer_from = (from);                                                    \
		if ((depth) >= RC_MAX_DEPTH) {                                              \
			(c)->pc = (t) | RC_PC_UNWIND;                                           \
			return;                                                                 \
		}                                                                           \
		disp((c), (uint16_t)RC_XFER_CALL, (depth) + 1u);                            \
		if ((c)->pc != (uint32_t)(r))                                               \
			return;                                                                 \
	} while (0)

#if defined(RC_TRACE) && RC_TRACE
#define RC_TRACE_BLOCK(c, pc) ((c)->api->trace_block((c), (pc)))
#else
#define RC_TRACE_BLOCK(c, pc) ((void)0)
#endif

#endif /* RC_BASE_H */
