// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_objects.c - the duties of the provider `rdmany`'s system side on
 * macOS, where no kernel RDMA core exists and that side stands for one
 * (rdmany/sys/macos/provider_macos.c): it lists the devices and answers
 * the port, keeps a record and a use count for every object (address
 * handles included), bounds what a process may register and make, checks a
 * queue pair's transitions itself (a datagram queue pair's too), puts
 * completion events on their channels, drops a destroyed queue's unread
 * ones, and leaves the glue to wait for the acknowledgement of those read.
 * Run through rdma-core's libibverbs over the simulated cable, one process
 * holding both ends of it.
 *
 * Build. As scenarios.c builds, without the engine's include directory: this
 * file uses <infiniband/verbs.h> and the C library only, and the Darwin
 * tests' check.h by its path. <L> is the tree that
 * rdma-core/macos/import.py made, its library built with the provider
 * linked in (the last lines printed by rdma-core/macos/build-provider.sh say how);
 * <R> is the repository.
 *
 *   clang -std=gnu11 -O2 -g -Wall -Wextra -Wno-sign-compare \
 *     -Wno-unused-parameter -Wno-missing-field-initializers -pthread \
 *     -I<L>/compat/darwin -I<L>/include -I<L> \
 *     <R>/tests/rdmany/sys/macos/test_objects.c -o test_objects \
 *     <L>/build/lib/libibverbs-rdma-anywhere.1.dylib -Wl,-rpath,<L>/build/lib
 *
 * Run. Both ends of one simulated cable in this process: rdmany0 is port 1,
 * rdmany1 port 2.
 *
 *   RDMANY_SIM=<directory>:1,2 RDMANY_SIM_GROUP=1,2 ./test_objects
 *
 * The program sets no variable. It does not start without RDMANY_SIM and
 * RDMANY_SIM_GROUP (without the first the provider lists real cables), nor
 * with a variable that changes what it checks: RDMANY_NODE or
 * RDMANY_ROUTE_DEVICES (routing: other LIDs and peers), RDMANY_DESIGNATED
 * (it fills GIDs 1 to 3), RDMANY_RC=off,
 * RDMANY_TB_HELPER_US=0 (no helper thread: no completion events),
 * RDMANY_UD=0 (no datagram queue pairs), RDMANY_PRIVILEGED_QKEY (a
 * controlled QKey taken).
 *
 *   1  devices and port: rdmany0 and rdmany1 and their GUIDs; port 1 (state,
 *      link layer, LID, the GID table through ibv_query_gid(),
 *      ibv_query_gid_ex() and ibv_query_gid_table()); port 2 refused;
 *      ibv_query_device() against ibv_query_device_ex()
 *   2  objects: use counts (EBUSY), distinct handles, completion channels (a
 *      queue on one and one without, a vector beyond the device's and
 *      another context's channel refused, a channel in use kept), sizes and
 *      types beyond what the device offers
 *   3  regions: lengths, on-demand paging, access (remote write or remote
 *      atomics without local write refused, remote read alone taken), keys
 *      (range, unique across both devices, reuse, running out, recovery)
 *   4  transitions, UC then RC, from the tables below: the refused moves
 *      (an alternate path among them), each checked to leave the state and
 *      the attributes as they were, then paths of legal moves with exactly
 *      their required attributes, and ibv_query_qp() against what was set
 *   5  one message of 4 KiB each way, UC then RC; then one more, RC, into a
 *      queue on a completion channel, armed: its event read from the
 *      channel's descriptor and acknowledged, then the receive polled
 *   6  a receive posted on a queue pair in RESET, apart
 *   7  completion events, on a context never given a peer, where the glue
 *      flushes the receives of a queue pair moved to ERR and raises an
 *      armed queue's event from the application's own call: a receive
 *      posted in INIT, then one posted in ERR, each flushed with its event;
 *      receives posted in INIT forgotten by a move back to RESET; a queue
 *      destroyed with its event unread: the record gone from the channel
 *      at once, nothing for ibv_get_cq_event() (non-blocking) nor for a
 *      queue made next; the same with another queue's event behind it,
 *      which is returned; a destruction that waits until a reading thread
 *      acknowledges, 200 ms after its read
 *   8  datagrams: address handles (checked as rdmany_tb checks them: the
 *      port, the source GID's entry, the destination; a use of their domain;
 *      max_ah made on one device and the next refused, the other device not
 *      counted); a datagram queue pair's moves (the QKey required at INIT,
 *      changeable at RTR and RTS, no address nor access flags, the send PSN
 *      at RTS), its QKey given back by ibv_query_qp(), a controlled QKey
 *      refused with EPERM; then one datagram each way between the two
 *      contexts of section 4, with its GRH, answered through
 *      ibv_create_ah_from_wc()
 *
 * Every check ends the test at its first fault with the file, the line and
 * the values seen, except those marked soft: a fault there prints a FAIL
 * line, is counted, and the test goes on, to end with status 1. They are the
 * places where the rule checked is the kernel's or the specification's and
 * the provider may answer otherwise:
 *
 *   - RESET to ERR is refused with EINVAL: the kernel's table of transitions
 *     (qp_state_table in drivers/infiniband/core/verbs.c) has no such move,
 *     whereas every other state may go to ERR and to RESET;
 *   - a source GID index that names an empty entry is refused with ENODATA,
 *     the answer of rdma_get_gid_attr() (drivers/infiniband/core/cache.c)
 *     through rdma_fill_sgid_attr(); an index beyond the table with EINVAL;
 *   - an alternate path, on a move that allows one and with every value of
 *     it good, is refused with EINVAL: the kernel's core takes alternate
 *     paths only between InfiniBand ports (_ib_modify_qp in
 *     drivers/infiniband/core/verbs.c), and rdmany_tb's port speaks none of
 *     the kernel's protocols;
 *   - a receive posted on a queue pair in RESET is refused with EINVAL (the
 *     InfiniBand specification, C10-97.2.1, as rdma-core's rxe provider
 *     applies it).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "../../../rdma-core/macos/check.h"

#define N_OF(a)		(sizeof(a) / sizeof((a)[0]))

#define DEVS		2
#define GIDS		4		/* the port's GID table */
#define KEY_SHIFT	18		/* a region's key: index << KEY_SHIFT | a random tag (rdmany_sys.h, RDMANY_VERBS_KEY_SHIFT) */
#define KEY_LIMIT	16384		/* its index is below this */
#define REG_TRIES	65536		/* registrations tried before the keys must have run out */
#define MSG		4096
#define SIDE_BUF	(2 * MSG + 1)	/* a send half, a receive half, a guard byte */
#define GUARD		0xa5
#define POISON		0xee

/* What the moves set, for ibv_query_qp() to give back. */
#define T_MTU		IBV_MTU_2048
#define T_ACCESS	IBV_ACCESS_REMOTE_WRITE
#define T_TIMEOUT	14
#define T_RETRY		7
#define T_RNR_RETRY	6
#define T_RD_ATOMIC	1
#define T_RNR_TIMER	12
#define T_HOP_LIMIT	1

/* The attributes each move requires (libibverbs/man/ibv_modify_qp.3). */
#define M_INIT		(IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS)
#define M_RTR_UC	(IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN)
#define M_RTR_RC	(M_RTR_UC | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER)
#define M_RTS_UC	IBV_QP_SQ_PSN
#define M_RTS_RC	(IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | \
			 IBV_QP_MAX_QP_RD_ATOMIC)
/* every attribute ibv_query_qp() reports, IBV_QP_STATE to IBV_QP_DEST_QPN */
#define M_QUERY		((IBV_QP_DEST_QPN << 1) - 1)

/* ---- checks ----------------------------------------------------------------------------------------- */

static int g_faults;	/* soft checks that did not hold */

/* A check: when it does not hold, a FAIL line with the file, the line and the values; then the end of the
 * test, or, soft, a count and the test goes on. Returns whether it held. */
static int __attribute__((format(printf, 5, 6)))
judge(int holds, int soft, const char *file, int line, const char *fmt, ...)
{
	va_list ap;

	if (holds)
		return 1;
	fflush(stdout);
	fprintf(stderr, "FAIL %s:%d: ", file, line);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	if (!soft)
		exit(1);
	g_faults++;
	return 0;
}

static const char *err_name(int e)
{
	static char other[4][24];
	static unsigned int turn;
	char *buf;

	switch (e) {
	case 0:
		return "0";
	case EINVAL:
		return "EINVAL";
	case ENODATA:
		return "ENODATA";
	case EOPNOTSUPP:
		return "EOPNOTSUPP";
	case EBUSY:
		return "EBUSY";
	case ENOMEM:
		return "ENOMEM";
	case ENOSYS:
		return "ENOSYS";
	case ENODEV:
		return "ENODEV";
	case EBADF:
		return "EBADF";
	case EPERM:
		return "EPERM";
	}
	buf = other[turn++ % N_OF(other)];
	snprintf(buf, sizeof(other[0]), "errno %d", e);
	return buf;
}

