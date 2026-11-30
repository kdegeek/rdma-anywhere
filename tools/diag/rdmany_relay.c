// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * rdmany_relay - hold this host's node of a routed fabric and pass frames on.
 *
 *   rdmany_relay [-u microseconds] [-s seconds] [-q]
 *
 * A host that sits between two others on a ring of cables passes on the
 * bursts that are not for it (rdmany/engine/link_route.c). Every process that uses
 * the library on routed links does that while it polls; this tool is for a
 * host that runs no such process (it is no rank of the application), and for
 * the tests. It opens the node named by RDMANY_NODE on the cables of the
 * backend named by RDMANY_BACKEND ("sim-route", "tb-route") and moves frames until
 * it gets a signal (or for -s seconds), then prints what it carried.
 *
 *   -u N   sleep N microseconds between passes (default 0: poll without pause,
 *          which takes a processor and adds the least delay)
 *   -q     no report at the end
 *
 * One process holds a host's cables: do not run it beside an application that
 * uses the same cables.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/backend.h"
#include "rdmany/link_route.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

int main(int argc, char **argv)
{
	long pause_us = 0, seconds = 0;
	int quiet = 0, opt;

	while ((opt = getopt(argc, argv, "u:s:q")) != -1) {
		if (opt == 'u')
			pause_us = atol(optarg);
		else if (opt == 's')
			seconds = atol(optarg);
		else if (opt == 'q')
			quiet = 1;
		else {
			fprintf(stderr, "usage: rdmany_relay [-u microseconds] [-s seconds] [-q]\n");
			return 2;
		}
	}
	const struct rdmany_link_ops *lower = rdmany_route_lower_default();
	if (!lower) {
		fprintf(stderr, "rdmany_relay: RDMANY_BACKEND must name a routed backend (sim-route, tb-route)\n");
		return 2;
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);
	int rc = rdmany_route_acquire(lower);
	if (rc) {
		fprintf(stderr, "rdmany_relay: the node does not open: %s\n", strerror(-rc));
		return 1;
	}
	struct rdmany_route_stats st;
	rdmany_route_get_stats(&st);
	if (!quiet) {
		printf("I relay node=%u cables=%d\n", st.node, st.ncables);
		fflush(stdout);
	}
	struct timespec nap = { pause_us / 1000000, (pause_us % 1000000) * 1000L }, t0, now;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (unsigned spins = 0; !g_stop; spins++) {
		int moved = rdmany_route_pump();
		if (pause_us)
			nanosleep(&nap, NULL);
		else if (!moved)
			rdmany_arch_pause();
		if (seconds && (spins & 0x3FF) == 0) {
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec - t0.tv_sec >= seconds)
				break;
		}
	}
	rdmany_route_get_stats(&st);
	if (!quiet)
		for (int i = 0; i < st.ncables; i++) {
			const struct rdmany_route_cable_stats *c = &st.cable[i];
			printf("R relay cable=%d lower=%s dead=%d rx_frames=%llu passed_bursts=%llu passed_frames=%llu sent_bursts=%llu "
			       "drop_junk=%llu drop_unrouted=%llu drop_nolink=%llu drop_noroute=%llu drop_ttl=%llu drop_own=%llu "
			       "drop_pool=%llu resync=%llu\n", i, c->lower, c->dead, (unsigned long long)c->rx_frames,
			       (unsigned long long)c->transit_units, (unsigned long long)c->transit_frames,
			       (unsigned long long)c->tx_units, (unsigned long long)c->drop_junk,
			       (unsigned long long)c->drop_unrouted, (unsigned long long)c->drop_noport,
			       (unsigned long long)c->drop_noroute, (unsigned long long)c->drop_ttl, (unsigned long long)c->drop_loop,
			       (unsigned long long)c->drop_pool, (unsigned long long)c->resync);
		}
	rdmany_route_release();
	return 0;
}
