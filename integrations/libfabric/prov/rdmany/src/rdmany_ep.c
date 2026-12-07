// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_ep.c - the reliable-datagram endpoint: its queue pairs, the data
 * path over IBV_WR_SEND (eager and segmented messages, acknowledgements for
 * delivery and match completion), matching through libfabric's util SRX,
 * progress, and failure handling (design 1.4, 1.5, 5).
 *
 * Locking: every application-side path holds the util endpoint's lock (a
 * mutex under FI_THREAD_SAFE, nothing otherwise); the util SRX takes the same
 * lock. The set-up thread (rdmany_cm.c) touches only connections it holds and
 * the event queues.
 */
#include "rdmany_fi.h"
#include "rdmany_mux.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define WRID_DESC	(1ULL << 62)
#define WRID_INLINE	(2ULL << 62)
#define WRID_ACK	(3ULL << 62)
#define WRID_KIND(w)	((w) & (3ULL << 62))
#define WRID_GEN(w)	((uint32_t)(((w) >> 32) & 0x3fffffff))
#define WRID_IDX(w)	((uint32_t)(w))

#define RDFI_SCQ_SIZE	16384

static inline struct rdfi_ep *ep_of(struct fid_ep *ep_fid)
{
	return container_of(ep_fid, struct rdfi_ep, util_ep.ep_fid);
}

static inline uint64_t op_id(const struct rdfi_tx_op *op)
{
	return ((uint64_t)(op->gen & 0xffff) << 16) | (op->idx & 0xffff);
}

/* A failed work completion's status as an error, before knowing why the queue pair failed (wc_failure). */
static int map_wc_status(enum ibv_wc_status st)
{
	switch (st) {
	case IBV_WC_WR_FLUSH_ERR:
		return FI_ECANCELED;
	case IBV_WC_RETRY_EXC_ERR:
	case IBV_WC_RNR_RETRY_EXC_ERR:
		return FI_ETIMEDOUT;
	default:
		return FI_EIO;
	}
}

/* Set in av_fail beside the error: the destination's link failed (conn_fail), so that a receive posted for it later
 * fails at once too (recv_refused). Without it the entry is a set-up that failed: only sends are refused. */
#define RDFI_AV_LINK	0x40000000

static void ep_progress_locked(struct rdfi_ep *ep);
static void conn_fail(struct rdfi_ep *ep, struct rdfi_conn *c, int err);
static fi_addr_t conn_src(struct rdfi_ep *ep, struct rdfi_conn *c);
static void srx_close(struct rdfi_ep *ep);

/* ---- a link failure, told from a peer's orderly close ---------------------------------------------------------
 *
 * Our verbs provider fails every queue pair of a link it gave up (stage R2's retries spent, or the peer taken for
 * lost by the keep-alive), and their requests complete flushed (IBV_WC_WR_FLUSH_ERR), as they do after the peer's
 * orderly close: the statuses cannot tell the two apart (a queue pair that only receives sees flushed receives in
 * either case). The provider can: rdmanydv_qp_failure (rdmany/include/rdmanydv.h, version node RDMANYDV_1) answers
 * why the queue pair is in the error state, as the engine recorded it when it failed the queue pair (its peer's
 * orderly close, or any other cause), by the time a failed completion of it can be read. The plug-in asks it once per
 * connection, at the connection's first failed completion (wc_failure); a verbs provider without it answers nothing,
 * and the failure is taken for a peer's close, as before (one line says so at the first queue pair).
 *
 * A link failure is reported as FI_EIO: what libfabric's verbs provider gives for every failed status but a flush
 * (prov/verbs/src/verbs_cq.c in 2.7.0, lines 284-285; on InfiniBand a lost link ends the requester's send with
 * IBV_WC_RETRY_EXC_ERR, hence FI_EIO there, and ofi_rxm passes it on with the application's context, rxm_cq.c,
 * rxm_handle_comp_error), on every send and receive pending toward that peer, with its context, receives posted for
 * that peer (FI_DIRECTED_RECV) included, and on later ones. MPICH 5.0.2 takes FI_EIO as fatal ("OFI poll failed",
 * ofi_events.c, the default case of MPIDI_OFI_handle_cq_error, which never reads the context), and Open MPI 5.0.10's
 * mtl ofi as MPI_ERR_INTERN (mtl_ofi.h, ompi_mtl_ofi_send_error_callback and ompi_mtl_ofi_recv_error_callback). A
 * flush was FI_ECANCELED, which MPICH takes for a cancellation: a send's entry is ignored (ofi_events.c: "default:
 * Assert?"), so an MPICH job hung for ever after a link failure (2026-12-01).
 *
 * A peer's orderly close is unchanged: a flush stays FI_ECANCELED (not written without a context), the set-up
 * socket's close FI_ECONNRESET, and receives posted for that peer stay posted. */

/*
 * A testing build's switch (make TESTING=1, RDFI_TESTING), read once, and a testing build's number; false and 0 in any
 * other build. In any other build they are macros that drop the switch's name, so that no FI_RDMANY_TEST_ name is in a
 * non-testing object at any optimisation level (Round 31, S4: as functions, -O0 kept the names as strings).
 */
#ifdef RDFI_TESTING
static bool test_switch_(const char *name, int *v)
{
	if (*v < 0) {
		const char *e = getenv(name);

		*v = e && atoi(e) ? 1 : 0;
	}
	return *v;
}

static uint64_t test_number_(const char *name, long long *v)
{
	if (*v < 0) {
		const char *e = getenv(name);

		*v = e ? strtoll(e, NULL, 0) : 0;
		if (*v < 0)
			*v = 0;
	}
	return (uint64_t)*v;
}
#define test_switch(name, v)	test_switch_(name, v)
#define test_number(name, v)	test_number_(name, v)
#else
#define test_switch(name, v)	((void)(v), false)
#define test_number(name, v)	((void)(v), (uint64_t)0)
#endif

/* FI_RDMANY_TEST_NO_SETUP_CHECK=1: a peer's buf_size is taken from the set-up clamped from above only, as before
 * 2026-12-01 (rdmany_cm.c, cm_msg_problem). FI_RDMANY_TEST_NO_ROOM_GUARD=1: the send path's own guard of a segment's
 * room is dropped (conn_push). With both, a forged reply with buf_size 16 overruns a send buffer on the first send
 * (tests/run-setup-rows.sh, the runs that must fail). */
bool rdfi_test_no_setup_check(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_SETUP_CHECK", &v);
}

bool rdfi_test_no_room_guard(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_ROOM_GUARD", &v);
}

/* FI_RDMANY_TEST_FAIL_UNEXP_ALLOC=<n>: the buffer of an unexpected message of n bytes or more fails to allocate, as a
 * peer's message as large as the maximum may (msg_start). FI_RDMANY_TEST_MAX_MSG=<n>: the largest message is n, so that
 * the tests stay small. FI_RDMANY_TEST_ANNOUNCE_MSG_SIZE=<n>: this end's first message's header announces n, whatever
 * its size (a peer that lies). FI_RDMANY_TEST_NO_MSG_CLAMP=1: a peer's announced size is not held to the largest
 * message, as before 2026-12-01 (tests/run-msgsize-rows.sh, its run that must fail). */
static bool test_fail_unexp_alloc(uint64_t size)
{
	static long long v = -1;
	uint64_t t = test_number("FI_RDMANY_TEST_FAIL_UNEXP_ALLOC", &v);

	return t && size >= t;
}

static bool test_no_msg_clamp(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_MSG_CLAMP", &v);
}

uint64_t rdfi_max_msg(void)
{
	static long long v = -1;
	uint64_t t = test_number("FI_RDMANY_TEST_MAX_MSG", &v);

	return t ? t : RDFI_MAX_MSG;
}

static uint64_t test_announce_msg(void)
{
	static long long v = -1;
	static bool used;
	uint64_t t = test_number("FI_RDMANY_TEST_ANNOUNCE_MSG_SIZE", &v);

	if (!t || used)
		return 0;
	used = true;
	return t;
}

bool rdfi_test_no_peer_check(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_PEER_CHECK", &v);
}

bool rdfi_test_no_src_bind(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_SRC_BIND", &v);
}

uint32_t rdfi_test_announce_addr(void)
{
#ifdef RDFI_TESTING
	static int init;
	static uint32_t a;

	if (!init) {
		const char *e = getenv("FI_RDMANY_TEST_ANNOUNCE_ADDR");
		struct in_addr in;

		init = 1;
		if (e && inet_pton(AF_INET, e, &in) == 1)
			a = in.s_addr;
	}
	return a;
#else
	return 0;
#endif
}

/* The cable proof's switches (rdmany_fi.h says what each does). */
bool rdfi_test_no_proof(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_PROOF", &v);
}

bool rdfi_test_no_server_proof(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_SERVER_PROOF", &v);
}

bool rdfi_test_no_reply_mac(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_REPLY_MAC", &v);
}

bool rdfi_test_no_presession_cap(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_PRESESSION_CAP", &v);
}

bool rdfi_test_key_alter(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_KEY_ALTER", &v);
}

bool rdfi_test_print_key(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_PRINT_KEY", &v);
}

bool rdfi_test_hide_position(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_HIDE_POSITION", &v);
}

int rdfi_test_random_fail(void)
{
	static long long v = -1;

	return (int)test_number("FI_RDMANY_TEST_RANDOM_FAIL", &v);
}

bool rdfi_test_getinfo_all(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_GETINFO_ALL", &v);
}

bool rdfi_test_no_uuid_check(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_UUID_CHECK", &v);
}

unsigned int rdfi_test_pass_delay_ms(void)
{
	static long long v = -1;

	return (unsigned int)test_number("FI_RDMANY_TEST_PASS_DELAY_MS", &v);
}

bool rdfi_test_accept_one(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_ACCEPT_ONE", &v);
}

bool rdfi_test_one_limiter(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_ONE_LIMITER", &v);
}

unsigned int rdfi_test_proof_delay_ms(void)
{
	static long long v = -1;

	return (unsigned int)test_number("FI_RDMANY_TEST_PROOF_DELAY_MS", &v);
}

bool rdfi_test_evict_oldest(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_EVICT_OLDEST", &v);
}

bool rdfi_test_evict_no_state(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_EVICT_NO_STATE", &v);
}

bool rdfi_test_thread_free(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_THREAD_FREE", &v);
}

void rdfi_test_torn_nap(void)
{
	static long long v = -1;
	static int done;
	unsigned int ms = (unsigned int)test_number("FI_RDMANY_TEST_TORN_NAP_MS", &v);

	if (ms && !__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) {
		struct timespec nap = { ms / 1000, (long)(ms % 1000) * 1000000 };

		nanosleep(&nap, NULL);
	}
}

bool rdfi_test_plain_slot(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_PLAIN_SLOT", &v);
}

bool rdfi_test_plain_torn(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_PLAIN_TORN", &v);
}

bool rdfi_test_no_request_mac(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_REQUEST_MAC", &v);
}

bool rdfi_test_early_request(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_EARLY_REQUEST", &v);
}

bool rdfi_test_second_guess(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_SECOND_GUESS", &v);
}

const char *rdfi_test_position_dir(void)
{
#ifdef RDFI_TESTING
	const char *e = getenv("FI_RDMANY_TEST_POSITION_DIR");

	return e && *e ? e : NULL;
#else
	return NULL;
#endif
}

/* FI_RDMANY_TEST_DEDUP_ID_ONLY=1: two connections are one peer's when their identifiers match, whatever their names,
 * as before 2026-12-02 (tests/run-ack-rows.sh, its run that must fail). FI_RDMANY_TEST_EP_ID=<n>: every endpoint of
 * this process takes identifier n (two endpoints, or two processes, that claim one identifier). FI_RDMANY_TEST_FORGE_ACKS=
 * <port>: the endpoint whose set-up listener has that port sends, on every connection it accepts, acknowledgements for
 * operations it was never sent (indices 0 to 15, generations 1 to 3): a peer that forges them. */
static bool test_dedup_id_only(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_DEDUP_ID_ONLY", &v);
}

static uint64_t test_ep_id(void)
{
	static long long v = -1;

	return test_number("FI_RDMANY_TEST_EP_ID", &v);
}

static void queue_ack(struct rdfi_ep *ep, struct rdfi_conn *c, uint32_t ack_id);

static void test_forge_acks(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	static long long v = -1;
	uint64_t port = test_number("FI_RDMANY_TEST_FORGE_ACKS", &v);

	if (!port || ntohs(ep->name.sin_port) != port)
		return;
	for (uint32_t gen = 1; gen <= 3; gen++)
		for (uint32_t idx = 0; idx < 16; idx++)
			queue_ack(ep, c, gen << 16 | idx);
}

uint32_t rdfi_test_announce_buf(void)
{
#ifdef RDFI_TESTING
	static long v = -1;

	if (v < 0) {
		const char *e = getenv("FI_RDMANY_TEST_ANNOUNCE_BUF_SIZE");

		v = e ? strtol(e, NULL, 0) : 0;
		if (v < 0)
			v = 0;
	}
	return (uint32_t)v;
#else
	return 0;
#endif
}

