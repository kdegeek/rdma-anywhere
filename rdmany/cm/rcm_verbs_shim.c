/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_verbs_shim.c - what librdmacm takes from rdma-core's libibverbs and the engine's own verbs front
 * (rdmany/engine/verbs_front.c) does not have, for a test build: librdmacm, the connection manager and rdma-core's example
 * programs linked over the engine's simulation, with no device and no kernel (rdma-core/linux/build-rdmacm.sh, its
 * "sim" programs). Never part of a library that is shipped.
 *
 * What is given: the conversions of the kernel's structures (the manager answers in those), a device's GUID (GID
 * 0's interface identifier, as rcm_sys_engine.c computes it), the P_Key index, and "not supported" for everything
 * the simulation lacks (completion channels, address handles, multicast, shared receive queues, ECE). A program
 * that needs those does not run this way; ucmatose and cmtime do.
 *
 * Every definition here is weak: where the engine's front has the function (address handles and shared receive
 * queues since the datagram and shared-receive-queue lines), the front's is the one linked.
 */
#define RCM_SHIM __attribute__((weak))
#include <errno.h>
#include <string.h>

#include <infiniband/verbs.h>
#include <infiniband/sa.h>
#include <infiniband/marshall.h>

#include "rcm_abi.h"

RCM_SHIM void ibv_copy_ah_attr_from_kern(struct ibv_ah_attr *dst, struct ib_uverbs_ah_attr *src)
{
	const struct rcm_ah_attr *s = (const struct rcm_ah_attr *)src;

	memset(dst, 0, sizeof(*dst));
	memcpy(dst->grh.dgid.raw, s->dgid, 16);
	dst->grh.flow_label = s->flow_label;
	dst->grh.sgid_index = s->sgid_index;
	dst->grh.hop_limit = s->hop_limit;
	dst->grh.traffic_class = s->traffic_class;
	dst->dlid = s->dlid;
	dst->sl = s->sl;
	dst->src_path_bits = s->src_path_bits;
	dst->static_rate = s->static_rate;
	dst->is_global = s->is_global;
	dst->port_num = s->port_num;
}

RCM_SHIM void ibv_copy_qp_attr_from_kern(struct ibv_qp_attr *dst, struct ib_uverbs_qp_attr *src)
{
	const struct rcm_qp_attr *s = (const struct rcm_qp_attr *)src;

	memset(dst, 0, sizeof(*dst));
	dst->qp_state = s->qp_state;
	dst->cur_qp_state = s->cur_qp_state;
	dst->path_mtu = s->path_mtu;
	dst->path_mig_state = s->path_mig_state;
	dst->qkey = s->qkey;
	dst->rq_psn = s->rq_psn;
	dst->sq_psn = s->sq_psn;
	dst->dest_qp_num = s->dest_qp_num;
	dst->qp_access_flags = s->qp_access_flags;
	dst->cap.max_send_wr = s->max_send_wr;
	dst->cap.max_recv_wr = s->max_recv_wr;
	dst->cap.max_send_sge = s->max_send_sge;
	dst->cap.max_recv_sge = s->max_recv_sge;
	dst->cap.max_inline_data = s->max_inline_data;
	ibv_copy_ah_attr_from_kern(&dst->ah_attr, (struct ib_uverbs_ah_attr *)&s->ah_attr);
	ibv_copy_ah_attr_from_kern(&dst->alt_ah_attr, (struct ib_uverbs_ah_attr *)&s->alt_ah_attr);
	dst->pkey_index = s->pkey_index;
	dst->alt_pkey_index = s->alt_pkey_index;
	dst->en_sqd_async_notify = s->en_sqd_async_notify;
	dst->sq_draining = s->sq_draining;
	dst->max_rd_atomic = s->max_rd_atomic;
	dst->max_dest_rd_atomic = s->max_dest_rd_atomic;
	dst->min_rnr_timer = s->min_rnr_timer;
	dst->port_num = s->port_num;
	dst->timeout = s->timeout;
	dst->retry_cnt = s->retry_cnt;
	dst->rnr_retry = s->rnr_retry;
	dst->alt_port_num = s->alt_port_num;
	dst->alt_timeout = s->alt_timeout;
}

