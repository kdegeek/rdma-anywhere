/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_list: the device list of the ported libibverbs over the loop test
 * provider. The list twice (the same two devices, the same objects, in the
 * same order; the first list freed before the second is used), names and
 * GUIDs, opening both devices, ibv_query_device(), ibv_query_port()
 * through the header's macro, the GID table (ibv_query_gid() for index 0
 * and 1, ibv_query_gid_ex() and the GID type), ibv_query_pkey(),
 * ibv_get_device_index(), closing; a GID, P_Key index or port that does not
 * exist fails cleanly. The GID and P_Key answers come from the provider's
 * read_attr() through upstream's sysfs fallback in cmd_device.c and verbs.c.
 * Run it under "leaks --atExit --" to check that nothing leaks.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "check.h"

/* What tests/darwin/loop.c reports for loop<idx>. */
#define LOOP_GUID(idx) (0x0002000000000001ULL + (idx))

static uint64_t from_be64(__be64 v)
{
	unsigned char b[8];
	uint64_t x = 0;
	int i;

	memcpy(b, &v, sizeof(b));
	for (i = 0; i < 8; i++)
		x = x << 8 | b[i];
	return x;
}

/* loop0 -> 0, loop1 -> 1, anything else -> -1. */
static int loop_index(const char *name)
{
	if (!strcmp(name, "loop0"))
		return 0;
	if (!strcmp(name, "loop1"))
		return 1;
	return -1;
}

/* GID 0 is fe80::<node GUID>, GID 1 is ::ffff:192.0.2.<idx + 1>. */
static void expected_gid(union ibv_gid *gid, int idx, int index)
{
	uint64_t guid = LOOP_GUID(idx);
	int i;

	memset(gid, 0, sizeof(*gid));
	if (index == 0) {
		gid->raw[0] = 0xfe;
		gid->raw[1] = 0x80;
		for (i = 0; i < 8; i++)
			gid->raw[8 + i] = guid >> (56 - 8 * i);
	} else {
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		gid->raw[12] = 192;
		gid->raw[14] = 2;
		gid->raw[15] = idx + 1;
	}
}

