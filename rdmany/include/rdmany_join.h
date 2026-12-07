/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rdmany_join.h - the glue's choice between separate links and one link over several cable positions that face
 * one host (provider.c): what the settings ask, the refusals, the order of the cables and the lines, as functions
 * of what the system says of each position (rdmany_sys_cable_facts).
 *
 * The choice. By default every cable position is a device of its own with a link of its own, rdma-core's norm of
 * one device per port. RDMANY_JOIN_DEVICES=rdmany0,rdmany1 asks for one link over the cables of those devices:
 * the engine's striped link over every cable's lanes ("+" spec, link_stripe.c). A join is refused, and the
 * devices keep separate links, only where the system's facts prove that the positions face different hosts:
 *   - a position with no host cabled;
 *   - two positions whose far ends announce a different vendor or model (both known);
 *   - a device named twice; and two positions on the same two domains, which the link could not tell apart.
 * Anything else is let through, because nothing the systems report tells one host from another: a host with
 * several host interfaces (any Mac, an AMD host with two routers) shows another domain UUID on each cable, and
 * Linux learns of a Mac only its vendor and model. The wire decides then: the stripe's lane word names each cable
 * (struct rdmany_link_end fabric), and a cable whose far end is not the peer's carries nothing, with a line from the link.
 *
 * RDMANY_JOIN=auto, joining by itself the positions that face one host, waits for a host identifier on the wire:
 * each end would announce its host (both systems have one: GID 0's interface identifier), which the hello
 * cannot carry today (48 bytes, all used: wire.h), so it needs a format extension agreed with the macOS side.
 * Until then the setting is answered with a line and separate links.
 *
 * The order. Both ends must rank the cables of a joined link alike (the lane word compares the peer's cable of
 * each rank with this end's). The glue ranks them by the cable's key, "<lower domain UUID>|<higher>" as the links
 * write it: the key both ends compute, the one the Mac link's list is sorted by (tb_link_macos.c, tbk_scan), and
 * whose hash is the cable's name on the wire.
 *
 * In a header of its own so that a test reaches it without rdma-core (tests/rdmany/verbs).
 */
#ifndef RDMANY_JOIN_H
#define RDMANY_JOIN_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RDMANY_JOIN_MAX		4	/* cables of one joined link: what the stripe's lane word names (TB_LW_CABLES) */
#define RDMANY_JOIN_NAME_MAX	64	/* a device's name, its terminator included (IBV_SYSFS_NAME_MAX) */
#define RDMANY_JOIN_KEY_MAX	84	/* a cable's key: two UUIDs as text and a bar */
#define RDMANY_JOIN_LABEL_MAX	80	/* "rdmany0+rdmany1", cut if longer (the link table's label, rdmany_links.h) */
#define RDMANY_JOIN_LINE_MAX	640

/* What the system says of one cable position, as rdmany_sys_cable_facts fills it; dev is the glue's. */
struct rdmany_join_pos {
	char dev[RDMANY_JOIN_NAME_MAX];		/* the device's name */
	int present;				/* a host is cabled at this position */
	uint32_t peer_vendor, peer_device;	/* the far end's vendor and model as it announces them; 0 and 0: not known */
	char peer[48];				/* the far end as the system knows it (Linux: its domain UUID), for lines */
	char key[RDMANY_JOIN_KEY_MAX];		/* the cable's key both ends compute: the order of a join */
	uint32_t cable_id;			/* the cable's name on the wire, for lines */
	unsigned int end, peer_end;		/* this end and the far end, as rdmany_sys_context_init numbers them */
};

/* The process's choice, made at its first bind. n == 0: separate links. */
struct rdmany_join {
	int n;
	char member[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX];	/* the joined devices, in the link's order */
	char label[RDMANY_JOIN_LABEL_MAX];			/* their names joined by '+' */
};

enum { RDMANY_JOIN_SEPARATE = 0, RDMANY_JOIN_TRY = 1 };

/*
 * What the settings ask, before any device is looked at. RDMANY_JOIN_TRY: the n names of RDMANY_JOIN_DEVICES are
 * in names[], in the order given. RDMANY_JOIN_SEPARATE: line[cap] says why (the line the process prints, without
 * its "rdmany: "). `routed`: the process routes (RDMANY_NODE), and the route layer cannot run over a joined link.
 */
static inline int rdmany_join_select(const char *list, const char *join, int routed,
				     char names[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX], int *n, char *line, size_t cap)
{
	const char *v = list;
	int k = 0;

	*n = 0;
	if (!list || !*list) {
		if (join && !strcmp(join, "auto"))
			snprintf(line, cap, "separate links: RDMANY_JOIN=auto is not built: automatic joining waits for a host "
				 "identifier on the wire (each end announcing its host); RDMANY_JOIN_DEVICES=<device>,<device> "
				 "joins named devices");
		else if (join && *join && strcmp(join, "off"))
			snprintf(line, cap, "separate links: RDMANY_JOIN_DEVICES is not set (and RDMANY_JOIN=%s is neither "
				 "'off' nor 'auto')", join);
		else
			snprintf(line, cap, "separate links: RDMANY_JOIN_DEVICES is not set");
		return RDMANY_JOIN_SEPARATE;
	}
	if (routed) {
		snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: this process routes (RDMANY_NODE), and the route layer "
			 "cannot run over a joined link; separate links");
		return RDMANY_JOIN_SEPARATE;
	}
	for (;;) {
		size_t len = strcspn(v, ",");

		if (!len) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: '%s' has an empty entry; separate links", list);
			return RDMANY_JOIN_SEPARATE;
		}
		if (len >= RDMANY_JOIN_NAME_MAX) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: '%.*s...' is longer than a device's name; separate "
				 "links", 16, v);
			return RDMANY_JOIN_SEPARATE;
		}
		if (k == RDMANY_JOIN_MAX) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: it names more than %d devices, the most one link "
				 "joins; separate links", RDMANY_JOIN_MAX);
			return RDMANY_JOIN_SEPARATE;
		}
		memcpy(names[k], v, len);
		names[k][len] = '\0';
		for (int i = 0; i < k; i++)
			if (!strcmp(names[i], names[k])) {
				snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: %s is named twice; separate links", names[k]);
				return RDMANY_JOIN_SEPARATE;
			}
		k++;
		v += len;
		if (!*v)
			break;
		v++;	/* the comma */
	}
	if (k < 2) {
		snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: it names one device (%s), and a join needs two or more; "
			 "separate links", names[0]);
		return RDMANY_JOIN_SEPARATE;
	}
	*n = k;
	line[0] = '\0';
	return RDMANY_JOIN_TRY;
}

