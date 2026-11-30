// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_verbs - integration tests of librdmany-engine on the simulation backend.
 *
 *   test_verbs [scenario ...]        (default: all)
 *
 * Each scenario forks one process per simulated host port; the processes use
 * the verbs calls only and exchange queue pair numbers through files in the
 * fabric directory. The simulation's properties (write-combining model,
 * capabilities, wire delay) come from the environment, so that the runner can
 * repeat the scenarios under several host models (tests/run.sh).
 * RDMANY_TEST_TIMER_SLACK_NS (Linux): every sleep of the scenarios' processes
 * may last that much longer (prctl PR_SET_TIMERSLACK, inherited by the
 * processes a scenario starts), as on a Mac whose timers are coalesced: a
 * scenario that counts on a short sleep (one end acting before the other
 * wakes) fails here as it does there.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <infiniband/verbs.h>

#include "rdmany/link_route.h"
#include "rdmany/wire.h"

#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "  [port %u] FAIL %s:%d: %s: ", g_port, __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

static char g_dir[128];
static uint32_t g_port;

static uint64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void nap_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&t, NULL);
}

/* ---- out-of-band exchange through files ---------------------------------------- */

static void oob_put(const char *key, uint32_t value)
{
	char path[256], tmp[256];
	snprintf(path, sizeof(path), "%s/oob-%s", g_dir, key);
	snprintf(tmp, sizeof(tmp), "%.200s.tmp%d", path, (int)getpid());
	FILE *f = fopen(tmp, "w");
	CHECK(f != NULL, "%s", tmp);
	fprintf(f, "%u\n", value);
	fclose(f);
	rename(tmp, path);
}

static uint32_t oob_get(const char *key, int timeout_ms)
{
	char path[256];
	uint64_t end = now_ms() + (uint64_t)timeout_ms;
	snprintf(path, sizeof(path), "%s/oob-%s", g_dir, key);
	for (;;) {
		FILE *f = fopen(path, "r");
		unsigned v;
		if (f) {
			int ok = fscanf(f, "%u", &v) == 1;
			fclose(f);
			if (ok)
				return v;
		}
		CHECK(now_ms() < end, "timeout waiting for %s", key);
		nap_ms(1);
	}
}

static void key2(char *out, size_t n, const char *what, uint32_t from, uint32_t to, int idx)
{
	snprintf(out, n, "%s-%u-%u-%d", what, from, to, idx);
}

/* ---- one host ------------------------------------------------------------------------ */

struct host {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	uint32_t lid;
	union ibv_gid gid;
};

struct link {
	struct host *h;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	uint32_t peer;
};

static void host_open(struct host *h)
{
	int n = 0;
	struct ibv_device **list = ibv_get_device_list(&n);
	CHECK(list && n == 1, "device list has %d entries", n);
	CHECK(!strcmp(ibv_get_device_name(list[0]), "rdmany0"), "name %s", ibv_get_device_name(list[0]));
	h->ctx = ibv_open_device(list[0]);
	CHECK(h->ctx != NULL, "open: %s", strerror(errno));
	ibv_free_device_list(list);
	h->pd = ibv_alloc_pd(h->ctx);
	struct ibv_port_attr pa;
	CHECK(ibv_query_port(h->ctx, 1, &pa) == 0, "query_port");
	CHECK(pa.state == IBV_PORT_ACTIVE && pa.gid_tbl_len == 2 && pa.lid == g_port + 1, "port attributes");
	h->lid = pa.lid;
	CHECK(ibv_query_gid(h->ctx, 1, 1, &h->gid) == 0, "query_gid");
	CHECK(h->gid.raw[10] == 0xff && h->gid.raw[11] == 0xff && h->gid.raw[15] == g_port, "gid");
	CHECK(ibv_query_gid(h->ctx, 1, 2, &h->gid) != 0, "gid index 2 must not exist");
	ibv_query_gid(h->ctx, 1, 1, &h->gid);
}

static void host_close(struct host *h)
{
	ibv_dealloc_pd(h->pd);
	ibv_close_device(h->ctx);
}

static enum ibv_qp_type g_qp_type = IBV_QPT_UC;        /* a scenario's side may ask for reliable queue pairs */

static void link_create(struct link *l, struct host *h, uint32_t peer, int sq, int rq, int cqe)
{
	struct ibv_qp_init_attr init;
	l->h = h;
	l->peer = peer;
	l->cq = ibv_create_cq(h->ctx, cqe, NULL, NULL, 0);
	CHECK(l->cq != NULL, "create_cq");
	memset(&init, 0, sizeof(init));
	init.send_cq = l->cq;
	init.recv_cq = l->cq;
	init.cap.max_send_wr = (uint32_t)sq;
	init.cap.max_recv_wr = (uint32_t)rq;
	init.cap.max_send_sge = 2;
	init.cap.max_recv_sge = 2;
	init.qp_type = g_qp_type;
	l->qp = ibv_create_qp(h->pd, &init);
	CHECK(l->qp != NULL, "create_qp: %s", strerror(errno));
	/* A receive may be posted from the INIT state on, not before. */
	struct ibv_sge sge = { 0 };
	struct ibv_recv_wr wr = { .sg_list = &sge, .num_sge = 1 }, *bad = NULL;
	CHECK(ibv_post_recv(l->qp, &wr, &bad) == EINVAL, "a receive on a queue pair in RESET must be refused");
	struct ibv_qp_attr attr;
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	CHECK(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) == 0, "INIT");
}

/* What verbs requires of a reliable connected queue pair's transitions beyond an unreliable one's (the
 * kernel's core refuses the transition without them; the attributes themselves are set by the callers). */
static int rtr_more(void)
{
	return g_qp_type == IBV_QPT_RC ? IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER : 0;
}

static int rts_more(void)
{
	return g_qp_type == IBV_QPT_RC ? IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC : 0;
}

/* INIT, RTR toward the peer's queue pair number idx, RTS. Returns modify's code at RTR. */
static int link_connect(struct link *l, int idx)
{
	struct ibv_qp_attr attr;
	char key[64];

	key2(key, sizeof(key), "qpn", g_port, l->peer, idx);
	oob_put(key, l->qp->qp_num);
	key2(key, sizeof(key), "qpn", l->peer, g_port, idx);
	uint32_t remote = oob_get(key, 20000);
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	CHECK(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) == 0, "INIT");
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_1024;
	attr.dest_qp_num = remote;
	attr.rq_psn = 7;
	attr.ah_attr.dlid = (uint16_t)(l->peer + 1);
	attr.ah_attr.port_num = 1;
	attr.ah_attr.is_global = 1;
	attr.ah_attr.grh.hop_limit = 1;
	attr.ah_attr.grh.sgid_index = 1;
	attr.ah_attr.grh.dgid = l->h->gid;
	attr.ah_attr.grh.dgid.raw[15] = (uint8_t)l->peer;      /* the peer's GID, as it would publish it */
	attr.max_dest_rd_atomic = 1;
	attr.min_rnr_timer = 1;
	int rc = ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | rtr_more());
	if (rc)
		return rc;
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	attr.sq_psn = 7;
	attr.timeout = 14;
	attr.retry_cnt = 7;
	attr.rnr_retry = 7;
	attr.max_rd_atomic = 1;
	CHECK(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN | rts_more()) == 0, "RTS");
	return 0;
}

/* RTR toward a queue pair number given, without the exchange: for a peer that is not there. */
static int link_connect_to(struct link *l, uint32_t remote)
{
	struct ibv_qp_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_1024;
	attr.dest_qp_num = remote;
	attr.rq_psn = 7;
	attr.ah_attr.dlid = (uint16_t)(l->peer + 1);
	attr.ah_attr.port_num = 1;
	attr.ah_attr.is_global = 1;
	attr.ah_attr.grh.hop_limit = 1;
	attr.ah_attr.grh.sgid_index = 1;
	attr.ah_attr.grh.dgid = l->h->gid;
	attr.ah_attr.grh.dgid.raw[15] = (uint8_t)l->peer;
	attr.max_dest_rd_atomic = 1;
	attr.min_rnr_timer = 1;
	return ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | rtr_more());
}

static void link_destroy(struct link *l)
{
	CHECK(ibv_destroy_cq(l->cq) == EBUSY, "a completion queue in use must not be destroyed");
	CHECK(ibv_destroy_qp(l->qp) == 0, "destroy_qp");
	CHECK(ibv_destroy_cq(l->cq) == 0, "destroy_cq");
}

static int post_send2(struct link *l, struct ibv_mr *mr, void *buf, uint32_t len, uint64_t id, uint32_t split)
{
	struct ibv_sge sge[2] = { { .addr = (uintptr_t)buf, .length = split ? split : len, .lkey = mr->lkey },
				  { .addr = (uintptr_t)buf + split, .length = len - split, .lkey = mr->lkey } };
	struct ibv_send_wr wr, *bad = NULL;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id = id;
	wr.sg_list = sge;
	wr.num_sge = split ? 2 : 1;
	wr.opcode = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	return ibv_post_send(l->qp, &wr, &bad);
}

static int post_send(struct link *l, struct ibv_mr *mr, void *buf, uint32_t len, uint64_t id)
{
	return post_send2(l, mr, buf, len, id, 0);
}

static int post_recv(struct link *l, struct ibv_mr *mr, void *buf, uint32_t len, uint64_t id)
{
	struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = len, .lkey = mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = id, .sg_list = &sge, .num_sge = 1 }, *bad = NULL;
	return ibv_post_recv(l->qp, &wr, &bad);
}

/* One completion, or 0 after timeout_ms. */
static int poll_one(struct link *l, struct ibv_wc *wc, int timeout_ms)
{
	uint64_t end = now_ms() + (uint64_t)timeout_ms;
	for (unsigned spins = 0;; spins++) {
		int n = ibv_poll_cq(l->cq, 1, wc);
		CHECK(n >= 0, "poll_cq");
		if (n)
			return 1;
		if ((spins & 0xFFF) == 0 && now_ms() >= end)
			return 0;
	}
}

static void *page_alloc(size_t len)
{
	void *p = NULL;
	CHECK(posix_memalign(&p, (size_t)sysconf(_SC_PAGESIZE), len) == 0, "out of memory");
	memset(p, 0, len);
	return p;
}

static void fill(uint8_t *buf, uint32_t len, uint32_t number)
{
	for (uint32_t i = 0; i < len; i++)
		buf[i] = (uint8_t)(number * 131u + i * 7u + (i >> 8));
}

static int same(const uint8_t *buf, uint32_t len, uint32_t number)
{
	for (uint32_t i = 0; i < len; i++)
		if (buf[i] != (uint8_t)(number * 131u + i * 7u + (i >> 8)))
			return 0;
	return 1;
}

static uint32_t lcg(uint32_t *s)
{
	return *s = *s * 1664525u + 1013904223u;
}

/* ---- scenarios -------------------------------------------------------------------------- */

/* Both directions at once, random sizes, receives in a pipeline of buffers of
 * which every other one is not page-aligned (bounce placement). */
#define ORDER_SLOTS 8
static void order_traffic(struct host *hp, uint32_t peer, int idx, uint32_t count, uint32_t max_len)
{
	struct host h = *hp;
	struct link l;
	link_create(&l, &h, peer, 4, ORDER_SLOTS, 64);
	uint32_t slot_len = (max_len + 8191) & ~4095u;
	uint8_t *rarea = page_alloc((size_t)slot_len * ORDER_SLOTS), *sarea = page_alloc((size_t)max_len * 4 + 4096);
	struct ibv_mr *rmr = ibv_reg_mr(h.pd, rarea, (size_t)slot_len * ORDER_SLOTS, IBV_ACCESS_LOCAL_WRITE);
	struct ibv_mr *smr = ibv_reg_mr(h.pd, sarea, (size_t)max_len * 4 + 4096, 0);
	CHECK(rmr && smr, "reg_mr");
	/* receives may be posted before the queue pair is connected */
	for (int i = 0; i < ORDER_SLOTS; i++)
		CHECK(post_recv(&l, rmr, rarea + (size_t)i * slot_len + (i & 1 ? 64 : 0), max_len, (uint64_t)i) == 0, "post_recv");
	CHECK(link_connect(&l, idx) == 0, "connect");
	uint32_t seed_tx = g_port * 7919u + (uint32_t)idx, seed_rx = peer * 7919u + (uint32_t)idx;
	uint32_t sent = 0, send_done = 0, received = 0;
	uint32_t free_slots = 4, slot_of[4] = { 0, 1, 2, 3 };
	uint64_t deadline = now_ms() + 120000;
	while (send_done < count || received < count) {
		while (sent < count && free_slots) {
			uint32_t len = lcg(&seed_tx) % (max_len + 1), s = slot_of[free_slots - 1];
			uint8_t *buf = sarea + (size_t)s * max_len;
			fill(buf, len, sent);
			int rc = post_send2(&l, smr, buf, len, 0x100 + s, (sent % 5 == 0 && len > 10) ? len / 3 : 0);
			CHECK(rc == 0, "post_send: %s", strerror(rc));
			free_slots--;
			sent++;
		}
		struct ibv_wc wc;
		if (!ibv_poll_cq(l.cq, 1, &wc)) {
			CHECK(now_ms() < deadline, "stuck: sent %u done %u received %u", sent, send_done, received);
			continue;
		}
		CHECK(wc.status == IBV_WC_SUCCESS, "status %d", wc.status);
		if (wc.opcode == IBV_WC_SEND) {
			slot_of[free_slots++] = (uint32_t)wc.wr_id - 0x100;
			send_done++;
		} else {
			uint32_t want = lcg(&seed_rx) % (max_len + 1), i = (uint32_t)wc.wr_id;
			uint8_t *buf = rarea + (size_t)i * slot_len + (i & 1 ? 64 : 0);
			CHECK(wc.opcode == IBV_WC_RECV && i == received % ORDER_SLOTS, "receive %u out of order (buffer %u)", received, i);
			CHECK(wc.byte_len == want, "message %u: %u bytes, expected %u", received, wc.byte_len, want);
			CHECK(same(buf, want, received), "message %u: payload differs", received);
			CHECK(wc.qp_num == l.qp->qp_num, "qp_num");
			received++;
			if (received + ORDER_SLOTS <= count)
				CHECK(post_recv(&l, rmr, buf, max_len, i) == 0, "post_recv");
		}
	}
	ibv_dereg_mr(rmr);
	ibv_dereg_mr(smr);
	link_destroy(&l);
	free(rarea);
	free(sarea);
}

static void order_side(uint32_t peer, uint32_t count, uint32_t max_len)
{
	struct host h;
	host_open(&h);
	order_traffic(&h, peer, 0, count, max_len);
	host_close(&h);
}

static void sc_order_a(void) { order_side(2, 20000, 40000); }
static void sc_order_b(void) { order_side(1, 20000, 40000); }
static void sc_order_small_a(void) { order_side(2, 3000, 9000); }
static void sc_order_small_b(void) { order_side(1, 3000, 9000); }

/* A send waits when the peer has posted no receive: nothing completes, nothing
 * is lost, and the queue fills. Then receives arrive slowly. */
static void sc_backpressure_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 2, 8, 4, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, 0);
	CHECK(link_connect(&l, 0) == 0, "connect");
	for (uint32_t i = 0; i < 8; i++) {
		fill(buf + i * 4096, 1000, i);
		CHECK(post_send(&l, mr, buf + i * 4096, 1000, i) == 0, "post_send %u", i);
	}
	CHECK(post_send(&l, mr, buf, 1000, 99) == ENOMEM, "the ninth send must be refused: the queue is full");
	CHECK(poll_one(&l, &wc, 300) == 0, "a send completed although the peer posted no receive");
	oob_put("bp-go", 1);
	for (uint32_t i = 0; i < 8; i++) {
		CHECK(poll_one(&l, &wc, 10000) == 1, "send %u never completed", i);
		CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND && wc.wr_id == i, "send completion %u: wr_id %llu", i,
		      (unsigned long long)wc.wr_id);
	}
	oob_get("bp-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_backpressure_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 1, 4, 4, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	oob_get("bp-go", 20000);
	CHECK(poll_one(&l, &wc, 50) == 0, "a message arrived without a posted receive");
	for (uint32_t i = 0; i < 8; i++) {
		nap_ms(5);
		CHECK(post_recv(&l, mr, buf, 4096, i) == 0, "post_recv");
		CHECK(poll_one(&l, &wc, 10000) == 1, "message %u lost", i);
		CHECK(wc.status == IBV_WC_SUCCESS && wc.wr_id == i && wc.byte_len == 1000 && same(buf, 1000, i), "message %u", i);
		CHECK(poll_one(&l, &wc, 2) == 0, "two messages for one receive");
	}
	oob_put("bp-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* More receives posted than the credit ring holds, many small messages: the
 * rings and the sequence fields wrap several times. */
#define WRAP_RQ 300
#define WRAP_COUNT 9000
static void sc_wrap_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 2, 16, 4, 64);
	uint8_t *buf = page_alloc(16 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 16 * 4096, 0);
	CHECK(link_connect(&l, 0) == 0, "connect");
	uint32_t sent = 0, done = 0, seed = 5;
	uint64_t deadline = now_ms() + 60000;
	while (done < WRAP_COUNT) {
		while (sent < WRAP_COUNT && sent - done < 16) {
			uint32_t len = 1 + lcg(&seed) % 3000;
			uint8_t *b = buf + (sent % 16) * 4096;
			fill(b, len, sent);
			if (post_send(&l, mr, b, len, sent))
				break;
			sent++;
		}
		if (ibv_poll_cq(l.cq, 1, &wc)) {
			CHECK(wc.status == IBV_WC_SUCCESS && wc.wr_id == done, "send completion %u", done);
			done++;
		} else {
			CHECK(now_ms() < deadline, "stuck at %u of %u", done, sent);
		}
	}
	oob_get("wrap-done", 30000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_wrap_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 1, 4, WRAP_RQ, 64);
	uint8_t *buf = page_alloc((size_t)WRAP_RQ * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, (size_t)WRAP_RQ * 4096, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t i = 0; i < WRAP_RQ; i++)
		CHECK(post_recv(&l, mr, buf + (size_t)i * 4096 + (i % 3 ? 128 : 0), 3200, i) == 0, "post_recv %u", i);
	CHECK(post_recv(&l, mr, buf, 3200, 999) == ENOMEM, "the receive queue must be full");
	CHECK(link_connect(&l, 0) == 0, "connect");
	uint32_t seed = 5;
	for (uint32_t n = 0; n < WRAP_COUNT; n++) {
		CHECK(poll_one(&l, &wc, 20000) == 1, "message %u lost", n);
		uint32_t i = (uint32_t)wc.wr_id, len = 1 + lcg(&seed) % 3000;
		uint8_t *b = buf + (size_t)i * 4096 + (i % 3 ? 128 : 0);
		CHECK(wc.status == IBV_WC_SUCCESS && i == n % WRAP_RQ && wc.byte_len == len && same(b, len, n), "message %u", n);
		if (n + WRAP_RQ < WRAP_COUNT)
			CHECK(post_recv(&l, mr, b, 3200, i) == 0, "post_recv");
	}
	oob_put("wrap-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* Sizes at the limits, and a message longer than its receive. */
static const uint32_t limit_sizes[] = { 0, 1, 63, 64, 65, 4095, 4096, 4097, 524288, 1048576 + 13 };
#define NLIMITS (sizeof(limit_sizes) / sizeof(limit_sizes[0]))

static void sc_limits_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	struct ibv_port_attr pa;
	host_open(&h);
	ibv_query_port(h.ctx, 1, &pa);
	uint32_t max = pa.max_msg_sz;
	link_create(&l, &h, 2, 4, 4, 16);
	uint8_t *buf = page_alloc(max);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, max, 0);
	CHECK(link_connect(&l, 0) == 0, "connect");
	oob_put("limits-max", max);
	for (uint32_t i = 0; i <= NLIMITS; i++) {
		uint32_t len = i < NLIMITS ? limit_sizes[i] : max;
		fill(buf, len, i);
		CHECK(post_send(&l, mr, buf, len, i) == 0, "post_send");
		CHECK(poll_one(&l, &wc, 60000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == i, "send of %u bytes", len);
	}
	/* longer than the peer's receive: both sides see an error, the next message passes */
	CHECK(post_send(&l, mr, buf, 8192, 70) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_REM_INV_REQ_ERR && wc.wr_id == 70, "oversized send: status %d", wc.status);
	fill(buf, 100, 71);
	CHECK(post_send(&l, mr, buf, 100, 71) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "send after an error");
	/* errors of the caller */
	struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = max + 1, .lkey = mr->lkey };
	struct ibv_send_wr wr, *bad = NULL;
	memset(&wr, 0, sizeof(wr));
	wr.sg_list = &sge;
	wr.num_sge = 1;
	wr.opcode = IBV_WR_SEND;
	CHECK(ibv_post_send(l.qp, &wr, &bad) == EINVAL && bad == &wr, "a buffer outside its region must be refused");
	sge.length = 16;
	wr.opcode = IBV_WR_RDMA_WRITE;
	CHECK(ibv_post_send(l.qp, &wr, &bad) == EOPNOTSUPP, "RDMA write must be refused");
	oob_get("limits-done", 60000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_limits_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 1, 4, 4, 16);
	CHECK(link_connect(&l, 0) == 0, "connect");
	uint32_t max = oob_get("limits-max", 20000);
	/* whole pages, so that the largest message can be placed in the buffer itself */
	size_t page = (size_t)sysconf(_SC_PAGESIZE), whole = ((size_t)max + page - 1) & ~(page - 1);
	uint8_t *buf = page_alloc(whole);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, whole, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t i = 0; i <= NLIMITS; i++) {
		uint32_t len = i < NLIMITS ? limit_sizes[i] : max;
		CHECK(post_recv(&l, mr, buf, max, i) == 0, "post_recv");
		CHECK(poll_one(&l, &wc, 60000) == 1, "message of %u bytes lost", len);
		CHECK(wc.status == IBV_WC_SUCCESS && wc.byte_len == len && same(buf, len, i), "message of %u bytes: status %d len %u", len,
		      wc.status, wc.byte_len);
	}
	CHECK(post_recv(&l, mr, buf, 4096, 70) == 0, "post_recv");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_LOC_LEN_ERR && wc.wr_id == 70, "oversized message: status %d", wc.status);
	CHECK(post_recv(&l, mr, buf, 4096, 71) == 0, "post_recv");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 100 && same(buf, 100, 71), "message after an error");
	oob_put("limits-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* How a scenario's peer comes back after it was killed (ISS-067). */
enum {
	RS_NONE,                /* it does not */
	RS_RESTART,             /* a new process opens 300 ms after and connects at once */
	RS_LATE,                /* the same, without the bring-up at open: it stays out of the library until the
				 * survivor has all its requests back, then connects */
	RS_RECONNECT_FIRST,     /* it opens once the survivor has them back, without the bring-up at open; the
				 * survivor's new queue pair is ready to send before the new process binds anything */
};

/* A queue pair moved to the error state before it ever had a peer: the receives posted before come back flushed
 * in the order posted, and so when its queue has room for only two completions at a time (the third waits for a
 * poll that made room). Nothing of the peer is involved. */
static void early_flush_order(struct host *h)
{
	struct ibv_qp_init_attr init;
	struct ibv_qp_attr attr;
	struct ibv_wc wc[4];
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h->pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	struct ibv_cq *cq = ibv_create_cq(h->ctx, 2, NULL, NULL, 0);
	struct ibv_qp *qp;
	struct link l = { .h = h };
	uint32_t got = 0;

	CHECK(mr && cq, "early flush: region and queue");
	memset(&init, 0, sizeof(init));
	init.send_cq = init.recv_cq = cq;
	init.cap.max_send_wr = 2;
	init.cap.max_recv_wr = 4;
	init.cap.max_send_sge = init.cap.max_recv_sge = 1;
	init.qp_type = g_qp_type;
	qp = ibv_create_qp(h->pd, &init);
	CHECK(qp != NULL, "early flush: create_qp: %s", strerror(errno));
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	CHECK(ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) == 0, "early flush: INIT");
	l.qp = qp;
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 1024 * i, 1024, 40 + i) == 0, "early flush: post_recv %u", i);
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_ERR;
	CHECK(ibv_modify_qp(qp, &attr, IBV_QP_STATE) == 0, "early flush: to the error state");
	for (uint64_t end = now_ms() + 5000; got < 3 && now_ms() < end;) {
		int n = ibv_poll_cq(cq, 4, wc);
		CHECK(n >= 0 && n <= 2, "early flush: a poll gave %d completions from a queue of two", n);
		for (int k = 0; k < n; k++, got++)
			CHECK(wc[k].status == IBV_WC_WR_FLUSH_ERR && wc[k].opcode == IBV_WC_RECV && wc[k].wr_id == 40 + got,
			      "early flush: completion %u is %llu (status %d), receive %u expected: the order posted", got,
			      (unsigned long long)wc[k].wr_id, wc[k].status, 40 + got);
	}
	CHECK(got == 3, "early flush: %u of the three receives came back", got);
	CHECK(ibv_poll_cq(cq, 4, wc) == 0, "early flush: nothing more");
	CHECK(ibv_destroy_qp(qp) == 0 && ibv_destroy_cq(cq) == 0, "early flush: destroy");
	ibv_dereg_mr(mr);
	free(buf);
}

