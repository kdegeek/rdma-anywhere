// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_ids.c - the identifiers of rdmany_tb's RDMA devices (GID 0, GID 1, the system image GUID, the node GUID), in
 * user space.
 *
 * The rule is main.c's lines from "BEGIN rdmanyk_ids" to "END rdmanyk_ids", compiled here as they stand (the Makefile cuts
 * them out of main.c into ids_part.c), after the naming rule's (devname_part.c), whose names the node GUIDs go by.
 * A module's load is rdmanyk_ids_load(); a position is its index and its local domain UUID; a device, that and the name
 * it is registered under (NULL on the software cable). get_random_bytes() is the system's getrandom().
 *
 *   test_ids [--by-uuid] [all | <case>]
 *
 * Cases:
 *   one-load  in one load, GID 0 and the system image GUID are one value on every device, the software cable's
 *             included, never 0
 *   loads     64 loads give 64 different host values, none 0
 *   uuid      the same domain UUIDs give a different GID 0, GID 1 and node GUID in another load, and in one load two
 *             different UUIDs at the same position give the same identifiers: no identifier is a function of a UUID
 *   node-guid every name the naming rule can produce (rdmany<rank>, rdmany<rank>_<adapter>, the fallback rdmany<k> from
 *             rdmany16 on) and every software position: no two node GUIDs equal, none 0, the same name the same node
 *             GUID throughout a load; also with host values whose low bits are all 0 or all 1
 * --by-uuid: ids_by_uuid, the identifiers from FNV-1a of the local domain UUID again, as before; uuid must then fail
 * with "is a function of the UUID" (make check runs it so). Exit 0: every case run passed; 1: one failed.
 */
#include <sys/random.h>
#include <unistd.h>

#include "kshim.h"

static void get_random_bytes(void *buf, size_t len)
{
	if (getrandom(buf, len, 0) != (ssize_t)len) {
		perror("getrandom");
		exit(2);
	}
}

#include "devname_part.c"
#include "ids_part.c"

static unsigned int g_failed;
static const char *g_case;

#define CHECK(cond, ...) do { if (!(cond)) { g_failed++; printf("FAIL %s: ", g_case); printf(__VA_ARGS__); \
	printf("\n"); return; } } while (0)

static u64 gid0_of(unsigned int index, const u8 *uuid)
{
	u8 g0[16], g1[16];
	u64 v;

	rdmanyk_ids_gids(index, uuid, g0, g1);
	memcpy(&v, g0 + 8, 8);
	return v;
}

static u32 gid1_of(unsigned int index, const u8 *uuid)
{
	u8 g0[16], g1[16];
	u32 v;

	rdmanyk_ids_gids(index, uuid, g0, g1);
	memcpy(&v, g1 + 12, 4);
	return v;
}

static void case_one_load(void)
{
	static const unsigned int index[] = { 0, 1, 2, 7, 1000, 1001, 1002, 1003 };	/* routers', the software cable's */
	u8 uuid[16];
	u64 first = 0;

	rdmanyk_ids_load();
	for (size_t i = 0; i < sizeof(index) / sizeof(index[0]); i++) {
		u8 g0[16], g1[16];
		u64 v;

		memset(uuid, 0x31 + (int)i, sizeof(uuid));	/* each position its own domain UUID */
		rdmanyk_ids_gids(index[i], uuid, g0, g1);
		memcpy(&v, g0 + 8, 8);
		CHECK(g0[0] == 0xfe && g0[1] == 0x80 && !memcmp(g0 + 2, "\0\0\0\0\0\0", 6), "position %u: GID 0 is not "
		      "fe80::/64", index[i]);
		CHECK(v, "position %u: GID 0's interface identifier is 0", index[i]);
		if (!i)
			first = v;
		CHECK(v == first, "position %u: GID 0 %016llx, not the host's %016llx", index[i], v, first);
		CHECK(v == rdmanyk_host_id(), "position %u: GID 0 %016llx, the system image GUID %016llx", index[i], v,
		      rdmanyk_host_id());
		CHECK(g1[10] == 0xff && g1[11] == 0xff && g1[12] == 169 && g1[13] == 254 && (g1[15] & 1),
		      "position %u: GID 1 is not a synthetic ::ffff:169.254.x.y", index[i]);
	}
	printf("ok   %s: one GID 0 and system image GUID on 8 positions (4 of the software cable), not 0\n", g_case);
}

