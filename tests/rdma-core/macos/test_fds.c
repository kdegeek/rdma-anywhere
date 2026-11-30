/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_fds: the process's open descriptors stay bounded while contexts and
 * completion channels come and go, over the loop test provider.
 *
 * Upstream closes the read side of each event descriptor pair itself
 * (ibv_destroy_comp_channel(), verbs_uninit_context()) and tells the Darwin
 * layer nothing; the layer closes the write side later (darwin/cmd.c): when
 * the next pair is made (fd_insert() sweeps the table: a BSD datagram
 * socket whose peer is closed reports ECONNRESET or ENOTCONN), when the
 * read side's number is handed out again (fd_claim_locked()), or when a
 * write to it fails. Each phase below takes its count after one warm-up
 * round, then runs ROUNDS rounds and counts every CHECK_EVERY rounds:
 *   2. open loop0, a channel, a CQ on it, destroy both, close loop0;
 *   3. the same channel and CQ on one context that stays open, then an
 *      asynchronous event on that context (its pair survived the sweeps);
 *   4. loop0 and loop1 open together, opened and closed in an order that
 *      changes with each round, so that numbers are reused differently;
 *   5. on fresh objects, one armed completion event and one asynchronous
 *      event, each on its own descriptor.
 *
 * The bounds, from reading cmd.c. A round leaves open the write sides of
 * the pairs whose read sides it closed after it made its last pair (2 in
 * phase 2, 1 in phase 3, 4 in phase 4); the next pair made sweeps them.
 * The warm-up round leaves the same ones, so each count is expected equal
 * to its phase's baseline; SLACK spares two. When everything is closed at
 * the end, the four pairs of phase 5 (two contexts, two channels) still
 * have their write sides: the final count is the first one plus FINAL_LEFT.
 * The counts are printed on the "ok" lines.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "check.h"

#define ROUNDS 2000
#define CHECK_EVERY 250
#define SLACK 2
#define FINAL_LEFT 4
#define FD_SCAN_MAX 16384
#define BUF_SIZE 4096

/* Open descriptors of the process, and the highest open number. */
static int count_fds(int *highest)
{
	long max = sysconf(_SC_OPEN_MAX);
	int fd, n = 0;

	if (max <= 0 || max > FD_SCAN_MAX)
		max = FD_SCAN_MAX;
	*highest = -1;
	for (fd = 0; fd < max; fd++) {
		if (fcntl(fd, F_GETFD) != -1) {
			n++;
			*highest = fd;
		}
	}
	return n;
}

/* A channel and a CQ on it, then both destroyed, on an open context. */
static void channel_cq(struct ibv_context *ctx)
{
	struct ibv_comp_channel *ch;
	struct ibv_cq *cq;

	ch = ibv_create_comp_channel(ctx);
	CHECK(ch);
	cq = ibv_create_cq(ctx, 4, NULL, ch, 0);
	CHECK(cq);
	CHECK(ch->refcnt == 1);
	CHECK_RC(ibv_destroy_cq(cq));
	CHECK_RC(ibv_destroy_comp_channel(ch));
}

/* Phase 2: arg is the device. */
static void round_open_close(unsigned int iter, void *arg)
{
	struct ibv_context *ctx = ibv_open_device(arg);

	(void)iter;
	CHECK(ctx);
	channel_cq(ctx);
	CHECK_RC(ibv_close_device(ctx));
}

/* Phase 3: arg is the context, open for the whole phase. */
static void round_channel(unsigned int iter, void *arg)
{
	(void)iter;
	channel_cq(arg);
}

/* Phase 4: arg is an array of two devices. */
static void round_two_devices(unsigned int iter, void *arg)
{
	struct ibv_device **devs = arg;
	struct ibv_comp_channel *ch[2];
	struct ibv_context *ctx[2];
	struct ibv_cq *cq[2];
	int j, k;

	for (j = 0; j < 2; j++) {
		k = (iter & 2) ? 1 - j : j;
		ctx[k] = ibv_open_device(devs[k]);
		CHECK(ctx[k]);
	}
	for (j = 0; j < 2; j++) {
		ch[j] = ibv_create_comp_channel(ctx[j]);
		CHECK(ch[j]);
		cq[j] = ibv_create_cq(ctx[j], 4, NULL, ch[j], 0);
		CHECK(cq[j]);
	}
	for (j = 0; j < 2; j++) {
		k = (iter & 1) ? 1 - j : j;
		CHECK_RC(ibv_destroy_cq(cq[k]));
		CHECK_RC(ibv_destroy_comp_channel(ch[k]));
		CHECK_RC(ibv_close_device(ctx[k]));
	}
}