/* The peer goes away while sends wait and receives are posted: everything
 * completes with a flush error, in order, nothing hangs. */
static void stops_a(int restart)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	if (restart == RS_RECONNECT_FIRST)
		setenv("RDMANY_CONNECT_TIMEOUT_MS", "0", 1);   /* ready-to-receive does not wait for the peer */
	host_open(&h);
	early_flush_order(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	for (uint32_t i = 0; i < 4; i++)
		CHECK(post_send(&l, mr, buf, 500, 20 + i) == 0, "post_send");
	oob_put("stop-now", 1);
	uint32_t flushed_send = 0, flushed_recv = 0;
	while (flushed_send < 4 || flushed_recv < 3) {
		CHECK(poll_one(&l, &wc, 15000) == 1, "pending requests were not flushed (%u sends, %u receives)", flushed_send, flushed_recv);
		CHECK(wc.status == IBV_WC_WR_FLUSH_ERR, "status %d for wr_id %llu", wc.status, (unsigned long long)wc.wr_id);
		if (wc.opcode == IBV_WC_SEND) {
			CHECK(wc.wr_id == 20 + flushed_send, "flushed send out of order");
			flushed_send++;
		} else {
			flushed_recv++;
		}
	}
	CHECK(l.qp->state == IBV_QPS_ERR, "the queue pair must be in the error state");
	link_destroy(&l);
	if (restart) {
		/* a new process took the peer's port: a new queue pair works */
		struct link l2;
		oob_put("flushed", 1);
		link_create(&l2, &h, 2, 8, 8, 64);
		CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
		CHECK(link_connect(&l2, 1) == 0, "connect to the restarted peer");
		/* RS_RECONNECT_FIRST: ready to send, and the new process has bound nothing yet (it waits for this):
		 * the queue pair was bound before the new process's header can have arrived */
		oob_put("survivor-rts", 1);
		for (uint32_t i = 0; i < 200; i++) {
			fill(buf, 777, i);
			CHECK(post_send(&l2, mr, buf, 777, i) == 0, "post_send");
			int got_send = 0, got_recv = 0;
			while (!got_send || !got_recv) {
				CHECK(poll_one(&l2, &wc, 15000) == 1, "ping %u after the restart", i);
				CHECK(wc.status == IBV_WC_SUCCESS, "status %d", wc.status);
				if (wc.opcode == IBV_WC_SEND)
					got_send = 1;
				else {
					got_recv = 1;
					CHECK(wc.byte_len == 777 && same(buf + 4096, 777, i + 1000), "pong %u", i);
					CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
				}
			}
		}
		oob_put("restart-done", 1);
		link_destroy(&l2);
	}
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void stops_b(int how)        /* 0: orderly close, 1: killed */
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "first message");
	oob_get("stop-now", 20000);
	nap_ms(20);
	if (how == 1)
		_exit(0);                       /* no close: as a process that dies */
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* Reliable queue pairs, stage R1: a send's success means the peer has taken the message. It does not
 * complete before; and if the peer goes with messages sent and not taken, they complete as lost, in order,
 * and what follows is flushed. */
static void sc_reliable_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	g_qp_type = IBV_QPT_RC;
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 1);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted and does not poll */
	CHECK(poll_one(&l, &wc, 300) == 0, "a reliable send completed before the peer took the message (status %d)", wc.status);
	oob_put("rc-poll", 1);
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND && wc.wr_id == 1,
	      "the send did not complete once the peer took the message");
	oob_get("rc-posted", 10000);                                 /* two more receives posted there; it will not poll */
	for (uint32_t i = 2; i < 4; i++) {
		fill(buf, 500, i);
		CHECK(post_send(&l, mr, buf, 500, i) == 0, "post_send %u", i);
	}
	CHECK(poll_one(&l, &wc, 300) == 0, "a reliable send completed with the peer not polling (status %d)", wc.status);
	oob_put("rc-die", 1);
	for (uint32_t i = 2; i < 4; i++)
		CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_RETRY_EXC_ERR && wc.wr_id == i,
		      "send %u, sent and never taken: status %d, wr_id %llu", i, wc.status, (unsigned long long)wc.wr_id);
	CHECK(post_send(&l, mr, buf, 500, 4) == 0, "post_send after the failure");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_WR_FLUSH_ERR && wc.wr_id == 4, "a send after the failure: status %d", wc.status);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_reliable_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	g_qp_type = IBV_QPT_RC;
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(3 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 3 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	oob_get("rc-poll", 20000);
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500 && same(buf, 500, 1), "first message");
	for (uint32_t i = 1; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * i, 4096, 1 + i) == 0, "post_recv");
	oob_put("rc-posted", 1);
	oob_get("rc-die", 20000);
	nap_ms(20);
	_exit(0);                               /* the two messages are here and were never taken */
}

/* A reliable queue pair toward a library that does not acknowledge (an older one) fails with a message
 * instead of completing sends on trust. */
static void sc_reliable_old_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	g_qp_type = IBV_QPT_RC;
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 1);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status != IBV_WC_SUCCESS, "a reliable send toward a library that does not acknowledge: status %d", wc.status);
	oob_put("rc-old-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_reliable_old_b(void)
{
	struct host h;
	struct link l;
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);      /* unreliable, and (by the scenario's environment) silent about what it took */
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	oob_get("rc-old-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* The policies (RDMANY_TEST_ON_LINK_LOSS): see "a peer lost in silence" below. */
static int policy_abort(void);
static void policy_install(void);
static void policy_stop_expected(void);
static void policy_wait_stopped(uint32_t port, int timeout_ms);
static void policy_told_check(unsigned int calls, unsigned int waited_ms);
static void policy_failed_check(uint32_t port, unsigned int waited_ms);
/* The same where the wait told is measured, not set: at least min_ms (the quiet rule's bound, verbs_front.c quiet_within). */
static void policy_told_check_min(unsigned int calls, unsigned int min_ms);
static void policy_failed_check_min(uint32_t port, unsigned int min_ms);

/* The rule for a peer's orderly close in force in this process (verbs_front.c, quiet_close): RDMANY_QUIET_CLOSE if set,
 * else the default, the engine's (0) or, through the provider, its own (quiet unless RDMANY_ON_PEER_CLOSE=error). */
static int quiet_rule(void)
{
	const char *v = getenv("RDMANY_QUIET_CLOSE");

	if (v && *v)
		return atoi(v) != 0;
#ifdef main
	v = getenv("RDMANY_ON_PEER_CLOSE");
	return !(v && !strcmp(v, "error"));
#else
	return 0;
#endif
}

/* A peer that never comes: the queue pair is given a peer that makes no queue pair. With a bound on the wait
 * its sends fail with a message instead of waiting for ever (reliable: "retry exceeded"; else a flush error).
 * Under the policy abort the process stops at that moment instead (verbs_front.c, rdmany_qp_failed_hook; the provider's
 * rdmany_qp_failed); under error the hook is told once, with the bound, and the sends fail as without it. */
static void never_a(enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	g_qp_type = type;
	setenv("RDMANY_CONNECT_TIMEOUT_MS", "0", 1);    /* bind without waiting, as the glue for rdma-core does */
	setenv("RDMANY_PEER_WAIT_MS", "400", 1);
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	oob_get("never-there", 10000);                   /* the other host is attached, and makes no queue pair */
	CHECK(link_connect_to(&l, 4242) == 0, "ready-to-receive toward a queue pair that does not exist must be taken");
	struct ibv_qp_attr attr;
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	attr.sq_psn = 7;
	attr.timeout = 14;
	attr.retry_cnt = 7;
	attr.rnr_retry = 7;
	attr.max_rd_atomic = 1;
	CHECK(ibv_modify_qp(l.qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN | rts_more()) == 0, "RTS");
	uint64_t t0 = now_ms();
	if (policy_abort())
		policy_stop_expected();                  /* the bound's end must stop this process */
	CHECK(post_send(&l, mr, buf, 500, 1) == 0 && post_send(&l, mr, buf, 500, 2) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 200) == 0, "a send toward nobody completed at once (status %d)", wc.status);
	for (uint32_t i = 1; i < 3; i++)
		CHECK(poll_one(&l, &wc, 5000) == 1 && wc.wr_id == i &&
		      wc.status == (i > 1 ? IBV_WC_WR_FLUSH_ERR : type == IBV_QPT_RC ? IBV_WC_RETRY_EXC_ERR : IBV_WC_WR_FLUSH_ERR),
		      "send %u toward a peer that never came: status %d, wr_id %llu", i, wc.status, (unsigned long long)wc.wr_id);
	CHECK(now_ms() - t0 >= 350 && now_ms() - t0 < 3000, "the wait was %llu ms for a bound of 400", (unsigned long long)(now_ms() - t0));
	CHECK(!policy_abort(), "the policy abort did not stop the process when its peer never came (its sends came back "
	      "after %llu ms)", (unsigned long long)(now_ms() - t0));
	policy_told_check(1, 400);
	oob_put("never-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_never_rc_a(void) { never_a(IBV_QPT_RC); }
static void sc_never_uc_a(void) { never_a(IBV_QPT_UC); }

static void sc_never_b(void)
{
	struct host h;
	host_open(&h);
	oob_put("never-there", 1);
	if (policy_abort()) {
		/* attached until the other end is gone: its sends must find nobody, not a peer that closed */
		policy_wait_stopped(1, 20000);
		policy_failed_check(1, 400);
	} else {
		oob_get("never-done", 20000);
	}
	host_close(&h);
}

/* The quiet rule (RDMANY_QUIET_CLOSE=1, what the stock library's provider asks for): the peer closes in order
 * while this end has receives posted and no send under way. Nothing completes and the queue pair stays
 * ready-to-send, as on a network card; the first send after that fails, and then the receives are flushed. */
static void sc_closes_quiet_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	setenv("RDMANY_QUIET_CLOSE", "1", 1);
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	oob_put("stop-now", 1);
	oob_get("stopped", 10000);
	CHECK(poll_one(&l, &wc, 1500) == 0, "a peer that closed in order completed something here: wr_id %llu status %d",
	      (unsigned long long)wc.wr_id, wc.status);
	CHECK(l.qp->state == IBV_QPS_RTS, "the queue pair left ready-to-send (state %d)", l.qp->state);
	CHECK(post_send(&l, mr, buf, 500, 20) == 0, "post_send after the peer left");
	CHECK(poll_one(&l, &wc, 5000) == 1 && wc.wr_id == 20 && wc.status != IBV_WC_SUCCESS, "a send to a peer that left: status %d", wc.status);
	for (uint32_t i = 0; i < 3; i++)
		CHECK(poll_one(&l, &wc, 5000) == 1 && wc.opcode == IBV_WC_RECV && wc.status == IBV_WC_WR_FLUSH_ERR,
		      "receive %u after the failed send: status %d", i, wc.status);
	CHECK(l.qp->state == IBV_QPS_ERR, "the queue pair must be in the error state");
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_closes_quiet_b(void)
{
	setenv("RDMANY_QUIET_CLOSE", "1", 1);
	stops_b(0);
	oob_put("stopped", 1);
}

/*
 * A peer that closes in order, and this end's sends. The peer closes (its queue pair destroyed, then its library
 * closed, its goodbye with it) after one message, while this end has three receives posted. What this end does
 * then decides what the provider's policy does (verbs_front.c, peer_left_send; RDMANY_TEST_ON_LINK_LOSS stands for
 * RDMANY_ON_LINK_LOSS, see "a peer lost in silence"):
 *   CL_SEND_AFTER    it sends once the peer is gone (JACCL's pattern after a rank left): under abort the process
 *                    stops at that send; under error the send fails with a flush error, the hook is told once, and
 *                    the receives are flushed
 *   CL_SEND_WAITING  four sends were waiting for the peer's receives when it left: the same, at the first of them
 *   CL_SENT_NOT_TAKEN  (reliable) a second message was sent into a receive the peer had posted, and the peer left
 *                    without taking it: under abort the process stops when the close is seen; under error the
 *                    send completes with "retry exceeded", the hook is told once, and the receives are flushed
 *   CL_NO_SEND       it sends nothing and destroys its queue pair (a server whose client left: llama.cpp's RPC
 *                    server sees the connection close and does so): no stop under any policy, the hook never told
 * What the receives do at the close is the runner's rule (RDMANY_QUIET_CLOSE): under the quiet rule (1, the
 * provider's default) nothing completes before a send; under the engine's own (0) they are flushed at the close.
 * Both are accepted here. The sends must wait for receives: RDMANY_EAGER=0. These scenarios run only when named.
 */
enum { CL_SEND_AFTER, CL_SEND_WAITING, CL_SENT_NOT_TAKEN, CL_NO_SEND };

static void closes_policy_a(int how, enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	uint32_t fs = 0, fr = 0, want_s = 0;

	g_qp_type = type;
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send (status %d)", wc.status);
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	if (how == CL_SEND_WAITING) {
		if (policy_abort())
			policy_stop_expected();         /* the peer's close must stop this process */
		for (uint32_t i = 0; i < 4; i++)
			CHECK(post_send(&l, mr, buf, 500, 20 + i) == 0, "post_send");   /* no receive of the peer's left */
		want_s = 4;
	}
	if (how == CL_SENT_NOT_TAKEN) {
		oob_get("took-first", 10000);   /* the peer took the first message and polls no more */
		if (policy_abort())
			policy_stop_expected();         /* the peer's close, with this message never taken, must stop it */
		CHECK(post_send(&l, mr, buf, 500, 20) == 0, "post_send");       /* into the peer's second receive */
		CHECK(poll_one(&l, &wc, 300) == 0, "a reliable send completed with the peer not polling (status %d)",
		      wc.status);
		want_s = 1;
	}
	oob_put("stop-now", 1);
	oob_get("stopped", 10000);              /* the peer's queue pair is destroyed and its library closed */
	/* the close is seen meanwhile: the receives flushed or not (the rule), the sends that waited flushed, the
	 * message sent and never taken lost */
	for (uint64_t t0 = now_ms(); now_ms() - t0 < 1500 || fs < want_s;) {
		CHECK(now_ms() - t0 < 15000, "the sends under way were not completed (%u of %u back)", fs, want_s);
		if (poll_one(&l, &wc, 50) != 1)
			continue;
		CHECK(wc.status == (how == CL_SENT_NOT_TAKEN && wc.opcode == IBV_WC_SEND ? IBV_WC_RETRY_EXC_ERR :
				    IBV_WC_WR_FLUSH_ERR), "a peer that closed in order: wr_id %llu completed with status %d",
		      (unsigned long long)wc.wr_id, wc.status);
		if (wc.opcode == IBV_WC_SEND) {
			CHECK((how == CL_SEND_WAITING || how == CL_SENT_NOT_TAKEN) && wc.wr_id == 20 + fs,
			      "send %llu completed (none was under way, or out of order)", (unsigned long long)wc.wr_id);
			fs++;
		} else {
			fr++;
		}
	}
	if (how == CL_SEND_AFTER) {
		uint64_t t1 = now_ms();

		if (policy_abort())
			policy_stop_expected();         /* this send must stop the process */
		CHECK(post_send(&l, mr, buf, 500, 30) == 0, "post_send after the peer left");
		while (fs < 1 || fr < 3) {
			CHECK(now_ms() - t1 < 5000, "after a send toward a peer that left: %u send and %u receives back", fs, fr);
			if (poll_one(&l, &wc, 50) != 1)
				continue;
			CHECK(wc.status == IBV_WC_WR_FLUSH_ERR, "after a send toward a peer that left: wr_id %llu completed with "
			      "status %d", (unsigned long long)wc.wr_id, wc.status);
			if (wc.opcode == IBV_WC_SEND) {
				CHECK(wc.wr_id == 30, "send %llu", (unsigned long long)wc.wr_id);
				fs++;
			} else {
				fr++;
			}
		}
	}
	CHECK(how == CL_NO_SEND || !policy_abort(), "the policy abort did not stop the process at a send toward a peer "
	      "that closed in order");
	CHECK(fr == 0 || fr == 3, "%u of the 3 receives were flushed", fr);
	CHECK((how != CL_SEND_WAITING && how != CL_SENT_NOT_TAKEN) || fr == 3, "the receives were not flushed with the "
	      "sends under way (%u of 3)", fr);
	policy_told_check(how == CL_NO_SEND ? 0 : 1, 0);
	link_destroy(&l);                       /* the server's way, at its client's departure */
	ibv_dereg_mr(mr);
	host_close(&h);
	oob_put("a-done", 1);
}

/* The peer that leaves without taking a reliable message: two receives posted, the first message taken, then no
 * more polls (the second message lands in the second receive and is never taken), and it closes in order. */
static void closes_untaken_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0 && post_recv(&l, mr, buf + 4096, 4096, 2) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "first message");
	oob_put("took-first", 1);               /* out of the library's polls from here */
	oob_get("stop-now", 20000);
	nap_ms(20);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void closes_policy_b(int how, enum ibv_qp_type type)
{
	g_qp_type = type;
	if (how == CL_SENT_NOT_TAKEN)
		closes_untaken_b();
	else
		stops_b(0);                     /* closes in order after the first message */
	oob_put("stopped", 1);
	if (how != CL_NO_SEND && policy_abort()) {
		policy_wait_stopped(1, 20000);
		policy_failed_check(1, 0);
	} else {
		oob_get("a-done", 30000);       /* the other end went on to its end */
	}
}

/*
 * A peer that destroys its queue pair in order after traffic, while this end holds posted receives and a credit of
 * the peer's (one of its receives was still posted): the peer's process alive after that (QC_ALIVE) or ending
 * (QC_ENDS). This end polls nothing meanwhile (a rank asleep between two collectives), then:
 *   QC_SEND  posts a receive and a send, as JACCL does at its next collective. It must not hang: under the policy
 *            abort the send stops the process; under error, or with no policy, the send completes with a flush
 *            error and the three receives are flushed
 *   QC_RECV  posts a receive only, and waits (a rank in its next collective, or a server that posts its next
 *            receive). Under the engine's own rule the three receives are flushed at once and nobody is stopped.
 *            Under the quiet rule they are still waited on when the bound runs out (RDMANY_PEER_WAIT_MS, 400 here:
 *            verbs_front.c, quiet_within): under the policy abort the process stops, under error they are flushed
 * Under either rule for a peer's orderly close (RDMANY_QUIET_CLOSE). The credit must be a posted receive's:
 * RDMANY_EAGER=0. These scenarios run only when named.
 */
enum { QC_ALIVE = 0, QC_ENDS = 1, QC_SEND = 0, QC_RECV = 2 };

static void qp_closed_a(int how, enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	uint32_t fs = 0, fr = 0;
	int send = !(how & QC_RECV), stop = policy_abort() && (send || quiet_rule());

	g_qp_type = type;
	setenv("RDMANY_PEER_WAIT_MS", "400", 1);
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has two receives posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send (status %d)", wc.status);
	for (uint32_t i = 0; i < 2; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	oob_put("a-ready", 1);
	oob_get("b-closed", 10000);             /* its queue pair destroyed (and its process gone, QC_ENDS) */
	nap_ms(300);                            /* the close reaches this host; nothing is polled meanwhile */
	if (stop)
		policy_stop_expected();         /* the send below, or the receives' wait past the bound, must stop it */
	CHECK(post_recv(&l, mr, buf + 4096 * 3, 4096, 12) == 0, "post_recv after the peer's close");
	if (send)
		CHECK(post_send(&l, mr, buf, 500, 30) == 0, "post_send after the peer's close");
	for (uint64_t t0 = now_ms(); fs < (uint32_t)send || fr < 3;) {
		CHECK(now_ms() - t0 < 5000, "after the peer destroyed its queue pair: %u of %d send and %u of 3 receives came "
		      "back in 5 s (the queue pair waits for ever)", fs, send, fr);
		if (poll_one(&l, &wc, 50) != 1)
			continue;
		if (wc.opcode == IBV_WC_SEND) {
			CHECK(wc.wr_id == 30 && wc.status != IBV_WC_SUCCESS, "a send toward a peer that destroyed its queue pair: "
			      "wr_id %llu, status %d", (unsigned long long)wc.wr_id, wc.status);
			fs++;
		} else {
			CHECK(wc.status == IBV_WC_WR_FLUSH_ERR, "a receive after the peer's close: wr_id %llu, status %d",
			      (unsigned long long)wc.wr_id, wc.status);
			fr++;
		}
	}
	CHECK(!stop, "the policy abort did not stop the process at a send toward a peer that destroyed its queue pair, or "
	      "at its receives still waited on past the bound");
	if (send)
		policy_told_check(1, 0);
	else
		policy_told_check_min(quiet_rule() ? 1 : 0, 400);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);
	oob_put("a-done", 1);
}

static void qp_closed_b(int how, enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	g_qp_type = type;
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0 && post_recv(&l, mr, buf + 4096, 4096, 2) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "first message");
	oob_get("a-ready", 10000);
	link_destroy(&l);                       /* in order: the other end keeps the credit of the second receive */
	if (how & QC_ENDS) {
		ibv_dereg_mr(mr);
		host_close(&h);
		oob_put("b-closed", 1);
		return;                         /* and the process ends */
	}
	oob_put("b-closed", 1);
	if (policy_abort() && (!(how & QC_RECV) || quiet_rule())) {
		policy_wait_stopped(1, 20000);
		if (how & QC_RECV)
			policy_failed_check_min(1, 400);
		else
			policy_failed_check(1, 0);
	} else {
		oob_get("a-done", 30000);
	}
	ibv_dereg_mr(mr);
	host_close(&h);
}

/* A peer that sends two messages on eager credits (this end has no receive posted for them), then destroys its queue
 * pair in order. Receives posted here after its close must still take both messages, in order and whole (a receive
 * posted after a peer's close is posted, and what arrived is delivered before the close is taken), and the third one
 * must then be waited on in vain: flushed at once under the engine's own close rule; under the quiet rule, at the
 * bound (RDMANY_PEER_WAIT_MS, 400 here: verbs_front.c, quiet_within), where the policy abort stops the process. A first
 * message, into a receive posted before, makes this end offer its eager credits (sized as that receive). The
 * scenario sets RDMANY_EAGER=2. */
static void sc_eager_left_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	setenv("RDMANY_PEER_WAIT_MS", "400", 1);
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(4 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 10) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 10 && wc.byte_len == 300 &&
	      same(buf, 300, 0), "first message (status %d)", wc.status);
	CHECK(poll_one(&l, &wc, 200) == 0, "a completion with no receive posted (status %d)", wc.status);
	oob_put("a-took-first", 1);             /* its eager credits are out */
	oob_get("b-closed", 10000);             /* two more messages sent, then its queue pair destroyed */
	nap_ms(300);
	int stop = policy_abort() && quiet_rule();
	if (stop)
		policy_stop_expected();         /* the third receive's wait past the bound */
	for (uint32_t i = 1; i < 4; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * i, 4096, 10 + i) == 0, "post_recv %u after the peer's close", i);
	for (uint32_t i = 1; i < 4; i++) {
		CHECK(poll_one(&l, &wc, 5000) == 1, "receive %u after the peer's close never completed", i);
		CHECK(wc.opcode == IBV_WC_RECV && wc.wr_id == 10 + i, "receive %u: wr_id %llu", i, (unsigned long long)wc.wr_id);
		if (i < 3)
			CHECK(wc.status == IBV_WC_SUCCESS && wc.byte_len == 300 + i && same(buf + 4096 * i, 300 + i, i),
			      "message %u, sent before the peer's close: status %d, %u bytes", i, wc.status, wc.byte_len);
		else
			CHECK(wc.status == IBV_WC_WR_FLUSH_ERR, "the receive no message can fill: status %d", wc.status);
	}
	CHECK(!stop, "the policy abort did not stop the process at a receive still waited on past the bound");
	policy_told_check_min(quiet_rule() ? 1 : 0, 400);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);
	oob_put("a-done", 1);
}

