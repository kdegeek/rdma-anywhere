// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * provider.c - the provider `rdmany`, its glue for rdma-core: loaded by the
 * stock libibverbs and matched to the devices of the system it runs on, it
 * gives every verbs object the application sees a twin in the provider's
 * engine. This file is the same on every system. What a system does for it
 * (how devices are matched, where an object's record and numbers come from,
 * what owns a cable's lanes) is behind the seam of rdmany_sys.h, one file
 * per system: on Linux, provider_linux.c makes every object through the
 * kernel's commands, which gives each a handle and a number and lets the
 * kernel undo them when the process dies.
 *
 * The data path is not in this file: queue pairs and completion queues live
 * in the provider's engine (the library's verbs layer over its backends and
 * link drivers, linked in under other names), whose link driver reaches the
 * rings through this device's commands and mapping keys. Each object the
 * application sees has a twin there; posting and polling go straight to it.
 *
 * When things happen. The system's objects and their numbers come first: a
 * queue pair's number and a region's keys are on record there, known to
 * the application at once. Nothing of the cable is touched until a queue
 * pair is given its peer (ready-to-receive): then the device's lanes are
 * claimed, once per process whatever the number of contexts on the device,
 * the paths are enabled, a first frame may leave, and the engine's twins are
 * made with the numbers the application already holds. A context that only
 * queries, registers memory or holds queue pairs with no peer holds nothing
 * of the cable. With routing (RDMANY_NODE) the destination may be a host
 * behind the cable's peer: the context is bound to that node.
 *
 * Separate links, or one over several cables. Each cable position is a device
 * with a link of its own, rdma-core's norm of one device per port, unless
 * RDMANY_JOIN_DEVICES=rdmany0,rdmany1 names devices whose cables go to one
 * host: their contexts then share one link over all those cables' lanes (the
 * engine's stripe), while each device keeps its own GIDs, LID and name.
 * Refused, with a line, where the system's facts prove different hosts;
 * otherwise the wire decides, cable by cable (rdmany_join.h). RDMANY_JOIN=auto
 * is answered with a line and separate links: joining by itself waits for a
 * host identifier on the wire. One line per process says which it is.
 *
 * Built against the private interface of one rdma-core generation: the file
 * name of the plug-in carries it (librdmany-rdmav<N>.so).
 */
#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

#include <infiniband/driver.h>

#include "rdmany/glue.h"
#include "rdmany_join.h"
#include "rdmany_links.h"
#include "rdmany_sys.h"
#include "rdmanydv.h"

#define RDMANY_VERSION RDMANY_RELEASE_VERSION

/* The engine (the library's verbs layer over its backends and link drivers), linked in with its `ibv_*`
 * entry points renamed `eng_ibv_*`: the same public structure layouts, its own objects. */
struct ibv_context *eng_ibv_open_device(struct ibv_device *device);
int eng_ibv_close_device(struct ibv_context *context);
struct ibv_pd *eng_ibv_alloc_pd(struct ibv_context *context);
int eng_ibv_dealloc_pd(struct ibv_pd *pd);
int eng_ibv_dereg_mr(struct ibv_mr *mr);
struct ibv_cq *eng_ibv_create_cq(struct ibv_context *context, int cqe, void *cq_context,
				 struct ibv_comp_channel *channel, int comp_vector);
int eng_ibv_destroy_cq(struct ibv_cq *cq);
int eng_ibv_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int attr_mask);
int eng_ibv_destroy_qp(struct ibv_qp *qp);
int eng_ibv_query_port(struct ibv_context *context, uint8_t port_num, struct ibv_port_attr *port_attr);
int eng_ibv_destroy_ah(struct ibv_ah *ah);
struct ibv_srq *eng_ibv_create_srq(struct ibv_pd *pd, struct ibv_srq_init_attr *srq_init_attr);
int eng_ibv_modify_srq(struct ibv_srq *srq, struct ibv_srq_attr *srq_attr, int srq_attr_mask);
int eng_ibv_destroy_srq(struct ibv_srq *srq);

#define RDMANY_MAX_CABLES	4	/* the route layer's limit (RDMANY_ROUTE_MAX_CABLES) */
/* Routed peers this process reaches: (one of the node's cables, a far node) pairs, an engine device each (a fabric of
 * 24 nodes over two cables needs 46). The engine holds that many devices and more (RDMANY_VERBS_MAX_DEVS, 512). */
#define RDMANY_MAX_FAR		256
/* The engine's links: one per cable position or join the process holds (32 is far more than a host has) and one
 * per routed peer. A device whose link finds no entry is refused with a line: a loss on it would go untold. */
#define RDMANY_MAX_LINKS	(32 + RDMANY_MAX_FAR)

struct rdmany_device {
	struct verbs_device vdev;
	/* Queue pair numbers where the system does not choose them (rdmany_sys_chooses_qpn): the glue's, unique on
	 * the device in this process, generation << RDMANY_QPN_INDEX_BITS | index (rdmany_qpn_take). g_lock. */
	uint64_t *qpn_used, *qpn_genset;
	uint8_t *qpn_gen;
};

/*
 * A cable position as this process holds it, or the positions of a join as one link (RDMANY_JOIN_DEVICES: the
 * section "Separate links, or one over several cables" below). The application may open the device several times
 * (one context per peer is the habit of the programs this serves, and a host behind the cable's peer is reached
 * through the same device): the lanes are claimed once, by what the system gives the process for that
 * (rdmany_sys_cable), and every context of the application on that device, or on any device of the join, shares
 * them.
 */
struct rdmany_trunk {
	struct rdmany_trunk *next;
	char name[RDMANY_JOIN_LABEL_MAX];	/* the device's name; a join's: its devices' joined by '+' */
	char members_key[RDMANY_JOIN_LABEL_MAX];/* order-independent sorted member key for trunk reuse */
	int ncables;				/* 1; a join's cables */
	struct rdmany_sys_cable *cable[RDMANY_JOIN_MAX];	/* what owns the lanes for this process, on this system,
								 * in the link's order */
	unsigned int peer_end;			/* a join's far end, as its first cable numbers the ends */
	char spec[RDMANY_LINK_SPEC_MAX];	/* the engine's name of the link: the cable's, or theirs joined by '+' */
	struct ibv_device *eng_dev;	/* the engine's device on the cable itself (no routing) */
	struct rdmany_link *link;
	int refs;
	uint64_t ud_said[RDMANY_UD_NCOUNTS];	/* the datagram counts last reported to the system (rdmany_ud_counts) */
};
_Static_assert(RDMANY_JOIN_NAME_MAX >= IBV_SYSFS_NAME_MAX && RDMANY_LINK_LABEL_MAX >= RDMANY_JOIN_LABEL_MAX,
	       "a join holds device names, and the link table its label");

/* A routed peer: the engine's device for (one of the node's cables, a far node). */
struct rdmany_far {
	int cable;
	unsigned int node;
	struct ibv_device *eng_dev;
	struct rdmany_link *link;
};

/* The engine's links this process has opened (rdmany_links.h). */
_Static_assert(RDMANY_LINK_LABEL_MAX >= IBV_SYSFS_NAME_MAX + 16, "a link's label holds a device's name");
static struct rdmany_link g_links[RDMANY_MAX_LINKS];
#define G_NLINKS (sizeof(g_links) / sizeof(g_links[0]))
static int g_on_loss_error;		/* RDMANY_ON_LINK_LOSS=error; the default is to stop the process */
static int g_on_loss_explicit;		/* RDMANY_ON_LINK_LOSS was set, to "abort" or "error": it then holds for
					 * queue pairs whose owner reads their statuses too */
static int rdmany_qp_reads(uint32_t qp_num);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_trunk *g_trunks;
static int g_rc_off;			/* RDMANY_RC=off: reliable connected queue pairs are refused */
static int g_ud_off;			/* RDMANY_UD=0: datagram queue pairs are refused (the engine's links do not
					 * announce them either) */
static int g_no_helper;			/* RDMANY_TB_HELPER_US=0: no helper thread, so no completion events */
static int g_test_glue_wait;		/* RDMANY_TEST_GLUE_EVENT_COUNT=1: the glue waits for a queue's
					 * acknowledgements at its destruction even where the system does */
