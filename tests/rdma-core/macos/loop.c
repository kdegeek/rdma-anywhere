/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * loop: a test provider for libibverbs on a system with no kernel RDMA core,
 * with no hardware under it. It reports two devices, loop0 and loop1, joined
 * in memory inside one process: a send on a queue pair is copied into the
 * first posted receive of the queue pair it is connected to, and each side
 * gets its completion; a send that finds no receive waits for one.
 *
 * It is written to rdma-core's driver.h as any provider is, in the shape of
 * mlx5_vfio.c (a provider with no kernel): verbs_init_and_alloc_context()
 * with the cmd_fd it is handed, verbs_set_ops(), objects filled by the
 * provider itself, no ibv_cmd_*() call. infiniband/darwin.h stands for the
 * kernel: the device list, the sysfs files, the completion and asynchronous
 * events, whether fork() needs advice. A test fixture: one lock for
 * everything, but the count of each CQ's events, and no thread of its own.
 *
 * A CQ's events are counted as a kernel counts them (written, read; the
 * library counts the acknowledgements), so that the Darwin layer's reader
 * skips a record that names a destroyed CQ (comp_event_alive()) and a CQ's
 * destruction drops its records not yet read (verbs_darwin_comp_close())
 * and waits for those read to be acknowledged. LOOP_KEEP_EVENTS, set and
 * not empty when a CQ is destroyed, leaves its records on the channel, so
 * that a test sees the reader skip them by itself. A QP's asynchronous
 * events are counted the same way (async_event_alive(),
 * verbs_darwin_async_close()): a destroyed QP's records are dropped, and its
 * destruction waits for the acknowledgement of those read only.
 *
 * It must be linked into the program (or the library), not loaded by name:
 * the library lists the devices before it loads any provider.
 */
#include <config.h>

#include <endian.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#define LOOP_MODALIAS "loop:test"
#define LOOP_GUID_BASE 0x0002000000000000ULL
#define LOOP_MAX_MSG (1U << 30)

enum {
	LOOP_NUM_DEVS = 2,
	LOOP_ABI_VERSION = 1,
	LOOP_LID = 1,
	LOOP_MAX_QP = 1024,
	LOOP_MAX_WR = 4096,
	LOOP_MAX_SGE = 16,
	LOOP_MAX_INLINE = 512,
	LOOP_MAX_CQE = 65536,
	LOOP_FIRST_QPN = 0x100,
	LOOP_FIRST_KEY = 0x1000,
	LOOP_DESTROY_WAIT_S = 5,
};

/* A device as its "hardware" has it: the device's provider_data. */
struct loop_hw {
	unsigned int idx;
	uint64_t guid;
};

static struct loop_hw loop_hws[LOOP_NUM_DEVS] = {
	{ .idx = 0, .guid = LOOP_GUID_BASE + 1 },
	{ .idx = 1, .guid = LOOP_GUID_BASE + 2 },
};

struct loop_device {
	struct verbs_device vdev;
	struct loop_hw *hw;
};

struct loop_context {
	struct verbs_context vctx;
};

struct loop_cq {
	struct verbs_cq vcq;
	struct ibv_wc *wc;		/* completions not yet polled */
	unsigned int size;
	unsigned int head;
	unsigned int count;
	bool overflow;
	bool armed;
	/* A CQ made with a channel, its events (loop_ev_lock): */
	struct loop_cq *live_next;	/* in loop_live */
	bool live;			/* made, and not yet closed */
	uint32_t comp_written;		/* events queued on its channel */
	uint32_t comp_read;		/* of those, handed to the application */
	uint32_t comp_taken;		/* of those, counted when the reader
					 * asked and not by loop_cq_event()
					 * yet */
	unsigned int comp_unread;	/* what its close counted */
};

struct loop_recv {
	uint64_t wr_id;
	int num_sge;
	struct ibv_sge sge[LOOP_MAX_SGE];
};

struct loop_qp;

/* A send, copied when posted, waiting for a receive. */
struct loop_msg {
	struct loop_msg *next;
	struct loop_qp *src;
	uint64_t wr_id;
	bool signaled;
	uint32_t len;
	unsigned char data[];
};

struct loop_qp {
	struct verbs_qp vqp;
	struct loop_qp *next;		/* in loop_qps */
	enum ibv_qp_state state;
	struct ibv_qp_cap cap;
	int sq_sig_all;
	uint32_t dest_qpn;
	enum ibv_mtu path_mtu;
	uint32_t sq_psn;
	uint32_t rq_psn;
	unsigned int access;
	uint8_t port_num;
	uint16_t pkey_index;
	uint32_t sq_count;		/* sends posted, not yet delivered */
	struct loop_recv *rq;		/* ring of posted receives */
	unsigned int rq_head;
	unsigned int rq_count;
	struct loop_msg *pending;	/* sends to this QP, undelivered */
	struct loop_msg *pending_tail;
	uint32_t async_reported;	/* asynchronous events raised (loop_lock) */
	/* its asynchronous events as the layer's reader counts them (loop_ev_lock): */
	struct loop_qp *async_next;	/* in loop_async_live */
	uint32_t async_read;
};

static pthread_mutex_t loop_lock = PTHREAD_MUTEX_INITIALIZER;
/*
 * The CQs made with a channel and not yet closed, and every CQ's counts of
 * events. Nothing is taken under loop_ev_lock: the Darwin layer's reader
 * asks loop_comp_event_alive() with the layer's lock held, which
 * loop_complete() takes under loop_lock. The order: loop_lock, the layer's
 * lock, loop_ev_lock; loop_destroy_cq() holds none of them across
 * verbs_darwin_comp_close().
 */
