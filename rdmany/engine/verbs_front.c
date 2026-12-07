// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * verbs_front.c - the verbs calls of librdmany-engine (the engine's design notes, section 9).
 *
 * Unreliable-connection queue pairs implemented in software on the rdma-anywhere
 * transport: two-sided send and receive, polled completion queues, no
 * interrupts. Provider-private structures embed the public ibv_* structure
 * first, so that the public pointer is the private one.
 *
 * Locking: completion queue lock, then queue pair lock; never two completion
 * queue locks at once.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

#include <infiniband/verbs.h>

/* rdma-core's header (and Apple's, which derives from it) turns two of the
 * calls into macros over inline wrappers; the wrappers end in the exported
 * symbols defined here. There the symbol ibv_query_port takes the
 * compatibility structure, a prefix of struct ibv_port_attr. */
#ifdef ibv_query_port
#undef ibv_query_port
#define RDMANY_VERBS_PORT_ATTR struct _compat_ibv_port_attr
#else
#define RDMANY_VERBS_PORT_ATTR struct ibv_port_attr
#endif
#ifdef ibv_reg_mr
#undef ibv_reg_mr
#endif

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"
#include "rdmany/transport.h"
#include "verbs_priv.h"

/* Devices of one process: the engine's own list and a glue's (provider.c adds one per cable position or join it
 * holds, and one per routed peer it reaches, up to RDMANY_MAX_FAR = 256 of those): room for both, with a margin.
 * A full table refuses the next device with a line (rdmany_verbs_device_add), never silently. */
#define RDMANY_VERBS_MAX_DEVS   512
#define RDMANY_VERBS_MAX_MRS    16384
#define RDMANY_VERBS_MAX_INLINE 256
#define RDMANY_VERBS_NOTE_MIN   16384           /* sends from this size on may leave straight from their region (zero copy) */
#define RDMANY_VERBS_MAX_WR     4096
#define RDMANY_VERBS_MAX_RD     16              /* reads outstanding per queue pair, each way (max_qp_rd_atom) */
#define RDMANY_VERBS_ACK_EVERY  32              /* an acknowledgement asked at least every this many one-sided requests */
#define RDMANY_VERBS_REMOTE_FLAGS (IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_ATOMIC)

/* The provider (rdmany/providers/rdmany) hands rdma-core's structures to this engine as they are: their layout here
 * must be rdma-core's. The fields that once differed, pinned (LP64). */
_Static_assert(offsetof(struct ibv_send_wr, wr.atomic.remote_addr) == offsetof(struct ibv_send_wr, wr.rdma.remote_addr) &&
	       offsetof(struct ibv_send_wr, wr.atomic.remote_addr) == 40 && offsetof(struct ibv_send_wr, wr.atomic.compare_add) == 48 &&
	       offsetof(struct ibv_send_wr, wr.atomic.swap) == 56 && offsetof(struct ibv_send_wr, wr.atomic.rkey) == 64,
	       "struct ibv_send_wr's atomic member must have rdma-core's layout");
#define RDMANY_VERBS_MAX_AH     16384           /* address handles per process, as the Linux module counts them per device */
#define RDMANY_VERBS_MAX_SRQ    1024            /* shared receive queues per device (the module's RDMANY_TB_MAX_SRQ) */
#define RDMANY_VERBS_SRQ_CREDITS 16             /* credits one attached queue pair may hold (RDMANY_SRQ_CREDITS) */

/* The table of devices (g_devs) is the engine's own list (devices_init, from the bottom) and a glue's devices
 * (rdmany_verbs_device_add, from the top): an entry is taken and freed under g_add_lock (ops not NULL: taken). What an open
 * changes (node, info, opens) is the device's lock's; rdmany_verbs_device_del takes both, the table's first. */
struct rdmany_verbs_dev {
	struct ibv_device ibv;
	char spec[RDMANY_SPEC_MAX];
	const struct rdmany_backend_ops *ops;
	pthread_mutex_t lock;
	struct rdmany_node *node;
	/* The loop node (the engine's design notes, section 29): the cable back end over a link whose far end is this end
	 * (link_loop.c), opened at the device's first queue pair whose destination is the device itself (loop_open)
	 * and closed with the node. Its queue pairs take the path, and pass the checks, of a cable's. NULL: none. */
	struct rdmany_node *loop;
	struct rdmany_node_info info;
	int opens;
	/* Queue pair numbers (transport.h: generation << k | index, k = info.qpn_bits), under the device's lock. The
	 * engine hands them out on its own devices; a glue's numbers come from its system (rdmany_verbs_create_qp_num) and
	 * only their index's width is checked. max_qp is the index space: 2^k - 3 (indices 0, 1 and 2^k - 1 are
	 * never handed out), the figure query_device reports and ibv_create_qp holds (ENOMEM past it). */
	unsigned nqps, max_qp;
	uint64_t *qpn_used;           /* indices handed out by the engine, a bit each; NULL until the first */
	uint32_t *qpn_gen;            /* the generation last handed out at each index, UINT32_MAX: never */
	int dg_wait_expired;            /* datagrams toward this link waited RDMANY_UD_WAIT_MS for it to come up, in vain:
					 * the next ones are dropped at once until it is up (a datagram queue pair's lock) */
	int dg_said;                    /* the line for that was printed */
	struct rdmany_link_ep *ep;         /* the back end's endpoint of its link while open: which link a datagram came
					 * through (compared, never followed) */
	uint32_t far_port;              /* while open: the port of its link's far end as the link itself knows it
					 * (RDMANY_PEER_PORT; RDMANY_PEER_NONE: none), a received datagram's source (ud_source) */
	union ibv_gid own_gid;          /* a glue's device: the GID this end sends from, as the application's table has
					 * it (the source GID of its first address handle with one: rdmany_verbs_create_ah_on) */
	int own_gid_state;              /* 0 none yet, 1 being written, 2 set (written once) */
	struct rdmany_dgram_stats dstats;  /* its datagrams' counts (atomic adds): rdmany_verbs_dgram_stats_dev */
	uint64_t mg_sent, mg_resent, mg_losses; /* its link's frames sent, sent again for a loss, and losses made good, over its
					 * opens so far (the
					 * device's lock): the marginal link's line (marginal_add) */
	unsigned nsrq;                  /* shared receive queues made and not destroyed (the device's lock) */
	uint32_t next_srq;
	struct ibv_mr *mrs[RDMANY_VERBS_MAX_MRS];       /* by key index (key_index) */
	uint32_t key_tags[RDMANY_VERBS_MAX_MRS];        /* the last tag given at each index (the engine's own keys) */
};

struct rdmany_verbs_ctx {
	struct ibv_context ibv;
	struct rdmany_verbs_dev *dev;
};

struct rdmany_verbs_mr {
	struct ibv_mr ibv;
	struct rdmany_verbs_dev *dev;     /* outlives the context: a caller may deregister after closing it */
	uint64_t iova;            /* the address a peer names the region's first byte by (ibv_reg_mr_iova2; else addr) */
	int access;               /* IBV_ACCESS_* as registered */
};

struct rdmany_verbs_ah;

struct rdmany_verbs_swr {
	uint64_t wr_id;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	int niov;
	unsigned flags;
	void *copy;               /* inline data kept while the request waits */
	void *region;             /* its registered region when the message may leave straight from it, else NULL */
	size_t region_len;
	int opcode;               /* IBV_WR_* */
	uint64_t raddr;           /* one-sided: the peer's address, its key, the bytes, the immediate (a datagram's too) */
	uint32_t rkey, total, imm;
	uint64_t compare_add, swap;       /* an atomic's operands */
	int last;                 /* the last request of its post (an acknowledgement is asked) */
	uint32_t lkey[RDMANY_MAX_IOV];       /* a read's or an atomic's: the keys of its destinations, checked again when it
	                                   * goes to the back end (sges_still) */
	/* a datagram queue pair's (section 24): its address handle (a reference held while the request waits), and
	 * what the request said of the destination */
	struct rdmany_verbs_ah *ah;
	uint32_t remote_qpn, remote_qkey;
	int with_imm;
};

struct rdmany_verbs_held {                /* a completion kept until its frames have left this host, and, on a reliable */
	uint64_t wr_id;           /* queue pair, until the peer has taken the message or answered the request */
	uint64_t mark;
	uint64_t ack;             /* the message's number on its channel; 0: no acknowledgement awaited */
	uint64_t rseq;            /* a one-sided request's number (64 bits from 1, never wrapping), when onesided */
	uint8_t onesided;         /* rseq is a one-sided request's: the peer's answer is awaited (never "rseq != 0",
				   * which a wrapped number would break) */
	uint8_t wait;             /* RDMANY_VERBS_W_*: what rseq awaits */
	uint8_t silent;           /* unsignaled: no completion on success (an error is always reported) */
	uint8_t opcode;           /* the completion's (enum ibv_wc_opcode) */
	uint8_t read;             /* a read or an atomic: it counts against max_rd_atomic until it completes */
	uint32_t byte_len;
	uint32_t over;            /* the link's count of units given up on beyond this queue pair's retry count, when the
				   * message was sent (rc_retries_over) */
};
#define RDMANY_VERBS_W_NAK      0         /* only a refusal (the request goes with a message the peer takes) */
#define RDMANY_VERBS_W_ACK      1         /* the peer's acknowledgement */
#define RDMANY_VERBS_W_DATA     2         /* its data here (a read, or an atomic's value found) */

struct rdmany_verbs_qp;
struct rdmany_verbs_ud;

struct rdmany_verbs_cq {
	struct ibv_cq ibv;
	atomic_flag lock;
	struct ibv_wc *ring;
	unsigned cap, head, count;
	atomic_uint held;         /* completions kept back by its queue pairs: their room is reserved */
	struct rdmany_verbs_qp *send_qps, *recv_qps;
	int nqps;
	unsigned nrecv;           /* queue pairs on recv_qps */
	unsigned nsrq;            /* of those, attached to a shared receive queue: the walk then starts in turn */
	unsigned rr;              /* where the next walk of recv_qps starts, when nsrq is not 0 */
};

#ifdef RDMANY_VERBS_QP_EX
/* One work request of an ibv_wr_* batch (wr_start .. wr_complete): the request as ibv_post_send takes it, its scatter
 * list, and its inline data, copied at the setter's call. */
struct rdmany_verbs_bwr {
	struct ibv_send_wr wr;
	struct ibv_sge sge[RDMANY_MAX_IOV];
	uint32_t inl_len;
	int inl;                          /* the data is inl[], not the scatter list */
	uint8_t data[RDMANY_VERBS_MAX_INLINE];
};
#endif

struct rdmany_verbs_qp {
	union {
		struct ibv_qp ibv;
#ifdef RDMANY_VERBS_QP_EX
		struct ibv_qp_ex qpx;     /* rdma-core's layout: its qp_base is ibv */
#endif
	};
	struct rdmany_verbs_dev *dev;
	atomic_flag lock;
	struct rdmany_chan *chan;
	int loop;                     /* its channel is on the device's loop node: its destination is its own device (set
	                               * with chan, at ready-to-receive) */
	struct ibv_qp_cap cap;
	int sq_sig_all;
	uint32_t dest_qpn;
	int dead;
	int peer_left;                /* it failed because its peer closed in order (qp_chan_failed); 0 once the
	                               * application moves it to the error state itself */
	int told;                     /* a glue's policy was told of its failure (rdmany_qp_failed_hook) */
	int rma_post_said;            /* the line of a one-sided request refused at its post was written (rma_post_refused) */
	int own_qpn;                  /* its number's index is the engine's to give back (qpn_take) */
	int app_err;                  /* its application moved it to the error state: what was under way then is flushed */
	struct rdmany_verbs_swr *sq;
	unsigned sq_head, sq_count;
	struct rdmany_verbs_held *held;       /* completions of sends whose frames point into the caller's memory */
	unsigned held_head, held_count, held_cap;
	uint64_t last_mark;           /* the latest such send of this queue pair, 0 once known to have left */
	uint64_t wait_since_ns;       /* its sends wait, or its receives are waited on, and its peer was never heard, since
	                               * then; 0: not so (peer_never_came) */
	int came_up;                  /* its channel was seen up since its binding: a receive's look asks no more
	                               * (recv_never_came) */
	uint64_t quiet_since_ns;      /* its peer closed in order and its receives are kept under the quiet rule, since
	                               * then; 0: not so */
	unsigned retry_cnt;           /* reliable: tries of a lost frame it allows (its retry_cnt; 7 when 0 or not given) */
	struct rdmany_verbs_rwr *early;       /* receives posted before the queue pair has a peer */
	unsigned early_count;
	struct rdmany_verbs_srq *srq;         /* the shared receive queue it takes its receives from, or NULL */
	unsigned srq_out;             /* its credits outstanding, as counted in srq->credits_out */
	int ev_said;                  /* the events of this entry into the error state were given (qp_entered_error) */
	int fail_cause;               /* why it entered the error state, for a glue (rdmany_verbs_qp_fail_cause): RDMANY_VERBS_QP_* (atomic);
	                               * 0 once moved back to RESET */
	int aff_event;                /* the affiliated error to give at the next entry into it, when a cause named one
	                               * (rdmany_verbs_qp_affiliated: QP_ACCESS_ERR, QP_REQ_ERR); else QP_FATAL */
#ifdef RDMANY_VERBS_QP_EX
	uint64_t send_ops;            /* IBV_QP_EX_WITH_* it was made for; 0: no ibv_qp_ex (ibv_qp_to_qp_ex: NULL) */
	pthread_mutex_t wr_lock;      /* the critical region wr_start .. wr_complete / wr_abort (valid when send_ops) */
	struct rdmany_verbs_bwr *batch;       /* the requests built since wr_start */
	unsigned batch_n, batch_cap;
	int batch_err;                /* the first fault of the batch (sticky): wr_complete returns it, posting nothing */
#endif
	int commit_post;              /* commit at each post (rdmany_verbs_qp_commit_at_post: its program sleeps on a channel) */
	struct rdmany_verbs_qp *next_send, *next_recv;
	struct rdmany_verbs_qp *next_live;    /* every queue pair of the process (g_qps), for ibv_dereg_mr (recv_forget) */
	/* one-sided operations */
	unsigned access;              /* IBV_QP_ACCESS_FLAGS */
	unsigned max_rd, max_dest_rd; /* IBV_QP_MAX_QP_RD_ATOMIC, IBV_QP_MAX_DEST_RD_ATOMIC (0 taken as 1) */
	uint64_t next_rseq;           /* the next one-sided request's number: 64 bits from 1, never wrapping (the wire carries
				       * the low 32: backend_link.c, tb_rseq_ext) */
	unsigned reads_out;           /* reads sent, not yet completed */
	unsigned unacked;             /* one-sided requests sent since an acknowledgement was last asked */
	unsigned rma_seen;            /* the back end's count of one-sided events when last looked at */
	int rma_qp;                   /* its entry is in the back end (rdmany_chan_rma_qp) */
	struct rdmany_verbs_ud *ud;           /* a datagram queue pair's own part (section 24); NULL for a connected one */
	struct rdmany_verbs_qp *next_queued;  /* g_queued: it has sends queued for want of room at its peer (g_queued_lock) */
	int on_queued;                /* on g_queued (g_queued_lock) */
	int no_drain;                 /* it failed by a message larger than its receive: nothing that had arrived after it is
	                               * taken (qp_set_state, rdmany_chan_stop) */
	struct rdmany_verbs_qp *next_unsettled;       /* g_unsettled: given its peer, its channel not up yet (g_unsettled_lock) */
	int on_unsettled;             /* on g_unsettled (g_unsettled_lock) */
#ifdef RDMANY_TESTING
	int test_destroyed;           /* RDMANY_TEST_KEEP_FREED=1: 1 its destroy under way, 2 destroyed (its struct kept in
	                               * place of the free): test_walk_state; atomic */
#endif
};

/* Every queue pair and every shared receive queue of the process, so that ibv_dereg_mr reaches the receives posted
 * into a region (recv_forget). Order: g_qps_lock, then a queue pair's lock or a shared receive queue's; nothing takes
 * g_qps_lock under a queue pair's, a queue's or a device's lock. */
static pthread_mutex_t g_qps_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_verbs_qp *g_qps;
static struct rdmany_verbs_srq *g_srqs;

/* datagram queue pairs (section 24), defined below with their data path */
static int ud_create(struct rdmany_verbs_qp *qp);
static void ud_destroy(struct rdmany_verbs_qp *qp);
static void ud_set_qkey(struct rdmany_verbs_qp *qp, uint32_t qkey);
struct rdmany_verbs_swr;
static int try_send_ud(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w);
static struct rdmany_dgram_stats g_dstats;
/* The queue pairs with sends queued for want of room at their peer (sq_count > 0). A host channel adapter sends a
 * posted request whatever completion queue the program polls; here a queued send leaves only from the library's
 * calls, so every poll of every completion queue also pushes these on (queued_progress), not only a poll of their own
 * send queue. Without it two ends that each wait on a different pair, with more sends posted than the peer's receives
 * take at once, wait for each other for ever (librdmacm's cmatose with several connections: cross-cq-progress).
 * Order: a queue's lock, a queue pair's, then g_queued_lock (a post that queues a send adds its pair under its two
 * locks); the walk holds g_queued_lock and only TRIES a queue's and a pair's, so neither order waits on the other.
 * A pair leaves the list when a walk finds its queue empty, or at its destroy. */
static atomic_flag g_queued_lock = ATOMIC_FLAG_INIT;
static struct rdmany_verbs_qp *g_queued;
static _Atomic unsigned g_nqueued;
static void queued_progress(void);

/* The queue pairs given their peer whose channel is not up yet. A channel comes up only once its peer's slot echoes
 * its own (transport.c, RDMANY_CH_ECHO_GEN), and so only once each end has looked after the other's slot came: an end
 * that binds and then calls nothing (a one-sided target waiting on memory) would keep its peer from coming up. The
 * link's helper settles these, about once a period, until they are up or have failed (unsettled_progress, from
 * verbs_pass), as the provider's own pass does for its queue pairs (provider.c, rdmany_link_pass); never from a
 * poll, which pays nothing for them. Same order as g_queued: a pair is added under its own lock (its binding); the
 * walk holds g_unsettled_lock and only TRIES a queue's and a pair's lock; a destroy takes the pair off (no queue's or
 * pair's lock held) before anything of it goes, waiting for a walk under way. */
static atomic_flag g_unsettled_lock = ATOMIC_FLAG_INIT;
static struct rdmany_verbs_qp *g_unsettled;
static _Atomic unsigned g_nunsettled;
static void verbs_pass(void);

/* Entries are allocated when first taken and never freed (a freed one is taken again): a device holds its table of
 * regions (128 KiB), so a table of 512 devices in place would weigh 64 MiB in every process. The pointers are
 * stored under g_add_lock and read with acquire loads anywhere (dev_ours). */
static struct rdmany_verbs_dev *g_devs[RDMANY_VERBS_MAX_DEVS];
static int dev_rma(const struct rdmany_verbs_dev *d);
static int dev_atomic(const struct rdmany_verbs_dev *d);
static int g_ndevs;

/* Entry i, allocated if it never was. g_add_lock held. NULL without memory. */
static struct rdmany_verbs_dev *dev_at(int i)
{
	struct rdmany_verbs_dev *d = g_devs[i];

	if (!d && (d = calloc(1, sizeof(*d))))
		__atomic_store_n(&g_devs[i], d, __ATOMIC_RELEASE);
	return d;
}

/* Is d one of the table's entries (a device this engine handed out)? Any thread. */
static int dev_ours(const struct rdmany_verbs_dev *d)
{
	for (int i = 0; d && i < RDMANY_VERBS_MAX_DEVS; i++)
		if (__atomic_load_n(&g_devs[i], __ATOMIC_ACQUIRE) == d)
			return 1;
	return 0;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void spin_lock(atomic_flag *f)
{
	while (atomic_flag_test_and_set_explicit(f, memory_order_acquire))
		rdmany_arch_pause();
}

static void spin_unlock(atomic_flag *f)
{
	atomic_flag_clear_explicit(f, memory_order_release);
}

static int spin_trylock(atomic_flag *f)
{
	return !atomic_flag_test_and_set_explicit(f, memory_order_acquire);
}

/* A send of the pair was queued: the pair goes on g_queued, and the link's helper is told to push such sends (set
 * here, not at the engine's device list only: a glue's devices never pass through devices_init). Its send queue's
 * lock and its own held. */
static void queued_add(struct rdmany_verbs_qp *qp)
{
	/* relaxed: a helper's pass reads it with no lock (backend_link.c, tb_pass_hooks); once set it never changes */
	if (__atomic_load_n(&rdmany_verbs_pass_hook, __ATOMIC_RELAXED) != verbs_pass)
		__atomic_store_n(&rdmany_verbs_pass_hook, verbs_pass, __ATOMIC_RELAXED);
	spin_lock(&g_queued_lock);
	if (!qp->on_queued) {
		qp->on_queued = 1;
		qp->next_queued = g_queued;
		g_queued = qp;
		atomic_fetch_add_explicit(&g_nqueued, 1, memory_order_relaxed);
	}
	spin_unlock(&g_queued_lock);
}

/* The pair goes (its destroy): off g_queued. No queue's or pair's lock held. */
static void queued_forget(struct rdmany_verbs_qp *qp)
{
	spin_lock(&g_queued_lock);
	if (qp->on_queued) {
		for (struct rdmany_verbs_qp **pp = &g_queued; *pp; pp = &(*pp)->next_queued)
			if (*pp == qp) {
				*pp = qp->next_queued;
				break;
			}
		qp->on_queued = 0;
		atomic_fetch_sub_explicit(&g_nqueued, 1, memory_order_relaxed);
	}
	spin_unlock(&g_queued_lock);
}

int rdmany_verbs_glue_settles;

/* The pair was given its peer (its binding): on g_unsettled until its channel is up, and the link's helper is told to
 * settle such pairs; not under a glue that settles its pairs itself (rdmany_verbs_glue_settles). Its own lock held. */
static void unsettled_add(struct rdmany_verbs_qp *qp)
{
	if (__atomic_load_n(&rdmany_verbs_glue_settles, __ATOMIC_RELAXED))
		return;
#ifdef RDMANY_TESTING
	static _Atomic int no_pass = -1;        /* RDMANY_TEST_NO_SETTLE_PASS=1: no pass settles this process's pairs (a
						 * passive end between two passes, held there: drain-never-up) */
	if (atomic_load(&no_pass) < 0)
		atomic_store(&no_pass, getenv("RDMANY_TEST_NO_SETTLE_PASS") && atoi(getenv("RDMANY_TEST_NO_SETTLE_PASS")));
	if (atomic_load(&no_pass))
		return;
#endif
	/* relaxed: a helper's pass reads it with no lock (backend_link.c, tb_pass_hooks); once set it never changes */
	if (__atomic_load_n(&rdmany_verbs_pass_hook, __ATOMIC_RELAXED) != verbs_pass)
		__atomic_store_n(&rdmany_verbs_pass_hook, verbs_pass, __ATOMIC_RELAXED);
	spin_lock(&g_unsettled_lock);
	if (!qp->on_unsettled) {
		qp->on_unsettled = 1;
		qp->next_unsettled = g_unsettled;
		g_unsettled = qp;
		atomic_fetch_add_explicit(&g_nunsettled, 1, memory_order_relaxed);
	}
	spin_unlock(&g_unsettled_lock);
}

/* The pair goes (its destroy): off g_unsettled, once a walk under way is done with it. No queue's or pair's lock
 * held. */
static void unsettled_forget(struct rdmany_verbs_qp *qp)
{
#ifdef RDMANY_TESTING
	/* RDMANY_TEST_SETTLE_NO_FORGET=1: a destroy leaves the pair on the list, which a helper's pass then walks into
	 * freed memory (qp-settle-destroy must fail with it, under AddressSanitizer: test_verbs_asan) */
	static _Atomic int no_forget = -1;
	if (atomic_load(&no_forget) < 0)
		atomic_store(&no_forget, getenv("RDMANY_TEST_SETTLE_NO_FORGET") &&
			     atoi(getenv("RDMANY_TEST_SETTLE_NO_FORGET")));
	if (atomic_load(&no_forget))
		return;
#endif
	spin_lock(&g_unsettled_lock);
	if (qp->on_unsettled) {
		for (struct rdmany_verbs_qp **pp = &g_unsettled; *pp; pp = &(*pp)->next_unsettled)
			if (*pp == qp) {
				*pp = qp->next_unsettled;
				break;
			}
		qp->on_unsettled = 0;
		atomic_fetch_sub_explicit(&g_nunsettled, 1, memory_order_relaxed);
	}
	spin_unlock(&g_unsettled_lock);
}

/* A setting read once from the environment, by whichever thread asks first (each first reader stores the same
 * value): `dflt` when unset or empty. */
static long env_once(_Atomic long *cache, const char *name, long dflt)
{
	long v = atomic_load_explicit(cache, memory_order_relaxed);

	if (v == LONG_MIN) {
		const char *e = getenv(name);
		v = e && *e ? strtol(e, NULL, 0) : dflt;
		atomic_store_explicit(cache, v, memory_order_relaxed);
	}
	return v;
}

/* RDMANY_SRQ=0: this end implements no shared receive queue (the device says max_srq 0, and making one is
 * refused): the run that must fail without the feature. */
static int srq_enabled(void)
{
	static _Atomic long cached = LONG_MIN;
	return env_once(&cached, "RDMANY_SRQ", 1) != 0;
}

/* RDMANY_SRQ_CREDITS: the most credits one queue pair attached to a shared receive queue holds (1 to the credit
 * ring's length). */
static unsigned srq_ceiling(void)
{
	static _Atomic long cached = LONG_MIN;
	long v = env_once(&cached, "RDMANY_SRQ_CREDITS", RDMANY_VERBS_SRQ_CREDITS);
	return v < 1 ? 1 : v > (long)RDMANY_RING_LEN ? RDMANY_RING_LEN : (unsigned)v;
}

/* Tests only, compiled into the engine suite's test build alone (RDMANY_TESTING): RDMANY_TEST_SRQ_NO_LIMIT=1 never
 * fires the limit; RDMANY_TEST_SRQ_FLUSH_ON_CLOSE=1 flushes a shared receive queue's receives when one of its queue
 * pairs' peers closes in order. Both are what must not happen: the suite checks that its scenarios fail with them. */
#ifdef RDMANY_TESTING
static int srq_test_no_limit(void)
{
	static _Atomic long cached = LONG_MIN;
	return env_once(&cached, "RDMANY_TEST_SRQ_NO_LIMIT", 0) != 0;
}

static int srq_test_flush_on_close(void)
{
	static _Atomic long cached = LONG_MIN;
	return env_once(&cached, "RDMANY_TEST_SRQ_FLUSH_ON_CLOSE", 0) != 0;
}
#else
#define srq_test_no_limit() 0
#define srq_test_flush_on_close() 0
#endif

const struct rdmany_backend_ops *rdmany_backend_default(void)
{
	const char *name = getenv("RDMANY_BACKEND");
	if (name && !strcmp(name, "shm"))
		return &rdmany_backend_shm;
	if (name && !strcmp(name, "sim"))
		return &rdmany_backend_sim;
	if (name && !strcmp(name, "sim-route"))
		return &rdmany_backend_sim_route;
	if (name && !strcmp(name, "sim-lanes"))
		return &rdmany_backend_sim_lanes;
#ifdef RDMANY_UC
	if (name && !strcmp(name, "tbucsim"))
		return &rdmany_backend_tbucsim;
	if (name && !strcmp(name, "tbuc"))
		return &rdmany_backend_tbuc;
#endif
#ifdef __linux__
	if (name && !strcmp(name, "tb"))
		return &rdmany_backend_tb;
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_backend_tb_route;
	if (name && !strcmp(name, "tb-lanes"))
		return &rdmany_backend_tb_lanes;
	if (!getenv("RDMANY_SIM"))
		return &rdmany_backend_tb;
#endif
#ifdef __APPLE__
	if (name && !strcmp(name, "tb"))
		return &rdmany_backend_tb;
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_backend_tb_route;
	if (name && !strcmp(name, "tb-lanes"))
		return &rdmany_backend_tb_lanes;
	if (!getenv("RDMANY_SIM"))
		return &rdmany_backend_tb;
#endif
	return &rdmany_backend_shm;
}

static pthread_mutex_t g_add_lock = PTHREAD_MUTEX_INITIALIZER;

/* The engine's own list, once: under the table's lock (a glue may be adding devices from another thread), from the
 * bottom, up to the first entry a glue holds. */
static void devices_init(void)
{
	const struct rdmany_backend_ops *ops = rdmany_backend_default();
	char (*specs)[RDMANY_SPEC_MAX] = calloc(RDMANY_VERBS_MAX_DEVS, RDMANY_SPEC_MAX);     /* 32 KiB: not on a caller's stack */
	int n = specs ? ops->enumerate(specs, RDMANY_VERBS_MAX_DEVS) : 0, i;

	if (!specs)
		fprintf(stderr, "rdmany: no memory for the list of devices\n");
	pthread_mutex_lock(&g_add_lock);
	for (i = 0; i < n && !(g_devs[i] && g_devs[i]->ops); i++) {
		struct rdmany_verbs_dev *d = dev_at(i);

		if (!d)
			break;
		memcpy(d->spec, specs[i], sizeof(d->spec));
		d->ops = ops;
		pthread_mutex_init(&d->lock, NULL);
		d->ibv.node_type = IBV_NODE_CA;
		d->ibv.transport_type = IBV_TRANSPORT_IB;
		snprintf(d->ibv.name, sizeof(d->ibv.name), RDMANY_DEV_NAME_FMT, i);
		snprintf(d->ibv.dev_name, sizeof(d->ibv.dev_name), RDMANY_DEV_NAME_FMT, i);
		snprintf(d->ibv.dev_path, sizeof(d->ibv.dev_path), "rdmany:%s:%s", ops->name, d->spec);
	}
	g_ndevs = i;
	pthread_mutex_unlock(&g_add_lock);
	if (i < n)
		fprintf(stderr, "rdmany: %d devices found and %d listed: the table is full from %s on (its other entries "
			"are a glue's)\n", n, i, specs[i]);
	free(specs);
}

/* ---- devices of a glue that has its own list (rdma-core's) -------------------- */

struct ibv_device *rdmany_verbs_device_add(const struct rdmany_backend_ops *ops, const char *spec, const char *name)
{
	struct rdmany_verbs_dev *d = NULL;

	pthread_mutex_lock(&g_add_lock);
	/* from the top of the table: the engine's own list, if it is ever asked for, fills it from the bottom */
	for (int i = RDMANY_VERBS_MAX_DEVS - 1; i >= 0 && !d; i--)
		if (!(g_devs[i] && g_devs[i]->ops))
			d = dev_at(i);
	if (d) {
		free(d->qpn_used);              /* an entry taken again: its numbers start afresh */
		free(d->qpn_gen);
		memset(d, 0, sizeof(*d));
		snprintf(d->spec, sizeof(d->spec), "%s", spec);
		d->ops = ops;
		pthread_mutex_init(&d->lock, NULL);
		d->ibv.node_type = IBV_NODE_CA;
		d->ibv.transport_type = IBV_TRANSPORT_IB;
		snprintf(d->ibv.name, sizeof(d->ibv.name), "%s", name);
		snprintf(d->ibv.dev_name, sizeof(d->ibv.dev_name), "%s", name);
		snprintf(d->ibv.dev_path, sizeof(d->ibv.dev_path), "rdmany:%s:%s", ops->name, spec);
	}
	pthread_mutex_unlock(&g_add_lock);
	if (!d)
		fprintf(stderr, "rdmany: device %s (%s) is not added: this process holds %d devices already, the most it "
			"can\n", name, spec, RDMANY_VERBS_MAX_DEVS);
	return d ? &d->ibv : NULL;
}

/* The entry is freed only when no context holds the device. opens is changed by ibv_open_device and
 * ibv_close_device under the device's lock, which is taken here to read it (it was read under the table's lock
 * alone: a close or an open on another thread could be under way). An open that comes after the entry was freed
 * fails (ibv_open_device looks at ops under the device's lock). */
void rdmany_verbs_device_del(struct ibv_device *dev)
{
	struct rdmany_verbs_dev *d = (struct rdmany_verbs_dev *)dev;

	if (!dev_ours(d))
		return;
	pthread_mutex_lock(&g_add_lock);
	if (d->ops) {           /* (an entry never taken has no lock to take) */
		pthread_mutex_lock(&d->lock);
		if (!d->opens)
			d->ops = NULL;
		pthread_mutex_unlock(&d->lock);
	}
	pthread_mutex_unlock(&g_add_lock);
}

/* ---- devices ---------------------------------------------------------------- */

struct ibv_device **ibv_get_device_list(int *num_devices)
{
	pthread_once(&g_once, devices_init);
	struct ibv_device **list = calloc((size_t)g_ndevs + 1, sizeof(*list));
	if (!list) {
		errno = ENOMEM;
		return NULL;
	}
	for (int i = 0; i < g_ndevs; i++)
		list[i] = &g_devs[i]->ibv;
	if (num_devices)
		*num_devices = g_ndevs;
	return list;
}

void ibv_free_device_list(struct ibv_device **list)
{
	free(list);
}

const char *ibv_get_device_name(struct ibv_device *device)
{
	return device ? device->name : NULL;
}

static int rdmany_verbs_poll_cq(struct ibv_cq *cq, int num_entries, struct ibv_wc *wc);
static int rdmany_verbs_post_send(struct ibv_qp *qp, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr);
static int rdmany_verbs_post_recv(struct ibv_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr);
static int rdmany_verbs_post_srq_recv(struct ibv_srq *srq, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr);

/*
 * ---- the line of a marginal link ----
 *
 * A cable or a port that loses frames costs throughput while nothing fails: stage R2 sends the frames again
 * (backend_link.c). One line says so, at the device's last close, when its link sent again more than one frame in
 * RDMANY_VERBS_MARGINAL_IN of those it sent, over at least RDMANY_VERBS_MARGINAL_LOSSES separate losses made good; at most one line per
 * device name and process, and nothing on a healthy link. The rate is 1 in 100: a loss costs about 73 frames sent again
 * where the link streams (stage R2 sends again all it had sent since the loss), so 1 in 100 is about one frame lost in
 * 7,000, where throughput first falls measurably (0.75 % of frames sent again at 1e-4 lost, still within the loss-free
 * range; about 2.2 % at 3e-4, outside it). The floor of five losses: one loss in a short run (about 2,000 frames)
 * reads 3.6 % and says nothing of the cable. A loss is counted once, however many rounds it took (backend.h, struct
 * rdmany_link_counts: losses).
 * There is no handler at exit: such a handler runs in every process, a forked child too, and must never block, which
 * an advisory line is not worth. The counts are the link's own (backend.h, close_counts): the frames it sent in its
 * sequence, each once, against those it sent again for a loss toward a live peer, and the losses made good. A probe,
 * the oldest unit sent alone toward a silent peer, is in none of them: it says nothing of the cable. The link's close writes them at
 * its very end (its drain and its last frames counted). They are summed over the device's opens until it is deleted.
 * RDMANY_DEBUG=1 prints every link's counts at its close, whatever the rate, as before. A program that never closes
 * its device shows neither: its links are not closed at exit (transport.c, nodes_detach_at_exit, detaches them).
 *
 * RDMANY_QUIET=1 silences the library's advisory lines, meaning lines printed when nothing failed (today the
 * marginal-link line alone); it never silences a line that explains a failure (a lost peer, a refused far end, a
 * policy stop).
 */
#define RDMANY_VERBS_MARGINAL_IN        100     /* more than 1 frame in this many sent again (the random-loss sweep's: about one
					 * frame lost in 7,000, where throughput first falls measurably) */
