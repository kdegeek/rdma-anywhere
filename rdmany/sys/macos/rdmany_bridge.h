/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * rdmany_bridge.h - macOS's Thunderbolt Bridge, as far as a library can go: judge what the system says of it, and
 * word one line (the Darwin side of the glue reads the system and prints: rdmany_bridge_darwin.c).
 *
 * The condition. macOS puts every Thunderbolt port's IP interface into one bridge ("Thunderbolt Bridge", bridge0)
 * and its bridge runs no spanning tree: a loop of cables through two members (two cables between two Macs, three
 * Macs in a triangle, a cable between two ports of one Mac) makes broadcast frames circle without end, at whatever
 * rate the path sustains (tens to hundreds of thousands a second). The transport does not use those interfaces,
 * but the frames go up the host's IP stack at every pass: several processor cores, and every timing spoiled.
 *
 * What a library can do. It cannot change an interface (root can: the tool rdmany_tb_bridge). It can read, with no
 * privilege, which bridge holds which Thunderbolt ports, whether a member is marked private (a private member
 * never forwards to another private member: the loop is cut), whether a port's link is up, and how many broadcast
 * frames the bridge receives. From those it says one line, once per process, at the first device opened, and only
 * in two cases:
 *
 *   RDMANY_BRIDGE_STORM   frames circulate now: a bridge holds two or more Thunderbolt ports that are active and
 *                         not private, and its count of broadcast and multicast frames (received or sent, the
 *                         larger) rose at RDMANY_BRIDGE_STORM_PPS or more between two reads;
 *   RDMANY_BRIDGE_OPEN    a bridge holds two or more Thunderbolt ports that are active and not private, and
 *                         nothing circulates now: a chain of Macs through this one, or a loop about to start.
 *
 * It says nothing in every other case, and in particular on a single cable: one active port cannot close a loop
 * through this Mac. The second read is made only when the first shows two such ports, so a Mac with one cable, or
 * with its ports out of the bridge, pays the first read alone (a few system calls). RDMANY_BRIDGE_CHECK=0 skips
 * both reads and the line.
 *
 * What it does not see: a loop that passes through other Macs' bridges only. A Mac on one cable beside such a
 * loop receives its frames and says nothing; the Macs of the loop say it.
 *
 * In a header of its own so that a test reaches it without rdma-core and off a Mac (tests/rdmany/verbs).
 */
#ifndef RDMANY_BRIDGE_H
#define RDMANY_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RDMANY_BRIDGE_MAX_PORTS	16	/* Thunderbolt ports of one Mac that are looked at */
#define RDMANY_BRIDGE_NAME_MAX	16	/* an interface's name, its terminator included (IFNAMSIZ) */
#define RDMANY_BRIDGE_LINE_MAX	1280	/* the line, its terminator included: a full table of the longest names fits */
#define RDMANY_BRIDGE_STORM_PPS	2000	/* broadcast frames a second through a bridge: a storm. A quiet link
					 * carries a few a second; the slowest loop measured carried 48,000. */
#define RDMANY_BRIDGE_SAMPLE_US	10000	/* between the two reads: 20 frames at the threshold, 480 at 48,000 a second */

/* One Thunderbolt port of this Mac, as the system shows it. */
struct rdmany_bridge_port {
	char name[RDMANY_BRIDGE_NAME_MAX];	/* its IP interface: "en2" */
	char bridge[RDMANY_BRIDGE_NAME_MAX];	/* the bridge that holds it: "bridge0"; empty: none */
	uint8_t is_private;			/* marked private in that bridge */
	uint8_t active;				/* its link is up: a host that speaks IP over the cable is at the far end */
	uint64_t bcast_in[2];			/* broadcast and multicast frames its bridge had received, at each read */
	uint64_t bcast_out[2];			/* and had sent: a loop moves one or both, a program's unicast traffic
						 * over the bridge moves neither */
};

struct rdmany_bridge_state {
	int nport;
	struct rdmany_bridge_port port[RDMANY_BRIDGE_MAX_PORTS];
	uint32_t sample_us;			/* the time between the two reads; 0: one read only */
};

enum rdmany_bridge_verdict {
	RDMANY_BRIDGE_QUIET = 0,
	RDMANY_BRIDGE_OPEN,
	RDMANY_BRIDGE_STORM,
};