static pthread_mutex_t loop_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static struct loop_cq *loop_live;
static struct loop_qp *loop_async_live;	/* every QP not yet destroyed (loop_ev_lock) */
static uint32_t loop_closed_read;		/* what loop_async_closed() found read (loop_lock) */
static struct loop_qp *loop_qps;
static uint32_t loop_next_qpn = LOOP_FIRST_QPN;
static uint32_t loop_next_key = LOOP_FIRST_KEY;

static struct loop_hw *to_hw(struct ibv_device *ibdev)
{
	return container_of(ibdev, struct loop_device, vdev.device)->hw;
}

static struct loop_cq *to_lcq(struct ibv_cq *ibcq)
{
	return container_of(ibcq, struct loop_cq, vcq.cq);
}

static struct loop_qp *to_lqp(struct ibv_qp *ibqp)
{
	return container_of(ibqp, struct loop_qp, vqp.qp);
}

/*
 * Wait, as the kernel does before it destroys an object, until every event
 * reported for it is acknowledged; bounded, so that a test that forgets an
 * acknowledgement fails instead of hanging.
 */
static int loop_wait_acked(pthread_mutex_t *mutex, pthread_cond_t *cond,
			   const uint32_t *done1, uint32_t want1,
			   const uint32_t *done2, uint32_t want2)
{
	struct timespec deadline;
	int ret = 0;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += LOOP_DESTROY_WAIT_S;
	pthread_mutex_lock(mutex);
	while (!ret && (*done1 != want1 || *done2 != want2))
		ret = pthread_cond_timedwait(cond, mutex, &deadline);
	pthread_mutex_unlock(mutex);
	return ret;
}

/* From here to loop_flush_recv(), called with loop_lock held. */

static struct loop_qp *loop_find_qp(uint32_t qpn)
{
	struct loop_qp *qp;

	for (qp = loop_qps; qp; qp = qp->next)
		if (qp->vqp.qp.qp_num == qpn)
			return qp;
	return NULL;
}

/*
 * One event on the CQ's channel, counted as written first and given back if
 * the layer could not queue it: the reader never counts more read than
 * written.
 */
static void loop_raise(struct loop_cq *cq)
{
	pthread_mutex_lock(&loop_ev_lock);
	cq->comp_written++;
	pthread_mutex_unlock(&loop_ev_lock);
	if (!verbs_darwin_comp_event(&cq->vcq.cq))
		return;
	pthread_mutex_lock(&loop_ev_lock);
	cq->comp_written--;
	pthread_mutex_unlock(&loop_ev_lock);
}

/* Queue a completion; raise the completion event if the CQ is armed. */
static void loop_complete(struct ibv_cq *ibcq, uint64_t wr_id,
			  enum ibv_wc_status status, enum ibv_wc_opcode opcode,
			  uint32_t len, uint32_t qp_num, uint32_t src_qp)
{
	struct loop_cq *cq = to_lcq(ibcq);
	struct ibv_wc *wc;

	if (cq->count == cq->size) {
		cq->overflow = true;
		return;
	}
	wc = &cq->wc[(cq->head + cq->count) % cq->size];
	cq->count++;
	memset(wc, 0, sizeof(*wc));
	wc->wr_id = wr_id;
	wc->status = status;
	wc->opcode = opcode;
	wc->byte_len = len;
	wc->qp_num = qp_num;
	wc->src_qp = src_qp;
	wc->slid = LOOP_LID;

	if (cq->armed) {
		cq->armed = false;
		if (ibcq->channel)
			loop_raise(cq);
	}
}

/* Copy a message into the buffers of a receive; false if too small. */
static bool loop_scatter(const struct loop_recv *rwr,
			 const unsigned char *data, uint32_t len)
{
	uint32_t done = 0;
	int i;

	for (i = 0; i < rwr->num_sge && done < len; i++) {
		uint32_t n = rwr->sge[i].length;

		if (n > len - done)
			n = len - done;
		memcpy((void *)(uintptr_t)rwr->sge[i].addr, data + done, n);
		done += n;
	}
	return done == len;
}

/* Deliver to qp every waiting send that has a receive. */
static void loop_deliver(struct loop_qp *qp)
{
	while (qp->pending && qp->rq_count &&
	       (qp->state == IBV_QPS_RTR || qp->state == IBV_QPS_RTS)) {
		struct loop_msg *msg = qp->pending;
		struct loop_recv *rwr = &qp->rq[qp->rq_head];
		struct ibv_qp *src = &msg->src->vqp.qp;
		bool fits;

		qp->pending = msg->next;
		if (!qp->pending)
			qp->pending_tail = NULL;
		qp->rq_head = (qp->rq_head + 1) % qp->cap.max_recv_wr;
		qp->rq_count--;
		msg->src->sq_count--;

		fits = loop_scatter(rwr, msg->data, msg->len);
		loop_complete(qp->vqp.qp.recv_cq, rwr->wr_id,
			      fits ? IBV_WC_SUCCESS : IBV_WC_LOC_LEN_ERR,
			      IBV_WC_RECV, msg->len, qp->vqp.qp.qp_num,
			      src->qp_num);
		if (!fits && src->qp_type == IBV_QPT_RC)
			loop_complete(src->send_cq, msg->wr_id,
				      IBV_WC_REM_INV_REQ_ERR, IBV_WC_SEND,
				      msg->len, src->qp_num, 0);
		else if (msg->signaled)
			loop_complete(src->send_cq, msg->wr_id, IBV_WC_SUCCESS,
				      IBV_WC_SEND, msg->len, src->qp_num, 0);
		free(msg);
	}
}

