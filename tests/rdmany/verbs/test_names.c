// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_names - device names given in the environment (providers/rdmany/rdmany_names.h), without rdma-core: what
 * RDMANY_DEVICE_NAMES accepts and refuses, and which name each listed cable takes; and the line an entry of
 * RDMANY_DESIGNATED says when it names a device the process does not list.
 *
 *   test_names     exit 0 when every check passes
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdmany_names.h"

static int g_checks, g_failed;

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, \
	__LINE__, #cond); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static struct rdmany_names g_m;
static char g_line[RDMANY_NAMES_LINE];

static int parse(const char *v)
{
	memset(g_line, 'x', sizeof(g_line));	/* a refusal must write its own line */
	g_line[sizeof(g_line) - 1] = '\0';
	return rdmany_names_parse(v, &g_m, g_line, sizeof(g_line));
}

#define HAS(s) (strstr(g_line, (s)) != NULL)

/* Two Macs: the cable between them, and one more cable each. */
#define A1 "6A6A6A6A-6A6A-46A6-86A6-6A6A6A6A6A6A"
#define A2 "5A5A5A5A-5A5A-45A5-85A5-5A5A5A5A5A5A"
#define B1 "1B1B1B1B-1B1B-41B1-81B1-1B1B1B1B1B1B"
#define B2 "4B4B4B4B-4B4B-44B4-84B4-4B4B4B4B4B4B"
#define X1 "3C3C3C3C-3C3C-43C3-83C3-3C3C3C3C3C3C"
#define X2 "2C2C2C2C-2C2C-42C2-82C2-2C2C2C2C2C2C"

