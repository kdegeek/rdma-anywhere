// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ucdev_verbs.c - rdmany/ucdev.h over plain verbs calls, made through pointers into a verbs library that this file
 * opens by path and that is not the verbs library the engine belongs to.
 *
 *   macOS   Apple's own: /usr/lib/rdma/libibverbs.dylib and its Thunderbolt provider, opened by absolute path and
 *           never by the name of Apple's umbrella library (a folder on the loader's path may hold a library of ours
 *           under that leaf name: the loader would hand it back). Devices rdma_enX: RDMA over Thunderbolt 5 (Apple's
 *           TN3205), unreliable connected queue pairs only.
 *   Linux   the system's libibverbs.so.1: any device with unreliable connected queue pairs, as a stand-in for tests.
 *
 *   RDMANY_UCV_LIB=<path>        another verbs library (a test's)
 *   RDMANY_UCV_GID=<index>|none  connect with a global route, this end's GID being that entry of its table, or
 *                                 with none (LID and number alone). Default: Apple's Thunderbolt devices offer the
 *                                 addresses found in their table (see below), any other device none
 *
 * Addresses. On macOS 26.4 a queue pair of Apple's device is refused at ready-to-receive without a global route
 * (EINVAL), and with one the kernel resolves the destination GID as an IP address by neighbour discovery on the
 * Thunderbolt IP interface the device is tied to: that interface must be up, with an address, and the peer's must
 * answer (measured on a MacBook Pro M5, 2026-12-01; the engine's design notes). The table's entry 0 is the link-local
 * form of the interface's hardware address and is there with no address configured; the entries after it follow the
 * interface's addresses (measured: entry 1 the IPv4 address, entry 2 the link-local IPv6 one). So an end offers, in
 * this order, its link-local IPv6 entries after entry 0, its IPv4-mapped entries, any other; never entry 0, which
 * resolves to nothing and costs a second each time it is tried. The connecting end takes the first of the peer's for
 * which it has one of the same kind, and tries no other after it: a transition that fails once the address resolved
 * failed in the device (seen once in three when a queue pair was made within milliseconds of the destruction of
 * the one before it on the same ring), and the caller makes another queue pair.
 *
 * Two verbs libraries in one process. The engine is (part of) a provider of another libibverbs, or carries its own
 * verbs front: the names ibv_* resolve to that one. So nothing here calls a verbs function by name: every entry point
 * is taken with dlsym on the handle of the library opened here, and the handle is refused when its
 * ibv_get_device_list is in the very image this code is in (the engine's own verbs front). That does not catch a
 * system libibverbs that hosts our own provider beside others (Linux): its device list would hold our own devices,
 * and a link over one of them would be a link over itself; whoever opens such a library names a device that is not
 * ours (the Darwin seam opens Apple's library by its absolute path, where none of ours is). This file is compiled against the header of the library it opens (on macOS
 * the SDK's <infiniband/verbs.h>, whose port attributes are four bytes shorter than rdma-core 61's), and uses none
 * of that header's macros or inlines that call a function by name: ibv_reg_mr and ibv_query_port are called through
 * their pointers. The data path (post_send, post_recv, poll_cq) goes through the three pointers of the public
 * context, which every rdma-core since 1.1 keeps at the same place.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <infiniband/verbs.h>

#include "rdmany/ucdev.h"

#undef ibv_reg_mr
#undef ibv_query_port

#ifdef __APPLE__
#define UCV_LIB         "/usr/lib/rdma/libibverbs.dylib"
#define UCV_PROVIDER    "/usr/lib/rdma/libthunderboltrdma.dylib"
#else
#define UCV_LIB         "libibverbs.so.1"
#define UCV_PROVIDER    NULL
#endif

#define UCV_TRANSPORT_TBT 100    /* IBV_TRANSPORT_TBT of the macOS SDK's header: Apple's Thunderbolt devices */

/* The port attributes as the library's exported ibv_query_port writes them: the first fields of every version's
 * structure, in a buffer larger than any of them. */
union ucv_port {
	struct ibv_port_attr a;
	uint8_t room[128];
};

static struct {
	void *lib, *provider;
	char path[256];
	char why[256];
	struct ibv_device **(*get_device_list)(int *n);
	void (*free_device_list)(struct ibv_device **list);
	const char *(*get_device_name)(struct ibv_device *dev);
	struct ibv_context *(*open_device)(struct ibv_device *dev);
	int (*close_device)(struct ibv_context *ctx);
	int (*query_device)(struct ibv_context *ctx, struct ibv_device_attr *attr);
	int (*query_port)(struct ibv_context *ctx, uint8_t port, void *attr);
	int (*query_gid)(struct ibv_context *ctx, uint8_t port, int index, union ibv_gid *gid);
	struct ibv_pd *(*alloc_pd)(struct ibv_context *ctx);
	int (*dealloc_pd)(struct ibv_pd *pd);
	struct ibv_mr *(*reg_mr)(struct ibv_pd *pd, void *addr, size_t len, int access);
	int (*dereg_mr)(struct ibv_mr *mr);
	struct ibv_cq *(*create_cq)(struct ibv_context *ctx, int cqe, void *cq_context, struct ibv_comp_channel *ch, int vec);
	int (*destroy_cq)(struct ibv_cq *cq);
	struct ibv_qp *(*create_qp)(struct ibv_pd *pd, struct ibv_qp_init_attr *attr);
	int (*modify_qp)(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask);
	int (*destroy_qp)(struct ibv_qp *qp);
} g_ucv;
static pthread_once_t g_ucv_once = PTHREAD_ONCE_INIT;

#define UCV_GID_AUTO    (-2)
#define UCV_GID_NONE    (-1)
#define UCV_GID_SCAN    32              /* entries of a device's table looked at */

struct ucdev {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	char name[UCDEV_NAME_MAX];
	int gid_mode;                   /* UCV_GID_AUTO, UCV_GID_NONE, or the entry to use */
	uint8_t knocked[16];            /* the peer address last knocked at (ucv_knock) */
};

struct ucqp {
	struct ucdev *d;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	uint32_t tx_depth, tx_out;      /* sends posted and not yet seen completed */
	uint32_t ngid;                  /* this end's addresses, as offered to the peer (ucdev_addr), and their entries */
	uint8_t gid[UCDEV_GIDS][16];
	uint8_t gid_index[UCDEV_GIDS];
};

/* The kind of an address: 0 none (all zero), 1 IPv4-mapped, 2 link-local IPv6, 3 any other. */
static int ucv_gid_kind(const uint8_t *g)
{
	static const uint8_t zero[16];

	if (!memcmp(g, zero, 16))
		return 0;
	if (!memcmp(g, zero, 10) && g[10] == 0xff && g[11] == 0xff)
		return 1;
	if (g[0] == 0xfe && (g[1] & 0xc0) == 0x80)
		return 2;
	return 3;
}

/* This end's addresses for a peer, the preferred first (see the head of this file). */
static void ucv_gids(struct ucqp *q)
{
	struct ucdev *d = q->d;
	union ibv_gid gid;

	q->ngid = 0;
	if (d->gid_mode == UCV_GID_NONE || (d->gid_mode == UCV_GID_AUTO && (int)d->ctx->device->transport_type != UCV_TRANSPORT_TBT))
		return;
	if (d->gid_mode >= 0) {
		memset(&gid, 0, sizeof(gid));
		if (!g_ucv.query_gid(d->ctx, 1, d->gid_mode, &gid) && ucv_gid_kind(gid.raw)) {
			memcpy(q->gid[0], gid.raw, 16);
			q->gid_index[0] = (uint8_t)d->gid_mode;
			q->ngid = 1;
		}
		return;
	}
	/* passes: link-local after entry 0, IPv4-mapped, any other; never entry 0 */
	for (int pass = 0; pass < 3; pass++)
		for (int i = 1; i < UCV_GID_SCAN && q->ngid < UCDEV_GIDS; i++) {
			int kind;

			memset(&gid, 0, sizeof(gid));
			if (g_ucv.query_gid(d->ctx, 1, i, &gid))
				continue;
			kind = ucv_gid_kind(gid.raw);
			if (!kind || (pass == 0 && kind != 2) || (pass == 1 && kind != 1) || (pass == 2 && kind != 3))
				continue;
			memcpy(q->gid[q->ngid], gid.raw, 16);
			q->gid_index[q->ngid] = (uint8_t)i;
			q->ngid++;
		}
}

/* A symbol of this very object: when the library opened answers with the same address for a name of ours, or when
 * its ibv_get_device_list lives in the image this code is in, the handle is the engine's own verbs library. */
static void ucv_marker(void)
{
}

/* RDMANY_UCV_LIB names another verbs library to open (a test's, or another system's): the library is then loaded
 * into every process that lists devices through this file, so the variable is not honoured in a process that runs
 * with more rights than its user (set-user-id, set-group-id), where the loader's own variables are ignored too. */
static const char *ucv_lib_env(void)
{
#if defined(__APPLE__) || defined(__FreeBSD__)
	if (issetugid())
		return NULL;
#elif defined(__GLIBC__)
	return secure_getenv("RDMANY_UCV_LIB");
#endif
	return getenv("RDMANY_UCV_LIB");
}

static void ucv_load(void)
{
	const char *v = ucv_lib_env();
	const char *path = v && *v ? v : UCV_LIB, *provider = UCV_PROVIDER;
	Dl_info mine, theirs;
	static const struct { const char *name; size_t off; } syms[] = {
#define S(n) { "ibv_" #n, offsetof(__typeof__(g_ucv), n) }
		S(get_device_list), S(free_device_list), S(get_device_name), S(open_device), S(close_device),
		S(query_device), S(query_port), S(query_gid), S(alloc_pd), S(dealloc_pd), S(reg_mr), S(dereg_mr),
		S(create_cq), S(destroy_cq), S(create_qp), S(modify_qp), S(destroy_qp),
#undef S
	};

	snprintf(g_ucv.path, sizeof(g_ucv.path), "%s", path);
	g_ucv.lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!g_ucv.lib) {
		snprintf(g_ucv.why, sizeof(g_ucv.why), "%s: %s", path, dlerror());
		return;
	}
	for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
		void *p = dlsym(g_ucv.lib, syms[i].name);

		if (!p) {
			snprintf(g_ucv.why, sizeof(g_ucv.why), "%s has no %s", path, syms[i].name);
			goto fail;
		}
		memcpy((char *)&g_ucv + syms[i].off, &p, sizeof(p));
	}
	/* never the library this code is part of: its devices are the engine's own, and a link over them would be a
	 * link over itself */
	if (dladdr((void *)(uintptr_t)ucv_marker, &mine) && dladdr((void *)(uintptr_t)g_ucv.get_device_list, &theirs) &&
	    mine.dli_fbase == theirs.dli_fbase) {
		snprintf(g_ucv.why, sizeof(g_ucv.why), "%s resolved to the library this code is in (%s): refused", path,
			 theirs.dli_fname ? theirs.dli_fname : "?");
		goto fail;
	}
	if (dladdr((void *)(uintptr_t)g_ucv.get_device_list, &theirs) && theirs.dli_fname)
		snprintf(g_ucv.path, sizeof(g_ucv.path), "%s", theirs.dli_fname);
	/* the provider registers itself with that library when it is loaded; where the library finds its providers
	 * by itself (Linux) there is none to open */
	if (provider && !(v && *v)) {
		g_ucv.provider = dlopen(provider, RTLD_NOW | RTLD_LOCAL);
		if (!g_ucv.provider) {
			snprintf(g_ucv.why, sizeof(g_ucv.why), "%s: %s", provider, dlerror());
			goto fail;
		}
	}
	return;
fail:
	/* the library stays mapped (its providers may have registered with it); it is only never called */
	g_ucv.lib = NULL;
}

static int ucv_ready(void)
{
	pthread_once(&g_ucv_once, ucv_load);
	return g_ucv.lib != NULL;
}

const char *ucdev_verbs_library(void)
{
	return ucv_ready() ? g_ucv.path : NULL;
}

const char *ucdev_verbs_why(void)
{
	ucv_ready();
	return g_ucv.why;
}

static int ucv_fill(struct ibv_context *ctx, const char *name, struct ucdev_info *out)
{
	/* room beyond the header's size, as for the port's attributes: a library whose structure is longer than the
	 * header this file was compiled against writes into the room, not past it */
	union {
		struct ibv_device_attr a;
		uint8_t room[sizeof(struct ibv_device_attr) + 256];
	} dau;
#define da dau.a
	union ucv_port pa;
	union ibv_gid gid;

	memset(out, 0, sizeof(*out));
	snprintf(out->name, sizeof(out->name), "%s", name);
	memset(&dau, 0, sizeof(dau));
	memset(&pa, 0, sizeof(pa));
	if (g_ucv.query_device(ctx, &da) || g_ucv.query_port(ctx, 1, &pa))
		return -EIO;
	out->active = pa.a.state == IBV_PORT_ACTIVE;
	out->lid = pa.a.lid;
	memset(&gid, 0, sizeof(gid));
	if (!g_ucv.query_gid(ctx, 1, 0, &gid))
		memcpy(out->gid, gid.raw, 16);
	out->max_qp = (uint32_t)da.max_qp;
	out->max_mr = (uint32_t)da.max_mr;
	out->max_mr_size = da.max_mr_size;
	out->max_wr = (uint32_t)da.max_qp_wr;
	/* Apple's device (TN3205, and measured on one, the engine's design notes): frame counts must agree; a queue pair
	 * holds 1,023 receive frames. A send beyond the receives posted usually waits in the device and is delivered
	 * when one is posted, BUT NOT ALWAYS: a queue pair made within about a second of the end of the one before it
	 * on the same port was not held back in four of six tries (uc_probe held2, 2026-12-01: 600 sends completed
	 * toward 264 receives, the rest dropped with no word), and a message sent toward a queue pair that never had a
	 * receive is lost, its send completed all the same. So the device is NOT said to hold a sender back
	 * (UCDEV_CAP_HWFC): whoever uses it keeps its receiver's receives ahead of its sender by its own count, as
	 * the link does, and posts its receives before it connects.
	 * A region registered after a queue pair was connected cannot be sent from by it: the controller's read
	 * faults in the IOMMU and the queue pair ends (measured: a zero-copy send from caller memory) */
	if ((int)ctx->device->transport_type == UCV_TRANSPORT_TBT) {
		out->caps = UCDEV_CAP_FRAMES | UCDEV_CAP_GRH | UCDEV_CAP_REG_FIRST;
		out->max_rx_frames = 1023;
	}
	for (int i = 1; i < UCV_GID_SCAN; i++) {
		memset(&gid, 0, sizeof(gid));
		if (!g_ucv.query_gid(ctx, 1, i, &gid) && ucv_gid_kind(gid.raw))
			out->addrs++;
	}
	return 0;
#undef da
}

static int ucv_list(struct ucdev_info *out, int max)
{
	struct ibv_device **list;
	int n = 0, count = 0;

	if (!ucv_ready())
		return 0;
	list = g_ucv.get_device_list(&n);
	if (!list)
		return 0;
	for (int i = 0; i < n; i++) {
		struct ibv_context *ctx = g_ucv.open_device(list[i]);

		if (!ctx)
			continue;
		if (count < max && ucv_fill(ctx, g_ucv.get_device_name(list[i]), &out[count]))
			memset(&out[count], 0, sizeof(out[count]));
		else
			count++;
		g_ucv.close_device(ctx);
	}
	g_ucv.free_device_list(list);
	return count;
}

static void ucv_close(struct ucdev *d)
{
	if (!d)
		return;
	if (d->pd)
		g_ucv.dealloc_pd(d->pd);
	if (d->ctx)
		g_ucv.close_device(d->ctx);
	free(d);
}

static int ucv_open(const char *name, struct ucdev **out)
{
	const char *v = getenv("RDMANY_UCV_GID");
	struct ibv_device **list;
	struct ucdev *d;
	int n = 0, rc = -ENODEV;

	if (!ucv_ready()) {
		fprintf(stderr, "rdmany: verbs device %s: no verbs library to reach it (%s)\n", name, g_ucv.why);
		return -ENOSYS;
	}
	d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->gid_mode = !(v && *v) ? UCV_GID_AUTO : !strcmp(v, "none") ? UCV_GID_NONE : atoi(v);
	snprintf(d->name, sizeof(d->name), "%s", name);
	list = g_ucv.get_device_list(&n);
	for (int i = 0; list && i < n; i++) {
		if (strcmp(g_ucv.get_device_name(list[i]), name))
			continue;
		d->ctx = g_ucv.open_device(list[i]);
		rc = d->ctx ? 0 : -(errno ? errno : EIO);
		break;
	}
	if (list)
		g_ucv.free_device_list(list);
	if (!rc && !(d->pd = g_ucv.alloc_pd(d->ctx)))
		rc = -(errno ? errno : ENOMEM);
	if (rc) {
		ucv_close(d);
		return rc;
	}
	*out = d;
	return 0;
}

static int ucv_info(struct ucdev *d, struct ucdev_info *out)
{
	return ucv_fill(d->ctx, d->name, out);
}

static int ucv_reg(struct ucdev *d, void *va, size_t len, uint32_t *key, void **mr)
{
	struct ibv_mr *m = g_ucv.reg_mr(d->pd, va, len, IBV_ACCESS_LOCAL_WRITE);

	if (!m)
		return -(errno ? errno : ENOMEM);
	*key = m->lkey;
	*mr = m;
	return 0;
}

static int ucv_dereg(struct ucdev *d, void *mr)
{
	(void)d;
	return -g_ucv.dereg_mr(mr);
}

static void ucv_qp_destroy(struct ucqp *q)
{
	if (!q)
		return;
	if (q->qp)
		g_ucv.destroy_qp(q->qp);
	if (q->cq)
		g_ucv.destroy_cq(q->cq);
	free(q);
}

static int ucv_qp_create(struct ucdev *d, uint32_t tx_depth, uint32_t rx_depth, struct ucqp **out, struct ucdev_addr *mine)
{
	struct ibv_qp_init_attr ia;
	struct ibv_qp_attr a;
	union ucv_port pa;
	struct ucqp *q = calloc(1, sizeof(*q));
	int rc;

	if (!q)
		return -ENOMEM;
	q->d = d;
	q->tx_depth = tx_depth;
	q->cq = g_ucv.create_cq(d->ctx, (int)(tx_depth + rx_depth), NULL, NULL, 0);
	if (!q->cq) {
		rc = -(errno ? errno : ENOMEM);
		goto fail;
	}
	memset(&ia, 0, sizeof(ia));
	ia.send_cq = q->cq;
	ia.recv_cq = q->cq;
	ia.qp_type = IBV_QPT_UC;
	ia.cap.max_send_wr = tx_depth;
	ia.cap.max_recv_wr = rx_depth;
	ia.cap.max_send_sge = 1;
	ia.cap.max_recv_sge = 1;
	q->qp = g_ucv.create_qp(d->pd, &ia);
	if (!q->qp) {
		rc = -(errno ? errno : ENOMEM);
		goto fail;
	}
	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_INIT;
	a.pkey_index = 0;
	a.port_num = 1;
	a.qp_access_flags = 0;
	if ((rc = g_ucv.modify_qp(q->qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))) {
		rc = -(rc > 0 ? rc : errno ? errno : EIO);
		goto fail;
	}
	memset(&pa, 0, sizeof(pa));
	if (g_ucv.query_port(d->ctx, 1, &pa)) {
		rc = -EIO;
		goto fail;
	}
	memset(mine, 0, sizeof(*mine));
	mine->qpn = q->qp->qp_num;
	mine->lid = pa.a.lid;
	mine->psn = 0;
	ucv_gids(q);
	mine->ngid = q->ngid;
	memcpy(mine->gid, q->gid, sizeof(mine->gid));
	*out = q;
	return 0;
fail:
	ucv_qp_destroy(q);
	return rc;
}

/* One try of the two transitions, with a route by GID (mine < 0: by LID and number alone). 0 or a negative errno. */
static int ucv_connect_try(struct ucqp *q, const struct ucdev_addr *peer, int mine, const uint8_t *dgid)
{
	struct ibv_qp_attr a;
	int rc;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTR;
	a.path_mtu = IBV_MTU_1024;       /* what the stock ping-pong and JACCL ask of Apple's device; frames are 4 KiB */
	a.dest_qp_num = peer->qpn;
	a.rq_psn = peer->psn;
	a.ah_attr.dlid = (uint16_t)peer->lid;
	a.ah_attr.port_num = 1;
	if (mine >= 0) {
		a.ah_attr.is_global = 1;
		a.ah_attr.grh.hop_limit = 1;
		memcpy(a.ah_attr.grh.dgid.raw, dgid, 16);
		a.ah_attr.grh.sgid_index = q->gid_index[mine];
	}
	rc = g_ucv.modify_qp(q->qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN);
	if (rc)
		return -(rc > 0 ? rc : errno ? errno : EIO);
	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	a.sq_psn = 0;
	rc = g_ucv.modify_qp(q->qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN);
	return rc ? -(rc > 0 ? rc : errno ? errno : EIO) : 0;
}

/* RDMANY_UCV_KNOCK=0: no datagram before a connect (to see what the device does by itself). */
static int ucv_knock_off(void)
{
	const char *v = getenv("RDMANY_UCV_KNOCK");

	return v && *v && !atoi(v);
}

/*
 * Apple's device finds a peer's address only where the system's neighbour table already holds it, and cannot put it
 * there: on a Mac that had exchanged nothing yet over the cable's interface (measured after a restart, macOS 26.4)
 * the kernel says "addr6_resolve: nd6_lookup_ipv6 failed", its own probe fails likewise, and the transition times
 * out, for as long as nothing else talks over that interface; one ping across the cable ends it. So before a queue
 * pair is given a peer by an IP address, one small datagram is sent to that address on the device's interface (to
 * the discard port: nobody reads it): the system resolves the neighbour as for any packet. The first time toward an
 * address, the answer is given two milliseconds to come. Only for a device named after its interface (rdma_<name>).
 */
static void ucv_knock(struct ucdev *d, const uint8_t gid[16], int kind)
{
	unsigned idx = strncmp(d->name, "rdma_", 5) ? 0 : if_nametoindex(d->name + 5);
	uint8_t byte = 0;
	int fd, first = memcmp(d->knocked, gid, 16) != 0;

	if (!idx)
		return;
	if (kind == 1) {
		struct sockaddr_in to;

		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(9);
		memcpy(&to.sin_addr, gid + 12, 4);
		if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
			return;
#ifdef IP_BOUND_IF
		(void)setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof(idx));
#endif
		(void)sendto(fd, &byte, 1, 0, (struct sockaddr *)&to, sizeof(to));
	} else {
		struct sockaddr_in6 to;

		memset(&to, 0, sizeof(to));
		to.sin6_family = AF_INET6;
		to.sin6_port = htons(9);
		memcpy(&to.sin6_addr, gid, 16);
		to.sin6_scope_id = idx;
		if ((fd = socket(AF_INET6, SOCK_DGRAM, 0)) < 0)
			return;
#ifdef IPV6_BOUND_IF
		(void)setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &idx, sizeof(idx));
#endif
		(void)sendto(fd, &byte, 1, 0, (struct sockaddr *)&to, sizeof(to));
	}
	close(fd);
	if (first) {
		memcpy(d->knocked, gid, 16);
		usleep(2000);
	}
}