/* "vendor 0xa27 device 0xa (peer <id>)", or as much of it as is known. */
static inline void rdmany_join_far(const struct rdmany_join_pos *p, char *out, size_t cap)
{
	int at = 0;

	if (p->peer_vendor || p->peer_device)
		at = snprintf(out, cap, "vendor %#x device %#x", (unsigned int)p->peer_vendor, (unsigned int)p->peer_device);
	else
		at = snprintf(out, cap, "a host of unknown vendor and model");
	if (p->peer[0] && at >= 0 && (size_t)at < cap)
		snprintf(out + at, cap - (size_t)at, " (peer %s)", p->peer);
}

/*
 * The refusals that the facts can prove (the header comment). 0: the join may go on, the wire deciding the rest;
 * -1: refused, line[cap] says why (without "rdmany: ").
 */
static inline int rdmany_join_check(const struct rdmany_join_pos *p, int n, char *line, size_t cap)
{
	char a[128], b[128];
	int known = -1;

	for (int i = 0; i < n; i++)
		if (!p[i].present) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: %s faces no host (nothing is cabled at that "
				 "position); separate links", p[i].dev);
			return -1;
		}
	for (int i = 0; i < n; i++) {
		if (!p[i].peer_vendor && !p[i].peer_device)
			continue;
		if (known < 0) {
			known = i;
			continue;
		}
		if (p[i].peer_vendor != p[known].peer_vendor || p[i].peer_device != p[known].peer_device) {
			rdmany_join_far(&p[known], a, sizeof(a));
			rdmany_join_far(&p[i], b, sizeof(b));
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: %s faces %s, %s faces %s: different hosts; separate "
				 "links", p[known].dev, a, p[i].dev, b);
			return -1;
		}
	}
	for (int i = 0; i < n; i++)
		for (int k = i + 1; k < n; k++)
			if (!strcmp(p[i].key, p[k].key)) {
				snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: %s and %s join the same two domains (%s), and the "
					 "link could not tell their cables apart; separate links", p[i].dev, p[k].dev, p[i].key);
				return -1;
			}
	return 0;
}

/* order[] gets the positions' indexes in the link's order: by the cable's key (the header comment); stable. */
static inline void rdmany_join_order(const struct rdmany_join_pos *p, int n, int order[])
{
	for (int i = 0; i < n; i++) {
		int k = i;

		for (; k > 0 && strcmp(p[order[k - 1]].key, p[i].key) > 0; k--)
			order[k] = order[k - 1];
		order[k] = i;
	}
}

/* Appends to buf[cap] at *at, which stays on the terminator whatever is cut. */
static inline void rdmany_join_cat(char *buf, size_t cap, size_t *at, const char *s)
{
	size_t len = strlen(s);

	if (*at + 1 >= cap)
		return;
	if (len > cap - 1 - *at)
		len = cap - 1 - *at;
	memcpy(buf + *at, s, len);
	*at += len;
	buf[*at] = '\0';
}