static void run_phase(const char *what,
		      void (*round_fn)(unsigned int iter, void *arg),
		      void *arg)
{
	int base, now, peak, top, top_max;
	unsigned int i;

	round_fn(0, arg);
	base = count_fds(&top_max);
	peak = base;
	for (i = 1; i <= ROUNDS; i++) {
		round_fn(i, arg);
		if (i % CHECK_EVERY)
			continue;
		now = count_fds(&top);
		if (now > peak)
			peak = now;
		if (top > top_max)
			top_max = top;
		if (now > base + SLACK) {
			fprintf(stderr, "FAIL %s:%d: %s: %d descriptors after "
				"%u rounds, %d after the warm-up round\n",
				__FILE__, __LINE__, what, now, i, base);
			exit(1);
		}
	}
	now = count_fds(&top);
	if (top > top_max)
		top_max = top;
	OK("%s: %d rounds; descriptors %d after the warm-up, %d after, "
	   "%d at most; highest number %d", what, ROUNDS, base, now, peak,
	   top_max);
}

/* An asynchronous event on qp's context only: qp moved to the error state. */
static void async_event_on(struct ibv_qp *qp, struct ibv_context *other)
{
	struct ibv_qp_attr attr = { .qp_state = IBV_QPS_ERR };
	struct ibv_context *ctx = qp->context;
	struct ibv_async_event ev;

	CHECK(fd_readable(ctx->async_fd, 0) == 0);
	CHECK_RC(ibv_modify_qp(qp, &attr, IBV_QP_STATE));
	CHECK(fd_readable(ctx->async_fd, WAIT_MS) == 1);
	if (other)
		CHECK(fd_readable(other->async_fd, 0) == 0);
	memset(&ev, 0, sizeof(ev));
	CHECK(ibv_get_async_event(ctx, &ev) == 0);
	CHECK(ev.event_type == IBV_EVENT_QP_FATAL);
	CHECK(ev.element.qp == qp);
	ibv_ack_async_event(&ev);
	CHECK(fd_readable(ctx->async_fd, 0) == 0);
}

/* Phase 3's closing check: the long-lived context's pair still works. */
static void async_on_context(struct ibv_context *ctx)
{
	struct ibv_qp_init_attr init = {
		.cap = { .max_send_wr = 1, .max_recv_wr = 1,
			 .max_send_sge = 1, .max_recv_sge = 1 },
		.qp_type = IBV_QPT_UC,
	};
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;

	pd = ibv_alloc_pd(ctx);
	CHECK(pd);
	cq = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	CHECK(cq);
	init.send_cq = cq;
	init.recv_cq = cq;
	qp = ibv_create_qp(pd, &init);
	CHECK(qp);
	async_event_on(qp, NULL);
	CHECK_RC(ibv_destroy_qp(qp));
	CHECK_RC(ibv_destroy_cq(cq));
	CHECK_RC(ibv_dealloc_pd(pd));
}

struct side {
	struct ibv_context *ctx;
	struct ibv_comp_channel *ch;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	unsigned char *buf;
	struct ibv_mr *mr;
};

static void open_side(struct side *s, struct ibv_device *dev)
{
	struct ibv_qp_init_attr init = {
		.cap = { .max_send_wr = 4, .max_recv_wr = 4,
			 .max_send_sge = 1, .max_recv_sge = 1 },
		.qp_type = IBV_QPT_UC,
	};

	s->ctx = ibv_open_device(dev);
	CHECK(s->ctx);
	s->ch = ibv_create_comp_channel(s->ctx);
	CHECK(s->ch);
	s->pd = ibv_alloc_pd(s->ctx);
	CHECK(s->pd);
	s->cq = ibv_create_cq(s->ctx, 16, s, s->ch, 0);
	CHECK(s->cq);
	s->buf = calloc(1, BUF_SIZE);
	CHECK(s->buf);
	s->mr = ibv_reg_mr(s->pd, s->buf, BUF_SIZE, IBV_ACCESS_LOCAL_WRITE);
	CHECK(s->mr);
	init.send_cq = s->cq;
	init.recv_cq = s->cq;
	s->qp = ibv_create_qp(s->pd, &init);
	CHECK(s->qp);
}

static void connect_qp(struct side *s, uint32_t dest_qpn)
{
	struct ibv_qp_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	CHECK_RC(ibv_modify_qp(s->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX |
			       IBV_QP_PORT | IBV_QP_ACCESS_FLAGS));
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_1024;
	attr.dest_qp_num = dest_qpn;
	attr.ah_attr.dlid = 1;
	attr.ah_attr.port_num = 1;
	CHECK_RC(ibv_modify_qp(s->qp, &attr, IBV_QP_STATE | IBV_QP_AV |
			       IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
			       IBV_QP_RQ_PSN));
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	CHECK_RC(ibv_modify_qp(s->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN));
}