static int ucv_qp_connect(struct ucqp *q, const struct ucdev_addr *peer)
{
	if (!q->ngid || !peer->ngid)
		return ucv_connect_try(q, peer, -1, NULL);
	/* the first of the peer's addresses, in its order, for which this end has one of the same kind */
	for (uint32_t p = 0; p < peer->ngid && p < UCDEV_GIDS; p++) {
		int kind = ucv_gid_kind(peer->gid[p]);

		for (uint32_t m = 0; kind && m < q->ngid; m++)
			if (ucv_gid_kind(q->gid[m]) == kind) {
				/* (an address of this end's own needs no neighbour found: no knock) */
				if ((int)q->d->ctx->device->transport_type == UCV_TRANSPORT_TBT && !ucv_knock_off() &&
				    memcmp(peer->gid[p], q->gid[m], 16))
					ucv_knock(q->d, peer->gid[p], kind);
				return ucv_connect_try(q, peer, (int)m, peer->gid[p]);
			}
	}
	fprintf(stderr, "rdmany: verbs device %s: this end and its peer offer no address of the same kind (IPv6 link-local, IPv4): "
		"a queue pair cannot be routed\n", q->d->name);
	return -EINVAL;
}

/* A request's id as the library carries it: the caller's count, and in the low bit whether it is a receive, so that
 * a completion says which kind of request it is of also when it failed (its opcode is then not defined). */
