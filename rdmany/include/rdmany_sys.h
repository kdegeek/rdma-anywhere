/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * rdmany_sys.h - the seam of the provider `rdmany`: what its glue for rdma-core (provider.c, the same on
 * every system) asks of the system it runs on. One file per system implements it:
 *
 *   provider_linux.c    the kernel's RDMA core is there: every object is made through its commands on a
 *                        device that the module rdmany_tb registered, and the engine's link reaches the
 *                        rings through that device's descriptor
 *
 * A system with no kernel RDMA core makes the objects in the process (handles and keys from counters),
 * answers the queries from what its link layer reports, and must do itself what a kernel does for free:
 * check a queue pair's transitions, undo a dead process's objects, bound pinned memory.
 *
 * Nothing in this header depends on a system's headers beyond rdma-core's driver interface.
 */
#ifndef RDMANY_SYS_H
#define RDMANY_SYS_H

#include <stddef.h>
#include <stdint.h>

#include <infiniband/driver.h>

#include "rdmany_join.h"	/* the facts a join is decided on (standard C only) */

struct rdmany_backend_ops;

/* The provider's own limits on a queue pair (a system may promise less, never more). */
#define RDMANY_MAX_SGE		8	/* the engine's RDMANY_MAX_IOV */
#define RDMANY_MAX_WR		4096
#define RDMANY_MAX_INLINE	256	/* bytes a send may carry inline (copied at the post) */
#define RDMANY_MAX_MSG		16773120u	/* the engine's largest message (its RDMANY_MSG_MAX): a port never reports more */
#define RDMANY_QPN_INDEX_BITS	16u	/* a queue pair's number: generation << this | index (the engine's
					 * RDMANY_QPN_BITS_MAX, the module's RDMANY_TB_QPN_INDEX_BITS) */

/* ---- the device and the context -------------------------------------------------------- */

/* How the system's devices are matched, and the window of interface versions accepted (constants: they
 * initialise the provider's device operations). */
extern const struct verbs_match_ent rdmany_sys_match_table[];
#ifdef __linux__
#define RDMANY_SYS_ABI_MIN	2	/* RDMANY_TB_UVERBS_ABI_VERSION of the kernel module rdmany_tb */
#define RDMANY_SYS_ABI_MAX	2
#else
#define RDMANY_SYS_ABI_MIN	0
#define RDMANY_SYS_ABI_MAX	0
#endif

/* What the system keeps for one context (Linux: what the kernel said of the cable position). */
struct rdmany_sys_ctx;

/* The context exists in the library (verbs_init_and_alloc_context); make it exist in the system, and say
 * which end of the cable this host is and which the other host is, as the engine's link numbers them: two
 * different numbers from 1 to 254 (on a cable of its own: 1 and 2, the end whose link identifier is the lower
 * being 1); a queue pair toward an end numbered otherwise fails at ready-to-receive with a message. Nothing of the cable is
 * touched. 0, or an errno; on success *out is given back to rdmany_sys_context_fini. */
int rdmany_sys_context_init(struct verbs_context *vctx, struct rdmany_sys_ctx **out, unsigned int *port,
			    unsigned int *peer_port);
void rdmany_sys_context_fini(struct rdmany_sys_ctx *sys);

int rdmany_sys_query_device_ex(struct ibv_context *context, const struct ibv_query_device_ex_input *input,
			       struct ibv_device_attr_ex *attr, size_t attr_size);
/* 1 when the regions of this context get keys of the engine's random format (glue.h, RDMANY_VERBS_KEY_SHIFT), so that
 * they may be exposed to a peer: always on Linux (the module's every key); 0 where a seam's keys are of another
 * format (the device then reports no one-sided operation, and the engine never exposes a key below 2^RDMANY_VERBS_KEY_SHIFT
 * to a peer whatever is reported). */
int rdmany_sys_keys_random(struct ibv_context *context);
int rdmany_sys_query_port(struct ibv_context *context, uint8_t port, struct ibv_port_attr *attr);
/* 1 when the cable's far end is this host too (Linux: a software cable, RDMANY_TB_POS_SOFT), so that the GID table's
 * entry 0, the host's own and the same on every device of the host, names the far end as well as this device and
 * cannot tell this device's own address (rdmany_gid_is_own); 0 elsewhere (the Darwin seam: no software cable). A real
 * cable between two ports of one host is not told apart: a known limit. */
#ifdef __linux__
int rdmany_sys_far_end_is_here(struct ibv_context *context);
#else
static inline int rdmany_sys_far_end_is_here(struct ibv_context *context)
{
	(void)context;
	return 0;
}
#endif

