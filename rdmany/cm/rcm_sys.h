/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_sys.h - the connection manager's seam: what it needs to know of a device that only a system can say.
 *
 * One file per system answers it: rcm_sys_linux.c (a device of the module rdmany_tb, read from its `position`
 * attribute), rcm_sys_darwin.c (the Mac's provider), rcm_sys_engine.c (the engine's own verbs front and its
 * simulation, for the engine's tests). Everything else the manager reads through the verbs.
 */
#ifndef RCM_SYS_H
#define RCM_SYS_H

#include <stdint.h>
#include <infiniband/verbs.h>

#define RCM_KEY_MAX	128

/*
 * A device's place: the key of the cable (or fabric) it is on, the same at both ends, and which end it is.
 * Two devices of two hosts share a cable when their keys are equal and their ends differ. On a cable the key is
 * "<lower domain UUID>|<higher>" (the order the join uses) and the ends are 1 and 2; on the engine's simulated
 * fabric every port is an end of one key.
 */
struct rcm_facts {
	char key[RCM_KEY_MAX];
	unsigned int end;
};

/* Whether the device is one this manager serves, told without opening it (another vendor's device is never opened). */
int rcm_sys_ours(struct ibv_device *dev);

/* 0 and the facts when the device is one this manager serves; -1 otherwise. ctx is a context opened on it. */
int rcm_sys_facts(struct ibv_device *dev, struct ibv_context *ctx, struct rcm_facts *f);

/* The device's node GUID as librdmacm will find it (ibv_get_device_guid: big-endian), and its index (-1 when the
 * system has none): the manager's answers name a device by these. */
uint64_t rcm_sys_guid(struct ibv_device *dev, struct ibv_context *ctx);
int rcm_sys_index(struct ibv_device *dev);

#endif /* RCM_SYS_H */
