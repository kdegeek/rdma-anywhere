/* SPDX-License-Identifier: GPL-2.0-only */
/* rdmany_kernel.h - rdmany_tb, kernel side only: what main.c, ibdev.c and the backends share. */
#ifndef RDMANY_KERNEL_H
#define RDMANY_KERNEL_H

#include "linkcore.h"

#define RDMANY_TB_VERSION "0.1.0"

extern unsigned int rdmanyk_reg_max_mb;
extern unsigned int rdmanyk_trust_default;

/* main.c */
u64  rdmanyk_hash(const void *data, size_t len);
u64  rdmanyk_host_id(const u8 *fallback_uuid);	/* this host, the same on all its devices */
void rdmanyk_kpos_init(struct lcore_pos *pos);	/* after lcore_pos_init: the slow work */
void rdmanyk_kpos_stop(struct lcore_pos *pos);	/* before lcore_pos_destroy */
/* a DMA address at or above 4 GiB is handed to the controller: one line, the first time */
void rdmanyk_dma_high_say(struct lcore_pos *pos);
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