static void sc_eager_left_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, 0);
	CHECK(link_connect(&l, 0) == 0, "connect");
	for (uint32_t i = 0; i < 3; i++) {
		if (i == 1)
			oob_get("a-took-first", 10000);
		fill(buf, 300 + i, i);
		CHECK(post_send(&l, mr, buf, 300 + i, i) == 0, "post_send %u", i);
		CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "send %u (status %d)", i, wc.status);
	}
	link_destroy(&l);
	oob_put("b-closed", 1);
	if (policy_abort() && quiet_rule()) {
		policy_wait_stopped(1, 20000);
		policy_failed_check_min(1, 400);
	} else {
		oob_get("a-done", 30000);
	}
	ibv_dereg_mr(mr);
	host_close(&h);
}

/*
 * The end of rdma-core's ibv_rc_pingpong, at the end that finishes second, in the order that would hurt it: its last
 * send (reliable) taken by the peer and its completion not polled yet, one receive of its posted before, the peer's
 * close arrived, and a batch of receives posted after that close (the ping-pong reposts when one receive is left,
 * which can fall on its last receive: -n 998). Then it polls two completions at a time, as the ping-pong does, until
 * its send completes, and any completion that is not a success ends it with status 1 (parse_single_wc). Nothing of
 * the close may reach it before that send's completion: no stop, no flush, under either policy. Under the quiet rule
 * (the scenario sets RDMANY_QUIET_CLOSE=1, the provider's default) and the provider's bound being shorter than here
 * (RDMANY_PEER_WAIT_MS=400). pingpong-end-reliable-no-repost: the same with no receive posted after the close (the
 * ping-pong's usual end, -n 1000). pingpong-end-unreliable: the repost order with unreliable queue pairs, as
 * ibv_uc_pingpong (its last send completes at the post). Under the policy abort none may stop: the ping-pong stops
 * polling at its last completion, long before the quiet rule's bound. */
static void pingpong_end_a(int repost, enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc[2];

	g_qp_type = type;
	setenv("RDMANY_PEER_WAIT_MS", "400", 1);
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf + 4096, 4096, 10) == 0, "post_recv");      /* the one left from before */
	CHECK(link_connect(&l, 0) == 0, "connect");
	for (uint64_t t0 = now_ms(); now_ms() - t0 < 200;)
		ibv_poll_cq(l.cq, 0, wc);       /* progress, no completion taken: the channel up, the peer's credit here */
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");                 /* the last send: the peer takes it */
	/* no poll from here: the peer's word that it took the message and its close arrive together, as they do while
	 * the ping-pong sleeps on its completion channel for the event of that completion */
	oob_get("b-closed", 10000);             /* taken, and then the peer's queue pair destroyed and its process gone */
	nap_ms(300);
	for (uint32_t i = 0; repost && i < 3; i++)      /* the repost, after the close */
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 2), 4096, 11 + i) == 0, "post_recv %u after the peer's close", i);
	for (uint64_t t0 = now_ms();;) {
		CHECK(now_ms() - t0 < 5000, "the last send's completion never came");
		int n = ibv_poll_cq(l.cq, 2, wc);
		CHECK(n >= 0, "poll");
		for (int k = 0; k < n; k++)
			CHECK(wc[k].status == IBV_WC_SUCCESS, "the ping-pong would end with status 1 here: wr_id %llu, status %d, "
			      "polled %s its last send's completion", (unsigned long long)wc[k].wr_id, wc[k].status,
			      k ? "with" : "before or with");
		if (n > 0 && wc[n - 1].opcode == IBV_WC_SEND)
			break;
	}
	policy_told_check(0, 0);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void sc_pingpong_end_a(void) { pingpong_end_a(1, IBV_QPT_RC); }
static void sc_pingpong_end_norepost_a(void) { pingpong_end_a(0, IBV_QPT_RC); }
static void sc_pingpong_end_uc_a(void) { pingpong_end_a(1, IBV_QPT_UC); }

static void pingpong_end_b(enum ibv_qp_type type)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	g_qp_type = type;
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "the last message");
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
	oob_put("b-closed", 1);                 /* and the process ends */
}

static void sc_pingpong_end_b(void) { pingpong_end_b(IBV_QPT_RC); }
static void sc_pingpong_end_uc_b(void) { pingpong_end_b(IBV_QPT_UC); }

/*
 * The macOS track's case b3: this end already waits on a receive (posted, and polled) when its peer closes in order,
 * 300 ms later, after a first message. Under the engine's own close rule the receive is flushed at once, and nobody is
 * stopped. Under the quiet rule it is still waited on when the bound runs out (RDMANY_PEER_WAIT_MS=400 here: verbs_front.c,
 * quiet_within): under the policy abort the process stops there, with the policy's lines; under error the receive is
 * flushed, the hook told once with how long it was waited on. A JACCL that takes a flushed receive for a completed one
 * would otherwise return its stale buffer without a word.
 */
static void sc_recv_waited_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	int quiet = quiet_rule(), stop = policy_abort() && quiet;

	setenv("RDMANY_PEER_WAIT_MS", "400", 1);
	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 10) == 0 && post_recv(&l, mr, buf + 4096, 4096, 11) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 10, "first message (status %d)",
	      wc.status);
	if (stop)
		policy_stop_expected();         /* the second receive's wait past the bound must stop the process */
	uint64_t t0 = now_ms();
	oob_put("a-waiting", 1);
	CHECK(poll_one(&l, &wc, 5000) == 1, "the receive waited on when the peer closed never completed");
	uint64_t took = now_ms() - t0;
	CHECK(wc.wr_id == 11 && wc.status == IBV_WC_WR_FLUSH_ERR, "the receive waited on: wr_id %llu, status %d",
	      (unsigned long long)wc.wr_id, wc.status);
	CHECK(!stop, "the policy abort did not stop the process at its receive still waited on past the bound (flushed after "
	      "%llu ms)", (unsigned long long)took);
	CHECK(took >= (quiet ? 600u : 250u), "the receive was flushed %llu ms after this end began to wait (the peer closed "
	      "at 300 ms%s)", (unsigned long long)took, quiet ? ", and the bound is 400 ms" : "");
	policy_told_check_min(quiet ? 1 : 0, 400);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);
	oob_put("a-done", 1);
}

static void sc_recv_waited_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, 0);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send (status %d)", wc.status);
	oob_get("a-waiting", 10000);
	nap_ms(300);
	link_destroy(&l);                       /* in order, 300 ms into the other end's wait */
	ibv_dereg_mr(mr);
	host_close(&h);
	if (policy_abort() && quiet_rule()) {
		policy_wait_stopped(1, 20000);
		policy_failed_check_min(1, 400);
	} else {
		oob_get("a-done", 30000);
	}
}

static void sc_qpc_send_a(void) { qp_closed_a(QC_ALIVE | QC_SEND, IBV_QPT_UC); }
static void sc_qpc_send_b(void) { qp_closed_b(QC_ALIVE | QC_SEND, IBV_QPT_UC); }
static void sc_qpc_ends_send_a(void) { qp_closed_a(QC_ENDS | QC_SEND, IBV_QPT_UC); }
static void sc_qpc_ends_send_b(void) { qp_closed_b(QC_ENDS | QC_SEND, IBV_QPT_UC); }
static void sc_qpc_send_rc_a(void) { qp_closed_a(QC_ALIVE | QC_SEND, IBV_QPT_RC); }
static void sc_qpc_send_rc_b(void) { qp_closed_b(QC_ALIVE | QC_SEND, IBV_QPT_RC); }
static void sc_qpc_recv_a(void) { qp_closed_a(QC_ALIVE | QC_RECV, IBV_QPT_UC); }
static void sc_qpc_recv_b(void) { qp_closed_b(QC_ALIVE | QC_RECV, IBV_QPT_UC); }
static void sc_qpc_ends_recv_a(void) { qp_closed_a(QC_ENDS | QC_RECV, IBV_QPT_UC); }
static void sc_qpc_ends_recv_b(void) { qp_closed_b(QC_ENDS | QC_RECV, IBV_QPT_UC); }

static void sc_closes_send_after_a(void) { closes_policy_a(CL_SEND_AFTER, IBV_QPT_UC); }
static void sc_closes_send_after_b(void) { closes_policy_b(CL_SEND_AFTER, IBV_QPT_UC); }
static void sc_closes_send_after_rc_a(void) { closes_policy_a(CL_SEND_AFTER, IBV_QPT_RC); }
static void sc_closes_send_after_rc_b(void) { closes_policy_b(CL_SEND_AFTER, IBV_QPT_RC); }
static void sc_closes_send_waiting_a(void) { closes_policy_a(CL_SEND_WAITING, IBV_QPT_UC); }
static void sc_closes_send_waiting_b(void) { closes_policy_b(CL_SEND_WAITING, IBV_QPT_UC); }
static void sc_closes_untaken_a(void) { closes_policy_a(CL_SENT_NOT_TAKEN, IBV_QPT_RC); }
static void sc_closes_untaken_b(void) { closes_policy_b(CL_SENT_NOT_TAKEN, IBV_QPT_RC); }
static void sc_closes_no_send_a(void) { closes_policy_a(CL_NO_SEND, IBV_QPT_UC); }
static void sc_closes_no_send_b(void) { closes_policy_b(CL_NO_SEND, IBV_QPT_UC); }

static void sc_closes_a(void) { stops_a(RS_NONE); }
static void sc_closes_b(void) { stops_b(0); }
static void sc_killed_a(void) { stops_a(RS_NONE); }
static void sc_killed_b(void) { stops_b(1); }
static void sc_restart_a(void) { stops_a(RS_RESTART); }
static void sc_restart_b(void) { stops_b(1); }
static void sc_restart_late_a(void) { stops_a(RS_LATE); }
static void sc_reconnect_first_a(void) { stops_a(RS_RECONNECT_FIRST); }

/* The new process on port 2. Without the bring-up at open (RDMANY_TEST_NO_OPEN_BRINGUP), the survivor
 * cannot learn of the restart from this process's header before it binds a queue pair: as on a cable when the
 * answer to its hello comes after the open has looked (ISS-067). */
static void restart_c(int how)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	char key[64];
	oob_get("stop-now", 20000);
	if (how == RS_RECONNECT_FIRST)
		oob_get("flushed", 20000);  /* the survivor learnt of the loss with nobody on this port */
	else
		nap_ms(300);                /* after the first process of this port died */
	if (how != RS_RESTART)
		setenv("RDMANY_TEST_NO_OPEN_BRINGUP", "1", 1);
	host_open(&h);
	if (how == RS_LATE)
		oob_get("flushed", 20000);  /* out of the library until the survivor has all its requests back */
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(8192);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8192, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	if (how == RS_RECONNECT_FIRST) {
		/* the survivor needs this queue pair's number for its own ready-to-receive; this one binds only
		 * once the survivor's is ready to send */
		key2(key, sizeof(key), "qpn", g_port, l.peer, 1);
		oob_put(key, l.qp->qp_num);
		oob_get("survivor-rts", 20000);
	}
	CHECK(link_connect(&l, 1) == 0, "connect");
	for (uint32_t i = 0; i < 200; i++) {
		CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV, "ping %u", i);
		CHECK(wc.byte_len == 777 && same(buf, 777, i), "ping %u payload", i);
		CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
		fill(buf + 4096, 777, i + 1000);
		CHECK(post_send(&l, mr, buf + 4096, 777, i) == 0, "post_send");
		CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND, "pong %u", i);
	}
	oob_get("restart-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_restart_c(void) { restart_c(RS_RESTART); }
static void sc_restart_late_c(void) { restart_c(RS_LATE); }
static void sc_reconnect_first_c(void) { restart_c(RS_RECONNECT_FIRST); }

/* ---- a peer lost in silence ------------------------------------------------------------------ */

/*
 * Links that cannot tell that the process at the other end is gone: the kernel's lanes (tb_link_linux.c over the
 * rdmany_tb module), a Mac's cable, and the emulation of the first made as mute (RDMANY_TB_EMU_PEER_GONE=0).
 * There a survivor learns of a lost peer only from the keep-alive's silence: keep-alive on the cable at both ends
 * (RDMANY_LINK_KEEPALIVE_DIRECT=1, which the provider asks for on every link) and its time-out
 * (RDMANY_LINK_KEEPALIVE_TIMEOUT_MS; 5000 if unset, the provider's). These scenarios run only when named.
 *
 * RDMANY_TEST_ON_LINK_LOSS=abort or error: what the provider's RDMANY_ON_LINK_LOSS does when the engine says that a
 * link is lost (provider.c, rdmany_link_lost). abort: the process stops there (here it first writes the time into
 * the fabric directory, "link-lost-<port>", then ends); error, or unset: it goes on, its queue pairs failed. The
 * hook is the engine's. Inside the provider's wrapper of the scenarios (tests/rdmany/verbs/scenarios.c, which
 * renames this file's main) nothing refers to it: the provider installs its own policy, RDMANY_ON_LINK_LOSS, and
 * the library a program links there need not export the engine's hook (the Mac's does not).
 *
 * The same setting stands for the provider's policy when a queue pair fails for its peer's sake while its link is
 * not lost (verbs_front.c, rdmany_qp_failed_hook; provider.c, rdmany_qp_failed): its peer never came, or a send of it was
 * still to leave when its peer closed in order (closes_policy_a). abort: the process
 * stops there (it writes "qp-failed-<port>", the wait it was told plus one, then ends with POLICY_EXIT, the status
 * the provider gives where a system exits rather than abort()); error: the hook notes the call and returns, as the
 * provider's does; unset: no hook, the engine alone. A scenario's process that its policy must stop says so before
 * (policy_stop_expected): the runner then takes the policy's way of ending, SIGABRT (the provider's abort() on
 * Linux) or POLICY_EXIT, for that process's success, and any other end for a failure, so that the same scenarios
 * run through the provider (RDMANY_ON_LINK_LOSS=abort with RDMANY_TEST_ON_LINK_LOSS=abort).
 */
#define POLICY_EXIT 74                  /* the provider's RDMANY_EXIT_LINK_LOST (rdmany_sys.h) */

static int policy_abort(void)
{
	const char *v = getenv("RDMANY_TEST_ON_LINK_LOSS");
	return v && !strcmp(v, "abort");
}

/* This process is about to do what its policy must stop it for: "stop-expected-<pid>" for the runner, and
 * "stop-armed-<port>" (its pid) for its peer. */
static void policy_stop_expected(void)
{
	char key[64];

	snprintf(key, sizeof(key), "stop-expected-%d", (int)getpid());
	oob_put(key, 1);
	snprintf(key, sizeof(key), "stop-armed-%u", g_port);
	oob_put(key, (uint32_t)getpid());
}

/* The peer's side: once the process of `port` has said that its policy must stop it, wait until it is gone (the
 * runner reaps it at once), so that nothing of this end changes what that process meets before it stops. */
static void policy_wait_stopped(uint32_t port, int timeout_ms)
{
	char key[64];
	uint64_t end = now_ms() + (uint64_t)timeout_ms;

	snprintf(key, sizeof(key), "stop-armed-%u", port);
	pid_t pid = (pid_t)oob_get(key, timeout_ms);
	while (kill(pid, 0) == 0) {
		CHECK(now_ms() < end, "the process of port %u said its policy would stop it, and it was still there after "
		      "%d ms", port, timeout_ms);
		nap_ms(5);
	}
}

#ifndef main
extern void (*rdmany_link_lost_hook)(const char *spec, const char *why);
extern void (*rdmany_qp_failed_hook)(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why);

static int policy_error(void)
{
	const char *v = getenv("RDMANY_TEST_ON_LINK_LOSS");
	return v && !strcmp(v, "error");
}

static void policy_stop(const char *spec, const char *why)
{
	char key[64];

	fprintf(stderr, "  [port %u] the link %s is lost: %s; the process stops here (RDMANY_TEST_ON_LINK_LOSS=abort)\n",
		g_port, spec, why);
	snprintf(key, sizeof(key), "link-lost-%u", g_port);
	oob_put(key, (uint32_t)now_ms());
	_exit(0);                               /* no exit handlers: the engine's locks may be held here */
}

static void policy_qp_stop(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why)
{
	char key[64];

	fprintf(stderr, "  [port %u] queue pair %u, toward queue pair %u: %s (%u ms); the process stops here "
		"(RDMANY_TEST_ON_LINK_LOSS=abort)\n", g_port, qp_num, peer_qpn, why, waited_ms);
	snprintf(key, sizeof(key), "qp-failed-%u", g_port);
	oob_put(key, waited_ms + 1);
	_exit(POLICY_EXIT);                     /* no exit handlers: the engine's locks are held here */
}

static unsigned int g_qp_told, g_qp_told_ms;
static char g_qp_told_why[256];         /* the words of the last call (a scenario on one thread reads them) */

static void policy_qp_note(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why)
{
	(void)qp_num;
	(void)peer_qpn;
	snprintf(g_qp_told_why, sizeof(g_qp_told_why), "%s", why ? why : "");
	__atomic_add_fetch(&g_qp_told, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&g_qp_told_ms, waited_ms, __ATOMIC_RELAXED);
}

static void policy_install(void)
{
	if (policy_abort()) {
		rdmany_link_lost_hook = policy_stop;
		rdmany_qp_failed_hook = policy_qp_stop;
	} else if (policy_error()) {
		rdmany_qp_failed_hook = policy_qp_note;
	}
}

/* Under the policy error: the hook was told `calls` times, the last with that wait. Unset: never (no hook). */
static void policy_told_check(unsigned int calls, unsigned int waited_ms)
{
	unsigned int n = __atomic_load_n(&g_qp_told, __ATOMIC_RELAXED), ms = __atomic_load_n(&g_qp_told_ms, __ATOMIC_RELAXED);

	if (!policy_error()) {
		CHECK(n == 0, "the hook of a failed queue pair was called %u times with no policy installed", n);
		return;
	}
	CHECK(n == calls, "the hook of a failed queue pair was told %u times, not %u", n, calls);
	CHECK(!calls || ms == waited_ms, "the hook of a failed queue pair was told a wait of %u ms, not %u", ms, waited_ms);
}

/* Under the policy abort: the process of `port` was stopped by its hook, which was told that wait. */
static void policy_failed_check(uint32_t port, unsigned int waited_ms)
{
	char key[64];

	snprintf(key, sizeof(key), "qp-failed-%u", port);
	uint32_t v = oob_get(key, 1000);
	CHECK(v == waited_ms + 1, "the process of port %u was stopped with a wait of %u ms, not %u", port, v - 1, waited_ms);
}

static void policy_told_check_min(unsigned int calls, unsigned int min_ms)
{
	unsigned int n = __atomic_load_n(&g_qp_told, __ATOMIC_RELAXED), ms = __atomic_load_n(&g_qp_told_ms, __ATOMIC_RELAXED);

	if (!policy_error()) {
		CHECK(n == 0, "the hook of a failed queue pair was called %u times with no policy installed", n);
		return;
	}
	CHECK(n == calls, "the hook of a failed queue pair was told %u times, not %u", n, calls);
	CHECK(!calls || ms >= min_ms, "the hook of a failed queue pair was told a wait of %u ms, under %u", ms, min_ms);
}

static void policy_failed_check_min(uint32_t port, unsigned int min_ms)
{
	char key[64];

	snprintf(key, sizeof(key), "qp-failed-%u", port);
	uint32_t v = oob_get(key, 1000);
	CHECK(v >= min_ms + 1, "the process of port %u was stopped with a wait of %u ms, under %u", port, v - 1, min_ms);
}

/* The most frames one link of this process held unsent toward a peer it was not established with, or at a
 * keep-alive look, since the last call (the engine's statistics, rdmany/glue.h); -1 where they cannot be read. */
#include "rdmany/glue.h"
static long pending_max_since(void)
{
	struct rdmany_helper_stats st;
	rdmany_debug_helper_stats(&st, 1);
	return (long)st.tx_pending_max;
}
#else
/* Through the provider: its own policy (RDMANY_ON_LINK_LOSS), which says what it does on stderr and ends the
 * process the system's way; the runner sees that end. */
static void policy_install(void)
{
}

static void policy_told_check(unsigned int calls, unsigned int waited_ms)
{
	(void)calls;
	(void)waited_ms;
}

static void policy_failed_check(uint32_t port, unsigned int waited_ms)
{
	(void)port;
	(void)waited_ms;
}

static void policy_told_check_min(unsigned int calls, unsigned int min_ms)
{
	(void)calls;
	(void)min_ms;
}

static void policy_failed_check_min(uint32_t port, unsigned int min_ms)
{
	(void)port;
	(void)min_ms;
}

static long pending_max_since(void)
{
	return -1;
}
#endif

static long silent_timeout_ms(void)
{
	const char *v = getenv("RDMANY_LINK_KEEPALIVE_TIMEOUT_MS");
	long ms = v && *v ? strtol(v, NULL, 0) : 5000;
	CHECK(ms > 0, "RDMANY_LINK_KEEPALIVE_TIMEOUT_MS=%s", v ? v : "");
	return ms;
}

static int oob_exists(const char *key)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/oob-%s", g_dir, key);
	return access(path, F_OK) == 0;
}

/* Wait for this end's requests on l to come back flushed: `sends` sends numbered from 20, then `recvs` receives,
 * in any mix. Returns how long it took from t0, in ms. */
static uint64_t silent_flushed(struct link *l, uint32_t sends, uint32_t recvs, uint64_t t0, long tmo)
{
	struct ibv_wc wc;
	uint32_t fs = 0, fr = 0;

	while (fs < sends || fr < recvs) {
		CHECK(poll_one(l, &wc, (int)tmo + 15000) == 1, "pending requests were not flushed (%u sends, %u receives; is "
		      "keep-alive on at both ends? RDMANY_LINK_KEEPALIVE_DIRECT=1)", fs, fr);
		CHECK(wc.status == IBV_WC_WR_FLUSH_ERR, "status %d for wr_id %llu", wc.status, (unsigned long long)wc.wr_id);
		if (wc.opcode == IBV_WC_SEND) {
			CHECK(wc.wr_id == 20 + fs, "flushed send out of order");
			fs++;
		} else {
			fr++;
		}
	}
	CHECK(l->qp->state == IBV_QPS_ERR, "the queue pair must be in the error state");
	return now_ms() - t0;
}

/* The survivor. Its peer is killed with sends and receives under way; the peer's next process says nothing until
 * the survivor has its requests back (as through the provider, whose new process sends no frame before its queue
 * pair is bound, and binds only with the survivor's new queue pair number). So only the survivor's own link can
 * tell it, from the keep-alive's silence. Under the policy error the survivor must then serve that next process on
 * the same context (the gap this closes: at the time-out the engine gave the link up for good, and the next
 * queue pair on the context never came up). Under abort it must stop at that moment. */