/* FI_RDMANY_TEST_LINKFAIL_CANCELED=1, in a testing build only (make TESTING=1, RDFI_TESTING): a link failure is told
 * as before, a flush (FI_ECANCELED), for the run that must fail (tests/run-linkfail.sh). */
static bool test_linkfail_canceled(void)
{
#ifdef RDFI_TESTING
	static int v = -1;

	if (v < 0) {
		const char *e = getenv("FI_RDMANY_TEST_LINKFAIL_CANCELED");

		v = e && atoi(e) ? 1 : 0;
	}
	return v;
#else
	return false;
#endif
}

/* The error a failed work completion gives its operation and its connection. When the provider says the
 * connection's queue pair failed for a cause other than its peer's orderly close (rdfi_qp_failure), the connection is
 * down for a link failure, and a flush is FI_EIO; else a flush is FI_ECANCELED (the peer's orderly close, this
 * endpoint's own close), as are the other statuses as before. */
static int wc_failure(struct rdfi_ep *ep, struct rdfi_conn *c, enum ibv_wc_status st)
{
	if (!test_linkfail_canceled() && !c->link_failed && c->qp && rdfi_qp_failure(c->qp) == RDFI_QP_FAILED)
		c->link_failed = true;
	if (st == IBV_WC_WR_FLUSH_ERR && c->link_failed)
		return FI_EIO;
	return map_wc_status(st);
}
static void conn_push(struct rdfi_ep *ep, struct rdfi_conn *c);

/* ---- pools ---------------------------------------------------------------- */

static struct rdfi_tx_op *op_alloc(struct rdfi_ep *ep)
{
	struct rdfi_tx_op *op;
	uint32_t idx, gen;

	if (dlist_empty(&ep->free_ops))
		return NULL;
	op = container_of(ep->free_ops.next, struct rdfi_tx_op, entry);
	dlist_remove(&op->entry);
	idx = op->idx;
	gen = (op->gen + 1) & 0xffff;
	memset(op, 0, offsetof(struct rdfi_tx_op, inline_copy));
	op->idx = idx;
	op->gen = gen;
	op->in_use = true;
	dlist_init(&op->entry);
	return op;
}

static void op_free(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	free(op->inject_buf);
	op->inject_buf = NULL;
	op->in_use = false;
	op->conn = NULL;
	dlist_insert_tail(&op->entry, &ep->free_ops);
}

static struct rdfi_desc *desc_alloc(struct rdfi_ep *ep)
{
	struct rdfi_desc *d;

	if (dlist_empty(&ep->free_descs))
		return NULL;
	d = container_of(ep->free_descs.next, struct rdfi_desc, entry);
	dlist_remove(&d->entry);
	d->gen = (d->gen + 1) & 0x3fffffff;
	return d;
}

static void desc_free(struct rdfi_ep *ep, struct rdfi_desc *d)
{
	d->op = NULL;
	d->conn = NULL;
	dlist_insert_tail(&d->entry, &ep->free_descs);
}

/* ---- queue pairs (called by the set-up thread) ----------------------------- */

static int qp_init_post(struct rdfi_conn *c);

int rdfi_conn_setup_qp(struct rdfi_conn *c)
{
	struct rdfi_ep *ep = c->ep;
	struct rdfi_domain *d = ep->domain;
	struct ibv_qp_init_attr init = {
		.send_cq = ep->scq,
		.recv_cq = ep->rcq,
		.cap = {
			.max_send_wr = RDFI_SQ_DEPTH,
			.max_recv_wr = (uint32_t)ep->rx_depth,
			.max_send_sge = 1,
			.max_recv_sge = 1,
			.max_inline_data = RDFI_INLINE_MAX,
		},
		.qp_type = IBV_QPT_RC,
		.sq_sig_all = 0,
	};

	if (c->qp)
		return 0;
	c->rx_depth = (uint32_t)ep->rx_depth;
	c->rx_buf_size = ep->buf_size;
	c->qp = rdfi_v.create_qp(d->pd, &init);
	if (!c->qp) {
		RDFI_WARN(FI_LOG_EP_CTRL, "%s: cannot create a queue pair: %s\n",
			  d->devname, strerror(errno));
		return -FI_ENOMEM;
	}
	/* this provider reads every completion status: failures are errors, not a stop */
	rdfi_qp_reads_status(c->qp);
	if (posix_memalign((void **)&c->rx_slab, 4096, (size_t)c->rx_depth * c->rx_buf_size)) {
		c->rx_slab = NULL;
		goto err;
	}
	c->rx_mr = rdfi_v.reg_mr(d->pd, c->rx_slab, (size_t)c->rx_depth * c->rx_buf_size,
				 IBV_ACCESS_LOCAL_WRITE);
	if (!c->rx_mr) {
		RDFI_WARN(FI_LOG_EP_CTRL, "cannot register receive buffers: %s\n", strerror(errno));
		goto err;
	}
	if (qp_init_post(c))
		goto err;
	return 0;
err:
	rdfi_conn_destroy_qp(c);
	return -FI_EIO;
}

/* The queue pair to INIT and every receive buffer posted, under the connection's present generation. */
static int qp_init_post(struct rdfi_conn *c)
{
	struct ibv_qp_attr attr = {
		.qp_state = IBV_QPS_INIT,
		.pkey_index = 0,
		.port_num = 1,
		.qp_access_flags = 0,
	};
	uint32_t i;
	int ret;

	ret = rdfi_v.modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX |
			       IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
	if (ret) {
		RDFI_WARN(FI_LOG_EP_CTRL, "queue pair to INIT: %s\n", strerror(ret));
		return -FI_EIO;
	}
	for (i = 0; i < c->rx_depth; i++) {
		struct ibv_sge sge = {
			.addr = (uintptr_t)(c->rx_slab + (size_t)i * c->rx_buf_size),
			.length = (uint32_t)c->rx_buf_size,
			.lkey = c->rx_mr->lkey,
		};
		struct ibv_recv_wr wr = { .wr_id = rdfi_wrid_rx(c, i), .sg_list = &sge, .num_sge = 1 };
		struct ibv_recv_wr *bad;

		if (ibv_post_recv(c->qp, &wr, &bad)) {
			RDFI_WARN(FI_LOG_EP_CTRL, "cannot post receive buffers\n");
			return -FI_EIO;
		}
	}
	return 0;
}

/* The listener's retry, in the set-up thread (RDFI_REQ_REBIND): the queue pair, in the error state, back to RESET, to
 * INIT with its receives posted again (under the connection's new generation: the old ones' flushed completions are
 * not read as its own), and bound again toward the same peer queue pair. Its number does not change, so the peer's
 * queue pair, bound toward it, needs nothing done. */
/* FI_RDMANY_TEST_REBIND_WRONG_QPN=1 (a testing build): the binding again goes toward the peer queue pair's number with
 * index 1, which no peer hands out, so that it fails (the retry's bound, "at most once"). FI_RDMANY_TEST_REBIND_DELAY_MS=
 * <n>: the set-up thread waits n ms before it binds again (an endpoint closed during a retry). */
static bool test_rebind_wrong_qpn(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_REBIND_WRONG_QPN", &v);
}

static uint64_t test_rebind_delay_ms(void)
{
	static long long v = -1;

	return test_number("FI_RDMANY_TEST_REBIND_DELAY_MS", &v);
}

int rdfi_conn_rebind_qp(struct rdfi_conn *c)
{
	struct ibv_qp_attr attr = { .qp_state = IBV_QPS_RESET };
	uint64_t delay = test_rebind_delay_ms();
	int ret;

	if (delay) {
		struct timespec nap = { (time_t)(delay / 1000), (long)(delay % 1000) * 1000000L };

		nanosleep(&nap, NULL);
	}

	if (!c->qp)
		return -FI_EIO;
	ret = rdfi_v.modify_qp(c->qp, &attr, IBV_QP_STATE);
	if (ret) {
		RDFI_WARN(FI_LOG_EP_CTRL, "queue pair to RESET: %s\n", strerror(ret));
		return -FI_EIO;
	}
	ret = qp_init_post(c);
	return ret ? ret : rdfi_conn_connect_qp(c, test_rebind_wrong_qpn() ? (c->peer_qpn & ~0xfffu) | 1 : c->peer_qpn,
						c->peer_gid);
}

int rdfi_conn_connect_qp(struct rdfi_conn *c, uint32_t qpn, const uint8_t gid[16])
{
	struct rdfi_domain *d = c->ep->domain;
	struct ibv_qp_attr attr;
	int ret;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_4096;
	attr.dest_qp_num = qpn;
	attr.rq_psn = 0;
	attr.max_dest_rd_atomic = 0;
	attr.min_rnr_timer = 12;
	attr.ah_attr.is_global = 1;
	memcpy(attr.ah_attr.grh.dgid.raw, gid, 16);
	attr.ah_attr.grh.sgid_index = (uint8_t)d->gid_index;
	attr.ah_attr.grh.hop_limit = 1;
	attr.ah_attr.port_num = 1;
	ret = rdfi_v.modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
			       IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
			       IBV_QP_MIN_RNR_TIMER);
	if (ret)
		return ret == ENOSPC || ret == -ENOSPC ? -FI_ENOSPC : -FI_EIO;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	attr.timeout = 14;
	attr.retry_cnt = 7;
	attr.rnr_retry = 7;
	attr.sq_psn = 0;
	attr.max_rd_atomic = 0;
	ret = rdfi_v.modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
			       IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
	return ret ? -FI_EIO : 0;
}

void rdfi_conn_destroy_qp(struct rdfi_conn *c)
{
	if (c->qp) {
		/* torn before the destroy, atomically: the set-up thread destroys a queue pair (RDFI_REQ_CLOSE) while
		 * the application side's progress may read the connection's flag (poll_rx) */
		if (rdfi_test_plain_torn())
			c->torn = true;
		else
			__atomic_store_n(&c->torn, true, __ATOMIC_RELEASE);
		rdfi_v.destroy_qp(c->qp);
		c->qp = NULL;
	}
	if (c->rx_mr) {
		rdfi_v.dereg_mr(c->rx_mr);
		c->rx_mr = NULL;
	}
	free(c->rx_slab);
	c->rx_slab = NULL;
}

/* ---- completions ------------------------------------------------------------ */

static fi_addr_t conn_src(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	uint32_t g;

	if (!c)
		return FI_ADDR_UNSPEC;
	if (c->fi_addr != FI_ADDR_UNSPEC)
		return c->fi_addr;
	g = (uint32_t)ofi_atomic_get32(&ep->av_gen);
	if (ep->util_ep.av && c->av_gen != g + 1) {
		c->fi_addr = ofi_ip_av_get_fi_addr(ep->util_ep.av, &c->peer_name);
		c->av_gen = g + 1;	/* never 0 once looked up */
	}
	return c->fi_addr;
}

