// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_join - the provider glue's choice between separate links and one link over several cable positions
 * (rdmany/include/rdmany_join.h), without rdma-core: what the settings ask, each refusal the system's facts can
 * prove, the order both ends compute, the lines, and which link each device binds to.
 *
 *   test_join      exit 0 when every check passes
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rdmany_join.h"

static int g_checks, g_failed;

/* The line formatted in b (cap bytes; n, the length it would have had, may pass cap), ended by its newline and written
 * with one write(2) to fd, so that what other threads or processes write meanwhile lands before it or after it, never
 * inside (a runner looks for a text on a whole line); a line longer than the buffer is cut, and ends in " [line cut]".
 * errno kept. */
#define FLINE_MAX 16384

static void fline_put(int fd, char *b, size_t cap, size_t n)
{
	static const char cut[] = " [line cut]\n";
	const char *p = b;
	int e = errno;

	if (n < cap) {
		b[n++] = '\n';
	} else {
		memcpy(b + cap - (sizeof(cut) - 1), cut, sizeof(cut) - 1);
		n = cap;
	}
	while (n > 0) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		p += w;
		n -= (size_t)w;
	}
	errno = e;
}

/* a FAIL line, "FAIL file:line: condition: " and the message, written whole */
static void __attribute__((format(printf, 4, 5))) fline_check(const char *file, int line, const char *cond,
								 const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "FAIL %s:%d: %s: ", file, line, cond);

	n = k > 0 ? (size_t)k : 0;
	if (n < sizeof(b)) {
		va_start(ap, fmt);
		k = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
		va_end(ap);
		n += k > 0 ? (size_t)k : 0;
	}
	fline_put(fileno(stderr), b, sizeof(b), n);
}

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fline_check(__FILE__, __LINE__, #cond, \
	__VA_ARGS__); } } while (0)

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
	snprintf(p[0].peer, sizeof(p[0].peer), "c1c1c1c1-0000-4000-8000-0000000000c1");
	snprintf(p[0].key, sizeof(p[0].key), "A0A0A0A0-0000-0000-FFFF-FFFFFFFFFFFF|C1C1C1C1-0000-4000-8000-0000000000C1");
	p[0].cable_id = 0x35;
	p[0].end = 1;
	p[0].peer_end = 2;
	p[1] = p[0];
	snprintf(p[1].dev, sizeof(p[1].dev), "rdmany1");
	snprintf(p[1].peer, sizeof(p[1].peer), "c2c2c2c2-0000-4000-8000-0000000000c2");
	snprintf(p[1].key, sizeof(p[1].key), "A0A0A0A0-0100-0000-FFFF-FFFFFFFFFFFF|C2C2C2C2-0000-4000-8000-0000000000C2");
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
	snprintf(p[1].peer, sizeof(p[1].peer), "b0b0b0b0-0000-0000-ffff-ffffffffffff");
	CHECK(rdmany_join_check(p, 2, line, sizeof(line)) == -1 &&
	      !strcmp(line, "RDMANY_JOIN_DEVICES refused: rdmany0 faces vendor 0xa27 device 0xa (peer "
		      "c1c1c1c1-0000-4000-8000-0000000000c1), rdmany1 faces vendor 0x8086 device 0x15ea (peer "
		      "b0b0b0b0-0000-0000-ffff-ffffffffffff): different hosts; separate links"), "another vendor: %s", line);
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
			"vendor and model (vendor 0xa27, device 0xa); peers: rdmany0 c1c1c1c1-0000-4000-8000-0000000000c1, "
			"rdmany1 c2c2c2c2-0000-4000-8000-0000000000c2; one link over their cables";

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
	CHECK(strstr(line, "they face a host each, of unknown vendor and model; peers: rdmany0 unknown, rdmany1 c2c2c2c2"),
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

static void multi_trunk_and_ctx_join(void)
{
	struct rdmany_join j, prev;
	const char *one[] = { "rdmany1" };
	const char *two_rev[] = { "rdmany1", "rdmany0" };
	const char *four[] = { "rdmany3", "rdmany1", "rdmany2", "rdmany0" };
	const char *dup[] = { "rdmany0", "rdmany1", "rdmany0" };
	const char *empty_ent[] = { "rdmany0", "" };
	const char *null_ent[] = { "rdmany0", NULL };
	char longbuf[RDMANY_JOIN_NAME_MAX + 4];
	const char *too_long[2];

	/* n == 1: single named device (crossed cables) */
	CHECK(rdmany_join_set(&j, one, 1) == 0 && j.n == 1 && !strcmp(j.member[0], "rdmany1") &&
	      !strcmp(j.label, "rdmany1"), "n=1: n %d label %s", j.n, j.label);

	/* n == 2: exact order preserved (canonical key-sorted lane-0 ordering from caller) */
	CHECK(rdmany_join_set(&j, two_rev, 2) == 0 && j.n == 2 && !strcmp(j.member[0], "rdmany1") &&
	      !strcmp(j.member[1], "rdmany0") && !strcmp(j.label, "rdmany1+rdmany0"),
	      "n=2 order preserved: %s+%s (%s)", j.member[0], j.member[1], j.label);

	/* n == RDMANY_JOIN_MAX */
	CHECK(rdmany_join_set(&j, four, 4) == 0 && j.n == 4 &&
	      !strcmp(j.label, "rdmany3+rdmany1+rdmany2+rdmany0"), "n=4: %s", j.label);

	/* invalid arguments return EINVAL and leave existing j untouched */
	prev = j;
	memset(longbuf, 'x', sizeof(longbuf) - 1);
	longbuf[sizeof(longbuf) - 1] = '\0';
	too_long[0] = "rdmany0";
	too_long[1] = longbuf;
	CHECK(rdmany_join_set(NULL, one, 1) == EINVAL, "NULL j");
	CHECK(rdmany_join_set(&j, NULL, 1) == EINVAL, "NULL devs");
	CHECK(rdmany_join_set(&j, one, 0) == EINVAL, "n=0");
	CHECK(rdmany_join_set(&j, one, -1) == EINVAL, "n=-1");
	CHECK(rdmany_join_set(&j, four, RDMANY_JOIN_MAX + 1) == EINVAL, "n>max");
	CHECK(rdmany_join_set(&j, dup, 3) == EINVAL, "duplicate device");
	CHECK(rdmany_join_set(&j, empty_ent, 2) == EINVAL, "empty device name");
	CHECK(rdmany_join_set(&j, null_ent, 2) == EINVAL, "NULL device name");
	CHECK(rdmany_join_set(&j, too_long, 2) == EINVAL, "overlong device name");
	CHECK(j.n == prev.n && !strcmp(j.label, prev.label), "failed set did not clobber j");

	/* RDMANY_JOIN=off / RDMANY_JOIN=off */
	CHECK(rdmany_join_is_off("off", NULL) == 1, "RDMANY_JOIN=off");
	CHECK(rdmany_join_is_off(NULL, "off") == 1, "RDMANY_JOIN=off");
	CHECK(rdmany_join_is_off("auto", "off") == 1, "RDMANY_JOIN=off overrides");
	CHECK(rdmany_join_is_off(NULL, NULL) == 0, "both unset");
	CHECK(rdmany_join_is_off("auto", NULL) == 0, "auto");
	CHECK(rdmany_join_is_off("", "") == 0, "empty");

	/* multi-trunk g_trunks matching in a 3-node / multi-peer process */
	{
		struct {
			const char *name;
			int ncables;
		} trunks[3] = {
			{ "rdmany0+rdmany1", 2 },	/* 2-cable join toward Host B */
			{ "rdmany2", 1 },		/* 1-cable link toward Host C */
			{ "rdmany3+rdmany4", 2 },	/* 2-cable join toward Host D */
		};
		int match_b = -1, match_c = -1, match_d = -1, match_rev = -1, match_wrong_n = -1;

		for (int i = 0; i < 3; i++) {
			if (rdmany_join_match_trunk(trunks[i].name, trunks[i].ncables, "rdmany0+rdmany1", 2))
				match_b = i;
			if (rdmany_join_match_trunk(trunks[i].name, trunks[i].ncables, "rdmany2", 1))
				match_c = i;
			if (rdmany_join_match_trunk(trunks[i].name, trunks[i].ncables, "rdmany3+rdmany4", 2))
				match_d = i;
			if (rdmany_join_match_trunk(trunks[i].name, trunks[i].ncables, "rdmany1+rdmany0", 2))
				match_rev = i;
			if (rdmany_join_match_trunk(trunks[i].name, trunks[i].ncables, "rdmany2", 2))
				match_wrong_n = i;
		}
		CHECK(match_b == 0 && match_c == 1 && match_d == 2, "distinct trunks matched: %d %d %d",
		      match_b, match_c, match_d);
		CHECK(match_rev == -1, "different lane order does not collide: %d", match_rev);
		CHECK(match_wrong_n == -1, "wrong ncables does not match: %d", match_wrong_n);
	}

	/* A3: order-independent sorted member key prevents env vs per-ctx trunk collisions */
	{
		const char *ab[] = { "rdmany0", "rdmany1" };
		const char *ba[] = { "rdmany1", "rdmany0" };
		const char *ac[] = { "rdmany0", "rdmany2" };
		struct rdmany_join jab, jba, jac, j4;
		char kab[RDMANY_JOIN_LABEL_MAX], kba[RDMANY_JOIN_LABEL_MAX];
		char kac[RDMANY_JOIN_LABEL_MAX], k4[RDMANY_JOIN_LABEL_MAX];

		CHECK(rdmany_join_set(&jab, ab, 2) == 0 && rdmany_join_set(&jba, ba, 2) == 0 &&
		      rdmany_join_set(&jac, ac, 2) == 0 && rdmany_join_set(&j4, four, 4) == 0,
		      "sorted key sets");
		rdmany_join_sorted_key(jab.member, jab.n, kab, sizeof(kab));
		rdmany_join_sorted_key(jba.member, jba.n, kba, sizeof(kba));
		rdmany_join_sorted_key(jac.member, jac.n, kac, sizeof(kac));
		rdmany_join_sorted_key(j4.member, j4.n, k4, sizeof(k4));
		CHECK(!strcmp(kab, "rdmany0+rdmany1") && !strcmp(kab, kba),
		      "reversed order shares sorted key: %s vs %s", kab, kba);
		CHECK(strcmp(kab, kac) != 0, "distinct sets differ: %s vs %s", kab, kac);
		CHECK(!strcmp(k4, "rdmany0+rdmany1+rdmany2+rdmany3"), "4-cable sorted key: %s", k4);
	}
}

int main(void)
{
	selection();
	checks();
	order_and_lines();
	multi_trunk_and_ctx_join();
	printf("test_join: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