#define RDMANY_VERBS_MARGINAL_LOSSES    5       /* and at least this many separate losses made good */
#define RDMANY_VERBS_MARGINAL_NAMES     32      /* the device names said already, remembered (a process with more says again) */
#define RDMANY_VERBS_MARGINAL_LINE      320

static pthread_mutex_t g_mg_lock = PTHREAD_MUTEX_INITIALIZER;   /* the names below; taken under a device's lock */
static char g_mg_said[RDMANY_VERBS_MARGINAL_NAMES][sizeof(((struct ibv_device *)0)->name)];
static unsigned g_mg_nsaid;

static int marginal_quiet(void)
{
	const char *v = getenv("RDMANY_QUIET");

	return v && *v && atoi(v) != 0;
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_MARGINAL_NO_FLOOR=1 (the suite's build only): the line above the rate whatever the number of losses:
 * r2-marginal-one-loss's run that must fail */
static int marginal_no_floor(void)
{
	const char *v = getenv("RDMANY_TEST_MARGINAL_NO_FLOOR");

	return v && *v && atoi(v) != 0;
}

/* RDMANY_TEST_MARGINAL_ANY=1 (the suite's build only): the line at any count sent again above 0, whatever the rate and
 * the number of losses: r2-marginal-below's run that must fail */
static int marginal_any(void)
{
	const char *v = getenv("RDMANY_TEST_MARGINAL_ANY");

	return v && *v && atoi(v) != 0;
}
#endif

/* The device's link sent `sent` frames and sent `resent` again since its last reading: added to the device's counts;
 * the line into `line` when it is due and not said yet for this name, else an empty string. The device's lock held. */
static void marginal_add(struct rdmany_verbs_dev *d, const struct rdmany_link_counts *c, char *line, size_t len)
{
	uint64_t s, r, n;
	unsigned i;
	int due;

	line[0] = '\0';
	s = d->mg_sent += c->sent;
	r = d->mg_resent += c->resent;
	n = d->mg_losses += c->losses;
	due = r * RDMANY_VERBS_MARGINAL_IN > s && n >= RDMANY_VERBS_MARGINAL_LOSSES;
#ifdef RDMANY_TESTING
	if (marginal_no_floor())
		due = r * RDMANY_VERBS_MARGINAL_IN > s;
	if (marginal_any())
		due = r > 0;
#endif
	if (!due || marginal_quiet())
		return;
	pthread_mutex_lock(&g_mg_lock);
	for (i = 0; i < g_mg_nsaid && strcmp(g_mg_said[i], d->ibv.name); i++)
		;
	if (i < g_mg_nsaid) {
		pthread_mutex_unlock(&g_mg_lock);
		return;
	}
	if (g_mg_nsaid < RDMANY_VERBS_MARGINAL_NAMES)
		snprintf(g_mg_said[g_mg_nsaid++], sizeof(g_mg_said[0]), "%s", d->ibv.name);
	pthread_mutex_unlock(&g_mg_lock);
	if (r * 2 > s)
		snprintf(line, len, "rdmany: %s: %llu frames were sent again for %llu sent: the cable or a port is marginal; "
			 "throughput is lowered (docs/troubleshooting.md)\n", d->ibv.name, (unsigned long long)r,
			 (unsigned long long)s);
	else
		snprintf(line, len, "rdmany: %s: 1 frame in %llu was sent again (%llu of %llu): the cable or a port is "
			 "marginal; throughput is lowered (docs/troubleshooting.md)\n", d->ibv.name,
			 (unsigned long long)((s + r / 2) / r), (unsigned long long)r, (unsigned long long)s);
}

/* One open of the device (a context, or an address handle whose datagrams go on its link): the first opens its link,
 * the last closes it. 0, or a negative errno (-ENODEV: the entry was freed by rdmany_verbs_device_del). */
static int dev_hold(struct rdmany_verbs_dev *d)
{
	pthread_mutex_lock(&d->lock);
	if (!d->ops) {
		pthread_mutex_unlock(&d->lock);
		return -ENODEV;
	}
	if (!d->node) {
		int rc = rdmany_node_open(d->ops, d->spec, &d->node);
		if (rc) {
			pthread_mutex_unlock(&d->lock);
			return rc;
		}
		rdmany_node_get_info(d->node, &d->info);
		d->max_qp = (1u << d->info.qpn_bits) - 3;
		if (rdmany_node_ctl_read(d->node, RDMANY_CTL_PEER(0, RDMANY_PEER_PORT), &d->far_port))
			d->far_port = RDMANY_PEER_NONE;
		__atomic_store_n(&d->ep, rdmany_node_ep(d->node), __ATOMIC_RELAXED);
	}
	d->opens++;
	pthread_mutex_unlock(&d->lock);
	return 0;
}

static void dev_put(struct rdmany_verbs_dev *d)
{
	struct rdmany_node *node = NULL, *loop = NULL;
	const struct rdmany_backend_ops *ops = NULL;
	char line[RDMANY_VERBS_MARGINAL_LINE];
	struct rdmany_link_counts counts = { 0, 0, 0 };
	int counted;

	line[0] = '\0';
	pthread_mutex_lock(&d->lock);
	if (--d->opens == 0) {
		node = d->node;
		ops = d->ops;
		d->node = NULL;
		loop = d->loop;         /* the loop node (section 29), if a queue pair toward this device opened it */
		d->loop = NULL;
		__atomic_store_n(&d->ep, NULL, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&d->lock);
	/* the marginal link's line: the link's close writes its counts at its very end (the node is this call's alone) */
	counted = node && ops && ops->close_counts;
	if (counted)
		ops->close_counts(rdmany_node_ep(node), &counts);
	if (loop)
		rdmany_node_close(loop);
	if (node)
		rdmany_node_close(node);
	if (counted) {
		pthread_mutex_lock(&d->lock);
		marginal_add(d, &counts, line, sizeof(line));
		pthread_mutex_unlock(&d->lock);
	}
	if (line[0])
		fputs(line, stderr);
}

struct ibv_context *ibv_open_device(struct ibv_device *device)
{
	struct rdmany_verbs_dev *d = (struct rdmany_verbs_dev *)device;
	struct rdmany_verbs_ctx *c;
	int rc;

	if (!device || !dev_ours(d)) {
		errno = ENODEV;
		return NULL;
	}
	if (!(c = calloc(1, sizeof(*c)))) {
		errno = ENOMEM;
		return NULL;
	}
	if ((rc = dev_hold(d))) {
		free(c);
		errno = -rc;
		return NULL;
	}
	c->dev = d;
	c->ibv.device = device;
	c->ibv.ops.poll_cq = rdmany_verbs_poll_cq;
	c->ibv.ops.post_send = rdmany_verbs_post_send;
	c->ibv.ops.post_recv = rdmany_verbs_post_recv;
	c->ibv.ops.post_srq_recv = rdmany_verbs_post_srq_recv;
	c->ibv.cmd_fd = -1;
	c->ibv.async_fd = -1;
	c->ibv.num_comp_vectors = 0;
	c->ibv.abi_compat = NULL;        /* not rdma-core's extended context */
	pthread_mutex_init(&c->ibv.mutex, NULL);
	return &c->ibv;
}

static void close_destroy_qps(struct rdmany_verbs_ctx *c);

/* A context closed with objects left (verbs allows it: they leak) holds nothing of its device once this returns:
 * its queue pairs still alive are destroyed first (close_destroy_qps), so that the put below is the device's last
 * when no other context and no address handle the application kept holds it, and the link closes here with nothing
 * of the engine left on it. */
int ibv_close_device(struct ibv_context *context)
{
	struct rdmany_verbs_ctx *c = (struct rdmany_verbs_ctx *)context;

	close_destroy_qps(c);
	dev_put(c->dev);
	pthread_mutex_destroy(&c->ibv.mutex);
	free(c);
	return 0;
}

int ibv_query_device(struct ibv_context *context, struct ibv_device_attr *attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	memset(attr, 0, sizeof(*attr));
	snprintf(attr->fw_ver, sizeof(attr->fw_ver), "%s", RDMANY_RELEASE_VERSION);
	attr->max_mr_size = UINT64_MAX;
	attr->page_size_cap = 0x1000 | 0x4000;
	attr->vendor_id = 0;
	attr->vendor_part_id = 0;
	attr->max_qp = (int)d->max_qp;
	attr->max_qp_wr = RDMANY_VERBS_MAX_WR;
	attr->max_sge = RDMANY_MAX_IOV;
	attr->max_sge_rd = 0;
	if (dev_rma(d)) {
		/* one-sided operations: reads (and their limits) */
		attr->max_sge_rd = RDMANY_MAX_IOV;
		attr->max_qp_rd_atom = RDMANY_VERBS_MAX_RD;
		attr->max_qp_init_rd_atom = RDMANY_VERBS_MAX_RD;
		attr->max_res_rd_atom = attr->max_qp * RDMANY_VERBS_MAX_RD;
	}
	/* atomics: one CPU atomic instruction on the target word, atomic with the target's own CPU atomics */
	attr->atomic_cap = dev_atomic(d) ? IBV_ATOMIC_GLOB : IBV_ATOMIC_NONE;
	attr->max_cq = 65536;
	attr->max_cqe = 1 << 20;
	attr->max_mr = RDMANY_VERBS_MAX_MRS - 1;
	attr->max_pd = 65536;
	if (srq_enabled()) {
		attr->max_srq = RDMANY_VERBS_MAX_SRQ;
		attr->max_srq_wr = RDMANY_VERBS_MAX_WR;
		attr->max_srq_sge = RDMANY_MAX_IOV;
	}
	attr->max_pkeys = 1;
	attr->phys_port_cnt = 1;
	attr->max_ah = RDMANY_VERBS_MAX_AH;
	return 0;
}

/* Designated addresses (RDMANY_DESIGNATED=<a.b.c.d>[,<a.b.c.d>]): IPv4 addresses of this host that the
 * device also answers for, as GIDs 2 and 3 in the IPv4-mapped form. For a program that picks its device by
 * the local address of a connection it made over another network (llama.cpp's RPC does), where the link has
 * no IP interface of its own. The same thing as the `designated` attribute of the Linux kernel device. */
#define RDMANY_VERBS_MAX_DESIGNATED 2
static uint8_t g_designated[RDMANY_VERBS_MAX_DESIGNATED][4];
static int g_ndesignated;
static pthread_once_t g_designated_once = PTHREAD_ONCE_INIT;

/* Once per process: two threads that query their first ports at the same time must not both fill the table,
 * nor one read it while the other fills it. */
static void designated_init(void)
{
	const char *v = getenv("RDMANY_DESIGNATED");
	int k = 0;

	while (v && *v && k < RDMANY_VERBS_MAX_DESIGNATED) {
		unsigned a, b, c, d;
		int used = 0;

		if (sscanf(v, "%u.%u.%u.%u%n", &a, &b, &c, &d, &used) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
			break;
		g_designated[k][0] = (uint8_t)a;
		g_designated[k][1] = (uint8_t)b;
		g_designated[k][2] = (uint8_t)c;
		g_designated[k][3] = (uint8_t)d;
		k++;
		v += used;
		if (*v == ',')
			v++;
	}
	g_ndesignated = k;
}

static int designated(uint8_t out[RDMANY_VERBS_MAX_DESIGNATED][4])
{
	pthread_once(&g_designated_once, designated_init);
	if (out)
		memcpy(out, g_designated, sizeof(g_designated));
	return g_ndesignated;
}

int ibv_query_port(struct ibv_context *context, uint8_t port_num, RDMANY_VERBS_PORT_ATTR *port_attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	struct ibv_port_attr a;
	static const uint8_t ib_speed[] = { 1, 1, 2, 4, 16 };      /* nearest InfiniBand speed codes */
	unsigned speed = RDMANY_LINK_SPEED(d->info.link);

	if (port_num != 1)
		return EINVAL;
	memset(&a, 0, sizeof(a));
	a.state = IBV_PORT_ACTIVE;
	a.max_mtu = IBV_MTU_4096;
	a.active_mtu = IBV_MTU_4096;
	a.gid_tbl_len = 2 + designated(NULL);
	a.max_msg_sz = (uint32_t)d->info.max_msg;
	a.pkey_tbl_len = 1;
	a.lid = (uint16_t)(d->info.port + 1);
	a.max_vl_num = 1;
	a.active_width = 2;                                        /* 4x */
	a.active_speed = ib_speed[speed < 5 ? speed : 4];
	a.phys_state = 5;                                          /* link up */
	a.link_layer = IBV_LINK_LAYER_ETHERNET;                    /* addressed by GID */
	{
		uint64_t qv = __atomic_load_n(&g_dstats.rx_drop_qkey, __ATOMIC_RELAXED);
		a.qkey_viol_cntr = qv > 0xFFFF ? 0xFFFF : (uint32_t)qv;   /* datagrams of another QKey, as rxe counts them */
	}
	memcpy(port_attr, &a, offsetof(struct ibv_port_attr, port_cap_flags2));
	return 0;
}

/* Tests only, compiled into the suite's copies of the library alone (RDMANY_TESTING, librdmany-engine-testing.so among
 * them): RDMANY_TEST_GID0_HOST=<16 hexadecimal digits> makes GID 0 of every device fe80::<those 64 bits>, as the
 * provider's devices give the host's on a cable (the same on every device of the host: rdmany_tb's ibdev.c,
 * provider_macos.c), where it is the device's port otherwise. Two processes given the same value stand for two
 * devices of one host that share their first GID, a cable between two ports of one host: the libfabric provider's
 * scenario (integrations/libfabric/tests/run-sim.sh, SHARED_GID0). A value of the engine's own form, bytes 9
 * and 10 "RD" (peer_port_of), is refused, as is one that is not 16 hexadecimal digits. */
#ifdef RDMANY_TESTING
static uint8_t g_test_gid0[8];
static int g_test_gid0_set;
static pthread_once_t g_test_gid0_once = PTHREAD_ONCE_INIT;

static void test_gid0_init(void)
{
	const char *v = getenv("RDMANY_TEST_GID0_HOST");
	unsigned long long x;
	char *end;

	if (!v || !*v)
		return;
	x = strtoull(v, &end, 16);
	if (strlen(v) != 16 || *end || ((x >> 40) & 0xffff) == 0x5244) {
		fprintf(stderr, "rdmany: RDMANY_TEST_GID0_HOST=%s is not 16 hexadecimal digits of another form than the "
			"engine's (\"RD\" in bytes 9 and 10): ignored\n", v);
		return;
	}
	for (int i = 0; i < 8; i++)
		g_test_gid0[i] = (uint8_t)(x >> (56 - 8 * i));
	g_test_gid0_set = 1;
}

/* GID 0's last 8 bytes when the switch makes it the host's: 1, else 0. */
static int test_gid0_host(uint8_t out[8])
{
	pthread_once(&g_test_gid0_once, test_gid0_init);
	if (g_test_gid0_set && out)
		memcpy(out, g_test_gid0, sizeof(g_test_gid0));
	return g_test_gid0_set;
}
#else
#define test_gid0_host(out) 0
#endif

static void make_gid(union ibv_gid *gid, int index, uint32_t cable_id, uint32_t port)
{
	memset(gid, 0, sizeof(*gid));
	if (index == 0) {
		gid->raw[0] = 0xfe;
		gid->raw[1] = 0x80;
		if (test_gid0_host(gid->raw + 8))
			return;
		gid->raw[8] = 0x02;
		gid->raw[9] = 0x52;
		gid->raw[10] = 0x44;                               /* "RD" */
		gid->raw[11] = 0xff;
		gid->raw[12] = 0xfe;
	} else {
		gid->raw[10] = 0xff;                               /* ::ffff:10.<RDMANY_GID_V4_B>.<fabric>.<port> */
		gid->raw[11] = 0xff;
		gid->raw[12] = 10;
		gid->raw[13] = RDMANY_GID_V4_B;
	}
	gid->raw[14] = (uint8_t)cable_id;
	gid->raw[15] = (uint8_t)port;
}

int ibv_query_gid(struct ibv_context *context, uint8_t port_num, int index, union ibv_gid *gid)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	uint8_t addr[RDMANY_VERBS_MAX_DESIGNATED][4];
	int nd = designated(addr);

	if (port_num != 1 || index < 0 || index > 1 + nd)
		return -1;
	if (index > 1) {
		memset(gid, 0, sizeof(*gid));
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		memcpy(gid->raw + 12, addr[index - 2], 4);
		return 0;
	}
	make_gid(gid, index, d->info.cable_id, d->info.port);
	return 0;
}

/* The card port a destination names: one of our GIDs, else the LID. */
static int peer_port_of(const struct ibv_ah_attr *ah)
{
	const uint8_t *g = ah->grh.dgid.raw;
	if (ah->is_global) {
		if (g[10] == 0xff && g[11] == 0xff && g[12] == 10 && g[13] == RDMANY_GID_V4_B)
			return g[15];
		if (g[0] == 0xfe && g[1] == 0x80 && g[9] == 0x52 && g[10] == 0x44)
			return g[15];
	}
	return ah->dlid ? ah->dlid - 1 : -1;
}

/* ---- keys ---------------------------------------------------------------------------------- */

/*
 * A region's key (lkey = rkey) is index << RDMANY_VERBS_KEY_SHIFT | tag: the index (1 to RDMANY_VERBS_MAX_MRS - 1) names the
 * region's entry in the device's table, the tag is RDMANY_VERBS_KEY_SHIFT random bits, drawn anew at every registration
 * and never the one the index had before. So a key cannot be guessed from another (a remote key is a capability:
 * the engine's design notes, the one-sided section), no two live regions of a device share one, and a stale key never
 * names the region that took its index next. The format lives in the functions of this section alone.
 *
 * A key below 1 << RDMANY_VERBS_KEY_SHIFT is an index and nothing else, a format a glue's system may still hand out (the
 * Darwin seam's own keys, until they follow this format): it works locally, and a region that has one is never
 * reachable by a peer (key_random), whatever the device reports.
 */
static inline unsigned key_index(uint32_t key)
{
	return key >> RDMANY_VERBS_KEY_SHIFT ? key >> RDMANY_VERBS_KEY_SHIFT : key;
}

static inline int key_random(uint32_t key)
{
	return (key >> RDMANY_VERBS_KEY_SHIFT) != 0;
}

/* 32 bits from the system's generator: 0, or -1 when there is none (never a fallback on the clock: a key is a
 * secret, unlike a session). */
static int random32(uint32_t *v)
{
#if defined(__APPLE__)
	*v = arc4random();
	return 0;
#else
#if defined(__linux__)
	if (getrandom(v, sizeof(*v), 0) == (ssize_t)sizeof(*v))
		return 0;
#endif
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC), ok = 0;
	if (fd >= 0) {
		ok = read(fd, v, sizeof(*v)) == (ssize_t)sizeof(*v);
		close(fd);
	}
	return ok ? 0 : -1;
#endif
}

/* A new key, or 0: the table is full (errno ENOMEM) or the system gave no random bits (EIO, with a line). The index
 * is the first free one from a random start, so that a peer cannot know which indexes are in use (with the tag a
 * guess then succeeds about once in 2^32 per region exposed); the tag is random and never the one the index had
 * before. Device lock held. */
static uint32_t key_new(struct rdmany_verbs_dev *d)
{
	uint32_t start, tag;

	if (random32(&start))
		goto no_random;
	for (unsigned i = 0; i < RDMANY_VERBS_MAX_MRS - 1; i++) {
		unsigned k = 1 + (start + i) % (RDMANY_VERBS_MAX_MRS - 1);

		if (d->mrs[k])
			continue;
		do
			if (random32(&tag))
				goto no_random;
		while ((tag & RDMANY_VERBS_KEY_TAG_MASK) == d->key_tags[k]);
		d->key_tags[k] = tag & RDMANY_VERBS_KEY_TAG_MASK;
		return (uint32_t)k << RDMANY_VERBS_KEY_SHIFT | (tag & RDMANY_VERBS_KEY_TAG_MASK);
	}
	errno = ENOMEM;
	return 0;
no_random:
	fprintf(stderr, "rdmany: no random source (getrandom, /dev/urandom): a region's key cannot be made, the "
		"registration is refused\n");
	errno = EIO;
	return 0;
}

/* The region a key names on this device, or NULL. Device lock held, or a key of a region the caller holds. */
static struct ibv_mr *mr_of_key(struct rdmany_verbs_dev *d, uint32_t key)
{
	unsigned k = key_index(key);
	struct ibv_mr *mr = k < RDMANY_VERBS_MAX_MRS ? d->mrs[k] : NULL;

	return mr && mr->lkey == key ? mr : NULL;
}

/* ---- one-sided operations: what this layer asks of the back end --------------------------------- */

/* A queue pair's first one-sided request number: 1. The suite's build only (RDMANY_TESTING, rdmany/engine/Makefile) may start it
 * elsewhere (RDMANY_TEST_RSEQ_START, the back end reads it too for the responder's side), to reach 2^31 and 2^32
 * within a test. */
static uint64_t rseq_start(void)
{
#ifdef RDMANY_TESTING
	const char *v = getenv("RDMANY_TEST_RSEQ_START");
	if (v && *v)
		return strtoull(v, NULL, 0);
#endif
	return 1;
}

/* RDMANY_RMA=0 at this end: nothing one-sided is offered, served or sent (the back end reads it too). */
static int rma_switch(void)
{
	static _Atomic int cached = -1;
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_RMA");
		v = !(e && *e && !strtoul(e, NULL, 0));
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* RDMANY_ATOMIC=0 at this end: no atomics offered, served or sent (the back end reads it too). */
static int atomic_switch(void)
{
	static _Atomic int cached = -1;
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_ATOMIC");
		v = !(e && *e && !strtoul(e, NULL, 0));
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* The device does one-sided operations: its back end can, and they are not switched off. */
static int dev_rma(const struct rdmany_verbs_dev *d)
{
	return d->node && rdmany_node_rma(d->node) && rma_switch();
}

/* And atomics. */
static int dev_atomic(const struct rdmany_verbs_dev *d)
{
	return dev_rma(d) && rdmany_node_atomic(d->node) && atomic_switch();
}

void rdmany_verbs_query_rma(struct rdmany_verbs_rma_caps *c)
{
	int on = rma_switch();

	c->max_qp_rd_atom = on ? RDMANY_VERBS_MAX_RD : 0;
	c->max_qp_init_rd_atom = on ? RDMANY_VERBS_MAX_RD : 0;
	c->max_sge_rd = on ? RDMANY_MAX_IOV : 0;
	c->atomic_cap = on && atomic_switch() ? IBV_ATOMIC_GLOB : IBV_ATOMIC_NONE;
}

static unsigned rma_access(int access)
{
	return ((access & IBV_ACCESS_REMOTE_WRITE) ? RDMANY_RMA_A_WRITE : 0) | ((access & IBV_ACCESS_REMOTE_READ) ? RDMANY_RMA_A_READ : 0) |
	       ((access & IBV_ACCESS_REMOTE_ATOMIC) ? RDMANY_RMA_A_ATOMIC : 0);
}

/* A peer may name this region: it has a remote access flag, and a key of the random format (a key that is an
 * index alone is never reachable: keys). */
static int mr_exposed(const struct rdmany_verbs_dev *d, const struct ibv_mr *mr)
{
	return dev_rma(d) && (((const struct rdmany_verbs_mr *)mr)->access & RDMANY_VERBS_REMOTE_FLAGS) && key_random(mr->lkey);
}

/* ---- address handles (docs, section 24) ----------------------------------------------- */

/* An address handle: what a datagram queue pair's send names. `link` is the engine device whose link carries the
 * datagrams (a cable's, a routed virtual link's), or NULL for this host itself (delivered inside the process). */
struct rdmany_verbs_ah {
	struct ibv_ah ibv;
	struct ibv_ah_attr attr;
	struct rdmany_verbs_dev *link;          /* held open (dev_hold) as long as the handle lives */
	union ibv_gid sgid;             /* this end's GID at attr.grh.sgid_index, written in the GRH */
	atomic_int refs;                /* the application's, and one per send request that waits with it */
};

static atomic_int g_ahs;

/* A big-endian word of the wire, in this host's order (and back: the same swap). */
static inline uint32_t be32_host(uint32_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap32(v);
#else
	return v;
#endif
}

/* InfiniBand's and IPv6's multicast range, or the IPv4-mapped class D range (RoCE v2's form). */
static int gid_is_mcast(const union ibv_gid *g)
{
	static const uint8_t v4[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };

	return g->raw[0] == 0xff || (!memcmp(g->raw, v4, sizeof(v4)) && (g->raw[12] & 0xf0) == 0xe0);
}

static int gid_is_zero(const union ibv_gid *g)
{
	static const union ibv_gid zero;

	return !memcmp(g, &zero, sizeof(zero));
}

/* The device's GID at `index`, as ibv_query_gid gives it: 0, or -1 beyond the table. */
static int dev_gid(const struct rdmany_verbs_dev *d, int index, union ibv_gid *gid)
{
	uint8_t addr[RDMANY_VERBS_MAX_DESIGNATED][4];
	int nd = designated(addr);

	if (index < 0 || index > 1 + nd)
		return -1;
	if (index > 1) {
		memset(gid, 0, sizeof(*gid));
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		memcpy(gid->raw + 12, addr[index - 2], 4);
		return 0;
	}
	make_gid(gid, index, d->info.cable_id, d->info.port);
	return 0;
}

/* 1 when the address names this host: one of the device's GIDs, or, without a GRH, its LID. The engine's form of the
 * provider's rdmany_addr_is_own (the engine's design notes, sections 24 and 29): a datagram toward it is delivered inside
 * the process, and a connected queue pair toward it is a loopback one. */
static int ah_names_self(const struct rdmany_verbs_dev *d, const struct ibv_ah_attr *a)
{
	union ibv_gid g;

	if (!a->is_global)
		return a->dlid == d->info.port + 1;
	for (int i = 0; dev_gid(d, i, &g) == 0; i++)
		if (!memcmp(&g, &a->grh.dgid, sizeof(g)))
			return 1;
	return 0;
}

/* Glue: an address handle whose datagrams go on the link of the engine device `link` (NULL: this host itself),
 * with `sgid` as this end's GID in the GRH (NULL: the PD's device's own table, at attr->grh.sgid_index). The glue
 * has resolved the address (its resolver: provider.c); the engine checks only what it must. NULL with errno:
 * EINVAL (port, source GID, an empty destination GID), ENOMEM (RDMANY_VERBS_MAX_AH handles in the process). */
struct ibv_ah *rdmany_verbs_create_ah_on(struct ibv_pd *pd, struct ibv_ah_attr *attr, struct ibv_device *link,
				 const union ibv_gid *sgid)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_ah *ah;

	if (!attr || attr->port_num != 1 || (attr->is_global && gid_is_zero(&attr->grh.dgid)) ||
	    (link && !dev_ours((struct rdmany_verbs_dev *)link))) {
		errno = EINVAL;
		return NULL;
	}
	if (!(ah = calloc(1, sizeof(*ah)))) {
		errno = ENOMEM;
		return NULL;
	}
	if (attr->is_global) {
		if (sgid)
			ah->sgid = *sgid;
		else if (dev_gid(d, attr->grh.sgid_index, &ah->sgid)) {
			free(ah);
			errno = EINVAL;
			return NULL;
		}
	}
	if (atomic_fetch_add(&g_ahs, 1) >= RDMANY_VERBS_MAX_AH) {
		atomic_fetch_sub(&g_ahs, 1);
		free(ah);
		errno = ENOMEM;
		return NULL;
	}
	if (link) {
		int rc = dev_hold((struct rdmany_verbs_dev *)link);
		if (rc) {
			atomic_fetch_sub(&g_ahs, 1);
			free(ah);
			errno = -rc;
			return NULL;
		}
	}
	ah->attr = *attr;
	ah->link = (struct rdmany_verbs_dev *)link;
	ah->ibv.context = pd->context;
	ah->ibv.pd = pd;
	atomic_init(&ah->refs, 1);
	if (sgid && attr->is_global) {
		/* the GID this end sends from, as the glue's table has it: what a datagram addressed to this end's link
		 * form is shown addressed to (ud_source). Written once */
		struct rdmany_verbs_dev *r = link ? (struct rdmany_verbs_dev *)link : d;
		int none = 0;

		if (__atomic_compare_exchange_n(&r->own_gid_state, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			r->own_gid = *sgid;
			__atomic_store_n(&r->own_gid_state, 2, __ATOMIC_RELEASE);
		}
	}
	return &ah->ibv;
}

static void ah_put(struct rdmany_verbs_ah *ah)
{
	if (atomic_fetch_sub(&ah->refs, 1) != 1)
		return;
	if (ah->link)
		dev_put(ah->link);
	free(ah);
	atomic_fetch_sub(&g_ahs, 1);
}

/* The engine alone: an address of this host is delivered inside the process; any other goes on the PD's
 * device's link, whose far end is the one host a cable reaches (the card's slots, a routed node: the device's
 * own peer as well). */
struct ibv_ah *ibv_create_ah(struct ibv_pd *pd, struct ibv_ah_attr *attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct ibv_ah *ah;

	if (!attr) {
		errno = EINVAL;
		return NULL;
	}
	ah = rdmany_verbs_create_ah_on(pd, attr, ah_names_self(d, attr) ? NULL : &d->ibv, NULL);
	if (ah && ((struct rdmany_verbs_ah *)ah)->link && d->node && rdmany_node_dgram_state(d->node) == RDMANY_DGS_NOT_TAKEN) {
		/* the peer's hello is known and lacks bit 4096: refused now, with a line. A handle made before the hello
		 * is heard, or a glue's twin (rdmany_verbs_create_ah_on, which never refuses on this ground), meets the same at
		 * its first send: a remote invalid request, the queue pair failed, the policy told */
		fprintf(stderr, "rdmany: %s: the host at the other end of this link does not take datagrams (hello bit "
			"4096 absent: RDMANY_UD=0 there, or a build without them): the address handle is refused\n",
			d->ibv.name);
		ibv_destroy_ah(ah);
		errno = EOPNOTSUPP;
		return NULL;
	}
	return ah;
}

/* A send request still waiting with the handle keeps it (and its link) until it is done. */
int ibv_destroy_ah(struct ibv_ah *ibah)
{
	if (!ibah)
		return EINVAL;
	ah_put((struct rdmany_verbs_ah *)ibah);
	return 0;
}

/* rdma-core's two calls, for the engine's own build (the provider's programs use the stock library's, which read
 * the same GRH the same way): the GRH of an InfiniBand-typed GID (next header 0x1B), whose dgid is one of this
 * device's GIDs, gives an address back to the sender's sgid; without one, its LID. */
int ibv_init_ah_from_wc(struct ibv_context *context, uint8_t port_num, struct ibv_wc *wc, struct ibv_grh *grh,
			struct ibv_ah_attr *ah_attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)context)->dev;
	union ibv_gid g;

	memset(ah_attr, 0, sizeof(*ah_attr));
	ah_attr->dlid = wc->slid;
	ah_attr->sl = wc->sl;
	ah_attr->src_path_bits = wc->dlid_path_bits;
	ah_attr->port_num = port_num;
	if (!(wc->wc_flags & IBV_WC_GRH))
		return 0;
	uint32_t vtf = be32_host(grh->version_tclass_flow);
	if ((vtf >> 28) != 6 || grh->next_hdr != 0x1B || gid_is_mcast(&grh->dgid)) {
		errno = (vtf >> 28) != 6 || grh->next_hdr != 0x1B ? EPROTONOSUPPORT : EINVAL;
		return -1;
	}
	ah_attr->is_global = 1;
	ah_attr->grh.dgid = grh->sgid;
	ah_attr->grh.flow_label = vtf & 0xFFFFF;
	ah_attr->grh.traffic_class = (uint8_t)(vtf >> 20);
	ah_attr->grh.hop_limit = grh->hop_limit;
	for (int i = 0; dev_gid(d, i, &g) == 0; i++)
		if (!memcmp(&g, &grh->dgid, sizeof(g))) {
			ah_attr->grh.sgid_index = (uint8_t)i;
			return 0;
		}
	errno = ENOENT;
	return -1;
}

struct ibv_ah *ibv_create_ah_from_wc(struct ibv_pd *pd, struct ibv_wc *wc, struct ibv_grh *grh, uint8_t port_num)
{
	struct ibv_ah_attr attr;

	if (ibv_init_ah_from_wc(pd->context, port_num, wc, grh, &attr))
		return NULL;
	return ibv_create_ah(pd, &attr);
}

/* An exposed region's entry in a back end's table of keys (the device's node's, and its loop node's). */
static struct rdmany_rma_key mr_rma_key(const struct ibv_mr *mr)
{
	const struct rdmany_verbs_mr *p = (const struct rdmany_verbs_mr *)mr;
	struct rdmany_rma_key k = { .key = mr->rkey, .pd = mr->pd->handle, .access = rma_access(p->access), .va = mr->addr,
				 .iova = p->iova, .len = mr->length };
	return k;
}

/* ---- protection domains and memory regions ------------------------------------- */

/* A protection domain's handle is its tag: unique in the process and never given twice, so that a domain made after
 * another was freed never passes for it in the back end's checks of one-sided requests. */
static _Atomic uint32_t g_pd_tags;

struct ibv_pd *ibv_alloc_pd(struct ibv_context *context)
{
	struct ibv_pd *pd = calloc(1, sizeof(*pd));
	if (!pd) {
		errno = ENOMEM;
		return NULL;
	}
	pd->context = context;
	pd->handle = atomic_fetch_add_explicit(&g_pd_tags, 1, memory_order_relaxed) + 1;
	return pd;
}

int ibv_dealloc_pd(struct ibv_pd *pd)
{
	free(pd);
	return 0;
}

/* A caller that has its numbers from elsewhere (the glue for rdma-core: the kernel gave them, and the
 * application has them already) names the key or the queue pair number that the next region or queue pair
 * made by this thread takes. */
static __thread uint32_t t_want_key, t_want_qpn;

static struct ibv_mr *reg_mr(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, int access)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_mr *pmr = calloc(1, sizeof(*pmr));
	struct ibv_mr *mr = &pmr->ibv;
	uint32_t key = 0;
	int err = ENOMEM;

	if (!pmr) {
		errno = ENOMEM;
		return NULL;
	}
	pmr->dev = d;
	pmr->iova = iova;
	pmr->access = access;
	if ((access & (IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC)) && !(access & IBV_ACCESS_LOCAL_WRITE)) {
		free(pmr);
		errno = EINVAL;         /* verbs: remote write needs local write */
		return NULL;
	}
	if ((uintptr_t)addr + length < (uintptr_t)addr || iova + length < iova) {
		free(pmr);
		errno = EINVAL;         /* its end wraps past the address space's: no bound checked against it would hold */
		return NULL;
	}
	if ((access & IBV_ACCESS_REMOTE_ATOMIC) && ((iova - (uintptr_t)addr) & 7)) {
		/* an iova not congruent to the address modulo 8: a word aligned as the peer names it is not one in this
		 * host's memory, where an atomic must be one CPU instruction. Refused here, not at the peer's request,
		 * whose answer (invalid request after a valid key) would tell a guesser the key was good */
		free(pmr);
		errno = EINVAL;
		return NULL;
	}
	/* whole before it is published in the table under the device's lock, where the loop node's open reads it
	 * (loop_open) */
	mr->context = pd->context;
	mr->pd = pd;
	mr->addr = addr;
	mr->length = length;
	pthread_mutex_lock(&d->lock);
	if (t_want_key) {
		/* the key the caller's system gave (the kernel's): its index must be free here */
		unsigned k = key_index(t_want_key);
		if (k && k < RDMANY_VERBS_MAX_MRS && !d->mrs[k])
			key = t_want_key;
	} else if (!(key = key_new(d))) {
		err = errno;
	}
	if (key) {
		mr->handle = key;
		mr->lkey = key;
		mr->rkey = key;
		d->mrs[key_index(key)] = mr;
	}
	pthread_mutex_unlock(&d->lock);
	if (!key) {
		free(pmr);
		errno = err;
		return NULL;
	}
	if (mr_exposed(d, mr)) {
		/* a peer may name it: its key goes into the back end's table, which a peer's requests are checked against;
		 * and into the loop node's, whose queue pairs' peers are this device's (section 29) */
		struct rdmany_rma_key k = mr_rma_key(mr);
		int rc = rdmany_node_rma_key_add(d->node, &k);

		pthread_mutex_lock(&d->lock);
		if (!rc && d->loop) {
			rc = rdmany_node_rma_key_add(d->loop, &k);
			if (rc == -EEXIST)
				rc = 0;         /* the loop node's open copied it from the table meanwhile */
			if (rc)
				rdmany_node_rma_key_del(d->node, key);
		}
		if (rc) {
			if (d->loop)
				rdmany_node_rma_key_del(d->loop, key);     /* a copy the loop node's open made meanwhile */
			d->mrs[key_index(key)] = NULL;
			pthread_mutex_unlock(&d->lock);
			free(pmr);
			errno = -rc;
			return NULL;
		}
		pthread_mutex_unlock(&d->lock);
	}
	return mr;
}

struct ibv_mr *ibv_reg_mr(struct ibv_pd *pd, void *addr, size_t length, int access)
{
	return reg_mr(pd, addr, length, (uintptr_t)addr, access);
}

struct ibv_mr *rdmany_verbs_reg_mr_key_iova(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, int access, uint32_t key)
{
	struct ibv_mr *mr;

	if (!key) {
		errno = EINVAL;
		return NULL;
	}
	t_want_key = key;
	mr = reg_mr(pd, addr, length, iova, access);
	t_want_key = 0;
	return mr;
}

struct ibv_mr *rdmany_verbs_reg_mr_key(struct ibv_pd *pd, void *addr, size_t length, int access, uint32_t key)
{
	return rdmany_verbs_reg_mr_key_iova(pd, addr, length, (uintptr_t)addr, access, key);
}

/* What the header's ibv_reg_mr wrapper calls when the access flags are not a compile-time constant, and the call
 * for a region a peer names by another address than the region's own (the iova). */
struct ibv_mr *ibv_reg_mr_iova2(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, unsigned int access)
{
	return reg_mr(pd, addr, length, iova, (int)access);
}

static void ud_forget_recv(struct rdmany_verbs_qp *qp, uint32_t lkey);

/* The region of key lkey of device d is deregistered: every receive posted with an entry that names it, on every queue
 * pair of the device, is dead (protection review, N3; by its key, not its memory: a receive posted with the key of
 * another region over the same memory stays alive, N7): kept before the queue pair had its peer (posted dead at
 * ready-to-receive) or posted on its channel (rdmany_chan_forget_recv), it stores nothing of its message and completes
 * IBV_WC_LOC_PROT_ERR when that comes (recv_progress). Called once the region has left the table, with no lock held: a
 * post that looked its key up before ran under its queue pair's lock, which this takes, so it is posted already and
 * found here; one after finds no key. Each queue pair's lock is also a fence: a poll that was copying a message into
 * that memory has finished when this returns. The one place where a deregistration reaches posted receives: other
 * receive queues (shared receive queues, datagram queue pairs) are walked here too, with rdmany_keys_name. */
static void recv_forget(struct rdmany_verbs_dev *d, uint32_t lkey)
{
	pthread_mutex_lock(&g_qps_lock);
	for (struct rdmany_verbs_qp *qp = g_qps; qp; qp = qp->next_live) {
		if (qp->dev != d)
			continue;
		spin_lock(&qp->lock);
		for (unsigned i = 0; i < qp->early_count; i++)
			if (rdmany_keys_name(qp->early[i].keys, qp->early[i].niov, lkey))
				qp->early[i].dead = 1;
		if (qp->chan)
			rdmany_chan_forget_recv(qp->chan, lkey);
		if (qp->ud)
			ud_forget_recv(qp, lkey);
		spin_unlock(&qp->lock);
	}
	/* a shared receive queue's receives too, by the keys they name: whichever queue pair takes a dead one completes
	 * it IBV_WC_LOC_PROT_ERR with nothing of its message stored (recv_progress_srq). The queue's lock: a post that
	 * looked the key up before is queued already */
	for (struct rdmany_verbs_srq *s = g_srqs; s; s = s->next_live) {
		if (s->dev != d)
			continue;
		spin_lock(&s->lock);
		for (unsigned i = 0; i < s->count; i++) {
			struct rdmany_verbs_rwr *r = &s->ring[(s->head + i) % s->cap];
			if (rdmany_keys_name(r->keys, r->niov, lkey))
				r->dead = 1;
		}
		spin_unlock(&s->lock);
	}
	pthread_mutex_unlock(&g_qps_lock);
}

int ibv_dereg_mr(struct ibv_mr *mr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_mr *)mr)->dev;
	pthread_mutex_lock(&d->lock);
	if (d->node && mr_exposed(d, mr)) {
		/* first, nothing of a peer lands in it any more (the back end cuts a write under way into it): the loop
		 * node's peer first, then the cable's */
		int rc = d->loop ? rdmany_node_rma_key_del(d->loop, mr->rkey) : 0;
		if (!rc && (rc = rdmany_node_rma_key_del(d->node, mr->rkey)) && d->loop) {
			struct rdmany_rma_key k = mr_rma_key(mr);
			rdmany_node_rma_key_add(d->loop, &k);      /* as it was: nothing changed */
		}
		if (rc) {
			pthread_mutex_unlock(&d->lock);
			return -rc;     /* EBUSY: called from inside the back end (a signal handler); nothing changed */
		}
	}
	if (mr_of_key(d, mr->lkey) == mr)
		d->mrs[key_index(mr->lkey)] = NULL;
	if (d->node || d->loop) {
		/* the mapping for placing receives in place belongs to the memory range, which another region of the device
		 * over exactly the same range keeps (its receives placed there stay valid: N7); the same on the loop node
		 * (section 29), which places receives into the same regions */
		int kept = 0;
		for (unsigned i = 0; i < RDMANY_VERBS_MAX_MRS && !kept; i++)
			kept = d->mrs[i] && d->mrs[i]->addr == mr->addr && d->mrs[i]->length == mr->length;
		if (d->node) {
			if (!kept)
				rdmany_node_forget_region(d->node, mr->addr, mr->length);
			rdmany_node_rma_forget(d->node, mr->lkey);
		}
		if (d->loop) {
			if (!kept)
				rdmany_node_forget_region(d->loop, mr->addr, mr->length);
			rdmany_node_rma_forget(d->loop, mr->lkey);
		}
	}
	pthread_mutex_unlock(&d->lock);
	recv_forget(d, mr->lkey);
	free(mr);
	return 0;
}

