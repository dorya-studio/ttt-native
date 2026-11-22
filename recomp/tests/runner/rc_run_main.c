/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rc-run MODULE PROGRAM.elf [--quantum N] [--unwind] [--max-checkpoints N] [--protect-text]
 *
 * Runs a module built from one of our test programs on the tiny host runner and prints the
 * stop reason, counters and the final registers. For fixtures only (rc_run.h).
 */
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rc_run.h"

static const char *reason_name(int r)
{
	switch (r) {
	case RC_RUN_EXIT: return "exit";
	case RC_RUN_RETURN: return "return";
	case RC_RUN_MISS: return "miss";
	case RC_RUN_FATAL: return "fatal";
	case RC_RUN_LIMIT: return "limit";
	case RC_RUN_BAD_SYSCALL: return "bad-syscall";
	default: return "?";
	}
}

int main(int argc, char **argv)
{
	setlocale(LC_ALL, "C");
	RcRunConfig cfg;
	memset(&cfg, 0, sizeof cfg);
	if (argc < 3 || strcmp(argv[1], "--help") == 0) {
		fprintf(stderr, "usage: rc-run MODULE PROGRAM.elf [--quantum N] [--unwind] [--max-checkpoints N] [--protect-text]\n");
		return 2;
	}
	for (int i = 3; i < argc; ++i) {
		if (strcmp(argv[i], "--quantum") == 0 && i + 1 < argc)
			cfg.quantum = strtoll(argv[++i], NULL, 0);
		else if (strcmp(argv[i], "--max-checkpoints") == 0 && i + 1 < argc)
			cfg.max_checkpoints = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (strcmp(argv[i], "--unwind") == 0)
			cfg.unwind_every_checkpoint = 1;
		else if (strcmp(argv[i], "--protect-text") == 0)
			cfg.protect_text = 1;
		else {
			fprintf(stderr, "rc-run: unknown argument %s\n", argv[i]);
			return 2;
		}
	}
	RcRun *r = rc_run_create();
	if (r == NULL) {
		fprintf(stderr, "rc-run: out of memory\n");
		return 1;
	}
	RcRunResult res;
	if (rc_run_load_module(r, argv[1]) != 0 || rc_run_load_elf(r, argv[2]) != 0 || rc_run_go(r, &cfg, 0, &res) != 0) {
		fprintf(stderr, "rc-run: %s\n", rc_run_error(r));
		rc_run_destroy(r);
		return 1;
	}
	printf("reason=%s exit_code=%u checkpoints=%u dispatches=%u cycles8=%llu slow_reads=%u slow_writes=%u\n",
	       reason_name(res.reason), res.exit_code, res.checkpoints, res.dispatches,
	       (unsigned long long)res.cycles8, res.slow_reads, res.slow_writes);
	if (res.reason == RC_RUN_MISS)
		printf("miss target=0x%08x from=0x%08x kind=%u\n", res.miss_target, res.miss_from, res.miss_kind);
	if (res.reason == RC_RUN_FATAL)
		printf("fatal pc=0x%08x code=%u\n", res.fatal_pc, res.fatal_code);
	const RcEe *c = rc_run_ctx(r);
	for (int k = 1; k < 32; ++k)
		printf("r%-2d %016llx %016llx\n", k, (unsigned long long)c->gpr[k].hi, (unsigned long long)c->gpr[k].lo);
	printf("hi  %016llx %016llx\nlo  %016llx %016llx\nsa  %u\n", (unsigned long long)c->hi.hi,
	       (unsigned long long)c->hi.lo, (unsigned long long)c->lo.hi, (unsigned long long)c->lo.lo, c->sa);
	rc_run_destroy(r);
	return res.reason == RC_RUN_EXIT || res.reason == RC_RUN_RETURN ? 0 : 3;
}
