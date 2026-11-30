// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * verbs_front.c - the verbs calls of librdmany-engine (the engine's design notes, section 9).
 *
 * Unreliable-connection queue pairs implemented in software on the rdma-anywhere
 * transport: two-sided send and receive, polled completion queues, no
 * interrupts. Provider-private structures embed the public ibv_* structure
 * first, so that the public pointer is the private one.
 *
 * Locking: completion queue lock, then queue pair lock; never two completion
 * queue locks at once.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <infiniband/verbs.h>

/* rdma-core's header (and Apple's, which derives from it) turns two of the
 * calls into macros over inline wrappers; the wrappers end in the exported
 * symbols defined here. There the symbol ibv_query_port takes the
 * compatibility structure, a prefix of struct ibv_port_attr. */
#ifdef ibv_query_port
#undef ibv_query_port
#define RDMANY_VERBS_PORT_ATTR struct _compat_ibv_port_attr
#else
#define RDMANY_VERBS_PORT_ATTR struct ibv_port_attr
#endif
#ifdef ibv_reg_mr
#undef ibv_reg_mr
#endif

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"
#include "rdmany/transport.h"

/* Devices of one process: the engine's own list and a glue's (provider.c adds one per cable position or join it
 * holds, and one per routed peer it reaches, up to RDMANY_MAX_FAR = 256 of those): room for both, with a margin.
 * A full table refuses the next device with a line (rdmany_verbs_device_add), never silently. */
#define RDMANY_VERBS_MAX_DEVS   512
#define RDMANY_VERBS_MAX_MRS    16384
/* Queue pairs of one device in one process: the figure query_device reports and ibv_create_qp holds (ENOMEM past
 * it), the same as the Linux module's (RDMANY_TB_MAX_QP) and the Darwin seam's. How many of them one process
 * connects to one peer is the format's own limit (RDMANY_NCHAN), refused at ready-to-receive: verbs has no figure for
 * it. */
#define RDMANY_VERBS_MAX_QP     1024
#define RDMANY_VERBS_MAX_INLINE 256
#define RDMANY_VERBS_NOTE_MIN   16384           /* sends from this size on may leave straight from their region (zero copy) */
#define RDMANY_VERBS_MAX_WR     4096

/* The table of devices (g_devs) is the engine's own list (devices_init, from the bottom) and a glue's devices
 * (rdmany_verbs_device_add, from the top): an entry is taken and freed under g_add_lock (ops not NULL: taken). What an open
 * changes (node, info, opens) is the device's lock's; rdmany_verbs_device_del takes both, the table's first. */
struct rdmany_verbs_dev {
	struct ibv_device ibv;
	char spec[RDMANY_SPEC_MAX];
	const struct rdmany_backend_ops *ops;
	pthread_mutex_t lock;
	struct rdmany_node *node;
	struct rdmany_node_info info;
	int opens;
	unsigned nqps;                /* queue pairs made on the device and not destroyed (RDMANY_VERBS_MAX_QP); the lock's */
	uint32_t next_qpn;
	unsigned mr_hint;
	struct ibv_mr *mrs[RDMANY_VERBS_MAX_MRS];
};

struct rdmany_verbs_ctx {
	struct ibv_context ibv;
	struct rdmany_verbs_dev *dev;
};

struct rdmany_verbs_mr {
	struct ibv_mr ibv;
	struct rdmany_verbs_dev *dev;     /* outlives the context: a caller may deregister after closing it */
};

struct rdmany_verbs_swr {
	uint64_t wr_id;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	int niov;
	unsigned flags;
	void *copy;               /* inline data kept while the request waits */
	void *region;             /* its registered region when the message may leave straight from it, else NULL */
	size_t region_len;
};

struct rdmany_verbs_held {                /* a send completion kept until its frames have left this host, and, on a */
	uint64_t wr_id;           /* reliable queue pair, until the peer has taken the message */
	uint64_t mark;
	uint64_t ack;             /* the message's number on its channel; 0: no acknowledgement awaited */
};

struct rdmany_verbs_rwr {
	uint64_t wr_id;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	int niov;
	void *region;
	size_t region_len;
};

struct rdmany_verbs_qp;

struct rdmany_verbs_cq {
	struct ibv_cq ibv;
	atomic_flag lock;
	struct ibv_wc *ring;
	unsigned cap, head, count;
	atomic_uint held;         /* completions kept back by its queue pairs: their room is reserved */
	struct rdmany_verbs_qp *send_qps, *recv_qps;
	int nqps;
};

struct rdmany_verbs_qp {
	struct ibv_qp ibv;
	struct rdmany_verbs_dev *dev;
	atomic_flag lock;
	struct rdmany_chan *chan;
	struct ibv_qp_cap cap;
	int sq_sig_all;
	uint32_t dest_qpn;
	int dead;
	int peer_left;                /* it failed because its peer closed in order (qp_chan_failed); 0 once the
	                               * application moves it to the error state itself */
	int told;                     /* a glue's policy was told of its failure (rdmany_qp_failed_hook) */
	struct rdmany_verbs_swr *sq;
	unsigned sq_head, sq_count;
	struct rdmany_verbs_held *held;       /* completions of sends whose frames point into the caller's memory */
	unsigned held_head, held_count, held_cap;
	uint64_t last_mark;           /* the latest such send of this queue pair, 0 once known to have left */
	uint64_t wait_since_ns;       /* its sends wait and its peer was never heard, since then; 0: not so */
	uint64_t quiet_since_ns;      /* its peer closed in order and its receives are kept under the quiet rule, since
	                               * then; 0: not so */
	struct rdmany_verbs_rwr *early;       /* receives posted before the queue pair has a peer */
	unsigned early_count;
	struct rdmany_verbs_qp *next_send, *next_recv;
};

/* Entries are allocated when first taken and never freed (a freed one is taken again): a device holds its table of
 * regions (128 KiB), so a table of 512 devices in place would weigh 64 MiB in every process. The pointers are
 * stored under g_add_lock and read with acquire loads anywhere (dev_ours). */
static struct rdmany_verbs_dev *g_devs[RDMANY_VERBS_MAX_DEVS];
static int g_ndevs;

/* Entry i, allocated if it never was. g_add_lock held. NULL without memory. */
static struct rdmany_verbs_dev *dev_at(int i)
{
	struct rdmany_verbs_dev *d = g_devs[i];

	if (!d && (d = calloc(1, sizeof(*d))))
		__atomic_store_n(&g_devs[i], d, __ATOMIC_RELEASE);
	return d;
}

