// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Neighbour resolution for RoCE, where there is no netlink.
 *
 * Replaces neigh.c, which asks the kernel's route and neighbour tables over
 * netlink for the Ethernet address behind a GID. Its one user is
 * ibv_resolve_eth_l2_from_gid() (verbs.c). Here neigh_init_resources()
 * fails as upstream's does when it cannot open a netlink socket, so that
 * call returns -ENOSYS before it uses anything else; the other functions
 * are there for the link, and fail or do nothing. No socket, no timer.
 */
#define _GNU_SOURCE
#include <config.h>

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "../neigh.h"

int neigh_init_resources(struct get_neigh_handler *neigh_handler, int timeout)
{
	neigh_handler->sock = NULL;
	neigh_handler->link_cache = NULL;
	neigh_handler->neigh_cache = NULL;
	neigh_handler->route_cache = NULL;
	neigh_handler->oif = -1;
	neigh_handler->vid = -1;
	neigh_handler->filter_neigh = NULL;
	neigh_handler->found_ll_addr = NULL;
	neigh_handler->dst = NULL;
	neigh_handler->src = NULL;
	neigh_handler->timeout = timeout;

	errno = ENOSYS;
	return -ENOSYS;
}

void neigh_free_resources(struct get_neigh_handler *neigh_handler)
{
	/* neigh_init_resources() acquired nothing. */
}

int neigh_set_dst(struct get_neigh_handler *neigh_handler,
		  int family, void *buf, size_t size)
{
	/* Non-zero is failure, as upstream's. */
	return 1;
}

int neigh_set_src(struct get_neigh_handler *neigh_handler,
		  int family, void *buf, size_t size)
{
	return 1;
}

int neigh_get_oif_from_src(struct get_neigh_handler *neigh_handler)
{
	errno = ENXIO;
	return -ENODEV;
}

void neigh_set_oif(struct get_neigh_handler *neigh_handler, int oif)
{
	neigh_handler->oif = oif;
}

int process_get_neigh(struct get_neigh_handler *neigh_handler)
{
	return -ENOSYS;
}

uint16_t neigh_get_vlan_id_from_dev(struct get_neigh_handler *neigh_handler)
{
	errno = EINVAL;
	return 0xffff;
}

void neigh_set_vlan_id(struct get_neigh_handler *neigh_handler, uint16_t vid)
{
	if (vid <= 0xfff)
		neigh_handler->vid = vid;
}

int neigh_get_ll(struct get_neigh_handler *neigh_handler, void *addr_buf,
		 int addr_size)
{
	return -EINVAL;
}