static void op_report(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	uint64_t comp = op->flags & (FI_SEND | FI_MSG | FI_TAGGED);
	uint8_t kind = (op->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;

	if (op->err) {
		/* A failure is written to the CQ, even for an injected send or
		 * one without FI_COMPLETION (fi_msg(3), fi_inject: "If the
		 * transfer fails, an error entry will be written to the CQ"):
		 * an MPI library that injected its message must learn that it
		 * never left. An operation already reported (inject complete)
		 * or injected has no context to give (fi_cq(3): "other fields
		 * will be set to NULL or 0. This includes the op_context
		 * value"). Except a cancellation without a context: a work
		 * request flushed when its queue pair failed, or the
		 * endpoint's own close (FI_ECANCELED). fi_cancel(3) takes a
		 * context, so an operation without one has no cancellation to
		 * report, and a consumer takes every FI_ECANCELED entry for one
		 * of its own requests: MPICH 5.0.2's
		 * MPIDI_OFI_handle_cq_error dereferences its op_context (a
		 * crash at MPI_Finalize when the peer rank closed first). Its
		 * counter still counts it. */
		struct fi_cq_err_entry e = {
			.op_context = (op->flags & FI_INJECT) || op->reported ? NULL : op->context,
			.flags = comp,
			.err = op->err,
			.prov_errno = op->prov_errno,
		};

		if (ep->util_ep.tx_cq && (e.op_context || e.err != FI_ECANCELED))
			(void)ofi_peer_cq_write_error(ep->util_ep.tx_cq, &e);
		if (ep->util_ep.cntrs[CNTR_TX])
			ofi_ep_peer_tx_cntr_incerr(&ep->util_ep, kind);
		return;
	}
	if (op->reported)
		return;
	op->reported = true;
	if (!(op->flags & FI_INJECT) && (op->flags & FI_COMPLETION))
		(void)ofi_peer_cq_write(ep->util_ep.tx_cq, op->context, comp, 0, NULL,
					0, 0, FI_ADDR_NOTAVAIL);
	ofi_ep_peer_tx_cntr_inc(&ep->util_ep, kind);
}

/* A send is complete when every work request it posted has completed and,
 * for delivery or match completion, the peer's ACK has come. It succeeds
 * only if no work request failed. */
static void op_try_complete(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	if (op->segs_out || !op->started || op->posted < op->size || op->ack_wait)
		return;
	op_report(ep, op);
	dlist_remove(&op->entry);
	op_free(ep, op);
}

/* FI_RDMANY_TEST_ACK_ANY_CONN=1 (a testing build): an acknowledgement completes the operation it names whichever
 * connection it came on, as before 2026-12-01 (tests/run-ack-rows.sh, its run that must fail). */
static bool test_ack_any_conn(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_ACK_ANY_CONN", &v);
}

/* An acknowledgement from connection c: it completes an operation of this endpoint only if that operation went over
 * c (a peer acknowledges only what it was sent, never another peer's operation). D4 (round 23). */
static void ack_received(struct rdfi_ep *ep, struct rdfi_conn *c, uint32_t id)
{
	uint32_t idx = id & 0xffff, gen = id >> 16;
	struct rdfi_tx_op *op;

	if (idx >= ep->info->tx_attr->size)
		return;
	op = &ep->ops[idx];
	if (!op->in_use || (op->gen & 0xffff) != gen || !op->ack_wait)
		return;
	if (op->conn != c && !test_ack_any_conn()) {
		RDFI_WARN(FI_LOG_EP_DATA, "connection %u: an acknowledgement for an operation of another connection, "
			  "dropped\n", c->idx);
		return;
	}
	op->ack_wait = false;
	op_try_complete(ep, op);
}

static void queue_ack(struct rdfi_ep *ep, struct rdfi_conn *c, uint32_t ack_id)
{
	if (!c || c->state == RDFI_C_DOWN)
		return;
	if (c->nacks == c->acks_cap) {
		size_t ncap = c->acks_cap ? c->acks_cap * 2 : 16;
		uint32_t *n = realloc(c->acks, ncap * sizeof(*n));

		if (!n) {
			conn_fail(ep, c, FI_ENOMEM);
			return;
		}
		c->acks = n;
		c->acks_cap = ncap;
	}
	c->acks[c->nacks++] = ack_id;
	conn_push(ep, c);
}

/* ---- delivering into the application's buffers ------------------------------ */

static void deliver_complete(struct rdfi_ep *ep, struct fi_peer_rx_entry *e, size_t size,
			     uint64_t tag, uint64_t data, uint16_t hflags, fi_addr_t src)
{
	size_t posted = ofi_total_iov_len(e->iov, e->count);
	uint64_t comp = (e->flags & (FI_MSG | FI_TAGGED | FI_RECV)) |
			((hflags & RDFI_F_DATA) ? FI_REMOTE_CQ_DATA : 0);
	uint8_t kind = (e->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;
	void *buf = e->count ? e->iov[0].iov_base : NULL;

	if (!(ep->util_ep.caps & FI_SOURCE))
		src = FI_ADDR_NOTAVAIL;
	if (size > posted) {
		(void)ofi_peer_cq_write_error_trunc(ep->util_ep.rx_cq, e->context, comp,
						    posted, buf, data, tag, size - posted);
		ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, kind);
	} else {
		if (e->flags & FI_COMPLETION)
			(void)ofi_peer_cq_write(ep->util_ep.rx_cq, e->context, comp, size, buf,
						data, tag, src);
		ofi_ep_peer_rx_cntr_inc(&ep->util_ep, kind);
	}
	ep->srx->owner_ops->free_entry(e);
}

static void deliver_error(struct rdfi_ep *ep, struct fi_peer_rx_entry *e, int err)
{
	struct fi_cq_err_entry ce = {
		.op_context = e->context,
		.flags = e->flags & (FI_MSG | FI_TAGGED | FI_RECV),
		.err = err,
	};
	uint8_t kind = (e->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;

	/* as op_report(): no cancellation without a context (a receive posted with none) */
	if (ce.op_context || err != FI_ECANCELED)
		(void)ofi_peer_cq_write_error(ep->util_ep.rx_cq, &ce);
	ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, kind);
	ep->srx->owner_ops->free_entry(e);
}

/* An unexpected message goes: its buffer, and its hold on its connection (taken in msg_start, so that the connection's
 * memory stays while the message may still name it; unexp_conn tells whether it is still the live one). */
static void ux_free(struct rdfi_unexp *ux)
{
	if (ux->conn)
		rdfi_conn_put(ux->conn);
	free(ux->buf);
	free(ux);
}

static struct rdfi_conn *unexp_conn(struct rdfi_ep *ep, struct rdfi_unexp *ux)
{
	struct rdfi_conn *c = ux->conn;

	/* held by the message (ux_free), so its memory is there; the slot says whether it is still the live one */
	if (!c || ux->conn_idx >= RDFI_MAX_CONNS || __atomic_load_n(&ep->conns[ux->conn_idx], __ATOMIC_ACQUIRE) != c ||
	    c->gen != ux->conn_gen)
		return NULL;
	return c;
}

static void deliver_unexp(struct rdfi_ep *ep, struct rdfi_unexp *ux, struct fi_peer_rx_entry *e)
{
	size_t posted = ofi_total_iov_len(e->iov, e->count);
	struct rdfi_conn *c = unexp_conn(ep, ux);
	fi_addr_t src = c ? conn_src(ep, c) : ux->src;

	if (ux->hdr_flags & RDFI_F_ACK_MATCH)
		queue_ack(ep, c, ux->ack_id);
	if (ux->nomem) {
		/* its buffer could not be had (msg_start): this message alone fails */
		deliver_error(ep, e, FI_ENOMEM);
		ux_free(ux);
		return;
	}
	ofi_copy_to_iov(e->iov, e->count, 0, ux->buf, MIN(ux->size, posted));
	deliver_complete(ep, e, ux->size, ux->tag, ux->data, ux->hdr_flags, src);
	ux_free(ux);
}


/* util SRX peer operations: a posted receive matched a queued message. */
static int rdfi_srx_start(struct fi_peer_rx_entry *e)
{
	struct rdfi_unexp *ux = e->peer_context;
	struct rdfi_ep *ep = ux->ep;

	if (ux->failed) {
		deliver_error(ep, e, FI_ECONNRESET);
		ux_free(ux);
		return 0;
	}
	if (!ux->complete) {
		ux->matched = e;	/* finished when its last segment comes */
		if (ux->hdr_flags & RDFI_F_ACK_MATCH) {
			queue_ack(ep, unexp_conn(ep, ux), ux->ack_id);
			ux->hdr_flags &= ~RDFI_F_ACK_MATCH;
		}
		return 0;
	}
	deliver_unexp(ep, ux, e);
	return 0;
}

static int rdfi_srx_discard(struct fi_peer_rx_entry *e)
{
	struct rdfi_unexp *ux = e->peer_context;
	struct rdfi_ep *ep = ux->ep;

	if (ux->hdr_flags & RDFI_F_ACK_MATCH)
		queue_ack(ep, unexp_conn(ep, ux), ux->ack_id);
	if (!ux->complete && !ux->failed) {
		ux->discarded = true;	/* freed when its last segment comes */
		ux->entry = NULL;
		return 0;
	}
	ux_free(ux);
	return 0;
}

static struct fi_ops_srx_peer rdfi_srx_peer_ops = {
	.size = sizeof(struct fi_ops_srx_peer),
	.start_msg = rdfi_srx_start,
	.start_tag = rdfi_srx_start,
	.discard_msg = rdfi_srx_discard,
	.discard_tag = rdfi_srx_discard,
};

static void rdfi_srx_update(struct util_srx_ctx *srx, struct util_rx_entry *rx_entry)
{
	(void)srx;
	(void)rx_entry;
}

static fi_addr_t unexp_get_addr(struct fi_peer_rx_entry *e)
{
	struct rdfi_unexp *ux = e->peer_context;
	struct rdfi_conn *c = unexp_conn(ux->ep, ux);

	return c ? conn_src(ux->ep, c) : ux->src;
}

/* ---- receiving ---------------------------------------------------------------- */

/* The first (or only) part of a message. `c` is NULL for a send to self. */
static int msg_start(struct rdfi_ep *ep, struct rdfi_conn *c, fi_addr_t src,
		     const struct rdfi_hdr *h, const uint8_t *payload, size_t plen)
{
	struct fi_peer_match_attr attr = { .addr = src, .msg_size = h->size, .tag = h->tag };
	struct fi_peer_rx_entry *e = NULL;
	bool tagged = h->flags & RDFI_F_TAGGED;
	int ret;

	if (plen > h->size || (h->size > rdfi_max_msg() && !test_no_msg_clamp()))
		return -FI_EPROTO;	/* no buffer larger than the largest message is allocated for a peer */
	ret = tagged ? ep->srx->owner_ops->get_tag(ep->srx, &attr, &e) :
		       ep->srx->owner_ops->get_msg(ep->srx, &attr, &e);
	if (ret == -FI_ENOENT) {
		struct rdfi_unexp *ux = calloc(1, sizeof(*ux));

		if (!ux) {
			/* the entry is not queued yet: hand it back */
			ep->srx->owner_ops->free_entry(e);
			return -FI_ENOMEM;
		}
		/* a buffer as large as the peer announced, up to the largest message: when it cannot be had, the message
		 * is still followed to its end (its segments dropped) and fails at its match, alone */
		ux->buf = test_fail_unexp_alloc(h->size) ? NULL : malloc(h->size ? h->size : 1);
		ux->nomem = !ux->buf;
		ux->ep = ep;
		ux->entry = e;
		ux->conn = c;
		ux->conn_gen = c ? c->gen : 0;
		ux->conn_idx = c ? c->idx : RDFI_MAX_CONNS;
		if (c)
			ofi_atomic_inc32(&c->ref);
		ux->src = src;
		ux->size = h->size;
		ux->tag = h->tag;
		ux->data = h->data;
		ux->hdr_flags = h->flags;
		ux->ack_id = h->ack_id;
		if (ux->buf)
			memcpy(ux->buf, payload, plen);
		ux->received = plen;
		e->peer_context = ux;
		if (h->flags & RDFI_F_DATA) {
			e->flags |= FI_REMOTE_CQ_DATA;
			e->cq_data = h->data;
		}
		if (ux->received == ux->size) {
			ux->complete = true;
			if (h->flags & RDFI_F_ACK_DELIVERY)
				queue_ack(ep, c, h->ack_id);
		} else {
			c->rx = (struct rdfi_rx_cur){ .active = true, .unexp = ux,
						      .offset = plen, .size = h->size };
		}
		return tagged ? ep->srx->owner_ops->queue_tag(e) :
				ep->srx->owner_ops->queue_msg(e);
	}
	if (ret)
		return ret;

	if (h->flags & RDFI_F_ACK_MATCH)
		queue_ack(ep, c, h->ack_id);
	{
		size_t posted = ofi_total_iov_len(e->iov, e->count);

		ofi_copy_to_iov(e->iov, e->count, 0, (void *)payload, MIN(plen, posted));
		if (plen == h->size) {
			deliver_complete(ep, e, h->size, h->tag, h->data, h->flags, src);
			if (h->flags & RDFI_F_ACK_DELIVERY)
				queue_ack(ep, c, h->ack_id);
		} else {
			c->rx = (struct rdfi_rx_cur){
				.active = true, .entry = e, .offset = plen, .size = h->size,
				.posted_len = posted, .tag = h->tag, .data = h->data,
				.hdr_flags = h->flags, .ack_id = h->ack_id,
			};
		}
	}
	return 0;
}

static int msg_continue(struct rdfi_ep *ep, struct rdfi_conn *c, const uint8_t *payload,
			size_t plen)
{
	struct rdfi_rx_cur *cur = &c->rx;

	if (cur->offset + plen > cur->size)
		return -FI_EPROTO;
	if (cur->entry) {
		struct fi_peer_rx_entry *e = cur->entry;

		if (cur->offset < cur->posted_len)
			ofi_copy_to_iov(e->iov, e->count, cur->offset, (void *)payload,
					MIN(plen, cur->posted_len - cur->offset));
		cur->offset += plen;
		if (cur->offset == cur->size) {
			cur->active = false;
			cur->entry = NULL;
			deliver_complete(ep, e, cur->size, cur->tag, cur->data, cur->hdr_flags,
					 conn_src(ep, c));
			if (cur->hdr_flags & RDFI_F_ACK_DELIVERY)
				queue_ack(ep, c, cur->ack_id);
		}
		return 0;
	} else {
		struct rdfi_unexp *ux = cur->unexp;

		if (ux->buf)
			memcpy(ux->buf + ux->received, payload, plen);
		ux->received += plen;
		cur->offset += plen;
		if (ux->received < ux->size)
			return 0;
		cur->active = false;
		cur->unexp = NULL;
		ux->complete = true;
		if (ux->discarded) {
			/* discarding processes it: a delivery-complete sender is told */
			if (ux->hdr_flags & RDFI_F_ACK_DELIVERY)
				queue_ack(ep, c, ux->ack_id);
			ux_free(ux);
		} else if (ux->matched) {
			uint16_t want_delivery = ux->hdr_flags & RDFI_F_ACK_DELIVERY;
			uint32_t id = ux->ack_id;

			deliver_unexp(ep, ux, ux->matched);
			if (want_delivery)
				queue_ack(ep, c, id);
		} else if (ux->hdr_flags & RDFI_F_ACK_DELIVERY) {
			queue_ack(ep, c, ux->ack_id);
		}
		return 0;
	}
}

/* FI_RDMANY_TEST_MUTATE_RX=<seed>:<count> (a testing build): the first <count> segments this process receives each
 * have one field of their header changed at random (version, operation, flags, acknowledged id, size, tag, data) or
 * their length cut, before they are read, as a hostile peer may send them (tests/run-mutation.sh). One line when the
 * count is spent, with the number of each kind. In any other build, nothing. */
static size_t test_mutate_rx(uint8_t *data, size_t len)
{
#ifdef RDFI_TESTING
	static int init;
	static unsigned long left, kinds[8];
	static uint64_t x;
	uint64_t r, v;
	unsigned int k;

	if (!init) {
		char *e = getenv("FI_RDMANY_TEST_MUTATE_RX"), *end;

		init = 1;
		if (e) {
			x = strtoull(e, &end, 0) * 0x9e3779b97f4a7c15ull | 1;
			if (*end == ':')
				left = strtoul(end + 1, NULL, 0);
		}
	}
	if (!left || len < RDFI_HDR_SIZE)
		return len;
#define TEST_RND() (x ^= x << 13, x ^= x >> 7, x ^= x << 17, x)
	r = TEST_RND();
	k = (unsigned int)(r % 8);
	v = TEST_RND();
	switch (k) {
	case 0: data[0] = (uint8_t)v; break;					/* version */
	case 1: data[1] = (v & 1) ? (uint8_t)(v >> 8) : (uint8_t)((v >> 8) % 6); break; /* operation */
	case 2: { uint16_t f = (v & 1) ? (uint16_t)(v >> 8) : (uint16_t)(1u << ((v >> 8) % 16));
		  uint16_t o; memcpy(&o, data + 2, 2); o ^= f; memcpy(data + 2, &o, 2); break; }	/* flags */
	case 3: { uint32_t a = (uint32_t)(v >> 8); memcpy(data + 4, &a, 4); break; }		/* acknowledged id */
	case 4: { uint64_t sz, cand[] = { 0, 1, len - RDFI_HDR_SIZE - 1, len - RDFI_HDR_SIZE + 1, (uint32_t)v,
					     v, UINT64_MAX, 1ull << 30, (1ull << 30) + 1, 65536 };
		  sz = cand[(v >> 3) % (sizeof(cand) / sizeof(cand[0]))]; memcpy(data + 8, &sz, 8); break; } /* size */
	case 5: memcpy(data + 16, &v, 8); break;					/* tag */
	case 6: memcpy(data + 24, &v, 8); break;					/* data */
	default: len = (size_t)(v % len); break;					/* length cut */
	}
#undef TEST_RND
	kinds[k]++;
	if (!--left)
		fprintf(stderr, "libfabric provider rdmany: testing: header mutations done (version %lu, operation %lu, "
			"flags %lu, acknowledged id %lu, size %lu, tag %lu, data %lu, length %lu)\n", kinds[0], kinds[1],
			kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], kinds[7]);
	return len;
#else
	(void)data;
	return len;
#endif
}