static void sc_silent_a(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms();

	policy_install();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	for (uint32_t i = 0; i < 4; i++)
		CHECK(post_send(&l, mr, buf, 500, 20 + i) == 0, "post_send");
	uint64_t t0 = now_ms();
	oob_put("stop-now", 1);
	uint64_t took = silent_flushed(&l, 4, 3, t0, tmo);
	CHECK(!policy_abort(), "the policy abort did not stop the process at the loss (its requests came back after %llu ms)",
	      (unsigned long long)took);
	CHECK(took >= (uint64_t)tmo / 2, "the requests came back %llu ms after the peer died, well before the keep-alive's "
	      "time-out (%ld ms): this link can tell that its peer's process is gone, and the scenario is for links that "
	      "cannot", (unsigned long long)took, tmo);
	link_destroy(&l);
	oob_put("flushed", 1);
	/* the peer's next process, served on the same context */
	link_create(&l2, &h, 2, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect to the peer's next process, on the same context");
	for (uint32_t i = 0; i < 200; i++) {
		fill(buf, 777, i);
		CHECK(post_send(&l2, mr, buf, 777, i) == 0, "post_send");
		int got_send = 0, got_recv = 0;
		while (!got_send || !got_recv) {
			CHECK(poll_one(&l2, &wc, 15000) == 1, "ping %u to the peer's next process", i);
			CHECK(wc.status == IBV_WC_SUCCESS, "status %d", wc.status);
			if (wc.opcode == IBV_WC_SEND) {
				got_send = 1;
			} else {
				got_recv = 1;
				CHECK(wc.byte_len == 777 && same(buf + 4096, 777, i + 1000), "pong %u", i);
				CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
			}
		}
	}
	oob_put("restart-done", 1);
	link_destroy(&l2);
	ibv_dereg_mr(mr);
	host_close(&h);
}

/* The peer's next process: silent (nothing opened) until the survivor has flushed, or has been stopped. */
static void sc_silent_c(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms();

	oob_get("stop-now", 20000);
	uint64_t t0 = now_ms();
	while (!oob_exists("flushed")) {
		if (oob_exists("link-lost-1")) {
			uint32_t took = oob_get("link-lost-1", 1000) - (uint32_t)t0;
			CHECK(policy_abort(), "the survivor stopped on the loss under the policy error");
			CHECK(took >= (uint32_t)tmo / 2, "the survivor stopped %u ms after its peer died, well before the "
			      "keep-alive's time-out (%ld ms)", took, tmo);
			return;
		}
		CHECK(now_ms() < t0 + (uint64_t)tmo + 20000, "the survivor neither flushed nor stopped");
		nap_ms(5);
	}
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(8192);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8192, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 1) == 0, "connect");
	for (uint32_t i = 0; i < 200; i++) {
		CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV, "ping %u", i);
		CHECK(wc.byte_len == 777 && same(buf, 777, i), "ping %u payload", i);
		CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
		fill(buf + 4096, 777, i + 1000);
		CHECK(post_send(&l, mr, buf + 4096, 777, i) == 0, "post_send");
		CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND, "pong %u", i);
	}
	oob_get("restart-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* Frames left waiting toward a peer that takes none: one hello at a time at most. Toward a peer that is not there
 * (nothing takes this end's frames: the emulated lane of a port nobody opened), then toward one that was killed (no
 * word of it on a mute link: RDMANY_TB_EMU_PEER_GONE=0), the link must never hold more than one frame of this end
 * unsent. Frames left pending when its peer departs are what wedges an AMD router (the stock driver tears its path
 * down over them); a hello every 20 ms filled the link's 16 slots for single frames. Needs a link that reports its
 * transmit side (tx_state: the Linux link and its emulation, and a stripe of them, whose single frames go on every
 * lane: one per lane at most there). */
static long mute_lanes(void)
{
	const char *be = getenv("RDMANY_TEST_BACKEND"), *v = getenv("RDMANY_LANES");
	long n = 1;

	if (!be || strcmp(be, "sim-lanes"))
		return 1;
	if (!v || !*v)
		v = "10,11";                    /* the stripe's own default */
	for (; *v; v++)
		n += *v == ',';
	return n;
}

static void sc_mute_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms(), most, lanes = mute_lanes();

	host_open(&h);
	nap_ms(1500);                           /* nobody on port 2: the hellos go nowhere */
	most = pending_max_since();
	if (most < 0) {
		printf("  (peer-mute-pending: the engine's statistics cannot be read in this build: nothing checked)\n");
		host_close(&h);
		return;
	}
	/* The stripe of link_stripe.c since its rewrite for lanes sends nothing on a lane before the peer says it
	 * holds it: toward a peer that is not there, single frames go on the home lane alone. Its legacy form
	 * (RDMANY_LANES_LEGACY=1) still sends them on every lane. */
	const char *legacy = getenv("RDMANY_LANES_LEGACY");
	long absent = legacy && atoi(legacy) ? lanes : 1;

	CHECK(most == absent, "toward a peer that is not there, %ld frames of this end waited in the link over %ld lane(s), "
	      "%ld wanted (one hello per lane that may carry one, and 0 means the link does not report its transmit side)",
	      most, lanes, absent);
	oob_put("a-alone", 1);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf + 4096, 4096, 10) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	nap_ms(50);
	pending_max_since();                    /* from here: the peer killed, the silence, then no peer */
	uint64_t t0 = now_ms();
	oob_put("stop-now", 1);
	silent_flushed(&l, 0, 1, t0, tmo);
	nap_ms(1500);
	most = pending_max_since();
	CHECK(most <= lanes, "toward a peer that was killed, %ld frames of this end waited in the link over %ld lane(s) (one "
	      "per lane at most is wanted)", most, lanes);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void sc_mute_b(void)
{
	oob_get("a-alone", 20000);
	stops_b(1);
}

/* ---- a position that may not send first --------------------------------------------------- */

/*
 * Port 1 is an end whose position may not send a lane's first frame: an AMD host router's, by the rdmany_tb module's
 * default, here the emulated link's RDMANY_TB_EMU_SEND_FIRST=0 (the emulated module then also refuses its frames until
 * it has heard one, as the module's rule R1 does). Port 2 may send first (a Mac, an Intel host). A kept lane stays
 * heard from one peer process to the next (here: the one context of port 1), so the module lets such an end send
 * toward a peer that is gone; what it leaves waiting in the link when it then closes is what the kernel parks its lane
 * with, and over frames pending an AMD router's next adoption cannot restart its transmit ring (a 5.1 s stall on the
 * bench: the Linux device note, 31.17). So after the peer's goodbye, or once it is taken for lost, such an end sends
 * nothing until it hears a hello (backend_link.c, tb_rx). An idle of 1.5 s is well over the 320 ms in which a hello every
 * 20 ms filled the Linux link's 16 slots for single frames. The frames are counted by the link (tx_state: the emulated
 * Linux link, plain or striped; tests/phy/thunderbolt/linux/run.sh names these scenarios, with keep-alive on and no word of the
 * peer's process, as on the kernel's lanes); where the engine's statistics cannot be read (the provider's wrapper),
 * the scenarios run without those checks.
 */
static void quiet_end(void)
{
	setenv("RDMANY_TB_EMU_SEND_FIRST", "0", 1);
}

/* n round trips led by this end: a ping of 777 bytes numbered i, a pong numbered i + 1000 into buf + 4096 */
static void quiet_lead(struct link *l, struct ibv_mr *mr, uint8_t *buf, uint32_t n, const char *what)
{
	struct ibv_wc wc;

	for (uint32_t i = 0; i < n; i++) {
		fill(buf, 777, i);
		CHECK(post_send(l, mr, buf, 777, i) == 0, "post_send");
		int got_send = 0, got_recv = 0;
		while (!got_send || !got_recv) {
			CHECK(poll_one(l, &wc, 15000) == 1, "ping %u %s", i, what);
			CHECK(wc.status == IBV_WC_SUCCESS, "status %d", wc.status);
			if (wc.opcode == IBV_WC_SEND) {
				got_send = 1;
			} else {
				got_recv = 1;
				CHECK(wc.byte_len == 777 && same(buf + 4096, 777, i + 1000), "pong %u", i);
				CHECK(post_recv(l, mr, buf + 4096, 4096, 5) == 0, "post_recv");
			}
		}
	}
}

/* the other side of quiet_lead: a receive is posted at buf before */
static void quiet_follow(struct link *l, struct ibv_mr *mr, uint8_t *buf, uint32_t n)
{
	struct ibv_wc wc;

	for (uint32_t i = 0; i < n; i++) {
		CHECK(poll_one(l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV, "ping %u", i);
		CHECK(wc.byte_len == 777 && same(buf, 777, i), "ping %u payload", i);
		CHECK(post_recv(l, mr, buf, 4096, 1) == 0, "post_recv");
		fill(buf + 4096, 777, i + 1000);
		CHECK(post_send(l, mr, buf + 4096, 777, i) == 0, "post_send");
		CHECK(poll_one(l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND, "pong %u", i);
	}
}

/* The frames of this end the link held unsent over an idle of ms after the peer left, and at the close that follows
 * (*at_close; the backend reads the link there when no peer is established). -1 for both where the engine's
 * statistics cannot be read. The link l is destroyed and the host closed here. */
static long quiet_idle_close(struct host *h, struct link *l, struct ibv_mr *mr, long ms, long *at_close)
{
	long most;

	pending_max_since();                    /* from here */
	nap_ms(ms);
	most = pending_max_since();
	if (l)
		link_destroy(l);
	ibv_dereg_mr(mr);
	pending_max_since();
	host_close(h);
	*at_close = pending_max_since();
	if (most < 0 || *at_close < 0) {
		printf("  (the engine's statistics cannot be read in this build: the frames left are not checked)\n");
		*at_close = -1;
		return -1;
	}
	return most;
}

/* The peer closes in order (its goodbye), then this end idles and closes. A position that may not send first leaves
 * nothing in the link; one that may (send_first) is as it was: one hello toward the absent peer, at a time (one per lane
 * that carries it, over a stripe), left at close. */
static void quiet_bye_a(int send_first)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	long lanes = mute_lanes(), most, at_close;

	if (!send_first)
		quiet_end();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");     /* the peer has one receive posted */
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	oob_put("stop-now", 1);
	oob_get("stopped", 10000);              /* the peer has closed in order: its goodbye is here or on its way */
	most = quiet_idle_close(&h, &l, mr, 1500, &at_close);
	free(buf);
	if (most < 0)
		return;
	if (send_first)
		CHECK(most >= 1 && most <= lanes && at_close >= 1 && at_close <= lanes, "an end that may send first, after its "
		      "peer's goodbye: %ld frames waited in the link over the idle and %ld at close, over %ld lane(s); one hello "
		      "per lane that carries it was wanted, as before", most, at_close, lanes);
	else
		CHECK(most == 0 && at_close == 0, "an end that may not send first, after its peer's goodbye: %ld frames of it "
		      "waited in the link over the idle and %ld at close; none was wanted (no hello toward a peer that has "
		      "left)", most, at_close);
}

static void sc_quiet_bye_a(void) { quiet_bye_a(0); }
static void sc_quiet_bye_sf_a(void) { quiet_bye_a(1); }

static void sc_quiet_bye_b(void)
{
	stops_b(0);
	oob_put("stopped", 1);
}

/* The peer is killed (no goodbye; no word of its process on a mute link): this end takes it for lost after the
 * keep-alive's silence and then adds nothing to the link. What it may still hold is the keep-alive's own frame, sent
 * before the loss was known (one per lane at most, by the rule of one at a time): no rule can take that back, and the
 * peer's next process takes it when it opens its end. That process says hello and is served on the same context; it
 * then closes in order, and this end leaves nothing in the link at its own close. */
static void sc_quiet_kill_a(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms(), lanes = mute_lanes(), most, at_close;

	quiet_end();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf + 4096, 4096, 10) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	uint64_t t0 = now_ms();
	oob_put("stop-now", 1);
	silent_flushed(&l, 0, 1, t0, tmo);
	link_destroy(&l);
	pending_max_since();                    /* from the silence on */
	nap_ms(1500);
	most = pending_max_since();
	CHECK(most <= lanes, "after the peer was taken for lost, %ld frames of this end waited in the link over %ld lane(s): "
	      "more than the keep-alive's own frame sent before the loss was known", most, lanes);
	oob_put("flushed", 1);
	/* the peer's next process says hello: this end answers, on the same context */
	link_create(&l2, &h, 2, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect to the peer's next process, on the same context");
	quiet_lead(&l2, mr, buf, 50, "to the peer's next process");
	oob_put("restart-done", 1);
	oob_get("c-closed", 20000);             /* and it has closed in order */
	most = quiet_idle_close(&h, &l2, mr, 1500, &at_close);
	free(buf);
	if (most < 0)
		return;
	CHECK(most == 0 && at_close == 0, "an end that may not send first, after its second peer's goodbye: %ld frames of it "
	      "waited in the link over the idle and %ld at close; none was wanted", most, at_close);
}

static void sc_quiet_kill_c(void)
{
	struct host h;
	struct link l;

	oob_get("flushed", (int)silent_timeout_ms() + 30000);
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(8192);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8192, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 1) == 0, "connect");
	quiet_follow(&l, mr, buf, 50);
	oob_get("restart-done", 20000);
	link_destroy(&l);
	ibv_dereg_mr(mr);
	host_close(&h);                         /* its goodbye */
	oob_put("c-closed", 1);
}

/* The peer lives and falls silent while its host interface still takes frames: its process stops calling the library
 * and has no helper thread (a process that hangs, or whose own frames do not leave its host), its receive ring shallow.
 * This end takes it for lost after the keep-alive's time-out; a hello of this end every 20 ms would then fill the
 * peer's ring and leave one waiting in the link. A position that may not send first sends none: nothing waits. When
 * the peer goes on, its own keep-alive takes this end for lost, it says hello (it may send first), and both serve new
 * queue pairs on their contexts. */
static void sc_quiet_silence_a(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms(), most;

	quiet_end();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(2 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf + 4096, 4096, 10) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	oob_get("b-silent", 20000);
	uint64_t t0 = now_ms();
	silent_flushed(&l, 0, 1, t0, tmo);
	link_destroy(&l);
	pending_max_since();                    /* from the silence on */
	nap_ms(2500);
	most = pending_max_since();
	CHECK(most <= 0, "an end that may not send first, its silent peer taken for lost: %ld frames of it waited in the link "
	      "(its hellos filled the peer's receive ring); none was wanted", most);
	oob_put("a-quiet-done", 1);
	link_create(&l2, &h, 2, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect again to the peer that was silent, on the same context");
	quiet_lead(&l2, mr, buf, 50, "after the peer went on");
	oob_put("silence-done", 1);
	link_destroy(&l2);
	ibv_dereg_mr(mr);
	host_close(&h);
	free(buf);
}

static void sc_quiet_silence_b(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms();

	setenv("RDMANY_TB_HELPER_US", "0", 1);         /* nothing of the library runs while this process does not call */
	setenv("RDMANY_TB_RX_DEPTH", "48", 1);         /* the shallowest receive ring the link takes */
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(8192);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8192, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t i = 0; i < 2; i++)
		CHECK(post_recv(&l, mr, buf, 4096, 1 + i) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "first message");
	oob_put("b-silent", 1);
	oob_get("a-quiet-done", (int)tmo + 30000);      /* out of the library all along */
	CHECK(poll_one(&l, &wc, (int)tmo + 30000) == 1 && wc.status == IBV_WC_WR_FLUSH_ERR && wc.opcode == IBV_WC_RECV,
	      "the receive after the silence: status %d", wc.status);
	CHECK(l.qp->state == IBV_QPS_ERR, "the queue pair must be in the error state");
	link_destroy(&l);
	link_create(&l2, &h, 1, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect again after the silence, on the same context");
	quiet_follow(&l2, mr, buf, 50);
	oob_get("silence-done", 20000);
	link_destroy(&l2);
	ibv_dereg_mr(mr);
	host_close(&h);
}

/* A raw store is application data: a store whose last raw frame is exactly as long as a hello and reads as one, of
 * a session that is not the peer's, must arrive as data and leave the link alone. (The cable backend takes a hello
 * of a new session in place of a raw frame only when its length is not the one the raw frame must have.) Raw
 * operations copied at both ends (RDMANY_LINK_ZC=4, set by the scenario): any cable link. */
#define LOOKALIKE_LEN (8u * 4096u + (uint32_t)RDMANY_WIRE_HELLO_LEN)
#define LOOKALIKES 4u

static void lookalike_fill(uint8_t *buf, uint32_t i)
{
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_HELLO, .len = (uint32_t)RDMANY_WIRE_HELLO_LEN, .stag = 0x5EE5C0DEu + i };
	struct rdmany_wire_hello m = { .session = 0x5EE5C0DE00000001ull + i, .port = 99, .rx_window = 200 };

	fill(buf, LOOKALIKE_LEN, i);
	memcpy(buf + LOOKALIKE_LEN - RDMANY_WIRE_HELLO_LEN, &h, sizeof(h));
	memcpy(buf + LOOKALIKE_LEN - RDMANY_WIRE_HELLO_LEN + sizeof(h), &m, sizeof(m));
}

static void sc_lookalike_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	size_t len = (LOOKALIKE_LEN + 4095u) & ~4095u;

	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(len);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, len, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	for (uint32_t i = 0; i < LOOKALIKES; i++) {
		lookalike_fill(buf, i);
		CHECK(post_send(&l, mr, buf, LOOKALIKE_LEN, i) == 0, "post_send");
		CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == i,
		      "send %u of a store that ends in a hello's look-alike: status %d", i, wc.status);
	}
	oob_get("lookalike-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void sc_lookalike_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	size_t slot = 64 * 1024;

	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(slot * (LOOKALIKES + 1)), *want = buf + slot * LOOKALIKES;
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, slot * (LOOKALIKES + 1), IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t i = 0; i < LOOKALIKES; i++)
		CHECK(post_recv(&l, mr, buf + slot * i, (uint32_t)slot, i) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	for (uint32_t i = 0; i < LOOKALIKES; i++) {
		CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == i,
		      "receive %u of a store that ends in a hello's look-alike: status %d", i, wc.status);
		lookalike_fill(want, i);
		CHECK(wc.byte_len == LOOKALIKE_LEN && !memcmp(buf + slot * i, want, LOOKALIKE_LEN),
		      "the payload of message %u (%u bytes) is not what was sent", i, wc.byte_len);
	}
	CHECK(l.qp->state == IBV_QPS_RTS, "the queue pair left ready-to-send (state %d)", l.qp->state);
	oob_put("lookalike-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/* A peer that is not gone but silent for longer than the time-out: its process stopped as a whole (a stop signal,
 * a debugger), as an AMD transmit ring that stalls silences a live host. The survivor takes it for lost at the
 * time-out; when the stopped process goes on, it learns that from the survivor's link (a new session) and gives
 * its own side up too. Both then make new queue pairs on the same contexts, and they work. The policy error
 * only: under abort the survivor stops at the time-out, as peer-lost-silent checks. */
