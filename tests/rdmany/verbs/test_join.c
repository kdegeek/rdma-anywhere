// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_join - the provider glue's choice between separate links and one link over several cable positions
 * (rdmany/include/rdmany_join.h), without rdma-core: what the settings ask, each refusal the system's facts can
 * prove, the order both ends compute, the lines, and which link each device binds to.
 *
 *   test_join      exit 0 when every check passes
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdmany_join.h"

static int g_checks, g_failed;

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, \
	__LINE__, #cond); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static char g_names[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX];
static char g_line[RDMANY_JOIN_LINE_MAX];
static int g_n;

static int sel(const char *list, const char *join, int routed)
{
	memset(g_names, 0, sizeof(g_names));
	memset(g_line, 'x', sizeof(g_line));	/* every answer must write its own line */
	g_line[sizeof(g_line) - 1] = '\0';
	g_n = -1;
	return rdmany_join_select(list, join, routed, g_names, &g_n, g_line, sizeof(g_line));
}

#define HAS(s) (strstr(g_line, (s)) != NULL)

static void selection(void)
{
	/* the default: separate links, one device each */
	CHECK(sel(NULL, NULL, 0) == RDMANY_JOIN_SEPARATE && g_n == 0 &&
	      !strcmp(g_line, "separate links: RDMANY_JOIN_DEVICES is not set"), "unset: %s", g_line);
	CHECK(sel("", NULL, 0) == RDMANY_JOIN_SEPARATE && !strcmp(g_line, "separate links: RDMANY_JOIN_DEVICES is not set"),
	      "empty: %s", g_line);
	CHECK(sel(NULL, "off", 0) == RDMANY_JOIN_SEPARATE && !strcmp(g_line, "separate links: RDMANY_JOIN_DEVICES is not set"),
	      "RDMANY_JOIN=off: %s", g_line);
	CHECK(sel(NULL, "", 0) == RDMANY_JOIN_SEPARATE && !strcmp(g_line, "separate links: RDMANY_JOIN_DEVICES is not set"),
	      "RDMANY_JOIN empty: %s", g_line);
	/* automatic joining is not built: a line, and separate links */
	CHECK(sel(NULL, "auto", 0) == RDMANY_JOIN_SEPARATE && g_n == 0 && HAS("separate links: RDMANY_JOIN=auto is not built") &&
	      HAS("host identifier on the wire") && HAS("RDMANY_JOIN_DEVICES"), "auto: %s", g_line);
	CHECK(sel(NULL, "yes", 0) == RDMANY_JOIN_SEPARATE && HAS("RDMANY_JOIN=yes is neither 'off' nor 'auto'"),
	      "another value: %s", g_line);
	/* an explicit join: tried, the names in the order given; RDMANY_JOIN=auto beside it changes nothing */
	CHECK(sel("rdmany0,rdmany1", NULL, 0) == RDMANY_JOIN_TRY && g_n == 2 && !strcmp(g_names[0], "rdmany0") &&
	      !strcmp(g_names[1], "rdmany1") && !g_line[0], "two: n %d", g_n);
	CHECK(sel("rdmany1,rdmany0", "auto", 0) == RDMANY_JOIN_TRY && g_n == 2 && !strcmp(g_names[0], "rdmany1"),
	      "explicit beside auto: n %d", g_n);
	CHECK(sel("a,b,c,d", NULL, 0) == RDMANY_JOIN_TRY && g_n == 4 && !strcmp(g_names[3], "d"), "four: n %d", g_n);
	/* refused before any device is looked at */
	CHECK(sel("rdmany0,rdmany1", NULL, 1) == RDMANY_JOIN_SEPARATE && g_n == 0 &&
	      HAS("RDMANY_JOIN_DEVICES refused: this process routes (RDMANY_NODE)") && HAS("; separate links"),
	      "with routing: %s", g_line);
	CHECK(sel("rdmany0,rdmany0", NULL, 0) == RDMANY_JOIN_SEPARATE && g_n == 0 &&
	      !strcmp(g_line, "RDMANY_JOIN_DEVICES refused: rdmany0 is named twice; separate links"), "twice: %s", g_line);
	CHECK(sel("rdmany0,rdmany1,rdmany0", NULL, 0) == RDMANY_JOIN_SEPARATE && HAS("rdmany0 is named twice"),
	      "twice, apart: %s", g_line);
	CHECK(sel("rdmany0", NULL, 0) == RDMANY_JOIN_SEPARATE && g_n == 0 && HAS("names one device (rdmany0)"),
	      "one: %s", g_line);
	CHECK(sel("rdmany0,,rdmany1", NULL, 0) == RDMANY_JOIN_SEPARATE && HAS("has an empty entry"), "empty entry: %s", g_line);
	CHECK(sel("rdmany0,", NULL, 0) == RDMANY_JOIN_SEPARATE && HAS("has an empty entry"), "trailing comma: %s", g_line);
	CHECK(sel(",rdmany0", NULL, 0) == RDMANY_JOIN_SEPARATE && HAS("has an empty entry"), "leading comma: %s", g_line);
	CHECK(sel("a,b,c,d,e", NULL, 0) == RDMANY_JOIN_SEPARATE && g_n == 0 && HAS("more than 4 devices"), "five: %s", g_line);
	{
		char longname[8 + RDMANY_JOIN_NAME_MAX + 8];	/* "rdmany0," then a name of 71 characters */

		memset(longname, 'n', sizeof(longname) - 1);
		longname[sizeof(longname) - 1] = '\0';
		memcpy(longname, "rdmany0,", 8);
		CHECK(sel(longname, NULL, 0) == RDMANY_JOIN_SEPARATE && HAS("longer than a device's name"), "long: %s", g_line);
		longname[8 + RDMANY_JOIN_NAME_MAX - 1] = '\0';	/* the longest name a device can have */
		CHECK(sel(longname, NULL, 0) == RDMANY_JOIN_TRY && strlen(g_names[1]) == RDMANY_JOIN_NAME_MAX - 1,
		      "the longest name: n %d", g_n);
	}
}