/* ---- objects ---------------------------------------------------------------------------- */

/* Each makes the system's record of an object the glue has allocated, and fills the public structure's
 * handle and numbers; each returns 0 or an errno. A region's keys are the system's choice, in the engine's format
 * (rdmany/glue.h, RDMANY_VERBS_KEY_SHIFT: an index unique on the device, below 16,384, and random bits drawn anew at each
 * registration, never a counter; the engine's twin takes the same key). A key that is an index alone (a seam whose
 * keys do not follow this format, rdmany_sys_keys_random) works for local use only. A queue pair's number is the
 * glue's where the system does not choose it (rdmany_sys_chooses_qpn). */
int rdmany_sys_alloc_pd(struct ibv_context *context, struct ibv_pd *pd);
int rdmany_sys_dealloc_pd(struct ibv_pd *pd);
int rdmany_sys_reg_mr(struct ibv_pd *pd, void *addr, size_t length, uint64_t hca_va, int access,
		      struct verbs_mr *vmr);
int rdmany_sys_dereg_mr(struct verbs_mr *vmr);
/* `channel` (or NULL) is the completion channel the application wants the queue's events on: EOPNOTSUPP if
 * this system cannot raise events (Linux always can: the module's interface has the method). */
int rdmany_sys_create_cq(struct ibv_context *context, int cqe, struct ibv_comp_channel *channel, int comp_vector,
			 struct ibv_cq *cq);
int rdmany_sys_destroy_cq(struct ibv_cq *cq);
/* Put one event on the queue's completion channel: there is a reason to poll the queue. Called by the glue at
 * most once per ibv_req_notify_cq, under a lock of its own: from a link's helper thread, or, for a queue that
 * has no twin yet (its context has no engine), from the application's ibv_modify_qp or ibv_post_recv that made
 * the glue hold a flush completion for it. 0 or an errno. */
int rdmany_sys_cq_event(struct ibv_cq *cq);
/* 1 if rdmany_sys_destroy_cq itself waits until the application has acknowledged every event of the queue it
 * read, as rdma-core's ibv_cmd_destroy_cq does with the kernel's count (Linux); 0 if not: the glue then waits,
 * after rdmany_sys_destroy_cq has returned and before it frees the queue, until the library's count of
 * acknowledgements (comp_events_completed) reaches its own count of events read. A constant. */
int rdmany_sys_cq_waits_for_acks(void);
/* qpn: the glue's number for the queue pair, or 0 where the system chooses (rdmany_sys_chooses_qpn): it then fills
 * qp->qp_num with its own. */
int rdmany_sys_create_qp(struct ibv_pd *pd, struct ibv_qp *qp, struct ibv_qp_init_attr *attr, uint32_t qpn);
/* 1 if the system numbers the context's queue pairs itself, generation << RDMANY_QPN_INDEX_BITS | index, unique on
 * the device (Linux: always, the module's interface 2 does); 0 if
 * the glue does, per device in this process (the Darwin seam, until it numbers them). */
#ifdef __linux__
int rdmany_sys_chooses_qpn(struct ibv_context *context);
#else
static inline int rdmany_sys_chooses_qpn(struct ibv_context *context)
{
	(void)context;
	return 0;
}
#endif
/* the transition is checked here, as the kernel's core defines it, before the engine sees it */
int rdmany_sys_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask);
int rdmany_sys_query_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask, struct ibv_qp_init_attr *init);
int rdmany_sys_destroy_qp(struct ibv_qp *qp);
/* An address handle's record, for an address the glue has resolved: the system checks the port (1) and, with a GRH,
 * that the source GID's entry exists and is not empty (EINVAL), counts the handles against the device's max_ah
 * (ENOMEM), and fills the handle (Linux: the kernel's twin and its handle). Nothing of the cable is touched. */
int rdmany_sys_create_ah(struct ibv_pd *pd, struct ibv_ah *ah, struct ibv_ah_attr *attr);
int rdmany_sys_destroy_ah(struct ibv_ah *ah);
/* Shared receive queues: the system's record (handle; the limit, armed by modify, as query reports it). Basic queues
 * only; a resize is refused. The record's destruction is refused (EBUSY) while queue pairs are attached. */