/* Is d one of the table's entries (a device this engine handed out)? Any thread. */
static int dev_ours(const struct rdmany_verbs_dev *d)
{
	for (int i = 0; d && i < RDMANY_VERBS_MAX_DEVS; i++)
		if (__atomic_load_n(&g_devs[i], __ATOMIC_ACQUIRE) == d)
			return 1;
	return 0;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void spin_lock(atomic_flag *f)
{
	while (atomic_flag_test_and_set_explicit(f, memory_order_acquire))
		rdmany_arch_pause();
}

static void spin_unlock(atomic_flag *f)
{
	atomic_flag_clear_explicit(f, memory_order_release);
}

const struct rdmany_backend_ops *rdmany_backend_default(void)
{
	const char *name = getenv("RDMANY_BACKEND");
	if (name && !strcmp(name, "shm"))
		return &rdmany_backend_shm;
	if (name && !strcmp(name, "sim"))
		return &rdmany_backend_sim;
	if (name && !strcmp(name, "sim-route"))
		return &rdmany_backend_sim_route;
	if (name && !strcmp(name, "sim-lanes"))
		return &rdmany_backend_sim_lanes;
#ifdef __linux__
	if (name && !strcmp(name, "tb"))
		return &rdmany_backend_tb;
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_backend_tb_route;
	if (name && !strcmp(name, "tb-lanes"))
		return &rdmany_backend_tb_lanes;
	if (!getenv("RDMANY_SIM"))
		return &rdmany_backend_tb;
#endif
#ifdef __APPLE__
	if (name && !strcmp(name, "tb"))
		return &rdmany_backend_tb;
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_backend_tb_route;
	if (name && !strcmp(name, "tb-lanes"))
		return &rdmany_backend_tb_lanes;
	if (!getenv("RDMANY_SIM"))
		return &rdmany_backend_tb;
#endif
	return &rdmany_backend_shm;
}

static pthread_mutex_t g_add_lock = PTHREAD_MUTEX_INITIALIZER;

/* The engine's own list, once: under the table's lock (a glue may be adding devices from another thread), from the
 * bottom, up to the first entry a glue holds. */
static void devices_init(void)
{
	const struct rdmany_backend_ops *ops = rdmany_backend_default();
	char (*specs)[RDMANY_SPEC_MAX] = calloc(RDMANY_VERBS_MAX_DEVS, RDMANY_SPEC_MAX);     /* 32 KiB: not on a caller's stack */
	int n = specs ? ops->enumerate(specs, RDMANY_VERBS_MAX_DEVS) : 0, i;

	if (!specs)
		fprintf(stderr, "rdmany: no memory for the list of devices\n");
	pthread_mutex_lock(&g_add_lock);
	for (i = 0; i < n && !(g_devs[i] && g_devs[i]->ops); i++) {
		struct rdmany_verbs_dev *d = dev_at(i);

		if (!d)
			break;
		memcpy(d->spec, specs[i], sizeof(d->spec));
		d->ops = ops;
		pthread_mutex_init(&d->lock, NULL);
		d->ibv.node_type = IBV_NODE_CA;
		d->ibv.transport_type = IBV_TRANSPORT_IB;
		snprintf(d->ibv.name, sizeof(d->ibv.name), "rdmany%d", i);
		snprintf(d->ibv.dev_name, sizeof(d->ibv.dev_name), "rdmany%d", i);
		snprintf(d->ibv.dev_path, sizeof(d->ibv.dev_path), "rdmany:%s:%s", ops->name, d->spec);
		d->next_qpn = (((uint32_t)getpid() * 2654435761u) & 0x3FFF00u) | 0x11u;
	}
	g_ndevs = i;
	pthread_mutex_unlock(&g_add_lock);
	if (i < n)
		fprintf(stderr, "rdmany: %d devices found and %d listed: the table is full from %s on (its other entries "
			"are a glue's)\n", n, i, specs[i]);
	free(specs);
}

/* ---- devices of a glue that has its own list (rdma-core's) -------------------- */

struct ibv_device *rdmany_verbs_device_add(const struct rdmany_backend_ops *ops, const char *spec, const char *name)
{
	struct rdmany_verbs_dev *d = NULL;

	pthread_mutex_lock(&g_add_lock);
	/* from the top of the table: the engine's own list, if it is ever asked for, fills it from the bottom */
	for (int i = RDMANY_VERBS_MAX_DEVS - 1; i >= 0 && !d; i--)
		if (!(g_devs[i] && g_devs[i]->ops))
			d = dev_at(i);
	if (d) {
		memset(d, 0, sizeof(*d));
		snprintf(d->spec, sizeof(d->spec), "%s", spec);
		d->ops = ops;
		pthread_mutex_init(&d->lock, NULL);
		d->ibv.node_type = IBV_NODE_CA;
		d->ibv.transport_type = IBV_TRANSPORT_IB;
		snprintf(d->ibv.name, sizeof(d->ibv.name), "%s", name);
		snprintf(d->ibv.dev_name, sizeof(d->ibv.dev_name), "%s", name);
		snprintf(d->ibv.dev_path, sizeof(d->ibv.dev_path), "rdmany:%s:%s", ops->name, spec);
		d->next_qpn = (((uint32_t)getpid() * 2654435761u) & 0x3FFF00u) | 0x11u;
	}
	pthread_mutex_unlock(&g_add_lock);
	if (!d)
		fprintf(stderr, "rdmany: device %s (%s) is not added: this process holds %d devices already, the most it "
			"can\n", name, spec, RDMANY_VERBS_MAX_DEVS);
	return d ? &d->ibv : NULL;
}

/* The entry is freed only when no context holds the device. opens is changed by ibv_open_device and
 * ibv_close_device under the device's lock, which is taken here to read it (it was read under the table's lock
 * alone: a close or an open on another thread could be under way). An open that comes after the entry was freed
 * fails (ibv_open_device looks at ops under the device's lock). */
void rdmany_verbs_device_del(struct ibv_device *dev)
{
	struct rdmany_verbs_dev *d = (struct rdmany_verbs_dev *)dev;

	if (!dev_ours(d))
		return;
	pthread_mutex_lock(&g_add_lock);
	if (d->ops) {           /* (an entry never taken has no lock to take) */
		pthread_mutex_lock(&d->lock);
		if (!d->opens)
			d->ops = NULL;
		pthread_mutex_unlock(&d->lock);
	}
	pthread_mutex_unlock(&g_add_lock);
}

/* ---- devices ---------------------------------------------------------------- */

struct ibv_device **ibv_get_device_list(int *num_devices)
{
	pthread_once(&g_once, devices_init);
	struct ibv_device **list = calloc((size_t)g_ndevs + 1, sizeof(*list));
	if (!list) {
		errno = ENOMEM;
		return NULL;
	}
	for (int i = 0; i < g_ndevs; i++)
		list[i] = &g_devs[i]->ibv;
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

static int rdmany_verbs_poll_cq(struct ibv_cq *cq, int num_entries, struct ibv_wc *wc);
static int rdmany_verbs_post_send(struct ibv_qp *qp, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr);
static int rdmany_verbs_post_recv(struct ibv_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr);

struct ibv_context *ibv_open_device(struct ibv_device *device)
{
	struct rdmany_verbs_dev *d = (struct rdmany_verbs_dev *)device;
	struct rdmany_verbs_ctx *c;

	if (!device || !dev_ours(d)) {
		errno = ENODEV;
		return NULL;
	}
	if (!(c = calloc(1, sizeof(*c)))) {
		errno = ENOMEM;
		return NULL;
	}
	pthread_mutex_lock(&d->lock);
	if (!d->ops) {
		pthread_mutex_unlock(&d->lock);         /* freed by rdmany_verbs_device_del */
		free(c);
		errno = ENODEV;
		return NULL;
	}
	if (!d->node) {
		int rc = rdmany_node_open(d->ops, d->spec, &d->node);
		if (rc) {
			pthread_mutex_unlock(&d->lock);
			free(c);
			errno = -rc;
			return NULL;
		}
		rdmany_node_get_info(d->node, &d->info);
	}
	d->opens++;
	pthread_mutex_unlock(&d->lock);
	c->dev = d;
	c->ibv.device = device;
	c->ibv.ops.poll_cq = rdmany_verbs_poll_cq;
	c->ibv.ops.post_send = rdmany_verbs_post_send;
	c->ibv.ops.post_recv = rdmany_verbs_post_recv;
	c->ibv.cmd_fd = -1;
	c->ibv.async_fd = -1;
	c->ibv.num_comp_vectors = 0;
	c->ibv.abi_compat = NULL;        /* not rdma-core's extended context */
	pthread_mutex_init(&c->ibv.mutex, NULL);
	return &c->ibv;
}

int ibv_close_device(struct ibv_context *context)
{
	struct rdmany_verbs_ctx *c = (struct rdmany_verbs_ctx *)context;
	struct rdmany_verbs_dev *d = c->dev;
	struct rdmany_node *node = NULL;

	pthread_mutex_lock(&d->lock);
	if (--d->opens == 0) {
		node = d->node;
		d->node = NULL;
	}
	pthread_mutex_unlock(&d->lock);
	if (node)
		rdmany_node_close(node);
	pthread_mutex_destroy(&c->ibv.mutex);
	free(c);
	return 0;
}

int ibv_query_device(struct ibv_context *context, struct ibv_device_attr *attr)
{
	(void)context;
	memset(attr, 0, sizeof(*attr));
	snprintf(attr->fw_ver, sizeof(attr->fw_ver), "rdmany-1");
	attr->max_mr_size = UINT64_MAX;
	attr->page_size_cap = 0x1000 | 0x4000;
	attr->vendor_id = 0;
	attr->vendor_part_id = 0;
	attr->max_qp = RDMANY_VERBS_MAX_QP;
	attr->max_qp_wr = RDMANY_VERBS_MAX_WR;
	attr->max_sge = RDMANY_MAX_IOV;
	attr->max_sge_rd = 0;
	attr->max_cq = 65536;
	attr->max_cqe = 1 << 20;
	attr->max_mr = RDMANY_VERBS_MAX_MRS - 1;
	attr->max_pd = 65536;
	attr->atomic_cap = IBV_ATOMIC_NONE;
	attr->max_pkeys = 1;
	attr->phys_port_cnt = 1;
	return 0;
}

/* Designated addresses (RDMANY_DESIGNATED=<a.b.c.d>[,<a.b.c.d>]): IPv4 addresses of this host that the
 * device also answers for, as GIDs 2 and 3 in the IPv4-mapped form. For a program that picks its device by
 * the local address of a connection it made over another network (llama.cpp's RPC does), where the link has
 * no IP interface of its own. The same thing as the `designated` attribute of the Linux kernel device. */
#define RDMANY_VERBS_MAX_DESIGNATED 2
static uint8_t g_designated[RDMANY_VERBS_MAX_DESIGNATED][4];
static int g_ndesignated;
static pthread_once_t g_designated_once = PTHREAD_ONCE_INIT;

/* Once per process: two threads that query their first ports at the same time must not both fill the table,
 * nor one read it while the other fills it. */
static void designated_init(void)
{
	const char *v = getenv("RDMANY_DESIGNATED");
	int k = 0;

	while (v && *v && k < RDMANY_VERBS_MAX_DESIGNATED) {
		unsigned a, b, c, d;
		int used = 0;

		if (sscanf(v, "%u.%u.%u.%u%n", &a, &b, &c, &d, &used) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
			break;
		g_designated[k][0] = (uint8_t)a;
		g_designated[k][1] = (uint8_t)b;
		g_designated[k][2] = (uint8_t)c;
		g_designated[k][3] = (uint8_t)d;
		k++;
		v += used;
		if (*v == ',')
			v++;
	}
	g_ndesignated = k;
}

static int designated(uint8_t out[RDMANY_VERBS_MAX_DESIGNATED][4])
{
	pthread_once(&g_designated_once, designated_init);
	if (out)
		memcpy(out, g_designated, sizeof(g_designated));
	return g_ndesignated;
}

int ibv_query_port(struct ibv_context *context, uint8_t port_num, RDMANY_VERBS_PORT_ATTR *port_attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	struct ibv_port_attr a;
	static const uint8_t ib_speed[] = { 1, 1, 2, 4, 16 };      /* nearest InfiniBand speed codes */
	unsigned speed = RDMANY_LINK_SPEED(d->info.link);

	if (port_num != 1)
		return EINVAL;
	memset(&a, 0, sizeof(a));
	a.state = IBV_PORT_ACTIVE;
	a.max_mtu = IBV_MTU_4096;
	a.active_mtu = IBV_MTU_4096;
	a.gid_tbl_len = 2 + designated(NULL);
	a.max_msg_sz = (uint32_t)d->info.max_msg;
	a.pkey_tbl_len = 1;
	a.lid = (uint16_t)(d->info.port + 1);
	a.max_vl_num = 1;
	a.active_width = 2;                                        /* 4x */
	a.active_speed = ib_speed[speed < 5 ? speed : 4];
	a.phys_state = 5;                                          /* link up */
	a.link_layer = IBV_LINK_LAYER_ETHERNET;                    /* addressed by GID */
	memcpy(port_attr, &a, offsetof(struct ibv_port_attr, port_cap_flags2));
	return 0;
}

static void make_gid(union ibv_gid *gid, int index, uint32_t cable_id, uint32_t port)
{
	memset(gid, 0, sizeof(*gid));
	if (index == 0) {
		gid->raw[0] = 0xfe;
		gid->raw[1] = 0x80;
		gid->raw[8] = 0x02;
		gid->raw[9] = 0x52;
		gid->raw[10] = 0x44;                               /* "RD" */
		gid->raw[11] = 0xff;
		gid->raw[12] = 0xfe;
	} else {
		gid->raw[10] = 0xff;                               /* ::ffff:10.82.<fabric>.<port> */
		gid->raw[11] = 0xff;
		gid->raw[12] = 10;
		gid->raw[13] = 82;
	}
	gid->raw[14] = (uint8_t)cable_id;
	gid->raw[15] = (uint8_t)port;
}

int ibv_query_gid(struct ibv_context *context, uint8_t port_num, int index, union ibv_gid *gid)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	uint8_t addr[RDMANY_VERBS_MAX_DESIGNATED][4];
	int nd = designated(addr);

	if (port_num != 1 || index < 0 || index > 1 + nd)
		return -1;
	if (index > 1) {
		memset(gid, 0, sizeof(*gid));
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		memcpy(gid->raw + 12, addr[index - 2], 4);
		return 0;
	}
	make_gid(gid, index, d->info.cable_id, d->info.port);
	return 0;
}

/* The card port a destination names: one of our GIDs, else the LID. */
static int peer_port_of(const struct ibv_ah_attr *ah)
{
	const uint8_t *g = ah->grh.dgid.raw;
	if (ah->is_global) {
		if (g[10] == 0xff && g[11] == 0xff && g[12] == 10 && g[13] == 82)
			return g[15];
		if (g[0] == 0xfe && g[1] == 0x80 && g[9] == 0x52 && g[10] == 0x44)
			return g[15];
	}
	return ah->dlid ? ah->dlid - 1 : -1;
}

/* ---- protection domains and memory regions ------------------------------------- */

struct ibv_pd *ibv_alloc_pd(struct ibv_context *context)
{
	struct ibv_pd *pd = calloc(1, sizeof(*pd));
	if (!pd) {
		errno = ENOMEM;
		return NULL;
	}
	pd->context = context;
	return pd;
}

int ibv_dealloc_pd(struct ibv_pd *pd)
{
	free(pd);
	return 0;
}

/* A caller that has its numbers from elsewhere (the glue for rdma-core: the kernel gave them, and the
 * application has them already) names the key or the queue pair number that the next region or queue pair
 * made by this thread takes. */
static __thread uint32_t t_want_key, t_want_qpn;

struct ibv_mr *ibv_reg_mr(struct ibv_pd *pd, void *addr, size_t length, int access)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_mr *pmr = calloc(1, sizeof(*pmr));
	struct ibv_mr *mr = &pmr->ibv;
	unsigned key = 0;

	(void)access;
	if (!pmr) {
		errno = ENOMEM;
		return NULL;
	}
	pmr->dev = d;
	pthread_mutex_lock(&d->lock);
	if (t_want_key && t_want_key < RDMANY_VERBS_MAX_MRS && !d->mrs[t_want_key]) {
		key = t_want_key;
		d->mrs[key] = mr;
	}
	for (unsigned i = 0; !t_want_key && i < RDMANY_VERBS_MAX_MRS - 1; i++) {
		unsigned k = 1 + (d->mr_hint + i) % (RDMANY_VERBS_MAX_MRS - 1);
		if (!d->mrs[k]) {
			key = k;
			d->mr_hint = k;
			d->mrs[k] = mr;
			break;
		}
	}
	pthread_mutex_unlock(&d->lock);
	if (!key) {
		free(pmr);
		errno = ENOMEM;
		return NULL;
	}
	mr->context = pd->context;
	mr->pd = pd;
	mr->addr = addr;
	mr->length = length;
	mr->handle = key;
	mr->lkey = key;
	mr->rkey = key;
	return mr;
}

struct ibv_mr *rdmany_verbs_reg_mr_key(struct ibv_pd *pd, void *addr, size_t length, int access, uint32_t key)
{
	struct ibv_mr *mr;

	if (!key) {
		errno = EINVAL;
		return NULL;
	}
	t_want_key = key;
	mr = ibv_reg_mr(pd, addr, length, access);
	t_want_key = 0;
	return mr;
}

/* What the header's ibv_reg_mr wrapper calls when the access flags are not a
 * compile-time constant. */
struct ibv_mr *ibv_reg_mr_iova2(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, unsigned int access);
struct ibv_mr *ibv_reg_mr_iova2(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, unsigned int access)
{
	if (iova != (uintptr_t)addr) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	return ibv_reg_mr(pd, addr, length, (int)access);
}

int ibv_dereg_mr(struct ibv_mr *mr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_mr *)mr)->dev;
	pthread_mutex_lock(&d->lock);
	if (mr->lkey < RDMANY_VERBS_MAX_MRS && d->mrs[mr->lkey] == mr)
		d->mrs[mr->lkey] = NULL;
	if (d->node)
		rdmany_node_forget_region(d->node, mr->addr, mr->length);
	pthread_mutex_unlock(&d->lock);
	free(mr);
	return 0;
}