/* Drop the sends waiting on qp; their senders get no completion. */
static void loop_drop_pending(struct loop_qp *qp)
{
	while (qp->pending) {
		struct loop_msg *msg = qp->pending;

		qp->pending = msg->next;
		msg->src->sq_count--;
		free(msg);
	}
	qp->pending_tail = NULL;
}

/* src goes away: drop its sends still waiting on any queue pair. */
static void loop_forget_sender(struct loop_qp *src)
{
	struct loop_qp *qp;

	for (qp = loop_qps; qp; qp = qp->next) {
		struct loop_msg **pp = &qp->pending;

		qp->pending_tail = NULL;
		while (*pp) {
			struct loop_msg *msg = *pp;

			if (msg->src == src) {
				*pp = msg->next;
				free(msg);
				continue;
			}
			qp->pending_tail = msg;
			pp = &msg->next;
		}
	}
}

/* Complete every posted receive of qp with a flush error. */
static void loop_flush_recv(struct loop_qp *qp)
{
	while (qp->rq_count) {
		uint64_t wr_id = qp->rq[qp->rq_head].wr_id;

		qp->rq_head = (qp->rq_head + 1) % qp->cap.max_recv_wr;
		qp->rq_count--;
		loop_complete(qp->vqp.qp.recv_cq, wr_id, IBV_WC_WR_FLUSH_ERR,
			      IBV_WC_RECV, 0, qp->vqp.qp.qp_num, 0);
	}
}

/* ---- context operations ------------------------------------------------ */

static int loop_query_device_ex(struct ibv_context *ibctx,
				const struct ibv_query_device_ex_input *input,
				struct ibv_device_attr_ex *attr,
				size_t attr_size)
{
	struct ibv_device_attr *a = &attr->orig_attr;

	if (input && input->comp_mask)
		return EINVAL;
	/* ibv_query_device() passes the size of orig_attr only. */
	if (attr_size < sizeof(*a))
		return EINVAL;
	memset(attr, 0, attr_size);
	snprintf(a->fw_ver, sizeof(a->fw_ver), "%s", "1.0.0");
	a->node_guid = htobe64(to_hw(ibctx->device)->guid);
	a->sys_image_guid = a->node_guid;
	a->max_mr_size = LOOP_MAX_MSG;
	a->page_size_cap = 0x1000 | 0x4000;
	a->max_qp = LOOP_MAX_QP;
	a->max_qp_wr = LOOP_MAX_WR;
	a->max_sge = LOOP_MAX_SGE;
	a->max_cq = 2 * LOOP_MAX_QP;
	a->max_cqe = LOOP_MAX_CQE;
	a->max_mr = LOOP_MAX_QP;
	a->max_pd = LOOP_MAX_QP;
	a->atomic_cap = IBV_ATOMIC_NONE;
	a->max_pkeys = 1;
	a->phys_port_cnt = 1;
	return 0;
}

static int loop_query_port(struct ibv_context *ibctx, uint8_t port_num,
			   struct ibv_port_attr *attr)
{
	(void)ibctx;

	if (port_num != 1)
		return EINVAL;
	memset(attr, 0, sizeof(*attr));
	attr->state = IBV_PORT_ACTIVE;
	attr->max_mtu = IBV_MTU_4096;
	attr->active_mtu = IBV_MTU_4096;
	attr->gid_tbl_len = 2;
	attr->max_msg_sz = LOOP_MAX_MSG;
	attr->pkey_tbl_len = 1;
	attr->lid = LOOP_LID;
	attr->max_vl_num = 1;
	attr->active_width = 1;
	attr->active_speed = 1;
	attr->phys_state = 5;		/* LinkUp */
	attr->link_layer = IBV_LINK_LAYER_ETHERNET;
	return 0;
}

static struct ibv_pd *loop_alloc_pd(struct ibv_context *ibctx)
{
	struct ibv_pd *pd = calloc(1, sizeof(*pd));

	if (!pd) {
		errno = ENOMEM;
		return NULL;
	}
	/* What ibv_cmd_alloc_pd() fills; the handle has no use here. */
	pd->context = ibctx;
	return pd;
}

static int loop_dealloc_pd(struct ibv_pd *pd)
{
	free(pd);
	return 0;
}

static struct ibv_mr *loop_reg_mr(struct ibv_pd *pd, void *addr,
				  size_t length, uint64_t hca_va, int access)
{
	struct verbs_mr *vmr;

	/* The copies use the process's own addresses: no other I/O address. */
	if (hca_va != (uintptr_t)addr) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	vmr = calloc(1, sizeof(*vmr));
	if (!vmr) {
		errno = ENOMEM;
		return NULL;
	}
	/*
	 * What ibv_cmd_reg_mr() fills, and what ibv_dereg_mr() reads back
	 * (mr_type, access); ibv_reg_mr() sets context, pd, addr and length
	 * on return.
	 */
	vmr->ibv_mr.context = pd->context;
	vmr->mr_type = IBV_MR_TYPE_MR;
	vmr->access = access;
	(void)length;
	pthread_mutex_lock(&loop_lock);
	vmr->ibv_mr.lkey = loop_next_key++;
	vmr->ibv_mr.rkey = vmr->ibv_mr.lkey;
	vmr->ibv_mr.handle = vmr->ibv_mr.lkey;
	pthread_mutex_unlock(&loop_lock);
	return &vmr->ibv_mr;
}

static int loop_dereg_mr(struct verbs_mr *vmr)
{
	free(vmr);
	return 0;
}

