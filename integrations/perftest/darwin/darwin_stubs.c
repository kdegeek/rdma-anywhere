// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * perftest on macOS: the two rdma-core libraries perftest links that this
 * build does not use, as calls that fail.
 *
 * librdmacm (the connection manager): perftest uses it only with -R (and for
 * its UD and multicast handling under -R). Without -R perftest exchanges its
 * queue pair numbers, keys and addresses over its own TCP connection, which
 * is what runs here. Every call fails with ENOSYS and the first one says why.
 * (This tree builds a librdmacm for macOS, rdma-core/macos/build-rdmacm.sh;
 * linking perftest to it in place of these calls has not been tried.)
 *
 * libibumad (management datagrams): perftest uses it only to join an
 * InfiniBand multicast group through the subnet administrator (send tests
 * with -g on an InfiniBand link layer). The rdmany device's link layer is
 * Ethernet, where perftest never asks; the calls fail all the same.
 *
 * The declarations are upstream's (rdma-core 61.0's librdmacm/rdma_cma.h and
 * libibumad/umad.h, copied unchanged into the build by
 * build-perftest-macos.sh), so a signature that differs does not compile.
 */
#include <errno.h>
#include <stdio.h>

#include <rdma/rdma_cma.h>
#include <infiniband/umad.h>

static void cm_absent(void)
{
	static int said;

	if (!said++)
		fprintf(stderr, "perftest (macOS): this build has no librdmacm: run without -R "
				"(perftest's own TCP exchange)\n");
	errno = ENOSYS;
}

struct rdma_event_channel *rdma_create_event_channel(void)
{
	cm_absent();
	return NULL;
}

void rdma_destroy_event_channel(struct rdma_event_channel *channel)
{
	(void)channel;
}

int rdma_create_id(struct rdma_event_channel *channel, struct rdma_cm_id **id, void *context,
		   enum rdma_port_space ps)
{
	(void)channel;
	(void)context;
	(void)ps;
	if (id)
		*id = NULL;
	cm_absent();
	return -1;
}

int rdma_destroy_id(struct rdma_cm_id *id)
{
	(void)id;
	cm_absent();
	return -1;
}

int rdma_bind_addr(struct rdma_cm_id *id, struct sockaddr *addr)
{
	(void)id;
	(void)addr;
	cm_absent();
	return -1;
}

int rdma_resolve_addr(struct rdma_cm_id *id, struct sockaddr *src_addr, struct sockaddr *dst_addr, int timeout_ms)
{
	(void)id;
	(void)src_addr;
	(void)dst_addr;
	(void)timeout_ms;
	cm_absent();
	return -1;
}

int rdma_resolve_route(struct rdma_cm_id *id, int timeout_ms)
{
	(void)id;
	(void)timeout_ms;
	cm_absent();
	return -1;
}

int rdma_create_qp(struct rdma_cm_id *id, struct ibv_pd *pd, struct ibv_qp_init_attr *qp_init_attr)
{
	(void)id;
	(void)pd;
	(void)qp_init_attr;
	cm_absent();
	return -1;
}

int rdma_create_qp_ex(struct rdma_cm_id *id, struct ibv_qp_init_attr_ex *qp_init_attr)
{
	(void)id;
	(void)qp_init_attr;
	cm_absent();
	return -1;
}

void rdma_destroy_qp(struct rdma_cm_id *id)
{
	(void)id;
}

int rdma_connect(struct rdma_cm_id *id, struct rdma_conn_param *conn_param)
{
	(void)id;
	(void)conn_param;
	cm_absent();
	return -1;
}

int rdma_listen(struct rdma_cm_id *id, int backlog)
{
	(void)id;
	(void)backlog;
	cm_absent();
	return -1;
}

int rdma_accept(struct rdma_cm_id *id, struct rdma_conn_param *conn_param)
{
	(void)id;
	(void)conn_param;
	cm_absent();
	return -1;
}

int rdma_reject(struct rdma_cm_id *id, const void *private_data, uint8_t private_data_len)
{
	(void)id;
	(void)private_data;
	(void)private_data_len;
	cm_absent();
	return -1;
}

int rdma_disconnect(struct rdma_cm_id *id)
{
	(void)id;
	cm_absent();
	return -1;
}

int rdma_join_multicast(struct rdma_cm_id *id, struct sockaddr *addr, void *context)
{
	(void)id;
	(void)addr;
	(void)context;
	cm_absent();
	return -1;
}

int rdma_leave_multicast(struct rdma_cm_id *id, struct sockaddr *addr)
{
	(void)id;
	(void)addr;
	cm_absent();
	return -1;
}

int rdma_get_cm_event(struct rdma_event_channel *channel, struct rdma_cm_event **event)
{
	(void)channel;
	if (event)
		*event = NULL;
	cm_absent();
	return -1;
}

int rdma_ack_cm_event(struct rdma_cm_event *event)
{
	(void)event;
	cm_absent();
	return -1;
}

const char *rdma_event_str(enum rdma_cm_event_type event)
{
	(void)event;
	return "RDMA_CM_EVENT (no librdmacm in this build)";
}

int rdma_set_option(struct rdma_cm_id *id, int level, int optname, void *optval, size_t optlen)
{
	(void)id;
	(void)level;
	(void)optname;
	(void)optval;
	(void)optlen;
	cm_absent();
	return -1;
}

int rdma_getaddrinfo(const char *node, const char *service, const struct rdma_addrinfo *hints,
		     struct rdma_addrinfo **res)
{
	(void)node;
	(void)service;
	(void)hints;
	if (res)
		*res = NULL;
	cm_absent();
	return -1;
}

void rdma_freeaddrinfo(struct rdma_addrinfo *res)
{
	(void)res;
}

static void umad_absent(void)
{
	static int said;

	if (!said++)
		fprintf(stderr, "perftest (macOS): there is no libibumad on macOS (no InfiniBand multicast join)\n");
	errno = ENOSYS;
}

int umad_init(void)
{
	umad_absent();
	return -1;
}

int umad_open_port(const char *ca_name, int portnum)
{
	(void)ca_name;
	(void)portnum;
	umad_absent();
	return -1;
}

int umad_close_port(int portid)
{
	(void)portid;
	return 0;
}

void *umad_get_mad(void *umad)
{
	return umad;
}

size_t umad_size(void)
{
	return 0;
}

int umad_set_addr(void *umad, int dlid, int dqp, int sl, int qkey)
{
	(void)umad;
	(void)dlid;
	(void)dqp;
	(void)sl;
	(void)qkey;
	umad_absent();
	return -1;
}

int umad_set_pkey(void *umad, int pkey_index)
{
	(void)umad;
	(void)pkey_index;
	umad_absent();
	return -1;
}

int umad_send(int portid, int agentid, void *umad, int length, int timeout_ms, int retries)
{
	(void)portid;
	(void)agentid;
	(void)umad;
	(void)length;
	(void)timeout_ms;
	(void)retries;
	umad_absent();
	return -1;
}

int umad_recv(int portid, void *umad, int *length, int timeout_ms)
{
	(void)portid;
	(void)umad;
	(void)length;
	(void)timeout_ms;
	umad_absent();
	return -1;
}

int umad_register(int portid, int mgmt_class, int mgmt_version, uint8_t rmpp_version,
		  long method_mask[16 / sizeof(long)])
{
	(void)portid;
	(void)mgmt_class;
	(void)mgmt_version;
	(void)rmpp_version;
	(void)method_mask;
	umad_absent();
	return -1;
}

int umad_unregister(int portid, int agentid)
{
	(void)portid;
	(void)agentid;
	return 0;
}