static void check_device(struct ibv_device *dev)
{
	const char *name = ibv_get_device_name(dev);
	int idx = loop_index(name);
	struct ibv_device_attr dattr;
	struct ibv_port_attr pattr;
	struct ibv_gid_entry entry;
	struct ibv_context *ctx;
	union ibv_gid gid, want;
	__be16 pkey;

	CHECK(idx >= 0);
	CHECK(from_be64(ibv_get_device_guid(dev)) == LOOP_GUID(idx));
	CHECK(dev->node_type == IBV_NODE_CA);
	CHECK(dev->transport_type == IBV_TRANSPORT_IB);
	CHECK(ibv_get_device_index(dev) >= 0);

	ctx = ibv_open_device(dev);
	CHECK(ctx);
	CHECK(ctx->device == dev);
	OK("%s: opened, index %d, guid %016llx", name,
	   ibv_get_device_index(dev), (unsigned long long)LOOP_GUID(idx));

	memset(&dattr, 0, sizeof(dattr));
	CHECK_RC(ibv_query_device(ctx, &dattr));
	CHECK(dattr.phys_port_cnt == 1);
	CHECK(from_be64(dattr.node_guid) == LOOP_GUID(idx));
	CHECK(dattr.max_qp > 0 && dattr.max_qp_wr > 0 && dattr.max_cqe > 0);
	CHECK(dattr.max_sge > 0 && dattr.max_pd > 0 && dattr.max_mr > 0);
	CHECK(dattr.fw_ver[0] != '\0');
	OK("%s: ibv_query_device, fw %s, %d QPs", name, dattr.fw_ver,
	   dattr.max_qp);

	CHECK_RC(ibv_query_port(ctx, 1, &pattr));
	CHECK(pattr.state == IBV_PORT_ACTIVE);
	CHECK(pattr.link_layer == IBV_LINK_LAYER_ETHERNET);
	CHECK(pattr.lid == 1);
	CHECK(pattr.max_mtu == IBV_MTU_4096);
	CHECK(pattr.active_mtu == IBV_MTU_4096);
	CHECK(pattr.gid_tbl_len == 2);
	CHECK(pattr.pkey_tbl_len == 1);
	CHECK(ibv_query_port(ctx, 2, &pattr) != 0);
	OK("%s: ibv_query_port: active, Ethernet, LID 1, MTU 4096, 2 GIDs; "
	   "port 2 refused", name);

	CHECK(ibv_query_gid(ctx, 1, 0, &gid) == 0);
	expected_gid(&want, idx, 0);
	CHECK(!memcmp(&gid, &want, sizeof(gid)));
	CHECK(ibv_query_gid(ctx, 1, 1, &gid) == 0);
	expected_gid(&want, idx, 1);
	CHECK(!memcmp(&gid, &want, sizeof(gid)));
	OK("%s: ibv_query_gid 0 (link-local) and 1 (IPv4-mapped)", name);

	memset(&entry, 0xa5, sizeof(entry));
	CHECK_RC(ibv_query_gid_ex(ctx, 1, 0, &entry, 0));
	expected_gid(&want, idx, 0);
	CHECK(!memcmp(&entry.gid, &want, sizeof(want)));
	CHECK(entry.gid_index == 0 && entry.port_num == 1);
	CHECK(entry.gid_type == IBV_GID_TYPE_ROCE_V1);
	CHECK(entry.ndev_ifindex == 0);
	memset(&entry, 0xa5, sizeof(entry));
	CHECK_RC(ibv_query_gid_ex(ctx, 1, 1, &entry, 0));
	expected_gid(&want, idx, 1);
	CHECK(!memcmp(&entry.gid, &want, sizeof(want)));
	CHECK(entry.gid_index == 1 && entry.port_num == 1);
	CHECK(entry.gid_type == IBV_GID_TYPE_ROCE_V2);
	OK("%s: ibv_query_gid_ex: index 0 RoCE v1, index 1 RoCE v2", name);

	CHECK(ibv_query_gid(ctx, 1, 2, &gid) != 0);
	CHECK(ibv_query_gid(ctx, 1, 1000, &gid) != 0);
	CHECK(ibv_query_gid_ex(ctx, 1, 2, &entry, 0) != 0);
	OK("%s: unknown GID index refused", name);

	CHECK(ibv_query_pkey(ctx, 1, 0, &pkey) == 0);
	CHECK(pkey == 0xffff);
	CHECK(ibv_query_pkey(ctx, 1, 1, &pkey) != 0);
	OK("%s: ibv_query_pkey 0 is 0xffff, index 1 refused", name);

	CHECK_RC(ibv_close_device(ctx));
	OK("%s: closed", name);
}

int main(void)
{
	struct ibv_device **list1, **list2;
	int seen[2] = { 0, 0 };
	int n1 = -1, n2 = -1;
	int i, idx;

	test_start("test_list");

	list1 = ibv_get_device_list(&n1);
	CHECK(list1);
	CHECK(n1 == 2);
	CHECK(list1[2] == NULL);
	for (i = 0; i < n1; i++) {
		idx = loop_index(ibv_get_device_name(list1[i]));
		CHECK(idx >= 0);
		CHECK(!seen[idx]);
		seen[idx] = 1;
	}
	OK("first list: %s, %s", ibv_get_device_name(list1[0]),
	   ibv_get_device_name(list1[1]));

	list2 = ibv_get_device_list(&n2);
	CHECK(list2);
	CHECK(n2 == 2);
	CHECK(list2[2] == NULL);
	for (i = 0; i < n2; i++) {
		CHECK(!strcmp(ibv_get_device_name(list1[i]),
			      ibv_get_device_name(list2[i])));
		CHECK(list1[i] == list2[i]);
	}
	OK("second list: the same devices, in the same order");

	ibv_free_device_list(list1);
	OK("first list freed");

	for (i = 0; i < n2; i++)
		check_device(list2[i]);
	CHECK(ibv_get_device_index(list2[0]) != ibv_get_device_index(list2[1]));
	OK("device indexes differ");

	ibv_free_device_list(list2);
	OK("second list freed");
	printf("test_list: passed\n");
	return 0;
}