/* The lock of the work done for an application that is not calling (see that section); engine transitions
 * of a queue pair take it too. */
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- a trace of the event path (RDMANY_EVENT_TRACE) -----------------------------------------------------
 *
 * RDMANY_EVENT_TRACE=<path>, a bench setting: the process notes the moments of its event path in <path>.<pid>, a file
 * mapped into memory, so that what was noted survives an exit that runs no handler and a kill. Records of 16 bytes,
 * little-endian on the hosts concerned: the CLOCK_MONOTONIC time in nanoseconds (64 bits), the kind (an ASCII letter in
 * 32 bits; 0: no record) and a value (32 bits). Kinds: P a post_send is called (value: the queue pair's number), C it
 * returned (its result), A a queue is armed, W a helper's pass begins with a queue armed, S a completion was found
 * waiting in an armed queue (value 0: by a helper's pass, 1: in the application's post_send, 2: among the glue's own),
 * R its event was written (the system's call returned), E the application took an event (ibv_get_cq_event), Q a poll
 * handed out a completion (value: its opcode). The ends of an exchange on one host share the clock, so their files
 * line up into its stages (evtrace-join.py, beside the events note). Off, it costs a load per call of the data path;
 * on, the first RDMANY_EVT_MAX records are kept. */
struct rdmany_evt {
	uint64_t t;
	uint32_t kind, val;
};
#define RDMANY_EVT_MAX (1u << 18)
static struct rdmany_evt *g_evt;
static unsigned int g_evt_n;

static void rdmany_evt_put(uint32_t kind, uint32_t val)
{
	unsigned int i = __atomic_fetch_add(&g_evt_n, 1, __ATOMIC_RELAXED);
	struct timespec ts;

	if (i >= RDMANY_EVT_MAX)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	g_evt[i].t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	g_evt[i].val = val;
	__atomic_store_n(&g_evt[i].kind, kind, __ATOMIC_RELEASE);
}

static inline void rdmany_evt(uint32_t kind, uint32_t val)
{
	if (__builtin_expect(g_evt != NULL, 0))
		rdmany_evt_put(kind, val);
}

static void rdmany_evt_init(void)
{
	const char *v = getenv("RDMANY_EVENT_TRACE");
	size_t len = (size_t)RDMANY_EVT_MAX * sizeof(struct rdmany_evt);
	char path[512];
	void *m;
	int fd;

	if (!v || !*v)
		return;
	snprintf(path, sizeof(path), "%s.%d", v, (int)getpid());
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || ftruncate(fd, (off_t)len)) {
		fprintf(stderr, "rdmany: RDMANY_EVENT_TRACE: %s cannot be made (%s); no trace\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return;
	}
	m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) {
		fprintf(stderr, "rdmany: RDMANY_EVENT_TRACE: %s cannot be mapped (%s); no trace\n", path, strerror(errno));
		return;
	}
	g_evt = m;
}

static void rdmany_link_pass(const char *spec);
struct rdmany_cq;
struct rdmany_qp;
static void rdmany_ev_forget_cq(struct rdmany_cq *cq);
static void rdmany_ev_forget_qp(struct rdmany_qp *qp);
static int rdmany_req_notify_cq(struct ibv_cq *ibcq, int solicited_only);
static void rdmany_evc_live(struct rdmany_cq *cq);
static void rdmany_evc_wait(struct rdmany_cq *cq);
static void rdmany_qp_event(struct ibv_qp *eng, int event);
static void rdmany_srq_event(struct ibv_srq *eng, int event);
static int rdmany_srq_offered(struct ibv_context *context);
/* Routing (the engine's route layer, RDMANY_NODE and RDMANY_NODES as it reads them): this process is one
 * node of a set of hosts joined by cables, and a queue pair's destination may be a host behind the cable's
 * peer. The node's cables are the devices of RDMANY_ROUTE_DEVICES, in that order, or, without it, the one
 * device of the first context that is given a peer. */
static struct {
	unsigned int me;		/* 0: no routing */
	int ncables, refs;
	struct rdmany_trunk *cable[RDMANY_MAX_CABLES];
	struct rdmany_far far[RDMANY_MAX_FAR];
	int nfar;
} g_route;

struct rdmany_context {
	struct verbs_context vctx;
	struct rdmany_sys_ctx *sys;	/* the system's part */
	pthread_mutex_t lock;
	struct rdmany_trunk *trunk;	/* from the first queue pair that is given its peer */
	struct ibv_context *eng;	/* the engine's context, opened at that moment */
	struct rdmany_link *link;	/* the engine's link its queue pairs live on */
	unsigned int port;		/* which end of the cable this is, as the system side numbers the ends
					 * (1 or 2 on Linux; any number from 1 to 254 that the engine's link
					 * uses, the peer's being another) */
	unsigned int peer_end;		/* and the other host's end */
	unsigned int peer;		/* the engine's name of this context's peer: the other end, or a node */
	int routed;
	struct rdmany_pd *pds;		/* what the application made: each gets its twin in the engine */
	struct rdmany_cq *cqs;		/* when the context is given its peer, or at once after that */
	struct rdmany_mr *mrs;
	struct rdmany_qp *qps;
	unsigned int err_seen;		/* the engine's count of queue pairs failed (rdmany_verbs_qp_error_gen) when last
					 * looked at */
	struct rdmany_ah *ahs;
	struct rdmany_srq *srqs;
	struct rdmany_join ctx_join;	/* per-context join or single-device override (rdmanydv_set_join_devs) */
	struct rdmany_context *all_next;	/* g_contexts: the asynchronous events the helper raises (g_ctx_lock) */
};

struct rdmany_pd {
	struct ibv_pd ibv_pd;
	struct ibv_pd *eng;
	struct rdmany_pd *next;
};

/* What an address names, from a context's device (rdmany_resolve). */
enum {
	RDMANY_DEST_FAR_END = 1,	/* without routing: the host at the other end of the cable, whatever the address */
	RDMANY_DEST_NODE,		/* with routing: a node of the fabric (`node`) */
	RDMANY_DEST_LOCAL,		/* this device itself (rdmany_addr_is_own); with routing also its own node */
	RDMANY_DEST_MCAST,		/* a multicast group */
};

struct rdmany_dest {
	int kind;
	unsigned int node;		/* RDMANY_DEST_NODE: 1 to 254; RDMANY_DEST_FAR_END: the far end's number */
};

/* An address handle (the engine's design notes, section 24): the system's record (on Linux the kernel's twin, which
 * checks the address and counts the handles), what the resolver read of the address when it was made, and, once
 * the context has its engine, the engine's twin that datagram sends name. */
struct rdmany_ah {
	struct ibv_ah ibv_ah;
	struct ibv_ah_attr attr;
	union ibv_gid sgid;		/* this end's GID at attr.grh.sgid_index when the handle was made (its GRH's) */
	struct rdmany_dest dest;
	struct ibv_ah *eng;
	struct rdmany_ah *next;
};

struct rdmany_mr {
	struct verbs_mr vmr;
	struct ibv_mr *eng;		/* carries the kernel's key */
	struct rdmany_mr *next;
	int access;
	uint64_t iova;			/* the address a peer names its first byte by (the application's hca_va) */
};

struct rdmany_cq {
	struct ibv_cq ibv_cq;
	struct ibv_cq *eng;
	int cqe;
	struct rdmany_cq *next;
	struct rdmany_cq *ev_next;	/* g_armed */
	int armed;			/* someone asked to be told (ibv_req_notify_cq) and was not yet. Written under
					 * g_ev_lock; read without it only as a hint (rdmany_post_raise) */
	/* a queue made with a channel, its events (g_evc_lock): */
	struct rdmany_cq *live_next;	/* g_live */
	int live;			/* on g_live: made, and not yet closed by its destruction */
	uint32_t ev_written;		/* put on its channel by the system */
	uint32_t ev_read;		/* handed to the application (the library's acknowledgements are its own) */
	uint32_t ev_taken;		/* of those, counted when the system's reader asked, and not yet seen by the
					 * provider's cq_event entry */
	unsigned int glue_wc;		/* flush completions the glue holds for this queue, of queue pairs moved to
					 * the error state with no twin (ctx->lock; read alone, atomically, by a poll) */
};

/* A receive posted before the queue pair has its twin (the usual order: receives first, then the peer). */
struct rdmany_early {
	uint64_t wr_id;
	int num_sge;
	struct ibv_sge sge[RDMANY_MAX_SGE];
};

/* Asynchronous events the engine named (its hooks) and the glue has still to raise (rdmany_raise_events): bits of an
 * object's ev_due. */
#define RDMANY_EV_LAST_WQE	1u	/* IBV_EVENT_QP_LAST_WQE_REACHED */
#define RDMANY_EV_FATAL		2u	/* IBV_EVENT_QP_FATAL */
#define RDMANY_EV_ACCESS	4u	/* IBV_EVENT_QP_ACCESS_ERR */
#define RDMANY_EV_REQ		8u	/* IBV_EVENT_QP_REQ_ERR */
#define RDMANY_EV_LIMIT		16u	/* IBV_EVENT_SRQ_LIMIT_REACHED */

/* A shared receive queue. Its twin is made when the context gets its engine (rdmany_twins), or at once on a context
 * that has it; until then the receives posted and the limit armed are kept here, and given to the twin. */
struct rdmany_srq {
	struct ibv_srq ibv_srq;
	struct ibv_srq *eng;
	struct rdmany_srq *next;
	struct ibv_srq_init_attr init;	/* as granted */
	unsigned int limit;		/* armed before the twin exists */
	struct rdmany_early *early;	/* room for init.attr.max_wr receives, in the order posted */
	unsigned int nearly;
	uint32_t ev_due;		/* RDMANY_EV_LIMIT (atomic) */
};
struct rdmany_qp {
	union {				/* rdma-core's verbs_qp, whose union puts struct ibv_qp_ex over struct ibv_qp */
		struct ibv_qp ibv_qp;
		struct verbs_qp vqp;
	};
	struct ibv_qp *eng;		/* made when the queue pair is given its peer; carries the kernel's number */
	struct rdmany_qp *next;
	int glue_qpn;			/* its number is the glue's (rdmany_qpn_take), given back at its destruction */
	struct ibv_qp_init_attr init;	/* as the application asked */
	struct ibv_qp_attr attr_init;	/* its INIT, done to the twin when that is made */
	int mask_init;
	struct rdmany_early *early;	/* room for init.cap.max_recv_wr receives, in the order posted: */
	unsigned int early_head;	/* the first of them */
	unsigned int nearly;		/* and how many there are */
	int flushing;			/* moved to the error state with no twin on a context with no engine: the
					 * receives of `early` are flush completions of its receive queue, which
					 * the glue serves (rdmany_glue_poll), and receives posted are added to
					 * them. ctx->lock */
	struct rdmany_qp *ev_next;	/* g_unsettled */
	int unsettled;			/* given its peer, its channel not up yet. g_ev_lock */
	/* rdmanydv_qp_reads_status (g_rs_lock): */
	int reads_status;		/* its owner reads its completion statuses */
	int rs_counted;			/* counted in its link's rs_qps */
	uint32_t qkey;			/* a datagram queue pair's latest QKey, done to its twin when that is made */
	int has_qkey;
	int loop;			/* its destination is its own device (the engine's design notes, section 29): its twin
					 * is on the engine's loop node, and it is not counted on the cable's link. ctx->lock */
	struct rdmany_qp *set_next;	/* g_qpset */
	uint32_t ev_due;		/* RDMANY_EV_* the engine named and the glue has not raised yet (atomic) */
	int err_said, lastwqe_said;	/* raised for this entry into the error state (ctx->lock) */
	/* made by ibv_create_qp_ex with send operations (the extended queue pair section): */
	uint64_t send_ops;		/* IBV_QP_EX_WITH_*; 0: no ibv_qp_ex */
	pthread_mutex_t wr_lock;	/* the critical region wr_start .. wr_complete / wr_abort */
	struct ibv_qp_ex *wr_eng;	/* the twin's ibv_qp_ex the region forwards to; NULL: the region fails */
};

static const struct verbs_device_ops rdmany_dev_ops;

static struct rdmany_context *to_rctx(struct ibv_context *ctx)
{
	return container_of(verbs_get_ctx(ctx), struct rdmany_context, vctx);
}

struct rdmany_sys_ctx *rdmany_context_sys(struct ibv_context *context)
{
	if (verbs_get_device(context->device)->ops != &rdmany_dev_ops)
		return NULL;
	return to_rctx(context)->sys;
}

/* ---- a lost link ----------------------------------------------------------------------- */

static struct rdmany_link *link_get(const char *spec, const char *label)
{
	struct rdmany_link *l = rdmany_links_get(g_links, G_NLINKS, spec, label);

	if (!l)
		fprintf(stderr, "rdmany: %s: the table of links is full (%zu): the device is refused\n", label, G_NLINKS);
	return l;
}

static void link_put(struct rdmany_link *l)
{
	rdmany_links_put(l);
}

/*
 * The engine says a link is lost (rdmany_link_lost_hook: the link was given up, or the peer ended without a
 * word; never the peer's orderly close). If queue pairs of this process live on it, the process stops here
 * with a message, by default: an application that goes on computing toward a peer that is gone hangs, or
 * worse, and most were never written to look at a completion's status. RDMANY_ON_LINK_LOSS=error leaves
 * it to the application: the queue pairs go to the error state and their requests complete with errors,
 * as verbs prescribes (which the engine does in both cases).
 * Called from any thread, possibly under the engine's locks: no lock is taken here.
 */
static void rdmany_link_lost(const char *spec, const char *why)
{
	char label[RDMANY_LINK_LABEL_MAX];
	int qps = 0, rs_qps = 0;

	/* the link of that name exactly, or a lane of it ("<name>@<tag>"): never a link whose name merely begins
	 * the reported one (rdmany_link_names) */
	if (!rdmany_links_find_rs(g_links, G_NLINKS, spec, &qps, &rs_qps, label, sizeof(label)) || qps <= 0 ||
	    g_on_loss_error)
		return;
	if (!g_on_loss_explicit && rs_qps >= qps) {
		fprintf(stderr, "rdmany: %s: the link is lost: %s.\n"
			"rdmany: the owner of its %d queue pair%s reads %s statuses (rdmanydv_qp_reads_status): %s to the "
			"error state, %s requests complete with errors, and the process goes on "
			"(RDMANY_ON_LINK_LOSS=abort would stop it).\n",
			label, why, qps, qps == 1 ? "" : "s", qps == 1 ? "its" : "their", qps == 1 ? "it goes" : "they go",
			qps == 1 ? "its" : "their");
		return;
	}
	fprintf(stderr, "rdmany: %s: the link is lost: %s.\n"
		"rdmany: %d queue pair%s of this process %s on it, so the process stops here "
		"(RDMANY_ON_LINK_LOSS=abort, the default).\n"
		"rdmany: with RDMANY_ON_LINK_LOSS=error the queue pairs go to the error state, their requests "
		"complete with errors, and the process goes on.\n",
		label, why, qps, qps == 1 ? "" : "s", qps == 1 ? "was" : "were");
	rdmany_sys_stop_process();	/* the system's way of ending a process that cannot go on: it does not return */
}

/*
 * The engine says a queue pair failed for its peer's sake while its link is not lost (rdmany_qp_failed_hook): its
 * peer was never heard within RDMANY_PEER_WAIT_MS, or its peer closed in order before it took a send of the queue
 * pair (posted after, waiting when the peer left, or a reliable message sent and never taken), or its peer closed in
 * order and its receives were still waited on RDMANY_PEER_WAIT_MS later (the quiet rule's bound). Its requests
 * complete with errors, which most
 * applications never look at: one that goes on computing has wrong results and no word of it (JACCL ignores
 * flushed completions). So the same policy as for a lost link: by default the process stops here, with a message;
 * RDMANY_ON_LINK_LOSS=error leaves it to the application, as verbs prescribes (the engine fails the queue pair and
 * its requests in both cases). A peer that leaves in order while this end has nothing to send is not told here,
 * unless this end still waits on its receives past the bound: a server outlives every client that leaves as long
 * as it destroys that client's queue pair within the bound, or runs with RDMANY_ON_LINK_LOSS=error (the quiet rule,
 * RDMANY_ON_PEER_CLOSE, decides what its receives do meanwhile).
 * Called from any thread, under the engine's locks and possibly the glue's g_ev_lock: no lock is taken here.
 */
static void rdmany_qp_failed(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why)
{
	char wait[32] = "";

	if (g_on_loss_error)
		return;
	if (waited_ms)
		snprintf(wait, sizeof(wait), " in %u ms", waited_ms);
	if (!g_on_loss_explicit && rdmany_qp_reads(qp_num)) {
		fprintf(stderr, "rdmany: queue pair %u, toward queue pair %u: %s%s.\n"
			"rdmany: its owner reads its statuses (rdmanydv_qp_reads_status): it goes to the error state, its "
			"requests complete with errors, and the process goes on (RDMANY_ON_LINK_LOSS=abort would stop it).\n",
			qp_num, peer_qpn, why, wait);
		return;
	}
	fprintf(stderr, "rdmany: queue pair %u, toward queue pair %u: %s%s.\n"
		"rdmany: the queue pair has failed and its requests with it, so the process stops here "
		"(RDMANY_ON_LINK_LOSS=abort, the default).\n"
		"rdmany: with RDMANY_ON_LINK_LOSS=error the queue pair goes to the error state, its requests "
		"complete with errors, and the process goes on.\n",
		qp_num, peer_qpn, why, wait);
	rdmany_sys_stop_process();	/* does not return */
}

/* ---- queue pairs whose owner reads their statuses (rdmanydv.h) ---------------------------- */

/*
 * rdmanydv_qp_reads_status(qp): the owner of the queue pair reads its completion statuses (rdmany/include/rdmanydv.h,
 * version node RDMANYDV_1). A per-queue-pair choice made by an application library for the queue pairs it creates:
 * librdmacm as this project builds it (rdmany/cm) for every queue pair made through it, a libfabric provider for its
 * own. For such a queue pair, a lost link, a peer that never comes and a peer that closes in order are an error, not
 * a stop: the queue pair goes to the error state, its requests complete with errors, one line says so, and the
 * library tells its application its own way (librdmacm: RDMA_CM_EVENT_DISCONNECTED). The process stops only where a
 * link carries another queue pair. RDMANY_ON_LINK_LOSS, when it is set, holds for every queue pair (sections 20 and
 * 25 of the engine's design notes).
 *
 * g_rs_qpn holds those queue pairs' numbers, one entry per queue pair, read without a lock by the per-queue-pair
 * hook (the engine calls it under its own locks, with a number only). g_rs_lock is a leaf: nothing is taken under
 * it; it is taken under ctx->lock (rdmany_twin_qp).
 *
 * Numbers are unique on a device, not in the process: the module's, or the glue's in the same form (generation and
 * index, rdmany_sys_chooses_qpn). Two queue pairs of two devices of one process can carry the same number (the same
 * 16-bit index and the same random 8-bit generation). So the table may hold a number twice, and a queue pair goes
 * with one entry only. And a queue pair not marked whose number a marked one of another device also carries reads
 * as marked in the per-queue-pair hook: an error rather than a stop when its peer never comes or closes in order.
 * The link's count is by queue pair, and exact.
 */
#define RDMANY_RS_MAX	1024
static uint32_t g_rs_qpn[RDMANY_RS_MAX];
static pthread_mutex_t g_rs_lock = PTHREAD_MUTEX_INITIALIZER;

static int rdmany_qp_reads(uint32_t qp_num)
{
	for (unsigned int i = 0; qp_num && i < RDMANY_RS_MAX; i++)
		if (__atomic_load_n(&g_rs_qpn[i], __ATOMIC_ACQUIRE) == qp_num)
			return 1;
	return 0;
}

/* The queue pair's place in its link's count, as it is now (g_rs_lock held). Counted only where the link's count of
 * queue pairs counts it (link->qps): a datagram queue pair and a loopback one are in neither, or a reader of statuses
 * there would make rs_qps reach qps while a connected queue pair of the cable reads nothing, and a loss of the link
 * would not stop the process. */
static void rdmany_rs_count(struct rdmany_qp *qp)
{
	struct rdmany_context *ctx = to_rctx(qp->ibv_qp.context);
	struct rdmany_link *link = __atomic_load_n(&ctx->link, __ATOMIC_ACQUIRE);
	int want = qp->reads_status && __atomic_load_n(&qp->eng, __ATOMIC_ACQUIRE) && link &&
		   qp->init.qp_type != IBV_QPT_UD && !__atomic_load_n(&qp->loop, __ATOMIC_RELAXED);

	if (want == qp->rs_counted)
		return;
	__atomic_add_fetch(&link->rs_qps, want ? 1 : -1, __ATOMIC_RELEASE);
	qp->rs_counted = want;
}

int rdmanydv_qp_reads_status(struct ibv_qp *ibqp)
{
	struct rdmany_qp *qp;
	int i;

	if (!ibqp || !ibqp->context || verbs_get_device(ibqp->context->device)->ops != &rdmany_dev_ops)
		return EINVAL;
	qp = container_of(ibqp, struct rdmany_qp, ibv_qp);
	pthread_mutex_lock(&g_rs_lock);
	if (!qp->reads_status) {
		for (i = 0; i < RDMANY_RS_MAX && __atomic_load_n(&g_rs_qpn[i], __ATOMIC_RELAXED); i++)
			;
		if (i < RDMANY_RS_MAX) {
			__atomic_store_n(&g_rs_qpn[i], ibqp->qp_num, __ATOMIC_RELEASE);
			qp->reads_status = 1;
			rdmany_rs_count(qp);
		} else {
			fprintf(stderr, "rdmany: more than %d queue pairs whose owner reads their statuses: queue pair %u "
				"keeps the default policy\n", RDMANY_RS_MAX, ibqp->qp_num);
		}
	}
	pthread_mutex_unlock(&g_rs_lock);
	return 0;
}

/*
 * rdmanydv_qp_failure(qp) (rdmany/include/rdmanydv.h, version node RDMANYDV_1): why the queue pair is in the error
 * state, as the engine recorded it when it failed the queue pair's twin (rdmany_verbs_qp_fail_cause, rdmany/engine/verbs_front.c): the
 * engine's values are rdmanydv.h's. A queue pair with no twin (never given its peer) has not failed; one moved back to
 * RESET answers as not failed until its twin fails again. The twin goes only with the queue pair (rdmany_destroy_qp);
 * it is read under the context's lock all the same.
 */
int rdmanydv_qp_failure(struct ibv_qp *ibqp)
{
	struct rdmany_context *ctx;
	struct rdmany_qp *qp;
	int cause = RDMANYDV_QP_NOT_FAILED;

	if (!ibqp || !ibqp->context || verbs_get_device(ibqp->context->device)->ops != &rdmany_dev_ops)
		return -1;
	qp = container_of(ibqp, struct rdmany_qp, ibv_qp);
	ctx = to_rctx(ibqp->context);
	pthread_mutex_lock(&ctx->lock);
	if (qp->eng)
		cause = rdmany_verbs_qp_fail_cause(qp->eng);
	pthread_mutex_unlock(&ctx->lock);
	return cause;
}

/*
 * rdmanydv_set_join_devs(ctx, devs, n) (rdmany/include/rdmanydv.h, version node RDMANYDV_1): per-context join or
 * single-device binding request, stored before the context binds to a trunk, preserving the exact device order given.
 */
int rdmanydv_set_join_devs(struct ibv_context *ibctx, const char *const *devs, int n)
{
	struct rdmany_context *ctx;
	struct rdmany_join j;
	int ret;

	if (!ibctx || !ibctx->device || verbs_get_device(ibctx->device)->ops != &rdmany_dev_ops)
		return EINVAL;
	ret = rdmany_join_set(&j, devs, n);
	if (ret)
		return ret;
	ctx = to_rctx(ibctx);
	pthread_mutex_lock(&ctx->lock);
	pthread_mutex_lock(&g_lock);
	if (ctx->trunk || ctx->eng) {
		pthread_mutex_unlock(&g_lock);
		pthread_mutex_unlock(&ctx->lock);
		return EBUSY;
	}
	if (n > 1 && rdmany_join_is_off(getenv("RDMANY_JOIN"), getenv("RDMANY_JOIN"))) {
		pthread_mutex_unlock(&g_lock);
		pthread_mutex_unlock(&ctx->lock);
		return 0;
	}
	ctx->ctx_join = j;
	pthread_mutex_unlock(&g_lock);
	pthread_mutex_unlock(&ctx->lock);
	return 0;
}

/* The queue pair goes: out of its link's count, its number forgotten. */
static void rdmany_rs_forget(struct rdmany_qp *qp)
{
	pthread_mutex_lock(&g_rs_lock);
	if (qp->reads_status) {
		qp->reads_status = 0;
		rdmany_rs_count(qp);
		/* one entry: a queue pair of another device may carry the same number, marked too */
		for (int i = 0; i < RDMANY_RS_MAX; i++)
			if (__atomic_load_n(&g_rs_qpn[i], __ATOMIC_RELAXED) == qp->ibv_qp.qp_num) {
				__atomic_store_n(&g_rs_qpn[i], 0, __ATOMIC_RELEASE);
				break;
			}
	}
	pthread_mutex_unlock(&g_rs_lock);
}

/* ---- cables, and the node's far peers (g_lock held) ---------------------------------- */

static unsigned int env_uint(const char *name, unsigned int dflt)
{
	const char *v = getenv(name);

	return v && *v ? (unsigned int)strtoul(v, NULL, 0) : dflt;
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static struct ibv_ah *rdmany_ah_map(struct ibv_ah *ibah);

/* Once per process, before its first context exists. */
static void route_config(void)
{
	const char *v;

	g_route.me = env_uint("RDMANY_NODE", 0);
	if (g_route.me > 254)
		g_route.me = 0;
	/* the engine binds a queue pair without waiting for its peer; sends toward a peer that was never
	 * heard fail after this long, with a message (RDMANY_PEER_WAIT_MS sets it; 0: they wait for ever), and
	 * the receives the quiet rule keeps after a peer's orderly close are flushed after as long, if they
	 * are still waited on (rdmany_qp_failed is told then) */
	rdmany_connect_timeout_default_ms = 0;
	rdmany_peer_wait_default_ms = 30000;
	/* A lost link stops the process with a message unless told otherwise (rdmany_link_lost), and so does a
	 * queue pair whose peer never came, or a send toward a peer that closed in order (rdmany_qp_failed); and
	 * every link keeps itself alive, so that an end
	 * learns within a second that its peer ended without a word (both ends must ask: a peer that does not is
	 * not watched that way). */
	g_on_loss_error = (v = getenv("RDMANY_ON_LINK_LOSS")) && !strcmp(v, "error");
	g_on_loss_explicit = v && (!strcmp(v, "error") || !strcmp(v, "abort"));
	if (v && strcmp(v, "error") && strcmp(v, "abort"))
		fprintf(stderr, "rdmany: RDMANY_ON_LINK_LOSS=%s is neither 'abort' nor 'error': 'abort' is used\n", v);
	rdmany_link_lost_hook = rdmany_link_lost;
	rdmany_qp_failed_hook = rdmany_qp_failed;
	rdmany_link_pass_hook = rdmany_link_pass;
	rdmany_verbs_glue_settles = 1;          /* its pass settles every queue pair it binds: the engine's leaves them */
	rdmany_qp_event_hook = rdmany_qp_event;
	rdmany_srq_event_hook = rdmany_srq_event;
	/* A peer that closes in order is no error for a queue pair with nothing under way, as on a network
	 * card: programs written for those end their exchange and leave, and the end still reading the last
	 * message must not see its receives flushed (the stock ping-pong does, with completion events).
	 * RDMANY_ON_PEER_CLOSE=error asks for the engine's own rule: the queue pair fails at once. */
	rdmany_quiet_close_default = !((v = getenv("RDMANY_ON_PEER_CLOSE")) && !strcmp(v, "error"));
	g_no_helper = (v = getenv("RDMANY_TB_HELPER_US")) && *v && !strtoul(v, NULL, 0);
	rdmany_link_keepalive_direct_default = 1;
	/* Five seconds of silence, not one, before a peer is taken for lost: it is also how long a healthy
	 * process may be stopped as a whole before its peers take it for gone (and, with the default policy,
	 * stop too; with RDMANY_ON_LINK_LOSS=error both ends' queue pairs fail and the contexts serve new ones).
	 * RDMANY_LINK_KEEPALIVE_TIMEOUT_MS sets it. */
	rdmany_link_keepalive_timeout_default_ms = 5000;
	g_rc_off = (v = getenv("RDMANY_RC")) && !strcmp(v, "off");
	g_ud_off = (v = getenv("RDMANY_UD")) && *v && !atoi(v);
	/* a datagram's send names the application's address handle: the engine is given its twin (rdmany_ah_map) */
	rdmany_ah_map_hook = rdmany_ah_map;
	/* a trial's setting: the common glue's count of events read is checked against the library's
	 * acknowledgements at every destruction, on a system whose own call waits already (rdmany_evc_wait) */
	g_test_glue_wait = (v = getenv("RDMANY_TEST_GLUE_EVENT_COUNT")) && !strcmp(v, "1");
	rdmany_evt_init();
	/* RDMANY_LOCK_MEMORY=1, an operator's choice, off by default: the whole process is locked in memory from
	 * here on, so that memory pressure can take no page from the threads that keep its links alive (the
	 * engine locks the helper threads' own stack and data by itself, best effort, but not the code they run,
	 * whose pages cannot be chosen one by one). What it costs: every page the process has touched or will
	 * touch stays in memory until it is unmapped, its code and every library's included (pages never touched
	 * are not brought in: MCL_ONFAULT); and under a finite locked-memory limit a later mapping that would pass
	 * the limit fails (an allocation, a thread's stack, a device mapping), so the limit should be unlimited,
	 * or the process hold CAP_IPC_LOCK. */
	if ((v = getenv("RDMANY_LOCK_MEMORY")) && !strcmp(v, "1")) {
#ifdef MCL_ONFAULT
		if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT))
			fprintf(stderr, "rdmany: RDMANY_LOCK_MEMORY=1: the process could not be locked in memory (mlockall: "
				"%s) and goes on unlocked: raise its locked-memory limit (ulimit -l, RLIMIT_MEMLOCK) to "
				"unlimited, or give it CAP_IPC_LOCK\n", strerror(errno));
		else if ((v = getenv("RDMANY_DEBUG")) && atoi(v))
			fprintf(stderr, "rdmany: RDMANY_LOCK_MEMORY=1: every page of this process is locked in memory from "
				"now on, as it is touched (mlockall)\n");
#else
		fprintf(stderr, "rdmany: RDMANY_LOCK_MEMORY=1: not available on this system; the process goes on unlocked\n");
#endif
	}
}

/* Its cables closed (the engine's link on them is gone, or was never opened), and the trunk freed. */
static void trunk_free(struct rdmany_trunk *t)
{
	for (int i = t->ncables; i-- > 0;)
		rdmany_sys_cable_close(t->cable[i]);
	free(t);
}

/*
 * Datagram counts toward the system (the engine's design notes, section 24): a trunk's engine device's counts, reported
 * through its first cable when they changed, so that the system shows them (Linux: the port's hw_counters, which
 * `rdma statistic` reads, and qkey_viol_cntr, which ibv_devinfo -v prints) while the program runs. From the links'
 * helper threads at most every 100 ms, and once more at the trunk's last use. A system that refuses them once is not
 * asked again.
 */
static int g_ud_counts_off;
static uint64_t g_ud_counts_ns;

/* g_lock held. */
static void rdmany_ud_counts(struct rdmany_trunk *t)
{
	struct rdmany_dgram_stats st;
	uint64_t c[RDMANY_UD_NCOUNTS];
	int ret;

	if (__atomic_load_n(&g_ud_counts_off, __ATOMIC_RELAXED) || !t->eng_dev || rdmany_verbs_dgram_stats_dev(t->eng_dev, &st))
		return;
	c[RDMANY_UD_TX] = st.tx;
	c[RDMANY_UD_TX_DROP] = st.tx_drop_mtu + st.tx_drop_departed + st.tx_drop_never;
	c[RDMANY_UD_RX] = st.rx;
	c[RDMANY_UD_RX_DROP_NO_RECV] = st.rx_drop_norecv;
	c[RDMANY_UD_RX_DROP_QKEY] = st.rx_drop_qkey;
	c[RDMANY_UD_RX_DROP_NO_QP] = st.rx_drop_noqp;
	c[RDMANY_UD_RX_DROP_OTHER] = st.rx_drop_state + st.rx_drop_len;
	if (!memcmp(c, t->ud_said, sizeof(c)))
		return;                         /* nothing new: no call (a process without datagrams makes none) */
	ret = rdmany_sys_ud_counts(t->cable[0], c);
	if (ret == EOPNOTSUPP || ret == EINVAL)
		__atomic_store_n(&g_ud_counts_off, 1, __ATOMIC_RELAXED);
	else if (!ret)
		memcpy(t->ud_said, c, sizeof(c));
}

/* From a link's helper pass, without waiting for the glue's lock. */
static void rdmany_ud_counts_pass(void)
{
	struct timespec ts;
	uint64_t now;

	if (__atomic_load_n(&g_ud_counts_off, __ATOMIC_RELAXED))
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	if (now - __atomic_load_n(&g_ud_counts_ns, __ATOMIC_RELAXED) < 100000000ull || pthread_mutex_trylock(&g_lock))
		return;
	__atomic_store_n(&g_ud_counts_ns, now, __ATOMIC_RELAXED);
	for (struct rdmany_trunk *t = g_trunks; t; t = t->next)
		rdmany_ud_counts(t);
	pthread_mutex_unlock(&g_lock);
}

static void trunk_put(struct rdmany_trunk *t)
{
	struct rdmany_trunk **p;

	if (!t || --t->refs)
		return;
	rdmany_ud_counts(t);                    /* the last of them, while the engine's device is there */
	if (t->eng_dev)
		rdmany_verbs_device_del(t->eng_dev);
	link_put(t->link);
	/* the engine's link has unmapped its lanes and released them by now: each cable closes, once */
	for (p = &g_trunks; *p; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			break;
		}
	trunk_free(t);
}

/* ---- separate links, or one over several cables (g_lock held) --------------------------------------
 *
 * Every cable position is a device with a link of its own unless RDMANY_JOIN_DEVICES names devices to join
 * (rdmany_join.h: the settings, the refusals, the order). The process decides once, at its first bind, and says
 * what it decided in one line. A joined link appears to verbs as follows:
 *   - every device of the join lists, opens, queries and makes objects as before, each with its own record in the
 *     system: its GIDs (a designated address included), its LID and its port's state stay its own, so a program
 *     that picks a device by its GID or its name finds it as it did;
 *   - a context on any of them that gives a queue pair its peer binds to the one link over all their cables (the
 *     trunk of the join), whose far end is the one its first cable numbers; the link is made at the first such
 *     bind and closed once, when the last context bound to it goes;
 *   - one link toward one peer carries the queue pairs of the process made on any device of the join, each in
 *     the peer's slot at its queue pair's index (two toward one peer queue pair are refused at ready-to-receive).
 * The devices not named keep links of their own. With routing (RDMANY_NODE) a join is refused: the route layer
 * cannot run over the stripe. */
static struct rdmany_join g_join;	/* the decision: n == 0, separate links */
static int g_join_decided;

/* The trunk of a join: the devices of names[] found, their cables opened (nothing of a cable is touched by that),
 * the system's facts checked and the cables ranked (or kept in the caller's exact order when keep_order != 0). On
 * success *j holds the join and line[cap] the line that says so; NULL if refused, with the line that says why. Not
 * on the list of trunks. */
static struct rdmany_trunk *join_open(char names[][RDMANY_JOIN_NAME_MAX], int n, int keep_order, struct rdmany_join *j,
				      char *line, size_t cap)
{
	struct rdmany_join_pos pos[RDMANY_JOIN_MAX];
	struct rdmany_sys_cable *cables[RDMANY_JOIN_MAX];
	struct rdmany_trunk *t = NULL;
	struct ibv_device **devs = ibv_get_device_list(NULL);
	int order[RDMANY_JOIN_MAX] = { 0 }, i, k, opened = 0;
	size_t at = 0;

	if (!devs) {
		snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: the devices could not be listed (%s); separate links",
			 strerror(errno ? errno : ENODEV));
		return NULL;
	}
	for (i = 0; i < n; i++) {
		struct ibv_device *d = NULL;

		for (k = 0; devs[k] && !d; k++)
			if (!strcmp(ibv_get_device_name(devs[k]), names[i]) && verbs_get_device(devs[k])->ops == &rdmany_dev_ops)
				d = devs[k];
		if (!d) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: '%s' is not one of this provider's devices; separate "
				 "links", names[i]);
			goto out;
		}
		errno = 0;
		cables[i] = rdmany_sys_cable_open(d);
		if (!cables[i]) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: %s could not be opened (%s); separate links", names[i],
				 strerror(errno ? errno : ENODEV));
			goto out;
		}
		opened = i + 1;
		memset(&pos[i], 0, sizeof(pos[i]));
		rdmany_sys_cable_facts(cables[i], &pos[i]);
		snprintf(pos[i].dev, sizeof(pos[i].dev), "%s", names[i]);
	}
	if (rdmany_join_check(pos, n, line, cap))
		goto out;
	if (keep_order) {
		for (i = 0; i < n; i++)
			order[i] = i;
	} else {
		rdmany_join_order(pos, n, order);
	}
	t = calloc(1, sizeof(*t));
	if (!t) {
		snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: no memory; separate links");
		goto out;
	}
	for (i = 0; i < n; i++) {
		const char *s = rdmany_sys_cable_spec(cables[order[i]]);
		size_t len = strlen(s);

		if (at + !!i + len >= sizeof(t->spec)) {
			snprintf(line, cap, "RDMANY_JOIN_DEVICES refused: the joined link's name would be longer than the "
				 "engine takes (%zu bytes); separate links", sizeof(t->spec) - 1);
			free(t);
			t = NULL;
			goto out;
		}
		if (i)
			t->spec[at++] = '+';
		memcpy(t->spec + at, s, len + 1);
		at += len;
		t->cable[i] = cables[order[i]];
	}
	t->ncables = n;
	t->peer_end = pos[order[0]].peer_end;
	rdmany_join_accept(j, pos, n, order, line, cap);
	snprintf(t->name, sizeof(t->name), "%s", j->label);
	rdmany_join_sorted_key(j->member, j->n, t->members_key, sizeof(t->members_key));
	opened = 0;	/* the trunk holds them now */