static struct ibv_cq *loop_create_cq(struct ibv_context *ibctx, int cqe,
				     struct ibv_comp_channel *channel,
				     int comp_vector)
{
	struct loop_cq *cq;

	/*
	 * verbs_init_cq() records the channel when this returns; here a CQ
	 * made with one joins the live CQs, whose events are counted.
	 */
	if (cqe < 1 || cqe > LOOP_MAX_CQE || comp_vector < 0 ||
	    comp_vector >= ibctx->num_comp_vectors) {
		errno = EINVAL;
		return NULL;
	}
	cq = calloc(1, sizeof(*cq));
	if (cq)
		cq->wc = calloc(cqe, sizeof(*cq->wc));
	if (!cq || !cq->wc) {
		free(cq);
		errno = ENOMEM;
		return NULL;
	}
	cq->size = cqe;
	/* What ibv_cmd_create_cq() fills; verbs_init_cq() does the rest. */
	cq->vcq.cq.cqe = cqe;
	if (channel) {
		pthread_mutex_lock(&loop_ev_lock);
		cq->live = true;
		cq->live_next = loop_live;
		loop_live = cq;
		pthread_mutex_unlock(&loop_ev_lock);
	}
	return &cq->vcq.cq;
}

/*
 * The closed() of verbs_darwin_comp_close(): the CQ leaves the live CQs (its
 * count of events read is final from here) and the number of its events
 * written and not read is returned. Under the layer's lock, or alone with
 * LOOP_KEEP_EVENTS.
 */
static unsigned int loop_comp_closed(struct ibv_cq *ibcq)
{
	struct loop_cq *cq = to_lcq(ibcq), **pp;
	unsigned int unread = 0;

	pthread_mutex_lock(&loop_ev_lock);
	for (pp = &loop_live; cq->live && *pp; pp = &(*pp)->live_next) {
		if (*pp != cq)
			continue;
		*pp = cq->live_next;
		cq->live = false;
		if ((int32_t)(cq->comp_written - cq->comp_read) > 0)
			unread = cq->comp_written - cq->comp_read;
		break;
	}
	cq->comp_unread = unread;
	pthread_mutex_unlock(&loop_ev_lock);
	return unread;
}

/*
 * As a kernel destroys a CQ on a channel: once nothing stops it, the CQ is
 * closed and its records not yet read are taken off its channel
 * (verbs_darwin_comp_close()), then the destruction waits until the events
 * read are acknowledged. With LOOP_KEEP_EVENTS the CQ is only closed and its
 * records stay. A wait that times out returns EBUSY with the CQ closed: its
 * events from then on are dropped by the reader.
 */
static int loop_destroy_cq(struct ibv_cq *ibcq)
{
	const char *keep = getenv("LOOP_KEEP_EVENTS");
	struct loop_cq *cq = to_lcq(ibcq);
	unsigned int dropped, unread;
	struct loop_qp *qp;
	uint32_t nread;

	pthread_mutex_lock(&loop_lock);
	for (qp = loop_qps; qp; qp = qp->next) {
		if (qp->vqp.qp.send_cq == ibcq || qp->vqp.qp.recv_cq == ibcq) {
			pthread_mutex_unlock(&loop_lock);
			return EBUSY;
		}
	}
	pthread_mutex_unlock(&loop_lock);

	if (ibcq->channel && keep && *keep) {
		loop_comp_closed(ibcq);
	} else if (ibcq->channel) {
		dropped = verbs_darwin_comp_close(ibcq, loop_comp_closed);
		pthread_mutex_lock(&loop_ev_lock);
		unread = cq->comp_unread;
		pthread_mutex_unlock(&loop_ev_lock);
		if (dropped != unread)
			fprintf(stderr,
				"loop: a CQ destroyed with %u events unread, "
				"%u records of it on its channel\n",
				unread, dropped);
	}
	pthread_mutex_lock(&loop_ev_lock);
	nread = cq->comp_read;
	pthread_mutex_unlock(&loop_ev_lock);

	if (loop_wait_acked(&ibcq->mutex, &ibcq->cond,
			    &ibcq->comp_events_completed, nread,
			    &ibcq->async_events_completed, 0))
		return EBUSY;
	free(cq->wc);
	free(cq);
	return 0;
}

/*
 * ibv_get_cq_event() hands out an event of the CQ: counted as read, unless
 * loop_comp_event_alive() counted it when the layer's reader asked.
 */
static void loop_cq_event(struct ibv_cq *ibcq)
{
	struct loop_cq *cq = to_lcq(ibcq);

	pthread_mutex_lock(&loop_ev_lock);
	if (cq->comp_taken)
		cq->comp_taken--;
	else
		cq->comp_read++;
	pthread_mutex_unlock(&loop_ev_lock);
}

static int loop_poll_cq(struct ibv_cq *ibcq, int num_entries,
			struct ibv_wc *wc)
{
	struct loop_cq *cq = to_lcq(ibcq);
	int n = 0;

	pthread_mutex_lock(&loop_lock);
	if (cq->overflow)
		n = -1;
	for (; n >= 0 && n < num_entries && cq->count; n++) {
		wc[n] = cq->wc[cq->head];
		cq->head = (cq->head + 1) % cq->size;
		cq->count--;
	}
	pthread_mutex_unlock(&loop_lock);
	return n;
}

/* Armed for the next completion; solicited_only is taken as "any". */
static int loop_req_notify_cq(struct ibv_cq *ibcq, int solicited_only)
{
	(void)solicited_only;

	pthread_mutex_lock(&loop_lock);
	to_lcq(ibcq)->armed = true;
	pthread_mutex_unlock(&loop_lock);
	return 0;
}