/* a == b, as integers */
#define CHECK_EQ(a, b)                                                                                     \
	do {                                                                                               \
		long long x_ = (long long)(a), y_ = (long long)(b);                                       \
		judge(x_ == y_, 0, __FILE__, __LINE__, "%s == %s (%lld, %lld)", #a, #b, x_, y_);          \
	} while (0)

/* a == b, as 64-bit identifiers */
#define CHECK_EQ64(a, b)                                                                                   \
	do {                                                                                               \
		unsigned long long x_ = (a), y_ = (b);                                                     \
		judge(x_ == y_, 0, __FILE__, __LINE__, "%s == %s (%#llx, %#llx)", #a, #b, x_, y_);        \
	} while (0)

/* expr returns an errno value (0 included), which must be want */
#define CHECK_ERR(expr, want)                                                                              \
	do {                                                                                               \
		int ce_ = (expr), cw_ = (want);                                                            \
		judge(ce_ == cw_, 0, __FILE__, __LINE__, "%s: %s, wanted %s", #expr, err_name(ce_),       \
		      err_name(cw_));                                                                      \
	} while (0)

/* expr makes an object: it must give NULL and errno want */
#define CHECK_REFUSED(expr, want)                                                                          \
	do {                                                                                               \
		errno = 0;                                                                                 \
		void *cp_ = (void *)(expr);                                                                \
		int ce_ = errno, cw_ = (want);                                                             \
		judge(!cp_ && ce_ == cw_, 0, __FILE__, __LINE__, "%s: %p and errno %s, wanted NULL and %s", \
		      #expr, cp_, err_name(ce_), err_name(cw_));                                           \
	} while (0)

/* ---- names ------------------------------------------------------------------------------------------ */

static const char *state_name(int s)
{
	switch (s) {
	case IBV_QPS_RESET:
		return "RESET";
	case IBV_QPS_INIT:
		return "INIT";
	case IBV_QPS_RTR:
		return "RTR";
	case IBV_QPS_RTS:
		return "RTS";
	case IBV_QPS_SQD:
		return "SQD";
	case IBV_QPS_SQE:
		return "SQE";
	case IBV_QPS_ERR:
		return "ERR";
	}
	return "?";
}

static const char *type_name(enum ibv_qp_type t)
{
	return t == IBV_QPT_RC ? "RC" : t == IBV_QPT_UC ? "UC" : t == IBV_QPT_UD ? "UD" : "?";
}

static const struct {
	int bit;
	const char *name;
} attr_names[] = {
	{ IBV_QP_STATE, "STATE" },
	{ IBV_QP_CUR_STATE, "CUR_STATE" },
	{ IBV_QP_EN_SQD_ASYNC_NOTIFY, "EN_SQD_ASYNC_NOTIFY" },
	{ IBV_QP_ACCESS_FLAGS, "ACCESS_FLAGS" },
	{ IBV_QP_PKEY_INDEX, "PKEY_INDEX" },
	{ IBV_QP_PORT, "PORT" },
	{ IBV_QP_QKEY, "QKEY" },
	{ IBV_QP_AV, "AV" },
	{ IBV_QP_PATH_MTU, "PATH_MTU" },
	{ IBV_QP_TIMEOUT, "TIMEOUT" },
	{ IBV_QP_RETRY_CNT, "RETRY_CNT" },
	{ IBV_QP_RNR_RETRY, "RNR_RETRY" },
	{ IBV_QP_RQ_PSN, "RQ_PSN" },
	{ IBV_QP_MAX_QP_RD_ATOMIC, "MAX_QP_RD_ATOMIC" },
	{ IBV_QP_ALT_PATH, "ALT_PATH" },
	{ IBV_QP_MIN_RNR_TIMER, "MIN_RNR_TIMER" },
	{ IBV_QP_SQ_PSN, "SQ_PSN" },
	{ IBV_QP_MAX_DEST_RD_ATOMIC, "MAX_DEST_RD_ATOMIC" },
	{ IBV_QP_PATH_MIG_STATE, "PATH_MIG_STATE" },
	{ IBV_QP_CAP, "CAP" },
	{ IBV_QP_DEST_QPN, "DEST_QPN" },
};

static const char *attr_name(int bit)
{
	for (size_t i = 0; i < N_OF(attr_names); i++)
		if (attr_names[i].bit == bit)
			return attr_names[i].name;
	return "?";
}

static const char *mask_text(int mask, char *buf, size_t size)
{
	size_t at = 0;

	buf[0] = 0;
	for (size_t i = 0; i < N_OF(attr_names) && at < size; i++) {
		int k;

		if (!(mask & attr_names[i].bit))
			continue;
		k = snprintf(buf + at, size - at, "%s%s", at ? "|" : "", attr_names[i].name);
		if (k < 0)
			break;
		at += (size_t)k;
	}
	return buf;
}

static const char *gid_text(const union ibv_gid *gid, char *buf, size_t size)
{
	const uint8_t *g = gid->raw;

	snprintf(buf, size, "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x", g[0], g[1],
		 g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
	return buf;
}

static uint64_t from_be64(__be64 v)
{
	unsigned char b[8];
	uint64_t x = 0;

	memcpy(b, &v, sizeof(b));
	for (int i = 0; i < 8; i++)
		x = x << 8 | b[i];
	return x;
}

static int mtu_bytes(enum ibv_mtu m)
{
	return 128 << m;	/* IBV_MTU_256 is 1 */
}

/* ---- what the test holds ----------------------------------------------------------------------------- */

/* A device, and the context of sections 2, 3 and 6, which is never given a peer. */
struct dev {
	const char *name;
	struct ibv_device *ibdev;
	struct ibv_context *ctx;
	struct ibv_device_attr attr;
	uint64_t guid;
	uint16_t lid;
	union ibv_gid gid[GIDS];
};

/* A context with a domain, a queue and a registered buffer: those of sections 4 and 5 are given their peer
 * by the first queue pair that reaches RTR. */
struct side {
	struct dev *dev;
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	unsigned char *buf;
	struct ibv_mr *mr;
};

/* A queue pair and what was set on it. */
struct tqp {
	struct ibv_qp *qp;
	struct side *side;
	struct tqp *peer;		/* the queue pair at the other end; NULL: none */
	enum ibv_qp_type type;
	struct ibv_qp_cap cap;		/* as ibv_create_qp() gave it back */
	int sig_all;
	int global;			/* its address carries a GRH */
	unsigned int want;		/* the access flags a move sets */
	unsigned int access;		/* the access flags on record */
};

static struct dev g_dev[DEVS];

static int env_set(const char *name)
{
	const char *v = getenv(name);

	return v && *v;
}

/* ---- 1. devices and port ------------------------------------------------------------------------------ */

static void check_port(struct dev *d)
{
	static const union ibv_gid zero;
	struct ibv_gid_entry e, table[8];
	struct ibv_port_attr pa;
	union ibv_gid g;
	char text[48];
	ssize_t n;
	int k, nonzero = 0;

	memset(&pa, 0xa5, sizeof(pa));
	CHECK_RC(ibv_query_port(d->ctx, 1, &pa));
	CHECK_EQ(pa.state, IBV_PORT_ACTIVE);
	CHECK_EQ(pa.link_layer, IBV_LINK_LAYER_ETHERNET);
	CHECK_EQ(pa.gid_tbl_len, GIDS);
	judge(pa.lid == 2 || pa.lid == 3, 0, __FILE__, __LINE__, "%s: LID %u, wanted 2 or 3 (the end plus one)",
	      d->name, pa.lid);
	d->lid = pa.lid;
	OK("%s port 1: %s, Ethernet, LID %u, %d GIDs, MTU %d", d->name, ibv_port_state_str(pa.state), pa.lid,
	   pa.gid_tbl_len, mtu_bytes(pa.active_mtu));
	CHECK_ERR(ibv_query_port(d->ctx, 2, &pa), EINVAL);
	OK("%s port 2: refused with EINVAL", d->name);

	for (k = 0; k < GIDS; k++) {
		memset(&d->gid[k], 0xa5, sizeof(d->gid[k]));
		CHECK_RC(ibv_query_gid(d->ctx, 1, k, &d->gid[k]));
	}
	/* GID 0: fe80::/64 and an interface identifier */
	CHECK(d->gid[0].raw[0] == 0xfe && d->gid[0].raw[1] == 0x80);
	for (k = 2; k < 8; k++)
		CHECK_EQ(d->gid[0].raw[k], 0);
	for (k = 8; k < 16; k++)
		nonzero |= d->gid[0].raw[k];
	CHECK(nonzero);
	/* GID 1: ::ffff:a.b.c.d, in 169.254/16 while no address is designated */
	for (k = 0; k < 10; k++)
		CHECK_EQ(d->gid[1].raw[k], 0);
	CHECK(d->gid[1].raw[10] == 0xff && d->gid[1].raw[11] == 0xff);
	CHECK(d->gid[1].raw[12] == 169 && d->gid[1].raw[13] == 254);
	/* GIDs 2 and 3: empty, which ibv_query_gid() reports as zeros */
	CHECK(!memcmp(&d->gid[2], &zero, sizeof(zero)));
	CHECK(!memcmp(&d->gid[3], &zero, sizeof(zero)));
	CHECK(ibv_query_gid(d->ctx, 1, GIDS, &g) != 0);
	OK("%s ibv_query_gid: 0 %s, 1 ::ffff:%u.%u.%u.%u, 2 and 3 empty; index %d refused", d->name,
	   gid_text(&d->gid[0], text, sizeof(text)), d->gid[1].raw[12], d->gid[1].raw[13], d->gid[1].raw[14],
	   d->gid[1].raw[15], GIDS);

	/* the same through the GID entry: the type comes from the port's link layer, no network device */
	for (k = 0; k < 2; k++) {
		memset(&e, 0xa5, sizeof(e));
		CHECK_RC(ibv_query_gid_ex(d->ctx, 1, k, &e, 0));
		CHECK(!memcmp(&e.gid, &d->gid[k], sizeof(e.gid)));
		CHECK_EQ(e.gid_index, k);
		CHECK_EQ(e.port_num, 1);
		CHECK_EQ(e.gid_type, IBV_GID_TYPE_ROCE_V1);
		CHECK_EQ(e.ndev_ifindex, 0);
	}
	CHECK_ERR(ibv_query_gid_ex(d->ctx, 1, 2, &e, 0), ENODATA);
	CHECK_ERR(ibv_query_gid_ex(d->ctx, 1, 3, &e, 0), ENODATA);
	CHECK_ERR(ibv_query_gid_ex(d->ctx, 1, GIDS, &e, 0), EINVAL);
	OK("%s ibv_query_gid_ex: 0 and 1 the same GIDs, RoCE v1, no network device; 2 and 3 ENODATA; %d EINVAL",
	   d->name, GIDS);

	memset(table, 0xa5, sizeof(table));
	n = ibv_query_gid_table(d->ctx, table, N_OF(table), 0);
	CHECK_EQ(n, 2);
	for (k = 0; k < 2; k++) {
		CHECK(!memcmp(&table[k].gid, &d->gid[k], sizeof(table[k].gid)));
		CHECK_EQ(table[k].gid_index, k);
		CHECK_EQ(table[k].port_num, 1);
		CHECK_EQ(table[k].gid_type, IBV_GID_TYPE_ROCE_V1);
	}
	OK("%s ibv_query_gid_table: %zd entries, GIDs 0 and 1", d->name, n);
}

static void check_device_attr(struct dev *d)
{
	struct ibv_device_attr a;
	struct ibv_device_attr_ex x;
	const struct ibv_device_attr *o = &x.orig_attr;

	memset(&a, 0xa5, sizeof(a));
	memset(&x, 0x5a, sizeof(x));
	CHECK_RC(ibv_query_device(d->ctx, &a));
	CHECK_RC(ibv_query_device_ex(d->ctx, NULL, &x));
	CHECK_EQ64(from_be64(a.node_guid), d->guid);
	CHECK_EQ(a.phys_port_cnt, 1);
	CHECK_EQ(x.phys_port_cnt_ex, 1);
	CHECK(a.fw_ver[0] != 0);
	CHECK(a.max_qp > 0 && a.max_qp_wr > 0 && a.max_sge > 0 && a.max_cq > 0 && a.max_cqe > 0);
	CHECK(a.max_mr > 0 && a.max_pd > 0 && a.max_mr_size > 0);
	CHECK_EQ64(o->node_guid, a.node_guid);
	CHECK_EQ64(o->sys_image_guid, a.sys_image_guid);
	CHECK_EQ64(o->max_mr_size, a.max_mr_size);
	CHECK_EQ64(o->page_size_cap, a.page_size_cap);
	CHECK_EQ(o->max_qp, a.max_qp);
	CHECK_EQ(o->max_qp_wr, a.max_qp_wr);
	CHECK_EQ(o->max_sge, a.max_sge);
	CHECK_EQ(o->max_cq, a.max_cq);
	CHECK_EQ(o->max_cqe, a.max_cqe);
	CHECK_EQ(o->max_mr, a.max_mr);
	CHECK_EQ(o->max_pd, a.max_pd);
	CHECK_EQ(o->atomic_cap, a.atomic_cap);
	CHECK_EQ(o->max_pkeys, a.max_pkeys);
	CHECK_EQ(o->phys_port_cnt, a.phys_port_cnt);
	CHECK(!strcmp(o->fw_ver, a.fw_ver));
	CHECK(!memcmp(o, &a, sizeof(a)));
	d->attr = a;
	OK("%s ibv_query_device and ibv_query_device_ex agree: fw %s; %d QPs of %d WRs and %d SGEs, %d CQs of %d "
	   "entries, %d MRs of up to %llu bytes, %d PDs, atomics %d", d->name, a.fw_ver, a.max_qp, a.max_qp_wr,
	   a.max_sge, a.max_cq, a.max_cqe, a.max_mr, (unsigned long long)a.max_mr_size, a.max_pd, (int)a.atomic_cap);
}

static void section_devices(struct ibv_device **list, int n)
{
	printf("# 1. devices and port\n");
	CHECK_EQ(n, DEVS);
	for (int i = 0; i < DEVS; i++) {
		struct dev *d = &g_dev[i];

		d->name = i ? "rdmany1" : "rdmany0";
		d->ibdev = find_device(list, d->name);
		judge(d->ibdev != NULL, 0, __FILE__, __LINE__, "%s is not in the device list", d->name);
		d->guid = from_be64(ibv_get_device_guid(d->ibdev));
		CHECK(d->guid != 0);
		d->ctx = ibv_open_device(d->ibdev);
		CHECK(d->ctx);
		CHECK(d->ctx->device == d->ibdev);
	}
	judge(g_dev[0].guid != g_dev[1].guid, 0, __FILE__, __LINE__, "both devices have node GUID %#llx",
	      (unsigned long long)g_dev[0].guid);
	OK("two devices, rdmany0 and rdmany1; node GUIDs %016llx and %016llx", (unsigned long long)g_dev[0].guid,
	   (unsigned long long)g_dev[1].guid);
	for (int i = 0; i < DEVS; i++)
		check_port(&g_dev[i]);
	judge((g_dev[0].lid == 2 && g_dev[1].lid == 3) || (g_dev[0].lid == 3 && g_dev[1].lid == 2), 0, __FILE__,
	      __LINE__, "LIDs %u and %u: wanted 2 and 3, one per end", g_dev[0].lid, g_dev[1].lid);
	judge(memcmp(&g_dev[0].gid[0], &g_dev[1].gid[0], sizeof(g_dev[0].gid[0])) != 0, 0, __FILE__, __LINE__,
	      "GID 0 is the same at both ends");
	OK("LIDs %u and %u, one per end of the cable; GID 0 differs at the two ends", g_dev[0].lid, g_dev[1].lid);
	for (int i = 0; i < DEVS; i++)
		check_device_attr(&g_dev[i]);
}

/* ---- 2. objects and use counts --------------------------------------------------------------------- */

static const struct ibv_qp_cap small_cap = {
	.max_send_wr = 4,
	.max_recv_wr = 4,
	.max_send_sge = 1,
	.max_recv_sge = 1,
};

/* A queue pair; *cap is what is asked, and what was granted on success. */
static struct ibv_qp *make_qp(struct ibv_pd *pd, struct ibv_cq *scq, struct ibv_cq *rcq, enum ibv_qp_type type,
			      struct ibv_qp_cap *cap)
{
	struct ibv_qp_init_attr init = {
		.send_cq = scq,
		.recv_cq = rcq,
		.cap = *cap,
		.qp_type = type,
	};
	struct ibv_qp *qp = ibv_create_qp(pd, &init);

	if (qp)
		*cap = init.cap;
	return qp;
}

static void section_objects(void)
{
	struct dev *d = &g_dev[0];
	struct ibv_context *ctx = d->ctx;
	struct ibv_pd *pd_mr, *pd_qp;
	struct ibv_cq *scq, *rcq, *cq, *evq, *other;
	struct ibv_mr *mr, *mr2;
	struct ibv_qp *qp;
	struct ibv_comp_channel *ch;
	struct ibv_qp_cap cap;
	unsigned char *buf = malloc(64);
	uint32_t h[6], inl;
	int i, j, tag = 0;

	printf("# 2. objects and use counts\n");
	CHECK(buf);
	pd_mr = ibv_alloc_pd(ctx);
	pd_qp = ibv_alloc_pd(ctx);
	CHECK(pd_mr && pd_qp);
	CHECK(pd_mr->context == ctx && pd_qp->context == ctx);
	scq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	rcq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	CHECK(scq && rcq);
	mr = ibv_reg_mr(pd_mr, buf, 64, IBV_ACCESS_LOCAL_WRITE);
	CHECK(mr);
	cap = small_cap;
	qp = make_qp(pd_qp, scq, rcq, IBV_QPT_UC, &cap);
	CHECK(qp);

	h[0] = pd_mr->handle;
	h[1] = pd_qp->handle;
	h[2] = scq->handle;
	h[3] = rcq->handle;
	h[4] = mr->handle;
	h[5] = qp->handle;
	for (i = 0; i < (int)N_OF(h); i++)
		for (j = i + 1; j < (int)N_OF(h); j++)
			judge(h[i] != h[j], 0, __FILE__, __LINE__, "objects %d and %d of one context share handle %u",
			      i, j, h[i]);
	OK("handles of live objects in one context: PDs %u %u, CQs %u %u, MR %u, QP %u, all distinct", h[0], h[1],
	   h[2], h[3], h[4], h[5]);

	CHECK_ERR(ibv_dealloc_pd(pd_mr), EBUSY);
	mr2 = ibv_reg_mr(pd_mr, buf, 32, IBV_ACCESS_LOCAL_WRITE);	/* the refusal left the domain whole */
	CHECK(mr2);
	CHECK_RC(ibv_dereg_mr(mr2));
	OK("a domain with a region on it: ibv_dealloc_pd EBUSY, and the domain still takes a region");
	CHECK_ERR(ibv_dealloc_pd(pd_qp), EBUSY);
	CHECK_ERR(ibv_destroy_cq(scq), EBUSY);
	CHECK_ERR(ibv_destroy_cq(rcq), EBUSY);
	OK("a domain with a queue pair on it: EBUSY; its send queue and its receive queue: EBUSY each");
	CHECK_RC(ibv_dereg_mr(mr));
	CHECK_RC(ibv_dealloc_pd(pd_mr));
	CHECK_RC(ibv_destroy_qp(qp));
	CHECK_RC(ibv_destroy_cq(scq));
	CHECK_RC(ibv_destroy_cq(rcq));
	CHECK_RC(ibv_dealloc_pd(pd_qp));
	OK("once the region and the queue pair are gone, both domains and both queues go");
	pd_qp = ibv_alloc_pd(ctx);
	CHECK(pd_qp);

	/* one queue on both sides of a queue pair holds two uses */
	cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	CHECK(cq);
	cap = small_cap;
	qp = make_qp(pd_qp, cq, cq, IBV_QPT_RC, &cap);
	CHECK(qp);
	CHECK_ERR(ibv_destroy_cq(cq), EBUSY);
	CHECK_RC(ibv_destroy_qp(qp));
	CHECK_RC(ibv_destroy_cq(cq));
	OK("a queue that is both sides of a queue pair: EBUSY until the queue pair goes");

	/* The device raises completion events, so the library makes it a channel. The kernel's core refuses a
	 * vector beyond the device's (EINVAL) and a channel of another context (EBADF); the library refuses to
	 * destroy a channel while a queue is on it (EBUSY: ibv_destroy_comp_channel() in verbs.c). */
	CHECK_EQ(ctx->num_comp_vectors, 1);
	ch = ibv_create_comp_channel(ctx);
	CHECK(ch);
	CHECK(ch->fd >= 0 && ch->context == ctx && ch->refcnt == 0);
	evq = ibv_create_cq(ctx, 1, &tag, ch, 0);
	CHECK(evq);
	CHECK(evq->channel == ch && evq->cq_context == &tag && evq->cqe >= 1 && ch->refcnt == 1);
	cq = ibv_create_cq(ctx, 1, NULL, NULL, 0);
	CHECK(cq);
	CHECK(!cq->channel && cq->cqe >= 1);
	OK("a completion channel is made (descriptor %d); a queue on it and a queue without one, %d entries each",
	   ch->fd, cq->cqe);
	CHECK_REFUSED(ibv_create_cq(ctx, 1, NULL, ch, 1), EINVAL);
	CHECK_REFUSED(ibv_create_cq(ctx, 1, NULL, NULL, 1), EINVAL);
	CHECK_REFUSED(ibv_create_cq(ctx, 1, NULL, ch, -1), EINVAL);
	CHECK_REFUSED(ibv_create_cq(g_dev[1].ctx, 1, NULL, ch, 0), EBADF);
	CHECK_EQ(ch->refcnt, 1);
	OK("vectors 1 and -1 (the device has one): EINVAL, with a channel or without; the channel on rdmany1's "
	   "context: EBADF");
	CHECK_ERR(ibv_destroy_comp_channel(ch), EBUSY);
	CHECK_RC(ibv_destroy_cq(evq));
	CHECK_EQ(ch->refcnt, 0);
	CHECK_RC(ibv_destroy_comp_channel(ch));
	OK("a channel with a queue on it: ibv_destroy_comp_channel EBUSY; the queue gone, the channel is destroyed");

	CHECK_REFUSED(ibv_create_cq(ctx, 0, NULL, NULL, 0), EINVAL);
	CHECK_REFUSED(ibv_create_cq(ctx, -1, NULL, NULL, 0), EINVAL);
	CHECK_REFUSED(ibv_create_cq(ctx, d->attr.max_cqe + 1, NULL, NULL, 0), EINVAL);
	OK("queues of 0, -1 and max_cqe + 1 = %d entries: EINVAL each", d->attr.max_cqe + 1);

	/* what inline data the provider grants, then a queue pair at every limit, then one beyond each */
	cap = small_cap;
	qp = make_qp(pd_qp, cq, cq, IBV_QPT_UC, &cap);
	CHECK(qp);
	inl = cap.max_inline_data;
	CHECK(inl > 0);
	CHECK_RC(ibv_destroy_qp(qp));
	cap = (struct ibv_qp_cap){
		.max_send_wr = d->attr.max_qp_wr,
		.max_recv_wr = d->attr.max_qp_wr,
		.max_send_sge = d->attr.max_sge,
		.max_recv_sge = d->attr.max_sge,
		.max_inline_data = inl,
	};
	qp = make_qp(pd_qp, cq, cq, IBV_QPT_UC, &cap);
	CHECK(qp);
	CHECK_RC(ibv_destroy_qp(qp));
	OK("a queue pair at the limits is made: %d work requests, %d scatter entries, %u inline bytes",
	   d->attr.max_qp_wr, d->attr.max_sge, inl);
	for (i = 0; i < 5; i++) {
		cap = small_cap;
		switch (i) {
		case 0:
			cap.max_send_wr = d->attr.max_qp_wr + 1;
			break;
		case 1:
			cap.max_recv_wr = d->attr.max_qp_wr + 1;
			break;
		case 2:
			cap.max_send_sge = d->attr.max_sge + 1;
			break;
		case 3:
			cap.max_recv_sge = d->attr.max_sge + 1;
			break;
		default:
			cap.max_inline_data = inl + 1;
			break;
		}
		CHECK_REFUSED(make_qp(pd_qp, cq, cq, IBV_QPT_UC, &cap), EINVAL);
	}
	OK("beyond them, EINVAL each: %d send or receive work requests, %d send or receive scatter entries, %u "
	   "inline bytes", d->attr.max_qp_wr + 1, d->attr.max_sge + 1, inl + 1);
	cap = small_cap;
	qp = make_qp(pd_qp, cq, cq, IBV_QPT_UD, &cap);
	CHECK(qp);
	CHECK_EQ(qp->qp_type, IBV_QPT_UD);
	CHECK_RC(ibv_destroy_qp(qp));
	cap = small_cap;
	CHECK_REFUSED(make_qp(pd_qp, cq, cq, IBV_QPT_RAW_PACKET, &cap), EOPNOTSUPP);
	OK("a queue pair of type UD is made (section 8 has the rest); RAW_PACKET: EOPNOTSUPP");
	other = ibv_create_cq(g_dev[1].ctx, 4, NULL, NULL, 0);
	CHECK(other);
	cap = small_cap;
	CHECK_REFUSED(make_qp(pd_qp, other, cq, IBV_QPT_UC, &cap), EINVAL);
	CHECK_RC(ibv_destroy_cq(other));
	OK("a queue pair whose send queue is another context's: EINVAL");

	CHECK_RC(ibv_destroy_cq(cq));
	CHECK_RC(ibv_dealloc_pd(pd_qp));
	free(buf);
}

/* ---- 3. regions ------------------------------------------------------------------------------------ */

static void key_ok(const struct ibv_mr *m, const struct ibv_pd *pd, const void *addr, size_t len,
		   unsigned char *seen)
{
	uint32_t idx = m->lkey >> KEY_SHIFT;

	judge(idx != 0 && idx < KEY_LIMIT, 0, __FILE__, __LINE__, "key 0x%x: its index %u is not in 1..%d", m->lkey, idx,
	      KEY_LIMIT - 1);
	judge(m->rkey == m->lkey, 0, __FILE__, __LINE__, "lkey %u and rkey %u differ", m->lkey, m->rkey);
	judge(!seen[idx], 0, __FILE__, __LINE__, "key index %u is held by two live regions", idx);
	seen[idx] = 1;
	CHECK(m->pd == pd && m->context == pd->context && m->addr == addr && m->length == len);
}

static void section_regions(void)
{
	struct ibv_mr *few[8], *again, *rd, **all;
	struct ibv_pd *pd[DEVS];
	unsigned char *small = malloc(64), *seen = calloc(KEY_LIMIT, 1);
	int count = 0, err = 0, i;
	uint32_t old;

	printf("# 3. regions\n");
	all = calloc(REG_TRIES, sizeof(*all));
	CHECK(small && seen && all);
	for (i = 0; i < DEVS; i++) {
		pd[i] = ibv_alloc_pd(g_dev[i].ctx);
		CHECK(pd[i]);
	}

	CHECK_REFUSED(ibv_reg_mr(pd[0], small, 0, IBV_ACCESS_LOCAL_WRITE), EINVAL);
	CHECK_REFUSED(ibv_reg_mr(pd[0], small, (size_t)(g_dev[0].attr.max_mr_size + 1), IBV_ACCESS_LOCAL_WRITE),
		      EINVAL);
	CHECK_REFUSED(ibv_reg_mr(pd[0], small, 64, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_ON_DEMAND), EOPNOTSUPP);
	OK("a region of 0 bytes and one of max_mr_size + 1 = %llu: EINVAL; on-demand paging: EOPNOTSUPP",
	   (unsigned long long)(g_dev[0].attr.max_mr_size + 1));

	/* the kernel's core refuses a region that a peer may write, or work atomics on, without local write
	 * (ib_check_mr_access, include/rdma/ib_verbs.h); remote read alone needs none */
	CHECK_REFUSED(ibv_reg_mr(pd[0], small, 64, IBV_ACCESS_REMOTE_WRITE), EINVAL);
	CHECK_REFUSED(ibv_reg_mr(pd[0], small, 64, IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_ATOMIC), EINVAL);
	rd = ibv_reg_mr(pd[0], small, 64, IBV_ACCESS_REMOTE_READ);
	CHECK(rd);
	CHECK_RC(ibv_dereg_mr(rd));
	OK("remote write, and remote atomics, without local write: EINVAL each; remote read alone: taken");

	for (i = 0; i < (int)N_OF(few); i++) {
		few[i] = ibv_reg_mr(pd[i % DEVS], small, 64, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
		CHECK(few[i]);
		key_ok(few[i], pd[i % DEVS], small, 64, seen);
	}
	OK("eight regions, on the two devices in turn: keys 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x; each an index from 1 "
	   "to %d and a tag, lkey == rkey, no two indexes alike", few[0]->lkey, few[1]->lkey, few[2]->lkey, few[3]->lkey,
	   few[4]->lkey, few[5]->lkey, few[6]->lkey, few[7]->lkey, KEY_LIMIT - 1);

	old = few[3]->lkey;
	CHECK_RC(ibv_dereg_mr(few[3]));
	seen[old >> KEY_SHIFT] = 0;
	few[3] = ibv_reg_mr(pd[1], small, 64, IBV_ACCESS_LOCAL_WRITE);
	CHECK(few[3]);
	key_ok(few[3], pd[1], small, 64, seen);
	judge(few[3]->lkey != old, 0, __FILE__, __LINE__, "key 0x%x given again whole after its deregistration", old);
	OK("key 0x%x deregistered; the next region has key 0x%x (%s index; never the same key: its tag is drawn anew)",
	   old, few[3]->lkey, (few[3]->lkey >> KEY_SHIFT) == (old >> KEY_SHIFT) ? "the same" : "another");

	/* until the keys run out, on both devices in turn: one table for the whole process */
	for (;;) {
		struct ibv_mr *m;

		judge(count < REG_TRIES, 0, __FILE__, __LINE__, "%d regions registered and the keys have not run out",
		      count);
		errno = 0;
		m = ibv_reg_mr(pd[count % DEVS], small, 64, IBV_ACCESS_LOCAL_WRITE);
		if (!m) {
			err = errno;
			break;
		}
		key_ok(m, pd[count % DEVS], small, 64, seen);
		all[count++] = m;
	}
	judge(err != 0, 0, __FILE__, __LINE__, "registration %d refused without an errno", count + 1);
	OK("%d more regions, %d held in all (the device says max_mr %d), then refused: errno %d (%s)", count,
	   count + (int)N_OF(few), g_dev[0].attr.max_mr, err, strerror(err));
	for (i = count - 1; i >= 0; i--)
		CHECK_RC(ibv_dereg_mr(all[i]));
	for (i = (int)N_OF(few) - 1; i >= 0; i--)
		CHECK_RC(ibv_dereg_mr(few[i]));
	memset(seen, 0, KEY_LIMIT);
	again = ibv_reg_mr(pd[0], small, 64, IBV_ACCESS_LOCAL_WRITE);
	CHECK(again);
	key_ok(again, pd[0], small, 64, seen);
	OK("all %d deregistered; one more registered after that, key %u", count + (int)N_OF(few), again->lkey);
	CHECK_RC(ibv_dereg_mr(again));

	for (i = 0; i < DEVS; i++)
		CHECK_RC(ibv_dealloc_pd(pd[i]));
	free(all);
	free(seen);
	free(small);
}

/* ---- queue pairs: sides, moves, queries ------------------------------------------------------------- */

static void side_init(struct side *s, struct dev *d, struct ibv_context *ctx)
{
	memset(s, 0, sizeof(*s));
	s->dev = d;
	s->ctx = ctx;
	s->pd = ibv_alloc_pd(ctx);
	CHECK(s->pd);
	s->cq = ibv_create_cq(ctx, 64, NULL, NULL, 0);
	CHECK(s->cq);
	s->buf = calloc(1, SIDE_BUF);
	CHECK(s->buf);
	s->mr = ibv_reg_mr(s->pd, s->buf, SIDE_BUF, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
	CHECK(s->mr);
}

static void side_fini(struct side *s)
{
	CHECK_RC(ibv_dereg_mr(s->mr));
	CHECK_RC(ibv_destroy_cq(s->cq));
	CHECK_RC(ibv_dealloc_pd(s->pd));
	free(s->buf);
}

static void tqp_create(struct tqp *q, struct side *s, enum ibv_qp_type type, int sig_all)
{
	struct ibv_qp_init_attr init = {
		.qp_context = q,
		.send_cq = s->cq,
		.recv_cq = s->cq,
		.cap = {
			.max_send_wr = 8,
			.max_recv_wr = 8,
			.max_send_sge = 1,
			.max_recv_sge = 2,
			.max_inline_data = 64,
		},
		.qp_type = type,
		.sq_sig_all = sig_all,
	};

	memset(q, 0, sizeof(*q));
	q->side = s;
	q->type = type;
	q->sig_all = sig_all;
	q->want = T_ACCESS;
	q->qp = ibv_create_qp(s->pd, &init);
	CHECK(q->qp);
	CHECK_EQ(q->qp->state, IBV_QPS_RESET);
	CHECK_EQ(q->qp->qp_type, type);
	CHECK(q->qp->qp_num != 0 && q->qp->qp_num <= 0xffffff);
	CHECK(q->qp->qp_context == q && q->qp->pd == s->pd && q->qp->context == s->ctx);
	CHECK(q->qp->send_cq == s->cq && q->qp->recv_cq == s->cq);
	CHECK(init.cap.max_send_wr >= 8 && init.cap.max_recv_wr >= 8);
	CHECK(init.cap.max_send_sge >= 1 && init.cap.max_recv_sge >= 2 && init.cap.max_inline_data >= 64);
	q->cap = init.cap;
}

static void tqp_destroy(struct tqp *q)
{
	CHECK_RC(ibv_destroy_qp(q->qp));
	q->qp = NULL;
}

/* A queue pair's first send PSN; the peer's is its expected receive PSN. */
static uint32_t psn_of(const struct ibv_qp *qp)
{
	return (qp->qp_num * 2654435761u + 0x1234u) & 0xffffffu;
}

/* Every attribute a move may take, with valid values; a move passes those its mask names. */
static void fill_attr(struct ibv_qp_attr *a, enum ibv_qp_state to, const struct tqp *q)
{
	memset(a, 0, sizeof(*a));
	a->qp_state = to;
	a->cur_qp_state = q->qp->state;
	a->qp_access_flags = q->want;
	a->pkey_index = 0;
	a->port_num = 1;
	a->path_mtu = T_MTU;
	a->path_mig_state = IBV_MIG_MIGRATED;
	a->sq_psn = psn_of(q->qp);
	a->timeout = T_TIMEOUT;
	a->retry_cnt = T_RETRY;
	a->rnr_retry = T_RNR_RETRY;
	a->max_rd_atomic = T_RD_ATOMIC;
	a->max_dest_rd_atomic = T_RD_ATOMIC;
	a->min_rnr_timer = T_RNR_TIMER;
	a->ah_attr.port_num = 1;
	if (!q->peer)
		return;
	a->dest_qp_num = q->peer->qp->qp_num;
	a->rq_psn = psn_of(q->peer->qp);
	a->ah_attr.dlid = q->peer->side->dev->lid;	/* the other end's: a legal RTR names a real peer */
	if (q->global) {
		a->ah_attr.is_global = 1;
		a->ah_attr.grh.dgid = q->peer->side->dev->gid[0];
		a->ah_attr.grh.sgid_index = 0;
		a->ah_attr.grh.hop_limit = T_HOP_LIMIT;
	}
}

/* The attributes a move to `to` requires from the state before it in RESET, INIT, RTR, RTS. */
static int natural(enum ibv_qp_state to, int rc)
{
	switch (to) {
	case IBV_QPS_INIT:
		return M_INIT;
	case IBV_QPS_RTR:
		return rc ? M_RTR_RC : M_RTR_UC;
	case IBV_QPS_RTS:
		return rc ? M_RTS_RC : M_RTS_UC;
	default:
		return 0;
	}
}

/* The attributes a legal move requires: those three moves require some, every other none. */
static int required(enum ibv_qp_state from, enum ibv_qp_state to, int rc)
{
	if ((from == IBV_QPS_RESET && to == IBV_QPS_INIT) || (from == IBV_QPS_INIT && to == IBV_QPS_RTR) ||
	    (from == IBV_QPS_RTR && to == IBV_QPS_RTS))
		return natural(to, rc);
	return 0;
}

/* A legal move with exactly its required attributes and `extra`: it must be taken, and the state and the
 * access flags on record must say so. */
static void legal(struct tqp *q, enum ibv_qp_state to, int extra)
{
	enum ibv_qp_state from = q->qp->state;
	int mask = IBV_QP_STATE | required(from, to, q->type == IBV_QPT_RC) | extra;
	struct ibv_qp_init_attr init;
	struct ibv_qp_attr a, got;
	char mtext[200];
	int rc;

	fill_attr(&a, to, q);
	rc = ibv_modify_qp(q->qp, &a, mask);
	judge(rc == 0, 0, __FILE__, __LINE__, "%s QP %#x on %s: %s to %s with %s: %s, wanted 0", type_name(q->type),
	      q->qp->qp_num, q->side->dev->name, state_name(from), state_name(to),
	      mask_text(mask, mtext, sizeof(mtext)), err_name(rc));
	if (mask & IBV_QP_ACCESS_FLAGS)
		q->access = q->want;
	CHECK_EQ(q->qp->state, to);
	memset(&got, 0xa5, sizeof(got));
	CHECK_RC(ibv_query_qp(q->qp, &got, M_QUERY, &init));
	CHECK_EQ(got.qp_state, to);
	CHECK_EQ(got.qp_access_flags, q->access);
}

/* After a sequence that reached RTS: ibv_query_qp() gives back what was set, and the creation attributes. */
static void check_query(const struct tqp *q)
{
	const struct tqp *p = q->peer;
	struct ibv_qp_init_attr in;
	struct ibv_qp_attr at;

	memset(&at, 0xa5, sizeof(at));
	memset(&in, 0xa5, sizeof(in));
	CHECK_RC(ibv_query_qp(q->qp, &at, M_QUERY, &in));
	CHECK_EQ(at.qp_state, IBV_QPS_RTS);
	CHECK_EQ(at.dest_qp_num, p->qp->qp_num);
	CHECK_EQ(at.rq_psn, psn_of(p->qp));
	CHECK_EQ(at.sq_psn, psn_of(q->qp));
	CHECK_EQ(at.path_mtu, T_MTU);
	CHECK_EQ(at.port_num, 1);
	CHECK_EQ(at.pkey_index, 0);
	CHECK_EQ(at.qp_access_flags, q->access);
	CHECK_EQ(at.ah_attr.dlid, p->side->dev->lid);
	CHECK_EQ(at.ah_attr.port_num, 1);
	CHECK_EQ(at.ah_attr.is_global, q->global);
	if (q->global) {
		CHECK_EQ(at.ah_attr.grh.sgid_index, 0);
		CHECK(!memcmp(&at.ah_attr.grh.dgid, &p->side->dev->gid[0], sizeof(at.ah_attr.grh.dgid)));
	}
	if (q->type == IBV_QPT_RC) {
		CHECK_EQ(at.timeout, T_TIMEOUT);
		CHECK_EQ(at.retry_cnt, T_RETRY);
		CHECK_EQ(at.rnr_retry, T_RNR_RETRY);
		CHECK_EQ(at.max_rd_atomic, T_RD_ATOMIC);
		CHECK_EQ(at.max_dest_rd_atomic, T_RD_ATOMIC);
		CHECK_EQ(at.min_rnr_timer, T_RNR_TIMER);
	}
	CHECK_EQ(in.qp_type, q->type);
	CHECK(in.qp_context == q);
	CHECK(in.send_cq == q->side->cq && in.recv_cq == q->side->cq);
	CHECK(in.srq == NULL);
	CHECK_EQ(in.sq_sig_all, q->sig_all);
	CHECK_EQ(in.cap.max_send_wr, q->cap.max_send_wr);
	CHECK_EQ(in.cap.max_recv_wr, q->cap.max_recv_wr);
	CHECK_EQ(in.cap.max_send_sge, q->cap.max_send_sge);
	CHECK_EQ(in.cap.max_recv_sge, q->cap.max_recv_sge);
	CHECK_EQ(in.cap.max_inline_data, q->cap.max_inline_data);
	CHECK_EQ(at.cap.max_send_wr, q->cap.max_send_wr);
	CHECK_EQ(at.cap.max_recv_wr, q->cap.max_recv_wr);
	CHECK_EQ(at.cap.max_inline_data, q->cap.max_inline_data);
	OK("%s QP %#x on %s, ibv_query_qp at RTS: destination QP %#x, PSNs %#x (receive) and %#x (send), MTU %d, "
	   "LID %u%s, port 1, access %#x%s; created %s with %u/%u WRs, %u/%u SGEs, %u inline bytes, sq_sig_all %d",
	   type_name(q->type), q->qp->qp_num, q->side->dev->name, at.dest_qp_num, at.rq_psn, at.sq_psn,
	   mtu_bytes(at.path_mtu), at.ah_attr.dlid, q->global ? " with a GRH from GID 0" : "",
	   at.qp_access_flags, q->type == IBV_QPT_RC ? ", RC timers and counts as set" : "", type_name(in.qp_type),
	   in.cap.max_send_wr, in.cap.max_recv_wr, in.cap.max_send_sge, in.cap.max_recv_sge,
	   in.cap.max_inline_data, in.sq_sig_all);
}

/* The attribute that differs between two answers of ibv_query_qp(), or NULL. */
static const char *attrs_changed(const struct ibv_qp_attr *x, const struct ibv_qp_attr *y)
{
#define SAME(f)                    \
	do {                       \
		if (x->f != y->f)  \
			return #f; \
	} while (0)
	SAME(qp_state);
	SAME(port_num);
	SAME(pkey_index);
	SAME(qp_access_flags);
	SAME(path_mtu);
	SAME(dest_qp_num);
	SAME(rq_psn);
	SAME(sq_psn);
	SAME(timeout);
	SAME(retry_cnt);
	SAME(rnr_retry);
	SAME(max_rd_atomic);
	SAME(max_dest_rd_atomic);
	SAME(min_rnr_timer);
	SAME(ah_attr.dlid);
	SAME(ah_attr.port_num);
	SAME(ah_attr.is_global);
	SAME(ah_attr.grh.sgid_index);
#undef SAME
	if (memcmp(&x->ah_attr.grh.dgid, &y->ah_attr.grh.dgid, sizeof(x->ah_attr.grh.dgid)))
		return "ah_attr.grh.dgid";
	return NULL;
}

/* ---- 4. transitions ------------------------------------------------------------------------------------ */

/* How a refused move is made: the target's own attributes (those it requires from the state before it);
 * the required attributes with each one left out in turn; the required ones and one the move does not
 * allow; the required ones with one value wrong. */
enum { R_MOVE, R_MISSING, R_EXTRA, R_VALUE };

/* The wrong values; and one that is not wrong but refused all the same (V_ALT_PATH). */
enum { V_NONE, V_PORT2, V_AV_PORT2, V_SGID_EMPTY, V_SGID_BEYOND, V_CUR_WRONG, V_ALT_PATH };

#define T_UC	1
#define T_RC	2
#define T_BOTH	(T_UC | T_RC)

struct refusal {
	enum ibv_qp_state from, to;
	int kind;
	int attr;		/* R_EXTRA: the attribute added */
	int value;		/* R_VALUE: the value made wrong */
	int types;
	int want;		/* the error */
	int soft;
	const char *what;
};

#define RF(f, t, k, at, v, ty, e, s)                                                                        \
	{ .from = IBV_QPS_##f, .to = IBV_QPS_##t, .kind = (k), .attr = (at), .value = (v), .types = (ty),   \
	  .want = (e), .soft = (s), .what = #f " to " #t }

static const struct refusal refusals[] = {
	/* from RESET */
	RF(RESET, RTR, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RESET, RTS, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	/* soft: no such move in the kernel's table (qp_state_table, drivers/infiniband/core/verbs.c) */
	RF(RESET, ERR, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 1),
	RF(RESET, INIT, R_MISSING, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RESET, INIT, R_EXTRA, IBV_QP_PATH_MTU, V_NONE, T_BOTH, EINVAL, 0),
	RF(RESET, INIT, R_EXTRA, IBV_QP_CUR_STATE, V_NONE, T_BOTH, EINVAL, 0),
	RF(RESET, INIT, R_VALUE, 0, V_PORT2, T_BOTH, EINVAL, 0),
	RF(RESET, RESET, R_EXTRA, IBV_QP_PORT, V_NONE, T_BOTH, EINVAL, 0),
	/* from INIT */
	RF(INIT, RTS, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(INIT, RTR, R_MISSING, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(INIT, RTR, R_EXTRA, IBV_QP_SQ_PSN, V_NONE, T_BOTH, EINVAL, 0),
	RF(INIT, RTR, R_EXTRA, IBV_QP_MAX_DEST_RD_ATOMIC, V_NONE, T_UC, EINVAL, 0),
	RF(INIT, RTR, R_EXTRA, IBV_QP_MIN_RNR_TIMER, V_NONE, T_UC, EINVAL, 0),
	RF(INIT, RTR, R_EXTRA, IBV_QP_CUR_STATE, V_NONE, T_BOTH, EINVAL, 0),
	RF(INIT, INIT, R_EXTRA, IBV_QP_DEST_QPN, V_NONE, T_BOTH, EINVAL, 0),
	RF(INIT, INIT, R_VALUE, 0, V_PORT2, T_BOTH, EINVAL, 0),
	RF(INIT, RTR, R_VALUE, 0, V_AV_PORT2, T_BOTH, EINVAL, 0),
	/* soft: an empty entry is ENODATA in rdma_get_gid_attr() (drivers/infiniband/core/cache.c) */
	RF(INIT, RTR, R_VALUE, 0, V_SGID_EMPTY, T_BOTH, ENODATA, 1),
	RF(INIT, RTR, R_VALUE, 0, V_SGID_BEYOND, T_BOTH, EINVAL, 0),
	/* soft: the kernel's core takes an alternate path only between InfiniBand ports (_ib_modify_qp,
	 * drivers/infiniband/core/verbs.c) */
	RF(INIT, RTR, R_VALUE, 0, V_ALT_PATH, T_BOTH, EINVAL, 1),
	RF(INIT, ERR, R_EXTRA, IBV_QP_PORT, V_NONE, T_BOTH, EINVAL, 0),
	/* from RTR */
	RF(RTR, INIT, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTR, RTR, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTR, RTS, R_MISSING, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTR, RTS, R_EXTRA, IBV_QP_PATH_MTU, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTR, RTS, R_EXTRA, IBV_QP_TIMEOUT, V_NONE, T_UC, EINVAL, 0),
	RF(RTR, RTS, R_EXTRA, IBV_QP_MIN_RNR_TIMER, V_NONE, T_UC, EINVAL, 0),
	RF(RTR, RTS, R_VALUE, 0, V_CUR_WRONG, T_BOTH, EINVAL, 0),
	RF(RTR, RESET, R_EXTRA, IBV_QP_RQ_PSN, V_NONE, T_BOTH, EINVAL, 0),
	/* from RTS */
	RF(RTS, RTR, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTS, INIT, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTS, RTS, R_EXTRA, IBV_QP_DEST_QPN, V_NONE, T_BOTH, EINVAL, 0),
	RF(RTS, RTS, R_EXTRA, IBV_QP_MIN_RNR_TIMER, V_NONE, T_UC, EINVAL, 0),
	RF(RTS, RTS, R_VALUE, 0, V_CUR_WRONG, T_BOTH, EINVAL, 0),
	RF(RTS, RTS, R_VALUE, 0, V_ALT_PATH, T_BOTH, EINVAL, 1),	/* soft: as from INIT */
	RF(RTS, ERR, R_EXTRA, IBV_QP_SQ_PSN, V_NONE, T_BOTH, EINVAL, 0),
	/* from ERR */
	RF(ERR, INIT, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(ERR, RTS, R_MOVE, 0, V_NONE, T_BOTH, EINVAL, 0),
	RF(ERR, RESET, R_EXTRA, IBV_QP_PORT, V_NONE, T_BOTH, EINVAL, 0),
};

/* Paths of legal moves, each move with exactly the attributes it requires; the first state is the one a
 * queue pair is created in. */
#define PATH_END -1
static const int paths[][12] = {
	{ IBV_QPS_RESET, IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_INIT, IBV_QPS_RTR, IBV_QPS_RTS, IBV_QPS_RTS,
	  IBV_QPS_ERR, IBV_QPS_ERR, IBV_QPS_RESET, PATH_END },
	{ IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_RESET, PATH_END },
	{ IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_ERR, IBV_QPS_RESET, PATH_END },
	{ IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_RTR, IBV_QPS_RESET, PATH_END },
	{ IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_RTR, IBV_QPS_ERR, IBV_QPS_RESET, PATH_END },
	{ IBV_QPS_RESET, IBV_QPS_INIT, IBV_QPS_RTR, IBV_QPS_RTS, IBV_QPS_RESET, PATH_END },
};

/* Makes the value of a R_VALUE refusal wrong; returns the attribute that carries it. */
static int set_value(struct ibv_qp_attr *a, int value, const struct tqp *q)
{
	switch (value) {
	case V_PORT2:
		a->port_num = 2;
		return IBV_QP_PORT;
	case V_AV_PORT2:
		a->ah_attr.port_num = 2;
		return IBV_QP_AV;
	case V_SGID_EMPTY:
	case V_SGID_BEYOND:
		a->ah_attr.is_global = 1;
		a->ah_attr.grh.dgid = q->peer->side->dev->gid[0];
		a->ah_attr.grh.sgid_index = value == V_SGID_EMPTY ? 3 : 9;
		a->ah_attr.grh.hop_limit = T_HOP_LIMIT;
		return IBV_QP_AV;
	case V_CUR_WRONG:
		a->cur_qp_state = q->qp->state == IBV_QPS_RTS ? IBV_QPS_RTR : IBV_QPS_RTS;
		return IBV_QP_CUR_STATE;
	case V_ALT_PATH:
		/* nothing wrong in it: port 1, P_Key index 0, the primary address again */
		a->alt_ah_attr = a->ah_attr;
		a->alt_pkey_index = 0;
		a->alt_port_num = 1;
		a->alt_timeout = T_TIMEOUT;
		return IBV_QP_ALT_PATH;
	default:
		return 0;
	}
}

static const char *value_text(int value)
{
	switch (value) {
	case V_PORT2:
		return "port 2";
	case V_AV_PORT2:
		return "an address on port 2";
	case V_SGID_EMPTY:
		return "source GID index 3, an empty entry";
	case V_SGID_BEYOND:
		return "source GID index 9, beyond the table";
	case V_CUR_WRONG:
		return "a wrong current state";
	case V_ALT_PATH:
		return "a good alternate path";
	default:
		return "?";
	}
}

/* One refused move on q: the error wanted, and neither the state (the library's copy and the provider's
 * record) nor any attribute changed. */
static void refuse_one(struct tqp *q, const struct refusal *r, int mask, const char *label)
{
	enum ibv_qp_state from = q->qp->state;
	struct ibv_qp_attr a, before, after;
	struct ibv_qp_init_attr init;
	const char *changed;
	char mtext[200];
	int rc, held;

	CHECK_RC(ibv_query_qp(q->qp, &before, M_QUERY, &init));
	fill_attr(&a, r->to, q);
	if (r->kind == R_VALUE)
		mask |= set_value(&a, r->value, q);
	mask_text(mask, mtext, sizeof(mtext));
	rc = ibv_modify_qp(q->qp, &a, mask);
	held = judge(rc == r->want, r->soft, __FILE__, __LINE__, "%s QP %#x on %s, %s (attributes %s): %s, wanted %s",
		     type_name(q->type), q->qp->qp_num, q->side->dev->name, label, mtext, err_name(rc),
		     err_name(r->want));
	if (!rc) {
		/* taken: a queue pair that was in RESET is brought back there, any other ends the test */
		judge(from == IBV_QPS_RESET, 0, __FILE__, __LINE__, "%s was taken from %s: the test cannot go on",
		      label, state_name(from));
		fill_attr(&a, IBV_QPS_RESET, q);
		CHECK_RC(ibv_modify_qp(q->qp, &a, IBV_QP_STATE));
		CHECK_EQ(q->qp->state, IBV_QPS_RESET);
		return;
	}
	held &= judge(q->qp->state == from, r->soft, __FILE__, __LINE__, "%s QP %#x, %s: refused, and the state is %s",
		      type_name(q->type), q->qp->qp_num, label, state_name(q->qp->state));
	CHECK_RC(ibv_query_qp(q->qp, &after, M_QUERY, &init));
	changed = attrs_changed(&before, &after);
	held &= judge(!changed, r->soft, __FILE__, __LINE__, "%s QP %#x, %s: refused, and %s changed",
		      type_name(q->type), q->qp->qp_num, label, changed ? changed : "");
	if (held)
		OK("%s %s: refused with %s; %s and every attribute kept", type_name(q->type), label, err_name(rc),
		   state_name(from));
}

/* Every refusal of the table that starts from q's state. */
static void refuse_all(struct tqp *q)
{
	enum ibv_qp_state from = q->qp->state;
	int rc = q->type == IBV_QPT_RC;
	char label[200];

	for (size_t i = 0; i < N_OF(refusals); i++) {
		const struct refusal *r = &refusals[i];
		int req = required(from, r->to, rc);

		if (r->from != from || !(r->types & (rc ? T_RC : T_UC)))
			continue;
		switch (r->kind) {
		case R_MOVE:
			refuse_one(q, r, IBV_QP_STATE | natural(r->to, rc), r->what);
			break;
		case R_MISSING:
			for (size_t k = 0; k < N_OF(attr_names); k++) {
				if (!(req & attr_names[k].bit))
					continue;
				snprintf(label, sizeof(label), "%s without %s", r->what, attr_names[k].name);
				refuse_one(q, r, IBV_QP_STATE | (req & ~attr_names[k].bit), label);
			}
			break;
		case R_EXTRA:
			snprintf(label, sizeof(label), "%s with %s", r->what, attr_name(r->attr));
			refuse_one(q, r, IBV_QP_STATE | req | r->attr, label);
			break;
		case R_VALUE:
			snprintf(label, sizeof(label), "%s with %s", r->what, value_text(r->value));
			refuse_one(q, r, IBV_QP_STATE | req, label);
			break;
		}
	}
}

/*
 * A pair, a on rdmany0 and b on rdmany1, walked RESET, INIT, RTR, RTS, ERR; at each state every refusal of
 * the table is tried on a, then the next legal move is made, on a with the attributes it may take besides
 * those it requires. a's address carries a GRH, b's is a LID only. The first RTR of the run gives the two
 * contexts their peer.
 */
static void walk(struct side *s, enum ibv_qp_type type)
{
	int rc = type == IBV_QPT_RC;
	struct tqp a, b;

	tqp_create(&a, &s[0], type, 1);
	tqp_create(&b, &s[1], type, 0);
	a.peer = &b;
	b.peer = &a;
	a.global = 1;

	refuse_all(&a);
	legal(&a, IBV_QPS_INIT, 0);
	legal(&b, IBV_QPS_INIT, 0);
	refuse_all(&a);
	a.want = 0;
	legal(&a, IBV_QPS_INIT, M_INIT);
	OK("%s INIT to INIT with PKEY_INDEX, PORT and ACCESS_FLAGS: taken, access flags now %#x", type_name(type),
	   a.access);
	legal(&a, IBV_QPS_RTR, 0);
	legal(&b, IBV_QPS_RTR, 0);
	refuse_all(&a);
	legal(&a, IBV_QPS_RTS, IBV_QP_CUR_STATE);
	legal(&b, IBV_QPS_RTS, 0);
	OK("%s RTR to RTS with CUR_STATE naming RTR: taken", type_name(type));
	refuse_all(&a);
	a.want = T_ACCESS;
	legal(&a, IBV_QPS_RTS, IBV_QP_CUR_STATE | IBV_QP_ACCESS_FLAGS | (rc ? IBV_QP_MIN_RNR_TIMER : 0));
	OK("%s RTS to RTS with CUR_STATE naming RTS, ACCESS_FLAGS%s: taken, access flags now %#x", type_name(type),
	   rc ? ", MIN_RNR_TIMER" : "", a.access);
	check_query(&a);
	check_query(&b);
	legal(&a, IBV_QPS_ERR, 0);
	refuse_all(&a);
	legal(&a, IBV_QPS_RESET, 0);
	legal(&b, IBV_QPS_RESET, 0);
	tqp_destroy(&a);
	tqp_destroy(&b);
}

/* One path of legal moves, made by a pair in step, a on rdmany0 toward b on rdmany1 and b toward a. */
static void run_path(struct side *s, enum ibv_qp_type type, const int *path)
{
	struct tqp a, b;
	char trail[200];
	size_t at;
	int queried = 0;

	tqp_create(&a, &s[0], type, 0);
	tqp_create(&b, &s[1], type, 1);
	a.peer = &b;
	b.peer = &a;
	at = (size_t)snprintf(trail, sizeof(trail), "%s", state_name(path[0]));
	for (int k = 1; path[k] != PATH_END; k++) {
		legal(&a, path[k], 0);
		legal(&b, path[k], 0);
		if (path[k] == IBV_QPS_RTS && !queried) {
			check_query(&a);
			check_query(&b);
			queried = 1;
		}
		if (at < sizeof(trail))
			at += (size_t)snprintf(trail + at, sizeof(trail) - at, " > %s", state_name(path[k]));
	}
	OK("%s %s: every move taken with exactly its required attributes (QPs %#x on %s, %#x on %s)",
	   type_name(type), trail, a.qp->qp_num, s[0].dev->name, b.qp->qp_num, s[1].dev->name);
	tqp_destroy(&a);
	tqp_destroy(&b);
}

static void section_transitions(struct side *s, enum ibv_qp_type type)
{
	printf("# 4. transitions, %s\n", type_name(type));
	walk(s, type);
	for (size_t i = 0; i < N_OF(paths); i++)
		run_path(s, type, paths[i]);
}

/* ---- 5. one message each way ----------------------------------------------------------------------- */

static uint32_t xorshift(uint32_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 17;
	*x ^= *x << 5;
	return *x;
}

static void pattern_fill(unsigned char *p, size_t len, unsigned int seq)
{
	uint32_t x = 0x9e3779b9u ^ (seq * 0x85ebca6bu);

	for (size_t i = 0; i < len; i++)
		p[i] = (unsigned char)(xorshift(&x) >> 24);
}

/* The first byte that is not the pattern's, plus one; 0 when all are. */
static size_t pattern_bad(const unsigned char *p, size_t len, unsigned int seq)
{
	uint32_t x = 0x9e3779b9u ^ (seq * 0x85ebca6bu);

	for (size_t i = 0; i < len; i++)
		if (p[i] != (unsigned char)(xorshift(&x) >> 24))
			return i + 1;
	return 0;
}

/* One completion on each queue, polled in turn (a reliable send completes when its peer has taken the
 * message, which the peer's progress may need), within WAIT_MS. */
static void wait_both(struct ibv_cq *scq, struct ibv_wc *swc, struct ibv_cq *rcq, struct ibv_wc *rwc)
{
	int64_t end = now_ms() + WAIT_MS;
	int got_s = 0, got_r = 0, n;

	while (!(got_s && got_r)) {
		if (!got_s) {
			n = ibv_poll_cq(scq, 1, swc);
			CHECK(n >= 0);
			got_s = n;
		}
		if (!got_r) {
			n = ibv_poll_cq(rcq, 1, rwc);
			CHECK(n >= 0);
			got_r = n;
		}
		if (now_ms() > end)
			break;
	}
	judge(got_s && got_r, 0, __FILE__, __LINE__, "completions within %d ms: send %d, receive %d", WAIT_MS, got_s,
	      got_r);
}

static void one_message(struct tqp *s, struct tqp *r, unsigned int seq)
{
	unsigned char *src = s->side->buf, *dst = r->side->buf + MSG;
	struct ibv_sge ssge = { .addr = (uintptr_t)src, .length = MSG, .lkey = s->side->mr->lkey };
	struct ibv_sge rsge = { .addr = (uintptr_t)dst, .length = MSG, .lkey = r->side->mr->lkey };
	struct ibv_send_wr swr = {
		.wr_id = 1000 + seq,
		.sg_list = &ssge,
		.num_sge = 1,
		.opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED,
	};
	struct ibv_recv_wr rwr = { .wr_id = 2000 + seq, .sg_list = &rsge, .num_sge = 1 };
	struct ibv_send_wr *sbad = NULL;
	struct ibv_recv_wr *rbad = NULL;
	struct ibv_wc swc, rwc;
	size_t bad;

	pattern_fill(src, MSG, seq);
	memset(dst, POISON, MSG);
	dst[MSG] = GUARD;
	CHECK_RC(ibv_post_recv(r->qp, &rwr, &rbad));
	CHECK_RC(ibv_post_send(s->qp, &swr, &sbad));
	wait_both(s->side->cq, &swc, r->side->cq, &rwc);
	judge(swc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "send completion: %s",
	      ibv_wc_status_str(swc.status));
	CHECK_EQ(swc.opcode, IBV_WC_SEND);
	CHECK_EQ(swc.wr_id, 1000 + seq);
	CHECK_EQ(swc.qp_num, s->qp->qp_num);
	judge(rwc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "receive completion: %s",
	      ibv_wc_status_str(rwc.status));
	CHECK_EQ(rwc.opcode, IBV_WC_RECV);
	CHECK_EQ(rwc.wr_id, 2000 + seq);
	CHECK_EQ(rwc.byte_len, MSG);
	CHECK_EQ(rwc.qp_num, r->qp->qp_num);
	bad = pattern_bad(dst, MSG, seq);
	judge(!bad, 0, __FILE__, __LINE__, "received byte %zu is not the pattern's", bad ? bad - 1 : 0);
	CHECK_EQ(dst[MSG], GUARD);
}

/*
 * One completion event. A queue on a completion channel takes the completions of a reliable queue pair on
 * rdmany1; it is armed, one message comes from rdmany0, the channel's descriptor becomes readable within
 * WAIT_MS, the event names the queue and its context, and once it is acknowledged the receive is polled. The
 * receiving queue is not polled before its event: only the provider's helper thread can have taken the
 * message into it. The sending queue has no channel, so only a poll moves its send on: its completion is
 * polled first, and being reliable it comes only once the peer's queue pair has taken the message.
 */
static void event_message(struct side *s)
{
	struct side ev = s[1];	/* rdmany1's context, domain and buffer, with a queue on a channel */
	unsigned char *src = s[0].buf, *dst = ev.buf + MSG;
	struct ibv_sge ssge = { .addr = (uintptr_t)src, .length = MSG, .lkey = s[0].mr->lkey };
	struct ibv_sge rsge = { .addr = (uintptr_t)dst, .length = MSG, .lkey = ev.mr->lkey };
	struct ibv_send_wr swr = {
		.wr_id = 3001,
		.sg_list = &ssge,
		.num_sge = 1,
		.opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED,
	};
	struct ibv_recv_wr rwr = { .wr_id = 3002, .sg_list = &rsge, .num_sge = 1 };
	struct ibv_send_wr *sbad = NULL;
	struct ibv_recv_wr *rbad = NULL;
	struct ibv_comp_channel *ch;
	struct ibv_cq *got = NULL;
	void *got_ctx = NULL;
	struct ibv_wc swc, rwc;
	struct tqp a, b;
	int64_t posted, ready;
	size_t bad;
	int tag = 0;

	ch = ibv_create_comp_channel(ev.ctx);
	CHECK(ch);
	ev.cq = ibv_create_cq(ev.ctx, 16, &tag, ch, 0);
	CHECK(ev.cq);
	tqp_create(&a, &s[0], IBV_QPT_RC, 0);
	tqp_create(&b, &ev, IBV_QPT_RC, 0);
	a.peer = &b;
	b.peer = &a;
	legal(&a, IBV_QPS_INIT, 0);
	legal(&b, IBV_QPS_INIT, 0);
	legal(&a, IBV_QPS_RTR, 0);
	legal(&b, IBV_QPS_RTR, 0);
	legal(&a, IBV_QPS_RTS, 0);
	legal(&b, IBV_QPS_RTS, 0);

	pattern_fill(src, MSG, 5);
	memset(dst, POISON, MSG);
	dst[MSG] = GUARD;
	CHECK_RC(ibv_req_notify_cq(ev.cq, 0));
	CHECK_RC(ibv_post_recv(b.qp, &rwr, &rbad));
	CHECK_RC(ibv_post_send(a.qp, &swr, &sbad));
	posted = now_ms();
	judge(wait_wc(s[0].cq, &swc) == 1, 0, __FILE__, __LINE__, "the send's completion within %d ms", WAIT_MS);
	judge(swc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "send completion: %s",
	      ibv_wc_status_str(swc.status));
	CHECK_EQ(swc.wr_id, 3001);
	judge(fd_readable(ch->fd, WAIT_MS) == 1, 0, __FILE__, __LINE__,
	      "the channel's descriptor readable within %d ms of the send's completion", WAIT_MS);
	ready = now_ms();
	CHECK(ibv_get_cq_event(ch, &got, &got_ctx) == 0);
	CHECK(got == ev.cq && got_ctx == &tag);
	ibv_ack_cq_events(got, 1);
	judge(wait_wc(ev.cq, &rwc) == 1, 0, __FILE__, __LINE__, "the receive's completion after its event");
	judge(rwc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "receive completion: %s",
	      ibv_wc_status_str(rwc.status));
	CHECK_EQ(rwc.opcode, IBV_WC_RECV);
	CHECK_EQ(rwc.wr_id, 3002);
	CHECK_EQ(rwc.byte_len, MSG);
	CHECK_EQ(rwc.qp_num, b.qp->qp_num);
	bad = pattern_bad(dst, MSG, 5);
	judge(!bad, 0, __FILE__, __LINE__, "received byte %zu is not the pattern's", bad ? bad - 1 : 0);
	CHECK_EQ(dst[MSG], GUARD);
	OK("RC into a queue on a completion channel, armed: %d bytes from %s to %s; the channel readable %lld ms "
	   "after the send was posted, its event names the queue, acknowledged; the receive then polled, every byte "
	   "checked (QPs %#x, %#x)", MSG, s[0].dev->name, ev.dev->name, (long long)(ready - posted), a.qp->qp_num,
	   b.qp->qp_num);
	tqp_destroy(&a);
	tqp_destroy(&b);
	CHECK_RC(ibv_destroy_cq(ev.cq));
	CHECK_RC(ibv_destroy_comp_channel(ch));
}

static void section_messages(struct side *s)
{
	static const enum ibv_qp_type types[] = { IBV_QPT_UC, IBV_QPT_RC };
	struct ibv_wc wc;

	printf("# 5. one message each way\n");
	for (int i = 0; i < DEVS; i++)
		CHECK_EQ(ibv_poll_cq(s[i].cq, 1, &wc), 0);
	for (size_t t = 0; t < N_OF(types); t++) {
		struct tqp a, b;

		tqp_create(&a, &s[0], types[t], 0);
		tqp_create(&b, &s[1], types[t], 0);
		a.peer = &b;
		b.peer = &a;
		legal(&a, IBV_QPS_INIT, 0);
		legal(&b, IBV_QPS_INIT, 0);
		legal(&a, IBV_QPS_RTR, 0);
		legal(&b, IBV_QPS_RTR, 0);
		legal(&a, IBV_QPS_RTS, 0);
		legal(&b, IBV_QPS_RTS, 0);
		one_message(&a, &b, (unsigned int)(2 * t + 1));
		one_message(&b, &a, (unsigned int)(2 * t + 2));
		for (int i = 0; i < DEVS; i++)
			CHECK_EQ(ibv_poll_cq(s[i].cq, 1, &wc), 0);
		OK("%s: %d bytes from %s to %s and %d back, every byte and the guard after them checked (QPs %#x, %#x)",
		   type_name(types[t]), MSG, s[0].dev->name, s[1].dev->name, MSG, a.qp->qp_num, b.qp->qp_num);
		tqp_destroy(&a);
		tqp_destroy(&b);
	}
	event_message(s);
}

/* ---- 6. a receive posted on a queue pair in RESET -------------------------------------------------- */

/*
 * The rule (soft, so that it reports whatever came before): a receive posted on a queue pair in RESET is
 * refused with EINVAL; from INIT on it is taken. Tried on a context that was never given a peer, where the
 * queue pair is the provider's alone, and on one that has its peer, where it has its twin in the engine
 * from its creation.
 */
static void reset_recv(struct side *s, const char *where)
{
	struct ibv_sge sge = { .addr = (uintptr_t)(s->buf + MSG), .length = MSG, .lkey = s->mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = 77, .sg_list = &sge, .num_sge = 1 };
	struct ibv_recv_wr *bad = NULL;
	struct tqp q;
	int rc;

	tqp_create(&q, s, IBV_QPT_UC, 0);
	rc = ibv_post_recv(q.qp, &wr, &bad);
	if (judge(rc == EINVAL, 1, __FILE__, __LINE__,
		  "section 6, RULE NOT MET: a receive posted on a queue pair in RESET must be refused with EINVAL; "
		  "%s, QP %#x: ibv_post_recv() returned %s", where, q.qp->qp_num, err_name(rc)))
		OK("%s: a receive posted on QP %#x in RESET is refused with EINVAL", where, q.qp->qp_num);
	legal(&q, IBV_QPS_INIT, 0);
	bad = NULL;
	CHECK_RC(ibv_post_recv(q.qp, &wr, &bad));
	OK("%s: in INIT the same receive is taken", where);
	tqp_destroy(&q);
}

/* ---- 7. completion events: counted, dropped at a destruction, waited for -------------------------------- */

/*
 * On rdmany0's first context, never given a peer, a queue pair moved to the error state has its receives
 * flushed by the glue, which raises the event of an armed queue from the application's own ibv_modify_qp or
 * ibv_post_recv (rdmany_glue_raise): every event of this section is on its channel when the call returns, with
 * no helper thread and no wait.
 */

/* A move with the attributes RESET to INIT requires, and none for any other. */
static void move_qp(struct ibv_qp *qp, enum ibv_qp_state to)
{
	struct ibv_qp_attr a;
	int mask = IBV_QP_STATE;

	memset(&a, 0, sizeof(a));
	a.qp_state = to;
	if (qp->state == IBV_QPS_RESET && to == IBV_QPS_INIT) {
		a.port_num = 1;
		mask |= M_INIT;
	}
	CHECK_RC(ibv_modify_qp(qp, &a, mask));
	CHECK_EQ(qp->state, to);
}

static void post_one_recv(struct ibv_qp *qp, struct ibv_mr *mr, uint64_t wr_id)
{
	struct ibv_sge sge = { .addr = (uintptr_t)mr->addr, .length = 64, .lkey = mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = wr_id, .sg_list = &sge, .num_sge = 1 };
	struct ibv_recv_wr *bad = NULL;

	CHECK_RC(ibv_post_recv(qp, &wr, &bad));
}

/* The next completion of cq: that queue pair's receive wr_id, flushed. */
static void expect_flush(struct ibv_cq *cq, const struct ibv_qp *qp, uint64_t wr_id)
{
	struct ibv_wc wc;

	memset(&wc, 0xa5, sizeof(wc));
	CHECK_EQ(ibv_poll_cq(cq, 1, &wc), 1);
	judge(wc.status == IBV_WC_WR_FLUSH_ERR, 0, __FILE__, __LINE__, "receive %llu: status %s, wanted a flush",
	      (unsigned long long)wr_id, ibv_wc_status_str(wc.status));
	CHECK_EQ(wc.opcode, IBV_WC_RECV);
	CHECK_EQ(wc.wr_id, wr_id);
	CHECK_EQ(wc.qp_num, qp->qp_num);
}

/* The next event on ch, there already: it names cq and carries ctx; acknowledged. */
static void expect_event(struct ibv_comp_channel *ch, struct ibv_cq *cq, void *ctx)
{
	struct ibv_cq *got = NULL;
	void *got_ctx = NULL;
	int rc;

	judge(fd_readable(ch->fd, 0) == 1, 0, __FILE__, __LINE__, "no event on the channel");
	rc = ibv_get_cq_event(ch, &got, &got_ctx);
	judge(rc == 0 && got == cq && got_ctx == ctx, 0, __FILE__, __LINE__,
	      "ibv_get_cq_event: %d, queue %p and context %p, wanted 0, %p and %p", rc, (void *)got, got_ctx,
	      (void *)cq, ctx);
	ibv_ack_cq_events(got, 1);
}

/* ch, which is non-blocking, holds nothing: not readable, and ibv_get_cq_event() answers EAGAIN. */
static void expect_no_event(struct ibv_comp_channel *ch)
{
	struct ibv_cq *got = NULL;
	void *got_ctx = NULL;
	int rc, e;

	CHECK_EQ(fd_readable(ch->fd, 0), 0);
	errno = 0;
	rc = ibv_get_cq_event(ch, &got, &got_ctx);
	e = errno;
	judge(rc == -1 && e == EAGAIN, 0, __FILE__, __LINE__,
	      "ibv_get_cq_event on an empty non-blocking channel: %d, errno %s, queue %p; wanted -1 and EAGAIN", rc,
	      err_name(e), (void *)got);
}

/* A queue on ch and a UC queue pair on it in INIT with one receive posted: moved to ERR, it gives one flush. */
static struct ibv_qp *flushable_qp(struct ibv_pd *pd, struct ibv_cq *cq, struct ibv_mr *mr, uint64_t wr_id)
{
	struct ibv_qp_cap cap = small_cap;
	struct ibv_qp *qp = make_qp(pd, cq, cq, IBV_QPT_UC, &cap);

	CHECK(qp);
	move_qp(qp, IBV_QPS_INIT);
	post_one_recv(qp, mr, wr_id);
	return qp;
}

/* 7's reading thread: it reads one event, says so, and acknowledges it 200 ms later. */
struct acker {
	struct ibv_comp_channel *ch;
	struct ibv_cq *want;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int read;		/* 1: the event read; -1: not the event wanted. lock */
	int64_t acked_at;	/* now_ms() just before the acknowledgement; 0 before it (atomic) */
};

static void *acker_main(void *arg)
{
	struct timespec pause_ts = { 0, 200 * 1000 * 1000 };
	struct acker *k = arg;
	struct ibv_cq *got = NULL;
	void *got_ctx = NULL;
	int ok;

	ok = !ibv_get_cq_event(k->ch, &got, &got_ctx) && got == k->want;
	pthread_mutex_lock(&k->lock);
	k->read = ok ? 1 : -1;
	pthread_cond_signal(&k->cond);
	pthread_mutex_unlock(&k->lock);
	if (!ok)
		return NULL;
	nanosleep(&pause_ts, NULL);
	__atomic_store_n(&k->acked_at, now_ms(), __ATOMIC_RELEASE);
	ibv_ack_cq_events(got, 1);
	return NULL;
}

static void section_events(void)
{
	struct ibv_context *ctx = g_dev[0].ctx;
	struct ibv_cq *evq, *plain, *gone, *next, *other, *waited;
	struct ibv_qp *q, *qg, *qn, *qo, *qw;
	unsigned char *buf = calloc(1, 64);
	struct ibv_comp_channel *ch;
	struct timespec until;
	struct ibv_mr *mr;
	struct ibv_pd *pd;
	struct ibv_wc wc;
	struct acker k;
	pthread_t thread;
	uintptr_t gone_addr;
	int64_t t0, t1, acked;
	int tag[5] = { 0 }, flags, n;

	printf("# 7. completion events\n");
	CHECK(buf);
	memset(&wc, 0, sizeof(wc));
	pd = ibv_alloc_pd(ctx);
	CHECK(pd);
	mr = ibv_reg_mr(pd, buf, 64, IBV_ACCESS_LOCAL_WRITE);
	CHECK(mr);
	ch = ibv_create_comp_channel(ctx);
	CHECK(ch);
	flags = fcntl(ch->fd, F_GETFL);
	CHECK(flags >= 0 && fcntl(ch->fd, F_SETFL, flags | O_NONBLOCK) == 0);

	/* an armed queue gets a completion, so an event: the flush of a receive posted in INIT, then of one posted
	 * in ERR (the glue's behaviour since it counts events: a queue pair moved to ERR before it had a peer) */
	evq = ibv_create_cq(ctx, 4, &tag[0], ch, 0);
	CHECK(evq);
	q = flushable_qp(pd, evq, mr, 701);
	CHECK_RC(ibv_req_notify_cq(evq, 0));
	expect_no_event(ch);
	CHECK_EQ(ibv_poll_cq(evq, 1, &wc), 0);
	move_qp(q, IBV_QPS_ERR);
	expect_event(ch, evq, &tag[0]);
	expect_flush(evq, q, 701);
	CHECK_EQ(ibv_poll_cq(evq, 1, &wc), 0);
	expect_no_event(ch);
	OK("a queue pair with a receive posted in INIT, moved to ERR before it had a peer: the receive flushed, and "
	   "the armed queue's event on its channel when ibv_modify_qp returned");
	CHECK_RC(ibv_req_notify_cq(evq, 0));
	post_one_recv(q, mr, 702);
	expect_event(ch, evq, &tag[0]);
	expect_flush(evq, q, 702);
	CHECK_EQ(ibv_poll_cq(evq, 1, &wc), 0);
	expect_no_event(ch);
	OK("a receive posted on it in ERR: taken and flushed, the armed queue's event raised by ibv_post_recv");
	CHECK_RC(ibv_destroy_qp(q));
	CHECK_RC(ibv_destroy_cq(evq));

	/* a move from INIT back to RESET forgets the receives posted in INIT: the move to ERR after it flushes
	 * nothing, and a receive posted then is flushed (the glue's behaviour since it counts events) */
	plain = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	CHECK(plain);
	q = flushable_qp(pd, plain, mr, 703);
	move_qp(q, IBV_QPS_RESET);
	move_qp(q, IBV_QPS_INIT);
	move_qp(q, IBV_QPS_ERR);
	n = ibv_poll_cq(plain, 1, &wc);
	judge(n == 0, 0, __FILE__, __LINE__,
	      "a receive posted in INIT before a move to RESET was flushed at the move to ERR (%d, work request %llu)",
	      n, (unsigned long long)(n > 0 ? wc.wr_id : 0));
	post_one_recv(q, mr, 704);
	expect_flush(plain, q, 704);
	CHECK_EQ(ibv_poll_cq(plain, 1, &wc), 0);
	OK("INIT, a receive, RESET, INIT, ERR: nothing flushed (RESET emptied the queue); a receive posted in ERR "
	   "then: flushed");
	CHECK_RC(ibv_destroy_qp(q));
	CHECK_RC(ibv_destroy_cq(plain));

	/* a queue destroyed with its event unread: its record is taken off the channel at the destruction, before
	 * any reader; a queue made just after, which the allocator may give the same address, gets nothing */
	gone = ibv_create_cq(ctx, 4, &tag[1], ch, 0);
	CHECK(gone);
	qg = flushable_qp(pd, gone, mr, 705);
	CHECK_RC(ibv_req_notify_cq(gone, 0));
	move_qp(qg, IBV_QPS_ERR);
	CHECK_EQ(fd_readable(ch->fd, 0), 1);
	gone_addr = (uintptr_t)gone;
	CHECK_RC(ibv_destroy_qp(qg));
	CHECK_RC(ibv_destroy_cq(gone));
	judge(fd_readable(ch->fd, 0) == 0, 0, __FILE__, __LINE__,
	      "the event of a destroyed queue is still on its channel after ibv_destroy_cq() returned");
	next = ibv_create_cq(ctx, 4, &tag[2], ch, 0);
	CHECK(next);
	expect_no_event(ch);
	OK("a queue destroyed with its event unread: the record gone from the channel when ibv_destroy_cq() returned, "
	   "ibv_get_cq_event() EAGAIN; the queue made next (%s) gets no stale event",
	   (uintptr_t)next == gone_addr ? "at the destroyed queue's address" : "at another address");

	/* the same with another queue's event behind it: that one is returned, then nothing */
	other = ibv_create_cq(ctx, 4, &tag[3], ch, 0);
	CHECK(other);
	qn = flushable_qp(pd, next, mr, 706);
	qo = flushable_qp(pd, other, mr, 707);
	CHECK_RC(ibv_req_notify_cq(next, 0));
	move_qp(qn, IBV_QPS_ERR);
	CHECK_RC(ibv_req_notify_cq(other, 0));
	move_qp(qo, IBV_QPS_ERR);
	CHECK_RC(ibv_destroy_qp(qn));
	CHECK_RC(ibv_destroy_cq(next));
	expect_event(ch, other, &tag[3]);
	expect_no_event(ch);
	expect_flush(other, qo, 707);
	OK("two queues' events on one channel, the first queue destroyed before either is read: the second's event "
	   "returned, the first's never");
	CHECK_RC(ibv_destroy_qp(qo));
	CHECK_RC(ibv_destroy_cq(other));

	/* the destruction waits for the acknowledgement of an event read: a thread reads it, and acknowledges it
	 * 200 ms later */
	waited = ibv_create_cq(ctx, 4, &tag[4], ch, 0);
	CHECK(waited);
	qw = flushable_qp(pd, waited, mr, 708);
	CHECK_RC(ibv_req_notify_cq(waited, 0));
	move_qp(qw, IBV_QPS_ERR);
	memset(&k, 0, sizeof(k));
	k.ch = ch;
	k.want = waited;
	CHECK(!pthread_mutex_init(&k.lock, NULL) && !pthread_cond_init(&k.cond, NULL));
	CHECK(!pthread_create(&thread, NULL, acker_main, &k));
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += WAIT_MS / 1000;
	pthread_mutex_lock(&k.lock);
	while (!k.read && !pthread_cond_timedwait(&k.cond, &k.lock, &until))
		;
	pthread_mutex_unlock(&k.lock);
	judge(k.read == 1, 0, __FILE__, __LINE__, "the reading thread: %s",
	      k.read ? "ibv_get_cq_event() did not return the queue's event" : "no event read within the wait");
	expect_flush(waited, qw, 708);
	CHECK_RC(ibv_destroy_qp(qw));
	t0 = now_ms();
	CHECK_RC(ibv_destroy_cq(waited));
	t1 = now_ms();
	acked = __atomic_load_n(&k.acked_at, __ATOMIC_ACQUIRE);
	judge(acked != 0 && acked <= t1, 0, __FILE__, __LINE__,
	      "ibv_destroy_cq() returned before the event it had handed out was acknowledged");
	judge(t1 - t0 >= 150, 0, __FILE__, __LINE__, "ibv_destroy_cq() returned after %lld ms, wanted at least 150",
	      (long long)(t1 - t0));
	CHECK(!pthread_join(thread, NULL));
	OK("a queue whose event a thread read and acknowledged 200 ms later: ibv_destroy_cq() returned after %lld ms, "
	   "once the acknowledgement came", (long long)(t1 - t0));
	pthread_cond_destroy(&k.cond);
	pthread_mutex_destroy(&k.lock);

	CHECK_EQ(ch->refcnt, 0);
	CHECK_RC(ibv_destroy_comp_channel(ch));
	CHECK_RC(ibv_dereg_mr(mr));
	CHECK_RC(ibv_dealloc_pd(pd));
	free(buf);
}

/* ---- 8. datagrams: address handles, a datagram queue pair's moves, one datagram each way ---------------------- */

#define UD_QKEY		0x11111111u
#define UD_QKEY2	0x22222222u
#define UD_QKEY_CTL	0x80010000u	/* bit 31: a controlled QKey (QP1's well-known one) */
#define UD_GRH		40		/* a datagram receive's first bytes: the GRH, or room for one */
#define UD_LEN		1000

static struct ibv_ah *make_ah(struct ibv_pd *pd, uint8_t port, int global, uint8_t sgid, const union ibv_gid *dgid,
			      uint16_t dlid)
{
	struct ibv_ah_attr a;

	memset(&a, 0, sizeof(a));
	a.port_num = port;
	a.dlid = dlid;
	if (global) {
		a.is_global = 1;
		a.grh.sgid_index = sgid;
		a.grh.hop_limit = T_HOP_LIMIT;
		if (dgid)
			a.grh.dgid = *dgid;
	}
	return ibv_create_ah(pd, &a);
}

/* Records, checks and counts of address handles, on rdmany0's first context (never given a peer: nothing of the
 * cable is touched) and, for the count, on rdmany1's. */
static void ud_handles(void)
{
	static const union ibv_gid zero;
	struct dev *d = &g_dev[0], *p = &g_dev[1];
	struct ibv_ah *ah[3], **many, *other;
	struct ibv_pd *pd = ibv_alloc_pd(d->ctx), *pd1 = ibv_alloc_pd(p->ctx);
	int k, made;

	CHECK(pd && pd1);
	judge(d->attr.max_ah == 16384 && p->attr.max_ah == 16384, 0, __FILE__, __LINE__,
	      "max_ah %d and %d, wanted 16384 (rdmany_tb's RDMANY_TB_MAX_AH)", d->attr.max_ah, p->attr.max_ah);
	ah[0] = make_ah(pd, 1, 0, 0, NULL, p->lid);
	ah[1] = make_ah(pd, 1, 1, 0, &p->gid[0], p->lid);
	ah[2] = make_ah(pd, 1, 1, 1, &p->gid[1], p->lid);
	for (k = 0; k < 3; k++) {
		CHECK(ah[k]);
		CHECK(ah[k]->pd == pd && ah[k]->context == d->ctx);
	}
	judge(ah[0]->handle != ah[1]->handle && ah[1]->handle != ah[2]->handle && ah[0]->handle != ah[2]->handle, 0,
	      __FILE__, __LINE__, "address handles share a handle: %u %u %u", ah[0]->handle, ah[1]->handle, ah[2]->handle);
	OK("address handles: a LID (%u), GID 0 and GID 1 toward rdmany1's; handles %u %u %u", p->lid, ah[0]->handle,
	   ah[1]->handle, ah[2]->handle);
	CHECK_REFUSED(make_ah(pd, 2, 0, 0, NULL, p->lid), EINVAL);
	CHECK_REFUSED(make_ah(pd, 0, 0, 0, NULL, p->lid), EINVAL);
	CHECK_REFUSED(make_ah(pd, 1, 1, 3, &p->gid[0], p->lid), EINVAL);
	CHECK_REFUSED(make_ah(pd, 1, 1, GIDS + 5, &p->gid[0], p->lid), EINVAL);
	CHECK_REFUSED(make_ah(pd, 1, 1, 0, &zero, p->lid), EINVAL);
	OK("refused with EINVAL: port 2, port 0, source GID 3 (an empty entry), source GID %d (beyond the table), the "
	   "zero GID as destination", GIDS + 5);
	CHECK_ERR(ibv_dealloc_pd(pd), EBUSY);
	for (k = 0; k < 3; k++)
		CHECK_RC(ibv_destroy_ah(ah[k]));
	OK("a domain with address handles on it: ibv_dealloc_pd EBUSY; the handles destroyed");

	/* max_ah on rdmany0, the next refused; rdmany1 counts its own */
	many = calloc((size_t)d->attr.max_ah + 1, sizeof(*many));
	CHECK(many);
	for (made = 0; made <= d->attr.max_ah; made++)
		if (!(many[made] = make_ah(pd, 1, 0, 0, NULL, p->lid)))
			break;
	judge(made == d->attr.max_ah && errno == ENOMEM, 0, __FILE__, __LINE__,
	      "%d address handles made before the first refusal (%s), wanted %d and ENOMEM", made, err_name(errno),
	      d->attr.max_ah);
	other = make_ah(pd1, 1, 0, 0, NULL, d->lid);
	CHECK(other);
	CHECK_RC(ibv_destroy_ah(other));
	CHECK_RC(ibv_destroy_ah(many[0]));
	many[0] = make_ah(pd, 1, 0, 0, NULL, p->lid);
	CHECK(many[0]);
	for (k = 0; k < made; k++)
		CHECK_RC(ibv_destroy_ah(many[k]));
	free(many);
	CHECK_RC(ibv_dealloc_pd(pd));
	CHECK_RC(ibv_dealloc_pd(pd1));
	OK("rdmany0 holds max_ah = %d address handles, the next refused with ENOMEM; rdmany1 makes one meanwhile; one "
	   "destroyed, one more made; all destroyed, the domains go", made);
}

/* A move of a datagram queue pair: rc wanted, and on a refusal the state and the QKey kept. */
static void ud_move(struct ibv_qp *qp, enum ibv_qp_state to, int mask, uint32_t qkey, int want, const char *what)
{
	struct ibv_qp_attr a, got;
	struct ibv_qp_init_attr init;
	enum ibv_qp_state from = qp->state;
	uint32_t before;
	char mtext[200];
	int rc;

	CHECK_RC(ibv_query_qp(qp, &got, M_QUERY, &init));
	before = got.qkey;
	memset(&a, 0, sizeof(a));
	a.qp_state = to;
	a.cur_qp_state = from;
	a.pkey_index = 0;
	a.port_num = 1;
	a.qkey = qkey;
	a.sq_psn = psn_of(qp);
	a.qp_access_flags = T_ACCESS;
	a.dest_qp_num = 0x123;
	a.ah_attr.port_num = 1;
	a.ah_attr.dlid = g_dev[1].lid;
	rc = ibv_modify_qp(qp, &a, IBV_QP_STATE | mask);
	judge(rc == want, 0, __FILE__, __LINE__, "UD QP %#x, %s to %s with %s (%s): %s, wanted %s", qp->qp_num,
	      state_name(from), state_name(to), mask_text(IBV_QP_STATE | mask, mtext, sizeof(mtext)), what, err_name(rc),
	      err_name(want));
	CHECK_RC(ibv_query_qp(qp, &got, M_QUERY, &init));
	CHECK_EQ(qp->state, rc ? from : to);
	CHECK_EQ(got.qp_state, rc ? from : to);
	CHECK_EQ(got.qkey, rc || !(mask & IBV_QP_QKEY) ? before : qkey);
	CHECK_EQ(init.qp_type, IBV_QPT_UD);
}

/* A datagram queue pair's moves, on rdmany0's first context (never given a peer: no receive is posted, so nothing
 * binds it to the cable). */
static void ud_moves(void)
{
	struct ibv_context *ctx = g_dev[0].ctx;
	struct ibv_pd *pd = ibv_alloc_pd(ctx);
	struct ibv_cq *cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	struct ibv_qp_cap cap = small_cap;
	struct ibv_qp *qp;

	CHECK(pd && cq);
	qp = make_qp(pd, cq, cq, IBV_QPT_UD, &cap);
	CHECK(qp);
	ud_move(qp, IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT, UD_QKEY, EINVAL, "no QKey");
	ud_move(qp, IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY | IBV_QP_ACCESS_FLAGS, UD_QKEY, EINVAL,
		"access flags");
	ud_move(qp, IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY, UD_QKEY_CTL, EPERM, "a controlled QKey");
	ud_move(qp, IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY, UD_QKEY, 0, "the three it requires");
	ud_move(qp, IBV_QPS_INIT, IBV_QP_QKEY, UD_QKEY2, 0, "a new QKey");
	ud_move(qp, IBV_QPS_RTR, IBV_QP_AV, UD_QKEY, EINVAL, "an address");
	ud_move(qp, IBV_QPS_RTR, IBV_QP_DEST_QPN, UD_QKEY, EINVAL, "a destination");
	ud_move(qp, IBV_QPS_RTR, IBV_QP_SQ_PSN, UD_QKEY, EINVAL, "a send PSN");
	ud_move(qp, IBV_QPS_RTR, 0, UD_QKEY, 0, "nothing");
	ud_move(qp, IBV_QPS_RTS, 0, UD_QKEY, EINVAL, "no send PSN");
	ud_move(qp, IBV_QPS_RTS, IBV_QP_SQ_PSN | IBV_QP_QKEY, UD_QKEY, 0, "a send PSN and a QKey");
	ud_move(qp, IBV_QPS_RTS, IBV_QP_CUR_STATE | IBV_QP_QKEY, UD_QKEY2, 0, "CUR_STATE and a QKey");
	ud_move(qp, IBV_QPS_RTS, IBV_QP_SQ_PSN, UD_QKEY, EINVAL, "a send PSN again");
	ud_move(qp, IBV_QPS_RTS, IBV_QP_QKEY, UD_QKEY_CTL, EPERM, "a controlled QKey");
	ud_move(qp, IBV_QPS_ERR, 0, UD_QKEY, 0, "nothing");
	ud_move(qp, IBV_QPS_RESET, 0, UD_QKEY, 0, "nothing");
	OK("UD QP %#x: RESET to INIT requires PKEY_INDEX, PORT and QKEY and takes no access flags; the QKey changed at "
	   "INIT and RTS; RTR takes no address, destination nor PSN; RTS requires SQ_PSN; a controlled QKey (%#x) "
	   "EPERM at INIT and RTS, state and QKey kept; ERR, RESET", qp->qp_num, UD_QKEY_CTL);
	CHECK_RC(ibv_destroy_qp(qp));
	CHECK_RC(ibv_destroy_cq(cq));
	CHECK_RC(ibv_dealloc_pd(pd));
}

static struct ibv_qp *ud_up(struct side *s)
{
	struct ibv_qp_cap cap = small_cap;
	struct ibv_qp *qp = make_qp(s->pd, s->cq, s->cq, IBV_QPT_UD, &cap);
	struct ibv_qp_attr a;

	CHECK(qp);
	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_INIT;
	a.port_num = 1;
	a.qkey = UD_QKEY;
	CHECK_RC(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY));
	a.qp_state = IBV_QPS_RTR;
	CHECK_RC(ibv_modify_qp(qp, &a, IBV_QP_STATE));
	a.qp_state = IBV_QPS_RTS;
	a.sq_psn = psn_of(qp);
	CHECK_RC(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN));
	return qp;
}

/* One datagram of UD_LEN bytes from s's queue pair to r's, through ah; r's receive is its buffer's second half. */
static void ud_one(struct side *s, struct ibv_qp *sq, struct side *r, struct ibv_qp *rq, struct ibv_ah *ah,
		   unsigned int seq, struct ibv_wc *rwc)
{
	unsigned char *src = s->buf, *dst = r->buf + MSG;
	struct ibv_sge ssge = { .addr = (uintptr_t)src, .length = UD_LEN, .lkey = s->mr->lkey };
	struct ibv_sge rsge = { .addr = (uintptr_t)dst, .length = UD_GRH + UD_LEN, .lkey = r->mr->lkey };
	struct ibv_send_wr swr = {
		.wr_id = 3000 + seq,
		.sg_list = &ssge,
		.num_sge = 1,
		.opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED,
	};
	struct ibv_recv_wr rwr = { .wr_id = 4000 + seq, .sg_list = &rsge, .num_sge = 1 };
	struct ibv_send_wr *sbad = NULL;
	struct ibv_recv_wr *rbad = NULL;
	struct ibv_wc swc;
	size_t bad;

	swr.wr.ud.ah = ah;
	swr.wr.ud.remote_qpn = rq->qp_num;
	swr.wr.ud.remote_qkey = UD_QKEY;
	pattern_fill(src, UD_LEN, seq);
	memset(dst, POISON, UD_GRH + UD_LEN + 1);
	CHECK_RC(ibv_post_recv(rq, &rwr, &rbad));
	CHECK_RC(ibv_post_send(sq, &swr, &sbad));
	wait_both(s->cq, &swc, r->cq, rwc);
	judge(swc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "datagram send: %s", ibv_wc_status_str(swc.status));
	CHECK_EQ(swc.wr_id, 3000 + seq);
	CHECK_EQ(swc.qp_num, sq->qp_num);
	judge(rwc->status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__, "datagram receive: %s",
	      ibv_wc_status_str(rwc->status));
	CHECK_EQ(rwc->opcode, IBV_WC_RECV);
	CHECK_EQ(rwc->wr_id, 4000 + seq);
	CHECK_EQ(rwc->qp_num, rq->qp_num);
	CHECK_EQ(rwc->src_qp, sq->qp_num);
	CHECK_EQ(rwc->slid, s->dev->lid);	/* the far end as the link knows it: its port plus one, its LID here */
	CHECK_EQ(rwc->byte_len, UD_GRH + UD_LEN);
	CHECK(rwc->wc_flags & IBV_WC_GRH);
	bad = pattern_bad(dst + UD_GRH, UD_LEN, seq);
	judge(!bad, 0, __FILE__, __LINE__, "datagram byte %zu is not the pattern's", bad ? bad - 1 : 0);
	CHECK_EQ(dst[UD_GRH + UD_LEN], POISON);
}

/* One datagram each way between the contexts of section 4 (they have their peer): rdmany0 sends by GID, rdmany1
 * answers through a handle made from the completion and the GRH it received. */
static void ud_exchange(struct side *s)
{
	struct ibv_qp *a = ud_up(&s[0]), *b = ud_up(&s[1]);
	struct ibv_ah *to_b = make_ah(s[0].pd, 1, 1, 0, &s[1].dev->gid[0], s[1].dev->lid), *back;
	struct ibv_wc wc;

	CHECK(to_b);
	ud_one(&s[0], a, &s[1], b, to_b, 1, &wc);
	back = ibv_create_ah_from_wc(s[1].pd, &wc, (struct ibv_grh *)(void *)(s[1].buf + MSG), 1);
	judge(back != NULL, 0, __FILE__, __LINE__, "ibv_create_ah_from_wc: %s", err_name(errno));
	ud_one(&s[1], b, &s[0], a, back, 2, &wc);
	for (int i = 0; i < DEVS; i++)
		CHECK_EQ(ibv_poll_cq(s[i].cq, 1, &wc), 0);
	OK("UD: %d bytes from %s to %s by GID, %d back through ibv_create_ah_from_wc; GRH flagged, source QP right, "
	   "every byte checked (QPs %#x, %#x)", UD_LEN, s[0].dev->name, s[1].dev->name, UD_LEN, a->qp_num, b->qp_num);
	CHECK_RC(ibv_destroy_ah(back));
	CHECK_RC(ibv_destroy_ah(to_b));
	CHECK_RC(ibv_destroy_qp(a));
	CHECK_RC(ibv_destroy_qp(b));
}

static void section_datagrams(struct side *s)
{
	printf("# 8. datagrams\n");
	ud_handles();
	ud_moves();
	ud_exchange(s);
}

/* ---- 9. shared receive queues, and the asynchronous events of queue pairs and queues ------------------------- */

/* The next asynchronous event of ctx within timeout_ms: 1 with *ev (to be acknowledged), or 0. */
static int next_async(struct ibv_context *ctx, int timeout_ms, struct ibv_async_event *ev)
{
	if (fd_readable(ctx->async_fd, timeout_ms) != 1)
		return 0;
	CHECK_RC(ibv_get_async_event(ctx, ev));
	return 1;
}

/* The next asynchronous event of ctx is `type` naming qp (or srq), within WAIT_MS; acknowledged. */
static void expect_async(struct ibv_context *ctx, enum ibv_event_type type, struct ibv_qp *qp, struct ibv_srq *srq)
{
	struct ibv_async_event ev;

	memset(&ev, 0, sizeof(ev));
	judge(next_async(ctx, WAIT_MS, &ev), 0, __FILE__, __LINE__, "no asynchronous event %s within %d ms",
	      ibv_event_type_str(type), WAIT_MS);
	judge(ev.event_type == type && (qp ? ev.element.qp == qp : ev.element.srq == srq), 0, __FILE__, __LINE__,
	      "asynchronous event %s naming %p, wanted %s naming %p", ibv_event_type_str(ev.event_type),
	      qp ? (void *)ev.element.qp : (void *)ev.element.srq, ibv_event_type_str(type), qp ? (void *)qp : (void *)srq);
	ibv_ack_async_event(&ev);
}

/* No asynchronous event of ctx within 50 ms. */
static void expect_no_async(struct ibv_context *ctx)
{
	judge(fd_readable(ctx->async_fd, 50) == 0, 0, __FILE__, __LINE__, "an asynchronous event that should not be");
}

static struct ibv_srq *make_srq(struct ibv_pd *pd, uint32_t max_wr, uint32_t max_sge)
{
	struct ibv_srq_init_attr ia;

	memset(&ia, 0, sizeof(ia));
	ia.attr.max_wr = max_wr;
	ia.attr.max_sge = max_sge;
	return ibv_create_srq(pd, &ia);
}

static struct ibv_qp *make_srq_qp(struct ibv_pd *pd, struct ibv_cq *cq, struct ibv_srq *srq, enum ibv_qp_type type,
				  void *qp_context)
{
	struct ibv_qp_init_attr init = {
		.qp_context = qp_context,
		.send_cq = cq,
		.recv_cq = cq,
		.srq = srq,
		.cap = { .max_send_wr = 8, .max_recv_wr = 8, .max_send_sge = 1, .max_recv_sge = 1, .max_inline_data = 64 },
		.qp_type = type,
	};
	struct ibv_qp *qp = ibv_create_qp(pd, &init);

	if (qp)
		judge(init.cap.max_recv_wr == 0 && init.cap.max_recv_sge == 0, 0, __FILE__, __LINE__,
		      "a queue pair of a shared receive queue was given %u receives of %u entries", init.cap.max_recv_wr,
		      init.cap.max_recv_sge);
	return qp;
}

static int post_srq(struct ibv_srq *srq, struct ibv_mr *mr, unsigned char *at, uint32_t len, uint32_t lkey, int nsge,
		    uint64_t wr_id, struct ibv_recv_wr **bad)
{
	struct ibv_sge sge[2] = { { .addr = (uintptr_t)at, .length = len, .lkey = lkey },
				  { .addr = (uintptr_t)at, .length = len, .lkey = lkey } };
	struct ibv_recv_wr wr = { .wr_id = wr_id, .sg_list = sge, .num_sge = nsge };

	(void)mr;
	*bad = NULL;
	return ibv_post_srq_recv(srq, &wr, bad);
}

/* 9's reading thread: it reads one asynchronous event, says so, and acknowledges it 200 ms later. */
struct async_acker {
	struct ibv_context *ctx;
	struct ibv_qp *want;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int read;		/* 1: the event read; -1: not the event wanted. lock */
	int64_t acked_at;	/* now_ms() just before the acknowledgement (atomic) */
};

static void *async_acker_main(void *arg)
{
	struct timespec pause_ts = { 0, 200 * 1000 * 1000 };
	struct async_acker *k = arg;
	struct ibv_async_event ev;
	int ok;

	ok = !ibv_get_async_event(k->ctx, &ev) && ev.event_type == IBV_EVENT_QP_LAST_WQE_REACHED &&
	     ev.element.qp == k->want;
	pthread_mutex_lock(&k->lock);
	k->read = ok ? 1 : -1;
	pthread_cond_signal(&k->cond);
	pthread_mutex_unlock(&k->lock);
	if (!ok)
		return NULL;
	nanosleep(&pause_ts, NULL);
	__atomic_store_n(&k->acked_at, now_ms(), __ATOMIC_RELEASE);
	ibv_ack_async_event(&ev);
	return NULL;
}

/* Records, refusals and events on rdmany0's first context, never given a peer (no engine: the glue keeps an SRQ's
 * receives until a twin exists, and raises LAST_WQE_REACHED itself at an application's move to ERR). */
static void srq_records(void)
{
	struct dev *d = &g_dev[0];
	struct ibv_context *ctx = d->ctx;
	struct ibv_pd *pd = ibv_alloc_pd(ctx), *pd1 = ibv_alloc_pd(g_dev[1].ctx);
	struct ibv_cq *cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	unsigned char *buf = calloc(1, 4096);
	struct ibv_mr *mr = ibv_reg_mr(pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	struct ibv_srq *srq, *srq2, *other, **many;
	struct ibv_recv_wr *bad;
	struct ibv_srq_attr sa;
	struct ibv_qp_init_attr qi;
	struct ibv_qp_attr qa;
	struct ibv_qp *qp, *plain;
	struct async_acker k;
	pthread_t thread;
	int64_t t0, t1;
	int i, made;

	CHECK(pd && pd1 && cq && buf && mr);
	judge(d->attr.max_srq == 1024 && d->attr.max_srq_wr == 4096 && d->attr.max_srq_sge == 8, 0, __FILE__, __LINE__,
	      "max_srq %d, max_srq_wr %d, max_srq_sge %d: wanted 1024, 4096 and 8 (rdmany_tb's)", d->attr.max_srq,
	      d->attr.max_srq_wr, d->attr.max_srq_sge);
	srq = make_srq(pd, 16, 0);
	CHECK(srq);
	CHECK(srq->context == ctx && srq->pd == pd);
	memset(&sa, 0xa5, sizeof(sa));
	CHECK_RC(ibv_query_srq(srq, &sa));
	CHECK(sa.max_wr == 16 && sa.max_sge == 1 && sa.srq_limit == 0);
	sa.srq_limit = 4;
	CHECK_RC(ibv_modify_srq(srq, &sa, IBV_SRQ_LIMIT));
	sa.srq_limit = 17;
	CHECK_ERR(ibv_modify_srq(srq, &sa, IBV_SRQ_LIMIT), EINVAL);
	sa.max_wr = 32;
	CHECK_ERR(ibv_modify_srq(srq, &sa, IBV_SRQ_MAX_WR), EINVAL);
	CHECK_ERR(ibv_modify_srq(srq, &sa, 4), EOPNOTSUPP);
	memset(&sa, 0xa5, sizeof(sa));
	CHECK_RC(ibv_query_srq(srq, &sa));
	CHECK(sa.max_wr == 16 && sa.max_sge == 1 && sa.srq_limit == 4);
	OK("a shared receive queue of 16 receives (one entry granted for none asked); limit 4 armed and read back; a "
	   "limit of 17 and a resize refused with EINVAL, an unknown attribute with EOPNOTSUPP, nothing changed");
	CHECK_REFUSED(make_srq(pd, 0, 1), EINVAL);
	CHECK_REFUSED(make_srq(pd, 4097, 1), EINVAL);
	CHECK_REFUSED(make_srq(pd, 16, 9), EINVAL);
	CHECK_ERR(ibv_dealloc_pd(pd), EBUSY);
	OK("refused with EINVAL: 0 and 4097 receives, 9 entries; a domain with a queue on it: EBUSY");

	/* receives kept by the glue before the queue has an engine twin, each checked at the post as a card would */
	for (i = 0; i < 16; i++)
		CHECK_RC(post_srq(srq, mr, buf + 16 * i, 16, mr->lkey, 1, (uint64_t)i, &bad));
	CHECK_ERR(post_srq(srq, mr, buf, 16, mr->lkey, 1, 99, &bad), ENOMEM);
	CHECK(bad != NULL);
	srq2 = make_srq(pd, 4, 1);
	CHECK(srq2);
	CHECK_ERR(post_srq(srq2, mr, buf, 16, mr->lkey ^ 1, 1, 1, &bad), EINVAL);
	CHECK(bad != NULL);
	CHECK_ERR(post_srq(srq2, mr, buf + 4090, 16, mr->lkey, 1, 1, &bad), EINVAL);
	CHECK_ERR(post_srq(srq2, mr, buf, 16, mr->lkey, 2, 1, &bad), EINVAL);
	OK("16 receives posted before an engine exists, the 17th refused with ENOMEM; a wrong key, a range past the "
	   "region and two entries on a one-entry queue refused with EINVAL, bad_wr set");

	/* queue pairs on it */
	qp = make_srq_qp(pd, cq, srq, IBV_QPT_RC, NULL);
	CHECK(qp);
	CHECK(qp->srq == srq);
	memset(&qi, 0, sizeof(qi));
	CHECK_RC(ibv_query_qp(qp, &qa, IBV_QP_STATE, &qi));
	CHECK(qi.srq == srq);
	move_qp(qp, IBV_QPS_INIT);
	CHECK_ERR(ibv_destroy_srq(srq), EBUSY);
	{
		struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = 16, .lkey = mr->lkey };
		struct ibv_recv_wr wr = { .wr_id = 7, .sg_list = &sge, .num_sge = 1 }, *rbad = NULL;

		CHECK_ERR(ibv_post_recv(qp, &wr, &rbad), EINVAL);
		CHECK(rbad == &wr);
	}
	CHECK_REFUSED(make_srq_qp(pd, cq, srq, IBV_QPT_UD, NULL), EOPNOTSUPP);
	other = make_srq(pd1, 4, 1);
	CHECK(other);
	CHECK_REFUSED(make_srq_qp(pd, cq, other, IBV_QPT_RC, NULL), EINVAL);
	OK("an RC queue pair on the queue (its receive sizes 0, ibv_query_qp names the queue); the queue's destruction "
	   "EBUSY meanwhile; ibv_post_recv on that queue pair EINVAL; a UD queue pair on a queue EOPNOTSUPP; another "
	   "context's queue EINVAL");

	/* LAST_WQE_REACHED at the application's move to ERR, once per entry, on this context's descriptor only */
	move_qp(qp, IBV_QPS_ERR);
	expect_async(ctx, IBV_EVENT_QP_LAST_WQE_REACHED, qp, NULL);
	expect_no_async(ctx);
	expect_no_async(g_dev[1].ctx);
	move_qp(qp, IBV_QPS_RESET);
	move_qp(qp, IBV_QPS_INIT);
	move_qp(qp, IBV_QPS_ERR);
	expect_async(ctx, IBV_EVENT_QP_LAST_WQE_REACHED, qp, NULL);
	expect_no_async(ctx);
	plain = make_qp(pd, cq, cq, IBV_QPT_RC, &(struct ibv_qp_cap){ 4, 4, 1, 1, 0 });
	CHECK(plain);
	move_qp(plain, IBV_QPS_INIT);
	move_qp(plain, IBV_QPS_ERR);
	expect_no_async(ctx);
	CHECK_RC(ibv_destroy_qp(plain));
	OK("an attached queue pair moved to ERR: one LAST_WQE_REACHED naming it, read with ibv_get_async_event and "
	   "acknowledged, on its context only; again after RESET, INIT, ERR; none for a queue pair without a queue");

	/* an event left unread when its queue pair is destroyed: taken off the descriptor, nothing waited for */
	move_qp(qp, IBV_QPS_RESET);
	move_qp(qp, IBV_QPS_INIT);
	move_qp(qp, IBV_QPS_ERR);
	CHECK(fd_readable(ctx->async_fd, WAIT_MS) == 1);
	t0 = now_ms();
	CHECK_RC(ibv_destroy_qp(qp));
	t1 = now_ms();
	judge(t1 - t0 < 1000, 0, __FILE__, __LINE__, "the destruction with an event unread took %lld ms",
	      (long long)(t1 - t0));
	expect_no_async(ctx);
	qp = make_srq_qp(pd, cq, srq, IBV_QPT_UC, NULL);
	CHECK(qp);
	expect_no_async(ctx);
	OK("a queue pair destroyed with its LAST_WQE_REACHED unread: destroyed at once (%lld ms), the record gone from "
	   "the descriptor; a queue pair made next finds nothing", (long long)(t1 - t0));

	/* a destruction waits until the event read is acknowledged */
	move_qp(qp, IBV_QPS_INIT);
	memset(&k, 0, sizeof(k));
	k.ctx = ctx;
	k.want = qp;
	pthread_mutex_init(&k.lock, NULL);
	pthread_cond_init(&k.cond, NULL);
	CHECK(!pthread_create(&thread, NULL, async_acker_main, &k));
	move_qp(qp, IBV_QPS_ERR);
	pthread_mutex_lock(&k.lock);
	while (!k.read)
		pthread_cond_wait(&k.cond, &k.lock);
	pthread_mutex_unlock(&k.lock);
	CHECK_EQ(k.read, 1);
	t0 = now_ms();
	CHECK_RC(ibv_destroy_qp(qp));
	t1 = now_ms();
	CHECK(!pthread_join(thread, NULL));
	judge(__atomic_load_n(&k.acked_at, __ATOMIC_ACQUIRE) && t1 >= __atomic_load_n(&k.acked_at, __ATOMIC_ACQUIRE) &&
	      t1 - t0 >= 150, 0, __FILE__, __LINE__, "the destruction returned after %lld ms, the acknowledgement at "
	      "%lld ms", (long long)(t1 - t0), (long long)(__atomic_load_n(&k.acked_at, __ATOMIC_ACQUIRE) - t0));
	OK("a queue pair whose LAST_WQE_REACHED a thread read: its destruction waited for the acknowledgement, 200 ms "
	   "later (%lld ms)", (long long)(t1 - t0));

	/* max_srq on the device in this process */
	many = calloc(1025, sizeof(*many));
	CHECK(many);
	for (made = 0; made < 1025; made++)
		if (!(many[made] = make_srq(pd, 1, 1)))
			break;
	judge(made == 1024 - 2 && errno == ENOMEM, 0, __FILE__, __LINE__,
	      "%d more queues made beside 2 before the first refusal (%s), wanted %d and ENOMEM", made, err_name(errno),
	      1024 - 2);
	for (i = 0; i < made; i++)
		CHECK_RC(ibv_destroy_srq(many[i]));
	free(many);
	OK("max_srq = 1024 queues on rdmany0 in this process, the next refused with ENOMEM");

	CHECK_RC(ibv_destroy_srq(other));
	CHECK_RC(ibv_destroy_srq(srq2));
	CHECK_RC(ibv_destroy_srq(srq));
	CHECK_RC(ibv_dereg_mr(mr));
	CHECK_RC(ibv_destroy_cq(cq));
	CHECK_RC(ibv_dealloc_pd(pd));
	CHECK_RC(ibv_dealloc_pd(pd1));
	free(buf);
	OK("the queues destroyed with receives still posted (no completion), then the domain");
}

/* A queue pair of s on srq (NULL: none), as tqp_create makes one. */
static void tqp_create_srq(struct tqp *q, struct side *s, struct ibv_srq *srq)
{
	memset(q, 0, sizeof(*q));
	q->side = s;
	q->type = IBV_QPT_RC;
	q->want = T_ACCESS;
	q->qp = make_srq_qp(s->pd, s->cq, srq, IBV_QPT_RC, q);
	CHECK(q->qp);
}

/* Traffic into a shared receive queue between the contexts of section 4 (they have their peer): rdmany1's queue
 * feeds two RC queue pairs; three messages from rdmany0 take its receives in order, each completion naming its queue
 * pair; the limit fires once, raised by the helper thread; an attached queue pair moved to ERR says LAST_WQE_REACHED
 * at once. */
static void srq_traffic(struct side *s)
{
	struct ibv_srq *srq = make_srq(s[1].pd, 8, 1);
	struct ibv_srq_attr sa;
	struct ibv_recv_wr *bad;
	struct tqp a[2], b[2];
	int i;

	CHECK(srq);
	for (i = 0; i < 2; i++) {
		tqp_create(&a[i], &s[0], IBV_QPT_RC, 0);
		tqp_create_srq(&b[i], &s[1], srq);
		a[i].peer = &b[i];
		b[i].peer = &a[i];
		legal(&a[i], IBV_QPS_INIT, 0);
		legal(&b[i], IBV_QPS_INIT, 0);
		legal(&a[i], IBV_QPS_RTR, 0);
		legal(&b[i], IBV_QPS_RTR, 0);
		legal(&a[i], IBV_QPS_RTS, 0);
		legal(&b[i], IBV_QPS_RTS, 0);
	}
	for (i = 0; i < 8; i++)
		CHECK_RC(post_srq(srq, s[1].mr, s[1].buf + MSG + 64 * i, 64, s[1].mr->lkey, 1, 100 + (uint64_t)i, &bad));
	sa.srq_limit = 6;
	CHECK_RC(ibv_modify_srq(srq, &sa, IBV_SRQ_LIMIT));
	for (i = 0; i < 3; i++) {
		struct tqp *from = &a[i % 2], *to = &b[i % 2];
		struct ibv_sge ssge = { .addr = (uintptr_t)s[0].buf, .length = 32, .lkey = s[0].mr->lkey };
		struct ibv_send_wr swr = { .wr_id = 500 + (uint64_t)i, .sg_list = &ssge, .num_sge = 1,
					   .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED }, *sbad = NULL;
		struct ibv_wc swc, rwc;

		pattern_fill(s[0].buf, 32, (unsigned int)(40 + i));
		CHECK_RC(ibv_post_send(from->qp, &swr, &sbad));
		wait_both(s[0].cq, &swc, s[1].cq, &rwc);
		judge(swc.status == IBV_WC_SUCCESS && rwc.status == IBV_WC_SUCCESS, 0, __FILE__, __LINE__,
		      "message %d: send %s, receive %s", i, ibv_wc_status_str(swc.status), ibv_wc_status_str(rwc.status));
		CHECK_EQ(rwc.opcode, IBV_WC_RECV);
		CHECK_EQ(rwc.wr_id, 100 + i);
		CHECK_EQ(rwc.qp_num, to->qp->qp_num);
		CHECK_EQ(rwc.byte_len, 32);
		judge(!pattern_bad(s[1].buf + MSG + 64 * i, 32, (unsigned int)(40 + i)), 0, __FILE__, __LINE__,
		      "message %d: payload", i);
	}
	expect_async(s[1].ctx, IBV_EVENT_SRQ_LIMIT_REACHED, NULL, srq);
	expect_no_async(s[1].ctx);
	CHECK_RC(ibv_query_srq(srq, &sa));
	CHECK(sa.srq_limit == 0 && sa.max_wr == 8);
	OK("SRQ: 3 messages over two RC queue pairs into one queue of 8 receives, taken in order, each completion naming "
	   "its queue pair; the limit 6 fired once (SRQ_LIMIT_REACHED, by the helper thread) and reads 0 after");
	move_qp(b[0].qp, IBV_QPS_ERR);
	expect_async(s[1].ctx, IBV_EVENT_QP_LAST_WQE_REACHED, b[0].qp, NULL);
	expect_no_async(s[1].ctx);
	OK("SRQ: an attached queue pair moved to ERR with its peer still there: LAST_WQE_REACHED at once, nothing for "
	   "the other");
	for (i = 0; i < 2; i++) {
		tqp_destroy(&a[i]);
		tqp_destroy(&b[i]);
	}
	CHECK_RC(ibv_destroy_srq(srq));
}

static void section_srq(struct side *s)
{
	printf("# 9. shared receive queues and asynchronous events\n");
	srq_records();
	srq_traffic(s);
}

/* ---- main ------------------------------------------------------------------------------------------- */

static int preconditions(void)
{
	static const char *const unwanted[] = {
		"RDMANY_NODE", "RDMANY_ROUTE_DEVICES", "RDMANY_DESIGNATED", "RDMANY_PRIVILEGED_QKEY",
	};
	const char *v = getenv("RDMANY_RC");

	if (!env_set("RDMANY_SIM") || !env_set("RDMANY_SIM_GROUP")) {
		fprintf(stderr, "test_objects: run with RDMANY_SIM=<directory>:1,2 RDMANY_SIM_GROUP=1,2 (without "
			"RDMANY_SIM the provider lists real cables)\n");
		return 0;
	}
	for (size_t i = 0; i < N_OF(unwanted); i++)
		if (env_set(unwanted[i])) {
			fprintf(stderr, "test_objects: %s is set; it changes what this test checks: unset it\n",
				unwanted[i]);
			return 0;
		}
	if (v && !strcmp(v, "off")) {
		fprintf(stderr, "test_objects: RDMANY_RC=off refuses the RC queue pairs this test makes\n");
		return 0;
	}
	v = getenv("RDMANY_UD");
	if (v && *v && !atoi(v)) {
		fprintf(stderr, "test_objects: RDMANY_UD=0 refuses the datagram queue pairs this test makes\n");
		return 0;
	}
	v = getenv("RDMANY_TB_HELPER_US");
	if (v && *v && !strtoul(v, NULL, 0)) {
		fprintf(stderr, "test_objects: RDMANY_TB_HELPER_US=0 stops the helper thread, which raises the "
			"completion events this test checks\n");
		return 0;
	}
	return 1;
}

int main(void)
{
	struct side sides[DEVS], lone;
	struct ibv_device **list;
	int n = -1, i;

	test_start("test_objects");
	if (!preconditions())
		return 1;
	list = ibv_get_device_list(&n);
	CHECK(list);

	section_devices(list, n);
	section_objects();
	section_regions();

	/* contexts of their own for the queue pairs, given their peer by the first RTR of section 4 */
	for (i = 0; i < DEVS; i++) {
		struct ibv_context *ctx = ibv_open_device(g_dev[i].ibdev);

		CHECK(ctx);
		side_init(&sides[i], &g_dev[i], ctx);
	}
	section_transitions(sides, IBV_QPT_UC);
	section_transitions(sides, IBV_QPT_RC);
	section_messages(sides);

	printf("# 6. a receive posted on a queue pair in RESET\n");
	side_init(&lone, &g_dev[0], g_dev[0].ctx);
	reset_recv(&lone, "rdmany0, a context never given a peer");
	reset_recv(&sides[0], "rdmany0, a context that has its peer");
	side_fini(&lone);

	section_events();
	section_datagrams(sides);
	section_srq(sides);

	for (i = 0; i < DEVS; i++) {
		side_fini(&sides[i]);
		CHECK_RC(ibv_close_device(sides[i].ctx));
	}
	for (i = 0; i < DEVS; i++)
		CHECK_RC(ibv_close_device(g_dev[i].ctx));
	ibv_free_device_list(list);
	if (g_faults) {
		printf("test_objects: %d check%s did not hold (the FAIL lines above)\n", g_faults,
		       g_faults == 1 ? "" : "s");
		return 1;
	}
	printf("test_objects: passed\n");
	return 0;
}
