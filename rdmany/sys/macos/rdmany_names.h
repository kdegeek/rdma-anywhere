// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_names.h - the names of the Darwin seam's devices (provider_macos.c): RDMANY_DEVICE_NAMES, read once, and
 * the name each listed cable takes.
 *
 * On macOS a real cable's device is named after its port, rdma_<enX>, enX being the network interface the I/O Registry
 * shows below the cable's host router: the Thunderbolt IP interface networksetup lists as the port's "Thunderbolt <n>".
 * That is the name stock exo derives for a port's RDMA device (its thunderbolt.py, from system_profiler's receptacle
 * and networksetup), and the name JACCL then opens; it follows the port, not the order of the cables. Where the
 * registry gives no such interface, the device is rdmany<N>, N its position in the order both ends compute, with a
 * line. A simulated cable has no port: rdmany<N>, with no line. Linux names its devices in the kernel (rdmany_tb) and
 * does not read this. The setting changes that:
 *
 *   RDMANY_DEVICE_NAMES=position                         every device rdmany<N>, the names before 0.2
 *   RDMANY_DEVICE_NAMES=<selector>=<name>[,...]          these names, the others as by default
 *   RDMANY_DEVICE_NAMES=position,<selector>=<name>[,...] these names, the others rdmany<N>
 *   RDMANY_DEVICE_NAMES=interface                        the default, said explicitly
 *
 *   <selector>  a domain UUID of the cable, as system_profiler prints it (domain_uuid_key), whole or its first 8
 *               characters or more, in either case: this end's own (the host router's, what exo reads per port), or
 *               the far end's; or the device's position name, rdmany<N>. A cable's own domain takes precedence over
 *               its far end's, which takes precedence over the position name, so that one map written for several
 *               Macs names each Mac's ports by its own domains. On a simulated cable the domains are the ones the
 *               device's `position` file gives (00000000-0000-4000-8000-<port, 12 digits>).
 *               A Mac's domain UUIDs hold for its current boot only: each restart gives its host routers new ones.
 *               A map by domain must be made again after a restart of the Mac whose domain it names (this one or
 *               the one at the far end). The default name, after the port's interface, holds across restarts; a
 *               position name, as a selector too, only on a Mac with one cable (below).
 *   <name>      1 to 63 characters among letters, digits, '_', '.' and '-', not of the form rdmany<digits> (which
 *               another device may hold), and given once.
 *
 * A position name is the cable's place in the order of the cables' keys, the pairs of domain UUIDs
 * (tb_link_macos_scan.h, tblink_apple_scan.h), which a Mac changes at each restart: on a Mac with two cables or more,
 * rdmany<N> may name another cable after a restart of either Mac (with one cable it is always rdmany0), so the
 * position form numbers the cables in an order that may change at a restart. Take the name from the listing at each
 * run; the interface name holds.
 *
 * Unset or empty: the default. A fault stops the reading there, with a line: what came before it is kept (as
 * RDMANY_DESIGNATED is read); interface and position together are a fault. An entry goes to the listed cable it
 * selects best; one that two cables select alike goes to none, with a line. A device's name is fixed when its record
 * is first made, so the name is the one everything else takes: the library's list, RDMANY_DESIGNATED,
 * RDMANY_JOIN_DEVICES, RDMANY_ROUTE_DEVICES, RDMANY_CM_DEVICES, libfabric's FI_RDMANY_DEVICES and the lines.
 *
 * In a header of its own so that a test reaches it without rdma-core (tests/rdmany/verbs).
 */
#ifndef RDMANY_NAMES_H
#define RDMANY_NAMES_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define RDMANY_NAMES_MAX	16	/* entries of the map: more than the cables a host lists (RDMANY_MAX_DEVS) */
#define RDMANY_NAMES_LEN	64	/* a name, its terminator included (IBV_SYSFS_NAME_MAX) */
#define RDMANY_NAMES_SEL	40	/* a selector: a domain UUID's text and its terminator, or a default name */
#define RDMANY_NAMES_LINE	320

struct rdmany_names {
	int n;
	int iface;		/* name real cables after their port's interface: 1 unless "position" was given */
	struct {
		char sel[RDMANY_NAMES_SEL];
		char name[RDMANY_NAMES_LEN];
		int said;		/* its line about two cables was printed */
	} e[RDMANY_NAMES_MAX];
};

/* rdmany<digits>: the default form, which no entry may give. */
static inline int rdmany_names_default_form(const char *s, size_t n)
{
	size_t i = 6;

	if (n <= 6 || strncmp(s, "rdmany", 6))
		return 0;
	while (i < n && s[i] >= '0' && s[i] <= '9')
		i++;
	return i == n;
}

/* A character of a UUID selector (hex: hexadecimal digits and dashes) or of a name. */
static inline int rdmany_names_char(char c, int hex)
{
	if (hex)
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '-';
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ||
	       c == '.';
}