static struct ibv_qp *loop_create_qp(struct ibv_pd *pd,
				     struct ibv_qp_init_attr *attr)
{
	struct ibv_qp *ibqp;
	struct loop_qp *qp;

	if (attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (attr->srq || !attr->send_cq || !attr->recv_cq ||
	    attr->cap.max_send_wr > LOOP_MAX_WR ||
	    attr->cap.max_recv_wr > LOOP_MAX_WR ||
	    attr->cap.max_send_sge > LOOP_MAX_SGE ||
	    attr->cap.max_recv_sge > LOOP_MAX_SGE ||
	    attr->cap.max_inline_data > LOOP_MAX_INLINE) {
		errno = EINVAL;
		return NULL;
	}
	qp = calloc(1, sizeof(*qp));
	if (!qp) {
		errno = ENOMEM;
		return NULL;
	}
	qp->cap = attr->cap;
	if (!qp->cap.max_send_wr)
		qp->cap.max_send_wr = 1;
	if (!qp->cap.max_recv_wr)
		qp->cap.max_recv_wr = 1;
	attr->cap = qp->cap;
	qp->rq = calloc(qp->cap.max_recv_wr, sizeof(*qp->rq));
	if (!qp->rq) {
		free(qp);
		errno = ENOMEM;
		return NULL;
	}
	qp->sq_sig_all = attr->sq_sig_all;
	qp->state = IBV_QPS_RESET;
	qp->path_mtu = IBV_MTU_4096;
	qp->port_num = 1;

	/*
	 * What ibv_cmd_create_qp() and set_qp() (cmd_qp.c) fill for a
	 * provider with a kernel; ibv_create_qp() itself adds nothing.
	 */
	ibqp = &qp->vqp.qp;
	ibqp->context = pd->context;
	ibqp->qp_context = attr->qp_context;
	ibqp->pd = pd;
	ibqp->send_cq = attr->send_cq;
	ibqp->recv_cq = attr->recv_cq;
	ibqp->srq = attr->srq;
	ibqp->qp_type = attr->qp_type;
	ibqp->state = IBV_QPS_RESET;
	ibqp->events_completed = 0;
	pthread_mutex_init(&ibqp->mutex, NULL);
	pthread_cond_init(&ibqp->cond, NULL);
	qp->vqp.comp_mask = 0;

	pthread_mutex_lock(&loop_lock);
	ibqp->qp_num = loop_next_qpn++;
	ibqp->handle = ibqp->qp_num;
	qp->next = loop_qps;
	loop_qps = qp;
	pthread_mutex_lock(&loop_ev_lock);
	qp->async_next = loop_async_live;
	loop_async_live = qp;
	pthread_mutex_unlock(&loop_ev_lock);
	pthread_mutex_unlock(&loop_lock);
	return ibqp;
}

static int loop_query_qp(struct ibv_qp *ibqp, struct ibv_qp_attr *attr,
			 int attr_mask, struct ibv_qp_init_attr *init_attr)
{
	struct loop_qp *qp = to_lqp(ibqp);

	(void)attr_mask;

	memset(attr, 0, sizeof(*attr));
	memset(init_attr, 0, sizeof(*init_attr));
	pthread_mutex_lock(&loop_lock);
	attr->qp_state = qp->state;
	attr->cur_qp_state = qp->state;
	attr->path_mtu = qp->path_mtu;
	attr->sq_psn = qp->sq_psn;
	attr->rq_psn = qp->rq_psn;
	attr->dest_qp_num = qp->dest_qpn;
	attr->qp_access_flags = qp->access;
	attr->pkey_index = qp->pkey_index;
	attr->port_num = qp->port_num;
	pthread_mutex_unlock(&loop_lock);
	attr->path_mig_state = IBV_MIG_MIGRATED;
	attr->cap = qp->cap;
	attr->ah_attr.dlid = LOOP_LID;
	attr->ah_attr.port_num = 1;

	init_attr->qp_context = ibqp->qp_context;
	init_attr->send_cq = ibqp->send_cq;
	init_attr->recv_cq = ibqp->recv_cq;
	init_attr->srq = ibqp->srq;
	init_attr->cap = qp->cap;
	init_attr->qp_type = ibqp->qp_type;
	init_attr->sq_sig_all = qp->sq_sig_all;
	return 0;
}

/* The transitions of a UC or RC queue pair that the tests and examples use. */
static bool loop_transition_ok(enum ibv_qp_state cur, enum ibv_qp_state next,
			       int attr_mask)
{
	if (next == IBV_QPS_RESET || next == IBV_QPS_ERR)
		return true;
	switch (cur) {
	case IBV_QPS_RESET:
		return next == IBV_QPS_INIT;
	case IBV_QPS_INIT:
		if (next == IBV_QPS_RTR)
			return attr_mask & IBV_QP_DEST_QPN;
		return next == IBV_QPS_INIT;
	case IBV_QPS_RTR:
	case IBV_QPS_RTS:
		return next == IBV_QPS_RTS;
	default:
		return false;
	}
}

static int loop_modify_qp(struct ibv_qp *ibqp, struct ibv_qp_attr *attr,
			  int attr_mask)
{
	struct loop_qp *qp = to_lqp(ibqp);
	enum ibv_qp_state cur, next;
	int ret = 0;

	pthread_mutex_lock(&loop_lock);
	cur = (attr_mask & IBV_QP_CUR_STATE) ? attr->cur_qp_state : qp->state;
	next = (attr_mask & IBV_QP_STATE) ? attr->qp_state : cur;
	if (!loop_transition_ok(cur, next, attr_mask) ||
	    ((attr_mask & IBV_QP_PORT) && attr->port_num != 1)) {
		ret = EINVAL;
		goto out;
	}
	if (attr_mask & IBV_QP_DEST_QPN)
		qp->dest_qpn = attr->dest_qp_num;
	if (attr_mask & IBV_QP_PATH_MTU)
		qp->path_mtu = attr->path_mtu;
	if (attr_mask & IBV_QP_SQ_PSN)
		qp->sq_psn = attr->sq_psn;
	if (attr_mask & IBV_QP_RQ_PSN)
		qp->rq_psn = attr->rq_psn;
	if (attr_mask & IBV_QP_ACCESS_FLAGS)
		qp->access = attr->qp_access_flags;
	if (attr_mask & IBV_QP_PORT)
		qp->port_num = attr->port_num;
	if (attr_mask & IBV_QP_PKEY_INDEX)
		qp->pkey_index = attr->pkey_index;

	qp->state = next;
	if (next == IBV_QPS_RESET && cur != IBV_QPS_RESET) {
		loop_drop_pending(qp);
		qp->rq_head = 0;
		qp->rq_count = 0;
	} else if (next == IBV_QPS_ERR && cur != IBV_QPS_ERR) {
		loop_drop_pending(qp);
		loop_flush_recv(qp);
		/* This provider's one asynchronous event, for the tests. */
		if (verbs_darwin_async_event(ibqp->context, (uintptr_t)ibqp,
					     IBV_EVENT_QP_FATAL) == 0)
			qp->async_reported++;
	} else {
		loop_deliver(qp);
	}
out:
	pthread_mutex_unlock(&loop_lock);
	return ret;
}

/*
 * verbs_darwin_async_close()'s closed(), under the layer's lock with
 * loop_lock held by loop_destroy_qp(): the QP leaves the reader's list,
 * its count of events read is kept for the wait, and the number raised and
 * not read is returned.
 */
static unsigned int loop_async_closed(uint64_t element)
{
	struct loop_qp **pp;
	unsigned int unread = 0;

	loop_closed_read = 0;
	pthread_mutex_lock(&loop_ev_lock);
	for (pp = &loop_async_live; *pp; pp = &(*pp)->async_next) {
		if ((uintptr_t)&(*pp)->vqp.qp != element)
			continue;
		loop_closed_read = (*pp)->async_read;
		unread = (*pp)->async_reported - (*pp)->async_read;
		*pp = (*pp)->async_next;
		break;
	}
	pthread_mutex_unlock(&loop_ev_lock);
	return unread;
}

static int loop_destroy_qp(struct ibv_qp *ibqp)
{
	struct loop_qp *qp = to_lqp(ibqp);
	struct loop_qp **pp;
	uint32_t read;

	/* no event raised for it from here (loop_modify_qp raises under
	 * loop_lock); its unread ones dropped; those read waited for */
	pthread_mutex_lock(&loop_lock);
	verbs_darwin_async_close(ibqp->context, (uintptr_t)ibqp,
				 loop_async_closed);
	read = loop_closed_read;
	pthread_mutex_unlock(&loop_lock);
	if (loop_wait_acked(&ibqp->mutex, &ibqp->cond, &ibqp->events_completed,
			    read, &ibqp->events_completed, read))
		return EBUSY;

	pthread_mutex_lock(&loop_lock);
	for (pp = &loop_qps; *pp && *pp != qp; pp = &(*pp)->next)
		;
	if (*pp)
		*pp = qp->next;
	loop_drop_pending(qp);
	loop_forget_sender(qp);
	pthread_mutex_unlock(&loop_lock);
	free(qp->rq);
	free(qp);
	return 0;
}

/* One send work request; 0 or an errno value. Called with loop_lock held. */
static int loop_send_one(struct loop_qp *qp, const struct ibv_send_wr *wr)
{
	struct loop_msg *msg;
	struct loop_qp *dst;
	uint64_t len = 0;
	uint32_t off = 0;
	int i;

	if (wr->opcode != IBV_WR_SEND || qp->state != IBV_QPS_RTS ||
	    wr->num_sge < 0 || (uint32_t)wr->num_sge > qp->cap.max_send_sge)
		return EINVAL;
	if (qp->sq_count >= qp->cap.max_send_wr)
		return ENOMEM;
	for (i = 0; i < wr->num_sge; i++)
		len += wr->sg_list[i].length;
	if (len > LOOP_MAX_MSG ||
	    ((wr->send_flags & IBV_SEND_INLINE) &&
	     len > qp->cap.max_inline_data))
		return EINVAL;

	/* Copied now: the buffer of an inline send is free on return. */
	msg = malloc(sizeof(*msg) + len);
	if (!msg)
		return ENOMEM;
	for (i = 0; i < wr->num_sge; i++) {
		if (wr->sg_list[i].length)
			memcpy(msg->data + off,
			       (void *)(uintptr_t)wr->sg_list[i].addr,
			       wr->sg_list[i].length);
		off += wr->sg_list[i].length;
	}
	msg->next = NULL;
	msg->src = qp;
	msg->wr_id = wr->wr_id;
	msg->len = len;
	msg->signaled = qp->sq_sig_all || (wr->send_flags & IBV_SEND_SIGNALED);

	dst = loop_find_qp(qp->dest_qpn);
	if (!dst || dst->state == IBV_QPS_RESET || dst->state == IBV_QPS_ERR) {
		/* Nobody to take it: a UC send is lost, an RC send fails. */
		if (qp->vqp.qp.qp_type == IBV_QPT_RC)
			loop_complete(qp->vqp.qp.send_cq, wr->wr_id,
				      IBV_WC_RETRY_EXC_ERR, IBV_WC_SEND,
				      msg->len, qp->vqp.qp.qp_num, 0);
		else if (msg->signaled)
			loop_complete(qp->vqp.qp.send_cq, wr->wr_id,
				      IBV_WC_SUCCESS, IBV_WC_SEND, msg->len,
				      qp->vqp.qp.qp_num, 0);
		free(msg);
		return 0;
	}
	if (dst->pending_tail)
		dst->pending_tail->next = msg;
	else
		dst->pending = msg;
	dst->pending_tail = msg;
	qp->sq_count++;
	loop_deliver(dst);
	return 0;
}

static int loop_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr,
			  struct ibv_send_wr **bad_wr)
{
	int ret = 0;