/* The join accepted: j gets its members in the link's order and its label, line[cap] the line that says so. */
static inline void rdmany_join_accept(struct rdmany_join *j, const struct rdmany_join_pos *p, int n,
				      const int order[], char *line, size_t cap)
{
	const struct rdmany_join_pos *first = &p[order[0]];
	char part[160];
	size_t at = 0, lat = 0;

	memset(j, 0, sizeof(*j));
	for (int i = 0; i < n; i++) {
		snprintf(j->member[i], sizeof(j->member[i]), "%s", p[order[i]].dev);
		if (i)
			rdmany_join_cat(j->label, sizeof(j->label), &lat, "+");
		rdmany_join_cat(j->label, sizeof(j->label), &lat, p[order[i]].dev);
	}
	j->n = n;
	line[0] = '\0';
	snprintf(part, sizeof(part), "joined %s: RDMANY_JOIN_DEVICES names them, and they face ", j->label);
	rdmany_join_cat(line, cap, &at, part);
	if (first->peer_vendor || first->peer_device)
		snprintf(part, sizeof(part), "hosts of one vendor and model (vendor %#x, device %#x)",
			 (unsigned int)first->peer_vendor, (unsigned int)first->peer_device);
	else
		snprintf(part, sizeof(part), "a host each, of unknown vendor and model");
	rdmany_join_cat(line, cap, &at, part);
	for (int i = 0; i < n; i++) {
		snprintf(part, sizeof(part), "%s %s %s", i ? "," : "; peers:", p[order[i]].dev,
			 p[order[i]].peer[0] ? p[order[i]].peer : "unknown");
		rdmany_join_cat(line, cap, &at, part);
	}
	rdmany_join_cat(line, cap, &at, "; one link over their cables in the order both ends compute, and, since the "
			"systems cannot tell one host from another, the link sends nothing on a cable whose far end is not "
			"the peer's (it says so)");
}

/* The index of `dev` among the joined devices, or -1 (separate: a link of its own). */
static inline int rdmany_join_find(const struct rdmany_join *j, const char *dev)
{
	for (int i = 0; i < j->n; i++)
		if (!strcmp(j->member[i], dev))
			return i;
	return -1;
}

/* 1 when automatic / per-context multi-cable joining is explicitly disabled in the environment. */
static inline int rdmany_join_is_off(const char *join, const char *rdmany_join)
{
	return (join && !strcmp(join, "off")) || (rdmany_join && !strcmp(rdmany_join, "off"));
}

/*
 * Store a per-context join or single-device selection into *j, preserving the exact order given in devs[0..n-1]
 * (canonical cable-key order for n >= 2, or a single named device for n == 1). Returns 0 or EINVAL.
 */
static inline int rdmany_join_set(struct rdmany_join *j, const char *const *devs, int n)
{
	struct rdmany_join tmp;
	size_t lat = 0;

	if (!j || !devs || n < 1 || n > RDMANY_JOIN_MAX)
		return EINVAL;
	memset(&tmp, 0, sizeof(tmp));
	for (int i = 0; i < n; i++) {
		size_t len;

		if (!devs[i] || !devs[i][0])
			return EINVAL;
		len = strlen(devs[i]);
		if (len >= RDMANY_JOIN_NAME_MAX)
			return EINVAL;
		for (int k = 0; k < i; k++)
			if (!strcmp(tmp.member[k], devs[i]))
				return EINVAL;
		memcpy(tmp.member[i], devs[i], len + 1);
		if (i)
			rdmany_join_cat(tmp.label, sizeof(tmp.label), &lat, "+");
		rdmany_join_cat(tmp.label, sizeof(tmp.label), &lat, devs[i]);
	}
	tmp.n = n;
	*j = tmp;
	return 0;
}

/*
 * Build an order-independent canonical key for a trunk's member devices (lexicographically sorted, joined by '+').
 * Used so an env-ranked join and a cable-key-ordered per-context join over the same devices reuse the same trunk
 * instead of colliding with two different labels.
 */
static inline void rdmany_join_sorted_key(const char (*members)[RDMANY_JOIN_NAME_MAX], int n,
					  char *out, size_t cap)
{
	int ord[RDMANY_JOIN_MAX];
	size_t at = 0;

	if (!out || !cap)
		return;
	out[0] = '\0';
	if (!members || n < 1 || n > RDMANY_JOIN_MAX)
		return;
	for (int i = 0; i < n; i++)
		ord[i] = i;
	for (int i = 1; i < n; i++) {
		int cur = ord[i], k = i - 1;

		while (k >= 0 && strcmp(members[ord[k]], members[cur]) > 0) {
			ord[k + 1] = ord[k];
			k--;
		}
		ord[k + 1] = cur;
	}
	for (int i = 0; i < n; i++) {
		if (i)
			rdmany_join_cat(out, cap, &at, "+");
		rdmany_join_cat(out, cap, &at, members[ord[i]]);
	}
}

/*
 * Whether an existing trunk (trunk_key, trunk_ncables) matches the requested canonical trunk key and cable count.
 * Matching by canonical set key allows one process to hold distinct joined and single-cable trunks toward different
 * peers at the same time, and lets env-ranked and per-context joins over the same cables share one trunk.
 */
static inline int rdmany_join_match_trunk(const char *trunk_name, int trunk_ncables,
					  const char *want_name, int want_ncables)
{
	return trunk_name && want_name && trunk_ncables == want_ncables && !strcmp(trunk_name, want_name);
}

#endif /* RDMANY_JOIN_H */