/* Reads v into *m. 0, or -1 with line[cap] saying where it stopped (the entries before the fault kept). */
static inline int rdmany_names_parse(const char *v, struct rdmany_names *m, char *line, size_t cap)
{
	int word = 0;		/* 1: interface given, 2: position given */

	memset(m, 0, sizeof(*m));
	m->iface = 1;
	while (v && *v) {
		size_t w = strcspn(v, ",");
		int is_iface = w == 9 && !strncmp(v, "interface", 9), is_pos = w == 8 && !strncmp(v, "position", 8);

		if (is_iface || is_pos) {
			if (word && word != (is_iface ? 1 : 2)) {
				snprintf(line, cap, "RDMANY_DEVICE_NAMES: not understood from \"%s\" on (interface and position "
					 "are both given): what came before it is kept", v);
				return -1;
			}
			word = is_iface ? 1 : 2;
			m->iface = is_iface;
			v += v[w] ? w + 1 : w;
			continue;
		}
		const char *eq = strchr(v, '='), *end = eq ? eq + 1 + strcspn(eq + 1, ",") : NULL, *why = NULL;
		size_t ns = eq ? (size_t)(eq - v) : 0, nn = end ? (size_t)(end - eq - 1) : 0;

		if (!eq || memchr(v, ',', ns))
			why = "an entry is <selector>=<name>, or the word interface or position";
		else if (m->n == RDMANY_NAMES_MAX)
			why = "more entries than the map holds (16)";
		else if (!ns || ns >= RDMANY_NAMES_SEL || (!rdmany_names_default_form(v, ns) && ns < 8))
			why = "a selector is a domain UUID (8 characters or more of it) or a default name rdmany<N>";
		else if (!nn || nn >= RDMANY_NAMES_LEN || rdmany_names_default_form(eq + 1, nn))
			why = "a name has 1 to 63 characters and is not of the default form rdmany<N>";
		for (size_t i = 0, hex = !rdmany_names_default_form(v, ns); !why && i < ns + nn; i++)
			if (!rdmany_names_char(i < ns ? v[i] : eq[1 + i - ns], i < ns && hex))
				why = "a selector holds hexadecimal digits and dashes, a name letters, digits, '_', '.' and '-'";
		for (int k = 0; !why && k < m->n; k++)
			if (strlen(m->e[k].name) == nn && !strncmp(m->e[k].name, eq + 1, nn))
				why = "a name is given twice";
		if (why) {
			snprintf(line, cap, "RDMANY_DEVICE_NAMES: not understood from \"%s\" on (%s): the %d entr%s before it "
				 "%s kept", v, why, m->n, m->n == 1 ? "y" : "ies", m->n == 1 ? "is" : "are");
			return -1;
		}
		memcpy(m->e[m->n].sel, v, ns);
		memcpy(m->e[m->n].name, eq + 1, nn);
		m->n++;
		v = *end ? end + 1 : end;
	}
	return 0;
}

/* How well entry k selects a cable: 3 by its own domain, 2 by the far end's, 1 by its default name, 0 not. */
static inline int rdmany_names_rank(const struct rdmany_names *m, int k, const char *dflt, const char *own,
				    const char *far)
{
	const char *s = m->e[k].sel;
	size_t n = strlen(s);

	if (rdmany_names_default_form(s, n))
		return !strcmp(s, dflt);
	if (own && !strncasecmp(s, own, n) && strlen(own) >= n)
		return 3;
	return far && !strncasecmp(s, far, n) && strlen(far) >= n ? 2 : 0;
}

/*
 * The entry each of the n listed cables takes (out[i], -1: its default name). An entry goes to the cable it selects
 * best (rdmany_names_rank): one map written for two Macs names a cable's port by its own domain at each end, and a
 * Mac holding both ends of a cable gives each end the entry of its own domain. An entry that two cables or more
 * select equally well goes to none, with one line per entry and process (line[cap], empty when there is nothing to
 * say). A cable then takes the best of the entries that went to it, the first in the map's order among equals.
 * own[i] or far[i] may be NULL (no UUIDs: the default name alone selects it).
 * An entry that selects no cable is not said: maps of several Macs are joined with a comma, so each Mac meets the
 * entries of the others' ports, which select nothing there. An entry by a domain a restart took away selects nothing
 * either, and its device takes its default name; a setting that names that device is said where it is read
 * (RDMANY_DESIGNATED: rdmany_desig_unlisted, below).
 */
static inline void rdmany_names_pick(struct rdmany_names *m, int n, const char *const *dflt, const char *const *own,
				     const char *const *far, int *out, char *line, size_t cap)
{
	int best[RDMANY_NAMES_MAX];	/* the rank of the entry at the cable it went to */
	size_t at = 0;

	line[0] = '\0';
	for (int i = 0; i < n; i++)
		out[i] = -1;
	for (int k = 0; k < m->n; k++) {
		int top = 0, who = -1, tie = 0;

		for (int i = 0; i < n; i++) {
			int r = rdmany_names_rank(m, k, dflt[i], own[i], far[i]);

			if (r > top) {
				top = r;
				who = i;
				tie = 0;
			} else if (r && r == top) {
				tie = 1;
			}
		}
		best[k] = top;
		if (tie) {
			if (!m->e[k].said++ && at < cap)
				at += (size_t)snprintf(line + at, cap - at, "%sRDMANY_DEVICE_NAMES: \"%s\" selects more than one "
						       "cable alike: %s is given to none of them", at ? "; " : "",
						       m->e[k].sel, m->e[k].name);
			continue;
		}
		if (who >= 0 && (out[who] < 0 || top > best[out[who]]))
			out[who] = k;
	}
}