out:
	for (i = opened; i-- > 0;)
		rdmany_sys_cable_close(cables[i]);
	ibv_free_device_list(devs);
	return t;
}

/* At the process's first bind: separate links or a joined one, and the line that says which and why. A joined
 * trunk made here is kept when the device being bound is one of the join's (that bind takes it); otherwise it is
 * closed, and made again at the first bind on one of them. */
static void join_decide(const char *binding)
{
	char names[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX], line[RDMANY_JOIN_LINE_MAX];
	struct rdmany_trunk *t;
	int n;

	if (g_join_decided)
		return;
	g_join_decided = 1;
	if (rdmany_join_select(getenv("RDMANY_JOIN_DEVICES"), getenv("RDMANY_JOIN"), g_route.me != 0, names, &n, line,
			       sizeof(line)) == RDMANY_JOIN_TRY &&
	    (t = join_open(names, n, 0, &g_join, line, sizeof(line)))) {
		if (rdmany_join_find(&g_join, binding) >= 0) {
			t->next = g_trunks;	/* with no reference: the bind's trunk_get takes the first */
			g_trunks = t;
		} else {
			trunk_free(t);
		}
	}
	fprintf(stderr, "rdmany: %s\n", line);
}

/* The join's trunk, with one more reference: the one on the list, or made again (its last context went, and
 * the facts are checked anew). NULL if the join no longer holds: the line says why, and from here on the
 * process has separate links. */
static struct rdmany_trunk *join_trunk_get(void)
{
	char names[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX], line[RDMANY_JOIN_LINE_MAX];
	char want_key[RDMANY_JOIN_LABEL_MAX];
	struct rdmany_join j;
	struct rdmany_trunk *t;

	rdmany_join_sorted_key(g_join.member, g_join.n, want_key, sizeof(want_key));
	for (t = g_trunks; t; t = t->next)
		if (rdmany_join_match_trunk(t->members_key, t->ncables, want_key, g_join.n)) {
			t->refs++;
			return t;
		}
	for (int i = 0; i < g_join.n; i++)
		snprintf(names[i], sizeof(names[i]), "%s", g_join.member[i]);
	t = join_open(names, g_join.n, 0, &j, line, sizeof(line));
	if (!t) {
		fprintf(stderr, "rdmany: %s (the join made earlier in this process no longer holds)\n", line);
		memset(&g_join, 0, sizeof(g_join));
		return NULL;
	}
	g_join = j;
	t->refs = 1;
	t->next = g_trunks;
	g_trunks = t;
	return t;
}

static struct rdmany_trunk *trunk_get_single(struct ibv_device *dev)
{
	const char *name = ibv_get_device_name(dev);
	struct rdmany_join_pos pos;
	struct rdmany_trunk *t;

	for (t = g_trunks; t; t = t->next)
		if (rdmany_join_match_trunk(t->name, t->ncables, name, 1)) {
			t->refs++;
			return t;
		}
	t = calloc(1, sizeof(*t));
	if (!t) {
		errno = ENOMEM;
		return NULL;
	}
	t->cable[0] = rdmany_sys_cable_open(dev);
	if (!t->cable[0]) {
		free(t);
		return NULL;
	}
	memset(&pos, 0, sizeof(pos));
	rdmany_sys_cable_facts(t->cable[0], &pos);
	t->ncables = 1;
	t->peer_end = pos.peer_end;
	snprintf(t->name, sizeof(t->name), "%s", name);
	snprintf(t->members_key, sizeof(t->members_key), "%s", name);
	snprintf(t->spec, sizeof(t->spec), "%s", rdmany_sys_cable_spec(t->cable[0]));
	t->refs = 1;
	t->next = g_trunks;
	g_trunks = t;
	return t;
}

static struct rdmany_trunk *trunk_get(struct ibv_device *dev)
{
	const char *name = ibv_get_device_name(dev);
	struct rdmany_trunk *t;

	if (rdmany_join_find(&g_join, name) >= 0 && (t = join_trunk_get()))
		return t;
	return trunk_get_single(dev);
}

/* Per-context trunk lookup: ctx->ctx_join (from rdmanydv_set_join_devs) takes precedence over global g_join. */
static struct rdmany_trunk *trunk_get_ctx(struct rdmany_context *ctx, struct ibv_device *dev)
{
	const struct rdmany_join *cj = &ctx->ctx_join;
	struct rdmany_trunk *t;

	if (!cj->n)
		return trunk_get(dev);
	if (cj->n == 1) {
		struct ibv_device **devs;
		struct ibv_device *d = NULL;

		for (t = g_trunks; t; t = t->next)
			if (rdmany_join_match_trunk(t->name, t->ncables, cj->member[0], 1)) {
				t->refs++;
				return t;
			}
		if (!strcmp(ibv_get_device_name(dev), cj->member[0]))
			return trunk_get_single(dev);
		devs = ibv_get_device_list(NULL);
		if (!devs) {
			if (!errno)
				errno = ENODEV;
			return NULL;
		}
		for (int k = 0; devs[k] && !d; k++)
			if (!strcmp(ibv_get_device_name(devs[k]), cj->member[0]) &&
			    verbs_get_device(devs[k])->ops == &rdmany_dev_ops)
				d = devs[k];
		t = d ? trunk_get_single(d) : NULL;
		if (!d)
			errno = ENODEV;
		ibv_free_device_list(devs);
		return t;
	}
	{
		char want_key[RDMANY_JOIN_LABEL_MAX];

		rdmany_join_sorted_key(cj->member, cj->n, want_key, sizeof(want_key));
		for (t = g_trunks; t; t = t->next)
			if (rdmany_join_match_trunk(t->members_key, t->ncables, want_key, cj->n)) {
				t->refs++;
				return t;
			}
	}
	{
		char names[RDMANY_JOIN_MAX][RDMANY_JOIN_NAME_MAX], line[RDMANY_JOIN_LINE_MAX];
		struct rdmany_join j;

		for (int i = 0; i < cj->n; i++)
			snprintf(names[i], sizeof(names[i]), "%s", cj->member[i]);
		t = join_open(names, cj->n, 1, &j, line, sizeof(line));
		if (!t) {
			fprintf(stderr, "rdmany: %s\n", line);
			if (!errno)
				errno = ENODEV;
			return NULL;
		}
		t->refs = 1;
		t->next = g_trunks;
		g_trunks = t;
		return t;
	}
}

/* The engine's device on the cable itself: several ring pairs as one link (its stripe) unless the lane list
 * (RDMANY_LANES) names one. The stripe then opens what the cable allows: the first ring pair is required,
 * the others are left out with a line when they cannot be had, a peer at one lane gets everything on the first, and
 * where the host interface's default is one ring pair (AMD without the module's keep_one) the stripe hands
 * out the plain link. A join is always the stripe's: its name holds several cables, each with the lanes of the
 * list, and the lane word names each cable, so that one whose far end is not the peer's carries nothing. */
static struct ibv_device *trunk_device(struct rdmany_trunk *t)
{
	const char *lanes = getenv("RDMANY_LANES");
	int striped = t->ncables > 1 ? RDMANY_SYS_JOINED : !lanes || !*lanes || strchr(lanes, ',') != NULL;

	if (!t->eng_dev && (t->link || (t->link = link_get(t->spec, t->name))))
		t->eng_dev = rdmany_verbs_device_add(rdmany_sys_backend(t->cable[0], striped), t->spec, t->name);
	if (!t->eng_dev)
		errno = ENOMEM;
	return t->eng_dev;
}

static void route_put(void)
{
	int i;

	if (!g_route.refs || --g_route.refs)
		return;
	/* the last routed context is closed: the engine's node has closed its cables */
	for (i = 0; i < g_route.nfar; i++) {
		rdmany_verbs_device_del(g_route.far[i].eng_dev);
		link_put(g_route.far[i].link);
	}
	g_route.nfar = 0;
	for (i = 0; i < g_route.ncables; i++)
		trunk_put(g_route.cable[i]);
	g_route.ncables = 0;
}

/* The node's cables, held from the first routed context to the last: 0 or an errno. */
static int route_get(struct ibv_device *first)
{
	const char *list = getenv("RDMANY_ROUTE_DEVICES");
	struct rdmany_sys_cable *cables[RDMANY_MAX_CABLES];
	struct ibv_device **devs = NULL;
	int i, n = 0, ret = 0;

	if (g_route.refs) {
		g_route.refs++;
		return 0;
	}
	if (list && *list) {
		devs = ibv_get_device_list(NULL);
		if (!devs)
			return errno ? errno : ENODEV;
		while (*list && !ret) {
			size_t k = strcspn(list, ",");
			struct ibv_device *d = NULL;

			for (i = 0; devs[i] && !d; i++)
				if (strlen(ibv_get_device_name(devs[i])) == k &&
				    !strncmp(ibv_get_device_name(devs[i]), list, k))
					d = devs[i];
			if (!k || !d || n == RDMANY_MAX_CABLES || verbs_get_device(d)->ops != &rdmany_dev_ops) {
				fprintf(stderr, "rdmany: RDMANY_ROUTE_DEVICES: '%.*s' is not one of this provider's "
					"devices, or more than %d are named\n", (int)k, list, RDMANY_MAX_CABLES);
				ret = ENODEV;
			} else if (!(g_route.cable[n] = trunk_get(d))) {
				ret = errno ? errno : ENODEV;
			} else {
				n++;
			}
			list += k;
			if (*list == ',')
				list++;
		}
		ibv_free_device_list(devs);
	} else if (!(g_route.cable[n] = trunk_get(first))) {
		ret = errno ? errno : ENODEV;
	} else {
		n++;
	}
	g_route.ncables = n;
	g_route.refs = 1;
	if (ret) {
		route_put();
		return ret;
	}
	for (i = 0; i < n; i++) {
		cables[i] = g_route.cable[i]->cable[0];	/* never a join: refused with routing (join_decide) */
		/* naming a device as a cable of the node is the word that lets its link start */
		rdmany_sys_cable_arm(cables[i]);
	}
	ret = rdmany_sys_route_cables(cables, n);
	if (ret)
		route_put();
	return ret;
}

static struct ibv_device *route_device(const char *name, unsigned int node, struct rdmany_link **link)
{
	struct rdmany_far *f;
	char spec[32], label[64];
	int i, cable = -1;

	for (i = 0; i < g_route.ncables; i++)
		if (!strcmp(g_route.cable[i]->name, name))
			cable = i;
	if (cable < 0) {
		fprintf(stderr, "rdmany: %s is not one of this node's cables (RDMANY_ROUTE_DEVICES)\n", name);
		errno = ENODEV;
		return NULL;
	}
	for (i = 0; i < g_route.nfar; i++)
		if (g_route.far[i].cable == cable && g_route.far[i].node == node) {
			*link = g_route.far[i].link;
			return g_route.far[i].eng_dev;
		}
	if (g_route.nfar == RDMANY_MAX_FAR) {
		fprintf(stderr, "rdmany: %s: node %u is not reached: this process reaches %d routed peers already, the "
			"most it can\n", name, node, RDMANY_MAX_FAR);
		errno = ENOMEM;
		return NULL;
	}
	f = &g_route.far[g_route.nfar];
	snprintf(spec, sizeof(spec), "c%dn%u", cable, node);
	snprintf(label, sizeof(label), "%s (toward node %u)", name, node);
	f->eng_dev = rdmany_verbs_device_add(rdmany_sys_route_backend(), spec, label);
	if (!f->eng_dev) {
		errno = ENOMEM;
		return NULL;
	}
	f->link = link_get(spec, label);
	if (!f->link) {
		rdmany_verbs_device_del(f->eng_dev);
		errno = ENOMEM;
		return NULL;
	}
	f->cable = cable;
	f->node = node;
	g_route.nfar++;
	*link = f->link;
	return f->eng_dev;
}

/* ---- a context is given its peer ------------------------------------------------------ */

static struct rdmany_cq *to_rcq(struct ibv_cq *cq)
{
	return container_of(cq, struct rdmany_cq, ibv_cq);
}

/* The engine's twin of a queue pair, with the number the kernel recorded and the peer was told; what the
 * application did to the queue pair before (its INIT, receives posted early) is done to the twin. `err`: the
 * queue pair never had a peer and is in the error state; the twin is put there before the receives are posted
 * to it, so that the engine flushes them, and the ones posted after, as it does for any queue pair in that
 * state. Whatever the glue held of the queue pair passes to the twin, once. ctx->lock held. 0 or an errno. */
static int rdmany_early_sges_ok(struct rdmany_context *ctx, const struct ibv_recv_wr *wr);

static int rdmany_twin_qp(struct rdmany_context *ctx, struct rdmany_qp *qp, int err)
{
	struct rdmany_pd *pd = container_of(qp->ibv_qp.pd, struct rdmany_pd, ibv_pd);
	struct ibv_qp_init_attr eattr = qp->init;
	struct ibv_recv_wr wr = {}, *bad;
	struct ibv_qp *eng;
	unsigned int i, refused;
	int ret;

	if (qp->eng)
		return 0;
	eattr.send_cq = to_rcq(qp->init.send_cq)->eng;
	eattr.recv_cq = to_rcq(qp->init.recv_cq)->eng;
	/* the twin's own context is this queue pair: the engine's event hook finds it by it */
	eattr.qp_context = qp;
	eattr.srq = qp->init.srq ? container_of(qp->init.srq, struct rdmany_srq, ibv_srq)->eng : NULL;
	if (!pd->eng || !eattr.send_cq || !eattr.recv_cq || (qp->init.srq && !eattr.srq))
		return ENOMEM;
	eng = rdmany_verbs_create_qp_num(pd->eng, &eattr, qp->ibv_qp.qp_num);
	if (!eng)
		return errno ? errno : ENOMEM;
	if (qp->send_ops)
		rdmany_verbs_qp_ex_enable(eng, qp->send_ops);	/* the twin carries the work requests ibv_wr_* builds */
	/* a program that sleeps on a completion channel after posting does not poll: its sends leave at the post */
	if (qp->init.send_cq->channel || qp->init.recv_cq->channel)
		rdmany_verbs_qp_commit_at_post(eng, 1);
	ret = qp->mask_init ? eng_ibv_modify_qp(eng, &qp->attr_init, qp->mask_init) : 0;
	if (!ret && err) {
		struct ibv_qp_attr ea = { .qp_state = IBV_QPS_ERR };

		pthread_mutex_lock(&g_ev_lock);
		ret = eng_ibv_modify_qp(eng, &ea, IBV_QP_STATE);
		pthread_mutex_unlock(&g_ev_lock);
	}
	for (i = 0, refused = 0; !ret && i < qp->nearly; i++) {
		struct rdmany_early *e = &qp->early[qp->early_head + i];

		wr.wr_id = e->wr_id;
		wr.sg_list = e->sge;
		wr.num_sge = e->num_sge;
		/* the glue checked it when it took it (rdmany_early_sges_ok); one whose region was deregistered since is
		 * posted dead: it takes its place among the receives and fails when its message comes, storing nothing,
		 * as the engine's own receives do (protection review, N3) */
		if (rdmany_early_sges_ok(ctx, &wr))
			ret = eng->context->ops.post_recv(eng, &wr, &bad);
		else
			ret = rdmany_verbs_post_recv_dead(eng, e->wr_id, e->sge, e->num_sge);
		/* The engine checks a receive's scatter list even in the error state, where it would only be flushed.
		 * One it refuses is dropped there rather than failing the twin (in rdmany_twins, another queue pair's
		 * transition). */
		if (ret == EINVAL && err) {
			refused++;
			ret = 0;
		}
	}
	if (ret) {
		eng_ibv_destroy_qp(eng);
		return ret;
	}
	if (refused)
		fprintf(stderr, "rdmany: %s: queue pair %u, in the error state: %u of the receives posted before it had "
			"its twin name no registered region of its protection domain; they are dropped, not flushed\n",
			ibv_get_device_name(ctx->vctx.context.device), qp->ibv_qp.qp_num, refused);
	if (qp->flushing) {
		/* the flush completions the glue had not served yet are the engine's to give now */
		__atomic_sub_fetch(&to_rcq(qp->init.recv_cq)->glue_wc, qp->nearly, __ATOMIC_RELAXED);
		qp->flushing = 0;
	}
	free(qp->early);
	qp->early = NULL;
	qp->early_head = 0;
	qp->nearly = 0;
	/* a loss of the link stops the process for its connected queue pairs only: a datagram queue pair has no peer
	 * to lose (the engine's design notes, section 24) */
	if (ctx->link && qp->init.qp_type != IBV_QPT_UD)
		__atomic_add_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&qp->eng, eng, __ATOMIC_RELEASE);	/* a post may be looking */
	pthread_mutex_lock(&g_rs_lock);
	rdmany_rs_count(qp);
	pthread_mutex_unlock(&g_rs_lock);
	return 0;
}

/* The engine's twin of a shared receive queue (its own context names the glue's queue, for the engine's event hook):
 * the limit armed and the receives posted before it existed are given to it, in order. ctx->lock held, the regions'
 * twins made. 0 or an errno. */
static int rdmany_twin_srq(struct rdmany_srq *srq)
{
	struct rdmany_pd *pd = container_of(srq->ibv_srq.pd, struct rdmany_pd, ibv_pd);
	struct ibv_srq_init_attr eattr = srq->init;
	struct ibv_recv_wr wr = {}, *bad;
	struct ibv_srq *eng;
	int ret = 0;

	if (srq->eng)
		return 0;
	if (!pd->eng)
		return ENOMEM;
	eattr.srq_context = srq;
	eng = eng_ibv_create_srq(pd->eng, &eattr);
	if (!eng)
		return errno ? errno : ENOMEM;
	if (srq->limit) {
		struct ibv_srq_attr a = { .srq_limit = srq->limit };

		ret = eng_ibv_modify_srq(eng, &a, IBV_SRQ_LIMIT);
	}
	for (unsigned int i = 0; !ret && i < srq->nearly; i++) {
		wr.wr_id = srq->early[i].wr_id;
		wr.sg_list = srq->early[i].sge;
		wr.num_sge = srq->early[i].num_sge;
		/* checked when the glue took it; one whose region was deregistered since is queued dead and fails when
		 * a message takes it, storing nothing (protection review, N3; as a queue pair's, rdmany_twin_qp) */
		if (rdmany_early_sges_ok(to_rctx(srq->ibv_srq.context), &wr))
			ret = eng->context->ops.post_srq_recv(eng, &wr, &bad);
		else
			ret = rdmany_verbs_post_srq_recv_dead(eng, wr.wr_id, wr.sg_list, wr.num_sge);
	}
	if (ret) {
		eng_ibv_destroy_srq(eng);
		return ret;
	}
	free(srq->early);
	srq->early = NULL;
	srq->nearly = 0;
	__atomic_store_n(&srq->eng, eng, __ATOMIC_RELEASE);	/* a post may be looking */
	return 0;
}