#define UCV_ID_SEND(id)         ((uint64_t)(id) << 1)
#define UCV_ID_RECV(id)         ((uint64_t)(id) << 1 | 1u)
#define UCV_ID_IS_RECV(w)       ((int)((w) & 1u))
#define UCV_ID_OF(w)            ((uint64_t)(w) >> 1)

static int ucv_post_send(struct ucqp *q, uint64_t id, const void *va, uint32_t len, uint32_t key)
{
	struct ibv_sge sge = { .addr = (uintptr_t)va, .length = len, .lkey = key };
	struct ibv_send_wr wr, *bad = NULL;
	int rc;

	if (q->tx_out >= q->tx_depth)
		return -EAGAIN;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id = UCV_ID_SEND(id);
	wr.sg_list = &sge;
	wr.num_sge = 1;
	wr.opcode = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	rc = ibv_post_send(q->qp, &wr, &bad);
	if (rc)
		return rc == ENOMEM || rc == -ENOMEM ? -EAGAIN : -(rc > 0 ? rc : EIO);
	q->tx_out++;
	return 0;
}

static int ucv_post_recv(struct ucqp *q, uint64_t id, void *va, uint32_t len, uint32_t key)
{
	struct ibv_sge sge = { .addr = (uintptr_t)va, .length = len, .lkey = key };
	struct ibv_recv_wr wr, *bad = NULL;
	int rc;

	memset(&wr, 0, sizeof(wr));
	wr.wr_id = UCV_ID_RECV(id);
	wr.sg_list = &sge;
	wr.num_sge = 1;
	rc = ibv_post_recv(q->qp, &wr, &bad);
	return rc ? -(rc > 0 ? rc : EIO) : 0;
}

