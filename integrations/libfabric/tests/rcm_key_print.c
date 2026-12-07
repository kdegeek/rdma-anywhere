// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rcm_key_print.c - the connection manager's cable key and end for each device named, from its own seam
 * (rdmany/cm/rcm_sys_rdmacore.c, rcm_sys_facts), for tests/run-proof-rows.sh soft (key-equal): the plug-in's key
 * (rdmany_verbs.c, rdfi_cable_key) must be the same, byte for byte. Prints one line per device, in the plug-in's
 * testing line's form: device <name>: cable key "<key>" end <end>. Exit 0 when every device was found and has a key.
 *
 *   cc -I<rdma-core build>/include -I rdmany/cm -o rcm_key_print rcm_key_print.c rdmany/cm/rcm_sys_rdmacore.c \
 *      <the distribution's libibverbs.so.1>
 */
#include <stdio.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "rcm_sys.h"

int main(int argc, char **argv)
{
	struct ibv_device **list;
	int n, i, a, bad = 0;

	list = ibv_get_device_list(&n);
	if (!list) {
		fprintf(stderr, "rcm_key_print: no device list\n");
		return 1;
	}
	for (a = 1; a < argc; a++) {
		struct rcm_facts f;

		for (i = 0; i < n && strcmp(ibv_get_device_name(list[i]), argv[a]); i++)
			;
		if (i == n || rcm_sys_facts(list[i], NULL, &f)) {
			printf("device %s: %s\n", argv[a], i == n ? "not found" : "no facts");
			bad = 1;
			continue;
		}
		printf("device %s: cable key \"%s\" end %u\n", argv[a], f.key, f.end);
	}
	ibv_free_device_list(list);
	return bad;
}