/* Twins for everything the context holds, and for the queue pairs whose receives the glue flushes: from now on
 * their queues are polled in the engine. ctx->lock held. 0 or an errno. */
/*
 * The engine's twin of an address handle, once the context has its engine: its datagrams go on the link of the
 * context's trunk (the cable's far end, or a join's), whose engine device the twin holds open. A group (multicast)
 * has none yet, nor a handle of a routed context. A peer known to take no datagrams gets one all the same: the first
 * send through it fails with a remote invalid request and the policy is told (the engine's try_send_ud). ctx->lock
 * held. 0 or an errno.
 */
static int rdmany_twin_ah(struct rdmany_context *ctx, struct rdmany_ah *ah)
{
	struct rdmany_pd *pd = container_of(ah->ibv_ah.pd, struct rdmany_pd, ibv_pd);
	struct ibv_device *link = NULL;
	struct ibv_ah *eng;

	if (ah->eng || ah->dest.kind == RDMANY_DEST_MCAST)
		return 0;
	if (ah->dest.kind != RDMANY_DEST_LOCAL) {
		if (!ctx->trunk || !ctx->trunk->eng_dev)
			return 0;               /* a routed context: no datagram queue pair there yet (U2), so no twin */
		link = ctx->trunk->eng_dev;
	}
	if (!pd->eng)
		return ENOMEM;
	eng = rdmany_verbs_create_ah_on(pd->eng, &ah->attr, link, &ah->sgid);
	if (!eng)
		return errno ? errno : ENOMEM;
	__atomic_store_n(&ah->eng, eng, __ATOMIC_RELEASE);	/* a post may be looking (rdmany_ah_map) */
	return 0;
}

/* rdmany_ah_map_hook: the engine's twin of an application's address handle of this provider, or NULL. */
static struct ibv_ah *rdmany_ah_map(struct ibv_ah *ibah)
{
	if (!ibah->context || verbs_get_device(ibah->context->device)->ops != &rdmany_dev_ops)
		return NULL;
	return __atomic_load_n(&container_of(ibah, struct rdmany_ah, ibv_ah)->eng, __ATOMIC_ACQUIRE);
}

static int rdmany_ud_bind(struct rdmany_context *ctx, struct rdmany_qp *qp, enum ibv_qp_state state);

static int rdmany_twins(struct rdmany_context *ctx)
{
	struct rdmany_pd *pd;
	struct rdmany_cq *cq;
	struct rdmany_mr *mr;
	struct rdmany_qp *qp;
	struct rdmany_ah *ah;
	struct rdmany_srq *srq;
	int ret;

	for (pd = ctx->pds; pd; pd = pd->next)
		if (!pd->eng && !(pd->eng = eng_ibv_alloc_pd(ctx->eng)))
			return errno ? errno : ENOMEM;
	for (cq = ctx->cqs; cq; cq = cq->next)
		if (!cq->eng) {
			struct ibv_cq *e = eng_ibv_create_cq(ctx->eng, cq->cqe, NULL, NULL, 0);

			if (!e)
				return errno ? errno : ENOMEM;
			__atomic_store_n(&cq->eng, e, __ATOMIC_RELEASE);	/* a poll may be looking */
		}
	for (mr = ctx->mrs; mr; mr = mr->next)
		if (!mr->eng) {
			struct ibv_mr *m = &mr->vmr.ibv_mr;

			mr->eng = rdmany_verbs_reg_mr_key_iova(container_of(m->pd, struct rdmany_pd, ibv_pd)->eng, m->addr,
						       m->length, mr->iova, mr->access, m->lkey);
			if (!mr->eng)
				return errno ? errno : ENOMEM;
		}
	/* the shared receive queues before any queue pair: a queue pair's twin is attached to its queue's */
	for (srq = ctx->srqs; srq; srq = srq->next)
		if ((ret = rdmany_twin_srq(srq)))
			return ret;
	/* A poll of their receive queue goes to the queue's twin from the moment that is published, above:
	 * what the glue still holds goes to theirs, under this lock, which the glue's poll takes too. */
	for (qp = ctx->qps; qp; qp = qp->next)
		if (qp->flushing && (ret = rdmany_twin_qp(ctx, qp, 1)))
			return ret;
	/* address handles: one that cannot have its twin (no memory) is left without, and a send through it is refused
	 * at the post */
	for (ah = ctx->ahs; ah; ah = ah->next)
		rdmany_twin_ah(ctx, ah);
	/* datagram queue pairs past RESET: the context is bound now, so they cost nothing of the cable more, and a
	 * datagram for one meets it in the engine (counted as InfiniBand counts it: not ready, no receive posted)
	 * instead of an unknown number */
	for (qp = ctx->qps; qp; qp = qp->next)
		if (qp->init.qp_type == IBV_QPT_UD && !qp->eng && !qp->flushing && qp->ibv_qp.state != IBV_QPS_RESET &&
		    (ret = rdmany_ud_bind(ctx, qp, qp->ibv_qp.state)))
			return ret;
	return 0;
}

/*
 * The context is given its peer, by its first queue pair that reaches ready-to-receive: the peer at the
 * other end of the cable, or with routing the node the destination names. Only now are the cable's lanes
 * claimed (once per process and device, or once for all the devices of a join), its paths enabled and a first
 * frame let out, and the engine's objects made. A context has one peer; another peer is another context on the
 * same device. Without routing that peer is the cable's other end, as the context's position numbers it, or a
 * joined link's, as its first cable does. ctx->lock held. 0 or an errno.
 */
static int rdmany_bind(struct rdmany_context *ctx, unsigned int peer)
{
	struct ibv_device *dev = ctx->vctx.context.device, *eng_dev = NULL;
	int ret = 0;

	if (ctx->eng) {
		/* without routing a context's peer is its link's far end, whatever the queue pair said */
		if (ctx->peer == peer || !ctx->routed)
			return 0;
		fprintf(stderr, "rdmany: %s: this context has queue pairs toward node %u already; a queue pair "
			"toward node %u needs a context of its own (open the device again)\n",
			ibv_get_device_name(dev), ctx->peer, peer);
		return EINVAL;
	}
	pthread_mutex_lock(&g_lock);
	if (!ctx->ctx_join.n)
		join_decide(ibv_get_device_name(dev));
	if (g_route.me) {
		ret = route_get(dev);
		if (!ret) {
			ctx->routed = 1;
			eng_dev = route_device(ibv_get_device_name(dev), peer, &ctx->link);
		}
	} else {
		ctx->trunk = trunk_get_ctx(ctx, dev);
		eng_dev = ctx->trunk ? trunk_device(ctx->trunk) : NULL;
		if (eng_dev) {
			ctx->link = ctx->trunk->link;
			for (int i = 0; i < ctx->trunk->ncables; i++)
				rdmany_sys_cable_arm(ctx->trunk->cable[i]);
			/* the engine's link numbers the ends as its first cable does, whichever device this is */
			if (ctx->trunk->peer_end && (ctx->trunk->ncables > 1 || ctx->ctx_join.n > 0))
				peer = ctx->trunk->peer_end;
		}
	}
	if (!ret && !eng_dev)
		ret = errno ? errno : ENODEV;
	if (!ret) {
		struct ibv_context *eng = eng_ibv_open_device(eng_dev);

		if (!eng)
			ret = errno ? errno : ENODEV;
		else	/* published: rdmany_query_port reads it without ctx->lock, with acquire order */
			__atomic_store_n(&ctx->eng, eng, __ATOMIC_RELEASE);
	}
	if (ret) {
		if (ctx->routed)
			route_put();
		trunk_put(ctx->trunk);
		ctx->trunk = NULL;
		ctx->routed = 0;
		ctx->link = NULL;
	}
	pthread_mutex_unlock(&g_lock);
	if (ret)
		return ret;
	ctx->peer = peer;
	return rdmany_twins(ctx);
}

/* The node a destination names, as the engine reads it: one of its own addresses, else the LID. */
static int rdmany_dest_node(const struct ibv_ah_attr *ah)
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

/* InfiniBand's and IPv6's multicast range, or the IPv4-mapped class D range (RoCE v2's form of a group). */
static int rdmany_gid_is_mcast(const union ibv_gid *g)
{
	static const uint8_t v4[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };

	return g->raw[0] == 0xff || (!memcmp(g->raw, v4, sizeof(v4)) && (g->raw[12] & 0xf0) == 0xe0);
}

/* One of the device's own GIDs (the table as the system gives it now: root may designate an entry at any moment).
 * Entry 0 is the host's, the same on every device of the host: it names this device only when the cable's far end is
 * another host (rdmany_sys_far_end_is_here); across a software cable it is the far end's too, and an address by it
 * goes there, as before. Read at the making of an address handle or a ready-to-receive, never on the data path. */
static int rdmany_gid_is_own(struct ibv_context *context, const union ibv_gid *g)
{
	struct ibv_port_attr pa;
	union ibv_gid own;

	if (rdmany_sys_query_port(context, 1, &pa))
		return 0;
	for (int i = rdmany_sys_far_end_is_here(context) ? 1 : 0; i < pa.gid_tbl_len; i++)
		if (!ibv_query_gid(context, 1, i, &own) && !memcmp(&own, g, sizeof(own)))
			return 1;
	return 0;
}

/* A GID as ibv_devinfo prints it: eight groups of four hexadecimal digits. */
static void rdmany_gid_text(const union ibv_gid *g, char out[40])
{
	for (int i = 0; i < 8; i++)
		snprintf(out + 5 * i, 40 - 5 * i, "%02x%02x%s", g->raw[2 * i], g->raw[2 * i + 1], i < 7 ? ":" : "");
}

/* What the refusal of a loopback adds when the destination was named by GID 0, which on a cable is this host's, the
 * same on every device of the host (rdmany_gid_is_own): the two ends of a cable between two ports of one host cannot
 * tell each other from themselves by it, and the queue pair's owner may have meant the other end. Empty otherwise. */
static void rdmany_self_gid_note(struct ibv_context *context, const struct ibv_ah_attr *ah, char *buf, size_t size)
{
	union ibv_gid own;
	char txt[40];

	buf[0] = 0;
	if (!ah->is_global || ibv_query_gid(context, 1, 0, &own) || memcmp(&own, &ah->grh.dgid, sizeof(own)))
		return;
	rdmany_gid_text(&own, txt);
	snprintf(buf, size, "; the destination GID %s is GID 0, which on a cable is this host's, the same on every device "
		 "of the host: if the peer is on another device of this host, two devices of this host share that GID: "
		 "choose another (GID 1, its device's own: with libfabric leave FI_RDMANY_GID_INDEX unset or set it to 1)",
		 txt);
}

/*
 * This device's own address, as a port's own address is on InfiniBand: with a GRH, one of the device's GIDs (the
 * system's table, rdmany_gid_is_own); without one, the port's own LID. What a real HCA and soft RoCE deliver
 * locally; UCX's endpoint to itself sends there (its rc lane's wire-up over ud_verbs toward its own GID). The one
 * definition, for datagrams and for a connected queue pair's loopback (the engine's design notes, section 29).
 */
static int rdmany_addr_is_own(struct ibv_context *context, const struct ibv_ah_attr *ah)
{
	struct ibv_port_attr pa;

	if (ah->is_global)
		return rdmany_gid_is_own(context, &ah->grh.dgid);
	return ah->dlid && !rdmany_sys_query_port(context, 1, &pa) && ah->dlid == pa.lid;
}

/*
 * What an address names, from this context's device: 0 with *out, or EHOSTUNREACH. The one place where an address
 * becomes a peer, for a datagram's address handle and for a connected queue pair's ready-to-receive (and later a
 * connection manager's resolution), so that a different model of links takes its place here alone.
 *   - A multicast GID: a group.
 *   - This device's own address (rdmany_addr_is_own): this device itself. A datagram's handle toward it delivers
 *     inside the process (the engine's design notes, section 24.3).
 *   - Without routing: the host at the other end of the cable, whatever the GID or the LID say (a cable reaches one
 *     host; an address of a third host through this device is an address through the wrong port). UCX names its
 *     peer by GID alone, with the LID 0xC000 on its Ethernet path: served.
 *   - With routing: this host (one of its GIDs, or its own node), or the node the address names, from a GID of the
 *     node form ::ffff:10.<RDMANY_GID_V4_B>.x.n (the engine's own, or designated so by root), else from the LID (the
 *     node plus one). Anything else names no node of the fabric.
 */
static int rdmany_resolve(struct rdmany_context *ctx, const struct ibv_ah_attr *ah, struct rdmany_dest *out)
{
	int node;

	memset(out, 0, sizeof(*out));
	if (ah->is_global && rdmany_gid_is_mcast(&ah->grh.dgid)) {
		out->kind = RDMANY_DEST_MCAST;
		return 0;
	}
	if (rdmany_addr_is_own(&ctx->vctx.context, ah)) {
		out->kind = RDMANY_DEST_LOCAL;
		return 0;
	}
	if (!g_route.me) {
		out->kind = RDMANY_DEST_FAR_END;
		out->node = ctx->peer_end;
		return 0;
	}
	node = rdmany_dest_node(ah);
	if (node > 0 && (unsigned int)node == g_route.me) {
		out->kind = RDMANY_DEST_LOCAL;
		return 0;
	}
	if (node < 1 || node > 254)
		return EHOSTUNREACH;
	out->kind = RDMANY_DEST_NODE;
	out->node = (unsigned int)node;
	return 0;
}

/*
 * A datagram queue pair's first need of the cable (the engine's design notes, section 24): its first receive posted while
 * it is ready to receive, its ready-to-receive with receives posted, or its first send. Until then it holds nothing
 * of the cable and sends nothing: UCX's connection component makes one only to reserve a number, and a connection
 * manager may bring one up for its number alone. Then the context is bound as a connected queue pair's
 * ready-to-receive binds it (the cable's far end), and the queue pair gets its twin, brought to `state` (the one the
 * application holds before the transition under way, if any) with its latest QKey. ctx->lock held. 0 or an errno.
 */
static int rdmany_ud_bind(struct rdmany_context *ctx, struct rdmany_qp *qp, enum ibv_qp_state state)
{
	struct ibv_qp_attr a;
	int ret;

	if (qp->eng)
		return 0;
	ret = ctx->eng ? 0 : rdmany_bind(ctx, ctx->peer_end);
	if (ret || qp->eng)
		return ret;             /* the bind made its twin, with every other one past RESET (rdmany_twins) */
	ret = rdmany_twin_qp(ctx, qp, 0);
	if (!ret && qp->has_qkey) {
		memset(&a, 0, sizeof(a));
		a.qkey = qp->qkey;
		ret = eng_ibv_modify_qp(qp->eng, &a, IBV_QP_QKEY);
	}
	if (!ret && (state == IBV_QPS_RTR || state == IBV_QPS_RTS)) {
		memset(&a, 0, sizeof(a));
		a.qp_state = IBV_QPS_RTR;
		ret = eng_ibv_modify_qp(qp->eng, &a, IBV_QP_STATE);
	}
	if (!ret && state == IBV_QPS_RTS) {
		memset(&a, 0, sizeof(a));
		a.qp_state = IBV_QPS_RTS;
		ret = eng_ibv_modify_qp(qp->eng, &a, IBV_QP_STATE | IBV_QP_SQ_PSN);
	}
	return ret;
}

/* The same from a post: the twin, or NULL with errno. */
static struct ibv_qp *rdmany_ud_need(struct rdmany_qp *qp)
{
	struct rdmany_context *ctx = to_rctx(qp->ibv_qp.context);
	struct ibv_qp *eng;
	int ret;

	pthread_mutex_lock(&ctx->lock);
	ret = rdmany_ud_bind(ctx, qp, qp->ibv_qp.state);
	eng = qp->eng;
	pthread_mutex_unlock(&ctx->lock);
	if (ret || !eng) {
		errno = ret ? ret : EINVAL;
		return NULL;
	}
	return eng;
}

/* This process's queue pairs, by device and number: a loopback queue pair's destination must be one of them (the
 * loop node is this process's memory; the engine's design notes, section 29). The destination may have no twin yet, so the
 * engine cannot tell: the glue keeps them, from creation to destruction. Its own lock, taken under no other and
 * under which none is taken. */
#define RDMANY_QPSET 1024
static pthread_mutex_t g_qpset_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_qp *g_qpset[RDMANY_QPSET];

static void rdmany_qpset_add(struct rdmany_qp *qp)
{
	struct rdmany_qp **b = &g_qpset[qp->ibv_qp.qp_num % RDMANY_QPSET];

	pthread_mutex_lock(&g_qpset_lock);
	qp->set_next = *b;
	*b = qp;
	pthread_mutex_unlock(&g_qpset_lock);
}

static void rdmany_qpset_del(struct rdmany_qp *qp)
{
	pthread_mutex_lock(&g_qpset_lock);
	for (struct rdmany_qp **p = &g_qpset[qp->ibv_qp.qp_num % RDMANY_QPSET]; *p; p = &(*p)->set_next)
		if (*p == qp) {
			*p = qp->set_next;
			break;
		}
	pthread_mutex_unlock(&g_qpset_lock);
}

/* Is queue pair `qpn` of `dev` one of this process's? */
static int rdmany_qpset_has(struct ibv_device *dev, uint32_t qpn)
{
	int found = 0;

	pthread_mutex_lock(&g_qpset_lock);
	for (struct rdmany_qp *q = g_qpset[qpn % RDMANY_QPSET]; q && !found; q = q->set_next)
		found = q->ibv_qp.context->device == dev && q->ibv_qp.qp_num == qpn;
	pthread_mutex_unlock(&g_qpset_lock);
	return found;
}

static int rdmany_query_device_ex(struct ibv_context *context, const struct ibv_query_device_ex_input *input,
				  struct ibv_device_attr_ex *attr, size_t attr_size)
{
	int ret = rdmany_sys_query_device_ex(context, input, attr, attr_size);
	struct rdmany_verbs_rma_caps rc;

	if (ret)
		return ret;
	snprintf(attr->orig_attr.fw_ver, sizeof(attr->orig_attr.fw_ver), "%s", RDMANY_VERSION);
	/* one-sided operations: what the engine does, not what the system says, and nothing where the system's keys are
	 * not of the engine's random format (rdmany_sys_keys_random) */
	rdmany_verbs_query_rma(&rc);
	if (!rdmany_sys_keys_random(context))
		memset(&rc, 0, sizeof(rc));
	attr->orig_attr.max_qp_rd_atom = rc.max_qp_rd_atom;
	attr->orig_attr.max_qp_init_rd_atom = rc.max_qp_init_rd_atom;
	attr->orig_attr.max_res_rd_atom = rc.max_qp_rd_atom * attr->orig_attr.max_qp;
	attr->orig_attr.max_sge_rd = rc.max_sge_rd;
	attr->orig_attr.atomic_cap = (enum ibv_atomic_cap)rc.atomic_cap;
	/* shared receive queues only where this provider offers them, and never beyond its own limits */
	if (!rdmany_srq_offered(context)) {
		attr->orig_attr.max_srq = 0;
		attr->orig_attr.max_srq_wr = 0;
		attr->orig_attr.max_srq_sge = 0;
	} else {
		if (attr->orig_attr.max_srq_wr > RDMANY_MAX_WR)
			attr->orig_attr.max_srq_wr = RDMANY_MAX_WR;
		if (attr->orig_attr.max_srq_sge > RDMANY_MAX_SGE)
			attr->orig_attr.max_srq_sge = RDMANY_MAX_SGE;
	}
	return 0;
}

static int rdmany_query_port(struct ibv_context *context, uint8_t port, struct ibv_port_attr *attr)
{
	int ret = rdmany_sys_query_port(context, port, attr);

	/* with routing a host is known by its node number, on every cable alike: the engine at the other
	 * end reads it from the LID (the node, plus one) */
	if (!ret && g_route.me)
		attr->lid = (uint16_t)(g_route.me + 1);
	if (!ret) {
		/* the largest message is the engine's to say, not the system's: its format's limit until this
		 * context has a peer, then what its window toward that peer carries (less on a small window) */
		struct ibv_context *eng = __atomic_load_n(&to_rctx(context)->eng, __ATOMIC_ACQUIRE);
		struct ibv_port_attr ea;
		uint32_t cap = RDMANY_MAX_MSG;

		memset(&ea, 0, sizeof(ea));
		if (eng && !eng_ibv_query_port(eng, 1, &ea) && ea.max_msg_sz && ea.max_msg_sz < cap)
			cap = ea.max_msg_sz;
		if (attr->max_msg_sz > cap)
			attr->max_msg_sz = cap;
	}
	if (!ret) {
		/* datagrams dropped for another QKey: this process's count, where the system's is lower */
		struct rdmany_dgram_stats st;

		if (!rdmany_debug_dgram_stats(&st, 0) && st.rx_drop_qkey > attr->qkey_viol_cntr)
			attr->qkey_viol_cntr = st.rx_drop_qkey > 0xFFFF ? 0xFFFF : (uint32_t)st.rx_drop_qkey;
	}
	return ret;
}

static struct ibv_pd *rdmany_alloc_pd(struct ibv_context *context)
{
	struct rdmany_context *ctx = to_rctx(context);
	struct rdmany_pd *pd = calloc(1, sizeof(*pd));
	int ret;

	if (!pd)
		return NULL;
	ret = rdmany_sys_alloc_pd(context, &pd->ibv_pd);
	if (ret) {
		free(pd);
		errno = ret;
		return NULL;
	}
	pthread_mutex_lock(&ctx->lock);
	if (ctx->eng)
		pd->eng = eng_ibv_alloc_pd(ctx->eng);
	pd->next = ctx->pds;
	ctx->pds = pd;
	pthread_mutex_unlock(&ctx->lock);
	return &pd->ibv_pd;
}

