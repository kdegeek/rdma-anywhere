/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * tb_link_linux_dev.h - what a glue that has its own device list (the provider under rdma-core) gives
 * the engine: a link of the Linux driver over one RDMA device of the kernel module rdmany_tb, reached
 * through that device's command descriptor.
 *
 * The link's spec is "rc:<pointer to a struct rdmany_link_tb_linux_dev, in hexadecimal>", with the usual optional
 * "@<wire hop>" for one ring pair of the cable among several.
 */
#ifndef RDMANY_TB_LINK_LINUX_DEV_H
#define RDMANY_TB_LINK_LINUX_DEV_H

#include <stddef.h>
#include <stdint.h>

#include "rdmany/glue.h"	/* the engine's entry points for a glue, on any system */

struct rdmany_link_tb_linux_dev {
	void *ctx;                      /* the glue's own: passed back to cmd */
	int fd;                         /* the device's command descriptor: mappings by the keys a claim returns */
	/* one command of rdmany-abi.h: 0, or a negative errno */
	int (*cmd)(void *ctx, const void *in, size_t inlen, void *out, size_t outlen);
	uint8_t local_uuid[16], remote_uuid[16];        /* the cable's two ends, as the kernel holds them */
	uint32_t ctrl_vendor;           /* PCI vendor of this host's controller */
	uint32_t iommu;                 /* RDMANY_TB_IOMMU_* */
	uint32_t trust_max;             /* highest trust level the kernel will grant this process */
	uint32_t send_first;            /* this end may send a lane's first frame */
	/* the position keeps a lane its owner leaves (RDMANY_TB_POS_KEEP_PATHS when the glue's context was made):
	 * this end's receive ring outlives the process, which the link says in its hello */
	uint32_t keep_paths;
	uint32_t features;              /* the module's RDMANY_TB_FEAT_*, as the context was told them */
	char name[32];                  /* the device's name, for messages */
	/* Not 0 once a queue pair on the cable has been given its peer (ready-to-receive): only then does the
	 * link enable its paths and let a frame out. Until then a claimed lane has its rings and sends nothing.
	 * The glue stores it from the thread that moves the queue pair (rdmany_sys_cable_arm, release order); the
	 * link reads it from whichever thread sends, the helper thread included (acquire order). A C11 atomic,
	 * not a volatile: volatile kept the compiler from caching it, and gave no order between threads. */
	_Atomic int armed;
};

/* The cables of this process's node for the routing driver ("rc:..." specs, at most 4), in the order that
 * numbers them: a routed device is then "c<cable>n<node>" on the backend `tb-route`. Before the first one opens. */
void rdmany_link_tb_linux_dev_cables(const char *const *specs, int n);

/* The cable's name as the link computes it when it opens (both ends of any driver compute the same): key[n] gets
 * "<lower domain UUID>|<higher>" in the link's text form (the order in which both ends rank the cables of a joined
 * link, and the order of the Mac link's own list), *fabric the byte the stripe's lane word names the cable by, *port
 * this end's number on it (1: its UUID is the lower), each with the link's overrides (RDMANY_TB_UUID_ORDER and
 * _CASE, RDMANY_TB_CABLE_ID, RDMANY_TB_PORT). Opens nothing. key may be NULL. */
void rdmany_link_linux_rc_name(const struct rdmany_link_tb_linux_dev *rc, char *key, size_t n, uint32_t *port, uint32_t *cable_id);

#endif
