// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_bridge_state - what the provider sees of macOS's Thunderbolt Bridge on this Mac, and the line it would
 * print at the first device opened (providers/rdmany/rdmany_bridge.h). Reads only; needs no privilege.
 *
 *   rdmany_bridge_state        one line per Thunderbolt port, then the verdict and the line, if any
 *   exit status                0 quiet, 1 a bridge joins two or more active ports, 2 frames circulate, 3 the system
 *                              could not be read
 *
 * Built by hand on a Mac:
 *   cc -O2 -Wall -Iproviders/rdmany tools/rdmany_bridge_state.c providers/rdmany/rdmany_bridge_darwin.c \
 *      -framework IOKit -framework CoreFoundation -o rdmany_bridge_state
 */
#include <stdio.h>
#include <string.h>

#include "rdmany_bridge.h"

int main(void)
{
	static const char *const verdict[] = { "quiet", "open", "storm" };
	struct rdmany_bridge_state st;
	struct rdmany_bridge_report r;
	char text[RDMANY_BRIDGE_MAX_PORTS * 96], line[RDMANY_BRIDGE_LINE_MAX];
	int err = rdmany_bridge_read(&st, 1);

	if (err) {
		fprintf(stderr, "rdmany_bridge_state: the system could not be read: %s\n", strerror(err));
		return 3;
	}
	rdmany_bridge_text(&st, text, sizeof(text));
	fputs(text, stdout);
	/* each bridge's counters as first read: broadcast and multicast frames received and sent since it was made */
	for (int i = 0; i < st.nport; i++) {
		int seen = 0;

		for (int j = 0; j < i; j++)
			seen |= !strcmp(st.port[j].bridge, st.port[i].bridge);
		if (st.port[i].bridge[0] && !seen)
			printf("%s: %llu broadcast frames received, %llu sent, since it was made\n", st.port[i].bridge,
			       (unsigned long long)st.port[i].bcast_in[0], (unsigned long long)st.port[i].bcast_out[0]);
	}
	rdmany_bridge_judge(&st, &r);
	if (st.sample_us)
		printf("verdict: %s (%llu broadcast frames a second through %s, read over %u us)\n", verdict[r.verdict],
		       (unsigned long long)r.rate, r.bridge[0] ? r.bridge : "no bridge", st.sample_us);
	else
		printf("verdict: %s (one read: no bridge joins two active ports that are not private)\n", verdict[r.verdict]);
	if (rdmany_bridge_line(&r, line, sizeof(line)) > 0)
		printf("rdmany: %s\n", line);
	return (int)r.verdict;
}