static int rdmany_dealloc_pd(struct ibv_pd *ibpd)
{
	struct rdmany_pd *pd = container_of(ibpd, struct rdmany_pd, ibv_pd), **p;
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	int ret = rdmany_sys_dealloc_pd(ibpd);

	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->pds; *p; p = &(*p)->next)
		if (*p == pd) {
			*p = pd->next;
			break;
		}
	pthread_mutex_unlock(&ctx->lock);
	if (pd->eng)
		eng_ibv_dealloc_pd(pd->eng);
	free(pd);
	return 0;
}

/*
 * Address handles. The resolver reads the address first (a fabric with routing refuses one that names no node);
 * then the system makes its record (Linux: the kernel's twin, which checks the port and the source GID and counts
 * the handles against max_ah). Nothing of the cable is touched here: a program that only asks which of its GIDs
 * work (UCX makes a handle toward each of its own and destroys it) costs a record. The engine's twin, which a
 * datagram's send names (rdmany_ah_map), comes with the context's engine (rdmany_twins), or at once if it is there.
 */
static struct ibv_ah *rdmany_create_ah(struct ibv_pd *ibpd, struct ibv_ah_attr *attr)
{
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	struct rdmany_ah *ah;
	int ret;

	if (!attr || attr->port_num != 1) {
		errno = EINVAL;
		return NULL;
	}
	ah = calloc(1, sizeof(*ah));
	if (!ah)
		return NULL;
	ret = 0;
	if (attr->is_global) {
		/* the source GID's entry must exist and hold an address (on Linux the kernel's core says ENODATA for an
		 * empty entry, a system without one would say nothing: EINVAL on every system, as the engine says), and
		 * the destination must be one */
		static const union ibv_gid zero;
		struct ibv_port_attr pa;

		if (rdmany_sys_query_port(ibpd->context, 1, &pa) || attr->grh.sgid_index >= pa.gid_tbl_len ||
		    ibv_query_gid(ibpd->context, 1, attr->grh.sgid_index, &ah->sgid) ||
		    !memcmp(&ah->sgid, &zero, sizeof(zero)) || !memcmp(&attr->grh.dgid, &zero, sizeof(zero)))
			ret = EINVAL;
	}
	if (!ret)
		ret = rdmany_resolve(ctx, attr, &ah->dest);
	if (!ret)
		ret = rdmany_sys_create_ah(ibpd, &ah->ibv_ah, attr);
	if (ret) {
		free(ah);
		errno = ret;
		return NULL;
	}
	ah->attr = *attr;
	ah->ibv_ah.context = ibpd->context;	/* the library sets these too, after this returns */
	ah->ibv_ah.pd = ibpd;
	pthread_mutex_lock(&ctx->lock);
	/* on a context that has its engine the twin is made at once (one toward a peer that takes no datagrams too:
	 * the first send through it says so) */
	ret = ctx->eng ? rdmany_twin_ah(ctx, ah) : 0;
	if (!ret) {
		ah->next = ctx->ahs;
		ctx->ahs = ah;
	}
	pthread_mutex_unlock(&ctx->lock);
	if (ret) {
		rdmany_sys_destroy_ah(&ah->ibv_ah);
		free(ah);
		errno = ret;
		return NULL;
	}
	return &ah->ibv_ah;
}

static int rdmany_destroy_ah(struct ibv_ah *ibah)
{
	struct rdmany_ah *ah = container_of(ibah, struct rdmany_ah, ibv_ah), **p;
	struct rdmany_context *ctx = to_rctx(ibah->context);
	int ret = rdmany_sys_destroy_ah(ibah);

	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->ahs; *p; p = &(*p)->next)
		if (*p == ah) {
			*p = ah->next;
			break;
		}
	pthread_mutex_unlock(&ctx->lock);
	if (ah->eng)
		eng_ibv_destroy_ah(ah->eng);
	free(ah);
	return 0;
}

static struct ibv_mr *rdmany_reg_mr(struct ibv_pd *ibpd, void *addr, size_t length, uint64_t hca_va, int access)
{
	struct rdmany_pd *pd = container_of(ibpd, struct rdmany_pd, ibv_pd);
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	struct rdmany_mr *mr;
	int ret;

	if ((access & IBV_ACCESS_REMOTE_ATOMIC) && ((hca_va - (uintptr_t)addr) & 7)) {
		/* the engine refuses it too (its words for atomics must be 8-byte aligned in this host's memory as the
		 * peer names them): refused before the system pins anything, and before the context's first bind would
		 * meet it */
		errno = EINVAL;
		return NULL;
	}
	mr = calloc(1, sizeof(*mr));
	if (!mr)
		return NULL;
	/* the system pins the pages, counts them against the caller's limit and gives the key that work
	 * requests carry; the engine's record of the region takes the same key, now or when the context is
	 * given its peer */
	ret = rdmany_sys_reg_mr(ibpd, addr, length, hca_va, access, &mr->vmr);
	if (ret) {
		free(mr);
		errno = ret;
		return NULL;
	}
	mr->access = access;
	mr->iova = hca_va;
	/* the library sets these after this returns; the twin may be made before */
	mr->vmr.ibv_mr.context = ibpd->context;
	mr->vmr.ibv_mr.addr = addr;
	mr->vmr.ibv_mr.length = length;
	mr->vmr.ibv_mr.pd = ibpd;
	pthread_mutex_lock(&ctx->lock);
	if (ctx->eng && pd->eng &&
	    !(mr->eng = rdmany_verbs_reg_mr_key_iova(pd->eng, addr, length, hca_va, access, mr->vmr.ibv_mr.lkey))) {
		int e = errno;

		pthread_mutex_unlock(&ctx->lock);
		rdmany_sys_dereg_mr(&mr->vmr);
		free(mr);
		errno = e;
		return NULL;
	}
	mr->next = ctx->mrs;
	ctx->mrs = mr;
	pthread_mutex_unlock(&ctx->lock);
	return &mr->vmr.ibv_mr;
}

static void rdmany_mr_unlink(struct rdmany_context *ctx, struct rdmany_mr *mr)
{
	struct rdmany_mr **p;

	for (p = &ctx->mrs; *p; p = &(*p)->next)
		if (*p == mr) {
			*p = mr->next;
			break;
		}
}

/*
 * The region leaves the context's list and gives up its twin under the context's lock, before the engine and the
 * system deregister it: rdmany_twins, at the context's first ready-to-receive on another thread, makes twins for
 * every region on that list under the same lock, so it either made this one's twin already (taken here and
 * deregistered) or never sees the region. Without that a twin could be made after this thread had read "none" and
 * outlive the region: the engine would keep its key over freed memory, open to the peer.
 */
static int rdmany_dereg_mr(struct verbs_mr *vmr)
{
	struct rdmany_mr *mr = container_of(vmr, struct rdmany_mr, vmr);
	struct rdmany_context *ctx = to_rctx(vmr->ibv_mr.context);
	struct ibv_mr *eng;
	int ret;

	pthread_mutex_lock(&ctx->lock);
	rdmany_mr_unlink(ctx, mr);
	eng = mr->eng;
	mr->eng = NULL;
	pthread_mutex_unlock(&ctx->lock);
	if (eng && (ret = eng_ibv_dereg_mr(eng))) {
		/* refused (from inside the engine: a signal handler): the region stays as it was */
		pthread_mutex_lock(&ctx->lock);
		mr->eng = eng;
		mr->next = ctx->mrs;
		ctx->mrs = mr;
		pthread_mutex_unlock(&ctx->lock);
		return ret;
	}
	ret = rdmany_sys_dereg_mr(vmr);
	if (ret) {
		/* the system kept it: the region stays registered. Its twin is made again at once where the context has
		 * its engine already (rdmany_twins runs only at the first ready-to-receive), as at a registration;
		 * before that, that pass makes it. Without a twin its key is refused, which is safe */
		struct rdmany_pd *pd = container_of(vmr->ibv_mr.pd, struct rdmany_pd, ibv_pd);

		pthread_mutex_lock(&ctx->lock);
		if (ctx->eng && pd->eng)
			mr->eng = rdmany_verbs_reg_mr_key_iova(pd->eng, vmr->ibv_mr.addr, vmr->ibv_mr.length, mr->iova, mr->access,
						       vmr->ibv_mr.lkey);
		mr->next = ctx->mrs;
		ctx->mrs = mr;
		pthread_mutex_unlock(&ctx->lock);
		return ret;
	}
	free(mr);
	return 0;
}

static struct ibv_cq *rdmany_create_cq(struct ibv_context *context, int cqe, struct ibv_comp_channel *channel,
				       int comp_vector)
{
	struct rdmany_context *ctx = to_rctx(context);
	struct rdmany_cq *cq;
	int ret;

	if (channel && g_no_helper) {
		/* events are raised from the links' helper thread: without it, say so instead of a queue
		 * that never wakes anyone */
		static int said;

		if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
			fprintf(stderr, "rdmany: %s: a completion queue with a completion channel is refused: "
				"completion events need the links' helper thread, which RDMANY_TB_HELPER_US=0 "
				"turns off\n", ibv_get_device_name(context->device));
		errno = EOPNOTSUPP;
		return NULL;
	}
	cq = calloc(1, sizeof(*cq));
	if (!cq)
		return NULL;
	cq->cqe = cqe;
	ret = rdmany_sys_create_cq(context, cqe, channel, comp_vector, &cq->ibv_cq);
	if (ret) {
		static int said;

		if (channel && ret == EOPNOTSUPP && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
			fprintf(stderr, "rdmany: %s: a completion queue with a completion channel is refused: this "
				"system's side cannot raise completion events; a queue made without a channel, and "
				"polled, works\n", ibv_get_device_name(context->device));
		free(cq);
		errno = ret;
		return NULL;
	}
	pthread_mutex_lock(&ctx->lock);
	if (ctx->eng)
		cq->eng = eng_ibv_create_cq(ctx->eng, cqe, NULL, NULL, 0);
	cq->next = ctx->cqs;
	ctx->cqs = cq;
	pthread_mutex_unlock(&ctx->lock);
	if (channel)
		rdmany_evc_live(cq);	/* its events are counted, from now to its destruction */
	return &cq->ibv_cq;
}

/*
 * A queue goes. In order: it leaves the armed list, so that no event of it is raised from here (the system's
 * call may give its handle to another); the system forgets it (Linux: the stock call, which waits until every
 * event the application read is acknowledged; a system with a reader of its own closes the queue in its table
 * there, rdmany_sys.h); the glue closes it, if the system did not (from here no event of it is counted as read,
 * so that count is final); then, where the system does not wait (or with RDMANY_TEST_GLUE_EVENT_COUNT=1), the glue
 * waits until the library's count of acknowledgements reaches the count of events read, on the queue's own lock
 * and condition as the stock call does, with no lock of the glue held: the application's acknowledgement, which
 * ends the wait, may come from a thread that is inside the provider. Only then is the queue freed.
 */
static int rdmany_destroy_cq(struct ibv_cq *ibcq)
{
	struct rdmany_cq *cq = container_of(ibcq, struct rdmany_cq, ibv_cq), **p;
	struct rdmany_context *ctx = to_rctx(ibcq->context);
	int was_armed, ret;

	pthread_mutex_lock(&g_ev_lock);		/* the helper thread writes it under this lock */
	was_armed = cq->armed;
	pthread_mutex_unlock(&g_ev_lock);
	/* off the armed list before the system forgets the queue: its handle may be given to another, and
	 * the system's call may wait for the application's acknowledgements, which no lock may span */
	rdmany_ev_forget_cq(cq);
	ret = rdmany_sys_destroy_cq(ibcq);
	if (ret) {
		if (was_armed)
			rdmany_req_notify_cq(ibcq, 0);
		return ret;
	}
	if (ibcq->channel) {
		rdmany_cq_event_close(ibcq);
		if (!rdmany_sys_cq_waits_for_acks() || g_test_glue_wait)
			rdmany_evc_wait(cq);
	}
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->cqs; *p; p = &(*p)->next)
		if (*p == cq) {
			*p = cq->next;
			break;
		}
	pthread_mutex_unlock(&ctx->lock);
	if (cq->eng)
		eng_ibv_destroy_cq(cq->eng);
	free(cq);
	return 0;
}

/* ---- work for an application that is not calling ----------------------------------------------------
 *
 * Two things must go on while the application does not call the library. A queue pair that was given its
 * peer must come up: verbs lets the peer send to it from that moment, whatever the application does next
 * (the engine binds without waiting, so the channel's last steps are otherwise taken in the application's
 * polls). And a completion queue someone sleeps on, on a completion channel, must hear of its completions.
 * Both are done from the helper thread that each of the engine's cable links runs, about once a
 * millisecond (rdmany_link_pass_hook): a queue pair not yet up gets its set-up steps and nothing else (no
 * message is taken); an armed queue gets the engine's progress, as a poll would run it, and when a
 * completion waits in it the system puts one event on its channel and the queue is disarmed.
 *
 * An event therefore says "a completion was waiting", once per ibv_req_notify_cq. Nothing is added to the
 * calls of the data path; a process that never arms a queue and whose queue pairs are up pays one load in
 * the helper thread per pass. Lock order: a context's lock, then g_ev_lock, then the engine's own.
 *
 * The events of each queue made with a channel are counted (written, read; the library counts the
 * acknowledgements) under g_evc_lock, under which nothing else is taken: what a destruction needs where the
 * channel is not a kernel object (rdmany_sys.h). g_ev_lock is defined with the globals. */
static struct rdmany_qp *g_unsettled;
static struct rdmany_cq *g_armed;
static unsigned int g_ev_work;		/* entries on both lists: the hook's first look */
static pthread_mutex_t g_evc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_cq *g_live;	/* the queues made with a channel and not yet closed */
static unsigned int g_evc_waits;	/* destructions at which the glue waited itself (for the trials) */

/* One event on the queue's channel, counted as written. The count is taken before and given back if the system
 * could not write it: a reader never sees more events read than written. g_ev_lock held. */
static void rdmany_raise(struct rdmany_cq *cq)
{
	pthread_mutex_lock(&g_evc_lock);
	cq->ev_written++;
	pthread_mutex_unlock(&g_evc_lock);
	if (!rdmany_sys_cq_event(&cq->ibv_cq))
		return;
	pthread_mutex_lock(&g_evc_lock);
	cq->ev_written--;
	pthread_mutex_unlock(&g_evc_lock);
}

static void rdmany_raise_all(void);

static void rdmany_link_pass(const char *spec)
{
	struct rdmany_qp **pq, *qp;
	struct rdmany_cq **pc, *cq;

	(void)spec;	/* the lists are short: every link's helper serves all of them */
	rdmany_ud_counts_pass();
	rdmany_raise_all();	/* asynchronous events the engine named: one load when there is none */
	if (!__atomic_load_n(&g_ev_work, __ATOMIC_RELAXED))
		return;
	/* Tried, never waited for: the helper that holds it may be in its own link's long send (a queue pair settled
	 * and its queued message let leave, or an armed queue's progress), and a helper waiting here would serve its
	 * own link no more meanwhile; two processes whose helpers did that crosswise waited for each other until a
	 * keep-alive took a peer for lost (the engine's helper-own-link-glue). The lists are the holder's this pass.
	 * In the pass the engine's calls leave another link's queue pairs to that link's helper and only try their
	 * locks (verbs_front.c, pass_skips, cq_progress). */
	if (pthread_mutex_trylock(&g_ev_lock))
		return;
	for (pq = &g_unsettled; (qp = *pq);) {
		if (!rdmany_verbs_qp_settle(qp->eng)) {
			pq = &qp->ev_next;
			continue;
		}
		*pq = qp->ev_next;
		qp->unsettled = 0;
		__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
	}
	if (g_armed)
		rdmany_evt('W', 0);
	for (pc = &g_armed; (cq = *pc);) {
		struct ibv_cq *eng = __atomic_load_n(&cq->eng, __ATOMIC_ACQUIRE);

		/* a queue with no twin has only the glue's flush completions to give */
		if (eng ? rdmany_verbs_cq_pending(eng) < 1 : !__atomic_load_n(&cq->glue_wc, __ATOMIC_RELAXED)) {
			pc = &cq->ev_next;
			continue;
		}
		*pc = cq->ev_next;
		__atomic_store_n(&cq->armed, 0, __ATOMIC_RELAXED);
		rdmany_link_disarm();	/* (see rdmany_req_notify_cq) */
		__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
		rdmany_evt('S', 0);
		rdmany_raise(cq);
		rdmany_evt('R', 0);
	}
	pthread_mutex_unlock(&g_ev_lock);
}

/* The glue made flush completions for a queue that has no twin: raised now if it is armed, from the
 * application's own call (a context with no engine may have no helper thread in its process). ctx->lock held. */
static void rdmany_glue_raise(struct rdmany_cq *cq)
{
	struct rdmany_cq **p;

	pthread_mutex_lock(&g_ev_lock);
	for (p = &g_armed; cq->armed && *p; p = &(*p)->ev_next)
		if (*p == cq) {
			*p = cq->ev_next;
			__atomic_store_n(&cq->armed, 0, __ATOMIC_RELAXED);
			rdmany_link_disarm();	/* (see rdmany_req_notify_cq) */
			__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			rdmany_evt('S', 2);
			rdmany_raise(cq);
			rdmany_evt('R', 2);
			break;
		}
	pthread_mutex_unlock(&g_ev_lock);
}

/* A post made a completion at once (an unreliable send, a datagram: nothing to wait for from the peer) in a queue
 * someone sleeps on: its event is raised from the application's own call rather than at a helper's next pass, tens of
 * microseconds later; a reliable send's completion, which waits for the peer, still comes from the pass that hears
 * it. Called only while some queue is armed (rdmany_link_armed), with no lock of the glue held. */
static void rdmany_post_raise(struct rdmany_cq *cq)
{
	struct rdmany_cq **p;
	struct ibv_cq *eng;

	if (!__atomic_load_n(&cq->armed, __ATOMIC_RELAXED))
		return;
	pthread_mutex_lock(&g_ev_lock);
	eng = __atomic_load_n(&cq->eng, __ATOMIC_ACQUIRE);
	if (cq->armed && eng && rdmany_verbs_cq_pending(eng) >= 1)
		for (p = &g_armed; *p; p = &(*p)->ev_next)
			if (*p == cq) {
				*p = cq->ev_next;
				__atomic_store_n(&cq->armed, 0, __ATOMIC_RELAXED);
				rdmany_link_disarm();
				__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
				rdmany_evt('S', 1);
				rdmany_raise(cq);
				rdmany_evt('R', 1);
				break;
			}
	pthread_mutex_unlock(&g_ev_lock);
}

/* The queue pair or the queue is going away: the helper threads must not find it again. */
static void rdmany_ev_forget_qp(struct rdmany_qp *qp)
{
	struct rdmany_qp **p;

	pthread_mutex_lock(&g_ev_lock);
	for (p = &g_unsettled; qp->unsettled && *p; p = &(*p)->ev_next)
		if (*p == qp) {
			*p = qp->ev_next;
			qp->unsettled = 0;
			__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			break;
		}
	pthread_mutex_unlock(&g_ev_lock);
}

static void rdmany_ev_forget_cq(struct rdmany_cq *cq)
{
	struct rdmany_cq **p;

	pthread_mutex_lock(&g_ev_lock);
	for (p = &g_armed; cq->armed && *p; p = &(*p)->ev_next)
		if (*p == cq) {
			*p = cq->ev_next;
			__atomic_store_n(&cq->armed, 0, __ATOMIC_RELAXED);
			rdmany_link_disarm();	/* (see rdmany_req_notify_cq) */
			__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			break;
		}
	pthread_mutex_unlock(&g_ev_lock);
}

/* ---- asynchronous events of queue pairs and shared receive queues -------------------------------------
 *
 * The engine names an event through its hooks, under its own locks and possibly under the glue's (an application's
 * transition holds the context's lock and g_ev_lock around the engine's): the hooks only mark the glue's object (its
 * twin's own context points at it) and count it. The glue raises the events marked, through the system
 * (rdmany_sys_qp_event, rdmany_sys_srq_event: the kernel's asynchronous descriptor on Linux), under the object's
 * context's lock and no other of the glue's: from the link helper's pass (rdmany_raise_all, about a millisecond
 * later), from the application's own calls that are not the data path (a transition, a query, a failed completion),
 * and at once for the application's own move of a queue pair to the error state. A queue pair's events wait for the
 * system's record to say the error state (rdmany_mirror_error), which the kernel checks; its affiliated error comes
 * before LAST_WQE_REACHED, and each is raised once per entry into the error state. Locks: g_ctx_lock, then a
 * context's lock, then g_ev_lock, where an application's call takes them; a first bind takes a context's lock, then
 * g_ctx_lock (rdmany_modify_qp -> rdmany_bind -> trunk_get -> the cable's own context, rdmany_alloc_context), the
 * other way round, so the helper's pass only tries g_ctx_lock and each context's lock (rdmany_raise_all,
 * rdmany_pass_lock) and never waits for them. Nothing is added to the data path. */
static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_context *g_contexts;	/* every context of the provider (g_ctx_lock) */
static unsigned int g_ev_due;			/* objects marked since the last pass (atomic): its first look */

static void rdmany_qp_event(struct ibv_qp *eng, int event)
{
	struct rdmany_qp *qp = eng->qp_context;
	uint32_t bit = event == IBV_EVENT_QP_LAST_WQE_REACHED ? RDMANY_EV_LAST_WQE :
		       event == IBV_EVENT_QP_FATAL ? RDMANY_EV_FATAL :
		       event == IBV_EVENT_QP_ACCESS_ERR ? RDMANY_EV_ACCESS :
		       event == IBV_EVENT_QP_REQ_ERR ? RDMANY_EV_REQ : 0;

	if (!qp || !bit)
		return;
	__atomic_or_fetch(&qp->ev_due, bit, __ATOMIC_RELEASE);
	__atomic_add_fetch(&g_ev_due, 1, __ATOMIC_RELEASE);
}