int rdmany_sys_create_srq(struct ibv_pd *pd, struct ibv_srq *srq, struct ibv_srq_init_attr *attr);
int rdmany_sys_modify_srq(struct ibv_srq *srq, struct ibv_srq_attr *attr, int mask);
int rdmany_sys_query_srq(struct ibv_srq *srq, struct ibv_srq_attr *attr);
int rdmany_sys_destroy_srq(struct ibv_srq *srq);
/* Asynchronous events of a queue pair or a shared receive queue, on the context's asynchronous descriptor, where
 * ibv_get_async_event() returns them with the object's address (an enum ibv_event_type). Called by the glue under the
 * object's context's lock, never under the engine's; the system checks what it may say: a queue pair's events only
 * while its record says the error state (LAST_WQE_REACHED for one with a shared receive queue, and one affiliated
 * error, each once per entry into it), SRQ_LIMIT_REACHED only while the limit is armed (which disarms it). 0 or an
 * errno. rdmany_sys_obj_events: 1 if this system raises such events (Linux: always, the module's interface has the
 * method); the glue offers shared receive queues only then. */
int rdmany_sys_qp_event(struct ibv_qp *qp, int event);
int rdmany_sys_srq_event(struct ibv_srq *srq, int event);
int rdmany_sys_obj_events(struct ibv_context *context);

/* ---- the cable --------------------------------------------------------------------------- */

/* A cable position as this process holds it on this system: what owns the device's lanes for the process
 * whatever the number of contexts its application opens on the device (Linux: a context of the provider's
 * own on the device, and the descriptor the engine's link reaches the kernel through). */
struct rdmany_sys_cable;

/* Nothing of the cable is touched by the opening: the engine's link claims the lanes when it is opened.
 * NULL with errno. Closed after the engine's link on it. */
struct rdmany_sys_cable *rdmany_sys_cable_open(struct ibv_device *dev);
void rdmany_sys_cable_close(struct rdmany_sys_cable *cable);
/* The link's name for the engine's back end. It never holds a '+': the glue joins the names of several cables with
 * one for a joined link (rdmany_join.h), which the striped back end opens as one link over all their lanes. */
const char *rdmany_sys_cable_spec(const struct rdmany_sys_cable *cable);
/* What the system knows of the position, for a join (rdmany_join.h): every field of struct rdmany_join_pos but its
 * device name, which the glue fills. Whether a host is cabled there; the far end's vendor and model as it announces
 * them (0 and 0 if the system does not know them: the glue then compares nothing); the far end as the system
 * names it, for lines; the cable's key and name byte exactly as the engine's link computes them when it opens
 * (both ends must rank a joined link's cables alike, and the stripe compares the names); the two ends as
 * rdmany_sys_context_init numbers them (a joined link takes its first cable's). Called on a cable the glue has
 * opened and not yet armed: nothing of the cable is touched. */
void rdmany_sys_cable_facts(const struct rdmany_sys_cable *cable, struct rdmany_join_pos *facts);
/* From here on the cable's link may enable its paths and let a frame out (a queue pair on it has been
 * given its peer, or the device was named as a cable of a routing node). */
void rdmany_sys_cable_arm(struct rdmany_sys_cable *cable);
/* The engine's back end for a link on the cable itself: one ring pair, or (striped) the ring pairs of the lane
 * list as one link: the first required, the others optional (left out with a line when they cannot be had),
 * and, when the list is not set, as many as the host interface's link driver advises. The glue asks for the
 * striped one unless the list names one ring pair; a system whose cable has one ring pair returns its plain
 * back end, or the striped one, which then hands out the plain link. A joined link (several cables' names joined
 * by '+') asks with RDMANY_SYS_JOINED, on its first cable: the striped back end then, always, whatever the cable
 * offers (only the stripe takes such a name; with one ring pair per cable it makes one lane of each cable). */
#define RDMANY_SYS_JOINED	2
const struct rdmany_backend_ops *rdmany_sys_backend(const struct rdmany_sys_cable *cable, int striped);
/* The engine's routed back end, and the cables of this process's node in the order that numbers them
 * (told once, before the first routed device "c<cable>n<node>" is opened). */
const struct rdmany_backend_ops *rdmany_sys_route_backend(void);
/* 0, or an errno: the route is then not taken and the queue pair that asked for it fails. */
int rdmany_sys_route_cables(struct rdmany_sys_cable *const *cables, int n);

/* ---- datagram counts ------------------------------------------------------------------------ */

/* A device's datagram counts, as the glue reports them (the engine's design notes, section 24): absolute, never decreasing,
 * in this order. */
