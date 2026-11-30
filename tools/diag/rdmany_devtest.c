// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_devtest - trials of the rdmany_tb RDMA device through the stock
 * libibverbs and the provider's glue, for the first steps of bring-up
 * (the device, its objects, its lanes; not the engine).
 *
 *   rdmany_devtest objs  <dev> [nobody]     protection domain, regions of several sizes, completion queues,
 *                                     queue pairs through their states; what must be refused; the receives
 *                                     of a queue pair moved to the error state before it had a peer are
 *                                     flushed, by the glue while the context has no engine, by the engine
 *                                     once it has one (not with "nopeer"); a second process's queue pair
 *                                     refused at ready-to-receive (the lane is this process's) reads as
 *                                     failed and has its receives flushed (not with "nopeer").
 *                                     "nobody": as an unprivileged user with a 1 MiB locked-memory limit;
 *                                     "nopeer": the queue pair is never given a peer, so that nothing of
 *                                     the cable is claimed, enabled or sent (for a real position)
 *   rdmany_devtest claim <dev> [hold <s>] [paths] [hop <n>] [objs <MiB>]
 *                                     claim a lane, map it, start it, post receive descriptors,
 *                                     optionally enable the paths and leave objects alive (a queue pair,
 *                                     a region of that size); then release, or sleep holding it
 *   rdmany_devtest strand <dev>             claim a lane, enable its paths, give the controller one frame and
 *                                     leave: toward an end that takes nothing the lane is left parked with
 *                                     a frame pending (the starting point of the lost-lane trials)
 *   rdmany_devtest fork  <dev>              a child of a process that maps a lane must not have the mapping
 *   rdmany_devtest busy  <dev>              a second process's claim of a held lane is refused
 *   rdmany_devtest loop  <devA> <devB>      frames across a software cable at each trust level, payload checked
 *   rdmany_devtest share <devA> <devB>      one process opens each end of a software cable twice: the two
 *                                     contexts of a device share its lanes, which outlive the first
 *   rdmany_devtest rclike <devA> <devB>     the calls a consumer written for rdma-core's reliable queue pairs
 *                                     makes (llama.cpp's sizes, attributes and order), without the
 *                                     completion channel
 *   rdmany_devtest rcold <devA> <devB> <end> a reliable send posted before the peer exists, toward an end whose
 *                                     library does not acknowledge (<end>: that end's number for the engine,
 *                                     1 or 2; 0: the control, both acknowledge); with "silent" as a
 *                                     fifth word the other end makes no call after its transitions
 *   rdmany_devtest eighth <devA> <devB> [big] seven queue pairs toward one peer connect, the eighth is refused
 *                                     with a message; "big": each with llama.cpp's 6 MiB of receives, to
 *                                     show what the memory a host receives into from one peer holds
 *   rdmany_devtest loss <devA> <devB> uc|rc abort|error
 *                                     the peer on devB is killed in mid-run: with "abort" (the provider's
 *                                     default) the process on devA is stopped with a message; with
 *                                     "error" its queue pair fails as verbs prescribes and it goes on
 *   rdmany_devtest events <devA> <devB>     completion events, unreliable then reliable: each end has one
 *                                     completion channel with a queue for sends and one for receives bound
 *                                     to it; an arrival wakes a sleeper, a completion of the consumer's own
 *                                     call raises its queue, nothing happening raises nothing, one event per
 *                                     arming, never armed is never raised, leaving with an event not read,
 *                                     the glue's counts of events and its wait at a queue's destruction
 *                                     (RDMANY_TEST_GLUE_EVENT_COUNT=1 is set on devA's end), a lost link
 *                                     (the peer on devB is killed) wakes a sleeper
 *   rdmany_devtest pressure <devA> <devB> <seconds>
 *                                     keep-alive left to the helper threads: X on devA and Y on devB, an
 *                                     unreliable queue pair each, connected, then idle for that long (one
 *                                     poll a second, to learn whether the queue pair failed), with
 *                                     RDMANY_ON_LINK_LOSS=error; X prints its process id and waits for a line
 *                                     on standard input before the idle period (pressure-soft.sh places it in
 *                                     a memory-limited control group meanwhile); each end then prints whether
 *                                     its link was given up or its peer taken for lost, and its helper's
 *                                     delays and locked bytes.
 *                                     RDMANYK_PRESSURE_X_EXE=<copy of this program>: X runs as that program
 *   rdmany_devtest hog <MiB> <seconds>      that much anonymous memory, every page touched in a loop for that long,
 *                                     in a child that makes itself the out-of-memory killer's first choice;
 *                                     says whether it was killed
 *   rdmany_devtest forkinit <dev>           what ibv_fork_init() answers with this device, and what a region
 *                                     registered after it holds across a fork (recorded, not judged)
 *   rdmany_devtest teardown <dev> [hop]     root: tear down the lane nobody owns on that wire hop
 *
 * Exit status 0 when everything that was expected happened.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <grp.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "rdmany_priv.h"
#include "rdmany/glue.h"	/* the engine's debug call of its helper threads, for pressure */

static int bad;
#define EXPECT(cond, ...) do { if (!(cond)) { bad++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
	else if (verbose) { printf("ok:   "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static int verbose = 1;

static struct ibv_context *open_dev(const char *name)
{
	struct ibv_device **list = ibv_get_device_list(NULL);
	struct ibv_context *ctx = NULL;
	int i;

	for (i = 0; list && list[i]; i++)
		if (!strcmp(ibv_get_device_name(list[i]), name))
			ctx = ibv_open_device(list[i]);
	if (list)
		ibv_free_device_list(list);
	if (!ctx)
		printf("cannot open %s: %s\n", name, strerror(errno));
	return ctx;
}

/* ---- lanes ---------------------------------------------------------------------------- */

struct lane {
	struct ibv_context *ctx;
	struct rdmany_tb_lane_info info;
	struct rdmany_tb_status *status;
	struct rdmany_tb_desc *txd, *rxd;
	uint8_t *txb[RDMANY_TB_MAX_CHUNKS], *rxb[RDMANY_TB_MAX_CHUNKS];
	volatile uint32_t *txreg, *rxreg;
	size_t dsz;
	struct { void *p; size_t len; } maps[48];
	unsigned int nmaps;
};

static int lane_cmd(struct lane *l, uint32_t cmd, struct rdmany_tb_lane_info *out)
{
	struct rdmany_tb_lane_cmd c = { .hdr = { .cmd = cmd, .lane = l->info.lane } };

	return rdmany_cmd(l->ctx, &c, sizeof(c), out, out ? sizeof(*out) : 0);
}

static void *map(struct lane *l, uint64_t key, size_t len, int prot)
{
	void *p = mmap(NULL, len, prot, MAP_SHARED, l->ctx->cmd_fd, key);

	if (p == MAP_FAILED)
		return NULL;
	if (l->nmaps < sizeof(l->maps) / sizeof(l->maps[0])) {
		l->maps[l->nmaps].p = p;
		l->maps[l->nmaps++].len = len;
	}
	return p;
}

/* A mapping holds the device's descriptor open: a context is only gone, and its lanes released,
 * once its mappings are. A provider undoes them when it closes; a process that dies has none left. */
static void lane_unmap(struct lane *l)
{
	while (l->nmaps) {
		l->nmaps--;
		munmap(l->maps[l->nmaps].p, l->maps[l->nmaps].len);
	}
}

static int lane_map(struct lane *l, int desc_prot)
{
	uint32_t i;

	l->dsz = (l->info.ring_size * 16 + l->info.page_size - 1) & ~(size_t)(l->info.page_size - 1);
	l->status = map(l, l->info.keys.status, l->info.page_size, PROT_READ);
	l->txd = map(l, l->info.keys.tx_desc, l->dsz, desc_prot);
	l->rxd = map(l, l->info.keys.rx_desc, l->dsz, desc_prot);
	if (!l->status || !l->txd || !l->rxd)
		return -errno;
	for (i = 0; i < l->info.tx_chunks; i++)
		if (!(l->txb[i] = map(l, l->info.keys.tx_buf[i], l->info.chunk_bytes, PROT_READ | PROT_WRITE)))
			return -errno;
	for (i = 0; i < l->info.rx_chunks; i++)
		if (!(l->rxb[i] = map(l, l->info.keys.rx_buf[i], l->info.chunk_bytes, PROT_READ | PROT_WRITE)))
			return -errno;
	return 0;
}

/* Lanes driven by hand here take wire hop 12 unless told otherwise: the default hop is the engine's, which
 * claims its own lane as soon as a protection domain is made on the context. */
#define HAND_HOP 12u

/* The rings' end-to-end flow control: none unless RDMANYK_E2E says (bit 0 the transmit ring, bit 1 the
 * receive ring, as the claim's field). The engine asks 3; a lane driven by hand has asked 0 so far, and
 * the AMD stall's probes need both. */
static uint32_t hand_e2e(void)
{
	const char *s = getenv("RDMANYK_E2E");

	return s ? (uint32_t)strtoul(s, NULL, 0) & 3u : 0;
}

static int lane_claim(struct lane *l, struct ibv_context *ctx, uint32_t hop, uint32_t ring)
{
	struct rdmany_tb_claim c = { .hdr = { .cmd = RDMANY_TB_CMD_CLAIM }, .ring_size = ring,
				     .hop_out = hop ? hop : HAND_HOP, .hop_in = hop ? hop : HAND_HOP,
				     .e2e = hand_e2e() };

	memset(l, 0, sizeof(*l));
	l->ctx = ctx;
	return rdmany_cmd(ctx, &c, sizeof(c), &l->info, sizeof(l->info));
}

static uint8_t *slot_ptr(struct lane *l, int tx, uint32_t slot)
{
	uint32_t per = l->info.chunk_bytes / RDMANY_TB_FRAME;

	return (tx ? l->txb : l->rxb)[slot / per] + (size_t)(slot % per) * RDMANY_TB_FRAME;
}

static int post(struct lane *l, uint32_t ring, uint32_t slot, uint32_t word)
{
	struct rdmany_tb_post p = { .hdr = { .cmd = RDMANY_TB_CMD_POST, .lane = l->info.lane },
				    .ring = ring, .count = 1 };

	p.e[0].slot = slot;
	p.e[0].word = word;
	return rdmany_cmd(l->ctx, &p, offsetof(struct rdmany_tb_post, e) + sizeof(p.e[0]), NULL, 0);
}

static int post_rx_all(struct lane *l)
{
	struct rdmany_tb_post p = { .hdr = { .cmd = RDMANY_TB_CMD_POST, .lane = l->info.lane },
				    .ring = RDMANY_TB_RING_RX };
	uint32_t left = l->info.ring_size - 1, slot = 0, i;
	int ret = 0;

	while (left && !ret) {
		p.count = left < RDMANY_TB_POST_MAX ? left : RDMANY_TB_POST_MAX;
		for (i = 0; i < p.count; i++)
			p.e[i].slot = slot++;
		ret = rdmany_cmd(l->ctx, &p, offsetof(struct rdmany_tb_post, e) + p.count * sizeof(p.e[0]), NULL, 0);
		left -= p.count;
	}
	return ret;
}

/* ---- objs ----------------------------------------------------------------------------- */

static int attr_has(const char *dev, const char *attr, const char *text);

static int objs_init(struct ibv_qp *qp)
{
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_INIT, .port_num = 1 };

	return ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
}

static int objs_state(struct ibv_qp *qp, enum ibv_qp_state s)
{
	struct ibv_qp_attr a = { .qp_state = s };

	return ibv_modify_qp(qp, &a, IBV_QP_STATE);
}

/* a receive into the first 64 bytes of a region: it is only ever flushed here (the engine checks the scatter
 * list against its regions all the same) */
static int objs_recv(struct ibv_qp *qp, struct ibv_mr *mr, uint64_t id)
{
	struct ibv_sge sge = { .addr = (uintptr_t)mr->addr, .length = 64, .lkey = mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = id, .sg_list = &sge, .num_sge = 1 }, *bad = NULL;

	return ibv_post_recv(qp, &wr, &bad);
}

static struct ibv_mr *objs_region(struct ibv_pd *pd)
{
	void *buf = aligned_alloc(4096, 4096);
	struct ibv_mr *mr = buf ? ibv_reg_mr(pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE) : NULL;

	if (!mr)
		free(buf);
	return mr;
}

static void objs_region_free(struct ibv_mr *mr)
{
	void *buf;

	if (!mr)
		return;
	buf = mr->addr;
	ibv_dereg_mr(mr);
	free(buf);
}

/* Up to `max` completions of `cq` within `ms`, then one more poll to see that nothing follows: how many came
 * (a negative poll counts as none), and in *more what the last poll gave. */
static int objs_poll(struct ibv_cq *cq, struct ibv_wc *wc, int max, int ms, int *more)
{
	int got = 0, n, k;

	for (k = 0; k < ms && got < max; k++) {
		n = ibv_poll_cq(cq, max - got, wc + got);
		if (n > 0)
			got += n;
		else
			usleep(1000);
	}
	*more = ibv_poll_cq(cq, 1, wc + max);
	return got;
}

/* The completions in wc are flush errors of receives of `qp`, with the ids of `ids` in that order (`ordered`),
 * or in any order. */
static int objs_flushed(const struct ibv_wc *wc, int n, struct ibv_qp *qp, const uint64_t *ids, int ordered)
{
	int i, j, seen = 0;

	for (i = 0; i < n; i++) {
		if (wc[i].status != IBV_WC_WR_FLUSH_ERR || wc[i].opcode != IBV_WC_RECV || wc[i].qp_num != qp->qp_num)
			return 0;
		for (j = 0; j < n && wc[i].wr_id != ids[j]; j++)
			;
		if (j == n || (ordered && j != i) || (seen & (1 << j)))
			return 0;
		seen |= 1 << j;
	}
	return 1;
}

/*
 * A queue pair moved to the error state before it ever had a peer, on a context that has no engine (no queue
 * pair of it was given a peer): verbs flushes the receives posted before and after the transition, in the
 * order posted, and RESET empties the queue. The completions come from the provider's glue; nothing of the
 * cable is touched.
 */
static void objs_flush_no_engine(struct ibv_context *ctx, struct ibv_pd *pd, const struct ibv_qp_init_attr *ia)
{
	static const uint64_t ids[3] = { 11, 12, 13 };
	struct ibv_qp_init_attr fa = *ia;
	struct ibv_wc wc[8];
	struct ibv_mr *mr = objs_region(pd);
	struct ibv_cq *cq;
	struct ibv_qp *qp = NULL;
	int n, more, ret;

	cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	fa.send_cq = fa.recv_cq = cq;
	if (cq && mr)
		qp = ibv_create_qp(pd, &fa);
	EXPECT(qp != NULL, "no engine: a region, a completion queue and a queue pair of their own%s%s", qp ? "" : ": ",
	       qp ? "" : strerror(errno));
	if (!qp)
		goto out;
	ret = objs_init(qp);
	if (!ret)
		ret = objs_recv(qp, mr, ids[0]);
	if (!ret)
		ret = objs_recv(qp, mr, ids[1]);
	n = ibv_poll_cq(cq, 4, wc);
	EXPECT(ret == 0 && n == 0, "no engine: INIT, two receives posted (%d), nothing completes (%d)", ret, n);
	ret = objs_state(qp, IBV_QPS_ERR);
	EXPECT(ret == 0, "no engine: to the error state (%d)", ret);
	ret = objs_recv(qp, mr, ids[2]);
	EXPECT(ret == 0, "no engine: a receive posted in the error state is accepted (%d)", ret);
	n = objs_poll(cq, wc, 3, 200, &more);
	EXPECT(n == 3 && more == 0 && objs_flushed(wc, 3, qp, ids, 1),
	       "no engine: three flush completions of its receives, ids 11, 12, 13 in that order, and nothing more "
	       "(%d: %llu %llu %llu, status %d; then %d)", n, n > 0 ? (unsigned long long)wc[0].wr_id : 0ull,
	       n > 1 ? (unsigned long long)wc[1].wr_id : 0ull, n > 2 ? (unsigned long long)wc[2].wr_id : 0ull,
	       n > 0 ? (int)wc[0].status : -1, more);
	ret = objs_recv(qp, mr, 14);
	EXPECT(ret == 0, "no engine: one more receive posted in the error state, and not polled (%d)", ret);
	ret = objs_state(qp, IBV_QPS_RESET);
	n = objs_poll(cq, wc, 1, 50, &more);
	EXPECT(ret == 0 && n == 0, "no engine: to RESET (%d): its flush completion is gone with the queue, nothing "
	       "comes in 50 ms (%d)", ret, n);
	ret = objs_recv(qp, mr, 15);
	EXPECT(ret == EINVAL, "no engine: in RESET a receive is refused again (%d)", ret);
	ret = objs_init(qp);
	if (!ret)
		ret = objs_state(qp, IBV_QPS_ERR);
	n = objs_poll(cq, wc, 1, 50, &more);
	EXPECT(ret == 0 && n == 0, "no engine: INIT and the error state again (%d): nothing of before comes back (%d)",
	       ret, n);
	EXPECT(ibv_destroy_qp(qp) == 0, "no engine: destroy_qp");
	{
		/* A queue made for two completions and three receives to flush: no poll gives more than the queue
		 * holds, whatever room the caller offers (the engine's queue answers so; the glue's own flush
		 * must too), and the third comes with the next poll. */
		static const uint64_t ids2[3] = { 31, 32, 33 };
		struct ibv_cq *cq2 = ibv_create_cq(ctx, 2, NULL, NULL, 0);
		struct ibv_qp *qp2 = NULL;

		fa.send_cq = fa.recv_cq = cq2;
		if (cq2)
			qp2 = ibv_create_qp(pd, &fa);
		EXPECT(qp2 != NULL, "no engine, a queue of two: the queue and a queue pair%s%s", qp2 ? "" : ": ",
		       qp2 ? "" : strerror(errno));
		if (qp2) {
			ret = objs_init(qp2);
			for (n = 0; !ret && n < 3; n++)
				ret = objs_recv(qp2, mr, ids2[n]);
			if (!ret)
				ret = objs_state(qp2, IBV_QPS_ERR);
			n = ret ? -1 : ibv_poll_cq(cq2, 4, wc);
			EXPECT(n == 2 && objs_flushed(wc, 2, qp2, ids2, 1), "no engine, a queue of two: three receives "
			       "flushed, a poll with room for four gives two, ids 31 and 32 (%d; set-up %d)", n, ret);
			n = objs_poll(cq2, wc, 1, 200, &more);
			EXPECT(n == 1 && more == 0 && wc[0].wr_id == 33 && wc[0].status == IBV_WC_WR_FLUSH_ERR,
			       "no engine, a queue of two: the next poll gives the third, id 33, and nothing follows "
			       "(%d: %llu; then %d)", n, n > 0 ? (unsigned long long)wc[0].wr_id : 0ull, more);
			EXPECT(ibv_destroy_qp(qp2) == 0, "no engine, a queue of two: destroy_qp");
		}
		if (cq2)
			EXPECT(ibv_destroy_cq(cq2) == 0, "no engine, a queue of two: destroy_cq");
	}
out:
	if (cq)
		EXPECT(ibv_destroy_cq(cq) == 0, "no engine: destroy_cq");
	objs_region_free(mr);
}

/*
 * A second process's queue pair on a lane that another process holds: its ready-to-receive is refused (the lane
 * is busy). The system's record went to ready-to-receive first, and verbs has no way back from there but the
 * error state: the queue pair must read as failed and its receives be flushed, those posted before the refusal
 * and after, in the order posted; never a queue pair that reads as healthy with nothing behind it. This is the
 * second process ("rdmany_devtest objs-refused <dev>", started by objs once it holds the lane: a program of its own,
 * not a fork that goes on, which would carry the first process's engine with it). 0, or what to exit with.
 */
static int cmd_objs_refused(const char *devname)
{
	static const uint64_t ids[3] = { 21, 22, 23 };
	struct ibv_context *ctx = open_dev(devname);
	struct ibv_qp_init_attr fa = { .qp_type = IBV_QPT_UC,
		.cap = { .max_send_wr = 32, .max_recv_wr = 32, .max_send_sge = 1, .max_recv_sge = 1 } }, qi;
	struct ibv_qp_attr qa, rtr;
	const int mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN;
	struct ibv_wc wc[8];
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_mr *mr;
	struct ibv_qp *qp = NULL;
	int n, more, ret;

	if (!ctx)
		return 3;
	memset(&rtr, 0, sizeof(rtr));
	rtr.qp_state = IBV_QPS_RTR;
	rtr.path_mtu = IBV_MTU_1024;
	rtr.dest_qp_num = 77;
	rtr.ah_attr.is_global = 1;
	rtr.ah_attr.port_num = 1;
	rtr.ah_attr.grh.sgid_index = 1;
	rtr.ah_attr.grh.hop_limit = 1;
	if (ibv_query_gid(ctx, 1, 1, &rtr.ah_attr.grh.dgid))
		return 3;
	pd = ibv_alloc_pd(ctx);
	cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	mr = pd ? objs_region(pd) : NULL;
	fa.send_cq = fa.recv_cq = cq;
	if (pd && cq && mr)
		qp = ibv_create_qp(pd, &fa);
	EXPECT(qp != NULL, "second process: a context, a region, a completion queue and a queue pair of its own%s%s",
	       qp ? "" : ": ", qp ? "" : strerror(errno));
	if (!qp)
		return 1;
	ret = objs_init(qp);
	if (!ret)
		ret = objs_recv(qp, mr, ids[0]);
	if (!ret)
		ret = objs_recv(qp, mr, ids[1]);
	EXPECT(ret == 0, "second process: INIT, two receives posted (%d)", ret);
	ret = ibv_modify_qp(qp, &rtr, mask);
	EXPECT(ret != 0, "second process: ready-to-receive on a lane another process holds is refused (%d: %s)", ret,
	       ret ? strerror(ret) : "taken");
	memset(&qa, 0, sizeof(qa));
	ret = ibv_query_qp(qp, &qa, IBV_QP_STATE, &qi);
	EXPECT(ret == 0 && qa.qp_state == IBV_QPS_ERR, "second process: after the refusal the queue pair reads the "
	       "error state, not ready-to-receive (state %d)", ret ? -1 : (int)qa.qp_state);
	ret = objs_recv(qp, mr, ids[2]);
	EXPECT(ret == 0, "second process: a receive posted after the refusal is accepted (%d)", ret);
	n = objs_poll(cq, wc, 3, 200, &more);
	EXPECT(n == 3 && more == 0 && objs_flushed(wc, 3, qp, ids, 1),
	       "second process: three flush completions of its receives, ids 21, 22, 23 in that order, and nothing "
	       "more (%d: %llu %llu %llu, status %d; then %d)", n, n > 0 ? (unsigned long long)wc[0].wr_id : 0ull,
	       n > 1 ? (unsigned long long)wc[1].wr_id : 0ull, n > 2 ? (unsigned long long)wc[2].wr_id : 0ull,
	       n > 0 ? (int)wc[0].status : -1, more);
	EXPECT(ibv_destroy_qp(qp) == 0, "second process: destroy_qp");
	EXPECT(ibv_destroy_cq(cq) == 0, "second process: destroy_cq");
	objs_region_free(mr);
	EXPECT(ibv_dealloc_pd(pd) == 0, "second process: dealloc_pd");
	EXPECT(ibv_close_device(ctx) == 0, "second process: close_device");
	return bad ? 1 : 0;
}

/*
 * The context gets its engine (a queue pair of it is given a peer) after these were made, before it: `h` was
 * moved to the error state and its two receives are flush completions the glue holds, not polled; `e` is in
 * INIT with one receive and is moved to the error state once the engine is there. The engine gives both
 * queue pairs' flush completions, each once and in the order posted, and those of receives posted after.
 */
struct objs_late {
	struct ibv_mr *mr;
	struct ibv_cq *cq;
	struct ibv_qp *h, *e;
};

static int objs_late_make(struct objs_late *l, struct ibv_context *ctx, struct ibv_pd *pd,
			  const struct ibv_qp_init_attr *ia)
{
	struct ibv_qp_init_attr fa = *ia;
	int ret = -1;

	memset(l, 0, sizeof(*l));
	l->mr = objs_region(pd);
	l->cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	fa.send_cq = fa.recv_cq = l->cq;
	if (l->mr && l->cq && (l->h = ibv_create_qp(pd, &fa)) && (l->e = ibv_create_qp(pd, &fa)))
		ret = 0;
	if (!ret)
		ret = objs_init(l->h);
	if (!ret)
		ret = objs_recv(l->h, l->mr, 21);
	if (!ret)
		ret = objs_recv(l->h, l->mr, 22);
	if (!ret)
		ret = objs_state(l->h, IBV_QPS_ERR);
	if (!ret)
		ret = objs_init(l->e);
	if (!ret)
		ret = objs_recv(l->e, l->mr, 31);
	EXPECT(ret == 0, "engine later: two queue pairs, one in the error state with two receives held as flush "
	       "completions, not polled, one in INIT with a receive (%d)", ret);
	return ret;
}

static void objs_late_check(struct objs_late *l)
{
	static const uint64_t hids[2] = { 21, 22 }, h3[1] = { 23 }, eids[1] = { 31 };
	struct ibv_wc wc[8];
	int n, more, ret;

	n = objs_poll(l->cq, wc, 2, 1000, &more);
	EXPECT(n == 2 && more == 0 && objs_flushed(wc, 2, l->h, hids, 1),
	       "engine later: the two flush completions the glue held come from the engine, once, ids 21 and 22 in that "
	       "order (%d: %llu %llu, then %d)", n, n > 0 ? (unsigned long long)wc[0].wr_id : 0ull,
	       n > 1 ? (unsigned long long)wc[1].wr_id : 0ull, more);
	ret = objs_recv(l->h, l->mr, 23);
	n = objs_poll(l->cq, wc, 1, 1000, &more);
	EXPECT(ret == 0 && n == 1 && more == 0 && objs_flushed(wc, 1, l->h, h3, 1),
	       "engine later: a receive posted after is flushed by the engine (%d: %d, then %d)", ret, n, more);
	ret = objs_state(l->e, IBV_QPS_ERR);
	n = objs_poll(l->cq, wc, 1, 1000, &more);
	EXPECT(ret == 0 && n == 1 && more == 0 && objs_flushed(wc, 1, l->e, eids, 1),
	       "engine later: the queue pair left in INIT, to the error state now: its twin is made in that state and "
	       "its receive flushed (%d: %d, then %d)", ret, n, more);
	ret = objs_state(l->h, IBV_QPS_RESET);
	n = objs_poll(l->cq, wc, 1, 50, &more);
	EXPECT(ret == 0 && n == 0, "engine later: back to RESET (%d), nothing more (%d)", ret, n);
}

static void objs_late_free(struct objs_late *l)
{
	int ret = 0;

	if (l->e)
		ret |= ibv_destroy_qp(l->e);
	if (l->h)
		ret |= ibv_destroy_qp(l->h);
	if (l->cq)
		ret |= ibv_destroy_cq(l->cq);
	objs_region_free(l->mr);
	EXPECT(ret == 0, "engine later: its queue pairs and completion queue destroyed");
}

static int cmd_objs(const char *devname, int nobody, int nopeer)
{
	static const size_t sizes[] = { 4096, 65536, 2u << 20, 64u << 20, 1u << 30 };
	struct ibv_context *ctx;
	struct ibv_device_attr da;
	struct ibv_port_attr pa;
	struct objs_late late;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	unsigned int i;
	int ret, late_ok = 0;

	if (nobody) {
		struct rlimit rl = { 1 << 20, 1 << 20 };

		if (setrlimit(RLIMIT_MEMLOCK, &rl) || setgroups(0, NULL) || setgid(65534) || setuid(65534)) {
			printf("cannot become nobody: %s\n", strerror(errno));
			return 2;
		}
		printf("as uid %d, locked-memory limit 1 MiB\n", getuid());
	}
	setenv("RDMANY_PEER_WAIT_MS", "600", 0);	/* how long a send waits for a peer that never comes */
	ctx = open_dev(devname);
	if (!ctx)
		return 2;
	EXPECT(ibv_query_device(ctx, &da) == 0, "query_device: max_qp %d max_cq %d max_mr %d fw %s", da.max_qp,
	       da.max_cq, da.max_mr, da.fw_ver);
	EXPECT(ibv_query_port(ctx, 1, &pa) == 0, "query_port: state %d mtu %d gids %d lid %d link_layer %d",
	       pa.state, pa.active_mtu, pa.gid_tbl_len, pa.lid, pa.link_layer);
	EXPECT(pa.max_msg_sz && pa.max_msg_sz <= 16773120u, "the port's largest message is one the engine carries: %u bytes",
	       pa.max_msg_sz);
	pd = ibv_alloc_pd(ctx);
	EXPECT(pd != NULL, "alloc_pd");
	if (!pd)
		return 1;
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		void *mem = mmap(NULL, sizes[i], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		struct ibv_mr *mr;
		int over = nobody && sizes[i] > (1u << 20);

		if (mem == MAP_FAILED) {
			printf("skip %zu bytes: no memory\n", sizes[i]);
			continue;
		}
		memset(mem, 1, sizes[i] < (64u << 20) ? sizes[i] : (64u << 20));
		mr = ibv_reg_mr(pd, mem, sizes[i], IBV_ACCESS_LOCAL_WRITE);
		if (over)
			EXPECT(!mr && errno == ENOMEM, "a region of %zu bytes above the locked-memory limit is refused (%s)",
			       sizes[i], mr ? "accepted" : strerror(errno));
		else
			EXPECT(mr != NULL, "reg_mr %zu bytes%s%s", sizes[i], mr ? "" : ": ", mr ? "" : strerror(errno));
		if (mr) {
			EXPECT(mr->lkey != 0, "  lkey %u rkey %u", mr->lkey, mr->rkey);
			EXPECT(ibv_dereg_mr(mr) == 0, "  dereg_mr");
		}
		munmap(mem, sizes[i]);
	}
	for (i = 0; i < 64; i++) {
		cq = ibv_create_cq(ctx, 64, NULL, NULL, 0);
		if (!cq || ibv_destroy_cq(cq))
			break;
	}
	EXPECT(i == 64, "64 completion queues created and destroyed (%u)", i);
	cq = ibv_create_cq(ctx, 64, NULL, NULL, 0);
	EXPECT(cq != NULL, "create_cq");
	if (cq) {
		static const int refused[] = { IBV_QPT_UD, IBV_QPT_RAW_PACKET };
		const char *rcv = getenv("RDMANY_RC");
		int rc_off = rcv && !strcmp(rcv, "off");
		struct ibv_qp_init_attr ia = { .send_cq = cq, .recv_cq = cq, .qp_type = IBV_QPT_UC,
			.cap = { .max_send_wr = 32, .max_recv_wr = 32, .max_send_sge = 1, .max_recv_sge = 1 } };
		struct ibv_qp_attr a;

		for (i = 0; i < 2; i++) {
			struct ibv_qp_init_attr ra = ia;

			ra.qp_type = refused[i];
			qp = ibv_create_qp(pd, &ra);
			EXPECT(!qp && errno == EOPNOTSUPP, "queue pair type %d is refused (%s)", refused[i],
			       qp ? "accepted" : strerror(errno));
		}
		{
			/* reliable connected (first stage: ordered, acknowledged, fail-stop) is accepted,
			 * unless the provider is told to refuse it */
			struct ibv_qp_init_attr ra = ia;

			ra.qp_type = IBV_QPT_RC;
			qp = ibv_create_qp(pd, &ra);
			if (rc_off)
				EXPECT(!qp && errno == EOPNOTSUPP, "reliable connected is refused with RDMANY_RC=off (%s)",
				       qp ? "accepted" : strerror(errno));
			else
				EXPECT(qp != NULL, "create_qp, reliable connected%s%s", qp ? "" : ": ", qp ? "" : strerror(errno));
			if (qp)
				EXPECT(ibv_destroy_qp(qp) == 0, "destroy_qp (reliable)");
		}
		qp = ibv_create_qp(pd, &ia);
		EXPECT(qp != NULL, "create_qp, unreliable connected%s%s", qp ? "" : ": ", qp ? "" : strerror(errno));
		if (qp) {
			struct ibv_qp_init_attr qi;
			union ibv_gid gid;

			printf("      queue pair number %u, inline %u\n", qp->qp_num, ia.cap.max_inline_data);
			{
				/* a receive may be posted from INIT on, not before */
				struct ibv_sge rsge = { 0 };
				struct ibv_recv_wr rwr = { .sg_list = &rsge, .num_sge = 1 }, *rbad = NULL;

				ret = ibv_post_recv(qp, &rwr, &rbad);
				EXPECT(ret == EINVAL, "a receive on a queue pair in RESET is refused (%d)", ret);
			}
			memset(&a, 0, sizeof(a));
			a.qp_state = IBV_QPS_INIT;
			a.port_num = 1;
			EXPECT(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
					     IBV_QP_ACCESS_FLAGS) == 0, "modify to INIT");
			memset(&a, 0, sizeof(a));
			a.qp_state = IBV_QPS_RTS;
			EXPECT(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN) != 0,
			       "INIT to ready-to-send in one step is refused");
			EXPECT(ibv_query_gid(ctx, 1, 1, &gid) == 0, "query_gid 1");
			{
				/* what a consumer written for RoCE asks: the entry with its type. Ours are typed
				 * as InfiniBand's (the port declares no protocol), never RoCE. */
				struct ibv_gid_entry ge;
				struct ibv_comp_channel *ch;
				struct ibv_cq *ecq;

				memset(&ge, 0, sizeof(ge));
				ret = ibv_query_gid_ex(ctx, 1, 1, &ge, 0);
				EXPECT(ret == 0 && !memcmp(&ge.gid, &gid, sizeof(gid)) && ge.gid_type == IBV_GID_TYPE_IB,
				       "query_gid_ex 1: rc %d, type %u (0: InfiniBand's, 1 and 2: RoCE)", ret, ge.gid_type);
				/* a completion channel is the kernel's object; a completion queue bound to one is
				 * accepted and can be armed (what an event then means: rdmany_devtest events) */
				ch = ibv_create_comp_channel(ctx);
				EXPECT(ch != NULL, "create_comp_channel");
				ecq = ch ? ibv_create_cq(ctx, 16, NULL, ch, 0) : NULL;
				EXPECT(ecq != NULL, "a completion queue with a completion channel%s%s", ecq ? "" : ": ",
				       ecq ? "" : strerror(errno));
				if (ecq) {
					EXPECT(ibv_req_notify_cq(ecq, 0) == 0, "req_notify_cq");
					EXPECT(ibv_destroy_cq(ecq) == 0, "destroy_cq, armed");
				}
				if (ch)
					EXPECT(ibv_destroy_comp_channel(ch) == 0, "destroy_comp_channel");
			}
			memset(&a, 0, sizeof(a));
			a.qp_state = IBV_QPS_RTR;
			a.path_mtu = IBV_MTU_1024;
			a.dest_qp_num = 77;
			a.ah_attr.is_global = 1;
			a.ah_attr.port_num = 1;
			a.ah_attr.grh.sgid_index = 1;
			a.ah_attr.grh.dgid = gid;
			a.ah_attr.grh.hop_limit = 1;
			/* receives of a queue pair moved to the error state before the context has an engine */
			objs_flush_no_engine(ctx, pd, &ia);
			if (!nopeer)
				late_ok = objs_late_make(&late, ctx, pd, &ia) == 0;
			/* Until a queue pair is given its peer nothing of the cable is held: no lane, no path,
			 * no frame. Nobody is at the other end here: the transition is taken all the same (an
			 * application's two ends reach it one after the other), the lane is claimed, and the
			 * queue pair waits for its peer's first frame, with whatever is posted to it. */
			EXPECT(attr_has(devname, "lanes", "owner rdmany_devtest") == 0,
			       "with a queue pair in INIT (and regions made before) this process holds no lane");
			if (nopeer) {
				/* on a real position with nobody listening: stop before anything is claimed,
				 * enabled or sent */
				EXPECT(ibv_destroy_qp(qp) == 0, "destroy_qp (never given a peer)");
				goto no_peer;
			}
			ret = ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN);
			EXPECT(ret == 0, "modify to ready-to-receive with nobody at the other end: %s",
			       ret ? strerror(ret) : "taken");
			EXPECT(attr_has(devname, "lanes", "owner rdmany_devtest") == 1,
			       "the lane is claimed when the queue pair is given its peer");
			if (late_ok)
				objs_late_check(&late);
			if (!nopeer)
				objs_late_free(&late);
			if (ret == 0) {
				/* this process holds the lane now: what a second process's queue pair reads when
				 * its ready-to-receive is refused for that */
				int st = 0;
				pid_t pid;

				fflush(stdout);
				pid = fork();
				if (!pid) {
					execl("/proc/self/exe", "rdmany_devtest", "objs-refused", devname, (char *)NULL);
					_exit(127);
				}
				if (pid > 0)
					waitpid(pid, &st, 0);
				EXPECT(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "a second process's queue pair, "
				       "refused at ready-to-receive, reads as failed and has its receives flushed (child %s %d)",
				       pid > 0 && WIFEXITED(st) ? "status" : "ended otherwise:", pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : st);
			}
			memset(&a, 0, sizeof(a));
			EXPECT(ibv_query_qp(qp, &a, IBV_QP_STATE | IBV_QP_DEST_QPN | IBV_QP_CAP, &qi) == 0 &&
			       a.qp_state == IBV_QPS_RTR && a.dest_qp_num == 77,
			       "query_qp (the kernel's twin): state %d, peer %u, inline %u", a.qp_state, a.dest_qp_num,
			       qi.cap.max_inline_data);
			memset(&a, 0, sizeof(a));
			a.qp_state = IBV_QPS_RTS;
			EXPECT(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN) == 0, "modify to ready-to-send");
			{
				void *buf = aligned_alloc(4096, 4096);
				struct ibv_mr *mr = buf ? ibv_reg_mr(pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE) : NULL;
				struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = 64, .lkey = mr ? mr->lkey : 0 };
				struct ibv_send_wr wr = { .wr_id = 1, .sg_list = &sge, .num_sge = 1,
					.opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED }, *badwr = NULL;

				struct ibv_wc wc;
				int polled = 0, k;

				/* a send with nobody at the other end waits in the engine, as its peer may
				 * still come: accepted, and no completion; then, after the bound on that wait
				 * (30 s by default, 600 ms here), the queue pair fails and the send with it */
				ret = mr ? ibv_post_send(qp, &wr, &badwr) : -1;
				for (k = 0; mr && k < 200 && !polled; k++) {
					polled = ibv_poll_cq(cq, 1, &wc);
					usleep(1000);
				}
				EXPECT(ret == 0 && polled == 0, "a send with nobody at the other end: %s, %s",
				       ret > 0 ? strerror(ret) : ret ? "no region" : "accepted",
				       polled ? "and a completion" : "no completion in 200 ms");
				for (k = 0; mr && k < 3000 && !polled; k++) {
					polled = ibv_poll_cq(cq, 1, &wc);
					usleep(1000);
				}
				EXPECT(polled == 1 && wc.status == IBV_WC_WR_FLUSH_ERR && wc.wr_id == 1,
				       "after the bound on the wait the send fails (%s, status %d)",
				       polled ? "a completion" : "no completion in 3 s", polled ? (int)wc.status : -1);
				if (mr)
					ibv_dereg_mr(mr);
				free(buf);
			}
			EXPECT(ibv_destroy_qp(qp) == 0, "destroy_qp");
		}
no_peer:
		EXPECT(ibv_destroy_cq(cq) == 0, "destroy_cq");
	}
	EXPECT(ibv_dealloc_pd(pd) == 0, "dealloc_pd");
	EXPECT(ibv_close_device(ctx) == 0, "close");
	return bad ? 1 : 0;
}