static void rdmany_srq_event(struct ibv_srq *eng, int event)
{
	struct rdmany_srq *srq = eng->srq_context;

	if (!srq || event != IBV_EVENT_SRQ_LIMIT_REACHED)
		return;
	__atomic_or_fetch(&srq->ev_due, RDMANY_EV_LIMIT, __ATOMIC_RELEASE);
	__atomic_add_fetch(&g_ev_due, 1, __ATOMIC_RELEASE);
}

static void rdmany_mirror_error(struct rdmany_qp *qp);

/* The queue pair's events marked so far. ctx->lock held. */
static void rdmany_qp_raise(struct rdmany_qp *qp)
{
	uint32_t bits = __atomic_exchange_n(&qp->ev_due, 0, __ATOMIC_ACQUIRE);
	int ev = 0;

	if (!bits)
		return;
	rdmany_mirror_error(qp);	/* the system's record says the error state first: the kernel checks it */
	if (bits & RDMANY_EV_ACCESS)
		ev = IBV_EVENT_QP_ACCESS_ERR;
	else if (bits & RDMANY_EV_REQ)
		ev = IBV_EVENT_QP_REQ_ERR;
	else if (bits & RDMANY_EV_FATAL)
		ev = IBV_EVENT_QP_FATAL;
	if (ev && !qp->err_said) {
		qp->err_said = 1;
		rdmany_sys_qp_event(&qp->ibv_qp, ev);
	}
	if ((bits & RDMANY_EV_LAST_WQE) && qp->init.srq && !qp->lastwqe_said) {
		qp->lastwqe_said = 1;
		rdmany_sys_qp_event(&qp->ibv_qp, IBV_EVENT_QP_LAST_WQE_REACHED);
	}
}

/* Every event marked on the context's objects. ctx->lock held. */
static void rdmany_raise_events(struct rdmany_context *ctx)
{
	for (struct rdmany_qp *qp = ctx->qps; qp; qp = qp->next)
		if (__atomic_load_n(&qp->ev_due, __ATOMIC_RELAXED))
			rdmany_qp_raise(qp);
	for (struct rdmany_srq *srq = ctx->srqs; srq; srq = srq->next)
		if (__atomic_exchange_n(&srq->ev_due, 0, __ATOMIC_ACQUIRE) & RDMANY_EV_LIMIT)
			rdmany_sys_srq_event(&srq->ibv_srq, IBV_EVENT_SRQ_LIMIT_REACHED);
}

#ifdef RDMANY_TESTING
static unsigned int g_test_raise_entries;	/* passes that came to the locks below (policy.c, pass-close; atomic) */
#endif

/* A lock of rdmany_raise_all: tried. RDMANY_TEST_PASS_WAITS=1 (the suite's builds only): waited for, as before
 * (policy.c, pass-close: its must-fail run). 0 when held. */
static int rdmany_pass_lock(pthread_mutex_t *m)
{
#ifdef RDMANY_TESTING
	static int waits = -1;

	if (__atomic_load_n(&waits, __ATOMIC_RELAXED) < 0)
		__atomic_store_n(&waits, getenv("RDMANY_TEST_PASS_WAITS") && atoi(getenv("RDMANY_TEST_PASS_WAITS")),
				 __ATOMIC_RELAXED);
	if (__atomic_load_n(&waits, __ATOMIC_RELAXED))
		return pthread_mutex_lock(m);
#endif
	return pthread_mutex_trylock(m);
}

/*
 * From a link helper's pass (rdmany_link_pass, the only caller): every context's, when anything was marked. No lock
 * of the glue's is held here, and g_ctx_lock and each context's lock are only tried, never waited for:
 *   - the thread that holds one of them may be closing this helper's link, and waiting in tb_close for this helper to
 *     end (backend_link.c: a stop that lands after the helper's look past its nap still runs one pass);
 *   - a context's first bind holds its lock and takes g_ctx_lock when it opens the cable's own context
 *     (rdmany_bind -> trunk_get -> rdmany_sys_cable_open -> rdmany_alloc_context): the reverse of the order here.
 * A lock not had leaves the work to a later pass: g_ev_due is marked again, and a context passed over keeps its
 * objects' marks, each of which is taken under its context's lock only (rdmany_qp_raise, rdmany_raise_events), so no
 * event is lost and none is raised twice. The application's own calls raise their context's events under its lock,
 * as before.
 */
static void rdmany_raise_all(void)
{
	int missed = 0;

	if (!__atomic_load_n(&g_ev_due, __ATOMIC_RELAXED) || !__atomic_exchange_n(&g_ev_due, 0, __ATOMIC_ACQUIRE))
		return;
#ifdef RDMANY_TESTING
	__atomic_add_fetch(&g_test_raise_entries, 1, __ATOMIC_RELAXED);
#endif
	if (rdmany_pass_lock(&g_ctx_lock)) {
		__atomic_add_fetch(&g_ev_due, 1, __ATOMIC_RELEASE);
		return;
	}
	for (struct rdmany_context *ctx = g_contexts; ctx; ctx = ctx->all_next) {
		if (rdmany_pass_lock(&ctx->lock)) {
			missed = 1;
			continue;
		}
		rdmany_raise_events(ctx);
		pthread_mutex_unlock(&ctx->lock);
	}
	pthread_mutex_unlock(&g_ctx_lock);
	if (missed)
		__atomic_add_fetch(&g_ev_due, 1, __ATOMIC_RELEASE);
}

/* ---- the events of a queue: written, read, acknowledged ---------------------------------------------- */

/* A queue made with a channel joins the table of live queues: its events are counted until it is closed. */
static void rdmany_evc_live(struct rdmany_cq *cq)
{
	pthread_mutex_lock(&g_evc_lock);
	cq->live = 1;
	cq->live_next = g_live;
	g_live = cq;
	pthread_mutex_unlock(&g_evc_lock);
}

/* The provider's cq_event entry: the library's ibv_get_cq_event() calls it for each event it hands out (on
 * Linux, read from the kernel's channel). Not counted twice when the system's reader counted it already. */
static void rdmany_cq_event(struct ibv_cq *ibcq)
{
	struct rdmany_cq *cq = to_rcq(ibcq);

	rdmany_evt('E', 0);
	pthread_mutex_lock(&g_evc_lock);
	if (cq->ev_taken)
		cq->ev_taken--;
	else
		cq->ev_read++;
	pthread_mutex_unlock(&g_evc_lock);
}

/* rdmany_sys.h. The table is searched by the pointer's value: only queues on it are followed. */
int rdmany_cq_event_read(struct ibv_cq *ibcq)
{
	struct rdmany_cq *cq;

	pthread_mutex_lock(&g_evc_lock);
	for (cq = g_live; cq && &cq->ibv_cq != ibcq; cq = cq->live_next)
		;
	if (cq) {
		cq->ev_read++;
		cq->ev_taken++;
	}
	pthread_mutex_unlock(&g_evc_lock);
	return cq != NULL;
}

/* rdmany_sys.h. Called on a queue the caller is destroying: the queue itself is still there to be read. */
unsigned int rdmany_cq_event_close(struct ibv_cq *ibcq)
{
	struct rdmany_cq *cq = to_rcq(ibcq), **p;
	unsigned int unread = 0;

	pthread_mutex_lock(&g_evc_lock);
	for (p = &g_live; cq->live && *p; p = &(*p)->live_next)
		if (*p == cq) {
			*p = cq->live_next;
			cq->live = 0;
			/* (never more read than written, but for a reader that asked about a record it made up) */
			if ((int32_t)(cq->ev_written - cq->ev_read) > 0)
				unread = cq->ev_written - cq->ev_read;
			break;
		}
	pthread_mutex_unlock(&g_evc_lock);
	return unread;
}

/* A queue closed (its count of events read is final) waits until the application has acknowledged every event
 * it read: the library's own count, under the queue's lock, signalled on its condition by ibv_ack_cq_events(),
 * as ibv_cmd_destroy_cq() waits for the kernel's count. No lock of the glue is held. An acknowledgement count
 * ahead of the count read (more acknowledged than handed out: the application's fault) does not hang it. */
static void rdmany_evc_wait(struct rdmany_cq *cq)
{
	uint32_t read;

	pthread_mutex_lock(&g_evc_lock);
	read = cq->ev_read;
	pthread_mutex_unlock(&g_evc_lock);
	pthread_mutex_lock(&cq->ibv_cq.mutex);
	while ((int32_t)(read - cq->ibv_cq.comp_events_completed) > 0)
		pthread_cond_wait(&cq->ibv_cq.cond, &cq->ibv_cq.mutex);
	pthread_mutex_unlock(&cq->ibv_cq.mutex);
	__atomic_add_fetch(&g_evc_waits, 1, __ATOMIC_RELAXED);
}

/* Bench tools only (declared in rdmany_priv.h, which is Linux's): a live queue's counts, and the process's
 * number of destructions at which the glue waited itself. `cq` may be NULL for the last alone. 0 or EINVAL. */
int rdmany_debug_cq_events(struct ibv_cq *ibcq, uint32_t *written, uint32_t *read, uint32_t *acked,
			   unsigned int *glue_waits);
int rdmany_debug_cq_events(struct ibv_cq *ibcq, uint32_t *written, uint32_t *read, uint32_t *acked,
			   unsigned int *glue_waits)
{
	struct rdmany_cq *cq;

	*glue_waits = __atomic_load_n(&g_evc_waits, __ATOMIC_RELAXED);
	if (!ibcq)
		return 0;
	if (verbs_get_device(ibcq->context->device)->ops != &rdmany_dev_ops)
		return EINVAL;
	cq = to_rcq(ibcq);
	pthread_mutex_lock(&g_evc_lock);
	*written = cq->ev_written;
	*read = cq->ev_read;
	pthread_mutex_unlock(&g_evc_lock);
	pthread_mutex_lock(&ibcq->mutex);
	*acked = ibcq->comp_events_completed;
	pthread_mutex_unlock(&ibcq->mutex);
	return 0;
}

/* The engine fails a queue pair by itself (its peer closed, its link was lost, a message was refused): the
 * queue pair the application holds, and the system's record of it, must then read as failed too. Told once
 * per queue pair. Context lock held. */
static void rdmany_mirror_error(struct rdmany_qp *qp)
{
	struct ibv_qp_attr attr = { .qp_state = IBV_QPS_ERR };

	/* the twin's state is the engine's, changed under its own lock (by a poll on any thread, the helper's too):
	 * read atomically */
	if (!qp->eng || __atomic_load_n(&qp->eng->state, __ATOMIC_RELAXED) != IBV_QPS_ERR ||
	    qp->ibv_qp.state == IBV_QPS_ERR || qp->ibv_qp.state == IBV_QPS_RESET)
		return;
	qp->ibv_qp.state = IBV_QPS_ERR;
	rdmany_sys_modify_qp(&qp->ibv_qp, &attr, IBV_QP_STATE);
}

/* The engine failed a queue pair with no completion to show for it (a target that refused its peer's request and has
 * nothing posted, a peer lost while nothing was under way): every queue pair of the context whose twin is in the
 * error state reads as failed, at the poll that follows. One load unless the engine's count moved. */
static void rdmany_mirror_errors(struct rdmany_context *ctx)
{
	unsigned int g = rdmany_verbs_qp_error_gen();
	struct rdmany_qp *qp;

	if (__builtin_expect(g == __atomic_load_n(&ctx->err_seen, __ATOMIC_RELAXED), 1))
		return;
	pthread_mutex_lock(&ctx->lock);
	__atomic_store_n(&ctx->err_seen, g, __ATOMIC_RELAXED);
	for (qp = ctx->qps; qp; qp = qp->next)
		rdmany_mirror_error(qp);
	pthread_mutex_unlock(&ctx->lock);
}

/* A completion that is not a success was polled: its queue pair may have been failed by the engine. */
static void rdmany_failed_wc(struct rdmany_context *ctx, const struct ibv_wc *wc)
{
	struct rdmany_qp *qp;

	pthread_mutex_lock(&ctx->lock);
	for (qp = ctx->qps; qp; qp = qp->next)
		if (qp->ibv_qp.qp_num == wc->qp_num)
			rdmany_mirror_error(qp);
	rdmany_raise_events(ctx);
	pthread_mutex_unlock(&ctx->lock);
}

/*
 * A queue with no twin (its context has no engine) has nothing to report, but the flush completions of its
 * queue pairs moved to the error state: the glue's, served here in the order their receives were posted. Under
 * the context's lock, which the hand-over to the engine (rdmany_twins) takes too: a completion is given either
 * here or by the engine, once.
 */
static __attribute__((noinline, cold)) int rdmany_glue_poll(struct ibv_cq *ibcq, int num, struct ibv_wc *wc)
{
	struct rdmany_cq *cq = to_rcq(ibcq);
	struct rdmany_context *ctx;
	struct rdmany_qp *qp;
	int n = 0;

	if (!__atomic_load_n(&cq->glue_wc, __ATOMIC_RELAXED))
		return 0;
	/* No more in one poll than the queue was made to hold: the engine's own queue gives that (its flush
	 * completions enter it as it has room), and the same queue must not answer differently before and
	 * after its context has an engine. */
	if (num > cq->cqe)
		num = cq->cqe;
	ctx = to_rctx(ibcq->context);
	pthread_mutex_lock(&ctx->lock);
	for (qp = ctx->qps; qp && n < num; qp = qp->next) {
		if (!qp->flushing || qp->init.recv_cq != ibcq)
			continue;
		for (; n < num && qp->nearly; n++, qp->early_head++, qp->nearly--) {
			memset(&wc[n], 0, sizeof(wc[n]));
			wc[n].wr_id = qp->early[qp->early_head].wr_id;
			wc[n].status = IBV_WC_WR_FLUSH_ERR;
			wc[n].opcode = IBV_WC_RECV;
			wc[n].qp_num = qp->ibv_qp.qp_num;
		}
		if (!qp->nearly)
			qp->early_head = 0;
	}
	__atomic_sub_fetch(&cq->glue_wc, (unsigned int)n, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&ctx->lock);
	return n;
}

/* The data path: three calls straight into the engine, on its own objects. */
static int rdmany_poll_cq(struct ibv_cq *ibcq, int num, struct ibv_wc *wc)
{
	struct ibv_cq *eng = __atomic_load_n(&container_of(ibcq, struct rdmany_cq, ibv_cq)->eng, __ATOMIC_ACQUIRE);
	int n, i;

	/* a queue of a context that has no peer yet has no twin, and nothing to report but the glue's own */
	if (__builtin_expect(!eng, 0))
		return rdmany_glue_poll(ibcq, num, wc);
	n = eng->context->ops.poll_cq(eng, num, wc);
	for (i = 0; i < n; i++) {
		if (__builtin_expect(wc[i].status != IBV_WC_SUCCESS, 0))
			rdmany_failed_wc(to_rctx(ibcq->context), &wc[i]);
		rdmany_evt('Q', wc[i].opcode);
	}
	rdmany_mirror_errors(to_rctx(ibcq->context));
	return n;
}

static int rdmany_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr, struct ibv_send_wr **bad)
{
	struct ibv_qp *eng = __atomic_load_n(&container_of(ibqp, struct rdmany_qp, ibv_qp)->eng, __ATOMIC_ACQUIRE);
	int ret;

	if (__builtin_expect(!eng, 0)) {
		struct rdmany_qp *qp = container_of(ibqp, struct rdmany_qp, ibv_qp);

		/* a datagram queue pair's first send binds it (rdmany_ud_bind); a connected one was never given a peer */
		if (qp->init.qp_type != IBV_QPT_UD || qp->ibv_qp.state != IBV_QPS_RTS || !(eng = rdmany_ud_need(qp))) {
			*bad = wr;
			return qp->init.qp_type == IBV_QPT_UD && qp->ibv_qp.state == IBV_QPS_RTS ? errno : EINVAL;
		}
	}
	rdmany_evt('P', ibqp->qp_num);
	ret = eng->context->ops.post_send(eng, wr, bad);
	rdmany_evt('C', (uint32_t)ret);
	/* a program that sleeps on a channel: a completion the post made at once is told now */
	if (__builtin_expect(__atomic_load_n(&rdmany_link_armed, __ATOMIC_RELAXED) != 0, 0))
		rdmany_post_raise(to_rcq(container_of(ibqp, struct rdmany_qp, ibv_qp)->init.send_cq));
	return ret;
}

/* A receive kept before its queue pair has a twin is checked as the engine checks one at its post (verbs_front.c,
 * rdmany_verbs_post_recv): each entry inside a region of the context that allows local writes, so that a receive into a region
 * without local write (read-only pages, perhaps, which the peer's message would fault) is refused at the post, not at
 * a later transition (protection review, L4). ctx->lock held. */
static int rdmany_early_sges_ok(struct rdmany_context *ctx, const struct ibv_recv_wr *wr)
{
	for (int i = 0; i < wr->num_sge; i++) {
		const struct ibv_sge *s = &wr->sg_list[i];
		struct rdmany_mr *mr;

		for (mr = ctx->mrs; mr && mr->vmr.ibv_mr.lkey != s->lkey; mr = mr->next)
			;
		if (!mr || !(mr->access & IBV_ACCESS_LOCAL_WRITE) || s->length > mr->vmr.ibv_mr.length ||
		    s->addr < (uintptr_t)mr->vmr.ibv_mr.addr ||
		    s->addr - (uintptr_t)mr->vmr.ibv_mr.addr > mr->vmr.ibv_mr.length - s->length)
			return 0;
	}
	return 1;
}

/* A receive posted before the queue pair has its twin: kept, in order, and posted to the twin when it is
 * made; or, on a queue pair the glue flushes, a flush completion more. */
static int rdmany_early_recv(struct rdmany_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad)
{
	struct rdmany_context *ctx = to_rctx(qp->ibv_qp.context);
	unsigned int cap = qp->init.cap.max_recv_wr ? qp->init.cap.max_recv_wr : 1, added = 0;
	struct ibv_qp *eng;
	int ret = 0;

	pthread_mutex_lock(&ctx->lock);
	eng = qp->eng;
	if (eng) {		/* made meanwhile */
		pthread_mutex_unlock(&ctx->lock);
		return eng->context->ops.post_recv(eng, wr, bad);
	}
	if ((qp->ibv_qp.state == IBV_QPS_RESET && !qp->flushing) || qp->init.srq) {
		/* verbs: from INIT on, not before; and never on a queue pair of a shared receive queue */
		pthread_mutex_unlock(&ctx->lock);
		*bad = wr;
		return EINVAL;
	}
	if (!qp->early && !(qp->early = calloc(cap, sizeof(*qp->early))))
		ret = ENOMEM;
	if (!ret && qp->early_head) {
		/* flush completions were served from the start of the room: what is left goes back there */
		memmove(qp->early, qp->early + qp->early_head, qp->nearly * sizeof(*qp->early));
		qp->early_head = 0;
	}
	for (; !ret && wr; wr = wr->next) {
		struct rdmany_early *e = &qp->early[qp->early_head + qp->nearly];

		if (qp->early_head + qp->nearly == cap) {
			ret = ENOMEM;
		} else if (wr->num_sge < 0 || wr->num_sge > RDMANY_MAX_SGE || !rdmany_early_sges_ok(ctx, wr)) {
			ret = EINVAL;
		} else {
			e->wr_id = wr->wr_id;
			e->num_sge = wr->num_sge;
			memcpy(e->sge, wr->sg_list, (size_t)wr->num_sge * sizeof(e->sge[0]));
			qp->nearly++;
			added++;
			continue;
		}
		break;
	}
	if (added && qp->flushing) {
		struct rdmany_cq *rcq = to_rcq(qp->init.recv_cq);

		__atomic_add_fetch(&rcq->glue_wc, added, __ATOMIC_RELAXED);
		rdmany_glue_raise(rcq);
	}
	pthread_mutex_unlock(&ctx->lock);
	if (ret)
		*bad = wr;
	return ret;
}

static int rdmany_post_recv(struct ibv_qp *ibqp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad)
{
	struct rdmany_qp *qp = container_of(ibqp, struct rdmany_qp, ibv_qp);
	struct ibv_qp *eng = __atomic_load_n(&qp->eng, __ATOMIC_ACQUIRE);

	if (__builtin_expect(!eng, 0)) {
		/* a datagram queue pair that is ready to receive binds at its first receive (rdmany_ud_bind) */
		if (qp->init.qp_type != IBV_QPT_UD || (qp->ibv_qp.state != IBV_QPS_RTR && qp->ibv_qp.state != IBV_QPS_RTS))
			return rdmany_early_recv(qp, wr, bad);
		if (!(eng = rdmany_ud_need(qp))) {
			*bad = wr;
			return errno;
		}
	}
	return eng->context->ops.post_recv(eng, wr, bad);
}

/* Arm: the next time a completion waits in the queue, one event goes to its channel. "Solicited only" is
 * taken as any completion (a superset: a consumer polls after every event). */
static int rdmany_req_notify_cq(struct ibv_cq *ibcq, int solicited_only)
{
	struct rdmany_cq *cq = container_of(ibcq, struct rdmany_cq, ibv_cq);

	if (!ibcq->channel)
		return 0;	/* nobody to tell */
	rdmany_evt('A', 0);
	pthread_mutex_lock(&g_ev_lock);
	if (!cq->armed) {
		__atomic_store_n(&cq->armed, 1, __ATOMIC_RELAXED);
		/* while a queue is armed the link helpers nap RDMANY_LINK_EVENT_US, not their period: the sleeper is
		 * woken within tens of microseconds (the engine's rdmany_link_armed; back to the period once none has been
		 * for RDMANY_LINK_EVENT_HOLD_MS, and a nap of the period is cut short by this arm) */
		rdmany_link_arm();
		cq->ev_next = g_armed;
		g_armed = cq;
		__atomic_add_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&g_ev_lock);
	return 0;
}

static int rdmany_destroy_qp(struct ibv_qp *ibqp);

