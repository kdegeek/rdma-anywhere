/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_sys_engine.c - the connection manager's seam over the engine's own verbs front (rdmany/engine/verbs_front.c), for the
 * engine's tests on its simulation.
 *
 * The simulation is a fabric of ports (RDMANY_SIM), every one reaching every other: each port is an end of one
 * key, "rdmany-sim:<fabric>", and its number is its end. The front's GID 0 is fe80::0252:44ff:fe<fabric><port>
 * and its LID the port plus one (verbs_front.c, make_gid and ibv_query_port); its node GUID is GID 0's interface
 * identifier, which rcm_verbs_shim.c answers for ibv_get_device_guid in the same way.
 *
 * That key rule proves no cable: any device of the engine's front, a real cable's included, would be an end of the
 * simulation's one key. So this file compiles only in testing builds (RDMANY_TESTING: rdmany/engine/Makefile's test
 * programs, build-rdmacm.sh's tools over the simulation); a release build stops here (tests/rdmany/engine/run.sh shows it).
 */
#ifndef RDMANY_TESTING
#error "rcm_sys_engine.c: the simulated key rule is for testing builds only (RDMANY_TESTING): it proves no cable"
#endif
#include <stdio.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "rdmany/glue.h"
#include "rcm_sys.h"

int rcm_sys_ours(struct ibv_device *dev)
{
	/* the front's names (verbs_front.c, devices_init): the format's characters before the index */
	return dev && !strncmp(ibv_get_device_name(dev), RDMANY_DEV_NAME_FMT, RDMANY_DEV_NAME_PREFIX_LEN);
}

int rcm_sys_facts(struct ibv_device *dev, struct ibv_context *ctx, struct rcm_facts *f)
{
	union ibv_gid g;
	struct ibv_port_attr pa;

	(void)dev;
	memset(&pa, 0, sizeof(pa));
	if (ibv_query_gid(ctx, 1, 0, &g) || ibv_query_port(ctx, 1, &pa) || !pa.lid)
		return -1;
	snprintf(f->key, sizeof(f->key), "rdmany-sim:%u", g.raw[14]);
	f->end = (unsigned int)pa.lid - 1;
	return 0;
}

uint64_t rcm_sys_guid(struct ibv_device *dev, struct ibv_context *ctx)
{
	union ibv_gid g;
	uint64_t v;

	(void)dev;
	if (ibv_query_gid(ctx, 1, 0, &g))
		return 0;
	memcpy(&v, g.raw + 8, 8);	/* big-endian already: the bytes as they lie */
	return v;
}

int rcm_sys_index(struct ibv_device *dev)
{
	(void)dev;
	return -1;
}