static void sc_stopped_a(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms();

	CHECK(!policy_abort(), "peer-stopped-silent is for the policy error (RDMANY_TEST_ON_LINK_LOSS=error or unset)");
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 500, 0);
	CHECK(post_send(&l, mr, buf, 500, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send");
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * (i + 1), 4096, 10 + i) == 0, "post_recv");
	pid_t pid = (pid_t)oob_get("pid-2", 20000);
	CHECK(kill(pid, SIGSTOP) == 0, "stop the peer: %s", strerror(errno));
	uint64_t t0 = now_ms();
	uint64_t took = silent_flushed(&l, 0, 3, t0, tmo);
	CHECK(took >= (uint64_t)tmo / 2, "the receives came back %llu ms after the peer stopped, well before the "
	      "keep-alive's time-out (%ld ms)", (unsigned long long)took, tmo);
	link_destroy(&l);
	oob_put("a-flushed", 1);
	CHECK(kill(pid, SIGCONT) == 0, "continue the peer: %s", strerror(errno));
	link_create(&l2, &h, 2, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect again to the peer that was stopped, on the same context");
	for (uint32_t i = 0; i < 50; i++) {
		fill(buf, 333, i);
		CHECK(post_send(&l2, mr, buf, 333, i) == 0, "post_send");
		int got_send = 0, got_recv = 0;
		while (!got_send || !got_recv) {
			CHECK(poll_one(&l2, &wc, 15000) == 1, "ping %u after the peer went on", i);
			CHECK(wc.status == IBV_WC_SUCCESS, "status %d", wc.status);
			if (wc.opcode == IBV_WC_SEND) {
				got_send = 1;
			} else {
				got_recv = 1;
				CHECK(wc.byte_len == 333 && same(buf + 4096, 333, i + 2000), "pong %u", i);
				CHECK(post_recv(&l2, mr, buf + 4096, 4096, 5) == 0, "post_recv");
			}
		}
	}
	oob_put("stopped-done", 1);
	link_destroy(&l2);
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void sc_stopped_b(void)
{
	struct host h;
	struct link l, l2;
	struct ibv_wc wc;
	long tmo = silent_timeout_ms();

	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4 * 4096, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t i = 0; i < 3; i++)
		CHECK(post_recv(&l, mr, buf + 4096 * i, 4096, 1 + i) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 500, "first message");
	oob_put("pid-2", (uint32_t)getpid());
	/* stopped about here by the survivor for longer than the keep-alive's time-out, then continued: the two other
	 * receives come back flushed, the survivor having taken this end for lost */
	for (uint32_t i = 0; i < 2; i++)
		CHECK(poll_one(&l, &wc, (int)tmo + 30000) == 1 && wc.status == IBV_WC_WR_FLUSH_ERR && wc.opcode == IBV_WC_RECV,
		      "receive %u after the stop: status %d", i, wc.status);
	CHECK(l.qp->state == IBV_QPS_ERR, "the queue pair must be in the error state");
	link_destroy(&l);
	oob_get("a-flushed", 20000);
	link_create(&l2, &h, 1, 8, 8, 64);
	CHECK(post_recv(&l2, mr, buf, 4096, 7) == 0, "post_recv");
	CHECK(link_connect(&l2, 1) == 0, "connect again after the stop, on the same context");
	for (uint32_t i = 0; i < 50; i++) {
		CHECK(poll_one(&l2, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV, "ping %u", i);
		CHECK(wc.byte_len == 333 && same(buf, 333, i), "ping %u payload", i);
		CHECK(post_recv(&l2, mr, buf, 4096, 7) == 0, "post_recv");
		fill(buf + 4096, 333, i + 2000);
		CHECK(post_send(&l2, mr, buf + 4096, 333, i) == 0, "post_send");
		CHECK(poll_one(&l2, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND, "pong %u", i);
	}
	oob_get("stopped-done", 20000);
	ibv_dereg_mr(mr);
	link_destroy(&l2);
	host_close(&h);
}

/* Seven queue pairs to one peer on one device; the eighth has no channel slot. */
static void seven_side(uint32_t peer)
{
	struct host h;
	struct link l[8];
	struct ibv_wc wc;
	host_open(&h);
	uint8_t *buf = page_alloc(16 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 16 * 4096, IBV_ACCESS_LOCAL_WRITE);
	for (int i = 0; i < 7; i++) {
		link_create(&l[i], &h, peer, 4, 4, 16);
		CHECK(post_recv(&l[i], mr, buf + 4096 * i, 4096, (uint64_t)i) == 0, "post_recv");
		CHECK(link_connect(&l[i], i) == 0, "connect %d", i);
	}
	link_create(&l[7], &h, peer, 4, 4, 16);
	CHECK(link_connect(&l[7], 7) == ENOSPC, "an eighth queue pair to one peer must be refused");
	for (int i = 0; i < 7; i++) {
		fill(buf + 4096 * (8 + i), 300 + (uint32_t)i, g_port * 10 + (uint32_t)i);
		CHECK(post_send(&l[i], mr, buf + 4096 * (8 + i), 300 + (uint32_t)i, 50) == 0, "post_send");
	}
	for (int i = 0; i < 7; i++) {
		int got_send = 0, got_recv = 0;
		while (!got_send || !got_recv) {
			CHECK(poll_one(&l[i], &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "queue pair %d", i);
			if (wc.opcode == IBV_WC_SEND)
				got_send = 1;
			else {
				got_recv = 1;
				CHECK(wc.byte_len == 300 + (uint32_t)i && same(buf + 4096 * i, wc.byte_len, peer * 10 + (uint32_t)i), "payload of queue pair %d", i);
			}
		}
	}
	oob_put(g_port == 1 ? "seven-1" : "seven-2", 1);
	oob_get(g_port == 1 ? "seven-2" : "seven-1", 20000);
	for (int i = 0; i < 8; i++) {
		CHECK(ibv_destroy_qp(l[i].qp) == 0, "destroy_qp");
		CHECK(ibv_destroy_cq(l[i].cq) == 0, "destroy_cq");
	}
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void sc_seven_a(void) { seven_side(2); }
static void sc_seven_b(void) { seven_side(1); }

/* The eighth queue pair to one peer, refused (no channel slot) two thousand times with per-stage accounting on
 * (RDMANY_PROF=1, set by the scenario): the refusal must give back everything the attempt took, its profile
 * included (about 1.7 KB each: 3.4 MB if kept). The heap's bytes in use as glibc counts them (mallinfo2); elsewhere
 * nothing is measured. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#define HEAP_IN_USE() ((long long)mallinfo2().uordblks)
#else
#define HEAP_IN_USE() (-1LL)
#endif

static void eighth_side(uint32_t peer)
{
	struct host h;
	struct link l[8];

	host_open(&h);
	for (int i = 0; i < 7; i++) {
		link_create(&l[i], &h, peer, 4, 4, 16);
		CHECK(link_connect(&l[i], i) == 0, "connect %d", i);
	}
	/* Both ends have bound their seven queue pairs before either goes on. A connect returns once this end's side
	 * is set up, without waiting for the peer's: port 1 could then refuse its eighth queue pair two thousand
	 * times and leave while port 2 had not bound its seventh yet, which then found port 1's header closed and
	 * waited for a window that never came ("no window toward port 1 after 30000 ms", connect 6: 3 of 40 runs on
	 * a Mac, whose one-millisecond naps in oob_get last longer; on Linux under RDMANY_TEST_TIMER_SLACK_NS). */
	oob_put(g_port == 1 ? "eighth-bound-1" : "eighth-bound-2", 1);
	oob_get(g_port == 1 ? "eighth-bound-2" : "eighth-bound-1", 20000);
	if (g_port == 1) {
		long long before = 0;
		for (int k = 0; k < 2100; k++) {
			if (k == 100)
				before = HEAP_IN_USE();         /* after the first allocations of their kinds settled */
			link_create(&l[7], &h, peer, 4, 4, 16);
			CHECK(link_connect_to(&l[7], 4242) == ENOSPC, "an eighth queue pair to one peer must be refused");
			link_destroy(&l[7]);
		}
		long long after = HEAP_IN_USE();
		if (after < 0)
			printf("  (eighth-qp-no-leak: the heap cannot be measured on this system: nothing checked)\n");
		else
			CHECK(after - before < 256 * 1024, "2000 refused queue pairs kept %lld bytes of heap", after - before);
		oob_put("eighth-done", 1);
	} else {
		oob_get("eighth-done", 60000);
	}
	for (int i = 0; i < 7; i++)
		link_destroy(&l[i]);
	host_close(&h);
}

static void sc_eighth_a(void) { eighth_side(2); }
static void sc_eighth_b(void) { eighth_side(1); }

/* Two threads per host, each with its own queue pair and completion queue to
 * the same peer: the shared parts (allocators, regions, control page) are used
 * concurrently. */
struct thread_arg {
	struct link *l;
	struct ibv_mr *mr;
	uint8_t *buf;
	uint32_t peer, tag;
	int leader;
};

static void *thread_main(void *p)
{
	struct thread_arg *a = p;
	struct ibv_wc wc;
	for (uint32_t i = 0; i < 20000; i++) {
		uint32_t len = 64 + (i * 37 + a->tag) % 6000;
		if (a->leader) {
			fill(a->buf + 8192, len, i * 2 + a->tag);
			CHECK(post_send(a->l, a->mr, a->buf + 8192, len, i) == 0, "post_send");
		}
		int got_send = !a->leader, got_recv = 0;
		while (!got_send || !got_recv) {
			CHECK(poll_one(a->l, &wc, 20000) == 1 && wc.status == IBV_WC_SUCCESS, "thread %u round %u", a->tag, i);
			if (wc.opcode == IBV_WC_SEND)
				got_send = 1;
			else {
				got_recv = 1;
				CHECK(wc.byte_len == len && same(a->buf, len, i * 2 + a->tag + (a->leader ? 1 : 0)), "thread %u round %u payload", a->tag, i);
				CHECK(post_recv(a->l, a->mr, a->buf, 8192, 1) == 0, "post_recv");
			}
		}
		if (!a->leader) {
			fill(a->buf + 8192, len, i * 2 + a->tag + 1);
			CHECK(post_send(a->l, a->mr, a->buf + 8192, len, i) == 0, "post_send");
			CHECK(poll_one(a->l, &wc, 20000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND, "pong %u", i);
		}
	}
	return NULL;
}

static void threads_side(uint32_t peer, int leader)
{
	struct host h;
	struct link l[2];
	struct thread_arg args[2];
	pthread_t tid[2];
	host_open(&h);
	for (int i = 0; i < 2; i++) {
		uint8_t *buf = page_alloc(4 * 8192);
		struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4 * 8192, IBV_ACCESS_LOCAL_WRITE);
		link_create(&l[i], &h, peer, 4, 4, 16);
		CHECK(post_recv(&l[i], mr, buf, 8192, 1) == 0, "post_recv");
		CHECK(link_connect(&l[i], i) == 0, "connect");
		args[i] = (struct thread_arg){ .l = &l[i], .mr = mr, .buf = buf, .peer = peer, .tag = 1000u * (uint32_t)i, .leader = leader };
	}
	for (int i = 0; i < 2; i++)
		pthread_create(&tid[i], NULL, thread_main, &args[i]);
	for (int i = 0; i < 2; i++)
		pthread_join(tid[i], NULL);
	oob_put(g_port == 1 ? "threads-1" : "threads-2", 1);
	oob_get(g_port == 1 ? "threads-2" : "threads-1", 20000);
	for (int i = 0; i < 2; i++) {
		ibv_dereg_mr(args[i].mr);
		link_destroy(&l[i]);
	}
	host_close(&h);
}

static void sc_threads_a(void) { threads_side(2, 1); }
static void sc_threads_b(void) { threads_side(1, 0); }

/* ---- what a peer may write ------------------------------------------------------------------------- */

/*
 * A peer's writes land in this host's caller memory only where this host offered it the place of a message (a credit
 * of direct placement), and only to the peer process it was offered to (backend_link.c, "What a peer may write"; docs
 * section 14.8). In 0.1 a region that once held a receive in place stayed writable by the peer at any offset, by any
 * later process of the peer's too, until it was deregistered. The peer here is the test's own process, which writes
 * into the window where no credit says (rdmany_debug_qp_store) as a hostile peer would. A cable back end only: the card's
 * window is hardware (the simulation's model of it maps the area for the peer). The engine's own build only (the
 * debug entry points are not the provider's): elsewhere these scenarios say so and pass.
 */
#define WIN_REGION   (64u * 1024u)               /* the victim's region: its receives in place, the rest a pattern */
#define WIN_PATTERN  0xA5
#define WIN_SENTINEL 0x5EA77E57C0FFEE01ull       /* the writer's last store, into the victim's receive area */

#ifndef main
#include <fcntl.h>

#include "rdmany/transport.h"
extern int rdmany_debug_qp_area(struct ibv_qp *qp, void **area, size_t *area_len, uint64_t *bus);
extern int rdmany_debug_qp_store(struct ibv_qp *qp, uint64_t off, const void *src, size_t n);

/* At the writer: the window offset and capacity of the peer's credit number seq on its queue pair toward l, as the
 * peer stored it in this end's memory (its outbound block here), once it is there. A credit of direct placement: its
 * place is caller memory, beyond the receive area. */
static void win_credit(struct link *l, uint64_t seq, uint64_t *off, uint32_t *cap)
{
	void *area = NULL;
	size_t len = 0;
	uint64_t bus = 0, end = now_ms() + 10000;

	CHECK(rdmany_debug_qp_area(l->qp, &area, &len, &bus) == 0, "this end's receive area");
	for (;;) {
		for (unsigned s = 1; s <= RDMANY_NCHAN; s++) {
			const uint8_t *slot = (const uint8_t *)area + s * RDMANY_SLOT_SIZE;
			if (__atomic_load_n((const uint32_t *)(const void *)(slot + RDMANY_CH_STATE), __ATOMIC_ACQUIRE) != RDMANY_CH_OPEN ||
			    __atomic_load_n((const uint32_t *)(const void *)(slot + RDMANY_CH_DST_QPN), __ATOMIC_RELAXED) != l->qp->qp_num)
				continue;
			uint64_t v = __atomic_load_n((const uint64_t *)(const void *)(slot + RDMANY_CH_CRED + 8 * (seq % RDMANY_RING_LEN)),
						     __ATOMIC_ACQUIRE);
			if (!(v & RDMANY_CRED_VALID) || RDMANY_CRED_SEQ(v) != (seq & RDMANY_CRED_SEQ_MASK))
				continue;
			CHECK(!(v & RDMANY_CRED_EAGER) && RDMANY_CRED_OFF(v) >= len, "credit %llu is not one of direct placement "
			      "(window offset 0x%llx, receive area %zu bytes)", (unsigned long long)seq,
			      (unsigned long long)RDMANY_CRED_OFF(v), len);
			*off = RDMANY_CRED_OFF(v);
			*cap = RDMANY_CRED_CAP(v);
			return;
		}
		CHECK(now_ms() < end, "no credit %llu from the peer after 10 s", (unsigned long long)seq);
		nap_ms(1);
	}
}

/* At the writer: n bytes of `byte` at window offset off of the peer, where no credit says. */
static void win_store(struct link *l, uint64_t off, uint32_t n, uint8_t byte)
{
	uint8_t *b = malloc(n);

	CHECK(b != NULL, "out of memory");
	memset(b, byte, n);
	CHECK(rdmany_debug_qp_store(l->qp, off, b, n) == 0, "a store at window offset 0x%llx", (unsigned long long)off);
	free(b);
}

/* At the writer, after its other stores: the sentinel, at the end of the peer's receive area (its bounce arena, unused
 * here), whose size is this end's. The peer applies a writer's stores in order: once it sees the sentinel, every store
 * before it has been applied or dropped. */
static void win_store_sentinel(struct link *l)
{
	void *area = NULL;
	size_t len = 0;
	uint64_t bus = 0, s = WIN_SENTINEL;

	CHECK(rdmany_debug_qp_area(l->qp, &area, &len, &bus) == 0, "this end's receive area");
	CHECK(rdmany_debug_qp_store(l->qp, len - 64, &s, sizeof(s)) == 0, "the sentinel");
}

/* At the victim, with no call into the library (its link's helper thread applies what comes): wait for the sentinel. */
static void win_wait_sentinel(struct link *l, long tmo_ms)
{
	void *area = NULL;
	size_t len = 0;
	uint64_t bus = 0, end = now_ms() + (uint64_t)tmo_ms;

	CHECK(rdmany_debug_qp_area(l->qp, &area, &len, &bus) == 0, "this end's receive area");
	const uint64_t *s = (const uint64_t *)(const void *)((uint8_t *)area + len - 64);
	while (__atomic_load_n(s, __ATOMIC_ACQUIRE) != WIN_SENTINEL) {
		CHECK(now_ms() < end, "the writer's sentinel never came");
		nap_ms(1);
	}
}

/* The region's bytes from `from` on are still the pattern: nothing of a write dropped landed. */
static void win_pattern_check(const uint8_t *buf, uint32_t from, uint32_t to, const char *who)
{
	for (uint32_t i = from; i < to; i++)
		CHECK(buf[i] == WIN_PATTERN, "byte %u of the region was written by %s (0x%02x): a write landed where this end "
		      "offered nothing", i, who, buf[i]);
}

/* The writes dropped since the last reset of the counter (rdmany_debug_helper_stats). */
static uint64_t win_strays(int reset)
{
	struct rdmany_helper_stats st;

	rdmany_debug_helper_stats(&st, reset);
	return st.stray;
}

/*
 * After a change of the peer's process. The victim, a server between clients: its region held a receive of the first
 * process of port 2, completed, and holds a second one for it, never completed; then the victim makes no call into
 * the library while that process leaves (in order, or killed) and another takes the port. The new process brings its
 * window up with no queue pair of the victim's (any user of the peer's host can, at trust level 0) and writes into the
 * place of either receive, elsewhere in the region, and a large store. Nothing lands, and each write is counted.
 */
#define WIN_SESSION_WRITES 4u

static void win_session_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;

	setenv("RDMANY_EAGER", "0", 1);        /* a credit per receive, each in place */
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(WIN_REGION);
	memset(buf, WIN_PATTERN, WIN_REGION);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, WIN_REGION, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 777 && same(buf, 777, 1),
	      "the first process's message (status %d)", wc.status);
	CHECK(post_recv(&l, mr, buf + 4096, 4096, 2) == 0, "post_recv");
	win_strays(1);                          /* counted from here */
	oob_put("win-victim-ready", 1);
	win_wait_sentinel(&l, 30000);
	uint64_t strays = win_strays(0);
	CHECK(same(buf, 777, 1), "the completed receive's message was overwritten by the next process of the peer: a write "
	      "landed where this end offered nothing");
	win_pattern_check(buf, 777, WIN_REGION, "the next process of the peer");
	CHECK(strays >= WIN_SESSION_WRITES, "%llu writes counted as dropped, %u at least expected",
	      (unsigned long long)strays, WIN_SESSION_WRITES);
	oob_put("win-victim-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void win_session_b(int killed)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	uint64_t x1 = 0, x2 = 0;
	uint32_t cap = 0;

	setenv("RDMANY_EAGER", "0", 1);
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 777, 1);
	CHECK(post_send(&l, mr, buf, 777, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send (status %d)", wc.status);
	oob_get("win-victim-ready", 20000);
	win_credit(&l, 1, &x1, &cap);
	win_credit(&l, 2, &x2, &cap);
	CHECK(x2 == x1 + 4096 && cap == 4096, "the victim's two receives are not where expected (0x%llx, 0x%llx, %u bytes)",
	      (unsigned long long)x1, (unsigned long long)x2, cap);
	oob_put("win-x1", (uint32_t)x1);
	if (killed) {
		oob_put("win-a-gone", 1);
		_exit(0);                       /* no close: as a process that dies */
	}
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
	oob_put("win-a-gone", 1);
}

static void win_session_c(void)
{
	struct host h;
	struct link l;

	setenv("RDMANY_EAGER", "0", 1);
	oob_get("win-a-gone", 20000);
	nap_ms(300);                            /* after the first process of the port is gone */
	uint64_t x1 = oob_get("win-x1", 1000);
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	CHECK(link_connect_to(&l, 0xBAD) == 0, "a window toward the victim, toward no queue pair of its");
	win_store(&l, x1, 777, 0x11);           /* the place of the completed receive */
	win_store(&l, x1 + 4096, 64, 0x22);     /* the place of the receive still posted for the first process */
	win_store(&l, x1 + 8192, 64, 0x33);     /* elsewhere in the region */
	win_store(&l, x1 + 16384, 32768, 0x44); /* a large store (raw frames where they are on) */
	win_store_sentinel(&l);
	oob_get("win-victim-done", 30000);
	link_destroy(&l);
	host_close(&h);
}

/* This process's stderr into a file of the scenario's directory while the engine speaks (RDMANY_DEBUG), so that its
 * lines can be read back; a check that fails meanwhile is said on the real stderr when the process exits. */
static int g_win_saved = -1;
static char g_win_log[256];

static void win_log_restore(void)
{
	if (g_win_saved < 0)
		return;
	fflush(stderr);
	dup2(g_win_saved, 2);
	close(g_win_saved);
	g_win_saved = -1;
}

static void win_log_at_exit(void)
{
	char line[1024];
	FILE *f;

	if (g_win_saved < 0)
		return;                         /* given back already: the scenario reached its checks */
	win_log_restore();
	if (!(f = fopen(g_win_log, "r")))
		return;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, "FAIL"))
			fputs(line, stderr);
	fclose(f);
}

static void win_log_to_file(void)
{
	snprintf(g_win_log, sizeof(g_win_log), "%s/win-log-%u", g_dir, g_port);
	int fd = open(g_win_log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	CHECK(fd >= 0, "%s", g_win_log);
	fflush(stderr);
	g_win_saved = dup(2);
	CHECK(g_win_saved >= 0 && dup2(fd, 2) == 2, "stderr into %s", g_win_log);
	close(fd);
	atexit(win_log_at_exit);
}

/* Is there a line of the file that holds both pieces? */
static int win_log_has(const char *a, const char *b)
{
	char line[2048];
	FILE *f = fopen(g_win_log, "r");
	int found = 0;

	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = strstr(line, a) && strstr(line, b);
	fclose(f);
	return found;
}

/*
 * In one session, after the receive completed. The victim's region held a receive of its peer's, completed, and holds
 * a second one, open. The peer writes into the place of the completed one, elsewhere in the region, across the end of
 * the open one, and a large store (raw frames where they are on); then it sends its next message as the credits say.
 * The message lands whole in the open receive and nothing else lands; each write is counted, and the first is said
 * under RDMANY_DEBUG with its window offset.
 */
#define WIN_STRAY_WRITES 4u
#define WIN_RX2          49152u         /* the second receive's place in the region */

static void win_stray_a(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	char off[64];

	setenv("RDMANY_EAGER", "0", 1);        /* a credit per receive, each in place */
	setenv("RDMANY_DEBUG", "1", 1);
	win_log_to_file();
	host_open(&h);
	link_create(&l, &h, 2, 8, 8, 64);
	uint8_t *buf = page_alloc(WIN_REGION);
	memset(buf, WIN_PATTERN, WIN_REGION);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, WIN_REGION, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf, 4096, 1) == 0, "post_recv");
	CHECK(link_connect(&l, 0) == 0, "connect");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS && wc.byte_len == 777 && same(buf, 777, 1),
	      "the peer's first message (status %d)", wc.status);
	CHECK(post_recv(&l, mr, buf + WIN_RX2, 4096, 2) == 0, "post_recv");
	win_strays(1);                          /* counted from here */
	oob_put("win-victim-ready", 1);
	CHECK(poll_one(&l, &wc, 15000) == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 2,
	      "the peer's second message (status %d)", wc.status);
	uint64_t strays = win_strays(0);
	win_log_restore();
	CHECK(wc.byte_len == 1000 && same(buf + WIN_RX2, 1000, 2), "the peer's second message (%u bytes) is not what it sent",
	      wc.byte_len);
	CHECK(same(buf, 777, 1), "the completed receive's message was overwritten by its peer: a write landed where this "
	      "end offered nothing");
	win_pattern_check(buf, 777, WIN_RX2, "the peer");
	win_pattern_check(buf, WIN_RX2 + 1000, WIN_REGION, "the peer");
	CHECK(strays >= WIN_STRAY_WRITES, "%llu writes counted as dropped, %u at least expected", (unsigned long long)strays,
	      WIN_STRAY_WRITES);
	snprintf(off, sizeof(off), "window offset 0x%llx,", (unsigned long long)oob_get("win-x1", 1000));
	CHECK(win_log_has("where none is open to it, dropped", off), "no line under RDMANY_DEBUG for the first write "
	      "dropped (\"... where none is open to it, dropped: %s ...\")", off);
	oob_put("win-victim-done", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

static void win_stray_b(void)
{
	struct host h;
	struct link l;
	struct ibv_wc wc;
	uint64_t x1 = 0, x2 = 0;
	uint32_t cap = 0;

	setenv("RDMANY_EAGER", "0", 1);
	host_open(&h);
	link_create(&l, &h, 1, 8, 8, 64);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(link_connect(&l, 0) == 0, "connect");
	fill(buf, 777, 1);
	CHECK(post_send(&l, mr, buf, 777, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "first send (status %d)", wc.status);
	oob_get("win-victim-ready", 20000);
	win_credit(&l, 1, &x1, &cap);
	win_credit(&l, 2, &x2, &cap);
	CHECK(x2 == x1 + WIN_RX2 && cap == 4096, "the victim's two receives are not where expected (0x%llx, 0x%llx, %u bytes)",
	      (unsigned long long)x1, (unsigned long long)x2, cap);
	oob_put("win-x1", (uint32_t)x1);
	win_store(&l, x1, 777, 0x11);           /* the place of the completed receive (said under RDMANY_DEBUG) */
	win_store(&l, x1 + 8192, 64, 0x33);     /* elsewhere in the region */
	win_store(&l, x2 + 4096 - 32, 64, 0x55);/* across the end of the open receive */
	win_store(&l, x1 + 12288, 32768, 0x44); /* a large store */
	fill(buf, 1000, 2);
	CHECK(post_send(&l, mr, buf, 1000, 2) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "second send (status %d)", wc.status);
	oob_get("win-victim-done", 30000);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
}

/*
 * Messages that a peer writes where it was offered them land whole, and nothing of them is counted as dropped. Two
 * queue pairs between the same two ends, their receives in place in one region (eight posted on each); messages of 64
 * bytes to 70 KB from two threads, each message in two stores (two entries), so that a store of one thread falls
 * between the two of the other's (backend_link.c, tb_open_find: a place is looked up by its first byte, then among all).
 */
#define WIN_LEGIT_SLOT  (72u * 1024u)
#define WIN_LEGIT_DEPTH 8u
#define WIN_LEGIT_MSGS  1500u

static uint32_t win_legit_len(uint32_t q, uint32_t i)
{
	return 64u + (i * 7919u + q * 104729u) % 70000u;
}

static void win_legit_a(void)
{
	struct host h;
	struct link l[2];
	struct ibv_wc wc;
	uint32_t got[2] = { 0, 0 };

	host_open(&h);
	uint8_t *buf = page_alloc(2 * WIN_LEGIT_DEPTH * WIN_LEGIT_SLOT);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * WIN_LEGIT_DEPTH * WIN_LEGIT_SLOT, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t q = 0; q < 2; q++) {
		link_create(&l[q], &h, 2, 4, WIN_LEGIT_DEPTH, 2 * WIN_LEGIT_DEPTH + 4);
		for (uint32_t k = 0; k < WIN_LEGIT_DEPTH; k++)
			CHECK(post_recv(&l[q], mr, buf + (q * WIN_LEGIT_DEPTH + k) * WIN_LEGIT_SLOT, WIN_LEGIT_SLOT, k) == 0,
			      "post_recv");
		CHECK(link_connect(&l[q], (int)q) == 0, "connect %u", q);
	}
	win_strays(1);                          /* counted from here: nothing before the peer's traffic */
	uint64_t end = now_ms() + 60000;
	while (got[0] < WIN_LEGIT_MSGS || got[1] < WIN_LEGIT_MSGS) {
		for (uint32_t q = 0; q < 2; q++) {
			if (got[q] == WIN_LEGIT_MSGS || ibv_poll_cq(l[q].cq, 1, &wc) != 1)
				continue;
			uint32_t i = got[q]++, k = i % WIN_LEGIT_DEPTH, len = win_legit_len(q, i);
			uint8_t *slot = buf + (q * WIN_LEGIT_DEPTH + k) * WIN_LEGIT_SLOT;
			CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV && wc.wr_id == k,
			      "queue pair %u, message %u: status %d, wr_id %llu", q, i, wc.status, (unsigned long long)wc.wr_id);
			CHECK(wc.byte_len == len && same(slot, len, q * 100000u + i), "queue pair %u, message %u (%u bytes): the "
			      "payload is not what was sent", q, i, len);
			CHECK(post_recv(&l[q], mr, slot, WIN_LEGIT_SLOT, k) == 0, "post_recv");
		}
		CHECK(now_ms() < end, "%u and %u messages of %u after 60 s", got[0], got[1], WIN_LEGIT_MSGS);
	}
	uint64_t strays = win_strays(0);
	CHECK(strays == 0, "%llu writes of the peer's were dropped in the middle of its legitimate traffic",
	      (unsigned long long)strays);
	oob_put("win-legit-done", 1);
	for (uint32_t q = 0; q < 2; q++)
		link_destroy(&l[q]);
	ibv_dereg_mr(mr);
	host_close(&h);
}