/* Turn a scatter list into transport buffers; checks each entry against its region. */
static int sges_to_iov(struct rdmany_verbs_dev *d, const struct ibv_sge *sg, int num, struct rdmany_iov *iov,
		       void **region, size_t *region_len)
{
	if (num < 0 || num > RDMANY_MAX_IOV)
		return EINVAL;
	for (int i = 0; i < num; i++) {
		struct ibv_mr *mr = sg[i].lkey < RDMANY_VERBS_MAX_MRS ? d->mrs[sg[i].lkey] : NULL;
		uintptr_t a = (uintptr_t)sg[i].addr;
		if (!mr || a < (uintptr_t)mr->addr || a + sg[i].length > (uintptr_t)mr->addr + mr->length)
			return EINVAL;
		iov[i].base = (void *)a;
		iov[i].len = sg[i].length;
		if (i == 0 && region) {
			*region = mr->addr;
			*region_len = mr->length;
		}
	}
	return 0;
}

/* ---- completion queues ------------------------------------------------------------ */

struct ibv_cq *ibv_create_cq(struct ibv_context *context, int cqe, void *cq_context,
			     struct ibv_comp_channel *channel, int comp_vector)
{
	struct rdmany_verbs_cq *cq;

	(void)comp_vector;
	if (channel || cqe < 1) {
		errno = channel ? EOPNOTSUPP : EINVAL;     /* completions are polled */
		return NULL;
	}
	if (!(cq = calloc(1, sizeof(*cq)))) {
		errno = ENOMEM;
		return NULL;
	}
	cq->cap = (unsigned)cqe;
	cq->ring = calloc(cq->cap, sizeof(*cq->ring));
	if (!cq->ring) {
		free(cq);
		errno = ENOMEM;
		return NULL;
	}
	atomic_flag_clear(&cq->lock);
	cq->ibv.context = context;
	cq->ibv.cq_context = cq_context;
	cq->ibv.cqe = cqe;
	pthread_mutex_init(&cq->ibv.mutex, NULL);
	pthread_cond_init(&cq->ibv.cond, NULL);
	return &cq->ibv;
}