	pthread_mutex_lock(&loop_lock);
	for (; wr; wr = wr->next) {
		ret = loop_send_one(to_lqp(ibqp), wr);
		if (ret) {
			*bad_wr = wr;
			break;
		}
	}
	pthread_mutex_unlock(&loop_lock);
	return ret;
}

static int loop_post_recv(struct ibv_qp *ibqp, struct ibv_recv_wr *wr,
			  struct ibv_recv_wr **bad_wr)
{
	struct loop_qp *qp = to_lqp(ibqp);
	int ret = 0;

	pthread_mutex_lock(&loop_lock);
	for (; wr; wr = wr->next) {
		struct loop_recv *rwr;

		if (qp->state == IBV_QPS_RESET || wr->num_sge < 0 ||
		    (uint32_t)wr->num_sge > qp->cap.max_recv_sge)
			ret = EINVAL;
		else if (qp->rq_count == qp->cap.max_recv_wr)
			ret = ENOMEM;
		if (ret) {
			*bad_wr = wr;
			break;
		}
		rwr = &qp->rq[(qp->rq_head + qp->rq_count) %
			      qp->cap.max_recv_wr];
		rwr->wr_id = wr->wr_id;
		rwr->num_sge = wr->num_sge;
		if (wr->num_sge)
			memcpy(rwr->sge, wr->sg_list,
			       wr->num_sge * sizeof(*wr->sg_list));
		qp->rq_count++;
	}
	if (qp->state == IBV_QPS_ERR)
		loop_flush_recv(qp);
	else
		loop_deliver(qp);
	pthread_mutex_unlock(&loop_lock);
	return ret;
}