/* Turn a scatter list into transport buffers; checks each entry against its region. */
static int sges_to_iov(struct rdmany_verbs_dev *d, const struct ibv_sge *sg, int num, struct rdmany_iov *iov,
		       void **region, size_t *region_len)
{
	if (num < 0 || num > RDMANY_MAX_IOV)
		return EINVAL;
	for (int i = 0; i < num; i++) {
		struct ibv_mr *mr = mr_of_key(d, sg[i].lkey);
		uintptr_t a = (uintptr_t)sg[i].addr;
		/* overflow-safe: an address near the top whose end wraps past zero names no byte of the region */
		if (!mr || sg[i].length > mr->length || a < (uintptr_t)mr->addr ||
		    a - (uintptr_t)mr->addr > mr->length - sg[i].length)
			return EINVAL;
		iov[i].base = (void *)a;
		iov[i].len = sg[i].length;
		if (i == 0 && region) {
			*region = mr->addr;
			*region_len = mr->length;
		}
	}
	return 0;
}

/* ---- completion queues ------------------------------------------------------------ */

struct ibv_cq *ibv_create_cq(struct ibv_context *context, int cqe, void *cq_context,
			     struct ibv_comp_channel *channel, int comp_vector)
{
	struct rdmany_verbs_cq *cq;

	(void)comp_vector;
	if (channel || cqe < 1) {
		errno = channel ? EOPNOTSUPP : EINVAL;     /* completions are polled */
		return NULL;
	}
	if (!(cq = calloc(1, sizeof(*cq)))) {
		errno = ENOMEM;
		return NULL;
	}
	cq->cap = (unsigned)cqe;
	cq->ring = calloc(cq->cap, sizeof(*cq->ring));
	if (!cq->ring) {
		free(cq);
		errno = ENOMEM;
		return NULL;
	}
	atomic_flag_clear(&cq->lock);
	cq->ibv.context = context;
	cq->ibv.cq_context = cq_context;
	cq->ibv.cqe = cqe;
	pthread_mutex_init(&cq->ibv.mutex, NULL);
	pthread_cond_init(&cq->ibv.cond, NULL);
	return &cq->ibv;
}

int ibv_destroy_cq(struct ibv_cq *ibcq)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	if (cq->nqps)
		return EBUSY;
	pthread_mutex_destroy(&cq->ibv.mutex);
	pthread_cond_destroy(&cq->ibv.cond);
	free(cq->ring);
	cq->ring = NULL;
#ifdef RDMANY_TESTING
	/* RDMANY_TEST_KEEP_FREED=1: kept, as a destroyed queue pair is (test_walk_state): a walk that read a pair's send
	 * queue before the pair's mark was set may still try that queue's lock after both were destroyed */
	if (rdmany_test_keep_freed())
		return 0;
#endif
	free(cq);
	return 0;
}

static inline int cq_room(struct rdmany_verbs_cq *cq)
{
	return cq->count + atomic_load_explicit(&cq->held, memory_order_relaxed) < cq->cap;
}

static void cq_push(struct rdmany_verbs_cq *cq, const struct rdmany_verbs_qp *qp, uint64_t wr_id, enum ibv_wc_status status,
		    enum ibv_wc_opcode opcode, uint32_t len)
{
	struct ibv_wc *wc = &cq->ring[(cq->head + cq->count) % cq->cap];
	memset(wc, 0, sizeof(*wc));
	wc->wr_id = wr_id;
	wc->status = status;
	wc->opcode = opcode;
	wc->byte_len = len;
	wc->qp_num = qp->ibv.qp_num;
	wc->src_qp = qp->dest_qpn;
	cq->count++;
}

/* A receive's completion: a message, or a write with immediate (no payload placed), with its immediate if any. */
static void cq_push_rx(struct rdmany_verbs_cq *cq, const struct rdmany_verbs_qp *qp, const struct rdmany_rx *rx)
{
	struct ibv_wc *wc = &cq->ring[(cq->head + cq->count) % cq->cap];
	cq_push(cq, qp, rx->cookie, rx->status ? IBV_WC_LOC_LEN_ERR : IBV_WC_SUCCESS,
		(rx->flags & RDMANY_RX_WRITE) ? IBV_WC_RECV_RDMA_WITH_IMM : IBV_WC_RECV, rx->len);
	if (rx->flags & RDMANY_RX_IMM) {
		wc->wc_flags |= IBV_WC_WITH_IMM;
		wc->imm_data = rx->imm;
	}
}

/* ---- shared receive queues --------------------------------------------------------------- */

void (*rdmany_qp_event_hook)(struct ibv_qp *qp, int event);
void (*rdmany_srq_event_hook)(struct ibv_srq *srq, int event);

struct ibv_srq *ibv_create_srq(struct ibv_pd *pd, struct ibv_srq_init_attr *init)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_srq *s;

	if (!srq_enabled()) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	/* verbs ignores srq_limit here; a queue is armed by ibv_modify_srq */
	if (!init || init->attr.max_wr < 1 || init->attr.max_wr > RDMANY_VERBS_MAX_WR || init->attr.max_sge > RDMANY_MAX_IOV) {
		errno = EINVAL;
		return NULL;
	}
	if (!(s = calloc(1, sizeof(*s))) || !(s->ring = calloc(init->attr.max_wr, sizeof(*s->ring)))) {
		free(s);
		errno = ENOMEM;
		return NULL;
	}
	pthread_mutex_lock(&d->lock);
	if (d->nsrq >= RDMANY_VERBS_MAX_SRQ) {
		pthread_mutex_unlock(&d->lock);
		free(s->ring);
		free(s);
		errno = ENOMEM;
		return NULL;
	}
	d->nsrq++;
	s->ibv.handle = ++d->next_srq;
	pthread_mutex_unlock(&d->lock);
	s->dev = d;
	s->cap = init->attr.max_wr;
	s->max_sge = init->attr.max_sge ? init->attr.max_sge : 1;
	atomic_flag_clear(&s->lock);
	s->ibv.context = pd->context;
	s->ibv.srq_context = init->srq_context;
	s->ibv.pd = pd;
	s->ibv.events_completed = 0;
	pthread_mutex_init(&s->ibv.mutex, NULL);
	pthread_cond_init(&s->ibv.cond, NULL);
	init->attr.max_wr = s->cap;
	init->attr.max_sge = s->max_sge;
	init->attr.srq_limit = 0;
	pthread_mutex_lock(&g_qps_lock);
	s->next_live = g_srqs;
	g_srqs = s;
	pthread_mutex_unlock(&g_qps_lock);
	return &s->ibv;
}

/* The limit (IBV_SRQ_LIMIT) arms the queue; a resize (IBV_SRQ_MAX_WR) is refused, as a card that cannot answers
 * (the device does not say IBV_DEVICE_SRQ_RESIZE). */
int ibv_modify_srq(struct ibv_srq *ibsrq, struct ibv_srq_attr *attr, int mask)
{
	struct rdmany_verbs_srq *s = (struct rdmany_verbs_srq *)ibsrq;
	int rc = 0;

	if ((mask & ~(IBV_SRQ_MAX_WR | IBV_SRQ_LIMIT)) || (mask & IBV_SRQ_MAX_WR))
		return EINVAL;
	if (!(mask & IBV_SRQ_LIMIT))
		return 0;
	spin_lock(&s->lock);
	if (attr->srq_limit > s->cap)
		rc = EINVAL;
	else
		s->limit = attr->srq_limit;
	spin_unlock(&s->lock);
	return rc;
}

int ibv_query_srq(struct ibv_srq *ibsrq, struct ibv_srq_attr *attr)
{
	struct rdmany_verbs_srq *s = (struct rdmany_verbs_srq *)ibsrq;

	spin_lock(&s->lock);
	attr->max_wr = s->cap;
	attr->max_sge = s->max_sge;
	attr->srq_limit = s->limit;
	spin_unlock(&s->lock);
	return 0;
}

/* Not while queue pairs are attached. The receives still posted go with the queue, with no completion. */
int ibv_destroy_srq(struct ibv_srq *ibsrq)
{
	struct rdmany_verbs_srq *s = (struct rdmany_verbs_srq *)ibsrq;
	struct rdmany_verbs_dev *d = s->dev;

	spin_lock(&s->lock);
	if (s->nqps) {
		spin_unlock(&s->lock);
		return EBUSY;
	}
	spin_unlock(&s->lock);
	pthread_mutex_lock(&g_qps_lock);
	for (struct rdmany_verbs_srq **p = &g_srqs; *p; p = &(*p)->next_live)
		if (*p == s) {
			*p = s->next_live;
			break;
		}
	pthread_mutex_unlock(&g_qps_lock);
	pthread_mutex_lock(&d->lock);
	d->nsrq--;
	pthread_mutex_unlock(&d->lock);
	pthread_mutex_destroy(&s->ibv.mutex);
	pthread_cond_destroy(&s->ibv.cond);
	free(s->ring);
	free(s);
	return 0;
}

static uint32_t rwr_capacity(const struct rdmany_verbs_rwr *r)
{
	uint64_t n = 0;

	for (int i = 0; i < r->niov; i++)
		n += r->iov[i].len;
	return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
}

/* Receives to the queue, in order, under its lock alone: each scatter list checked against the regions as
 * ibv_post_recv checks one (every entry inside its region, the region allowing local writes). A full queue: ENOMEM; a
 * bad entry: EINVAL; *bad_wr names the first request not queued, and nothing is queued from it on. Zero entries are
 * accepted (a receive of capacity 0). */