RCM_SHIM void ibv_copy_path_rec_from_kern(struct ibv_sa_path_rec *dst, struct ib_user_path_rec *src)
{
	const struct rcm_path_rec *s = (const struct rcm_path_rec *)src;

	memset(dst, 0, sizeof(*dst));
	memcpy(dst->dgid.raw, s->dgid, 16);
	memcpy(dst->sgid.raw, s->sgid, 16);
	dst->dlid = s->dlid;
	dst->slid = s->slid;
	dst->raw_traffic = s->raw_traffic;
	dst->flow_label = s->flow_label;
	dst->reversible = s->reversible;
	dst->mtu = s->mtu;
	dst->pkey = s->pkey;
	dst->hop_limit = s->hop_limit;
	dst->traffic_class = s->traffic_class;
	dst->numb_path = s->numb_path;
	dst->sl = s->sl;
	dst->mtu_selector = s->mtu_selector;
	dst->rate_selector = s->rate_selector;
	dst->rate = s->rate;
	dst->packet_life_time_selector = s->packet_life_time_selector;
	dst->packet_life_time = s->packet_life_time;
	dst->preference = s->preference;
}

/* GID 0's interface identifier, from a context kept open (the simulation's node is opened once) */
__be64 ibv_get_device_guid(struct ibv_device *device)
{
	static struct { struct ibv_device *dev; struct ibv_context *ctx; } held[16];
	struct ibv_context *ctx = NULL;
	union ibv_gid g;
	__be64 v;
	int i;

	for (i = 0; i < 16 && held[i].dev; i++)
		if (held[i].dev == device)
			ctx = held[i].ctx;
	if (!ctx) {
		ctx = ibv_open_device(device);
		if (!ctx)
			return 0;
		if (i < 16) {
			held[i].dev = device;
			held[i].ctx = ctx;
		}
	}
	if (ibv_query_gid(ctx, 1, 0, &g))
		return 0;
	memcpy(&v, g.raw + 8, 8);
	return v;
}

RCM_SHIM int ibv_get_device_index(struct ibv_device *device)
{
	(void)device;
	return -1;
}

RCM_SHIM int ibv_get_pkey_index(struct ibv_context *context, uint8_t port_num, __be16 pkey)
{
	(void)context;
	(void)port_num;
	return pkey == htobe16(0xffff) ? 0 : -1;
}

RCM_SHIM const char *ibv_get_sysfs_path(void)
{
	return "/sys";
}

RCM_SHIM int ibv_read_sysfs_file(const char *dir, const char *file, char *buf, size_t size)
{
	(void)dir;
	(void)file;
	(void)buf;
	(void)size;
	errno = ENOENT;
	return -1;
}

RCM_SHIM struct ibv_comp_channel *ibv_create_comp_channel(struct ibv_context *context)
{
	(void)context;
	errno = ENOSYS;
	return NULL;
}

RCM_SHIM int ibv_destroy_comp_channel(struct ibv_comp_channel *channel)
{
	(void)channel;
	return ENOSYS;
}

RCM_SHIM int ibv_get_cq_event(struct ibv_comp_channel *channel, struct ibv_cq **cq, void **cq_context)
{
	(void)channel;
	(void)cq;
	(void)cq_context;
	errno = ENOSYS;
	return -1;
}

RCM_SHIM void ibv_ack_cq_events(struct ibv_cq *cq, unsigned int nevents)
{
	(void)cq;
	(void)nevents;
}

RCM_SHIM struct ibv_ah *ibv_create_ah(struct ibv_pd *pd, struct ibv_ah_attr *attr)
{
	(void)pd;
	(void)attr;
	errno = EOPNOTSUPP;
	return NULL;
}

RCM_SHIM int ibv_destroy_ah(struct ibv_ah *ah)
{
	(void)ah;
	return EOPNOTSUPP;
}

RCM_SHIM int ibv_attach_mcast(struct ibv_qp *qp, const union ibv_gid *gid, uint16_t lid)
{
	(void)qp;
	(void)gid;
	(void)lid;
	return EOPNOTSUPP;
}

RCM_SHIM int ibv_detach_mcast(struct ibv_qp *qp, const union ibv_gid *gid, uint16_t lid)
{
	(void)qp;
	(void)gid;
	(void)lid;
	return EOPNOTSUPP;
}

RCM_SHIM struct ibv_srq *ibv_create_srq(struct ibv_pd *pd, struct ibv_srq_init_attr *attr)
{
	(void)pd;
	(void)attr;
	errno = EOPNOTSUPP;
	return NULL;
}

RCM_SHIM int ibv_destroy_srq(struct ibv_srq *srq)
{
	(void)srq;
	return EOPNOTSUPP;
}

RCM_SHIM int ibv_query_ece(struct ibv_qp *qp, struct ibv_ece *ece)
{
	(void)qp;
	(void)ece;
	return EOPNOTSUPP;
}

RCM_SHIM int ibv_set_ece(struct ibv_qp *qp, struct ibv_ece *ece)
{
	(void)qp;
	(void)ece;
	return EOPNOTSUPP;
}