struct win_sender {
	struct link *l;
	struct ibv_mr *mr;
	uint8_t *buf;
	uint32_t q;
};

static void *win_legit_send(void *arg)
{
	struct win_sender *s = arg;
	struct ibv_wc wc;

	for (uint32_t i = 0; i < WIN_LEGIT_MSGS; i++) {
		uint32_t len = win_legit_len(s->q, i);
		fill(s->buf, len, s->q * 100000u + i);
		CHECK(post_send2(s->l, s->mr, s->buf, len, i, len / 2) == 0, "post_send");
		CHECK(poll_one(s->l, &wc, 20000) == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND,
		      "queue pair %u, send %u (status %d)", s->q, i, wc.status);
	}
	return NULL;
}

static void win_legit_b(void)
{
	struct host h;
	struct link l[2];
	struct win_sender s[2];
	pthread_t tid[2];

	host_open(&h);
	uint8_t *buf = page_alloc(2 * WIN_LEGIT_SLOT);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 2 * WIN_LEGIT_SLOT, IBV_ACCESS_LOCAL_WRITE);
	for (uint32_t q = 0; q < 2; q++) {
		link_create(&l[q], &h, 1, 4, 4, 16);
		CHECK(link_connect(&l[q], (int)q) == 0, "connect %u", q);
		s[q] = (struct win_sender){ &l[q], mr, buf + q * WIN_LEGIT_SLOT, q };
	}
	for (uint32_t q = 0; q < 2; q++)
		pthread_create(&tid[q], NULL, win_legit_send, &s[q]);
	for (uint32_t q = 0; q < 2; q++)
		pthread_join(tid[q], NULL);
	oob_get("win-legit-done", 60000);
	for (uint32_t q = 0; q < 2; q++)
		link_destroy(&l[q]);
	ibv_dereg_mr(mr);
	host_close(&h);
}
#else
/* through the provider: the debug entry points are the engine's own */
static void win_skip(void)
{
	printf("  (what a peer may write: the engine's own build only)\n");
}

static void win_session_a(void) { win_skip(); }
static void win_session_b(int killed) { (void)killed; }
static void win_session_c(void) { }
static void win_stray_a(void) { win_skip(); }
static void win_stray_b(void) { }
static void win_legit_a(void) { win_skip(); }
static void win_legit_b(void) { }
#endif

static void sc_win_session_a(void) { win_session_a(); }
static void sc_win_session_b(void) { win_session_b(0); }
static void sc_win_session_killed_b(void) { win_session_b(1); }
static void sc_win_session_c(void) { win_session_c(); }
static void sc_win_stray_a(void) { win_stray_a(); }
static void sc_win_stray_b(void) { win_stray_b(); }
static void sc_win_legit_a(void) { win_legit_a(); }
static void sc_win_legit_b(void) { win_legit_b(); }

/* The ports of the scenario's fabric (RDMANY_SIM_GROUP), at most 3. */
static int group_ports(uint32_t *ports)
{
	const char *g = getenv("RDMANY_SIM_GROUP");
	int n = 0;
	while (g && *g && n < 3) {
		char *end;
		unsigned long v = strtoul(g, &end, 0);
		if (end == g)
			break;
		ports[n++] = (uint32_t)v;
		g = *end == ',' ? end + 1 : end;
	}
	return n;
}

/* Three hosts, one device each, every pair connected (JACCL's mesh on a switch). */
static void mesh_side(void)
{
	uint32_t ports[3];
	struct host h;
	struct link l[2];
	struct ibv_wc wc;
	uint32_t peers[2], np = 0;
	CHECK(group_ports(ports) == 3, "the mesh needs a group of three ports");
	host_open(&h);
	uint8_t *buf = page_alloc(8 * 4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 8 * 4096, IBV_ACCESS_LOCAL_WRITE);
	for (int i = 0; i < 3; i++)
		if (ports[i] != g_port)
			peers[np++] = ports[i];
	for (int i = 0; i < 2; i++) {
		link_create(&l[i], &h, peers[i], 4, 4, 16);
		CHECK(post_recv(&l[i], mr, buf + 4096 * i, 4096, (uint64_t)i) == 0, "post_recv");
		CHECK(link_connect(&l[i], 0) == 0, "connect to %u", peers[i]);
	}
	for (uint32_t round = 0; round < 500; round++) {
		for (int i = 0; i < 2; i++) {
			fill(buf + 4096 * (4 + i), 2000, g_port * 100000 + peers[i] * 1000 + round);
			CHECK(post_send(&l[i], mr, buf + 4096 * (4 + i), 2000, round) == 0, "post_send");
		}
		for (int i = 0; i < 2; i++) {
			int got_send = 0, got_recv = 0;
			while (!got_send || !got_recv) {
				int polled = poll_one(&l[i], &wc, 20000);
				CHECK(polled == 1 && wc.status == IBV_WC_SUCCESS, "round %u peer %u: %s, status %d (%s), opcode %d, wr_id %llu",
				      round, peers[i], polled ? "completion" : "timeout", polled ? (int)wc.status : -1,
				      polled ? ibv_wc_status_str(wc.status) : "-", polled ? (int)wc.opcode : -1,
				      polled ? (unsigned long long)wc.wr_id : 0ull);
				if (wc.opcode == IBV_WC_SEND)
					got_send = 1;
				else {
					got_recv = 1;
					CHECK(wc.byte_len == 2000 && same(buf + 4096 * i, 2000, peers[i] * 100000 + g_port * 1000 + round),
					      "round %u: payload from %u", round, peers[i]);
					if (round + 1 < 500)
						CHECK(post_recv(&l[i], mr, buf + 4096 * i, 4096, (uint64_t)i) == 0, "post_recv");
				}
			}
		}
	}
	char key[32];
	snprintf(key, sizeof(key), "mesh-%u", g_port);
	oob_put(key, 1);
	for (int i = 0; i < 3; i++) {
		snprintf(key, sizeof(key), "mesh-%u", ports[i]);
		oob_get(key, 30000);
	}
	for (int i = 0; i < 2; i++)
		link_destroy(&l[i]);
	ibv_dereg_mr(mr);
	host_close(&h);
}

/* Two uplinks: one process holds two endpoints (ports 2 and 3) and talks to
 * a host with one endpoint (port 1) that therefore has two peer slots: a host
 * with two adapters, and a Mac. Each link carries messages
 * both ways, the first of 4 MiB + 13 bytes (half the Mac's 8 MiB area), then
 * sizes up to 300000 bytes; every payload is checked. */
#define UPL_ROUNDS 150
#define UPL_BIG (4u * 1024 * 1024 + 13)
#define UPL_SPACE (4u * 1024 * 1024 + 4096)

static uint32_t upl_len(uint32_t round, uint32_t from, uint32_t to)
{
	if (round == 0)
		return UPL_BIG;
	uint32_t x = round * 2654435761u ^ from * 40503u ^ to * 977u;
	return 1 + lcg(&x) % 300000;
}

static void host_open_index(struct host *h, int index, int expect, uint32_t port)
{
	int n = 0;
	char want[8];
	struct ibv_device **list = ibv_get_device_list(&n);
	CHECK(list && n == expect, "device list has %d entries, %d expected", n, expect);
	snprintf(want, sizeof(want), "rdmany%d", index);
	CHECK(!strcmp(ibv_get_device_name(list[index]), want), "name %s", ibv_get_device_name(list[index]));
	h->ctx = ibv_open_device(list[index]);
	CHECK(h->ctx != NULL, "open %s: %s", want, strerror(errno));
	ibv_free_device_list(list);
	h->pd = ibv_alloc_pd(h->ctx);
	struct ibv_port_attr pa;
	CHECK(ibv_query_port(h->ctx, 1, &pa) == 0 && pa.lid == port + 1, "%s is port %u", want, port);
	CHECK(ibv_query_gid(h->ctx, 1, 1, &h->gid) == 0, "query_gid");
}

static void uplinks_side(int dual)
{
	struct host h[2];
	struct link l[2];
	uint32_t me[2];
	uint8_t *mem[2];
	struct ibv_mr *mr[2];
	struct ibv_wc wc;
	char key[32];

	if (dual) {
		char env[256];
		snprintf(env, sizeof(env), "%s:2,3", g_dir);   /* this process holds both endpoints */
		setenv("RDMANY_SIM", env, 1);
		host_open_index(&h[0], 0, 2, 2);
		host_open_index(&h[1], 1, 2, 3);
		me[0] = 2;
		me[1] = 3;
		link_create(&l[0], &h[0], 1, 4, 4, 16);
		link_create(&l[1], &h[1], 1, 4, 4, 16);
	} else {
		host_open(&h[0]);
		me[0] = me[1] = 1;
		link_create(&l[0], &h[0], 2, 4, 4, 16);
		link_create(&l[1], &h[0], 3, 4, 4, 16);
	}
	for (int i = 0; i < 2; i++) {
		mem[i] = page_alloc(2 * (size_t)UPL_SPACE);
		mr[i] = ibv_reg_mr(l[i].h->pd, mem[i], 2 * (size_t)UPL_SPACE, IBV_ACCESS_LOCAL_WRITE);
		CHECK(mr[i] != NULL, "reg_mr");
		CHECK(post_recv(&l[i], mr[i], mem[i], UPL_SPACE, 0) == 0, "post_recv");
	}
	for (int i = 0; i < 2; i++) {
		g_port = me[i];                 /* the keys of the queue-pair exchange name the endpoint's port */
		CHECK(link_connect(&l[i], 0) == 0, "connect %u to %u", me[i], l[i].peer);
	}
	g_port = me[0];
	for (uint32_t round = 0; round < UPL_ROUNDS; round++) {
		for (int i = 0; i < 2; i++) {
			uint32_t len = upl_len(round, me[i], l[i].peer);
			fill(mem[i] + UPL_SPACE, len, me[i] * 100000 + l[i].peer * 1000 + round);
			CHECK(post_send(&l[i], mr[i], mem[i] + UPL_SPACE, len, round) == 0, "post_send");
		}
		for (int i = 0; i < 2; i++) {
			int got_send = 0, got_recv = 0;
			while (!got_send || !got_recv) {
				CHECK(poll_one(&l[i], &wc, 30000) == 1 && wc.status == IBV_WC_SUCCESS,
				      "round %u, %u with %u: status %d", round, me[i], l[i].peer, wc.status);
				if (wc.opcode == IBV_WC_SEND) {
					got_send = 1;
					continue;
				}
				got_recv = 1;
				uint32_t want = upl_len(round, l[i].peer, me[i]);
				CHECK(wc.byte_len == want && same(mem[i], want, l[i].peer * 100000 + me[i] * 1000 + round),
				      "round %u: payload of %u bytes from %u to %u", round, want, l[i].peer, me[i]);
				if (round + 1 < UPL_ROUNDS)
					CHECK(post_recv(&l[i], mr[i], mem[i], UPL_SPACE, round + 1) == 0, "post_recv");
			}
		}
	}
	snprintf(key, sizeof(key), "upl-%u", me[0]);
	oob_put(key, 1);
	oob_get("upl-1", 30000);
	oob_get("upl-2", 30000);
	for (int i = 0; i < 2; i++) {
		link_destroy(&l[i]);
		ibv_dereg_mr(mr[i]);
	}
	host_close(&h[0]);
	if (dual)
		host_close(&h[1]);
}

static void sc_uplinks_mac(void) { uplinks_side(0); }
static void sc_uplinks_dual(void) { uplinks_side(1); }

/* ---- routed links: several nodes on cables, relays (docs, section 15) ------------------- */

/* A fabric of nodes 1..n on simulated cables. Node k holds the ports 10k (its
 * cable 0, toward node k - 1) and 10k + 1 (cable 1, toward node k + 1); the
 * scenario's group says which cables exist (a closed ring joins n's cable 1 to
 * 1's cable 0). Its devices are (cable, far node), cable by cable. */
static int g_ring_n;

static void ring_setup(unsigned me, int n)
{
	char env[256], nodes[96];
	int len = 0;

	g_port = me;            /* GID, LID and the keys of the queue-pair exchange name the node */
	g_ring_n = n;
	snprintf(env, sizeof(env), "%s:%u,%u", g_dir, me * 10, me * 10 + 1);
	setenv("RDMANY_SIM", env, 1);
	for (int k = 1; k <= n; k++)
		len += snprintf(nodes + len, sizeof(nodes) - (size_t)len, "%s%d", k > 1 ? "," : "", k);
	setenv("RDMANY_NODES", nodes, 1);
	snprintf(env, sizeof(env), "%u", me);
	setenv("RDMANY_NODE", env, 1);
	setenv("RDMANY_BACKEND", "sim-route", 1);
}

static void ring_open(struct host *h, int cable, unsigned peer)
{
	int n = 0, others = g_ring_n - 1, index = cable * others + (int)(peer < g_port ? peer - 1 : peer - 2);
	struct ibv_device **list = ibv_get_device_list(&n);
	struct rdmany_route_dev dev;
	const char *colon;

	CHECK(list && n == 2 * others, "device list has %d entries, %d expected", n, 2 * others);
	/* the device's path names the virtual link: "rdmany:sim-route:c<cable>n<node>" */
	colon = strrchr(list[index]->dev_path, ':');
	CHECK(colon && rdmany_route_describe(colon + 1, &dev) == 0 && dev.cable == cable && dev.node == peer,
	      "device %d is %s, expected cable %d to node %u", index, list[index]->dev_path, cable, peer);
	h->ctx = ibv_open_device(list[index]);
	CHECK(h->ctx != NULL, "open %s: %s", ibv_get_device_name(list[index]), strerror(errno));
	ibv_free_device_list(list);
	h->pd = ibv_alloc_pd(h->ctx);
	struct ibv_port_attr pa;
	CHECK(ibv_query_port(h->ctx, 1, &pa) == 0 && pa.lid == g_port + 1, "port attributes");
	h->lid = pa.lid;
	CHECK(ibv_query_gid(h->ctx, 1, 1, &h->gid) == 0 && h->gid.raw[15] == g_port, "gid");
}

/* The two ends of a path name it alike: 0 for the path that leaves the lower-numbered node by its cable 1. */
static int ring_path(int cable, unsigned peer)
{
	return g_port < peer ? (cable == 1 ? 0 : 1) : (cable == 0 ? 0 : 1);
}

struct rlink {
	int cable;
	unsigned peer;
	uint32_t big;           /* length of the first message */
	uint32_t max_len;       /* of the later ones */
	struct host h;
	struct link l;
	uint8_t *mem;
	struct ibv_mr *mr;
	size_t space;
	int path, failed, got_send, got_recv;
	uint32_t rounds_ok;
};

static uint32_t rlink_len(const struct rlink *r, uint32_t round, uint32_t from, uint32_t to)
{
	if (round == 0)
		return r->big;
	uint32_t x = round * 2654435761u ^ from * 40503u ^ to * 977u ^ (uint32_t)r->path * 7717u;
	return 1 + lcg(&x) % r->max_len;
}

static uint32_t rlink_number(const struct rlink *r, uint32_t round, uint32_t from, uint32_t to)
{
	return from * 1000000u + to * 10000u + (uint32_t)r->path * 5000u + round;
}

/* Open every link's device and queue pair and publish the queue pair numbers,
 * then connect: a node with several links must not wait for one peer's number
 * while another peer waits for its own. */
static void rlinks_open(struct rlink *r, int n, int idx_base)
{
	char key[64];

	for (int i = 0; i < n; i++, r++) {
		r->path = ring_path(r->cable, r->peer);
		ring_open(&r->h, r->cable, r->peer);
		link_create(&r->l, &r->h, r->peer, 4, 4, 16);
		r->space = ((size_t)(r->big > r->max_len ? r->big : r->max_len) + 8191) & ~(size_t)4095;
		r->mem = page_alloc(2 * r->space);
		r->mr = ibv_reg_mr(r->h.pd, r->mem, 2 * r->space, IBV_ACCESS_LOCAL_WRITE);
		CHECK(r->mr != NULL, "reg_mr");
		CHECK(post_recv(&r->l, r->mr, r->mem, (uint32_t)r->space, 0) == 0, "post_recv");
		key2(key, sizeof(key), "qpn", g_port, r->peer, idx_base + r->path);
		oob_put(key, r->l.qp->qp_num);
		r->failed = 0;
		r->rounds_ok = 0;
	}
	for (r -= n; n > 0; n--, r++)
		CHECK(link_connect(&r->l, idx_base + r->path) == 0, "connect to node %u by cable %d", r->peer, r->cable);
}

static void rlink_close(struct rlink *r)
{
	link_destroy(&r->l);
	ibv_dereg_mr(r->mr);
	host_close(&r->h);
	free(r->mem);
}

/* One round on every link that still works: a message each way, checked. A
 * link in `may_fail` may end in errors instead (its relay is being stopped):
 * it is marked failed at its first completion with an error. Any wrong
 * payload, order or length fails the test. */
static void rlinks_round(struct rlink *r, int n, uint32_t round, unsigned may_fail, int timeout_ms)
{
	struct ibv_wc wc;

	for (int i = 0; i < n; i++) {
		r[i].got_send = r[i].got_recv = r[i].failed;
		if (r[i].failed)
			continue;
		uint32_t len = rlink_len(&r[i], round, g_port, r[i].peer);
		fill(r[i].mem + r[i].space, len, rlink_number(&r[i], round, g_port, r[i].peer));
		int rc = post_send(&r[i].l, r[i].mr, r[i].mem + r[i].space, len, round);
		if (rc && (may_fail & (1u << i))) {
			r[i].failed = 1;        /* the queue pair is already in the error state */
			r[i].got_send = r[i].got_recv = 1;
			continue;
		}
		CHECK(rc == 0, "post_send to node %u: %s", r[i].peer, strerror(rc));
	}
	uint64_t end = now_ms() + (uint64_t)timeout_ms;
	for (;;) {
		int open = 0;
		for (int i = 0; i < n; i++) {
			if (r[i].got_send && r[i].got_recv)
				continue;
			open++;
			if (!ibv_poll_cq(r[i].l.cq, 1, &wc))
				continue;
			if (wc.status != IBV_WC_SUCCESS) {
				CHECK(may_fail & (1u << i), "round %u, node %u by cable %d: status %d (%s)", round, r[i].peer, r[i].cable,
				      wc.status, ibv_wc_status_str(wc.status));
				r[i].failed = 1;        /* what it still had pending comes back flushed; nobody waits for it */
				r[i].got_send = r[i].got_recv = 1;
				continue;
			}
			if (wc.opcode == IBV_WC_SEND) {
				CHECK(wc.wr_id == round, "send completion out of order");
				r[i].got_send = 1;
				continue;
			}
			uint32_t want = rlink_len(&r[i], round, r[i].peer, g_port);
			CHECK(wc.wr_id == round, "node %u by cable %d: receive %llu completed in round %u", r[i].peer, r[i].cable,
			      (unsigned long long)wc.wr_id, round);
			CHECK(wc.byte_len == want && same(r[i].mem, want, rlink_number(&r[i], round, r[i].peer, g_port)),
			      "round %u: payload of %u bytes from node %u by cable %d (got %u bytes)", round, want, r[i].peer,
			      r[i].cable, wc.byte_len);
			r[i].got_recv = 1;
			int rc = post_recv(&r[i].l, r[i].mr, r[i].mem, (uint32_t)r[i].space, round + 1);
			CHECK(rc == 0 || (may_fail & (1u << i)), "post_recv");
		}
		if (!open)
			break;
		CHECK(now_ms() < end, "round %u stuck: link 0 send %d recv %d%s", round, r[0].got_send, r[0].got_recv,
		      n > 1 ? " (and others)" : "");
	}
	for (int i = 0; i < n; i++)
		if (!r[i].failed)
			r[i].rounds_ok = round + 1;
}

/* Every node says it is done and waits for the others, polling meanwhile: a
 * node that has finished its own rounds still passes the others' frames on. */
static void ring_finish(const char *what, struct rlink *r, int n)
{
	char key[48];
	struct ibv_wc wc;
	uint64_t end = now_ms() + 60000;

	snprintf(key, sizeof(key), "%s-%u", what, g_port);
	oob_put(key, 1);
	for (int k = 1; k <= g_ring_n;) {
		char path[256];
		snprintf(path, sizeof(path), "%s/oob-%s-%d", g_dir, what, k);
		if (access(path, F_OK) == 0) {
			k++;
			continue;
		}
		for (int i = 0; i < n; i++)
			ibv_poll_cq(r[i].l.cq, 1, &wc);
		if (!n)
			rdmany_route_pump();
		CHECK(now_ms() < end, "node %d did not finish", k);
	}
}

#define RING_ROUNDS 60

/* Triangle: every pair on its direct cable and on its two-hop path, all at
 * once. Each node is an end of four links and the relay of one path. The
 * first message of each link is far larger than a virtual link's window. */
static void sc_ring3(void)
{
	unsigned me = g_port, left = me == 1 ? 3 : me - 1, right = me == 3 ? 1 : me + 1;
	struct rlink r[4] = {
		{ .cable = 0, .peer = left, .big = 700000, .max_len = 90000 },    /* direct */
		{ .cable = 1, .peer = right, .big = 700000, .max_len = 90000 },   /* direct */
		{ .cable = 0, .peer = right, .big = 1200013, .max_len = 150000 }, /* through the left neighbour */
		{ .cable = 1, .peer = left, .big = 1200013, .max_len = 150000 },  /* through the right neighbour */
	};
	ring_setup(me, 3);
	rlinks_open(r, 4, 0);
	for (uint32_t round = 0; round < RING_ROUNDS; round++)
		rlinks_round(r, 4, round, 0, 30000);
	ring_finish("ring3", r, 4);
	/* this node passed the third pair's two-hop traffic on, both ways, and heard each peer at its distance */
	struct rdmany_route_stats st;
	rdmany_route_get_stats(&st);
	CHECK(st.ncables == 2 && st.cable[0].transit_units > RING_ROUNDS && st.cable[1].transit_units > RING_ROUNDS,
	      "bursts passed on: %llu and %llu", (unsigned long long)st.cable[0].transit_units,
	      (unsigned long long)st.cable[1].transit_units);
	for (int k = 0; k < 2; k++)
		CHECK(st.cable[k].drop_junk + st.cable[k].drop_pool + st.cable[k].drop_stash + st.cable[k].drop_ttl +
		      st.cable[k].drop_noroute + st.cable[k].resync == 0, "cable %d dropped or lost its framing", k);
	for (int i = 0; i < 4; i++) {
		struct rdmany_route_dev dev;
		const char *colon = strrchr(r[i].h.ctx->device->dev_path, ':');
		CHECK(colon && rdmany_route_describe(colon + 1, &dev) == 0 && dev.hops == (i < 2 ? 1u : 2u),
		      "node %u by cable %d heard at %u hop(s)", r[i].peer, r[i].cable, dev.hops);
	}
	for (int i = 0; i < 4; i++)
		rlink_close(&r[i]);
}

/* Ring of four: each node talks to the opposite one over both of its paths,
 * and passes the other pair's bursts on. */