static int rdmany_verbs_post_srq_recv(struct ibv_srq *ibsrq, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr)
{
	struct rdmany_verbs_srq *s = (struct rdmany_verbs_srq *)ibsrq;
	int rc = 0;

	spin_lock(&s->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_rwr r = { .wr_id = wr->wr_id, .niov = wr->num_sge };

		if (wr->num_sge < 0 || (unsigned)wr->num_sge > s->max_sge) {
			rc = EINVAL;
			break;
		}
		if ((rc = sges_to_iov(s->dev, wr->sg_list, wr->num_sge, r.iov, &r.region, &r.region_len)))
			break;
		/* the message of whichever queue pair takes it is written there: each entry's region must allow local
		 * writes, as for a queue pair's own receive (rdmany_verbs_post_recv; protection review, L4); and the keys its
		 * entries name are kept, by which a deregistration finds it (recv_forget, N7) */
		for (int i = 0; i < wr->num_sge && !rc; i++) {
			struct ibv_mr *m = mr_of_key(s->dev, wr->sg_list[i].lkey);
			if (!m || !(((struct rdmany_verbs_mr *)m)->access & IBV_ACCESS_LOCAL_WRITE))
				rc = EINVAL;
			r.keys[i] = wr->sg_list[i].lkey;
		}
		if (rc)
			break;
		if (s->count == s->cap) {
			rc = ENOMEM;
			break;
		}
		s->ring[(s->head + s->count) % s->cap] = r;
		s->count++;
		/* the credits offered from here on carry the largest receive posted so far */
		uint32_t c = rwr_capacity(&r);
		if (!s->cap_known || c > s->credit_cap)
			s->credit_cap = c;
		s->cap_known = 1;
	}
	spin_unlock(&s->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	return rc;
}

int rdmany_verbs_post_srq_recv_dead(struct ibv_srq *ibsrq, uint64_t wr_id, const struct ibv_sge *sg, int num)
{
	struct rdmany_verbs_srq *s = (struct rdmany_verbs_srq *)ibsrq;
	struct rdmany_verbs_rwr r = { .wr_id = wr_id, .niov = num, .dead = 1 };
	int rc = 0;

	if (num < 0 || (unsigned)num > s->max_sge)
		return EINVAL;
	for (int i = 0; i < num; i++) {
		r.iov[i].base = (void *)(uintptr_t)sg[i].addr;     /* never written: only their lengths count */
		r.iov[i].len = sg[i].length;
		r.keys[i] = sg[i].lkey;
	}
	spin_lock(&s->lock);
	if (s->count == s->cap) {
		rc = ENOMEM;
	} else {
		s->ring[(s->head + s->count) % s->cap] = r;
		s->count++;
		uint32_t c = rwr_capacity(&r);
		if (!s->cap_known || c > s->credit_cap)
			s->credit_cap = c;
		s->cap_known = 1;
	}
	spin_unlock(&s->lock);
	return rc;
}

/* The queue's oldest receive for a message that has come: 1 with *out, 0 when the queue is empty. When `qp` is
 * given (a connected queue pair's channel), the credit its message used is counted back in the same step; srq_untake
 * undoes the take. The limit fires when the receives left fall below it, and it is then disarmed; the hook is called
 * after the queue's lock is released. The queue's lock is a leaf: nothing else is taken under it. */
static int srq_take_common(struct rdmany_verbs_srq *s, struct rdmany_verbs_qp *qp, struct rdmany_verbs_rwr *out)
{
	int fire = 0;

	spin_lock(&s->lock);
	if (!s->count) {
		spin_unlock(&s->lock);
		return 0;
	}
	*out = s->ring[s->head];
	s->head = (s->head + 1) % s->cap;
	s->count--;
	if (qp && qp->srq_out) {
		qp->srq_out--;
		s->credits_out--;
	}
	if (s->limit && s->count < s->limit && !srq_test_no_limit()) {
		s->limit = 0;
		fire = 1;
	}
	spin_unlock(&s->lock);
	if (fire && rdmany_srq_event_hook)
		rdmany_srq_event_hook(&s->ibv, IBV_EVENT_SRQ_LIMIT_REACHED);
	return 1;
}

/* For a receive path without credits (datagrams): the head receive, or 0 when the queue is empty. Callable under a
 * link's lock (the queue's lock is a leaf). What a datagram does with a receive too short for it is the caller's.
 * Engine-internal (conventions, "Engine-internal names taken"). */
int rdmany_verbs_srq_take(struct rdmany_verbs_srq *srq, struct rdmany_verbs_rwr *out)
{
	return srq_take_common(srq, NULL, out);
}

/* A connected queue pair's take. Its lock held. */
static int srq_take(struct rdmany_verbs_qp *qp, struct rdmany_verbs_rwr *out)
{
	return srq_take_common(qp->srq, qp, out);
}

/* A receive taken and not used (the record broke the channel's rules): back at the head. */
static void srq_untake(struct rdmany_verbs_qp *qp, const struct rdmany_verbs_rwr *r)
{
	struct rdmany_verbs_srq *s = qp->srq;

	spin_lock(&s->lock);
	s->head = (s->head + s->cap - 1) % s->cap;
	s->ring[s->head] = *r;
	s->count++;
	spin_unlock(&s->lock);
}

/*
 * How many credits an attached queue pair holds (design note 3.3): one always, once a receive was ever posted to the
 * queue (the floor: any queue pair can start); more while the credits outstanding on all the queue's queue pairs stay
 * within the receives posted and not yet taken; never more than srq_ceiling(). Credits out are never taken back, so a
 * queue pair only ever grows toward its share here; its share comes back as its messages are taken. Each credit
 * carries the largest receive posted so far. The queue pair's lock held.
 */
static void srq_offer(struct rdmany_verbs_qp *qp)
{
	struct rdmany_verbs_srq *s = qp->srq;
	unsigned have, want, others, now;
	uint32_t cap;

	if (!qp->chan || qp->dead)
		return;
	spin_lock(&s->lock);
	have = qp->srq_out;
	if (!s->cap_known) {
		spin_unlock(&s->lock);
		return;
	}
	others = s->credits_out - have;
	want = s->count > others ? s->count - others : 0;
	if (want < 1)
		want = 1;
	if (want > srq_ceiling())
		want = srq_ceiling();
	cap = s->credit_cap;
	spin_unlock(&s->lock);
	if (want <= have)
		return;
	now = rdmany_chan_offer(qp->chan, want, cap);
	spin_lock(&s->lock);
	if (now > have) {
		s->credits_out += now - have;
		qp->srq_out = now;
	}
	spin_unlock(&s->lock);
}

/* How the queue pair came to the error state (qp_entered_error). */
enum { QP_ERR_APP, QP_ERR_PEER_LEFT, QP_ERR_ENGINE };

/* Why a queue pair is in the error state, as a glue reads it (rdmany_verbs_qp_fail_cause, rdmanydv_qp_failure), set at its
 * first entry into it and kept until it is moved back to RESET (qp_reset):
 *   RDMANY_VERBS_QP_NOT_FAILED   not in the error state, or put there by its application (its own transition, or a receive
 *                        it deregistered: QP_ERR_APP);
 *   RDMANY_VERBS_QP_PEER_CLOSED  its peer closed in order (destroyed its queue pair, or its process ended): QP_ERR_PEER_LEFT;
 *   RDMANY_VERBS_QP_FAILED       any other cause the engine failed it for: its link lost (given up by stage R2, or the peer
 *                        taken for lost by the keep-alive), its own messages' retries spent while the link went on
 *                        (rc_retries_failed), a peer never heard, killed or restarted, a request refused.
 * The answer a libfabric provider needs to tell a link failure from a peer's orderly close: both flush the requests,
 * a pure receiver's posted receives come back flushed in either case. */
enum { RDMANY_VERBS_QP_NOT_FAILED = 0, RDMANY_VERBS_QP_PEER_CLOSED = 1, RDMANY_VERBS_QP_FAILED = 2 };

static void qp_fail_cause(struct rdmany_verbs_qp *qp, int cause)
{
	int none = RDMANY_VERBS_QP_NOT_FAILED;

	/* the first cause stands */
	__atomic_compare_exchange_n(&qp->fail_cause, &none, cause, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

int rdmany_verbs_qp_fail_cause(struct ibv_qp *ibqp)
{
#ifdef RDMANY_TESTING
	/* tests only (RDMANY_TEST_QP_CAUSE_NONE=1): the answer 0 whatever was recorded, so that the suite sees
	 * peer-lost-silent-cause-is-caught fail, through the provider's rdmanydv_qp_failure too */
	static int none = -1;
	if (__atomic_load_n(&none, __ATOMIC_RELAXED) < 0) {
		const char *e = getenv("RDMANY_TEST_QP_CAUSE_NONE");
		__atomic_store_n(&none, e && *e && atoi(e) ? 1 : 0, __ATOMIC_RELAXED);
	}
	if (__atomic_load_n(&none, __ATOMIC_RELAXED))
		return RDMANY_VERBS_QP_NOT_FAILED;
#endif
	return __atomic_load_n(&((struct rdmany_verbs_qp *)ibqp)->fail_cause, __ATOMIC_ACQUIRE);
}

/* The queue pair entered the error state just now. Attached to a shared receive queue, its credits are given back to
 * the queue's allowance (their extents return to the arena at the close, as a posted receive's do: a peer still
 * sending must not land in an extent given to another queue pair). Then its asynchronous events, once per entry and in
 * verbs' order:
 *   - the affiliated error, when the engine failed it by itself for a cause other than its peer's orderly close (a
 *     lost link, a peer killed, silent or restarted, a peer that never came, a record that broke the channel's rules):
 *     the one a cause named (rdmany_verbs_qp_affiliated), else IBV_EVENT_QP_FATAL. Not for the application's own transition,
 *     nor for a peer that closed in order: a server outlives a client that leaves, and the quiet rule keeps a queue
 *     pair whose peer closed silent until it sends;
 *   - IBV_EVENT_QP_LAST_WQE_REACHED, for a queue pair attached to a shared receive queue, whatever the cause: no
 *     receive of the queue will be taken for it any more.
 * The queue pair's lock held. */
static void qp_entered_error(struct rdmany_verbs_qp *qp, int how)
{
	struct rdmany_verbs_srq *s = qp->srq;

	if (how != QP_ERR_APP)
		qp_fail_cause(qp, how == QP_ERR_PEER_LEFT ? RDMANY_VERBS_QP_PEER_CLOSED : RDMANY_VERBS_QP_FAILED);
	if (s) {
		spin_lock(&s->lock);
		s->credits_out -= qp->srq_out;
		qp->srq_out = 0;
		spin_unlock(&s->lock);
	}
	if (qp->ev_said)
		return;
	qp->ev_said = 1;
	if (how == QP_ERR_ENGINE && rdmany_qp_event_hook)
		rdmany_qp_event_hook(&qp->ibv, qp->aff_event ? qp->aff_event : IBV_EVENT_QP_FATAL);
	if (s && rdmany_qp_event_hook)
		rdmany_qp_event_hook(&qp->ibv, IBV_EVENT_QP_LAST_WQE_REACHED);
}

/* A cause of a coming failure names its affiliated error (IBV_EVENT_QP_ACCESS_ERR: a request of the peer refused by
 * protection at this responder; IBV_EVENT_QP_REQ_ERR: an invalid request), before the queue pair is moved to the error
 * state: that event is then given instead of QP_FATAL. The first one named stands. The queue pair's lock held.
 * Engine-internal (for the one-sided operations). */
void rdmany_verbs_qp_affiliated(struct ibv_qp *ibqp, int event)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;

	if (!qp->aff_event && !qp->dead)
		qp->aff_event = event;
}

/* ---- queue pairs --------------------------------------------------------------------- */

/* A number for a new queue pair of the device, under its lock. want: a glue's number (its system chose it), or 0:
 * the engine chooses, the lowest free index with a generation drawn at random, other than the one last handed out
 * at that index (a peer's stale number never names the new queue pair). *own: the index is the engine's to give
 * back. 0 with *qpn, or an errno: ENOMEM (max_qp, the index space full), EINVAL (a glue's number whose index does
 * not fit this device's table), EIO (no random source: random32, the keys' generator). */
static int qpn_take(struct rdmany_verbs_dev *d, uint32_t want, uint32_t *qpn, int *own)
{
	unsigned k = d->info.qpn_bits, top = (1u << k) - 1, idx;
	uint32_t r, gmax = 1u << (24 - k), g;

	if (d->nqps >= d->max_qp)
		return ENOMEM;
	if (want) {
		/* the system's numbers have RDMANY_QPN_BITS_MAX-bit indices: on a smaller table they must fit it */
		if (k < RDMANY_QPN_BITS_MAX && ((want & ((1u << RDMANY_QPN_BITS_MAX) - 1)) >> k)) {
			fprintf(stderr, "rdmany: %s: queue pair %u: its index does not fit this device's table of %u slots "
				"(the window holds 2^%u; the system numbers queue pairs with %u-bit indices)\n", d->ibv.name,
				want, top + 1, k, RDMANY_QPN_BITS_MAX);
			return EINVAL;
		}
		d->nqps++;
		*qpn = want;
		*own = 0;
		return 0;
	}
	if (!d->qpn_used) {
		d->qpn_used = calloc(((size_t)top + 64) / 64, sizeof(uint64_t));
		d->qpn_gen = malloc(((size_t)top + 1) * sizeof(uint32_t));
		if (!d->qpn_used || !d->qpn_gen) {
			free(d->qpn_used);
			free(d->qpn_gen);
			d->qpn_used = NULL;
			d->qpn_gen = NULL;
			return ENOMEM;
		}
		memset(d->qpn_gen, 0xFF, ((size_t)top + 1) * sizeof(uint32_t));
	}
	for (idx = RDMANY_QPN_IDX_FIRST; idx < top && (d->qpn_used[idx / 64] >> (idx % 64) & 1); idx++)
		;
	if (idx >= top)
		return ENOMEM;
	if (random32(&r))
		return EIO;             /* no random source: the creation is refused */
	if (d->qpn_gen[idx] == UINT32_MAX) {
		g = r % gmax;
	} else {
		g = r % (gmax - 1);
		if (g >= d->qpn_gen[idx])
			g++;
	}
	d->qpn_gen[idx] = g;
	d->qpn_used[idx / 64] |= 1ull << (idx % 64);
	d->nqps++;
	*qpn = g << k | idx;
	*own = 1;
	return 0;
}

/* Give back what qpn_take took. */
static void qpn_give(struct rdmany_verbs_dev *d, uint32_t qpn, int own)
{
	unsigned idx = qpn & ((1u << d->info.qpn_bits) - 1);

	pthread_mutex_lock(&d->lock);
	d->nqps--;
	if (own && d->qpn_used)
		d->qpn_used[idx / 64] &= ~(1ull << (idx % 64));
	pthread_mutex_unlock(&d->lock);
}

struct ibv_qp *ibv_create_qp(struct ibv_pd *pd, struct ibv_qp_init_attr *attr)
{
	struct rdmany_verbs_dev *d = ((struct rdmany_verbs_ctx *)pd->context)->dev;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)attr->send_cq, *rcq = (struct rdmany_verbs_cq *)attr->recv_cq;
	struct rdmany_verbs_srq *srq = (struct rdmany_verbs_srq *)attr->srq;
	struct rdmany_verbs_qp *qp;
	int ud = attr->qp_type == IBV_QPT_UD;

	/* a datagram queue pair takes no shared receive queue yet (its receive path would take the queue's receives
	 * through rdmany_verbs_srq_take) */
	if ((attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC && !ud) || (ud && srq) || !scq || !rcq) {
		errno = (ud && srq) || (attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC && !ud) ? EOPNOTSUPP : EINVAL;
		return NULL;
	}
	/* datagrams travel as a cable link's own operations (section 24): not over the card's window, nor with
	 * RDMANY_UD=0 */
	if (ud && !(d->info.caps & RDMANY_CAP_DGRAM)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	/* a shared receive queue of this device; the receive sizes are then not the queue pair's (verbs ignores them) */
	if (srq && srq->dev != d) {
		errno = EINVAL;
		return NULL;
	}
	if (attr->cap.max_send_sge > RDMANY_MAX_IOV || attr->cap.max_send_wr > RDMANY_VERBS_MAX_WR ||
	    (!srq && (attr->cap.max_recv_sge > RDMANY_MAX_IOV || attr->cap.max_recv_wr > RDMANY_VERBS_MAX_WR))) {
		errno = EINVAL;
		return NULL;
	}
	uint32_t qpn = 0;
	int own = 0, rc;

	pthread_mutex_lock(&d->lock);
	rc = qpn_take(d, t_want_qpn, &qpn, &own);
	pthread_mutex_unlock(&d->lock);
	if (rc) {
		errno = rc;
		return NULL;
	}
	if (!(qp = calloc(1, sizeof(*qp)))) {
		qpn_give(d, qpn, own);
		errno = ENOMEM;
		return NULL;
	}
	qp->cap = attr->cap;
	if (srq)
		qp->cap.max_recv_wr = qp->cap.max_recv_sge = 0;
	if (!qp->cap.max_send_wr) qp->cap.max_send_wr = 1;
	if (!qp->cap.max_recv_wr && !srq) qp->cap.max_recv_wr = 1;
	if (!qp->cap.max_send_sge) qp->cap.max_send_sge = 1;
	if (!qp->cap.max_recv_sge && !srq) qp->cap.max_recv_sge = 1;
	qp->cap.max_inline_data = RDMANY_VERBS_MAX_INLINE;     /* copied at the post, whatever the size asked for */
	qp->sq = calloc(qp->cap.max_send_wr, sizeof(*qp->sq));
	qp->early = calloc(qp->cap.max_recv_wr ? qp->cap.max_recv_wr : 1, sizeof(*qp->early));
	qp->held_cap = scq->cap;
	qp->held = calloc(qp->held_cap, sizeof(*qp->held));
	if (!qp->sq || !qp->early || !qp->held || (ud && ud_create(qp))) {
		free(qp->sq);
		free(qp->early);
		free(qp->held);
		free(qp);
		qpn_give(d, qpn, own);
		errno = ENOMEM;
		return NULL;
	}
	qp->dev = d;
	qp->retry_cnt = 7;                              /* until ready-to-send says otherwise */
	qp->sq_sig_all = attr->sq_sig_all;
	qp->next_rseq = rseq_start();
	atomic_flag_clear(&qp->lock);
	qp->ibv.context = pd->context;
	qp->ibv.qp_context = attr->qp_context;
	qp->ibv.pd = pd;
	qp->ibv.send_cq = attr->send_cq;
	qp->ibv.recv_cq = attr->recv_cq;
	qp->ibv.state = IBV_QPS_RESET;
	qp->ibv.qp_type = attr->qp_type;
	pthread_mutex_init(&qp->ibv.mutex, NULL);
	pthread_cond_init(&qp->ibv.cond, NULL);
	qp->ibv.qp_num = qpn;
	qp->own_qpn = own;
	qp->ibv.handle = qp->ibv.qp_num;
	if (srq) {
		qp->srq = srq;
		qp->ibv.srq = &srq->ibv;
		spin_lock(&srq->lock);
		srq->nqps++;
		spin_unlock(&srq->lock);
	}

	spin_lock(&scq->lock);
	qp->next_send = scq->send_qps;
	scq->send_qps = qp;
	scq->nqps++;
	spin_unlock(&scq->lock);
	spin_lock(&rcq->lock);
	qp->next_recv = rcq->recv_qps;
	rcq->recv_qps = qp;
	rcq->nqps++;
	rcq->nrecv++;
	if (srq)
		rcq->nsrq++;
	spin_unlock(&rcq->lock);
	pthread_mutex_lock(&g_qps_lock);
	qp->next_live = g_qps;
	g_qps = qp;
	pthread_mutex_unlock(&g_qps_lock);
	attr->cap = qp->cap;
	return &qp->ibv;
}

struct ibv_qp *rdmany_verbs_create_qp_num(struct ibv_pd *pd, struct ibv_qp_init_attr *attr, uint32_t qpn)
{
	struct ibv_qp *qp;

	if (!qpn || qpn > 0xFFFFFF) {
		errno = EINVAL;
		return NULL;
	}
	t_want_qpn = qpn;
	qp = ibv_create_qp(pd, attr);
	t_want_qpn = 0;
	return qp;
}

/* A queue pair's state (ibv.state) changes under its lock only, once the queue pair exists, and the glue reads it
 * without that lock (provider.c, rdmany_mirror_error): stored with a relaxed atomic store, read without the lock
 * with a relaxed atomic load. */
/* Counts the queue pairs this engine moved to the error state, by itself or at the application's word: a glue that
 * keeps its own record of each queue pair's state (rdma-core's ibv_qp) compares it with what it saw last and looks
 * at its queue pairs when it changed (rdmany_verbs_qp_error_gen). Bumped after the state is stored. */
static _Atomic unsigned g_qp_errors;
static int rma_qp_set(struct rdmany_verbs_qp *qp, enum ibv_qp_state st);

/* Entering the error state, whoever says so (its application, a refusal heard or made, its channel gone, a length
 * error, a peer without one-sided operations, a peer never heard), the queue pair's entry in the back end goes there
 * first: its peer's one-sided requests are refused from the moment the error state can be seen here (protection
 * review, L2). Its lock held. */
static void qp_set_state(struct rdmany_verbs_qp *qp, enum ibv_qp_state state)
{
	if (state == IBV_QPS_ERR)
		(void)rma_qp_set(qp, IBV_QPS_ERR);
	/* its channel stops here, whoever failed it: the messages that had arrived whole are still taken, before its
	 * receives are flushed (recv_progress), as completions InfiniBand made at their arrival; nothing that comes
	 * later is */
	if (state == IBV_QPS_ERR && qp->chan)
		rdmany_chan_stop(qp->chan, !qp->no_drain);
	__atomic_store_n(&qp->ibv.state, state, __ATOMIC_RELAXED);
	if (state == IBV_QPS_ERR)
		atomic_fetch_add_explicit(&g_qp_errors, 1, memory_order_release);
}

unsigned rdmany_verbs_qp_error_gen(void)
{
	return atomic_load_explicit(&g_qp_errors, memory_order_acquire);
}

/* The queue pair's channel is gone (-EPIPE): it fails. Whether its peer closed in order is kept for the sends
 * that follow (peer_left_send); a queue pair that had failed already keeps what it had. Its lock held. */
static void peer_refused_tell(struct rdmany_verbs_qp *qp);

#ifdef RDMANY_TESTING
static int test_cause_from_chan(void);
#endif

/* hdr: also when the channel has not been looked at yet, an orderly departure read from the peer's header (a queue
 * pair failed by held_progress, its entry's session ended: Round 32, M1), as the channel's look would read it */
static void qp_chan_failed_as(struct rdmany_verbs_qp *qp, int hdr)
{
	int first = !qp->dead;

#ifdef RDMANY_TESTING
	if (test_cause_from_chan())
		hdr = 0;        /* (tests only: from the channel alone, as before; closed-next-cause-from-chan-is-caught) */
#endif
	if (first)
		qp->peer_left = qp->chan && (rdmany_chan_peer_closed(qp->chan) || (hdr && rdmany_chan_peer_hdr_closed(qp->chan)));
	qp->dead = 1;
	qp_set_state(qp, IBV_QPS_ERR);
	if (first) {
		peer_refused_tell(qp);
		qp_entered_error(qp, qp->peer_left ? QP_ERR_PEER_LEFT : QP_ERR_ENGINE);
	}
}

static void qp_chan_failed(struct rdmany_verbs_qp *qp)
{
	qp_chan_failed_as(qp, 0);
}

static void unlink_qp(struct rdmany_verbs_qp **head, struct rdmany_verbs_qp *qp, int send)
{
	for (struct rdmany_verbs_qp **pp = head; *pp; pp = send ? &(*pp)->next_send : &(*pp)->next_recv) {
		if (*pp == qp) {
			*pp = send ? qp->next_send : qp->next_recv;
			return;
		}
	}
}

static void ud_reset(struct rdmany_verbs_qp *qp);
static void swr_done(struct rdmany_verbs_swr *w);

static void qp_reset(struct rdmany_verbs_qp *qp)
{
	for (unsigned i = 0; i < qp->sq_count; i++)
		swr_done(&qp->sq[(qp->sq_head + i) % qp->cap.max_send_wr]);
	qp->sq_head = qp->sq_count = 0;
	if (qp->ud)
		ud_reset(qp);
	/* the room its held completions reserved in the queue goes back: only theirs, an unsignaled request's being kept
	 * silently, with none (complete_or_hold). Giving back one per held entry let the queue's count wrap below zero,
	 * after which it never had room again: every later send of the queue's pairs waited for ever (os-reset-held) */
	unsigned reserved = 0;
	for (unsigned i = 0; i < qp->held_count; i++)
		reserved += !qp->held[(qp->held_head + i) % qp->held_cap].silent;
	if (reserved)
		atomic_fetch_sub(&((struct rdmany_verbs_cq *)qp->ibv.send_cq)->held, reserved);
	qp->held_head = qp->held_count = 0;
	qp->last_mark = 0;
	qp->early_count = 0;
	if (qp->chan) {
		rdmany_chan_close(qp->chan);
		qp->chan = NULL;
	}
	qp->loop = 0;
	qp->dead = 0;
	qp->no_drain = 0;
	qp->peer_left = 0;
	qp->told = 0;
	qp->app_err = 0;
	qp->quiet_since_ns = 0;
	qp->dest_qpn = 0;
	qp->next_rseq = rseq_start();   /* its back end entry went with the channel (rdmany_chan_close) */
	qp->reads_out = 0;
	qp->unacked = 0;
	qp->rma_qp = 0;
	if (qp->srq) {
		/* its credits went with the channel */
		spin_lock(&qp->srq->lock);
		qp->srq->credits_out -= qp->srq_out;
		qp->srq_out = 0;
		spin_unlock(&qp->srq->lock);
	}
	qp->ev_said = 0;                /* a new entry into the error state is said again */
	qp->aff_event = 0;
	__atomic_store_n(&qp->fail_cause, RDMANY_VERBS_QP_NOT_FAILED, __ATOMIC_RELEASE);
}

int ibv_destroy_qp(struct ibv_qp *ibqp)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq, *rcq = (struct rdmany_verbs_cq *)ibqp->recv_cq;

#ifdef RDMANY_TESTING
	/* RDMANY_TEST_KEEP_FREED=1: marked as dying before it leaves any list or its queues (the unlink below takes the
	 * send queue's lock, which a walk holds while it works on the pair: one that takes it after sees the mark and
	 * leaves the pair alone), and as destroyed at the end, its struct kept in place of the free (test_walk_state) */
	int keep = rdmany_test_keep_freed();

	if (keep)
		__atomic_store_n(&qp->test_destroyed, 1, __ATOMIC_RELEASE);
#endif
	pthread_mutex_lock(&g_qps_lock);
	for (struct rdmany_verbs_qp **pp = &g_qps; *pp; pp = &(*pp)->next_live)
		if (*pp == qp) {
			*pp = qp->next_live;
			break;
		}
	pthread_mutex_unlock(&g_qps_lock);
	queued_forget(qp);
	unsettled_forget(qp);
	spin_lock(&scq->lock);
	unlink_qp(&scq->send_qps, qp, 1);
	scq->nqps--;
	spin_unlock(&scq->lock);
	spin_lock(&rcq->lock);
	unlink_qp(&rcq->recv_qps, qp, 0);
	rcq->nqps--;
	rcq->nrecv--;
	if (qp->srq)
		rcq->nsrq--;
	spin_unlock(&rcq->lock);
	qp_reset(qp);
	if (qp->ud)
		ud_destroy(qp);         /* out of the table: no datagram reaches it once this returns */
	if (qp->srq) {
		spin_lock(&qp->srq->lock);
		qp->srq->nqps--;
		spin_unlock(&qp->srq->lock);
	}
	pthread_mutex_destroy(&qp->ibv.mutex);
	pthread_cond_destroy(&qp->ibv.cond);
	qpn_give(qp->dev, qp->ibv.qp_num, qp->own_qpn);
#ifdef RDMANY_VERBS_QP_EX
	if (qp->send_ops)
		pthread_mutex_destroy(&qp->wr_lock);
	free(qp->batch);
#endif
	free(qp->sq);
	free(qp->early);
	free(qp->held);
#ifdef RDMANY_TESTING
	if (keep) {
		__atomic_store_n(&qp->test_destroyed, 2, __ATOMIC_RELEASE);
		return 0;       /* its struct and its mark stay in place of the free (rdmany_test_keep_freed) */
	}
#endif
	free(qp);
	return 0;
}

/*
 * ibv_close_device: every queue pair of the context still alive is destroyed (ibv_destroy_qp) before the context's
 * put, as a kernel destroys what a device file holds at its close. Verbs allows a close with objects left: what the
 * application holds of them leaks, and it may not use them again. A queue pair left alive would outlive what it
 * stands on:
 *   - a connected one keeps its channel, whose node the close frees when it is the device's last put
 *     (rdmany_node_close), while the pair stays on the lists that every link helper's pass and every poll walk: a send
 *     of it still queued keeps it on g_queued, and queued_progress then reads the freed node (pass_skips, then the
 *     send itself), from the helper of any other link of the process, the device's own opened again included;
 *   - a datagram one keeps the datagrams waiting in its send queue, each holding its address handle and the handle its
 *     link's device (rdmany_verbs_create_ah_on): the close is then not the device's last put, nothing ends the wait (no poll
 *     reaches a closed context's queue pair), and a glue that closes the link's cable once the engine's context is
 *     closed (provider.c, rdmany_free_context) closes it under a live link.
 * The destroy closes the channel while its node is there, takes the pair off every list (a walk under way on another
 * thread is waited for: queued_forget, unsettled_forget; a poll of its queues holds their lock, which the unlink
 * takes), and gives the handles back (qp_reset). A handle is of its queue pair's protection domain (ud_post_send), so
 * of this context's device: none of those puts is the device's last, the context's own open being held until the
 * caller's put. The pair's peer sees what a program that destroys its queue pairs before its close shows. The
 * context's other objects are left (completion queues, shared receive queues, regions, protection domains): once its
 * queue pairs are gone no walk of the engine reaches a completion queue, and regions and shared receive queues are
 * walked for their keys only (recv_forget). Taken from g_qps by batches, since ibv_destroy_qp takes g_qps_lock. No
 * lock held.
 */
static void close_destroy_qps(struct rdmany_verbs_ctx *c)
{
#ifdef RDMANY_TESTING
	/* RDMANY_TEST_CLOSE_KEEPS_QPS=1: the close leaves them (ud-close-waiting-must-fail; close-qp-queued's run that
	 * must fail, under AddressSanitizer) */
	static _Atomic int keep = -1;
	if (atomic_load(&keep) < 0)
		atomic_store(&keep, getenv("RDMANY_TEST_CLOSE_KEEPS_QPS") && atoi(getenv("RDMANY_TEST_CLOSE_KEEPS_QPS")));
	if (atomic_load(&keep))
		return;
#endif
	for (;;) {
		struct rdmany_verbs_qp *batch[64];
		unsigned n = 0;

		pthread_mutex_lock(&g_qps_lock);
		for (struct rdmany_verbs_qp *qp = g_qps; qp && n < 64; qp = qp->next_live)
			if (qp->ibv.context == &c->ibv)
				batch[n++] = qp;
		pthread_mutex_unlock(&g_qps_lock);
		if (!n)
			return;
		for (unsigned i = 0; i < n; i++)
			ibv_destroy_qp(&batch[i]->ibv);
	}
}

/* The queue pair's entry in the back end, as its peer's one-sided requests see it: made at ready-to-receive, changed
 * with its access flags, its limits and its state, taken out with its channel. QP lock held. */
/* The queue pair's entry in the back end, as it is in state `st`: 0, or a positive errno (the entry could not be
 * made: ENOMEM, or EEXIST when another queue pair of the link has the same low 16 bits of its number). Its lock
 * held. */
static int rma_qp_set(struct rdmany_verbs_qp *qp, enum ibv_qp_state st)
{
	if (!qp->chan || !dev_rma(qp->dev))
		return 0;
	struct rdmany_rma_qp q = { .pd = qp->ibv.pd->handle, .access = rma_access((int)qp->access),
				.max_dest_rd = qp->max_dest_rd ? qp->max_dest_rd : 1, .rc = qp->ibv.qp_type == IBV_QPT_RC,
				.state = st == IBV_QPS_RTR ? RDMANY_RMA_QP_RTR : st == IBV_QPS_RTS ? RDMANY_RMA_QP_RTS : RDMANY_RMA_QP_ERR };
	int rc = rdmany_chan_rma_qp(qp->chan, &q);
	if (!rc)
		qp->rma_qp = 1;
	return rc == -ENOMEM || rc == -EEXIST ? -rc : 0;
}

/* After the entry exists (made at ready-to-receive, where a failure is refused): its updates do not fail. */
static void rma_qp_update(struct rdmany_verbs_qp *qp)
{
	(void)rma_qp_set(qp, qp->ibv.state);
}

/* ---- loopback: a queue pair whose destination is its own device (the engine's design notes, section 29) ---------- */

/* RDMANY_LOOPBACK (1 by default): 0, a queue pair toward its own device is refused at ready-to-receive. */
static int loopback_switch(void)
{
	static _Atomic int cached = -1;
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_LOOPBACK");
		v = !(e && *e && !strtoul(e, NULL, 0));
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/*
 * The device's loop node, opened at its first loopback queue pair: the cable back end over a link whose far end is
 * this end (link_loop.c), at the device's own port. So a loopback queue pair's records, credits, payloads,
 * one-sided requests and answers take the path, and pass the checks, of a cable's; its peer is the device itself.
 * Every key a peer may name is copied into its back end's table here, and kept in step by ibv_reg_mr and
 * ibv_dereg_mr after. 0, or an errno.
 */
static int loop_open(struct rdmany_verbs_dev *d)
{
	struct rdmany_node *n = NULL;
	char spec[RDMANY_SPEC_MAX];
	int rc = 0;

	pthread_mutex_lock(&d->lock);
	if (!d->loop && d->node) {
		snprintf(spec, sizeof(spec), "loop:%u:%u", d->info.port, d->info.cable_id);
		rc = -rdmany_node_open(&rdmany_backend_tbloop, spec, &n);
		for (unsigned i = 1; !rc && i < RDMANY_VERBS_MAX_MRS; i++) {
			if (d->mrs[i] && mr_exposed(d, d->mrs[i])) {
				struct rdmany_rma_key k = mr_rma_key(d->mrs[i]);
				rc = -rdmany_node_rma_key_add(n, &k);
			}
		}
		if (rc && n)
			rdmany_node_close(n);
		else if (!rc)
			d->loop = n;
	} else if (!d->node) {
		rc = ENODEV;
	}
	pthread_mutex_unlock(&d->lock);
	if (rc)
		fprintf(stderr, "rdmany: %s: the loop node for queue pairs toward this device itself could not be opened: "
			"%s\n", d->ibv.name, strerror(rc));
	return rc;
}

/* A GID as ibv_devinfo prints it: eight groups of four hexadecimal digits. */
static void gid_text(const union ibv_gid *g, char out[40])
{
	for (int i = 0; i < 8; i++)
		snprintf(out + 5 * i, 40 - 5 * i, "%02x%02x%s", g->raw[2 * i], g->raw[2 * i + 1], i < 7 ? ":" : "");
}

/* What the refusal of a loopback adds when the destination was named by a GID that every device of this host has: a
 * designated address (GID 2 and up, which each device of the process answers for), or, in the suite's copies, GID 0
 * made the host's (test_gid0_host). Two devices of one host cannot tell each other from themselves by it, and the
 * queue pair's owner may have meant the other one (the two ends of a cable between two ports of one host). Empty
 * otherwise. */
static void self_gid_note(const struct rdmany_verbs_dev *d, const struct ibv_ah_attr *a, char *buf, size_t size)
{
	union ibv_gid g;
	char txt[40];

	buf[0] = 0;
	if (!a->is_global)
		return;
	for (int i = 0; dev_gid(d, i, &g) == 0; i++) {
		if (memcmp(&g, &a->grh.dgid, sizeof(g)))
			continue;
		if (i == 1 || (i == 0 && !test_gid0_host(NULL)))
			return;
		gid_text(&g, txt);
		snprintf(buf, size, "; the destination GID %s is GID %d, %s, which every device of this host has: if the peer "
			 "is on another device of this host, two devices of this host share that GID: choose another (%s, its "
			 "device's own: with libfabric leave FI_RDMANY_GID_INDEX unset or set it to %s)", txt, i,
			 i ? "a designated address" : "this host's (RDMANY_TEST_GID0_HOST)", i ? "GID 0 or 1" : "GID 1",
			 i ? "one of them" : "1");
		return;
	}
}

/* Whether a loopback queue pair may be bound toward queue pair `dest` of its device, named by `ah`: 0, or EINVAL with
 * a line. The destination must be a queue pair of this process on this device, since the loop node is this process's
 * memory: a queue pair of another process on the same device is not reached (section 29). Checked here on the
 * engine's own devices, whose numbers it hands out; a glue whose numbers come from its system checks its own queue
 * pairs before (their twins may not exist yet). */
static int loop_check(struct rdmany_verbs_qp *qp, const struct ibv_ah_attr *ah, uint32_t dest)
{
	char note[384];
	int found = 0;

	if (!loopback_switch()) {
		fprintf(stderr, "rdmany: %s: queue pair %u: its destination is this device itself, and loopback is off "
			"(RDMANY_LOOPBACK=0): refused\n", qp->dev->ibv.name, qp->ibv.qp_num);
		return EINVAL;
	}
	if (!qp->own_qpn)
		return 0;
	pthread_mutex_lock(&g_qps_lock);
	for (struct rdmany_verbs_qp *q = g_qps; q && !found; q = q->next_live)
		found = q->dev == qp->dev && q->ibv.qp_num == dest;
	pthread_mutex_unlock(&g_qps_lock);
	if (!found) {
		self_gid_note(qp->dev, ah, note, sizeof(note));
		fprintf(stderr, "rdmany: %s: queue pair %u: its destination is this device itself, and queue pair %u is not "
			"one of this process's on it: queue pairs of two processes on one device do not connect (use the two "
			"ends of a cable)%s\n", qp->dev->ibv.name, qp->ibv.qp_num, dest, note);
	}
	return found ? 0 : EINVAL;
}

/* The node a queue pair's channel is on: its device's, or the device's loop node (set with the channel). */
static inline struct rdmany_node *qp_node(const struct rdmany_verbs_qp *qp)
{
	return qp->loop ? qp->dev->loop : qp->dev->node;
}

static unsigned rd_clamp(unsigned v)
{
	return v > RDMANY_VERBS_MAX_RD ? RDMANY_VERBS_MAX_RD : v;
}

int ibv_modify_qp(struct ibv_qp *ibqp, struct ibv_qp_attr *attr, int mask)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	int rc = 0;

	if (mask & (IBV_QP_ACCESS_FLAGS | IBV_QP_MAX_QP_RD_ATOMIC | IBV_QP_MAX_DEST_RD_ATOMIC)) {
		/* what its peer may do through it, and its reads at once each way */
		spin_lock(&qp->lock);
		if (mask & IBV_QP_ACCESS_FLAGS)
			qp->access = (unsigned)attr->qp_access_flags;
		if (mask & IBV_QP_MAX_QP_RD_ATOMIC)
			qp->max_rd = rd_clamp(attr->max_rd_atomic);
		if (mask & IBV_QP_MAX_DEST_RD_ATOMIC)
			qp->max_dest_rd = rd_clamp(attr->max_dest_rd_atomic);
		if (!(mask & IBV_QP_STATE))
			rma_qp_update(qp);
		spin_unlock(&qp->lock);
	}
	/* a datagram queue pair's QKey, at INIT or later, with a transition or without (section 24) */
	if (qp->ud && (mask & IBV_QP_QKEY))
		ud_set_qkey(qp, attr->qkey);
	if (!(mask & IBV_QP_STATE))
		return 0;
	switch (attr->qp_state) {
	case IBV_QPS_RESET: {
		struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq;

		/* the send queue's lock too, first (the order at the top of this file): a poll of that queue looks at
		 * sq_count and held_count under that lock alone (cq_progress), and qp_reset empties them */
		spin_lock(&scq->lock);
		spin_lock(&qp->lock);
		qp_reset(qp);
		qp_set_state(qp, IBV_QPS_RESET);
		spin_unlock(&qp->lock);
		spin_unlock(&scq->lock);
		return 0;
	}
	case IBV_QPS_INIT:
		if (((mask & IBV_QP_PORT) && attr->port_num != 1) || (qp->ud && (mask & IBV_QP_PKEY_INDEX) && attr->pkey_index))
			return EINVAL;
		spin_lock(&qp->lock);
		if (ibqp->state != IBV_QPS_RESET && ibqp->state != IBV_QPS_INIT)
			rc = EINVAL;
		else
			qp_set_state(qp, IBV_QPS_INIT);
		spin_unlock(&qp->lock);
		return rc;
	case IBV_QPS_RTR: {
		struct rdmany_chan *chan = NULL;
		if (qp->ud) {
			/* no peer: a datagram queue pair receives from here on */
			spin_lock(&qp->lock);
			if (ibqp->state != IBV_QPS_INIT && ibqp->state != IBV_QPS_RTR)
				rc = EINVAL;
			else
				qp_set_state(qp, IBV_QPS_RTR);
			spin_unlock(&qp->lock);
			return rc;
		}
		/* without the lock (binding may wait): nothing but the application changes the state of a queue pair
		 * that has no channel yet */
		if (__atomic_load_n(&ibqp->state, __ATOMIC_RELAXED) != IBV_QPS_INIT || !(mask & IBV_QP_AV) ||
		    !(mask & IBV_QP_DEST_QPN))
			return EINVAL;
		int port = peer_port_of(&attr->ah_attr);
		int self = ah_names_self(qp->dev, &attr->ah_attr);
		struct rdmany_node *node = qp->dev->node;
		if (self) {
			/* its destination is its own device: the loop node, toward its own port (section 29) */
			if ((rc = loop_check(qp, &attr->ah_attr, attr->dest_qp_num)) || (rc = loop_open(qp->dev)))
				return rc;
			node = qp->dev->loop;
			port = (int)qp->dev->info.port;
		}
		if (port < 0)
			return EINVAL;
		/* Here the queue pair learns its peer: bind it to that peer's window. */
		/* attached to a shared receive queue: a channel of unbound credits, as deep as one queue pair may hold */
		rc = rdmany_chan_open_flags(node, (uint32_t)port, ibqp->qp_num, attr->dest_qp_num,
					 qp->srq ? srq_ceiling() : qp->cap.max_recv_wr,
					 (ibqp->qp_type == IBV_QPT_RC ? RDMANY_CHAN_ACKED : 0) | (qp->srq ? RDMANY_CHAN_SHARED : 0), &chan);
		if (rc)
			return -rc;
		spin_lock(&qp->lock);
		qp->chan = chan;
		qp->came_up = 0;
		qp->wait_since_ns = 0;
		qp->loop = self;
		qp->dest_qpn = attr->dest_qp_num;
		/* its entry for one-sided operations, before anything of it is used: a queue pair that cannot have one is
		 * refused here, never left to fail its peer's requests later */
		rc = rma_qp_set(qp, IBV_QPS_RTR);
		if (rc) {
			qp->chan = NULL;
			qp->loop = 0;
			spin_unlock(&qp->lock);
			fprintf(stderr, "rdmany: queue pair %u: ready-to-receive refused (%s): %s\n", ibqp->qp_num, strerror(rc),
				rc == EEXIST ? "another queue pair of this link has the same low 16 bits of its number, which index "
				"the link's one-sided entries" : "no memory for its one-sided entry");
			rdmany_chan_close(chan);
			return rc;
		}
		for (unsigned i = 0; i < qp->early_count; i++) {
			struct rdmany_verbs_rwr *r = &qp->early[i];
			if (r->dead)            /* its memory was deregistered meanwhile: never placed there, nothing stored */
				rdmany_chan_post_recv_dead(chan, r->iov, r->niov, r->wr_id);
			else
				rdmany_chan_post_recv(chan, r->iov, r->niov, r->wr_id, r->region, r->region_len, r->keys);
		}
		qp->early_count = 0;
		if (qp->srq)
			srq_offer(qp);          /* its first credits, as a queue pair's own receives get theirs here */
		qp_set_state(qp, IBV_QPS_RTR);
		unsettled_add(qp);              /* the link's helper settles it until it is up (g_unsettled) */
		spin_unlock(&qp->lock);
		return 0;
	}
	case IBV_QPS_RTS:
		/* under the lock: a poll on another thread (the glue's helper too) may be failing the queue pair now,
		 * and ready-to-send written over the error state would hide that failure */
		spin_lock(&qp->lock);
		if (ibqp->state != IBV_QPS_RTR && ibqp->state != IBV_QPS_RTS)
			rc = EINVAL;
		else {
			/* a reliable queue pair's retry count, honoured by a link that sends again (stage R2:
			 * rc_retries_over); 0, or not given, stands for 7, what nearly every program asks */
			if (mask & IBV_QP_RETRY_CNT)
				qp->retry_cnt = attr->retry_cnt ? (attr->retry_cnt > 7 ? 7 : attr->retry_cnt) : 7;
			qp_set_state(qp, IBV_QPS_RTS);
		}
		if (!rc)
			rma_qp_update(qp);
		spin_unlock(&qp->lock);
		return rc;
	case IBV_QPS_ERR: {
		int was;

		spin_lock(&qp->lock);
		was = qp->dead;
		qp->dead = 1;
		/* the application's own transition: what it posts from here is flushed, as verbs says, with no word
		 * of a glue's policy, whatever failed the queue pair before (peer_left_send); and what was under way
		 * then, sent and not yet answered or taken, is flushed too (held_progress) */
		qp->peer_left = 0;
		qp->app_err = 1;
		qp_set_state(qp, IBV_QPS_ERR);  /* its peer's requests are refused from now on (its back-end entry too) */
		/* under the lock: once it is released no receive of a shared queue is taken for it, and that is when
		 * IBV_EVENT_QP_LAST_WQE_REACHED may be said (a consumer destroys the queue pair on it) */
		if (!was)
			qp_entered_error(qp, QP_ERR_APP);
		spin_unlock(&qp->lock);
		return 0;
	}
	default:
		return EINVAL;
	}
}

/* Bench tools only (see rdmany_chan_debug_area). */
int rdmany_debug_qp_area(struct ibv_qp *ibqp, void **area, size_t *area_len, uint64_t *bus);
int rdmany_debug_qp_area(struct ibv_qp *ibqp, void **area, size_t *area_len, uint64_t *bus)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_area(qp->chan, area, area_len, bus) : -EAGAIN;
}

/* ---- data path --------------------------------------------------------------------------- */

/* RDMANY_PROF=1: time spent inside the three data-path calls, printed at exit. Every application thread that posts
 * or polls adds to the same sums, and any of them may be the first to ask whether the profile is on: the switch is
 * read once (pthread_once, which also registers the report once) and the sums are added atomically. */
static struct {
	_Atomic int on;           /* -1 unknown */
	_Atomic uint64_t send_n, send_t, recv_n, recv_t;
	_Atomic uint64_t poll_empty_n, poll_empty_t, poll_hit_n, poll_hit_t, poll_wc;
} g_vprof = { .on = -1 };
static pthread_once_t g_vprof_once = PTHREAD_ONCE_INIT;

#define VPROF_ADD(field, v) atomic_fetch_add_explicit(&g_vprof.field, (v), memory_order_relaxed)

static double vprof_avg(_Atomic uint64_t *sum, uint64_t n, double ns_per_tick)
{
	return n ? (double)atomic_load_explicit(sum, memory_order_relaxed) * ns_per_tick / (double)n : 0.0;
}

static pid_t g_vprof_pid;       /* the process that asked for the profile: a child made by fork prints nothing */

/* At exit (atexit): in the process that asked for it only, and standard error only if its lock is free now (another
 * thread may hold it in a write that waits): a handler at exit never blocks. */
static void vprof_report(void)
{
	if (getpid() != g_vprof_pid || ftrylockfile(stderr))
		return;
	double t = rdmany_prof_ns_per_tick();
	uint64_t send_n = atomic_load_explicit(&g_vprof.send_n, memory_order_relaxed);
	uint64_t recv_n = atomic_load_explicit(&g_vprof.recv_n, memory_order_relaxed);
	uint64_t empty_n = atomic_load_explicit(&g_vprof.poll_empty_n, memory_order_relaxed);
	uint64_t hit_n = atomic_load_explicit(&g_vprof.poll_hit_n, memory_order_relaxed);

	fprintf(stderr, "rdmany-prof verbs: post_send n=%llu ns=%.0f | post_recv n=%llu ns=%.0f | poll_cq empty n=%llu ns=%.0f, "
		"with completions n=%llu ns=%.0f (completions %llu)\n",
		(unsigned long long)send_n, vprof_avg(&g_vprof.send_t, send_n, t),
		(unsigned long long)recv_n, vprof_avg(&g_vprof.recv_t, recv_n, t),
		(unsigned long long)empty_n, vprof_avg(&g_vprof.poll_empty_t, empty_n, t),
		(unsigned long long)hit_n, vprof_avg(&g_vprof.poll_hit_t, hit_n, t),
		(unsigned long long)atomic_load_explicit(&g_vprof.poll_wc, memory_order_relaxed));
	funlockfile(stderr);
}

static void vprof_init(void)
{
	const char *v = getenv("RDMANY_PROF");
	int on = v && atoi(v) != 0;

	if (on) {
		g_vprof_pid = getpid();
		atexit(vprof_report);
	}
	atomic_store_explicit(&g_vprof.on, on, memory_order_relaxed);
}

static inline int vprof_on(void)
{
	int on = atomic_load_explicit(&g_vprof.on, memory_order_relaxed);

	if (__builtin_expect(on < 0, 0)) {
		pthread_once(&g_vprof_once, vprof_init);
		on = atomic_load_explicit(&g_vprof.on, memory_order_relaxed);
	}
	return on;
}

/* Bench tools only (see rdmany_chan_debug_window). */
int rdmany_debug_qp_window(struct ibv_qp *ibqp, void **wc_base, size_t *wc_len, size_t *peer_area_len);
int rdmany_debug_qp_window(struct ibv_qp *ibqp, void **wc_base, size_t *wc_len, size_t *peer_area_len)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_window(qp->chan, wc_base, wc_len, peer_area_len) : -EAGAIN;
}

