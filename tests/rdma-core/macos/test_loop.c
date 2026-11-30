/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_loop: the data path of the ported libibverbs over the loop test
 * provider, in one process: a queue pair on loop0 and one on loop1,
 * connected; 1,000 messages each way, of sizes from 1 byte to 1 MiB with a
 * checked pattern and a guard byte after each, every completion polled and
 * checked; then the same with RC queue pairs; then sends posted before
 * their receives (kept in order), and inline sends whose buffer is
 * overwritten as soon as ibv_post_send() returns.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "check.h"

#define MSG_MAX (1024 * 1024)
#define MESSAGES 1000
#define PATTERN_SHIFT 251	/* a prime: consecutive messages differ */
#define GUARD 0xa5
#define POISON 0xee
#define INLINE_MAX 256
#define EARLY 4			/* sends posted before their receives */
#define EARLY_SLOT (64 * 1024)

struct side {
	const char *name;
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	unsigned char *sbuf;
	unsigned char *rbuf;		/* MSG_MAX + 1: room for the guard */
	struct ibv_mr *smr;
	struct ibv_mr *rmr;
};

static const uint32_t sizes[] = {
	1, 2, 3, 7, 8, 15, 16, 63, 64, 65, 255, 256, 257, 1000, 1023, 1024,
	4095, 4096, 4097, 8192, 16383, 16384, 65535, 65536, 65537, 100000,
	262144, 524287, 524288, 1048575, 1048576,
};

static unsigned char *pattern;	/* MSG_MAX + PATTERN_SHIFT bytes */

static void make_pattern(void)
{
	uint32_t x = 2463534242u;
	size_t i;

	pattern = malloc(MSG_MAX + PATTERN_SHIFT);
	CHECK(pattern);
	for (i = 0; i < MSG_MAX + PATTERN_SHIFT; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		pattern[i] = x >> 24;
	}
}

static const unsigned char *pattern_of(unsigned int seq)
{
	return pattern + seq % PATTERN_SHIFT;
}

static void open_side(struct side *s, struct ibv_device **list,
		      const char *name)
{
	struct ibv_device *dev = find_device(list, name);

	CHECK(dev);
	s->name = name;
	s->ctx = ibv_open_device(dev);
	CHECK(s->ctx);
	s->pd = ibv_alloc_pd(s->ctx);
	CHECK(s->pd);
	s->cq = ibv_create_cq(s->ctx, 256, NULL, NULL, 0);
	CHECK(s->cq);
	s->sbuf = malloc(MSG_MAX);
	s->rbuf = malloc(MSG_MAX + 1);
	CHECK(s->sbuf && s->rbuf);
	s->smr = ibv_reg_mr(s->pd, s->sbuf, MSG_MAX, IBV_ACCESS_LOCAL_WRITE);
	CHECK(s->smr);
	s->rmr = ibv_reg_mr(s->pd, s->rbuf, MSG_MAX + 1,
			    IBV_ACCESS_LOCAL_WRITE);
	CHECK(s->rmr);
	CHECK(s->smr->addr == s->sbuf && s->smr->length == MSG_MAX);
	CHECK(s->smr->pd == s->pd && s->smr->context == s->ctx);
	CHECK(s->smr->lkey != s->rmr->lkey);
}

static void close_side(struct side *s)
{
	CHECK_RC(ibv_dereg_mr(s->smr));
	CHECK_RC(ibv_dereg_mr(s->rmr));
	CHECK_RC(ibv_destroy_cq(s->cq));
	CHECK_RC(ibv_dealloc_pd(s->pd));
	CHECK_RC(ibv_close_device(s->ctx));
	free(s->sbuf);
	free(s->rbuf);
}

static void create_qp(struct side *s, enum ibv_qp_type type)
{
	struct ibv_qp_init_attr init = {
		.send_cq = s->cq,
		.recv_cq = s->cq,
		.cap = {
			.max_send_wr = 16,
			.max_recv_wr = 16,
			.max_send_sge = 1,
			.max_recv_sge = 1,
			.max_inline_data = INLINE_MAX,
		},
		.qp_type = type,
		.qp_context = s,
	};

	s->qp = ibv_create_qp(s->pd, &init);
	CHECK(s->qp);
	CHECK(s->qp->qp_type == type && s->qp->state == IBV_QPS_RESET);
	CHECK(s->qp->context == s->ctx && s->qp->pd == s->pd);
	CHECK(s->qp->send_cq == s->cq && s->qp->recv_cq == s->cq);
	CHECK(s->qp->qp_context == s);
	CHECK(init.cap.max_inline_data >= INLINE_MAX);
}

static void modify(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	CHECK_RC(ibv_modify_qp(qp, attr, mask));
	CHECK(qp->state == attr->qp_state);
}

/* Both queue pairs through INIT, RTR and RTS, each toward the other. */
static void connect_pair(struct side *a, struct side *b,
			 enum ibv_qp_type type)
{
	struct side *sides[2] = { a, b };
	int rc = type == IBV_QPT_RC;
	struct ibv_qp_init_attr init;
	struct ibv_qp_attr attr;
	int i;