static void parsing(void)
{
	CHECK(parse(NULL) == 0 && g_m.n == 0 && g_m.iface, "unset: names after the ports");
	CHECK(parse("") == 0 && g_m.n == 0 && g_m.iface, "empty: names after the ports");
	CHECK(parse(A2 "=rdma_en3," B1 "=rdma_en2") == 0 && g_m.n == 2 && !strcmp(g_m.e[0].sel, A2) &&
	      !strcmp(g_m.e[0].name, "rdma_en3") && !strcmp(g_m.e[1].sel, B1) && !strcmp(g_m.e[1].name, "rdma_en2"),
	      "two by domain: %d", g_m.n);
	CHECK(parse("rdmany1=rdma_en5,5A5A5A5A=x.y-z_9,") == 0 && g_m.n == 2 && !strcmp(g_m.e[0].sel, "rdmany1") &&
	      !strcmp(g_m.e[1].sel, "5A5A5A5A") && !strcmp(g_m.e[1].name, "x.y-z_9"), "default name, prefix, comma");
	CHECK(parse("5a5a5a5a-5a5a=rdma_en3") == 0 && g_m.n == 1, "lower case");

	CHECK(parse("rdma_en3") == -1 && g_m.n == 0 && HAS("not understood from \"rdma_en3\"") &&
	      HAS("<selector>=<name>") && HAS("the 0 entries before it are kept"), "no '=': %s", g_line);
	CHECK(parse(A2 "=a,rdma_en3,b=c") == -1 && g_m.n == 1 && HAS("from \"rdma_en3,b=c\"") &&
	      HAS("the 1 entry before it is kept"), "an entry without '=': %s", g_line);
	CHECK(parse("5A5A5A5=rdma_en3") == -1 && g_m.n == 0 && HAS("8 characters or more"), "short prefix: %s", g_line);
	CHECK(parse("5A5A5A5A-5A5A-45A5-85A5-5A5A5A5A5A5A-0000=x") == -1 && HAS("selector"), "long selector: %s", g_line);
	CHECK(parse("5A5A5A5G=x") == -1 && HAS("hexadecimal"), "not hex: %s", g_line);
	CHECK(parse("rdmany=x") == -1 && HAS("selector"), "rdmany without a number: %s", g_line);
	CHECK(parse("rdmany1x=x") == -1 && HAS("selector"), "rdmany1x: %s", g_line);
	CHECK(parse(A2 "=") == -1 && HAS("a name has 1 to 63"), "empty name: %s", g_line);
	CHECK(parse(A2 "=rdmany7") == -1 && HAS("default form"), "a default name given: %s", g_line);
	CHECK(parse(A2 "=rdmany") == 0 && g_m.n == 1, "rdmany alone is not the default form");
	CHECK(parse(A2 "=a/b") == -1 && HAS("letters, digits"), "slash: %s", g_line);
	CHECK(parse(A2 "=a=b") == -1 && HAS("letters, digits"), "'=' in a name: %s", g_line);
	CHECK(parse(A2 "=rdma_en3," B1 "=rdma_en3") == -1 && g_m.n == 1 && HAS("given twice"), "twice: %s", g_line);
	CHECK(parse("=x") == -1 && HAS("selector"), "empty selector: %s", g_line);

	/* the words: interface (the default, names from the registry for the cables no entry names) and position */
	CHECK(parse("interface") == 0 && g_m.iface && g_m.n == 0, "interface");
	CHECK(parse("interface," A2 "=x") == 0 && g_m.iface && g_m.n == 1, "interface first");
	CHECK(parse(A2 "=x,interface") == 0 && g_m.iface && g_m.n == 1, "interface last");
	CHECK(parse(A2 "=x") == 0 && g_m.iface, "a map alone: the others after their ports");
	CHECK(parse("position") == 0 && !g_m.iface && g_m.n == 0, "position");
	CHECK(parse("position," A2 "=x") == 0 && !g_m.iface && g_m.n == 1, "position and a map");
	CHECK(parse(A2 "=x,position,position") == 0 && !g_m.iface && g_m.n == 1, "position twice");
	CHECK(parse("position,interface") == -1 && !g_m.iface && HAS("interface and position are both given") &&
	      HAS("from \"interface\" on"), "both: %s", g_line);
	CHECK(parse("interface,position") == -1 && g_m.iface && HAS("both given"), "both, other order: %s", g_line);
	CHECK(parse("interfaces") == -1 && g_m.iface && HAS("or the word interface or position"), "interfaces: %s",
	      g_line);
	CHECK(parse("positions") == -1 && HAS("or the word interface or position"), "positions: %s", g_line);
	CHECK(parse("interface=x") == -1 && HAS("hexadecimal"), "interface=x: %s", g_line);

	char name[70], v[120];

	memset(name, 'n', 63);
	name[63] = '\0';
	snprintf(v, sizeof(v), "%s=%s", A2, name);
	CHECK(parse(v) == 0 && g_m.n == 1 && strlen(g_m.e[0].name) == 63, "63 characters");
	strcat(name, "n");
	snprintf(v, sizeof(v), "%s=%s", A2, name);
	CHECK(parse(v) == -1 && HAS("1 to 63"), "64 characters: %s", g_line);

	char many[17 * 20 + 1] = "";
	for (int i = 0; i < 17; i++)
		snprintf(many + strlen(many), sizeof(many) - strlen(many), "%srdmany%d=n%d", i ? "," : "", i, i);
	CHECK(parse(many) == -1 && g_m.n == 16 && HAS("more entries than the map holds"), "17 entries: %s", g_line);
}

static int g_k[8];

static void pick(int n, const char *const *dflt, const char *const *own, const char *const *far)
{
	memset(g_line, 'x', sizeof(g_line));	/* every answer writes its line, empty or not */
	g_line[sizeof(g_line) - 1] = '\0';
	rdmany_names_pick(&g_m, n, dflt, own, far, g_k, g_line, sizeof(g_line));
}