enum {
	RDMANY_UD_TX,                   /* handed to the link, or delivered inside the process */
	RDMANY_UD_TX_DROP,              /* not sent: longer than the MTU, toward a peer gone or never there */
	RDMANY_UD_RX,                   /* delivered into a posted receive */
	RDMANY_UD_RX_DROP_NO_RECV,      /* no receive posted */
	RDMANY_UD_RX_DROP_QKEY,         /* another QKey */
	RDMANY_UD_RX_DROP_NO_QP,        /* a queue pair number the process does not have */
	RDMANY_UD_RX_DROP_OTHER,        /* a queue pair not ready to receive, a receive too short */
	RDMANY_UD_NCOUNTS
};
/* The counts of the device the cable is a position of, for the system to show (Linux: the module's hw_counters and
 * qkey_viol_cntr). Called from a link's helper thread, at most every 100 ms and only when they changed, and at the
 * cable's last use. 0, or an errno: EOPNOTSUPP (or EINVAL) where the system has no place for them, after which the
 * glue does not ask again. */
int rdmany_sys_ud_counts(struct rdmany_sys_cable *cable, const uint64_t count[RDMANY_UD_NCOUNTS]);

/* ---- the end of a process whose link is lost ------------------------------------------------ */

/* Under the default policy (RDMANY_ON_LINK_LOSS=abort) a process that has queue pairs on a lost link, or a queue
 * pair that failed for its peer's sake (provider.c, rdmany_qp_failed), is stopped by the glue, after its message.
 * How a process is stopped is the system's: on Linux abort() (the
 * signal a supervisor and a core dump expect); a system on which abort() has side effects of its own (macOS
 * writes a crash report for each) ends the process at once with RDMANY_EXIT_LINK_LOST and no cleanup
 * (_exit: no handler of the application runs, as with abort). Called from whatever thread learnt of the
 * loss, the application's or a link's helper thread, possibly with locks of the glue and of the engine
 * held: it takes none, waits for nothing, and does not return. */
#define RDMANY_EXIT_LINK_LOST	74	/* sysexits' "input/output error": the status where a system exits */
void rdmany_sys_stop_process(void) __attribute__((noreturn));

/* ---- what the glue offers a system file ---------------------------------------------------- */

/* The system's part of one of this provider's contexts; NULL if the context is not this provider's. */
struct rdmany_sys_ctx *rdmany_context_sys(struct ibv_context *context);

/*
 * Completion events where the channel is not a kernel object (a descriptor the system file writes records to,
 * read by the library's ibv_get_cq_event() or by a reader of the system's own). A kernel takes a queue's unread
 * events off its channel when the queue is destroyed; nobody does it here, and a reader that follows the pointer
 * of a record naming a destroyed queue reads freed memory. For each queue made with a channel the glue counts the
 * events written (rdmany_sys_cq_event returned 0) and the events read; the library counts the acknowledgements.
 * The glue keeps the queues made with a channel, from their making to their destruction, in a table these two
 * calls look in by the pointer's value alone (never following it). Both take one lock of the glue's under which
 * nothing else is taken: a system file may call them under any lock of its own.
 *
 * rdmany_cq_event_read: the system's reader has taken off a channel a record naming `cq` (the pointer that
 * rdmany_sys_cq_event was given) and asks before it follows the pointer. 1: the queue is alive; the event is
 * counted as read, so the queue is not freed until the application has acknowledged it (the glue's destroy waits
 * for that: a system file that uses these calls answers 0 in rdmany_sys_cq_waits_for_acks, its own destroy
 * having no count of its own to wait for): the reader may hand the event out, and the library's ibv_get_cq_event()
 * may call the provider's cq_event entry for it, which then does not count it a second time. 0: the queue was
 * destroyed; the record is dropped and the pointer never followed. The question and the count are one step under
 * the lock that rdmany_cq_event_close takes too: there is no moment at which the queue could be freed between an
 * answer of 1 and the application's acknowledgement.
 *
 * rdmany_cq_event_close: rdmany_sys_destroy_cq calls it once the destroy is sure to succeed; from then on
 * rdmany_cq_event_read answers 0 for the queue, and its count of events read is final. It returns the number of
 * the queue's events written and not read: the records naming it still on its channel. The system file drops
 * them before rdmany_sys_destroy_cq returns, so that no record names the queue's address once the glue frees it
 * (the next queue made may be given the same address, and a stale record would then pass for one of its events).
 * For that number to be exact no record may be in a reader's hands, taken and not yet asked about, when the queue
 * is closed: the system file holds one lock of its own across taking one record off the channel and calling
 * rdmany_cq_event_read (never across a wait for a record), and across rdmany_cq_event_close and the drop. A
 * system file that does not call it (Linux: the kernel does all this) leaves it to the glue, which calls it
 * after rdmany_sys_destroy_cq has returned whatever the system did (a second call returns 0).
 */
int rdmany_cq_event_read(struct ibv_cq *cq);
unsigned int rdmany_cq_event_close(struct ibv_cq *cq);

#endif