int ibv_destroy_cq(struct ibv_cq *ibcq)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	if (cq->nqps)
		return EBUSY;
	pthread_mutex_destroy(&cq->ibv.mutex);
	pthread_cond_destroy(&cq->ibv.cond);
	free(cq->ring);
	free(cq);
	return 0;
}

static inline int cq_room(struct rdmany_verbs_cq *cq)
{
	return cq->count + atomic_load_explicit(&cq->held, memory_order_relaxed) < cq->cap;
}

static void cq_push(struct rdmany_verbs_cq *cq, const struct rdmany_verbs_qp *qp, uint64_t wr_id, enum ibv_wc_status status,
		    enum ibv_wc_opcode opcode, uint32_t len)
{
	struct ibv_wc *wc = &cq->ring[(cq->head + cq->count) % cq->cap];
	memset(wc, 0, sizeof(*wc));
	wc->wr_id = wr_id;
	wc->status = status;
	wc->opcode = opcode;
	wc->byte_len = len;
	wc->qp_num = qp->ibv.qp_num;
	wc->src_qp = qp->dest_qpn;
	cq->count++;
}

/* ---- queue pairs --------------------------------------------------------------------- */

static void qp_count_down(struct rdmany_verbs_dev *d)
{
	pthread_mutex_lock(&d->lock);
	d->nqps--;
	pthread_mutex_unlock(&d->lock);
}

struct ibv_qp *ibv_create_qp(struct ibv_pd *pd, struct ibv_qp_init_attr *attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)attr->send_cq, *rcq = (struct rdmany_verbs_cq *)attr->recv_cq;
	struct rdmany_verbs_qp *qp;

	if ((attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC) || attr->srq || !scq || !rcq) {
		errno = attr->srq || (attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC) ? EOPNOTSUPP : EINVAL;
		return NULL;
	}
	if (attr->cap.max_send_sge > RDMANY_MAX_IOV || attr->cap.max_recv_sge > RDMANY_MAX_IOV ||
	    attr->cap.max_send_wr > RDMANY_VERBS_MAX_WR || attr->cap.max_recv_wr > RDMANY_VERBS_MAX_WR) {
		errno = EINVAL;
		return NULL;
	}
	pthread_mutex_lock(&d->lock);
	if (d->nqps >= RDMANY_VERBS_MAX_QP) {
		pthread_mutex_unlock(&d->lock);
		errno = ENOMEM;                 /* the device's figure, max_qp */
		return NULL;
	}
	d->nqps++;
	pthread_mutex_unlock(&d->lock);
	if (!(qp = calloc(1, sizeof(*qp)))) {
		qp_count_down(d);
		errno = ENOMEM;
		return NULL;
	}
	qp->cap = attr->cap;
	if (!qp->cap.max_send_wr) qp->cap.max_send_wr = 1;
	if (!qp->cap.max_recv_wr) qp->cap.max_recv_wr = 1;
	if (!qp->cap.max_send_sge) qp->cap.max_send_sge = 1;
	if (!qp->cap.max_recv_sge) qp->cap.max_recv_sge = 1;
	qp->cap.max_inline_data = RDMANY_VERBS_MAX_INLINE;     /* copied at the post, whatever the size asked for */
	qp->sq = calloc(qp->cap.max_send_wr, sizeof(*qp->sq));
	qp->early = calloc(qp->cap.max_recv_wr, sizeof(*qp->early));
	qp->held_cap = scq->cap;
	qp->held = calloc(qp->held_cap, sizeof(*qp->held));
	if (!qp->sq || !qp->early || !qp->held) {
		free(qp->sq);
		free(qp->early);
		free(qp->held);
		free(qp);
		qp_count_down(d);
		errno = ENOMEM;
		return NULL;
	}
	qp->dev = d;
	qp->sq_sig_all = attr->sq_sig_all;
	atomic_flag_clear(&qp->lock);
	qp->ibv.context = pd->context;
	qp->ibv.qp_context = attr->qp_context;
	qp->ibv.pd = pd;
	qp->ibv.send_cq = attr->send_cq;
	qp->ibv.recv_cq = attr->recv_cq;
	qp->ibv.state = IBV_QPS_RESET;
	qp->ibv.qp_type = attr->qp_type;
	pthread_mutex_init(&qp->ibv.mutex, NULL);
	pthread_cond_init(&qp->ibv.cond, NULL);
	pthread_mutex_lock(&d->lock);
	qp->ibv.qp_num = t_want_qpn ? t_want_qpn : d->next_qpn++ & 0xFFFFFF;
	pthread_mutex_unlock(&d->lock);
	qp->ibv.handle = qp->ibv.qp_num;

	spin_lock(&scq->lock);
	qp->next_send = scq->send_qps;
	scq->send_qps = qp;
	scq->nqps++;
	spin_unlock(&scq->lock);
	spin_lock(&rcq->lock);
	qp->next_recv = rcq->recv_qps;
	rcq->recv_qps = qp;
	rcq->nqps++;
	spin_unlock(&rcq->lock);
	attr->cap = qp->cap;
	return &qp->ibv;
}

struct ibv_qp *rdmany_verbs_create_qp_num(struct ibv_pd *pd, struct ibv_qp_init_attr *attr, uint32_t qpn)
{
	struct ibv_qp *qp;

	if (!qpn || qpn > 0xFFFFFF) {
		errno = EINVAL;
		return NULL;
	}
	t_want_qpn = qpn;
	qp = ibv_create_qp(pd, attr);
	t_want_qpn = 0;
	return qp;
}

/* A queue pair's state (ibv.state) changes under its lock only, once the queue pair exists, and the glue reads it
 * without that lock (provider.c, rdmany_mirror_error): stored with a relaxed atomic store, read without the lock
 * with a relaxed atomic load. */
static void qp_set_state(struct rdmany_verbs_qp *qp, enum ibv_qp_state state)
{
	__atomic_store_n(&qp->ibv.state, state, __ATOMIC_RELAXED);
}

/* The queue pair's channel is gone (-EPIPE): it fails. Whether its peer closed in order is kept for the sends
 * that follow (peer_left_send); a queue pair that had failed already keeps what it had. Its lock held. */