static void case_loads(void)
{
	u64 seen[64];

	for (int i = 0; i < 64; i++) {
		rdmanyk_ids_load();
		seen[i] = rdmanyk_host_id();
		CHECK(seen[i], "load %d: the host value is 0", i);
		for (int j = 0; j < i; j++)
			CHECK(seen[i] != seen[j], "loads %d and %d: the same host value %016llx", j, i, seen[i]);
	}
	printf("ok   %s: 64 loads, 64 different host values, none 0\n", g_case);
}

static void case_uuid(void)
{
	u8 a[16], b[16];
	u64 g0[8], ng[8];
	u32 g1[8];
	int g1_moved = 0;

	memset(a, 0x5a, sizeof(a));
	memset(b, 0xa5, sizeof(b));
	for (int l = 0; l < 8; l++) {
		rdmanyk_ids_load();
		g0[l] = gid0_of(3, a);
		g1[l] = gid1_of(3, a);
		ng[l] = rdmanyk_ids_node_guid("rdmany0", 3, a);
		g1_moved |= l && g1[l] != g1[0];
	}
	/* GID 0 and the node GUID carry 64 and 48 bits of the host value: two loads differ; GID 1 only 15, so it is
	 * looked at over 8 loads */
	CHECK(g0[1] != g0[0], "the same domain UUIDs gave the same GID 0 in two loads: it is a function of the UUID");
	CHECK(ng[1] != ng[0], "the same domain UUIDs gave the same node GUID in two loads: it is a function of the UUID");
	CHECK(g1_moved, "the same domain UUIDs gave the same GID 1 in 8 loads: it is a function of the UUID");
	/* in one load, the UUIDs change nothing */
	CHECK(gid0_of(3, a) == gid0_of(3, b), "two domain UUIDs gave two GID 0 in one load: it is a function of the UUID");
	CHECK(gid1_of(3, a) == gid1_of(3, b), "two domain UUIDs gave two GID 1 in one load: it is a function of the UUID");
	CHECK(rdmanyk_ids_node_guid("rdmany0", 3, a) == rdmanyk_ids_node_guid("rdmany0", 3, b) &&
	      rdmanyk_ids_node_guid(NULL, 1000, a) == rdmanyk_ids_node_guid(NULL, 1000, b),
	      "two domain UUIDs gave two node GUIDs in one load: it is a function of the UUID");
	printf("ok   %s: GID 0, GID 1 and the node GUID change from load to load, never with the domain UUIDs\n", g_case);
}

struct ng {
	char name[32];
	u64 guid;
};

static int ng_cmp(const void *x, const void *y)
{
	const struct ng *a = x, *b = y;

	return a->guid < b->guid ? -1 : a->guid > b->guid;
}

/* every device name the rule can produce, with its node GUID in this load; how many */
static unsigned int ng_all(struct ng *out, unsigned int max)
{
	struct rdmanyk_hi list[RDMANYK_HI_MAX];
	unsigned int n = 0, r, a, k;
	u8 uuid[16];

	memset(uuid, 0x77, sizeof(uuid));
	for (r = 0; r < RDMANYK_HI_MAX; r++) {
		list[r].domain = 0;
		list[r].bdf = (u16)(0x10 + r) << 8;	/* bus 0x10 + r, in PCI order */
		list[r].bound = true;
	}
	for (r = 0; r < RDMANYK_HI_MAX; r++) {
		for (a = 1; a <= 63; a++) {
			char why[224];
			int kind;

			/* rdmany<r>: adapter a its host interface's lowest USB4 port; rdmany<r>_<a>: a host interface showing
			 * no USB4 port, every adapter in that form */
			if (a == 1) {
				kind = rdmanyk_devname(list, RDMANYK_HI_MAX, 0, list[r].bdf, 1ull << a, a, out[n].name,
						   sizeof(out[n].name), why, sizeof(why));
				if (kind != RDMANYK_NAME_PLAIN || n >= max)
					return 0;
				out[n].guid = rdmanyk_ids_node_guid(out[n].name, n, uuid);
				n++;
			}
			kind = rdmanyk_devname(list, RDMANYK_HI_MAX, 0, list[r].bdf, 0, a, out[n].name, sizeof(out[n].name), why,
					   sizeof(why));
			if (kind != RDMANYK_NAME_ADAPTER || n >= max)
				return 0;
			out[n].guid = rdmanyk_ids_node_guid(out[n].name, n, uuid);
			n++;
		}
	}
	for (k = RDMANYK_NAME_FALLBACK_FROM; k < RDMANYK_NAME_FALLBACK_FROM + RDMANYK_NAME_FALLBACK_TRIES && n < max; k++, n++) {
		snprintf(out[n].name, sizeof(out[n].name), "rdmany%u", k);
		out[n].guid = rdmanyk_ids_node_guid(out[n].name, n, uuid);
	}
	for (k = 0; k < 2 * 4 && n < max; k++, n++) {	/* the software cables' positions, 1000 + i (RDMANYK_SOFT_MAX 4) */
		snprintf(out[n].name, sizeof(out[n].name), "soft position %u", 1000 + k);
		out[n].guid = rdmanyk_ids_node_guid(NULL, 1000 + k, uuid);
	}
	return n;
}