/* ---- claim, fork, busy ---------------------------------------------------------------- */

static int cmd_claim(const char *devname, int argc, char **argv)
{
	struct ibv_context *ctx = open_dev(devname);
	struct lane l;
	uint32_t hop = 0;
	int hold = 0, paths = 0, objs = 0, frame = 0, i, ret;

	if (!ctx)
		return 2;
	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "hold") && i + 1 < argc)
			hold = atoi(argv[++i]);
		else if (!strcmp(argv[i], "paths"))
			paths = 1;
		else if (!strcmp(argv[i], "frame"))
			frame = 1;
		else if (!strcmp(argv[i], "objs") && i + 1 < argc)
			objs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "hop") && i + 1 < argc)
			hop = atoi(argv[++i]);
	}
	ret = lane_claim(&l, ctx, hop, 0);
	EXPECT(ret == 0, "claim: %s", ret ? strerror(-ret) : "done");
	if (ret)
		return 1;
	printf("      lane %u%s: rings %u/%u of %u, wire hops %u out %u in, state %u\n", l.info.lane,
	       l.info.adopted ? " (adopted)" : "", l.info.tx_ring, l.info.rx_ring, l.info.ring_size, l.info.hop_out,
	       l.info.hop_in, l.info.state);
	ret = lane_map(&l, PROT_READ);
	EXPECT(ret == 0, "mappings: status, descriptors, %u+%u buffer chunks%s%s", l.info.tx_chunks, l.info.rx_chunks,
	       ret ? ": " : "", ret ? strerror(-ret) : "");
	EXPECT(mmap(NULL, l.dsz, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->cmd_fd, l.info.keys.tx_desc) == MAP_FAILED,
	       "a writable mapping of the descriptors is refused at level 0");
	EXPECT(lane_cmd(&l, RDMANY_TB_CMD_START, NULL) == 0, "start");
	if (!l.info.adopted)
		EXPECT(post_rx_all(&l) == 0, "%u receive descriptors posted", l.info.ring_size - 1);
	if (paths)
		EXPECT((ret = lane_cmd(&l, RDMANY_TB_CMD_PATHS, NULL)) == 0, "paths%s%s", ret ? ": " : "",
		       ret ? strerror(-ret) : "");
	if (paths && frame) {
		/* one frame toward the peer, as strand gives it: all a QUIET lane may send */
		ret = post(&l, RDMANY_TB_RING_TX, 0, 1000 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT));
		EXPECT(ret == 0, "one frame given to the controller%s%s", ret ? ": " : "", ret ? strerror(-ret) : "");
	}
	EXPECT(lane_cmd(&l, RDMANY_TB_CMD_INFO, &l.info) == 0, "info: state %u, status page says %u, link_alive %u, e2e %u",
	       l.info.state, l.status ? l.status->state : 0, l.status ? l.status->link_alive : 0, l.info.e2e);
	if (objs) {
		/* objects left alive on purpose: a protection domain, a completion queue, a queue pair (never
		 * given a peer), and a region of `objs` MiB with every page touched */
		struct ibv_pd *pd = ibv_alloc_pd(ctx);
		struct ibv_cq *cq = ibv_create_cq(ctx, 64, NULL, NULL, 0);
		struct ibv_qp_init_attr ia = { .send_cq = cq, .recv_cq = cq, .qp_type = IBV_QPT_UC,
			.cap = { .max_send_wr = 32, .max_recv_wr = 32, .max_send_sge = 1, .max_recv_sge = 1 } };
		struct ibv_qp *qp = pd && cq ? ibv_create_qp(pd, &ia) : NULL;
		size_t len = (size_t)objs << 20;
		void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		struct ibv_mr *mr = NULL;

		if (mem != MAP_FAILED) {
			memset(mem, 1, len);
			mr = pd ? ibv_reg_mr(pd, mem, len, IBV_ACCESS_LOCAL_WRITE) : NULL;
		}
		EXPECT(pd && cq && qp && mr, "objects alive: protection domain, completion queue, queue pair %u, a region of %d MiB",
		       qp ? qp->qp_num : 0, objs);
	}
	if (hold) {
		printf("holding the lane for %d s (pid %d)\n", hold, getpid());
		fflush(stdout);
		sleep(hold);
	}
	EXPECT(lane_cmd(&l, RDMANY_TB_CMD_RELEASE, NULL) == 0, "release");
	ibv_close_device(ctx);
	return bad ? 1 : 0;
}

