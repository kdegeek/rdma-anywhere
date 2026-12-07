/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rdmanydv.h - what the rdma-anywhere provider (`rdmany`) offers beyond the verbs, for libraries built on it.
 *
 * Unstable until 1.0. Each function is exported by the provider in a version node of its own name. A library finds
 * it by linking against the provider where the build allows (a static program; on a Mac, the library the provider
 * is part of), or with dlsym() on the provider found with dlopen(..., RTLD_NOLOAD) (Linux: the plug-in the stock
 * libibverbs loads, librdmany-rdmav<N>.so). A function that is absent means a provider without it: nothing to do.
 */
#ifndef RDMANYDV_H
#define RDMANYDV_H

#include <infiniband/verbs.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The owner of this queue pair reads its completion statuses: when the queue pair fails for its peer's sake (its
 * link is lost, its peer never comes, its peer closes in order while something of it is not taken), it goes to
 * the error state and its requests complete with errors, and the process is not stopped. Without this call the
 * provider's default holds, which stops the process with a message (RDMANY_ON_LINK_LOSS, section 20 of
 * the engine's design notes), for programs that never look at a completion's status. An explicit RDMANY_ON_LINK_LOSS
 * (abort or error) holds over this call, for every queue pair.
 *
 * A per-queue-pair choice that an application library makes for the queue pairs it creates (librdmacm, as this
 * project builds it, for every queue pair made through it; a libfabric provider for its own), not a setting for an
 * end user. It lasts as long as the queue pair; it may be made at any time after the queue pair's creation.
 *
 * Version node RDMANYDV_1. Returns 0, or EINVAL when qp is not a queue pair of this provider.
 */
int rdmanydv_qp_reads_status(struct ibv_qp *qp);

/* What rdmanydv_qp_failure answers. */
enum rdmanydv_qp_failure {
	RDMANYDV_QP_NOT_FAILED = 0,	/* not in the error state, or put there by its owner (its own transition) */
	RDMANYDV_QP_PEER_CLOSED = 1,	/* its peer closed in order: destroyed its queue pair, or its process ended */
	RDMANYDV_QP_FAILED = 2,		/* any other cause: its link lost (given up, or the peer taken for lost), the
					 * retries of its own messages spent, a peer never heard, killed or restarted,
					 * a request refused */
};

/*
 * Why the queue pair is in the error state, for the owner that has just read one of its failed completions: a link
 * failure and a peer's orderly close both flush the queue pair's requests, and a queue pair that only receives sees
 * flushed receives in either case, so the statuses cannot tell the two apart. A libfabric provider reports the first
 * to its consumer as an error on everything pending toward that peer, the second as that peer's close.
 *
 * The cause is the one of the queue pair's first entry into the error state, set by the time a failed completion of
 * that entry can be read, and kept until the queue pair is moved back to RESET: after a reset, and once it is bound
 * again, the answer is RDMANYDV_QP_NOT_FAILED until it fails again. A queue pair never given its peer has not failed.
 * Not on the data path: a few loads under the context's lock.
 *
 * Version node RDMANYDV_1. Returns one of enum rdmanydv_qp_failure, or -1 when qp is not a queue pair of this provider.
 */
int rdmanydv_qp_failure(struct ibv_qp *qp);

/*
 * Ask for this context's first bind to join the n named devices of this provider into one striped link, in the exact
 * order given (canonical cable-key order, preserving lane-0 ordering across both ends), or (when n == 1) to bind this
 * context to that single named device. Takes precedence over RDMANY_JOIN_DEVICES for this context; ignored for
 * multi-cable requests (n > 1) when RDMANY_JOIN=off or RDMANY_JOIN=off is set.
 *
 * Must be called before the context binds to a trunk (before any queue pair on it reaches RTR).
 *
 * Version node RDMANYDV_1. Returns 0, EINVAL when ctx is not a context of this provider or devs/n are invalid, or
 * EBUSY when ctx is already bound to a trunk.
 */
int rdmanydv_set_join_devs(struct ibv_context *ctx, const char *const *devs, int n);

#ifdef __cplusplus
}
#endif

#endif /* RDMANYDV_H */
