/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_sys_rdmacore.c - the connection manager's seam under rdma-core's libibverbs (Linux, and the Mac's port).
 *
 * A device is this project's when it has the `position` attribute that the module rdmany_tb gives each of its
 * devices: "... local <this end's domain UUID> peer <the far end's> ...". libibverbs reads it, from sysfs on Linux,
 * from the Mac provider's answers through the Darwin layer's sysfs on a Mac (the provider must answer that file
 * in the same form). The cable's key is "<lower UUID>|<higher>", as the join and the Mac link order cables, and
 * the end is 1 for the end whose UUID is the lower, as the device's LID (end + 1) says.
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "rcm_sys.h"

/* libibverbs' reader of a device's attribute (exported for rdma-core's own libraries; infiniband/driver.h) */
int ibv_read_sysfs_file(const char *dir, const char *file, char *buf, size_t size);

static int uuid_after(const char *s, const char *word, char out[40])
{
	const char *p = strstr(s, word);
	int n = 0;

	if (!p)
		return -1;
	p += strlen(word);
	while (*p == ' ')
		p++;
	while (n < 36 && (isxdigit((unsigned char)*p) || *p == '-'))
		out[n++] = (char)tolower((unsigned char)*p++);
	out[n] = '\0';
	return n == 36 ? 0 : -1;
}

/* RDMANY_TEST_CM_KEY_ANY_UUID=1 (testing builds only): a `position` whose domain UUIDs are all zero or equal is
 * served, as before the check; the run of tests/rdmany/sys/macos/cm_sys_test.c that must fail */
static int test_key_any_uuid(void)
{
#ifdef RDMANY_TESTING
	const char *v = getenv("RDMANY_TEST_CM_KEY_ANY_UUID");

	return v && *v && atoi(v);
#else
	return 0;
#endif
}

/*
 * The cable's key and this end from the device's `position`, or NULL; else why the device is not served. Not served,
 * as the libfabric plug-in's key rule (rdmany_verbs.c) has it: a domain UUID of all zeros (the module writes the peer's
 * so for a peer that gave no identity: the key would rest on this end's UUID alone), and the same UUID at both ends
 * (both would take the same end).
 */
static const char *position_facts(struct ibv_device *dev, struct rcm_facts *f, int *found)
{
	static const char zero[] = "00000000-0000-0000-0000-000000000000";
	char buf[512], local[40], peer[40];
	int lower;

	*found = 0;
	if (ibv_read_sysfs_file(dev->ibdev_path, "position", buf, sizeof(buf)) <= 0)
		return "no `position`";
	if (uuid_after(buf, " local ", local) || uuid_after(buf, " peer ", peer))
		return "its `position` names no local and peer domain UUIDs";
	*found = 1;
	if (!test_key_any_uuid()) {
		if (!strcmp(local, zero) || !strcmp(peer, zero))
			return "its `position` names an all-zero domain UUID (a peer that gave no identity)";
		if (!strcmp(local, peer))
			return "its `position` names the same domain UUID at both ends";
	}
	lower = strcmp(local, peer) < 0;
	snprintf(f->key, sizeof(f->key), "%s|%s", lower ? local : peer, lower ? peer : local);
	f->end = lower ? 1 : 2;
	return NULL;
}

int rcm_sys_ours(struct ibv_device *dev)
{
	struct rcm_facts f;
	const char *why;
	int found;

	why = position_facts(dev, &f, &found);
	if (why && found) {
		/* a device of the module that this manager will not serve: said, in one write (once per process: the
		 * manager asks once for each device) */
		char line[512];
		int e = errno, n = snprintf(line, sizeof(line), "rdmany cm: %s: not served: %s\n",
					    dev->name[0] ? dev->name : dev->ibdev_path, why);

		if (n > 0 && write(fileno(stderr), line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1) < 0)
			n = 0;	/* a line that could not be written: nothing else to do */
		errno = e;
	}
	return !why;
}

int rcm_sys_facts(struct ibv_device *dev, struct ibv_context *ctx, struct rcm_facts *f)
{
	int found;

	(void)ctx;
	return position_facts(dev, f, &found) ? -1 : 0;
}

uint64_t rcm_sys_guid(struct ibv_device *dev, struct ibv_context *ctx)
{
	(void)ctx;
	return ibv_get_device_guid(dev);
}

int rcm_sys_index(struct ibv_device *dev)
{
	return ibv_get_device_index(dev);
}