static int rx_handle(struct rdfi_ep *ep, struct rdfi_conn *c, const uint8_t *data, size_t len)
{
	const struct rdfi_hdr *h = (const struct rdfi_hdr *)data;

	if (len < RDFI_HDR_SIZE || h->version != RDFI_WIRE_VERSION)
		return -FI_EPROTO;
	switch (h->op) {
	case RDFI_OP_ACK:
		ack_received(ep, c, h->ack_id);
		return 0;
	case RDFI_OP_EAGER:
	case RDFI_OP_SAR_FIRST:
		if (c->rx.active)
			return -FI_EPROTO;
		return msg_start(ep, c, conn_src(ep, c), h, data + RDFI_HDR_SIZE,
				 len - RDFI_HDR_SIZE);
	case RDFI_OP_SAR_NEXT:
		if (!c->rx.active)
			return -FI_EPROTO;
		return msg_continue(ep, c, data + RDFI_HDR_SIZE, len - RDFI_HDR_SIZE);
	default:
		return -FI_EPROTO;
	}
}

/* ---- sending ------------------------------------------------------------------ */

static int post_send(struct rdfi_ep *ep, struct rdfi_conn *c, uint64_t wr_id, void *addr,
		     uint32_t len, uint32_t lkey, bool inl)
{
	struct ibv_sge sge = { .addr = (uintptr_t)addr, .length = len, .lkey = lkey };
	struct ibv_send_wr wr = {
		.wr_id = wr_id,
		.sg_list = &sge,
		.num_sge = 1,
		.opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED | (inl ? IBV_SEND_INLINE : 0),
	};
	struct ibv_send_wr *bad;
	int ret;

	c->ever_sent = true;	/* the listener's retry is for a queue pair nothing was sent on */
	ret = ibv_post_send(c->qp, &wr, &bad);

	if (ret) {
		RDFI_WARN(FI_LOG_EP_DATA, "post_send failed: %s\n", strerror(ret));
		return -FI_EIO;
	}
	c->sq_out++;
	return 0;
}

static bool sq_room(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	return c->sq_out < RDFI_SQ_DEPTH && ep->sq_total < RDFI_SCQ_SIZE;
}

static void conn_push(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	if (c->state != RDFI_C_UP || !c->qp)
		return;

	while (c->nacks && sq_room(ep, c)) {
		struct rdfi_hdr h = { .version = RDFI_WIRE_VERSION, .op = RDFI_OP_ACK,
				      .ack_id = c->acks[0] };

		if (post_send(ep, c, WRID_ACK | ((uint64_t)c->gen << 32) | c->idx, &h,
			      sizeof(h), 0, true)) {
			conn_fail(ep, c, FI_EIO);
			return;
		}
		ep->sq_total++;
		memmove(c->acks, c->acks + 1, (c->nacks - 1) * sizeof(*c->acks));
		c->nacks--;
	}

	/* sends that moved here from a duplicate wait until the duplicate's own have
	 * completed (taken by the peer), so that their order is kept (FI_ORDER_SAS) */
	if (c->hold_for) {
		if (c->hold_for->state == RDFI_C_UP && (!dlist_empty(&c->hold_for->txq) ||
							!dlist_empty(&c->hold_for->active)))
			return;
		c->hold_for = NULL;
	}

	/* the set-up never gives a segment smaller than RDFI_MIN_PEER_BUF (cm_msg_problem); one no larger than a header
	 * would leave no room below (0: the loop would post empty segments for ever; less: room would wrap, and the copy
	 * overrun a send buffer). Guarded here too, whatever the set-up said. */
	if (c->seg_size <= RDFI_HDR_SIZE && !dlist_empty(&c->txq) && !rdfi_test_no_room_guard()) {
		RDFI_WARN(FI_LOG_EP_DATA, "connection %u: segment size %zu, no room for a payload\n", c->idx,
			  c->seg_size);
		conn_fail(ep, c, FI_EPROTO);
		return;
	}
	while (!dlist_empty(&c->txq)) {
		struct rdfi_tx_op *op = container_of(c->txq.next, struct rdfi_tx_op, entry);
		size_t room = c->seg_size - RDFI_HDR_SIZE;

		while ((op->posted < op->size || !op->started) && sq_room(ep, c)) {
			size_t len = MIN(room, op->size - op->posted);
			struct rdfi_hdr h = {
				.version = RDFI_WIRE_VERSION,
				.op = !op->started ? (op->size <= room ? RDFI_OP_EAGER :
						      RDFI_OP_SAR_FIRST) : RDFI_OP_SAR_NEXT,
				.flags = op->hdr_flags,
				.ack_id = (uint32_t)op_id(op),
				.size = op->started ? op->size : (test_announce_msg() ? : op->size),
				.tag = op->tag,
				.data = op->data,
			};

			if (!op->started && op->size <= RDFI_INLINE_PAYLOAD) {
				uint8_t buf[RDFI_INLINE_MAX];

				memcpy(buf, &h, sizeof(h));
				ofi_copy_from_iov(buf + RDFI_HDR_SIZE, len, op->iov, op->iov_count, 0);
				if (post_send(ep, c, WRID_INLINE | ((uint64_t)op->gen << 32) | op->idx,
					      buf, (uint32_t)(RDFI_HDR_SIZE + len), 0, true)) {
					conn_fail(ep, c, FI_EIO);
					return;
				}
			} else {
				struct rdfi_desc *d = desc_alloc(ep);

				if (!d)
					return;		/* again when a send buffer frees */
				memcpy(d->buf, &h, sizeof(h));
				ofi_copy_from_iov(d->buf + RDFI_HDR_SIZE, len, op->iov, op->iov_count,
						  op->posted);
				d->op = op;
				d->conn = c;
				if (post_send(ep, c, WRID_DESC | ((uint64_t)d->gen << 32) | d->idx,
					      d->buf, (uint32_t)(RDFI_HDR_SIZE + len), ep->tx_mr->lkey,
					      false)) {
					desc_free(ep, d);
					conn_fail(ep, c, FI_EIO);
					return;
				}
			}
			ep->sq_total++;
			op->started = true;
			op->posted += len;
			op->segs_out++;
		}
		if (op->posted < op->size || !op->started)
			return;
		dlist_remove(&op->entry);
		dlist_insert_tail(&op->entry, &c->active);
		/* everything is copied: the application's buffer is free again */
		if ((op->flags & FI_INJECT_COMPLETE) && !(op->flags & FI_INJECT) &&
		    !(op->hdr_flags & (RDFI_F_ACK_DELIVERY | RDFI_F_ACK_MATCH)))
			op_report(ep, op);	/* marks it reported: nothing more at the end */
	}
}

static void push_all(struct rdfi_ep *ep)
{
	struct dlist_entry *item, *tmp;

	dlist_foreach_safe(&ep->conn_list, item, tmp) {
		struct rdfi_conn *c = container_of(item, struct rdfi_conn, list_entry);

		if (!dlist_empty(&c->txq) || c->nacks)
			conn_push(ep, c);
	}
}

/* ---- connections: finding, failing ------------------------------------------- */

static bool same_name(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static int av_conn_reserve(struct rdfi_ep *ep, fi_addr_t a)
{
	size_t ncap;
	struct rdfi_conn **n;
	int *f;

	if (a < ep->av_conn_cap)
		return 0;
	ncap = ep->av_conn_cap ? ep->av_conn_cap : 64;
	while (ncap <= a)
		ncap *= 2;
	n = realloc(ep->av_conn, ncap * sizeof(*n));
	if (!n)
		return -FI_ENOMEM;
	memset(n + ep->av_conn_cap, 0, (ncap - ep->av_conn_cap) * sizeof(*n));
	ep->av_conn = n;
	f = realloc(ep->av_fail, ncap * sizeof(*f));
	if (!f)
		return -FI_ENOMEM;
	memset(f + ep->av_conn_cap, 0, (ncap - ep->av_conn_cap) * sizeof(*f));
	ep->av_fail = f;
	ep->av_conn_cap = ncap;
	return 0;
}

static struct rdfi_conn *conn_for_addr(struct rdfi_ep *ep, fi_addr_t dest, int *err)
{
	struct sockaddr_in *addr;
	struct rdfi_conn *c;
	struct dlist_entry *item;

	*err = 0;
	if (dest == FI_ADDR_UNSPEC || !ep->util_ep.av) {
		*err = -FI_EINVAL;
		return NULL;
	}
	if (av_conn_reserve(ep, dest)) {
		*err = -FI_ENOMEM;
		return NULL;
	}
	c = ep->av_conn[dest];
	if (c && c->state != RDFI_C_DOWN)
		return c;
	ep->av_conn[dest] = NULL;

	addr = ofi_ip_av_get_addr(ep->util_ep.av, dest);
	if (!addr) {
		*err = -FI_EINVAL;
		return NULL;
	}
	dlist_foreach(&ep->conn_list, item) {
		c = container_of(item, struct rdfi_conn, list_entry);
		if (c->state != RDFI_C_DOWN && !c->idle && same_name(&c->peer_name, addr)) {
			ep->av_conn[dest] = c;
			if (c->fi_addr == FI_ADDR_UNSPEC)
				c->fi_addr = dest;
			return c;
		}
	}
	c = rdfi_conn_alloc(ep);
	if (!c) {
		*err = -FI_EAGAIN;
		return NULL;
	}
	c->initiator = true;
	c->adopted = true;
	c->peer_name = *addr;
	c->fi_addr = dest;
	dlist_insert_tail(&c->list_entry, &ep->conn_list);
	ep->av_conn[dest] = c;
	if (rdfi_cm_connect(ep, c)) {
		conn_fail(ep, c, FI_ENOMEM);
		*err = -FI_ENOMEM;
		return NULL;
	}
	return c;
}

static void fail_ops(struct rdfi_ep *ep, struct dlist_entry *list, int err)
{
	while (!dlist_empty(list)) {
		struct rdfi_tx_op *op = container_of(list->next, struct rdfi_tx_op, entry);

		if (!op->err)
			op->err = err;
		op->segs_out = 0;
		op->started = true;
		op->posted = op->size;
		op->ack_wait = false;
		op_try_complete(ep, op);	/* removes it from the list */
	}
}

/* A link failure (conn_fail): every receive posted for that peer, in the util SRX's per-source queues (FI_DIRECTED_RECV),
 * completes with the connection's error and its context, as fi_cancel's entries do (util_srx.c, util_cancel_entry)
 * but with that error. A receive for any source stays posted: another peer may match it. A multi-receive buffer in use
 * by a message arriving stays too (its message fails with the connection). The SRX's lock is the endpoint's, held. */
static void fail_directed_recvs(struct rdfi_ep *ep, struct rdfi_conn *c, int err)
{
	struct util_srx_ctx *srx;
	fi_addr_t a = conn_src(ep, c);
	int q;

	if (!ep->srx_ep || a == FI_ADDR_UNSPEC || a > (fi_addr_t)OFI_IDX_MAX_INDEX || !ep->util_ep.rx_cq)
		return;
	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	if (!srx->dir_recv)
		return;	/* without FI_DIRECTED_RECV no receive names a source */
	for (q = 0; q < 2; q++) {
		struct ofi_dyn_arr *arr = q ? &srx->src_recv_queues : &srx->src_trecv_queues;
		uint64_t flags = q ? FI_MSG | FI_RECV : FI_TAGGED | FI_RECV;
		struct slist *queue = ofi_array_at(arr, (int)a);
		struct slist_entry *item, *prev = NULL;

		if (!queue)
			continue;
		item = queue->head;
		while (item) {
			struct util_rx_entry *rx = container_of(item, struct util_rx_entry, s_entry);
			struct slist_entry *next = item->next;
			struct fi_cq_err_entry e = {
				.op_context = rx->peer_entry.context,
				.flags = flags | (rx->peer_entry.flags & FI_MULTI_RECV),
				.tag = rx->peer_entry.tag,
				.err = err,
				.prov_errno = -err,
			};

			if ((rx->peer_entry.flags & FI_MULTI_RECV) && rx->multi_recv_ref) {
				prev = item;
				item = next;
				continue;
			}
			slist_remove(queue, item, prev);
			(void)ofi_peer_cq_write_error(ep->util_ep.rx_cq, &e);
			ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, q ? ofi_op_msg : ofi_op_tagged);
			ofi_buf_free(rx);
			item = next;
		}
	}
}