static void picking(void)
{
	/* The first Mac lists two cables: rdmany0 toward X1 by its port 1 (A1), rdmany1 toward the second Mac by its
	 * port 2 (A2) */
	const char *dA[] = { "rdmany0", "rdmany1" }, *oA[] = { A1, A2 }, *fA[] = { X1, B1 };
	/* The second Mac: rdmany0 toward the first Mac by its port 1 (B1), rdmany1 toward X2 by its port 2 (B2) */
	const char *dB[] = { "rdmany0", "rdmany1" }, *oB[] = { B1, B2 }, *fB[] = { A2, X2 };

	/* one map for both Macs, by each port's own domain (the receptacle's interface, as exo names it) */
	CHECK(parse(A1 "=rdma_en2," A2 "=rdma_en3," B1 "=rdma_en2b," B2 "=rdma_en3b") == 0, "map");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == 0 && g_k[1] == 1 && !g_line[0], "the first Mac: %d %d '%s'", g_k[0], g_k[1], g_line);
	pick(2, dB, oB, fB);
	CHECK(g_k[0] == 2 && g_k[1] == 3 && !g_line[0], "the second Mac: %d %d", g_k[0], g_k[1]);

	/* the own domain wins over the far end's, whatever the order of the map */
	CHECK(parse(B1 "=by_far," A2 "=by_own") == 0, "map");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == -1 && g_k[1] == 1, "own first: %d %d", g_k[0], g_k[1]);
	/* the far end's domain where nothing names the own one; it wins over the default name */
	CHECK(parse("rdmany1=by_default," B1 "=by_far") == 0, "map");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == -1 && g_k[1] == 1, "far before default: %d %d", g_k[0], g_k[1]);
	/* the default name */
	CHECK(parse("rdmany0=first") == 0, "map");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == 0 && g_k[1] == -1, "default: %d %d", g_k[0], g_k[1]);
	/* prefixes, in either case */
	CHECK(parse("6a6a6a6a=p,5a5a5a5a-5A5A-45a5=q") == 0, "map");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == 0 && g_k[1] == 1, "prefixes: %d %d", g_k[0], g_k[1]);
	/* no UUIDs (a key the manager would not read): the default name only */
	const char *none[] = { NULL, NULL };
	CHECK(parse(A1 "=p,rdmany1=q") == 0, "map");
	pick(2, dA, none, none);
	CHECK(g_k[0] == -1 && g_k[1] == 1, "no UUIDs: %d %d", g_k[0], g_k[1]);

	/* an entry two cables would take names neither, once per process */
	const char *dS[] = { "rdmany0", "rdmany1", "rdmany2" };
	const char *oS[] = { "00000000-0000-4000-8000-000000000001", "00000000-0000-4000-8000-000000000003",
			     "11111111-0000-4000-8000-000000000005" };
	const char *fS[] = { "00000000-0000-4000-8000-000000000002", "00000000-0000-4000-8000-000000000004",
			     "11111111-0000-4000-8000-000000000006" };
	CHECK(parse("00000000-0000-4000=all,11111111-0000-4000-8000-000000000005=third") == 0, "map");
	pick(3, dS, oS, fS);
	CHECK(g_k[0] == -1 && g_k[1] == -1 && g_k[2] == 1 && HAS("\"00000000-0000-4000\" selects more than one cable") &&
	      HAS("all is given to none"), "ambiguous: %d %d %d '%s'", g_k[0], g_k[1], g_k[2], g_line);
	pick(3, dS, oS, fS);
	CHECK(g_k[0] == -1 && g_k[1] == -1 && g_k[2] == 1 && !g_line[0], "said once: '%s'", g_line);
	/* the simulated cable's two ends, each in its own process, with one map */
	CHECK(parse("00000000-0000-4000-8000-000000000001=rdma_en5,00000000-0000-4000-8000-000000000002=rdma_en6") == 0,
	      "map");
	const char *d1[] = { "rdmany0" }, *o1[] = { oS[0] }, *f1[] = { fS[0] }, *o2[] = { fS[0] }, *f2[] = { oS[0] };
	pick(1, d1, o1, f1);
	CHECK(g_k[0] == 0, "port 1: %d", g_k[0]);
	pick(1, d1, o2, f2);
	CHECK(g_k[0] == 1, "port 2: %d", g_k[0]);
	/* one process holding both ends of the simulated cable: each end its own domain's entry, though each entry
	 * selects the other end too (by its far end) */
	const char *dP[] = { "rdmany0", "rdmany1" }, *oP[] = { oS[0], fS[0] }, *fP[] = { fS[0], oS[0] };
	pick(2, dP, oP, fP);
	CHECK(g_k[0] == 0 && g_k[1] == 1 && !g_line[0], "both ends: %d %d '%s'", g_k[0], g_k[1], g_line);
	CHECK(parse("00000000-0000-4000-8000-000000000001=rdma_en5,rdmany1=rdma_en6") == 0, "map");
	pick(2, dP, oP, fP);
	CHECK(g_k[0] == 0 && g_k[1] == 1, "by domain and by default name: %d %d", g_k[0], g_k[1]);
	/* the same entry best for one cable, lower for the other: no tie */
	CHECK(parse(B1 "=b") == 0, "map");
	const char *oT[] = { A2, B1 }, *fT[] = { B1, A2 };
	pick(2, dP, oT, fT);
	CHECK(g_k[0] == -1 && g_k[1] == 0 && !g_line[0], "own over far across cables: %d %d", g_k[0], g_k[1]);
	/* nothing set: nothing picked */
	CHECK(parse(NULL) == 0, "unset");
	pick(2, dA, oA, fA);
	CHECK(g_k[0] == -1 && g_k[1] == -1 && !g_line[0], "unset: %d %d", g_k[0], g_k[1]);
}