static void loop_free_context(struct ibv_context *ibctx)
{
	struct loop_context *ctx =
		container_of(ibctx, struct loop_context, vctx.context);

	verbs_uninit_context(&ctx->vctx);
	free(ctx);
}

static const struct verbs_context_ops loop_ctx_ops = {
	.alloc_pd = loop_alloc_pd,
	.cq_event = loop_cq_event,
	.create_cq = loop_create_cq,
	.create_qp = loop_create_qp,
	.dealloc_pd = loop_dealloc_pd,
	.dereg_mr = loop_dereg_mr,
	.destroy_cq = loop_destroy_cq,
	.destroy_qp = loop_destroy_qp,
	.free_context = loop_free_context,
	.modify_qp = loop_modify_qp,
	.poll_cq = loop_poll_cq,
	.post_recv = loop_post_recv,
	.post_send = loop_post_send,
	.query_device_ex = loop_query_device_ex,
	.query_port = loop_query_port,
	.query_qp = loop_query_qp,
	.reg_mr = loop_reg_mr,
	.req_notify_cq = loop_req_notify_cq,
};

/* ---- device operations ------------------------------------------------- */

static struct verbs_context *loop_alloc_context(struct ibv_device *ibdev,
						int cmd_fd, void *private_data)
{
	struct loop_context *ctx;

	(void)private_data;

	/* cmd_fd is the library's; verbs_uninit_context() closes it. */
	ctx = verbs_init_and_alloc_context(ibdev, cmd_fd, ctx, vctx,
					   RDMA_DRIVER_UNKNOWN);
	if (!ctx)
		return NULL;
	/* What ibv_cmd_get_context() fills. */
	ctx->vctx.context.num_comp_vectors = 1;
	verbs_set_ops(&ctx->vctx, &loop_ctx_ops);
	return &ctx->vctx;
}

static struct verbs_device *loop_alloc_device(struct verbs_sysfs_dev *sysfs_dev)
{
	struct loop_device *dev;

	if (!sysfs_dev->provider_data)
		return NULL;
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;
	dev->hw = sysfs_dev->provider_data;
	return &dev->vdev;
}

static void loop_uninit_device(struct verbs_device *vdev)
{
	free(container_of(vdev, struct loop_device, vdev));
}

static const struct verbs_match_ent loop_match_table[] = {
	VERBS_MODALIAS_MATCH("loop:*", NULL),
	{},
};

static const struct verbs_device_ops loop_dev_ops = {
	.name = "loop",
	.match_min_abi_version = LOOP_ABI_VERSION,
	.match_max_abi_version = LOOP_ABI_VERSION,
	.match_table = loop_match_table,
	.alloc_device = loop_alloc_device,
	.uninit_device = loop_uninit_device,
	.alloc_context = loop_alloc_context,
};

PROVIDER_DRIVER(loop, loop_dev_ops);

/* ---- what the kernel would say: infiniband/darwin.h -------------------- */