/* an AMD host's two positions toward one MacBook Pro M5 Max: two domain UUIDs at the far end, one host */
static void mac_two_cables(struct rdmany_join_pos p[2])
{
	memset(p, 0, 2 * sizeof(*p));
	snprintf(p[0].dev, sizeof(p[0].dev), "rdmany0");
	p[0].present = 1;
	p[0].peer_vendor = 0xa27;
	p[0].peer_device = 0xa;
	snprintf(p[0].peer, sizeof(p[0].peer), "df73f999-5400-4977-99a3-1495088d00d1");
	snprintf(p[0].key, sizeof(p[0].key), "619A3804-90BA-742D-FFFF-FFFFFFFFFFFF|DF73F999-5400-4977-99A3-1495088D00D1");
	p[0].cable_id = 0x35;
	p[0].end = 1;
	p[0].peer_end = 2;
	p[1] = p[0];
	snprintf(p[1].dev, sizeof(p[1].dev), "rdmany1");
	snprintf(p[1].peer, sizeof(p[1].peer), "baec3a45-de83-4aa2-a672-7ac0a66c5044");
	snprintf(p[1].key, sizeof(p[1].key), "619A3804-91BA-742D-FFFF-FFFFFFFFFFFF|BAEC3A45-DE83-4AA2-A672-7AC0A66C5044");
	p[1].cable_id = 0x67;
}

static void checks(void)
{
	struct rdmany_join_pos p[4];
	char line[RDMANY_JOIN_LINE_MAX];

	/* two domain UUIDs at the far end prove nothing: let through, the wire decides */
	mac_two_cables(p);
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == 0, "the Mac's two cables: %s", line);
	/* a position with no host */
	mac_two_cables(p);
	p[1].present = 0;
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 &&
	      !strcmp(line, "RDMANY_JOIN_DEVICES refused: rdmany1 faces no host (nothing is cabled at that position); "
		      "separate links"), "no host: %s", line);
	/* another vendor at the far end */
	mac_two_cables(p);
	p[1].peer_vendor = 0x8086;
	p[1].peer_device = 0x15ea;
	snprintf(p[1].peer, sizeof(p[1].peer), "16b38780-b0a3-8bfc-ffff-ffffffffffff");
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 &&
	      !strcmp(line, "RDMANY_JOIN_DEVICES refused: rdmany0 faces vendor 0xa27 device 0xa (peer "
		      "df73f999-5400-4977-99a3-1495088d00d1), rdmany1 faces vendor 0x8086 device 0x15ea (peer "
		      "16b38780-b0a3-8bfc-ffff-ffffffffffff): different hosts; separate links"), "another vendor: %s", line);
	/* the same vendor, another model: two Macs */
	mac_two_cables(p);
	p[1].peer_device = 0xb;
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 && strstr(line, "different hosts") &&
	      strstr(line, "rdmany1 faces vendor 0xa27 device 0xb"), "another model: %s", line);
	/* a far end whose vendor and model the system does not know is compared with nothing */
	mac_two_cables(p);
	p[0].peer_vendor = p[0].peer_device = 0;
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == 0, "unknown at one end: %s", line);
	mac_two_cables(p);
	p[2] = p[0];
	snprintf(p[2].dev, sizeof(p[2].dev), "rdmany2");
	snprintf(p[2].key, sizeof(p[2].key), "C|D");
	p[0].peer_vendor = p[0].peer_device = 0;
	p[2].peer_device = 0xb;
	CHECK(rdmany_join_check(p, 3, line, sizeof(line)) == -1 && strstr(line, "rdmany1 faces vendor 0xa27 device 0xa") &&
	      strstr(line, "rdmany2 faces vendor 0xa27 device 0xb"), "compared with the first that is known: %s", line);
	/* two positions on the same two domains: the link could not tell their cables apart */
	mac_two_cables(p);
	snprintf(p[1].key, sizeof(p[1].key), "%s", p[0].key);
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 && strstr(line, "rdmany0 and rdmany1 join the same two domains"),
	      "one pair of domains twice: %s", line);
	/* no host comes before another vendor: the first rule that proves it */
	mac_two_cables(p);
	p[0].present = 0;
	p[1].peer_vendor = 0x8086;
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 && strstr(line, "rdmany0 faces no host"), "order of rules: %s",
	      line);
}