#ifdef RDMANY_TESTING
/* Tests only, in the suite's own copy of the library (RDMANY_TESTING; see rdmany_chan_debug_store): a peer that writes
 * where its credits do not say. */
int rdmany_debug_qp_store(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n);
int rdmany_debug_qp_store(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_store(qp->chan, off, src, n) : -EAGAIN;
}

/* Tests only: the same into this end's header page in the peer's memory (rdmany_chan_debug_store_header). */
int rdmany_debug_qp_store_header(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n);
int rdmany_debug_qp_store_header(struct ibv_qp *ibqp, uint64_t off, const void *src, size_t n)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	return qp->chan ? rdmany_chan_debug_store_header(qp->chan, off, src, n) : -EAGAIN;
}
#endif

static void swr_done(struct rdmany_verbs_swr *w)
{
	free(w->copy);
	w->copy = NULL;
	if (w->ah) {
		ah_put(w->ah);
		w->ah = NULL;
	}
}

/* Stage R2 of a cable link (backend_link.c): a reliable queue pair's message not taken yet, and since it was sent
 * some unit that carried messages of this queue pair was reported lost more times in a row than its retry count
 * allows (the message's own, or an earlier one's still not acknowledged). A unit of another queue pair's that the
 * message waits behind does not count: that queue pair fails, this one waits (rdmany_chan_link_over). 1: so
 * (rc_retries_failed follows). */
static int rc_retries_over(struct rdmany_verbs_qp *qp, const struct rdmany_verbs_held *h)
{
	if (!qp->dev->node)
		return 0;
	return rdmany_chan_link_over(qp->chan, qp->retry_cnt) != h->over;
}

/* rc_retries_over said so: the queue pair fails, "retry exceeded", whatever the link does next for the others (it
 * goes on up to RDMANY_LINK_R2_RETRIES), with a line. Then a glue's policy is told, once per queue pair
 * (rdmany_qp_failed_hook; it may end the process there), as for a reliable message a peer that closed in order never
 * took (peer_left_send): the link is not lost, so the word of a lost link (rdmany_link_lost_hook) never comes, and a
 * program that ignores completion statuses would go on without the message, where under stage R1 the same frames
 * would have given the link up and stopped it under the provider's default. Both locks held. */
static void rc_retries_failed(struct rdmany_verbs_qp *qp, const struct rdmany_verbs_held *h)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
	char why[200];

	fprintf(stderr, "rdmany: queue pair %u: frames of its messages (its message %llu, or an earlier one not yet acknowledged) "
		"were reported lost more than %u times in a row (its retry count): the queue pair fails (retry exceeded)\n",
		qp->ibv.qp_num, (unsigned long long)h->ack, qp->retry_cnt);
	qp->dead = 1;
	qp_set_state(qp, IBV_QPS_ERR);
	qp_fail_cause(qp, RDMANY_VERBS_QP_FAILED);     /* not through qp_entered_error: no event here, as before */
	if (qp->told)
		return;
	qp->told = 1;
	if (hook) {
		snprintf(why, sizeof(why), "a message it sent was not taken: the link reported frames of its messages lost more "
			 "than %u times in a row (its retry count), while the link went on", qp->retry_cnt);
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, why);
	}
}

/* Completions kept back go to the queue, in order, each once its frames have left this host and, on a
 * reliable queue pair, once the peer has taken the message. If the channel dies first, a message that was
 * sent and never acknowledged completes as a reliable queue pair's lost message does. Both locks held. */
static void peer_left_send(struct rdmany_verbs_qp *qp);
static void rma_refused(struct rdmany_verbs_qp *qp, int code);

/* Request numbers are 64 bits and never wrap: "at or after" is a plain comparison. (A 32-bit serial comparison took
 * a read as done once 2^31 requests had passed since the last read completed, and a number wrapped to 0 as "not
 * one-sided": the third protection review's N6.) */
static int serial_ge(uint64_t a, uint64_t b)
{
	return a >= b;
}

/* The completion status of a refusal the peer answered with (wire.h, TB_RNAK_*), or of a read whose destination
 * went away here. */
static enum ibv_wc_status nak_status(int code)
{
	switch (code) {
	case 1: return IBV_WC_REM_INV_REQ_ERR;          /* TB_RNAK_INV_REQ */
	case 2: return IBV_WC_REM_ACCESS_ERR;           /* TB_RNAK_ACCESS */
	case 3: return IBV_WC_REM_OP_ERR;               /* TB_RNAK_OP */
	case 4: return IBV_WC_RETRY_EXC_ERR;            /* TB_RNAK_QP_ERR: what InfiniBand gives after its time-out */
	default: return IBV_WC_LOC_PROT_ERR;            /* the back end's TB_RNAK_LOCAL */
	}
}

/* RDMANY_TEST_HELD_TAKEN_FAILS=1 (the suite's builds only): a held send the peer took, found after its channel went,
 * fails its queue pair as before (pingpong-end-reliable-event must fail with it). 0 elsewhere. */
static int test_held_taken_fails(void)
{
#ifdef RDMANY_TESTING
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_HELD_TAKEN_FAILS") &&
				      atoi(getenv("RDMANY_TEST_HELD_TAKEN_FAILS")), memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
#else
	return 0;
#endif
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_RMA_END_WAITS=1 (the suite's builds only): a one-sided request whose entry's session ended waits for a
 * look of its channel, as before (rma-wait-sendcq-*-waits-is-caught must fail with it). */
static int test_rma_end_waits(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_RMA_END_WAITS") && atoi(getenv("RDMANY_TEST_RMA_END_WAITS")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}

/* RDMANY_TEST_CAUSE_FROM_CHAN=1 (the suite's builds only): a queue pair failed by held_progress takes its peer's
 * orderly departure from its channel alone, as before Round 32's M1 (closed-next-cause-from-chan-is-caught). */
static int test_cause_from_chan(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_CAUSE_FROM_CHAN") && atoi(getenv("RDMANY_TEST_CAUSE_FROM_CHAN")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#endif

static void held_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq)
{
	struct rdmany_node *node = qp_node(qp);
	struct rdmany_rma_state rs;
	int have_rs = 0;

	while (qp->held_count) {
		struct rdmany_verbs_held *h = &qp->held[qp->held_head];
		int rc = h->mark && node ? rdmany_node_tx_done(node, h->mark) : 1;
		enum ibv_wc_status st = rc > 0 ? IBV_WC_SUCCESS : IBV_WC_WR_FLUSH_ERR;

		if (!rc)
			return;
		if (rc > 0 && h->onesided) {
			/* a one-sided request: what the peer answered */
			if (!have_rs) {
				if (qp->chan)
					rdmany_chan_rma_state(qp->chan, &rs);
				else
					memset(&rs, 0, sizeof(rs));
				have_rs = 1;
			}
			if (rs.nak && serial_ge(h->rseq, rs.nak_rseq)) {
				/* refused (every request before it was applied), or after the refused one */
				st = h->rseq == rs.nak_rseq ? nak_status(rs.nak) : IBV_WC_WR_FLUSH_ERR;
				if (!qp->dead)
					rma_refused(qp, rs.nak);
			} else if (rs.nak && h->wait == RDMANY_VERBS_W_DATA && !serial_ge(rs.done, h->rseq)) {
				/* a read or an atomic before the refused request whose data is not all here: its peer answers in
				 * order (backend_link.c, tb_rma_answers), so its data never comes now (one that comes is not stored:
				 * tb_rma_data). Never a success without its data (N1): flushed, as with its queue pair's failure */
				st = IBV_WC_WR_FLUSH_ERR;
				if (!qp->dead)
					rma_refused(qp, rs.nak);
			} else if (!rs.nak && ((h->wait == RDMANY_VERBS_W_ACK && !serial_ge(rs.acked, h->rseq) && !serial_ge(rs.done, h->rseq)) ||
					       (h->wait == RDMANY_VERBS_W_DATA && !serial_ge(rs.done, h->rseq)))) {
				/* (a later read's data also says that the peer applied every request before it) */
				uint64_t taken;
				/* Its entry's peer session ended (TB_RNAK_QP_ERR, 4: backend_link.c, tb_rma_session_end, at a hello
				 * of a new process, the peer's goodbye, the peer taken for lost, the link given up): the answer can
				 * never be accepted (tb_rma_rsp_begin), so it fails now, at a poll of either queue. Before, it
				 * waited for a look of its channel, which a poll of the send queue alone never makes: a read, an
				 * atomic or a signalled write waited without bound at a program that polls its send queue only */
				int ended = rs.refused == 4;
#ifdef RDMANY_TESTING
				if (test_rma_end_waits())
					ended = 0;      /* (tests only: the wait as before; rma-wait-sendcq-*-waits-is-caught) */
#endif
				if (!qp->dead && qp->chan && !ended && rdmany_chan_taken(qp->chan, &taken) != -EPIPE)
					return;         /* (a reliable queue pair's: its channel acknowledges) */
				/* sent and never answered: lost, as a reliable queue pair's message is; flushed when its
				 * application moved the queue pair to the error state meanwhile (verbs' word for what was
				 * outstanding then). Failed by an ended session, before its channel was looked at: a peer whose
				 * header reads closed left in order (its cause, no fatal event, the policy told that it left),
				 * whichever queue the program polls first (Round 32, M1) */
				qp_chan_failed_as(qp, ended);
				peer_left_send(qp);
				st = qp->app_err ? IBV_WC_WR_FLUSH_ERR : IBV_WC_RETRY_EXC_ERR;
			}
		}
		if (h->silent && st != IBV_WC_SUCCESS && !cq_room(scq))
			return;                 /* its error needs room it never reserved */
		if (rc > 0 && st == IBV_WC_SUCCESS && h->ack) {
			uint64_t taken = 0;
			int t = qp->chan ? rdmany_chan_taken(qp->chan, &taken) : -EPIPE;

			if (t == -EPIPE || qp->dead) {
				/* the channel is gone: what the peer said it took before stands. A message sent and
				 * not taken is lost, as on a reliable queue pair: the queue pair fails, and if its peer
				 * closed in order a glue's policy is told first (peer_left_send). One it took completes
				 * with success and fails nothing: a peer that took this end's last message and then left
				 * in order leaves the queue pair and its posted receives to the quiet rule
				 * (recv_progress), as InfiniBand leaves a queue pair alone when its peer's is destroyed,
				 * its last send acknowledged. Failing it here flushed those receives at the next
				 * progress: the stock rc ping-pong with completion events, whose helper pass completed
				 * the send before the program's poll of two found it with a flushed receive, ended 1 */
				if (taken < h->ack || test_held_taken_fails()) {
					qp_chan_failed(qp);
					if (taken < h->ack) {
						peer_left_send(qp);
						st = qp->app_err ? IBV_WC_WR_FLUSH_ERR : IBV_WC_RETRY_EXC_ERR;
					}
				}
			} else if (!t && taken < h->ack && rc_retries_over(qp, h)) {
				rc_retries_failed(qp, h);
				st = IBV_WC_RETRY_EXC_ERR;
			} else if (t || taken < h->ack) {
				return;
			}
		}
		if (!h->silent)
			atomic_fetch_sub(&scq->held, 1);        /* its room was reserved */
		if (!h->silent || st != IBV_WC_SUCCESS)
			cq_push(scq, qp, h->wr_id, st, (enum ibv_wc_opcode)h->opcode, st == IBV_WC_SUCCESS ? h->byte_len : 0);
		if (h->read && qp->reads_out)
			qp->reads_out--;
		qp->held_head = (qp->held_head + 1) % qp->held_cap;
		qp->held_count--;
	}
	if (qp->last_mark && (!node || rdmany_node_tx_done(node, qp->last_mark)))
		qp->last_mark = 0;
}

/* A send was made. Its completion is due at once, unless frames that point into the caller's memory
 * (this request's, or an earlier one's of the queue pair) are still on this host: the caller may change
 * a buffer once it has the completion of its send, so the completion waits for them (and every later
 * completion of the queue pair behind it, in order). On a reliable queue pair it also waits until the peer
 * has taken the message: a send's success means the peer has it. Both locks held. */
static void complete_or_hold(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_held h)
{
	if (qp->held_count || qp->last_mark)
		held_progress(qp, scq);
	if (!qp->held_count && !qp->last_mark && !h.ack && !h.onesided) {
		if (!h.silent)
			cq_push(scq, qp, h.wr_id, IBV_WC_SUCCESS, (enum ibv_wc_opcode)h.opcode, h.byte_len);
		return;
	}
	h.mark = qp->last_mark;
	if (h.ack && qp->chan)          /* (stage R2: the count of its units' losses when the message was sent, rc_retries_over) */
		h.over = rdmany_chan_link_over(qp->chan, qp->retry_cnt);
	qp->held[(qp->held_head + qp->held_count++) % qp->held_cap] = h;
	if (!h.silent)
		atomic_fetch_add(&scq->held, 1);
}

static void send_complete(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, uint64_t wr_id)
{
	uint64_t ack = qp->ibv.qp_type == IBV_QPT_RC ? rdmany_chan_sent(qp->chan) : 0;

	complete_or_hold(qp, scq, (struct rdmany_verbs_held){ .wr_id = wr_id, .ack = ack, .opcode = IBV_WC_SEND });
}

unsigned int rdmany_peer_wait_default_ms;

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* How long sends may wait for a peer that was never heard, in ns; 0: for ever. */
static uint64_t peer_wait_ns(void)
{
	static _Atomic uint64_t cached = UINT64_MAX;
	uint64_t v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v == UINT64_MAX) {
		const char *e = getenv("RDMANY_PEER_WAIT_MS");
		v = (e && *e ? strtoull(e, NULL, 0) : rdmany_peer_wait_default_ms) * 1000000ull;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

void (*rdmany_qp_failed_hook)(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why);

/* A send must wait, or a receive is waited on (recv_never_came). If the peer was never heard (the channel never came
 * up), that has a bound: 1 when the bound has passed and the queue pair has failed, with a message. A glue's policy is
 * then told (rdmany_qp_failed_hook; it may end the process there). Both locks held. */
static int peer_never_came(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *);
	uint64_t limit = peer_wait_ns(), now;
	int ready = 0;

	if (!limit || (ready = rdmany_chan_ready(qp->chan)) != 0) {
		qp->wait_since_ns = 0;
		if (ready == 1)
			qp->came_up = 1;
		return 0;
	}
	now = mono_ns();
	if (!qp->wait_since_ns) {
		qp->wait_since_ns = now;
		return 0;
	}
	if (now - qp->wait_since_ns < limit)
		return 0;
	/* a peer whose slot is there but does not answer this binding (transport.c, RDMANY_CH_ECHO_GEN) is said as such:
	 * the peer is there, and has not taken this binding (one end reset and bound again, the other's queue pair
	 * left as it was, is the usual cause) */
	const char *stale = rdmany_chan_waiting(qp->chan);
	if (stale)
		fprintf(stderr, "rdmany: queue pair %u: its peer (queue pair %u) did not take this binding in %llu ms: %s; "
			"the queue pair fails, and its requests with it (RDMANY_PEER_WAIT_MS sets this wait; 0: for ever)\n",
			qp->ibv.qp_num, qp->dest_qpn, (unsigned long long)(limit / 1000000ull), stale);
	else
		fprintf(stderr, "rdmany: queue pair %u: nothing was heard from its peer (queue pair %u) in %llu ms: the "
			"queue pair fails, and its requests with it. Is the other end's queue pair ready? (RDMANY_PEER_WAIT_MS "
			"sets this wait; 0: for ever)\n", qp->ibv.qp_num, qp->dest_qpn, (unsigned long long)(limit / 1000000ull));
	qp->dead = 1;
	qp_set_state(qp, IBV_QPS_ERR);
	qp_entered_error(qp, QP_ERR_ENGINE);
	/* once per queue pair: a dead one is not asked again (try_send) */
	hook = rdmany_qp_failed_hook;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, limit / 1000000ull > UINT32_MAX ? UINT32_MAX : (unsigned int)(limit / 1000000ull),
		     stale ? stale : "nothing was heard from its peer");
	return 1;
}

/*
 * A send of the queue pair fails, or is flushed, or is lost, and the queue pair failed because its peer closed in
 * order (its queue pair destroyed, or its process ended with its goodbye): the send was posted after that, or was
 * waiting for the peer's receives when it left, or (a reliable queue pair) had been sent and was never taken
 * (held_progress: "retry exceeded"). A glue's policy is told, once per queue pair (rdmany_qp_failed_hook; it may end
 * the process there): an application that goes on with a send its peer never took computes on without it. The
 * engine says nothing itself, as before. Not for a queue pair the application moved to the error state (peer_left
 * is cleared there), nor for one whose peer left while nothing of it was to be taken: its receives are flushed, or
 * kept under the quiet rule, without a word, so that a server outlives a client that leaves. Both locks held.
 */
static void peer_left_send(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	if (!qp->peer_left || qp->told)
		return;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, "its peer closed in order (its queue pair destroyed, or its process "
		     "ended) before it took a send of this queue pair");
}

/*
 * The queue pair's channel died because its peer runs another release of the library: the two would misread each
 * other's receive areas (transport.c, peer_header_ours, which has said so in a line naming both versions or both
 * layouts). A glue's policy is told, once per queue pair, with the transport's words (rdmany_qp_failed_hook; under the
 * provider's default the process stops there): a configuration error is never a silent flush. Its lock held.
 */
static void peer_refused_tell(struct rdmany_verbs_qp *qp)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
	const char *why = qp->chan ? rdmany_chan_refused(qp->chan) : NULL;

	if (!why || qp->told)
		return;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, why);
}

/* The completion opcode of a work request's opcode. */
static enum ibv_wc_opcode wc_opcode(int opcode)
{
	switch (opcode) {
	case IBV_WR_RDMA_WRITE:
	case IBV_WR_RDMA_WRITE_WITH_IMM: return IBV_WC_RDMA_WRITE;
	case IBV_WR_RDMA_READ: return IBV_WC_RDMA_READ;
	case IBV_WR_ATOMIC_FETCH_AND_ADD: return IBV_WC_FETCH_ADD;
	case IBV_WR_ATOMIC_CMP_AND_SWP: return IBV_WC_COMP_SWAP;
	default: return IBV_WC_SEND;
	}
}

/* The peer refused a one-sided request of this queue pair (its NAK), or a read's destination went away here: the
 * queue pair fails, and a glue's policy is told once. Both locks held. */
static void rma_refused(struct rdmany_verbs_qp *qp, int code)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	qp->dead = 1;
	qp->peer_left = 0;
	qp_set_state(qp, IBV_QPS_ERR);
	qp_fail_cause(qp, RDMANY_VERBS_QP_FAILED);
	if (qp->told)
		return;
	qp->told = 1;
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, code == 2 ? "its peer refused a one-sided request of this queue pair (remote "
		     "access error: a key, an address, a length or an access its peer does not grant)"
		     : code == 1 ? "its peer refused a one-sided request of this queue pair (invalid request)"
		     : code == 4 ? "its peer's queue pair is in the error state and refused a one-sided request of this one"
		     : code == 3 ? "its peer refused a one-sided request of this queue pair (remote operational error)"
		     : "a read's destination region was deregistered before its data came");
}

/* A message larger than the receive it took, on a reliable queue pair: both ends fail, as InfiniBand's do (the
 * sender's request completes as a remote invalid request, the receiver's receive with a local length error, and
 * each queue pair goes to the error state); a glue's policy is told at each end. An unreliable queue pair goes on.
 * Both locks held (the sender), or the queue pair's (the receiver). */
static void len_error_fails(struct rdmany_verbs_qp *qp, int sender)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	if (qp->ibv.qp_type != IBV_QPT_RC)
		return;
	qp->dead = 1;
	qp->peer_left = 0;
	if (!sender)
		qp->no_drain = 1;       /* the receiver: nothing after the message that did not fit is taken */
	qp_set_state(qp, IBV_QPS_ERR);
	qp_fail_cause(qp, RDMANY_VERBS_QP_FAILED);
	if (qp->told)
		return;
	qp->told = 1;
	if (sender && qp_node(qp))
		rdmany_node_commit(qp_node(qp));           /* the receiver learns it too before a policy may stop this process */
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, sender ? "its peer's receive was smaller than a message of this queue "
		     "pair (remote invalid request)" : "a message of its peer was larger than the receive posted for it (local "
		     "length error)");
}

/* The peer's library does not take one-sided operations (no TB_F_RMA in its hello): the request completes as a remote
 * invalid request, the queue pair fails, a line says why, and a glue's policy is told. Both locks held. */
static void rma_peer_without(struct rdmany_verbs_qp *qp, int atomic)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	qp->dead = 1;
	qp->peer_left = 0;
	qp_set_state(qp, IBV_QPS_ERR);
	qp_fail_cause(qp, RDMANY_VERBS_QP_FAILED);
	if (qp->told)
		return;
	qp->told = 1;
	if (atomic) {
		fprintf(stderr, "rdmany: queue pair %u: its peer's library (queue pair %u) does not take atomics (its hello has "
			"no TB_F_ATOMIC, or no TB_F_RMA): the request fails as a remote invalid request, and the queue pair with "
			"it\n", qp->ibv.qp_num, qp->dest_qpn);
		if (hook)
			hook(qp->ibv.qp_num, qp->dest_qpn, 0, "its peer's library does not take atomics (fetch-and-add, "
			     "compare-and-swap: no TB_F_ATOMIC in its hello)");
		return;
	}
	fprintf(stderr, "rdmany: queue pair %u: its peer's library (queue pair %u) does not take one-sided operations (its "
		"hello has no TB_F_RMA): the request fails as a remote invalid request, and the queue pair with it\n",
		qp->ibv.qp_num, qp->dest_qpn);
	if (hook)
		hook(qp->ibv.qp_num, qp->dest_qpn, 0, "its peer's library does not take one-sided operations (RDMA write, read, "
		     "immediate data: no TB_F_RMA in its hello)");
}

/* A read's or an atomic's destinations as it goes to the back end, the device's lock held: each still lies in the
 * region its key named at the post, which still allows local writes. Its key resolves only to that very
 * registration (a region registered again at the index has another tag). */
static int sges_still(struct rdmany_verbs_dev *d, const struct rdmany_verbs_swr *w)
{
	for (int i = 0; i < w->niov; i++) {
		struct ibv_mr *mr = mr_of_key(d, w->lkey[i]);
		uintptr_t a = (uintptr_t)w->iov[i].base;
		if (!mr || !(((struct rdmany_verbs_mr *)mr)->access & IBV_ACCESS_LOCAL_WRITE) || w->iov[i].len > mr->length ||
		    a < (uintptr_t)mr->addr || a - (uintptr_t)mr->addr > mr->length - w->iov[i].len)
			return 0;
	}
	return 1;
}

/* One attempt at a one-sided request, or a message with an immediate. As try_send. */
#ifdef RDMANY_TESTING
/* RDMANY_TEST_RMA_POST_SILENT=1 (the suite's builds only): no line for a one-sided request refused at its post, as
 * before (rma-after-end-read-silent-is-caught). */
