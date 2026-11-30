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

struct ibv_device;
struct ibv_pd;
struct ibv_mr;
struct ibv_qp;
struct ibv_qp_init_attr;
struct rdmany_backend_ops;

/* An engine device over one link of a back end; NULL: no room. Opening it opens the link.
 * rdmany_verbs_device_del gives it back once every context on it is closed. */
struct ibv_device *rdmany_verbs_device_add(const struct rdmany_backend_ops *ops, const char *spec, const char *name);
void rdmany_verbs_device_del(struct ibv_device *dev);
/* A region made with the key the application already carries, a queue pair with the number its peer was
 * told. NULL with errno: EINVAL for 0, ENOMEM when the key is beyond the engine's table or taken. */
struct ibv_mr *rdmany_verbs_reg_mr_key(struct ibv_pd *pd, void *addr, size_t length, int access, uint32_t key);
struct ibv_qp *rdmany_verbs_create_qp_num(struct ibv_pd *pd, struct ibv_qp_init_attr *attr, uint32_t qpn);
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
/* A queue pair fails for its peer's sake while its link is not lost, in one of two ways:
 *   - its peer was never heard within the bound above (rdmany_peer_wait_default_ms, RDMANY_PEER_WAIT_MS): its sends
 *     complete with "retry exceeded" (reliable) or a flush error; `waited_ms` is the bound that passed;
 *   - its peer closed in order (its queue pair destroyed, or its process ended with its goodbye) before it took a
 *     send of the queue pair: one posted after that, or waiting for the peer's receives when it left (it completes
 *     with a flush error), or on a reliable queue pair one already sent and never taken (it completes with "retry
 *     exceeded"); `waited_ms` is 0. Not when the peer left while nothing of this end's was to be taken (its
 *     receives are flushed, or kept under the quiet rule, without a word: a server outlives a client that leaves);
 *   - its peer closed in order and the receives the quiet rule kept were still waited on (the queue pair polled
 *     with receives posted) when the bound above ran out: they are flushed; `waited_ms` is how long they were
 *     waited on after the close was taken.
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
struct ibv_cq;
struct ibv_qp;
int rdmany_verbs_cq_pending(struct ibv_cq *cq);
int rdmany_verbs_qp_settle(struct ibv_qp *qp);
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
};
int rdmany_debug_helper_stats(struct rdmany_helper_stats *st, int reset);

#ifdef __cplusplus
}
#endif

#endif
