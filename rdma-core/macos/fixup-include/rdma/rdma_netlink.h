/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for the kernel's rdma_netlink.h (GPL-2.0 only, not carried). */
/*
 * Same guard as the kernel's header, so that only one of the two is ever
 * read if both are on the include path.
 */
#ifndef _UAPI_RDMA_NETLINK_H
#define _UAPI_RDMA_NETLINK_H

/*
 * The node type of an RDMA device as the kernel reports it (netlink
 * attribute RDMA_NLDEV_ATTR_DEV_NODE_TYPE, sysfs file node_type). The first
 * three are the NodeType values of the InfiniBand NodeInfo attribute.
 * decode_knode_type() in init.c turns them into enum ibv_node_type.
 */
enum {
	RDMA_NODE_IB_CA = 1,
	RDMA_NODE_IB_SWITCH = 2,
	RDMA_NODE_IB_ROUTER = 3,
	RDMA_NODE_RNIC = 4,
	RDMA_NODE_USNIC = 5,
	RDMA_NODE_USNIC_UDP = 6,
	RDMA_NODE_UNSPECIFIED = 7,
};

#endif /* _UAPI_RDMA_NETLINK_H */
