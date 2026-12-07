/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * link.h - a frame link between two hosts, as the direct-cable backend
 * (backend_link.c) needs it.
 *
 * A link is one end of a cable between two hosts: an ordered stream of frames
 * of at most RDMANY_LINK_FRAME bytes in each direction, as a Thunderbolt host
 * interface gives it (one transmit ring and one receive ring, with a path to
 * the other host's rings). The backend builds the rdma-anywhere write window on it
 * (the engine's design notes, section 14); a link driver only moves frames.
 *
 * Drivers:
 *   link_sim.c    two processes on one machine, two shared files per cable
 *   tb_link_macos.c   macOS: the rdmany_tb kernel extension (one system call
 *                   per burst sent, received frames read in shared memory; or
 *                   rings driven by the process once the peer is heard)
 *   tb_link_linux.c  Linux: an RDMA device of the rdmany_tb kernel module, as
 *                   the provider's glue names it (rings driven by the process)
 *   link_route.c  a link to any host of a set joined by cables, through the
 *                   hosts in between: one virtual link per (cable, host),
 *                   layered on one of the drivers above (rdmany/link_route.h)
 *   link_stripe.c one link over several lower links to the same host
 *                   ("lanes": the ring pairs of a cable, several cables), the
 *                   bursts spread over them and delivered in order; layered
 *                   on one of the first three drivers
 *   link_loop.c   a link whose far end is its own end, in process memory: a
 *                   device toward itself (a loopback queue pair)
 *   tblink_uc.c     unreliable connected queue pairs of an RDMA device that is
 *                   not ours (rdmany/ucdev.h): Apple's own RDMA over
 *                   Thunderbolt 5 on macOS, a simulated device in the suites
 *
 * A link's name (spec) is the driver's own. The first three drivers take an
 * optional "@<tag>" after it, which selects one of several independent links
 * on the same cable: the wire hop of a ring pair on Linux, one more pair of
 * files in the simulations. link_stripe.c builds its lanes that way.
 *
 * Rules a driver follows:
 *   - frames arrive in the order they were sent, or not at all: a driver never
 *     reorders and never duplicates. A frame sent before the other end
 *     listens may be lost. A frame that arrives damaged (its controller flags
 *     an error on it) is reported as such, in its place (rx_next, -EBADMSG),
 *     by a driver that has RDMANY_LINK_CAP_R2; any other driver ends the link there;
 *   - a burst is sent as consecutive frames, all of RDMANY_LINK_FRAME bytes but the
 *     last; bursts of one end never interleave;
 *   - the receiver keeps `rx_window` frames at least: a frame handed out by
 *     rx_next stays readable until rx_window more frames have arrived. The
 *     backend's flow control (acknowledged frame counts) keeps a sender
 *     inside that window; a driver does none.
 *
 * Zero copy (optional, a driver that can): frames sent straight from caller
 * memory (tx_raw) and received straight into it (rx_place), for memory the
 * backend registered with the driver first (mem_reg). Such frames carry no
 * header: the backend announces them in the burst before (backend_link.c).
 *
 * Calls on one link are serialized by the backend.
 */
#ifndef RDMANY_LINK_H
#define RDMANY_LINK_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "rdmany/backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RDMANY_LINK_FRAME       4096u
#define RDMANY_LINK_BURST_MAX   (32u * RDMANY_LINK_FRAME)   /* largest burst a driver is asked for */
#define RDMANY_LINK_BURST_MIN   (2u * RDMANY_LINK_FRAME)    /* smallest space tx_get returns */

struct rdmany_link_end;

struct rdmany_link_ops {
	const char *name;
	/* Cables present on this host, in an order both ends compute alike. */
	int (*enumerate)(char specs[][RDMANY_SPEC_MAX], int max);
	int (*open)(const char *spec, struct rdmany_link_end **out);
	void (*close)(struct rdmany_link_end *l);

	/* Space for one burst under construction: *cap bytes (RDMANY_LINK_BURST_MIN to
	 * RDMANY_LINK_BURST_MAX), or NULL when there is none now. One at a time. */
	uint8_t *(*tx_get)(struct rdmany_link_end *l, size_t *cap);
	/* Send the first len bytes of that space (a multiple of 16; 0 gives the
	 * space back unsent). 0; -EAGAIN: not now, the space stays valid, call
	 * again; -EIO: the link is gone. */
	int (*tx_put)(struct rdmany_link_end *l, uint8_t *burst, size_t len);
	/* Send one frame of at most RDMANY_LINK_FRAME bytes by copy, whether a burst is
	 * under construction or not. 0, -EAGAIN, -EIO; -ENOLINK as rx_next. */
	int (*tx_ctl)(struct rdmany_link_end *l, const void *data, size_t len);

	/* The next received frame, in order. 1: *data and *len are set; 0: none
	 * now; -EBADMSG: the next frame came damaged (RDMANY_LINK_CAP_R2): its place is
	 * taken, nothing of it is handed out, and the next call goes on with the
	 * frame after it; -EIO: the link is gone or frames were lost; -ENOLINK:
	 * the link is given up without having ever carried a frame either way
	 * (tb_link_linux.c: it opened without its lane, whose previous owner's
	 * frames never left), so that a layer over several links may go on
	 * without it (link_stripe.c, a lane after the first); its user gives
	 * any other link up as at -EIO. */
	int (*rx_next)(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len);

	/* 1 when the process at the other end is known to be gone (only the
	 * simulation can tell); 0 otherwise. Optional. */
	int (*peer_gone)(struct rdmany_link_end *l);

	/* ---- zero copy; all optional (see the link's caps) ---- */

	/* Register caller memory [va, va + len), whole pages of RDMANY_LINK_PAGE, as a
	 * source of frames (rx 0) or as a place to receive frames into (rx 1).
	 * Registering a range that a registration of the same kind covers
	 * counts a use. 0, or a negative errno. */
	int (*mem_reg)(struct rdmany_link_end *l, int rx, void *va, size_t len);
	/* Drop one use of the registration made with these arguments. 0;
	 * -EBUSY: frames still point into it, the driver keeps it until the
	 * link closes (the memory itself may go: the system holds its pages);
	 * -ENOENT. */
	int (*mem_unreg)(struct rdmany_link_end *l, int rx, void *va, size_t len);
	/* Send the len bytes at src as consecutive frames of RDMANY_LINK_FRAME bytes,
	 * the last one shorter, straight from that memory. Returns the bytes
	 * taken (whole frames, or up to the end; 0: no room now, call again),
	 * -ENOENT when [src, src + len) is not inside a registered source,
	 * -EIO. The memory must not change until tx_done(*mark) says 1. */
	ssize_t (*tx_raw)(struct rdmany_link_end *l, const uint8_t *src, size_t len, uint64_t *mark);
	/* 1 once every frame handed over before `mark` has left this host;
	 * 0 not yet; -EIO. */
	int (*tx_done)(struct rdmany_link_end *l, uint64_t mark);
	/* The next n frames rx_next hands out are whole frames meant for va,
	 * va + RDMANY_LINK_FRAME, ... in order. Those the driver can still steer are
	 * received straight there, and rx_next gives their address there
	 * instead of a slot of its own; the others come as usual and the
	 * caller copies them. (NULL, 0) forgets the announcement. */
	void (*rx_place)(struct rdmany_link_end *l, uint8_t *va, uint32_t n);
	/* ---- optional ---- */
	/* A store of `bytes` bytes is about to be built into bursts (tx_get,
	 * tx_put, as many as it takes). A driver that sends bursts on several
	 * lanes sizes the space it offers from it, so that the store leaves
	 * on all of them at once. A hint only. */
	void (*tx_plan)(struct rdmany_link_end *l, size_t bytes);
	/* How this end's transmit side fares: *left counts the frames that
	 * have left this host so far (it wraps), *pending the frames handed
	 * over that have not left yet. 0, or -1: the link cannot tell now. A
	 * reading only: the backend uses it to say, when the peer falls
	 * silent, whether this end's own frames still leave (tb_silence). */
	int (*tx_state)(struct rdmany_link_end *l, uint64_t *left, uint32_t *pending);
	/* What the peer's hello said of its receive ring, once per peer
	 * process, when the link with it is established: 1, it keeps that ring
	 * across its processes (TB_F_KEEPS_RX); 0, it makes it anew. A driver
	 * whose kernel decides something by it hands it down (Linux: whether a
	 * kept transmit ring is enabled anew at its next adoption). A hint. */
	void (*peer_keeps_rx)(struct rdmany_link_end *l, int keeps);
	/* ---- stage R2 (backend_link.c); optional ---- */
	/* The backend has given up what came after the unit whose first frame is `fseq` (the header's count) and
	 * waits for the peer to send again from there. A driver that hands out units in the order of their fseq
	 * from several lanes (link_stripe.c) expects that unit next again, and drops the rest of a unit it was
	 * handing out; a plain ring has nothing to do (what is sent again comes after what is in flight). */
	void (*rx_rewind)(struct rdmany_link_end *l, uint32_t fseq);
	/* A unit sent again follows (stage R2), of `bytes`: the next tx_get must offer at least that much (it
	 * cannot be cut), and a driver that offers less than it could (a layered driver's own sizes, the end of a
	 * ring area) offers that much, or nothing until it can. Said before the tx_get, or before the tx_ctl of a
	 * unit of one frame. A driver of several lanes sends it on the home lane (link_stripe.c, lstripe_rx_rewind).
	 * Forgotten once the space or the frame is taken. */
	void (*tx_want)(struct rdmany_link_end *l, size_t bytes);
	/* The peer has departed: its goodbye came, or the backend took it for lost (its process gone, or silent for the
	 * keep-alive's time-out). A driver that sends frames of its own toward the peer (link_stripe.c: copies of the
	 * last hello on the lanes the peer has not heard yet) stops them until it hears the peer again: frames toward a
	 * peer that takes none wait in the link, and an AMD router's position may leave none (backend_link.c, tb_quiet).
	 * Optional. */
	void (*peer_departed)(struct rdmany_link_end *l);
};

#define RDMANY_LINK_PAGE        16384u  /* registrations are whole pages of the largest page size in use */

#define RDMANY_LINK_CAP_RAW     1u      /* mem_reg(0) and tx_raw work */
#define RDMANY_LINK_CAP_PLACE   2u      /* mem_reg(1) and rx_place work */
#define RDMANY_LINK_CAP_HWFC    4u      /* the link itself holds a sender back when this end has no room for a frame,
				 * and never reuses a receive slot the backend has not been given: the
				 * backend's window is not needed toward this end */
#define RDMANY_LINK_CAP_RAW_PIECES 16u   /* the window toward the peer is small against a message and there is no flow
				 * control below it: raw data goes in pieces of half that window, each
				 * announced by its own burst (the backend's raw operation, several times) */
#define RDMANY_LINK_CAP_KEEPALIVE 8u    /* the path to the peer can break while both ends live (it runs through other
				 * hosts): the backend keeps the link alive with a frame per period and takes
				 * the peer for lost when it falls silent, the link kept (backend_link.c,
				 * tb_silence) */
#define RDMANY_LINK_CAP_RATE_SHARED 32u /* this end's sending rate is bounded by its host interface as a whole, not per
				 * ring pair: a second ring pair on the cable adds nothing to it (Intel's,
				 * measured 2026-11-29). It outweighs RDMANY_LINK_CAP_RINGS_ADD: such an end's rings do
				 * not add, so link_stripe.c sends its data on one lane unless told otherwise
				 * and holds a second lane only toward a peer whose rings add. The Mac link sets
				 * it too, as a policy (the coordinator's of 2026-11-29: a Mac's own data on its
				 * home lane), not as a measurement; without it a Mac's rings do not add either
				 * (no RDMANY_LINK_CAP_RINGS_ADD) */
#define RDMANY_LINK_CAP_KEEPS_RX 64u    /* this end's receive ring outlives the process: the link's lane is kept when
				 * it closes and the next process's link takes it as it is (on Linux, a
				 * position that keeps its lanes). The backend says so in its hello
				 * (TB_F_KEEPS_RX) */
#define RDMANY_LINK_CAP_NO_SEND_FIRST 128u /* this end's position may not send a lane's first frame: it waits to hear the
				 * peer (Linux: a position of rdmany_tb without RDMANY_TB_POS_SEND_FIRST, an AMD
				 * host router by default; the module's rule R1 refuses such a frame on a lane
				 * that has heard nothing). A kept lane stays heard from the peer's previous
				 * process, so the backend carries the rule over the time between two peers:
				 * after the peer's goodbye, or once it is taken for lost, it sends nothing
				 * toward it until it hears a hello (backend_link.c, tb_rx). The bit is set only
				 * where the position says so: a link without it may send first (link_sim.c,
				 * tb_link_macos.c, link_route.c; link_stripe.c takes its first lane's) */
#define RDMANY_LINK_CAP_R2      256u    /* the link carries stage R2 (backend_link.c): it reports a damaged frame in its
				 * place (rx_next, -EBADMSG) or ends there, and a unit sent again reaches the
				 * backend (a plain ring does; a layered driver says so when it does: rx_rewind).
				 * The backend announces TB_F_RESEND only over such a link */
#define RDMANY_LINK_CAP_RINGS_ADD 512u  /* this end's sending rate grows with its ring pairs: each has a ceiling of its own
				 * and two side by side add up (an AMD host router: 1 MiB sent at 2.39 GB/s on two
				 * against 1.15 on one, 2026-11-29). link_stripe.c then sends this end's data on
				 * every lane the peer has heard, says so in its hello (TB_F_RINGS_ADD), and holds
				 * every lane it opened. Without it (an Intel host interface, a Mac, a host
				 * interface not measured) this end's data stays on one lane and a lane after a
				 * cable's first is held toward a peer only when the peer's hello says that its own
				 * rings add (the peer will send on it). The simulations set it, so that the suites
				 * run the two-lane path */
#define RDMANY_LINK_CAP_R2_COSTS 2048u  /* stage R2 costs this link measurably where nothing is lost (its copy kept for a
				 * resend and its check, against a link fast enough to show them): the backend does
				 * not announce it unless asked (RDMANY_LINK_R2=1), so on such a link it holds only
				 * where both ends ask (backend_link.c, tb_r2_open). Set by link_stripe.c where it joins
				 * cables (two Mac minis on two cables, the stripe's default unit of 2 frames, 2026-12-01:
				 * stage R2 on at 0.65 of off at 4 MiB and 0.70 at 64 KiB) and by Apple's
				 * Thunderbolt 5 link on the Mac line (38 % at 1 MiB on the M5, 2026-12-01); a test
				 * switch of the simulated link sets it too (RDMANY_SIM_R2_COSTS=1). One cable, one
				 * lane or two, does not (about 1 % between the Mac minis, none measured toward the M5) */

struct rdmany_link_end {
	const struct rdmany_link_ops *ops;
	char spec[RDMANY_SPEC_MAX];
	uint32_t port;          /* this end; port and peer_port differ and both ends agree on them (equal on the
				 * loop link alone, whose far end is this end) */
	uint32_t peer_port;
	uint32_t cable_id;        /* names the cable; both ends agree */
	uint32_t rx_window;     /* frames this end keeps readable */
	uint32_t speed;         /* RDMANY_CTL_LINK speed code, informational */
	uint32_t caps;          /* RDMANY_LINK_CAP_* */
	/* Keeping the path awake (the engine's design notes, section 17). A host interface dozes after a silence and
	 * the first message then pays; what keeps it awake depends on the controller, and the driver knows. */
	uint32_t keeper;        /* not 0: this link's receive poll makes the register accesses that keep a host
				 * interface awake, and the value names what they keep awake (the same for every
				 * link whose accesses serve the same sleeper). A layer that holds several links
				 * (link_stripe.c) leaves one per value and clears the others */
	uint32_t keep_frame_us; /* the link asks for a frame of any kind at least this often while its owner
				 * polls (0: no need); the backend sends an acknowledgement when nothing else left */
	uint32_t keep_warm_mbps;/* the link asks for this many megabytes a second toward the peer while its owner
				 * polls (0: no need): a path is slower when the bytes of the last seconds were
				 * few. The backend makes up what its own traffic lacks with whole frames that
				 * the peer takes for acknowledgements */
	uint32_t lanes_dflt;    /* ring pairs of this cable link_stripe.c opens when its lane list is not set
				 * (0: its own default, two). A driver lowers it where a second ring pair is not
				 * yet safe on its host interface (tb_link_linux.c: AMD) */
	uint32_t lanes_max;     /* ring pairs of this cable its driver lets this end hold at once (0: no cap):
				 * link_stripe.c opens no more, whatever its lane list says (tb_link_linux.c:
				 * the rdmany_tb module's attribute lanes_max, where root set one) */
	/* Advice to a layer over several links of this driver (link_stripe.c), read from its first lane; 0: the
	 * layer's own default, which is its behaviour before these words existed */
	uint32_t rx_poll_every; /* a lane that has carried no unit lately is polled at every this many receive
				 * calls that find nothing (RDMANY_LANES_POLL): where an empty poll is not free */
	uint32_t rx_ahead;      /* frames of a lane the layer may copy out of its receive ring while that lane's
				 * next unit waits for another lane's (RDMANY_LANES_AHEAD): where the ring holds
				 * the sender back when it fills (end-to-end flow control), so that a lane kept
				 * waiting does not stop its sender */
	/* Set by the caller after the open (the backend: its keep-alive's time-out, whether its keep-alive runs on
	 * this link or not); 0: the caller said nothing. */
	uint64_t peer_silence_ns;       /* how long this link's caller lets its peer be silent before it takes it for
					 * lost. A driver that must itself decide when a far end is gone (tblink_uc.c:
					 * a record that speaks against an armed pair) waits as long and no less, so
					 * that the two are one bound: nothing is taken for lost because it is late */
};

/* Called on each thread the backend starts for a link, at its start (backend_link.c: the helper thread), with what it
 * is ("helper") and its period in microseconds. NULL, the default: nothing is called. A link driver may set it in its
 * open, before the backend starts the thread, to adjust how the system schedules the threads that serve its links
 * (tb_link_macos.c: RDMANY_TB_QOS). */
extern void (*rdmany_link_thread_hook)(const char *role, unsigned period_us);

extern const struct rdmany_link_ops rdmany_link_sim;
extern const struct rdmany_link_ops rdmany_link_route_sim;      /* virtual links over simulated cables */
extern const struct rdmany_link_ops rdmany_link_stripe_sim;     /* several simulated lanes as one link */
extern const struct rdmany_link_ops rdmany_link_loop;           /* this end's own frames come back to it (link_loop.c) */
extern const struct rdmany_link_ops rdmany_link_uc_sim;         /* unreliable connected queue pairs of a simulated device (tblink_uc.c) */
extern const struct rdmany_link_ops rdmany_link_uc;             /* the same of a verbs device that is not ours: Apple's RDMA over
						 * Thunderbolt 5 on macOS, any such device on Linux (tblink_uc.c) */
/* tblink_uc.c: an end that runs a cable over its rings says so on the meeting of the link over the device's RDMA,
 * and hears a far end that runs that link (two ends set differently say so instead of waiting for each other).
 * NOT USED by the provider since 2026-12-01: a program opens only the transport it uses, and an end on the rings
 * opens no socket, file or thread for this (provider_macos.c); the far end's own line names the cause. Kept for
 * the link's scenarios until it is removed with them. */
struct tbu_other;
int rdmany_link_uc_other_open(const char *key, uint32_t port, uint32_t peer_port, const char *how, const char *tag, const char *name,
		      struct tbu_other **out);
int rdmany_link_uc_other_poll(struct tbu_other *o);
int rdmany_link_uc_other_watch(struct tbu_other *o);
void rdmany_link_uc_other_close(struct tbu_other *o);

#ifdef __linux__
extern const struct rdmany_link_ops rdmany_link_tb_linux;          /* the rdmany_tb kernel module (or its emulation): rings driven by the process */
extern const struct rdmany_link_ops rdmany_link_route_tb_linux;    /* virtual links over that module's cables */
extern const struct rdmany_link_ops rdmany_link_stripe_tb_linux;   /* the ring pairs of a cable (and several cables) as one link */
#endif
#ifdef __APPLE__
extern const struct rdmany_link_ops rdmany_link_tb_macos;
extern const struct rdmany_link_ops rdmany_link_route_tb_macos;     /* virtual links over the kernel extension's cables */
extern const struct rdmany_link_ops rdmany_link_stripe_tb_macos;    /* the two ring pairs of a cable (channels 0 and 1) as one link */
#endif

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_LINK_H */
