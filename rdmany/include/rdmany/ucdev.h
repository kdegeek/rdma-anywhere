/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * ucdev.h - a device with unreliable connected queue pairs, sends into posted receives, completions polled: what the
 * frame link tblink_uc.c needs beneath it, and nothing more. No verbs type appears here, so that the link and the
 * engine above it never see the header of the verbs library that serves the device (which, in one process, is not
 * the verbs library the engine is the provider of).
 *
 * Implementations:
 *   ucdev_verbs.c   plain verbs calls made through pointers into a verbs library opened by path: Apple's own on
 *                   macOS (RDMA over Thunderbolt 5, devices rdma_enX), the system's on Linux (any device that has
 *                   unreliable connected queue pairs: a stand-in for tests)
 *   ucdev_sim.c     a simulated device over shared files, two processes on one machine, with the rules of Apple's
 *                   device as switches (the engine's suites)
 *
 * The rules a device may have, said in its capabilities, are those Apple documents for its own (TN3205) and those
 * read on one (the engine's design notes, "Apple's RDMA as a link"):
 *   - a message is cut in frames of UCDEV_FRAME bytes, and a receive must have been posted with as many frames as
 *     the message that lands in it has (UCDEV_CAP_FRAMES): the link posts receives of one frame and sends messages
 *     of one frame, so the counts always agree;
 *   - where a device says UCDEV_CAP_HWFC, a send toward a queue pair with no receive posted waits in the device and
 *     is never dropped; without the capability such a message is lost, as on an InfiniBand unreliable connection.
 *     Apple's device does it most of the time and not always (a queue pair made soon after another ended on the
 *     same port was not held back: ucdev_verbs.c), so it does not say the capability: the link never counts on it;
 *   - a completed send means the device took the message, not that the peer has it.
 *
 * Calls on one queue pair are serialized by the caller. Errors are negative errno values.
 */
#ifndef RDMANY_UCDEV_H
#define RDMANY_UCDEV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UCDEV_FRAME     4096u
#define UCDEV_NAME_MAX  64
#define UCDEV_GIDS      4               /* addresses of a device an end may offer the other */

struct ucdev;                           /* a device opened: its context and protection domain */
struct ucqp;                            /* a queue pair of it, with its completion queue */

/* What the far end must be told to send to a queue pair, and what this end must be told of the far one. The GIDs
 * are the device's addresses a peer may route to, the preferred first; none: the device connects by LID and number
 * alone. Apple's device on macOS 26 wants a route by GID, and its GIDs are the IP addresses of the Thunderbolt IP
 * interface it is tied to (its kernel resolves the peer's through that interface): an end offers those it has, and
 * the connecting end takes the first of the peer's for which it has one of the same kind. */
struct ucdev_addr {
	uint32_t qpn;
	uint32_t lid;
	uint32_t psn;
	uint32_t ngid;
	uint8_t gid[UCDEV_GIDS][16];
};

#define UCDEV_CAP_HWFC          1u      /* a send waits for a posted receive, never dropped, once the peer's queue pair
					 * has had receives posted (before that it is lost: receives are posted first) */
#define UCDEV_CAP_FRAMES        2u      /* a receive takes only a message of its own count of frames */
#define UCDEV_CAP_REG_FIRST     8u      /* a queue pair uses only the regions registered before it was given its peer:
					 * the device maps a region for a queue pair when the queue pair starts, and a
					 * send from a region registered later fails in it and ends the queue pair
					 * (Apple's: an IOMMU fault). No caller memory registered on the way, then: the
					 * link's own areas, registered at its open, are all a queue pair ever uses */
#define UCDEV_CAP_GRH           4u      /* a queue pair is given its peer by an address (GID) only: by LID and number
					 * alone the device refuses (EINVAL), and it resolves the address itself, which
					 * may take a second and fail (ETIMEDOUT) when the peer does not answer for it.
					 * Such a device with no address (`addrs` 0) cannot connect a queue pair at all */

struct ucdev_info {
	char name[UCDEV_NAME_MAX];
	int active;                     /* its port is up: a peer is at the other end */
	uint32_t lid;
	uint8_t gid[16];                /* the first entry of its table */
	uint32_t addrs;                 /* addresses it has for a peer to route to, beyond that first entry (which, on
					 * Apple's device, is there with no address configured and resolves to nothing) */
	uint32_t caps;                  /* UCDEV_CAP_* */
	uint32_t max_qp;                /* queue pairs of the device, all processes together */
	uint32_t max_mr;                /* regions of the device */
	uint64_t max_mr_size;           /* bytes of one region */
	uint32_t max_wr;                /* requests outstanding on one queue */
	uint32_t max_rx_frames;         /* frames a queue pair's posted receives may hold together (0: not known) */
};

struct ucdev_wc {
	uint64_t id;
	uint32_t len;                   /* bytes received; of a send, not defined */
	int recv;                       /* 1: a receive completed; 0: a send */
	int status;                     /* 0, or the device's own code (not an errno): the queue pair is unusable */
};

struct ucdev_ops {
	const char *name;
	/* The devices present, active or not: up to max, their count returned (it may exceed max), or a negative
	 * errno. A device absent from this host's system answers 0. */
	int (*list)(struct ucdev_info *out, int max);
	int (*open)(const char *name, struct ucdev **out);
	void (*close)(struct ucdev *d);
	int (*info)(struct ucdev *d, struct ucdev_info *out);

	/* Register [va, va + len) as a source of sends and a place for receives. *key is what a post names. */
	int (*reg)(struct ucdev *d, void *va, size_t len, uint32_t *key, void **mr);
	int (*dereg)(struct ucdev *d, void *mr);

	/* A queue pair that may hold tx_depth sends and rx_depth receives of one frame each; *mine is what the far
	 * end needs. It takes no message and sends none until qp_connect. */
	int (*qp_create)(struct ucdev *d, uint32_t tx_depth, uint32_t rx_depth, struct ucqp **out, struct ucdev_addr *mine);
	/* Give the queue pair its peer: from now on it receives into what is posted and sends. Once per queue pair;
	 * after a failure it may be called again (the queue pair is as it was). It may take a second where the
	 * device resolves the peer's address and the peer does not answer (Apple's). */
	int (*qp_connect)(struct ucqp *q, const struct ucdev_addr *peer);
	void (*qp_destroy)(struct ucqp *q);

	/* One message of len bytes (1 to UCDEV_FRAME for the link; a device may take more) from registered memory.
	 * 0; -EAGAIN: the queue is full, poll and call again; another negative errno: the queue pair is unusable. */
	int (*post_send)(struct ucqp *q, uint64_t id, const void *va, uint32_t len, uint32_t key);
	/* One receive of len bytes (whole frames) into registered memory. As post_send. Receives posted before
	 * qp_connect are kept and count from the first message. */
	int (*post_recv)(struct ucqp *q, uint64_t id, void *va, uint32_t len, uint32_t key);
	/* Completions of the queue pair, sends and receives, each kind in its order: up to max, their count returned,
	 * or a negative errno. No system call where the device has none. */
	int (*poll)(struct ucqp *q, struct ucdev_wc *wc, int max);

	/* ---- optional: several requests handed over at once (one notice to the device for all of them) ---- */
	/* n messages back to back (n <= UCDEV_BATCH), numbered id0, id0 + 1, ...: the first n - 1 of UCDEV_FRAME bytes
	 * at va, va + UCDEV_FRAME, ..., the last of last_len bytes. All or none: 0, -EAGAIN (the queue has no room
	 * for all), another negative errno (the queue pair is unusable). */
	int (*post_sendv)(struct ucqp *q, uint64_t id0, const void *va, uint32_t n, uint32_t last_len, uint32_t key);
	/* n receives of one frame each (n <= UCDEV_BATCH), numbered id0, id0 + 1, ..., into va[0], va[1], ... As
	 * post_sendv. */
	int (*post_recvv)(struct ucqp *q, uint64_t id0, void *const va[], uint32_t n, uint32_t key);
};

#define UCDEV_BATCH     32u

extern const struct ucdev_ops ucdev_verbs;      /* ucdev_verbs.c */
extern const struct ucdev_ops ucdev_sim;        /* ucdev_sim.c */
extern const struct ucdev_ops ucdev_sim_single; /* the same, one request a call (RDMANY_UCSIM_BATCH=0) */

/* ucdev_sim.c: the simulation's cables, for the link that names them (tblink_uc.c): the ports this process holds
 * (RDMANY_SIM), and for one of them its directory, the port at the other end of its cable and the cable's number
 * (RDMANY_SIM_GROUP); -ENODEV when the port has no cable. */
int ucdev_sim_ports(uint32_t *ports, int max);
int ucdev_sim_cable(uint32_t port, uint32_t *peer, uint32_t *cable, char *dir, size_t dirlen);
/* For the tests: the simulated device of `port` gives no queue pair for the next n asks in this process (as a device
 * whose few queue pairs are all held); 0 lifts it. */
void ucdev_sim_refuse_qp(uint32_t port, int n);
/* The simulated device's calls that made or unmade something (open, close, queue pair made, queue pair destroyed), in
 * this process so far: for a test that a link refused something without calling the device. */
unsigned long ucdev_sim_calls(void);

/* tblink_uc.c: the host's verbs devices listed under the gate that the links' opens and closes take (one process at
 * a time in a device's open or close, none beside a holder that is dying): what a provider's scan calls in place of
 * ucdev_verbs.list. The count; 0 with a line when the devices are not to be called now. */
int rdmany_link_uc_dev_list(struct ucdev_info *out, int max);

/* ucdev_verbs.c: the verbs library it opened, as the loader names it (NULL before the first call that needs it or
 * when none could be opened), and why not (a line, "" when it is open). For a listing's diagnostics. */
const char *ucdev_verbs_library(void);
const char *ucdev_verbs_why(void);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_UCDEV_H */
