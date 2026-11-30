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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <infiniband/driver.h>

#include "rdmany/glue.h"
#include "rdmany_join.h"
#include "rdmany_links.h"
#include "rdmany_sys.h"

#define RDMANY_VERSION "0.1.0"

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

#define RDMANY_MAX_CABLES	4	/* the route layer's limit (RDMANY_ROUTE_MAX_CABLES) */
/* Routed peers this process reaches: (one of the node's cables, a far node) pairs, an engine device each (a fabric of
 * 24 nodes over two cables needs 46). The engine holds that many devices and more (RDMANY_VERBS_MAX_DEVS, 512). */
#define RDMANY_MAX_FAR		256
/* The engine's links: one per cable position or join the process holds (32 is far more than a host has) and one
 * per routed peer. A device whose link finds no entry is refused with a line: a loss on it would go untold. */
#define RDMANY_MAX_LINKS	(32 + RDMANY_MAX_FAR)

struct rdmany_device {
	struct verbs_device vdev;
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
	int ncables;				/* 1; a join's cables */
	struct rdmany_sys_cable *cable[RDMANY_JOIN_MAX];	/* what owns the lanes for this process, on this system,
								 * in the link's order */
	unsigned int peer_end;			/* a join's far end, as its first cable numbers the ends */
	char spec[RDMANY_LINK_SPEC_MAX];	/* the engine's name of the link: the cable's, or theirs joined by '+' */
	struct ibv_device *eng_dev;	/* the engine's device on the cable itself (no routing) */
	struct rdmany_link *link;
	int refs;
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

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_trunk *g_trunks;
static uint32_t g_next_qpn;
static int g_rc_off;			/* RDMANY_RC=off: reliable connected queue pairs are refused */
static int g_no_helper;			/* RDMANY_TB_HELPER_US=0: no helper thread, so no completion events */
static int g_test_glue_wait;		/* RDMANY_TEST_GLUE_EVENT_COUNT=1: the glue waits for a queue's
					 * acknowledgements at its destruction even where the system does */
/* The lock of the work done for an application that is not calling (see that section); engine transitions
 * of a queue pair take it too. */
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;

static void rdmany_link_pass(const char *spec);
struct rdmany_cq;
struct rdmany_qp;
static void rdmany_ev_forget_cq(struct rdmany_cq *cq);
static void rdmany_ev_forget_qp(struct rdmany_qp *qp);
static int rdmany_req_notify_cq(struct ibv_cq *ibcq, int solicited_only);
static void rdmany_evc_live(struct rdmany_cq *cq);
static void rdmany_evc_wait(struct rdmany_cq *cq);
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
};

struct rdmany_pd {
	struct ibv_pd ibv_pd;
	struct ibv_pd *eng;
	struct rdmany_pd *next;
};

struct rdmany_mr {
	struct verbs_mr vmr;
	struct ibv_mr *eng;		/* carries the kernel's key */
	struct rdmany_mr *next;
	int access;
};

struct rdmany_cq {
	struct ibv_cq ibv_cq;
	struct ibv_cq *eng;
	int cqe;
	struct rdmany_cq *next;
	struct rdmany_cq *ev_next;	/* g_armed */
	int armed;			/* someone asked to be told (ibv_req_notify_cq) and was not yet. g_ev_lock */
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

struct rdmany_qp {
	struct ibv_qp ibv_qp;
	struct ibv_qp *eng;		/* made when the queue pair is given its peer; carries the kernel's number */
	struct rdmany_qp *next;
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
	int qps = 0;