/* A random 32-bit value from the system's generator; 0 or an errno (a failed draw refuses the creation). */
static int rdmany_random_u32(uint32_t *r)
{
#if defined(__APPLE__)
	arc4random_buf(r, sizeof(*r));
	return 0;
#else
	ssize_t n = getrandom(r, sizeof(*r), 0);

	return n == (ssize_t)sizeof(*r) ? 0 : n < 0 && errno ? errno : EIO;
#endif
}

/*
 * A number for a new queue pair where the system does not choose (the Darwin seam, until it does; on Linux the
 * module always does): the device's lowest free index from 2 to 2^16 - 2 in this process and a random generation
 * other than the last at that index, as the module hands them out. Unique on the device as long as one process
 * holds it, which is the case of a Mac's cable. g_lock held. 0 with *qpn, or an errno.
 */
static int rdmany_qpn_take(struct rdmany_device *dev, uint32_t *qpn)
{
	const unsigned int top = (1u << RDMANY_QPN_INDEX_BITS) - 1, gens = 1u << (24 - RDMANY_QPN_INDEX_BITS);
	unsigned int idx;
	uint32_t r, g;
	int ret;

	if (!dev->qpn_used) {
		dev->qpn_used = calloc(top / 64 + 1, sizeof(uint64_t));
		dev->qpn_genset = calloc(top / 64 + 1, sizeof(uint64_t));
		dev->qpn_gen = calloc(top + 1, 1);
		if (!dev->qpn_used || !dev->qpn_genset || !dev->qpn_gen) {
			free(dev->qpn_used);
			free(dev->qpn_genset);
			free(dev->qpn_gen);
			dev->qpn_used = dev->qpn_genset = NULL;
			dev->qpn_gen = NULL;
			return ENOMEM;
		}
	}
	for (idx = 2; idx < top && (dev->qpn_used[idx / 64] >> (idx % 64) & 1); idx++)
		;
	if (idx >= top)
		return ENOMEM;
	ret = rdmany_random_u32(&r);
	if (ret)
		return ret;
	if (dev->qpn_genset[idx / 64] >> (idx % 64) & 1) {
		g = r % (gens - 1);
		if (g >= dev->qpn_gen[idx])
			g++;
	} else {
		g = r % gens;
		dev->qpn_genset[idx / 64] |= 1ull << (idx % 64);
	}
	dev->qpn_gen[idx] = (uint8_t)g;
	dev->qpn_used[idx / 64] |= 1ull << (idx % 64);
	*qpn = g << RDMANY_QPN_INDEX_BITS | idx;
	return 0;
}

static void rdmany_qpn_give(struct rdmany_device *dev, uint32_t qpn)
{
	unsigned int idx = qpn & ((1u << RDMANY_QPN_INDEX_BITS) - 1);

	if (dev->qpn_used)
		dev->qpn_used[idx / 64] &= ~(1ull << (idx % 64));
}

static struct rdmany_device *to_rdmany_dev(struct ibv_context *context)
{
	return container_of(verbs_get_device(context->device), struct rdmany_device, vdev);
}

static struct ibv_qp *rdmany_create_qp(struct ibv_pd *ibpd, struct ibv_qp_init_attr *attr)
{
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	struct rdmany_qp *qp;
	uint32_t qpn;
	int ret;

	/* Unreliable connected; and reliable connected at its first stage: ordered, acknowledged (a send's
	 * success means the peer's queue pair has taken the message), fail-stop (a lost frame ends the queue
	 * pair, nothing is sent again). RDMANY_RC=off refuses the type, for an operator who wants a reliable
	 * queue pair only once it resends. */
	if ((attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC && attr->qp_type != IBV_QPT_UD) ||
	    (attr->qp_type == IBV_QPT_UD && attr->srq) ||	/* a datagram queue pair takes no shared queue yet */
	    (attr->qp_type == IBV_QPT_RC && g_rc_off) || (attr->qp_type == IBV_QPT_UD && g_ud_off)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (attr->qp_type == IBV_QPT_UD && g_route.me) {
		static int said;

		if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
			fprintf(stderr, "rdmany: %s: a datagram queue pair is refused with routing (RDMANY_NODE): datagrams "
				"over routed links are not served yet; on a cable without routing they are\n",
				ibv_get_device_name(ibpd->context->device));
		errno = EOPNOTSUPP;
		return NULL;
	}
	/* with a shared receive queue (one of this context's) the receive sizes are not the queue pair's */
	if (!attr->send_cq || !attr->recv_cq || attr->cap.max_inline_data > RDMANY_MAX_INLINE ||
	    (attr->srq && attr->srq->context != ibpd->context) ||
	    (!attr->srq && (attr->cap.max_recv_wr > RDMANY_MAX_WR || attr->cap.max_recv_sge > RDMANY_MAX_SGE)) ||
	    attr->cap.max_send_wr > RDMANY_MAX_WR || attr->cap.max_send_sge > RDMANY_MAX_SGE) {
		errno = EINVAL;
		return NULL;
	}
	qp = calloc(1, sizeof(*qp));
	if (!qp)
		return NULL;
	qp->init = *attr;
	if (attr->srq)
		qp->init.cap.max_recv_wr = qp->init.cap.max_recv_sge = 0;
	/* The number is what the peer is told and what travels on the wire; the engine addresses the queue pair's
	 * slot by its index. The system chooses it where it can (unique on the device among every process's), else
	 * the glue does and the system records it. The engine's twin, made when the queue pair is given its peer,
	 * takes it. */
	qpn = 0;
	ret = 0;
	if (!rdmany_sys_chooses_qpn(ibpd->context)) {
		pthread_mutex_lock(&g_lock);
		ret = rdmany_qpn_take(to_rdmany_dev(ibpd->context), &qpn);
		pthread_mutex_unlock(&g_lock);
		qp->glue_qpn = !ret;
	}
	if (!ret)
		ret = rdmany_sys_create_qp(ibpd, &qp->ibv_qp, attr, qpn);
	if (ret) {
		if (qp->glue_qpn) {
			pthread_mutex_lock(&g_lock);
			rdmany_qpn_give(to_rdmany_dev(ibpd->context), qpn);
			pthread_mutex_unlock(&g_lock);
		}
		free(qp);
		errno = ret;
		return NULL;
	}
	/* what the engine gives: the sizes asked for, and inline data up to the provider's limit */
	attr->cap = qp->init.cap;
	attr->cap.max_inline_data = RDMANY_MAX_INLINE;
	qp->ibv_qp.context = ibpd->context;	/* the library sets these too, after this returns */
	qp->ibv_qp.pd = ibpd;
	if (qpn)
		qp->ibv_qp.qp_num = qpn;	/* the glue's; else the system's own, filled by it */
	rdmany_qpset_add(qp);
	pthread_mutex_lock(&ctx->lock);
	qp->next = ctx->qps;
	ctx->qps = qp;
	/* on a context that has its peer already the twin is made at once */
	ret = ctx->eng ? rdmany_twin_qp(ctx, qp, 0) : 0;
	pthread_mutex_unlock(&ctx->lock);
	if (ret) {
		rdmany_destroy_qp(&qp->ibv_qp);
		errno = ret;
		return NULL;
	}
	return &qp->ibv_qp;
}

/* ---- the extended queue pair (ibv_create_qp_ex, ibv_wr_*) ---------------------------------------------------------
 *
 * The engine implements struct ibv_qp_ex (its twin's): the batch of work requests and its all-or-nothing post. The
 * application's queue pair is rdma-core's verbs_qp with VERBS_QP_EX, so that the library's ibv_qp_to_qp_ex answers,
 * and its builders and setters forward to the twin's: each builder gives the twin the wr_id and wr_flags the
 * application set first. The region (wr_start .. wr_complete / wr_abort) holds the queue pair's mutex; a region begun
 * before the queue pair has its twin (no peer yet) fails as a whole with EINVAL, as ibv_post_send does then. One table
 * entry per send operation, as in the engine: the one-sided operations, the atomics and window binds add theirs. */
static struct rdmany_qp *qx_qp(struct ibv_qp_ex *qx)
{
	return container_of(qx, struct rdmany_qp, vqp.qp_ex);
}

static void rdmany_wr_start(struct ibv_qp_ex *qx)
{
	struct rdmany_qp *qp = qx_qp(qx);
	struct ibv_qp *eng;

	pthread_mutex_lock(&qp->wr_lock);
	eng = __atomic_load_n(&qp->eng, __ATOMIC_ACQUIRE);
	qp->wr_eng = eng ? rdmany_verbs_qp_ex_enable(eng, qp->send_ops) : NULL;
	if (qp->wr_eng)
		qp->wr_eng->wr_start(qp->wr_eng);
}

static int rdmany_wr_complete(struct ibv_qp_ex *qx)
{
	struct rdmany_qp *qp = qx_qp(qx);
	int ret = qp->wr_eng ? qp->wr_eng->wr_complete(qp->wr_eng) : EINVAL;

	qp->wr_eng = NULL;
	pthread_mutex_unlock(&qp->wr_lock);
	/* a program that sleeps on a channel: a completion the batch made at once is told now (as from post_send) */
	if (__builtin_expect(__atomic_load_n(&rdmany_link_armed, __ATOMIC_RELAXED) != 0, 0))
		rdmany_post_raise(to_rcq(qp->init.send_cq));
	return ret;
}

static void rdmany_wr_abort(struct ibv_qp_ex *qx)
{
	struct rdmany_qp *qp = qx_qp(qx);

	if (qp->wr_eng)
		qp->wr_eng->wr_abort(qp->wr_eng);
	qp->wr_eng = NULL;
	pthread_mutex_unlock(&qp->wr_lock);
}

/* A builder: the twin takes the request's wr_id and wr_flags as the application set them. */
static struct ibv_qp_ex *rdmany_wr_builder(struct ibv_qp_ex *qx)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e) {
		e->wr_id = qx->wr_id;
		e->wr_flags = qx->wr_flags;
	}
	return e;
}

static void rdmany_wr_send(struct ibv_qp_ex *qx)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_send(e);
}

static void rdmany_wr_set_sge(struct ibv_qp_ex *qx, uint32_t lkey, uint64_t addr, uint32_t length)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e)
		e->wr_set_sge(e, lkey, addr, length);
}

static void rdmany_wr_set_sge_list(struct ibv_qp_ex *qx, size_t num_sge, const struct ibv_sge *sg_list)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e)
		e->wr_set_sge_list(e, num_sge, sg_list);
}

static void rdmany_wr_set_inline_data(struct ibv_qp_ex *qx, void *addr, size_t length)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e)
		e->wr_set_inline_data(e, addr, length);
}

static void rdmany_wr_set_inline_data_list(struct ibv_qp_ex *qx, size_t num_buf, const struct ibv_data_buf *buf_list)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e)
		e->wr_set_inline_data_list(e, num_buf, buf_list);
}

/* For datagram queue pairs (agent C's): installed with them, the address as ibv_post_send carries it. */
static void rdmany_wr_set_ud_addr(struct ibv_qp_ex *qx, struct ibv_ah *ah, uint32_t remote_qpn, uint32_t remote_qkey)
{
	struct ibv_qp_ex *e = qx_qp(qx)->wr_eng;

	if (e && e->wr_set_ud_addr)
		e->wr_set_ud_addr(e, ah, remote_qpn, remote_qkey);
}

static void rdmany_install_send(struct ibv_qp_ex *qx)
{
	qx->wr_send = rdmany_wr_send;
}

/* The one-sided builders (section 22 of the engine's document): forwarded as they are, checked by the engine's
 * wr_complete as ibv_post_send checks them. */
static void rdmany_wr_send_imm(struct ibv_qp_ex *qx, uint32_t imm_data)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_send_imm(e, imm_data);
}

static void rdmany_wr_rdma_write(struct ibv_qp_ex *qx, uint32_t rkey, uint64_t remote_addr)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_rdma_write(e, rkey, remote_addr);
}

static void rdmany_wr_rdma_write_imm(struct ibv_qp_ex *qx, uint32_t rkey, uint64_t remote_addr, uint32_t imm_data)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_rdma_write_imm(e, rkey, remote_addr, imm_data);
}

static void rdmany_wr_rdma_read(struct ibv_qp_ex *qx, uint32_t rkey, uint64_t remote_addr)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_rdma_read(e, rkey, remote_addr);
}

static void rdmany_wr_atomic_cmp_swp(struct ibv_qp_ex *qx, uint32_t rkey, uint64_t remote_addr, uint64_t compare,
				     uint64_t swap)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_atomic_cmp_swp(e, rkey, remote_addr, compare, swap);
}

static void rdmany_wr_atomic_fetch_add(struct ibv_qp_ex *qx, uint32_t rkey, uint64_t remote_addr, uint64_t add)
{
	struct ibv_qp_ex *e = rdmany_wr_builder(qx);

	if (e)
		e->wr_atomic_fetch_add(e, rkey, remote_addr, add);
}

static void rdmany_install_send_imm(struct ibv_qp_ex *qx) { qx->wr_send_imm = rdmany_wr_send_imm; }
static void rdmany_install_rdma_write(struct ibv_qp_ex *qx) { qx->wr_rdma_write = rdmany_wr_rdma_write; }
static void rdmany_install_rdma_write_imm(struct ibv_qp_ex *qx) { qx->wr_rdma_write_imm = rdmany_wr_rdma_write_imm; }
static void rdmany_install_rdma_read(struct ibv_qp_ex *qx) { qx->wr_rdma_read = rdmany_wr_rdma_read; }
static void rdmany_install_atomic_cmp_swp(struct ibv_qp_ex *qx) { qx->wr_atomic_cmp_swp = rdmany_wr_atomic_cmp_swp; }
static void rdmany_install_atomic_fetch_add(struct ibv_qp_ex *qx) { qx->wr_atomic_fetch_add = rdmany_wr_atomic_fetch_add; }

static const struct {
	uint64_t flag;					/* IBV_QP_EX_WITH_* */
	void (*install)(struct ibv_qp_ex *qx);		/* its forwarding builder */
} rdmany_send_ops[] = {
	{ IBV_QP_EX_WITH_SEND, rdmany_install_send },
	{ IBV_QP_EX_WITH_SEND_WITH_IMM, rdmany_install_send_imm },
	{ IBV_QP_EX_WITH_RDMA_WRITE, rdmany_install_rdma_write },
	{ IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM, rdmany_install_rdma_write_imm },
	{ IBV_QP_EX_WITH_RDMA_READ, rdmany_install_rdma_read },
	{ IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP, rdmany_install_atomic_cmp_swp },
	{ IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD, rdmany_install_atomic_fetch_add },
};

/* The send operations a queue pair of this context may ask for: the engine's, less the one-sided ones where the
 * device reports none (rdmany_query_device_ex: the engine's own figures, nothing where the system's keys could be
 * guessed) and less the atomics where it reports IBV_ATOMIC_NONE. */
static uint64_t rdmany_send_ops_allowed(struct ibv_context *context)
{
	uint64_t ops = rdmany_verbs_send_ops_flags();
	struct rdmany_verbs_rma_caps rc;

	rdmany_verbs_query_rma(&rc);
	if (!rdmany_sys_keys_random(context))
		memset(&rc, 0, sizeof(rc));
	if (!rc.max_qp_rd_atom)
		ops &= ~(uint64_t)(IBV_QP_EX_WITH_SEND_WITH_IMM | IBV_QP_EX_WITH_RDMA_WRITE | IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM |
				   IBV_QP_EX_WITH_RDMA_READ | IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP |
				   IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD);
	if (rc.atomic_cap == IBV_ATOMIC_NONE)
		ops &= ~(uint64_t)(IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP | IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD);
	return ops;
}

/* Base attributes and send operations, as the engine takes them: other comp_mask bits (XRC, create flags, TSO,
 * receive hashing) and any operation the engine does not carry are refused (EOPNOTSUPP), and a request with no
 * send operation is a plain queue pair, as rdma-core's own inline makes it. */
static struct ibv_qp *rdmany_create_qp_ex(struct ibv_context *context, struct ibv_qp_init_attr_ex *a)
{
	uint64_t ops = (a->comp_mask & IBV_QP_INIT_ATTR_SEND_OPS_FLAGS) ? a->send_ops_flags : 0;
	struct ibv_qp_init_attr init = {};
	struct rdmany_context *ctx = to_rctx(context);
	struct rdmany_qp *qp;
	struct ibv_qp *ibqp;
	struct ibv_qp_ex *qx;