static void close_side(struct side *s)
{
	CHECK_RC(ibv_destroy_qp(s->qp));
	CHECK_RC(ibv_destroy_cq(s->cq));
	CHECK_RC(ibv_destroy_comp_channel(s->ch));
	CHECK_RC(ibv_dereg_mr(s->mr));
	CHECK_RC(ibv_dealloc_pd(s->pd));
	CHECK_RC(ibv_close_device(s->ctx));
	free(s->buf);
}

/* Phase 5: events on fresh objects, after all the reuse above. */
static void events_still_work(struct ibv_device *dev0,
			      struct ibv_device *dev1)
{
	struct ibv_sge rsge, ssge;
	struct ibv_recv_wr rwr, *bad_r = NULL;
	struct ibv_send_wr swr, *bad_s = NULL;
	struct ibv_cq *ev_cq = NULL;
	void *ev_ctx = NULL;
	struct side a, b;
	struct ibv_wc wc;

	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	open_side(&a, dev0);
	open_side(&b, dev1);
	connect_qp(&a, b.qp->qp_num);
	connect_qp(&b, a.qp->qp_num);

	rsge = (struct ibv_sge){ .addr = (uintptr_t)b.buf,
				 .length = BUF_SIZE, .lkey = b.mr->lkey };
	rwr = (struct ibv_recv_wr){ .wr_id = 7, .sg_list = &rsge,
				    .num_sge = 1 };
	ssge = (struct ibv_sge){ .addr = (uintptr_t)a.buf, .length = 64,
				 .lkey = a.mr->lkey };
	swr = (struct ibv_send_wr){ .wr_id = 8, .sg_list = &ssge,
				    .num_sge = 1, .opcode = IBV_WR_SEND,
				    .send_flags = IBV_SEND_SIGNALED };

	CHECK_RC(ibv_req_notify_cq(b.cq, 0));
	CHECK_RC(ibv_post_recv(b.qp, &rwr, &bad_r));
	CHECK_RC(ibv_post_send(a.qp, &swr, &bad_s));
	CHECK(fd_readable(b.ch->fd, WAIT_MS) == 1);
	CHECK(fd_readable(a.ch->fd, 0) == 0);
	CHECK(ibv_get_cq_event(b.ch, &ev_cq, &ev_ctx) == 0);
	CHECK(ev_cq == b.cq && ev_ctx == &b);
	ibv_ack_cq_events(ev_cq, 1);
	CHECK(fd_readable(b.ch->fd, 0) == 0);
	CHECK(wait_wc(b.cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV);
	CHECK(wc.wr_id == 7 && wc.byte_len == 64);
	CHECK(wait_wc(a.cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS && wc.wr_id == 8);
	OK("fresh objects: completion event on loop1's channel (fd %d), none "
	   "on loop0's (fd %d)", b.ch->fd, a.ch->fd);

	async_event_on(b.qp, a.ctx);
	OK("fresh objects: asynchronous event on loop1's descriptor (fd %d), "
	   "none on loop0's (fd %d)", b.ctx->async_fd, a.ctx->async_fd);

	close_side(&a);
	close_side(&b);
}

int main(void)
{
	struct ibv_device **list;
	struct ibv_device *devs[2];
	struct ibv_context *ctx;
	int first, final, top;

	test_start("test_fds");

	list = ibv_get_device_list(NULL);
	CHECK(list);
	devs[0] = find_device(list, "loop0");
	devs[1] = find_device(list, "loop1");
	CHECK(devs[0] && devs[1]);
	first = count_fds(&top);
	OK("descriptors before any context: %d, highest number %d", first,
	   top);

	run_phase("open, channel, close", round_open_close, devs[0]);

	ctx = ibv_open_device(devs[0]);
	CHECK(ctx);
	run_phase("channels on one open context", round_channel, ctx);
	async_on_context(ctx);
	OK("the long-lived context's asynchronous descriptor still works");
	CHECK_RC(ibv_close_device(ctx));

	run_phase("two devices, changing order", round_two_devices, devs);

	events_still_work(devs[0], devs[1]);

	final = count_fds(&top);
	OK("descriptors at the end: %d (first %d, %d write sides expected "
	   "left), highest number %d", final, first, FINAL_LEFT, top);
	CHECK(final <= first + FINAL_LEFT);

	ibv_free_device_list(list);
	printf("test_fds: passed\n");
	return 0;
}
