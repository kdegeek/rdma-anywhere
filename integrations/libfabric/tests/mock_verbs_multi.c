// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * mock_verbs_multi.c - minimal mock verbs library (loaded via FI_RDMANY_VERBS_LIB)
 * for unit-testing libfabric's multi-cable HELLO_MULTI / SPROOF_MULTI handshake
 * and rdmanydv_set_join_devs() without hardware or kernel modules.
 *
 * Environment:
 *   MOCK_CABLES   semicolon-separated entries "<dev>:<local_uuid>:<peer_uuid>"
 *   MOCK_HOST_ID  numeric host id (default 1), embedded into synthetic GIDs so
 *                 two simulated hosts have distinct GID tables
 *   MOCK_JOIN_LOG optional file path where rdmanydv_set_join_devs calls are logged
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/verbs.h>

#define MOCK_MAX_DEVS 16

struct mock_dev {
	struct ibv_device dev;
	char local_uuid[40];
	char peer_uuid[40];
	int idx;
};

struct mock_ctx {
	struct ibv_context ctx;
	int dev_idx;
	int bound;
	int join_n;
	char join_devs[8][64];
};

static struct mock_dev g_devs[MOCK_MAX_DEVS];
static int g_ndevs;
static int g_parsed;
static uint32_t g_next_qpn = 100;

static void parse_cables(void)
{
	const char *env = getenv("MOCK_CABLES");
	const char *p;

	if (g_parsed)
		return;
	g_parsed = 1;
	if (!env || !*env)
		return;
	p = env;
	while (*p && g_ndevs < MOCK_MAX_DEVS) {
		const char *semi = strchr(p, ';');
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		char entry[256];
		char *c1, *c2;

		if (len > 0 && len < sizeof(entry)) {
			memcpy(entry, p, len);
			entry[len] = '\0';
			c1 = strchr(entry, ':');
			c2 = c1 ? strchr(c1 + 1, ':') : NULL;
			if (c1 && c2) {
				struct mock_dev *d = &g_devs[g_ndevs];

				*c1++ = '\0';
				*c2++ = '\0';
				memset(d, 0, sizeof(*d));
				snprintf(d->dev.name, sizeof(d->dev.name), "%.63s", entry);
				snprintf(d->dev.dev_name, sizeof(d->dev.dev_name), "%.63s", entry);
				snprintf(d->dev.ibdev_path, sizeof(d->dev.ibdev_path), "/mock/%.63s", entry);
				snprintf(d->dev.dev_path, sizeof(d->dev.dev_path), "/mock/%.63s", entry);
				snprintf(d->local_uuid, sizeof(d->local_uuid), "%.39s", c1);
				snprintf(d->peer_uuid, sizeof(d->peer_uuid), "%.39s", c2);
				d->idx = g_ndevs;
				g_ndevs++;
			}
		}
		if (!semi)
			break;
		p = semi + 1;
	}
}

static int mock_post_send(struct ibv_qp *qp, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr)
{
	(void)qp;
	(void)wr;
	if (bad_wr)
		*bad_wr = NULL;
	return 0;
}

static int mock_post_recv(struct ibv_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr)
{
	(void)qp;
	(void)wr;
	if (bad_wr)
		*bad_wr = NULL;
	return 0;
}

static int mock_poll_cq(struct ibv_cq *cq, int num_entries, struct ibv_wc *wc)
{
	(void)cq;
	(void)num_entries;
	(void)wc;
	return 0;
}

struct ibv_device **ibv_get_device_list(int *num_devices)
{
	struct ibv_device **list;

	parse_cables();
	list = calloc((size_t)g_ndevs + 1, sizeof(*list));
	if (!list)
		return NULL;
	for (int i = 0; i < g_ndevs; i++)
		list[i] = &g_devs[i].dev;
	if (num_devices)
		*num_devices = g_ndevs;
	return list;
}

void ibv_free_device_list(struct ibv_device **list)
{
	free(list);
}

const char *ibv_get_device_name(struct ibv_device *device)
{
	return device ? device->name : NULL;
}

int ibv_read_sysfs_file(const char *dir, const char *file, char *buf, size_t size)
{
	parse_cables();
	if (!dir || !file || !buf || size == 0 || strcmp(file, "position") != 0)
		return -1;
	for (int i = 0; i < g_ndevs; i++) {
		if (!strcmp(dir, g_devs[i].dev.ibdev_path)) {
			int n = snprintf(buf, size, "pos local %s peer %s\n",
					 g_devs[i].local_uuid, g_devs[i].peer_uuid);
			return n > 0 ? n : -1;
		}
	}
	return -1;
}

struct ibv_context *ibv_open_device(struct ibv_device *device)
{
	struct mock_ctx *mc;
	int idx = -1;

	parse_cables();
	for (int i = 0; i < g_ndevs; i++)
		if (device == &g_devs[i].dev)
			idx = i;
	if (idx < 0)
		return NULL;
	mc = calloc(1, sizeof(*mc));
	if (!mc)
		return NULL;
	mc->ctx.device = device;
	mc->ctx.ops.post_send = mock_post_send;
	mc->ctx.ops.post_recv = mock_post_recv;
	mc->ctx.ops.poll_cq = mock_poll_cq;
	mc->dev_idx = idx;
	return &mc->ctx;
}

int ibv_close_device(struct ibv_context *context)
{
	free(context);
	return 0;
}

int ibv_query_device(struct ibv_context *context, struct ibv_device_attr *device_attr)
{
	(void)context;
	memset(device_attr, 0, sizeof(*device_attr));
	device_attr->max_qp = 64;
	device_attr->max_qp_wr = 1024;
	device_attr->max_cqe = 1024;
	device_attr->max_sge = 8;
	device_attr->phys_port_cnt = 1;
	return 0;
}

