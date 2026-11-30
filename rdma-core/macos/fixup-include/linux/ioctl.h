/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for <linux/ioctl.h>, absent on macOS: _IOWR() and kin. */
#ifndef RDMANY_DARWIN_LINUX_IOCTL_H
#define RDMANY_DARWIN_LINUX_IOCTL_H

/*
 * _IO(), _IOR(), _IOW() and _IOWR() as macOS defines them. For
 * RDMA_VERBS_IOCTL, _IOWR(0x1b, 1, struct ib_uverbs_ioctl_hdr) with its
 * 24-byte header, both systems give 0xc0181b01; the number is never handed
 * to a kernel here (the Darwin layer takes the command instead).
 */
#include <sys/types.h>
#include <sys/ioccom.h>

#endif /* RDMANY_DARWIN_LINUX_IOCTL_H */