	/* the link of that name exactly, or a lane of it ("<name>@<tag>"): never a link whose name merely begins
	 * the reported one (rdmany_link_names) */
	if (!rdmany_links_find(g_links, G_NLINKS, spec, &qps, label, sizeof(label)) || qps <= 0 || g_on_loss_error)
		return;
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
	fprintf(stderr, "rdmany: queue pair %u, toward queue pair %u: %s%s.\n"
		"rdmany: the queue pair has failed and its requests with it, so the process stops here "
		"(RDMANY_ON_LINK_LOSS=abort, the default).\n"
		"rdmany: with RDMANY_ON_LINK_LOSS=error the queue pair goes to the error state, its requests "
		"complete with errors, and the process goes on.\n",
		qp_num, peer_qpn, why, wait);
	rdmany_sys_stop_process();	/* does not return */
}

/* ---- cables, and the node's far peers (g_lock held) ---------------------------------- */

static unsigned int env_uint(const char *name, unsigned int dflt)
{
	const char *v = getenv(name);

	return v && *v ? (unsigned int)strtoul(v, NULL, 0) : dflt;
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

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
	if (v && strcmp(v, "error") && strcmp(v, "abort"))
		fprintf(stderr, "rdmany: RDMANY_ON_LINK_LOSS=%s is neither 'abort' nor 'error': 'abort' is used\n", v);
	rdmany_link_lost_hook = rdmany_link_lost;
	rdmany_qp_failed_hook = rdmany_qp_failed;
	rdmany_link_pass_hook = rdmany_link_pass;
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
	/* a trial's setting: the common glue's count of events read is checked against the library's
	 * acknowledgements at every destruction, on a system whose own call waits already (rdmany_evc_wait) */
	g_test_glue_wait = (v = getenv("RDMANY_TEST_GLUE_EVENT_COUNT")) && !strcmp(v, "1");
	/* numbers that differ from one process to the next, as the engine's own do: a peer that still holds
	 * state of an earlier process of this host must not take a new queue pair for an old one */
	g_next_qpn = (((uint32_t)getpid() * 2654435761u) & 0x3FFF00u) | 0x11u;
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

static void trunk_put(struct rdmany_trunk *t)
{
	struct rdmany_trunk **p;

	if (!t || --t->refs)
		return;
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
 *   - one link toward one peer carries at most RDMANY_MAX_QP_PER_PEER queue pairs of the process, whatever the
 *     device each was made on.
 * The devices not named keep links of their own. With routing (RDMANY_NODE) a join is refused: the route layer
 * cannot run over the stripe. */
static struct rdmany_join g_join;	/* the decision: n == 0, separate links */
static int g_join_decided;

/* The trunk of a join: the devices of names[] found, their cables opened (nothing of a cable is touched by that),
 * the system's facts checked and the cables ranked. On success *j holds the join and line[cap] the line that says
 * so; NULL if refused, with the line that says why. Not on the list of trunks. */
static struct rdmany_trunk *join_open(char names[][RDMANY_JOIN_NAME_MAX], int n, struct rdmany_join *j, char *line,
				      size_t cap)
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
	rdmany_join_order(pos, n, order);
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
			       sizeof(line)) == RDMANY_JOIN_TRY && (t = join_open(names, n, &g_join, line, sizeof(line)))) {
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
	struct rdmany_join j;
	struct rdmany_trunk *t;

	for (t = g_trunks; t; t = t->next)
		if (t->ncables > 1) {
			t->refs++;
			return t;
		}
	for (int i = 0; i < g_join.n; i++)
		snprintf(names[i], sizeof(names[i]), "%s", g_join.member[i]);
	t = join_open(names, g_join.n, &j, line, sizeof(line));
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

static struct rdmany_trunk *trunk_get(struct ibv_device *dev)
{
	const char *name = ibv_get_device_name(dev);
	struct rdmany_trunk *t;

	if (rdmany_join_find(&g_join, name) >= 0 && (t = join_trunk_get()))
		return t;
	for (t = g_trunks; t; t = t->next)
		if (t->ncables == 1 && !strcmp(t->name, name)) {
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
	t->ncables = 1;
	snprintf(t->name, sizeof(t->name), "%s", name);
	snprintf(t->spec, sizeof(t->spec), "%s", rdmany_sys_cable_spec(t->cable[0]));
	t->refs = 1;
	t->next = g_trunks;
	g_trunks = t;
	return t;
}

/* The engine's device on the cable itself: several ring pairs as one link (its stripe) unless the lane list
 * (RDMANY_LANES) names one. The stripe then opens what the cable allows: the first ring pair is required,
 * the others are left out with a line when they cannot be had, an older peer gets everything on the first, and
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
	if (!pd->eng || !eattr.send_cq || !eattr.recv_cq)
		return ENOMEM;
	eng = rdmany_verbs_create_qp_num(pd->eng, &eattr, qp->ibv_qp.qp_num);
	if (!eng)
		return errno ? errno : ENOMEM;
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
		ret = eng->context->ops.post_recv(eng, &wr, &bad);
		/* The engine checks a receive's scatter list against its regions even in the error state, where it
		 * would only be flushed; the glue did not when it took it. Such a receive is dropped there rather
		 * than failing the twin (in rdmany_twins, another queue pair's transition). */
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
	if (ctx->link)
		__atomic_add_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&qp->eng, eng, __ATOMIC_RELEASE);	/* a post may be looking */
	return 0;
}

/* Twins for everything the context holds, and for the queue pairs whose receives the glue flushes: from now on
 * their queues are polled in the engine. ctx->lock held. 0 or an errno. */
static int rdmany_twins(struct rdmany_context *ctx)
{
	struct rdmany_pd *pd;
	struct rdmany_cq *cq;
	struct rdmany_mr *mr;
	struct rdmany_qp *qp;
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

			mr->eng = rdmany_verbs_reg_mr_key(container_of(m->pd, struct rdmany_pd, ibv_pd)->eng, m->addr,
						  m->length, mr->access, m->lkey);
			if (!mr->eng)
				return errno ? errno : ENOMEM;
		}
	/* A poll of their receive queue goes to the queue's twin from the moment that is published, above:
	 * what the glue still holds goes to theirs, under this lock, which the glue's poll takes too. */
	for (qp = ctx->qps; qp; qp = qp->next)
		if (qp->flushing && (ret = rdmany_twin_qp(ctx, qp, 1)))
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
	join_decide(ibv_get_device_name(dev));
	if (g_route.me) {
		ret = route_get(dev);
		if (!ret) {
			ctx->routed = 1;
			eng_dev = route_device(ibv_get_device_name(dev), peer, &ctx->link);
		}
	} else {
		ctx->trunk = trunk_get(dev);
		eng_dev = ctx->trunk ? trunk_device(ctx->trunk) : NULL;
		if (eng_dev) {
			ctx->link = ctx->trunk->link;
			for (int i = 0; i < ctx->trunk->ncables; i++)
				rdmany_sys_cable_arm(ctx->trunk->cable[i]);
			/* the engine's link numbers the ends as its first cable does, whichever device this is */
			if (ctx->trunk->ncables > 1)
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
		if (g[10] == 0xff && g[11] == 0xff && g[12] == 10 && g[13] == 82)
			return g[15];
		if (g[0] == 0xfe && g[1] == 0x80 && g[9] == 0x52 && g[10] == 0x44)
			return g[15];
	}
	return ah->dlid ? ah->dlid - 1 : -1;
}

static int rdmany_query_device_ex(struct ibv_context *context, const struct ibv_query_device_ex_input *input,
				  struct ibv_device_attr_ex *attr, size_t attr_size)
{
	int ret = rdmany_sys_query_device_ex(context, input, attr, attr_size);