static int loop_enumerate(void (*found)(void *arg,
					const struct verbs_darwin_dev *dev),
			  void *arg)
{
	struct verbs_darwin_dev d;
	unsigned int i;

	for (i = 0; i < LOOP_NUM_DEVS; i++) {
		memset(&d, 0, sizeof(d));
		snprintf(d.name, sizeof(d.name), "loop%u", loop_hws[i].idx);
		snprintf(d.modalias, sizeof(d.modalias), "%s", LOOP_MODALIAS);
		d.driver_id = RDMA_DRIVER_UNKNOWN;
		d.abi_ver = LOOP_ABI_VERSION;
		d.node_type = IBV_NODE_CA;
		d.node_guid = loop_hws[i].guid;
		d.num_ports = 1;
		d.caps = VERBS_DARWIN_CAP_EVENTS;
		d.provider_data = &loop_hws[i];
		found(arg, &d);
	}
	return 0;
}

/*
 * GID 0: link-local, fe80::/64 with the node GUID as interface identifier.
 * GID 1: the IPv4-mapped address ::ffff:192.0.2.<idx + 1>.
 * Written as sysfs writes a GID: eight groups of four hex digits.
 */
static void loop_gid_text(const struct loop_hw *hw, int index, char *text,
			  size_t size)
{
	uint8_t raw[16] = { 0 };
	size_t n = 0;
	int i;

	if (index == 0) {
		raw[0] = 0xfe;
		raw[1] = 0x80;
		for (i = 0; i < 8; i++)
			raw[8 + i] = hw->guid >> (56 - 8 * i);
	} else {
		raw[10] = 0xff;
		raw[11] = 0xff;
		raw[12] = 192;
		raw[14] = 2;
		raw[15] = hw->idx + 1;
	}
	for (i = 0; i < 8 && n < size; i++)
		n += snprintf(text + n, size - n, "%s%02x%02x", i ? ":" : "",
			      raw[2 * i], raw[2 * i + 1]);
}

static ssize_t loop_read_attr(void *provider_data, const char *path,
			      char *buf, size_t size)
{
	static const struct {
		const char *path;
		const char *text;
	} fixed[] = {
		{ "ports/1/gid_attrs/types/0", "IB/RoCE v1" },
		{ "ports/1/gid_attrs/types/1", "RoCE v2" },
		{ "ports/1/pkeys/0", "0xffff" },
		{ "board_id", "loop" },
		{ "fw_ver", "1.0.0" },
		{ "hca_type", "loop" },
		{ "hw_rev", "0" },
		{ "node_type", "1: CA" },
		/* In case the library reads it rather than taking modalias. */
		{ "device/modalias", LOOP_MODALIAS },
	};
	const struct loop_hw *hw = provider_data;
	char text[64];
	unsigned int i;

	if (!size) {
		errno = EINVAL;
		return -1;
	}
	text[0] = '\0';
	if (!strcmp(path, "ports/1/gids/0") || !strcmp(path, "ports/1/gids/1"))
		loop_gid_text(hw, path[strlen(path) - 1] - '0', text,
			      sizeof(text));
	else if (!strcmp(path, "node_guid"))
		snprintf(text, sizeof(text), "%04x:%04x:%04x:%04x",
			 (unsigned int)(hw->guid >> 48) & 0xffff,
			 (unsigned int)(hw->guid >> 32) & 0xffff,
			 (unsigned int)(hw->guid >> 16) & 0xffff,
			 (unsigned int)hw->guid & 0xffff);
	for (i = 0; !text[0] && i < sizeof(fixed) / sizeof(fixed[0]); i++)
		if (!strcmp(path, fixed[i].path))
			snprintf(text, sizeof(text), "%s", fixed[i].text);
	if (!text[0]) {
		errno = ENOENT;
		return -1;
	}
	snprintf(buf, size, "%s", text);
	return strlen(buf);
}

/*
 * fork() needs no advice with this provider: it maps nothing of a device
 * and copies every message between the caller's buffers in the process.
 * LOOP_FORK_NEEDED, set and not empty, makes it say no, so that a test can
 * see the library's other answer (tests/darwin/test_fork.c).
 */
static int loop_fork_unneeded(void)
{
	const char *v = getenv("LOOP_FORK_NEEDED");

	return !(v && *v);
}

/*
 * The layer's reader took a record naming ibcq off a channel and asks
 * before the library follows it: looked up by value among the live CQs,
 * never followed; a live CQ's event is counted as read here. Called with
 * the layer's lock held.
 */
static int loop_comp_event_alive(struct ibv_cq *ibcq)
{
	struct loop_cq *cq;

	pthread_mutex_lock(&loop_ev_lock);
	for (cq = loop_live; cq && &cq->vcq.cq != ibcq; cq = cq->live_next)
		;
	if (cq) {
		cq->comp_read++;
		cq->comp_taken++;
	}
	pthread_mutex_unlock(&loop_ev_lock);
	return cq != NULL;
}

/*
 * The same for a record of the asynchronous descriptor that names an object
 * (darwin.h, async_event_alive()): a live QP's event is counted as read.
 */
static int loop_async_event_alive(uint64_t element, uint32_t event_type)
{
	struct loop_qp *qp;

	(void)event_type;
	pthread_mutex_lock(&loop_ev_lock);
	for (qp = loop_async_live; qp && (uintptr_t)&qp->vqp.qp != element;
	     qp = qp->async_next)
		;
	if (qp)
		qp->async_read++;
	pthread_mutex_unlock(&loop_ev_lock);
	return qp != NULL;
}

static const struct verbs_darwin_ops loop_darwin_ops = {
	.enumerate = loop_enumerate,
	.read_attr = loop_read_attr,
	.fork_unneeded = loop_fork_unneeded,
	.comp_event_alive = loop_comp_event_alive,
	.async_event_alive = loop_async_event_alive,
};

static __attribute__((constructor)) void loop_darwin_init(void)
{
	verbs_darwin_register(&loop_darwin_ops);
}