static void peer_refused_tell(struct rdmany_verbs_qp *qp);

static void qp_chan_failed(struct rdmany_verbs_qp *qp)
{
	int first = !qp->dead;

	if (first)
		qp->peer_left = qp->chan && rdmany_chan_peer_closed(qp->chan);
	qp->dead = 1;
	qp_set_state(qp, IBV_QPS_ERR);
	if (first)
		peer_refused_tell(qp);
}

static void unlink_qp(struct rdmany_verbs_qp **head, struct rdmany_verbs_qp *qp, int send)
{
	for (struct rdmany_verbs_qp **pp = head; *pp; pp = send ? &(*pp)->next_send : &(*pp)->next_recv) {
		if (*pp == qp) {
			*pp = send ? qp->next_send : qp->next_recv;
			return;
		}
	}
}

static void qp_reset(struct rdmany_verbs_qp *qp)
{
	for (unsigned i = 0; i < qp->sq_count; i++)
		free(qp->sq[(qp->sq_head + i) % qp->cap.max_send_wr].copy);
	qp->sq_head = qp->sq_count = 0;
	if (qp->held_count)
		atomic_fetch_sub(&((struct rdmany_verbs_cq *)qp->ibv.send_cq)->held, qp->held_count);
	qp->held_head = qp->held_count = 0;
	qp->last_mark = 0;
	qp->early_count = 0;
	if (qp->chan) {
		rdmany_chan_close(qp->chan);
		qp->chan = NULL;
	}
	qp->dead = 0;
	qp->peer_left = 0;
	qp->told = 0;
	qp->quiet_since_ns = 0;
	qp->dest_qpn = 0;
}

int ibv_destroy_qp(struct ibv_qp *ibqp)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq, *rcq = (struct rdmany_verbs_cq *)ibqp->recv_cq;

	spin_lock(&scq->lock);
	unlink_qp(&scq->send_qps, qp, 1);
	scq->nqps--;
	spin_unlock(&scq->lock);
	spin_lock(&rcq->lock);
	unlink_qp(&rcq->recv_qps, qp, 0);
	rcq->nqps--;
	spin_unlock(&rcq->lock);
	qp_reset(qp);
	pthread_mutex_destroy(&qp->ibv.mutex);
	pthread_cond_destroy(&qp->ibv.cond);
	qp_count_down(qp->dev);
	free(qp->sq);
	free(qp->early);
	free(qp->held);
	free(qp);
	return 0;
}

int ibv_modify_qp(struct ibv_qp *ibqp, struct ibv_qp_attr *attr, int mask)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	int rc = 0;

	if (!(mask & IBV_QP_STATE))
		return 0;                       /* attributes without a transition: nothing to keep */
	switch (attr->qp_state) {
	case IBV_QPS_RESET: {
		struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq;

		/* the send queue's lock too, first (the order at the top of this file): a poll of that queue looks at
		 * sq_count and held_count under that lock alone (cq_progress), and qp_reset empties them */
		spin_lock(&scq->lock);
		spin_lock(&qp->lock);
		qp_reset(qp);
		qp_set_state(qp, IBV_QPS_RESET);
		spin_unlock(&qp->lock);
		spin_unlock(&scq->lock);
		return 0;
	}
	case IBV_QPS_INIT:
		if ((mask & IBV_QP_PORT) && attr->port_num != 1)
			return EINVAL;
		spin_lock(&qp->lock);
		if (ibqp->state != IBV_QPS_RESET && ibqp->state != IBV_QPS_INIT)
			rc = EINVAL;
		else
			qp_set_state(qp, IBV_QPS_INIT);
		spin_unlock(&qp->lock);
		return rc;
	case IBV_QPS_RTR: {
		struct rdmany_chan *chan = NULL;
		/* without the lock (binding may wait): nothing but the application changes the state of a queue pair
		 * that has no channel yet */
		if (__atomic_load_n(&ibqp->state, __ATOMIC_RELAXED) != IBV_QPS_INIT || !(mask & IBV_QP_AV) ||
		    !(mask & IBV_QP_DEST_QPN))
			return EINVAL;
		int port = peer_port_of(&attr->ah_attr);
		if (port < 0)
			return EINVAL;
		/* Here the queue pair learns its peer: bind it to that peer's window. */
		rc = rdmany_chan_open_flags(qp->dev->node, (uint32_t)port, ibqp->qp_num, attr->dest_qp_num,
					 qp->cap.max_recv_wr, ibqp->qp_type == IBV_QPT_RC ? RDMANY_CHAN_ACKED : 0, &chan);
		if (rc)
			return -rc;
		spin_lock(&qp->lock);
		qp->chan = chan;
		qp->dest_qpn = attr->dest_qp_num;
		for (unsigned i = 0; i < qp->early_count; i++) {
			struct rdmany_verbs_rwr *r = &qp->early[i];
			rdmany_chan_post_recv(chan, r->iov, r->niov, r->wr_id, r->region, r->region_len);
		}
		qp->early_count = 0;
		qp_set_state(qp, IBV_QPS_RTR);
		spin_unlock(&qp->lock);
		return 0;
	}
	case IBV_QPS_RTS:
		/* under the lock: a poll on another thread (the glue's helper too) may be failing the queue pair now,
		 * and ready-to-send written over the error state would hide that failure */
		spin_lock(&qp->lock);
		if (ibqp->state != IBV_QPS_RTR && ibqp->state != IBV_QPS_RTS)
			rc = EINVAL;
		else
			qp_set_state(qp, IBV_QPS_RTS);
		spin_unlock(&qp->lock);
		return rc;
	case IBV_QPS_ERR:
		spin_lock(&qp->lock);
		qp->dead = 1;
		/* the application's own transition: what it posts from here is flushed, as verbs says, with no word
		 * of a glue's policy, whatever failed the queue pair before (peer_left_send) */
		qp->peer_left = 0;
		qp_set_state(qp, IBV_QPS_ERR);
		spin_unlock(&qp->lock);
		return 0;
	default:
		return EINVAL;
	}
}

/* Bench tools only (see rdmany_chan_debug_area). */
int rdmany_debug_qp_area(struct ibv_qp *ibqp, void **area, size_t *area_len, uint64_t *bus);
int rdmany_debug_qp_area(struct ibv_qp *ibqp, void **area, size_t *area_len, uint64_t *bus)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_area(qp->chan, area, area_len, bus) : -EAGAIN;
}

/* ---- data path --------------------------------------------------------------------------- */

/* RDMANY_PROF=1: time spent inside the three data-path calls, printed at exit. Every application thread that posts
 * or polls adds to the same sums, and any of them may be the first to ask whether the profile is on: the switch is
 * read once (pthread_once, which also registers the report once) and the sums are added atomically. */
static struct {
	_Atomic int on;           /* -1 unknown */
	_Atomic uint64_t send_n, send_t, recv_n, recv_t;
	_Atomic uint64_t poll_empty_n, poll_empty_t, poll_hit_n, poll_hit_t, poll_wc;
} g_vprof = { .on = -1 };
static pthread_once_t g_vprof_once = PTHREAD_ONCE_INIT;

#define VPROF_ADD(field, v) atomic_fetch_add_explicit(&g_vprof.field, (v), memory_order_relaxed)

static double vprof_avg(_Atomic uint64_t *sum, uint64_t n, double ns_per_tick)
{
	return n ? (double)atomic_load_explicit(sum, memory_order_relaxed) * ns_per_tick / (double)n : 0.0;
}

static void vprof_report(void)
{
	double t = rdmany_prof_ns_per_tick();
	uint64_t send_n = atomic_load_explicit(&g_vprof.send_n, memory_order_relaxed);
	uint64_t recv_n = atomic_load_explicit(&g_vprof.recv_n, memory_order_relaxed);
	uint64_t empty_n = atomic_load_explicit(&g_vprof.poll_empty_n, memory_order_relaxed);
	uint64_t hit_n = atomic_load_explicit(&g_vprof.poll_hit_n, memory_order_relaxed);

	fprintf(stderr, "rdmany-prof verbs: post_send n=%llu ns=%.0f | post_recv n=%llu ns=%.0f | poll_cq empty n=%llu ns=%.0f, "
		"with completions n=%llu ns=%.0f (completions %llu)\n",
		(unsigned long long)send_n, vprof_avg(&g_vprof.send_t, send_n, t),
		(unsigned long long)recv_n, vprof_avg(&g_vprof.recv_t, recv_n, t),
		(unsigned long long)empty_n, vprof_avg(&g_vprof.poll_empty_t, empty_n, t),
		(unsigned long long)hit_n, vprof_avg(&g_vprof.poll_hit_t, hit_n, t),
		(unsigned long long)atomic_load_explicit(&g_vprof.poll_wc, memory_order_relaxed));
}