	for (i = 0; i < 2; i++) {
		memset(&attr, 0, sizeof(attr));
		attr.qp_state = IBV_QPS_INIT;
		attr.port_num = 1;
		modify(sides[i]->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX |
		       IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
	}
	for (i = 0; i < 2; i++) {
		memset(&attr, 0, sizeof(attr));
		attr.qp_state = IBV_QPS_RTR;
		attr.path_mtu = IBV_MTU_4096;
		attr.dest_qp_num = sides[!i]->qp->qp_num;
		attr.ah_attr.dlid = 1;
		attr.ah_attr.port_num = 1;
		attr.max_dest_rd_atomic = 1;
		attr.min_rnr_timer = 12;
		modify(sides[i]->qp, &attr, IBV_QP_STATE | IBV_QP_AV |
		       IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
		       (rc ? IBV_QP_MAX_DEST_RD_ATOMIC |
			     IBV_QP_MIN_RNR_TIMER : 0));
	}
	for (i = 0; i < 2; i++) {
		memset(&attr, 0, sizeof(attr));
		attr.qp_state = IBV_QPS_RTS;
		attr.timeout = 14;
		attr.retry_cnt = 7;
		attr.rnr_retry = 7;
		attr.max_rd_atomic = 1;
		modify(sides[i]->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN |
		       (rc ? IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
			     IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC : 0));
	}
	for (i = 0; i < 2; i++) {
		CHECK_RC(ibv_query_qp(sides[i]->qp, &attr,
				      IBV_QP_STATE | IBV_QP_DEST_QPN, &init));
		CHECK(attr.qp_state == IBV_QPS_RTS);
		CHECK(attr.dest_qp_num == sides[!i]->qp->qp_num);
		CHECK(init.qp_type == type && init.send_cq == sides[i]->cq);
	}
}

static void post_recv(struct side *r, unsigned char *buf, uint32_t len,
		      uint64_t wr_id)
{
	struct ibv_sge sge = {
		.addr = (uintptr_t)buf,
		.length = len,
		.lkey = r->rmr->lkey,
	};
	struct ibv_recv_wr wr = {
		.wr_id = wr_id,
		.sg_list = &sge,
		.num_sge = 1,
	};
	struct ibv_recv_wr *bad = NULL;

	CHECK_RC(ibv_post_recv(r->qp, &wr, &bad));
}

static void post_send(struct side *s, const void *buf, uint32_t len,
		      uint64_t wr_id, unsigned int flags)
{
	struct ibv_sge sge = {
		.addr = (uintptr_t)buf,
		.length = len,
		.lkey = (flags & IBV_SEND_INLINE) ? 0 : s->smr->lkey,
	};
	struct ibv_send_wr wr = {
		.wr_id = wr_id,
		.sg_list = &sge,
		.num_sge = 1,
		.opcode = IBV_WR_SEND,
		.send_flags = IBV_SEND_SIGNALED | flags,
	};
	struct ibv_send_wr *bad = NULL;

	CHECK_RC(ibv_post_send(s->qp, &wr, &bad));
}

static void expect_send(struct side *s, uint64_t wr_id)
{
	struct ibv_wc wc;

	CHECK(wait_wc(s->cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS);
	CHECK(wc.opcode == IBV_WC_SEND);
	CHECK(wc.wr_id == wr_id);
	CHECK(wc.qp_num == s->qp->qp_num);
}

static void expect_recv(struct side *r, uint64_t wr_id, uint32_t len)
{
	struct ibv_wc wc;

	CHECK(wait_wc(r->cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS);
	CHECK(wc.opcode == IBV_WC_RECV);
	CHECK(wc.wr_id == wr_id);
	CHECK(wc.byte_len == len);
	CHECK(wc.qp_num == r->qp->qp_num);
}

static void expect_empty(struct ibv_cq *cq)
{
	struct ibv_wc wc;

	CHECK(ibv_poll_cq(cq, 1, &wc) == 0);
}

/* One message of len bytes from s to r, receive posted first. */
static void one_message(struct side *s, struct side *r, uint32_t len,
			unsigned int seq)
{
	memcpy(s->sbuf, pattern_of(seq), len);
	memset(r->rbuf, POISON, len);
	r->rbuf[len] = GUARD;

	post_recv(r, r->rbuf, MSG_MAX, seq);
	post_send(s, s->sbuf, len, seq, 0);
	expect_send(s, seq);
	expect_recv(r, seq, len);
	CHECK(!memcmp(r->rbuf, pattern_of(seq), len));
	CHECK(r->rbuf[len] == GUARD);
}

static void exchange(struct side *a, struct side *b, const char *type)
{
	uint64_t bytes = 0;
	unsigned int i;

	for (i = 0; i < MESSAGES; i++) {
		uint32_t len = sizes[i % (sizeof(sizes) / sizeof(sizes[0]))];

		one_message(a, b, len, 2 * i);
		one_message(b, a, len, 2 * i + 1);
		bytes += 2 * (uint64_t)len;
	}
	expect_empty(a->cq);
	expect_empty(b->cq);
	OK("%s: %d messages each way, 1 B to 1 MiB, %llu bytes checked",
	   type, MESSAGES, (unsigned long long)bytes);
}

/* EARLY sends from s, then their receives on r: delivered in order. */
static void sends_before_receives(struct side *s, struct side *r)
{
	unsigned int k;

	for (k = 0; k < EARLY; k++) {
		uint32_t len = 1000 + 7919 * k;

		memcpy(s->sbuf + k * EARLY_SLOT, pattern_of(100 + k), len);
		post_send(s, s->sbuf + k * EARLY_SLOT, len, 100 + k, 0);
	}
	expect_empty(r->cq);
	for (k = 0; k < EARLY; k++) {
		memset(r->rbuf + k * EARLY_SLOT, POISON, EARLY_SLOT);
		post_recv(r, r->rbuf + k * EARLY_SLOT, EARLY_SLOT, 200 + k);
	}
	for (k = 0; k < EARLY; k++) {
		uint32_t len = 1000 + 7919 * k;

		expect_recv(r, 200 + k, len);
		CHECK(!memcmp(r->rbuf + k * EARLY_SLOT, pattern_of(100 + k),
			      len));
	}
	for (k = 0; k < EARLY; k++)
		expect_send(s, 100 + k);
	expect_empty(s->cq);
	expect_empty(r->cq);
	OK("%d sends posted before their receives, delivered in order",
	   EARLY);
}

/* Inline sends posted before the receive, from a buffer then cleared. */
static void inline_sends(struct side *s, struct side *r)
{
	static const uint32_t lens[] = { 1, 17, 64, 200, INLINE_MAX };
	unsigned char tmp[INLINE_MAX];
	struct ibv_send_wr *bad = NULL;
	struct ibv_send_wr wr;
	struct ibv_sge sge;
	unsigned int k;

	for (k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
		memcpy(tmp, pattern_of(300 + k), lens[k]);
		post_send(s, tmp, lens[k], 300 + k, IBV_SEND_INLINE);
		memset(tmp, 0, sizeof(tmp));
		memset(r->rbuf, POISON, INLINE_MAX);
		post_recv(r, r->rbuf, MSG_MAX, 400 + k);
		expect_recv(r, 400 + k, lens[k]);
		expect_send(s, 300 + k);
		CHECK(!memcmp(r->rbuf, pattern_of(300 + k), lens[k]));
	}

	/* More than max_inline_data: refused, and bad_wr names it. */
	sge = (struct ibv_sge){ .addr = (uintptr_t)s->sbuf,
				.length = INLINE_MAX + 1 };
	wr = (struct ibv_send_wr){ .wr_id = 500, .sg_list = &sge,
				   .num_sge = 1, .opcode = IBV_WR_SEND,
				   .send_flags = IBV_SEND_SIGNALED |
						 IBV_SEND_INLINE };
	CHECK(ibv_post_send(s->qp, &wr, &bad) != 0);
	CHECK(bad == &wr);
	expect_empty(s->cq);
	expect_empty(r->cq);
	OK("inline sends of 1 to %d bytes, buffer reused at once; %d refused",
	   INLINE_MAX, INLINE_MAX + 1);
}

static void destroy_pair(struct side *a, struct side *b)
{
	CHECK_RC(ibv_destroy_qp(a->qp));
	CHECK_RC(ibv_destroy_qp(b->qp));
}

int main(void)
{
	struct ibv_device **list;
	struct side a, b;

	test_start("test_loop");
	make_pattern();

	list = ibv_get_device_list(NULL);
	CHECK(list);
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	open_side(&a, list, "loop0");
	open_side(&b, list, "loop1");
	ibv_free_device_list(list);
	OK("loop0 and loop1 opened, PD, CQ and two regions each");

	create_qp(&a, IBV_QPT_UC);
	create_qp(&b, IBV_QPT_UC);
	connect_pair(&a, &b, IBV_QPT_UC);
	OK("UC: QP %u on loop0 and QP %u on loop1 connected", a.qp->qp_num,
	   b.qp->qp_num);
	exchange(&a, &b, "UC");
	sends_before_receives(&a, &b);
	inline_sends(&b, &a);
	destroy_pair(&a, &b);

	create_qp(&a, IBV_QPT_RC);
	create_qp(&b, IBV_QPT_RC);
	connect_pair(&a, &b, IBV_QPT_RC);
	OK("RC: QP %u on loop0 and QP %u on loop1 connected", a.qp->qp_num,
	   b.qp->qp_num);
	exchange(&a, &b, "RC");
	sends_before_receives(&b, &a);
	inline_sends(&a, &b);
	destroy_pair(&a, &b);
	OK("queue pairs destroyed");

	close_side(&a);
	close_side(&b);
	free(pattern);
	OK("regions, CQs, PDs and devices released");
	printf("test_loop: passed\n");
	return 0;
}
