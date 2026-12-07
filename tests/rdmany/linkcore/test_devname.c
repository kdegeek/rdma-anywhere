// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_devname.c - the RDMA device names of rdmany_tb's Thunderbolt positions, in user space.
 *
 * The rule and its self-test are main.c's lines from "BEGIN rdmanyk_devname" to "END rdmanyk_devname", compiled here as they
 * stand (the Makefile cuts them out of main.c into devname_part.c) with the testing build's switches: the same cases
 * as the parameter devname_test of a module built with make TESTING=1, with no module loaded.
 *
 *   test_devname [--by-order] [all | <case>]
 *
 * --by-order: devname_by_order, the names by order of before ("rdmany%d"); both-orders must then fail with "the
 * names follow the order of cabling" (make check runs it so). Exit 0: every case run passed; 1: one failed.
 */
#include "kshim.h"

#include "devname_part.c"

int main(int argc, char **argv)
{
	static char out[8192];
	const char *only = "all";
	unsigned int failed;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--by-order"))
			rdmanyk_devname_by_order = true;
		else
			only = argv[i];
	}
	failed = rdmanyk_devname_selftest(only, out, sizeof(out));
	fputs(out, stdout);
	return failed ? 1 : 0;
}
