/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_events: completion channels and asynchronous events of the ported
 * libibverbs over the loop test provider. A channel and a CQ on each of
 * loop0 and loop1: arm, send, poll() the channel's descriptor with a
 * time-out, ibv_get_cq_event(), ibv_ack_cq_events(); one event per arming;
 * the same with the descriptor non-blocking (EAGAIN when empty); both CQs
 * armed at once, each event on its own channel and naming its own CQ; a
 * channel still in use cannot be destroyed; then the events of a CQ
 * destroyed before they are read: on a channel that holds events of three
 * CQs, the destroyed CQ's are never returned and the others' come out in
 * their order, then EAGAIN, and a CQ made next (which may be given the
 * destroyed one's address) gets no stale event; the same with the records
 * left on the channel at the destruction (LOOP_KEEP_EVENTS), so that the
 * layer's reader in ibv_get_cq_event() (patch 0002) skips them by itself;
 * a blocking ibv_get_cq_event() in a second thread, started on an empty
 * channel, still waits 100 ms later and wakes on the event raised after
 * that; then a QP moved to the error state raises IBV_EVENT_QP_FATAL on its
 * context's asynchronous descriptor only, read with ibv_get_async_event()
 * and acknowledged; the events of two more QPs left unread, the first QP
 * destroyed: its record is gone, the destruction did not wait, and the
 * reader (patch 0003) hands out the second QP's; teardown in the order
 * upstream requires (events acknowledged, then QPs, CQs, channels).
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "check.h"

#define BUF_SIZE 4096

struct side {
	struct ibv_context *ctx;
	struct ibv_comp_channel *ch;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	unsigned char *buf;
	struct ibv_mr *mr;
	int tag;			/* the CQ's cq_context points here */
};

/* A UC QP of s whose send and receive completions go to cq. */
static struct ibv_qp *make_qp(struct side *s, struct ibv_cq *cq)
{
	struct ibv_qp_init_attr init = {
		.send_cq = cq,
		.recv_cq = cq,
		.cap = { .max_send_wr = 8, .max_recv_wr = 8,
			 .max_send_sge = 1, .max_recv_sge = 1 },
		.qp_type = IBV_QPT_UC,
	};
	struct ibv_qp *qp = ibv_create_qp(s->pd, &init);

	CHECK(qp);
	return qp;
}

static void open_side(struct side *s, struct ibv_device **list,
		      const char *name)
{
	struct ibv_device *dev = find_device(list, name);

	CHECK(dev);
	s->ctx = ibv_open_device(dev);
	CHECK(s->ctx);
	CHECK(s->ctx->async_fd >= 0);
	s->ch = ibv_create_comp_channel(s->ctx);
	CHECK(s->ch);
	CHECK(s->ch->fd >= 0 && s->ch->context == s->ctx);
	CHECK(s->ch->refcnt == 0);
	s->pd = ibv_alloc_pd(s->ctx);
	CHECK(s->pd);
	s->cq = ibv_create_cq(s->ctx, 64, &s->tag, s->ch, 0);
	CHECK(s->cq);
	CHECK(s->cq->channel == s->ch && s->cq->cq_context == &s->tag);
	CHECK(s->ch->refcnt == 1);
	s->buf = calloc(1, BUF_SIZE);
	CHECK(s->buf);
	s->mr = ibv_reg_mr(s->pd, s->buf, BUF_SIZE, IBV_ACCESS_LOCAL_WRITE);
	CHECK(s->mr);
	s->qp = make_qp(s, s->cq);
}

/* qp through INIT and RTR to RTS, toward the QP numbered dest_qpn. */
static void connect_one(struct ibv_qp *qp, uint32_t dest_qpn)
{
	struct ibv_qp_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	CHECK_RC(ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX |
			       IBV_QP_PORT | IBV_QP_ACCESS_FLAGS));
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_1024;
	attr.dest_qp_num = dest_qpn;
	attr.ah_attr.dlid = 1;
	attr.ah_attr.port_num = 1;
	CHECK_RC(ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_AV |
			       IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
			       IBV_QP_RQ_PSN));
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	CHECK_RC(ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN));
}

static void connect_qp(struct side *s, uint32_t dest_qpn)
{
	connect_one(s->qp, dest_qpn);
}