	if (ret)
		return ret;
	snprintf(attr->orig_attr.fw_ver, sizeof(attr->orig_attr.fw_ver), "%s", RDMANY_VERSION);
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

static struct ibv_mr *rdmany_reg_mr(struct ibv_pd *ibpd, void *addr, size_t length, uint64_t hca_va, int access)
{
	struct rdmany_pd *pd = container_of(ibpd, struct rdmany_pd, ibv_pd);
	struct rdmany_context *ctx = to_rctx(ibpd->context);
	struct rdmany_mr *mr;
	int ret;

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
	/* the library sets these after this returns; the twin may be made before */
	mr->vmr.ibv_mr.context = ibpd->context;
	mr->vmr.ibv_mr.addr = addr;
	mr->vmr.ibv_mr.length = length;
	mr->vmr.ibv_mr.pd = ibpd;
	pthread_mutex_lock(&ctx->lock);
	if (ctx->eng && pd->eng && !(mr->eng = rdmany_verbs_reg_mr_key(pd->eng, addr, length, access, mr->vmr.ibv_mr.lkey))) {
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

static int rdmany_dereg_mr(struct verbs_mr *vmr)
{
	struct rdmany_mr *mr = container_of(vmr, struct rdmany_mr, vmr), **p;
	struct rdmany_context *ctx = to_rctx(vmr->ibv_mr.context);
	int ret;

	if (mr->eng && (ret = eng_ibv_dereg_mr(mr->eng)))
		return ret;
	mr->eng = NULL;
	ret = rdmany_sys_dereg_mr(vmr);
	if (ret)
		return ret;
	pthread_mutex_lock(&ctx->lock);
	for (p = &ctx->mrs; *p; p = &(*p)->next)
		if (*p == mr) {
			*p = mr->next;
			break;
		}
	pthread_mutex_unlock(&ctx->lock);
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
				"system's side cannot raise completion events (an older kernel module?); a queue "
				"made without a channel, and polled, works\n", ibv_get_device_name(context->device));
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

static void rdmany_link_pass(const char *spec)
{
	struct rdmany_qp **pq, *qp;
	struct rdmany_cq **pc, *cq;

	(void)spec;	/* the lists are short: every link's helper serves all of them */
	if (!__atomic_load_n(&g_ev_work, __ATOMIC_RELAXED))
		return;
	pthread_mutex_lock(&g_ev_lock);
	for (pq = &g_unsettled; (qp = *pq);) {
		if (!rdmany_verbs_qp_settle(qp->eng)) {
			pq = &qp->ev_next;
			continue;
		}
		*pq = qp->ev_next;
		qp->unsettled = 0;
		__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
	}
	for (pc = &g_armed; (cq = *pc);) {
		struct ibv_cq *eng = __atomic_load_n(&cq->eng, __ATOMIC_ACQUIRE);

		/* a queue with no twin has only the glue's flush completions to give */
		if (eng ? rdmany_verbs_cq_pending(eng) < 1 : !__atomic_load_n(&cq->glue_wc, __ATOMIC_RELAXED)) {
			pc = &cq->ev_next;
			continue;
		}
		*pc = cq->ev_next;
		cq->armed = 0;
		__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
		rdmany_raise(cq);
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
			cq->armed = 0;
			__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			rdmany_raise(cq);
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
			cq->armed = 0;
			__atomic_sub_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
			break;
		}
	pthread_mutex_unlock(&g_ev_lock);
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

/* A completion that is not a success was polled: its queue pair may have been failed by the engine. */
static void rdmany_failed_wc(struct rdmany_context *ctx, const struct ibv_wc *wc)
{
	struct rdmany_qp *qp;

	pthread_mutex_lock(&ctx->lock);
	for (qp = ctx->qps; qp; qp = qp->next)
		if (qp->ibv_qp.qp_num == wc->qp_num)
			rdmany_mirror_error(qp);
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
	for (i = 0; i < n; i++)
		if (__builtin_expect(wc[i].status != IBV_WC_SUCCESS, 0))
			rdmany_failed_wc(to_rctx(ibcq->context), &wc[i]);
	return n;
}

static int rdmany_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr, struct ibv_send_wr **bad)
{
	struct ibv_qp *eng = __atomic_load_n(&container_of(ibqp, struct rdmany_qp, ibv_qp)->eng, __ATOMIC_ACQUIRE);

	if (__builtin_expect(!eng, 0)) {	/* not ready-to-send: it was never given a peer */
		*bad = wr;
		return EINVAL;
	}
	return eng->context->ops.post_send(eng, wr, bad);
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
	if (qp->ibv_qp.state == IBV_QPS_RESET && !qp->flushing) {	/* verbs: from INIT on, not before */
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
		} else if (wr->num_sge < 0 || wr->num_sge > RDMANY_MAX_SGE) {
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

	if (__builtin_expect(!eng, 0))
		return rdmany_early_recv(qp, wr, bad);
	return eng->context->ops.post_recv(eng, wr, bad);
}

/* Arm: the next time a completion waits in the queue, one event goes to its channel. "Solicited only" is
 * taken as any completion (a superset: a consumer polls after every event). */
static int rdmany_req_notify_cq(struct ibv_cq *ibcq, int solicited_only)
{
	struct rdmany_cq *cq = container_of(ibcq, struct rdmany_cq, ibv_cq);

	if (!ibcq->channel)
		return 0;	/* nobody to tell */
	pthread_mutex_lock(&g_ev_lock);
	if (!cq->armed) {
		cq->armed = 1;
		cq->ev_next = g_armed;
		g_armed = cq;
		__atomic_add_fetch(&g_ev_work, 1, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&g_ev_lock);
	return 0;
}

static int rdmany_destroy_qp(struct ibv_qp *ibqp);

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
	if ((attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC) || attr->srq ||
	    (attr->qp_type == IBV_QPT_RC && g_rc_off)) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	if (!attr->send_cq || !attr->recv_cq || attr->cap.max_inline_data > RDMANY_MAX_INLINE ||
	    attr->cap.max_recv_wr > RDMANY_MAX_WR ||
	    attr->cap.max_send_wr > RDMANY_MAX_WR || attr->cap.max_send_sge > RDMANY_MAX_SGE ||
	    attr->cap.max_recv_sge > RDMANY_MAX_SGE) {
		errno = EINVAL;
		return NULL;
	}
	qp = calloc(1, sizeof(*qp));
	if (!qp)
		return NULL;
	qp->init = *attr;
	/* The number is the provider's choice: it is what the peer is told and what travels on the wire. The
	 * system records it; the engine's twin, made when the queue pair is given its peer, takes it. */
	pthread_mutex_lock(&g_lock);
	qpn = g_next_qpn++ & 0xFFFFFF;
	if (!qpn)
		qpn = g_next_qpn++ & 0xFFFFFF;
	pthread_mutex_unlock(&g_lock);
	ret = rdmany_sys_create_qp(ibpd, &qp->ibv_qp, attr, qpn);
	if (ret) {
		free(qp);
		errno = ret;
		return NULL;
	}
	/* what the engine gives: the sizes asked for, and inline data up to the provider's limit */
	attr->cap = qp->init.cap;
	attr->cap.max_inline_data = RDMANY_MAX_INLINE;
	qp->ibv_qp.context = ibpd->context;	/* the library sets these too, after this returns */
	qp->ibv_qp.pd = ibpd;
	qp->ibv_qp.qp_num = qpn;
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
	if (to == IBV_QPS_RTR) {
		/* Here the queue pair learns its peer, and with it, the first time, the context. */
		node = g_route.me ? rdmany_dest_node(&attr->ah_attr) : (int)ctx->peer_end;
		if (node < 1 || node > 254 || (unsigned int)node == g_route.me) {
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
			/* The engine is told its peer in the one form it reads: that port or node, plus one.
			 * It binds the queue pair without waiting for the peer (an application's two ends
			 * reach this point one after the other): the channel comes up when the peer's first
			 * frame is heard, and sends and receives posted before that wait in the engine. */
			eattr.ah_attr.is_global = 0;
			eattr.ah_attr.dlid = (uint16_t)(ctx->peer + 1);
			/* g_ev_lock: a helper thread may be at work on this queue pair or on its queues, and
			 * a transition must not run beside it */
			pthread_mutex_lock(&g_ev_lock);
			ret = eng_ibv_modify_qp(qp->eng, &eattr, mask);
			if (ret) {
				/* The system's record already says ready-to-receive, and verbs has no way back
				 * from there but the error state: put it there, so that whoever asks reads the
				 * truth, and say why when the reason is ours. */
				struct ibv_qp_attr err = { .qp_state = IBV_QPS_ERR };

				if (ret == ENOSPC)
					fprintf(stderr, "rdmany: %s: queue pair %u: this process already has %u queue "
						"pairs connected to that peer, the most one link carries; this one is "
						"not connected\n", ibv_get_device_name(ibqp->context->device),
						ibqp->qp_num, RDMANY_MAX_QP_PER_PEER);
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
	pthread_mutex_unlock(&ctx->lock);
	return ret;
}

static int rdmany_query_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask, struct ibv_qp_init_attr *init)
{
	struct rdmany_context *ctx = to_rctx(qp->context);

	/* asked before any failed completion was polled: the engine's verdict first */
	pthread_mutex_lock(&ctx->lock);
	rdmany_mirror_error(container_of(qp, struct rdmany_qp, ibv_qp));
	pthread_mutex_unlock(&ctx->lock);
	return rdmany_sys_query_qp(qp, attr, mask, init);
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
	if (qp->eng) {
		/* from here on a loss of its link is no longer this queue pair's */
		if (ctx->link)
			__atomic_sub_fetch(&ctx->link->qps, 1, __ATOMIC_RELAXED);
		eng_ibv_destroy_qp(qp->eng);
	}
	free(qp->early);
	free(qp);
	return 0;
}

static void rdmany_free_context(struct ibv_context *ibctx)
{
	struct rdmany_context *ctx = to_rctx(ibctx);
	struct rdmany_qp *qp;
	struct rdmany_cq *cq;

	/* whatever the application left: no helper thread may find it once the engine's objects go */
	for (qp = ctx->qps; qp; qp = qp->next)
		rdmany_ev_forget_qp(qp);
	for (cq = ctx->cqs; cq; cq = cq->next) {
		rdmany_ev_forget_cq(cq);
		rdmany_cq_event_close(&cq->ibv_cq);	/* off the table of live queues too */
	}
	/* The engine's context first. When it was the last one on its link, the link unmaps its lanes and
	 * releases them (through the provider's own context on the device, which is closed after it). */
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
	.create_cq = rdmany_create_cq,
	.create_qp = rdmany_create_qp,
	.dealloc_pd = rdmany_dealloc_pd,
	.dereg_mr = rdmany_dereg_mr,
	.destroy_cq = rdmany_destroy_cq,
	.destroy_qp = rdmany_destroy_qp,
	.free_context = rdmany_free_context,
	.modify_qp = rdmany_modify_qp,
	.poll_cq = rdmany_poll_cq,
	.post_recv = rdmany_post_recv,
	.post_send = rdmany_post_send,
	.query_device_ex = rdmany_query_device_ex,
	.query_port = rdmany_query_port,
	.query_qp = rdmany_query_qp,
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
	return &ctx->vctx;
}

static struct verbs_device *rdmany_device_alloc(struct verbs_sysfs_dev *sysfs_dev)
{
	struct rdmany_device *dev = calloc(1, sizeof(*dev));

	return dev ? &dev->vdev : NULL;
}

static void rdmany_uninit_device(struct verbs_device *vdev)
{
	free(container_of(vdev, struct rdmany_device, vdev));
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