/* strand: claim a lane, enable its paths, give the controller one frame to send, and leave. Toward an end
 * that takes nothing (no lane there, or a cable pulled) on a controller that keeps such frames queued, the
 * lane is then left parked with a transmit descriptor pending: the starting point of the lost-lane trials.
 * One frame only: it is all a QUIET lane may send. */
static int cmd_strand(const char *devname)
{
	struct ibv_context *ctx = open_dev(devname);
	struct lane l;
	int ret;

	if (!ctx)
		return 2;
	ret = lane_claim(&l, ctx, 0, 0);
	EXPECT(ret == 0, "claim: %s%s", ret ? strerror(-ret) : "done", !ret && l.info.adopted ? " (adopted)" : "");
	if (ret)
		return 1;
	EXPECT(lane_map(&l, PROT_READ | PROT_WRITE) == 0 || lane_map(&l, PROT_READ) == 0, "mappings");
	EXPECT(lane_cmd(&l, RDMANY_TB_CMD_START, NULL) == 0, "start");
	if (!l.info.adopted)
		EXPECT(post_rx_all(&l) == 0, "receive descriptors posted");
	EXPECT((ret = lane_cmd(&l, RDMANY_TB_CMD_PATHS, NULL)) == 0, "paths%s%s", ret ? ": " : "", ret ? strerror(-ret) : "");
	ret = post(&l, RDMANY_TB_RING_TX, 0, 1000 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT));
	EXPECT(ret == 0, "one frame given to the controller%s%s", ret ? ": " : "", ret ? strerror(-ret) : "");
	usleep(200000);
	EXPECT(lane_cmd(&l, RDMANY_TB_CMD_INFO, &l.info) == 0, "info");
	printf("      leaving with %u transmit descriptor%s pending\n", l.info.tx_pending, l.info.tx_pending == 1 ? "" : "s");
	ibv_close_device(ctx);		/* no release: as a process that ends */
	return bad ? 1 : 0;
}

static int cmd_fork(const char *devname)
{
	struct ibv_context *ctx = open_dev(devname);
	struct lane l;
	pid_t pid;
	int st, ret;

	if (!ctx)
		return 2;
	ret = lane_claim(&l, ctx, 0, 0);
	EXPECT(ret == 0 && lane_map(&l, PROT_READ) == 0, "claim and map");
	if (ret)
		return 1;
	pid = fork();
	if (!pid) {
		/* the buffer is mapped writable in the parent: a child must not have it at all */
		l.txb[0][0] = 1;
		_exit(0);
	}
	waitpid(pid, &st, 0);
	EXPECT(WIFSIGNALED(st), "a forked child's store into the lane's buffer ends it with signal %d",
	       WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	pid = fork();
	if (!pid) {
		volatile uint32_t w = l.txd[0].word;

		(void)w;
		_exit(0);
	}
	waitpid(pid, &st, 0);
	EXPECT(WIFSIGNALED(st), "a forked child's read of the descriptor ring ends it with signal %d",
	       WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	lane_cmd(&l, RDMANY_TB_CMD_RELEASE, NULL);
	ibv_close_device(ctx);
	return bad ? 1 : 0;
}

static int cmd_busy(const char *devname)
{
	struct ibv_context *ctx = open_dev(devname);
	struct lane l, l2;
	pid_t pid;
	int st, ret;

	if (!ctx)
		return 2;
	ret = lane_claim(&l, ctx, 0, 0);
	EXPECT(ret == 0, "first claim");
	pid = fork();
	if (!pid) {
		struct ibv_context *c2 = open_dev(devname);

		if (!c2)
			_exit(3);
		ret = lane_claim(&l2, c2, 0, 0);
		_exit(ret == -EBUSY ? 0 : 4);
	}
	waitpid(pid, &st, 0);
	EXPECT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a second process's claim of the same wire hops is refused as busy");
	ret = lane_claim(&l2, ctx, 13, 0);
	EXPECT(ret == 0, "the same context claims a second lane on other wire hops%s%s", ret ? ": " : "",
	       ret ? strerror(-ret) : "");
	lane_cmd(&l, RDMANY_TB_CMD_RELEASE, NULL);
	ibv_close_device(ctx);		/* the second lane goes with the context */
	return bad ? 1 : 0;
}

/* ---- loop: frames across a software cable -------------------------------------------- */

static int teardown(struct ibv_context *ctx, uint32_t hop);

/* does the device's attribute contain the text? -1: cannot read */
static int attr_has(const char *dev, const char *attr, const char *text)
{
	char path[256], buf[4096];
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/%s", dev, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	return strstr(buf, text) != NULL;
}

static int wait_done(struct rdmany_tb_desc *d, uint32_t idx)
{
	int i;

	for (i = 0; i < 2000; i++) {
		if (__atomic_load_n(&d[idx].word, __ATOMIC_ACQUIRE) & RDMANY_TB_D_DONE)
			return 0;
		usleep(1000);
	}
	return -ETIMEDOUT;
}

static void fill(uint8_t *p, uint32_t len, uint32_t seed)
{
	uint32_t i;

	for (i = 0; i < len; i++)
		p[i] = (uint8_t)(seed * 131 + i * 7);
}

static int check(const uint8_t *p, uint32_t len, uint32_t seed)
{
	uint32_t i;

	for (i = 0; i < len; i++)
		if (p[i] != (uint8_t)(seed * 131 + i * 7))
			return -1;
	return 0;
}

static int cmd_loop(const char *na, const char *nb)
{
	struct ibv_context *ca = open_dev(na), *cb = open_dev(nb);
	struct rdmany_tb_unlock u;
	struct lane a, b;
	uint32_t word = 1000 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT), rxi_a = 0, rxi_b = 0, n;
	int ret;

	if (!ca || !cb)
		return 2;
	teardown(ca, 0);		/* what an earlier trial may have left kept or parked */
	teardown(cb, 0);
	EXPECT(lane_claim(&a, ca, 0, 64) == 0 && lane_claim(&b, cb, 0, 64) == 0, "two claims");
	EXPECT(lane_map(&a, PROT_READ) == 0 && lane_map(&b, PROT_READ) == 0, "mapped");
	EXPECT(lane_cmd(&a, RDMANY_TB_CMD_START, NULL) == 0 && lane_cmd(&b, RDMANY_TB_CMD_START, NULL) == 0, "started");
	EXPECT(post_rx_all(&a) == 0 && post_rx_all(&b) == 0, "receive descriptors posted");
	EXPECT(post(&a, RDMANY_TB_RING_TX, 0, word) == -ENOTCONN, "a frame before the paths is refused");
	EXPECT(lane_cmd(&a, RDMANY_TB_CMD_PATHS, NULL) == 0 && lane_cmd(&b, RDMANY_TB_CMD_PATHS, NULL) == 0, "paths");
	EXPECT(a.status->state == RDMANY_TB_ST_QUIET, "a is QUIET");
	u = (struct rdmany_tb_unlock){ .hdr = { .cmd = RDMANY_TB_CMD_UNLOCK, .lane = a.info.lane },
				       .key = RDMANY_TB_UNLOCK_DESC };
	ret = rdmany_cmd(ca, &u, sizeof(u), &a.info, sizeof(a.info));
	EXPECT(ret == -ENOTCONN, "a QUIET lane cannot be unlocked (%d)", ret);

	/* level 0, QUIET: one frame each way, payload checked */
	/* (that a second frame is refused while the first is outstanding is the model's to show: here the
	 * first one may already have left) */
	fill(slot_ptr(&a, 1, 0), 1000, 1);
	EXPECT(post(&a, RDMANY_TB_RING_TX, 0, word) == 0, "a's first frame");
	EXPECT(wait_done(b.rxd, rxi_b) == 0, "it arrives at b");
	EXPECT((b.rxd[rxi_b].word & RDMANY_TB_D_LEN_MASK) == 1000 && check(slot_ptr(&b, 0, rxi_b), 1000, 1) == 0,
	       "length and payload");
	rxi_b++;
	EXPECT(lane_cmd(&b, RDMANY_TB_CMD_HEARD, &b.info) == 0 && b.info.state == RDMANY_TB_ST_HEARD, "b is HEARD");
	fill(slot_ptr(&b, 1, 0), 1000, 2);
	EXPECT(post(&b, RDMANY_TB_RING_TX, 0, word) == 0, "b's answer");
	EXPECT(wait_done(a.rxd, rxi_a) == 0 && check(slot_ptr(&a, 0, rxi_a), 1000, 2) == 0, "it arrives at a, payload");
	rxi_a++;
	EXPECT(lane_cmd(&a, RDMANY_TB_CMD_HEARD, &a.info) == 0 && a.info.state == RDMANY_TB_ST_HEARD, "a is HEARD");

	/* level 0, HEARD: a burst */
	for (n = 0; n < 40; n++) {
		fill(slot_ptr(&a, 1, 1 + n), 1000, 10 + n);
		ret = post(&a, RDMANY_TB_RING_TX, 1 + n, word);
		if (ret)
			break;
	}
	EXPECT(n == 40, "40 frames posted by the kernel (%u, %d)", n, ret);
	for (n = 0; n < 40; n++, rxi_b++)
		if (wait_done(b.rxd, rxi_b) || check(slot_ptr(&b, 0, rxi_b), 1000, 10 + n))
			break;
	EXPECT(n == 40, "40 frames arrived with their payload (%u)", n);

	/* level 1: the process writes descriptors, the kernel the index */
	ret = rdmany_cmd(ca, &u, sizeof(u), &a.info, sizeof(a.info));
	EXPECT(ret == 0, "unlock of the descriptors once HEARD (%d): transmit head %u tail %u", ret, a.info.tx_head,
	       a.info.tx_tail);
	if (!ret) {
		struct rdmany_tb_kick k = { .hdr = { .cmd = RDMANY_TB_CMD_KICK, .lane = a.info.lane },
					    .ring = RDMANY_TB_RING_TX };
		uint32_t head = a.info.tx_head;
		struct rdmany_tb_desc *wtxd;

		EXPECT(post(&a, RDMANY_TB_RING_TX, 50, word) == -EPERM, "the kernel no longer writes a's descriptors");
		wtxd = map(&a, a.info.keys.tx_desc, a.dsz, PROT_READ | PROT_WRITE);
		EXPECT(wtxd != NULL, "the descriptors can now be mapped writable");
		if (wtxd) {
			fill(slot_ptr(&a, 1, 50), 1000, 99);
			wtxd[head].addr = a.info.tx_dma[0] + 50ull * RDMANY_TB_FRAME;	/* device addresses came with the key */
			wtxd[head].time = 0;
			__atomic_store_n(&wtxd[head].word, word | RDMANY_TB_D_POSTED, __ATOMIC_RELEASE);
			k.index = (head + 1) % a.info.ring_size;
			EXPECT(rdmany_cmd(ca, &k, sizeof(k), NULL, 0) == 0, "kick");
			EXPECT(wait_done(b.rxd, rxi_b) == 0 && check(slot_ptr(&b, 0, rxi_b), 1000, 99) == 0,
			       "a frame whose descriptor the process wrote arrives, payload");
			rxi_b++;
			head = k.index;

			/* level 2: the index too */
			u.key = RDMANY_TB_UNLOCK_REGS;
			ret = rdmany_cmd(ca, &u, sizeof(u), &a.info, sizeof(a.info));
			EXPECT(ret == 0, "unlock of the registers (%d)", ret);
			a.txreg = map(&a, a.info.keys.tx_regs, a.info.page_size, PROT_READ | PROT_WRITE);
			EXPECT(a.txreg != NULL, "the register page can now be mapped writable");
			if (!ret && a.txreg) {
				fill(slot_ptr(&a, 1, 51), 1000, 100);
				wtxd[head].addr = a.info.tx_dma[0] + 51ull * RDMANY_TB_FRAME;
				__atomic_store_n(&wtxd[head].word, word | RDMANY_TB_D_POSTED, __ATOMIC_RELEASE);
				head = (head + 1) % a.info.ring_size;
				a.txreg[(a.info.tx_reg_off + 8) / 4] = head << 16;
				EXPECT(wait_done(b.rxd, rxi_b) == 0 && check(slot_ptr(&b, 0, rxi_b), 1000, 100) == 0,
				       "a frame sent with no system call arrives, payload");
				rxi_b++;
			}
		}
	}
	b.txreg = mmap(NULL, b.info.page_size, PROT_READ | PROT_WRITE, MAP_SHARED, cb->cmd_fd, b.info.keys.tx_regs);
	EXPECT(b.txreg == MAP_FAILED, "b, which holds no key, cannot map its register page writable");
	b.rxreg = map(&b, b.info.keys.rx_regs, b.info.page_size, PROT_READ);
	EXPECT(b.rxreg != NULL, "b can map its register page for reading");
	if (b.rxreg)
		printf("      b's receive index word reads 0x%08x\n", b.rxreg[(b.info.rx_reg_off + 8) / 4]);

	/* a "dies" with b still alive, and with a region registered while it wrote its descriptors itself:
	 * the pages must stay pinned until the receive ring has turned, and b's frames must keep
	 * draining into a's sink */
	{
		struct ibv_pd *pd = ibv_alloc_pd(ca);
		size_t len = 32u << 20;
		void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		struct ibv_mr *mr = pd && mem != MAP_FAILED ? ibv_reg_mr(pd, mem, len, IBV_ACCESS_LOCAL_WRITE) : NULL;

		EXPECT(mr != NULL, "a registers 32 MiB");
		lane_unmap(&a);
		EXPECT(ibv_close_device(ca) == 0, "a's context is closed with the region and the lane alive");
		ca = NULL;
		EXPECT(attr_has(na, "lanes", "orphans 1 ") == 1, "the region's pages are kept under a's parked lane");
	}
	for (n = 0; n < 200; n++) {
		ret = post(&b, RDMANY_TB_RING_TX, 1 + n % 32, word);
		if (ret == -EAGAIN) {
			usleep(60000);
			ret = post(&b, RDMANY_TB_RING_TX, 1 + n % 32, word);
		}
		if (ret)
			break;
	}
	EXPECT(n == 200, "b sent 200 frames toward the lane a left (%u, %d)", n, ret);
	usleep(200000);
	EXPECT(lane_cmd(&b, RDMANY_TB_CMD_INFO, &b.info) == 0 && b.info.tx_pending == 0,
	       "b's transmit ring is empty (%u pending)", b.info.tx_pending);
	EXPECT(attr_has(na, "lanes", "orphans 0 ") == 1, "and released once the receive ring has turned");
	EXPECT(lane_cmd(&b, RDMANY_TB_CMD_RELEASE, NULL) == 0, "b released");
	ibv_close_device(cb);
	return bad ? 1 : 0;
}

/* root: tear down a lane nobody owns (kept or parked), named by its wire hops */
static int teardown(struct ibv_context *ctx, uint32_t hop)
{
	struct rdmany_tb_teardown t = { .hdr = { .cmd = RDMANY_TB_CMD_TEARDOWN },
					.hop_out = hop ? hop : HAND_HOP, .hop_in = hop ? hop : HAND_HOP };

	return rdmany_cmd(ctx, &t, sizeof(t), NULL, 0);
}

static int cmd_teardown(const char *devname, uint32_t hop)
{
	struct ibv_context *ctx = open_dev(devname);
	int ret;

	if (!ctx)
		return 2;
	ret = teardown(ctx, hop);
	printf("teardown of the ownerless lane on wire hop %u: %s\n", hop ? hop : HAND_HOP,
	       ret ? strerror(-ret) : "done");
	ibv_close_device(ctx);
	return ret && ret != -ENOENT ? 1 : 0;
}

/* ---- share: several contexts of one process on a device --------------------------------- */

struct end {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	struct ibv_mr *mr;
	uint8_t *buf;
	struct ibv_port_attr pa;
	union ibv_gid gid;
};

static int attr_count(const char *dev, const char *attr, const char *text)
{
	char path[256], buf[4096], *p;
	FILE *f;
	size_t n;
	int c = 0;

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/%s", dev, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	for (p = buf; (p = strstr(p, text)); p += strlen(text))
		c++;
	return c;
}

static enum ibv_qp_type g_end_type = IBV_QPT_UC;

static int end_open(struct end *e, const char *dev)
{
	struct ibv_qp_init_attr ia = { .qp_type = g_end_type,
		.cap = { .max_send_wr = 16, .max_recv_wr = 16, .max_send_sge = 1, .max_recv_sge = 1 } };
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_INIT, .port_num = 1 };

	memset(e, 0, sizeof(*e));
	e->ctx = open_dev(dev);
	if (!e->ctx)
		return -1;
	e->pd = ibv_alloc_pd(e->ctx);
	e->cq = ibv_create_cq(e->ctx, 64, NULL, NULL, 0);
	e->buf = aligned_alloc(4096, 8192);
	if (!e->pd || !e->cq || !e->buf)
		return -1;
	e->mr = ibv_reg_mr(e->pd, e->buf, 8192, IBV_ACCESS_LOCAL_WRITE);
	ia.send_cq = ia.recv_cq = e->cq;
	e->qp = ibv_create_qp(e->pd, &ia);
	if (!e->mr || !e->qp)
		return -1;
	if (ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
		return -1;
	return ibv_query_port(e->ctx, 1, &e->pa) || ibv_query_gid(e->ctx, 1, 1, &e->gid) ? -1 : 0;
}

static int end_connect_to(struct end *e, uint32_t qpn, uint16_t lid, const union ibv_gid *gid);

static int end_connect(struct end *e, const struct end *peer)
{
	return end_connect_to(e, peer->qp->qp_num, peer->pa.lid, &peer->gid);
}

static int end_connect_to(struct end *e, uint32_t qpn, uint16_t lid, const union ibv_gid *gid)
{
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_RTR, .path_mtu = IBV_MTU_1024, .dest_qp_num = qpn,
		.max_dest_rd_atomic = 1, .min_rnr_timer = 12,
		.ah_attr = { .dlid = lid, .port_num = 1, .is_global = 1,
			     .grh = { .dgid = *gid, .sgid_index = 1, .hop_limit = 1 } } };
	int ret;

	if (getenv("RDMANY_DEVTEST_DLID0"))	/* as a consumer written for RoCE addresses its peer: by GID alone */
		a.ah_attr.dlid = 0;
	ret = ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
			    (g_end_type == IBV_QPT_RC ? IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER : 0));

	if (ret)
		return ret;
	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	if (g_end_type == IBV_QPT_RC) {
		a.timeout = 14;
		a.retry_cnt = 7;
		a.rnr_retry = 7;
		a.max_rd_atomic = 1;
		return ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
				     IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC);
	}
	return ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN);
}