	if (a->comp_mask & ~(uint32_t)(IBV_QP_INIT_ATTR_PD | IBV_QP_INIT_ATTR_SEND_OPS_FLAGS)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (!(a->comp_mask & IBV_QP_INIT_ATTR_PD) || !a->pd || a->pd->context != context) {
		errno = EINVAL;
		return NULL;
	}
	if (ops & ~rdmany_send_ops_allowed(context)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	/* no ibv_qp_ex for a datagram queue pair yet: the engine's batch does not take the datagram path */
	if (ops && a->qp_type == IBV_QPT_UD) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	init.qp_context = a->qp_context;
	init.send_cq = a->send_cq;
	init.recv_cq = a->recv_cq;
	init.srq = a->srq;
	init.cap = a->cap;
	init.qp_type = a->qp_type;
	init.sq_sig_all = a->sq_sig_all;
	ibqp = rdmany_create_qp(a->pd, &init);
	if (!ibqp)
		return NULL;
	a->cap = init.cap;
	/* the library sets these itself after ibv_create_qp, not after this */
	ibqp->qp_context = a->qp_context;
	if (!ops)
		return ibqp;
	qp = container_of(ibqp, struct rdmany_qp, ibv_qp);
	qx = &qp->vqp.qp_ex;
	pthread_mutex_init(&qp->wr_lock, NULL);
	qx->comp_mask = 0;
	qx->wr_start = rdmany_wr_start;
	qx->wr_complete = rdmany_wr_complete;
	qx->wr_abort = rdmany_wr_abort;
	qx->wr_set_sge = rdmany_wr_set_sge;
	qx->wr_set_sge_list = rdmany_wr_set_sge_list;
	qx->wr_set_inline_data = rdmany_wr_set_inline_data;
	qx->wr_set_inline_data_list = rdmany_wr_set_inline_data_list;
	if (a->qp_type == IBV_QPT_UD)
		qx->wr_set_ud_addr = rdmany_wr_set_ud_addr;
	for (size_t i = 0; i < sizeof(rdmany_send_ops) / sizeof(rdmany_send_ops[0]); i++)
		if (ops & rdmany_send_ops[i].flag)
			rdmany_send_ops[i].install(qx);
	pthread_mutex_lock(&ctx->lock);
	qp->send_ops = ops;
	if (qp->eng)		/* a context that had its peer made the twin at once */
		rdmany_verbs_qp_ex_enable(qp->eng, ops);
	pthread_mutex_unlock(&ctx->lock);
	qp->vqp.comp_mask |= VERBS_QP_EX;
	return ibqp;
}

/* A queue pair that has no twin is in the error state: verbs flushes the receives it holds and those posted
 * after. With the context's engine there, by the engine, as for any queue pair in that state: the queue pair
 * gets its twin now, in it. Without, by the glue, from the queue's own poll (rdmany_glue_poll), until the
 * context gets its engine (rdmany_twins). ctx->lock held. 0 or an errno. */
static int rdmany_error_no_twin(struct rdmany_context *ctx, struct rdmany_qp *qp)
{
	if (ctx->eng)
		return rdmany_twin_qp(ctx, qp, 1);
	if (!qp->flushing) {
		qp->flushing = 1;
		if (qp->nearly) {
			struct rdmany_cq *rcq = to_rcq(qp->init.recv_cq);

			__atomic_add_fetch(&rcq->glue_wc, qp->nearly, __ATOMIC_RELAXED);
			rdmany_glue_raise(rcq);
		}
	}
	return 0;
}

static int rdmany_modify_qp(struct ibv_qp *ibqp, struct ibv_qp_attr *attr, int mask)
{
	struct rdmany_qp *qp = container_of(ibqp, struct rdmany_qp, ibv_qp);
	struct rdmany_context *ctx = to_rctx(ibqp->context);
	enum ibv_qp_state to = (mask & IBV_QP_STATE) ? attr->qp_state : IBV_QPS_UNKNOWN;
	struct ibv_qp_attr eattr = *attr;
	int ret, node;

	/* the system's record first: there the transition is checked as the kernel's core defines it */
	ret = rdmany_sys_modify_qp(ibqp, attr, mask);
	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	if (to == IBV_QPS_INIT) {
		qp->attr_init = *attr;
		qp->mask_init = mask;
	}
	if (qp->init.qp_type == IBV_QPT_UD) {
		if (mask & IBV_QP_QKEY) {
			qp->qkey = attr->qkey;
			qp->has_qkey = 1;
		}
		/* ready-to-receive with receives already posted is a first need of the cable (rdmany_ud_bind); the
		 * transition itself goes to the twin below */
		if (!qp->eng && to == IBV_QPS_RTR && qp->nearly && !qp->flushing &&
		    (ret = rdmany_ud_bind(ctx, qp, qp->ibv_qp.state))) {
			struct ibv_qp_attr err = { .qp_state = IBV_QPS_ERR };

			rdmany_sys_modify_qp(ibqp, &err, IBV_QP_STATE);
			if (!qp->eng)
				rdmany_error_no_twin(ctx, qp);
			pthread_mutex_unlock(&ctx->lock);
			return ret;
		}
	}
	if (to == IBV_QPS_RTR && qp->init.qp_type != IBV_QPT_UD) {
		struct rdmany_dest dest;
		int self = 0;

		/* Here the queue pair learns its peer, and with it, the first time, the context. Its address goes
		 * through the resolver: a group names no peer. This device's own address (RDMANY_DEST_LOCAL,
		 * rdmany_addr_is_own) makes a loopback queue pair (the engine's design notes, section 29): its context is
		 * bound as any other's, so that it shares the context's regions and queues with the cable's queue
		 * pairs, and the engine binds it to its loop node. Its peer must be a queue pair of this process on
		 * this device: the loop node is this process's memory. */
		if (rdmany_resolve(ctx, &attr->ah_attr, &dest) || dest.kind == RDMANY_DEST_MCAST) {
			node = -1;
		} else if (dest.kind == RDMANY_DEST_LOCAL) {
			self = 1;
			if (!rdmany_qpset_has(ibqp->context->device, attr->dest_qp_num)) {
				char note[384];

				rdmany_self_gid_note(ibqp->context, &attr->ah_attr, note, sizeof(note));
				fprintf(stderr, "rdmany: %s: queue pair %u: its destination is this device itself, and queue "
					"pair %u is not one of this process's on it: queue pairs of two processes on one "
					"device do not connect (use the two ends of a cable)%s\n",
					ibv_get_device_name(ibqp->context->device), ibqp->qp_num, attr->dest_qp_num, note);
				ret = EINVAL;
				node = 0;
			} else if (g_route.me && !ctx->eng) {
				/* with routing a context serves the node of its first queue pair: a loopback one names none */
				fprintf(stderr, "rdmany: %s: queue pair %u: its destination is this device itself, and with "
					"routing such a queue pair needs a context that has a queue pair toward a node "
					"already\n", ibv_get_device_name(ibqp->context->device), ibqp->qp_num);
				ret = EINVAL;
				node = 0;
			} else {
				node = g_route.me ? (int)ctx->peer : (int)ctx->peer_end;
			}
		} else {
			node = (int)dest.node;
		}
		if (!ret && (node < 1 || node > 254 || (!self && (unsigned int)node == g_route.me))) {
			/* the engine tells a peer by a number from 1 to 254 (its LID is that number plus one) */
			if (g_route.me)
				fprintf(stderr, "rdmany: %s: queue pair %u: the destination names no node of the "
					"fabric (LID %u)\n", ibv_get_device_name(ibqp->context->device),
					ibqp->qp_num, attr->ah_attr.dlid);
			else
				fprintf(stderr, "rdmany: %s: queue pair %u: the system side numbers the cable's "
					"other end %d, and an end's number must be from 1 to 254\n",
					ibv_get_device_name(ibqp->context->device), ibqp->qp_num, node);
			ret = EINVAL;
		}
		if (!ret)
			ret = rdmany_bind(ctx, (unsigned int)node);
		if (!ret)
			ret = rdmany_twin_qp(ctx, qp, 0);
		if (ret) {
			/* Refused before the engine was asked: the destination names no node, the cable has no
			 * engine, the context serves another node, or there is no memory for the twin. The
			 * system's record says ready-to-receive all the same, and verbs has no way back from
			 * there but the error state: put it there, so that whoever asks reads the truth and no
			 * queue pair reads as healthy with no twin behind it; its receives are flushed as for any
			 * queue pair that goes there without a peer (as far as that can be done: a second
			 * failure here changes nothing of what the caller is told). */
			struct ibv_qp_attr err = { .qp_state = IBV_QPS_ERR };

			rdmany_sys_modify_qp(ibqp, &err, IBV_QP_STATE);
			if (!qp->eng)
				rdmany_error_no_twin(ctx, qp);
		}
		if (!ret) {
			/* The engine is told its peer in the one form it reads: that port or node, plus one; for a
			 * loopback queue pair its own LID (its own port plus one), which binds it to its loop node.
			 * It binds the queue pair without waiting for the peer (an application's two ends
			 * reach this point one after the other): the channel comes up when the peer's first
			 * frame is heard, and sends and receives posted before that wait in the engine. */
			struct ibv_port_attr own = {};

			eattr.ah_attr.is_global = 0;
			eattr.ah_attr.dlid = (uint16_t)(ctx->peer + 1);
			if (self) {
				ret = eng_ibv_query_port(ctx->eng, 1, &own);
				eattr.ah_attr.dlid = own.lid;
			}
			/* a loopback queue pair is not the cable link's: a loss of the cable is not its loss */
			if (!ret && self != qp->loop && ctx->link) {
				if (self)
					__atomic_sub_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
				else
					__atomic_add_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
			}
			if (!ret && self != qp->loop) {
				__atomic_store_n(&qp->loop, self, __ATOMIC_RELAXED);  /* read by rdmany_rs_count */
				pthread_mutex_lock(&g_rs_lock);
				rdmany_rs_count(qp);    /* out of (or back in) the link's count of readers too */
				pthread_mutex_unlock(&g_rs_lock);
			}
			/* g_ev_lock: a helper thread may be at work on this queue pair or on its queues, and
			 * a transition must not run beside it */
			pthread_mutex_lock(&g_ev_lock);
			if (!ret)
				ret = eng_ibv_modify_qp(qp->eng, &eattr, mask);
			if (ret) {
				/* The system's record already says ready-to-receive, and verbs has no way back
				 * from there but the error state: put it there, so that whoever asks reads the
				 * truth, and say why when the reason is ours. */
				struct ibv_qp_attr err = { .qp_state = IBV_QPS_ERR };

				if (ret == EBUSY)
					fprintf(stderr, "rdmany: %s: queue pair %u: another queue pair of this process is "
						"connected to that peer queue pair already; this one is not connected\n",
						ibv_get_device_name(ibqp->context->device), ibqp->qp_num);
				rdmany_sys_modify_qp(ibqp, &err, IBV_QP_STATE);
			}
			if (!ret && !qp->unsettled) {
				/* from here the peer may send to it: its set-up goes on whether the
				 * application calls or not */
				qp->unsettled = 1;
				qp->ev_next = g_unsettled;
				g_unsettled = qp;
				__atomic_add_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			}
			pthread_mutex_unlock(&g_ev_lock);
		}
	} else if (qp->eng) {
		pthread_mutex_lock(&g_ev_lock);
		ret = eng_ibv_modify_qp(qp->eng, &eattr, mask);
		pthread_mutex_unlock(&g_ev_lock);
	} else if (to == IBV_QPS_ERR) {
		/* a queue pair that never had a peer, to the error state */
		ret = rdmany_error_no_twin(ctx, qp);
	} else if (to == IBV_QPS_RESET) {
		/* verbs: RESET empties the queues; and the next twin starts from RESET */
		if (qp->flushing)
			__atomic_sub_fetch(&to_rcq(qp->init.recv_cq)->glue_wc, qp->nearly, __ATOMIC_RELAXED);
		qp->flushing = 0;
		qp->early_head = 0;
		qp->nearly = 0;
		qp->mask_init = 0;
	}
	if (!ret && to == IBV_QPS_ERR) {
		/* The application's own move to the error state: what the engine named meanwhile (LAST_WQE_REACHED
		 * for a queue pair of a shared receive queue: no receive of the queue is taken for it from here) is
		 * raised now, before the call returns (UCX destroys the queue pair on it). A queue pair that never had
		 * a twin never took one. */
		if (!qp->eng && qp->init.srq)
			__atomic_or_fetch(&qp->ev_due, RDMANY_EV_LAST_WQE, __ATOMIC_RELAXED);
		rdmany_qp_raise(qp);
	}
	if (!ret && to == IBV_QPS_RESET) {
		/* out of the error state: a next entry into it is said again */
		__atomic_store_n(&qp->ev_due, 0, __ATOMIC_RELAXED);
		qp->err_said = 0;
		qp->lastwqe_said = 0;
	}
	pthread_mutex_unlock(&ctx->lock);
	return ret;
}

static int rdmany_query_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask, struct ibv_qp_init_attr *init)
{
	struct rdmany_context *ctx = to_rctx(qp->context);

	/* asked before any failed completion was polled: the engine's verdict first */
	pthread_mutex_lock(&ctx->lock);
	rdmany_mirror_error(container_of(qp, struct rdmany_qp, ibv_qp));
	rdmany_raise_events(ctx);
	pthread_mutex_unlock(&ctx->lock);
	return rdmany_sys_query_qp(qp, attr, mask, init);
}

/* A queue pair's twin leaves its link's count of queue pairs (rdmany_twin_qp counts it): from here on a loss of that
 * link is no longer this queue pair's. A datagram or a loopback one was never counted. At its destroy, and at its
 * context's end for one the application left (rdmany_ctx_forget_left). */
static void rdmany_qp_uncount(struct rdmany_context *ctx, struct rdmany_qp *qp)
{
	if (qp->eng && ctx->link && qp->init.qp_type != IBV_QPT_UD && !qp->loop)
		__atomic_sub_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
}

static int rdmany_destroy_qp(struct ibv_qp *ibqp)
{
	struct rdmany_qp *qp = container_of(ibqp, struct rdmany_qp, ibv_qp), **p;
	struct rdmany_context *ctx = to_rctx(ibqp->context);
	int ret = rdmany_sys_destroy_qp(ibqp);

	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->qps; *p; p = &(*p)->next)
		if (*p == qp) {
			*p = qp->next;
			break;
		}
	/* the flush completions the glue held for it go with it (a card's driver cleans its queue of them) */
	if (qp->flushing)
		__atomic_sub_fetch(&to_rcq(qp->init.recv_cq)->glue_wc, qp->nearly, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&ctx->lock);
	rdmany_ev_forget_qp(qp);
	rdmany_rs_forget(qp);	/* before its number can be given to another */
	rdmany_qpset_del(qp);
	if (qp->glue_qpn) {
		pthread_mutex_lock(&g_lock);
		rdmany_qpn_give(to_rdmany_dev(ibqp->context), ibqp->qp_num);
		pthread_mutex_unlock(&g_lock);
	}
	if (qp->send_ops)
		pthread_mutex_destroy(&qp->wr_lock);
	if (qp->eng) {
		rdmany_qp_uncount(ctx, qp);
		eng_ibv_destroy_qp(qp->eng);
	}
	free(qp->early);
	free(qp);
	return 0;
}

/* ---- shared receive queues ------------------------------------------------------------------------------- */

/* Whether this context offers shared receive queues: the engine has them (RDMANY_SRQ=0 says it has not) and the
 * system can raise their events (rdmany_sys_obj_events; on Linux the module's method): without LAST_WQE_REACHED a
 * consumer that waits for it before it destroys a queue pair (UCX) would wait for ever. */
static int rdmany_srq_offered(struct ibv_context *context)
{
	const char *v = getenv("RDMANY_SRQ");

	return !(v && *v && !strtol(v, NULL, 0)) && rdmany_sys_obj_events(context);
}

static struct ibv_srq *rdmany_create_srq(struct ibv_pd *ibpd, struct ibv_srq_init_attr *attr)
{
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	struct rdmany_srq *srq;
	int ret;

	if (!rdmany_srq_offered(ibpd->context)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (!attr->attr.max_wr || attr->attr.max_wr > RDMANY_MAX_WR || attr->attr.max_sge > RDMANY_MAX_SGE) {
		errno = EINVAL;
		return NULL;
	}
	srq = calloc(1, sizeof(*srq));
	if (!srq)
		return NULL;
	ret = rdmany_sys_create_srq(ibpd, &srq->ibv_srq, attr);
	if (ret) {
		free(srq);
		errno = ret;
		return NULL;
	}
	if (!attr->attr.max_sge)
		attr->attr.max_sge = 1;
	attr->attr.srq_limit = 0;
	srq->init = *attr;
	srq->ibv_srq.context = ibpd->context;	/* the library sets these too, after this returns */
	srq->ibv_srq.pd = ibpd;
	pthread_mutex_lock(&ctx->lock);
	srq->next = ctx->srqs;
	ctx->srqs = srq;
	/* on a context that has its engine the twin is made at once; else the receives wait here for it */
	ret = ctx->eng ? rdmany_twin_srq(srq) : (srq->early = calloc(attr->attr.max_wr, sizeof(*srq->early))) ? 0 : ENOMEM;
	if (ret)
		ctx->srqs = srq->next;
	pthread_mutex_unlock(&ctx->lock);
	if (ret) {
		rdmany_sys_destroy_srq(&srq->ibv_srq);
		free(srq);
		errno = ret;
		return NULL;
	}
	return &srq->ibv_srq;
}

static int rdmany_modify_srq(struct ibv_srq *ibsrq, struct ibv_srq_attr *attr, int mask)
{
	struct rdmany_srq *srq = container_of(ibsrq, struct rdmany_srq, ibv_srq);
	struct rdmany_context *ctx = to_rctx(ibsrq->context);
	int ret;

	if (mask & IBV_SRQ_MAX_WR)
		return EINVAL;			/* no resize (as the system refuses it) */
	ret = rdmany_sys_modify_srq(ibsrq, attr, mask);
	if (ret || !(mask & IBV_SRQ_LIMIT))
		return ret;
	pthread_mutex_lock(&ctx->lock);
	if (srq->eng)
		ret = eng_ibv_modify_srq(srq->eng, attr, IBV_SRQ_LIMIT);
	else
		srq->limit = attr->srq_limit;
	pthread_mutex_unlock(&ctx->lock);
	return ret;
}

static int rdmany_query_srq(struct ibv_srq *ibsrq, struct ibv_srq_attr *attr)
{
	return rdmany_sys_query_srq(ibsrq, attr);
}

static int rdmany_destroy_srq(struct ibv_srq *ibsrq)
{
	struct rdmany_srq *srq = container_of(ibsrq, struct rdmany_srq, ibv_srq), **p;
	struct rdmany_context *ctx = to_rctx(ibsrq->context);
	int ret = rdmany_sys_destroy_srq(ibsrq);	/* EBUSY there while queue pairs are attached */

	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->srqs; *p; p = &(*p)->next)
		if (*p == srq) {
			*p = srq->next;
			break;
		}
	pthread_mutex_unlock(&ctx->lock);
	if (srq->eng)
		eng_ibv_destroy_srq(srq->eng);
	free(srq->early);
	free(srq);
	return 0;
}


/* The data path: straight to the twin; before it exists, kept in order, each checked as a card would at the post. */
static int rdmany_post_srq_recv(struct ibv_srq *ibsrq, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad)
{
	struct rdmany_srq *srq = container_of(ibsrq, struct rdmany_srq, ibv_srq);
	struct ibv_srq *eng = __atomic_load_n(&srq->eng, __ATOMIC_ACQUIRE);
	struct rdmany_context *ctx;
	int ret = 0;

	if (__builtin_expect(eng != NULL, 1))
		return eng->context->ops.post_srq_recv(eng, wr, bad);
	ctx = to_rctx(ibsrq->context);
	pthread_mutex_lock(&ctx->lock);
	if ((eng = srq->eng)) {			/* made meanwhile */
		pthread_mutex_unlock(&ctx->lock);
		return eng->context->ops.post_srq_recv(eng, wr, bad);
	}
	for (; wr; wr = wr->next) {
		struct rdmany_early *e = &srq->early[srq->nearly];

		if (wr->num_sge < 0 || (unsigned int)wr->num_sge > srq->init.attr.max_sge) {
			ret = EINVAL;
			break;
		}
		/* each entry inside a region of the context that allows local writes (protection review, L4), as the
		 * engine checks its own */
		if (!rdmany_early_sges_ok(ctx, wr)) {
			ret = EINVAL;
			break;
		}
		if (srq->nearly == srq->init.attr.max_wr) {
			ret = ENOMEM;
			break;
		}
		e->wr_id = wr->wr_id;
		e->num_sge = wr->num_sge;
		memcpy(e->sge, wr->sg_list, (size_t)wr->num_sge * sizeof(e->sge[0]));
		srq->nearly++;
	}
	pthread_mutex_unlock(&ctx->lock);
	if (ret)
		*bad = wr;
	return ret;
}

/*
 * Whatever the application left on a context at its end: no helper thread may find it once the engine's objects go
 * (the engine's close destroys the queue pairs' twins: verbs_front.c, close_destroy_qps), nor a loopback queue pair's check
 * once the context goes. Each twin also leaves its link's count of queue pairs, as at its destroy
 * (rdmany_qp_uncount): another context may keep the link, and a later loss of it would otherwise be taken for these
 * queue pairs' (under the default policy, a stop). Before the engine's close and the trunk's put, while ctx->link is
 * the link's entry.
 */
static void rdmany_ctx_forget_left(struct rdmany_context *ctx)
{
	struct rdmany_qp *qp;
	struct rdmany_cq *cq;
	int keep_count = 0;

#ifdef RDMANY_TESTING
	/* RDMANY_TEST_END_KEEPS_COUNT=1: the twins left stay in their link's count (policy.c, context-end-uncounts) */
	keep_count = getenv("RDMANY_TEST_END_KEEPS_COUNT") && atoi(getenv("RDMANY_TEST_END_KEEPS_COUNT"));
#endif
	for (qp = ctx->qps; qp; qp = qp->next) {
		rdmany_ev_forget_qp(qp);
		rdmany_rs_forget(qp);
		rdmany_qpset_del(qp);
		if (!keep_count)
			rdmany_qp_uncount(ctx, qp);
	}
	for (cq = ctx->cqs; cq; cq = cq->next) {
		rdmany_ev_forget_cq(cq);
		rdmany_cq_event_close(&cq->ibv_cq);	/* off the table of live queues too */
	}
}

static void rdmany_free_context(struct ibv_context *ibctx)
{
	struct rdmany_context *ctx = to_rctx(ibctx);
	struct rdmany_ah *ah;

	/* off the table of contexts first: a helper's pass may be raising its events, and the engine's close below
	 * may wait for that helper */
	pthread_mutex_lock(&g_ctx_lock);
	for (struct rdmany_context **p = &g_contexts; *p; p = &(*p)->all_next)
		if (*p == ctx) {
			*p = ctx->all_next;
			break;
		}
	pthread_mutex_unlock(&g_ctx_lock);
	/* address handles the application left: the system's records go with the context; the engine's twins and the
	 * glue's own go here */
	while ((ah = ctx->ahs)) {
		ctx->ahs = ah->next;
		if (ah->eng)
			eng_ibv_destroy_ah(ah->eng);
		free(ah);
	}
	rdmany_ctx_forget_left(ctx);
	/* The engine's context first (it destroys the twins left). When it was the last one on its link, the link
	 * unmaps its lanes and releases them (through the provider's own context on the device, which is closed after
	 * it). */
	if (ctx->eng)
		eng_ibv_close_device(ctx->eng);
	if (ctx->routed || ctx->trunk) {	/* never a context the system file opened for itself */
		pthread_mutex_lock(&g_lock);
		if (ctx->routed)
			route_put();
		trunk_put(ctx->trunk);
		pthread_mutex_unlock(&g_lock);
	}
	rdmany_sys_context_fini(ctx->sys);
	verbs_uninit_context(&ctx->vctx);
	free(ctx);
}

static const struct verbs_context_ops rdmany_ctx_ops = {
	.alloc_pd = rdmany_alloc_pd,
	.cq_event = rdmany_cq_event,
	.create_ah = rdmany_create_ah,
	.create_cq = rdmany_create_cq,
	.create_qp = rdmany_create_qp,
	.create_srq = rdmany_create_srq,
	.create_qp_ex = rdmany_create_qp_ex,
	.dealloc_pd = rdmany_dealloc_pd,
	.dereg_mr = rdmany_dereg_mr,
	.destroy_ah = rdmany_destroy_ah,
	.destroy_cq = rdmany_destroy_cq,
	.destroy_qp = rdmany_destroy_qp,
	.destroy_srq = rdmany_destroy_srq,
	.free_context = rdmany_free_context,
	.modify_qp = rdmany_modify_qp,
	.modify_srq = rdmany_modify_srq,
	.poll_cq = rdmany_poll_cq,
	.post_recv = rdmany_post_recv,
	.post_srq_recv = rdmany_post_srq_recv,
	.post_send = rdmany_post_send,
	.query_device_ex = rdmany_query_device_ex,
	.query_port = rdmany_query_port,
	.query_qp = rdmany_query_qp,
	.query_srq = rdmany_query_srq,
	.reg_mr = rdmany_reg_mr,
	.req_notify_cq = rdmany_req_notify_cq,
};

static struct verbs_context *rdmany_alloc_context(struct ibv_device *ibdev, int cmd_fd, void *private_data)
{
	struct rdmany_context *ctx;
	int ret;

	ctx = verbs_init_and_alloc_context(ibdev, cmd_fd, ctx, vctx, RDMA_DRIVER_UNKNOWN);
	if (!ctx)
		return NULL;
	ret = rdmany_sys_context_init(&ctx->vctx, &ctx->sys, &ctx->port, &ctx->peer_end);
	if (ret) {
		verbs_uninit_context(&ctx->vctx);
		free(ctx);
		errno = ret;
		return NULL;
	}
	pthread_mutex_init(&ctx->lock, NULL);
	pthread_once(&g_once, route_config);
	verbs_set_ops(&ctx->vctx, &rdmany_ctx_ops);
	pthread_mutex_lock(&g_ctx_lock);
	ctx->all_next = g_contexts;
	g_contexts = ctx;
	pthread_mutex_unlock(&g_ctx_lock);
	return &ctx->vctx;
}

static struct verbs_device *rdmany_device_alloc(struct verbs_sysfs_dev *sysfs_dev)
{
	struct rdmany_device *dev = calloc(1, sizeof(*dev));

	return dev ? &dev->vdev : NULL;
}

static void rdmany_uninit_device(struct verbs_device *vdev)
{
	struct rdmany_device *dev = container_of(vdev, struct rdmany_device, vdev);

	free(dev->qpn_used);
	free(dev->qpn_genset);
	free(dev->qpn_gen);
	free(dev);
}

static const struct verbs_device_ops rdmany_dev_ops = {
	.name = "rdmany",
	.match_min_abi_version = RDMANY_SYS_ABI_MIN,
	.match_max_abi_version = RDMANY_SYS_ABI_MAX,
	.match_table = rdmany_sys_match_table,
	.alloc_device = rdmany_device_alloc,
	.uninit_device = rdmany_uninit_device,
	.alloc_context = rdmany_alloc_context,
};
PROVIDER_DRIVER(rdmany, rdmany_dev_ops);
