// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * rdmany_info - attach an endpoint and print what its control page says.
 *
 *   rdmany_info [-w seconds] [device-spec]
 *
 * Opens the endpoint with the default backend (RDMANY_BACKEND, RDMANY_SIM,
 * RDMANY_DEVICES), which registers a receive area for every peer slot, then
 * prints the control page registers. With -w it stays attached for that many
 * seconds and prints every change of a PEER_STATE: a second rdmany_info on the
 * peer's endpoint shows the two windows being installed. Diagnostic tool for
 * a first contact with a peer; it sends no message.
 *
 * On a routed backend (RDMANY_BACKEND=sim-route or tb-route: several hosts on cables,
 * rdmany/engine/link_route.c) a device is a virtual link, one per (cable, far node):
 * the tool first lists them all, as the verbs layer names them (rdmany0, rdmany1,
 * ...), so that a device matrix can be written from the list. "rdmany_info -l"
 * prints only that list. "rdmany_info ring [-w seconds]" opens no device: it
 * holds the node for a moment (default 1 s), listens to the other nodes'
 * beacons and prints who is on which cable and how far, with the line that
 * describes this node to integrations/jaccl/ring_matrix.py. Like every user of the cables
 * it cannot run beside another process that holds them.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/link_route.h"
#include "rdmany/transport.h"

static void on_signal(int sig)
{
	exit(128 + sig);        /* the library detaches at exit */
}

static const char *state_text(uint32_t s, char *buf, size_t n)
{
	snprintf(buf, n, "%s%s%s%s%s%s refusal=%u", s & RDMANY_PS_PRESENT ? "present " : "", s & RDMANY_PS_LINKS_CLEAN ? "links-rule-ok " : "",
		 s & RDMANY_PS_PEER_REGISTERED ? "peer-registered " : "", s & RDMANY_PS_REGISTERED ? "registered " : "",
		 s & RDMANY_PS_WINDOW ? "WINDOW " : "", s & RDMANY_PS_REVERSE ? "REVERSE " : "", RDMANY_PS_REFUSAL(s));
	return buf;
}