static void case_node_guid(void)
{
	static struct ng all[2048], again[2048];
	static const u64 hosts[] = { 0, 0x123456789abc0000ull, 0xffffffffffffffffull, 0x0000000000010000ull };
	unsigned int n = 0, want = RDMANYK_HI_MAX * (1 + 63) + RDMANYK_NAME_FALLBACK_TRIES + 8;

	for (size_t h = 0; h < sizeof(hosts) / sizeof(hosts[0]); h++) {
		if (hosts[h])
			rdmanyk_host = hosts[h];	/* a host value whose low bits are all 0 or all 1 */
		else
			rdmanyk_ids_load();
		n = ng_all(all, sizeof(all) / sizeof(all[0]));
		CHECK(n == want, "the naming rule gave %u names, %u expected", n, want);
		memcpy(again, all, sizeof(all[0]) * n);
		CHECK(ng_all(again, sizeof(again) / sizeof(again[0])) == n && !memcmp(again, all, sizeof(all[0]) * n),
		      "a name's node GUID changed within the load (host value %016llx)", rdmanyk_host);
		qsort(all, n, sizeof(all[0]), ng_cmp);
		for (unsigned int i = 0; i < n; i++) {
			CHECK(all[i].guid, "%s: node GUID 0 (host value %016llx)", all[i].name, rdmanyk_host);
			CHECK(!i || all[i].guid != all[i - 1].guid, "%s and %s: the same node GUID %016llx (host value "
			      "%016llx)", all[i - 1].name, all[i].name, all[i].guid, rdmanyk_host);
		}
	}
	/* a name of no form of the rule (the testing build's "rdmany%d"): by its position's index, apart from the rest */
	rdmanyk_ids_load();
	{
		u8 uuid[16] = { 0 };

		CHECK(rdmanyk_ids_node_guid("rdmany%d", 5, uuid) != rdmanyk_ids_node_guid("rdmany%d", 6, uuid) &&
		      (rdmanyk_ids_node_guid("rdmany%d", 5, uuid) & 0xffff) == (RDMANYK_IDS_CODE_INDEX | 5),
		      "a name of no form is not told apart by its position");
	}
	printf("ok   %s: %u names (rdmany<rank>, rdmany<rank>_<adapter>, rdmany16 to rdmany%u, 8 software positions), "
	       "%u different node GUIDs, none 0, stable in a load, under 4 host values\n", g_case, n,
	       RDMANYK_NAME_FALLBACK_FROM + RDMANYK_NAME_FALLBACK_TRIES - 1, n);
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} cases[] = {
		{ "one-load", case_one_load },
		{ "loads", case_loads },
		{ "uuid", case_uuid },
		{ "node-guid", case_node_guid },
	};
	const char *only = "all";
	unsigned int ran = 0;

	(void)rdmanyk_devname_selftest;	/* the naming rule's part comes whole; its self-test is test_devname's */

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--by-uuid"))
			rdmanyk_ids_by_uuid = true;
		else
			only = argv[i];
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (strcmp(only, "all") && strcmp(only, cases[i].name))
			continue;
		ran++;
		g_case = cases[i].name;
		cases[i].run();
	}
	if (!ran) {
		printf("FAIL no case named %s\n", only);
		return 1;
	}
	printf("ids: %u of %u cases passed%s\n", ran - g_failed, ran,
	       rdmanyk_ids_by_uuid ? " (ids_by_uuid: the identifiers from the domain UUID, as before)" : "");
	return g_failed ? 1 : 0;
}
