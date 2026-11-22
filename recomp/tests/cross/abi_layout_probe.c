/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The ABI layout probe of rc_cross: compiled, never linked, for
 * x86_64-linux-gnu and aarch64-linux-gnu with the module flags of recomp/module_flags.txt, so
 * rc_abi.h has the layout of rc-codegen's build (rc_abi_layout.h, 58 asserts) on both Linux
 * triples, whichever one the test host is. Freestanding: only clang's own <stddef.h> and
 * <stdint.h>, no sysroot.
 */
#include "rc_abi.h"
#include "rc_abi_layout.h"

/* Both triples are LP64: the pointer fields of RcEe, RcModule and RcHostApi are 8 bytes. */
_Static_assert(sizeof(void *) == 8, "64-bit hosts only");
_Static_assert(_Alignof(rc_u128) == 16, "rc_u128 is 16-byte aligned");

const unsigned rc_abi_layout_probe_size = (unsigned)sizeof(RcEe);