int main(int argc, char **argv)
{
	const struct rdmany_backend_ops *ops = rdmany_backend_default();
	char specs[16][RDMANY_SPEC_MAX], text[160];
	const char *spec = NULL;
	struct rdmany_node *node;
	struct rdmany_node_info info;
	int wait_s = 0, opt, list_only = 0;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGALRM, on_signal);
	while ((opt = getopt(argc, argv, "w:l")) != -1) {
		if (opt == 'w')
			wait_s = atoi(optarg);
		else if (opt == 'l')
			list_only = 1;
	}
	if (optind < argc)
		spec = argv[optind];
	if (spec && !strcmp(spec, "ring")) {
		const struct rdmany_link_ops *lower = rdmany_route_lower_default();
		struct rdmany_route_seen seen[64];
		struct rdmany_route_stats st;
		struct timespec t0, now;
		int rc;
		if (!lower || (rc = rdmany_route_acquire(lower))) {
			fprintf(stderr, "rdmany_info ring: needs a routed backend (RDMANY_BACKEND=sim-route or tb-route) and RDMANY_NODE\n");
			return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do {
			rdmany_route_pump();
			usleep(200);
			clock_gettime(CLOCK_MONOTONIC, &now);
		} while ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 < (wait_s ? wait_s * 1000 : 1000));
		rdmany_route_get_stats(&st);
		int n = rdmany_route_seen(seen, 64);
		unsigned next[RDMANY_ROUTE_MAX_CABLES] = { 0 };
		printf("node %u: %d cable(s)\n", st.node, st.ncables);
		for (int c = 0; c < st.ncables; c++) {
			printf("  cable %d (%s)%s:", c, st.cable[c].lower, st.cable[c].dead ? " not open" : "");
			int any = 0;
			for (int i = 0; i < n; i++) {
				if (seen[i].cable != c)
					continue;
				printf("%s node %u at %u cable(s)", any++ ? "," : "", seen[i].node, seen[i].hops);
				if (seen[i].hops == 1)
					next[c] = seen[i].node;
			}
			printf("%s\n", any ? "" : " nobody heard");
		}
		printf("  for ring_matrix.py --links: %u:", st.node);
		for (int c = 0; c < st.ncables; c++)
			if (next[c])
				printf("%s%u", c ? "," : "", next[c]);
			else
				printf("%s-", c ? "," : "");
		printf("\n");
		rdmany_route_release();
		return 0;
	}
	int ndev = ops->enumerate(specs, 16);
	int routed = strstr(ops->name, "-route") != NULL;
	if (routed || list_only) {
		/* the verbs layer names the devices in this order */
		for (int i = 0; i < ndev; i++) {
			struct rdmany_route_dev dev;
			if (routed && rdmany_route_describe(specs[i], &dev) == 0)
				printf("device rdmany%d: %s, cable %d, node %u\n", i, specs[i], dev.cable, dev.node);
			else
				printf("device rdmany%d: %s\n", i, specs[i]);
		}
		if (list_only)
			return ndev > 0 ? 0 : 1;
	}
	if (!spec) {
		if (ndev < 1) {
			fprintf(stderr, "rdmany_info: no endpoint found by the %s backend\n", ops->name);
			return 1;
		}
		spec = specs[0];
	}
	int rc = rdmany_node_open(ops, spec, &node);
	if (rc) {
		fprintf(stderr, "rdmany_info: %s: %s\n", spec, strerror(-rc));
		return 1;
	}
	rdmany_node_get_info(node, &info);
	printf("endpoint %s (%s backend): port %u, cable %u, window 2^%u, %u slot(s), caps 0x%x, direct=%d, max message %zu\n",
	       info.spec, info.backend, info.port, info.cable_id, info.window_log2, info.slots, info.caps, info.direct, info.max_msg);
	static const struct { uint32_t off; const char *name; } regs[] = {
		{ RDMANY_CTL_MAGIC, "MAGIC" }, { RDMANY_CTL_VERSION, "VERSION" }, { RDMANY_CTL_PORT, "PORT" },
		{ RDMANY_CTL_GENERATION, "GENERATION" }, { RDMANY_CTL_LAYOUT, "LAYOUT" }, { RDMANY_CTL_LINK, "LINK" },
		{ RDMANY_CTL_EVENTS, "EVENTS" }, { RDMANY_CTL_HOST_STATE, "HOST_STATE" },
	};
	uint32_t v = 0, last[RDMANY_CTL_MAX_SLOTS];
	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		rdmany_node_ctl_read(node, regs[i].off, &v);
		printf("  %-10s 0x%08x", regs[i].name, v);
		if (regs[i].off == RDMANY_CTL_LINK)
			printf("  speed code %u, width %u, clock mode %u,%s%s", RDMANY_LINK_SPEED(v), RDMANY_LINK_WIDTH(v),
			       RDMANY_LINK_CLOCK_MODE(v), v & RDMANY_LINK_UP ? " up" : " down", v & RDMANY_LINK_CLEAN ? ", link rule ok (no error counter read)" : ", REFUSED by the link rule");
		printf("\n");
	}
	for (unsigned k = 0; k < info.slots; k++) {
		uint32_t port = 0, lo = 0, hi = 0, ctrl = 0;
		rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_PORT), &port);
		rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_STATE), &last[k]);
		rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_RX_ADDR_LO), &lo);
		rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_RX_ADDR_HI), &hi);
		rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_RX_CTRL), &ctrl);
		printf("  slot %u: peer port %d, state 0x%04x (%s), my area at bus 0x%08x%08x, RX_CTRL 0x%08x\n", k,
		       port == RDMANY_PEER_NONE ? -1 : (int)port, last[k], state_text(last[k], text, sizeof(text)), hi, lo, ctrl);
	}
	/* time of one control page read: the cost of the software path */
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < 20; i++)
		rdmany_node_ctl_read(node, RDMANY_CTL_EVENTS, &v);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("  control page read: %.1f us each (20 reads)\n",
	       ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec)) / 20e3);
	for (int tick = 0; tick < wait_s * 10; tick++) {
		usleep(100000);
		for (unsigned k = 0; k < info.slots; k++) {
			rdmany_node_ctl_read(node, RDMANY_CTL_PEER(k, RDMANY_PEER_STATE), &v);
			if (v != last[k]) {
				printf("  +%.1f s slot %u: state 0x%04x (%s)\n", (tick + 1) / 10.0, k, v, state_text(v, text, sizeof(text)));
				fflush(stdout);
				last[k] = v;
			}
		}
	}
	if (routed) {
		struct rdmany_route_dev dev;
		struct rdmany_route_stats st;
		if (rdmany_route_describe(spec, &dev) == 0)
			printf("  virtual link %s: cable %d (%s), node %u, %s\n", spec, dev.cable, dev.lower, dev.node,
			       dev.hops ? "heard" : "not heard on this cable yet");
		if (rdmany_route_describe(spec, &dev) == 0 && dev.hops)
			printf("  node %u is %u cable(s) away by cable %d\n", dev.node, dev.hops, dev.cable);
		rdmany_route_get_stats(&st);
		for (int i = 0; i < st.ncables; i++)
			printf("  cable %d (%s)%s: %llu frames read, %llu bursts passed on, %llu dropped\n", i, st.cable[i].lower,
			       st.cable[i].dead ? " DEAD" : "", (unsigned long long)st.cable[i].rx_frames,
			       (unsigned long long)st.cable[i].transit_units,
			       (unsigned long long)(st.cable[i].drop_junk + st.cable[i].drop_unrouted + st.cable[i].drop_noport +
						    st.cable[i].drop_noroute + st.cable[i].drop_ttl + st.cable[i].drop_loop +
						    st.cable[i].drop_pool));
	}
	rdmany_node_close(node);
	return 0;
}
