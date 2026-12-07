/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm.h - the connection manager in user space ("rcm"): what librdmacm calls in the kernel's place.
 *
 * rdma-core's librdmacm speaks to the kernel's manager by writing commands to the descriptor of
 * /dev/infiniband/rdma_cm (struct rcm_* in rcm_abi.h). Built with RDMANY_UCMA_USER, its cma.c writes them here
 * instead (patches/0001-librdmacm-user-space-manager.patch): an event channel is a descriptor of this manager,
 * a command is answered as the kernel would, and events are read the kernel's way (a GET_EVENT command that
 * blocks unless the descriptor is non-blocking; the descriptor is readable while an event waits).
 *
 * Devices served: this project's own (rcm_sys.h decides which). The manager finds a peer over TCP on an IP
 * network the hosts share (rcm_wire.h) and which cable leads to it by the cables' keys.
 *
 * Settings (environment, read once):
 *   RDMANY_CM=0               the manager is off: an event channel cannot be made (as with no kernel manager); said
 *                              once, on stderr
 *   RDMANY_NODE               (the route layer's) when set, no event channel either: routed peers are not served
 *   RDMANY_CM_LISTEN           where a listener may be reached: "designated" (the default: the designated addresses
 *                              of this host's devices), "any", or a comma-separated list of local addresses
 *   RDMANY_CM_PEERS            the source addresses a listener takes connections from, comma-separated (default:
 *                              any); another source is closed before a word is said to it
 *   RDMANY_CM_TIMEOUT_MS       how long a connection request waits for its answer, and an accepted one for its
 *                              confirmation (30000)
 *   RDMANY_CM_DEVICES          the devices the manager opens, by name, comma-separated (default: every device of
 *                              this project); the others are not opened at all. A list that selects none of this
 *                              project's devices here is said in one line, once per process
 *   RDMANY_CM_DEBUG=1          one line per message and per event, on stderr
 *   RDMANY_CM_DESTROY_GRACE    1 (the default on macOS) or 0 (elsewhere): a destroy on a blocking channel waits up
 *                              to 2 ms after an event of its identifier was signalled for a thread on its way to
 *                              take it (rcm.c, destroy_grace: rping's race, and the deadlock it can bring)
 */
#ifndef RCM_H
#define RCM_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An event channel's descriptor, or -1 with errno set (ENODEV when the manager is off or serves no device). */
int rdmany_ucma_open(void);

/* A command written to a channel: the number of bytes written (len) or -1 with errno, as the kernel's write()
 * on its descriptor. A descriptor that is not one of the manager's goes to write(2). */
ssize_t rdmany_ucma_write(int fd, const void *cmd, size_t len);

/* close(2) of a descriptor: the manager's channel is freed, any other descriptor closed. */
int rdmany_ucma_close(int fd);

struct ibv_qp;

/*
 * A queue pair librdmacm has made (rdma_create_qp, rdma_create_ep; patches/0001): the provider is told that its owner
 * reads its completion statuses (rdmanydv_qp_reads_status, rdmany/include/rdmanydv.h), so that it fails as an error,
 * not with a process stop, when its link is lost or its peer never comes or leaves (section 25 of
 * the engine's design notes). A queue pair of another provider, or a provider without the function: nothing is done.
 */
void rdmany_ucma_qp_made(struct ibv_qp *qp);

#ifdef __cplusplus
}
#endif

#endif /* RCM_H */