static void sc_ring4(void)
{
	unsigned me = g_port, opposite = (me + 1) % 4 + 1;
	struct rlink r[2] = {
		{ .cable = 0, .peer = opposite, .big = 900007, .max_len = 120000 },
		{ .cable = 1, .peer = opposite, .big = 900007, .max_len = 120000 },
	};
	ring_setup(me, 4);
	rlinks_open(r, 2, 0);
	for (uint32_t round = 0; round < RING_ROUNDS; round++)
		rlinks_round(r, 2, round, 0, 30000);
	ring_finish("ring4", r, 2);
	struct rdmany_route_stats st;
	rdmany_route_get_stats(&st);
	CHECK(st.cable[0].transit_units > RING_ROUNDS && st.cable[1].transit_units > RING_ROUNDS, "bursts passed on: %llu and %llu",
	      (unsigned long long)st.cable[0].transit_units, (unsigned long long)st.cable[1].transit_units);
	for (int k = 0; k < 2; k++)
		CHECK(st.cable[k].drop_junk + st.cable[k].drop_pool + st.cable[k].drop_stash + st.cable[k].drop_ttl +
		      st.cable[k].drop_noroute + st.cable[k].resync == 0, "cable %d dropped or lost its framing", k);
	for (int i = 0; i < 2; i++)
		rlink_close(&r[i]);
}

/* Ring of five. Nodes 1 and 3: two hops through node 2, and three hops the
 * other way round through 5 and 4. Nodes 4 and 5 also talk on their cable;
 * node 2 only passes frames on. */
static void sc_ring5(void)
{
	unsigned me = g_port;
	struct rlink r[2];
	int n = 0;

	ring_setup(me, 5);
	if (me == 1 || me == 3) {
		unsigned peer = me == 1 ? 3 : 1;
		r[n++] = (struct rlink){ .cable = me == 1 ? 1 : 0, .peer = peer, .big = 800011, .max_len = 100000 };  /* 1-2-3 */
		r[n++] = (struct rlink){ .cable = me == 1 ? 0 : 1, .peer = peer, .big = 800011, .max_len = 100000 };  /* 1-5-4-3 */
	} else if (me == 4 || me == 5) {
		r[n++] = (struct rlink){ .cable = me == 4 ? 1 : 0, .peer = me == 4 ? 5 : 4, .big = 300000, .max_len = 60000 };
	} else {
		CHECK(rdmany_route_acquire(&rdmany_link_sim) == 0, "node 2 opens as a relay");
	}
	rlinks_open(r, n, 0);
	for (uint32_t round = 0; round < RING_ROUNDS; round++)
		rlinks_round(r, n, round, 0, 30000);
	ring_finish("ring5", r, n);
	for (int i = 0; i < n; i++)
		rlink_close(&r[i]);
	if (!n) {
		struct rdmany_route_stats st;
		rdmany_route_get_stats(&st);
		CHECK(st.cable[0].transit_units > 0 && st.cable[1].transit_units > 0, "node 2 passed nothing on");
		rdmany_route_release();
	}
}

/* The backend's pipelined, two-way, random-size traffic (scenario "order")
 * between nodes 1 and 3 of a triangle, through node 2 only. */
static void sc_ring_order(void)
{
	unsigned me = g_port;
	struct host h;

	ring_setup(me, 3);
	if (me == 2) {
		CHECK(rdmany_route_acquire(&rdmany_link_sim) == 0, "node 2 opens as a relay");
		ring_finish("ringorder", NULL, 0);
		rdmany_route_release();
		return;
	}
	ring_open(&h, me == 1 ? 1 : 0, me == 1 ? 3 : 1);
	order_traffic(&h, me == 1 ? 3 : 1, 0, 6000, 60000);
	ring_finish("ringorder", NULL, 0);
	host_close(&h);
}

/* Two nodes, one cable. Node 1 also asks for node 3, which could only be
 * reached through node 2: node 2 has no other cable, drops those bursts and
 * counts them; node 1's connection attempt ends in a time-out, and the direct
 * pair is not disturbed. */
static void sc_ring_one_cable(void)
{
	unsigned me = g_port;
	struct rlink r = { .cable = me == 1 ? 1 : 0, .peer = me == 1 ? 2 : 1, .big = 300000, .max_len = 50000 };
	struct rdmany_route_stats st;

	ring_setup(me, 3);
	rlinks_open(&r, 1, 0);
	for (uint32_t round = 0; round < 20; round++)
		rlinks_round(&r, 1, round, 0, 30000);
	if (me == 1) {
		struct host h;
		struct link l;
		ring_open(&h, 1, 3);
		link_create(&l, &h, 3, 4, 4, 16);
		int rc = link_connect_to(&l, 7);
		CHECK(rc == ETIMEDOUT, "the connection to a node nobody routes to must time out, got %d (%s)", rc, strerror(rc));
		CHECK(ibv_destroy_qp(l.qp) == 0 && ibv_destroy_cq(l.cq) == 0, "destroy");
		host_close(&h);
	}
	for (uint32_t round = 20; round < 40; round++)
		rlinks_round(&r, 1, round, 0, 30000);
	g_ring_n = 2;           /* two processes run: the wait at the end is for them */
	ring_finish("onecable", &r, 1);
	if (me == 2) {
		rdmany_route_get_stats(&st);
		CHECK(st.cable[0].drop_noroute > 0, "node 2 must have dropped the bursts for node 3");
		CHECK(st.cable[0].transit_units == 0, "node 2 has nowhere to pass a burst on");
	}
	rlink_close(&r);
}

/* Ring of four, no device open anywhere: every node hears every other one on
 * both of its cables, at the right number of cables, from the beacons alone. */
static void sc_ring_beacons(void)
{
	unsigned me = g_port;
	struct rdmany_route_seen seen[32];
	uint64_t end = now_ms() + 20000;

	ring_setup(me, 4);
	CHECK(rdmany_route_acquire(&rdmany_link_sim) == 0, "node %u opens", me);
	for (;;) {
		int good = 0, n;
		rdmany_route_pump();
		n = rdmany_route_seen(seen, 32);
		for (int i = 0; i < n; i++) {
			/* by cable 1 the nodes come in ascending order, by cable 0 descending */
			unsigned d = seen[i].cable == 1 ? (seen[i].node + 4 - me) % 4 : (me + 4 - seen[i].node) % 4;
			CHECK(seen[i].hops == d && seen[i].node != me && seen[i].session != 0, "node %u heard on cable %d at %u cable(s)",
			      seen[i].node, seen[i].cable, seen[i].hops);
			good++;
		}
		if (good == 6)
			break;
		CHECK(now_ms() < end, "heard %d of 6 (cable, node) pairs", good);
	}
	ring_finish("beacons", NULL, 0);
	rdmany_route_release();
}

/* Triangle; node 2 is a relay process. Nodes 1 and 3 talk on their direct
 * cable and through node 2. Node 2 is killed in mid-stream: the relayed link
 * must end in errors at both ends (never a wrong or misplaced payload), the
 * direct link must go on. Then node 2 starts again; the ends close the
 * relayed device, open it again and talk through the new relay. */
#define KILL_AT 25
#define KILL_ROUNDS 70

static void sc_ring_kill_end(void)
{
	unsigned me = g_port, peer = me == 1 ? 3 : 1;
	struct rlink r[2] = {
		{ .cable = me == 1 ? 0 : 1, .peer = peer, .big = 500000, .max_len = 80000 },     /* direct */
		{ .cable = me == 1 ? 1 : 0, .peer = peer, .big = 1000003, .max_len = 200000 },   /* through node 2 */
	};
	char key[32];

	ring_setup(me, 3);
	rlinks_open(r, 2, 0);
	for (uint32_t round = 0; round < KILL_ROUNDS; round++) {
		if (round == KILL_AT && me == 1)
			oob_put("kill-relay", 1);
		rlinks_round(r, 2, round, round >= KILL_AT ? 2u : 0u, 30000);
	}
	CHECK(r[0].rounds_ok == KILL_ROUNDS, "the direct link stopped at round %u", r[0].rounds_ok);
	/* the relayed link must have failed, and not before the relay was told to die */
	uint64_t end = now_ms() + 20000;
	uint32_t round = KILL_ROUNDS;
	while (!r[1].failed) {
		rlinks_round(r, 2, round++, 2u, 30000);     /* the direct link keeps going meanwhile */
		CHECK(now_ms() < end, "the link through the dead relay never failed (it completed %u rounds)", r[1].rounds_ok);
	}
	CHECK(r[1].rounds_ok >= KILL_AT - 1, "the relayed link failed before the relay was stopped (round %u)", r[1].rounds_ok);
	CHECK(r[1].l.qp->state == IBV_QPS_ERR, "the queue pair of the relayed link must be in the error state");
	snprintf(key, sizeof(key), "relay-loss-seen-%u", me);
	oob_put(key, 1);
	/* the relay is started again: a device opened anew works through it */
	rlink_close(&r[1]);
	oob_get("relay-again", 30000);
	r[1].big = 400000;
	rlinks_open(&r[1], 1, 4);
	for (uint32_t k = 0; k < 40; k++) {
		rlinks_round(&r[1], 1, k, 0, 30000);
		rlinks_round(&r[0], 1, round++, 0, 30000);
	}
	g_ring_n = 3;
	ring_finish("ringkill", r, 2);
	for (int i = 0; i < 2; i++)
		rlink_close(&r[i]);
}

static void sc_ring_kill_relay(void)
{
	ring_setup(2, 3);
	CHECK(rdmany_route_acquire(&rdmany_link_sim) == 0, "node 2 opens as a relay");
	for (unsigned spins = 0;; spins++) {
		rdmany_route_pump();
		if ((spins & 0xFF) == 0) {
			char path[256];
			snprintf(path, sizeof(path), "%s/oob-kill-relay", g_dir);
			if (access(path, F_OK) == 0)
				_exit(0);       /* no close: as a process that dies, bursts in its queues and all */
		}
	}
}

static void sc_ring_kill_relay_again(void)
{
	oob_get("relay-loss-seen-1", 60000);
	oob_get("relay-loss-seen-3", 60000);
	ring_setup(2, 3);
	CHECK(rdmany_route_acquire(&rdmany_link_sim) == 0, "node 2 opens again");
	oob_put("relay-again", 1);
	ring_finish("ringkill", NULL, 0);
	struct rdmany_route_stats st;
	rdmany_route_get_stats(&st);
	CHECK(st.cable[0].transit_units > 0 && st.cable[1].transit_units > 0, "the new relay passed nothing on");
	rdmany_route_release();
}

/* ---- scale: limits that must hold or fail loudly (prefix scale-) ----------------------------------------------
 *
 * Engine scenarios only: they reach the transport and the route layer directly, which a program built against the
 * provider cannot (tests/rdmany/verbs/scenarios.c includes this file; there they fail at once, and they are not
 * in its list). */

#ifndef main
#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"
#include "rdmany/transport.h"

/* A backend with a control page and nothing behind it: a node with no peer slot, which records what the transport
 * writes into its HOST_STATE register, in memory shared with the scenario's process (0x100 | the value last written,
 * per node). */
#define SCALE_FAKE_NODES 40
static uint32_t *g_fake_host_state;

static int fake_open(const char *spec, struct rdmany_ep **out)
{
	struct rdmany_ep *ep = calloc(1, sizeof(*ep));

	if (!ep)
		return -ENOMEM;
	snprintf(ep->info.spec, sizeof(ep->info.spec), "%s", spec);
	ep->info.bar_size = 1u << 21;
	ep->info.dma_page = 4096;
	*out = ep;
	return 0;
}

static void fake_close(struct rdmany_ep *ep)
{
	free(ep);
}

static int fake_ctl_read32(struct rdmany_ep *ep, uint32_t off, uint32_t *v)
{
	switch (off) {
	case RDMANY_CTL_MAGIC: *v = RDMANY_CTL_MAGIC_VALUE; break;
	case RDMANY_CTL_VERSION: *v = RDMANY_CTL_VERSION_VALUE; break;
	case RDMANY_CTL_PORT: *v = (uint32_t)atoi(ep->info.spec) & 0xFF; break;
	case RDMANY_CTL_GENERATION: *v = 1; break;
	case RDMANY_CTL_LAYOUT: *v = 20u | (0u << 8) | (14u << 16); break;    /* window 2^20, no peer slot, block 2^14 */
	default: *v = 0; break;
	}
	return 0;
}

static int fake_ctl_write32(struct rdmany_ep *ep, uint32_t off, uint32_t v)
{
	int i = atoi(ep->info.spec);

	if (off == RDMANY_CTL_HOST_STATE && g_fake_host_state && i >= 0 && i < SCALE_FAKE_NODES)
		__atomic_store_n(&g_fake_host_state[i], 0x100u | v, __ATOMIC_RELAXED);
	return 0;
}

static const struct rdmany_backend_ops fake_ops = {
	.name = "scale-fake", .open = fake_open, .close = fake_close,
	.ctl_read32 = fake_ctl_read32, .ctl_write32 = fake_ctl_write32,
};
#endif

/* A process that opens many nodes and exits without closing them: the exit handler detaches every one (its
 * HOST_STATE written 0, its peers told and its registrations withdrawn). A table of sixteen used to leave the
 * seventeenth and later attached, without a word. */
static void sc_scale_nodes_exit(void)
{
#ifdef main
	CHECK(0, "an engine scenario: it does not run through the provider");
#else
	uint32_t *st = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int status = 0;
	unsigned attached = 0, detached = 0;

	CHECK(st != MAP_FAILED, "mmap");
	pid_t pid = fork();
	CHECK(pid >= 0, "fork");
	if (pid == 0) {
		g_fake_host_state = st;
		for (int i = 0; i < SCALE_FAKE_NODES; i++) {
			char spec[16];
			struct rdmany_node *n = NULL;

			snprintf(spec, sizeof(spec), "%d", i);
			CHECK(rdmany_node_open(&fake_ops, spec, &n) == 0, "node %d does not open", i);
		}
		exit(0);                        /* the nodes left open: the transport's exit handler must detach them */
	}
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "the opener failed");
	for (int i = 0; i < SCALE_FAKE_NODES; i++) {
		uint32_t v = __atomic_load_n(&st[i], __ATOMIC_RELAXED);
		attached += v != 0;
		detached += v == 0x100u;
	}
	CHECK(attached == SCALE_FAKE_NODES, "%u of %u nodes were attached", attached, SCALE_FAKE_NODES);
	CHECK(detached == SCALE_FAKE_NODES, "%u of %u nodes left open were detached at exit", detached, SCALE_FAKE_NODES);
	munmap(st, 4096);
#endif
}

/*
 * scale-header-version, scale-header-layout: port 2's library is of another release (the scenario's
 * RDMANY_TEST_HDR_VERSION or RDMANY_TEST_HDR_LAYOUT makes it write and accept another version or layout word).
 * Each end refuses the other, never misreads it: a send fails instead of completing or waiting, and the policy is
 * told once, with words that name both values (under abort the process stops there; under error the hook is told
 * once; unset, the engine alone, the send fails all the same). Port 1 binds first, so that port 2 finds 1's
 * header at its own binding and refuses before writing anything; 1 finds 2's header at its send. Port 2 sends
 * only once 1 is done, so that what 1 meets does not depend on 2's end. Before the readers checked the two
 * words, the send succeeded.
 */
static void header_refused_side(const char *ours, const char *theirs)
{
#ifdef main
	(void)ours;
	(void)theirs;
	CHECK(0, "an engine scenario: it does not run through the provider");
#else
	struct host h;
	struct link l;
	struct ibv_wc wc;
	char key[64];
	uint32_t peer = g_port == 1 ? 2 : 1;

	policy_install();
	host_open(&h);
	link_create(&l, &h, peer, 4, 4, 16);
	uint8_t *buf = page_alloc(4096);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, 4096, IBV_ACCESS_LOCAL_WRITE);
	CHECK(post_recv(&l, mr, buf + 2048, 2048, 2) == 0, "post_recv");
	if (g_port == 2) {
		key2(key, sizeof(key), "qpn", g_port, peer, 0);
		oob_put(key, l.qp->qp_num);
		oob_get("hdr-bound-1", 20000);
		nap_ms(50);                     /* 1's header applied in this end's memory (a cable's helper: 1 ms) */
	}
	CHECK(link_connect(&l, 0) == 0, "the binding itself succeeds: the refusal is the channel's");
	if (g_port == 1) {
		oob_put("hdr-bound-1", 1);
		oob_get("hdr-bound-2", 20000);
		nap_ms(50);
	} else {
		oob_put("hdr-bound-2", 1);
		oob_get(policy_abort() ? "qp-failed-1" : "hdr-done-1", 20000);
	}
	if (policy_abort())
		policy_stop_expected();
	fill(buf, 100, 1);
	CHECK(post_send(&l, mr, buf, 100, 1) == 0, "post_send");
	CHECK(poll_one(&l, &wc, 10000) == 1, "no completion in 10 s: a send toward a peer of another release must fail");
	CHECK(wc.status != IBV_WC_SUCCESS && wc.wr_id == 1, "a send toward a peer of another release: status %d, wr_id %llu",
	      wc.status, (unsigned long long)wc.wr_id);
	policy_told_check(1, 0);
	if (policy_error())
		CHECK(strstr(g_qp_told_why, "another release") && strstr(g_qp_told_why, ours) &&
		      strstr(g_qp_told_why, theirs), "the policy was told \"%s\", not both values (%s, %s)", g_qp_told_why,
		      ours, theirs);
	if (g_port == 1)
		oob_put("hdr-done-1", 1);
	ibv_dereg_mr(mr);
	link_destroy(&l);
	host_close(&h);
#endif
}

static void sc_scale_hdr_version(void)
{
	header_refused_side(g_port == 1 ? "version 1" : "version 2", g_port == 1 ? "version 2" : "version 1");
}

static void sc_scale_hdr_layout(void)
{
	header_refused_side(g_port == 1 ? "0x0000077c" : "0x0000087c", g_port == 1 ? "0x0000087c" : "0x0000077c");
}

/* The route layer's members (RDMANY_NODES): forty nodes, this one among them, give a virtual link per cable to each
 * of the 39 others (a table of sixteen kept fifteen, the rest dropped without a word); a list with an entry that is
 * no node number is refused with a line, not read as far as it goes. The links are only listed, not opened. */
static void sc_scale_route_nodes(void)
{
#ifdef main
	CHECK(0, "an engine scenario: it does not run through the provider");
#else
	static char specs[512][RDMANY_SPEC_MAX];
	char env[256], nodes[256];
	int len = 0, n, seen40 = 0, seen17 = 0;

	snprintf(env, sizeof(env), "%s:10,11", g_dir);           /* two cables */
	setenv("RDMANY_SIM", env, 1);
	setenv("RDMANY_NODE", "1", 1);
	for (int k = 1; k <= 40; k++)
		len += snprintf(nodes + len, sizeof(nodes) - (size_t)len, "%s%d", k > 1 ? "," : "", k);
	setenv("RDMANY_NODES", nodes, 1);
	n = rdmany_backend_sim_route.enumerate(specs, 512);
	CHECK(n == 2 * 39, "%d virtual links listed for two cables and 39 other nodes, not 78", n);
	for (int i = 0; i < n; i++) {
		seen40 += !strcmp(specs[i], "c0n40") || !strcmp(specs[i], "c1n40");
		seen17 += !strcmp(specs[i], "c0n17") || !strcmp(specs[i], "c1n17");
	}
	CHECK(seen40 == 2 && seen17 == 2, "nodes 17 and 40 are not listed on both cables");
	/* an entry that is not a node number: nothing listed (and a line), where the list used to be read up to it */
	setenv("RDMANY_NODES", "1,2,300,4", 1);
	CHECK(rdmany_backend_sim_route.enumerate(specs, 512) == 0, "a list with node 300 must be refused");
	setenv("RDMANY_NODES", "1,2,x,4", 1);
	CHECK(rdmany_backend_sim_route.enumerate(specs, 512) == 0, "a list with 'x' must be refused");
	/* repeated numbers and this node's own are left out without a word, as before */
	setenv("RDMANY_NODES", "1,2,2,3,1", 1);
	CHECK(rdmany_backend_sim_route.enumerate(specs, 512) == 2 * 2, "nodes 2 and 3 on two cables");
#endif
}

/*
 * scale-peer-slots: twenty endpoints on one write window (the simulation's control page announces 19 peer slots
 * each; the library took at most 7). Port 1 binds one queue pair to each of the 19 others, all of them endpoints of
 * the second process (19 devices in one process: the engine's own list held 16). Every pair carries a message each
 * way, payload checked.
 */