static int test_rma_post_silent(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_RMA_POST_SILENT") && atoi(getenv("RDMANY_TEST_RMA_POST_SILENT")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#endif

/* A one-sided request refused at its post (-EPIPE): the peer session its queue pair was bound in has ended. The queue
 * pair fails (an orderly departure read from the peer's header too, as held_progress does: Round 32, M1), and once
 * per queue pair a line says why: a program that ignores flush errors, as stock rping does, showed nothing at all
 * (rping -s -P's second client, 2026-12-02). Its lock held. */
static void rma_post_refused(struct rdmany_verbs_qp *qp, enum ibv_wr_opcode op)
{
	qp_chan_failed_as(qp, 1);
	peer_left_send(qp);
	if (qp->rma_post_said)
		return;
	qp->rma_post_said = 1;
#ifdef RDMANY_TESTING
	if (test_rma_post_silent())
		return;
#endif
	fprintf(stderr, "rdmany: queue pair %u, toward queue pair %u: a one-sided %s refused at its post: %s; it completes "
		"with a flush error, and the queue pair is in the error state\n", qp->ibv.qp_num, qp->dest_qpn,
		op == IBV_WR_RDMA_READ ? "read" : op == IBV_WR_ATOMIC_FETCH_AND_ADD || op == IBV_WR_ATOMIC_CMP_AND_SWP ?
		"atomic" : "write", qp->peer_left ? "its peer closed in order (its queue pair destroyed, or its process ended)" :
		"the peer session it was bound in has ended (its peer's process replaced or killed, or the link given up)");
}

static int try_rma(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w, int signaled)
{
	int atomic = w->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD || w->opcode == IBV_WR_ATOMIC_CMP_AND_SWP;
	int rc_qp = qp->ibv.qp_type == IBV_QPT_RC, read = w->opcode == IBV_WR_RDMA_READ || atomic;
	int imm = w->opcode == IBV_WR_RDMA_WRITE_WITH_IMM;
	enum ibv_wc_opcode wop = wc_opcode(w->opcode);
	int rc;

	/* a fence waits for the queue pair's earlier reads and atomics, a read or an atomic for room among them */
	if (((w->flags & IBV_SEND_FENCE) || read) && qp->reads_out && qp->held_count)
		held_progress(qp, scq);
	if (((w->flags & IBV_SEND_FENCE) && qp->reads_out) || (read && qp->reads_out >= (qp->max_rd ? qp->max_rd : 1)))
		return 0;
	/* room to keep its completion until the peer answers */
	if ((rc_qp || signaled) && qp->held_count == qp->held_cap) {
		held_progress(qp, scq);
		if (qp->held_count == qp->held_cap)
			return 0;
	}
	int ackreq = rc_qp && (signaled || w->last || !w->total || qp->unacked + 1 >= RDMANY_VERBS_ACK_EVERY);
	struct rdmany_rma_req r = { .iov = w->iov, .niov = w->niov, .lkeys = read ? w->lkey : NULL, .raddr = w->raddr,
				 .rkey = w->rkey, .total = w->total,
				 .rseq = qp->next_rseq, .flags = ackreq ? RDMANY_RMA_ACKREQ : 0,
				 .compare_add = w->compare_add, .swap = w->swap };
	if (read) {
		/* Its destinations may have been deregistered while it waited in the send queue (or by another thread since
		 * the post's own check): checked again under the device's lock, which is held until the back end has its
		 * entry. ibv_dereg_mr takes it to remove the region and to mark that entry lost (rdmany_node_rma_forget), so
		 * either the region is gone here and the request fails now, or its entry exists when the region goes and its
		 * data is dropped there (design 5.5; protection review L1). */
		pthread_mutex_lock(&qp->dev->lock);
		if (!sges_still(qp->dev, w)) {
			pthread_mutex_unlock(&qp->dev->lock);
			rma_refused(qp, 0);     /* the queue pair fails; the words of a read's destination gone */
			cq_push(scq, qp, w->wr_id, IBV_WC_LOC_PROT_ERR, wop, 0);
			return 1;
		}
	}
	switch (w->opcode) {
	case IBV_WR_ATOMIC_FETCH_AND_ADD:
	case IBV_WR_ATOMIC_CMP_AND_SWP:
		r.kind = w->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD ? RDMANY_RMA_FADD : RDMANY_RMA_CSWAP;
		rc = rdmany_chan_rma_post(qp->chan, &r);
		break;
	case IBV_WR_RDMA_WRITE:
		r.kind = RDMANY_RMA_WRITE;
		rc = rdmany_chan_rma_post(qp->chan, &r);
		break;
	case IBV_WR_RDMA_READ:
		r.kind = RDMANY_RMA_READ;
		rc = rdmany_chan_rma_post(qp->chan, &r);
		break;
	default:                                /* IBV_WR_RDMA_WRITE_WITH_IMM: the write, then its record with the immediate */
		r.kind = RDMANY_RMA_WRITE;
		rc = rdmany_chan_write_imm(qp->chan, &r, w->imm);
		break;
	}
	if (read)
		pthread_mutex_unlock(&qp->dev->lock);
	if (rc == -EAGAIN) {
		if (!peer_never_came(qp))
			return 0;
		cq_push(scq, qp, w->wr_id, rc_qp ? IBV_WC_RETRY_EXC_ERR : IBV_WC_WR_FLUSH_ERR, wop, 0);
		return 1;
	}
	qp->wait_since_ns = 0;
	if (rc == -EOPNOTSUPP) {
		rma_peer_without(qp, atomic);
		cq_push(scq, qp, w->wr_id, IBV_WC_REM_INV_REQ_ERR, wop, 0);
		return 1;
	}
	if (rc == -EPIPE) {
		rma_post_refused(qp, w->opcode);
		cq_push(scq, qp, w->wr_id, IBV_WC_WR_FLUSH_ERR, wop, 0);
		return 1;
	}
	if (rc) {
		if (rc == -EMSGSIZE)
			len_error_fails(qp, 1);
		cq_push(scq, qp, w->wr_id, rc == -EMSGSIZE ? IBV_WC_REM_INV_REQ_ERR : IBV_WC_GENERAL_ERR, wop, 0);
		return 1;
	}
	/* sent */
	struct rdmany_verbs_held h = { .wr_id = w->wr_id, .rseq = qp->next_rseq, .onesided = 1, .silent = !signaled,
			       .opcode = (uint8_t)wop };
	qp->next_rseq++;
	qp->unacked = ackreq ? 0 : qp->unacked + 1;
	if (imm) {
		/* as a send: on a reliable queue pair the peer takes the message (a refusal of its write is seen too) */
		h.wait = RDMANY_VERBS_W_NAK;
		h.ack = rc_qp ? rdmany_chan_sent(qp->chan) : 0;
		if (signaled || rc_qp)
			complete_or_hold(qp, scq, h);
	} else if (rc_qp) {
		h.wait = read ? RDMANY_VERBS_W_DATA : RDMANY_VERBS_W_ACK;
		h.read = (uint8_t)read;
		h.byte_len = read ? w->total : 0;       /* an atomic's: 8 */
		if (read)
			qp->reads_out++;
		complete_or_hold(qp, scq, h);
	} else if (signaled) {
		h.onesided = 0;                 /* an unreliable write: done once its frames have left */
		complete_or_hold(qp, scq, h);
	}
	return 1;
}

/* One attempt at a send request. 1: finished (completion pushed if due),
 * 0: must wait. Both locks held. */
static int try_send(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w)
{
	int signaled = qp->sq_sig_all || (w->flags & IBV_SEND_SIGNALED);
	int rc;

	if (!cq_room(scq))
		return 0;
	if (qp->dead) {
		peer_left_send(qp);
		cq_push(scq, qp, w->wr_id, IBV_WC_WR_FLUSH_ERR, wc_opcode(w->opcode), 0);
		return 1;
	}
	if (qp->ud)
		return try_send_ud(qp, scq, w);
	if (w->opcode != IBV_WR_SEND && w->opcode != IBV_WR_SEND_WITH_IMM)
		return try_rma(qp, scq, w, signaled);
	if ((w->flags & IBV_SEND_FENCE) && qp->reads_out) {
		/* a fenced send waits until the queue pair's earlier reads and atomics have their data */
		if (qp->held_count)
			held_progress(qp, scq);
		if (qp->reads_out)
			return 0;
	}
	if (signaled && qp->held_count == qp->held_cap) {
		/* room to keep its completion: unsignaled one-sided requests are kept there too (silently), and they
		 * reserve no room in the completion queue */
		held_progress(qp, scq);
		if (qp->held_count == qp->held_cap)
			return 0;
	}
	if (w->region)
		rdmany_node_tx_inplace_begin(qp_node(qp), w->region, w->region_len);
	/* a send with immediate is a send whose record carries the immediate (it asks nothing of the peer's back end) */
	rc = w->opcode == IBV_WR_SEND_WITH_IMM ? rdmany_chan_send_imm(qp->chan, w->iov, w->niov, w->imm) :
	     rdmany_chan_send(qp->chan, w->iov, w->niov);
	if (w->region) {
		uint64_t mark = rdmany_node_tx_inplace_end(qp_node(qp));
		if (mark)
			qp->last_mark = mark;
	}
	if (rc == -EAGAIN) {
		if (!peer_never_came(qp))
			return 0;
		cq_push(scq, qp, w->wr_id, qp->ibv.qp_type == IBV_QPT_RC ? IBV_WC_RETRY_EXC_ERR : IBV_WC_WR_FLUSH_ERR,
			IBV_WC_SEND, 0);
		return 1;
	}
	qp->wait_since_ns = 0;
	if (rc == 0) {
		if (signaled)
			send_complete(qp, scq, w->wr_id);
		return 1;
	}
	if (rc == -EPIPE) {
		qp_chan_failed(qp);
		peer_left_send(qp);
		cq_push(scq, qp, w->wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_SEND, 0);
		return 1;
	}
	if (rc == -EMSGSIZE)
		len_error_fails(qp, 1);
	cq_push(scq, qp, w->wr_id, rc == -EMSGSIZE ? IBV_WC_REM_INV_REQ_ERR : IBV_WC_GENERAL_ERR, IBV_WC_SEND, 0);
	return 1;
}

static void send_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq)
{
	while (qp->sq_count) {
		struct rdmany_verbs_swr *w = &qp->sq[qp->sq_head];
		if (!try_send(qp, scq, w))
			break;
		swr_done(w);
		qp->sq_head = (qp->sq_head + 1) % qp->cap.max_send_wr;
		qp->sq_count--;
	}
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_PASS_OTHER_LINKS=1: a pass works for the other links' pairs only, the crosswise case below made
 * certain: helper-own-link must fail with it */
static int test_pass_other_links(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0) {
		const char *e = getenv("RDMANY_TEST_PASS_OTHER_LINKS");
		atomic_store_explicit(&v, e && *e && atoi(e) ? 1 : 0, memory_order_relaxed);
	}
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#endif

/* Does a link helper's pass leave this pair alone? In a helper's pass (rdmany_pass_link) a pair whose channel is on
 * another link, which has a helper of its own, is that helper's. A send runs until the peer has acknowledged all but
 * a window of the message, and a helper inside another link's send serves its own link no more: it applies nothing
 * that arrives there and acknowledges nothing, and the application, which may be spinning on the pair's queue lock,
 * does not either. Two processes whose helpers did that crosswise, each one's send waiting for acknowledgements from
 * the other's link left unserved, waited for each other until a keep-alive took a peer for lost (ring4-opposite, 18
 * runs in 910 before this rule, 1 in 910 before the settle pass; helper-own-link makes it certain). Outside a pass (an
 * application's poll), and for a pair on a link without a helper, nothing changes. Both of the pair's locks held. */
static int pass_skips_ep(struct rdmany_link_ep *ep)
{
	struct rdmany_link_ep *me = rdmany_pass_link;

	if (!me || !ep)
		return 0;
#ifdef RDMANY_TESTING
	if (test_pass_other_links())
		return ep == me;
#endif
	return ep != me && ep->ops->helped && ep->ops->helped(ep);
}

static int pass_skips(const struct rdmany_verbs_qp *qp)
{
	if (!rdmany_pass_link || !qp->chan || qp->dead)
		return 0;
	return pass_skips_ep(rdmany_chan_ep(qp->chan));
}

/* Tests: the times a link helper's pass worked on a pair of another link that has a helper of its own. None by the
 * rule above; counted where a pass works on a pair, apart from pass_skips's answer, so that the rule broken anywhere
 * shows whether or not a deadlock happens to form (helper-own-link and helper-own-link-glue check that it is 0;
 * RDMANY_TEST_PASS_OTHER_LINKS makes it count). Kept in the suite's build only (RDMANY_TESTING); -1 elsewhere. */
#ifdef RDMANY_TESTING
static _Atomic long g_test_pass_foreign;
#endif
long rdmany_verbs_debug_pass_foreign(void);
long rdmany_verbs_debug_pass_foreign(void)
{
#ifdef RDMANY_TESTING
	return atomic_load_explicit(&g_test_pass_foreign, memory_order_relaxed);
#else
	return -1;
#endif
}

/* A pass works on the pair now (tests: counted when it is another link's, see above). Both of the pair's locks held. */
static inline void pass_note(const struct rdmany_verbs_qp *qp)
{
#ifdef RDMANY_TESTING
	struct rdmany_link_ep *me = rdmany_pass_link, *ep;

	if (!me || !qp->chan || qp->dead)
		return;
	ep = rdmany_chan_ep(qp->chan);
	if (ep != me && ep->ops->helped && ep->ops->helped(ep))
		atomic_fetch_add_explicit(&g_test_pass_foreign, 1, memory_order_relaxed);
#else
	(void)qp;
#endif
}

#ifdef RDMANY_TESTING
/*
 * The tests' detector (RDMANY_TEST_KEEP_FREED=1, the suite's builds only: transport.c, rdmany_test_keep_freed). A walk of
 * the pairs with queued sends or not yet up (queued_progress, unsettled_progress) that reaches a pair destroyed (its
 * destroy over: where the pair would be freed), or a pair whose channel's node was closed, counts it, takes it off
 * the list and reads nothing more of it, where without the switch it would read freed memory; a pair whose destroy is
 * under way is left alone for that pass (its destroy takes it off the list, or, with the protection taken away, a
 * later walk finds it destroyed), and is not counted. A scenario reads the counts (rdmany_verbs_debug_walk_destroyed, _closed)
 * and fails with a line of its own: the must-fail runs that take a protection away fail the same way every time,
 * whatever the allocator does with freed memory, and with the switch alone nothing is counted. The pair's mark is
 * read first, before any of its queues is touched (a destroyed pair's queue is kept too, for a walk that read it just
 * before the destroy ended: ibv_destroy_cq); its channel's node's mark only with the send queue's and the pair's
 * locks held (`locked`: a pair's channel is closed only under those locks, or by its destroy after its unlink, which
 * takes the send queue's lock). 0: go on with the pair; 1: leave it for this pass; 2: take it off the list.
 */
static _Atomic long g_test_walk_destroyed, g_test_walk_closed;

static int test_walk_state(const struct rdmany_verbs_qp *qp, int locked)
{
	int m;

	if (!rdmany_test_keep_freed())
		return 0;
	m = __atomic_load_n(&qp->test_destroyed, __ATOMIC_ACQUIRE);
	if (m == 2) {
		atomic_fetch_add_explicit(&g_test_walk_destroyed, 1, memory_order_relaxed);
		return 2;
	}
	if (m == 1)
		return 1;
	if (locked && qp->chan && rdmany_chan_test_node_closed(qp->chan)) {
		atomic_fetch_add_explicit(&g_test_walk_closed, 1, memory_order_relaxed);
		return 2;
	}
	return 0;
}

long rdmany_verbs_debug_walk_destroyed(void);
long rdmany_verbs_debug_walk_destroyed(void)
{
	return atomic_load_explicit(&g_test_walk_destroyed, memory_order_relaxed);
}

long rdmany_verbs_debug_walk_closed(void);
long rdmany_verbs_debug_walk_closed(void)
{
	return atomic_load_explicit(&g_test_walk_closed, memory_order_relaxed);
}
#endif

/* Every pair with queued sends, whatever queue was polled (g_queued). No queue's or pair's lock held. A walk under way
 * in another thread does it; a pair whose queue or own lock is taken is left to its holder, and in a link helper's
 * pass a pair of another link to that link's helper (pass_skips). What left is committed (a poll is a commit point,
 * cq_progress). */
static void queued_progress(void)
{
	if (!atomic_load_explicit(&g_nqueued, memory_order_relaxed) || !spin_trylock(&g_queued_lock))
		return;
	for (struct rdmany_verbs_qp **pp = &g_queued; *pp;) {
		struct rdmany_verbs_qp *qp = *pp;
		struct rdmany_verbs_cq *scq;
		int empty = 0, t = 0;

#ifdef RDMANY_TESTING
		t = test_walk_state(qp, 0);
		if (t == 2) {
			*pp = qp->next_queued;
			qp->on_queued = 0;
			atomic_fetch_sub_explicit(&g_nqueued, 1, memory_order_relaxed);
			continue;
		}
		if (t == 1) {
			pp = &qp->next_queued;
			continue;
		}
#endif
		scq = (struct rdmany_verbs_cq *)qp->ibv.send_cq;
		if (spin_trylock(&scq->lock)) {
			if (spin_trylock(&qp->lock)) {
				unsigned before = qp->sq_count;

#ifdef RDMANY_TESTING
				t = test_walk_state(qp, 1);
#endif
				if (t == 2) {
					empty = 1;      /* (the tests' detector) off the list, nothing more of it read */
				} else if (t == 0 && !pass_skips(qp)) {
					pass_note(qp);
					/* what the peer wrote since is applied first (its credits, its header's word on the
					 * channel): a pair whose program calls nothing has nobody else to look */
					if (qp->dev->node)
						rdmany_node_commit(qp->dev->node);
					if (qp->held_count)
						held_progress(qp, scq);
					send_progress(qp, scq);
					if (qp->sq_count != before && qp->dev->node)
						rdmany_node_commit(qp->dev->node);
					empty = !qp->sq_count;
				}
				spin_unlock(&qp->lock);
			}
			spin_unlock(&scq->lock);
		}
		if (empty) {
			*pp = qp->next_queued;
			qp->on_queued = 0;
			atomic_fetch_sub_explicit(&g_nqueued, 1, memory_order_relaxed);
		} else {
			pp = &qp->next_queued;
		}
	}
	spin_unlock(&g_queued_lock);
}

unsigned int rdmany_quiet_close_default;

/* What a queue pair does when its peer closes IN ORDER (its queue pair destroyed, or its process ended with
 * its goodbye). 0, this library's own rule: the queue pair fails at once and its receives are flushed. 1, what
 * a network card does: nothing, until the queue pair sends; that send then fails and the receives are flushed.
 * A program written for such cards ends its exchange and leaves; its peer, still reading the last message,
 * must not be told of an error. Sends waiting or not yet acknowledged at that moment fail at once under either
 * rule: they will never arrive. A peer that is LOST (killed, its link gone) is not this case.
 * RDMANY_QUIET_CLOSE sets it.
 *
 * What it protects, exactly: rdma-core's ibv_rc_pingpong and ibv_uc_pingpong keep hundreds of receives posted to
 * the end (rx_depth, 500, reposted only when one is left), poll two completions at a time, and end with status 1 at
 * any completion that is not a success, even one polled with their last good one. The end that finishes second
 * (with completion events, it sleeps until its last completion is raised, about a millisecond later) would poll
 * its receives flushed by the first end's goodbye, and fail. Under the quiet rule they stay posted, unseen; a send
 * of theirs whose word has come (held_done) does not count as under way, since that word and the goodbye may
 * arrive together. The rule keeps them for a bound while they are waited on (quiet_within: the bound of a peer
 * that is not there), so that a program still waiting on a receive its departed peer will never fill (a rank
 * already in its next collective when its peer returned from main) is not left waiting for ever: a glue's policy is
 * told (under the provider's default the process stops) and the receives are flushed. A send posted after the close fails at once (transport.c, chan_closed_at_post) and is the glue's
 * policy's (peer_left_send). */
static int quiet_close(void)
{
	static _Atomic int cached = -1;         /* as peer_wait_ns: any thread may be the first to ask */
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_QUIET_CLOSE");
		v = e && *e ? atoi(e) != 0 : rdmany_quiet_close_default != 0;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* Every send of the queue pair whose completion is held back (held_progress) would complete with success now: its
 * frames have left this host and, on a reliable queue pair, the peer took the message. Such a send is not under way
 * for the quiet rule: the peer's word that it took it may arrive together with its close (a program asleep on its
 * completion channel for that completion, as the stock rc ping-pong is at its end), and its receives must not be
 * flushed before that send completes. On a link with stage R2 (backend_link.c) the word comes only once the unit that
 * carried the message was taken whole, checked and applied at the peer, in order: a message the link is still sending
 * again has no word yet and stays under way, and one whose word came after resends is done (a copy still kept for
 * resending is let pass by the peer). Both locks held. */
static int held_done(struct rdmany_verbs_qp *qp)
{
	struct rdmany_node *node = qp_node(qp);
	uint64_t taken = 0;
	int took = 0;

	struct rdmany_rma_state rs;
	int have_rs = 0;

	for (unsigned i = 0; i < qp->held_count; i++) {
		struct rdmany_verbs_held *h = &qp->held[(qp->held_head + i) % qp->held_cap];

		if (h->mark && node && rdmany_node_tx_done(node, h->mark) <= 0)
			return 0;
		if (h->onesided && h->wait != RDMANY_VERBS_W_NAK) {
			/* a one-sided request is under way until the peer answered it */
			if (!have_rs) {
				if (!qp->chan)
					return 0;
				rdmany_chan_rma_state(qp->chan, &rs);
				have_rs = 1;
			}
			if (!serial_ge(rs.done, h->rseq) && (h->wait == RDMANY_VERBS_W_DATA || !serial_ge(rs.acked, h->rseq)))
				return 0;
		}
		if (h->ack) {
			if (!took) {
				if (!qp->chan)
					return 0;
				rdmany_chan_taken(qp->chan, &taken);  /* on a dead channel too: what the peer said stands */
				took = 1;
			}
			if (taken < h->ack)
				return 0;
		}
	}
	return 1;
}

/* How long the quiet rule keeps the receives of a queue pair whose peer closed in order while they are waited on:
 * counted from the first poll after the close was taken that found receives posted, and while the queue pair is
 * polled again with receives still posted (one polled with none is not waiting; its count starts again), up to the
 * bound of a peer that is not there (peer_wait_ns, RDMANY_PEER_WAIT_MS; 0: for ever, the library's habit). 1 while
 * within it. At its end, a line, then a glue's policy is told (rdmany_qp_failed_hook; it may end the process there:
 * a program that waits on a receive its departed peer will never fill, and ignores a flushed one, would take that
 * receive's buffer for data), and the receives are flushed. A program that leaves its exchange stops polling long
 * before (the ping-pongs, within milliseconds of their last completion). Both locks held. */
static int quiet_within(struct rdmany_verbs_qp *qp)
{
	uint64_t limit = peer_wait_ns(), now, ms;
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *);

	if (!limit)
		return 1;
	now = mono_ns();
	if (!qp->quiet_since_ns || !rdmany_chan_recv_posted(qp->chan)) {
		qp->quiet_since_ns = now;
		return 1;
	}
	if (now - qp->quiet_since_ns < limit)
		return 1;
	ms = (now - qp->quiet_since_ns) / 1000000ull;
	fprintf(stderr, "rdmany: queue pair %u: its peer (queue pair %u) closed in order and its receives were still waited "
		"on %llu ms later: they are flushed (RDMANY_PEER_WAIT_MS sets this wait; 0: for ever)\n", qp->ibv.qp_num,
		qp->dest_qpn, (unsigned long long)ms);
	hook = rdmany_qp_failed_hook;
	if (!qp->told) {
		qp->told = 1;
		if (hook)
			hook(qp->ibv.qp_num, qp->dest_qpn, ms > UINT32_MAX ? UINT32_MAX : (unsigned int)ms,
			     "its peer closed in order (its queue pair destroyed, or its process ended) and its receives, "
			     "still waited on, got nothing");
	}
	return 0;
}

/* Did the back end refuse a request of this queue pair's peer (the queue pair applied nothing more from that moment:
 * backend_link.c, tb_rma_refuse)? Then it is in the error state here too; the back end told a glue's policy. A queue
 * pair whose peer's session ended is not this case: its channel says so. One load when nothing changed. QP lock
 * held. */
static void rma_look(struct rdmany_verbs_qp *qp)
{
	struct rdmany_rma_state rs;
	unsigned ev;

	if (!qp->rma_qp || !qp->chan || qp->dead)
		return;
	ev = rdmany_node_rma_events(qp_node(qp));
	if (ev == qp->rma_seen)
		return;
	qp->rma_seen = ev;
	rdmany_chan_rma_state(qp->chan, &rs);
	if (rs.refused && rs.refused != 4) {    /* TB_RNAK_QP_ERR: a session that ended, or already in error */
		/* the affiliated error of a responder that refused its peer's request (wire.h): TB_RNAK_ACCESS (2),
		 * protection; TB_RNAK_INV_REQ (1), an invalid request; anything else, QP_FATAL */
		rdmany_verbs_qp_affiliated(&qp->ibv, rs.refused == 2 ? IBV_EVENT_QP_ACCESS_ERR :
				   rs.refused == 1 ? IBV_EVENT_QP_REQ_ERR : 0);
		qp->dead = 1;
		qp->peer_left = 0;
		qp->told = 1;
		qp_set_state(qp, IBV_QPS_ERR);
		qp_entered_error(qp, QP_ERR_ENGINE);
	}
}

/* RDMANY_TEST_RECV_UNHEARD_WAITS=1 (the suite's builds only): a receive waited on toward a peer never heard waits for
 * ever, as before recv_never_came (peer-unheard-recv must fail with it). 0 elsewhere. */
static int test_recv_unheard_waits(void)
{
#ifdef RDMANY_TESTING
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_RECV_UNHEARD_WAITS") &&
				      atoi(getenv("RDMANY_TEST_RECV_UNHEARD_WAITS")), memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
#else
	return 0;
#endif
}

/*
 * A receive is waited on (the queue pair polled, or its queue looked at by a glue's pass for a program asleep on its
 * completion channel) and its peer was never heard: the bound of a peer that never came, as for a send that waits
 * (peer_never_came, RDMANY_PEER_WAIT_MS), counted from the first such look; at its end the queue pair fails, its
 * receives are flushed and a glue's policy is told (the provider's: the process stops, or, under
 * RDMANY_ON_LINK_LOSS=error, it goes on with the errors). A peer killed between its claim of the cable and its first
 * word is never heard: its link has no keep-alive to lose (that counts only once a peer was heard, backend_link.c,
 * tb_keepalive) and a position that may not send first (an AMD router's) sends nothing toward it, so a program that
 * only waits on receives (the stock ping-pong's server, its client killed at its first lane) waited for ever, polling.
 * A queue pair whose channel was seen up asks no more (came_up: one look of the channel after it came up, on the
 * first empty poll; a message that arrived says it too). One with a send waiting leaves the bound to that send
 * (try_send, try_rma), whose failure says what InfiniBand says first ("retry exceeded" on a reliable queue pair), its
 * receives flushed after it (adopt-never-comes). One attached to a shared receive queue is waited on while the queue
 * holds receives (the stock shared-queue ping-pong's server): it fails as any other, its affiliated errors said
 * (QP_FATAL, LAST_WQE_REACHED), and the queue's receives stay, for its other queue pairs. Both locks held.
 */
static void recv_never_came(struct rdmany_verbs_qp *qp)
{
	unsigned long waited;

	if (qp->came_up || qp->dead || !qp->chan || qp->sq_count || test_recv_unheard_waits())
		return;
	if (qp->srq) {
		spin_lock(&qp->srq->lock);      /* a leaf */
		waited = qp->srq->count;
		spin_unlock(&qp->srq->lock);
	} else {
		waited = rdmany_chan_recv_posted(qp->chan);
	}
	if (waited)
		peer_never_came(qp);
}

/*
 * The receive progress of a queue pair attached to a shared receive queue: each message that has come, in its
 * channel's order, takes the queue's oldest receive and is copied into it; one that finds the queue empty waits where
 * it landed (on a reliable queue pair its sender's completion waits with it: verbs' RNR retry, for ever), and so do
 * those behind it. When nothing waits, the queue pair's credits are made up (srq_offer). A peer that closed in order:
 * what it sent before is taken first (rdmany_chan_peek answers the close only once nothing waits); then the queue pair
 * fails at once, the quiet rule notwithstanding, since it has no receive of its own to keep or to flush. The shared
 * queue's receives are never flushed for it: they belong to its other queue pairs and to those attached later. Both
 * locks held.
 */