/* One message of 1,000 bytes from one end to the other, content checked. 0, or what went wrong. */
static int end_xfer(struct end *from, struct end *to, uint8_t seed)
{
	struct ibv_sge rs = { .addr = (uintptr_t)to->buf + 4096, .length = 4096, .lkey = to->mr->lkey };
	struct ibv_recv_wr rwr = { .wr_id = 7, .sg_list = &rs, .num_sge = 1 }, *rbad;
	struct ibv_sge ss = { .addr = (uintptr_t)from->buf, .length = 1000, .lkey = from->mr->lkey };
	struct ibv_send_wr swr = { .wr_id = 9, .sg_list = &ss, .num_sge = 1, .opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED }, *sbad;
	struct ibv_wc wc;
	int sent = 0, got = 0, i;

	for (i = 0; i < 1000; i++)
		from->buf[i] = (uint8_t)(seed + i * 7);
	memset(to->buf + 4096, 0, 4096);
	if (ibv_post_recv(to->qp, &rwr, &rbad))
		return 1;
	if (ibv_post_send(from->qp, &swr, &sbad))
		return 2;
	for (i = 0; i < 2000000 && !(sent && got); i++) {
		if (ibv_poll_cq(from->cq, 1, &wc) == 1) {
			if (wc.status != IBV_WC_SUCCESS)
				return 3;
			if (wc.wr_id == 9)
				sent = 1;
		}
		if (ibv_poll_cq(to->cq, 1, &wc) == 1) {
			if (wc.status != IBV_WC_SUCCESS || wc.wr_id != 7 || wc.byte_len != 1000 || wc.qp_num != to->qp->qp_num)
				return 4;
			got = 1;
		}
		if (i > 1000)
			usleep(1);
	}
	if (!sent || !got)
		return 5;
	for (i = 0; i < 1000; i++)
		if (to->buf[4096 + i] != (uint8_t)(seed + i * 7))
			return 6;
	return 0;
}

static void end_close(struct end *e)
{
	if (e->qp)
		ibv_destroy_qp(e->qp);
	if (e->mr)
		ibv_dereg_mr(e->mr);
	if (e->cq)
		ibv_destroy_cq(e->cq);
	if (e->pd)
		ibv_dealloc_pd(e->pd);
	if (e->ctx)
		ibv_close_device(e->ctx);
	free(e->buf);
	memset(e, 0, sizeof(*e));
}

/* One process opens each end of a software cable twice. The two contexts of a device share its lanes:
 * one claim, whatever the number of contexts, and the lanes outlive the context that came first. How many
 * lanes one claim takes is the provider's choice (the striped back end holds two ring pairs by default since
 * the lanes work; RDMANY_LANES=- holds one): the set the first pair claimed is the set that must stay. */
static int cmd_share(const char *da, const char *db)
{
	struct end a1, a2, b1, b2;
	int ret, na, nb;

	EXPECT(end_open(&a1, da) == 0 && end_open(&a2, da) == 0 && end_open(&b1, db) == 0 && end_open(&b2, db) == 0,
	       "two contexts on each device, each with a region and a queue pair in INIT");
	if (bad)
		return 1;
	EXPECT(a1.qp->qp_num != a2.qp->qp_num && a1.mr->lkey != a2.mr->lkey,
	       "numbers and keys differ between the contexts of a device (queue pairs %u and %u, keys %u and %u)",
	       a1.qp->qp_num, a2.qp->qp_num, a1.mr->lkey, a2.mr->lkey);
	EXPECT(attr_count(da, "lanes", "owner rdmany_devtest") == 0, "no lane held before a queue pair is given its peer");
	EXPECT((ret = end_connect(&a1, &b1)) == 0 && (ret = end_connect(&b1, &a1)) == 0, "first pair connected%s%s",
	       ret ? ": " : "", ret ? strerror(ret) : "");
	na = attr_count(da, "lanes", "owner rdmany_devtest");
	nb = attr_count(db, "lanes", "owner rdmany_devtest");
	EXPECT(na >= 1 && na == nb, "one set of lanes claimed on each device (%d and %d)", na, nb);
	EXPECT((ret = end_connect(&a2, &b2)) == 0 && (ret = end_connect(&b2, &a2)) == 0, "second pair connected%s%s",
	       ret ? ": " : "", ret ? strerror(ret) : "");
	EXPECT(attr_count(da, "lanes", "owner rdmany_devtest") == na && attr_count(db, "lanes", "owner rdmany_devtest") == nb,
	       "still the same lanes on each device: the second context shares them");
	EXPECT((ret = end_xfer(&a1, &b1, 1)) == 0, "a message on the first pair, checked (%d)", ret);
	EXPECT((ret = end_xfer(&b1, &a1, 2)) == 0, "and back (%d)", ret);
	EXPECT((ret = end_xfer(&a2, &b2, 3)) == 0, "a message on the second pair, checked (%d)", ret);
	EXPECT((ret = end_xfer(&b2, &a2, 4)) == 0, "and back (%d)", ret);
	end_close(&a1);
	end_close(&b1);
	EXPECT(attr_count(da, "lanes", "owner rdmany_devtest") == na,
	       "the contexts that came first are closed: the lanes are still held");
	EXPECT((ret = end_xfer(&a2, &b2, 5)) == 0, "the second pair still carries a message (%d)", ret);
	EXPECT((ret = end_xfer(&b2, &a2, 6)) == 0, "and back (%d)", ret);
	end_close(&a2);
	end_close(&b2);
	EXPECT(attr_count(da, "lanes", "owner rdmany_devtest") == 0 && attr_count(db, "lanes", "owner rdmany_devtest") == 0,
	       "the last contexts are closed: no lane has this process as its owner");
	return bad ? 1 : 0;
}

/* ---- rclike: what a consumer written for rdma-core's reliable queue pairs asks ---------------- */

#define RCL_CHUNK	(256u * 1024)	/* its send and receive size */
#define RCL_DEPTH	24		/* its ring of posted receives */

struct rcl_end {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *scq, *rcq;
	struct ibv_qp *qp;
	uint8_t *tx, *rx;
	struct ibv_mr *tx_mr, *rx_mr;
	union ibv_gid gid;
	uint32_t inline_max;
	uint32_t chunk;		/* receive size and number: llama.cpp's unless rcl_open_sized said otherwise */
	int depth;
};

static int rcl_post_rx(struct rcl_end *e, int i)
{
	struct ibv_sge sge = { .addr = (uintptr_t)e->rx + (size_t)i * e->chunk, .length = e->chunk, .lkey = e->rx_mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = (uint64_t)i, .sg_list = &sge, .num_sge = 1 }, *bad;

	return ibv_post_recv(e->qp, &wr, &bad);
}

static int rcl_open_sized(struct rcl_end *e, const char *dev, int depth, uint32_t chunk)
{
	struct ibv_qp_init_attr ia = { .qp_type = IBV_QPT_RC,
		.cap = { .max_send_wr = 4, .max_recv_wr = (uint32_t)depth + 4, .max_send_sge = 1, .max_recv_sge = 1,
			 .max_inline_data = 256 } };
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_INIT, .port_num = 1,
		.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_LOCAL_WRITE };
	int i;

	memset(e, 0, sizeof(*e));
	e->depth = depth;
	e->chunk = chunk;
	if (!(e->ctx = open_dev(dev)) || !(e->pd = ibv_alloc_pd(e->ctx)))
		return 1;
	e->scq = ibv_create_cq(e->ctx, 16, NULL, NULL, 0);		/* two queues, and no channel */
	e->rcq = ibv_create_cq(e->ctx, depth + 4, NULL, NULL, 0);
	if (!e->scq || !e->rcq)
		return 2;
	ia.send_cq = e->scq;
	ia.recv_cq = e->rcq;
	if (!(e->qp = ibv_create_qp(e->pd, &ia)))
		return 3;
	e->inline_max = ia.cap.max_inline_data;
	e->tx = aligned_alloc(4096, RCL_CHUNK);
	e->rx = aligned_alloc(4096, (size_t)depth * chunk);
	if (!e->tx || !e->rx)
		return 4;
	e->tx_mr = ibv_reg_mr(e->pd, e->tx, RCL_CHUNK, IBV_ACCESS_LOCAL_WRITE);
	e->rx_mr = ibv_reg_mr(e->pd, e->rx, (size_t)depth * chunk, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
	if (!e->tx_mr || !e->rx_mr || ibv_query_gid(e->ctx, 1, 1, &e->gid))
		return 5;
	if (ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
		return 6;
	for (i = 0; i < depth; i++)
		if (rcl_post_rx(e, i))
			return 7;
	return 0;
}

static int rcl_open(struct rcl_end *e, const char *dev)
{
	return rcl_open_sized(e, dev, RCL_DEPTH, RCL_CHUNK);
}

static int rcl_connect(struct rcl_end *e, const struct rcl_end *peer)
{
	/* addressed by GID alone, no LID: as on RoCE */
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_RTR, .path_mtu = IBV_MTU_4096, .dest_qp_num = peer->qp->qp_num,
		.rq_psn = peer->qp->qp_num & 0xffffff, .max_dest_rd_atomic = 1, .min_rnr_timer = 1,
		.ah_attr = { .is_global = 1, .dlid = 0, .port_num = 1,
			     .grh = { .dgid = peer->gid, .hop_limit = 1, .sgid_index = 1 } } };
	int ret = ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
				IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER);

	if (ret)
		return ret;
	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	a.timeout = 14;
	a.retry_cnt = 7;
	a.rnr_retry = 7;
	a.sq_psn = e->qp->qp_num & 0xffffff;
	a.max_rd_atomic = 1;
	return ibv_modify_qp(e->qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN |
			     IBV_QP_MAX_QP_RD_ATOMIC);
}

/* One message of `len` bytes: inline with no key when it fits, else from the registered buffer; the send's
 * completion is waited for (on a reliable queue pair: the peer took it) while the receiver's queue is
 * polled, the content checked, the receive slot posted again. 0, or what went wrong. */
static int rcl_xfer(struct rcl_end *from, struct rcl_end *to, uint32_t len, uint8_t seed)
{
	struct ibv_sge sge = { .addr = (uintptr_t)from->tx, .length = len, .lkey = from->tx_mr->lkey };
	struct ibv_send_wr wr = { .wr_id = 99, .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED }, *bad;
	struct ibv_wc wc;
	uint8_t small[256];
	uint32_t i;
	int sent = 0, got = -1, n;

	if (len <= from->inline_max) {
		for (i = 0; i < len; i++)
			small[i] = (uint8_t)(seed + i);
		sge.addr = (uintptr_t)small;
		sge.lkey = 0;				/* inline data carries no key */
		wr.send_flags |= IBV_SEND_INLINE;
	} else {
		for (i = 0; i < len; i++)
			from->tx[i] = (uint8_t)(seed + i);
	}
	if (ibv_post_send(from->qp, &wr, &bad))
		return 1;
	for (n = 0; n < 5000000 && !(sent && got >= 0); n++) {
		if (ibv_poll_cq(from->scq, 1, &wc) == 1) {
			if (wc.status != IBV_WC_SUCCESS || wc.wr_id != 99)
				return 2;
			sent = 1;
		}
		if (ibv_poll_cq(to->rcq, 1, &wc) == 1) {
			if (wc.status != IBV_WC_SUCCESS || wc.byte_len != len || wc.wr_id >= (uint64_t)to->depth)
				return 3;
			got = (int)wc.wr_id;
		}
	}
	if (!sent || got < 0)
		return 4;
	for (i = 0; i < len; i++)
		if (to->rx[(size_t)got * to->chunk + i] != (uint8_t)(seed + i))
			return 5;
	return rcl_post_rx(to, got) ? 6 : 0;
}

static void rcl_close(struct rcl_end *e)
{
	if (e->tx_mr)
		ibv_dereg_mr(e->tx_mr);
	if (e->rx_mr)
		ibv_dereg_mr(e->rx_mr);
	if (e->qp)
		ibv_destroy_qp(e->qp);
	if (e->scq)
		ibv_destroy_cq(e->scq);
	if (e->rcq)
		ibv_destroy_cq(e->rcq);
	if (e->pd)
		ibv_dealloc_pd(e->pd);
	if (e->ctx)
		ibv_close_device(e->ctx);
	free(e->tx);
	free(e->rx);
}

/* The calls llama.cpp's reliable transport makes (its sizes, its attributes, its order), except the
 * completion channel, which this provider does not serve yet: everything else it asks of a device. */
static int cmd_rclike(const char *da, const char *db)
{
	struct rcl_end a, b;
	int ret, i;

	EXPECT((ret = rcl_open(&a, da)) == 0, "one end: two completion queues, a reliable queue pair with 4 sends, %d receives and 256 B inline, a %u KiB and a %u MiB region, %d receives of %u KiB posted in INIT (%d)",
	       RCL_DEPTH + 4, RCL_CHUNK >> 10, (RCL_DEPTH * RCL_CHUNK) >> 20, RCL_DEPTH, RCL_CHUNK >> 10, ret);
	EXPECT((ret = rcl_open(&b, db)) == 0, "the other end (%d)", ret);
	if (bad)
		return 1;
	EXPECT(a.inline_max >= 256, "inline size given: %u", a.inline_max);
	EXPECT((ret = rcl_connect(&a, &b)) == 0 && (ret = rcl_connect(&b, &a)) == 0,
	       "ready-to-receive with the peer named by its GID alone (no LID), then ready-to-send with timeout 14, retry 7, receiver-not-ready retry 7%s%s",
	       ret ? ": " : "", ret ? strerror(ret) : "");
	EXPECT((ret = rcl_xfer(&a, &b, 200, 1)) == 0, "200 bytes inline, no key (%d)", ret);
	EXPECT((ret = rcl_xfer(&b, &a, 256, 2)) == 0, "256 bytes inline the other way (%d)", ret);
	EXPECT((ret = rcl_xfer(&a, &b, RCL_CHUNK, 3)) == 0, "a full chunk of %u KiB (%d)", RCL_CHUNK >> 10, ret);
	for (i = 0, ret = 0; i < 60 && !ret; i++)
		ret = rcl_xfer(i & 1 ? &b : &a, i & 1 ? &a : &b, i % 7 ? RCL_CHUNK : 1000 + (uint32_t)i, (uint8_t)(10 + i));
	EXPECT(ret == 0, "sixty more messages both ways, the receive ring going round more than once (%d at message %d)", ret, i);
	rcl_close(&a);
	rcl_close(&b);
	return bad ? 1 : 0;
}

/* A reliable send posted before the peer exists, toward an end whose library does not acknowledge (an
 * older one: RDMANY_TEST_NO_TAKEN=<its end>): through the provider nothing of the cable is opened before
 * a queue pair is given its peer, so this order is possible here and not in the engine's own tests. The
 * send must not complete before the peer is there, and must never complete as a success. `old_end` 0: the
 * control, both ends acknowledge and the send succeeds once the peer has taken the message. */