static void vprof_init(void)
{
	const char *v = getenv("RDMANY_PROF");
	int on = v && atoi(v) != 0;

	if (on)
		atexit(vprof_report);
	atomic_store_explicit(&g_vprof.on, on, memory_order_relaxed);
}

static inline int vprof_on(void)
{
	int on = atomic_load_explicit(&g_vprof.on, memory_order_relaxed);

	if (__builtin_expect(on < 0, 0)) {
		pthread_once(&g_vprof_once, vprof_init);
		on = atomic_load_explicit(&g_vprof.on, memory_order_relaxed);
	}
	return on;
}

/* Bench tools only (see rdmany_chan_debug_window). */
int rdmany_debug_qp_window(struct ibv_qp *ibqp, void **wc_base, size_t *wc_len, size_t *peer_area_len);
int rdmany_debug_qp_window(struct ibv_qp *ibqp, void **wc_base, size_t *wc_len, size_t *peer_area_len)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_window(qp->chan, wc_base, wc_len, peer_area_len) : -EAGAIN;
}

/* Tests only (see rdmany_chan_debug_store): a peer that writes where its credits do not say. */
int rdmany_debug_qp_store(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n);
int rdmany_debug_qp_store(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_store(qp->chan, off, src, n) : -EAGAIN;
}

static void swr_done(struct rdmany_verbs_swr *w)
{
	free(w->copy);
	w->copy = NULL;
}

/* Completions kept back go to the queue, in order, each once its frames have left this host and, on a
 * reliable queue pair, once the peer has taken the message. If the channel dies first, a message that was
 * sent and never acknowledged completes as a reliable queue pair's lost message does. Both locks held. */
static void peer_left_send(struct rdmany_verbs_qp *qp);

static void held_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq)
{
	struct rdmany_node *node = qp->dev->node;

	while (qp->held_count) {
		struct rdmany_verbs_held *h = &qp->held[qp->held_head];
		int rc = h->mark && node ? rdmany_node_tx_done(node, h->mark) : 1;
		enum ibv_wc_status st = rc > 0 ? IBV_WC_SUCCESS : IBV_WC_WR_FLUSH_ERR;

		if (!rc)
			return;
		if (rc > 0 && h->ack) {
			uint64_t taken = 0;
			int t = qp->chan ? rdmany_chan_taken(qp->chan, &taken) : -EPIPE;

			if (t == -EPIPE || qp->dead) {
				/* the channel is gone: what the peer said it took before stands. A message sent and
				 * not taken is lost, as on a reliable queue pair; if its peer closed in order, a
				 * glue's policy is told first (peer_left_send) */
				qp_chan_failed(qp);
				if (taken < h->ack) {
					peer_left_send(qp);
					st = IBV_WC_RETRY_EXC_ERR;
				}
			} else if (t || taken < h->ack) {
				return;
			}
		}
		atomic_fetch_sub(&scq->held, 1);        /* its room was reserved */
		cq_push(scq, qp, h->wr_id, st, IBV_WC_SEND, 0);
		qp->held_head = (qp->held_head + 1) % qp->held_cap;
		qp->held_count--;
	}
	if (qp->last_mark && (!node || rdmany_node_tx_done(node, qp->last_mark)))
		qp->last_mark = 0;
}

/* A send was made. Its completion is due at once, unless frames that point into the caller's memory
 * (this request's, or an earlier one's of the queue pair) are still on this host: the caller may change
 * a buffer once it has the completion of its send, so the completion waits for them (and every later
 * completion of the queue pair behind it, in order). On a reliable queue pair it also waits until the peer
 * has taken the message: a send's success means the peer has it. Both locks held. */
static void send_complete(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, uint64_t wr_id)
{
	uint64_t ack = qp->ibv.qp_type == IBV_QPT_RC ? rdmany_chan_sent(qp->chan) : 0;

	if (qp->held_count || qp->last_mark)
		held_progress(qp, scq);
	if (!qp->held_count && !qp->last_mark && !ack) {
		cq_push(scq, qp, wr_id, IBV_WC_SUCCESS, IBV_WC_SEND, 0);
		return;
	}
	qp->held[(qp->held_head + qp->held_count++) % qp->held_cap] = (struct rdmany_verbs_held){ wr_id, qp->last_mark, ack };
	atomic_fetch_add(&scq->held, 1);
}

unsigned int rdmany_peer_wait_default_ms;

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* How long sends may wait for a peer that was never heard, in ns; 0: for ever. */
static uint64_t peer_wait_ns(void)
{
	static _Atomic uint64_t cached = UINT64_MAX;
	uint64_t v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v == UINT64_MAX) {
		const char *e = getenv("RDMANY_PEER_WAIT_MS");
		v = (e && *e ? strtoull(e, NULL, 0) : rdmany_peer_wait_default_ms) * 1000000ull;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

void (*rdmany_qp_failed_hook)(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why);

/* A send must wait. If it waits for a peer that was never heard (the channel never came up), that has a
 * bound: 1 when the bound has passed and the queue pair has failed, with a message. A glue's policy is then
 * told (rdmany_qp_failed_hook; it may end the process there). Both locks held. */
static int peer_never_came(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *);
	uint64_t limit = peer_wait_ns(), now;

	if (!limit || rdmany_chan_ready(qp->chan) != 0) {
		qp->wait_since_ns = 0;
		return 0;
	}
	now = mono_ns();
	if (!qp->wait_since_ns) {
		qp->wait_since_ns = now;
		return 0;
	}
	if (now - qp->wait_since_ns < limit)
		return 0;
	fprintf(stderr, "rdmany: queue pair %u: nothing was heard from its peer (queue pair %u) in %llu ms: the "
		"queue pair fails and its sends with it. Is the other end's queue pair ready? (RDMANY_PEER_WAIT_MS "
		"sets this wait; 0: for ever)\n", qp->ibv.qp_num, qp->dest_qpn, (unsigned long long)(limit / 1000000ull));
	qp->dead = 1;
	qp_set_state(qp, IBV_QPS_ERR);
	/* once per queue pair: a dead one is not asked again (try_send) */
	hook = rdmany_qp_failed_hook;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, limit / 1000000ull > UINT32_MAX ? UINT32_MAX : (unsigned int)(limit / 1000000ull),
		     "nothing was heard from its peer");
	return 1;
}

/*
 * A send of the queue pair fails, or is flushed, or is lost, and the queue pair failed because its peer closed in
 * order (its queue pair destroyed, or its process ended with its goodbye): the send was posted after that, or was
 * waiting for the peer's receives when it left, or (a reliable queue pair) had been sent and was never taken
 * (held_progress: "retry exceeded"). A glue's policy is told, once per queue pair (rdmany_qp_failed_hook; it may end
 * the process there): an application that goes on with a send its peer never took computes on without it. The
 * engine says nothing itself, as before. Not for a queue pair the application moved to the error state (peer_left
 * is cleared there), nor for one whose peer left while nothing of it was to be taken: its receives are flushed, or
 * kept under the quiet rule, without a word, so that a server outlives a client that leaves. Both locks held.
 */
static void peer_left_send(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	if (!qp->peer_left || qp->told)
		return;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, "its peer closed in order (its queue pair destroyed, or its process "
		     "ended) before it took a send of this queue pair");
}

/*
 * The queue pair's channel died because its peer runs another release of the library: the two would misread each
 * other's receive areas (transport.c, peer_header_ours, which has said so in a line naming both versions or both
 * layouts). A glue's policy is told, once per queue pair, with the transport's words (rdmany_qp_failed_hook; under the
 * provider's default the process stops there): a configuration error is never a silent flush. Its lock held.
 */
static void peer_refused_tell(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
	const char *why = qp->chan ? rdmany_chan_refused(qp->chan) : NULL;

	if (!why || qp->told)
		return;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, why);
}