static int ucv_post_sendv(struct ucqp *q, uint64_t id0, const void *va, uint32_t n, uint32_t last_len, uint32_t key)
{
	struct ibv_send_wr wr[UCDEV_BATCH], *bad = NULL;
	struct ibv_sge sge[UCDEV_BATCH];
	int rc;

	if (!n || n > UCDEV_BATCH)
		return -EINVAL;
	if (q->tx_out + n > q->tx_depth)
		return -EAGAIN;
	memset(wr, 0, n * sizeof(wr[0]));
	for (uint32_t i = 0; i < n; i++) {
		sge[i].addr = (uintptr_t)va + (uintptr_t)i * UCDEV_FRAME;
		sge[i].length = i + 1 == n ? last_len : UCDEV_FRAME;
		sge[i].lkey = key;
		wr[i].wr_id = UCV_ID_SEND(id0 + i);
		wr[i].sg_list = &sge[i];
		wr[i].num_sge = 1;
		wr[i].opcode = IBV_WR_SEND;
		wr[i].send_flags = IBV_SEND_SIGNALED;
		wr[i].next = i + 1 < n ? &wr[i + 1] : NULL;
	}
	rc = ibv_post_send(q->qp, wr, &bad);
	if (rc) {
		/* No room, and the library says the first request is the one refused: none was taken, again later. Any
		 * other answer (a later request named, or none named: the library does not say how much of the chain it
		 * took) and the caller cannot know which frames left: the queue pair is lost for it, not posted twice. */
		if ((rc == ENOMEM || rc == -ENOMEM) && bad == &wr[0])
			return -EAGAIN;
		return rc == ENOMEM || rc == -ENOMEM ? -EIO : -(rc > 0 ? rc : EIO);
	}
	q->tx_out += n;
	return 0;
}