static void recv_progress_srq(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *rcq)
{
	while (qp->chan && !qp->dead && cq_room(rcq)) {
		uint32_t len;
		int lerr, rc = rdmany_chan_peek(qp->chan, &len, &lerr);

		if (rc == 1) {
			struct rdmany_verbs_rwr r;
			struct rdmany_rx rx;

			if (!srq_take(qp, &r))
				break;          /* the queue is empty: the message waits for a receive */
			rc = rdmany_chan_take(qp->chan, r.iov, r.niov, r.wr_id, r.dead, &rx);
			if (rc == 1 && rx.status == RDMANY_RX_DEAD) {
				/* a receive whose memory the application deregistered (recv_forget): nothing of the message
				 * was stored. As for a queue pair's own receive (recv_progress): IBV_WC_LOC_PROT_ERR, and the
				 * queue pair that took it goes to the error state, the application's own doing (no line, no
				 * word to a glue's policy; LAST_WQE_REACHED as at any entry into the error state). The
				 * peer's send completes as taken */
				cq_push(rcq, qp, rx.cookie, IBV_WC_LOC_PROT_ERR, IBV_WC_RECV, 0);
				qp->dead = 1;
				qp->peer_left = 0;
				qp_set_state(qp, IBV_QPS_ERR);
				qp_entered_error(qp, QP_ERR_APP);
				break;
			}
			if (rc == 1) {
				qp->came_up = 1;
				cq_push_rx(rcq, qp, &rx);   /* a send, or a send or write with immediate */
				continue;
			}
			srq_untake(qp, &r);
			if (rc != -EPIPE)
				break;
			qp_chan_failed(qp);
			break;
		}
		if (rc == -EPIPE) {
			qp_chan_failed(qp);
			break;
		}
		if (qp->srq_out < srq_ceiling())
			srq_offer(qp);
		recv_never_came(qp);            /* nothing came: a peer never heard has the bound of one that never came */
		break;
	}
	/* (a queue pair on a shared receive queue takes nothing after it failed, the drain notwithstanding: its
	 * LAST_WQE_REACHED, said at the failure, must follow every completion of it; transport.c, chan_arrived) */
	if (qp->dead && qp->peer_left && srq_test_flush_on_close()) {
		/* (tests only: the behaviour that must not be, so that the suite sees a scenario fail with it) */
		struct rdmany_verbs_rwr r;

		while (cq_room(rcq) && srq_take(qp, &r))
			cq_push(rcq, qp, r.wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
	}
}

static void recv_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *rcq)
{
	struct rdmany_rx rx;
	uint64_t cookie;

	rma_look(qp);
	if (qp->srq) {
		recv_progress_srq(qp, rcq);
		return;
	}

	while (qp->chan && !qp->dead && cq_room(rcq)) {
		int rc = rdmany_chan_poll_recv(qp->chan, &rx);
		if (rc == 1 && rx.status == RDMANY_RX_DEAD) {
			/* a receive whose memory the application deregistered (recv_forget): nothing of its message was
			 * stored. It completes as InfiniBand's does, a local protection error, and the queue pair, reliable or
			 * not, goes to the error state; its later receives are flushed below. The application's own doing, as
			 * its own move to the error state is: no line, and no word to a glue's policy, so that an orderly
			 * teardown that deregisters before it destroys never stops the process (the peer's send completes as
			 * taken: its message reached this end, which failed it here) */
			cq_push(rcq, qp, rx.cookie, IBV_WC_LOC_PROT_ERR, IBV_WC_RECV, 0);
			qp->dead = 1;
			qp->peer_left = 0;
			qp_set_state(qp, IBV_QPS_ERR);
			qp_entered_error(qp, QP_ERR_APP);      /* (no event: the application's own doing) */
			break;
		}
		if (rc == 1) {
			qp->came_up = 1;
			cq_push_rx(rcq, qp, &rx);
			if (rx.status)
				len_error_fails(qp, 0);         /* a reliable queue pair's receives after it are flushed */
			continue;
		}
		if (rc == -EPIPE) {
			/* the peer left in order, nothing of ours is under way (a send whose word has come is not), and
			 * the receives have not been kept so for longer than the bound while the queue pair is polled */
			if (!qp->sq_count && held_done(qp) && rdmany_chan_peer_closed(qp->chan) && quiet_close() &&
			    quiet_within(qp))
				break;
			qp_chan_failed(qp);
			break;
		}
		recv_never_came(qp);            /* nothing came: a peer never heard has the bound of one that never came */
		break;
	}
	if (qp->dead) {
		/* what had arrived whole when the queue pair or its channel failed is taken first, in order: completions
		 * InfiniBand made at their arrival (transport.c, chan_next_dead); the rest is flushed */
		while (qp->chan && cq_room(rcq) && rdmany_chan_poll_recv(qp->chan, &rx) == 1) {
			if (rx.status == RDMANY_RX_DEAD) {
				cq_push(rcq, qp, rx.cookie, IBV_WC_LOC_PROT_ERR, IBV_WC_RECV, 0);
				continue;
			}
			cq_push_rx(rcq, qp, &rx);
			if (rx.status && qp->ibv.qp_type == IBV_QPT_RC) {
				rdmany_chan_stop(qp->chan, 0);     /* a message larger than its receive: nothing after it */
				break;
			}
		}
		/* the receives posted before the queue pair had a peer, in the order posted, as verbs flushes; those
		 * the queue has no room for now stay first in the list, in order */
		unsigned n = 0;
		while (n < qp->early_count && cq_room(rcq))
			cq_push(rcq, qp, qp->early[n++].wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
		if (n) {
			qp->early_count -= n;
			memmove(qp->early, qp->early + n, qp->early_count * sizeof(*qp->early));
		}
		while (qp->chan && cq_room(rcq) && rdmany_chan_flush_recv(qp->chan, &cookie) == 1)
			cq_push(rcq, qp, cookie, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
	}
}

/* ---- datagram queue pairs (docs, section 24) ------------------------------------------------------
 *
 * A datagram travels as an operation of its link's own frame stream (the back end's dgram_send), never through the
 * window: no channel, no credit. The receiving end's back end hands it to ud_rx under the link's lock; ud_rx finds
 * the queue pair by number among those of the device whose link carried it and copies the datagram into its oldest
 * posted receive, or drops it and counts why (no queue pair of that number on that device, not ready to receive,
 * another QKey, no receive posted, too long for the receive). The completion waits in the queue pair's staging ring until a poll moves it into the queue.
 *
 * Locks: g_ud_lock (the table) is taken under a link's lock, or with no lock held (making and destroying a queue
 * pair); under it, a queue pair's datagram lock (u->lock), under which nothing is taken. The send path holds the
 * queue's and the queue pair's locks, then a link's (dgram_send), or the table's (a datagram to this host). A
 * poll never takes the table's lock while holding a queue pair's datagram lock. */

#define RDMANY_VERBS_UD_MTU 4096u               /* the port's active MTU: a datagram's largest payload (TB_DGRAM_MAX) */
#define RDMANY_VERBS_GRH    40u                 /* the head of every receive of a datagram queue pair */

struct rdmany_verbs_urwr {                      /* a receive posted */
	uint64_t wr_id;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	uint32_t keys[RDMANY_MAX_IOV];     /* the region key each entry named at the post (ud_forget_recv) */
	int niov;
	size_t cap;
	int dead;                       /* a region one of its entries named was deregistered since the post */
};

struct rdmany_verbs_uwc {                       /* a receive completed, not yet in the queue */
	uint64_t wr_id;
	uint32_t byte_len, imm, src_qp;
	unsigned wc_flags;
	uint16_t slid;
	uint8_t sl;
	enum ibv_wc_status status;
};

struct rdmany_verbs_ud {
	atomic_flag lock;               /* the datagram lock: the rings, the QKey, the counts */
	uint32_t qkey;
	struct rdmany_verbs_urwr *rq;           /* receives posted, oldest first */
	unsigned rq_head, rq_count;
	struct rdmany_verbs_uwc *st;            /* receives completed, oldest first */
	unsigned st_head, st_count;
	unsigned cap;                   /* of both rings: the queue pair's max_recv_wr */
	struct rdmany_dgram_stats stats;
	uint64_t wait_since_ns;         /* the first send waits for its link to come up, since then; 0: not so (the
					 * queue pair's lock) */
	int mtu_said;
	struct rdmany_verbs_qp *next;           /* g_ud_qps */
};

static pthread_mutex_t g_ud_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_verbs_qp *g_ud_qps;        /* every datagram queue pair of the process, made and not destroyed */

struct ibv_ah *(*rdmany_ah_map_hook)(struct ibv_ah *ah);

/* A count, for the process, its device (d, may be NULL) and the queue pair (whose datagram lock is held; u may be
 * NULL). */
#define DSTAT(u, d, field, n) do { \
	__atomic_add_fetch(&g_dstats.field, (uint64_t)(n), __ATOMIC_RELAXED); \
	if (d) __atomic_add_fetch(&(d)->dstats.field, (uint64_t)(n), __ATOMIC_RELAXED); \
	if (u) (u)->stats.field += (uint64_t)(n); \
} while (0)

/* The device whose link a datagram came through (ep: the back end's endpoint), or NULL. */
static struct rdmany_verbs_dev *dev_of_ep(const struct rdmany_link_ep *ep)
{
	for (int i = 0; ep && i < RDMANY_VERBS_MAX_DEVS; i++) {
		struct rdmany_verbs_dev *d = __atomic_load_n(&g_devs[i], __ATOMIC_ACQUIRE);
		if (d && __atomic_load_n(&d->ep, __ATOMIC_RELAXED) == ep)
			return d;
	}
	return NULL;
}

int rdmany_verbs_dgram_stats_dev(struct ibv_device *dev, struct rdmany_dgram_stats *out)
{
	struct rdmany_verbs_dev *d = (struct rdmany_verbs_dev *)dev;

	if (!dev_ours(d))
		return EINVAL;
	uint64_t *o = (uint64_t *)(void *)out, *s = (uint64_t *)(void *)&d->dstats;
	for (size_t i = 0; i < sizeof(*out) / sizeof(uint64_t); i++)
		o[i] = __atomic_load_n(&s[i], __ATOMIC_RELAXED);
	return 0;
}

static int dgram_debug(void)
{
	static int v = -1;

	if (v < 0) {
		const char *e = getenv("RDMANY_DEBUG");
		v = e && atoi(e) ? 1 : 0;
	}
	return v;
}

/* How long a datagram waits for a link that is coming up (RDMANY_UD_WAIT_MS, 2000), in ns; 0: for ever. */
static uint64_t ud_wait_ns(void)
{
	static _Atomic uint64_t cached = UINT64_MAX;
	uint64_t v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v == UINT64_MAX) {
		const char *e = getenv("RDMANY_UD_WAIT_MS");
		v = (e && *e ? strtoull(e, NULL, 0) : 2000ull) * 1000000ull;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* n bytes into the receive's buffers from byte `off` of them on. The capacity was checked. */
static void ud_scatter(const struct rdmany_verbs_urwr *r, size_t off, const void *src, size_t n)
{
	const uint8_t *s = src;

	for (int i = 0; i < r->niov && n; i++) {
		size_t len = r->iov[i].len;
		if (off >= len) {
			off -= len;
			continue;
		}
		size_t take = len - off < n ? len - off : n;
		memcpy((uint8_t *)r->iov[i].base + off, s, take);
		s += take;
		n -= take;
		off = 0;
	}
}

static inline uint16_t be16_host(uint16_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap16(v);
#else
	return v;
#endif
}

/* The datagram into the queue pair's oldest receive, or dropped and counted. g_ud_lock held. */
static void ud_deliver(struct rdmany_verbs_qp *qp, const struct rdmany_dgram *h, const uint8_t *payload, uint32_t len)
{
	struct rdmany_verbs_ud *u = qp->ud;
	enum ibv_qp_state st = __atomic_load_n(&qp->ibv.state, __ATOMIC_RELAXED);

	spin_lock(&u->lock);
	if (st != IBV_QPS_RTR && st != IBV_QPS_RTS) {
		DSTAT(u, qp->dev, rx_drop_state, 1);
	} else if (h->qkey != u->qkey) {
		DSTAT(u, qp->dev, rx_drop_qkey, 1);
	} else if (!u->rq_count || u->st_count == u->cap) {
		DSTAT(u, qp->dev, rx_drop_norecv, 1);
	} else if (u->rq[u->rq_head].dead) {
		/* a region of the receive was deregistered after the post (the protection review's N3 and L8): nothing is
		 * copied, and the receive completes with a local protection error. Only that request fails, as on
		 * InfiniBand: the queue pair stays as it is, and the datagram is gone with the receive */
		struct rdmany_verbs_uwc *c = &u->st[(u->st_head + u->st_count) % u->cap];

		memset(c, 0, sizeof(*c));
		c->wr_id = u->rq[u->rq_head].wr_id;
		c->status = IBV_WC_LOC_PROT_ERR;
		u->st_count++;
		u->rq_head = (u->rq_head + 1) % u->cap;
		u->rq_count--;
	} else if ((size_t)len + RDMANY_VERBS_GRH > u->rq[u->rq_head].cap) {
		DSTAT(u, qp->dev, rx_drop_len, 1);      /* InfiniBand's class D: dropped, the receive stays */
	} else {
		const struct rdmany_verbs_urwr *r = &u->rq[u->rq_head];
		struct rdmany_verbs_uwc *c = &u->st[(u->st_head + u->st_count) % u->cap];

		if (h->flags & RDMANY_DG_GRH) {
			struct ibv_grh g;
			uint32_t paylen = len + 24 + ((h->flags & RDMANY_DG_IMM) ? 4 : 0);

			g.version_tclass_flow = be32_host(6u << 28 | (h->flow_tclass & 0x0FFFFFFFu));
			g.paylen = be16_host((uint16_t)paylen);
			g.next_hdr = 0x1B;      /* InfiniBand's: the GID type rdma-core looks for is "IB/RoCE v1" */
			g.hop_limit = h->hop_limit > h->hops ? (uint8_t)(h->hop_limit - h->hops) : 1;
			memcpy(g.sgid.raw, h->sgid, 16);
			memcpy(g.dgid.raw, h->dgid, 16);
			ud_scatter(r, 0, &g, sizeof(g));
		}
		ud_scatter(r, RDMANY_VERBS_GRH, payload, len);
		c->wr_id = r->wr_id;
		c->byte_len = len + RDMANY_VERBS_GRH;
		c->imm = h->imm;
		c->src_qp = h->src_qpn & 0xFFFFFF;
		c->wc_flags = ((h->flags & RDMANY_DG_GRH) ? IBV_WC_GRH : 0) | ((h->flags & RDMANY_DG_IMM) ? IBV_WC_WITH_IMM : 0);
		c->slid = h->slid;
		c->sl = h->sl;
		c->status = IBV_WC_SUCCESS;
		u->st_count++;
		u->rq_head = (u->rq_head + 1) % u->cap;
		u->rq_count--;
		DSTAT(u, qp->dev, rx, 1);
		DSTAT(u, qp->dev, rx_bytes, len);
	}
	spin_unlock(&u->lock);
}

/*
 * What a datagram that came through device d's link says of its source, bound to that link (the protection review's
 * M8; docs, section 24.6). The peer writes the header in its own process, so it could claim anyone; what this host
 * knows of the far end comes from the link itself (the far end's port, RDMANY_PEER_PORT, which the link learns from the
 * cable's own identifiers, never from a datagram):
 *  - the source LID is the far end's: its port plus one;
 *  - with a GRH the source GID is kept only when it is one of the two GIDs this host derives for the far end (indexes
 *    0 and 1 of the engine's table, from the link's fabric and the far end's port), and is otherwise replaced by the
 *    far end's GID at index 1, ::ffff:10.<RDMANY_GID_V4_B>.<fabric>.<port>, which the resolvers read as that far end.
 * The rest is the peer's word, as on InfiniBand: the source queue pair, the immediate data, the solicited flag, the
 * SL, the flow label, the traffic class, the hop limit, the destination GID and the QKey.
 *
 * One consequence is undone here. Through a glue (the provider) the application's GIDs are the system's, which the far
 * end cannot derive either: there this end's datagrams show as their source GID this end's own link form,
 * ::ffff:10.<RDMANY_GID_V4_B>.<fabric>.<port>, and an answer made from them (ibv_create_ah_from_wc) comes back addressed
 * to it, a GID that is not in this end's table (rdma-core's ibv_init_ah_from_wc looks the destination up there, and UCX
 * drops a datagram whose destination is not one of its port's GIDs). A destination GID that is one of this end's two
 * link forms is therefore shown as the GID this end sends from (own_gid, recorded by rdmany_verbs_create_ah_on), when the glue
 * gave one. The engine's own devices never record one: their table holds the link forms. 0, or -1 when the link knows
 * no far end (the datagram is then not taken).
 */
static int ud_source(struct rdmany_verbs_dev *d, struct rdmany_dgram *h)
{
	union ibv_gid g0, g1;

	if (d->far_port == RDMANY_PEER_NONE)
		return -1;
	h->slid = (uint16_t)(d->far_port + 1);
	if (!(h->flags & RDMANY_DG_GRH))
		return 0;
	make_gid(&g0, 0, d->info.cable_id, d->far_port);
	make_gid(&g1, 1, d->info.cable_id, d->far_port);
	if (memcmp(h->sgid, g0.raw, 16) && memcmp(h->sgid, g1.raw, 16))
		memcpy(h->sgid, g1.raw, 16);
	if (__atomic_load_n(&d->own_gid_state, __ATOMIC_ACQUIRE) == 2) {
		make_gid(&g0, 0, d->info.cable_id, d->info.port);
		make_gid(&g1, 1, d->info.cable_id, d->info.port);
		if (!memcmp(h->dgid, g0.raw, 16) || !memcmp(h->dgid, g1.raw, 16))
			memcpy(h->dgid, d->own_gid.raw, 16);
	}
	return 0;
}

/*
 * rdmany_dgram_rx_hook: a datagram arrived on a link (ep). It reaches only a queue pair of the device whose link carried
 * it: queue pair numbers are a device's (two devices of a process hand out the same ones), and a peer on one cable
 * must never reach the queue pairs behind another (the protection review's M7). No queue pair of that number on that
 * device: dropped, and counted on that device. Its source is the link's far end (ud_source).
 */
static void ud_rx(struct rdmany_link_ep *ep, const struct rdmany_dgram *h, const uint8_t *payload, uint32_t len)
{
	uint32_t qpn = h->dst_qpn & 0xFFFFFF;
	struct rdmany_verbs_qp *qp;
	struct rdmany_dgram b;

	pthread_mutex_lock(&g_ud_lock);
	for (qp = g_ud_qps; qp && (qp->ibv.qp_num != qpn || __atomic_load_n(&qp->dev->ep, __ATOMIC_RELAXED) != ep);
	     qp = qp->ud->next)
		;
	b = *h;
	if (qp && !ud_source(qp->dev, &b))
		ud_deliver(qp, &b, payload, len);
	else
		DSTAT((struct rdmany_verbs_ud *)NULL, qp ? qp->dev : dev_of_ep(ep), rx_drop_noqp, 1);
	pthread_mutex_unlock(&g_ud_lock);
}

/* A datagram from this process to an address of its own: to the queue pair of that number on the sending queue
 * pair's device d only, as a port delivers what it sends to itself. */
static void ud_rx_self(struct rdmany_verbs_dev *d, const struct rdmany_dgram *h, const uint8_t *payload, uint32_t len)
{
	uint32_t qpn = h->dst_qpn & 0xFFFFFF;
	struct rdmany_verbs_qp *qp;

	pthread_mutex_lock(&g_ud_lock);
	for (qp = g_ud_qps; qp && (qp->ibv.qp_num != qpn || qp->dev != d); qp = qp->ud->next)
		;
	if (qp)
		ud_deliver(qp, h, payload, len);
	else
		DSTAT((struct rdmany_verbs_ud *)NULL, d, rx_drop_noqp, 1);
	pthread_mutex_unlock(&g_ud_lock);
}

/* A datagram queue pair's own part, and its place in the process's table. 0 or an errno. */
static int ud_create(struct rdmany_verbs_qp *qp)
{
	struct rdmany_verbs_ud *u = calloc(1, sizeof(*u));

	if (!u)
		return ENOMEM;
	u->cap = qp->cap.max_recv_wr;
	u->rq = calloc(u->cap, sizeof(*u->rq));
	u->st = calloc(u->cap, sizeof(*u->st));
	if (!u->rq || !u->st) {
		free(u->rq);
		free(u->st);
		free(u);
		return ENOMEM;
	}
	atomic_flag_clear(&u->lock);
	qp->ud = u;
	pthread_mutex_lock(&g_ud_lock);
	rdmany_dgram_rx_hook = ud_rx;
	u->next = g_ud_qps;
	g_ud_qps = qp;
	pthread_mutex_unlock(&g_ud_lock);
	return 0;
}

/* Out of the table (no dispatch reaches it once this returns), a line if it dropped anything, freed. No lock held. */
static void ud_destroy(struct rdmany_verbs_qp *qp)
{
	struct rdmany_verbs_ud *u = qp->ud;
	struct rdmany_verbs_qp **pp;

	pthread_mutex_lock(&g_ud_lock);
	for (pp = &g_ud_qps; *pp; pp = &(*pp)->ud->next)
		if (*pp == qp) {
			*pp = u->next;
			break;
		}
	pthread_mutex_unlock(&g_ud_lock);
	const struct rdmany_dgram_stats *t = &u->stats;
	if (t->rx_drop_norecv || t->rx_drop_qkey || t->rx_drop_len || t->rx_drop_state || t->tx_drop_mtu ||
	    t->tx_drop_departed || t->tx_drop_never)
		fprintf(stderr, "rdmany: %s: datagram queue pair %u: %llu received, %llu dropped with no receive posted, %llu "
			"for another QKey, %llu too long for the receive, %llu while not ready to receive; %llu sent, %llu not "
			"sent (%llu longer than the MTU, %llu toward a peer that departed, %llu toward a link that never "
			"came up)\n", qp->dev->ibv.name, qp->ibv.qp_num, (unsigned long long)t->rx,
			(unsigned long long)t->rx_drop_norecv, (unsigned long long)t->rx_drop_qkey,
			(unsigned long long)t->rx_drop_len, (unsigned long long)t->rx_drop_state, (unsigned long long)t->tx,
			(unsigned long long)(t->tx_drop_mtu + t->tx_drop_departed + t->tx_drop_never),
			(unsigned long long)t->tx_drop_mtu, (unsigned long long)t->tx_drop_departed,
			(unsigned long long)t->tx_drop_never);
	free(u->rq);
	free(u->st);
	free(u);
	qp->ud = NULL;
}

/*
 * recv_forget's part for a datagram queue pair (its queue pair's lock held): the region of key lkey goes away, and
 * every receive posted on it with an entry that names that key dies (the third reviewer's N3, with the protection
 * review's L8; by the key, not the memory: a receive posted with the key of another region over the same memory stays
 * alive, N7, rdmany_keys_name). A datagram that reaches it copies nothing and completes it with IBV_WC_LOC_PROT_ERR
 * (ud_deliver); the queue pair is not failed, as on InfiniBand. The marking takes the queue pair's datagram lock,
 * under which a delivery copies: one under way ends before this returns, and none starts in that memory afterwards. A
 * post runs under the queue pair's lock, which recv_forget holds: one that looked the key up before is in the ring.
 */
static void ud_forget_recv(struct rdmany_verbs_qp *qp, uint32_t lkey)
{
	struct rdmany_verbs_ud *u = qp->ud;

	spin_lock(&u->lock);
	for (unsigned k = 0; k < u->rq_count; k++) {
		struct rdmany_verbs_urwr *r = &u->rq[(u->rq_head + k) % u->cap];

		if (!r->dead && rdmany_keys_name(r->keys, r->niov, lkey))
			r->dead = 1;
	}
	spin_unlock(&u->lock);
}

/* RESET: the rings empty, nothing waits. The queue pair's lock held. */
static void ud_reset(struct rdmany_verbs_qp *qp)
{
	struct rdmany_verbs_ud *u = qp->ud;

	spin_lock(&u->lock);
	u->rq_head = u->rq_count = 0;
	u->st_head = u->st_count = 0;
	spin_unlock(&u->lock);
	u->wait_since_ns = 0;
}

static void ud_set_qkey(struct rdmany_verbs_qp *qp, uint32_t qkey)
{
	spin_lock(&qp->ud->lock);
	qp->ud->qkey = qkey;
	spin_unlock(&qp->ud->lock);
}

int rdmany_debug_dgram_stats(struct rdmany_dgram_stats *out, uint32_t qpn)
{
	struct rdmany_verbs_qp *qp;

	if (!qpn) {
		uint64_t *o = (uint64_t *)(void *)out, *g = (uint64_t *)(void *)&g_dstats;
		for (size_t i = 0; i < sizeof(*out) / sizeof(uint64_t); i++)
			o[i] = __atomic_load_n(&g[i], __ATOMIC_RELAXED);
		return 0;
	}
	pthread_mutex_lock(&g_ud_lock);
	for (qp = g_ud_qps; qp && qp->ibv.qp_num != qpn; qp = qp->ud->next)
		;
	if (qp) {
		spin_lock(&qp->ud->lock);
		*out = qp->ud->stats;
		spin_unlock(&qp->ud->lock);
	}
	pthread_mutex_unlock(&g_ud_lock);
	return qp ? 0 : ENOENT;
}

/* A send's completion, if it was asked for. Both locks held. */
static void ud_send_done(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, const struct rdmany_verbs_swr *w)
{
	if (qp->sq_sig_all || (w->flags & IBV_SEND_SIGNALED))
		cq_push(scq, qp, w->wr_id, IBV_WC_SUCCESS, IBV_WC_SEND, 0);
}

static void ud_count(struct rdmany_verbs_qp *qp, int which, uint64_t bytes)
{
	struct rdmany_verbs_ud *u = qp->ud;
	struct rdmany_verbs_dev *d = qp->dev;

	spin_lock(&u->lock);
	switch (which) {
	case 0: DSTAT(u, d, tx, 1); DSTAT(u, d, tx_bytes, bytes); break;
	case 1: DSTAT(u, d, tx, 1); DSTAT(u, d, tx_bytes, bytes); DSTAT(u, d, tx_local, 1); break;
	case 2: DSTAT(u, d, tx_drop_mtu, 1); break;
	case 3: DSTAT(u, d, tx_drop_departed, 1); break;
	default: DSTAT(u, d, tx_drop_never, 1); break;
	}
	spin_unlock(&u->lock);
}

/* One attempt at a datagram's send: 1, finished (its completion pushed if due), 0, it must wait. Both locks held,
 * the queue has room, the queue pair is not in the error state. */
static int try_send_ud(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w)
{
	struct rdmany_verbs_ud *u = qp->ud;
	struct rdmany_verbs_ah *ah = w->ah;
	struct rdmany_seg seg[RDMANY_MAX_IOV];
	struct rdmany_dgram h;
	size_t total = 0;
	int rc;

	for (int i = 0; i < w->niov; i++) {
		seg[i].base = w->iov[i].base;
		seg[i].len = w->iov[i].len;
		total += w->iov[i].len;
	}
	if (total > RDMANY_VERBS_UD_MTU) {
		/* IBA C10-93.1.1: no packet is emitted, and no error is generated */
		ud_count(qp, 2, 0);
		if (!u->mtu_said++)
			fprintf(stderr, "rdmany: queue pair %u: a datagram of %zu bytes is longer than the port's MTU (%u): it is "
				"not sent and its send completes with success, as InfiniBand prescribes (IBA C10-93.1.1); said "
				"once per queue pair\n", qp->ibv.qp_num, total, RDMANY_VERBS_UD_MTU);
		ud_send_done(qp, scq, w);
		return 1;
	}
	memset(&h, 0, sizeof(h));
	h.dst_qpn = w->remote_qpn;
	h.src_qpn = qp->ibv.qp_num;
	h.qkey = (w->remote_qkey & 0x80000000u) ? u->qkey : w->remote_qkey;   /* IBA: bit 31, the queue pair's own */
	h.slid = (uint16_t)(qp->dev->info.port + 1);
	h.sl = ah->attr.sl;
	h.flags = (ah->attr.is_global ? RDMANY_DG_GRH : 0) | (w->with_imm ? RDMANY_DG_IMM : 0) |
		  ((w->flags & IBV_SEND_SOLICITED) ? RDMANY_DG_SOLICITED : 0);
	h.imm = w->imm;
	if (ah->attr.is_global) {
		h.flow_tclass = (ah->attr.grh.flow_label & 0xFFFFFu) | (uint32_t)ah->attr.grh.traffic_class << 20;
		h.hop_limit = ah->attr.grh.hop_limit;
		memcpy(h.sgid, ah->sgid.raw, 16);
		memcpy(h.dgid, ah->attr.grh.dgid.raw, 16);
	}
	if (!ah->link) {
		/* to this host: delivered inside the process (the queue's and the queue pair's locks, then the table's) */
		uint8_t buf[RDMANY_VERBS_UD_MTU];
		size_t at = 0;
		for (int i = 0; i < w->niov; i++) {
			memcpy(buf + at, seg[i].base, seg[i].len);
			at += seg[i].len;
		}
		ud_rx_self(qp->dev, &h, buf, (uint32_t)total);
		ud_count(qp, 1, total);
		ud_send_done(qp, scq, w);
		return 1;
	}
	struct rdmany_verbs_dev *ld = ah->link;
	struct rdmany_node *node = ld->node;       /* held open by the address handle */
	rc = node ? rdmany_node_dgram_send(node, &h, seg, w->niov) : -EPIPE;
	if (rc == -EAGAIN) {
		int st = rdmany_node_dgram_state(node);
		if (st == RDMANY_DGS_UP)
			return 0;               /* no room toward the peer now: the next poll */
		if (st == RDMANY_DGS_COMING) {
			uint64_t now = mono_ns(), limit = ud_wait_ns();
			if (!__atomic_load_n(&ld->dg_wait_expired, __ATOMIC_RELAXED)) {
				if (!u->wait_since_ns)
					u->wait_since_ns = now;
				if (!limit || now - u->wait_since_ns < limit)
					return 0;       /* the link is coming up: in order, as every send waits */
				__atomic_store_n(&ld->dg_wait_expired, 1, __ATOMIC_RELAXED);
				if (!__atomic_exchange_n(&ld->dg_said, 1, __ATOMIC_RELAXED))
					fprintf(stderr, "rdmany: %s: datagrams toward the host at the other end of this link waited "
						"%llu ms for it to answer, in vain: they are dropped, and their sends complete with "
						"success as a datagram sent to nobody does, until it answers (RDMANY_UD_WAIT_MS sets "
						"the wait)\n", ld->ibv.name, (unsigned long long)(limit / 1000000ull));
			}
			u->wait_since_ns = 0;
			ud_count(qp, 4, 0);
			ud_send_done(qp, scq, w);
			return 1;
		}
		rc = st == RDMANY_DGS_NOT_TAKEN ? -EOPNOTSUPP : st == RDMANY_DGS_DEAD ? -EPIPE : -ENOTCONN;
	}
	u->wait_since_ns = 0;
	if (rc == 0) {
		__atomic_store_n(&ld->dg_wait_expired, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ld->dg_said, 0, __ATOMIC_RELAXED);
		ud_count(qp, 0, total);
		/* a poll commits the queue pair's own link; another link's datagram leaves now */
		if (ld != qp->dev)
			rdmany_node_commit(node);
		ud_send_done(qp, scq, w);
		return 1;
	}
	if (rc == -ENOTCONN || rc == -EPIPE) {
		ud_count(qp, 3, 0);
		if (dgram_debug())
			fprintf(stderr, "rdmany: %s: queue pair %u: a datagram toward queue pair %u dropped: the peer %s\n",
				ld->ibv.name, qp->ibv.qp_num, w->remote_qpn, rc == -EPIPE ? "link was given up" : "departed");
		ud_send_done(qp, scq, w);
		return 1;
	}
	if (rc == -EOPNOTSUPP) {
		/* A configuration fault (RDMANY_UD=0 at the peer, or a build without datagrams there): never silent. The queue pair
		 * fails, as the program's conventions have it for a capability the peer lacks; a glue's policy is told. */
		void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
		fprintf(stderr, "rdmany: %s: queue pair %u: the host at the other end of this link does not take datagrams "
			"(hello bit 4096 absent: RDMANY_UD=0 there, or a build without them): the queue pair fails\n",
			ld->ibv.name, qp->ibv.qp_num);
		qp->dead = 1;
		qp_set_state(qp, IBV_QPS_ERR);
		qp_fail_cause(qp, RDMANY_VERBS_QP_FAILED);
		if (!qp->told) {
			qp->told = 1;
			if (hook)
				hook(qp->ibv.qp_num, w->remote_qpn, 0, "the host at the other end of its link does not take "
				     "datagrams (hello bit 4096 absent: RDMANY_UD=0 there, or a build without them)");
		}
		cq_push(scq, qp, w->wr_id, IBV_WC_REM_INV_REQ_ERR, IBV_WC_SEND, 0);
		return 1;
	}
	cq_push(scq, qp, w->wr_id, IBV_WC_GENERAL_ERR, IBV_WC_SEND, 0);
	return 1;
}

static void cq_push_ud(struct rdmany_verbs_cq *cq, const struct rdmany_verbs_qp *qp, const struct rdmany_verbs_uwc *c)
{
	struct ibv_wc *wc = &cq->ring[(cq->head + cq->count) % cq->cap];

	memset(wc, 0, sizeof(*wc));
	wc->wr_id = c->wr_id;
	wc->status = c->status;
	wc->opcode = IBV_WC_RECV;
	wc->byte_len = c->byte_len;
	wc->imm_data = c->imm;
	wc->qp_num = qp->ibv.qp_num;
	wc->src_qp = c->src_qp;
	wc->wc_flags = c->wc_flags;
	wc->slid = c->slid;
	wc->sl = c->sl;
	cq->count++;
}

/* A poll of a datagram queue pair's receives: what arrived on its link is applied (and what it sent leaves), the
 * completed receives move into the queue, and in the error state the posted ones are flushed. Both locks held. */
static void ud_recv_progress(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *rcq)
{
	struct rdmany_verbs_ud *u = qp->ud;

	if (qp->dev->node)
		rdmany_node_commit(qp->dev->node);
	spin_lock(&u->lock);
	while (u->st_count && cq_room(rcq)) {
		cq_push_ud(rcq, qp, &u->st[u->st_head]);
		u->st_head = (u->st_head + 1) % u->cap;
		u->st_count--;
	}
	if (qp->dead)
		while (u->rq_count && cq_room(rcq)) {
			cq_push(rcq, qp, u->rq[u->rq_head].wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
			u->rq_head = (u->rq_head + 1) % u->cap;
			u->rq_count--;
		}
	spin_unlock(&u->lock);
}

/* ibv_post_send on a datagram queue pair. */
static int ud_post_send(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr)
{
	struct ibv_qp *ibqp = &qp->ibv;
	int rc = 0;

	spin_lock(&scq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_swr w = { .wr_id = wr->wr_id, .niov = wr->num_sge, .flags = wr->send_flags, .opcode = wr->opcode,
				      .remote_qpn = wr->wr.ud.remote_qpn, .remote_qkey = wr->wr.ud.remote_qkey,
				      .imm = wr->imm_data, .with_imm = wr->opcode == IBV_WR_SEND_WITH_IMM };
		struct ibv_ah *a = wr->wr.ud.ah;
		if (ibqp->state != IBV_QPS_RTS && ibqp->state != IBV_QPS_ERR) {
			rc = EINVAL;
			break;
		}
		if (wr->opcode != IBV_WR_SEND && wr->opcode != IBV_WR_SEND_WITH_IMM) {
			rc = EOPNOTSUPP;
			break;
		}
		if (wr->num_sge < 0 || (unsigned)wr->num_sge > qp->cap.max_send_sge) {
			rc = EINVAL;
			break;
		}
		if (a && rdmany_ah_map_hook)
			a = rdmany_ah_map_hook(a);
		/* the handle must be of the queue pair's protection domain; a group (multicast) is not served yet */
		if (!a || a->pd != ibqp->pd || w.remote_qpn > 0xFFFFFF || w.remote_qpn == 0xFFFFFF ||
		    (((struct rdmany_verbs_ah *)a)->attr.is_global && gid_is_mcast(&((struct rdmany_verbs_ah *)a)->attr.grh.dgid))) {
			rc = EINVAL;
			break;
		}
		w.ah = (struct rdmany_verbs_ah *)a;
		if (wr->send_flags & IBV_SEND_INLINE) {
			for (int i = 0; i < wr->num_sge; i++) {
				w.iov[i].base = (void *)(uintptr_t)wr->sg_list[i].addr;
				w.iov[i].len = wr->sg_list[i].length;
			}
		} else if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, w.iov, NULL, NULL))) {
			break;
		}
		if (!qp->sq_count && try_send(qp, scq, &w))
			continue;
		if (qp->sq_count == qp->cap.max_send_wr) {
			rc = ENOMEM;
			break;
		}
		if (wr->send_flags & IBV_SEND_INLINE) {
			size_t total = 0, at = 0;
			for (int i = 0; i < w.niov; i++)
				total += w.iov[i].len;
			w.copy = malloc(total ? total : 1);
			if (!w.copy) {
				rc = ENOMEM;
				break;
			}
			for (int i = 0; i < w.niov; i++) {
				memcpy((uint8_t *)w.copy + at, w.iov[i].base, w.iov[i].len);
				at += w.iov[i].len;
			}
			w.iov[0].base = w.copy;
			w.iov[0].len = total;
			w.niov = total ? 1 : 0;
		}
		atomic_fetch_add(&w.ah->refs, 1);       /* the request waits with it (swr_done gives it back) */
		qp->sq[(qp->sq_head + qp->sq_count) % qp->cap.max_send_wr] = w;
		qp->sq_count++;
	}
	spin_unlock(&qp->lock);
	spin_unlock(&scq->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	return rc;
}

/* ibv_post_recv on a datagram queue pair: from INIT on (a receive does not need the link). */
static int ud_post_recv(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *rcq, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr)
{
	struct rdmany_verbs_ud *u = qp->ud;
	int rc = 0;

	spin_lock(&rcq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_urwr r = { .wr_id = wr->wr_id, .niov = wr->num_sge };
		if (qp->ibv.state == IBV_QPS_RESET || wr->num_sge < 1 || (unsigned)wr->num_sge > qp->cap.max_recv_sge) {
			rc = EINVAL;
			break;
		}
		if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, r.iov, NULL, NULL)))
			break;
		/* a datagram is written there: every piece's region must have been registered for local writes (the
		 * protection review's L4; a read-only page would let the peer fault this process) */
		for (int i = 0; i < r.niov && !rc; i++) {
			struct ibv_mr *m = mr_of_key(qp->dev, wr->sg_list[i].lkey);
			if (!m || !(((struct rdmany_verbs_mr *)m)->access & IBV_ACCESS_LOCAL_WRITE))
				rc = EINVAL;
		}
		if (rc)
			break;
		for (int i = 0; i < r.niov; i++) {
			r.cap += r.iov[i].len;
			r.keys[i] = wr->sg_list[i].lkey;
		}
		if (qp->dead) {
			if (!cq_room(rcq)) {
				rc = ENOMEM;
				break;
			}
			cq_push(rcq, qp, r.wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
			continue;
		}
		spin_lock(&u->lock);
		/* completions waiting for the queue go there first (its lock is held): they take no room any more */
		while (u->st_count && cq_room(rcq)) {
			cq_push_ud(rcq, qp, &u->st[u->st_head]);
			u->st_head = (u->st_head + 1) % u->cap;
			u->st_count--;
		}
		if (u->rq_count + u->st_count >= u->cap) {
			rc = ENOMEM;
		} else {
			u->rq[(u->rq_head + u->rq_count) % u->cap] = r;
			u->rq_count++;
		}
		spin_unlock(&u->lock);
		if (rc)
			break;
	}
	spin_unlock(&qp->lock);
	spin_unlock(&rcq->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	return rc;
}

/*
 * The send operations this engine carries, one entry each: the opcode ibv_post_send takes and, for the extended queue
 * pair, its IBV_QP_EX_WITH_* flag (what ibv_create_qp_ex accepts in send_ops_flags) and the function that installs its
 * builder in struct ibv_qp_ex. The one-sided operations, the atomics and window binds add theirs as they land; an
 * opcode not here is refused at the post (EOPNOTSUPP), and its flag at creation.
 */
struct rdmany_verbs_send_op {
	enum ibv_wr_opcode opcode;
#ifdef RDMANY_VERBS_QP_EX
	uint64_t flag;
	void (*install)(struct ibv_qp_ex *qpx);
#endif
};

#ifdef RDMANY_VERBS_QP_EX
static void install_send(struct ibv_qp_ex *qpx);
static void install_send_imm(struct ibv_qp_ex *qpx);
static void install_rdma_write(struct ibv_qp_ex *qpx);
static void install_rdma_write_imm(struct ibv_qp_ex *qpx);
static void install_rdma_read(struct ibv_qp_ex *qpx);
static void install_atomic_cmp_swp(struct ibv_qp_ex *qpx);
static void install_atomic_fetch_add(struct ibv_qp_ex *qpx);
#define RDMANY_VERBS_OP(op, fl, inst) { .opcode = (op), .flag = (fl), .install = (inst) }
#else
#define RDMANY_VERBS_OP(op, fl, inst) { .opcode = (op) }
#endif

/* The one-sided operations (section 22) are carried where the device does them: a queue pair asking for one on a
 * device without them is refused at its creation (rdmany_verbs_send_ops_dev), and ibv_post_send refuses their requests. */
static const struct rdmany_verbs_send_op g_send_ops[] = {
	RDMANY_VERBS_OP(IBV_WR_SEND, IBV_QP_EX_WITH_SEND, install_send),
	RDMANY_VERBS_OP(IBV_WR_SEND_WITH_IMM, IBV_QP_EX_WITH_SEND_WITH_IMM, install_send_imm),
	RDMANY_VERBS_OP(IBV_WR_RDMA_WRITE, IBV_QP_EX_WITH_RDMA_WRITE, install_rdma_write),
	RDMANY_VERBS_OP(IBV_WR_RDMA_WRITE_WITH_IMM, IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM, install_rdma_write_imm),
	RDMANY_VERBS_OP(IBV_WR_RDMA_READ, IBV_QP_EX_WITH_RDMA_READ, install_rdma_read),
	RDMANY_VERBS_OP(IBV_WR_ATOMIC_CMP_AND_SWP, IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP, install_atomic_cmp_swp),
	RDMANY_VERBS_OP(IBV_WR_ATOMIC_FETCH_AND_ADD, IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD, install_atomic_fetch_add),
};

/* One request against ibv_post_send's rules (the queue pair's state, its opcode and what the device does of it, its
 * scatter list, keys and access), into *w; *one_sided: 1 for a write, a read or a send with immediate, 2 for an
 * atomic, else 0. 0 or an errno. Both locks held. */
static int post_check(struct rdmany_verbs_qp *qp, const struct ibv_send_wr *wr, struct rdmany_verbs_swr *w, int *one_sided)
{
	void *region = NULL;
	size_t region_len = 0;
	int rc = 0;

	*w = (struct rdmany_verbs_swr){ .wr_id = wr->wr_id, .niov = wr->num_sge, .flags = wr->send_flags, .opcode = wr->opcode,
				.last = wr->next == NULL };
	*one_sided = 0;
	if (qp->ibv.state != IBV_QPS_RTS && qp->ibv.state != IBV_QPS_ERR)
		return EINVAL;
	if (wr->num_sge < 0 || (unsigned)wr->num_sge > qp->cap.max_send_sge)
		return EINVAL;
	switch (wr->opcode) {
	case IBV_WR_SEND:
		break;
	case IBV_WR_RDMA_READ:
		/* a read is a reliable queue pair's, and its data is not inline */
		if (qp->ibv.qp_type != IBV_QPT_RC || (wr->send_flags & IBV_SEND_INLINE))
			rc = EINVAL;
		/* fall through */
	case IBV_WR_RDMA_WRITE:
	case IBV_WR_RDMA_WRITE_WITH_IMM:
		w->raddr = wr->wr.rdma.remote_addr;
		w->rkey = wr->wr.rdma.rkey;
		/* fall through */
	case IBV_WR_SEND_WITH_IMM:
		*one_sided = 1;
		if (wr->opcode == IBV_WR_RDMA_WRITE_WITH_IMM || wr->opcode == IBV_WR_SEND_WITH_IMM)
			memcpy(&w->imm, &wr->imm_data, sizeof(w->imm));  /* as the application gave it */
		break;
	case IBV_WR_ATOMIC_FETCH_AND_ADD:
	case IBV_WR_ATOMIC_CMP_AND_SWP:
		/* a reliable queue pair's; one local entry of exactly 8 bytes for the value found, not inline */
		if (qp->ibv.qp_type != IBV_QPT_RC || wr->num_sge != 1 || wr->sg_list[0].length != 8 ||
		    (wr->send_flags & IBV_SEND_INLINE))
			return EINVAL;
		*one_sided = 2;
		w->raddr = wr->wr.atomic.remote_addr;
		w->rkey = wr->wr.atomic.rkey;
		w->compare_add = wr->wr.atomic.compare_add;
		w->swap = wr->wr.atomic.swap;
		break;
	default:
		return EOPNOTSUPP;              /* windows, invalidation, masked atomics: not done here */
	}
	if (rc)
		return rc;
	if (*one_sided && !dev_rma(qp->dev))
		return EOPNOTSUPP;              /* this end's back end does none (the card's), or RDMANY_RMA=0 */
	if (*one_sided == 2 && !dev_atomic(qp->dev))
		return EOPNOTSUPP;              /* RDMANY_ATOMIC=0 at this end */
	if (wr->send_flags & IBV_SEND_INLINE) {
		/* inline data is copied at the post: it needs no registered region and no key */
		for (int i = 0; i < wr->num_sge; i++) {
			w->iov[i].base = (void *)(uintptr_t)wr->sg_list[i].addr;
			w->iov[i].len = wr->sg_list[i].length;
		}
	} else if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, w->iov, &region, &region_len))) {
		return rc;
	}
	if (wr->opcode == IBV_WR_RDMA_READ || *one_sided == 2) {
		/* the data (an atomic's value found) lands in the caller's regions: each must allow local writes */
		for (int i = 0; i < wr->num_sge && !rc; i++) {
			struct ibv_mr *m = mr_of_key(qp->dev, wr->sg_list[i].lkey);
			if (!m || !(((struct rdmany_verbs_mr *)m)->access & IBV_ACCESS_LOCAL_WRITE))
				rc = EINVAL;
			w->lkey[i] = wr->sg_list[i].lkey;
		}
		if (rc)
			return rc;
	}
	if (*one_sided) {
		uint64_t total = 0;
		for (int i = 0; i < w->niov; i++)
			total += w->iov[i].len;
		if (total > 0x7FFFFFFFu)
			return EINVAL;
		w->total = (uint32_t)total;
	}
	/* A large message may leave straight from its registered region (a backend that can): the caller keeps the
	 * buffer unchanged until the completion, which try_send holds back until the frames have left. Not for inline
	 * data, which the caller may reuse at once, nor for one-sided writes and reads (copied: their data goes through the
	 * back end's own operations). */
	if (region && wr->num_sge == 1 && w->iov[0].len >= RDMANY_VERBS_NOTE_MIN && !(wr->send_flags & IBV_SEND_INLINE) &&
	    (wr->opcode == IBV_WR_SEND || wr->opcode == IBV_WR_SEND_WITH_IMM)) {
		w->region = region;
		w->region_len = region_len;
	}
	return 0;
}

/* A request post_check accepted, posted: 0, or ENOMEM (the send queue full, or no memory for the copy of inline
 * data that must wait). Both locks held. */
#ifdef RDMANY_TESTING
/* Tests only (RDMANY_TEST_INLINE_NOMEM_AT=k): the k-th copy of inline data that must wait (counted from 1 in the
 * process) finds no memory, so that the suite sees what a batch does then (qpex-inline-nomem). */
static int test_inline_nomem(void)
{
	static _Atomic long at = -1, n;
	long v = atomic_load_explicit(&at, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_TEST_INLINE_NOMEM_AT");
		v = e && *e ? strtol(e, NULL, 0) : 0;
		atomic_store_explicit(&at, v, memory_order_relaxed);
	}
	return v > 0 && atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) + 1 == v;
}
#endif

static int post_one(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, struct rdmany_verbs_swr *w)
{
	/* In order: a request goes out at once only when none is waiting. */
	if (!qp->sq_count && try_send(qp, scq, w))
		return 0;
	if (qp->sq_count == qp->cap.max_send_wr)
		return ENOMEM;
	if (w->flags & IBV_SEND_INLINE) {
		/* the caller may reuse its buffers at once: keep a copy */
		size_t total = 0, at = 0;
		for (int i = 0; i < w->niov; i++)
			total += w->iov[i].len;
#ifdef RDMANY_TESTING
		if (test_inline_nomem())
			return ENOMEM;
#endif
		w->copy = malloc(total ? total : 1);
		if (!w->copy)
			return ENOMEM;
		for (int i = 0; i < w->niov; i++) {
			memcpy((uint8_t *)w->copy + at, w->iov[i].base, w->iov[i].len);
			at += w->iov[i].len;
		}
		w->iov[0].base = w->copy;
		w->iov[0].len = total;
		w->niov = 1;
	}
	qp->sq[(qp->sq_head + qp->sq_count) % qp->cap.max_send_wr] = *w;
	if (!qp->sq_count++)
		queued_add(qp);         /* the link's helper pushes it if the program calls nothing (g_queued) */
	return 0;
}

static int rdmany_verbs_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr, struct ibv_send_wr **bad_wr)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq;
	int rc = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	int rma_sent = 0;
	if (qp->ud)
		return ud_post_send(qp, scq, wr, bad_wr);

	spin_lock(&scq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_swr w;
		int one_sided;

		if ((rc = post_check(qp, wr, &w, &one_sided)))
			break;
		rma_sent |= one_sided;
		if ((rc = post_one(qp, scq, &w)))
			break;
	}
	spin_unlock(&qp->lock);
	spin_unlock(&scq->lock);
	/* one-sided requests leave now: a requester may never poll (it rings the doorbell and goes on), and its target
	 * waits on memory; and a queue pair whose program sleeps on a completion channel after posting rather than
	 * polling commits at each post (rdmany_verbs_qp_commit_at_post), else it waited for the link helper's next pass */
	if ((rma_sent || __atomic_load_n(&qp->commit_post, __ATOMIC_RELAXED)) && qp_node(qp))
		rdmany_node_commit(qp_node(qp));
	if (rc && bad_wr)
		*bad_wr = wr;
	if (pt) {
		VPROF_ADD(send_t, rdmany_prof_ticks() - pt);
		VPROF_ADD(send_n, 1);
	}
	return rc;
}

#ifdef RDMANY_VERBS_QP_EX
/* ---- the extended queue pair: work requests built by ibv_wr_* (the engine's design notes, section 27) ------------
 *
 * wr_start takes the queue pair's own mutex (the critical region of verbs: no other thread's wr_start until
 * wr_complete or wr_abort; not the queue pair's spinlock, which the polls take) and empties the batch. Each builder
 * appends one request, with the wr_id and wr_flags the application set before calling it; each setter completes the
 * last one. A fault (a setter with no request, too many entries, inline data longer than the device takes, more
 * requests than the send queue holds, no memory) is kept, and the calls after it do nothing. wr_complete returns that
 * fault and posts nothing; or it posts the whole batch under one hold of the queue's and the queue pair's locks, after
 * checking every request as ibv_post_send would and that the send queue has room for all of them: nothing is posted if
 * one fails, and no other post can come between them. The one way a batch stops part-way: a request of inline data
 * that must wait behind another keeps a copy, and with no memory for it the batch stops there (ENOMEM), as
 * ibv_post_send does. wr_abort drops the batch. Both release the region.
 */