/* Takes a connection down: nothing more is sent or received on it; every
 * operation still pending on it completes with an error; no later work
 * completion for it is taken (index and generation no longer match).
 * For a link failure (c->link_failed, wc_failure) the error is the
 * connection's on everything pending toward the peer, receives posted for it
 * included, and on what is posted for it later; for a peer's orderly close a
 * message cut short fails with FI_ECONNRESET and receives stay posted, as
 * before. */
static void conn_fail(struct rdfi_ep *ep, struct rdfi_conn *c, int err)
{
	size_t i;
	int rx_err;

	if (c->state == RDFI_C_DOWN && rdfi_conn_torn(c))
		return;
	c->state = RDFI_C_DOWN;
	if (!c->err)
		c->err = err;
	rx_err = c->link_failed ? c->err : FI_ECONNRESET;

	if (c->rx.active) {
		if (c->rx.entry) {
			deliver_error(ep, c->rx.entry, rx_err);
		} else if (c->rx.unexp) {
			struct rdfi_unexp *ux = c->rx.unexp;

			ux->failed = true;
			if (ux->discarded) {
				ux_free(ux);
			} else if (ux->matched) {
				deliver_error(ep, ux->matched, rx_err);
				ux_free(ux);
			} else {
				/* still queued as unexpected: never to be delivered */
				ep->srx->owner_ops->free_entry(ux->entry);
				ux_free(ux);
			}
		}
		memset(&c->rx, 0, sizeof(c->rx));
	}

	/* the device stops using our buffers once the queue pair is gone */
	ep->sq_total -= MIN(ep->sq_total, c->sq_out);
	c->sq_out = 0;
	/* Nothing of the queue pair is taken any more (torn). It is destroyed
	 * by the set-up thread (RDFI_REQ_CLOSE), not here: a device's destroy
	 * may wait, and the application must first read the errors written
	 * below and end; the thread also never races its own set-up of the
	 * same queue pair that way. Without the thread (the endpoint closes),
	 * here. */
	if (!ep->cm_running)
		rdfi_conn_destroy_qp(c);
	__atomic_store_n(&c->torn, true, __ATOMIC_RELEASE);
	for (i = 0; i < RDFI_TX_DESCS; i++) {
		struct rdfi_desc *d = &ep->descs[i];

		if (d->conn == c) {
			d->gen = (d->gen + 1) & 0x3fffffff;
			desc_free(ep, d);
		}
	}
	fail_ops(ep, &c->txq, c->err);
	fail_ops(ep, &c->active, c->err);
	c->nacks = 0;
	if (c->link_failed) {
		fi_addr_t a = conn_src(ep, c);

		fail_directed_recvs(ep, c, c->err);
		/* later sends to it fail at once (send_common), later receives for it too (recv_refused) */
		if (a != FI_ADDR_UNSPEC && !av_conn_reserve(ep, a))
			ep->av_fail[a] = c->err | RDFI_AV_LINK;
		RDFI_WARN(FI_LOG_EP_DATA, "connection %u: the link failed (%s): its operations and the receives "
			  "posted for its peer complete with that error\n", c->idx, fi_strerror(c->err));
	}

	for (i = 0; i < ep->av_conn_cap; i++) {
		if (ep->av_conn[i] == c)
			ep->av_conn[i] = NULL;
	}
	{
		struct dlist_entry *item;

		dlist_foreach(&ep->conn_list, item) {
			struct rdfi_conn *x = container_of(item, struct rdfi_conn, list_entry);

			if (x->hold_for == c)
				x->hold_for = NULL;	/* pushed at the next progress */
		}
	}
	if (ep->cm_running)
		(void)rdfi_cm_close(ep, c);
	if (c->adopted) {
		dlist_remove_init(&c->list_entry);
		c->adopted = false;
		rdfi_conn_put(c);	/* the application side's reference */
	}
}

/* FI_RDMANY_TEST_KEEP_DIRECTED=1 (a testing build): receives posted for a peer whose set-up session ended stay
 * posted, as before 2026-12-02 (fault 1's must-fail). */
static bool test_keep_directed(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_KEEP_DIRECTED", &v);
}

/* Fault 1 of the MPI hang (2026-12-01): the peer's set-up session ended (its socket closed: its process left or
 * closed its endpoint) and this end has no other live connection to it. A receive posted for that peer alone (the
 * util SRX's per-source queues, FI_DIRECTED_RECV) can never be matched by it again: it completes with the
 * connection's error (FI_ECONNRESET), as at a link failure. A receive for any source stays posted (another peer may
 * match it): an application that waits for one bounds its own wait. */
static void peer_session_ended(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	fi_addr_t a = conn_src(ep, c);
	struct dlist_entry *item;

	if (c->link_failed || a == FI_ADDR_UNSPEC || test_keep_directed())
		return;	/* a link failure failed them already (conn_fail) */
	dlist_foreach(&ep->conn_list, item) {
		struct rdfi_conn *x = container_of(item, struct rdfi_conn, list_entry);

		if (x != c && x->state != RDFI_C_DOWN && conn_src(ep, x) == a)
			return;
	}
	fail_directed_recvs(ep, c, FI_ECONNRESET);
}

/* ---- one connection per peer endpoint ---------------------------------------- */

/* Two connections to the same peer endpoint: both ends sent first at once, as
 * MPI does in its first collective. Both ends then send on the one initiated by
 * the endpoint with the lower identifier, so that each direction's
 * acknowledgements and credits ride the other's traffic on one queue pair; the
 * other stays, idle, until the endpoint closes (closing it would race the
 * peer's last sends on it). Sends moved over wait until the duplicate's own
 * have completed. */
static void conn_dedup(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	struct rdfi_conn *o = NULL, *w, *l;
	struct dlist_entry *item;
	size_t i;

	if (!c->peer_id || c->idle)
		return;
	dlist_foreach(&ep->conn_list, item) {
		struct rdfi_conn *x = container_of(item, struct rdfi_conn, list_entry);

		/* one peer endpoint: the same identifier and the same name (an identifier alone is what the peer
		 * says; a host that took another's would otherwise have its connection stand for the other's) */
		if (x != c && x->state == RDFI_C_UP && !x->idle && x->peer_id == c->peer_id &&
		    (same_name(&x->peer_name, &c->peer_name) || test_dedup_id_only())) {
			o = x;
			break;
		}
	}
	if (!o)
		return;
	if (c->initiator != o->initiator) {
		bool mine = ep->ep_id < c->peer_id;	/* the one this end initiated wins */

		w = c->initiator == mine ? c : o;
	} else {
		w = c->idx < o->idx ? c : o;
	}
	l = w == c ? o : c;
	l->idle = true;
	if (w->fi_addr == FI_ADDR_UNSPEC)
		w->fi_addr = l->fi_addr;
	for (i = 0; i < ep->av_conn_cap; i++) {
		if (ep->av_conn[i] == l)
			ep->av_conn[i] = w;
	}
	if (!dlist_empty(&l->txq) || !dlist_empty(&l->active))
		w->hold_for = l;
	RDFI_INFO(FI_LOG_EP_CTRL, "two connections to one peer: %u carries the sends, %u stays idle\n",
		  w->idx, l->idx);
	conn_push(ep, w);
}

/* ---- events from the set-up thread ------------------------------------------- */

static void poll_rx(struct rdfi_ep *ep);
static void poll_tx(struct rdfi_ep *ep);

static void process_cm_events(struct rdfi_ep *ep)
{
	struct dlist_entry evs;

	dlist_init(&evs);
	pthread_mutex_lock(&ep->cm_lock);
	while (!dlist_empty(&ep->cm_events)) {
		struct dlist_entry *e = ep->cm_events.next;

		dlist_remove(e);
		dlist_insert_tail(e, &evs);
	}
	ofi_atomic_set32(&ep->cm_pending, 0);
	pthread_mutex_unlock(&ep->cm_lock);
	rdfi_conn_reap(ep);

	while (!dlist_empty(&evs)) {
		struct rdfi_cm_event *ev = container_of(evs.next, struct rdfi_cm_event, entry);
		struct rdfi_conn *c = ev->conn;
		bool keep_ref = false;

		dlist_remove(&ev->entry);
		switch (ev->type) {
		case RDFI_EV_UP:
			if (c->state == RDFI_C_CONNECTING) {
				RDFI_INFO(FI_LOG_EP_CTRL, "connection %u up (initiated), queue pair %u\n",
					  c->idx, c->qp ? c->qp->qp_num : 0);
				c->state = RDFI_C_UP;
				conn_push(ep, c);
				conn_dedup(ep, c);
			}
			break;
		case RDFI_EV_NEW:
			if (!c->adopted && c->state != RDFI_C_DOWN) {
				RDFI_INFO(FI_LOG_EP_CTRL, "connection %u up (accepted), queue pair %u\n",
					  c->idx, c->qp ? c->qp->qp_num : 0);
				c->adopted = true;
				c->state = RDFI_C_UP;
				dlist_insert_tail(&c->list_entry, &ep->conn_list);
				keep_ref = true;	/* the event's reference becomes the application's */
				conn_dedup(ep, c);
				test_forge_acks(ep, c);
			}
			break;
		case RDFI_EV_FAILED:
			/* Remembered for the destination: later sends to it fail at
			 * once (an injected send has no context to report a failure
			 * on, and some consumers drop such reports: Open MPI's btl
			 * ofi), instead of dialling again for ever. Forgotten at an
			 * AV remove. */
			if (c->initiator && c->fi_addr != FI_ADDR_UNSPEC && c->fi_addr < ep->av_conn_cap)
				ep->av_fail[c->fi_addr] = ev->err ? ev->err : FI_EIO;
			if (c->state != RDFI_C_DOWN)
				conn_fail(ep, c, ev->err ? ev->err : FI_EIO);
			break;
		case RDFI_EV_REBOUND:
			if (c->state == RDFI_C_CONNECTING) {
				if (ev->err) {
					conn_fail(ep, c, FI_EIO);
				} else {
					c->state = RDFI_C_UP;
					conn_push(ep, c);
				}
			}
			break;
		case RDFI_EV_CLOSED:
			if (c->state != RDFI_C_DOWN) {
				/* take what already arrived before tearing down */
				poll_rx(ep);
				poll_tx(ep);
				if (c->state != RDFI_C_DOWN)
					conn_fail(ep, c, FI_ECONNRESET);
			}
			peer_session_ended(ep, c);
			break;
		default:
			break;
		}
		if (!keep_ref)
			rdfi_conn_put(c);
		free(ev);
	}
}

/* ---- progress ------------------------------------------------------------------ */