/* One attempt at a send request. 1: finished (completion pushed if due),
 * 0: must wait. Both locks held. */
static int try_send(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w)
{
	int signaled = qp->sq_sig_all || (w->flags & IBV_SEND_SIGNALED);
	int rc;

	if (!cq_room(scq))
		return 0;
	if (qp->dead) {
		peer_left_send(qp);
		cq_push(scq, qp, w->wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_SEND, 0);
		return 1;
	}
	if (w->region)
		rdmany_node_tx_inplace_begin(qp->dev->node, w->region, w->region_len);
	rc = rdmany_chan_send(qp->chan, w->iov, w->niov);
	if (w->region) {
		uint64_t mark = rdmany_node_tx_inplace_end(qp->dev->node);
		if (mark)
			qp->last_mark = mark;
	}
	if (rc == -EAGAIN) {
		if (!peer_never_came(qp))
			return 0;
		cq_push(scq, qp, w->wr_id, qp->ibv.qp_type == IBV_QPT_RC ? IBV_WC_RETRY_EXC_ERR : IBV_WC_WR_FLUSH_ERR,
			IBV_WC_SEND, 0);
		return 1;
	}
	qp->wait_since_ns = 0;
	if (rc == 0) {
		if (signaled)
			send_complete(qp, scq, w->wr_id);
		return 1;
	}
	if (rc == -EPIPE) {
		qp_chan_failed(qp);
		peer_left_send(qp);
		cq_push(scq, qp, w->wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_SEND, 0);
		return 1;
	}
	cq_push(scq, qp, w->wr_id, rc == -EMSGSIZE ? IBV_WC_REM_INV_REQ_ERR : IBV_WC_GENERAL_ERR, IBV_WC_SEND, 0);
	return 1;
}

static void send_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq)
{
	while (qp->sq_count) {
		struct rdmany_verbs_swr *w = &qp->sq[qp->sq_head];
		if (!try_send(qp, scq, w))
			break;
		swr_done(w);
		qp->sq_head = (qp->sq_head + 1) % qp->cap.max_send_wr;
		qp->sq_count--;
	}
}

unsigned int rdmany_quiet_close_default;

/* What a queue pair does when its peer closes IN ORDER (its queue pair destroyed, or its process ended with
 * its goodbye). 0, this library's own rule: the queue pair fails at once and its receives are flushed. 1, what
 * a network card does: nothing, until the queue pair sends; that send then fails and the receives are flushed.
 * A program written for such cards ends its exchange and leaves; its peer, still reading the last message,
 * must not be told of an error. Sends waiting or not yet acknowledged at that moment fail at once under either
 * rule: they will never arrive. A peer that is LOST (killed, its link gone) is not this case.
 * RDMANY_QUIET_CLOSE sets it.
 *
 * What it protects, exactly: rdma-core's ibv_rc_pingpong and ibv_uc_pingpong keep hundreds of receives posted to
 * the end (rx_depth, 500, reposted only when one is left), poll two completions at a time, and end with status 1 at
 * any completion that is not a success, even one polled with their last good one. The end that finishes second
 * (with completion events, it sleeps until its last completion is raised, about a millisecond later) would poll
 * its receives flushed by the first end's goodbye, and fail. Under the quiet rule they stay posted, unseen; a send
 * of theirs whose word has come (held_done) does not count as under way, since that word and the goodbye may
 * arrive together. The rule keeps them for a bound while they are waited on (quiet_within: the bound of a peer
 * that is not there), so that a program still waiting on a receive its departed peer will never fill (a rank
 * already in its next collective when its peer returned from main) is not left waiting for ever: a glue's policy is
 * told (under the provider's default the process stops) and the receives are flushed. A send posted after the close fails at once (transport.c, chan_closed_at_post) and is the glue's
 * policy's (peer_left_send). */
static int quiet_close(void)
{
	static _Atomic int cached = -1;         /* as peer_wait_ns: any thread may be the first to ask */
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_QUIET_CLOSE");
		v = e && *e ? atoi(e) != 0 : rdmany_quiet_close_default != 0;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* Every send of the queue pair whose completion is held back (held_progress) would complete with success now: its
 * frames have left this host and, on a reliable queue pair, the peer took the message. Such a send is not under way
 * for the quiet rule: the peer's word that it took it may arrive together with its close (a program asleep on its
 * completion channel for that completion, as the stock rc ping-pong is at its end), and its receives must not be
 * flushed before that send completes. Both locks held. */
static int held_done(struct rdmany_verbs_qp *qp)
{
	struct rdmany_node *node = qp->dev->node;
	uint64_t taken = 0;
	int took = 0;

	for (unsigned i = 0; i < qp->held_count; i++) {
		struct rdmany_verbs_held *h = &qp->held[(qp->held_head + i) % qp->held_cap];

		if (h->mark && node && rdmany_node_tx_done(node, h->mark) <= 0)
			return 0;
		if (h->ack) {
			if (!took) {
				if (!qp->chan)
					return 0;
				rdmany_chan_taken(qp->chan, &taken);  /* on a dead channel too: what the peer said stands */
				took = 1;
			}
			if (taken < h->ack)
				return 0;
		}
	}
	return 1;
}

/* How long the quiet rule keeps the receives of a queue pair whose peer closed in order while they are waited on:
 * counted from the first poll after the close was taken that found receives posted, and while the queue pair is
 * polled again with receives still posted (one polled with none is not waiting; its count starts again), up to the
 * bound of a peer that is not there (peer_wait_ns, RDMANY_PEER_WAIT_MS; 0: for ever, the library's habit). 1 while
 * within it. At its end, a line, then a glue's policy is told (rdmany_qp_failed_hook; it may end the process there:
 * a program that waits on a receive its departed peer will never fill, and ignores a flushed one, would take that
 * receive's buffer for data), and the receives are flushed. A program that leaves its exchange stops polling long
 * before (the ping-pongs, within milliseconds of their last completion). Both locks held. */
static int quiet_within(struct rdmany_verbs_qp *qp)
{
	uint64_t limit = peer_wait_ns(), now, ms;
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *);

	if (!limit)
		return 1;
	now = mono_ns();
	if (!qp->quiet_since_ns || !rdmany_chan_recv_posted(qp->chan)) {
		qp->quiet_since_ns = now;
		return 1;
	}
	if (now - qp->quiet_since_ns < limit)
		return 1;
	ms = (now - qp->quiet_since_ns) / 1000000ull;
	fprintf(stderr, "rdmany: queue pair %u: its peer (queue pair %u) closed in order and its receives were still waited "
		"on %llu ms later: they are flushed (RDMANY_PEER_WAIT_MS sets this wait; 0: for ever)\n", qp->ibv.qp_num,
		qp->dest_qpn, (unsigned long long)ms);
	hook = rdmany_qp_failed_hook;
	if (!qp->told) {
		qp->told = 1;
		if (hook)
			hook(qp->ibv.qp_num, qp->dest_qpn, ms > UINT32_MAX ? UINT32_MAX : (unsigned int)ms,
			     "its peer closed in order (its queue pair destroyed, or its process ended) and its receives, "
			     "still waited on, got nothing");
	}
	return 0;
}

