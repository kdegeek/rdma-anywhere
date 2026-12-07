/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Stand-in for rdma-core's util/rdma_nl.h when librdmacm is built on macOS (rdma-core/macos/build-rdmacm.sh puts
 * this directory first on the include path). There is no netlink and no libnl on a Mac: librdmacm's one use of it,
 * asking the kernel for its manager's character device and ABI (cma.c, check_abi_version_nl), fails at once here,
 * and librdmacm takes its sysfs path, which finds nothing either and assumes the newest ABI (4), the one the
 * connection manager in user space answers (rdmany/cm/rcm.c). Same guard as upstream's header, so that only one of
 * the two is ever read.
 */
#ifndef UTIL_RDMA_NL_H
#define UTIL_RDMA_NL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <rdma/rdma_netlink.h>

/* the attributes cma.c names (values unused: nothing is ever parsed) */
enum {
	RDMA_NLDEV_ATTR_CHARDEV = 1,
	RDMA_NLDEV_ATTR_CHARDEV_ABI,
	RDMA_NLDEV_ATTR_CHARDEV_NAME,
	RDMA_NLDEV_ATTR_MAX
};
#define NLE_PARSE_ERR 33

struct nl_msg;
struct nl_sock;
struct nlmsghdr;
struct nlattr;
struct nla_policy;
typedef int (*nl_recvmsg_msg_cb_t)(struct nl_msg *msg, void *arg);

static const struct nla_policy *const rdmanl_policy = NULL;

static inline struct nl_sock *rdmanl_socket_alloc(void)
{
	return NULL;
}

static inline void nl_socket_free(struct nl_sock *nl)
{
	(void)nl;
}

static inline int rdmanl_get_chardev(struct nl_sock *nl, int ibidx, const char *name, nl_recvmsg_msg_cb_t cb_func,
				     void *data)
{
	(void)nl;
	(void)ibidx;
	(void)name;
	(void)cb_func;
	(void)data;
	return -1;
}

static inline struct nlmsghdr *nlmsg_hdr(struct nl_msg *msg)
{
	(void)msg;
	return NULL;
}

static inline int nlmsg_parse(struct nlmsghdr *hdr, int hdrlen, struct nlattr **tb, int maxtype,
			      const struct nla_policy *policy)
{
	(void)hdr;
	(void)hdrlen;
	(void)tb;
	(void)maxtype;
	(void)policy;
	return -1;
}

static inline uint64_t nla_get_u64(const struct nlattr *nla)
{
	(void)nla;
	return 0;
}

static inline char *nla_get_string(const struct nlattr *nla)
{
	(void)nla;
	return (char *)"";
}

#endif