static void poll_tx(struct rdfi_ep *ep)
{
	struct ibv_wc wc[32];
	int n, i;

	while ((n = ibv_poll_cq(ep->scq, 32, wc)) > 0) {
		for (i = 0; i < n; i++) {
			uint64_t w = wc[i].wr_id;
			uint32_t idx = WRID_IDX(w), gen = WRID_GEN(w);
			struct rdfi_conn *c = NULL;
			struct rdfi_tx_op *op = NULL;

			switch (WRID_KIND(w)) {
			case WRID_DESC: {
				struct rdfi_desc *d;

				if (idx >= RDFI_TX_DESCS)
					continue;
				d = &ep->descs[idx];
				if (d->gen != gen || !d->conn)
					continue;	/* its connection was torn down */
				c = d->conn;
				op = d->op;
				desc_free(ep, d);
				break;
			}
			case WRID_INLINE:
				if (idx >= ep->info->tx_attr->size)
					continue;
				op = &ep->ops[idx];
				if (!op->in_use || (op->gen & 0xffff) != (gen & 0xffff) || !op->conn)
					continue;
				c = op->conn;
				break;
			case WRID_ACK:
				if (idx >= RDFI_MAX_CONNS)
					continue;
				c = __atomic_load_n(&ep->conns[idx], __ATOMIC_ACQUIRE);
				if (!c || c->gen != gen)
					continue;
				break;
			default:
				continue;
			}
			if (rdfi_conn_torn(c))
				continue;
			if (c->sq_out)
				c->sq_out--;
			if (ep->sq_total)
				ep->sq_total--;
			if (wc[i].status != IBV_WC_SUCCESS) {
				int err;

				RDFI_WARN(FI_LOG_EP_DATA, "send completion with status %s\n",
					  rdfi_v.wc_status_str(wc[i].status));
				err = wc_failure(ep, c, wc[i].status);
				if (op) {
					op->segs_out--;
					if (!op->err) {
						op->err = err;
						op->prov_errno = wc[i].status;
					}
				}
				conn_fail(ep, c, err);
				continue;
			}
			if (op) {
				op->segs_out--;
				op_try_complete(ep, op);
			}
		}
	}
	push_all(ep);
}

/* FI_RDMANY_TEST_NO_LISTEN_RETRY=1 (a testing build): no listener's retry, as before 2026-12-02 (its must-fail). */
static bool test_no_listen_retry(void)
{
	static int v = -1;

	return test_switch("FI_RDMANY_TEST_NO_LISTEN_RETRY", &v);
}

/* The listener's retry (rdmany_fi.h, RDFI_REBIND_MS): only a connection this end accepted on which nothing completed
 * successfully and nothing was posted to send (so nothing can be delivered twice), within the keep-alive's time of its
 * set-up, at most RDFI_REBIND_MAX times. That is not "never up": a binding that came up, stayed idle and failed
 * within that time in the same session qualifies (open: the provider's cause cannot tell it from a new session).
 * Only a flushed receive counts: a first message that completed with another error status (a faulty or hostile peer)
 * fails the connection, for a binding that carried a message cannot be bound again without losing what its peer
 * sends after (seen 2026-12-02: the peer's later sends completed and never arrived). Its sends wait (connecting) until
 * the set-up thread has bound it again (RDFI_EV_REBOUND). True when the failure is taken this way.
 * FI_RDMANY_TEST_FIRST_RX_ERROR=1 (a testing build): the first receive completion of each connection this end accepted
 * is read as failed (IBV_WC_LOC_LEN_ERR): that corner, which must not be bound again. */
static bool test_first_rx_error(struct rdfi_conn *c)
{
	static int v = -1;

	return !c->initiator && !c->ever_ok && test_switch("FI_RDMANY_TEST_FIRST_RX_ERROR", &v);
}

static bool conn_try_rebind(struct rdfi_ep *ep, struct rdfi_conn *c, enum ibv_wc_status st)
{
	if (st != IBV_WC_WR_FLUSH_ERR || c->initiator || !c->adopted || c->ever_ok || c->ever_sent ||
	    c->rebinds >= RDFI_REBIND_MAX || !c->qp ||
	    c->state != RDFI_C_UP || rdfi_now_ms() - c->setup_ms > RDFI_REBIND_MS || test_no_listen_retry())
		return false;
	c->rebinds++;
	/* the old incarnation's flushed receives carry the old generation: not read as this one's */
	c->gen = ++ep->conn_gens[c->idx] & 0xfffff;
	c->state = RDFI_C_CONNECTING;
	if (rdfi_cm_rebind(ep, c)) {	/* the request holds its own reference */
		c->state = RDFI_C_UP;
		return false;
	}
	RDFI_WARN(FI_LOG_EP_DATA, "connection %u: receive completion with status %s before any success: its queue "
		  "pair is bound again\n", c->idx, rdfi_v.wc_status_str(st));
	return true;
}

static void poll_rx(struct rdfi_ep *ep)
{
	struct ibv_wc wc[32];
	int n, i;

	while ((n = ibv_poll_cq(ep->rcq, 32, wc)) > 0) {
		for (i = 0; i < n; i++) {
			uint64_t w = wc[i].wr_id;
			uint32_t idx = (uint32_t)(w >> 20) & 0xfffff;
			uint32_t gen = (uint32_t)(w >> 40);
			uint32_t buf = (uint32_t)w & 0xfffff;
			struct rdfi_conn *c;
			uint8_t *data;
			int ret;

			if (idx >= RDFI_MAX_CONNS)
				continue;
			c = __atomic_load_n(&ep->conns[idx], __ATOMIC_ACQUIRE);
			if (!c || c->gen != gen)
				continue;
			if (rdfi_conn_torn(c)) {
				rdfi_test_torn_nap();
				continue;
			}
			if (buf >= c->rx_depth)
				continue;
			if (wc[i].status == IBV_WC_SUCCESS && c->rebinds == 0 && test_first_rx_error(c))
				wc[i].status = IBV_WC_LOC_LEN_ERR;
			if (wc[i].status != IBV_WC_SUCCESS) {
				if (!c->adopted) {
					process_cm_events(ep);	/* its NEW event is queued already */
					c = __atomic_load_n(&ep->conns[idx], __ATOMIC_ACQUIRE);
					if (!c || c->gen != gen || rdfi_conn_torn(c))
						continue;
				}
				if (c->state != RDFI_C_DOWN && !conn_try_rebind(ep, c, wc[i].status)) {
					RDFI_WARN(FI_LOG_EP_DATA, "receive completion with status %s\n",
						  rdfi_v.wc_status_str(wc[i].status));
					conn_fail(ep, c, wc_failure(ep, c, wc[i].status));
				}
				continue;
			}
			c->ever_ok = true;
			if (!c->adopted) {
				process_cm_events(ep);	/* its NEW event is queued already */
				c = __atomic_load_n(&ep->conns[idx], __ATOMIC_ACQUIRE);
				if (!c || c->gen != gen || rdfi_conn_torn(c))
					continue;
			}
			if (c->state == RDFI_C_DOWN)
				continue;
			data = c->rx_slab + (size_t)buf * c->rx_buf_size;
			ret = rx_handle(ep, c, data, test_mutate_rx((uint8_t *)data, wc[i].byte_len));
			if (ret) {
				RDFI_WARN(FI_LOG_EP_DATA, "bad message from a peer (%s): connection "
					  "dropped\n", fi_strerror(-ret));
				conn_fail(ep, c, FI_EIO);
				continue;
			}
			if (c->state != RDFI_C_DOWN && c->qp) {
				struct ibv_sge sge = { .addr = (uintptr_t)data,
						       .length = (uint32_t)c->rx_buf_size,
						       .lkey = c->rx_mr->lkey };
				struct ibv_recv_wr rwr = { .wr_id = w, .sg_list = &sge, .num_sge = 1 };
				struct ibv_recv_wr *bad;

				if (ibv_post_recv(c->qp, &rwr, &bad))
					conn_fail(ep, c, FI_EIO);
			}
		}
	}
}

/* Called by the AV's insert and remove, synchronously (as rxm does): a peer
 * just inserted gets its fi_addr on its connections and on the messages of it
 * that wait unexpected, so that a directed receive posted right after the
 * insert matches them. After a remove, every binding is looked up again. */
void rdfi_ep_av_changed(struct rdfi_ep *ep, bool removed)
{
	struct dlist_entry *item;

	if (ep->mux) {
		rdfi_mux_ep_av_changed(ep, removed);
		return;
	}

	ofi_genlock_lock(&ep->util_ep.lock);
	ofi_atomic_inc32(&ep->av_gen);
	if (removed && ep->av_conn) {
		memset(ep->av_conn, 0, ep->av_conn_cap * sizeof(*ep->av_conn));
		memset(ep->av_fail, 0, ep->av_conn_cap * sizeof(*ep->av_fail));
	}
	dlist_foreach(&ep->conn_list, item) {
		struct rdfi_conn *c = container_of(item, struct rdfi_conn, list_entry);

		if (removed)
			c->fi_addr = FI_ADDR_UNSPEC;
		(void)conn_src(ep, c);
	}
	if (ep->srx)
		ep->srx->owner_ops->foreach_unspec_addr(ep->srx, unexp_get_addr);
	ofi_genlock_unlock(&ep->util_ep.lock);
}

static void ep_progress_locked(struct rdfi_ep *ep)
{
	if (!ep->enabled)
		return;
	if (ofi_atomic_get32(&ep->cm_pending))
		process_cm_events(ep);
	poll_rx(ep);
	poll_tx(ep);
}

static void rdfi_ep_progress(struct util_ep *uep)
{
	struct rdfi_ep *ep = container_of(uep, struct rdfi_ep, util_ep);

	ofi_genlock_lock(&ep->util_ep.lock);
	ep_progress_locked(ep);
	ofi_genlock_unlock(&ep->util_ep.lock);
}

/* ---- the send calls ------------------------------------------------------------- */

static bool is_self(struct rdfi_ep *ep, fi_addr_t dest)
{
	struct sockaddr_in *a;

	if (!ep->util_ep.av || dest == FI_ADDR_UNSPEC)
		return false;
	a = ofi_ip_av_get_addr(ep->util_ep.av, dest);
	return a && same_name(a, &ep->name);
}

static ssize_t send_self(struct rdfi_ep *ep, struct rdfi_tx_op *op, fi_addr_t dest)
{
	struct rdfi_hdr h = {
		.version = RDFI_WIRE_VERSION, .op = RDFI_OP_EAGER,
		.flags = op->hdr_flags & (RDFI_F_TAGGED | RDFI_F_DATA),
		.size = op->size, .tag = op->tag, .data = op->data,
	};
	uint8_t *flat = NULL;
	const uint8_t *payload;
	int ret;

	if (op->iov_count == 1 || op->size == 0) {
		payload = op->iov_count ? op->iov[0].iov_base : NULL;
	} else {
		flat = malloc(op->size);
		if (!flat)
			return -FI_ENOMEM;
		ofi_copy_from_iov(flat, op->size, op->iov, op->iov_count, 0);
		payload = flat;
	}
	ret = msg_start(ep, NULL, dest, &h, payload ? payload : (const uint8_t *)"", op->size);
	free(flat);
	if (ret)
		return ret;
	op->started = true;
	op->posted = op->size;
	op_try_complete(ep, op);
	return 0;
}