static void recv_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *rcq)
{
	struct rdmany_rx rx;
	uint64_t cookie;

	while (qp->chan && !qp->dead && cq_room(rcq)) {
		int rc = rdmany_chan_poll_recv(qp->chan, &rx);
		if (rc == 1) {
			cq_push(rcq, qp, rx.cookie, rx.status ? IBV_WC_LOC_LEN_ERR : IBV_WC_SUCCESS, IBV_WC_RECV, rx.len);
			continue;
		}
		if (rc == -EPIPE) {
			/* the peer left in order, nothing of ours is under way (a send whose word has come is not), and
			 * the receives have not been kept so for longer than the bound while the queue pair is polled */
			if (!qp->sq_count && held_done(qp) && rdmany_chan_peer_closed(qp->chan) && quiet_close() &&
			    quiet_within(qp))
				break;
			qp_chan_failed(qp);
		}
		break;
	}
	if (qp->dead) {
		/* the receives posted before the queue pair had a peer, in the order posted, as verbs flushes; those
		 * the queue has no room for now stay first in the list, in order */
		unsigned n = 0;
		while (n < qp->early_count && cq_room(rcq))
			cq_push(rcq, qp, qp->early[n++].wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
		if (n) {
			qp->early_count -= n;
			memmove(qp->early, qp->early + n, qp->early_count * sizeof(*qp->early));
		}
		while (qp->chan && cq_room(rcq) && rdmany_chan_flush_recv(qp->chan, &cookie) == 1)
			cq_push(rcq, qp, cookie, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
	}
}

static int rdmany_verbs_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq;
	int rc = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	spin_lock(&scq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_swr w = { .wr_id = wr->wr_id, .niov = wr->num_sge, .flags = wr->send_flags };
		if (ibqp->state != IBV_QPS_RTS && ibqp->state != IBV_QPS_ERR) {
			rc = EINVAL;
			break;
		}
		if (wr->opcode != IBV_WR_SEND || (unsigned)wr->num_sge > qp->cap.max_send_sge) {
			rc = wr->opcode != IBV_WR_SEND ? EOPNOTSUPP : EINVAL;
			break;
		}
		void *region = NULL;
		size_t region_len = 0;
		if (wr->send_flags & IBV_SEND_INLINE) {
			/* inline data is copied at the post: it needs no registered region and no key */
			for (int i = 0; i < wr->num_sge; i++) {
				w.iov[i].base = (void *)(uintptr_t)wr->sg_list[i].addr;
				w.iov[i].len = wr->sg_list[i].length;
			}
		} else if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, w.iov, &region, &region_len))) {
			break;
		}
		/* A large message may leave straight from its registered region (a backend that can): the
		 * caller keeps the buffer unchanged until the completion, which try_send holds back until
		 * the frames have left. Not for inline data, which the caller may reuse at once. */
		if (region && wr->num_sge == 1 && w.iov[0].len >= RDMANY_VERBS_NOTE_MIN && !(wr->send_flags & IBV_SEND_INLINE)) {
			w.region = region;
			w.region_len = region_len;
		}
		/* In order: a request goes out at once only when none is waiting. */
		if (!qp->sq_count && try_send(qp, scq, &w))
			continue;
		if (qp->sq_count == qp->cap.max_send_wr) {
			rc = ENOMEM;
			break;
		}
		if (wr->send_flags & IBV_SEND_INLINE) {
			/* the caller may reuse its buffers at once: keep a copy */
			size_t total = 0, at = 0;
			for (int i = 0; i < w.niov; i++)
				total += w.iov[i].len;
			w.copy = malloc(total ? total : 1);
			if (!w.copy) {
				rc = ENOMEM;
				break;
			}
			for (int i = 0; i < w.niov; i++) {
				memcpy((uint8_t *)w.copy + at, w.iov[i].base, w.iov[i].len);
				at += w.iov[i].len;
			}
			w.iov[0].base = w.copy;
			w.iov[0].len = total;
			w.niov = 1;
		}
		qp->sq[(qp->sq_head + qp->sq_count) % qp->cap.max_send_wr] = w;
		qp->sq_count++;
	}
	spin_unlock(&qp->lock);
	spin_unlock(&scq->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	if (pt) {
		VPROF_ADD(send_t, rdmany_prof_ticks() - pt);
		VPROF_ADD(send_n, 1);
	}
	return rc;
}

static int rdmany_verbs_post_recv(struct ibv_qp *ibqp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *rcq = (struct rdmany_verbs_cq *)ibqp->recv_cq;
	int rc = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	spin_lock(&rcq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_rwr r = { .wr_id = wr->wr_id, .niov = wr->num_sge };
		if (ibqp->state == IBV_QPS_RESET || wr->num_sge < 1 || (unsigned)wr->num_sge > qp->cap.max_recv_sge) {
			rc = EINVAL;
			break;
		}
		if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, r.iov, &r.region, &r.region_len)))
			break;
		if (!qp->chan) {
			if (qp->early_count == qp->cap.max_recv_wr) {
				rc = ENOMEM;
				break;
			}
			qp->early[qp->early_count++] = r;
			continue;
		}
		int prc = rdmany_chan_post_recv(qp->chan, r.iov, r.niov, r.wr_id, r.region, r.region_len);
		if (prc == -EPIPE) {
			qp_chan_failed(qp);
			if (!cq_room(rcq)) {
				rc = ENOMEM;
				break;
			}
			cq_push(rcq, qp, r.wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
		} else if (prc) {
			rc = prc == -ENOBUFS ? ENOMEM : -prc;
			break;
		}
	}
	spin_unlock(&qp->lock);
	spin_unlock(&rcq->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	if (pt) {
		VPROF_ADD(recv_t, rdmany_prof_ticks() - pt);
		VPROF_ADD(recv_n, 1);
	}
	return rc;
}

/* What a poll does before it takes completions: the progress of every queue pair of the queue. Queue lock
 * held. */
static void cq_progress(struct rdmany_verbs_cq *cq)
{
	/* A poll is a commit point: what the application's sends wrote leaves with it. A queue with receive
	 * queue pairs gets that from their progress; one that carries only send completions must ask, or a
	 * send posted just before waits for the link's helper thread (a millisecond). */
	if (!cq->recv_qps && cq->send_qps && cq->send_qps->dev->node)
		rdmany_node_commit(cq->send_qps->dev->node);
	for (struct rdmany_verbs_qp *qp = cq->recv_qps; qp; qp = qp->next_recv) {
		spin_lock(&qp->lock);
		recv_progress(qp, cq);
		spin_unlock(&qp->lock);
	}
	for (struct rdmany_verbs_qp *qp = cq->send_qps; qp; qp = qp->next_send) {
		if (!qp->sq_count && !qp->held_count)
			continue;
		spin_lock(&qp->lock);
		if (qp->held_count)
			held_progress(qp, cq);
		send_progress(qp, cq);
		spin_unlock(&qp->lock);
	}
}

/* Glue: a poll that takes nothing. The queue's progress runs, as in ibv_poll_cq (messages that arrived are
 * taken into their receives, sends go on), and the number of completions waiting is returned. For a thread
 * that stands in for an application asleep on a completion channel. */
int rdmany_verbs_cq_pending(struct ibv_cq *ibcq)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	int n;

	spin_lock(&cq->lock);
	cq_progress(cq);
	n = (int)cq->count;
	spin_unlock(&cq->lock);
	return n;
}

/* Glue: the set-up of a queue pair that was given its peer, for a thread that is not the application's:
 * its channel's steps and the credits of receives already posted; no message is taken and nothing
 * completes. 1: settled (the channel is up, or the queue pair has failed), 0: not yet. */
int rdmany_verbs_qp_settle(struct ibv_qp *ibqp)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	int rc;

	spin_lock(&qp->lock);
	rc = qp->dead || !qp->chan ? 1 : rdmany_chan_settle(qp->chan);
	/* a peer of another release: the queue pair fails now and the policy is told, whether the application calls
	 * or not (any other death waits for the application's next call, as the quiet rule wants) */
	if (rc == -EPIPE && rdmany_chan_refused(qp->chan))
		qp_chan_failed(qp);
	spin_unlock(&qp->lock);
	return rc != 0;
}

static int rdmany_verbs_poll_cq(struct ibv_cq *ibcq, int num_entries, struct ibv_wc *wc)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	int n = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	spin_lock(&cq->lock);
	cq_progress(cq);
	while (n < num_entries && cq->count) {
		wc[n++] = cq->ring[cq->head];
		cq->head = (cq->head + 1) % cq->cap;
		cq->count--;
	}
	spin_unlock(&cq->lock);
	if (pt) {
		uint64_t d = rdmany_prof_ticks() - pt;
		if (n) {
			VPROF_ADD(poll_hit_t, d);
			VPROF_ADD(poll_hit_n, 1);
			VPROF_ADD(poll_wc, (uint64_t)n);
		} else {
			VPROF_ADD(poll_empty_t, d);
			VPROF_ADD(poll_empty_n, 1);
		}
	}
	return n;
}

const char *ibv_wc_status_str(enum ibv_wc_status status)
{
	switch (status) {
	case IBV_WC_SUCCESS: return "success";
	case IBV_WC_LOC_LEN_ERR: return "local length error";
	case IBV_WC_WR_FLUSH_ERR: return "work request flushed";
	case IBV_WC_REM_INV_REQ_ERR: return "remote invalid request";
	case IBV_WC_GENERAL_ERR: return "general error";
	default: return "error";
	}
}