/*
 * One message from sqp, a QP of s, to rqp, a QP of r, receive posted first;
 * completions not polled.
 */
static void send_qp(struct ibv_qp *sqp, struct side *s, struct ibv_qp *rqp,
		    struct side *r, uint64_t wr_id)
{
	struct ibv_sge rsge = { .addr = (uintptr_t)r->buf,
				.length = BUF_SIZE, .lkey = r->mr->lkey };
	struct ibv_recv_wr rwr = { .wr_id = wr_id, .sg_list = &rsge,
				   .num_sge = 1 };
	struct ibv_sge ssge = { .addr = (uintptr_t)s->buf, .length = 64,
				.lkey = s->mr->lkey };
	struct ibv_send_wr swr = { .wr_id = wr_id, .sg_list = &ssge,
				   .num_sge = 1, .opcode = IBV_WR_SEND,
				   .send_flags = IBV_SEND_SIGNALED };
	struct ibv_recv_wr *bad_r = NULL;
	struct ibv_send_wr *bad_s = NULL;

	CHECK_RC(ibv_post_recv(rqp, &rwr, &bad_r));
	CHECK_RC(ibv_post_send(sqp, &swr, &bad_s));
}

/* One message from s to r, receive posted first; completions not polled. */
static void send_one(struct side *s, struct side *r, uint64_t wr_id)
{
	send_qp(s->qp, s, r->qp, r, wr_id);
}