#define SLOTS_N 20
static void sc_scale_slots_a(void)
{
	struct host h;
	struct link l[SLOTS_N - 1];
	struct ibv_wc wc;
	uint8_t *buf = page_alloc((SLOTS_N - 1) * 8192);

	host_open(&h);
	struct ibv_mr *mr = ibv_reg_mr(h.pd, buf, (SLOTS_N - 1) * 8192, IBV_ACCESS_LOCAL_WRITE);
	CHECK(mr != NULL, "reg_mr");
	for (int i = 0; i < SLOTS_N - 1; i++) {
		link_create(&l[i], &h, (uint32_t)(i + 2), 4, 4, 8);
		CHECK(post_recv(&l[i], mr, buf + 8192 * i + 4096, 4096, 2) == 0, "post_recv toward port %d", i + 2);
	}
	for (int i = 0; i < SLOTS_N - 1; i++)
		CHECK(link_connect(&l[i], 0) == 0, "binding toward port %d (peer slot %d)", i + 2, i);
	for (int i = 0; i < SLOTS_N - 1; i++) {
		fill(buf + 8192 * i, 300, 1000u + (uint32_t)i);
		CHECK(post_send(&l[i], mr, buf + 8192 * i, 300, 1) == 0, "post_send toward port %d", i + 2);
	}
	for (int i = 0; i < SLOTS_N - 1; i++)
		for (int k = 0; k < 2; k++) {
			CHECK(poll_one(&l[i], &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "port %d: completion %d, status %d",
			      i + 2, k, wc.status);
			if (wc.wr_id == 2)
				CHECK(wc.byte_len == 300 && same(buf + 8192 * i + 4096, 300, 2000u + (uint32_t)i),
				      "the message from port %d", i + 2);
		}
	oob_put("slots-done-1", 1);
	oob_get("slots-done-2", 20000);
	for (int i = 0; i < SLOTS_N - 1; i++)
		link_destroy(&l[i]);
	ibv_dereg_mr(mr);
	host_close(&h);
}

static void sc_scale_slots_b(void)
{
	char env[256];
	int len = snprintf(env, sizeof(env), "%s:", g_dir), n = 0;
	struct host h[SLOTS_N - 1];
	struct link l[SLOTS_N - 1];
	struct ibv_mr *mr[SLOTS_N - 1];
	struct ibv_wc wc;
	uint8_t *buf = page_alloc((SLOTS_N - 1) * 8192);

	for (int p = 2; p <= SLOTS_N; p++)
		len += snprintf(env + len, sizeof(env) - (size_t)len, "%s%d", p > 2 ? "," : "", p);
	setenv("RDMANY_SIM", env, 1);          /* this process owns ports 2 to 20 */
	struct ibv_device **list = ibv_get_device_list(&n);
	CHECK(list && n == SLOTS_N - 1, "%d devices listed for the %d ports of this process", n, SLOTS_N - 1);
	for (int i = 0; i < SLOTS_N - 1; i++) {
		struct ibv_port_attr pa;

		g_port = (uint32_t)(i + 2);
		h[i].ctx = ibv_open_device(list[i]);
		CHECK(h[i].ctx != NULL, "open %s: %s", ibv_get_device_name(list[i]), strerror(errno));
		h[i].pd = ibv_alloc_pd(h[i].ctx);
		CHECK(ibv_query_port(h[i].ctx, 1, &pa) == 0 && pa.lid == g_port + 1, "device %d is not port %u", i, g_port);
		CHECK(ibv_query_gid(h[i].ctx, 1, 1, &h[i].gid) == 0, "query_gid");
		mr[i] = ibv_reg_mr(h[i].pd, buf + 8192 * i, 8192, IBV_ACCESS_LOCAL_WRITE);
		link_create(&l[i], &h[i], 1, 4, 4, 8);
		CHECK(post_recv(&l[i], mr[i], buf + 8192 * i + 4096, 4096, 2) == 0, "post_recv");
	}
	ibv_free_device_list(list);
	for (int i = 0; i < SLOTS_N - 1; i++) {
		g_port = (uint32_t)(i + 2);
		CHECK(link_connect(&l[i], 0) == 0, "binding of port %u toward port 1", g_port);
	}
	for (int i = 0; i < SLOTS_N - 1; i++) {
		fill(buf + 8192 * i, 300, 2000u + (uint32_t)i);
		CHECK(post_send(&l[i], mr[i], buf + 8192 * i, 300, 1) == 0, "post_send");
	}
	for (int i = 0; i < SLOTS_N - 1; i++)
		for (int k = 0; k < 2; k++) {
			g_port = (uint32_t)(i + 2);
			CHECK(poll_one(&l[i], &wc, 10000) == 1 && wc.status == IBV_WC_SUCCESS, "completion %d, status %d", k,
			      wc.status);
			if (wc.wr_id == 2)
				CHECK(wc.byte_len == 300 && same(buf + 8192 * i + 4096, 300, 1000u + (uint32_t)i),
				      "the message from port 1");
		}
	g_port = 2;
	oob_put("slots-done-2", 1);
	oob_get("slots-done-1", 20000);
	for (int i = 0; i < SLOTS_N - 1; i++) {
		link_destroy(&l[i]);
		ibv_dereg_mr(mr[i]);
		host_close(&h[i]);
	}
}

/* scale-max-qp: the device's max_qp is what it holds: exactly that many queue pairs are made, the next is refused with
 * ENOMEM, and one destroyed makes room for one more. Through the provider the kernel's record holds it (the module's
 * RDMANY_TB_MAX_QP, device-wide: run alone on the device). Before, the engine reported 7 and made any number, and the
 * module reported 1,024 and made any number. */
static void sc_scale_max_qp(void)
{
	struct host h;
	struct ibv_device_attr da;
	struct ibv_qp_init_attr init;
	struct ibv_qp **qps;
	int n = 0;

	host_open(&h);
	CHECK(ibv_query_device(h.ctx, &da) == 0 && da.max_qp > 0, "query_device");
	struct ibv_cq *cq = ibv_create_cq(h.ctx, 16, NULL, NULL, 0);
	CHECK(cq != NULL, "create_cq");
	qps = calloc((size_t)da.max_qp + 64, sizeof(*qps));
	CHECK(qps != NULL, "out of memory");
	memset(&init, 0, sizeof(init));
	init.send_cq = cq;
	init.recv_cq = cq;
	init.cap.max_send_wr = 1;
	init.cap.max_recv_wr = 1;
	init.cap.max_send_sge = 1;
	init.cap.max_recv_sge = 1;
	init.qp_type = IBV_QPT_UC;
	errno = 0;
	while (n < da.max_qp + 64 && (qps[n] = ibv_create_qp(h.pd, &init)) != NULL)
		n++;
	CHECK(n == da.max_qp, "%d queue pairs made on a device whose max_qp is %d", n, da.max_qp);
	CHECK(errno == ENOMEM, "the queue pair past max_qp: errno %d (%s), not ENOMEM", errno, strerror(errno));
	CHECK(ibv_destroy_qp(qps[n - 1]) == 0, "destroy_qp");
	CHECK((qps[n - 1] = ibv_create_qp(h.pd, &init)) != NULL, "a queue pair destroyed must make room: %s", strerror(errno));
	for (int i = 0; i < n; i++)
		CHECK(ibv_destroy_qp(qps[i]) == 0, "destroy_qp %d", i);
	free(qps);
	CHECK(ibv_destroy_cq(cq) == 0, "destroy_cq");
	host_close(&h);
}

/* scale-devices: a glue adds devices (one per cable position, one per routed peer: provider.c) far past the sixteen
 * the table held, and a full table refuses the next one (with a line) instead of handing out nothing silently. */
static void sc_scale_devices(void)
{
#ifdef main
	CHECK(0, "an engine scenario: it does not run through the provider");
#else
	static struct ibv_device *devs[1000];
	int n = 0;

	for (; n < 1000; n++) {
		char name[32];

		snprintf(name, sizeof(name), "scale%d", n);
		if (!(devs[n] = rdmany_verbs_device_add(&rdmany_backend_shm, "1", name)))
			break;
	}
	CHECK(n >= 32 + 256 && n < 1000, "%d devices added: at least 288 must fit (32 cable positions and 256 routed "
	      "peers), and a full table must refuse", n);
	for (int i = 0; i < n; i++)
		rdmany_verbs_device_del(devs[i]);
	CHECK((devs[0] = rdmany_verbs_device_add(&rdmany_backend_shm, "1", "scale-again")) != NULL, "the table must have room again");
	rdmany_verbs_device_del(devs[0]);
#endif
}

/* ---- runner -------------------------------------------------------------------------------- */

struct proc {
	uint32_t port;
	void (*fn)(void);
};

#define MAX_PROCS 6
#define SC_FAIL   1                     /* the scenario must fail */
#define SC_NAMED  2                     /* run only when named on the command line */
#define SC_CABLE  4                     /* a cable backend only (RDMANY_TEST_BACKEND set): skipped, with a line, elsewhere */

struct scenario {
	const char *name;
	const char *group;
	const char *env;                    /* "NAME=value" forced for this scenario, or NULL */
	int flags;
	struct proc procs[MAX_PROCS];
};

static const struct scenario scenarios[] = {
	{ "order", "1,2", NULL, 0, { { 1, sc_order_a }, { 2, sc_order_b } } },
	{ "backpressure", "1,2", NULL, 0, { { 1, sc_backpressure_a }, { 2, sc_backpressure_b } } },
	{ "wrap", "1,2", NULL, 0, { { 1, sc_wrap_a }, { 2, sc_wrap_b } } },
	{ "wrap-small-arena", "1,2", "RDMANY_BOUNCE_LOG2=16", 0, { { 1, sc_wrap_a }, { 2, sc_wrap_b } } },
	{ "limits", "1,2", NULL, 0, { { 1, sc_limits_a }, { 2, sc_limits_b } } },
	{ "peer-closes", "1,2", NULL, 0, { { 1, sc_closes_a }, { 2, sc_closes_b } } },
	{ "peer-closes-quiet", "1,2", NULL, 0, { { 1, sc_closes_quiet_a }, { 2, sc_closes_quiet_b } } },
	/* a peer that closed in order, and this end's sends, under the provider's policies (see closes_policy_a) */
	{ "peer-closes-send-after", "1,2", NULL, SC_NAMED,
	  { { 1, sc_closes_send_after_a }, { 2, sc_closes_send_after_b } } },
	{ "peer-closes-send-after-reliable", "1,2", NULL, SC_NAMED,
	  { { 1, sc_closes_send_after_rc_a }, { 2, sc_closes_send_after_rc_b } } },
	{ "peer-closes-send-waiting", "1,2", NULL, SC_NAMED,
	  { { 1, sc_closes_send_waiting_a }, { 2, sc_closes_send_waiting_b } } },
	{ "peer-closes-sent-not-taken", "1,2", NULL, SC_NAMED,
	  { { 1, sc_closes_untaken_a }, { 2, sc_closes_untaken_b } } },
	{ "peer-closes-no-send", "1,2", NULL, SC_NAMED, { { 1, sc_closes_no_send_a }, { 2, sc_closes_no_send_b } } },
	/* a peer that destroyed its queue pair in order, its process alive or ending, and this end's next posts after a
	 * pause (see qp_closed_a) */
	{ "peer-destroys-qp-then-send", "1,2", NULL, SC_NAMED, { { 1, sc_qpc_send_a }, { 2, sc_qpc_send_b } } },
	{ "peer-destroys-qp-ends-then-send", "1,2", NULL, SC_NAMED,
	  { { 1, sc_qpc_ends_send_a }, { 2, sc_qpc_ends_send_b } } },
	{ "peer-destroys-qp-then-send-reliable", "1,2", NULL, SC_NAMED,
	  { { 1, sc_qpc_send_rc_a }, { 2, sc_qpc_send_rc_b } } },
	{ "peer-destroys-qp-then-recv", "1,2", NULL, SC_NAMED, { { 1, sc_qpc_recv_a }, { 2, sc_qpc_recv_b } } },
	{ "peer-destroys-qp-ends-then-recv", "1,2", NULL, SC_NAMED,
	  { { 1, sc_qpc_ends_recv_a }, { 2, sc_qpc_ends_recv_b } } },
	{ "peer-sends-eager-destroys-qp", "1,2", "RDMANY_EAGER=2", SC_NAMED,
	  { { 1, sc_eager_left_a }, { 2, sc_eager_left_b } } },
	{ "pingpong-end-reliable", "1,2", "RDMANY_QUIET_CLOSE=1", SC_NAMED,
	  { { 1, sc_pingpong_end_a }, { 2, sc_pingpong_end_b } } },
	{ "pingpong-end-reliable-no-repost", "1,2", "RDMANY_QUIET_CLOSE=1", SC_NAMED,
	  { { 1, sc_pingpong_end_norepost_a }, { 2, sc_pingpong_end_b } } },
	{ "pingpong-end-unreliable", "1,2", "RDMANY_QUIET_CLOSE=1", SC_NAMED,
	  { { 1, sc_pingpong_end_uc_a }, { 2, sc_pingpong_end_uc_b } } },
	{ "peer-closes-while-recv-waited", "1,2", NULL, SC_NAMED, { { 1, sc_recv_waited_a }, { 2, sc_recv_waited_b } } },
	{ "peer-killed", "1,2", NULL, 0, { { 1, sc_killed_a }, { 2, sc_killed_b } } },
	{ "peer-restart", "1,2", NULL, 0, { { 1, sc_restart_a }, { 2, sc_restart_b }, { 2, sc_restart_c } } },
	/* ISS-067: the new process writes no header at open and binds only once the survivor is flushed, so the
	 * survivor must learn of the restart from its own link (backend_link.c voids the earlier header). Cables
	 * only: the card's manager knows no session, a peer replaced before the survivor's once-a-second look
	 * reads present and registered, and only the new process's header tells the survivor, which the card's
	 * bring-up at open writes at once (the manager knows the peer at once there) and this scenario withholds:
	 * it cannot pass there, by construction. */
	{ "peer-restart-late", "1,2", NULL, SC_CABLE,
	  { { 1, sc_restart_late_a }, { 2, sc_restart_b }, { 2, sc_restart_late_c } } },
	/* ISS-067: the survivor's new queue pair is bound and ready to send after it learnt of the loss and before
	 * the new process's header can arrive; it must live when that header comes (peer_forget) */
	{ "peer-restart-reconnect-first", "1,2", NULL, 0,
	  { { 1, sc_reconnect_first_a }, { 2, sc_restart_b }, { 2, sc_reconnect_first_c } } },
	/* links that cannot tell that the peer's process is gone (the kernel's lanes, a Mac's cable): the peer is
	 * found lost only by the keep-alive's silence, and the link must be kept for the peer's next process; and a
	 * peer stopped, not gone, for longer than that (see "a peer lost in silence") */
	{ "peer-lost-silent", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_silent_a }, { 2, sc_restart_b }, { 2, sc_silent_c } } },
	{ "peer-stopped-silent", "1,2", NULL, SC_CABLE | SC_NAMED, { { 1, sc_stopped_a }, { 2, sc_stopped_b } } },
	{ "peer-mute-pending", "1,2", NULL, SC_CABLE | SC_NAMED, { { 1, sc_mute_a }, { 2, sc_mute_b } } },
	/* port 1 a position that may not send first: nothing toward a peer that left until it says hello; and one that
	 * may, as it was (see "a position that may not send first") */
	{ "quiet-after-bye", "1,2", NULL, SC_CABLE | SC_NAMED, { { 1, sc_quiet_bye_a }, { 2, sc_quiet_bye_b } } },
	{ "quiet-after-bye-send-first", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_quiet_bye_sf_a }, { 2, sc_quiet_bye_b } } },
	{ "quiet-after-kill", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_quiet_kill_a }, { 2, sc_restart_b }, { 2, sc_quiet_kill_c } } },
	{ "quiet-after-silence", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_quiet_silence_a }, { 2, sc_quiet_silence_b } } },
	{ "raw-hello-lookalike", "1,2", "RDMANY_LINK_ZC=4", SC_CABLE | SC_NAMED,
	  { { 1, sc_lookalike_a }, { 2, sc_lookalike_b } } },
	/* what a peer may write (see there): a later process of the peer, after the first one left in order or was killed */
	{ "win-session", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_win_session_a }, { 2, sc_win_session_b }, { 2, sc_win_session_c } } },
	{ "win-session-killed", "1,2", NULL, SC_CABLE | SC_NAMED,
	  { { 1, sc_win_session_a }, { 2, sc_win_session_killed_b }, { 2, sc_win_session_c } } },
	/* the same peer, into a receive's place after it completed, and around the one open */
	{ "win-stray", "1,2", NULL, SC_CABLE | SC_NAMED, { { 1, sc_win_stray_a }, { 2, sc_win_stray_b } } },
	/* a peer's messages where it was offered them: whole, nothing dropped */
	{ "win-legit", "1,2", NULL, SC_CABLE | SC_NAMED, { { 1, sc_win_legit_a }, { 2, sc_win_legit_b } } },
	{ "reliable", "1,2", NULL, 0, { { 1, sc_reliable_a }, { 2, sc_reliable_b } } },
	/* port 2's library as an older one: it does not announce that it acknowledges */
	{ "reliable-old-peer", "1,2", "RDMANY_TEST_NO_TAKEN=2", 0, { { 1, sc_reliable_old_a }, { 2, sc_reliable_old_b } } },
	{ "peer-never-comes", "1,2", NULL, 0, { { 1, sc_never_rc_a }, { 2, sc_never_b } } },
	{ "peer-never-comes-unreliable", "1,2", NULL, 0, { { 1, sc_never_uc_a }, { 2, sc_never_b } } },
	{ "seven-queue-pairs", "1,2", NULL, 0, { { 1, sc_seven_a }, { 2, sc_seven_b } } },
	{ "eighth-qp-no-leak", "1,2", "RDMANY_PROF=1", SC_NAMED, { { 1, sc_eighth_a }, { 2, sc_eighth_b } } },
	{ "two-threads", "1,2", NULL, 0, { { 1, sc_threads_a }, { 2, sc_threads_b } } },
	{ "mesh-of-three", "1,2,3", NULL, 0, { { 1, mesh_side }, { 2, mesh_side }, { 3, mesh_side } } },
	/* the card's three-port run: the Mac (1) with a Linux host on each of 2 and 3 */
	{ "mesh-mac-and-linux", "1,2,3", "RDMANY_SIM_CAPS=1:mac1", 0,
	  { { 1, mesh_side }, { 2, mesh_side }, { 3, mesh_side } } },
	/* two uplinks of one host (2 and 3) toward the Mac (1): ABI 1 driver, then ABI 2 */
	{ "two-uplinks", "1,2,3", "RDMANY_SIM_CAPS=1:mac1", 0,
	  { { 1, sc_uplinks_mac }, { 2, sc_uplinks_dual } } },
	{ "two-uplinks-abi2", "1,2,3", "RDMANY_SIM_CAPS=1:mac2", 0,
	  { { 1, sc_uplinks_mac }, { 2, sc_uplinks_dual } } },
	/* the model must catch a transport that does not fence: this one has to fail */
	{ "no-fence-is-caught", "1,2", "RDMANY_SIM_DROP_FENCE=1", SC_FAIL, { { 1, sc_order_small_a }, { 2, sc_order_small_b } } },
	/* routed links (backend sim-route): a process is a node, the port column is its number */
	{ "ring3-all-paths", "11,20,21,30,31,10", NULL, SC_NAMED, { { 1, sc_ring3 }, { 2, sc_ring3 }, { 3, sc_ring3 } } },
	{ "ring4-opposite", "11,20,21,30,31,40,41,10", NULL, SC_NAMED,
	  { { 1, sc_ring4 }, { 2, sc_ring4 }, { 3, sc_ring4 }, { 4, sc_ring4 } } },
	{ "ring5-two-hop", "11,20,21,30,31,40,41,50,51,10", NULL, SC_NAMED,
	  { { 1, sc_ring5 }, { 2, sc_ring5 }, { 3, sc_ring5 }, { 4, sc_ring5 }, { 5, sc_ring5 } } },
	{ "ring-order-relayed", "11,20,21,30,31,10", NULL, SC_NAMED, { { 1, sc_ring_order }, { 2, sc_ring_order }, { 3, sc_ring_order } } },
	{ "ring-one-cable", "11,20", "RDMANY_CONNECT_TIMEOUT_MS=700", SC_NAMED, { { 1, sc_ring_one_cable }, { 2, sc_ring_one_cable } } },
	{ "ring-beacons", "11,20,21,30,31,40,41,10", NULL, SC_NAMED,
	  { { 1, sc_ring_beacons }, { 2, sc_ring_beacons }, { 3, sc_ring_beacons }, { 4, sc_ring_beacons } } },
	{ "ring-relay-killed", "11,20,21,30,31,10", NULL, SC_NAMED,
	  { { 1, sc_ring_kill_end }, { 3, sc_ring_kill_end }, { 2, sc_ring_kill_relay }, { 2, sc_ring_kill_relay_again } } },
	/* scale: limits that must hold or fail loudly (engine only; run once by run.sh, whatever the backend) */
	{ "scale-nodes-detached-at-exit", "1", NULL, SC_NAMED, { { 1, sc_scale_nodes_exit } } },
	/* port 2 as another release of the library: another header version, another layout (eight channel slots) */
	{ "scale-header-version", "1,2", "RDMANY_TEST_HDR_VERSION=2:2", SC_NAMED,
	  { { 1, sc_scale_hdr_version }, { 2, sc_scale_hdr_version } } },
	{ "scale-header-layout", "1,2", "RDMANY_TEST_HDR_LAYOUT=2:0x87c", SC_NAMED,
	  { { 1, sc_scale_hdr_layout }, { 2, sc_scale_hdr_layout } } },
	{ "scale-route-nodes", "10,20,11,21", NULL, SC_NAMED, { { 1, sc_scale_route_nodes } } },
	{ "scale-peer-slots", "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20", "RDMANY_SIM_WINDOW_LOG2=20", SC_NAMED,
	  { { 1, sc_scale_slots_a }, { 2, sc_scale_slots_b } } },
	{ "scale-devices", "1", NULL, SC_NAMED, { { 1, sc_scale_devices } } },
	{ "scale-max-qp", "1,2", NULL, SC_NAMED, { { 1, sc_scale_max_qp } } },
};

/* A process of the scenario ended. 1: it had said that its policy would stop it (policy_stop_expected) and it ended
 * as such a stop ends, by SIGABRT (the provider's abort() on Linux) or with POLICY_EXIT (the test's hook, and the
 * provider where a system exits), which is its success; -1: it had said so and ended otherwise, a failure; 0: it had
 * not said so. */
static int policy_stop_seen(const struct scenario *sc, uint32_t port, pid_t pid, int status)
{
	char key[64];

	snprintf(key, sizeof(key), "stop-expected-%d", (int)pid);
	if (!oob_exists(key))
		return 0;
	if ((WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) || (WIFEXITED(status) && WEXITSTATUS(status) == POLICY_EXIT)) {
		printf("  the process of port %u in %s was stopped by its policy, as the scenario expects (%s)\n", port, sc->name,
		       WIFSIGNALED(status) ? "SIGABRT" : "its status");
		return 1;
	}
	fprintf(stderr, "  the process of port %u in %s was to be stopped by its policy, and ended otherwise (%s %d)\n", port,
		sc->name, WIFSIGNALED(status) ? "signal" : "status", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
	return -1;
}

static int run_scenario(const struct scenario *sc)
{
	pid_t pids[MAX_PROCS] = { 0 };
	int failed = 0, n = 0, expect_fail = sc->flags & SC_FAIL;
	uint64_t t0 = now_ms();

	/* RDMANY_TEST_DIR: where the fabric directories go (default a tmpfs) */
	const char *base = getenv("RDMANY_TEST_DIR");
	if (!base || !*base)
		base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
	snprintf(g_dir, sizeof(g_dir), "%s/rdmany-test-%d-%s", base, (int)getpid(), sc->name);
	mkdir(g_dir, 0700);
	for (int i = 0; i < MAX_PROCS && sc->procs[i].fn; i++, n++) {
		pids[i] = fork();
		if (pids[i] == 0) {
			char env[256];
			g_port = sc->procs[i].port;
			snprintf(env, sizeof(env), "%s:%u", g_dir, g_port);
			setenv("RDMANY_SIM", env, 1);
			setenv("RDMANY_SIM_GROUP", sc->group, 1);
			/* RDMANY_TEST_BACKEND=sim: the same scenarios over the simulated cable */
			const char *be = getenv("RDMANY_TEST_BACKEND");
			setenv("RDMANY_BACKEND", be && *be ? be : "shm", 1);
			if (be && !strcmp(be, "sim-route")) {
				/* the two-host scenarios over a routed link: the ports are the node numbers */
				char num[16];
				snprintf(num, sizeof(num), "%u", g_port);
				setenv("RDMANY_NODE", num, 1);
				setenv("RDMANY_NODES", sc->group, 1);
			}
			if (sc->env) {
				char copy[128];
				snprintf(copy, sizeof(copy), "%s", sc->env);
				char *eq = strchr(copy, '=');
				*eq = 0;
				setenv(copy, eq + 1, 1);
			}
			if (expect_fail)
				if (!freopen("/dev/null", "w", stderr))
					_exit(9);
			sc->procs[i].fn();
			_exit(0);
		}
	}
	for (int i = 0; i < n; i++) {
		int status = 0, stopped = 0;
		pid_t pid = waitpid(-1, &status, 0);    /* in any order: a dead peer must not stay a zombie */
		for (int k = 0; k < n && pid > 0; k++)
			if (pids[k] == pid)
				stopped = policy_stop_seen(sc, sc->procs[k].port, pid, status);
		if (stopped > 0)
			continue;
		if (pid > 0 && WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL)
			fprintf(stderr, "  a process of %s died on signal %d\n", sc->name, WTERMSIG(status));
		if (pid > 0 && (stopped < 0 || !WIFEXITED(status) || WEXITSTATUS(status))) {
			if (!failed)
				/* one side failed: the others would wait for it until their timeouts */
				for (int k = 0; k < n; k++)
					if (pids[k] != pid)
						kill(pids[k], SIGKILL);
			failed++;
		}
	}
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_dir);
	if (system(cmd))
		failed++;
	int ok = expect_fail ? failed > 0 : failed == 0;
	printf("%-22s %s (%llu ms)%s\n", sc->name, ok ? "ok" : "FAILED", (unsigned long long)(now_ms() - t0),
	       expect_fail ? "  [failure expected and seen]" : "");
	fflush(stdout);
	return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
	int failures = 0;
#if defined(__linux__)
	const char *slack = getenv("RDMANY_TEST_TIMER_SLACK_NS");

	if (slack && *slack && prctl(PR_SET_TIMERSLACK, strtoul(slack, NULL, 0), 0, 0, 0))
		perror("test_verbs: RDMANY_TEST_TIMER_SLACK_NS (prctl)");
#endif
	for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		int wanted = argc < 2 && !(scenarios[i].flags & SC_NAMED);
		for (int a = 1; a < argc; a++)
			wanted |= !strcmp(argv[a], scenarios[i].name);
		/* without the write-combining model a missing fence cannot be seen */
		const char *model = getenv("RDMANY_SIM_MODEL");
		if ((scenarios[i].flags & SC_FAIL) && model && !strcmp(model, "none"))
			wanted = 0;
		const char *be = getenv("RDMANY_TEST_BACKEND");
		if (wanted && (scenarios[i].flags & SC_CABLE) && (!be || !*be || !strcmp(be, "shm"))) {
			printf("%-22s skipped (a cable backend's scenario: RDMANY_TEST_BACKEND is not set)\n", scenarios[i].name);
			wanted = 0;
		}
		if (wanted)
			failures += run_scenario(&scenarios[i]);
	}
	printf(failures ? "test_verbs: %d scenario(s) FAILED\n" : "test_verbs: all scenarios ok\n", failures);
	return failures != 0;
}
