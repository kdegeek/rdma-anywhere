// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
//
// fastreduce-check - Lucebox's decode exchange on the wire, without a GPU.
//
// Lucebox's two-box cluster mode (https://github.com/Luce-Org/lucebox, server/src/cluster/fast_reduce.cpp)
// moves each decode-step partial sum with one RDMA write of the row into the peer's pinned memory, chained on
// the same reliable queue pair to a 4-byte inline write of a sequence number into the peer's flag word. The
// peer's GPU waits on that word; no verb is called on the receiving side while it waits. This program issues
// exactly that pattern from host threads: the same queue pair attributes, the same regions and slot layout,
// the same chained work requests, the same polling, the same address exchange over TCP. A CPU thread stands in
// for the GPU stream (it fills the row, raises the "published" word, spins on the peer's flag in memory, then
// checks every byte of the peer's row). With --rccl-ctx a second device context in the same process holds
// queue pairs shaped as RCCL's network transport makes them (two per connection, writes with immediate data,
// relaxed-ordering registrations, the ECE query), as the engine's process does.
//
// What it shows: that the device serves the engine's decode exchange as the engine issues it, with the data
// whole before its flag, and how long the flag takes. What it does not show: the GPU's side (a flag seen by
// the command processor through hipStreamWaitValue32, a kernel reading pinned memory), RCCL itself, the
// engine's prefill traffic.
//
// Run one rank on each box (or both on one host over two devices):
//   box A: fastreduce-check --rank 0 --dev rdmany0 --head 192.0.2.1
//   box B: fastreduce-check --rank 1 --dev rdmany0 --head 192.0.2.1
// Build: cc -O2 -pthread -o fastreduce-check fastreduce-check.c -libverbs
// Needs a locked-memory limit above 170 MiB (ulimit -l unlimited).

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <infiniband/verbs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_RANKS 8        /* the engine's kMaxRanks */
#define PENDING_RING 8192  /* the engine's kPendingRing */
#define RC_QPS 8           /* RCCL-like: 2 channels x (send, receive) x NCCL_IB_QPS_PER_CONNECTION=2 */
#define RC_BUF (2u << 20)  /* RCCL-like: per queue pair, a slice of its staging buffers */
#define RC_MSG 65536u
#define RC_PREPOST 64

/* The engine's Endpoint, field for field, so the exchange carries the same record. */
struct endpoint {
	uint32_t qpn[MAX_RANKS];
	uint32_t psn;
	uint32_t rkey_data;
	uint32_t rkey_flag;
	uint64_t data_addr;
	uint64_t flag_addr;
	uint8_t gid[16];
};

/* What the second, RCCL-like context and the end of the run need from the peer (this program's own). */
struct ctl_rec {
	char boot_id[40];
	uint32_t rc_qpn[RC_QPS];
	uint32_t rc_rkey;
	uint64_t rc_addr;
	uint8_t rc_gid[16];
	int32_t rc_ro;        /* 1: the peer's registrations took relaxed ordering */
};

static struct {
	int rank, size, port, gid_index, mtu, ib_port, slots, max_elems;
	unsigned rounds, steps, per_step, gap_us, idle_rounds, idle_ms;
	int rccl_ctx, flag_first;
	unsigned rccl_iters, rccl_gap_us;
	const char *dev, *head;
} o = { .rank = -1, .size = 2, .port = 9500, .gid_index = 1, .mtu = 4096, .ib_port = 1, .slots = 256,
	.max_elems = 81920, .rounds = 20000, .steps = 40, .per_step = 97, .gap_us = 250, .idle_rounds = 3,
	.idle_ms = 2000, .rccl_iters = 10000, .rccl_gap_us = 200 };

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void die(const char *what)
{
	fprintf(stderr, "rank %d: FAIL: %s\n", o.rank, what);
	fflush(NULL);
	_exit(1);
}

/* ---- TCP, as the engine's bootstrap does it -------------------------------------------------------------- */

static int io_all(int fd, void *p, size_t n, int wr)
{
	uint8_t *b = p;
	while (n) {
		ssize_t k = wr ? write(fd, b, n) : read(fd, b, n);
		if (k <= 0) {
			if (k < 0 && errno == EINTR)
				continue;
			return -1;
		}
		b += k;
		n -= (size_t)k;
	}
	return 0;
}

