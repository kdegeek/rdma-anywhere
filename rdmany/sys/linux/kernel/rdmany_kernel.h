/* SPDX-License-Identifier: GPL-2.0-only */
/* rdmany_kernel.h - rdmany_tb, kernel side only: what main.c, ibdev.c and the backends share. */
#ifndef RDMANY_KERNEL_H
#define RDMANY_KERNEL_H

#include "linkcore.h"

#define RDMANY_TB_VERSION "0.2.0"

extern unsigned int rdmanyk_reg_max_mb;
extern unsigned int rdmanyk_trust_default;

/* main.c */
u64  rdmanyk_host_id(void);	/* this host, the same on all its devices for the load: a random value (main.c, rdmanyk_ids) */
/* a position's GID 0 and GID 1 (synthetic), and a device's node GUID (name: its Thunderbolt name, NULL on the software
 * cable), from the load's host value (main.c, rdmanyk_ids): nothing of the domain UUIDs */
void rdmanyk_pos_gids(const struct lcore_pos *pos, u8 gid0[16], u8 gid1[16]);
u64  rdmanyk_pos_node_guid(const struct lcore_pos *pos, const char *name);
void rdmanyk_kpos_init(struct lcore_pos *pos);	/* after lcore_pos_init: the slow work */
void lcore_kpos_stop(struct lcore_pos *pos);	/* before lcore_pos_destroy */
/* a DMA address at or above 4 GiB is handed to the controller: one line, the first time */
void rdmanyk_dma_high_say(struct lcore_pos *pos);
/*
 * A Thunderbolt position's RDMA device registered under its name, by the rank of its host interface hi (a PCI
 * function) and the adapter of its route (main.c, "RDMA device names"): reg(ctx, name) registers it under name, 0 or
 * -ENFILE when the name is taken (as ib_register_device() answers) or another error; a fallback name says one line
 */
int  rdmanyk_tb_devname_place(struct device *hi, u64 route, int (*reg)(void *ctx, const char *name), void *ctx);
/* after lcore_ctl_init: the controller's reset work */
void lcore_kctl_init(struct lcore_ctl *ctl);
/* the module is going: a pending reset step of the controller is dropped (never sleeps) ... */
void rdmanyk_kctl_cancel(struct lcore_ctl *ctl);
/* ... and a running one waited for, with no lock of the module's held */
void rdmanyk_kctl_flush(void);

/* ibdev.c */
int  rdmanyk_ibdev_add(struct lcore_pos *pos);
const char *rdmanyk_soft_devname(void);	/* main.c: the software cable's device name format */
void rdmanyk_ibdev_del(struct lcore_pos *pos);

/* hw_tb.c */
int  rdmanyk_tb_init(void);
void rdmanyk_tb_exit(void);

#endif