/* The next completion of cq: a success of that opcode and work request. */
static void expect_wc(struct ibv_cq *cq, enum ibv_wc_opcode opcode,
		      uint64_t wr_id)
{
	struct ibv_wc wc;

	CHECK(wait_wc(cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == opcode);
	CHECK(wc.wr_id == wr_id);
}

/* The two completions of send_one(), then both CQs empty. */
static void drain(struct side *s, struct side *r, uint64_t wr_id)
{
	struct ibv_wc wc;

	CHECK(wait_wc(s->cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_SEND);
	CHECK(wc.wr_id == wr_id);
	CHECK(wait_wc(r->cq, &wc) == 1);
	CHECK(wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV);
	CHECK(wc.wr_id == wr_id && wc.byte_len == 64);
	CHECK(ibv_poll_cq(s->cq, 1, &wc) == 0);
	CHECK(ibv_poll_cq(r->cq, 1, &wc) == 0);
}

/* The next event on ch: it must name cq and carry cq_ctx; acknowledged. */
static void get_event_of(struct ibv_comp_channel *ch, struct ibv_cq *want,
			 void *want_ctx)
{
	struct ibv_cq *cq = NULL;
	void *cq_ctx = NULL;

	CHECK(fd_readable(ch->fd, WAIT_MS) == 1);
	CHECK(ibv_get_cq_event(ch, &cq, &cq_ctx) == 0);
	CHECK(cq == want);
	CHECK(cq_ctx == want_ctx);
	ibv_ack_cq_events(cq, 1);
}

/* The next event on s's channel: it must name s's CQ. */
static void get_event(struct side *s)
{
	get_event_of(s->ch, s->cq, &s->tag);
}

/* ch is non-blocking and holds nothing: EAGAIN, and not readable. */
static void expect_empty(struct ibv_comp_channel *ch)
{
	struct ibv_cq *cq = NULL;
	void *cq_ctx = NULL;

	errno = 0;
	CHECK(ibv_get_cq_event(ch, &cq, &cq_ctx) == -1);
	CHECK(errno == EAGAIN);
	CHECK(fd_readable(ch->fd, 0) == 0);
}

static void blocking_channel(struct side *a, struct side *b)
{
	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(a, b, 1);
	get_event(b);
	/* a's CQ was not armed: nothing on a's channel. */
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	CHECK(fd_readable(b->ch->fd, 0) == 0);
	drain(a, b, 1);
	OK("armed, sent, poll() on the channel, ibv_get_cq_event, acked");

	/* Not armed again: another completion raises no event. */
	send_one(a, b, 2);
	drain(a, b, 2);
	CHECK(fd_readable(b->ch->fd, 0) == 0);
	OK("one event per ibv_req_notify_cq");
}

static void nonblocking_channel(struct side *a, struct side *b)
{
	struct ibv_cq *cq = NULL;
	void *cq_ctx = NULL;
	int flags;

	flags = fcntl(b->ch->fd, F_GETFL);
	CHECK(flags >= 0);
	CHECK(fcntl(b->ch->fd, F_SETFL, flags | O_NONBLOCK) == 0);
	errno = 0;
	CHECK(ibv_get_cq_event(b->ch, &cq, &cq_ctx) == -1);
	CHECK(errno == EAGAIN);

	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(a, b, 3);
	get_event(b);
	errno = 0;
	CHECK(ibv_get_cq_event(b->ch, &cq, &cq_ctx) == -1);
	CHECK(errno == EAGAIN);
	drain(a, b, 3);
	OK("non-blocking channel: EAGAIN when empty, one event when armed");
}

static void two_channels(struct side *a, struct side *b)
{
	/* a's CQ gets the send completion, b's the receive completion. */
	CHECK_RC(ibv_req_notify_cq(a->cq, 0));
	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(a, b, 4);
	get_event(a);
	get_event(b);
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	CHECK(fd_readable(b->ch->fd, 0) == 0);
	drain(a, b, 4);

	/* And the other way. */
	CHECK_RC(ibv_req_notify_cq(a->cq, 0));
	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(b, a, 5);
	get_event(b);
	get_event(a);
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	CHECK(fd_readable(b->ch->fd, 0) == 0);
	drain(b, a, 5);
	OK("two devices, two channels: each event on its own channel");

	CHECK(ibv_destroy_comp_channel(a->ch) == EBUSY);
	OK("a channel with a CQ on it is not destroyed (EBUSY)");
}

/*
 * A CQ of its own on r's channel with a QP of r on it, connected to a QP
 * of s whose completions go to s's CQ: a message from peer to qp puts a
 * receive completion on cq, and an event on r's channel when cq is armed.
 */
struct extra {
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	struct ibv_qp *peer;
	int tag;
};

static void extra_open(struct extra *x, struct side *r, struct side *s)
{
	x->cq = ibv_create_cq(r->ctx, 16, &x->tag, r->ch, 0);
	CHECK(x->cq);
	x->qp = make_qp(r, x->cq);
	x->peer = make_qp(s, s->cq);
	connect_one(x->qp, x->peer->qp_num);
	connect_one(x->peer, x->qp->qp_num);
}

static void extra_close_qps(struct extra *x)
{
	CHECK_RC(ibv_destroy_qp(x->qp));
	CHECK_RC(ibv_destroy_qp(x->peer));
}

/*
 * Events of three CQs on loop1's channel (non-blocking since
 * nonblocking_channel()), in the order x, b, x, y; x is destroyed before
 * any is read. Its two records are dropped at its destruction: b's and y's
 * come out in their order, then nothing. A CQ made just after x's
 * destruction, which the allocator may give x's address, gets no stale
 * event.
 */
static void destroyed_queue(struct side *a, struct side *b)
{
	struct ibv_cq *z;
	struct extra x, y;
	struct ibv_wc wc;
	uintptr_t x_addr;
	int z_tag = 0;

	extra_open(&x, b, a);
	extra_open(&y, b, a);
	CHECK(fd_readable(b->ch->fd, 0) == 0);

	CHECK_RC(ibv_req_notify_cq(x.cq, 0));
	send_qp(x.peer, a, x.qp, b, 11);
	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(a, b, 12);
	CHECK_RC(ibv_req_notify_cq(x.cq, 0));
	send_qp(x.peer, a, x.qp, b, 13);
	CHECK_RC(ibv_req_notify_cq(y.cq, 0));
	send_qp(y.peer, a, y.qp, b, 14);
	CHECK(fd_readable(b->ch->fd, WAIT_MS) == 1);
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	expect_wc(a->cq, IBV_WC_SEND, 11);
	expect_wc(a->cq, IBV_WC_SEND, 12);
	expect_wc(a->cq, IBV_WC_SEND, 13);
	expect_wc(a->cq, IBV_WC_SEND, 14);
	expect_wc(b->cq, IBV_WC_RECV, 12);

	x_addr = (uintptr_t)x.cq;
	extra_close_qps(&x);
	CHECK_RC(ibv_destroy_cq(x.cq));
	CHECK(b->ch->refcnt == 2);
	OK("x destroyed with two events of it on loop1's channel, unread");

	z = ibv_create_cq(b->ctx, 16, &z_tag, b->ch, 0);
	CHECK(z);
	get_event(b);
	get_event_of(b->ch, y.cq, &y.tag);
	expect_empty(b->ch);
	OK("x's events never returned; b's and y's after them, in their "
	   "order; then EAGAIN (a CQ made next, %s x's address, got none)",
	   (uintptr_t)z == x_addr ? "at" : "not at");

	expect_wc(y.cq, IBV_WC_RECV, 14);
	extra_close_qps(&y);
	CHECK_RC(ibv_destroy_cq(y.cq));
	CHECK_RC(ibv_destroy_cq(z));
	CHECK(b->ch->refcnt == 1);
	CHECK(ibv_poll_cq(a->cq, 1, &wc) == 0);
	CHECK(ibv_poll_cq(b->cq, 1, &wc) == 0);
}

/*
 * The layer's reader by itself: x is destroyed with LOOP_KEEP_EVENTS set,
 * so its record stays on loop1's channel ahead of b's. ibv_get_cq_event()
 * skips it, the loop provider saying x is gone, and returns b's. This
 * needs the reader in ibv_get_cq_event() (patch 0002): without it the
 * library follows x's freed address.
 */
static void reader_skips(struct side *a, struct side *b)
{
	struct extra x;

	extra_open(&x, b, a);
	CHECK_RC(ibv_req_notify_cq(x.cq, 0));
	send_qp(x.peer, a, x.qp, b, 21);
	CHECK_RC(ibv_req_notify_cq(b->cq, 0));
	send_one(a, b, 22);
	expect_wc(a->cq, IBV_WC_SEND, 21);
	expect_wc(a->cq, IBV_WC_SEND, 22);
	expect_wc(b->cq, IBV_WC_RECV, 22);

	extra_close_qps(&x);
	CHECK(setenv("LOOP_KEEP_EVENTS", "1", 1) == 0);
	CHECK_RC(ibv_destroy_cq(x.cq));
	CHECK(unsetenv("LOOP_KEEP_EVENTS") == 0);
	CHECK(fd_readable(b->ch->fd, 0) == 1);
	get_event(b);
	expect_empty(b->ch);
	OK("a record of a destroyed CQ left on the channel: skipped by "
	   "ibv_get_cq_event(), which returns the next CQ's event");
}

/* A blocking ibv_get_cq_event() in a thread of its own. */
struct waiter {
	struct ibv_comp_channel *ch;
	struct ibv_cq *cq;
	void *cq_ctx;
	int rc;
	int err;
	int done;		/* set, atomically, when the call returned */
};

static void *waiter_main(void *arg)
{
	struct waiter *w = arg;

	errno = 0;
	w->rc = ibv_get_cq_event(w->ch, &w->cq, &w->cq_ctx);
	w->err = errno;
	__atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

/*
 * loop0's channel was never made non-blocking. A second thread calls
 * ibv_get_cq_event() on it while it is empty: 100 ms later the call has
 * not returned; then a's CQ is armed and gets a completion, and the call
 * returns that event.
 */
static void blocking_reader(struct side *a, struct side *b)
{
	struct timespec wait_ts = { 0, 100 * 1000 * 1000 };
	struct waiter w;
	pthread_t thread;
	int flags;

	memset(&w, 0, sizeof(w));
	w.ch = a->ch;
	flags = fcntl(a->ch->fd, F_GETFL);
	CHECK(flags >= 0 && !(flags & O_NONBLOCK));
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	CHECK(pthread_create(&thread, NULL, waiter_main, &w) == 0);
	nanosleep(&wait_ts, NULL);
	CHECK(!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE));

	CHECK_RC(ibv_req_notify_cq(a->cq, 0));
	send_one(b, a, 31);
	CHECK(pthread_join(thread, NULL) == 0);
	CHECK(__atomic_load_n(&w.done, __ATOMIC_ACQUIRE));
	errno = w.err;
	CHECK(w.rc == 0);
	CHECK(w.cq == a->cq && w.cq_ctx == &a->tag);
	ibv_ack_cq_events(w.cq, 1);
	CHECK(fd_readable(a->ch->fd, 0) == 0);
	drain(b, a, 31);
	OK("a blocking ibv_get_cq_event() in another thread: still waiting "
	   "after 100 ms, woken by the event raised after that");
}

static void async_event(struct side *a, struct side *b)
{
	struct ibv_async_event ev;
	struct ibv_qp_attr attr;

	CHECK(fd_readable(a->ctx->async_fd, 0) == 0);
	CHECK(fd_readable(b->ctx->async_fd, 0) == 0);

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_ERR;
	CHECK_RC(ibv_modify_qp(b->qp, &attr, IBV_QP_STATE));
	CHECK(b->qp->state == IBV_QPS_ERR);

	CHECK(fd_readable(b->ctx->async_fd, WAIT_MS) == 1);
	CHECK(fd_readable(a->ctx->async_fd, 0) == 0);
	memset(&ev, 0, sizeof(ev));
	CHECK(ibv_get_async_event(b->ctx, &ev) == 0);
	CHECK(ev.event_type == IBV_EVENT_QP_FATAL);
	CHECK(ev.element.qp == b->qp);
	ibv_ack_async_event(&ev);
	CHECK(fd_readable(b->ctx->async_fd, 0) == 0);
	CHECK(b->qp->events_completed == 1);
	OK("IBV_EVENT_QP_FATAL on loop1's descriptor only, acknowledged");
}

/*
 * A QP destroyed with its event unread: the record leaves the descriptor at
 * once (verbs_darwin_async_close()), the destruction waits for nothing, and
 * the next QP's record, behind it, is the one handed out.
 */
static void async_unread(struct side *b)
{
	struct ibv_qp *q1 = make_qp(b, b->cq), *q2 = make_qp(b, b->cq);
	struct ibv_qp_attr attr;
	struct ibv_async_event ev;
	int64_t t0, t1;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_ERR;
	CHECK_RC(ibv_modify_qp(q1, &attr, IBV_QP_STATE));
	CHECK_RC(ibv_modify_qp(q2, &attr, IBV_QP_STATE));
	CHECK(fd_readable(b->ctx->async_fd, WAIT_MS) == 1);
	t0 = now_ms();
	CHECK_RC(ibv_destroy_qp(q1));
	t1 = now_ms();
	CHECK(t1 - t0 < 1000);
	memset(&ev, 0, sizeof(ev));
	CHECK(ibv_get_async_event(b->ctx, &ev) == 0);
	CHECK(ev.event_type == IBV_EVENT_QP_FATAL);
	CHECK(ev.element.qp == q2);
	ibv_ack_async_event(&ev);
	CHECK(fd_readable(b->ctx->async_fd, 0) == 0);
	CHECK_RC(ibv_destroy_qp(q2));
	OK("a QP destroyed with its event unread: the record gone at once "
	   "(%lld ms), the next QP's event handed out and acknowledged",
	   (long long)(t1 - t0));
}

static void close_side(struct side *s)
{
	CHECK_RC(ibv_destroy_qp(s->qp));
	CHECK_RC(ibv_destroy_cq(s->cq));
	CHECK(s->ch->refcnt == 0);
	CHECK_RC(ibv_destroy_comp_channel(s->ch));
	CHECK_RC(ibv_dereg_mr(s->mr));
	CHECK_RC(ibv_dealloc_pd(s->pd));
	CHECK_RC(ibv_close_device(s->ctx));
	free(s->buf);
}

int main(void)
{
	struct ibv_device **list;
	struct side a, b;

	test_start("test_events");

	list = ibv_get_device_list(NULL);
	CHECK(list);
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	open_side(&a, list, "loop0");
	open_side(&b, list, "loop1");
	ibv_free_device_list(list);
	CHECK(a.ch->fd != b.ch->fd);
	connect_qp(&a, b.qp->qp_num);
	connect_qp(&b, a.qp->qp_num);
	OK("a channel, a CQ on it and a UC QP on each of loop0 and loop1");

	blocking_channel(&a, &b);
	nonblocking_channel(&a, &b);
	two_channels(&a, &b);
	destroyed_queue(&a, &b);
	reader_skips(&a, &b);
	blocking_reader(&a, &b);
	async_event(&a, &b);
	async_unread(&b);

	close_side(&a);
	close_side(&b);
	OK("QPs, CQs, channels, regions, PDs and devices released");
	printf("test_events: passed\n");
	return 0;
}
