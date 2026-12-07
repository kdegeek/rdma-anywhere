/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * glue.h - what the engine (the library's verbs layer over its back ends and link drivers) offers a glue
 * that has a device list of its own and its numbers from elsewhere: the provider under rdma-core, on any
 * system. Nothing here depends on a system's headers.
 *
 * Such a glue links the engine in with its `ibv_*` entry points under other names, adds an engine device per
 * link it wants opened, and makes the engine's objects with the numbers its application already holds.
 */
#ifndef RDMANY_GLUE_H
#define RDMANY_GLUE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The release of rdma-anywhere this engine and its glues belong to: what query_device reports as fw_ver, through the
 * engine's own verbs front (verbs_front.c) and through the provider (provider.c, RDMANY_VERSION). */
#define RDMANY_RELEASE_VERSION "0.2.0"

/* The names of the engine's own verbs front's devices: RDMANY_DEV_NAME_FMT with the device's index (verbs_front.c,
 * devices_init). A device is the front's when its name starts with the RDMANY_DEV_NAME_PREFIX_LEN characters before the
 * index (the connection manager's seam over the front, rdmany/cm/rcm_sys_engine.c). One definition, so that a
 * change of the name reaches both. */
#define RDMANY_DEV_NAME_FMT        "rdmany%d"
#define RDMANY_DEV_NAME_PREFIX_LEN (sizeof(RDMANY_DEV_NAME_FMT) - sizeof("%d"))

/* The second byte of the engine's own address block, ::ffff:10.<RDMANY_GID_V4_B>.<fabric>.<port>: the GID at index 1
 * of the engine's devices (verbs_front.c, make_gid), and the form in which the engine and the provider read a destination
 * as a node (verbs_front.c, peer_port_of; provider.c, rdmany_dest_node). Every use and mention goes through this name. */
#define RDMANY_GID_V4_B 82

struct ibv_device;
struct ibv_pd;
struct ibv_mr;
struct ibv_qp;
struct ibv_sge;
struct ibv_srq;
struct ibv_qp_init_attr;
struct rdmany_backend_ops;

/* The format of a region's key (verbs_front.c, "keys"): index << RDMANY_VERBS_KEY_SHIFT | tag, the index from 1 to 16,383, the
 * tag RDMANY_VERBS_KEY_SHIFT random bits drawn anew at each registration. A key below 1 << RDMANY_VERBS_KEY_SHIFT is an index
 * alone (a system's own keys, where they do not follow this format): it works locally, and its region is never
 * reachable by a peer. A system that gives the keys (Linux: the module rdmany_tb, RDMANY_TB_KEY_SHIFT) uses the same
 * format. */
#define RDMANY_VERBS_KEY_SHIFT    18
#define RDMANY_VERBS_KEY_TAG_MASK ((1u << RDMANY_VERBS_KEY_SHIFT) - 1)

/* An engine device over one link of a back end; NULL: no room. Opening it opens the link.
 * rdmany_verbs_device_del gives it back once every context on it is closed. */
struct ibv_device *rdmany_verbs_device_add(const struct rdmany_backend_ops *ops, const char *spec, const char *name);
void rdmany_verbs_device_del(struct ibv_device *dev);
/* A region made with the key the application already carries, a queue pair with the number its peer was
 * told. NULL with errno: EINVAL for 0, ENOMEM when the key's index is beyond the engine's table or taken. */
struct ibv_mr *rdmany_verbs_reg_mr_key(struct ibv_pd *pd, void *addr, size_t length, int access, uint32_t key);
/* The same for a region whose first byte a peer names by `iova` (ibv_reg_mr_iova2: the application's hca_va). */
struct ibv_mr *rdmany_verbs_reg_mr_key_iova(struct ibv_pd *pd, void *addr, size_t length, uint64_t iova, int access, uint32_t key);
struct ibv_qp *rdmany_verbs_create_qp_num(struct ibv_pd *pd, struct ibv_qp_init_attr *attr, uint32_t qpn);
/* A receive the glue kept while its memory was deregistered (a queue pair with no twin yet): posted dead, with the
 * capacity of its entries, which are never written; it completes IBV_WC_LOC_PROT_ERR when its message comes, as a
 * receive deregistered after its post does. 0 or an errno, as ibv_post_recv. */
int rdmany_verbs_post_recv_dead(struct ibv_qp *qp, uint64_t wr_id, const struct ibv_sge *sg, int num);
/* The same for a shared receive queue's receive the glue kept while its memory was deregistered (a queue with no twin
 * yet): queued dead; whichever queue pair takes it completes it IBV_WC_LOC_PROT_ERR. 0 or an errno, as
 * ibv_post_srq_recv. */
int rdmany_verbs_post_srq_recv_dead(struct ibv_srq *srq, uint64_t wr_id, const struct ibv_sge *sg, int num);
/* What this engine offers of one-sided operations over its cable back ends, as a device reports it (all 0 with
 * RDMANY_RMA=0; atomic_cap IBV_ATOMIC_NONE with RDMANY_ATOMIC=0 too): a glue reports these whatever its system
 * says, so that one engine reports the same everywhere. */
struct rdmany_verbs_rma_caps {
	int max_qp_rd_atom, max_qp_init_rd_atom, max_sge_rd;
	int atomic_cap;         /* enum ibv_atomic_cap: IBV_ATOMIC_GLOB, or IBV_ATOMIC_NONE */
};
void rdmany_verbs_query_rma(struct rdmany_verbs_rma_caps *caps);
/* A count that changes whenever this engine has moved a queue pair to the error state (a failure it found by itself:
 * a refusal by the peer or of the peer, a lost peer, a length error; or the application's own transition). A glue
 * that keeps its own copy of each queue pair's state looks at its queue pairs when the count differs from the one it
 * saw last; any queue pair failed before the count changed reads as failed then. One load. */
unsigned rdmany_verbs_qp_error_gen(void);
/* Why an engine queue pair is in the error state, set at its first entry into it and kept until it is moved back to
 * RESET: 0 not in the error state, or put there by its application (its own transition, a receive it deregistered);
 * 1 its peer closed in order (destroyed its queue pair, or its process ended); 2 any other cause the engine failed it
 * for (its link lost: given up by stage R2 or the peer taken for lost; its own messages' retries spent; a peer never
 * heard, killed or restarted; a request refused). The answer a glue gives for rdmanydv_qp_failure. One load. */
int rdmany_verbs_qp_fail_cause(struct ibv_qp *qp);
/* How long the engine's binding of a queue pair to its peer waits for the peer when RDMANY_CONNECT_TIMEOUT_MS
 * does not say (30000). 0: it returns at once, the channel comes up when the peer is heard, and sends and
 * receives posted before that wait. Set before the first engine device is opened. */
extern unsigned int rdmany_connect_timeout_default_ms;
/* How long a queue pair's sends may wait for a peer that was never heard, when RDMANY_PEER_WAIT_MS does not
 * say. 0: for ever (the library's habit). After it the queue pair fails, with a message that names the peer:
 * its waiting sends complete with "retry exceeded" (reliable) or a flush error. A peer that is there and has
 * no receive posted is not this case: the send waits, as long as it takes. The same bound ends the quiet rule's
 * keep (rdmany_quiet_close_default): the receives of a queue pair whose peer closed in order, still waited on (the
 * queue pair polled with receives posted) that long after the close was taken, are flushed, with a message, and
 * a glue's policy is told (rdmany_qp_failed_hook). */
extern unsigned int rdmany_peer_wait_default_ms;
/* A link to a peer is lost: the link was given up (frames lost or damaged, a sender without room for too long,
 * an error of the link itself), or the peer ended without a word (its process is gone, or a new one took its
 * place, or nothing was heard from it for the keep-alive time-out on a link that reports no fault). In the second
 * case the link is kept: what was under way fails, and the next process of the peer (or the same one, if it was
 * only stopped) is served on it. Not called when the peer closed in order. Called
 * once per loss, from whichever thread saw it (the caller's, or the link's helper), with the link's name
 * (the spec the engine device was added with, or that spec followed by "@<tag>" when a lane of the link speaks
 * for it; never another continuation: routed links are "c<cable>n<node>") and the reason. NULL: nobody
 * is told; the queue pairs on the link then fail as verbs prescribes, which they do in any case. */
extern void (*rdmany_link_lost_hook)(const char *spec, const char *why);
/* A queue pair fails while its link is not lost, in one of these ways:
 *   - its peer was never heard within the bound above (rdmany_peer_wait_default_ms, RDMANY_PEER_WAIT_MS): its sends
 *     complete with "retry exceeded" (reliable) or a flush error; `waited_ms` is the bound that passed;
 *   - its peer closed in order (its queue pair destroyed, or its process ended with its goodbye) before it took a
 *     send of the queue pair: one posted after that, or waiting for the peer's receives when it left (it completes
 *     with a flush error), or on a reliable queue pair one already sent and never taken (it completes with "retry
 *     exceeded"); `waited_ms` is 0. Not when the peer left while nothing of this end's was to be taken (its
 *     receives are flushed, or kept under the quiet rule, without a word: a server outlives a client that leaves);
 *   - its peer closed in order and the receives the quiet rule kept were still waited on (the queue pair polled
 *     with receives posted) when the bound above ran out: they are flushed; `waited_ms` is how long they were
 *     waited on after the close was taken;
 *   - on a link that sends lost frames again (stage R2, backend_link.c), a reliable message of its was not taken while
 *     the link reported its frames, or frames in front of them, lost more times in a row than the queue pair's
 *     retry count allows, the link going on for the others: it completes with "retry exceeded"; `waited_ms` is 0.
 * Called once per queue pair, from the thread whose poll or post found it (the caller's, or the thread a glue runs
 * the engine's progress on), with the engine's locks held, after the engine's own line where it says one, before
 * the request completes with its error. `qp_num` is the queue pair's number, `peer_qpn` the number its peer was
 * given as (its ready-to-receive's destination), and `why` what happened, as words that follow "queue pair
 * <qp_num>, toward queue pair <peer_qpn>: " and precede " in <waited_ms> ms" when waited_ms is not 0. The hook takes
 * no lock of the engine's and may end the process there (it must not return to the engine if it does); when it
 * returns, the engine goes on as verbs prescribes. Not called for a queue pair the application moved to the error
 * state, reset or destroyed, nor for a lost link (rdmany_link_lost_hook). NULL, the default: nobody is told. */
extern void (*rdmany_qp_failed_hook)(uint32_t qp_num, uint32_t peer_qpn, unsigned int waited_ms, const char *why);

/* Called by a cable link's helper thread once per pass (every RDMANY_TB_HELPER_US, 1 ms by default),
 * outside the link's lock, whether the application is calling the library or not. Null (the default):
 * nothing is called. It is how a caller gets work done for an application that is not calling: the set-up
 * of queue pairs (rdmany_verbs_qp_settle), the progress of queues someone sleeps on (rdmany_verbs_cq_pending). */
/* 1: a peer that closes in order is not an error for a queue pair that has nothing under way, until it sends
 * (what a network card does; verbs_front.c, quiet_close). 0, the library's default: the queue pair fails at once. */
extern unsigned int rdmany_quiet_close_default;

extern void (*rdmany_link_pass_hook)(const char *spec);
/* The verbs layer's own work in the same pass (verbs_front.c sets it): sends queued for want of room at the peer go on
 * while the application calls nothing (blocked in rdma_get_cm_event after posting them, as cmatose's client is). */
extern void (*rdmany_verbs_pass_hook)(void);
struct ibv_cq;
struct ibv_qp;
struct ibv_srq;
int rdmany_verbs_cq_pending(struct ibv_cq *cq);
/* Called from a link helper's pass (rdmany_link_pass_hook) for a queue pair of another link that has a helper of its
 * own, it does nothing and returns 0: that link's own pass settles it (a send it would let leave runs until the peer
 * has taken all but a window of the message, and the calling helper's own link would go unserved meanwhile). */
int rdmany_verbs_qp_settle(struct ibv_qp *qp);
/* 1: the glue settles every queue pair it binds from its own pass (rdmany_link_pass_hook calling rdmany_verbs_qp_settle, as
 * the provider's rdmany_link_pass does): the engine's own pass leaves them (verbs_front.c, g_unsettled), which would walk
 * them a second time. Set once, before the glue's first binding. 0, the default: the engine settles them. */
extern int rdmany_verbs_glue_settles;
/* Asynchronous events of a queue pair or of a shared receive queue, as the engine sees them happen; `event` is an
 * enum ibv_event_type value (rdma-core's numbers, which are the kernel's). The engine has no asynchronous descriptor
 * of its own: a glue that has one (the kernel's, or a system layer's) delivers the event there. The object is the
 * engine's own (a glue's twin), whose qp_context or srq_context the glue may have set to find its object by.
 *   rdmany_qp_event_hook:  the affiliated error, once per entry into the error state of a queue pair the engine failed
 *                       by itself for a cause other than its peer's orderly close (a lost link, a peer killed, silent
 *                       or restarted, a peer that never came, a record that broke the channel's rules):
 *                       IBV_EVENT_QP_FATAL, or the event its cause named (IBV_EVENT_QP_ACCESS_ERR, QP_REQ_ERR: the
 *                       engine's rdmany_verbs_qp_affiliated); never for the application's own transition. Then
 *                       IBV_EVENT_QP_LAST_WQE_REACHED, once per entry into the error state of a queue pair attached
 *                       to a shared receive queue, whatever the cause, when no receive of the queue can be taken for
 *                       it any more.
 *   rdmany_srq_event_hook: IBV_EVENT_SRQ_LIMIT_REACHED, when a receive taken leaves fewer receives in the queue than
 *                       its armed limit (the limit is then disarmed, as verbs says).
 * Called once per occurrence, possibly with the engine's locks held, from whichever thread found it (the
 * application's, or the thread a glue runs the engine's progress on): the hook records and returns. It must not
 * block, call the engine, or take a lock of the glue's that is held around calls into the engine. NULL, the default:
 * nobody is told. */
extern void (*rdmany_qp_event_hook)(struct ibv_qp *qp, int event);
extern void (*rdmany_srq_event_hook)(struct ibv_srq *srq, int event);
/* The extended queue pair (rdma-core's ibv_qp_ex, implemented by the engine). rdmany_verbs_send_ops_flags: the
 * IBV_QP_EX_WITH_* operations the engine carries (a glue refuses any other at its create_qp_ex, EOPNOTSUPP).
 * rdmany_verbs_qp_ex_enable: the struct ibv_qp_ex of an engine queue pair (a glue's twin), with the builders of send_ops
 * installed; once per queue pair; NULL for send_ops 0. Work requests built there are posted as ibv_post_send would post
 * them, all of the batch or none (wr_complete). */
struct ibv_qp_ex;
uint64_t rdmany_verbs_send_ops_flags(void);
struct ibv_qp_ex *rdmany_verbs_qp_ex_enable(struct ibv_qp *qp, uint64_t send_ops);
/* Completion events (a glue whose queues have completion channels). rdmany_verbs_qp_commit_at_post: a queue pair whose send or
 * receive queue has a completion channel commits at each ibv_post_send (what the post stored leaves at once, as a
 * poll would let it leave), since its program sleeps on the channel after posting instead of polling: without it the
 * message waited for the link helper's next pass. on: 1 or 0. rdmany_link_armed: the number of completion queues armed
 * (ibv_req_notify_cq) and not yet raised, which the glue keeps with rdmany_link_arm and rdmany_link_disarm: while it is not
 * 0, and for RDMANY_LINK_EVENT_HOLD_MS (10 ms) after, the link helpers nap RDMANY_LINK_EVENT_US (50 us) instead of their
 * period, so that a sleeper is woken within tens of microseconds; on Linux an arm that finds a helper in a nap of its
 * period cuts the nap short. A program that never arms a queue changes nothing. */
void rdmany_verbs_qp_commit_at_post(struct ibv_qp *qp, int on);
extern unsigned int rdmany_link_armed;
void rdmany_link_arm(void);
void rdmany_link_disarm(void);
/* Keep-alive on every link, not only on those whose path runs through other hosts, when
 * RDMANY_LINK_KEEPALIVE_DIRECT does not say (0: routed links only, the library's habit). Both ends must ask:
 * each then sends a frame at least every period (RDMANY_LINK_KEEPALIVE_MS, 200) and takes its peer for lost
 * after five periods of silence (the link is kept), which is how an end learns that its peer ended without a
 * word. */
extern unsigned int rdmany_link_keepalive_direct_default;
/* After how long without a frame from its peer an end takes the peer of a kept-alive link for lost, when
 * RDMANY_LINK_KEEPALIVE_TIMEOUT_MS does not say. 0: five periods (one second: the library's habit). It is the
 * time after which a peer that ended without a word is found gone, and equally the time for which a whole
 * process may be stopped (a stop signal, a debugger, a frozen group, a suspended machine) before its peers
 * take it for gone: only such a stop silences the helper thread that keeps the link alive. */
extern unsigned int rdmany_link_keepalive_timeout_default_ms;

/* Bench tools only: what the helper threads of this process's cable links measured of themselves (backend_link.c,
 * "The helper thread's memory"), over all of them. The delays, the links given up and the writes dropped count since
 * the process started or since the last call with `reset` set; the locked bytes are those of the endpoints open now.
 * Returns 0. */
struct rdmany_helper_stats {
	uint64_t max_gap_us;    /* the longest time between two passes of one helper thread (a pass a millisecond) */
	uint64_t late_100ms;    /* passes that came more than 100 ms after the one before */
	uint64_t late_1s;       /* of those, more than 1 s after */
	uint64_t pin_asked;     /* bytes asked to be locked for the helpers (RDMANY_LINK_HELPER_PIN) */
	uint64_t pin_locked;    /* of those, locked (the system may refuse: the locked-memory limit) */
	uint64_t given_up;      /* links given up by the engine (frames lost, a link's error, a sender without room) */
	uint64_t given_up_ns;   /* CLOCK_MONOTONIC of the first of them, in ns; 0: none */
	uint64_t peers_lost;    /* peers taken for lost after the keep-alive's silence, their links kept */
	uint64_t peers_lost_ns; /* CLOCK_MONOTONIC of the first of them, in ns; 0: none */
	uint64_t tx_pending_max;/* the most frames one link held unsent while it was not established with its peer, or
				 * at a keep-alive look (as the link counts them; 0 where it cannot tell): what an AMD
				 * router must not be left with when its peer departs */
	uint64_t stray;         /* writes of a peer's dropped: outside what this host registered, or into caller memory
				 * mapped for receives where none was open to that peer (a peer that writes where it was
				 * given no credit, or a later process of the peer into memory offered to an earlier one) */
	uint64_t rma_armed_us;  /* links closed so far: how long their helper was the progress thread for one-sided */
	uint64_t rma_spin_us;   /* operations (RDMANY_RMA_PROGRESS), of that how long it spun, and its processor time */
	uint64_t rma_cpu_us;
	uint64_t rma_pass_max;  /* the most bytes of read data one answer pass sent (TB_RMA_SERVE_BUDGET bounds it) */
	uint64_t naps;          /* the helpers' wake-ups after a nap of their period */
	uint64_t naps_short;    /* and after a short nap, while a completion queue was armed (rdmany_link_armed) */
	uint64_t naps_woken;    /* naps of the period cut short by an arm (rdmany_link_arm, Linux) */
	/* Stage R2 (backend_link.c, "Reliable link, stage R2"), since the last reset: */
	uint64_t r2_damaged;    /* frames the links reported damaged (in R2 or not) */
	uint64_t r2_losses;     /* losses a receiver found and asked the peer to make good (a damaged frame, a gap in
				 * the sequence, a unit whose check failed) */
	uint64_t r2_rounds;     /* rounds of frames sent again, at a peer's request or after a time-out */
	uint64_t r2_resent;     /* frames sent again */
	uint64_t r2_dups;       /* units sent again that this end had taken already (their acknowledgement had not
				 * reached the peer): let pass before anything of them is applied, so that none counts
				 * as a write outside what this end opened (stray) even where its receive has closed */
	uint64_t pre_hello;     /* frames of a peer dropped before the hello exchange: what the peer still held for an
				 * earlier process of this end, landing in a fresh lane, typically */
	uint64_t r2_probes;     /* of r2_rounds: the oldest unit sent again alone toward a silent peer after a time-out,
				 * not counted as a try (their number follows how long the peer stays silent); the
				 * other rounds are tries */
	uint64_t r2_recovered;  /* losses made good: the peer acknowledged all that this end had sent when the last round
				 * began, and the tries started again (backend_link.c, tb_r2_trim); between two such
				 * starts a link makes at most RDMANY_LINK_R2_RETRIES rounds that are tries */
	uint64_t r2_acked_units;        /* units kept for a resend that the peer acknowledged; counted in the suite's
					 * build only (RDMANY_TESTING: an atomic per acknowledgement is not paid
					 * elsewhere), 0 otherwise */
};
int rdmany_debug_helper_stats(struct rdmany_helper_stats *st, int reset);

/* ---- datagrams (the engine's design notes, section 24) ---- */

struct ibv_ah;
struct ibv_ah_attr;
union ibv_gid;
/* An engine address handle whose datagrams go on the link of the engine device `link` (NULL: this host itself,
 * delivered inside the process), with `sgid` as this end's GID in the GRH (NULL: the PD's device's own table). The
 * glue has resolved the address; the handle holds the link open until it is destroyed. A peer known to take no
 * datagrams is no reason to refuse it: its first send says so (a remote invalid request, the queue pair failed, the
 * policy told). NULL with errno: EINVAL (port, source GID, an empty destination GID), ENODEV (the link's device is
 * gone), ENOMEM. */
struct ibv_ah *rdmany_verbs_create_ah_on(struct ibv_pd *pd, struct ibv_ah_attr *attr, struct ibv_device *link,
				 const union ibv_gid *sgid);
/* A datagram send names the application's address handle: the glue gives the engine's twin (NULL: none, the post
 * is refused with EINVAL). NULL, the default: the handle is the engine's own. Called on the data path, under the
 * engine's locks: no lock may be taken. */
extern struct ibv_ah *(*rdmany_ah_map_hook)(struct ibv_ah *ah);

/* What became of datagrams: the process's, or one datagram queue pair's (`qpn`; 0: the process). The counts only
 * grow. 0, or ENOENT (no datagram queue pair of that number). */
struct rdmany_dgram_stats {
	uint64_t tx;                    /* handed to a link (or delivered inside the process: tx_local too) */
	uint64_t tx_bytes;
	uint64_t tx_local;
	uint64_t tx_drop_mtu;           /* longer than the port's MTU: not sent, a success (IBA C10-93.1.1) */
	uint64_t tx_drop_departed;      /* toward a peer that departed, or a link given up */
	uint64_t tx_drop_never;         /* toward a link that never came up within RDMANY_UD_WAIT_MS */
	uint64_t rx;                    /* delivered into a posted receive */
	uint64_t rx_bytes;
	uint64_t rx_drop_noqp;          /* for a queue pair number this process does not have */
	uint64_t rx_drop_state;         /* for a queue pair not ready to receive (RESET, INIT, ERR) */
	uint64_t rx_drop_qkey;          /* with a QKey other than the queue pair's */
	uint64_t rx_drop_norecv;        /* no receive posted (the user's decision: dropped, as InfiniBand does) */
	uint64_t rx_drop_len;           /* longer than the receive posted (40 bytes of GRH included): the receive stays */
};
int rdmany_debug_dgram_stats(struct rdmany_dgram_stats *out, uint32_t qpn);
/* The same for one engine device: what its datagram queue pairs did, and the datagrams that came through its link for a
 * queue pair number the process does not have (so that a process with two cables counts each once). 0, or EINVAL. */
int rdmany_verbs_dgram_stats_dev(struct ibv_device *dev, struct rdmany_dgram_stats *out);

#ifdef __cplusplus
}
#endif

#endif