static void order_and_lines(void)
{
	struct rdmany_join_pos p[4];
	struct rdmany_join j;
	char line[RDMANY_JOIN_LINE_MAX];
	int order[4];

	/* by the cable's key, whatever the order given: the AMD host's router 0 before its router 1, and the same at the Mac,
	 * which computes the same keys */
	mac_two_cables(p);
	rdmany_join_order(p, 2, order);
	CHECK(order[0] == 0 && order[1] == 1, "as given: %d %d", order[0], order[1]);
	struct rdmany_join_pos q[2] = { p[1], p[0] };
	rdmany_join_order(q, 2, order);
	CHECK(order[0] == 1 && order[1] == 0, "given the other way: %d %d", order[0], order[1]);
	/* the accepted join: members and label in the link's order, the line */
	rdmany_join_accept(&j, q, 2, order, line, sizeof(line));
	CHECK(j.n == 2 && !strcmp(j.member[0], "rdmany0") && !strcmp(j.member[1], "rdmany1") &&
	      !strcmp(j.label, "rdmany0+rdmany1"), "members %s %s, label %s", j.member[0], j.member[1], j.label);
	{
		static const char head[] = "joined rdmany0+rdmany1: RDMANY_JOIN_DEVICES names them, and they face hosts of one "
			"vendor and model (vendor 0xa27, device 0xa); peers: rdmany0 df73f999-5400-4977-99a3-1495088d00d1, "
			"rdmany1 baec3a45-de83-4aa2-a672-7ac0a66c5044; one link over their cables";

		CHECK(!strncmp(line, head, strlen(head)) &&
		      strstr(line, "sends nothing on a cable whose far end is not the peer's"), "line: %s", line);
	}
	/* which link each device binds to */
	CHECK(rdmany_join_find(&j, "rdmany0") == 0 && rdmany_join_find(&j, "rdmany1") == 1 &&
	      rdmany_join_find(&j, "rdmany2") == -1, "members found, another device not");
	/* the default keeps two devices: with no join, every device has a link of its own */
	memset(&j, 0, sizeof(j));
	CHECK(rdmany_join_find(&j, "rdmany0") == -1 && rdmany_join_find(&j, "rdmany1") == -1, "no join, two links");
	/* a far end of unknown vendor and model */
	mac_two_cables(p);
	p[0].peer_vendor = p[0].peer_device = 0;
	p[0].peer[0] = '\0';
	rdmany_join_order(p, 2, order);
	rdmany_join_accept(&j, p, 2, order, line, sizeof(line));
	CHECK(strstr(line, "they face a host each, of unknown vendor and model; peers: rdmany0 unknown, rdmany1 baec3a45"),
	      "unknown: %s", line);
	/* stable among equal keys (refused by the check; the order stays defined), and three cables */
	memset(p, 0, sizeof(p));
	for (int i = 0; i < 3; i++)
		snprintf(p[i].dev, sizeof(p[i].dev), "d%d", i);
	snprintf(p[0].key, sizeof(p[0].key), "B");
	snprintf(p[1].key, sizeof(p[1].key), "A");
	snprintf(p[2].key, sizeof(p[2].key), "B");
	rdmany_join_order(p, 3, order);
	CHECK(order[0] == 1 && order[1] == 0 && order[2] == 2, "three: %d %d %d", order[0], order[1], order[2]);
	/* four long names and long peers: the label and the line are cut, never overrun, always terminated */
	memset(p, 0, sizeof(p));
	for (int i = 0; i < 4; i++) {
		memset(p[i].dev, 'a' + i, RDMANY_JOIN_NAME_MAX - 1);
		memset(p[i].peer, 'p', sizeof(p[i].peer) - 1);
		snprintf(p[i].key, sizeof(p[i].key), "%d", i);
		p[i].present = 1;
	}
	rdmany_join_order(p, 4, order);
	rdmany_join_accept(&j, p, 4, order, line, sizeof(line));
	CHECK(strlen(j.label) == RDMANY_JOIN_LABEL_MAX - 1 && strlen(line) < sizeof(line) && j.n == 4 &&
	      strlen(j.member[3]) == RDMANY_JOIN_NAME_MAX - 1, "cut: label %zu, line %zu", strlen(j.label), strlen(line));
	{
		char small[24];

		rdmany_join_accept(&j, p, 4, order, small, sizeof(small));
		CHECK(strlen(small) == sizeof(small) - 1 && !strncmp(small, "joined aaaa", 11), "a small line: %s", small);
	}
}

int main(void)
{
	selection();
	checks();
	order_and_lines();
	printf("test_join: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