#ifdef RDMANY_TESTING
/* Tests only (RDMANY_TEST_QRDMANY_PARTIAL=1): a batch is posted request by request, as a chain of ibv_post_send would
 * be, and stops at its first fault with the requests before it posted: the all-or-nothing the suite must see fail
 * without (qpex-partial-is-caught). Compiled only into the engine suite's test build. */
static int qrdmany_test_partial(void)
{
	static _Atomic int cached = -1;
	int v = atomic_load_explicit(&cached, memory_order_relaxed);

	if (v < 0) {
		const char *e = getenv("RDMANY_TEST_QRDMANY_PARTIAL");
		v = e && *e && atoi(e) != 0;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}
#endif

static struct rdmany_verbs_bwr *bwr_new(struct rdmany_verbs_qp *qp, enum ibv_wr_opcode opcode)
{
	struct rdmany_verbs_bwr *b;

	if (qp->batch_err)
		return NULL;
	if (qp->batch_n == qp->batch_cap) {
		unsigned cap = qp->batch_cap ? qp->batch_cap * 2 : 16;
		struct rdmany_verbs_bwr *grown;

		if (cap > qp->cap.max_send_wr)
			cap = qp->cap.max_send_wr;
		if (qp->batch_n >= cap) {
			qp->batch_err = ENOMEM;         /* more requests than the send queue holds */
			return NULL;
		}
		if (!(grown = realloc(qp->batch, cap * sizeof(*grown)))) {
			qp->batch_err = ENOMEM;
			return NULL;
		}
		qp->batch = grown;
		qp->batch_cap = cap;
	}
	b = &qp->batch[qp->batch_n++];
	memset(&b->wr, 0, sizeof(b->wr));
	b->inl = 0;
	b->inl_len = 0;
	b->wr.wr_id = qp->qpx.wr_id;
	b->wr.send_flags = qp->qpx.wr_flags;
	b->wr.opcode = opcode;
	return b;
}

/* The request a setter completes: the last one built. */
static struct rdmany_verbs_bwr *bwr_cur(struct rdmany_verbs_qp *qp)
{
	if (qp->batch_err)
		return NULL;
	if (!qp->batch_n) {
		qp->batch_err = EINVAL;
		return NULL;
	}
	return &qp->batch[qp->batch_n - 1];
}

static void rdmany_verbs_wr_send(struct ibv_qp_ex *qpx)
{
	bwr_new((struct rdmany_verbs_qp *)qpx, IBV_WR_SEND);
}

static void install_send(struct ibv_qp_ex *qpx)
{
	qpx->wr_send = rdmany_verbs_wr_send;
}

/* The one-sided builders fill the request as ibv_post_send takes it (wr.rdma, wr.atomic, imm_data); wr_complete checks
 * it as ibv_post_send would (post_check). */
static void rdmany_verbs_wr_send_imm(struct ibv_qp_ex *qpx, uint32_t imm_data)
{
	struct rdmany_verbs_bwr *b = bwr_new((struct rdmany_verbs_qp *)qpx, IBV_WR_SEND_WITH_IMM);

	if (b)
		b->wr.imm_data = imm_data;
}

static void install_send_imm(struct ibv_qp_ex *qpx)
{
	qpx->wr_send_imm = rdmany_verbs_wr_send_imm;
}

static void bwr_rdma(struct ibv_qp_ex *qpx, enum ibv_wr_opcode opcode, uint32_t rkey, uint64_t remote_addr,
		     uint32_t imm_data)
{
	struct rdmany_verbs_bwr *b = bwr_new((struct rdmany_verbs_qp *)qpx, opcode);

	if (!b)
		return;
	b->wr.wr.rdma.rkey = rkey;
	b->wr.wr.rdma.remote_addr = remote_addr;
	b->wr.imm_data = imm_data;
}

static void rdmany_verbs_wr_rdma_write(struct ibv_qp_ex *qpx, uint32_t rkey, uint64_t remote_addr)
{
	bwr_rdma(qpx, IBV_WR_RDMA_WRITE, rkey, remote_addr, 0);
}

static void rdmany_verbs_wr_rdma_write_imm(struct ibv_qp_ex *qpx, uint32_t rkey, uint64_t remote_addr, uint32_t imm_data)
{
	bwr_rdma(qpx, IBV_WR_RDMA_WRITE_WITH_IMM, rkey, remote_addr, imm_data);
}

static void rdmany_verbs_wr_rdma_read(struct ibv_qp_ex *qpx, uint32_t rkey, uint64_t remote_addr)
{
	bwr_rdma(qpx, IBV_WR_RDMA_READ, rkey, remote_addr, 0);
}

static void install_rdma_write(struct ibv_qp_ex *qpx)
{
	qpx->wr_rdma_write = rdmany_verbs_wr_rdma_write;
}

static void install_rdma_write_imm(struct ibv_qp_ex *qpx)
{
	qpx->wr_rdma_write_imm = rdmany_verbs_wr_rdma_write_imm;
}

static void install_rdma_read(struct ibv_qp_ex *qpx)
{
	qpx->wr_rdma_read = rdmany_verbs_wr_rdma_read;
}

static void bwr_atomic(struct ibv_qp_ex *qpx, enum ibv_wr_opcode opcode, uint32_t rkey, uint64_t remote_addr,
		       uint64_t compare_add, uint64_t swap)
{
	struct rdmany_verbs_bwr *b = bwr_new((struct rdmany_verbs_qp *)qpx, opcode);

	if (!b)
		return;
	b->wr.wr.atomic.rkey = rkey;
	b->wr.wr.atomic.remote_addr = remote_addr;
	b->wr.wr.atomic.compare_add = compare_add;
	b->wr.wr.atomic.swap = swap;
}

static void rdmany_verbs_wr_atomic_cmp_swp(struct ibv_qp_ex *qpx, uint32_t rkey, uint64_t remote_addr, uint64_t compare,
				   uint64_t swap)
{
	bwr_atomic(qpx, IBV_WR_ATOMIC_CMP_AND_SWP, rkey, remote_addr, compare, swap);
}

static void rdmany_verbs_wr_atomic_fetch_add(struct ibv_qp_ex *qpx, uint32_t rkey, uint64_t remote_addr, uint64_t add)
{
	bwr_atomic(qpx, IBV_WR_ATOMIC_FETCH_AND_ADD, rkey, remote_addr, add, 0);
}

static void install_atomic_cmp_swp(struct ibv_qp_ex *qpx)
{
	qpx->wr_atomic_cmp_swp = rdmany_verbs_wr_atomic_cmp_swp;
}

static void install_atomic_fetch_add(struct ibv_qp_ex *qpx)
{
	qpx->wr_atomic_fetch_add = rdmany_verbs_wr_atomic_fetch_add;
}

static void rdmany_verbs_wr_set_sge(struct ibv_qp_ex *qpx, uint32_t lkey, uint64_t addr, uint32_t length)
{
	struct rdmany_verbs_bwr *b = bwr_cur((struct rdmany_verbs_qp *)qpx);

	if (!b)
		return;
	b->inl = 0;
	b->wr.num_sge = length ? 1 : 0;         /* (a length of 0: no entry, as rdma-core's rxe has it) */
	b->sge[0] = (struct ibv_sge){ .addr = addr, .length = length, .lkey = lkey };
}

static void rdmany_verbs_wr_set_sge_list(struct ibv_qp_ex *qpx, size_t num_sge, const struct ibv_sge *sg_list)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)qpx;
	struct rdmany_verbs_bwr *b = bwr_cur(qp);

	if (!b)
		return;
	if (num_sge > qp->cap.max_send_sge) {
		qp->batch_err = EINVAL;
		return;
	}
	b->inl = 0;
	b->wr.num_sge = (int)num_sge;
	if (num_sge)
		memcpy(b->sge, sg_list, num_sge * sizeof(*sg_list));
}

static void rdmany_verbs_wr_set_inline_data_list(struct ibv_qp_ex *qpx, size_t num_buf, const struct ibv_data_buf *buf_list)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)qpx;
	struct rdmany_verbs_bwr *b = bwr_cur(qp);
	size_t total = 0;

	if (!b)
		return;
	for (size_t i = 0; i < num_buf; i++) {
		if (buf_list[i].length > RDMANY_VERBS_MAX_INLINE - total) {
			qp->batch_err = EINVAL;         /* more than the device takes inline (max_inline_data) */
			return;
		}
		memcpy(b->data + total, buf_list[i].addr, buf_list[i].length);
		total += buf_list[i].length;
	}
	b->inl = 1;
	b->inl_len = (uint32_t)total;
	b->wr.send_flags |= IBV_SEND_INLINE;
}

static void rdmany_verbs_wr_set_inline_data(struct ibv_qp_ex *qpx, void *addr, size_t length)
{
	struct ibv_data_buf one = { .addr = addr, .length = length };

	rdmany_verbs_wr_set_inline_data_list(qpx, 1, &one);
}

/* The address of a datagram, as ibv_post_send carries it in wr.ud: installed for datagram queue pairs only (agent
 * C's, whose post reads it there). */
static void rdmany_verbs_wr_set_ud_addr(struct ibv_qp_ex *qpx, struct ibv_ah *ah, uint32_t remote_qpn, uint32_t remote_qkey)
{
	struct rdmany_verbs_bwr *b = bwr_cur((struct rdmany_verbs_qp *)qpx);

	if (!b)
		return;
	b->wr.wr.ud.ah = ah;
	b->wr.wr.ud.remote_qpn = remote_qpn;
	b->wr.wr.ud.remote_qkey = remote_qkey;
}

static void rdmany_verbs_wr_start(struct ibv_qp_ex *qpx)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)qpx;

	pthread_mutex_lock(&qp->wr_lock);
	qp->batch_n = 0;
	qp->batch_err = 0;
}

/* The batch, all or nothing (see the head of this section). */
static int post_batch(struct rdmany_verbs_qp *qp)
{
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)qp->ibv.send_cq;
	unsigned n = qp->batch_n;
	struct rdmany_verbs_swr *ws = malloc(n * sizeof(*ws));
	int rc = 0, one_sided, rma_sent = 0;

	if (!ws)
		return ENOMEM;
	/* the requests as ibv_post_send takes them: inline data from the batch's own copy */
	for (unsigned i = 0; i < n; i++) {
		struct rdmany_verbs_bwr *b = &qp->batch[i];

		b->wr.next = NULL;
		b->wr.sg_list = b->sge;
		if (b->inl) {
			b->sge[0] = (struct ibv_sge){ .addr = (uintptr_t)b->data, .length = b->inl_len, .lkey = 0 };
			b->wr.num_sge = 1;
		}
	}
	spin_lock(&scq->lock);
	spin_lock(&qp->lock);
#ifdef RDMANY_TESTING
	if (qrdmany_test_partial()) {
		for (unsigned i = 0; i < n && !rc; i++)
			if (!(rc = post_check(qp, &qp->batch[i].wr, &ws[i], &one_sided))) {
				rma_sent |= one_sided;
				rc = post_one(qp, scq, &ws[i]);
			}
		goto out;
	}
#endif
	for (unsigned i = 0; i < n && !rc; i++) {
		rc = post_check(qp, &qp->batch[i].wr, &ws[i], &one_sided);
		rma_sent |= one_sided;
		ws[i].last = i == n - 1;        /* the last request of the batch, as of a chain posted at once */
	}
	if (!rc && qp->sq_count + n > qp->cap.max_send_wr)
		rc = ENOMEM;                    /* room for all of them, or none is posted */
	for (unsigned i = 0; i < n && !rc; i++)
		rc = post_one(qp, scq, &ws[i]);
#ifdef RDMANY_TESTING
out:
#endif
	spin_unlock(&qp->lock);
	spin_unlock(&scq->lock);
	/* one-sided requests leave now, as from ibv_post_send (through the loop node for a loopback queue pair), and so
	 * does anything of a queue pair whose program sleeps on a completion channel (rdmany_verbs_qp_commit_at_post) */
	if ((rma_sent || __atomic_load_n(&qp->commit_post, __ATOMIC_RELAXED)) && qp_node(qp))
		rdmany_node_commit(qp_node(qp));
	free(ws);
	return rc;
}

static int rdmany_verbs_wr_complete(struct ibv_qp_ex *qpx)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)qpx;
	int rc = qp->batch_err ? qp->batch_err : qp->batch_n ? post_batch(qp) : 0;

	qp->batch_n = 0;
	qp->batch_err = 0;
	pthread_mutex_unlock(&qp->wr_lock);
	return rc;
}

static void rdmany_verbs_wr_abort(struct ibv_qp_ex *qpx)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)qpx;

	qp->batch_n = 0;
	qp->batch_err = 0;
	pthread_mutex_unlock(&qp->wr_lock);
}

uint64_t rdmany_verbs_send_ops_flags(void)
{
	uint64_t flags = 0;

	for (size_t i = 0; i < sizeof(g_send_ops) / sizeof(g_send_ops[0]); i++)
		flags |= g_send_ops[i].flag;
	return flags;
}

#define RDMANY_VERBS_OPS_RMA (IBV_QP_EX_WITH_SEND_WITH_IMM | IBV_QP_EX_WITH_RDMA_WRITE | IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM | \
		      IBV_QP_EX_WITH_RDMA_READ | IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP | IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD)
#define RDMANY_VERBS_OPS_ATOMIC (IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP | IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD)

/* What a queue pair of this device may ask for: the one-sided operations only where its back end does them, the
 * atomics only where it does those too (dev_rma, dev_atomic: what ibv_post_send checks). */
static uint64_t rdmany_verbs_send_ops_dev(struct rdmany_verbs_dev *d)
{
	uint64_t flags = rdmany_verbs_send_ops_flags();

	if (!dev_rma(d))
		flags &= ~(uint64_t)RDMANY_VERBS_OPS_RMA;
	if (!dev_atomic(d))
		flags &= ~(uint64_t)RDMANY_VERBS_OPS_ATOMIC;
	return flags;
}

/* The queue pair's struct ibv_qp_ex, for the operations of send_ops (the glue's twins; ibv_create_qp_ex). Once. */
struct ibv_qp_ex *rdmany_verbs_qp_ex_enable(struct ibv_qp *ibqp, uint64_t send_ops)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct ibv_qp_ex *qpx = &qp->qpx;

	if (qp->send_ops || !send_ops)
		return qp->send_ops ? qpx : NULL;
	pthread_mutex_init(&qp->wr_lock, NULL);
	qpx->comp_mask = 0;
	qpx->wr_set_sge = rdmany_verbs_wr_set_sge;
	qpx->wr_set_sge_list = rdmany_verbs_wr_set_sge_list;
	qpx->wr_set_inline_data = rdmany_verbs_wr_set_inline_data;
	qpx->wr_set_inline_data_list = rdmany_verbs_wr_set_inline_data_list;
	if (ibqp->qp_type == IBV_QPT_UD)
		qpx->wr_set_ud_addr = rdmany_verbs_wr_set_ud_addr;
	qpx->wr_start = rdmany_verbs_wr_start;
	qpx->wr_complete = rdmany_verbs_wr_complete;
	qpx->wr_abort = rdmany_verbs_wr_abort;
	for (size_t i = 0; i < sizeof(g_send_ops) / sizeof(g_send_ops[0]); i++)
		if (send_ops & g_send_ops[i].flag)
			g_send_ops[i].install(qpx);
	qp->send_ops = send_ops;
	return qpx;
}

/* Base attributes (protection domain required) and send operations, nothing else: XRC, create flags, TSO and receive
 * hashing are refused (EOPNOTSUPP), and so is any operation this engine does not carry. */
struct ibv_qp *ibv_create_qp_ex(struct ibv_context *context, struct ibv_qp_init_attr_ex *a)
{
	uint64_t ops = (a->comp_mask & IBV_QP_INIT_ATTR_SEND_OPS_FLAGS) ? a->send_ops_flags : 0;
	struct ibv_qp_init_attr init;
	struct ibv_qp *qp;

	if (a->comp_mask & ~(uint32_t)(IBV_QP_INIT_ATTR_PD | IBV_QP_INIT_ATTR_SEND_OPS_FLAGS)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (!(a->comp_mask & IBV_QP_INIT_ATTR_PD) || !a->pd || a->pd->context != context) {
		errno = EINVAL;
		return NULL;
	}
	if (ops & ~rdmany_verbs_send_ops_dev(((struct rdmany_verbs_ctx *)context)->dev)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	/* a datagram queue pair's sends take their own path (ud_post_send), which the batch does not go through yet:
	 * no ibv_qp_ex for one (refused rather than posted the wrong way) */
	if (ops && a->qp_type == IBV_QPT_UD) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	memset(&init, 0, sizeof(init));
	init.qp_context = a->qp_context;
	init.send_cq = a->send_cq;
	init.recv_cq = a->recv_cq;
	init.srq = a->srq;
	init.cap = a->cap;
	init.qp_type = a->qp_type;
	init.sq_sig_all = a->sq_sig_all;
	if (!(qp = ibv_create_qp(a->pd, &init)))
		return NULL;
	a->cap = init.cap;
	rdmany_verbs_qp_ex_enable(qp, ops);
	return qp;
}

struct ibv_qp_ex *ibv_qp_to_qp_ex(struct ibv_qp *ibqp)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;

	return qp->send_ops ? &qp->qpx : NULL;
}
#endif

static int rdmany_verbs_post_recv(struct ibv_qp *ibqp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad_wr)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *rcq = (struct rdmany_verbs_cq *)ibqp->recv_cq;
	int rc = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	if (qp->ud)
		return ud_post_recv(qp, rcq, wr, bad_wr);

	if (qp->srq) {                          /* its receives are the shared queue's (ibv_post_srq_recv) */
		if (bad_wr)
			*bad_wr = wr;
		return EINVAL;
	}
	spin_lock(&rcq->lock);
	spin_lock(&qp->lock);
	for (; wr; wr = wr->next) {
		struct rdmany_verbs_rwr r = { .wr_id = wr->wr_id, .niov = wr->num_sge };
		/* a receive of no buffer is a receive (NCCL posts them for its writes with immediate) */
		if (ibqp->state == IBV_QPS_RESET || wr->num_sge < 0 || (unsigned)wr->num_sge > qp->cap.max_recv_sge) {
			rc = EINVAL;
			break;
		}
		if ((rc = sges_to_iov(qp->dev, wr->sg_list, wr->num_sge, r.iov, &r.region, &r.region_len)))
			break;
		/* the peer's message is written there: each entry's region must allow local writes (verbs' rule; a region
		 * without it, read-only pages perhaps, would let the peer fault this process: protection review, L4) */
		for (int i = 0; i < wr->num_sge && !rc; i++) {
			struct ibv_mr *m = mr_of_key(qp->dev, wr->sg_list[i].lkey);
			if (!m || !(((struct rdmany_verbs_mr *)m)->access & IBV_ACCESS_LOCAL_WRITE))
				rc = EINVAL;
			r.keys[i] = wr->sg_list[i].lkey;
		}
		if (rc)
			break;
		if (!qp->chan) {
			if (qp->early_count == qp->cap.max_recv_wr) {
				rc = ENOMEM;
				break;
			}
			qp->early[qp->early_count++] = r;
			continue;
		}
		int prc = rdmany_chan_post_recv(qp->chan, r.iov, r.niov, r.wr_id, r.region, r.region_len, r.keys);
		if (prc == -EPIPE) {
			qp_chan_failed(qp);
			if (!cq_room(rcq)) {
				rc = ENOMEM;
				break;
			}
			cq_push(rcq, qp, r.wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
		} else if (prc) {
			rc = prc == -ENOBUFS ? ENOMEM : -prc;
			break;
		}
	}
	spin_unlock(&qp->lock);
	spin_unlock(&rcq->lock);
	if (rc && bad_wr)
		*bad_wr = wr;
	if (pt) {
		VPROF_ADD(recv_t, rdmany_prof_ticks() - pt);
		VPROF_ADD(recv_n, 1);
	}
	return rc;
}

int rdmany_verbs_post_recv_dead(struct ibv_qp *ibqp, uint64_t wr_id, const struct ibv_sge *sg, int num)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *rcq = (struct rdmany_verbs_cq *)ibqp->recv_cq;
	struct rdmany_verbs_rwr r = { .wr_id = wr_id, .niov = num, .dead = 1 };
	int rc = 0;

	if (num < 0 || (unsigned)num > qp->cap.max_recv_sge)
		return EINVAL;
	for (int i = 0; i < num; i++) {
		r.iov[i].base = (void *)(uintptr_t)sg[i].addr;     /* never written: only their lengths count */
		r.iov[i].len = sg[i].length;
	}
	spin_lock(&rcq->lock);
	spin_lock(&qp->lock);
	if (ibqp->state == IBV_QPS_RESET) {
		rc = EINVAL;
	} else if (!qp->chan) {
		if (qp->early_count == qp->cap.max_recv_wr)
			rc = ENOMEM;
		else
			qp->early[qp->early_count++] = r;
	} else {
		int prc = rdmany_chan_post_recv_dead(qp->chan, r.iov, r.niov, wr_id);
		if (prc == -EPIPE) {
			qp_chan_failed(qp);
			if (!cq_room(rcq))
				rc = ENOMEM;
			else
				cq_push(rcq, qp, wr_id, IBV_WC_WR_FLUSH_ERR, IBV_WC_RECV, 0);
		} else if (prc) {
			rc = prc == -ENOBUFS ? ENOMEM : -prc;
		}
	}
	spin_unlock(&qp->lock);
	spin_unlock(&rcq->lock);
	return rc;
}

/* A pair's lock for cq_progress: taken, or in a link helper's pass (a glue's rdmany_verbs_cq_pending) only tried: a pass never
 * waits for a lock that a long send may hold (pass_skips). 1: held. */
static int cq_qp_lock(struct rdmany_verbs_qp *qp, int pass)
{
	if (!pass) {
		spin_lock(&qp->lock);
		return 1;
	}
	return spin_trylock(&qp->lock);
}

/* What a poll does before it takes completions: the progress of every queue pair of the queue. Queue lock
 * held. In a link helper's pass (a glue's rdmany_verbs_cq_pending, from rdmany_link_pass) the pairs of another link that has
 * a helper are left to that helper, receive and send alike (a receive's look commits the link's stores, and a commit
 * may wait for the peer's window: pass_skips), and a pair whose lock is taken is left to the next pass. */
static void cq_progress(struct rdmany_verbs_cq *cq)
{
	int pass = rdmany_pass_link != NULL;

	/* A poll is a commit point: what the application's sends wrote leaves with it. A queue with receive
	 * queue pairs gets that from their progress; one that carries only send completions must ask, or a
	 * send posted just before waits for the link's helper thread (a millisecond). */
	if (!cq->recv_qps && cq->send_qps && cq->send_qps->dev->node &&
	    !(pass && pass_skips_ep(rdmany_node_ep(cq->send_qps->dev->node)))) {
		rdmany_node_commit(cq->send_qps->dev->node);
		if (cq->send_qps->dev->loop)
			rdmany_node_commit(cq->send_qps->dev->loop);       /* and its loop node's (section 29) */
	}
	/* With queue pairs of a shared receive queue the walk starts one queue pair further on at each poll: when the
	 * queue's receives are scarce, the first queue pair walked takes them, and it must not always be the same. Both
	 * walks dispatch datagram queue pairs to their own receive path. */
	struct rdmany_verbs_qp *start = cq->recv_qps;
	if (cq->nsrq && cq->nrecv > 1)
		for (unsigned k = cq->rr++ % cq->nrecv; k && start; k--)
			start = start->next_recv;
	if (!start)
		start = cq->recv_qps;
	for (struct rdmany_verbs_qp *qp = start; qp; qp = qp->next_recv) {
		if (!cq_qp_lock(qp, pass))
			continue;
		if (pass && pass_skips(qp))
			;
		else if (pass_note(qp), qp->ud)
			ud_recv_progress(qp, cq);
		else
			recv_progress(qp, cq);
		spin_unlock(&qp->lock);
	}
	for (struct rdmany_verbs_qp *qp = cq->recv_qps; qp && qp != start; qp = qp->next_recv) {
		if (!cq_qp_lock(qp, pass))
			continue;
		if (pass && pass_skips(qp))
			;
		else if (pass_note(qp), qp->ud)
			ud_recv_progress(qp, cq);
		else
			recv_progress(qp, cq);
		spin_unlock(&qp->lock);
	}
	for (struct rdmany_verbs_qp *qp = cq->send_qps; qp; qp = qp->next_send) {
		if (!qp->sq_count && !qp->held_count)
			continue;
		if (!cq_qp_lock(qp, pass))
			continue;
		if (!(pass && pass_skips(qp))) {
			pass_note(qp);
			if (qp->held_count)
				held_progress(qp, cq);
			send_progress(qp, cq);
		}
		spin_unlock(&qp->lock);
	}
}

/* Glue: a poll that takes nothing. The queue's progress runs, as in ibv_poll_cq (messages that arrived are
 * taken into their receives, sends go on), and the number of completions waiting is returned. For a thread
 * that stands in for an application asleep on a completion channel. */
int rdmany_verbs_cq_pending(struct ibv_cq *ibcq)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	int n;

	/* in a link helper's pass (a glue's), never a wait for the queue's lock, which a long send may hold: "not now" */
	if (rdmany_pass_link) {
		if (!spin_trylock(&cq->lock))
			return 0;
	} else {
		spin_lock(&cq->lock);
	}
	cq_progress(cq);
	n = (int)cq->count;
	spin_unlock(&cq->lock);
	return n;
}

void rdmany_verbs_qp_commit_at_post(struct ibv_qp *ibqp, int on)
{
	__atomic_store_n(&((struct rdmany_verbs_qp *)ibqp)->commit_post, on != 0, __ATOMIC_RELAXED);
}

/* Glue: the set-up of a queue pair that was given its peer, for a thread that is not the application's:
 * its channel's steps and the credits of receives already posted; no message is taken. Once the channel is up,
 * what the application posted before it was leaves now: a requester may post right after its transition to
 * ready-to-send and then wait on memory, calling nothing (FastReduce's exchange, RCCL's proxy), and through the
 * provider the channel comes up after that post (the link opens at ready-to-receive). 1: settled (the channel is
 * up, or the queue pair has failed), 0: not yet. */
/* rdmany_verbs_qp_settle's work, its send queue's lock and its own held; *sent: the requests that left (to be committed once
 * the locks are released). quiet: the back end's progress is the caller's (unsettled_progress). 1: settled. */
static int qp_settle_locked(struct rdmany_verbs_qp *qp, struct rdmany_verbs_cq *scq, unsigned int *sent, int quiet)
{
	int rc;

	*sent = 0;
	if (qp->srq && !qp->dead && qp->chan && qp->srq_out < srq_ceiling())
		srq_offer(qp);          /* the credits of a queue pair attached to a shared receive queue */
	rc = qp->dead || !qp->chan ? 1 : quiet ? rdmany_chan_settle_quiet(qp->chan) : rdmany_chan_settle(qp->chan);
	/* a peer of another release: the queue pair fails now and the policy is told, whether the application calls
	 * or not (any other death waits for the application's next call, as the quiet rule wants) */
	if (rc == -EPIPE && rdmany_chan_refused(qp->chan))
		qp_chan_failed(qp);
	if (rc == 1 && !qp->dead && qp->sq_count) {
		*sent = qp->sq_count;
		send_progress(qp, scq);
		*sent -= qp->sq_count;          /* those that left */
	}
	return rc != 0;
}

int rdmany_verbs_qp_settle(struct ibv_qp *ibqp)
{
	struct rdmany_verbs_qp *qp = (struct rdmany_verbs_qp *)ibqp;
	struct rdmany_verbs_cq *scq = (struct rdmany_verbs_cq *)ibqp->send_cq;
	unsigned int sent;
	int done;

	if (rdmany_pass_link) {
		/* in a link helper's pass (a glue's): never a wait for a lock that a long send may hold, "not settled yet"
		 * instead; the next pass tries again */
		if (!spin_trylock(&scq->lock))
			return 0;
		if (!spin_trylock(&qp->lock)) {
			spin_unlock(&scq->lock);
			return 0;
		}
	} else {
		spin_lock(&scq->lock);          /* the order of a post and of a poll: the queue's, then the pair's */
		spin_lock(&qp->lock);
	}
	/* from a glue's pass in another link's helper: left to its own link's helper's pass (pass_skips), not settled */
	done = pass_skips(qp) ? (sent = 0, 0) : (pass_note(qp), qp_settle_locked(qp, scq, &sent, 0));
	spin_unlock(&qp->lock);
	spin_unlock(&scq->lock);
	if (sent && qp->dev->node)
		rdmany_node_commit(qp->dev->node);
	return done;
}

/* Every pair on g_unsettled: its channel's steps until it is up or has failed, as rdmany_verbs_qp_settle takes them (and what
 * the application posted before it was up leaves then). From the link's helper only (verbs_pass), which has just
 * applied what arrived: the steps run without the back end's progress, and each endpoint the walk touched gets it once
 * at the end, so that what the steps stored (slots, echoes, credits) leaves in this pass. A full progress per pair cost
 * about 5 us each (the review of 24b7ca0d, rv-unsettled-cost: 4,000 waiting pairs put the round trip of a working one
 * at 10 to 23 us). A walk under way in another link's helper does its own link's pairs; a pair whose queue or own lock
 * is taken is left to the next pass, and a pair of another link that has a helper to that helper's (pass_skips). A pair reset since its binding has no channel: settled, it leaves the list (its next binding puts
 * it back). */
#define UNSETTLED_EPS 8
static RDMANY_SAN_NOINLINE void unsettled_progress(void)        /* a witness names it (backend.h) */
{
	struct rdmany_link_ep *eps[UNSETTLED_EPS];
	unsigned neps = 0;

	if (!atomic_load_explicit(&g_nunsettled, memory_order_relaxed) || !spin_trylock(&g_unsettled_lock))
		return;
	for (struct rdmany_verbs_qp **pp = &g_unsettled; *pp;) {
		struct rdmany_verbs_qp *qp = *pp;
		struct rdmany_verbs_cq *scq;
		unsigned int sent = 0;
		int done = 0, t = 0;

#ifdef RDMANY_TESTING
		t = test_walk_state(qp, 0);
		if (t == 2) {
			*pp = qp->next_unsettled;
			qp->on_unsettled = 0;
			atomic_fetch_sub_explicit(&g_nunsettled, 1, memory_order_relaxed);
			continue;
		}
		if (t == 1) {
			pp = &qp->next_unsettled;
			continue;
		}
#endif
		scq = (struct rdmany_verbs_cq *)qp->ibv.send_cq;
		if (spin_trylock(&scq->lock)) {
			if (spin_trylock(&qp->lock)) {
#ifdef RDMANY_TESTING
				t = test_walk_state(qp, 1);
#endif
				if (t == 2) {
					done = 1;       /* (the tests' detector) off the list, nothing more of it read */
				} else if (t == 0 && !pass_skips(qp)) {
					pass_note(qp);
					struct rdmany_link_ep *ep = qp->chan && !qp->dead ? rdmany_chan_ep(qp->chan) : NULL;
					unsigned k = 0;
					while (ep && k < neps && eps[k] != ep)
						k++;
					if (ep && k == neps) {
						if (neps < UNSETTLED_EPS)
							eps[neps++] = ep;
						else
							rdmany_progress(ep, 1);    /* more endpoints than the walk keeps: as before */
					}
					done = qp_settle_locked(qp, scq, &sent, 1);
				}
				spin_unlock(&qp->lock);
			}
			spin_unlock(&scq->lock);
		}
		if (sent && qp->dev->node)
			rdmany_node_commit(qp->dev->node);
		if (done) {
			*pp = qp->next_unsettled;
			qp->on_unsettled = 0;
			atomic_fetch_sub_explicit(&g_nunsettled, 1, memory_order_relaxed);
		} else {
			pp = &qp->next_unsettled;
		}
	}
	/* under g_unsettled_lock: a destroy waits on it before its channel, and its node, may go */
	for (unsigned k = 0; k < neps; k++)
		rdmany_progress(eps[k], 1);
	spin_unlock(&g_unsettled_lock);
}

/* The verbs layer's part of a link helper's pass (rdmany_verbs_pass_hook): the sends queued for want of room
 * (g_queued), then the pairs not yet up (g_unsettled). */
static void verbs_pass(void)
{
	queued_progress();
	unsettled_progress();
}

static int rdmany_verbs_poll_cq(struct ibv_cq *ibcq, int num_entries, struct ibv_wc *wc)
{
	struct rdmany_verbs_cq *cq = (struct rdmany_verbs_cq *)ibcq;
	int n = 0;
	uint64_t pt = vprof_on() ? rdmany_prof_ticks() : 0;

	spin_lock(&cq->lock);
	cq_progress(cq);
	while (n < num_entries && cq->count) {
		wc[n++] = cq->ring[cq->head];
		cq->head = (cq->head + 1) % cq->cap;
		cq->count--;
	}
	spin_unlock(&cq->lock);
	queued_progress();      /* the sends other pairs queued go on too, as on a host channel adapter (g_queued) */
	if (pt) {
		uint64_t d = rdmany_prof_ticks() - pt;
		if (n) {
			VPROF_ADD(poll_hit_t, d);
			VPROF_ADD(poll_hit_n, 1);
			VPROF_ADD(poll_wc, (uint64_t)n);
		} else {
			VPROF_ADD(poll_empty_t, d);
			VPROF_ADD(poll_empty_n, 1);
		}
	}
	return n;
}

const char *ibv_wc_status_str(enum ibv_wc_status status)
{
	switch (status) {
	case IBV_WC_SUCCESS: return "success";
	case IBV_WC_LOC_LEN_ERR: return "local length error";
	case IBV_WC_WR_FLUSH_ERR: return "work request flushed";
	case IBV_WC_REM_INV_REQ_ERR: return "remote invalid request";
	case IBV_WC_REM_ACCESS_ERR: return "remote access error";
	case IBV_WC_REM_OP_ERR: return "remote operation error";
	case IBV_WC_RETRY_EXC_ERR: return "transport retry counter exceeded";
	case IBV_WC_LOC_PROT_ERR: return "local protection error";
	case IBV_WC_GENERAL_ERR: return "general error";
	default: return "error";
	}
}