/* rank 0 accepts on INADDR_ANY:port, rank 1 connects to the head's IPv4 address, retrying for 60 s */
static int tcp_pair(int port)
{
	int one = 1, fd;
	if (o.rank == 0) {
		int l = socket(AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
		a.sin_addr.s_addr = INADDR_ANY;
		setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 4))
			die("bind or listen (is the port free?)");
		struct pollfd p = { .fd = l, .events = POLLIN };
		if (poll(&p, 1, 120000) <= 0)
			die("no peer connected within 120 s");
		fd = accept(l, NULL, NULL);
		close(l);
		if (fd < 0)
			die("accept");
	} else {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
		if (inet_pton(AF_INET, o.head, &a.sin_addr) != 1)
			die("--head must be an IPv4 address (the engine's fast reduce takes nothing else)");
		for (int i = 0;; i++) {
			fd = socket(AF_INET, SOCK_STREAM, 0);
			if (!connect(fd, (struct sockaddr *)&a, sizeof(a)))
				break;
			close(fd);
			if (i >= 600)
				die("could not reach rank 0");
			usleep(100000);
		}
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

/* the engine's exchange: the worker sends its rank and record, rank 0 answers with the table */
static void exchange_endpoints(const struct endpoint *mine, struct endpoint *all)
{
	int fd = tcp_pair(o.port);
	memset(all, 0, sizeof(*all) * (size_t)o.size);
	all[o.rank] = *mine;
	if (o.rank == 0) {
		int32_t r = -1;
		if (io_all(fd, &r, sizeof(r), 0) || r != 1 || io_all(fd, &all[1], sizeof(all[1]), 0))
			die("read endpoint");
		if (io_all(fd, all, sizeof(*all) * (size_t)o.size, 1))
			die("write table");
	} else {
		int32_t r = o.rank;
		if (io_all(fd, &r, sizeof(r), 1) || io_all(fd, (void *)mine, sizeof(*mine), 1) ||
		    io_all(fd, all, sizeof(*all) * (size_t)o.size, 0))
			die("exchange");
	}
	close(fd);
}

static void ctl_swap(int fd, const void *mine, void *theirs, size_t n)
{
	if (o.rank == 0) {
		if (io_all(fd, theirs, n, 0) || io_all(fd, (void *)mine, n, 1))
			die("control channel");
	} else {
		if (io_all(fd, (void *)mine, n, 1) || io_all(fd, theirs, n, 0))
			die("control channel");
	}
}

static void ctl_barrier(int fd, const char *where)
{
	uint32_t a = 0x62617272, b = 0;
	ctl_swap(fd, &a, &b, sizeof(a));
	if (b != a) {
		fprintf(stderr, "rank %d: barrier %s: bad word\n", o.rank, where);
		die("barrier");
	}
}

/* ---- the fast reduce's state, laid out as the engine lays it out ----------------------------------------- */

static struct {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_mr *mr_data, *mr_flag;
	struct ibv_qp *qp;          /* toward the one peer */
	struct endpoint peer;
	uint8_t *data;              /* [slots][size][max_elems] floats */
	uint32_t *flag;             /* arrival [slots][size] | visible [slots][size] | pub | hyb export | hyb final */
	size_t data_len, flag_len;
	int pending[PENDING_RING];
	unsigned total;
	volatile int failed;
} fr;

static size_t slot_stride(void) { return (size_t)o.max_elems * (size_t)o.size; }
static uint8_t *row(int slot, int r) { return fr.data + ((size_t)slot * slot_stride() + (size_t)r * o.max_elems) * 4; }
static uint64_t row_off(int slot, int r) { return ((size_t)slot * slot_stride() + (size_t)r * o.max_elems) * 4; }
static size_t visible_off(int slot, int r) { return (size_t)o.slots * o.size + (size_t)slot * o.size + (size_t)r; }
static size_t pub_off(int slot) { return 2u * (size_t)o.slots * o.size + (size_t)slot; }
static size_t flag_count(void) { return 2u * (size_t)o.size * o.slots + 3u * (size_t)o.slots; }

/* row sizes on the wire: a plain decode row (5,120 bf16), the q=6 verify rows (30,720 bf16), an Engram
 * broadcast (73,728 bf16), the largest bf16 row (81,920) and the largest exact row (81,920 f32) */
static const uint32_t burst_sizes[] = { 10240, 61440, 61440, 61440, 147456, 61440, 163840, 327680 };

struct plan {
	uint32_t bytes;
	uint32_t pause_us;   /* quiet before this reduction is published (both ranks) */
	uint8_t phase;       /* 0 burst, 1 decode-like, 2 after idle */
};
static struct plan *plan;

static void make_plan(void)
{
	unsigned n = o.rounds + o.steps * o.per_step + o.idle_rounds, k = 0;
	plan = calloc(n + 1, sizeof(*plan));
	for (unsigned i = 0; i < o.rounds; i++, k++)
		plan[k + 1] = (struct plan){ burst_sizes[i % (sizeof(burst_sizes) / sizeof(burst_sizes[0]))], 0, 0 };
	for (unsigned s = 0; s < o.steps; s++)
		for (unsigned i = 0; i < o.per_step; i++, k++)
			plan[k + 1] = (struct plan){ 61440, i ? o.gap_us : 2000, 1 };
	for (unsigned i = 0; i < o.idle_rounds; i++, k++)
		plan[k + 1] = (struct plan){ 61440, o.idle_ms * 1000u, 2 };
	fr.total = n;
}

static inline uint64_t pattern(uint32_t q, int r, uint32_t i) { return ((uint64_t)q << 32) ^ ((uint64_t)r << 28) ^ i; }

/* The engine's progress thread: spin on the next "published" word, post the chain, drain completions. */
static void *progress(void *arg)
{
	(void)arg;
	struct ibv_wc wc[64];
	for (uint32_t next = 1; next <= fr.total; next++) {
		const int slot = (int)(next % (uint32_t)o.slots);
		volatile uint32_t *pub = fr.flag + pub_off(slot);
		uint64_t t0 = now_ns();
		while (__atomic_load_n(pub, __ATOMIC_ACQUIRE) != next) {
			if (fr.failed)
				return NULL;
			if (now_ns() - t0 > 60ull * 1000000000ull)
				die("progress: a reduction was never published (60 s)");
		}
		const int n = fr.pending[next % PENDING_RING];
		uint8_t *own = row(slot, o.rank);
		const uint64_t tpost = now_ns();
		memcpy(own, &tpost, 8);     /* the time of the post rides in the row's first 8 bytes */

		struct ibv_sge sge = { .addr = (uintptr_t)own, .length = (uint32_t)n, .lkey = fr.mr_data->lkey };
		struct ibv_send_wr w, fw, *bad = NULL;
		memset(&w, 0, sizeof(w));
		w.wr_id = next;
		w.sg_list = &sge;
		w.num_sge = 1;
		w.opcode = IBV_WR_RDMA_WRITE;
		w.send_flags = 0;
		w.wr.rdma.remote_addr = fr.peer.data_addr + row_off(slot, o.rank);
		w.wr.rdma.rkey = fr.peer.rkey_data;
		const uint32_t flagv = next;
		struct ibv_sge fsge = { .addr = (uintptr_t)&flagv, .length = sizeof(uint32_t), .lkey = 0 };
		memset(&fw, 0, sizeof(fw));
		fw.wr_id = next;
		fw.sg_list = &fsge;
		fw.num_sge = 1;
		fw.opcode = IBV_WR_RDMA_WRITE;
		fw.send_flags = IBV_SEND_INLINE | IBV_SEND_SIGNALED;
		fw.wr.rdma.remote_addr = fr.peer.flag_addr + visible_off(slot, o.rank) * sizeof(uint32_t);
		fw.wr.rdma.rkey = fr.peer.rkey_flag;
		w.next = &fw;
		struct ibv_send_wr *first = &w;
		if (o.flag_first) {     /* the must-fail run: the flag goes first, so the checker must catch it */
			w.next = NULL;
			fw.next = &w;
			first = &fw;
		}
		int rc = ibv_post_send(fr.qp, first, &bad);
		if (rc) {
			fprintf(stderr, "rank %d: ibv_post_send failed at %u: %s\n", o.rank, next, strerror(rc));
			fr.failed = 1;
			die("post");
		}
		int done;
		do {
			done = ibv_poll_cq(fr.cq, 64, wc);
			for (int i = 0; i < done; i++)
				if (wc[i].status != IBV_WC_SUCCESS) {
					fprintf(stderr, "rank %d: write failed: %s (seq %llu)\n", o.rank,
						ibv_wc_status_str(wc[i].status), (unsigned long long)wc[i].wr_id);
					fr.failed = 1;
					die("completion");
				}
		} while (done > 0);
	}
	/* the last completions */
	for (uint64_t t0 = now_ns(); now_ns() - t0 < 2000000000ull;) {
		int done = ibv_poll_cq(fr.cq, 64, wc);
		for (int i = 0; i < done; i++)
			if (wc[i].status != IBV_WC_SUCCESS)
				die("completion at the end");
		if (!done)
			break;
	}
	return NULL;
}

/* ---- the RCCL-shaped second context ---------------------------------------------------------------------- */

static struct {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq[RC_QPS / 2];
	struct ibv_qp *qp[RC_QPS];
	struct ibv_mr *mr;
	uint8_t *buf;
	int ro;                     /* 1: relaxed ordering taken at registration */
	int ece_rc;
	struct ctl_rec peer;
	unsigned iters_done;
	uint64_t bytes_checked;
} rc;

static void rc_setup(struct ctl_rec *mine)
{
	struct ibv_device **l = ibv_get_device_list(NULL);
	for (int i = 0; l && l[i]; i++)
		if (!strcmp(ibv_get_device_name(l[i]), o.dev)) {
			rc.ctx = ibv_open_device(l[i]);
			break;
		}
	ibv_free_device_list(l);
	if (!rc.ctx || !(rc.pd = ibv_alloc_pd(rc.ctx)))
		die("second context: open or PD");
	for (int i = 0; i < RC_QPS / 2; i++)
		if (!(rc.cq[i] = ibv_create_cq(rc.ctx, 768, NULL, NULL, 0)))   /* 3 x MAX_REQUESTS, one per connection */
			die("second context: CQ");
	size_t len = (size_t)RC_QPS * RC_BUF;
	rc.buf = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (rc.buf == MAP_FAILED)
		die("second context: memory");
	memset(rc.buf, 0, len);
	const int base = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
	rc.mr = ibv_reg_mr_iova2(rc.pd, rc.buf, len, (uintptr_t)rc.buf, base | IBV_ACCESS_RELAXED_ORDERING);
	if (rc.mr) {
		rc.ro = 1;
	} else {
		fprintf(stderr, "rank %d: MISMATCH: ibv_reg_mr_iova2 with IBV_ACCESS_RELAXED_ORDERING refused: %s "
			"(RCCL registers so unless NCCL_IB_PCI_RELAXED_ORDERING=0)\n", o.rank, strerror(errno));
		rc.mr = ibv_reg_mr(rc.pd, rc.buf, len, base);
		if (!rc.mr)
			die("second context: registration");
	}
	for (int i = 0; i < RC_QPS; i++) {
		struct ibv_qp_init_attr ia = { 0 };
		ia.send_cq = ia.recv_cq = rc.cq[i / 2];
		ia.qp_type = IBV_QPT_RC;
		ia.cap.max_send_wr = 512;
		ia.cap.max_recv_wr = 256;
		ia.cap.max_send_sge = 1;
		ia.cap.max_recv_sge = 1;
		ia.cap.max_inline_data = 0;
		if (!(rc.qp[i] = ibv_create_qp(rc.pd, &ia)))
			die("second context: create_qp");
		struct ibv_qp_attr a = { 0 };
		a.qp_state = IBV_QPS_INIT;
		a.pkey_index = 0;
		a.port_num = (uint8_t)o.ib_port;
		a.qp_access_flags = IBV_ACCESS_REMOTE_WRITE;
		if (ibv_modify_qp(rc.qp[i], &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
			die("second context: INIT");
		mine->rc_qpn[i] = rc.qp[i]->qp_num;
	}
	struct ibv_ece ece;
	memset(&ece, 0, sizeof(ece));
	rc.ece_rc = ibv_query_ece(rc.qp[0], &ece);
	union ibv_gid g;
	if (ibv_query_gid(rc.ctx, (uint8_t)o.ib_port, o.gid_index, &g))
		die("second context: query_gid");
	memcpy(mine->rc_gid, g.raw, 16);
	mine->rc_rkey = rc.mr->rkey;
	mine->rc_addr = (uintptr_t)rc.buf;
	mine->rc_ro = rc.ro;
}

static void rc_connect(void)
{
	struct ibv_port_attr pa;
	if (ibv_query_port(rc.ctx, (uint8_t)o.ib_port, &pa))
		die("second context: query_port");
	for (int i = 0; i < RC_QPS; i++) {
		struct ibv_qp_attr a = { 0 };
		a.qp_state = IBV_QPS_RTR;
		a.path_mtu = pa.active_mtu;
		a.dest_qp_num = rc.peer.rc_qpn[i];
		a.rq_psn = 0;
		a.max_dest_rd_atomic = 1;
		a.min_rnr_timer = 12;
		a.ah_attr.is_global = 1;
		a.ah_attr.port_num = (uint8_t)o.ib_port;
		a.ah_attr.grh.hop_limit = 255;
		a.ah_attr.grh.sgid_index = (uint8_t)o.gid_index;
		memcpy(a.ah_attr.grh.dgid.raw, rc.peer.rc_gid, 16);
		if (ibv_modify_qp(rc.qp[i], &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
				  IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
			die("second context: RTR");
		struct ibv_qp_attr b = { 0 };
		b.qp_state = IBV_QPS_RTS;
		b.timeout = 22;             /* the engine's NCCL_IB_TIMEOUT */
		b.retry_cnt = 7;
		b.rnr_retry = 7;
		b.sq_psn = 0;
		b.max_rd_atomic = 1;
		if (ibv_modify_qp(rc.qp[i], &b, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
				  IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC))
			die("second context: RTS");
		for (int k = 0; k < RC_PREPOST; k++) {
			struct ibv_recv_wr r = { .wr_id = (uint64_t)i, .sg_list = NULL, .num_sge = 0 }, *bad;
			if (ibv_post_recv(rc.qp[i], &r, &bad))
				die("second context: post_recv");
		}
	}
}

/* RCCL's data step, simplified: a write with immediate of 64 KiB into the peer's slice, the immediate naming
 * the step; each end waits for the peer's step k before its step k + 1 and checks its bytes. */
static void *rc_traffic(void *arg)
{
	(void)arg;
	struct ibv_wc wc[16];
	uint8_t *src = malloc(RC_MSG);
	struct ibv_mr *smr = ibv_reg_mr(rc.pd, src, RC_MSG, IBV_ACCESS_LOCAL_WRITE);
	if (!smr)
		die("second context: source registration");
	for (uint32_t k = 0; k < o.rccl_iters && !fr.failed; k++) {
		const int q = (int)(k % RC_QPS);
		uint64_t *s = (uint64_t *)src;
		for (uint32_t i = 0; i < RC_MSG / 8; i++)
			s[i] = pattern(k, o.rank, i) ^ 0x5a5a5a5a5a5a5a5aull;
		struct ibv_sge sge = { .addr = (uintptr_t)src, .length = RC_MSG, .lkey = smr->lkey };
		struct ibv_send_wr w = { 0 }, *bad;
		w.wr_id = k;
		w.sg_list = &sge;
		w.num_sge = 1;
		w.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
		w.send_flags = IBV_SEND_SIGNALED;
		w.imm_data = htonl(k);
		w.wr.rdma.remote_addr = rc.peer.rc_addr + (uint64_t)q * RC_BUF;
		w.wr.rdma.rkey = rc.peer.rc_rkey;
		if (ibv_post_send(rc.qp[q], &w, &bad))
			die("second context: post_send");
		int sent = 0, got = 0;
		uint64_t t0 = now_ns();
		while (!sent || !got) {
			int n = ibv_poll_cq(rc.cq[q / 2], 16, wc);
			for (int i = 0; i < n; i++) {
				if (wc[i].status != IBV_WC_SUCCESS) {
					fprintf(stderr, "rank %d: second context: %s\n", o.rank, ibv_wc_status_str(wc[i].status));
					die("second context: completion");
				}
				if (wc[i].opcode == IBV_WC_RDMA_WRITE) {
					sent = 1;
				} else if (wc[i].opcode == IBV_WC_RECV_RDMA_WITH_IMM) {
					if (!(wc[i].wc_flags & IBV_WC_WITH_IMM) || ntohl(wc[i].imm_data) != k ||
					    wc[i].byte_len != RC_MSG)
						die("second context: wrong immediate or length");
					struct ibv_recv_wr r = { .wr_id = wc[i].wr_id, .num_sge = 0 }, *rb;
					if (ibv_post_recv(wc[i].qp_num == rc.qp[q]->qp_num ? rc.qp[q] : rc.qp[q ^ 1], &r, &rb))
						die("second context: repost");
					got = 1;
				}
			}
			if (now_ns() - t0 > 30ull * 1000000000ull)
				die("second context: a step never completed (30 s)");
		}
		const uint64_t *d = (const uint64_t *)(rc.buf + (size_t)q * RC_BUF);
		for (uint32_t i = 0; i < RC_MSG / 8; i++)
			if (d[i] != (pattern(k, !o.rank, i) ^ 0x5a5a5a5a5a5a5a5aull))
				die("second context: a byte of the peer's write is wrong");
		rc.bytes_checked += RC_MSG;
		rc.iters_done = k + 1;
		if (o.rccl_gap_us)
			usleep(o.rccl_gap_us);
	}
	ibv_dereg_mr(smr);
	free(src);
	return NULL;
}

/* ---- main ------------------------------------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static void report(const char *what, uint64_t *v, unsigned n)
{
	if (!n)
		return;
	qsort(v, n, sizeof(*v), cmp_u64);
	printf("rank %d: %-34s n=%-6u p50 %8.1f us  p99 %8.1f us  max %8.1f us\n", o.rank, what, n, v[n / 2] / 1e3,
	       v[(size_t)((n - 1) * 0.99)] / 1e3, v[n - 1] / 1e3);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: fastreduce-check --rank 0|1 --dev <device> --head <IPv4 of rank 0> [--port 9500]\n"
		"         [--gid-index 1] [--mtu 4096] [--slots 256] [--max-elems 81920]\n"
		"         [--rounds 20000] [--steps 40] [--gap-us 250] [--idle-rounds 3] [--idle-ms 2000]\n"
		"         [--rccl-ctx] [--rccl-iters 10000] [--rccl-gap-us 200] [--must-fail-flag-first]\n"
		"  --port is the engine's fast-reduce bootstrap port (--cluster-head's port + 100); this program also\n"
		"  uses the next port for its own control channel.\n");
	exit(2);
}

int main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "rank", 1, 0, 'r' }, { "dev", 1, 0, 'd' }, { "head", 1, 0, 'h' }, { "port", 1, 0, 'p' },
		{ "gid-index", 1, 0, 'g' }, { "mtu", 1, 0, 'm' }, { "slots", 1, 0, 's' }, { "max-elems", 1, 0, 'e' },
		{ "rounds", 1, 0, 'n' }, { "steps", 1, 0, 'S' }, { "gap-us", 1, 0, 'G' }, { "idle-rounds", 1, 0, 'I' },
		{ "idle-ms", 1, 0, 'M' }, { "rccl-ctx", 0, 0, 'c' }, { "rccl-iters", 1, 0, 'k' },
		{ "rccl-gap-us", 1, 0, 'K' }, { "must-fail-flag-first", 0, 0, 'F' }, { 0, 0, 0, 0 } };
	int c;
	while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
		switch (c) {
		case 'r': o.rank = atoi(optarg); break;
		case 'd': o.dev = optarg; break;
		case 'h': o.head = optarg; break;
		case 'p': o.port = atoi(optarg); break;
		case 'g': o.gid_index = atoi(optarg); break;
		case 'm': o.mtu = atoi(optarg); break;
		case 's': o.slots = atoi(optarg); break;
		case 'e': o.max_elems = atoi(optarg); break;
		case 'n': o.rounds = (unsigned)atoi(optarg); break;
		case 'S': o.steps = (unsigned)atoi(optarg); break;
		case 'G': o.gap_us = (unsigned)atoi(optarg); break;
		case 'I': o.idle_rounds = (unsigned)atoi(optarg); break;
		case 'M': o.idle_ms = (unsigned)atoi(optarg); break;
		case 'c': o.rccl_ctx = 1; break;
		case 'k': o.rccl_iters = (unsigned)atoi(optarg); break;
		case 'K': o.rccl_gap_us = (unsigned)atoi(optarg); break;
		case 'F': o.flag_first = 1; break;
		default: usage();
		}
	}
	if ((o.rank != 0 && o.rank != 1) || !o.dev || !o.head || o.slots < 8 || o.max_elems < 1024 ||
	    (uint64_t)o.max_elems * 4 < 327680)
		usage();
	setvbuf(stdout, NULL, _IOLBF, 0);

	struct rlimit rl;
	getrlimit(RLIMIT_MEMLOCK, &rl);
	const char *pol = getenv("RDMANY_ON_LINK_LOSS");
	printf("rank %d: device %s, gid index %d, mtu %d, %d slots x %d floats; memlock %s; RDMANY_ON_LINK_LOSS=%s\n",
	       o.rank, o.dev, o.gid_index, o.mtu, o.slots, o.max_elems,
	       rl.rlim_cur == RLIM_INFINITY ? "unlimited" : "LIMITED (registration of the 160 MiB region may fail)",
	       pol ? pol : "(unset: abort)");

	/* ── device: by name, as the engine takes --cluster-ib-hca up to its ':' ── */
	int n_dev = 0;
	struct ibv_device **devs = ibv_get_device_list(&n_dev), *dev = NULL;
	for (int i = 0; devs && i < n_dev; i++)
		if (!strcmp(o.dev, ibv_get_device_name(devs[i])))
			dev = devs[i];
	if (!dev)
		die("no device of that name (ibv_devices lists them)");
	fr.ctx = ibv_open_device(dev);
	ibv_free_device_list(devs);
	if (!fr.ctx || !(fr.pd = ibv_alloc_pd(fr.ctx)))
		die("open or PD");
	if (!(fr.cq = ibv_create_cq(fr.ctx, 4096, NULL, NULL, 0)))
		die("ibv_create_cq(4096)");

	/* ── buffers: zeroed, then registered LOCAL_WRITE | REMOTE_WRITE ── */
	fr.data_len = (size_t)o.slots * slot_stride() * 4;
	fr.data = mmap(NULL, fr.data_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	fr.flag_len = (flag_count() * 4 + 4095) & ~(size_t)4095;
	fr.flag = mmap(NULL, fr.flag_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (fr.data == MAP_FAILED || fr.flag == MAP_FAILED)
		die("memory");
	memset(fr.data, 0, fr.data_len);
	memset(fr.flag, 0, fr.flag_len);
	fr.mr_data = ibv_reg_mr(fr.pd, fr.data, fr.data_len, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
	fr.mr_flag = ibv_reg_mr(fr.pd, fr.flag, flag_count() * 4, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
	if (!fr.mr_data || !fr.mr_flag)
		die("ibv_reg_mr failed (memlock limit?)");

	/* ── the queue pair: the engine's capabilities and INIT ── */
	struct ibv_qp_init_attr ia = { 0 };
	ia.send_cq = ia.recv_cq = fr.cq;
	ia.qp_type = IBV_QPT_RC;
	ia.cap.max_send_wr = 4096;
	ia.cap.max_recv_wr = 1;
	ia.cap.max_send_sge = 1;
	ia.cap.max_recv_sge = 1;
	ia.cap.max_inline_data = 64;
	if (!(fr.qp = ibv_create_qp(fr.pd, &ia)))
		die("ibv_create_qp");
	struct ibv_qp_attr a = { 0 };
	a.qp_state = IBV_QPS_INIT;
	a.pkey_index = 0;
	a.port_num = (uint8_t)o.ib_port;
	a.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE;
	if (ibv_modify_qp(fr.qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
		die("ibv_modify_qp to INIT");

	struct endpoint mine, all[MAX_RANKS];
	memset(&mine, 0, sizeof(mine));
	mine.rkey_data = fr.mr_data->rkey;
	mine.rkey_flag = fr.mr_flag->rkey;
	mine.data_addr = (uintptr_t)fr.data;
	mine.flag_addr = (uintptr_t)fr.flag;
	union ibv_gid gid;
	if (ibv_query_gid(fr.ctx, (uint8_t)o.ib_port, o.gid_index, &gid))
		die("ibv_query_gid at the GID index");
	memcpy(mine.gid, gid.raw, 16);
	mine.qpn[!o.rank] = fr.qp->qp_num;
	char gs[INET6_ADDRSTRLEN];
	inet_ntop(AF_INET6, gid.raw, gs, sizeof(gs));
	printf("rank %d: GID %d %s, queue pair %u\n", o.rank, o.gid_index, gs, fr.qp->qp_num);

	/* the second context is opened before the exchange, as RCCL's is before the fast reduce's */
	struct ctl_rec cmine;
	memset(&cmine, 0, sizeof(cmine));
	FILE *bf = fopen("/proc/sys/kernel/random/boot_id", "r");
	if (bf) {
		if (!fgets(cmine.boot_id, sizeof(cmine.boot_id), bf))
			cmine.boot_id[0] = 0;
		fclose(bf);
	}
	if (o.rccl_ctx)
		rc_setup(&cmine);

	exchange_endpoints(&mine, all);
	fr.peer = all[!o.rank];

	/* ── RTR and RTS, the engine's attributes and masks ── */
	struct ibv_qp_attr r = { 0 };
	r.qp_state = IBV_QPS_RTR;
	r.path_mtu = o.mtu >= 4096 ? IBV_MTU_4096 : (o.mtu >= 2048 ? IBV_MTU_2048 : IBV_MTU_1024);
	r.dest_qp_num = fr.peer.qpn[o.rank];
	r.rq_psn = 0;
	r.max_dest_rd_atomic = 1;
	r.min_rnr_timer = 12;
	r.ah_attr.is_global = 1;
	r.ah_attr.port_num = (uint8_t)o.ib_port;
	r.ah_attr.grh.hop_limit = 64;
	r.ah_attr.grh.sgid_index = (uint8_t)o.gid_index;
	memcpy(r.ah_attr.grh.dgid.raw, fr.peer.gid, 16);
	if (ibv_modify_qp(fr.qp, &r, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
			  IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
		die("ibv_modify_qp to RTR");
	struct ibv_qp_attr t = { 0 };
	t.qp_state = IBV_QPS_RTS;
	t.timeout = 14;
	t.retry_cnt = 7;
	t.rnr_retry = 7;
	t.sq_psn = 0;
	t.max_rd_atomic = 1;
	if (ibv_modify_qp(fr.qp, &t, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
			  IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC))
		die("ibv_modify_qp to RTS");

	/* this program's own control channel: the second context's record, the clocks, the barriers */
	int ctl = tcp_pair(o.port + 1);
	struct ctl_rec ctheirs;
	ctl_swap(ctl, &cmine, &ctheirs, sizeof(cmine));
	rc.peer = ctheirs;
	const int same_clock = cmine.boot_id[0] && !strcmp(cmine.boot_id, ctheirs.boot_id);
	if (o.rccl_ctx)
		rc_connect();
	ctl_barrier(ctl, "connected");

	make_plan();
	pthread_t pt, rt;
	pthread_create(&pt, NULL, progress, NULL);
	if (o.rccl_ctx)
		pthread_create(&rt, NULL, rc_traffic, NULL);

	/* ── the GPU stream's part: pack, publish, wait for the peer's flag in memory, read the peer's row ── */
	uint64_t *wait_v[3], *oneway_v[3];
	unsigned wn[3] = { 0 };
	for (int p = 0; p < 3; p++) {
		wait_v[p] = calloc(fr.total + 1, sizeof(uint64_t));
		oneway_v[p] = calloc(fr.total + 1, sizeof(uint64_t));
	}
	uint64_t bytes_checked = 0;
	const int peer = !o.rank;
	const uint64_t t_run = now_ns();
	for (uint32_t q = 1; q <= fr.total; q++) {
		const struct plan *pl = &plan[q];
		const int slot = (int)(q % (uint32_t)o.slots);
		if (pl->pause_us)
			usleep(pl->pause_us);
		uint64_t *own = (uint64_t *)row(slot, o.rank);
		for (uint32_t i = 1; i < pl->bytes / 8; i++)
			own[i] = pattern(q, o.rank, i);
		fr.pending[q % PENDING_RING] = (int)pl->bytes;
		const uint64_t tpub = now_ns();
		__atomic_store_n(fr.flag + pub_off(slot), q, __ATOMIC_RELEASE);
		volatile uint32_t *vis = fr.flag + visible_off(slot, peer);
		while (__atomic_load_n(vis, __ATOMIC_ACQUIRE) != q) {
			if (now_ns() - tpub > 20ull * 1000000000ull) {
				fprintf(stderr, "rank %d: STALL: reduction %u not arrived after 20 s (flag holds %u)\n",
					o.rank, q, *vis);
				fr.failed = 1;
				die("stall");
			}
		}
		const uint64_t tseen = now_ns();
		const uint64_t *pr = (const uint64_t *)row(slot, peer);
		for (uint32_t i = 1; i < pl->bytes / 8; i++)
			if (pr[i] != pattern(q, peer, i)) {
				fprintf(stderr, "rank %d: reduction %u: word %u of the peer's row is %016llx, want %016llx: "
					"the flag came before its row\n", o.rank, q, i, (unsigned long long)pr[i],
					(unsigned long long)pattern(q, peer, i));
				fr.failed = 1;
				die("data");
			}
		bytes_checked += pl->bytes - 8;
		wait_v[pl->phase][wn[pl->phase]] = tseen - tpub;
		uint64_t tpost;
		memcpy(&tpost, pr, 8);
		oneway_v[pl->phase][wn[pl->phase]] = tseen > tpost ? tseen - tpost : 0;
		wn[pl->phase]++;
	}
	const double run_s = (now_ns() - t_run) / 1e9;
	pthread_join(pt, NULL);
	if (o.rccl_ctx)
		pthread_join(rt, NULL);
	ctl_barrier(ctl, "done");

	static const char *names[3] = { "burst (back to back)", "decode-like (97 per step)", "after idle" };
	printf("rank %d: %u reductions in %.2f s, every byte checked (%.1f MiB of peer rows), flags never early\n",
	       o.rank, fr.total, run_s, bytes_checked / 1048576.0);
	for (int p = 0; p < 3; p++) {
		char what[80];
		snprintf(what, sizeof(what), "%s: publish to peer flag", names[p]);
		report(what, wait_v[p], wn[p]);
		if (same_clock) {
			snprintf(what, sizeof(what), "%s: peer post to flag seen", names[p]);
			report(what, oneway_v[p], wn[p]);
		}
	}
	if (o.rccl_ctx)
		printf("rank %d: second context: %d queue pairs, relaxed ordering %s (peer: %s), ibv_query_ece -> %d (%s); "
		       "%u writes with immediate of %u B each way, every byte checked\n",
		       o.rank, RC_QPS, rc.ro ? "accepted" : "REFUSED", rc.peer.rc_ro ? "accepted" : "REFUSED", rc.ece_rc,
		       rc.ece_rc ? strerror(rc.ece_rc) : "supported", rc.iters_done, RC_MSG);

	/* ── teardown in the engine's order ── */
	ibv_destroy_qp(fr.qp);
	ibv_dereg_mr(fr.mr_data);
	ibv_dereg_mr(fr.mr_flag);
	ibv_destroy_cq(fr.cq);
	ibv_dealloc_pd(fr.pd);
	ibv_close_device(fr.ctx);
	if (o.rccl_ctx) {
		for (int i = 0; i < RC_QPS; i++)
			ibv_destroy_qp(rc.qp[i]);
		ibv_dereg_mr(rc.mr);
		for (int i = 0; i < RC_QPS / 2; i++)
			ibv_destroy_cq(rc.cq[i]);
		ibv_dealloc_pd(rc.pd);
		ibv_close_device(rc.ctx);
	}
	close(ctl);
	printf("rank %d: PASS\n", o.rank);
	return 0;
}