static ssize_t send_common(struct rdfi_ep *ep, const struct iovec *iov, size_t count,
			   fi_addr_t dest, void *context, uint64_t tag, uint64_t data,
			   uint64_t flags, bool tagged)
{
	struct rdfi_tx_op *op;
	struct rdfi_conn *c;
	size_t size;
	ssize_t ret = 0;
	int err;

	if (count > RDFI_IOV_LIMIT)
		return -FI_EINVAL;
	size = ofi_total_iov_len(iov, count);
	if (size > rdfi_max_msg())
		return -FI_EMSGSIZE;
	if ((flags & FI_INJECT) && size > RDFI_INJECT_SIZE)
		return -FI_EINVAL;

	ofi_genlock_lock(&ep->util_ep.lock);
	if (!ep->enabled) {
		ret = -FI_EOPBADSTATE;
		goto out;
	}
	op = op_alloc(ep);
	if (!op) {
		ep_progress_locked(ep);
		op = op_alloc(ep);
		if (!op) {
			ret = -FI_EAGAIN;
			goto out;
		}
	}
	op->context = context;
	op->tag = tag;
	op->data = data;
	op->size = size;
	op->flags = (tagged ? FI_TAGGED : FI_MSG) | FI_SEND |
		    (flags & (FI_COMPLETION | FI_INJECT | FI_INJECT_COMPLETE |
			      FI_TRANSMIT_COMPLETE | FI_DELIVERY_COMPLETE | FI_MATCH_COMPLETE));
	op->hdr_flags = (tagged ? RDFI_F_TAGGED : 0) |
			((flags & FI_REMOTE_CQ_DATA) ? RDFI_F_DATA : 0);
	if (!(flags & FI_INJECT)) {
		if (flags & FI_MATCH_COMPLETE)
			op->hdr_flags |= RDFI_F_ACK_MATCH;
		else if (flags & FI_DELIVERY_COMPLETE)
			op->hdr_flags |= RDFI_F_ACK_DELIVERY;
	}
	op->ack_wait = op->hdr_flags & (RDFI_F_ACK_MATCH | RDFI_F_ACK_DELIVERY);

	if (flags & FI_INJECT) {
		void *copy = op->inline_copy;

		if (size > sizeof(op->inline_copy)) {
			op->inject_buf = malloc(size);
			if (!op->inject_buf) {
				op_free(ep, op);
				ret = -FI_ENOMEM;
				goto out;
			}
			copy = op->inject_buf;
		}
		ofi_copy_from_iov(copy, size, iov, count, 0);
		op->iov[0].iov_base = copy;
		op->iov[0].iov_len = size;
		op->iov_count = 1;
	} else {
		memcpy(op->iov, iov, count * sizeof(*iov));
		op->iov_count = count;
	}

	if (is_self(ep, dest)) {
		op->ack_wait = false;
		ret = send_self(ep, op, dest);
		if (ret)
			op_free(ep, op);
		goto out;
	}
	if (dest != FI_ADDR_UNSPEC && dest < ep->av_conn_cap && ep->av_fail[dest]) {
		op_free(ep, op);
		ret = -(ep->av_fail[dest] & ~RDFI_AV_LINK);	/* its set-up or its link failed: said now */
		goto out;
	}
	c = conn_for_addr(ep, dest, &err);
	if (!c) {
		op_free(ep, op);
		ret = err;
		goto out;
	}
	/* An injected send is queued only on a connection that is up: before
	 * that it is -FI_EAGAIN (the application progresses and tries again),
	 * so that a set-up that fails is said to the next call, synchronously,
	 * rather than in a completion with no context. */
	if ((flags & FI_INJECT) && c->state != RDFI_C_UP) {
		op_free(ep, op);
		ret = c->state == RDFI_C_DOWN ? -(c->err ? c->err : FI_EIO) : -FI_EAGAIN;
		goto out;
	}
	op->conn = c;
	dlist_insert_tail(&op->entry, &c->txq);
	conn_push(ep, c);
out:
	ofi_genlock_unlock(&ep->util_ep.lock);
	return ret;
}

static ssize_t rdfi_send(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			 fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, context, 0, 0, ep->util_ep.tx_op_flags, false);
}

static ssize_t rdfi_sendv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			  size_t count, fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);

	return send_common(ep, iov, count, dest, context, 0, 0, ep->util_ep.tx_op_flags, false);
}

static ssize_t rdfi_sendmsg(struct fid_ep *ep_fid, const struct fi_msg *msg, uint64_t flags)
{
	struct rdfi_ep *ep = ep_of(ep_fid);

	return send_common(ep, msg->msg_iov, msg->iov_count, msg->addr, msg->context, 0,
			   msg->data, flags | ep->util_ep.tx_msg_flags, false);
}

static ssize_t rdfi_inject(struct fid_ep *ep_fid, const void *buf, size_t len, fi_addr_t dest)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, NULL, 0, 0, ep->util_ep.inject_op_flags, false);
}

static ssize_t rdfi_senddata(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			     uint64_t data, fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, context, 0, data,
			   ep->util_ep.tx_op_flags | FI_REMOTE_CQ_DATA, false);
}

static ssize_t rdfi_injectdata(struct fid_ep *ep_fid, const void *buf, size_t len,
			       uint64_t data, fi_addr_t dest)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, NULL, 0, data,
			   ep->util_ep.inject_op_flags | FI_REMOTE_CQ_DATA, false);
}

static ssize_t rdfi_tsend(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			  fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, context, tag, 0, ep->util_ep.tx_op_flags, true);
}

static ssize_t rdfi_tsendv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			   size_t count, fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);

	return send_common(ep, iov, count, dest, context, tag, 0, ep->util_ep.tx_op_flags, true);
}

static ssize_t rdfi_tsendmsg(struct fid_ep *ep_fid, const struct fi_msg_tagged *msg,
			     uint64_t flags)
{
	struct rdfi_ep *ep = ep_of(ep_fid);

	return send_common(ep, msg->msg_iov, msg->iov_count, msg->addr, msg->context, msg->tag,
			   msg->data, flags | ep->util_ep.tx_msg_flags, true);
}

static ssize_t rdfi_tinject(struct fid_ep *ep_fid, const void *buf, size_t len,
			    fi_addr_t dest, uint64_t tag)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, NULL, tag, 0, ep->util_ep.inject_op_flags, true);
}

static ssize_t rdfi_tsenddata(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			      uint64_t data, fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, context, tag, data,
			   ep->util_ep.tx_op_flags | FI_REMOTE_CQ_DATA, true);
}

static ssize_t rdfi_tinjectdata(struct fid_ep *ep_fid, const void *buf, size_t len,
				uint64_t data, fi_addr_t dest, uint64_t tag)
{
	struct rdfi_ep *ep = ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return send_common(ep, &iov, 1, dest, NULL, tag, data,
			   ep->util_ep.inject_op_flags | FI_REMOTE_CQ_DATA, true);
}

/* ---- the receive calls: the util SRX matches ------------------------------------- */

/* A receive posted for a source whose link failed (conn_fail) fails at once with that error: it would never
 * complete. Only with FI_DIRECTED_RECV, where a receive names its source. */
static ssize_t recv_refused(struct rdfi_ep *ep, fi_addr_t src)
{
	ssize_t ret = 0;

	if (src == FI_ADDR_UNSPEC || !(ep->util_ep.caps & FI_DIRECTED_RECV))
		return 0;
	ofi_genlock_lock(&ep->util_ep.lock);
	if (src < ep->av_conn_cap && (ep->av_fail[src] & RDFI_AV_LINK))
		ret = -(ssize_t)(ep->av_fail[src] & ~RDFI_AV_LINK);
	ofi_genlock_unlock(&ep->util_ep.lock);
	return ret;
}

static ssize_t rdfi_recv(struct fid_ep *ep_fid, void *buf, size_t len, void *desc,
			 fi_addr_t src, void *context)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), src);

	return ret ? ret : fi_recv(ep_of(ep_fid)->srx_ep, buf, len, desc, src, context);
}

static ssize_t rdfi_recvv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			  size_t count, fi_addr_t src, void *context)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), src);

	return ret ? ret : fi_recvv(ep_of(ep_fid)->srx_ep, iov, desc, count, src, context);
}

static ssize_t rdfi_recvmsg(struct fid_ep *ep_fid, const struct fi_msg *msg, uint64_t flags)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), msg->addr);

	return ret ? ret : fi_recvmsg(ep_of(ep_fid)->srx_ep, msg, flags);
}

static ssize_t rdfi_trecv(struct fid_ep *ep_fid, void *buf, size_t len, void *desc,
			  fi_addr_t src, uint64_t tag, uint64_t ignore, void *context)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), src);

	return ret ? ret : fi_trecv(ep_of(ep_fid)->srx_ep, buf, len, desc, src, tag, ignore, context);
}

static ssize_t rdfi_trecvv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			   size_t count, fi_addr_t src, uint64_t tag, uint64_t ignore,
			   void *context)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), src);

	return ret ? ret : fi_trecvv(ep_of(ep_fid)->srx_ep, iov, desc, count, src, tag, ignore, context);
}

static ssize_t rdfi_trecvmsg(struct fid_ep *ep_fid, const struct fi_msg_tagged *msg,
			     uint64_t flags)
{
	ssize_t ret = recv_refused(ep_of(ep_fid), msg->addr);

	return ret ? ret : fi_trecvmsg(ep_of(ep_fid)->srx_ep, msg, flags);
}

static struct fi_ops_msg rdfi_msg_ops = {
	.size = sizeof(struct fi_ops_msg),
	.recv = rdfi_recv,
	.recvv = rdfi_recvv,
	.recvmsg = rdfi_recvmsg,
	.send = rdfi_send,
	.sendv = rdfi_sendv,
	.sendmsg = rdfi_sendmsg,
	.inject = rdfi_inject,
	.senddata = rdfi_senddata,
	.injectdata = rdfi_injectdata,
};

static struct fi_ops_tagged rdfi_tagged_ops = {
	.size = sizeof(struct fi_ops_tagged),
	.recv = rdfi_trecv,
	.recvv = rdfi_trecvv,
	.recvmsg = rdfi_trecvmsg,
	.send = rdfi_tsend,
	.sendv = rdfi_tsendv,
	.sendmsg = rdfi_tsendmsg,
	.inject = rdfi_tinject,
	.senddata = rdfi_tsenddata,
	.injectdata = rdfi_tinjectdata,
};

/* ---- endpoint operations ----------------------------------------------------------- */

static int rdfi_getname(fid_t fid, void *addr, size_t *addrlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);
	size_t want = sizeof(ep->name);

	if (*addrlen < want) {
		*addrlen = want;
		return -FI_ETOOSMALL;
	}
	memcpy(addr, &ep->name, want);
	*addrlen = want;
	return 0;
}

static struct fi_ops_cm rdfi_cm_ops = {
	.size = sizeof(struct fi_ops_cm),
	.setname = fi_no_setname,
	.getname = rdfi_getname,
	.getpeer = fi_no_getpeer,
	.connect = fi_no_connect,
	.listen = fi_no_listen,
	.accept = fi_no_accept,
	.reject = fi_no_reject,
	.shutdown = fi_no_shutdown,
	.join = fi_no_join,
};

static ssize_t rdfi_cancel(fid_t fid, void *context)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	return fi_cancel(&ep->srx_ep->fid, context);
}

static int rdfi_getopt(fid_t fid, int level, int optname, void *optval, size_t *optlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	if (level == FI_OPT_ENDPOINT && optname == RDFI_OPT_CONNECTED_PEERS) {
		struct sockaddr_in *out = optval;
		size_t max_n, n = 0;

		if (!optlen || (*optlen && !optval))
			return -FI_EINVAL;
		max_n = *optlen / sizeof(*out);
		ofi_genlock_lock(&ep->util_ep.lock);
		for (uint32_t i = 0; ep->conns && i < RDFI_MAX_CONNS && n < max_n; i++) {
			struct rdfi_conn *c = __atomic_load_n(&ep->conns[i], __ATOMIC_ACQUIRE);

			if (c && c->state == RDFI_C_UP && !c->idle)
				out[n++] = c->peer_name;
		}
		ofi_genlock_unlock(&ep->util_ep.lock);
		*optlen = n * sizeof(*out);
		return 0;
	}
	return fi_getopt(&ep->srx_ep->fid, level, optname, optval, optlen);
}

static int rdfi_setopt(fid_t fid, int level, int optname, const void *optval, size_t optlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	return fi_setopt(&ep->srx_ep->fid, level, optname, optval, optlen);
}

static struct fi_ops_ep rdfi_ep_ops = {
	.size = sizeof(struct fi_ops_ep),
	.cancel = rdfi_cancel,
	.getopt = rdfi_getopt,
	.setopt = rdfi_setopt,
	.tx_ctx = fi_no_tx_ctx,
	.rx_ctx = fi_no_rx_ctx,
	.rx_size_left = fi_no_rx_size_left,
	.tx_size_left = fi_no_tx_size_left,
};

static int rdfi_ep_bind(struct fid *fid, struct fid *bfid, uint64_t flags)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	if (bfid->fclass == FI_CLASS_SRX_CTX || bfid->fclass == FI_CLASS_STX_CTX)
		return -FI_ENOSYS;
	return ofi_ep_bind(&ep->util_ep, bfid, flags);
}

static int ep_enable(struct rdfi_ep *ep)
{
	struct rdfi_domain *d = ep->domain;
	struct util_srx_ctx *srx;
	size_t i, rcq_size;
	int ret;

	if (ep->enabled)
		return 0;
	if ((ofi_needs_rx(ep->util_ep.caps) && !ep->util_ep.rx_cq) ||
	    (ofi_needs_tx(ep->util_ep.caps) && !ep->util_ep.tx_cq))
		return -FI_ENOCQ;
	if (!ep->util_ep.av)
		return -FI_ENOAV;

	rcq_size = (size_t)RDFI_MAX_CONNS * ep->rx_depth;
	if (d->dattr.max_cqe > 0 && rcq_size > (size_t)d->dattr.max_cqe)
		rcq_size = (size_t)d->dattr.max_cqe;
	ep->rcq = rdfi_v.create_cq(d->ctx, (int)rcq_size, ep, NULL, 0);
	ep->scq = rdfi_v.create_cq(d->ctx, RDFI_SCQ_SIZE, ep, NULL, 0);
	if (!ep->rcq || !ep->scq) {
		RDFI_WARN(FI_LOG_EP_CTRL, "%s: cannot create completion queues: %s\n",
			  d->devname, strerror(errno));
		return -FI_ENOMEM;
	}
	if (posix_memalign((void **)&ep->tx_slab, 4096, RDFI_TX_DESCS * ep->buf_size)) {
		ep->tx_slab = NULL;
		return -FI_ENOMEM;
	}
	ep->tx_mr = rdfi_v.reg_mr(d->pd, ep->tx_slab, RDFI_TX_DESCS * ep->buf_size,
				  IBV_ACCESS_LOCAL_WRITE);
	if (!ep->tx_mr) {
		RDFI_WARN(FI_LOG_EP_CTRL, "%s: cannot register send buffers: %s\n",
			  d->devname, strerror(errno));
		return -FI_ENOMEM;
	}
	for (i = 0; i < RDFI_TX_DESCS; i++)
		ep->descs[i].buf = ep->tx_slab + i * ep->buf_size;

	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	srx->rx_op_flags = ep->util_ep.rx_op_flags;
	srx->rx_msg_flags = ep->util_ep.rx_msg_flags;
	if (ep->util_ep.rx_cq) {
		ret = util_srx_bind(&ep->srx_ep->fid, &ep->util_ep.rx_cq->cq_fid.fid, FI_RECV);
		if (ret)
			return ret;
	}
	ret = rdfi_cm_start(ep);
	if (ret)
		return ret;
	ep->enabled = true;
	return 0;
}