int ibv_query_port(struct ibv_context *context, uint8_t port_num, struct ibv_port_attr *port_attr)
{
	(void)context;
	(void)port_num;
	memset(port_attr, 0, sizeof(*port_attr));
	port_attr->state = IBV_PORT_ACTIVE;
	port_attr->max_mtu = IBV_MTU_4096;
	port_attr->active_mtu = IBV_MTU_4096;
	port_attr->gid_tbl_len = 2;
	port_attr->lid = 2;
	return 0;
}

int ibv_query_gid(struct ibv_context *context, uint8_t port_num, int index, union ibv_gid *gid)
{
	struct mock_ctx *mc = (struct mock_ctx *)context;
	const char *hid_env = getenv("MOCK_HOST_ID");
	unsigned int hid = hid_env && *hid_env ? (unsigned int)strtoul(hid_env, NULL, 0) : 1;

	(void)port_num;
	memset(gid, 0, sizeof(*gid));
	if (index == 0) {
		gid->raw[0] = 0xfe;
		gid->raw[1] = 0x80;
		gid->raw[14] = (uint8_t)hid;
		gid->raw[15] = 0x01;
		return 0;
	}
	if (index == 1) {
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		gid->raw[12] = 169;
		gid->raw[13] = 254;
		gid->raw[14] = (uint8_t)hid;
		gid->raw[15] = (uint8_t)(mc->dev_idx + 1);
		return 0;
	}
	return -1;
}

struct ibv_pd *ibv_alloc_pd(struct ibv_context *context)
{
	struct ibv_pd *pd = calloc(1, sizeof(*pd));

	if (pd)
		pd->context = context;
	return pd;
}

int ibv_dealloc_pd(struct ibv_pd *pd)
{
	free(pd);
	return 0;
}

struct ibv_mr *ibv_reg_mr(struct ibv_pd *pd, void *addr, size_t length, int access)
{
	struct ibv_mr *mr = calloc(1, sizeof(*mr));

	(void)access;
	if (mr) {
		mr->context = pd->context;
		mr->pd = pd;
		mr->addr = addr;
		mr->length = length;
		mr->lkey = 0x1001;
		mr->rkey = 0x1001;
	}
	return mr;
}

int ibv_dereg_mr(struct ibv_mr *mr)
{
	free(mr);
	return 0;
}

struct ibv_cq *ibv_create_cq(struct ibv_context *context, int cqe, void *cq_context,
			     struct ibv_comp_channel *channel, int comp_vector)
{
	struct ibv_cq *cq = calloc(1, sizeof(*cq));

	(void)channel;
	(void)comp_vector;
	if (cq) {
		cq->context = context;
		cq->cq_context = cq_context;
		cq->cqe = cqe;
	}
	return cq;
}

int ibv_destroy_cq(struct ibv_cq *cq)
{
	free(cq);
	return 0;
}

struct ibv_qp *ibv_create_qp(struct ibv_pd *pd, struct ibv_qp_init_attr *attr)
{
	struct ibv_qp *qp = calloc(1, sizeof(*qp));

	if (qp) {
		qp->context = pd->context;
		qp->pd = pd;
		qp->send_cq = attr->send_cq;
		qp->recv_cq = attr->recv_cq;
		qp->qp_type = attr->qp_type;
		qp->qp_num = __atomic_fetch_add(&g_next_qpn, 1, __ATOMIC_RELAXED);
		qp->state = IBV_QPS_RESET;
	}
	return qp;
}

int ibv_destroy_qp(struct ibv_qp *qp)
{
	free(qp);
	return 0;
}

int ibv_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int attr_mask)
{
	struct mock_ctx *mc = (struct mock_ctx *)qp->context;

	if (attr_mask & IBV_QP_STATE) {
		qp->state = attr->qp_state;
		if (attr->qp_state == IBV_QPS_RTR) {
			const char *log = getenv("MOCK_JOIN_LOG");

			mc->bound = 1;
			if (log && *log) {
				FILE *f = fopen(log, "a");
				if (f) {
					fprintf(f, "RTR dev=%s join_n=%d\n",
						mc->ctx.device->name, mc->join_n);
					fclose(f);
				}
			}
		}
	}
	return 0;
}

const char *ibv_wc_status_str(enum ibv_wc_status status)
{
	(void)status;
	return "mock";
}

int rdmanydv_qp_reads_status(struct ibv_qp *qp)
{
	(void)qp;
	return 0;
}

int rdmanydv_qp_failure(struct ibv_qp *qp)
{
	(void)qp;
	return 0;
}

int rdmanydv_set_join_devs(struct ibv_context *ctx, const char *const *devs, int n)
{
	struct mock_ctx *mc = (struct mock_ctx *)ctx;
	const char *log = getenv("MOCK_JOIN_LOG");

	if (!mc || !devs || n < 1 || n > 4)
		return EINVAL;
	if (mc->bound)
		return EBUSY;
	mc->join_n = n;
	for (int i = 0; i < n; i++)
		snprintf(mc->join_devs[i], sizeof(mc->join_devs[i]), "%s", devs[i]);
	if (log && *log) {
		FILE *f = fopen(log, "a");
		if (f) {
			fprintf(f, "SET_JOIN n=%d devs=", n);
			for (int i = 0; i < n; i++)
				fprintf(f, "%s%s", i ? "+" : "", devs[i]);
			fprintf(f, "\n");
			fclose(f);
		}
	}
	return 0;
}
