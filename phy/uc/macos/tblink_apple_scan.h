/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * tblink_apple_scan.h - the cables to other hosts on this Mac, as the I/O registry shows them with no kernel
 * extension of ours: for the link over Apple's own RDMA (src/tblink_uc.c over src/ucdev_verbs.c), whose device
 * rdma_<interface> is tied to a cable's Thunderbolt IP interface. A walk of the registry that opens nothing and has
 * no hardware effect (src/tblink_apple_scan.c). macOS only.
 */
#ifndef TBLINK_APPLE_SCAN_H
#define TBLINK_APPLE_SCAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TBLINK_APPLE_UUID_MAX	40	/* a domain UUID as text (36 characters) and its terminator */
#define TBLINK_APPLE_KEY_MAX	80	/* two of them and a bar */
#define TBLINK_APPLE_MAX	16

struct tblink_apple_cable {
	uint32_t end;		/* which end of the cable this host is: 1 (the lower domain UUID) or 2 */
	uint32_t cable_id;	/* the cable's name byte: the hash of its key, as the Mac link computes it */
	uint32_t self;		/* 1: the far end is another host router of this same Mac (a cable from it to itself) */
	char key[TBLINK_APPLE_KEY_MAX];		/* "<lower domain UUID>|<higher>": the same text as rdmany_link_tb_macos_scan's */
	char local[TBLINK_APPLE_UUID_MAX];	/* this end's domain UUID */
	char peer[TBLINK_APPLE_UUID_MAX];	/* the far end's */
	char bsd[24];		/* the network interface of this end's port ("en2"; "": the port has none), from which
				 * Apple's RDMA device takes its name, rdma_<bsd> */
};

/* The cables present now, sorted by key (the order both ends compute): up to max entries, their count returned
 * (0 when there is none or the registry cannot be read). */
int tblink_apple_scan(struct tblink_apple_cable *out, int max);

/* Is a kernel extension of ours loaded on this Mac (whether it serves a cable or not)? Asked of the kernel's list of
 * loaded extensions by bundle identifier; nothing is opened. 1: yes; 0: no; -1: the list could not be read. */
int tblink_apple_kext_loaded(void);

#ifdef __cplusplus
}
#endif

#endif
