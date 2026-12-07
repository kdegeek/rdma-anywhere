/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * verbs_priv.h - what the engine's verbs layer (verbs_front.c) shares with the engine's other files, and with nothing
 * outside the engine: a receive as the verbs layer keeps it, a shared receive queue, and the calls that another
 * receive path (datagrams, the one-sided operations) makes into them. Not an interface of the library.
 */
#ifndef RDMANY_VERBS_PRIV_H
#define RDMANY_VERBS_PRIV_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include <infiniband/verbs.h>

#include "rdmany/transport.h"

struct rdmany_verbs_dev;

/* A receive as posted: its scatter list checked against the regions (verbs_front.c, sges_to_iov), and the region that
 * holds its first entry (NULL with no entry). */
struct rdmany_verbs_rwr {
	uint64_t wr_id;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	int niov;
	void *region;
	size_t region_len;
	uint32_t keys[RDMANY_MAX_IOV];       /* the keys its entries name (recv_forget) */
	int dead;                 /* its memory was deregistered before the queue pair had a peer (recv_forget) */
};

/*
 * A shared receive queue (the engine's design notes, section 23). Its receives are taken, oldest first, by the messages
 * of its queue pairs as they come (rdmany_verbs_srq_take): a queue pair attached to it offers its peer credits in the
 * receive area's arena with no receive bound to them (transport.c, RDMANY_CHAN_SHARED), and how many each holds is
 * the rule of srq_offer. Locking: completion queue, then queue pair, then this queue's lock (innermost); a post
 * takes this lock alone.
 */
struct rdmany_verbs_srq {
	struct ibv_srq ibv;
	struct rdmany_verbs_dev *dev;
	atomic_flag lock;
	struct rdmany_verbs_rwr *ring;    /* the receives posted, oldest first */
	unsigned cap, head, count;/* count: posted and not yet taken */
	unsigned max_sge;
	unsigned limit;           /* armed limit; 0: not armed */
	uint32_t credit_cap;      /* the largest receive posted so far, as a credit can carry it */
	int cap_known;            /* a receive was posted at least once: credits may be offered */
	unsigned credits_out;     /* credits outstanding on the channels of its live queue pairs */
	unsigned nqps;            /* queue pairs attached: EBUSY at destroy while not 0 */
	struct rdmany_verbs_srq *next_live;     /* every shared receive queue of the process (g_srqs, under g_qps_lock), for
					 * ibv_dereg_mr (recv_forget) */
};

/* For a receive path without credits (datagrams): the shared receive queue's head receive, or 0 when the queue is
 * empty. Callable under a link's lock: the queue's lock is a leaf. It fires the limit (rdmany_srq_event_hook) when the
 * receives left fall below it. What a datagram does with a receive too short for it is the caller's. */
int rdmany_verbs_srq_take(struct rdmany_verbs_srq *srq, struct rdmany_verbs_rwr *out);

/* Before a cause moves a queue pair to the error state: the affiliated error to give then instead of
 * IBV_EVENT_QP_FATAL (IBV_EVENT_QP_ACCESS_ERR, IBV_EVENT_QP_REQ_ERR). The first one named stands; the queue pair's
 * lock held. */
void rdmany_verbs_qp_affiliated(struct ibv_qp *qp, int event);

#endif