static int ucv_post_recvv(struct ucqp *q, uint64_t id0, void *const va[], uint32_t n, uint32_t key)
{
	struct ibv_recv_wr wr[UCDEV_BATCH], *bad = NULL;
	struct ibv_sge sge[UCDEV_BATCH];
	int rc;

	if (!n || n > UCDEV_BATCH)
		return -EINVAL;
	memset(wr, 0, n * sizeof(wr[0]));
	for (uint32_t i = 0; i < n; i++) {
		sge[i].addr = (uintptr_t)va[i];
		sge[i].length = UCDEV_FRAME;
		sge[i].lkey = key;
		wr[i].wr_id = UCV_ID_RECV(id0 + i);
		wr[i].sg_list = &sge[i];
		wr[i].num_sge = 1;
		wr[i].next = i + 1 < n ? &wr[i + 1] : NULL;
	}
	rc = ibv_post_recv(q->qp, wr, &bad);
	return rc ? -(rc > 0 ? rc : EIO) : 0;
}

static int ucv_poll(struct ucqp *q, struct ucdev_wc *wc, int max)
{
	struct ibv_wc w[16];
	int n;

	if (max > 16)
		max = 16;
	n = ibv_poll_cq(q->cq, max, w);
	if (n < 0)
		return -EIO;
	for (int i = 0; i < n; i++) {
		/* a failed completion's opcode is not defined, its id is: the kind of the request is the id's low bit */
		wc[i].recv = UCV_ID_IS_RECV(w[i].wr_id);
		wc[i].id = UCV_ID_OF(w[i].wr_id);
		wc[i].len = w[i].byte_len;
		wc[i].status = (int)w[i].status;
		if (!wc[i].recv && w[i].status == IBV_WC_SUCCESS && q->tx_out)
			q->tx_out--;
	}
	return n;
}

const struct ucdev_ops ucdev_verbs = {
	.name = "verbs",
	.list = ucv_list,
	.open = ucv_open,
	.close = ucv_close,
	.info = ucv_info,
	.reg = ucv_reg,
	.dereg = ucv_dereg,
	.qp_create = ucv_qp_create,
	.qp_connect = ucv_qp_connect,
	.qp_destroy = ucv_qp_destroy,
	.post_send = ucv_post_send,
	.post_recv = ucv_post_recv,
	.poll = ucv_poll,
	.post_sendv = ucv_post_sendv,
	.post_recvv = ucv_post_recvv,
};