static int rdfi_ep_ctrl(struct fid *fid, int command, void *arg)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	switch (command) {
	case FI_ENABLE:
		return ep_enable(ep);
	default:
		return -FI_ENOSYS;
	}
}

static bool ep_busy(struct rdfi_ep *ep)
{
	struct dlist_entry *item;

	dlist_foreach(&ep->conn_list, item) {
		struct rdfi_conn *c = container_of(item, struct rdfi_conn, list_entry);

		if (c->state == RDFI_C_UP && (!dlist_empty(&c->txq) || !dlist_empty(&c->active) ||
					      c->nacks || c->sq_out))
			return true;
	}
	return false;
}

static int rdfi_ep_close(struct fid *fid)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);
	uint64_t deadline = rdfi_now_ms() + 2000;
	size_t i;

	if (ep->enabled) {
		/* give what is under way (injected sends, ACKs) a bounded chance to leave */
		for (;;) {
			bool busy;

			ofi_genlock_lock(&ep->util_ep.lock);
			ep_progress_locked(ep);
			busy = ep_busy(ep);
			ofi_genlock_unlock(&ep->util_ep.lock);
			if (!busy || rdfi_now_ms() >= deadline)
				break;
			sched_yield();
		}
	}
	rdfi_cm_stop(ep);

	ofi_genlock_lock(&ep->util_ep.lock);
	if (ep->enabled)
		process_cm_events(ep);
	rdfi_conn_reap(ep);	/* what the set-up thread handed over before it stopped */
	ep->enabled = false;
	while (!dlist_empty(&ep->conn_list)) {
		struct rdfi_conn *c = container_of(ep->conn_list.next, struct rdfi_conn, list_entry);

		conn_fail(ep, c, FI_ECANCELED);
	}
	/* connections no one adopted (their set-up was under way) */
	for (i = 0; i < RDFI_MAX_CONNS; i++) {
		struct rdfi_conn *c = __atomic_load_n(&ep->conns[i], __ATOMIC_ACQUIRE);

		if (c) {
			rdfi_conn_destroy_qp(c);
			__atomic_store_n(&ep->conns[i], NULL, __ATOMIC_RELEASE);
		}
	}
	ofi_genlock_unlock(&ep->util_ep.lock);

	srx_close(ep);
	if (ep->scq)
		rdfi_v.destroy_cq(ep->scq);
	if (ep->rcq)
		rdfi_v.destroy_cq(ep->rcq);
	if (ep->tx_mr)
		rdfi_v.dereg_mr(ep->tx_mr);
	free(ep->tx_slab);
	if (ep->listen_fd >= 0)
		close(ep->listen_fd);
	ofi_endpoint_close(&ep->util_ep);
	pthread_mutex_destroy(&ep->conn_lock);
	pthread_mutex_destroy(&ep->cm_lock);
	free(ep->conns);
	free(ep->conn_gens);
	free(ep->av_conn);
	free(ep->av_fail);
	free(ep->ops);
	free(ep->descs);
	fi_freeinfo(ep->info);
	free(ep);
	return 0;
}

static struct fi_ops rdfi_ep_fi_ops = {
	.size = sizeof(struct fi_ops),
	.close = rdfi_ep_close,
	.bind = rdfi_ep_bind,
	.control = rdfi_ep_ctrl,
	.ops_open = fi_no_ops_open,
};

static uint64_t random_id(void)
{
	uint64_t v = 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		if (read(fd, &v, sizeof(v)) != sizeof(v))
			v = 0;
		close(fd);
	}
	if (!v)
		v = ((uint64_t)getpid() << 32) ^ rdfi_now_ms() ^ (uintptr_t)&v;
	return v;
}

/* The endpoint's name is its TCP listener's address: the device's designated
 * address by default, else FI_RDMANY_ADDR, else an explicit source address. */
/* The shared receive context goes. util_srx_close takes back the context's reference on its CQ (util_srx.c,
 * srx->cq->ref), so it needs the context bound to one, which rdfi_ep_enable does: a context never bound (the
 * endpoint's open failed, or the endpoint closes before its enable) holds nothing but its arrays, its pool and its
 * lock, and goes here without util_srx_close, which faulted on its NULL CQ (2026-12-01: a set-up listener whose port
 * another process held, status 139). */
static void srx_close(struct rdfi_ep *ep)
{
	struct util_srx_ctx *srx;

	if (!ep->srx_ep)
		return;
	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	if (srx->cq) {
		util_srx_close(&ep->srx_ep->fid);
	} else {
		ofi_array_destroy(&srx->src_recv_queues);
		ofi_array_destroy(&srx->src_trecv_queues);
		ofi_array_destroy(&srx->src_unexp_peers);
		ofi_bufpool_destroy(srx->rx_pool);
		ofi_genlock_destroy(&srx->unspec_lock);
		free(srx);
	}
	ep->srx_ep = NULL;
	ep->srx = NULL;
}

static int ep_listen(struct rdfi_ep *ep, struct fi_info *info)
{
	struct sockaddr_in sa = { .sin_family = AF_INET };
	socklen_t len = sizeof(sa);
	int one = 1;

	if (info->src_addr && info->addr_format == FI_SOCKADDR_IN &&
	    info->src_addrlen >= sizeof(sa))
		memcpy(&sa, info->src_addr, sizeof(sa));
	sa.sin_family = AF_INET;
	if (sa.sin_addr.s_addr == htonl(INADDR_ANY)) {
		if (rdfi_params.addr && *rdfi_params.addr) {
			if (inet_pton(AF_INET, rdfi_params.addr, &sa.sin_addr) != 1) {
				RDFI_WARN(FI_LOG_EP_CTRL, "FI_RDMANY_ADDR=%s is not an IPv4 address\n",
					  rdfi_params.addr);
				return -FI_EINVAL;
			}
		} else if (ep->domain->have_designated) {
			sa.sin_addr = ep->domain->designated;
		} else {
			fprintf(stderr,
				"libfabric provider rdmany: device %s has no designated address, so "
				"its endpoints have nowhere to listen for set-up. Designate one "
				"(Linux: as root, write \"1 <IPv4 address>\" to the device's "
				"`designated` attribute; macOS and the simulator: "
				"RDMANY_DESIGNATED=<IPv4 address>) or set FI_RDMANY_ADDR.\n",
				ep->domain->devname);
			return -FI_EADDRNOTAVAIL;
		}
	}
	ep->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (ep->listen_fd < 0)
		return -FI_EIO;
	(void)setsockopt(ep->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	(void)fcntl(ep->listen_fd, F_SETFD, FD_CLOEXEC);
	if (bind(ep->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) ||
	    listen(ep->listen_fd, RDFI_LISTEN_BACKLOG) ||
	    getsockname(ep->listen_fd, (struct sockaddr *)&ep->name, &len)) {
		char buf[INET_ADDRSTRLEN] = "?";

		inet_ntop(AF_INET, &sa.sin_addr, buf, sizeof(buf));
		RDFI_WARN(FI_LOG_EP_CTRL, "cannot listen on %s:%u: %s\n", buf,
			  ntohs(sa.sin_port), strerror(errno));
		close(ep->listen_fd);
		ep->listen_fd = -1;
		return -FI_EADDRNOTAVAIL;
	}
	(void)fcntl(ep->listen_fd, F_SETFL, fcntl(ep->listen_fd, F_GETFL) | O_NONBLOCK);
	return 0;
}

int rdfi_endpoint(struct fid_domain *domain_fid, struct fi_info *info,
		  struct fid_ep **ep_fid, void *context)
{
	struct rdfi_domain *d = container_of(domain_fid, struct rdfi_domain, util.domain_fid);
	struct rdfi_ep *ep;
	size_t i, tx_size, rx_size;
	int ret;

	if (!info || !info->ep_attr || info->ep_attr->type != FI_EP_RDM)
		return -FI_EINVAL;
	if (d->mux)
		return rdfi_mux_endpoint(domain_fid, info, ep_fid, context);
	ep = calloc(1, sizeof(*ep));
	if (!ep)
		return -FI_ENOMEM;
	ep->listen_fd = -1;
	ret = ofi_endpoint_init(domain_fid, &rdfi_util_prov, info, &ep->util_ep, context,
				rdfi_ep_progress);
	if (ret) {
		free(ep);
		return ret;
	}
	ep->domain = d;
	ep->info = fi_dupinfo(info);
	ep->buf_size = rdfi_params.buf_size;
	ep->rx_depth = rdfi_params.rx_depth;
	ep->min_multi_recv = RDFI_MIN_MULTI_RECV;
	pthread_mutex_init(&ep->conn_lock, NULL);
	pthread_mutex_init(&ep->cm_lock, NULL);
	dlist_init(&ep->conn_list);
	dlist_init(&ep->free_ops);
	dlist_init(&ep->free_descs);
	dlist_init(&ep->cm_requests);
	dlist_init(&ep->cm_events);
	dlist_init(&ep->cm_sessions);
	dlist_init(&ep->cm_pres);
	dlist_init(&ep->cm_dead);
	ofi_atomic_initialize32(&ep->av_gen, 0);
	ofi_atomic_initialize32(&ep->cm_pending, 0);
	ep->ep_id = test_ep_id() ? test_ep_id() : random_id();
	if (!ep->info) {
		ret = -FI_ENOMEM;
		goto err;
	}

	tx_size = info->tx_attr && info->tx_attr->size ? info->tx_attr->size : RDFI_TX_SIZE;
	tx_size = MIN(MAX(tx_size, (size_t)16), (size_t)65535);
	ep->info->tx_attr->size = tx_size;
	rx_size = info->rx_attr && info->rx_attr->size ? info->rx_attr->size : RDFI_RX_SIZE;

	ep->conns = calloc(RDFI_MAX_CONNS, sizeof(*ep->conns));
	ep->conn_gens = calloc(RDFI_MAX_CONNS, sizeof(*ep->conn_gens));
	ep->ops = calloc(tx_size, sizeof(*ep->ops));
	ep->descs = calloc(RDFI_TX_DESCS, sizeof(*ep->descs));
	if (!ep->conns || !ep->conn_gens || !ep->ops || !ep->descs) {
		ret = -FI_ENOMEM;
		goto err;
	}
	for (i = 0; i < tx_size; i++) {
		ep->ops[i].idx = (uint32_t)i;
		dlist_insert_tail(&ep->ops[i].entry, &ep->free_ops);
	}
	for (i = 0; i < RDFI_TX_DESCS; i++) {
		ep->descs[i].idx = (uint32_t)i;
		dlist_insert_tail(&ep->descs[i].entry, &ep->free_descs);
	}

	/* the listener first: its failure (its port taken by another process) then leaves no shared receive context to
	 * undo */
	ret = ep_listen(ep, info);
	if (ret)
		goto err;

	ret = util_ep_srx_context(&d->util, rx_size, RDFI_IOV_LIMIT, RDFI_MIN_MULTI_RECV,
				  rdfi_srx_update, &ep->util_ep.lock, &ep->srx_ep);
	if (ret)
		goto err;
	ep->srx = container_of(ep->srx_ep, struct fid_peer_srx, ep_fid);
	ep->srx->peer_ops = &rdfi_srx_peer_ops;

	*ep_fid = &ep->util_ep.ep_fid;
	(*ep_fid)->fid.ops = &rdfi_ep_fi_ops;
	(*ep_fid)->ops = &rdfi_ep_ops;
	(*ep_fid)->cm = &rdfi_cm_ops;
	(*ep_fid)->msg = &rdfi_msg_ops;
	(*ep_fid)->tagged = &rdfi_tagged_ops;
	return 0;
err:
	srx_close(ep);
	if (ep->listen_fd >= 0)
		close(ep->listen_fd);
	ofi_endpoint_close(&ep->util_ep);
	pthread_mutex_destroy(&ep->conn_lock);
	pthread_mutex_destroy(&ep->cm_lock);
	free(ep->conns);
	free(ep->conn_gens);
	free(ep->ops);
	free(ep->descs);
	fi_freeinfo(ep->info);
	free(ep);
	return ret;
}