struct rdmany_bridge_report {
	enum rdmany_bridge_verdict verdict;
	char bridge[RDMANY_BRIDGE_NAME_MAX];	/* the bridge the verdict is about */
	int nopen;				/* its Thunderbolt ports that are active and not private */
	const struct rdmany_bridge_port *open[RDMANY_BRIDGE_MAX_PORTS];
	uint64_t rate;				/* broadcast frames a second, when two reads were made: what one look of
						 * RDMANY_BRIDGE_SAMPLE_US saw, scaled. A storm's rate swings several-fold
						 * from one second to the next, so this is an order of magnitude and never
						 * a measurement (on the bench: 311,000 by this look where one-second
						 * averages read 81,000 to 140,000) */
};

static inline int rdmany_bridge_port_open(const struct rdmany_bridge_port *p)
{
	return p->bridge[0] && p->active && !p->is_private;
}

/* How many ports of the bridge of port `i` could forward to one another; counted once per bridge, at the bridge's
 * first port of the list. */
static inline int rdmany_bridge_open_ports(const struct rdmany_bridge_state *st, int i,
					   const struct rdmany_bridge_port **out)
{
	int n = 0;

	for (int j = 0; j < st->nport; j++) {
		const struct rdmany_bridge_port *p = &st->port[j];

		if (strcmp(p->bridge, st->port[i].bridge))
			continue;
		if (j < i)
			return 0;	/* this bridge was counted at an earlier port */
		if (rdmany_bridge_port_open(p)) {
			if (out)
				out[n] = p;
			n++;
		}
	}
	return n;
}

/* Does the first read warrant the second? Only a bridge with two or more open ports can circulate frames through
 * this Mac. */
static inline int rdmany_bridge_wants_sample(const struct rdmany_bridge_state *st)
{
	for (int i = 0; i < st->nport && i < RDMANY_BRIDGE_MAX_PORTS; i++)
		if (st->port[i].bridge[0] && rdmany_bridge_open_ports(st, i, NULL) >= 2)
			return 1;
	return 0;
}

/* The verdict: the bridge with a storm if there is one, else the bridge with the most open ports (two at least),
 * else quiet. */
static inline void rdmany_bridge_judge(const struct rdmany_bridge_state *st, struct rdmany_bridge_report *r)
{
	memset(r, 0, sizeof(*r));
	for (int i = 0; i < st->nport && i < RDMANY_BRIDGE_MAX_PORTS; i++) {
		const struct rdmany_bridge_port *open[RDMANY_BRIDGE_MAX_PORTS];
		const struct rdmany_bridge_port *p = &st->port[i];
		uint64_t rate = 0;
		int n, storm;

		if (!p->bridge[0])
			continue;
		n = rdmany_bridge_open_ports(st, i, open);
		if (n < 2)
			continue;
		/* a counter that went backwards (the bridge was made again between the reads) is no rate */
		if (st->sample_us && p->bcast_in[1] >= p->bcast_in[0] && p->bcast_out[1] >= p->bcast_out[0]) {
			uint64_t in = p->bcast_in[1] - p->bcast_in[0], out = p->bcast_out[1] - p->bcast_out[0];

			rate = (in > out ? in : out) * 1000000ull / st->sample_us;
		}
		storm = rate >= RDMANY_BRIDGE_STORM_PPS;
		if (r->verdict == RDMANY_BRIDGE_STORM && (!storm || rate <= r->rate))
			continue;
		if (r->verdict == RDMANY_BRIDGE_OPEN && !storm && n <= r->nopen)
			continue;
		r->verdict = storm ? RDMANY_BRIDGE_STORM : RDMANY_BRIDGE_OPEN;
		snprintf(r->bridge, sizeof(r->bridge), "%s", p->bridge);
		r->nopen = n;
		memcpy(r->open, open, sizeof(open[0]) * (size_t)n);
		r->rate = rate;
	}
}

/* "en2 and en3", "en1, en2 and en6" */
static inline void rdmany_bridge_names(const struct rdmany_bridge_report *r, char *buf, size_t size)
{
	size_t at = 0;

	buf[0] = '\0';
	for (int i = 0; i < r->nopen && at < size; i++)
		at += (size_t)snprintf(buf + at, size - at, "%s%s", i == 0 ? "" : i == r->nopen - 1 ? " and " : ", ",
				       r->open[i]->name);
}