static int cmd_rcold(const char *da, const char *db, const char *old_end, int silent)
{
	struct ibv_sge sge;
	struct ibv_send_wr wr = { .wr_id = 77, .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED }, *bad_wr;
	struct rcl_end a, b;
	struct ibv_wc wc, rwc;
	int ret, i, n, done = 0, got = 0;
	int old = atoi(old_end);

	if (old)
		setenv("RDMANY_TEST_NO_TAKEN", old_end, 1);
	EXPECT((ret = rcl_open(&a, da)) == 0 && (ret = rcl_open(&b, db)) == 0, "two reliable queue pairs made, neither given its peer (%d)", ret);
	if (bad)
		return 1;
	ret = ibv_modify_qp(a.qp, &(struct ibv_qp_attr){ .qp_state = IBV_QPS_RTR, .path_mtu = IBV_MTU_4096,
		.dest_qp_num = b.qp->qp_num, .rq_psn = 1, .max_dest_rd_atomic = 1, .min_rnr_timer = 1,
		.ah_attr = { .is_global = 1, .port_num = 1, .grh = { .dgid = b.gid, .hop_limit = 1, .sgid_index = 1 } } },
		IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
		IBV_QP_MIN_RNR_TIMER);
	if (!ret)
		ret = ibv_modify_qp(a.qp, &(struct ibv_qp_attr){ .qp_state = IBV_QPS_RTS, .timeout = 14, .retry_cnt = 7,
			.rnr_retry = 7, .sq_psn = 1, .max_rd_atomic = 1 },
			IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
	EXPECT(ret == 0, "the first end is ready-to-send while the other end has opened nothing of the cable");
	memset(a.tx, 0x5a, 500);
	sge = (struct ibv_sge){ .addr = (uintptr_t)a.tx, .length = 500, .lkey = a.tx_mr->lkey };
	EXPECT(ibv_post_send(a.qp, &wr, &bad_wr) == 0, "a reliable send posted toward a peer that is not there yet");
	for (i = 0, n = 0; i < 300 && n == 0; i++) {
		n = ibv_poll_cq(a.scq, 1, &wc);
		usleep(1000);
	}
	EXPECT(n == 0, "the send did not complete before the peer was there%s", n ? " (IT DID)" : "");
	EXPECT((ret = rcl_connect(&b, &a)) == 0, "the other end is given its peer now (%d)", ret);
	if (silent) {
		/* The other end makes no call at all from here on, as a program that waits on something
		 * else would: its queue pair must come up all the same (the peer may send to it), and a
		 * reliable send to it completes only once it polls. */
		for (i = 0; i < 1000 && !done; i++) {
			done = ibv_poll_cq(a.scq, 1, &wc) == 1;
			usleep(1000);
		}
		if (old)
			EXPECT(done && wc.status != IBV_WC_SUCCESS,
			       "with the other end silent and not acknowledging, the send %s within a second (status %d)",
			       done ? "failed" : "did NOT complete", done ? (int)wc.status : -1);
		else
			EXPECT(!done, "with the other end silent the reliable send did not complete in a second%s",
			       done ? " (IT DID)" : "");
	}
	for (i = 0; i < 10000000 && !done; i++) {
		if (ibv_poll_cq(a.scq, 1, &wc) == 1)
			done = 1;
		else if (!got && ibv_poll_cq(b.rcq, 1, &rwc) == 1 && rwc.status == IBV_WC_SUCCESS)
			got = 1;	/* a flushed receive is no delivery */
	}
	if (old)
		/* <end> names the peer's end: the sender's queue pair fails. If it names the sender's own end
		 * the peer's queue pair fails instead and the send waits: either way it is never a success. */
		EXPECT(!(done && wc.status == IBV_WC_SUCCESS) && !got,
		       "with an end that does not acknowledge the send %s (status %d: %s); the message %s delivered",
		       !done ? "did not complete" : wc.status == IBV_WC_SUCCESS ? "COMPLETED AS A SUCCESS" : "completed as a failure",
		       done ? (int)wc.status : -1, done ? ibv_wc_status_str(wc.status) : "-", got ? "WAS" : "was not");
	else
		EXPECT(done && wc.status == IBV_WC_SUCCESS, "control, both ends acknowledge: the send %s (status %d)",
		       done ? "completed" : "never completed", done ? (int)wc.status : -1);
	rcl_close(&a);
	rcl_close(&b);
	return bad ? 1 : 0;
}

/* The eighth queue pair toward one peer: the engine's link carries seven per process and peer. Seven
 * connect and carry a message each; the eighth is refused at ready-to-receive, with ENOSPC and a line of
 * the provider's, its record reads the error state, and the seven go on working. */
static int cmd_eighth(const char *da, const char *db, int big)
{
	static struct rcl_end a[8], b[8];
	struct ibv_qp_init_attr qi;
	struct ibv_qp_attr qa;
	int ret = 0, i, n = 0, carried = 0;

	/* two receives of 4 KiB each, or with "big" llama.cpp's twenty-four of 256 KiB (6 MiB a queue pair) */
	for (i = 0; i < 8 && !ret; i++, n++)
		if ((ret = rcl_open_sized(&a[i], da, big ? RCL_DEPTH : 2, big ? RCL_CHUNK : 4096)) == 0)
			ret = rcl_open_sized(&b[i], db, big ? RCL_DEPTH : 2, big ? RCL_CHUNK : 4096);
	EXPECT(ret == 0, "eight queue pairs at each end, each in a context of its own (%d at number %d)", ret, n);
	if (bad)
		return 1;
	for (i = 0, ret = 0; i < 7 && !ret; i++)
		if ((ret = rcl_connect(&a[i], &b[i])) == 0)
			ret = rcl_connect(&b[i], &a[i]);
	EXPECT(ret == 0, "seven of them connected%s%s", ret ? ": " : "", ret ? strerror(ret) : "");
	ret = rcl_connect(&a[7], &b[7]);
	EXPECT(ret == ENOSPC, "the eighth is refused at ready-to-receive with ENOSPC (%d: %s)", ret, strerror(ret));
	memset(&qa, 0, sizeof(qa));
	ret = ibv_query_qp(a[7].qp, &qa, IBV_QP_STATE, &qi);
	EXPECT(ret == 0 && qa.qp_state == IBV_QPS_ERR, "and its record reads the error state (%d)", ret ? -1 : (int)qa.qp_state);
	if (big) {
		/* Seven times 6 MiB of posted receives is more than the 32 MiB a host receives into from one
		 * peer by default: the queue pairs whose receives found no room cannot be sent to until
		 * others' complete, and the engine says so after a second. Not a failure: what is shown. */
		for (i = 0; i < 7; i++) {
			ret = rcl_xfer(&a[i], &b[i], 1000 + (uint32_t)i, (uint8_t)i);
			carried += !ret;
			printf("      queue pair %d of 7, 6 MiB of receives posted: %s\n", i + 1,
			       ret == 0 ? "carried a message" : ret == 4 ? "its send waits (no room to receive into)" : "FAILED");
			if (ret != 0 && ret != 4) {
				bad++;
				printf("FAIL: queue pair %d: error %d\n", i + 1, ret);
			}
			if (ret == 4) {
				/* the receiver goes on polling for two seconds: the engine says after one
				 * that this queue pair's receives found no room */
				struct ibv_wc wc;
				int k;

				for (k = 0; k < 2000; k++) {
					ibv_poll_cq(b[i].rcq, 1, &wc);
					usleep(1000);
				}
			}
		}
		printf("      %d of 7 carried a message\n", carried);
	} else {
		for (i = 0, ret = 0; i < 7 && !ret; i++)
			ret = rcl_xfer(&a[i], &b[i], 1000 + (uint32_t)i, (uint8_t)i);
		EXPECT(ret == 0, "the seven each carry a message (%d at number %d)", ret, i);
	}
	for (i = 0; i < 8; i++) {
		rcl_close(&a[i]);
		rcl_close(&b[i]);
	}
	return bad ? 1 : 0;
}

/* ---- loss: the peer ends without a word ------------------------------------------------ */

static double now_s(void);

struct end_addr {
	uint32_t qpn;
	uint16_t lid;
	union ibv_gid gid;
};

static int end_send(struct end *e, uint64_t id)
{
	struct ibv_sge ss = { .addr = (uintptr_t)e->buf, .length = 500, .lkey = e->mr->lkey };
	struct ibv_send_wr swr = { .wr_id = id, .sg_list = &ss, .num_sge = 1, .opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED }, *sbad;

	return ibv_post_send(e->qp, &swr, &sbad);
}

static int end_recv(struct end *e, uint64_t id)
{
	struct ibv_sge rs = { .addr = (uintptr_t)e->buf + 4096, .length = 4096, .lkey = e->mr->lkey };
	struct ibv_recv_wr rwr = { .wr_id = id, .sg_list = &rs, .num_sge = 1 }, *rbad;

	return ibv_post_recv(e->qp, &rwr, &rbad);
}

static int end_poll(struct end *e, struct ibv_wc *wc, int ms)
{
	double end = now_s() + ms / 1000.0;
	int n;

	while ((n = ibv_poll_cq(e->cq, 1, wc)) == 0 && now_s() < end)
		;
	return n;
}

/* The end whose peer will be killed. Returns what the process exits with: 0 when, with the policy
 * "error", everything pending completed with the errors expected; with "abort" it never returns from its
 * polling (the provider stops the process), and 3 says it did. */
static int loss_x(const char *dev, int rd, int wr, int ready, int rc, int abort_policy)
{
	struct end_addr mine, theirs;
	struct ibv_wc wc;
	struct end e;
	int got_recv = 0, got_send = 0, bad_status = 0, said = 0, i, n;

	setenv("RDMANY_ON_LINK_LOSS", abort_policy ? "abort" : "error", 1);
	if (end_open(&e, dev))
		return 10;
	mine = (struct end_addr){ e.qp->qp_num, e.pa.lid, e.gid };
	if (write(wr, &mine, sizeof(mine)) != sizeof(mine) || read(rd, &theirs, sizeof(theirs)) != sizeof(theirs))
		return 11;
	if (end_connect_to(&e, theirs.qpn, theirs.lid, &theirs.gid))
		return 12;
	if (end_recv(&e, 50) || end_send(&e, 1))		/* the receive will never be met */
		return 13;
	if (end_poll(&e, &wc, 10000) != 1 || wc.status != IBV_WC_SUCCESS || wc.wr_id != 1)
		return 14;					/* the peer took the first message */
	for (i = 2; i < 4; i++)					/* it has receives posted and polls no more: */
		if (end_send(&e, (uint64_t)i))			/* sent, and on a reliable queue pair not taken */
			return 15;
	if (write(ready, "x", 1) != 1)
		return 16;
	/* the peer is killed now. Poll for whatever comes, for 15 s at most. */
	for (i = 0; i < 15000 && got_recv + got_send < (rc ? 3 : 1); i++) {
		n = end_poll(&e, &wc, 1);
		if (n != 1)
			continue;
		if (wc.wr_id == 50) {
			got_recv++;
			bad_status |= wc.status != IBV_WC_WR_FLUSH_ERR;
		} else if (rc && (wc.wr_id == 2 || wc.wr_id == 3)) {
			got_send++;
			bad_status |= wc.status != IBV_WC_RETRY_EXC_ERR;
		}
		if (bad_status && !said++)
			printf("      unexpected: request %llu completed with status %d (%s), %u bytes\n",
			       (unsigned long long)wc.wr_id, wc.status, ibv_wc_status_str(wc.status), wc.byte_len);
	}
	if (abort_policy)
		return 3;
	printf("      after the peer was killed: %d send%s completed as lost, the pending receive %s%s\n", got_send,
	       got_send == 1 ? "" : "s", got_recv ? "was flushed" : "did not complete", bad_status ? " (a status was not the one expected)" : "");
	n = end_send(&e, 9);					/* and what is posted after is flushed */
	i = n ? 0 : end_poll(&e, &wc, 5000);
	if (n || i != 1 || wc.wr_id != 9 || wc.status != IBV_WC_WR_FLUSH_ERR) {
		printf("      unexpected: a send posted after the failure: post %d, polled %d, request %llu, status %d\n",
		       n, i, i == 1 ? (unsigned long long)wc.wr_id : 0ull, i == 1 ? (int)wc.status : -1);
		bad_status = 1;
	}
	{
		/* a program that asks the state sees the error state: in the structure, and from the system */
		struct ibv_qp_init_attr qi;
		struct ibv_qp_attr qa;

		memset(&qa, 0, sizeof(qa));
		n = ibv_query_qp(e.qp, &qa, IBV_QP_STATE, &qi);
		printf("      the queue pair then reads: state %d in the library's structure, %d from the system (%d is the error state)\n",
		       e.qp->state, n ? -1 : (int)qa.qp_state, IBV_QPS_ERR);
		if (n || qa.qp_state != IBV_QPS_ERR || e.qp->state != IBV_QPS_ERR)
			return 5;
	}
	return got_recv == 1 && got_send == (rc ? 2 : 0) && !bad_status ? 0 : 4;
}

/* The end that is killed: it takes one message, posts receives, tells it is ready, and polls no more. */
static int loss_y(const char *dev, int rd, int wr)
{
	struct end_addr mine, theirs;
	struct ibv_wc wc;
	struct end e;
	int i;

	if (end_open(&e, dev))
		return 20;
	mine = (struct end_addr){ e.qp->qp_num, e.pa.lid, e.gid };
	if (read(rd, &theirs, sizeof(theirs)) != sizeof(theirs) || write(wr, &mine, sizeof(mine)) != sizeof(mine))
		return 21;
	for (i = 0; i < 4; i++)
		if (end_recv(&e, 60 + (uint64_t)i))
			return 22;
	if (end_connect_to(&e, theirs.qpn, theirs.lid, &theirs.gid))
		return 23;
	if (end_poll(&e, &wc, 10000) != 1 || wc.status != IBV_WC_SUCCESS)
		return 24;
	for (;;)
		pause();
}

/* A peer that ends without a word, on the software cable. With RDMANY_ON_LINK_LOSS=error the other end's
 * queue pair fails as verbs prescribes (a reliable one's sent and untaken messages complete as lost, the
 * rest is flushed) and its process goes on; with abort, the default, the provider stops that process with
 * a message. */
static int cmd_loss(const char *da, const char *db, const char *type, const char *policy)
{
	int rc = !strcmp(type, "rc"), abort_policy = strcmp(policy, "error") != 0;
	int x2y[2], y2x[2], ready[2], st = 0;
	pid_t x, y;
	char c;

	g_end_type = rc ? IBV_QPT_RC : IBV_QPT_UC;
	if (pipe(x2y) || pipe(y2x) || pipe(ready))
		return 2;
	fflush(stdout);
	y = fork();
	if (y == 0)
		_exit(loss_y(db, x2y[0], y2x[1]));
	x = fork();
	if (x == 0) {
		int r = loss_x(da, y2x[0], x2y[1], ready[1], rc, abort_policy);

		fflush(stdout);
		_exit(r);
	}
	close(ready[1]);
	if (read(ready[0], &c, 1) != 1) {
		kill(y, SIGKILL);
		waitpid(y, NULL, 0);
		waitpid(x, &st, 0);
		printf("FAIL: the two ends did not come up (the tested end: %s %d)\n", WIFEXITED(st) ? "exit" : "signal",
		       WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
		return 1;
	}
	usleep(100000);
	kill(y, SIGKILL);					/* the peer ends without a word */
	waitpid(y, NULL, 0);
	waitpid(x, &st, 0);
	if (abort_policy)
		EXPECT(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
		       "%s, the default policy: the process whose peer was killed was stopped by the provider (%s %d)",
		       rc ? "reliable" : "unreliable", WIFSIGNALED(st) ? "signal" : "exit",
		       WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
	else
		EXPECT(WIFEXITED(st) && WEXITSTATUS(st) == 0,
		       "%s, RDMANY_ON_LINK_LOSS=error: the queue pair failed as verbs prescribes and the process went on (%s %d)",
		       rc ? "reliable" : "unreliable", WIFSIGNALED(st) ? "signal" : "exit",
		       WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
	return bad ? 1 : 0;
}

/* ---- events: completion events on a channel -------------------------------------------- */

/*
 * The design (section 23 of the device's note, as amended on 2026-11-29: no tick, events are exact). A
 * queue made with a completion channel is armed by one store in the process. While it is armed the
 * provider's helper thread runs the engine's progress for it about once a millisecond and raises it, once,
 * then disarms it, when a completion is waiting in it; a queue on which nothing completes is never raised.
 * A consumer arms, polls once more and sleeps in poll() on the channel; on an event it reads it,
 * acknowledges it, arms again and polls.
 *
 * Two processes: X, the end under test (devA), and Y, its peer (devB), each with one channel and two
 * queues bound to it, one for sends and one for receives, as llama.cpp makes them, and a queue pair. X has
 * a second set (channel, two queues, queue pair) for case E7, which destroys it; Y has a second queue pair
 * on its own queues to face it. Y never arms: it polls, and does what X asks over a pipe. The cases run as
 * E5 (before anything is armed), E1, E2, E3, E4, E8 (X alone, on objects of its own), E7, and E6 last, since
 * it kills Y.
 *
 * The trial keeps a book of what it armed: it arms a queue only once the event of its last arming has been
 * read, so that every event read can be matched to one arming; an event for a queue the trial had not
 * armed fails the run at the end. An arming followed by a poll that takes a completion may still be raised
 * (the helper thread passed between the two): read later, that event is spurious, and the cases that count
 * events exactly drain the channel first.
 */

#define EV_SQ		0		/* a set's queue for sends */
#define EV_RQ		1		/* and for receives */
#define EV_SLOT		512u		/* one message's place in an end's buffer */
#define EV_MSG		256u		/* one message's length */
#define EV_RX		32u		/* receives kept posted on the first queue pair: slots 0 to 31 */
#define EV_RX2		2u		/* on X's second (E7): slots 32 and 33 */
#define EV_TX0		40u		/* the first of 16 send slots */
#define EV_BUF		(64u * EV_SLOT)
#define EV_ROUNDS	20

#define FAILF(...) do { bad++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static const char *const ev_qname[2] = { "send", "receive" };

struct ev_msg {
	uint64_t t_ns;			/* the sender's CLOCK_MONOTONIC, taken just before ibv_post_send */
	uint32_t seed;
	uint32_t len;
};

struct ev_set {
	struct ibv_comp_channel *ch;	/* NULL on Y's second set, which uses the first's queues */
	struct ibv_cq *cq[2];
	struct ibv_qp *qp;
	int tag[2];			/* each queue's cq_context: an event must give it back */
	int armed[2];			/* armed by the trial, and no event of it read since */
	unsigned int nread[2];		/* events of each queue the trial read (and acknowledged) */
};

struct ev_end {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_mr *mr;
	uint8_t *buf;
	struct ibv_port_attr pa;
	union ibv_gid gid;
	struct ev_set s[2];
	uint32_t tx_seq;
};

struct ev_addr {
	uint32_t qpn[2];
	uint16_t lid;
	union ibv_gid gid;
};

struct ev_cmd {
	uint32_t op, arg, n;
};

struct ev_reply {
	int32_t status;			/* 0: done as asked */
	int32_t tally;			/* before E6: the peer's own failures */
};

/* X's figures; ev_lost: a message or an answer is unaccounted for, and the cases after would be misread */
static unsigned int ev_events, ev_spurious, ev_unarmed;
static int ev_lost;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t ev_deadline(int ms)
{
	return now_ns() + (uint64_t)ms * 1000000u;
}

/* milliseconds left until `end`, rounded up: 0 only once it has passed */
static int ev_ms_left(uint64_t end)
{
	uint64_t t = now_ns();

	return t >= end ? 0 : (int)((end - t + 999999) / 1000000);
}

static int ev_cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* `len` bytes from a pipe within `ms`: 0, or -1 at the bound, at the pipe's end or on an error */
static int ev_get(int fd, void *buf, size_t len, int ms)
{
	uint64_t end = ev_deadline(ms);
	size_t got = 0;
	ssize_t n;

	while (got < len) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int left = ev_ms_left(end);

		if (!left || poll(&p, 1, left) <= 0)
			return -1;
		n = read(fd, (char *)buf + got, len - got);
		if (n <= 0)
			return -1;
		got += (size_t)n;
	}
	return 0;
}

static int ev_put(int fd, const void *buf, size_t len)
{
	return write(fd, buf, len) == (ssize_t)len ? 0 : -1;
}

static int ev_tell(int wr, uint32_t op, uint32_t arg, uint32_t n)
{
	struct ev_cmd c = { op, arg, n };

	if (!ev_put(wr, &c, sizeof(c)))
		return 0;
	FAILF("the peer could not be told what to do");
	ev_lost = 1;
	return -1;
}

/* Y's answer to the last command, within `ms`: its status, or -1 when none came (the ends are then out of
 * step, and the cases stop) */
static int ev_answer(int rd, struct ev_reply *rep, int ms, const char *what)
{
	if (!ev_get(rd, rep, sizeof(*rep), ms))
		return rep->status;
	FAILF("%s: the peer did not answer within %d ms", what, ms);
	ev_lost = 1;
	rep->status = -1;
	rep->tally = 0;
	return -1;
}

static int ev_post_recv(struct ev_end *e, struct ibv_qp *qp, uint32_t slot)
{
	struct ibv_sge sge = { .addr = (uintptr_t)e->buf + (size_t)slot * EV_SLOT, .length = EV_SLOT,
			       .lkey = e->mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = slot, .sg_list = &sge, .num_sge = 1 }, *bad_wr;

	return ibv_post_recv(qp, &wr, &bad_wr);
}

/* a receive's slot posted again, on the queue pair it belongs to */
static int ev_repost(struct ev_end *e, const struct ibv_wc *wc)
{
	return ev_post_recv(e, e->s[wc->wr_id < EV_RX ? 0 : 1].qp, (uint32_t)wc->wr_id);
}

/* One message: its seed, a pattern, and the sender's clock taken just before the post; its id in *id */
static int ev_send(struct ev_end *e, struct ibv_qp *qp, uint32_t seed, uint64_t *id)
{
	uint8_t *p = e->buf + (size_t)(EV_TX0 + e->tx_seq % 16) * EV_SLOT;
	struct ev_msg *m = (struct ev_msg *)p;
	struct ibv_sge sge = { .addr = (uintptr_t)p, .length = EV_MSG, .lkey = e->mr->lkey };
	struct ibv_send_wr wr = { .wr_id = 1000 + e->tx_seq++, .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED }, *bad_wr;

	m->seed = seed;
	m->len = EV_MSG;
	fill(p + sizeof(*m), EV_MSG - sizeof(*m), seed);
	if (id)
		*id = wr.wr_id;
	m->t_ns = now_ns();
	return ibv_post_send(qp, &wr, &bad_wr);
}

static const char *const ev_whats[] = { "whole", "with a status that is not success", "as something else than a receive",
	"with a wrong length", "with an id that is no receive slot", "on another queue pair", "with another message's seed",
	"with its payload altered" };

/* A receive completion: 0 when it is the message of that seed, whole, on that queue pair; else an index
 * into ev_whats. The sender's clock in *t_ns. */
static int ev_check_recv(struct ev_end *e, struct ibv_qp *qp, const struct ibv_wc *wc, uint32_t seed, uint64_t *t_ns)
{
	const struct ev_msg *m;
	const uint8_t *p;

	if (wc->status != IBV_WC_SUCCESS)
		return 1;
	if (wc->opcode != IBV_WC_RECV)
		return 2;
	if (wc->byte_len != EV_MSG)
		return 3;
	if (wc->wr_id >= EV_TX0)
		return 4;
	if (wc->qp_num != qp->qp_num)
		return 5;
	p = e->buf + (size_t)wc->wr_id * EV_SLOT;
	m = (const struct ev_msg *)p;
	if (m->seed != seed || m->len != EV_MSG)
		return 6;
	if (check(p + sizeof(*m), EV_MSG - sizeof(*m), seed))
		return 7;
	if (t_ns)
		*t_ns = m->t_ns;
	return 0;
}

/* A set: its own channel and two queues bound to it, or (`share`) the queues of another set; a queue pair
 * on them, in INIT. 0, or the step that failed: 1 the channel, 2 its descriptor's flags, 3 a queue bound to
 * the channel, 4 the queue pair, 5 INIT. */
static int ev_set_make(struct ev_end *e, struct ev_set *s, const struct ev_set *share, enum ibv_qp_type type)
{
	struct ibv_qp_init_attr ia = { .qp_type = type,
		.cap = { .max_send_wr = 16, .max_recv_wr = 64, .max_send_sge = 1, .max_recv_sge = 1 } };
	struct ibv_qp_attr a = { .qp_state = IBV_QPS_INIT, .port_num = 1 };
	int q, fl;

	if (share) {
		s->cq[EV_SQ] = share->cq[EV_SQ];
		s->cq[EV_RQ] = share->cq[EV_RQ];
	} else {
		if (!(s->ch = ibv_create_comp_channel(e->ctx)))
			return 1;
		/* never a read that blocks: an event is read only once poll() said POLLIN, and a POLLIN with
		 * nothing behind it must show as an error, not as a hang */
		fl = fcntl(s->ch->fd, F_GETFL);
		if (fl < 0 || fcntl(s->ch->fd, F_SETFL, fl | O_NONBLOCK))
			return 2;
		for (q = 0; q < 2; q++)
			if (!(s->cq[q] = ibv_create_cq(e->ctx, 128, &s->tag[q], s->ch, 0)))
				return 3;
	}
	ia.send_cq = s->cq[EV_SQ];
	ia.recv_cq = s->cq[EV_RQ];
	if (!(s->qp = ibv_create_qp(e->pd, &ia)))
		return 4;
	return ibv_modify_qp(s->qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) ? 5 : 0;
}

/* An end: a region, the first set with EV_RX receives posted in INIT, and the second set: on X, case E7's
 * own channel, queues and queue pair with EV_RX2 receives; on Y, a queue pair on the first set's queues.
 * 0, or the step that failed (10 + a step of ev_set_make for the first set, 20 + for the second). */
static int ev_open(struct ev_end *e, const char *dev, enum ibv_qp_type type, int x)
{
	uint32_t i;
	int ret;

	memset(e, 0, sizeof(*e));
	if (!(e->ctx = open_dev(dev)))
		return 1;
	if (!(e->pd = ibv_alloc_pd(e->ctx)) || !(e->buf = aligned_alloc(4096, EV_BUF)))
		return 2;
	memset(e->buf, 0, EV_BUF);
	if (!(e->mr = ibv_reg_mr(e->pd, e->buf, EV_BUF, IBV_ACCESS_LOCAL_WRITE)))
		return 3;
	if ((ret = ev_set_make(e, &e->s[0], NULL, type)))
		return 10 + ret;
	if ((ret = ev_set_make(e, &e->s[1], x ? NULL : &e->s[0], type)))
		return 20 + ret;
	for (i = 0; i < EV_RX; i++)
		if (ev_post_recv(e, e->s[0].qp, i))
			return 4;
	for (i = 0; x && i < EV_RX2; i++)
		if (ev_post_recv(e, e->s[1].qp, EV_RX + i))
			return 5;
	return ibv_query_port(e->ctx, 1, &e->pa) || ibv_query_gid(e->ctx, 1, 1, &e->gid) ? 6 : 0;
}

/* end_connect_to reads nothing of its end but the queue pair, and the type from g_end_type */
static int ev_connect(struct ibv_qp *qp, const struct ev_addr *peer, int i)
{
	struct end e = { .qp = qp };

	return end_connect_to(&e, peer->qpn[i], peer->lid, &peer->gid);
}

/* busy polling of one queue for at most `ms`: what ibv_poll_cq last said */
static int ev_poll_for(struct ibv_cq *cq, struct ibv_wc *wc, int ms)
{
	uint64_t end = ev_deadline(ms);
	int n, i = 0;

	while ((n = ibv_poll_cq(cq, 1, wc)) == 0 && now_ns() < end)
		if (++i > 1000)
			usleep(50);
	return n;
}

/* Arm a queue, unless the trial armed it already and has read no event of it since: the provider keeps one
 * flag per queue, and never arming twice is what lets every event read be matched to one arming. */
static int ev_arm(struct ev_set *s, int q)
{
	int ret;

	if (s->armed[q])
		return 0;
	ret = ibv_req_notify_cq(s->cq[q], 0);
	if (ret) {
		FAILF("req_notify_cq on the %s queue: %s", ev_qname[q], strerror(ret));
		return -1;
	}
	s->armed[q] = 1;
	return 0;
}

/* One wait on a set's channel, at most `ms` (0: a look): 1 when an event was read and acknowledged (its
 * queue in *q, the moment poll() returned in *t), 0 when none came, -1 when what came was wrong (said). */
static int ev_wait(struct ev_set *s, int ms, int *q, uint64_t *t)
{
	struct pollfd p = { .fd = s->ch->fd, .events = POLLIN };
	struct ibv_cq *cq;
	void *cq_ctx;
	int n, k;

	n = poll(&p, 1, ms);
	*t = now_ns();
	if (n == 0)
		return 0;
	if (n < 0 || !(p.revents & POLLIN)) {
		FAILF("poll() on the channel: %s, revents 0x%x", n < 0 ? strerror(errno) : "no POLLIN", p.revents);
		return -1;
	}
	if (ibv_get_cq_event(s->ch, &cq, &cq_ctx)) {
		FAILF("the channel said POLLIN and no event could be read (%s)", strerror(errno));
		return -1;
	}
	for (k = 0; k < 2 && cq != s->cq[k]; k++)
		;
	if (k == 2) {
		FAILF("an event names a queue that is not bound to this channel");
		return -1;
	}
	if (cq_ctx != &s->tag[k])
		FAILF("an event for the %s queue gives back a context that is not the one the queue was made with",
		      ev_qname[k]);
	ibv_ack_cq_events(cq, 1);
	ev_events++;
	s->nread[k]++;
	if (!s->armed[k])
		ev_unarmed++;
	s->armed[k] = 0;
	*q = k;
	return 1;
}

/* what a look at the channel found, for a line that expected nothing */
static const char *ev_said(int n, int k)
{
	if (n < 0)
		return " (an error, above)";
	if (n == 0)
		return "";
	return k == EV_RQ ? " (AN EVENT for the receive queue)" : " (AN EVENT for the send queue)";
}

/* The consumer's loop on queue `q`: sleep on the channel; on an event, arm its queue again and poll it;
 * until `q` gives a completion or `ms` pass. 1 with the completion in *wc and in *t the moment of the wake
 * that preceded it, 0 at the bound, -1 on an error (said). An event for the set's other queue is read and
 * that queue polled once, not armed again. *wakes counts the events read. */
static int ev_sleep(struct ev_set *s, int q, int ms, struct ibv_wc *wc, uint64_t *t, unsigned int *wakes)
{
	uint64_t end = ev_deadline(ms);
	int k, n, left;

	while ((left = ev_ms_left(end))) {
		n = ev_wait(s, left, &k, t);
		if (n <= 0)
			return n;
		(*wakes)++;
		if (k == q && ev_arm(s, q))
			return -1;
		n = ibv_poll_cq(s->cq[k], 1, wc);
		if (n < 0) {
			FAILF("poll_cq on the %s queue: %d", ev_qname[k], n);
			return -1;
		}
		if (!n) {
			ev_spurious++;
			continue;
		}
		if (k == q)
			return 1;
		FAILF("a completion on the %s queue, which this case does not expect (status %d, id %llu)", ev_qname[k],
		      wc->status, (unsigned long long)wc->wr_id);
		return -1;
	}
	return 0;
}

/* Read the events already raised and not read, looking for `ms`: each event's queue is polled once and not
 * armed again. A completion found then is one no case expected. */
static void ev_drain(struct ev_set *s, int ms)
{
	uint64_t end = ev_deadline(ms), t;
	struct ibv_wc wc;
	int i, k, n;

	for (i = 0; i < 64 && ev_wait(s, ev_ms_left(end), &k, &t) == 1; i++) {
		n = ibv_poll_cq(s->cq[k], 1, &wc);
		if (n > 0)
			FAILF("a completion no case expected, on the %s queue (status %d, id %llu)", ev_qname[k], wc.status,
			      (unsigned long long)wc.wr_id);
		else
			ev_spurious++;
	}
}

/* E5: plain polling, the queues bound to the channel and never armed; and arming a queue without a channel */
static void ev_case5(struct ev_end *e, int rd, int wr)
{
	struct ev_set *s = &e->s[0];
	struct ev_reply rep;
	struct ibv_wc wc;
	struct ibv_cq *cq;
	uint64_t t;
	int b, i = 0, n = 0, c = 0, k = 0, got = 0, ret;

	printf("== E5, never armed means never raised: 50 messages from Y received by plain polling, X's queues bound to the channel and never armed\n");
	for (b = 0; b < 5; b++) {
		uint32_t seed = 500 + 10 * (uint32_t)b;

		if (ev_tell(wr, 'e', seed, 10))
			return;
		for (i = 0; i < 10; i++) {
			n = ev_poll_for(s->cq[EV_RQ], &wc, 5000);
			c = n == 1 ? ev_check_recv(e, s->qp, &wc, seed + (uint32_t)i, NULL) : 0;
			if (n != 1 || c || ev_repost(e, &wc))
				break;
			got++;
		}
		if (i < 10)
			FAILF("E5: message %d %s", 10 * b + i,
			      n != 1 ? "did not come within 5 s" : c ? ev_whats[c] : "could not be posted again");
		if (ev_answer(rd, &rep, 6000, "E5") > 0)
			FAILF("E5: the peer's sends of batch %d did not all complete as successes (%d)", b, rep.status);
		if (i < 10 || rep.status) {
			ev_lost = 1;
			return;
		}
	}
	EXPECT(got == 50, "E5: %d messages received whole", got);
	n = ev_wait(s, 0, &k, &t);
	EXPECT(n == 0, "E5: then poll() on the channel with time-out 0 shows nothing%s", ev_said(n, k));
	n = ev_wait(s, 300, &k, &t);
	EXPECT(n == 0, "E5: nor in the 300 ms after%s", ev_said(n, k));
	n = ev_wait(&e->s[1], 0, &k, &t);
	EXPECT(n == 0, "E5: nor the second channel, whose queues were never armed either%s", ev_said(n, k));
	cq = ibv_create_cq(e->ctx, 16, NULL, NULL, 0);
	ret = cq ? ibv_req_notify_cq(cq, 0) : -1;
	EXPECT(ret == 0, "E5: req_notify_cq on a queue made without a channel returns 0 (%d)", ret);
	ret = cq ? ibv_req_notify_cq(cq, 1) : -1;
	EXPECT(ret == 0, "E5: and with solicited_only, taken as any completion (%d)", ret);
	usleep(50000);		/* some fifty passes of the helper thread over an armed queue with no channel */
	ret = cq ? ibv_destroy_cq(cq) : -1;
	EXPECT(ret == 0, "E5: that queue is destroyed while armed (%d)", ret);
}

/* E1 (`delayed`) and E2: X arms its receive queue, polls it once, tells Y to send and sleeps; Y sends 300 ms
 * later (E1), or at once, so that the message may arrive before X sleeps (E2). */
static void ev_arrivals(struct ev_end *e, int rd, int wr, int delayed)
{
	const char *cn = delayed ? "E1" : "E2";
	struct ev_set *s = &e->s[0];
	struct ev_reply rep;
	struct ibv_wc wc;
	double lat[EV_ROUNDS];
	uint64_t t_wake = 0, t_send = 0;
	unsigned int wakes = 0, sp0 = ev_spurious;
	int r, n, c, nlat = 0, early = 0;

	if (delayed)
		printf("== E1, an arrival wakes a sleeper: X arms its receive queue, polls it once, sleeps; Y sends 300 ms after it is told (%d rounds)\n",
		       EV_ROUNDS);
	else
		printf("== E2, the same with no delay: Y sends as soon as it is told, so that the message may arrive before X sleeps (%d rounds)\n",
		       EV_ROUNDS);
	for (r = 0; r < EV_ROUNDS; r++) {
		uint32_t seed = (delayed ? 100 : 200) + (uint32_t)r;

		if (ev_arm(s, EV_RQ)) {
			ev_lost = 1;
			break;
		}
		n = ibv_poll_cq(s->cq[EV_RQ], 1, &wc);
		if (n) {
			FAILF("%s round %d: the receive queue gave %d before the peer was told to send", cn, r, n);
			ev_lost = 1;
			break;
		}
		if (ev_tell(wr, delayed ? 'a' : 'b', seed, 0))
			break;
		n = ev_sleep(s, EV_RQ, 5000, &wc, &t_wake, &wakes);
		c = n == 1 ? ev_check_recv(e, s->qp, &wc, seed, &t_send) : 0;
		if (n != 1)
			FAILF("%s round %d: %s", cn, r, n ? "an error while X slept (above)" : "no message within 5 s");
		else if (c)
			FAILF("%s round %d: the message came %s (status %d)", cn, r, ev_whats[c], wc.status);
		else if (ev_repost(e, &wc)) {
			FAILF("%s round %d: the receive could not be posted again", cn, r);
			c = -1;
		} else if (t_wake >= t_send)
			lat[nlat++] = (double)(t_wake - t_send) / 1e3;
		else
			early++;
		if (ev_answer(rd, &rep, 6000, cn) > 0)
			FAILF("%s round %d: the peer's send did not complete as a success (%d)", cn, r, rep.status);
		if (n != 1 || c || rep.status) {
			ev_lost = 1;
			break;
		}
	}
	EXPECT(r == EV_ROUNDS, "%s: %d rounds, each message %s and came whole (%u events read, %u spurious)", cn, r,
	       delayed ? "woke X" : "raised the armed queue, before X slept or after", wakes, ev_spurious - sp0);
	if (delayed && nlat) {
		qsort(lat, (size_t)nlat, sizeof(lat[0]), ev_cmp);
		printf("      wake-up latency, from Y's clock before its post to X's return from poll(): min %.1f, median %.1f, max %.1f us (%d rounds)\n",
		       lat[0], lat[nlat / 2], lat[nlat - 1], nlat);
	}
	if (early)
		printf("      %d round%s found the message after a wake that came before Y's post: left out of the figures\n", early,
		       early == 1 ? "" : "s");
}

/* E3: a completion made by the consumer's own call, the send queue armed before the post */
static void ev_case3(struct ev_end *e, int rd, int wr)
{
	struct ev_set *s = &e->s[0];
	struct ev_reply rep;
	struct ibv_wc wc;
	uint64_t t0 = 0, t = 0, id = 0;
	unsigned int wakes = 0;
	int n = -1, ok;

	printf("== E3, a completion made by the consumer's own call: X arms its send queue, posts one send, does not poll, sleeps\n");
	memset(&wc, 0, sizeof(wc));
	if (ev_tell(wr, 'c', 300, 0))		/* Y polls its receive queue meanwhile */
		return;
	if (!ev_arm(s, EV_SQ)) {
		t0 = now_ns();
		if (ev_send(e, s->qp, 300, &id))
			FAILF("E3: the send could not be posted");
		else
			n = ev_sleep(s, EV_SQ, 2000, &wc, &t, &wakes);
	}
	ok = n == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND && wc.wr_id == id;
	EXPECT(ok, "E3: an event came %.0f us after the post (%u read), then the poll gave the send's completion: %s",
	       n == 1 ? (double)(t - t0) / 1e3 : 0.0, wakes,
	       n == 1 ? ibv_wc_status_str(wc.status) : n ? "an error (above)" : "nothing within 2 s");
	if (ev_answer(rd, &rep, 6000, "E3") >= 0)
		EXPECT(rep.status == 0, "E3: the peer received the message whole (%d)", rep.status);
	if (!ok || rep.status)
		ev_lost = 1;
}

/* E4: nothing happens means no event, and one event per arming */
static void ev_case4(struct ev_end *e, int rd, int wr)
{
	struct ev_set *s = &e->s[0];
	struct ev_reply rep;
	struct ibv_wc wc;
	uint64_t t;
	int i, n, k = 0, c = 0, got = 0;

	printf("== E4, nothing happens means no event, and one event per arming\n");
	ev_drain(s, 50);
	if (ev_arm(s, EV_RQ) || (n = ibv_poll_cq(s->cq[EV_RQ], 1, &wc))) {
		FAILF("E4: the receive queue could not be armed, or was not empty");
		ev_lost = 1;
		return;
	}
	n = ev_wait(s, 700, &k, &t);
	EXPECT(n == 0, "E4 (i): Y alive and silent, X's receive queue armed and polled empty: no event in 700 ms%s",
	       ev_said(n, k));
	if (ev_arm(s, EV_RQ) || ev_tell(wr, 'd', 400, 0)) {	/* armed still, unless (i) failed */
		ev_lost = 1;
		return;
	}
	n = ev_wait(s, 5000, &k, &t);
	EXPECT(n == 1 && k == EV_RQ, "E4 (ii): X still armed, Y sends two messages 100 ms apart: an event for the receive queue%s",
	       n == 1 ? (k == EV_RQ ? "" : " (it was for the send queue)") : n ? " (an error, above)" : " (NONE in 5 s)");
	usleep(500000);
	n = ev_wait(s, 0, &k, &t);
	EXPECT(n == 0, "E4 (ii): read and acknowledged, not armed again: 500 ms later nothing more on the channel%s",
	       ev_said(n, k));
	for (i = 0, n = 0; i < 2; i++) {
		n = ev_poll_for(s->cq[EV_RQ], &wc, 2000);
		c = n == 1 ? ev_check_recv(e, s->qp, &wc, 400 + (uint32_t)i, NULL) : 0;
		if (n != 1 || c || ev_repost(e, &wc))
			break;
		got++;
	}
	EXPECT(got == 2, "E4 (ii): then the receive queue gives both messages, whole%s%s", got == 2 ? "" : ": the message that failed came ",
	       got == 2 ? "" : n != 1 ? "not at all within 2 s" : c ? ev_whats[c] : "and its slot could not be posted again");
	if (ev_answer(rd, &rep, 6000, "E4") > 0)
		FAILF("E4: the peer's two sends did not both complete as successes (%d)", rep.status);
	if (got != 2 || rep.status) {
		ev_lost = 1;
		return;
	}
	if (ev_arm(s, EV_RQ) || (n = ibv_poll_cq(s->cq[EV_RQ], 1, &wc))) {
		FAILF("E4 (iii): the receive queue could not be armed again, or was not empty");
		ev_lost = 1;
		return;
	}
	n = ev_wait(s, 300, &k, &t);
	EXPECT(n == 0, "E4 (iii): armed again with nothing pending: no event in 300 ms%s", ev_said(n, k));
}

/* E7: leaving with an event not read, on X's second set */
static void ev_case7(struct ev_end *e, int rd, int wr)
{
	struct ev_set *s2 = &e->s[1];
	struct pollfd p = { .fd = s2->ch->fd, .events = POLLIN };
	struct ev_reply rep;
	struct ibv_wc wc;
	uint64_t t;
	int n, k = 0, ret;

	printf("== E7, leaving with an event not read: on X's second set the receive queue is armed (the send queue too, with nothing to come); a message from Y raises it; X sees POLLIN, does not read the event, destroys the queue pair, both queues, the channel\n");
	if (ev_arm(s2, EV_RQ) || ev_arm(s2, EV_SQ) || (n = ibv_poll_cq(s2->cq[EV_RQ], 1, &wc))) {
		FAILF("E7: the second set's queues could not be armed, or its receive queue was not empty");
		ev_lost = 1;
		return;
	}
	if (ev_tell(wr, 'g', 700, 0))
		return;
	n = poll(&p, 1, 5000);
	EXPECT(n == 1 && (p.revents & POLLIN), "E7: POLLIN on the second channel after Y's message; the event is left unread%s",
	       n == 0 ? " (NONE in 5 s)" : "");
	/* (on a reliable queue pair the armed receiver's library took the message, which completes the send) */
	if (ev_answer(rd, &rep, 6000, "E7") > 0)
		FAILF("E7: the peer's send did not complete as a success (%d)", rep.status);
	if (ev_lost)
		return;
	n = ev_wait(&e->s[0], 0, &k, &t);
	EXPECT(n == 0, "E7: nothing on the first channel, whose receive queue is armed too: the event went to the queue the message completed in%s",
	       ev_said(n, k));
	ret = ibv_destroy_qp(s2->qp);
	EXPECT(ret == 0, "E7: destroy_qp, one receive still posted (%d)", ret);
	ret = ibv_destroy_cq(s2->cq[EV_SQ]);
	EXPECT(ret == 0, "E7: destroy_cq, the send queue, still armed (%d)", ret);
	ret = ibv_destroy_cq(s2->cq[EV_RQ]);
	EXPECT(ret == 0, "E7: destroy_cq, the receive queue, its event not read and its message not polled (%d)", ret);
	ret = ibv_destroy_comp_channel(s2->ch);
	EXPECT(ret == 0, "E7: destroy_comp_channel (%d)", ret);
	memset(s2, 0, sizeof(*s2));
	usleep(50000);		/* some fifty passes of the helper thread after a queue was destroyed armed */
}

/* E8's second thread: the queue's destruction, which must wait for an acknowledgement */
struct ev_destroy {
	struct ibv_cq *cq;
	int ret;
	int done;			/* atomic */
	uint64_t t_done;
};

static void *ev_destroyer(void *arg)
{
	struct ev_destroy *d = arg;

	d->ret = ibv_destroy_cq(d->cq);
	d->t_done = now_ns();
	__atomic_store_n(&d->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

/*
 * E8: the glue's counts of a queue's events, read through its debug call (rdmany_debug_cq_events), and its own
 * wait at a queue's destruction (RDMANY_TEST_GLUE_EVENT_COUNT=1, set on X). On X's first set, once the channel
 * is drained: each queue's events written are the events the trial read of it, and all were read and
 * acknowledged. Then a set of E8's own on X (a channel, one queue, a queue pair that is never given a peer, on
 * a context that has its engine): the queue is armed, the queue pair moved to the error state, its two
 * receives are flushed by the engine, which raises the queue; the event is read and not acknowledged, and the
 * queue's destruction, run by a second thread, must not return until the first acknowledges it. On Linux the
 * stock call waits first, on the kernel's count; the glue's wait follows it and must then return at once: what
 * shows that its count of events read is the library's count of acknowledgements.
 */
static void ev_case8(struct ev_end *e)
{
	struct ev_set *s = &e->s[0];
	struct ibv_qp_init_attr ia = { .qp_type = g_end_type,
		.cap = { .max_send_wr = 4, .max_recv_wr = 4, .max_send_sge = 1, .max_recv_sge = 1 } };
	struct ev_destroy d = { 0 };
	struct ibv_comp_channel *ch;
	struct ibv_cq *cq = NULL, *ecq;
	struct ibv_qp *qp = NULL;
	struct ibv_wc wc[4];
	struct pollfd p;
	pthread_t th;
	uint32_t w = 0, r = 0, a = 0;
	unsigned int waits0 = 0, waits1 = 0;
	uint64_t t_ack, end;
	void *ectx;
	int tag = 8, q, n, ret, fl;

	printf("== E8, the glue's counts of events, and its wait at a queue's destruction for the events read and not acknowledged\n");
	ev_drain(s, 50);
	for (q = 0; q < 2; q++) {
		ret = rdmany_debug_cq_events(s->cq[q], &w, &r, &a, &waits0);
		EXPECT(ret == 0 && w == s->nread[q] && r == w && a == r,
		       "E8: X's %s queue since it was made: %u events written, the trial read %u; the glue counts %u read, "
		       "the library %u acknowledged", ev_qname[q], w, s->nread[q], r, a);
	}
	ch = ibv_create_comp_channel(e->ctx);
	fl = ch ? fcntl(ch->fd, F_GETFL) : -1;
	if (fl >= 0 && !fcntl(ch->fd, F_SETFL, fl | O_NONBLOCK))
		cq = ibv_create_cq(e->ctx, 16, &tag, ch, 0);
	ia.send_cq = ia.recv_cq = cq;
	if (cq && (qp = ibv_create_qp(e->pd, &ia)) && !objs_init(qp))
		ret = ev_post_recv(e, qp, 34) || ev_post_recv(e, qp, 35);
	else
		ret = -1;
	if (!ret)
		ret = rdmany_debug_cq_events(cq, &w, &r, &a, &waits0);
	EXPECT(ret == 0 && !w && !r && !a, "E8: a channel, a queue on it, a queue pair in INIT with two receives "
	       "(%d); the queue's counts: %u %u %u", ret, w, r, a);
	if (ret) {
		ev_lost = 1;
		return;
	}
	ret = ibv_req_notify_cq(cq, 0);
	if (!ret)
		ret = objs_state(qp, IBV_QPS_ERR);
	p = (struct pollfd){ .fd = ch->fd, .events = POLLIN };
	n = ret ? -1 : poll(&p, 1, 5000);
	ret = n == 1 ? ibv_get_cq_event(ch, &ecq, &ectx) : -1;
	EXPECT(ret == 0 && ecq == cq && ectx == &tag, "E8: armed, the queue pair to the error state: an event for the "
	       "queue%s, read and not acknowledged", n == 1 ? (ret ? " that could not be read" : "") : " (NONE in 5 s)");
	if (ret || ecq != cq) {
		ev_lost = 1;
		return;
	}
	ev_events++;
	ret = rdmany_debug_cq_events(cq, &w, &r, &a, &waits0);
	EXPECT(ret == 0 && w == 1 && r == 1 && !a, "E8: the queue's counts: %u written, %u read, %u acknowledged "
	       "(1, 1, 0 expected)", w, r, a);
	for (n = 0, end = ev_deadline(2000); n < 2 && now_ns() < end;)
		if ((q = ibv_poll_cq(cq, 2 - n, wc + n)) > 0)
			n += q;
	EXPECT(n == 2 && wc[0].status == IBV_WC_WR_FLUSH_ERR && wc[1].status == IBV_WC_WR_FLUSH_ERR &&
	       wc[0].wr_id + wc[1].wr_id == 34 + 35, "E8: its two receives came back flushed (%d)", n);
	ret = ibv_destroy_qp(qp);
	EXPECT(ret == 0, "E8: destroy_qp (%d)", ret);
	d.cq = cq;
	if (pthread_create(&th, NULL, ev_destroyer, &d)) {
		FAILF("E8: no second thread");
		ev_lost = 1;
		return;
	}
	usleep(300000);
	EXPECT(!__atomic_load_n(&d.done, __ATOMIC_ACQUIRE),
	       "E8: 300 ms after another thread called destroy_cq it has not returned: one event read is not acknowledged");
	t_ack = now_ns();
	ibv_ack_cq_events(cq, 1);
	for (end = ev_deadline(5000); !__atomic_load_n(&d.done, __ATOMIC_ACQUIRE) && now_ns() < end;)
		usleep(1000);
	if (!__atomic_load_n(&d.done, __ATOMIC_ACQUIRE)) {
		/* the thread is left where it hangs: the process ends with X */
		FAILF("E8: destroy_cq had not returned 5 s after the acknowledgement");
		ev_lost = 1;
		return;
	}
	pthread_join(th, NULL);
	rdmany_debug_cq_events(NULL, &w, &r, &a, &waits1);
	EXPECT(d.ret == 0 && d.t_done >= t_ack, "E8: then it returned, %.1f ms after the acknowledgement (%d)",
	       (double)(int64_t)(d.t_done - t_ack) / 1e6, d.ret);
	EXPECT(waits1 == waits0 + 1, "E8: and the glue waited itself at that destruction, after the system's (%u, then %u)",
	       waits0, waits1);
	ret = ibv_destroy_comp_channel(ch);
	EXPECT(ret == 0, "E8: destroy_comp_channel (%d)", ret);
}

/* E6: a lost link wakes a sleeper. X says when Y may be killed (`ready`); the parent sends back the moment
 * of the kill (`killfd`). */
static void ev_case6(struct ev_end *e, int rd, int wr, int ready, int killfd)
{
	struct ev_set *s = &e->s[0];
	struct ev_reply rep;
	struct ibv_wc wc;
	uint64_t t_wake = 0, t_kill = 0;
	unsigned int wakes = 0, got = 0, wrong = 0;
	int n, ret[4];

	printf("== E6, a lost link wakes a sleeper: X's receive queue armed, %u receives posted, RDMANY_ON_LINK_LOSS=error; Y is killed\n",
	       EV_RX);
	ev_drain(s, 50);
	if (ev_arm(s, EV_RQ) || (n = ibv_poll_cq(s->cq[EV_RQ], 1, &wc))) {	/* armed since E4 (iii) */
		FAILF("E6: the receive queue could not be armed, or was not empty");
		ev_lost = 1;
		return;
	}
	if (ev_tell(wr, 'k', 0, 0) || ev_answer(rd, &rep, 6000, "E6") < 0)
		return;
	EXPECT(rep.tally == 0, "the peer's own checks, before it is killed: %d failure%s", rep.tally, rep.tally == 1 ? "" : "s");
	if (ev_put(ready, "x", 1)) {
		FAILF("E6: the parent could not be told to kill the peer");
		ev_lost = 1;
		return;
	}
	n = ev_sleep(s, EV_RQ, 15000, &wc, &t_wake, &wakes);
	if (n == 1) {
		do {
			got++;
			wrong += wc.status != IBV_WC_WR_FLUSH_ERR || wc.wr_id >= EV_RX;
		} while (got < EV_RX && ev_poll_for(s->cq[EV_RQ], &wc, 2000) == 1);
	}
	if (ev_get(killfd, &t_kill, sizeof(t_kill), 2000))
		t_kill = 0;
	EXPECT(n == 1, "E6: X was woken %.0f ms after the kill (%u event%s read while it slept)%s",
	       n == 1 && t_kill ? (double)(int64_t)(t_wake - t_kill) / 1e6 : -1.0, wakes, wakes == 1 ? "" : "s",
	       n == 1 ? "" : n ? ": an error (above)" : ": NOT WOKEN within 15 s");
	EXPECT(got == EV_RX && !wrong, "E6: its polls gave the %u posted receives back with a flush error (%u back, %u with another status or id)",
	       EV_RX, got, wrong);
	/* and the objects go, on a lost link, with both queues armed */
	ret[0] = ibv_destroy_qp(s->qp);
	ret[1] = ibv_destroy_cq(s->cq[EV_SQ]);
	ret[2] = ibv_destroy_cq(s->cq[EV_RQ]);
	ret[3] = ibv_destroy_comp_channel(s->ch);
	EXPECT(!ret[0] && !ret[1] && !ret[2] && !ret[3],
	       "after the loss: destroy_qp %d, destroy_cq (sends, armed) %d, destroy_cq (receives, armed) %d, destroy_comp_channel %d",
	       ret[0], ret[1], ret[2], ret[3]);
	memset(s, 0, sizeof(*s));
}

/* X, the end under test. Its exit status: 0 when every check passed. */
static int ev_x(const char *dev, enum ibv_qp_type type, int rd, int wr, int ready, int killfd)
{
	struct ev_addr mine, theirs;
	struct ev_reply rep;
	struct ev_end e;
	int r;

	/* E6: a lost link must fail the queue pair, not stop the process; E8 (and every destruction of a queue
	 * here): the common glue waits for acknowledgements too. Read once, before the first context. */
	setenv("RDMANY_ON_LINK_LOSS", "error", 1);
	setenv("RDMANY_TEST_GLUE_EVENT_COUNT", "1", 1);
	if ((r = ev_open(&e, dev, type, 1))) {
		FAILF("X's objects, step %d: %s", r, strerror(errno));
		return 1;
	}
	memset(&mine, 0, sizeof(mine));
	mine.qpn[0] = e.s[0].qp->qp_num;
	mine.qpn[1] = e.s[1].qp->qp_num;
	mine.lid = e.pa.lid;
	mine.gid = e.gid;
	if (ev_put(wr, &mine, sizeof(mine)) || ev_get(rd, &theirs, sizeof(theirs), 15000)) {
		FAILF("X: the queue pairs' addresses were not exchanged");
		return 1;
	}
	if ((r = ev_connect(e.s[0].qp, &theirs, 0)) || (r = ev_connect(e.s[1].qp, &theirs, 1))) {
		FAILF("X: the queue pairs could not be connected: %s", strerror(r));
		return 1;
	}
	if (ev_answer(rd, &rep, 15000, "connection")) {
		if (!ev_lost)
			FAILF("X: the peer could not connect (%d)", rep.status);
		return 1;
	}
	printf("ok:   X and Y each have one channel with a queue for sends and one for receives bound to it, a queue pair, %u receives posted; X has a second set for E7\n",
	       EV_RX);
	ev_case5(&e, rd, wr);
	if (!ev_lost)
		ev_arrivals(&e, rd, wr, 1);
	if (!ev_lost)
		ev_arrivals(&e, rd, wr, 0);
	if (!ev_lost)
		ev_case3(&e, rd, wr);
	if (!ev_lost)
		ev_case4(&e, rd, wr);
	if (!ev_lost)
		ev_case8(&e);
	if (!ev_lost)
		ev_case7(&e, rd, wr);
	if (!ev_lost)
		ev_case6(&e, rd, wr, ready, killfd);
	printf("      events read and acknowledged: %u; spurious (the poll after the event found nothing): %u\n", ev_events,
	       ev_spurious);
	EXPECT(ev_unarmed == 0, "every event read was for a queue the trial had armed and whose event it had not read yet (%u not)",
	       ev_unarmed);
	if (ev_lost) {
		printf("      the cases stop here: a message or an answer is unaccounted for\n");
		return 1;
	}
	ibv_dereg_mr(e.mr);
	ibv_dealloc_pd(e.pd);
	ibv_close_device(e.ctx);
	free(e.buf);
	return bad ? 1 : 0;
}

/* Y: `count` sends completed as successes within `ms`: 0, 2 at the bound, 3 for a failed one */
static int ev_sent(struct ev_end *e, int count, int ms)
{
	uint64_t end = ev_deadline(ms);
	struct ibv_wc wc;
	int got = 0;

	while (got < count) {
		if (ev_poll_for(e->s[0].cq[EV_SQ], &wc, ev_ms_left(end)) != 1) {
			FAILF("the peer: %d of its %d sends did not complete within %d ms", count - got, count, ms);
			return 2;
		}
		if (wc.status != IBV_WC_SUCCESS || wc.opcode != IBV_WC_SEND) {
			FAILF("the peer: a send completed with status %d (%s), opcode %d", wc.status, ibv_wc_status_str(wc.status),
			      wc.opcode);
			return 3;
		}
		got++;
	}
	return 0;
}

/* Y, the peer: it never arms, and does what X asks. It ends when it is killed (E6), when X ends, or after
 * two minutes without a word. */
static int ev_y(const char *dev, enum ibv_qp_type type, int rd, int wr)
{
	struct ev_addr mine, theirs;
	struct ev_reply rep;
	struct ev_cmd c;
	struct ibv_wc wc;
	struct pollfd p;
	struct ev_end e;
	uint32_t i;
	int r;

	verbose = 0;		/* its failures alone are printed, as the peer's */
	if ((r = ev_open(&e, dev, type, 0))) {
		FAILF("the peer's objects, step %d: %s", r, strerror(errno));
		return 1;
	}
	memset(&mine, 0, sizeof(mine));
	mine.qpn[0] = e.s[0].qp->qp_num;
	mine.qpn[1] = e.s[1].qp->qp_num;
	mine.lid = e.pa.lid;
	mine.gid = e.gid;
	if (ev_get(rd, &theirs, sizeof(theirs), 15000) || ev_put(wr, &mine, sizeof(mine)))
		return 1;
	rep.status = ev_connect(e.s[0].qp, &theirs, 0) || ev_connect(e.s[1].qp, &theirs, 1) ? 1 : 0;
	rep.tally = 0;
	if (ev_put(wr, &rep, sizeof(rep)) || rep.status)
		return 1;
	for (;;) {
		if (ev_get(rd, &c, sizeof(c), 120000))
			return bad ? 1 : 0;
		rep.status = 0;
		rep.tally = 0;
		switch (c.op) {
		case 'a':		/* E1 */
			usleep(300000);
			/* fall through */
		case 'b':		/* E2 */
			rep.status = ev_send(&e, e.s[0].qp, c.arg, NULL) ? 1 : ev_sent(&e, 1, 5000);
			break;
		case 'c':		/* E3: X's message */
			if (ev_poll_for(e.s[0].cq[EV_RQ], &wc, 5000) != 1) {
				FAILF("the peer: X's message did not come within 5 s");
				rep.status = 2;
			} else if ((r = ev_check_recv(&e, e.s[0].qp, &wc, c.arg, NULL))) {
				FAILF("the peer: X's message came %s (status %d)", ev_whats[r], wc.status);
				rep.status = 4;
			} else if (ev_repost(&e, &wc)) {
				rep.status = 1;
			}
			break;
		case 'd':		/* E4: two messages, 100 ms apart */
			if (ev_send(&e, e.s[0].qp, c.arg, NULL)) {
				rep.status = 1;
				break;
			}
			usleep(100000);
			rep.status = ev_send(&e, e.s[0].qp, c.arg + 1, NULL) ? 1 : ev_sent(&e, 2, 5000);
			break;
		case 'e':		/* E5: a batch */
			for (i = 0; i < c.n && !rep.status; i++)
				rep.status = ev_send(&e, e.s[0].qp, c.arg + i, NULL) ? 1 : 0;
			if (!rep.status)
				rep.status = ev_sent(&e, (int)c.n, 5000);
			break;
		case 'g':		/* E7: on the second queue pair */
			rep.status = ev_send(&e, e.s[1].qp, c.arg, NULL) ? 1 : ev_sent(&e, 1, 5000);
			break;
		case 'k':		/* E6: its tally, then nothing until it is killed */
			p = (struct pollfd){ .fd = e.s[0].ch->fd, .events = POLLIN };
			if (poll(&p, 1, 0) != 0)
				FAILF("the peer: its channel, whose queues it never armed, has an event");
			rep.tally = bad;
			if (ev_put(wr, &rep, sizeof(rep)))
				return 1;
			for (;;)
				pause();
		default:
			rep.status = 9;
		}
		if (ev_put(wr, &rep, sizeof(rep)))
			return 1;
	}
}

/* waitpid with a bound in seconds; the process is killed when it passes it. 0 when it ended by itself. */
static int ev_waitpid(pid_t pid, int *st, int s)
{
	int i;

	for (i = 0; i < s * 100; i++) {
		if (waitpid(pid, st, WNOHANG) == pid)
			return 0;
		usleep(10000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, st, 0);
	return -1;
}

/* One queue pair type: X and Y forked, every case but E6, then Y killed for E6. 2: not run. */
static int ev_variant(const char *da, const char *db, enum ibv_qp_type type)
{
	const char *name = type == IBV_QPT_RC ? "reliable connected" : "unreliable connected";
	int x2y[2], y2x[2], ready[2], kp[2], st = 0, r;
	uint64_t t_kill;
	pid_t x, y;
	char c;

	printf("=== %s\n", name);
	g_end_type = type;
	if (pipe(x2y) || pipe(y2x) || pipe(ready) || pipe(kp))
		return 2;
	fflush(stdout);
	y = fork();
	if (y == 0) {
		close(x2y[1]);
		close(y2x[0]);
		close(ready[0]);
		close(ready[1]);
		close(kp[0]);
		close(kp[1]);
		r = ev_y(db, type, x2y[0], y2x[1]);
		fflush(stdout);
		_exit(r);
	}
	x = fork();
	if (x == 0) {
		close(x2y[0]);
		close(y2x[1]);
		close(ready[0]);
		close(kp[1]);
		r = ev_x(da, type, y2x[0], x2y[1], ready[1], kp[0]);
		fflush(stdout);
		_exit(r);
	}
	/* each pipe's ends are now held by the two processes alone: one that ends is seen at once */
	close(x2y[0]);
	close(x2y[1]);
	close(y2x[0]);
	close(y2x[1]);
	close(ready[1]);
	close(kp[0]);
	if (ev_get(ready[0], &c, 1, 120000)) {
		kill(y, SIGKILL);
		waitpid(y, NULL, 0);
		r = ev_waitpid(x, &st, 5);
		FAILF("%s: X did not reach E6 (%s%s %d)", name, r ? "still there after two minutes, killed: " : "",
		      WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
		close(ready[0]);
		close(kp[1]);
		return 1;
	}
	usleep(100000);			/* X is asleep by now */
	kill(y, SIGKILL);		/* the peer ends without a word */
	t_kill = now_ns();
	if (ev_put(kp[1], &t_kill, sizeof(t_kill)))
		printf("      the moment of the kill could not be given to X\n");
	waitpid(y, NULL, 0);
	r = ev_waitpid(x, &st, 30);
	EXPECT(!r && WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s: X ended with every check passed (%s%s %d)", name,
	       r ? "still there 30 s after the kill, killed: " : "", WIFEXITED(st) ? "exit" : "signal",
	       WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
	close(ready[0]);
	close(kp[1]);
	return 0;
}

/* Completion events through the stock calls, on both queue pair types */
static int cmd_events(const char *da, const char *db)
{
	/* a write toward a process that has died must be a failure to report, not a signal that ends the
	 * writer (the parent before its verdict, or X before its lines) */
	signal(SIGPIPE, SIG_IGN);
	if (ev_variant(da, db, IBV_QPT_UC) == 2 || ev_variant(da, db, IBV_QPT_RC) == 2)
		return 2;
	return bad ? 1 : 0;
}

/* ---- time ----------------------------------------------------------------------------- */

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- pressure: keep-alive left to the helper threads, for a memory-pressure trial ---------- */

/*
 * X (devA) and Y (devB), two processes: an unreliable queue pair each, connected, one message each way so that
 * the link is up, keep-alive on (the provider's default), RDMANY_ON_LINK_LOSS=error in both so that a lost link
 * is reported, not fatal. X prints its process id at once, and once the link is up waits for a line on standard
 * input (the trial's script puts it in a memory-limited control group meanwhile), then tells Y. From then on
 * both stay idle for the given time: no library call but one poll of the queue a second, to learn whether the
 * queue pair failed. The helper threads alone keep the link: if one is held up for the keep-alive limit (five
 * seconds), the peer gives the link up. The poll a second does not keep the link alive by itself: the engine
 * reads the keep-alive clock once every 64 of its passes, and a poll sends an acknowledgement only once a
 * quarter of the receive window of the peer's frames has come unacknowledged (about twelve seconds of the
 * peer's keep-alive frames on the module's 256-slot ring).
 *
 * At the end each end prints whether its link was given up or its peer taken for lost after the keep-alive's
 * silence, the link kept (when, from the engine's own record; the key given_up counts both, peers_lost the
 * second alone), whether its queue pair failed (to the second, from its polls), its helper's three delay figures and the bytes locked for
 * it (rdmany_debug_helper_stats, counted from the start of the idle period), and the process's major page faults
 * during it: a line for a reader, then a line of key=value for the script.
 *
 * RDMANYK_PRESSURE_X_EXE=<path>: X is that program (a copy of this one) in place of the forked child's image.
 * A control group is charged for a page by the process that first brought it into memory, whatever process
 * uses it later; a forked X would run on its parent's pages of this program (Y's too), charged where they
 * were first read, and the group's pressure could never take them. A copy written from inside the group is
 * charged to it, and only X runs it.
 */
static int pressure_end(int is_x, const char *dev, int rd, int wr, unsigned int secs)
{
	const char *who = is_x ? "X" : "Y";
	struct rdmany_helper_stats st;
	struct end_addr mine, theirs;
	struct rusage ru0, ru1;
	struct ibv_wc wc[4];
	struct end e;
	uint64_t t0;
	long failed_s = -1, up_ms = -1;
	char c, line[256];
	unsigned int i;
	int n, k;

	setenv("RDMANY_ON_LINK_LOSS", "error", 1);
	if (is_x)
		printf("X: pid %d\n", (int)getpid());
	if (end_open(&e, dev))
		return 10;
	mine = (struct end_addr){ e.qp->qp_num, e.pa.lid, e.gid };
	if (is_x ? write(wr, &mine, sizeof(mine)) != sizeof(mine) || read(rd, &theirs, sizeof(theirs)) != sizeof(theirs)
		 : read(rd, &theirs, sizeof(theirs)) != sizeof(theirs) || write(wr, &mine, sizeof(mine)) != sizeof(mine))
		return 11;
	if (end_recv(&e, 1) || end_recv(&e, 2) || end_connect_to(&e, theirs.qpn, theirs.lid, &theirs.gid))
		return 12;
	/* one message each way: X first, Y answers once it has X's */
	if (is_x && end_send(&e, 100))
		return 13;
	for (k = 0; k < (is_x ? 2 : 1); k++)
		if (end_poll(&e, wc, 10000) != 1 || wc[0].status != IBV_WC_SUCCESS)
			return 14;
	if (!is_x) {
		if (end_send(&e, 100) || end_poll(&e, wc, 10000) != 1 || wc[0].status != IBV_WC_SUCCESS)
			return 15;
	}
	/* (X's two completions: its send and Y's answer; receive 2 stays posted, flushed if the queue pair fails) */
	if (is_x) {
		printf("X: ready (pid %d): link up, one message each way; waiting for a line on standard input\n", (int)getpid());
		if (!fgets(line, sizeof(line), stdin))
			return 16;
		if (write(wr, "g", 1) != 1)
			return 17;
	} else if (read(rd, &c, 1) != 1) {
		return 16;
	}
	rdmany_debug_helper_stats(&st, 1);         /* the delays count from here */
	getrusage(RUSAGE_SELF, &ru0);
	t0 = now_ns();
	printf("%s: idle for %u s from now, one poll a second\n", who, secs);
	for (i = 0; i < secs; i++) {
		struct timespec one = { 1, 0 };

		nanosleep(&one, NULL);
		n = ibv_poll_cq(e.cq, 4, wc);
		for (k = 0; k < n; k++)
			if (wc[k].status != IBV_WC_SUCCESS && failed_s < 0)
				failed_s = (long)((now_ns() - t0) / 1000000000u);
	}
	rdmany_debug_helper_stats(&st, 0);
	getrusage(RUSAGE_SELF, &ru1);
	{
		/* the first of the two kinds of loss; given_up= below counts both, as it did before the engine kept the
		 * link of a peer taken for lost (pressure-soft.sh reads it) */
		uint64_t first = st.given_up_ns;

		if (st.peers_lost_ns && (!first || st.peers_lost_ns < first))
			first = st.peers_lost_ns;
		if ((st.given_up || st.peers_lost) && first >= t0)
			up_ms = (long)((first - t0) / 1000000u);
	}
	if (st.given_up)
		snprintf(line, sizeof(line), "its link was GIVEN UP %ld ms into the idle period", up_ms);
	else if (st.peers_lost)
		snprintf(line, sizeof(line), "its peer was TAKEN FOR LOST %ld ms into the idle period (the link kept)", up_ms);
	else
		snprintf(line, sizeof(line), "its link was kept");
	printf("%s: after %u s idle: %s; its queue pair %s; its helper: longest time between two passes %.1f ms, %llu passes "
	       "later than 100 ms, %llu later than 1 s; memory locked for the helper %llu of %llu bytes asked; %ld major page "
	       "faults in the process during the idle period\n", who, secs, line,
	       failed_s < 0 ? "did not fail" : "FAILED", st.max_gap_us / 1000.0, (unsigned long long)st.late_100ms,
	       (unsigned long long)st.late_1s, (unsigned long long)st.pin_locked, (unsigned long long)st.pin_asked,
	       ru1.ru_majflt - ru0.ru_majflt);
	printf("%s: result given_up=%llu given_up_after_ms=%ld qp_failed_after_s=%ld max_gap_us=%llu late_100ms=%llu "
	       "late_1s=%llu pin_asked=%llu pin_locked=%llu majflt=%ld peers_lost=%llu\n", who,
	       (unsigned long long)(st.given_up + st.peers_lost), up_ms,
	       failed_s, (unsigned long long)st.max_gap_us, (unsigned long long)st.late_100ms,
	       (unsigned long long)st.late_1s, (unsigned long long)st.pin_asked, (unsigned long long)st.pin_locked,
	       ru1.ru_majflt - ru0.ru_majflt, (unsigned long long)st.peers_lost);
	fflush(stdout);
	/* both have their figures before either closes: Y says so, X waits for it */
	if (is_x) {
		if (read(rd, &c, 1) != 1)
			printf("X: Y did not say it was done\n");
	} else if (write(wr, "d", 1) != 1) {
		printf("Y: could not tell X it was done\n");
	}
	end_close(&e);
	return 0;
}

static int cmd_pressure(const char *da, const char *db, unsigned int secs)
{
	const char *exe = getenv("RDMANYK_PRESSURE_X_EXE");
	int x2y[2], y2x[2], sx = 0, sy = 0;
	pid_t x, y;

	if (!secs || pipe(x2y) || pipe(y2x))
		return 2;
	fflush(stdout);
	y = fork();
	if (y == 0) {
		int r;

		close(x2y[1]);
		close(y2x[0]);
		r = pressure_end(0, db, x2y[0], y2x[1], secs);
		fflush(stdout);
		_exit(r);
	}
	x = fork();
	if (x == 0) {
		int r;

		close(x2y[0]);
		close(y2x[1]);
		if (exe && *exe) {
			char s[16], rfd[16], wfd[16];

			snprintf(s, sizeof(s), "%u", secs);
			snprintf(rfd, sizeof(rfd), "%d", y2x[0]);
			snprintf(wfd, sizeof(wfd), "%d", x2y[1]);
			execl(exe, exe, "pressure-x", da, s, rfd, wfd, (char *)NULL);
			printf("X: cannot run %s: %s\n", exe, strerror(errno));
			fflush(stdout);
			_exit(9);
		}
		r = pressure_end(1, da, y2x[0], x2y[1], secs);
		fflush(stdout);
		_exit(r);
	}
	close(x2y[0]);
	close(x2y[1]);
	close(y2x[0]);
	close(y2x[1]);
	if (x < 0 || y < 0)
		return 2;
	while (waitpid(x, &sx, 0) < 0 && errno == EINTR)
		;
	while (waitpid(y, &sy, 0) < 0 && errno == EINTR)
		;
	printf("pressure: X %s %d, Y %s %d%s\n", WIFEXITED(sx) ? "exit" : "signal", WIFEXITED(sx) ? WEXITSTATUS(sx) : WTERMSIG(sx),
	       WIFEXITED(sy) ? "exit" : "signal", WIFEXITED(sy) ? WEXITSTATUS(sy) : WTERMSIG(sy),
	       exe && *exe ? " (X ran as RDMANYK_PRESSURE_X_EXE)" : "");
	return WIFEXITED(sx) && !WEXITSTATUS(sx) && WIFEXITED(sy) && !WEXITSTATUS(sy) ? 0 : 1;
}

/* ---- hog: memory that must stay ----------------------------------------------------------- */

static int hog_child(unsigned long mib, unsigned int secs)
{
	const size_t chunk = 16u << 20, pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t total = (size_t)mib << 20, nchunks = (total + chunk - 1) / chunk, i, off;
	uint8_t **c = calloc(nchunks ? nchunks : 1, sizeof(*c));
	unsigned long passes = 0;
	double t0 = now_s(), t1;
	int fd;

	/* the out-of-memory killer's first choice: this process, not another of its group */
	fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, "1000", 4) != 4)
		printf("hog: could not make itself the out-of-memory killer's first choice (%s)\n", strerror(errno));
	if (fd >= 0)
		close(fd);
	if (!c)
		return 2;
	for (i = 0; i < nchunks; i++) {
		size_t len = total - i * chunk < chunk ? total - i * chunk : chunk;

		c[i] = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (c[i] == MAP_FAILED) {
			printf("hog: chunk %zu of %zu could not be mapped (%s)\n", i, nchunks, strerror(errno));
			return 2;
		}
		for (off = 0; off < len; off += pg)
			((volatile uint8_t *)c[i])[off] = 1;
	}
	t1 = now_s();
	printf("hog: %lu MiB allocated and touched in %.2f s (pid %d); touching every page until %u s have passed\n", mib,
	       t1 - t0, (int)getpid(), secs);
	fflush(stdout);
	while (now_s() - t0 < secs) {
		for (i = 0; i < nchunks; i++) {
			size_t len = total - i * chunk < chunk ? total - i * chunk : chunk;

			for (off = 0; off < len; off += pg)
				((volatile uint8_t *)c[i])[off]++;
		}
		passes++;
	}
	printf("hog: ran its time: %lu passes over every page of %lu MiB\n", passes, mib);
	return 0;
}

/* The memory is a child's, so that the hog can say whether it was killed: the parent allocates nothing. */
static int cmd_hog(unsigned long mib, unsigned int secs)
{
	double t0 = now_s();
	int st = 0;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		int r = hog_child(mib, secs);

		fflush(stdout);
		_exit(r);
	}
	if (pid < 0)
		return 2;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (WIFSIGNALED(st)) {
		printf("hog: killed by signal %d (%s) after %.1f s%s\n", WTERMSIG(st), strsignal(WTERMSIG(st)), now_s() - t0,
		       WTERMSIG(st) == SIGKILL ? " (a SIGKILL: in a memory-limited group, most likely the out-of-memory killer)" : "");
		return 1;
	}
	return WEXITSTATUS(st) ? 1 : 0;
}

/* ---- forkinit: ibv_fork_init() and a region across a fork ---------------------------------- */

/*
 * The order a program follows when it wants fork safety from libibverbs: ibv_fork_init() before anything else,
 * then the device opened, a region of 1 MiB registered and written, a fork. The child reads the region (a program
 * expects to be able to), writes to it and exits; the parent looks at its own copy, then deregisters. One line per
 * fact: the calls returned what they returned, nothing is judged here.
 */
static int cmd_forkinit(const char *devname)
{
	static const char *const fork_status[] = { "IBV_FORK_DISABLED", "IBV_FORK_ENABLED", "IBV_FORK_UNNEEDED" };
	const size_t len = 1u << 20;
	struct ibv_context *ctx;
	struct ibv_pd *pd = NULL;
	struct ibv_mr *mr = NULL;
	enum ibv_fork_status fs;
	uint8_t *buf;
	size_t i, same = 0;
	int ret, st = 0, p[2];
	pid_t pid;

	ret = ibv_fork_init();
	printf("forkinit: ibv_fork_init() returned %d%s%s\n", ret, ret ? ": " : "", ret ? strerror(ret < 0 ? -ret : ret) : "");
	fs = ibv_is_fork_initialized();
	printf("forkinit: ibv_is_fork_initialized() then returned %d (%s)\n", (int)fs,
	       (unsigned int)fs < 3 ? fork_status[fs] : "unknown");
	ctx = open_dev(devname);
	if (!ctx)
		return 2;
	pd = ibv_alloc_pd(ctx);
	buf = aligned_alloc(4096, len);
	if (!pd || !buf) {
		printf("forkinit: protection domain %s, buffer %s\n", pd ? "made" : "refused", buf ? "allocated" : "not allocated");
		return 2;
	}
	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(i * 7 + 3);
	mr = ibv_reg_mr(pd, buf, len, IBV_ACCESS_LOCAL_WRITE);
	printf("forkinit: ibv_reg_mr() of 1 MiB (written with a pattern before) %s%s\n", mr ? "returned a region" : "failed: ",
	       mr ? "" : strerror(errno));
	if (pipe(p))
		return 2;
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		size_t got = 0;

		close(p[0]);
		for (i = 0; i < len; i++)
			got += buf[i] == (uint8_t)(i * 7 + 3);
		if (write(p[1], &got, sizeof(got)) != sizeof(got))
			_exit(3);
		memset(buf, 0x5A, len);
		_exit(0);
	}
	close(p[1]);
	if (pid < 0) {
		printf("forkinit: fork() failed: %s\n", strerror(errno));
		return 2;
	}
	printf("forkinit: fork() returned a child (pid %d)\n", (int)pid);
	ret = (int)read(p[0], &same, sizeof(same));
	close(p[0]);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (ret == (int)sizeof(same))
		printf("forkinit: the child read the region: %zu of %zu bytes as the parent wrote them\n", same, len);
	else
		printf("forkinit: the child said nothing of what it read\n");
	if (WIFSIGNALED(st))
		printf("forkinit: the child was ended by signal %d (%s)\n", WTERMSIG(st), strsignal(WTERMSIG(st)));
	else
		printf("forkinit: the child wrote 0x5A over the region and exited with %d\n", WEXITSTATUS(st));
	for (i = 0, same = 0; i < len; i++)
		same += buf[i] == (uint8_t)(i * 7 + 3);
	printf("forkinit: the parent's region afterwards: %zu of %zu bytes as it wrote them\n", same, len);
	if (mr) {
		ret = ibv_dereg_mr(mr);
		printf("forkinit: ibv_dereg_mr() returned %d%s%s\n", ret, ret ? ": " : "", ret ? strerror(ret) : "");
	}
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	free(buf);
	return 0;
}

int main(int argc, char **argv)
{
	int ret = 2;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 3 && !strcmp(argv[1], "objs"))
		ret = cmd_objs(argv[2], argc > 3 && !strcmp(argv[3], "nobody"), argc > 3 && !strcmp(argv[3], "nopeer"));
	else if (argc >= 3 && !strcmp(argv[1], "claim"))
		ret = cmd_claim(argv[2], argc - 3, argv + 3);
	else if (argc >= 3 && !strcmp(argv[1], "fork"))
		ret = cmd_fork(argv[2]);
	else if (argc >= 3 && !strcmp(argv[1], "busy"))
		ret = cmd_busy(argv[2]);
	else if (argc >= 3 && !strcmp(argv[1], "objs-refused"))
		ret = cmd_objs_refused(argv[2]);
	else if (argc >= 4 && !strcmp(argv[1], "loop"))
		ret = cmd_loop(argv[2], argv[3]);
	else if (argc >= 3 && !strcmp(argv[1], "strand"))
		ret = cmd_strand(argv[2]);
	else if (argc >= 4 && !strcmp(argv[1], "eighth"))
		ret = cmd_eighth(argv[2], argv[3], argc >= 5 && !strcmp(argv[4], "big"));
	else if (argc >= 5 && !strcmp(argv[1], "rcold"))
		ret = cmd_rcold(argv[2], argv[3], argv[4], argc >= 6 && !strcmp(argv[5], "silent"));
	else if (argc >= 4 && !strcmp(argv[1], "rclike"))
		ret = cmd_rclike(argv[2], argv[3]);
	else if (argc >= 6 && !strcmp(argv[1], "loss"))
		ret = cmd_loss(argv[2], argv[3], argv[4], argv[5]);
	else if (argc >= 4 && !strcmp(argv[1], "events"))
		ret = cmd_events(argv[2], argv[3]);
	else if (argc >= 4 && !strcmp(argv[1], "share"))
		ret = cmd_share(argv[2], argv[3]);
	else if (argc >= 3 && !strcmp(argv[1], "teardown"))
		ret = cmd_teardown(argv[2], argc > 3 ? atoi(argv[3]) : 0);
	else if (argc >= 5 && !strcmp(argv[1], "pressure"))
		ret = cmd_pressure(argv[2], argv[3], (unsigned int)strtoul(argv[4], NULL, 0));
	else if (argc >= 6 && !strcmp(argv[1], "pressure-x"))	/* X of pressure, as RDMANYK_PRESSURE_X_EXE */
		ret = pressure_end(1, argv[2], atoi(argv[4]), atoi(argv[5]), (unsigned int)strtoul(argv[3], NULL, 0));
	else if (argc >= 4 && !strcmp(argv[1], "hog"))
		ret = cmd_hog(strtoul(argv[2], NULL, 0), (unsigned int)strtoul(argv[3], NULL, 0));
	else if (argc >= 3 && !strcmp(argv[1], "forkinit"))
		ret = cmd_forkinit(argv[2]);
	else
		fprintf(stderr, "usage: rdmany_devtest objs|claim|fork|busy <dev> ... | loop <devA> <devB>\n");
	if (argc > 1 && !strcmp(argv[1], "forkinit") && ret == 0)
		printf("forkinit: recorded (the calls returned what they returned)\n");
	else
		printf("%s: %s\n", argc > 1 ? argv[1] : "?", ret == 0 ? "PASS" : ret == 1 ? "FAIL" : "not run");
	return ret;
}