/* RDMANY_DESIGNATED (rdmany_desig_read, rdmany_desig_unlisted, as the macOS seam calls them at its first listing): an
 * entry naming a device the process does not list designates nothing and says so in one line, which names the entry,
 * the devices there are, and why a name may be gone; an entry with no device, or one naming a listed device, says
 * nothing. */
static void designating(void)
{
	static const char *const listed[] = { "rdma_en3", "rdmany1" };
	static const char want[] = "RDMANY_DESIGNATED: the entry nosuch=192.0.2.1 names a device this process does not have "
		"(its devices: rdma_en3, rdmany1), so it designates nothing; a name a map by domain gives "
		"(RDMANY_DEVICE_NAMES=<UUID>=<name>) does not survive a restart of either Mac of the cable, the port's interface "
		"name (rdma_<enX>) does";
	struct rdmany_desig d;
	char line[2048];
	int said = 0;

	unsetenv("RDMANY_DESIGNATED");
	setenv("RDMANY_DESIGNATED", "nosuch=192.0.2.1", 1);
	rdmany_desig_read(&d, line, sizeof(line));
	CHECK(!line[0] && d.n == 1 && !strcmp(d.e[0].dev, "nosuch") && d.e[0].addr[0] == 192 && d.e[0].addr[3] == 1,
	      "nosuch=192.0.2.1 read: %d '%s'", d.n, line);
	CHECK(rdmany_desig_unlisted(&d, 0, listed, 2, line, sizeof(line)) == 1 && !strcmp(line, want),
	      "an entry naming a device not listed: its line: %s", line);
	CHECK(rdmany_desig_unlisted(&d, 0, listed, 0, line, sizeof(line)) == 1 &&
	      strstr(line, "names a device this process does not have (its devices: none), so it designates nothing;"),
	      "no device listed at all: %s", line);

	/* an entry with no device (every device's), and entries naming listed devices: nothing said */
	setenv("RDMANY_DESIGNATED", "192.0.2.1,rdma_en3=192.0.2.2,rdmany1=192.0.2.3", 1);
	rdmany_desig_read(&d, line, sizeof(line));
	CHECK(!line[0] && d.n == 3 && !d.e[0].dev[0], "three entries read: %d '%s'", d.n, line);
	for (int k = 0; k < d.n; k++)
		said |= rdmany_desig_unlisted(&d, k, listed, 2, line, sizeof(line)) != 0 || line[0];
	CHECK(!said, "an entry with no device or naming a listed device: nothing said");

	/* RDMANY_DESIGNATED, read when the first is not set, is the variable the line names */
	unsetenv("RDMANY_DESIGNATED");
	setenv("RDMANY_DESIGNATED", "gone=10.0.0.1", 1);
	rdmany_desig_read(&d, line, sizeof(line));
	CHECK(rdmany_desig_unlisted(&d, 0, listed, 2, line, sizeof(line)) == 1 &&
	      strstr(line, "RDMANY_DESIGNATED: the entry gone=10.0.0.1 names a device") == line, "RDMANY_DESIGNATED: %s",
	      line);

	/* a fault stops the reading, with its line, as before */
	unsetenv("RDMANY_DESIGNATED");
	setenv("RDMANY_DESIGNATED", "rdma_en3=192.0.2.2,rdmany1=192.0.2.300", 1);
	rdmany_desig_read(&d, line, sizeof(line));
	CHECK(d.n == 1 && strstr(line, "RDMANY_DESIGNATED: not understood from \"192.0.2.300\" on") &&
	      strstr(line, "the 1 before it are kept"), "a fault: %d '%s'", d.n, line);
	unsetenv("RDMANY_DESIGNATED");
	rdmany_desig_read(&d, line, sizeof(line));
	CHECK(!line[0] && d.n == 0, "unset: nothing");
}

int main(void)
{
	parsing();
	picking();
	designating();
	printf("test_names: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