/* A rate as the line gives it: two significant digits, since it is an order of magnitude (struct
 * rdmany_bridge_report, rate). */
static inline uint64_t rdmany_bridge_round(uint64_t rate)
{
	uint64_t unit = 1;

	while (rate / unit >= 100)
		unit *= 10;
	return (rate + unit / 2) / unit * unit;
}

/* The line for the verdict, without "rdmany: " and without a newline; empty when there is nothing to say. Returns
 * its length. It names interfaces and nothing else of the host. The commands it gives: `ifconfig <bridge> destroy`
 * stops the forwarding at once and lasts until a restart or until a new network interface appears (the system makes
 * the bridge again from its stored definition); `rdmany_tb_bridge free` takes the ports out of that definition.
 * (Apple's ifconfig has no word for the private flag: only rdmany_tb_bridge sets it.) */
static inline int rdmany_bridge_line(const struct rdmany_bridge_report *r, char *buf, size_t size)
{
	char names[RDMANY_BRIDGE_MAX_PORTS * (RDMANY_BRIDGE_NAME_MAX + 6)];

	buf[0] = '\0';
	if (r->verdict == RDMANY_BRIDGE_QUIET)
		return 0;
	rdmany_bridge_names(r, names, sizeof(names));
	if (r->verdict == RDMANY_BRIDGE_STORM)
		return snprintf(buf, size,
				"macOS's Thunderbolt Bridge (%s) is circulating broadcast frames between this Mac's "
				"Thunderbolt ports %s, of the order of %llu a second (a %u ms look): a loop of cables. It "
				"loads this Mac and spoils "
				"every timing. Stop it now: sudo ifconfig %s destroy (it returns at a restart or when a "
				"cable is plugged in). To take the ports out of it: sudo rdmany_tb_bridge free (docs/install-macos.md, section 7). "
				"RDMANY_BRIDGE_CHECK=0 silences this line.",
				r->bridge, names, (unsigned long long)rdmany_bridge_round(r->rate),
				(unsigned int)(RDMANY_BRIDGE_SAMPLE_US / 1000), r->bridge);
	return snprintf(buf, size,
			"macOS's Thunderbolt Bridge (%s) joins this Mac's active Thunderbolt ports %s: a loop of cables "
			"through them would circulate broadcast frames without end (none seen now). To take the ports "
			"out of it: sudo rdmany_tb_bridge free (docs/install-macos.md, section 7). "
			"RDMANY_BRIDGE_CHECK=0 silences this line.",
			r->bridge, names);
}

/* The state for a tool, one port a line: "en2: in bridge0, active, forwards" ... Returns the length written. */
static inline int rdmany_bridge_text(const struct rdmany_bridge_state *st, char *buf, size_t size)
{
	size_t at = 0;

	buf[0] = '\0';
	if (st->nport == 0)
		return snprintf(buf, size, "no Thunderbolt port's IP interface on this host\n");
	for (int i = 0; i < st->nport && i < RDMANY_BRIDGE_MAX_PORTS && at < size; i++) {
		const struct rdmany_bridge_port *p = &st->port[i];

		if (!p->bridge[0])
			at += (size_t)snprintf(buf + at, size - at, "%s: in no bridge, %s\n", p->name,
					       p->active ? "active" : "not active");
		else
			at += (size_t)snprintf(buf + at, size - at, "%s: in %s, %s, %s\n", p->name, p->bridge,
					       p->active ? "active" : "not active",
					       p->is_private ? "private (forwards to no other private port)" :
					       "forwards to the bridge's other ports");
	}
	return (int)at;
}

/* ---- the Darwin side (rdmany_bridge_darwin.c) ------------------------------------------------- */

/* Reads this Mac's Thunderbolt ports and the bridges that hold them. With `sample`, and when the first read shows a
 * bridge with two or more open ports, waits RDMANY_BRIDGE_SAMPLE_US and reads the bridges' counters again. 0, or an
 * errno value when the system could not be read (the state is then empty). Changes nothing. */
int rdmany_bridge_read(struct rdmany_bridge_state *st, int sample);

/* The check of a process: reads, judges, and prints the line on the error stream, once. Nothing when
 * RDMANY_BRIDGE_CHECK=0, and nothing after the first call. */
void rdmany_bridge_check_once(void);

#endif /* RDMANY_BRIDGE_H */