/* ---- RDMANY_DESIGNATED: the devices its entries name ------------------------------------------------------------- */

#define RDMANY_DESIG_MAX	8	/* entries of RDMANY_DESIGNATED */

/* RDMANY_DESIGNATED=[<device>=]<a.b.c.d>[,[<device>=]<a.b.c.d>...], or RDMANY_DESIGNATED, the engine's own name for
 * such a list, when the first is not set (provider_macos.c's head says what it does). */
struct rdmany_desig {
	int n;
	const char *var;		/* the variable read, for the lines */
	struct {
		char dev[RDMANY_NAMES_LEN];	/* "": every device */
		unsigned char addr[4];
	} e[RDMANY_DESIG_MAX];
};

/* The list, from the environment. A fault stops the reading there, with a line (line[cap], empty when there is nothing
 * to say): the entries before it are kept. */
static inline void rdmany_desig_read(struct rdmany_desig *d, char *line, size_t cap)
{
	const char *v;

	memset(d, 0, sizeof(*d));
	line[0] = '\0';
	d->var = "RDMANY_DESIGNATED";
	v = getenv(d->var);
	if (!v || !*v) {
		d->var = "RDMANY_DESIGNATED";
		v = getenv(d->var);
	}
	while (v && *v && d->n < RDMANY_DESIG_MAX) {
		const char *eq = strchr(v, '='), *comma = strchr(v, ',');
		unsigned int a, b, c, e;
		size_t n = 0;
		int used = 0;

		if (eq && (!comma || eq < comma)) {
			n = (size_t)(eq - v);
			if (n >= sizeof(d->e[0].dev))
				break;
			memcpy(d->e[d->n].dev, v, n);
			v = eq + 1;
		}
		d->e[d->n].dev[n] = 0;
		if (sscanf(v, "%u.%u.%u.%u%n", &a, &b, &c, &e, &used) != 4 || a > 255 || b > 255 || c > 255 || e > 255 ||
		    (v[used] && v[used] != ','))
			break;
		d->e[d->n].addr[0] = (unsigned char)a;
		d->e[d->n].addr[1] = (unsigned char)b;
		d->e[d->n].addr[2] = (unsigned char)c;
		d->e[d->n].addr[3] = (unsigned char)e;
		d->n++;
		v += used;
		if (*v == ',')
			v++;
	}
	if (v && *v)
		snprintf(line, cap, "%s: not understood from \"%s\" on (wanted: [<device>=]<a.b.c.d>, at most %d, separated by "
			 "commas): the %d before it are kept", d->var, v, RDMANY_DESIG_MAX, d->n);
}

/*
 * Entry k of the list names a device none of the n devices this process lists holds (listed[i], their names): it
 * designates nothing, and GID 1 of every device stays its synthetic address. 1 with its line (line[cap]): the entry, the
 * devices there are, and why a name may be gone (a name a map by domain gave does not survive a restart of a Mac of the
 * cable, the port's interface name does); 0, nothing to say, for an entry with no device (it is every device's) or one
 * that names a listed device. Said once per process, at its first listing (provider_macos.c), and not silenced by
 * RDMANY_QUIET (the engine's switch for advisory lines, rdmany/engine/verbs_front.c): a setting the user wrote had no effect,
 * and the first symptom would otherwise be a program's "no device for my address" from the connection manager or
 * exo, with nothing said anywhere.
 */
static inline int rdmany_desig_unlisted(const struct rdmany_desig *d, int k, const char *const *listed, int n,
					char *line, size_t cap)
{
	size_t at;

	line[0] = '\0';
	if (k < 0 || k >= d->n || !d->e[k].dev[0])
		return 0;
	for (int i = 0; i < n; i++)
		if (listed[i] && !strcmp(listed[i], d->e[k].dev))
			return 0;
	at = (size_t)snprintf(line, cap, "%s: the entry %s=%u.%u.%u.%u names a device this process does not have (its devices: ",
			      d->var, d->e[k].dev, d->e[k].addr[0], d->e[k].addr[1], d->e[k].addr[2], d->e[k].addr[3]);
	for (int i = 0; i < n && at < cap; i++)
		at += (size_t)snprintf(line + at, cap - at, "%s%s", i ? ", " : "", listed[i] ? listed[i] : "?");
	if (!n && at < cap)
		at += (size_t)snprintf(line + at, cap - at, "none");
	if (at < cap)
		snprintf(line + at, cap - at, "), so it designates nothing; a name a map by domain gives "
			 "(RDMANY_DEVICE_NAMES=<UUID>=<name>) does not survive a restart of either Mac of the cable, the port's "
			 "interface name (rdma_<enX>) does");
	return 1;
}

#endif
