// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * tb_link_macos.c - macOS frame link (rdmany/link.h) over a Thunderbolt cable
 * to another host, through the kernel extension rdmany_tb
 * (phy/thunderbolt/macos/user/rdmany_tb-macos-abi.h, interface 4). The open path is
 * tbk4_open, at the end of the file.
 *
 * One link per cable to another host (one RTBM_CLASS_LANE0 service each;
 * RTBM_CLASS_LANE1 for the cable's second ring pair, taken when a claim of
 * the first finds another owner). The two
 * ends agree without talking: the Thunderbolt family publishes, on each Mac,
 * this controller's domain UUID and the other host's, so both ends can
 *   - order their cables alike (by the pair of UUIDs): the n-th link is the
 *     same cable on both Macs, whichever port it is plugged in;
 *   - number the ends: the lower UUID is port 1, the other port 2;
 *   - name the cable (a hash of the pair) for the GID.
 * The transmit path asks for the first free wire hop from 8 up, as Apple's
 * Thunderbolt IP driver does (which holds 8, so ours is 9 on both Macs); the
 * receive path is opened on the same hop as the transmit path, on the
 * assumption that the other end got the same one. RDMANY_TB_HOP (ask for a
 * given transmit hop) and RDMANY_TB_PEER_HOP override that.
 *
 * A link named "<cable>@<hop>" is one ring pair of that cable on that wire
 * hop both ways, whatever the two variables say (as in tb_link_linux.c):
 * several ring pairs on one cable, one per name, as link_stripe.c opens
 * them (its default lane list "-,11": the plain link, then "<cable>@11").
 * The extension gives a cable two services, one per ring pair: channels 0
 * and 1 (RTBM_CLASS_LANE0 and RTBM_CLASS_LANE1). A named ring pair takes the cable's first service, or its second when the
 * first is taken (by this process's other lane, as a rule); it is refused at
 * a position where a live link of this process holds another cable than the
 * one found there now (tbk_same_cable): a second lane never opens on another
 * cable than the first's. RDMANY_TB_SERVICE=2 opens the second service
 * alone, for a first trial of it.
 *
 * Two ways to move frames, RDMANY_TB_MODE:
 *   kernel  (default) one SEND call per burst; receive commands are completed
 *           and posted again by the extension, which logs every frame in
 *           shared memory: receiving costs no call. The extension learns of
 *           a frame through an interrupt and its work loop, 10 to 20 us
 *           after the controller has written it; so this driver also reads
 *           the receive ring's descriptors (a read-only map) and takes a
 *           frame as soon as the controller marks its descriptor done,
 *           without waiting for the extension's log ("early receive",
 *           RDMANY_TB_EARLY=0 turns it off). The extension's own handling
 *           goes on unchanged behind it.
 *   ring    the process drives both rings itself, as Apple's Thunderbolt 5
 *           RDMA does: it writes 16-byte descriptors and the ring's index
 *           register, and polls the descriptors the controller writes back.
 *           No call, no interrupt. Needs the extension's writable ring maps
 *           and buffer addresses, which it hands over once the peer is heard
 *           (below), and its trust ceiling at 2.
 *
 * A ring's register page must not be touched once the cable is gone: the
 * controller's register block is powered only while a cable is in Thunderbolt
 * mode, and an access to it when it is off is a system error or a reset of
 * the whole Mac (public Linux driver of this controller). In ring mode this
 * process stores into that page, so the driver asks IOKit to be told when the
 * link's service is terminated and stops storing from then on (`gone`). That
 * closes the hazard only as fast as the notice arrives. The extension also
 * removes this process's maps of the register pages itself at a lost link,
 * after clearing link_alive: a store caught in between is then a fault of
 * this process, not of the Mac. The tests before every store stay.
 *
 * The lane. Opening the service claims nothing; one CLAIM carries the
 * geometry (ring size, end-to-end flow control, wire hops, queue flags: the
 * variables below) and answers a fresh lane or one a previous owner left parked with the same
 * geometry ("adopted"). The extension hands a parked lane over only once the
 * frames its previous owner left pending have left, and answers "busy" until
 * then (and while a lane is being torn down). Those frames leave when the
 * peer's next process opens its end of the same wire hops, and that process
 * may wait for this one first (the stock reliable ping-pong's client brings
 * its queue pair up only once the server has answered): the open does not
 * wait for them. The link opens without its lane, sends and receives nothing,
 * and makes the claim again every 2 ms at its calls (tbk4_pending), for up to
 * RDMANY_TB_ADOPT_WAIT_MS. Every
 * mapping is made and removed by the extension (MAP, UNMAP). Until the peer
 * is heard the lane is quiet: one frame outstanding at most, and a burst of
 * several frames is not sent (the link answers -EAGAIN, "not now", as
 * tb_link_linux.c does). Kernel mode: SEND, the extension keeping that rule.
 * Ring mode: the extension writes the descriptors (POST) until it has heard
 * the peer; then UNLOCK with its two keys hands the descriptors and the
 * index registers over, and the ring mode above runs, this process writing
 * descriptors and index words itself. Ring mode needs the extension's trust
 * ceiling at 2. A testing build can ask for the eager claim instead
 * (RDMANY_TB_EAGER_CLAIM, below).
 *
 * Both use the extension's buffers: 1024 transmit slots and 512 receive slots
 * of 4 KiB. The first TBK_CTL slots of the transmit buffer carry single
 * frames (hello, acknowledgement); the rest is a circular area for bursts.
 *
 * Zero copy (ring mode, once the rings are handed over: until then a
 * registration answers -EAGAIN). The extension wires caller memory and
 * maps it for the controller (MEM_REG); a descriptor may then point straight
 * into it:
 *   - transmit (tx_raw): frames leave from the caller's memory; the caller
 *     waits (tx_done) until the controller has marked their descriptors done;
 *   - receive (rx_place): the backend names where the frames to come belong;
 *     every receive descriptor not yet given to the controller for those
 *     frames is pointed there instead of at its slot. Descriptors already
 *     given (the ring is kept full: up to ring - 1 frames ahead) keep their
 *     slot and those frames are copied by the backend. Fewer descriptors
 *     kept ahead (RDMANY_TB_RX_DEPTH) steer more of a message, at the price
 *     of fewer frames in flight.
 *     RDMANY_TB_RESTEER=N goes further and steers the descriptors that are
 *     already with the controller, from the N-th one beyond its position
 *     (it has read the addresses of the next ones: 32 is a good N here): their address is replaced, one 64-bit
 *     store each, by the frame's place in the caller's memory. The
 *     controller may have read the old address just before: both are
 *     mapped, so the frame lands in its slot or in place, and the driver
 *     must tell which. It writes 16 random-looking bytes at the frame's
 *     place before it changes the address; if they are still there when
 *     the frame is done, the frame is in the slot (which the driver never
 *     writes) and is copied as usual.
 * Every such address is checked against its registration before it is
 * written (the trust boundary below). A registration is never released while
 * a descriptor given to the controller points into it: the controller would
 * read or write unmapped addresses, which the Thunderbolt port's IOMMU turns
 * into a kernel panic. Released too early by the caller, it is kept until its
 * descriptors are done or the link closes (the extension stops the rings
 * before it releases anything); the system holds the pages meanwhile.
 *
 * A frame that arrives damaged is given back like any other and reported
 * damaged in its place (rx_next, -EBADMSG), as tb_link_linux.c does: in ring
 * mode its receive descriptor says CRC or buffer overrun; in kernel mode the
 * extension's log marks a completion with an error status (RTBM_LOG_ERROR:
 * the extension logs such a frame and posts its command again, kmed's
 * KMED_RXC_BAD). Stage R2 (backend_link.c) asks the peer to send it again;
 * stage R1 gives the link up there, as before. So this link has RDMANY_LINK_CAP_R2,
 * and tx_get honours tx_want (a unit sent again is never cut). Whether the
 * Thunderbolt family completes a damaged frame with an error status at all,
 * or drops it, is not known (the extension's NOTES.md 6). A frame dropped is
 * a gap in the burst sequence, which stage R2 makes good the same way.
 *
 * The suite's build only (RDMANY_TESTING: rdmany/engine/Makefile; a library built to
 * be used has none of these switches): faults on the frames that reach this
 * end over a real cable, for the hardware tests of stage R2, and the eager
 * claim, for A/B runs.
 *   RDMANY_TB_LINK_DAMAGE=<list>  the frames named are reported damaged
 *   RDMANY_TB_LINK_DROP=<list>    the frames named are never handed out
 * The lists are rdmany/link_fault.h's, counted over every link of this driver
 * in the process. Both act on a frame that has arrived and whose place is
 * taken (its descriptor given back, or its log entry read), never on the
 * sending side, where a skipped descriptor or index store would put the ring
 * and the controller out of step. The Linux link's real cable takes the same
 * names.
 *   RDMANY_TB_EAGER_CLAIM=1  the claim carries RTBM_CLAIM_EAGER: everything
 *                         granted at the claim, no quiet stage, and the lane
 *                         torn down at the close whatever is pending; ring
 *                         mode takes the rings at the open (tbk4_ring_eager),
 *                         and RDMANY_TB_RX_DEPTH applies. The B side of an
 *                         A/B run against the quiet stage
 *
 *   RDMANY_DEVICES=0,1   links to use, by position in the common order
 *   RDMANY_TB_RING=N     ring size (default 256). The receive window is the
 *                         receive descriptors given to the controller less 8:
 *                         N - 9 frames on a ring given all but one, fewer on
 *                         a ring given fewer (tbk_set_window). Ring mode takes
 *                         16 to 512 (descriptor i is receive slot i, and the
 *                         receive buffer has 512 slots: RTBM_RING_MAX_RING,
 *                         RTBM_RX_SLOTS); a value outside is replaced by 256,
 *                         with a line. 512 gives a window of 503 frames and up
 *                         to 511 transmit frames in flight. Kernel mode takes
 *                         up to 4095 (RTBM_RING_MAX_KMED), of which the extension
 *                         keeps at most 512 receive commands (its slots)
 *   RDMANY_TB_E2E=0..3   the controller's end-to-end flow control: bit 0 on
 *                         the transmit ring, bit 1 on the receive ring
 *                         (default 3). It is the hardware's protection
 *                         against loss: a receive ring that runs empty for
 *                         an instant otherwise drops frames (1.5 % of them
 *                         in a stream at full rate, measured). It must be in
 *                         the ring's control word when the ring is enabled
 *                         (USB4 host interface, public Linux driver of this
 *                         controller): the extension passes it to the
 *                         family before the rings start, and ring mode
 *                         checks the control words it reads back.
 *   RDMANY_TB_RX_DEPTH=N ring mode: receive descriptors kept with the
 *                         controller (default ring - 1; 48 at least). The
 *                         controller's flow control lets that many frames be
 *                         in flight; a placement (zero copy) steers the
 *                         frames beyond them. Only under the eager claim
 *                         (RDMANY_TB_EAGER_CLAIM=1, a testing build;
 *                         otherwise the extension gives the receive ring all
 *                         its descriptors at the claim)
 *   RDMANY_TB_QFLAGS=T,R queue flags (default 4,0 in kernel mode, 8,8 in
 *                         ring mode: 8 is the family's "driven from outside")
 *   RDMANY_TB_IDXCHECK=1 ring mode: what a load of the index word returns.
 *                         One register load after every store of it (it costs
 *                         time), checked, summed up at close (2: stop at the
 *                         first anomaly). A measurement, not a mode for use
 *   RDMANY_TB_RX_LAZY=N  ring mode: quiet polls after which the receive
 *                         descriptors held back (15 at most) go back to the
 *                         controller (default 64; 0: at the first quiet poll)
 *   RDMANY_TB_RX_AFTER_TX=0|1  ring mode: they also go back at the first
 *                         quiet poll after this link has sent (default 1):
 *                         the thread has answered and waits, at whatever rate
 *                         it polls (tbk_rx_next); 0: after RDMANY_TB_RX_LAZY
 *                         quiet polls only, as before
 *   RDMANY_TB_PROBE_LOADS=1  ring mode: once the rings are this process's,
 *                         the cost of one load from the receive descriptor
 *                         ring, the status page and the process's memory, in
 *                         one line (a measurement: tbk_probe_loads)
 *   RDMANY_LANES_STATS=1   ring mode: the receive counts at the close (frames,
 *                         empty polls, the give-backs and why), as with
 *                         RDMANY_DEBUG=1
 * What this link advises a striped link over it (the lanes by default, its
 * own data on the home lane, the polling of quiet lanes, frames copied out
 * ahead of their turn) is in tbk_advise.
 *   RDMANY_TB_ADOPT_WAIT_MS=N  how long a link waits for its lane while the
 *                         claim answers busy (default 5000, counted from the
 *                         open; 0: the open fails at once, EBUSY). The link is
 *                         open meanwhile, sends and receives nothing, and
 *                         makes the claim again every 2 ms at its calls (the
 *                         application's polls, the helper's passes); past N ms
 *                         it is given up, with its line: rx_next and tx_ctl
 *                         answer -ENOLINK from then on (link.h: given up
 *                         without having ever carried a frame), which a striped
 *                         link reads as a lane to let go when it is not its
 *                         first, and which its user otherwise takes as -EIO.
 *                         The extension tears a parked lane
 *                         down over frames that have not moved for
 *                         RTBM_PARK_TEARDOWN_MS, so a claim made after that
 *                         gets a fresh lane within the default bound. As
 *                         tb_link_linux.c does
 *   RDMANY_TB_KEEP=1     off by default: the claim carries
 *                         RTBM_CLAIM_KEEP, and the link sets RDMANY_LINK_CAP_KEEPS_RX,
 *                         so that the backend's hello says to the peer that
 *                         this end keeps its receive ring (TB_F_KEEPS_RX).
 *                         At this owner's release the lane
 *                         is kept even with nothing pending (rings, wire
 *                         hops and paths; parked, the extension giving back
 *                         unread what arrives), and the next claim of the
 *                         same geometry adopts it instead of making rings
 *                         anew. What it costs: a kept lane holds its rings,
 *                         its two wire hops and its buffers (4 MiB transmit,
 *                         2 MiB receive, mapped for the controller) until a
 *                         claim adopts it, the cable is replugged or the
 *                         link lost, the Mac sleeps, an administrator tears
 *                         it down (TEARDOWN), or, once drained, a claim with
 *                         RDMANY_TB_REMAKE=1 takes it down. Refused with
 *                         RDMANY_TB_EAGER_CLAIM=1 (the extension refuses a
 *                         kept lane under RTBM_CLAIM_EAGER). The two ends
 *                         of a cable must agree: toward an AMD host both
 *                         ends keep, or neither, for when one end kept its
 *                         lane and the other made its rings anew the link
 *                         stalled (seen on an AMD host). The Linux module
 *                         makes a kept lane's transmit ring anew at its
 *                         adoption unless the peer said it keeps its
 *                         receive ring;
 *                         a known limit: it decides at the adoption from
 *                         the previous exchange's word, so a peer that
 *                         keeps without having said so yet (a first
 *                         exchange) can still meet a transmit ring made
 *                         anew toward its kept ring. Set keep on
 *                         both ends toward an AMD host together. The peer's
 *                         own word reaches this link through no call: the
 *                         extension has no use for it yet (peer_keeps_rx
 *                         is left empty)
 *   RDMANY_TB_REMAKE=1   the claim carries RTBM_CLAIM_REMAKE: a parked lane
 *                         nobody owns that has drained (a kept one, as a
 *                         rule) is taken down and a fresh lane made, instead
 *                         of being adopted. The extension refuses it while
 *                         that lane has transmit frames pending (only an
 *                         administrator's TEARDOWN takes it down then)
 *
 * Performance switches, each off by default (unset is today's behaviour):
 *   RDMANY_TB_QOS=ui|rt|rt+app|off  how the system schedules the threads
 *                         that poll this driver's links (tbq_*):
 *                         ui      user-interactive quality of service
 *                                 (pthread_set_qos_class_self_np) on every
 *                                 thread that polls a link, at its first poll
 *                                 (the application's threads inside
 *                                 ibv_poll_cq and ibv_post_send, through the
 *                                 backend's progress; a relay thread of
 *                                 link_route.c), and on the backend's helper
 *                                 thread at its start (rdmany_link_thread_hook);
 *                         rt      the helper thread, the library's own and
 *                                 asleep between its passes, gets a time
 *                                 constraint instead (thread_policy_set,
 *                                 THREAD_TIME_CONSTRAINT_POLICY: period its
 *                                 RDMANY_TB_HELPER_US, 200 us at least;
 *                                 computation 100 us; constraint 200 us;
 *                                 preemptible); the application's threads get
 *                                 user-interactive as with ui;
 *                         rt+app  rt, and the application's polling threads
 *                                 get a time constraint too (period 0, the
 *                                 same computation and constraint). Only for
 *                                 a thread that blocks between messages: one
 *                                 that polls without a pause trips the
 *                                 system's real-time fail-safe after about a
 *                                 second without blocking and is demoted for
 *                                 a while
 *                         A refused time constraint falls back to
 *                         user-interactive. The helper thread says in one line
 *                         what it got, at the endpoint's open (the link's open
 *                         says it when RDMANY_TB_HELPER_US=0); a refusal on an
 *                         application's thread is said once. Undone: the
 *                         helper ends with its endpoint; an application's
 *                         thread gets its earlier class, or the standard
 *                         policy, back when it closes the last link of this
 *                         driver; one that closes none keeps it until it ends.
 *                         RDMANY_QOS (transport.c) sets a class on the
 *                         application's threads alone: set one or the other
 *   RDMANY_TB_KEEP_FRAME_US=N  a frame leaves toward the peer at least every
 *                         N us while the owner polls: the backend sends an
 *                         acknowledgement (32 bytes) when nothing else left
 *                         for N us (struct rdmany_link_end keep_frame_us, backend_link.c
 *                         tb_keepawake; the Linux link asks 400 us on AMD).
 *                         Under the striped link it goes on every lane.
 *                         Default 50 (TBK_KEEP_FRAME_DFLT); 0 turns it off.
 *                         Only while the owner polls: a process asleep on a
 *                         completion channel, or one that sleeps between its
 *                         polls, sends nothing for it (the backend's gate).
 *                         Measured on 2026-11-30, 8 B one way after 1 ms
 *                         idle, the gap polled, without and at 50 us: two M1
 *                         Mac minis 4.29 and 2.85 us in ring mode (back to
 *                         back 2.85), 10.71 and 4.58 kernel-mediated (5.21);
 *                         a MacBook Pro M5 Max to an M1 9.42 and 5.33 (3.77),
 *                         13.96 and 5.42 (6.44); the M5 toward an AMD host
 *                         7.63 and 5.92 (ring), 7.56 and 5.58. Cost: no change
 *                         in either end's CPU time over a polled run (the AMD
 *                         host's receiving thread and its interrupts too),
 *                         one 32-byte frame per period on the cable (about
 *                         0.6 MB/s at 50 us)
 *   RDMANY_TB_KEEP_WARM_MBPS=M  M megabytes a second kept flowing toward the
 *                         peer while the owner polls, in whole 4 KiB frames the
 *                         peer takes for acknowledgements (keep_warm_mbps)
 *   RDMANY_TB_KEEP_WRITE_US=N, RDMANY_TB_KEEP_READ_US=N  ring mode, once the
 *                         rings are this process's: at an empty poll, when N
 *                         us have passed since the last one, a store of the
 *                         receive ring's index word (the descriptors waiting to
 *                         go back, or its present value: the one access the
 *                         extension's REGS statement allows), or a load of it
 *                         (tbk_keep_tick). On Linux writes keep an AMD host
 *                         interface awake and reads an Intel one; on a Mac
 *                         nothing is known. The lanes of one host interface
 *                         share a keeper (struct rdmany_link_end keeper): under the striped
 *                         link one of them makes the accesses. Kernel mode has
 *                         no register this process may touch: frames only,
 *                         said in a line
 * The keepers' line says what was asked; RDMANY_DEBUG=1 adds their counts at
 * the close (the backend counts its frames).
 */
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef RDMANY_TESTING
#include "rdmany/link_fault.h"
#endif
#include "rdmany/link.h"
#include "rdmany_tb-macos-abi.h"
#include "tb_link_macos_scan.h"

#ifdef RDMANY_TESTING
/* The suite's build only: RDMANY_TB_LINK_DAMAGE and RDMANY_TB_LINK_DROP (the file's head), read at the first open,
 * counted over all the links of this driver in the process (tbk_rx_next). */
static struct tbf g_tbk_damage, g_tbk_drop;
static pthread_once_t g_tbk_faults_once = PTHREAD_ONCE_INIT;

static void tbk_faults_read(void)
{
	tbf_parse(&g_tbk_damage, "RDMANY_TB_LINK_DAMAGE");
	tbf_parse(&g_tbk_drop, "RDMANY_TB_LINK_DROP");
	if (g_tbk_damage.on || g_tbk_drop.on)
		fprintf(stderr, "rdmany: tb: the suite's faults on the frames received over a real cable:%s%s%s%s (test build)\n",
			g_tbk_damage.on ? " RDMANY_TB_LINK_DAMAGE=" : "", g_tbk_damage.on ? getenv("RDMANY_TB_LINK_DAMAGE") : "",
			g_tbk_drop.on ? " RDMANY_TB_LINK_DROP=" : "", g_tbk_drop.on ? getenv("RDMANY_TB_LINK_DROP") : "");
}
#endif

#define TBK_MAX_LINKS   8
#define TBK_NAME_MAX    64      /* a device name the provider gives a cable (rdmany_link_tb_macos_name), its terminator included */
#define TBK_CTL         16u                     /* transmit slots for single frames */
#define TBK_DATA        (RTBM_TX_SLOTS - TBK_CTL) /* transmit slots of the burst area */
/* Bursts handed over and not yet done: at most fifo_cap of them, 256 as always on a ring of up to 257, the ring's size
 * above (ring mode at 512: as many bursts in flight as descriptors), never more than the array (tbk_fifo_cap) */
#define TBK_FIFO        1024u
#define TBK_FIFO_DFLT   256u
#define TBK_MAX_REGS    24
#define TBK_BURST       (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME)
/* Ring pairs per cable the stripe opens when its lane list is not set (struct rdmany_link_end lanes_dflt): two. The peer's lane
 * word decides what is used (lanes by peer, rdmany-engine-next 8851935): a second lane is held only where an end's
 * rings add (TB_F_RINGS_ADD: an AMD host), so toward another Mac it is let go before anything crosses it, and toward
 * an AMD host the Mac holds it for the peer to send on while this end's own data stays on the first (RDMANY_LINK_CAP_RATE_
 * SHARED, tbk_advise). From 2026-11-29 the default was one lane while that decision did not exist: between two Macs
 * two lanes gave nothing, from an AMD host into a Mac x1.92 at 1 MiB. RDMANY_LANES=- asks for one */
#define TBK_LANES_DFLT  2u
#define TBK_KEEP_FRAME_DFLT 50u /* us: RDMANY_TB_KEEP_FRAME_US unset (the file's head says what it was measured to gain) */
#define TBK_POLL_EVERY  8u      /* struct rdmany_link_end rx_poll_every (tbk_advise) */
#define TBK_RX_AHEAD    256u    /* struct rdmany_link_end rx_ahead, ring mode (tbk_advise): a second ring's depth, 1 MiB a lane */
#define TBK_BAD_SAID    8u      /* damaged frames said one by one; the others are counted (the count at the close) */
/* A link open without its lane (struct tbk pend4, tbk4_pending) */
#define TBK_PEND_NONE   0       /* the lane is the link's */
#define TBK_PEND_WAIT   1       /* the claim answered busy: made again at the link's calls */
/* given up before its lane carried a frame either way: rx_next and tx_ctl answer -ENOLINK, tx_get no space, the others
 * nothing or an error, at every call from then on, and none touches the lane's maps (some may never have been made) */
#define TBK_PEND_DEAD   2
#define TBK_PEND_EVERY_NS 2000000ull    /* one claim every 2 ms at most, whoever calls */

/* descriptor word (ring mode): the public host-interface layout */
#define TBK_D_LEN(w)    ((w) & 0xFFFu)
#define TBK_D_EOF(c)    ((uint32_t)(c) << 12)
#define TBK_D_SOF(c)    ((uint32_t)(c) << 16)
#define TBK_D_CRC       (1u << 20)              /* receive write-back: CRC error */
#define TBK_D_DONE      (1u << 21)              /* set by the controller */
#define TBK_D_POSTED    (1u << 22)              /* set by software; on a receive write-back: buffer overrun */
/* The index word of a ring's register page, at +0x08: the transmit producer
 * is its upper half, the receive consumer its lower half; the other half is
 * the controller's own index. On this controller family Apple's driver writes
 * the whole word, 32 bits, with the controller's half as 0 (the controller
 * keeps its half: read back after a write). A 16-bit store to +0x08 is an
 * access that driver never makes here, and the bus refuses it: two panics on
 * 2026-11-28 ("LLC Bus error ... cmd ncwr"). */
#define TBK_REG_INDEX   0x08u

struct tbk_desc {
	uint64_t addr;
	uint32_t word;
	uint32_t zero;
};

/* Load-load order at the first sight of a done mark. The controller writes a frame, then its descriptor; a CPU that
 * reorders loads (arm64) may satisfy a load of the frame's bytes, or of the descriptor's other words, before the load
 * that saw the mark, and read what was there before. One barrier once a done mark has been seen, before anything it
 * covers is read; a poll that finds nothing pays none. arm64: Linux's dma_rmb() (dmb oshld: the loads before it are
 * ordered before the loads after it for every observer of the outer shareable domain, the controller included; dmb
 * ishld, an acquire fence, names the inner domain only). x86 keeps loads in order: only the compiler is held back. The
 * transmit side's store fences (rdmany_arch_fence) are another matter and stay as they are. */
static inline void tbk_rmb(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
	__asm__ volatile("" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* The extension's sizes as this file uses them: a slot is a frame, the receive log's entries are counted modulo a power
 * of two, the status page and its log fit the page mapped. */
_Static_assert(RTBM_FRAME == RDMANY_LINK_FRAME && RTBM_TX_BYTES == RTBM_TX_SLOTS * RTBM_FRAME &&
	       RTBM_RX_BYTES == RTBM_RX_SLOTS * RTBM_FRAME && (RTBM_RX_LOG & (RTBM_RX_LOG - 1)) == 0 &&
	       RTBM_RX_LOG_OFFSET + RTBM_RX_LOG * 4 <= RTBM_STATUS_BYTES && TBK_REG_INDEX == RTBM_INDEX_OFFSET,
	       "the extension's sizes");
_Static_assert(sizeof(struct tbk_desc) == 16 && TBK_BURST <= RTBM_POST_MAX && RTBM_MEM_TYPES <= 32 &&
	       RTBM_ST_LEAKED == 9 && RTBM_RING_MAX_RING <= RTBM_RX_SLOTS, "interface 4 in this file");
#define TBK4_REGS_MIN   0x18u   /* a register page holds at least the words this file touches: +0x08, +0x10, +0x14 */

struct tbk_reg {                        /* caller memory the extension mapped for the controller */
	uint8_t *va;                    /* whole pages; len 0: free entry */
	size_t len;
	uint64_t iova, id;
	uint32_t uses;                  /* registrations by the backend; 0 with len: kept for its descriptors */
	uint32_t pending;               /* descriptors given to the controller that point into it */
	int rx;
};

/* RDMANY_TB_IDXCHECK: what the loads of one ring's index word returned (tbk_idx_check) */
struct tbk_idx {
	uint64_t loads;
	uint64_t sw_ok, sw_bad;                 /* the software half read back as stored, or not */
	uint64_t win_in, win_out;               /* the controller's half inside the window, or not */
	uint64_t ahead_n, behind_n;             /* loads where `ahead`, `behind` was not 0 */
	uint32_t ahead_max, behind_max;
	uint32_t bad_stored, bad_loaded;        /* the first software-half mismatch: the word stored, the word loaded */
	uint32_t out_idx, out_old, out_new;     /* the first index outside the window, and the window then */
};

struct tbk_cand {
	io_service_t service;
	char key[80];           /* lower UUID | higher UUID */
	uint32_t port, cable_id;
};

struct tbk {
	struct rdmany_link_end l;
	io_connect_t conn;
	int ring_mode, verbose;
	int via4;                       /* frames through the extension: 1 kernel mode, sent by SEND under its rules; 2 ring
					 * mode before the unlock, the extension writes the descriptors (POST); 0: ring mode
					 * after the unlock, this process drives the rings */
	int channel;                    /* which of the cable's services this link holds: 0, or 1 */
	char name[TBK_NAME_MAX];        /* the device a user knows the cable by, for the lines a user reads (tbk_name_of) */
	unsigned e2e;
	uint32_t ring, rx_slots;
	uint8_t *txb, *rxb;
	const volatile struct rtbm_status *st;  /* the status page (read-only) */
	uint32_t *log;

	/* transmit slots */
	uint64_t sub;                   /* frames submitted */
	uint64_t sub_open;              /* sub when the link opened (an adopted kernel-mediated lane starts above 0) */
	uint64_t done;                  /* frames completed (ring mode: counted here) */
	uint64_t ctl_due[TBK_CTL];      /* a single-frame slot is free once `done` reaches this */
	uint64_t head, tail;            /* burst area, in slots, never wrapping */
	struct { uint64_t end, due; } fifo[TBK_FIFO];
	unsigned fifo_h, fifo_n, fifo_cap;
	uint8_t *cur;                   /* the burst handed out by tx_get */
	uint32_t want;                  /* frames the next tx_get must offer at least (tx_want: a unit sent again); 0: any */
	uint64_t st_bad;                /* frames that came damaged (rx_next -EBADMSG) */

	/* receive */
	uint64_t rd;                    /* kernel mode: frames read */
	int rx_started;                 /* kernel mode: first rx_next resynced past pre-poll keep-frames */
	const volatile struct tbk_desc *erd;    /* kernel mode: the receive ring's descriptors, read-only (early receive) */
	uint64_t slot_addr[RTBM_RX_SLOTS];      /* device address of each receive slot, as the extension's commands map them */
	uint32_t last_slot;
	uint64_t st_early, st_logged;
	/* RDMANY_TB_EARLY_CHECK=1: every early frame is compared with the extension's log once it is there */
	int early_check;
	uint64_t chk_next;              /* next early frame to compare */
	uint32_t chk[RTBM_RX_LOG];      /* what the ring said: RTBM_LOG_ENTRY form */
	unsigned chk_bad;

	/* the link's service went away (cable pulled, other host restarted): no register access any more */
	int gone;                       /* written by the notification thread, read with __atomic builtins */
	IONotificationPortRef note_port;
	io_object_t note;

	/* ring mode */
	volatile struct tbk_desc *txd, *rxd;
	volatile uint8_t *txr, *rxr;
	uint64_t tx_iova, rx_iova, tx_iova_end, rx_iova_end;   /* the device-address ranges the extension mapped */
	uint32_t tx_head, tx_tail, rx_head, rx_tail, rx_bell;
	uint32_t rx_lazy, rx_idle;      /* quiet polls to wait before a give-back (RDMANY_TB_RX_LAZY); quiet polls so far */
	int rx_after_tx;                /* RDMANY_TB_RX_AFTER_TX: a give-back at the first quiet poll after a send */
	int rx_sent;                    /* this link sent since it last handed a frame out */
	uint64_t st_rx_bell;            /* writes of the receive ring's index register */
	uint64_t st_rx_empty;           /* ring mode: polls that found nothing */
	uint64_t st_bell_tx, st_bell_lazy, st_bell_batch;      /* give-backs: after a send, after quiet polls, by 16 */
	int stats;                      /* RDMANY_LANES_STATS=1: the receive counts at the close */
	/* keeping the path awake by a register access at an empty poll (RDMANY_TB_KEEP_WRITE_US, _READ_US; tbk_keeper) */
	uint64_t ka_ticks, ka_last;     /* period, last access: mach_absolute_time units; ka_ticks 0: no access */
	int ka_write, ka_read;
	uint64_t st_ka_write, st_ka_read, st_ka_giveback;
	int tbq_counted;                /* counted in tbq_links (RDMANY_TB_QOS: the last close gives a thread its class back) */
	/* RDMANY_TB_IDXCHECK (ring mode): a load of the index word after each store of it */
	int idx_check;                  /* tested at each store: 0 off (or mode 2 stopped), 1, 2 */
	int idx_mode, idx_said;         /* the mode asked; anomaly lines printed */
	struct tbk_idx idx[2];          /* 0: transmit ring, 1: receive ring */

	/* zero copy (ring mode) */
	struct tbk_reg regs[TBK_MAX_REGS];
	struct tbk_reg *tx_dreg[RTBM_RX_SLOTS]; /* transmit descriptor -> the registration it points into, or NULL */
	struct tbk_reg *rx_dreg[RTBM_RX_SLOTS];
	uint8_t *rx_dva[RTBM_RX_SLOTS];         /* receive descriptor -> where its frame lands in caller memory, or NULL: its slot */
	uint8_t rx_guess[RTBM_RX_SLOTS];        /* that descriptor was steered while with the controller: slot or place, to be told */
	int resteer;                            /* RDMANY_TB_RESTEER */
	uint64_t nonce[2];
	uint64_t st_rx_resteered, st_rx_missed;
	uint64_t rx_count, rx_posted;           /* frames handed out; receive descriptors given to the controller, ever */
	uint8_t *place_va;                      /* frames place_first .. + place_n - 1 belong at place_va + i * RDMANY_LINK_FRAME */
	uint64_t place_first;
	uint32_t place_n;
	struct tbk_reg *place_reg;
	uint64_t st_tx_direct, st_rx_steered;

	/* the lane as the extension holds it (via4 is beside ring_mode) */
	int heard4;                           /* via4 2: the peer was heard (a clean frame, or a POST said so): unlock next */
	int adopted4, eager4;                   /* the claim answered an adopted lane; it carried RTBM_CLAIM_EAGER */
	int keep4, remake4;                     /* the claim carried RTBM_CLAIM_KEEP (RDMANY_TB_KEEP), RTBM_CLAIM_REMAKE */
	uint32_t maps4;                         /* bit per RTBM_MEM_* type this link has mapped (MAP) */
	uint64_t st_posts4, st_unlocks4;        /* POST calls; UNLOCK tries before the hand-over */
	/* the claim answered busy at the open: the link is open without its lane and makes the claim again at its calls
	 * (tbk4_defer, tbk4_pending) */
	int pend4;                              /* TBK_PEND_*: 0 the lane is the link's */
	struct rtbm_claim pend_cl;              /* the claim, as made at the open */
	uint64_t pend_since, pend_next, pend_wait;      /* CLOCK_MONOTONIC, ns: the open, the next try, the bound */

	/* the cable this link holds, while it is open, for the check of a later lane (tbk_hold) */
	int held;                               /* in the list (tbk_held) */
	int held_idx;                           /* its position in the common order */
	char held_key[80];                      /* its identity: the pair of domain UUIDs (struct tbk_cand key) */
	struct tbk *held_next;
};

/* the open path, and the steps of the data path that go through the extension's calls (end of the file) */
static int tbk4_open(struct tbk *k, const char *spec, const struct tbk_cand *cand);
static int tbk4_submit(struct tbk *k, uint32_t slot, uint32_t frames, size_t len);
static int tbk4_rx_quiet(struct tbk *k, const uint8_t **data, uint32_t *len);
static int tbk4_unlock(struct tbk *k);
static void tbk4_before_close(struct tbk *k);
static int tbk4_pending(struct tbk *k);

/* ---- finding the links ---------------------------------------------------------------- */

static int uuid_prop(io_registry_entry_t e, char *out, size_t n)
{
	CFTypeRef v = IORegistryEntryCreateCFProperty(e, CFSTR("Domain UUID"), kCFAllocatorDefault, 0);
	int ok = v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, out, (CFIndex)n, kCFStringEncodingASCII);
	if (v)
		CFRelease(v);
	return ok ? 0 : -1;
}

/* The UUID of this Mac's controller above a link: the local node is a child of the controller. */
static int local_uuid(io_service_t link, char *out, size_t n)
{
	io_registry_entry_t e = link, parent;
	int rc = -1;

	IOObjectRetain(e);
	for (int depth = 0; depth < 8 && rc; depth++) {
		if (IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent) != KERN_SUCCESS)
			break;
		IOObjectRelease(e);
		e = parent;
		if (!IOObjectConformsTo(e, "IOThunderboltController"))
			continue;
		io_iterator_t it;
		if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it) != KERN_SUCCESS)
			break;
		io_registry_entry_t c;
		while ((c = IOIteratorNext(it))) {
			if (rc && IOObjectConformsTo(c, "IOThunderboltLocalNode"))
				rc = uuid_prop(c, out, n);
			IOObjectRelease(c);
		}
		IOObjectRelease(it);
		break;
	}
	IOObjectRelease(e);
	return rc;
}

static int cand_cmp(const void *a, const void *b)
{
	return strcmp(((const struct tbk_cand *)a)->key, ((const struct tbk_cand *)b)->key);
}

/* Every cable to another host whose channel 0 the extension serves (RTBM_CLASS_LANE0), in the order both ends
 * compute. The services are retained. */
static int tbk_scan(struct tbk_cand *c, int max)
{
	io_iterator_t it;
	io_service_t s;
	int n = 0;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE0), &it) != KERN_SUCCESS)
		return 0;
	while ((s = IOIteratorNext(it))) {
		char local[40] = "", remote[40] = "";
		io_registry_entry_t xd = 0;
		int ok = n < max && IORegistryEntryGetParentEntry(s, kIOServicePlane, &xd) == KERN_SUCCESS &&
			 uuid_prop(xd, remote, sizeof(remote)) == 0 && local_uuid(s, local, sizeof(local)) == 0 &&
			 strcmp(local, remote) != 0;
		if (xd)
			IOObjectRelease(xd);
		if (!ok) {
			IOObjectRelease(s);
			continue;
		}
		int low = strcmp(local, remote) < 0;
		snprintf(c[n].key, sizeof(c[n].key), "%s|%s", low ? local : remote, low ? remote : local);
		uint32_t h = 2166136261u;
		for (const char *p = c[n].key; *p; p++)
			h = (h ^ (uint8_t)*p) * 16777619u;
		c[n].service = s;
		c[n].port = low ? 1 : 2;
		c[n].cable_id = (h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFF;
		n++;
	}
	IOObjectRelease(it);
	qsort(c, (size_t)n, sizeof(*c), cand_cmp);
	return n;
}

static int tbk_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	struct tbk_cand c[TBK_MAX_LINKS];
	int found = tbk_scan(c, TBK_MAX_LINKS), n = 0;
	const char *list = getenv("RDMANY_DEVICES");

	for (int i = 0; i < found; i++)
		IOObjectRelease(c[i].service);
	if (list && *list) {
		while (*list && n < max) {
			char *end;
			long k = strtol(list, &end, 0);
			if (end == list)
				break;
			if (k >= 0 && k < found)
				snprintf(specs[n++], RDMANY_SPEC_MAX, "%ld", k);
			list = *end == ',' ? end + 1 : end;
		}
		return n;
	}
	for (int i = 0; i < found && n < max; i++)
		snprintf(specs[n++], RDMANY_SPEC_MAX, "%d", i);
	return n;
}

/* ---- the extension ------------------------------------------------------------------- */

/* The service of class `cls` of the same cable as `first` (a sibling under the same link object), retained; 0 when
 * there is none: RTBM_CLASS_LANE1, the cable's second ring pair. */
static io_service_t tbk_sibling(io_service_t first, const char *cls)
{
	io_registry_entry_t xd = 0, c;
	io_iterator_t it = 0;
	io_service_t out = 0;

	if (IORegistryEntryGetParentEntry(first, kIOServicePlane, &xd) != KERN_SUCCESS)
		return 0;
	if (IORegistryEntryGetChildIterator(xd, kIOServicePlane, &it) == KERN_SUCCESS) {
		while ((c = IOIteratorNext(it))) {
			if (!out && IOObjectConformsTo(c, cls))
				out = c;
			else
				IOObjectRelease(c);
		}
		IOObjectRelease(it);
	}
	IOObjectRelease(xd);
	return out;
}

/* The cables as tbk_scan finds them, for a caller that must describe them before any link is opened (the provider's
 * device list: phy/thunderbolt/macos/user/tb_link_macos_scan.h). A walk of the I/O registry: nothing is opened, nothing of a cable
 * is touched. The key is the scan's own; the far end's UUID is the half of it that is not
 * this end's (port 1: this end's UUID is the lower, the first). */
_Static_assert(sizeof(((struct tbk_cand *)0)->key) <= TBLINK_KEXT_KEY_MAX, "the scan's key fits the caller's");
int rdmany_link_tb_macos_scan(struct rdmany_link_tb_macos_cable *out, int max)
{
	struct tbk_cand c[TBK_MAX_LINKS];
	int found = tbk_scan(c, TBK_MAX_LINKS), n = 0;

	for (int i = 0; i < found; i++) {
		if (out && n < max) {
			io_service_t second = tbk_sibling(c[i].service, RTBM_CLASS_LANE1);
			const char *bar = strchr(c[i].key, '|');

			memset(&out[n], 0, sizeof(out[n]));
			snprintf(out[n].key, sizeof(out[n].key), "%s", c[i].key);
			if (bar && c[i].port == 1)
				snprintf(out[n].peer, sizeof(out[n].peer), "%s", bar + 1);
			else if (bar)
				snprintf(out[n].peer, sizeof(out[n].peer), "%.*s", (int)(bar - c[i].key), c[i].key);
			out[n].index = (uint32_t)i;
			out[n].end = c[i].port;
			out[n].cable_id = c[i].cable_id;
			out[n].second = second ? 1u : 0u;
			if (second)
				IOObjectRelease(second);
			n++;
		}
		IOObjectRelease(c[i].service);
	}
	return n;
}

/* ---- the cables this process holds ------------------------------------------------------ */

/* A lane after the first (link_stripe.c opens "<cable>@<hop>" just after the plain "<cable>") finds its cable by
 * position, from a walk of the registry of its own: if the cables changed between the two walks (one unplugged,
 * another plugged), that position may name another cable, to another host, and the lane would claim a ring pair
 * there. So every open link of this process is listed with its position and its cable's identity (the pair of
 * domain UUIDs), and a named lane is refused at a position where a live link of this process holds another cable.
 * A link whose service is gone does not count: the cable it held is no longer there. */
static pthread_mutex_t tbk_held_lock = PTHREAD_MUTEX_INITIALIZER;
static struct tbk *tbk_held;

static void tbk_hold(struct tbk *k, int idx, const char *key)
{
	pthread_mutex_lock(&tbk_held_lock);
	k->held_idx = idx;
	snprintf(k->held_key, sizeof(k->held_key), "%s", key);
	k->held_next = tbk_held;
	tbk_held = k;
	k->held = 1;
	pthread_mutex_unlock(&tbk_held_lock);
}

static void tbk_unhold(struct tbk *k)
{
	if (!k->held)
		return;
	pthread_mutex_lock(&tbk_held_lock);
	for (struct tbk **p = &tbk_held; *p; p = &(*p)->held_next)
		if (*p == k) {
			*p = k->held_next;
			break;
		}
	k->held = 0;
	pthread_mutex_unlock(&tbk_held_lock);
}

/* 0, or -1 with a line: a live link of this process at position idx holds another cable than `key`. */
static int tbk_same_cable(const char *spec, int idx, const char *key)
{
	int other = 0;
	char held[80] = "";

	pthread_mutex_lock(&tbk_held_lock);
	for (struct tbk *h = tbk_held; h && !other; h = h->held_next)
		if (h->held_idx == idx && !__atomic_load_n(&h->gone, __ATOMIC_RELAXED) && strcmp(h->held_key, key)) {
			other = 1;
			snprintf(held, sizeof(held), "%s", h->held_key);
		}
	pthread_mutex_unlock(&tbk_held_lock);
	if (!other)
		return 0;
	fprintf(stderr, "rdmany: tb %s: position %d is now cable %s, and this process's link there holds cable %s (the cables "
		"changed between the two opens): this ring pair is refused, never opened on another cable\n", spec, idx, key, held);
	return -1;
}

/* 1: a live link of this process holds the ring pair on `channel` of this cable end (its key, this host's port on it)
 * already. A claim refused there is this process's own doing, not another process's (tbk4_taken). */
static int tbk_self_holds(const char *key, uint32_t port, int channel)
{
	int held = 0;

	pthread_mutex_lock(&tbk_held_lock);
	for (struct tbk *h = tbk_held; h && !held; h = h->held_next)
		held = h->channel == channel && h->l.port == port && !strcmp(h->held_key, key) &&
		       !__atomic_load_n(&h->gone, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&tbk_held_lock);
	return held;
}

/* ---- the names the provider gives the cables ------------------------------------------------ */

/* The device a user knows each cable by (the provider's: rdma_en<X> or rdmany<N>), as the provider's Darwin seam tells
 * it when it opens a cable (rdmany_sys_cable_open), so that the lines a user reads name that device, as the Linux link's
 * do. The Linux link has the name in what its glue hands it in the spec itself (a struct rdmany_link_tb_linux_dev: rc->name); this
 * link's spec is the cable's position alone ("<index>", "<index>@<hop>" for a lane), which the stripe, the route layer
 * and the glue's lists rely on, so the name comes by a call of its own (tb_link_macos_scan.h). Kept by the cable's
 * identity (its key and this host's end on it), never by its position, which may name another cable after a replug. A
 * link opened with no name told (the engine's own device list, the suites) is "cable <spec>". */
static pthread_mutex_t tbk_names_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	char key[80];                   /* as struct tbk_cand's; "" for an entry never used */
	uint32_t end;
	char name[TBK_NAME_MAX];
} tbk_names[2 * TBK_MAX_LINKS];         /* a cable from a Mac to itself is two ends of one key */
static unsigned tbk_names_next;         /* the entry a full table gives up next, in turn */

void rdmany_link_tb_macos_name(const char *key, uint32_t end, const char *name)
{
	unsigned n = sizeof(tbk_names) / sizeof(tbk_names[0]), i;

	if (!key || !*key || !name || !*name)
		return;
	pthread_mutex_lock(&tbk_names_lock);
	/* this cable end's entry, or the first never used (entries are never emptied, so the used ones come first) */
	for (i = 0; i < n && tbk_names[i].key[0] && (tbk_names[i].end != end || strcmp(tbk_names[i].key, key)); i++)
		;
	if (i == n)
		i = tbk_names_next++ % n;
	snprintf(tbk_names[i].key, sizeof(tbk_names[i].key), "%s", key);
	tbk_names[i].end = end;
	snprintf(tbk_names[i].name, sizeof(tbk_names[i].name), "%s", name);
	pthread_mutex_unlock(&tbk_names_lock);
}

/* The link's name for the lines a user reads: the one told for its cable end, or "cable <spec>". */
static void tbk_name_of(struct tbk *k, const struct tbk_cand *cand, const char *spec)
{
	unsigned n = sizeof(tbk_names) / sizeof(tbk_names[0]);

	snprintf(k->name, sizeof(k->name), "cable %s", spec);
	pthread_mutex_lock(&tbk_names_lock);
	for (unsigned i = 0; i < n && tbk_names[i].key[0]; i++)
		if (tbk_names[i].end == cand->port && !strcmp(tbk_names[i].key, cand->key)) {
			snprintf(k->name, sizeof(k->name), "%s", tbk_names[i].name);
			break;
		}
	pthread_mutex_unlock(&tbk_names_lock);
}

/* The link is gone, or going: IOKit said so, or the extension cleared link_alive in the status page (it does so
 * first of all at a lost link, at the sleep notice, at REVOKE_REGS and at the owner's close). */
static inline int tbk_dead(const struct tbk *k)
{
	return __builtin_expect(__atomic_load_n(&k->gone, __ATOMIC_RELAXED), 0) ||
	       __builtin_expect(k->st && !k->st->link_alive, 0);
}

/* The link is given up from here on, by this process: an address refused at the trust boundary, a call of the
 * extension that leaves the rings in a state this process must not hand to the controller. The same mark as a lost
 * link (`gone`): no further store into a ring or its register page, every call answers -EIO, which the backend reads
 * as the link gone (rdmany/link.h), and the close releases the lane as usual. */
static int tbk_give_up(struct tbk *k)
{
	__atomic_store_n(&k->gone, 1, __ATOMIC_SEQ_CST);
	return -EIO;
}

static kern_return_t tbk_call(struct tbk *k, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	return IOConnectCallScalarMethod(k->conn, sel, in, nin, out, out ? &nout : NULL);
}

static uint64_t env_u64(const char *name, uint64_t dflt)
{
	const char *v = getenv(name);
	return v && *v ? strtoull(v, NULL, 0) : dflt;
}

/* ---- how the system schedules the threads that poll the links (RDMANY_TB_QOS) --------------------------------
 *
 * The threads that poll a ring or wait for a completion of this driver:
 *   - the application's, inside the verbs calls: ibv_poll_cq and ibv_post_send reach the transport
 *     (rdmany_chan_poll_recv, rdmany_chan_send), whose progress (tb_progress, backend_link.c) polls the link (tbk_rx_next);
 *     a relay thread of link_route.c (RDMANY_ROUTE_RELAY) polls the cables it serves the same way. Handled at their
 *     first poll (tbq_app);
 *   - the backend's helper thread (tb_helper, backend_link.c), one per endpoint, asleep RDMANY_TB_HELPER_US between
 *     its passes, which applies what arrives while the application does not call and makes the provider's events
 *     (provider_macos.c); handled at its start through rdmany_link_thread_hook (tbq_engine).
 * No other thread of the library touches a link: the keep-alive and the keepers run inside the two kinds above, and
 * the queue that IOKit's notices arrive on (tbk4_attach) only marks a link gone.
 *
 * The time constraint, in the absolute-time units the policy takes (24 a microsecond on Apple silicon):
 *   period       the helper's own period (it sleeps that long between passes), 200 us at least; 0 for an
 *                application's thread (no period of its own: "no inherent periodicity", the policy's word)
 *   computation  100 us: a pass that finds nothing takes about a microsecond, one that applies a burst of 32 frames
 *                (128 KiB copied) some tens; more is preempted at the end of each 100 us and goes on after. The system
 *                takes 50 us to 50 ms here
 *   constraint   200 us: the pass done within that of its wake-up, twice the computation (a constraint below the
 *                computation is refused)
 *   preemptible  yes
 */
enum { TBQ_OFF = 0, TBQ_UI, TBQ_RT, TBQ_RT_APP };
#define TBQ_COMP_US     100u
#define TBQ_CONS_US     200u

static int tbq_mode;                    /* TBQ_*, set once at the first open (tbq_setup), before any poll */
static const char *tbq_word = "";       /* the variable as given */
static pthread_once_t tbq_once = PTHREAD_ONCE_INIT;
static _Atomic unsigned tbq_links;      /* links of this driver open (tbq_counted) */
static _Atomic int tbq_said_app;        /* a refusal on an application's thread has been said */
static __thread int tbq_seen;           /* this thread was handled: 1 the application's, 2 the engine's */
static __thread int tbq_mine;           /* what was changed on this thread here: 1 its class, 2 a time constraint */
static __thread qos_class_t tbq_old_class;
static __thread int tbq_old_rel;

/* A time constraint on the calling thread. KERN_SUCCESS, or the system's refusal. */
static kern_return_t tbq_rt(unsigned period_us)
{
	mach_timebase_info_data_t tb;

	if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.numer || !tb.denom)
		return KERN_FAILURE;
	thread_time_constraint_policy_data_t p = {
		.period = (uint32_t)((uint64_t)period_us * 1000ull * tb.denom / tb.numer),
		.computation = (uint32_t)((uint64_t)TBQ_COMP_US * 1000ull * tb.denom / tb.numer),
		.constraint = (uint32_t)((uint64_t)TBQ_CONS_US * 1000ull * tb.denom / tb.numer),
		.preemptible = 1,
	};
	/* the thread's port as the threads library holds it: no reference is taken, none to give back */
	return thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
				 THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

/* User-interactive on the calling thread, its class before kept for tbq_restore. 0, or an error number. */
static int tbq_ui(void)
{
	qos_class_t c = QOS_CLASS_UNSPECIFIED;
	int rel = 0, e;

	if (pthread_get_qos_class_np(pthread_self(), &c, &rel))
		c = QOS_CLASS_UNSPECIFIED;
	if ((e = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)))
		return e;
	tbq_old_class = c;
	tbq_old_rel = rel;
	tbq_mine = 1;
	return 0;
}

/* rdmany_link_thread_hook: a thread of the engine's own starts (the helper), on that thread. One line says what it got. */
static void tbq_engine(const char *role, unsigned period_us)
{
	const char *app = tbq_mode == TBQ_RT_APP ? "a time constraint (period 0)" : "user-interactive";

	tbq_seen = 2;
	if (tbq_mode == TBQ_UI) {
		int e = tbq_ui();
		fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: the %s thread: user-interactive %s%s; the application's threads that "
			"poll a link: %s at their first poll\n", tbq_word, role, e ? "refused: " : "applied", e ? strerror(e) : "", app);
		return;
	}
	unsigned period = period_us < TBQ_CONS_US ? TBQ_CONS_US : period_us;
	kern_return_t r = tbq_rt(period);
	if (r == KERN_SUCCESS) {
		fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: the %s thread: time constraint applied (period %u us, computation %u "
			"us, constraint %u us); the application's threads that poll a link: %s at their first poll\n", tbq_word, role,
			period, TBQ_COMP_US, TBQ_CONS_US, app);
		return;
	}
	int e = tbq_ui();
	fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: the %s thread: time constraint (period %u us, computation %u us, "
		"constraint %u us) refused (0x%x), user-interactive instead %s%s; the application's threads that poll a link: %s "
		"at their first poll\n", tbq_word, role, period, TBQ_COMP_US, TBQ_CONS_US, (unsigned)r, e ? "refused too: " : "applied",
		e ? strerror(e) : "", app);
}

/* An application's thread polls a link for the first time (tbk_rx_next). A refusal is said once per process. */
static void __attribute__((noinline)) tbq_app(void)
{
	tbq_seen = 1;
	if (tbq_mode == TBQ_RT_APP) {
		kern_return_t r = tbq_rt(0);
		if (r == KERN_SUCCESS) {
			tbq_mine = 2;
			return;
		}
		int e = tbq_ui();
		if (!atomic_exchange(&tbq_said_app, 1))
			fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: an application's thread: time constraint refused (0x%x), "
				"user-interactive instead %s%s\n", tbq_word, (unsigned)r, e ? "refused too: " : "applied",
				e ? strerror(e) : "");
		return;
	}
	int e = tbq_ui();
	if (e && !atomic_exchange(&tbq_said_app, 1))
		fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: an application's thread: user-interactive refused (%s): it polls at "
			"the class it has\n", tbq_word, strerror(e));
}

/* The last link of this driver closes: the closing thread gets back what it had, if it was changed here. */
static void tbq_restore(void)
{
	if (tbq_mine == 2) {
		thread_standard_policy_data_t s = { 0 };
		thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_STANDARD_POLICY, (thread_policy_t)&s,
				  THREAD_STANDARD_POLICY_COUNT);
	} else if (tbq_mine == 1) {
		pthread_set_qos_class_self_np(tbq_old_class == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : tbq_old_class,
					      tbq_old_class == QOS_CLASS_UNSPECIFIED ? 0 : tbq_old_rel);
	}
	tbq_mine = 0;
	tbq_seen = 0;
}

static void tbq_setup(void)
{
	const char *v = getenv("RDMANY_TB_QOS");

	if (!v || !*v || !strcmp(v, "off") || !strcmp(v, "0"))
		return;
	tbq_word = v;
	tbq_mode = !strcmp(v, "ui") ? TBQ_UI : !strcmp(v, "rt") ? TBQ_RT : !strcmp(v, "rt+app") ? TBQ_RT_APP : TBQ_OFF;
	if (tbq_mode == TBQ_OFF) {
		fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s is none of ui, rt, rt+app, off: nothing is changed\n", v);
		return;
	}
	/* before any helper thread starts: the backend starts its helper after the link's open returns */
	rdmany_link_thread_hook = tbq_engine;
	if (env_u64("RDMANY_TB_HELPER_US", 1000) == 0)
		fprintf(stderr, "rdmany: tb: RDMANY_TB_QOS=%s: no helper thread (RDMANY_TB_HELPER_US=0); the application's threads "
			"that poll a link: %s at their first poll\n", v, tbq_mode == TBQ_RT_APP ? "a time constraint (period 0)" :
			"user-interactive");
}

/* A link opened: counted, so that the last close restores the closing thread (tbq_restore). */
static void tbq_opened(struct tbk *k)
{
	if (!k->tbq_counted && __atomic_load_n(&tbq_mode, __ATOMIC_RELAXED) != TBQ_OFF) {
		k->tbq_counted = 1;
		atomic_fetch_add(&tbq_links, 1);
	}
}

static void tbq_closed(struct tbk *k)
{
	if (k->tbq_counted && atomic_fetch_sub(&tbq_links, 1) == 1 && tbq_mine)
		tbq_restore();
	k->tbq_counted = 0;
}

/* RDMANY_TB_IDXCHECK: one load of a ring's index word right after a store of it (`stored`: the word as
 * written), and what it holds against the library's own counts. N is the ring size, positions are modulo N.
 *   - Software half (transmit: the upper half, the producer; receive: the lower half, the consumer): does it
 *     read back as stored?
 *   - Controller's half, transmit (the lower half: its consumer, the next descriptor it will send). With
 *     old = tx_tail (the oldest descriptor tbk_reap has not seen done) and new = tx_head (the producer just
 *     stored), it is inside the window when idx < N and (idx - old) mod N <= (new - old) mod N: the controller
 *     cannot be past the producer it was given, and it has passed every descriptor the library saw done.
 *   - Controller's half, receive (the upper half: its producer, the next descriptor it will fill). With
 *     old = rx_tail (the oldest descriptor tbk_rx_next has not taken: it takes one only once done) and
 *     new = rx_head (the consumer just stored: one past the last descriptor given), the same condition: the
 *     controller has filled every descriptor the library took, and fills only those it was given.
 *   An index the controller updates only after the done mark it covers is visible can read just behind old:
 *   that is counted outside, and the first such value is kept with old and new.
 *   - Done marks, when inside: `ahead`, of the descriptors from old up to the index (those the index says the
 *     controller has passed), how many are not marked done; `behind`, from the index on and before new, how
 *     many in a row are marked done (the controller completes a ring in order: the scan stops at the first one
 *     not done). Plain memory, at most N - 1 descriptors read, as a rule a few.
 * Called only after a store that was made; the link is tested again here, as before any access to the page. */
static void __attribute__((noinline)) tbk_idx_check(struct tbk *k, int rx, uint32_t stored)
{
	struct tbk_idx *s = &k->idx[rx];
	const volatile struct tbk_desc *d = rx ? k->rxd : k->txd;
	volatile uint8_t *reg = rx ? k->rxr : k->txr;
	uint32_t n = k->ring, old = rx ? k->rx_tail : k->tx_tail, mine = rx ? stored & 0xFFFFu : stored >> 16;

	if (tbk_dead(k))
		return;
	rdmany_arch_fence();               /* the store has completed: the load reads the register, not the store buffer */
	uint32_t w = *(volatile uint32_t *)(reg + TBK_REG_INDEX);       /* aligned 32 bits, as every access to this page */
	uint32_t sw = rx ? w & 0xFFFFu : w >> 16, idx = rx ? w >> 16 : w & 0xFFFFu;
	uint32_t pend = (mine + n - old) % n, at = (idx + n - old) % n;
	int bad = sw != mine, out = idx >= n || at > pend;

	s->loads++;
	if (!bad) {
		s->sw_ok++;
	} else if (!s->sw_bad++) {
		s->bad_stored = stored;
		s->bad_loaded = w;
	}
	if (out) {
		if (!s->win_out++) {
			s->out_idx = idx;
			s->out_old = old;
			s->out_new = mine;
		}
	} else {
		uint32_t ahead = 0, behind = 0, pos = old, i;
		s->win_in++;
		for (i = 0; i < at; i++) {
			if (!(d[pos].word & TBK_D_DONE))
				ahead++;
			if (++pos == n)
				pos = 0;
		}
		for (; i < pend && (d[pos].word & TBK_D_DONE); i++) {
			behind++;
			if (++pos == n)
				pos = 0;
		}
		if (ahead) {
			s->ahead_n++;
			if (ahead > s->ahead_max)
				s->ahead_max = ahead;
		}
		if (behind) {
			s->behind_n++;
			if (behind > s->behind_max)
				s->behind_max = behind;
		}
	}
	if (!bad && !out)
		return;
	/* an anomaly: mode 1 prints the first three, mode 2 the first one and makes no further load on this link */
	int stop = k->idx_check == 2;
	if (stop || k->idx_said < 3) {
		k->idx_said++;
		fprintf(stderr, "rdmany: tb %s: index check, %s ring, load %llu: word 0x%08x after a store of 0x%08x: software "
			"half %s, controller's %s %u %s the window [%u, %u] of ring %u%s\n", k->l.spec, rx ? "receive" : "transmit",
			(unsigned long long)s->loads, w, stored, bad ? "differs" : "as stored", rx ? "producer" : "consumer", idx,
			out ? "outside" : "inside", old, mine, n, stop ? "; no further loads on this link" :
			k->idx_said == 3 ? "; further anomalies are only counted" : "");
	}
	if (stop)
		k->idx_check = 0;
}

/* RDMANY_TB_IDXCHECK: what the loads found, one line per ring, at the close; nothing when no load was made. */
static void tbk_idx_summary(const struct tbk *k)
{
	if (!k->idx[0].loads && !k->idx[1].loads)
		return;
	for (int rx = 0; rx < 2; rx++) {
		const struct tbk_idx *s = &k->idx[rx];
		char a[64] = "", b[64] = "";
		if (s->sw_bad)
			snprintf(a, sizeof(a), " (first: stored 0x%08x, read 0x%08x)", s->bad_stored, s->bad_loaded);
		if (s->win_out)
			snprintf(b, sizeof(b), " (first: %u, window [%u, %u])", s->out_idx, s->out_old, s->out_new);
		fprintf(stderr, "rdmany: tb %s: index check%s, %s ring: %llu loads; software half as stored %llu, not %llu%s; "
			"controller's %s inside the window %llu, outside %llu%s; passed and not done in %llu loads (at most %u), "
			"done at or beyond the index in %llu (at most %u)\n", k->l.spec, rx ? "" : k->idx_mode == 1 ? " (mode 1)" :
			k->idx_check ? " (mode 2)" : " (mode 2, stopped at the first anomaly)", rx ? "receive" : "transmit",
			(unsigned long long)s->loads, (unsigned long long)s->sw_ok, (unsigned long long)s->sw_bad, a,
			rx ? "producer" : "consumer", (unsigned long long)s->win_in, (unsigned long long)s->win_out, b,
			(unsigned long long)s->ahead_n, s->ahead_max, (unsigned long long)s->behind_n, s->behind_max);
	}
}

static void tbk_close(struct rdmany_link_end *l)
{
	struct tbk *k = (struct tbk *)l;
	tbk_unhold(k);
	tbq_closed(k);
	if (k->verbose && k->conn && (k->ka_ticks || k->l.keep_frame_us || k->l.keep_warm_mbps))
		fprintf(stderr, "rdmany: tb %s: keeper: %llu register writes, %llu reads, %llu give-backs at a tick%s (the frames are "
			"the backend's, in its own closing line)\n", l->spec, (unsigned long long)k->st_ka_write,
			(unsigned long long)k->st_ka_read, (unsigned long long)k->st_ka_giveback,
			k->ka_ticks && !k->l.keeper ? "; not the keeper of its host interface" : "");
	if ((k->verbose || k->stats) && k->ring_mode && k->conn)
		fprintf(stderr, "rdmany: tb %s: receive: frames %llu, empty polls %llu; descriptors given back by %llu writes of the "
			"index: after a send %llu, after %u quiet polls %llu, by 16 frames %llu (RDMANY_TB_RX_AFTER_TX=%d)%s\n",
			l->spec, (unsigned long long)k->rx_count, (unsigned long long)k->st_rx_empty,
			(unsigned long long)k->st_rx_bell, (unsigned long long)k->st_bell_tx, k->rx_lazy,
			(unsigned long long)k->st_bell_lazy, (unsigned long long)k->st_bell_batch, k->rx_after_tx,
			k->via4 == 2 ? "; the rings were never handed over (the extension wrote the descriptors)" : "");
	if (k->pend4 == TBK_PEND_WAIT && k->verbose)
		fprintf(stderr, "rdmany: tb %s: closed while its claim still answered busy: no lane was had, nothing is "
			"released\n", l->spec);
	if (k->keep4 && k->conn && !k->pend4 && !k->rx_count && k->sub == k->sub_open && !k->gone) {
		/* A lane that carried nothing in either direction is not kept: the striped link lets go of a second lane
		 * the peer does not hold by closing it (link_stripe.c, lstripe_compact), which must not park it as a kept
		 * lane at a process's end (RDMANY_TB_KEEP). The extension drops the claim's keep policy (KEEP 0) and the
		 * close below tears the lane down, nothing being pending. A process that opened and closed without a frame
		 * keeps nothing either: there was nothing to keep. */
		uint64_t no = 0;
		kern_return_t r = IOConnectCallScalarMethod(k->conn, RTBM_SEL_KEEP, &no, 1, NULL, NULL);
		if (k->verbose || r != KERN_SUCCESS)
			fprintf(stderr, "rdmany: tb %s: the lane carried nothing: not kept at this close (KEEP 0: 0x%x)\n", l->spec,
				(unsigned)r);
	}
	tbk4_before_close(k);                   /* the extension's maps removed (UNMAP), then the close below */
	__atomic_store_n(&k->gone, 1, __ATOMIC_SEQ_CST);
	if (k->note)
		IOObjectRelease(k->note);
	if (k->note_port)
		IONotificationPortDestroy(k->note_port);
	if (k->verbose && k->conn && (k->st_tx_direct || k->st_rx_steered || k->st_rx_resteered))
		fprintf(stderr, "rdmany: tb %s: frames sent straight from caller memory %llu; receive descriptors pointed at caller "
			"memory when given to the controller %llu, while with it %llu (of which %llu frames landed in their slot "
			"all the same)\n", k->l.spec, (unsigned long long)k->st_tx_direct, (unsigned long long)k->st_rx_steered,
			(unsigned long long)k->st_rx_resteered, (unsigned long long)k->st_rx_missed);
	if (k->verbose && k->conn && !k->ring_mode)
		fprintf(stderr, "rdmany: tb %s: frames received early (from the ring) %llu, from the extension's log %llu; "
			"early frames that differed from the log %u\n",
			k->l.spec, (unsigned long long)k->st_early, (unsigned long long)k->st_logged, k->chk_bad);
	if (k->st_bad > TBK_BAD_SAID || (k->st_bad && k->verbose))
		fprintf(stderr, "rdmany: tb %s: frames that came damaged: %llu\n", k->l.spec, (unsigned long long)k->st_bad);
#ifdef RDMANY_TESTING
	if (g_tbk_damage.on || g_tbk_drop.on)
		fprintf(stderr, "rdmany: tb %s: the suite's faults so far in this process: %llu frames damaged, %llu dropped (test "
			"build)\n", k->l.spec, (unsigned long long)__atomic_load_n(&g_tbk_damage.total, __ATOMIC_RELAXED),
			(unsigned long long)__atomic_load_n(&g_tbk_drop.total, __ATOMIC_RELAXED));
#endif
	tbk_idx_summary(k);
	if (k->conn)
		IOServiceClose(k->conn);        /* the extension releases the lane: torn down, or parked by its rules */
	free(k);
}

/* A descriptor address and length must lie inside the range the extension
 * mapped for this ring's controller. In ring mode the process writes these
 * itself, and the Thunderbolt port has its own IOMMU: an address outside the
 * mapped range is not an error but a kernel panic (Apple platform security).
 * This is the trust boundary of the ring mode; the check is always on. Every
 * address of a burst is checked before any descriptor of it is written, and a
 * refusal gives the link up (tbk_give_up): a burst written in part, with the
 * producer index moved past it and no store of the index, would otherwise go
 * out with the next burst's store. */
static int tbk_in_range(struct tbk *k, int rx, uint64_t a)
{
	uint64_t lo = rx ? k->rx_iova : k->tx_iova, hi = rx ? k->rx_iova_end : k->tx_iova_end;
	if (a >= lo && a + RDMANY_LINK_FRAME <= hi)
		return 1;
	fprintf(stderr, "rdmany: tb %s: a %s descriptor address 0x%llx is outside the mapped range [0x%llx, 0x%llx): "
		"refusing it (it would be a kernel panic)\n", k->l.spec, rx ? "receive" : "transmit", (unsigned long long)a,
		(unsigned long long)lo, (unsigned long long)hi);
	return 0;
}

/* ---- caller memory mapped for the controller (zero copy) ---------------------------------- */

/* The live registration of one kind that holds [va, va + len), or NULL. */
static struct tbk_reg *tbk_reg_find(struct tbk *k, int rx, const uint8_t *va, size_t len)
{
	for (unsigned i = 0; i < TBK_MAX_REGS; i++) {
		struct tbk_reg *r = &k->regs[i];
		if (r->uses && r->rx == rx && va >= r->va && (size_t)(va - r->va) <= r->len && len <= r->len - (size_t)(va - r->va))
			return r;
	}
	return NULL;
}

static void tbk_reg_release(struct tbk *k, struct tbk_reg *r)
{
	kern_return_t kr = tbk_call(k, RTBM_SEL_MEM_UNREG, &r->id, 1, NULL, 0);
	if (kr != KERN_SUCCESS)
		fprintf(stderr, "rdmany: tb %s: MEM_UNREG %llu: 0x%x\n", k->l.spec, (unsigned long long)r->id, kr);
	memset(r, 0, sizeof(*r));
}

/* A descriptor that pointed into r is done. A registration the caller gave up meanwhile goes with its last one. */
static inline void tbk_reg_unpin(struct tbk *k, struct tbk_reg *r)
{
	if (--r->pending == 0 && !r->uses)
		tbk_reg_release(k, r);
}

static int tbk_mem_reg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct tbk *k = (struct tbk *)l;
	struct tbk_reg *r, *slot = NULL;
	uint64_t in[3] = { (uint64_t)(uintptr_t)va, len, rx ? 1 : 0 }, o[3] = { 0, 0, 0 };

	if (k->pend4)
		return k->pend4 == TBK_PEND_WAIT ? -EAGAIN : -EIO;     /* no lane yet: nothing is mapped for the controller */
	if (k->via4 == 2) {
		/* a registration needs the descriptors handed over, which needs the peer heard */
		int u = tbk4_unlock(k);
		if (u <= 0)
			return u < 0 ? -EIO : -EAGAIN;
	}
	if (!k->ring_mode || !len || (((uintptr_t)va | len) & (RDMANY_LINK_PAGE - 1)))
		return -EINVAL;
	if ((r = tbk_reg_find(k, rx ? 1 : 0, va, len))) {
		r->uses++;
		return 0;
	}
	for (unsigned i = 0; i < TBK_MAX_REGS && !slot; i++)
		if (!k->regs[i].len)
			slot = &k->regs[i];
	if (!slot)
		return -ENOSPC;
	kern_return_t kr = tbk_call(k, RTBM_SEL_MEM_REG, in, 3, o, 3);
	if (kr != KERN_SUCCESS || o[2] < len || (o[1] & (RDMANY_LINK_PAGE - 1))) {
		fprintf(stderr, "rdmany: tb %s: MEM_REG %p+%zu (%s): 0x%x, device address 0x%llx length 0x%llx\n", k->l.spec, va, len,
			rx ? "receive" : "transmit", kr, (unsigned long long)o[1], (unsigned long long)o[2]);
		if (kr == KERN_SUCCESS)
			tbk_call(k, RTBM_SEL_MEM_UNREG, &o[0], 1, NULL, 0);
		return -EIO;
	}
	*slot = (struct tbk_reg){ va, len, o[1], o[0], 1, 0, rx ? 1 : 0 };
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: %p+%zu registered for %s: device address 0x%llx (id %llu)\n", k->l.spec, va, len,
			rx ? "receive" : "transmit", (unsigned long long)o[1], (unsigned long long)o[0]);
	return 0;
}

static int tbk_mem_unreg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct tbk *k = (struct tbk *)l;
	struct tbk_reg *r = NULL;

	/* the registration made with these very arguments, else one that holds the range */
	for (unsigned i = 0; i < TBK_MAX_REGS && !r; i++)
		if (k->regs[i].uses && k->regs[i].rx == (rx ? 1 : 0) && k->regs[i].va == (uint8_t *)va && k->regs[i].len == len)
			r = &k->regs[i];
	if (!r && !(r = tbk_reg_find(k, rx ? 1 : 0, va, len)))
		return -ENOENT;
	if (--r->uses)
		return 0;
	if (k->place_n && k->place_reg == r)
		k->place_n = 0;                 /* no further receive descriptor will point into it */
	if (r->pending) {
		if (k->verbose)
			fprintf(stderr, "rdmany: tb %s: %p+%zu given up with %u descriptors still pointing into it: kept until they "
				"are done or the link closes\n", k->l.spec, va, len, r->pending);
		return -EBUSY;
	}
	tbk_reg_release(k, r);
	return 0;
}

/* The 16 bytes written at a frame's place before a descriptor that is with the controller is pointed there. */
static inline void tbk_witness(const struct tbk *k, uint64_t frame, uint64_t out[2])
{
	uint64_t x = (frame + k->nonce[0]) * 0x9E3779B97F4A7C15ull;
	x ^= x >> 29;
	x *= 0xBF58476D1CE4E5B9ull;
	x ^= x >> 32;
	out[0] = x;
	out[1] = ~x ^ k->nonce[1] ^ (frame << 17);
}

static void tbk_rx_place(struct rdmany_link_end *l, uint8_t *va, uint32_t n)
{
	struct tbk *k = (struct tbk *)l;

	k->place_n = 0;
	if (!va || !n || !k->ring_mode)
		return;
	struct tbk_reg *r = tbk_reg_find(k, 1, va, (size_t)n * RDMANY_LINK_FRAME);
	if (!r)
		return;
	/* The trust boundary for every frame of the message at once, before any descriptor is pointed into it (here,
	 * when steered while with the controller, or by rx_post): the frames are consecutive, so the device addresses
	 * of the first and the last frame bound all of them. It cannot fail after the lookup above; if it does, the
	 * link's own records are wrong, and the link is given up. */
	uint64_t first = r->iova + (uint64_t)(va - r->va), last = first + (uint64_t)(n - 1) * RDMANY_LINK_FRAME;
	if (va < r->va || first < r->iova || last < first || last + RDMANY_LINK_FRAME > r->iova + r->len) {
		fprintf(stderr, "rdmany: tb %s: a placement at device addresses 0x%llx to 0x%llx outside its registration "
			"[0x%llx, 0x%llx): refused, the link is given up\n", l->spec, (unsigned long long)first,
			(unsigned long long)(last + RDMANY_LINK_FRAME), (unsigned long long)r->iova, (unsigned long long)(r->iova + r->len));
		tbk_give_up(k);
		return;
	}
	k->place_va = va;
	k->place_first = k->rx_count;           /* the next frame handed out is the first of them */
	k->place_n = n;
	k->place_reg = r;
	if (!k->resteer)
		return;
	/* The frames of this message whose descriptors are already with the controller: point those that are
	 * not done at their place. The controller may be reading one at this very moment: it gets the old
	 * address or the new one, both mapped; the witness written first tells which when the frame is done. */
	uint64_t f = k->rx_count;
	uint32_t pos = k->rx_tail, skip = (uint32_t)k->resteer;
	/* The controller has taken the addresses of the next descriptors already (about 20 on this one,
	 * measured): re-pointing those costs the witness and gains nothing. Start `resteer` descriptors
	 * beyond the first one that is not done. */
	while (f < k->rx_posted && (k->rxd[pos].word & TBK_D_DONE)) {
		f++;
		pos = (pos + 1) % k->ring;
	}
	for (; skip && f < k->rx_posted; skip--) {
		f++;
		pos = (pos + 1) % k->ring;
	}
	for (; f < k->rx_posted && f - k->place_first < n; f++, pos = (pos + 1) % k->ring) {
		if ((k->rxd[pos].word & TBK_D_DONE) || k->rx_dva[pos])
			continue;
		uint8_t *at = va + (size_t)(f - k->place_first) * RDMANY_LINK_FRAME;
		uint64_t da = r->iova + (uint64_t)(at - r->va), old = k->rxd[pos].addr, w[2];
		/* The trust boundary (checked for the whole message above: a failure here gives the link up), with
		 * one more rule for a descriptor the controller may be reading: the store below is one 64-bit store
		 * for the CPU, but nothing says the controller reads the two halves of the address together. A torn
		 * read must still give a mapped address: the old and the new one must have the same upper 32 bits,
		 * so that any mix of their halves is one of the two. Otherwise the descriptor is left alone and its
		 * frame is copied as before. */
		if (at < r->va || da < r->iova || da + RDMANY_LINK_FRAME > r->iova + r->len) {
			k->place_n = 0;
			tbk_give_up(k);
			return;
		}
		if ((da >> 32) != (old >> 32))
			continue;
		tbk_witness(k, f, w);
		memcpy(at, w, sizeof(w));
		k->rx_dva[pos] = at;
		k->rx_dreg[pos] = r;
		k->rx_guess[pos] = 1;
		r->pending++;
		k->st_rx_resteered++;
		__atomic_store_n((uint64_t *)(uintptr_t)&k->rxd[pos].addr, da, __ATOMIC_RELEASE);     /* one 64-bit store */
	}
}

/* 0, or -EIO: the address was refused and the link is given up. A receive descriptor becomes the controller's only
 * with the next store of the ring's index (rx_bell), which a link given up never makes: one written before a
 * refusal is never used. */
static int rx_post(struct tbk *k)
{
	/* The descriptor at rx_head will receive frame number rx_posted. It points at receive slot rx_head, or,
	 * for a frame the backend placed, straight at the caller's memory. */
	uint32_t pos = k->rx_head;
	uint64_t a = k->rx_iova + (uint64_t)pos * RDMANY_LINK_FRAME, n = k->rx_posted;
	int steered = 0;

	k->rx_dva[pos] = NULL;
	if (k->place_n && n >= k->place_first && n - k->place_first < k->place_n) {
		struct tbk_reg *r = k->place_reg;
		uint8_t *va = k->place_va + (size_t)(n - k->place_first) * RDMANY_LINK_FRAME;
		uint64_t da = r->iova + (uint64_t)(va - r->va);
		/* the trust boundary again: inside the registration, or not at all */
		if (va >= r->va && da >= r->iova && da + RDMANY_LINK_FRAME <= r->iova + r->len) {
			a = da;
			k->rx_dva[pos] = va;
			k->rx_dreg[pos] = r;
			r->pending++;
			k->st_rx_steered++;
			k->rx_guess[pos] = 0;
			steered = 1;
		}
	}
	if (!steered && !tbk_in_range(k, 1, a))
		return tbk_give_up(k);          /* never let the controller DMA to an unmapped address */
	k->rxd[pos].addr = a;
	k->rxd[pos].zero = 0;
	k->rxd[pos].word = TBK_D_POSTED;
	k->rx_head = (pos + 1) % k->ring;
	if (++k->rx_posted - k->place_first >= k->place_n)
		k->place_n = 0;
	return 0;
}

static inline void rx_bell(struct tbk *k)
{
	if (tbk_dead(k))
		return;
	rdmany_arch_fence();
	*(volatile uint32_t *)(k->rxr + TBK_REG_INDEX) = k->rx_head;
	k->rx_bell = k->rx_head;
	k->st_rx_bell++;
	if (__builtin_expect(k->idx_check, 0))
		tbk_idx_check(k, 1, k->rx_head);
}

/* RDMANY_TB_KEEP_WRITE_US, _READ_US: an empty poll of the ring mode, once the rings are this process's. When the
 * period has passed since the last tick: the descriptors waiting to go back go back (that store is the write), else,
 * if asked, a store of the index word with the value it holds (the consumer half as last stored, the controller's half
 * 0, as rx_bell writes it: an aligned 32-bit store to this ring's own index word, nothing else), and, if asked, a load
 * of it. Only on the lane that is the keeper of its host interface (struct rdmany_link_end keeper; link_stripe.c clears it on
 * the others), and never once the link is gone. 1: descriptors went back (the caller's give-back is done). */
static int __attribute__((noinline)) tbk_keep_tick(struct tbk *k)
{
	uint64_t now = mach_absolute_time();
	int gave = 0;

	if (now - k->ka_last < k->ka_ticks)
		return 0;
	k->ka_last = now;
	if (k->rx_bell != k->rx_head) {
		k->rx_idle = 0;
		k->rx_sent = 0;
		rx_bell(k);                             /* tests the link first */
		k->st_ka_giveback++;
		gave = 1;
	}
	if (!k->l.keeper || tbk_dead(k))
		return gave;
	if (k->ka_write && !gave) {
		*(volatile uint32_t *)(k->rxr + TBK_REG_INDEX) = k->rx_bell;
		k->st_ka_write++;
		if (__builtin_expect(k->idx_check, 0))
			tbk_idx_check(k, 1, k->rx_bell);
	}
	if (k->ka_read) {
		(void)*(const volatile uint32_t *)(k->rxr + TBK_REG_INDEX);
		k->st_ka_read++;
	}
	return gave;
}

/* RDMANY_TB_PROBE_LOADS=1, ring mode: what one load costs on this Mac, measured once when the rings become this
 * process's, and said in one line: a word of the receive descriptor ring (what every empty poll reads: the family's
 * memory, mapped with its own cache mode, which nothing here shows), the status page's link_alive (the extension's
 * buffer, mapped cached), and a word of this process. Each load's address depends on the value of the one before, so
 * that the figure is a latency, not a rate. A measurement, not a mode for use: the loads only read. */
static void tbk_probe_loads(const struct tbk *k)
{
	enum { N = 20000 };
	const volatile uint32_t *at[3] = { &k->rxd[k->rx_tail].word, &k->st->link_alive, &k->rx_idle };
	double ns[3];
	mach_timebase_info_data_t tb;
	uint32_t v = 0;

	if (!getenv("RDMANY_TB_PROBE_LOADS") || atoi(getenv("RDMANY_TB_PROBE_LOADS")) != 1 || tbk_dead(k) ||
	    mach_timebase_info(&tb) != KERN_SUCCESS || !tb.denom)
		return;
	for (int w = 0; w < 3; w++) {
		uint64_t t0 = mach_absolute_time();
		for (int i = 0; i < N; i++) {
			uint64_t off = v;
#if defined(__aarch64__)
			__asm__ volatile("and %0, %0, xzr" : "+r"(off));       /* 0, through the value just loaded */
#else
			off = 0;
#endif
			v = *(const volatile uint32_t *)((const volatile uint8_t *)at[w] + off);
		}
		ns[w] = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / N;
	}
	fprintf(stderr, "rdmany: tb %s: one load costs %.1f ns from the receive descriptor ring, %.1f ns from the status page, "
		"%.1f ns from the process's own memory (RDMANY_TB_PROBE_LOADS; %d dependent loads each)\n", k->l.spec, ns[0], ns[1],
		ns[2], N);
}

/* The receive window (k->l.rx_window): the frames this end promises to keep readable, within which the peer's backend
 * keeps its frames in flight (rdmany/link.h, backend_link.c). THE RULE: size it from the receive descriptors actually
 * given to the controller, the claim's true count of free descriptors, never from the ring's size. A ring short by k
 * descriptors (ring - 1 - k given) overruns a window sized from the ring (ring - 9) once k > 8: the peer may then have
 * more frames in flight than there are descriptors to take them, which the controller drops, or under end-to-end flow
 * control holds back (a stall). rx_slots is that count on every path, set before this is called:
 *   - kernel mode: the claim's rx_slots (the extension's receive commands in rotation);
 *   - ring mode, quiet start (tbk4_quiet_start): the claim's indexes, (rx_head - rx_tail) mod ring, after an adopted
 *     lane's leftovers were given back (which leaves the count as it was);
 *   - ring mode under the eager claim (tbk4_ring_eager): the same count when the extension posted the descriptors,
 *     or the descriptors this process posted itself;
 *   - a link that opened without its lane (tbk4_defer): the count the claim's geometry gives the lane when it comes, a
 *     count the lane's own must then reach (tbk4_lane refuses one that does not).
 * The same rule bounds what this link holds back: ring mode gives descriptors back to the controller in batches
 * (rx_next: up to 15 written and not yet in a store of the index), which for an instant is a shortfall beyond 8;
 * end-to-end flow control on the receive ring (RDMANY_TB_E2E bit 1, the default) holds the peer's frames back then
 * rather than losing them. rx_slots is 48 at least here (checked by the open). */
static void tbk_set_window(struct tbk *k)
{
	k->l.rx_window = k->rx_slots - 8;
}

/*
 * What this link tells a striped link over it (link_stripe.c reads it from its first lane); called once the link's
 * caps are set.
 *   lanes_dflt     one ring pair per cable unless the lane list asks for more (TBK_LANES_DFLT).
 *   caps           RDMANY_LINK_CAP_RATE_SHARED: this end's own data stays on the home lane when several lanes are held, the
 *                  coordinator's policy of 2026-11-29 (a Mac sends on one ring pair, as an Intel end does for a
 *                  measured reason; between two Macs a second ring pair gave nothing at 1 MiB), while the
 *                  second lane is still held for a peer whose rings add to send on (an AMD end: 1 MiB came into an M1 Mac
 *                  at 2.31 GB/s on two ring pairs against 1.20 on one, 2026-11-29). RDMANY_LANES_SPREAD=1 spreads
 *                  this end's data again.
 *   rx_poll_every  TBK_POLL_EVERY: a lane that carried no unit lately is polled at one empty call in that many. An
 *                  empty poll here is a load of the family's descriptor memory, whose cache mode this process does
 *                  not know (RDMANY_TB_PROBE_LOADS measures it), and the striped link polled every lane at every call,
 *                  the last unit's lane twice: one way at 8 B rose from 2.90 to 3.69 us on two lanes toward an AMD
 *                  host (an M1 Mac, 2026-11-29), where the Linux link on Intel showed no such cost.
 *   rx_ahead       ring mode with end-to-end flow control on both rings: TBK_RX_AHEAD frames of a lane may be copied
 *                  out while its next unit waits for another lane's. A receive ring here holds the sender back once
 *                  it is full; a lane kept waiting behind another lane's late unit filled its ring and stopped its
 *                  sender, and two ring pairs from an AMD host gave nothing at 51 KB (1066 against 1078 MB/s, with
 *                  12,101 units early, 10,244 of them a long wait, 2026-11-29).
 * Where the engine's decision from the peer's lane word plugs in (the Linux coach's part, not written here): a Mac
 * holds a second lane only toward a peer whose word says it holds two and that its rings add (an AMD end), and one
 * toward a Mac. Once the stripe reads that from the peer's word, and leaves the second lane, or never opens it, toward
 * a peer that does not say so, lanes_dflt here becomes 2 and the choice is the stripe's at the peer's first hello;
 * until then a second lane is had only by asking (RDMANY_LANES=-,11).
 */
static void tbk_advise(struct tbk *k)
{
	k->l.lanes_dflt = TBK_LANES_DFLT;
	/* a damaged frame is reported in its place (tbk_rx_take), a unit sent again is never cut (tbk_tx_want): all that
	 * stage R2 asks of a plain ring, in both modes */
	k->l.caps |= RDMANY_LINK_CAP_RATE_SHARED | RDMANY_LINK_CAP_R2;
	k->l.rx_poll_every = TBK_POLL_EVERY;
	if (k->ring_mode && (k->l.caps & RDMANY_LINK_CAP_HWFC))
		k->l.rx_ahead = TBK_RX_AHEAD;
}

/* Bursts in flight (tbk_tx_get): 256 as always up to a ring of 257, beyond it as many as the ring has descriptors (a
 * burst holds one at least), within the array. Set once the ring's size is known, at the open. */
static void tbk_fifo_cap(struct tbk *k)
{
	uint32_t cap = k->ring > TBK_FIFO_DFLT + 1 ? k->ring - 1 : TBK_FIFO_DFLT;
	k->fifo_cap = cap > TBK_FIFO ? TBK_FIFO : cap;
}

/* The keepers (RDMANY_TB_KEEP_*, the file's head), once the link's mode is known, at the open. `key` is the
 * cable's pair of domain UUIDs; this end's is the first for port 1. The frame keeper is on by default
 * (TBK_KEEP_FRAME_DFLT) and said only when asked for or under RDMANY_DEBUG; nothing else is set unless asked. */
static void tbk_keeper(struct tbk *k, const char *key)
{
	const char *fe = getenv("RDMANY_TB_KEEP_FRAME_US");
	uint64_t fr = fe && *fe ? strtoull(fe, NULL, 0) : TBK_KEEP_FRAME_DFLT, warm = env_u64("RDMANY_TB_KEEP_WARM_MBPS", 0);
	uint64_t wr = env_u64("RDMANY_TB_KEEP_WRITE_US", 0), rd = env_u64("RDMANY_TB_KEEP_READ_US", 0), period;
	const char *refused = "";
	int asked = (fe && *fe) || warm || wr || rd;

	if (!fr && !warm && !wr && !rd)
		return;
	k->l.keep_frame_us = fr > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)fr;
	k->l.keep_warm_mbps = warm > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)warm;
	if ((wr || rd) && !k->ring_mode) {
		refused = "; register accesses refused: kernel mode gives this process no register to touch";
		wr = rd = 0;
	}
	period = wr && rd ? (wr < rd ? wr : rd) : wr ? wr : rd;
	if (period) {
		mach_timebase_info_data_t tb;
		if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer && tb.denom)
			k->ka_ticks = period * 1000ull * tb.denom / tb.numer;
		if (k->ka_ticks) {
			/* what the accesses keep awake: this end's host interface, named by its domain UUID; the lanes of one
			 * cable share it, and the striped link leaves the accesses to one of them */
			const char *bar = strchr(key, '|'), *p = k->l.port == 1 ? key : bar ? bar + 1 : key;
			const char *end = k->l.port == 1 && bar ? bar : p + strlen(p);
			uint32_t h = 2166136261u;
			for (; p < end; p++)
				h = (h ^ (uint8_t)*p) * 16777619u;
			k->l.keeper = h | 1u;
			k->ka_write = wr != 0;
			k->ka_read = rd != 0;
		} else {
			refused = "; register accesses refused: no timebase";
		}
	}
	if (!asked && !k->verbose)
		return;
	fprintf(stderr, "rdmany: tb %s: keeping the path awake: a frame every %u us%s (0: none), %u MB/s kept flowing (0: none), "
		"register %s every %llu us%s\n", k->l.spec, k->l.keep_frame_us, fe && *fe ? "" : " (the default)", k->l.keep_warm_mbps,
		k->ka_write && k->ka_read ? "write and read" : k->ka_write ? "write" : k->ka_read ? "read" : "access: none",
		(unsigned long long)(k->ka_ticks ? period : 0), refused);
}

static int tbk_open(const char *spec, struct rdmany_link_end **out)
{
	struct tbk_cand c[TBK_MAX_LINKS];
	int found = tbk_scan(c, TBK_MAX_LINKS), idx = atoi(spec), rc = -ENODEV;
	const char *at = strchr(spec, '@');     /* "<cable>@<hop>": one ring pair of the cable, on that wire hop */
	struct tbk *k = calloc(1, sizeof(*k));

#ifdef RDMANY_TESTING
	pthread_once(&g_tbk_faults_once, tbk_faults_read);
#endif

	pthread_once(&tbq_once, tbq_setup);     /* RDMANY_TB_QOS, before the backend starts its helper */
	if (!k || idx < 0 || idx >= found) {
		fprintf(stderr, "rdmany: no direct Thunderbolt link %s (%d found): is the rdmany_tb extension loaded and a cable "
			"plugged to another host?\n", spec, found);
		free(k);
	} else if (at && tbk_same_cable(spec, idx, c[idx].key)) {
		/* a named ring pair is a cable's lane: never on another cable than this process's other lanes at that position */
		free(k);
	} else if (!(rc = tbk4_open(k, spec, &c[idx]))) {        /* a failed one has closed and freed the link */
		tbk_hold(k, idx, c[idx].key);
		tbq_opened(k);
		*out = &k->l;
	}
	for (int i = 0; i < found; i++)
		IOObjectRelease(c[i].service);
	return rc;
}

/* ---- transmit ---------------------------------------------------------------------- */

/* Frames completed so far; slots of completed bursts go back to the burst area. */
static void tbk_reap(struct tbk *k)
{
	if (k->ring_mode) {
		/* acquire: the slot is written again after this (tx_get), never before the controller is done with it */
		while (k->tx_tail != k->tx_head && (__atomic_load_n(&k->txd[k->tx_tail].word, __ATOMIC_ACQUIRE) & TBK_D_DONE)) {
			if (k->tx_dreg[k->tx_tail]) {
				tbk_reg_unpin(k, k->tx_dreg[k->tx_tail]);
				k->tx_dreg[k->tx_tail] = NULL;
			}
			k->tx_tail = (k->tx_tail + 1) % k->ring;
			k->done++;
		}
	} else {
		k->done = __atomic_load_n(&k->st->tx_frames_done, __ATOMIC_ACQUIRE);
	}
	while (k->fifo_n && k->done >= k->fifo[k->fifo_h].due) {
		k->tail = k->fifo[k->fifo_h].end;
		k->fifo_h = (k->fifo_h + 1) % TBK_FIFO;
		k->fifo_n--;
	}
}

/* Hand `frames` frames starting at transmit slot `slot`, `len` bytes, to the controller. */
static int tbk_submit(struct tbk *k, uint32_t slot, uint32_t frames, size_t len)
{
	/* The burst lies in the transmit buffer, its length fills its frames (each path below, and the extension's
	 * SEND and POST, take slots from here): a burst that does not is this library's own fault, and the link is
	 * given up before anything of it is written or asked. */
	if (!frames || slot >= RTBM_TX_SLOTS || frames > RTBM_TX_SLOTS - slot || len > (size_t)frames * RDMANY_LINK_FRAME ||
	    len <= (size_t)(frames - 1) * RDMANY_LINK_FRAME) {
		fprintf(stderr, "rdmany: tb %s: a burst of %u frames from transmit slot %u, %zu bytes, outside the transmit "
			"buffer (%u slots) or its frames: refused, the link is given up\n", k->l.spec, frames, slot, len,
			RTBM_TX_SLOTS);
		return tbk_give_up(k);
	}
	if (k->via4)
		return tbk4_submit(k, slot, frames, len);       /* through the extension: kernel mode, or ring mode before the
								 * hand-over */
	if (tbk_dead(k))
		return -EIO;
	/* ring mode, the rings this process's */
	if (k->sub - k->done + frames > k->ring - 1) {
		tbk_reap(k);
		if (k->sub - k->done + frames > k->ring - 1)
			return -EAGAIN;
	}
	/* the trust boundary: every address of the burst, before any descriptor of it is written */
	for (uint32_t f = 0; f < frames; f++)
		if (!tbk_in_range(k, 0, k->tx_iova + (uint64_t)(slot + f) * RDMANY_LINK_FRAME))
			return tbk_give_up(k);
	for (uint32_t f = 0; f < frames; f++) {
		size_t flen = f + 1 == frames ? len - (size_t)f * RDMANY_LINK_FRAME : RDMANY_LINK_FRAME;
		volatile struct tbk_desc *d = &k->txd[k->tx_head];
		uint64_t a = k->tx_iova + (uint64_t)(slot + f) * RDMANY_LINK_FRAME;
		d->addr = a;
		d->zero = 0;
		d->word = (uint32_t)(flen & 0xFFF) | TBK_D_EOF(f + 1 == frames ? 3 : 2) | TBK_D_SOF(1) | TBK_D_POSTED;
		k->tx_head = (k->tx_head + 1) % k->ring;
	}
	rdmany_arch_fence();
	if (tbk_dead(k))
		return -EIO;
	*(volatile uint32_t *)(k->txr + TBK_REG_INDEX) = k->tx_head << 16;
	k->rx_sent = 1;                 /* the thread has answered: a give-back may go at the next quiet poll */
	if (__builtin_expect(k->idx_check, 0))
		tbk_idx_check(k, 0, k->tx_head << 16);
	k->sub += frames;
	return 0;
}

static uint8_t *tbk_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct tbk *k = (struct tbk *)l;
	/* the least a space must hold: two frames, or what tx_want asked (a unit sent again, which cannot be cut) */
	uint64_t need = k->want > RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME ? k->want : RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME;

	/* no lane yet (the claim answered busy): no space, until it is had */
	if (__builtin_expect(k->pend4 != TBK_PEND_NONE, 0) && tbk4_pending(k))
		return NULL;
	if (k->cur)
		return NULL;
	tbk_reap(k);
	if (k->fifo_n >= (k->fifo_cap ? k->fifo_cap : TBK_FIFO_DFLT))
		return NULL;
	uint64_t pos = k->head % TBK_DATA, run = TBK_DATA - pos;
	if (run < need) {
		if (TBK_DATA - (k->head - k->tail) < run)
			return NULL;
		k->head += run;                 /* the end of the area is skipped; it comes back with the next burst */
		pos = 0;
		run = TBK_DATA;
	}
	uint64_t room = TBK_DATA - (k->head - k->tail);
	uint64_t n = run < room ? run : room;
	if (n > TBK_BURST)
		n = TBK_BURST;
	if (n < need)
		return NULL;
	k->want = 0;
	k->cur = k->txb + (size_t)(TBK_CTL + pos) * RDMANY_LINK_FRAME;
	*cap = (size_t)n * RDMANY_LINK_FRAME;
	return k->cur;
}

/* Stage R2: a unit sent again follows, of `bytes`; the next tx_get offers that much or nothing (link.h). */
static void tbk_tx_want(struct rdmany_link_end *l, size_t bytes)
{
	struct tbk *k = (struct tbk *)l;
	uint64_t n = (bytes + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;

	k->want = (uint32_t)(n > TBK_BURST ? TBK_BURST : n);
}

static int tbk_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct tbk *k = (struct tbk *)l;

	if (burst != k->cur || !burst)
		return -EIO;
	if (!len) {
		k->cur = NULL;
		return 0;
	}
	uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
	uint32_t slot = (uint32_t)((size_t)(burst - k->txb) / RDMANY_LINK_FRAME);
	int rc = tbk_submit(k, slot, frames, len);
	if (rc)
		return rc;
	k->head += frames;
	unsigned at = (k->fifo_h + k->fifo_n++) % TBK_FIFO;
	k->fifo[at].end = k->head;
	k->fifo[at].due = k->sub;
	k->cur = NULL;
	return 0;
}

static int tbk_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct tbk *k = (struct tbk *)l;

	if (!len || len > RDMANY_LINK_FRAME)
		return -EIO;
	if (__builtin_expect(k->pend4 != TBK_PEND_NONE, 0)) {
		int p = tbk4_pending(k);

		if (p)
			return p > 0 ? -EAGAIN : -ENOLINK;      /* not now: nothing of this end leaves before the lane is had */
	}
	tbk_reap(k);
	for (uint32_t i = 0; i < TBK_CTL; i++) {
		if (k->done < k->ctl_due[i])
			continue;
		memcpy(k->txb + (size_t)i * RDMANY_LINK_FRAME, data, len);
		int rc = tbk_submit(k, i, 1, len);
		if (rc == 0)
			k->ctl_due[i] = k->sub;
		return rc;
	}
	return -EAGAIN;
}

/* Frames straight from registered caller memory: descriptors that point into it. */
static ssize_t tbk_tx_raw(struct rdmany_link_end *l, const uint8_t *src, size_t len, uint64_t *mark)
{
	struct tbk *k = (struct tbk *)l;
	struct tbk_reg *r;

	if (k->pend4 || !k->ring_mode || !len || !(r = tbk_reg_find(k, 0, src, len)))
		return -ENOENT;                 /* no lane (yet), so no registration */
	if (tbk_dead(k))
		return -EIO;
	tbk_reap(k);
	uint64_t frames = (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME, room = k->ring - 1 - (k->sub - k->done);
	if (!room)
		return 0;
	if (frames > room) {
		frames = room;
		len = (size_t)frames * RDMANY_LINK_FRAME;
	}
	uint64_t a = r->iova + (uint64_t)(src - r->va);
	/* the trust boundary, for every frame at once (they are consecutive) and before any descriptor is written: it
	 * cannot fail after the lookup above; if it does, the link's own records are wrong and the link is given up */
	if (a < r->iova || a + len > r->iova + r->len) {
		fprintf(stderr, "rdmany: tb %s: a transmit address 0x%llx+%zu outside its registration: refused, the link is "
			"given up\n", k->l.spec, (unsigned long long)a, len);
		return tbk_give_up(k);
	}
	for (uint64_t f = 0; f < frames; f++) {
		size_t flen = f + 1 == frames ? len - (size_t)f * RDMANY_LINK_FRAME : RDMANY_LINK_FRAME;
		volatile struct tbk_desc *d = &k->txd[k->tx_head];
		d->addr = a + f * RDMANY_LINK_FRAME;
		d->zero = 0;
		d->word = (uint32_t)(flen & 0xFFF) | TBK_D_EOF(2) | TBK_D_SOF(1) | TBK_D_POSTED;
		k->tx_dreg[k->tx_head] = r;
		r->pending++;
		k->tx_head = (k->tx_head + 1) % k->ring;
	}
	k->sub += frames;                       /* counted even if the index store below is skipped: they stay pending */
	*mark = k->sub;
	k->st_tx_direct += frames;
	rdmany_arch_fence();
	if (tbk_dead(k))
		return -EIO;
	*(volatile uint32_t *)(k->txr + TBK_REG_INDEX) = k->tx_head << 16;
	k->rx_sent = 1;
	if (__builtin_expect(k->idx_check, 0))
		tbk_idx_check(k, 0, k->tx_head << 16);
	return (ssize_t)len;
}

static int tbk_tx_done(struct rdmany_link_end *l, uint64_t mark)
{
	struct tbk *k = (struct tbk *)l;

	if (k->pend4)
		return k->pend4 == TBK_PEND_WAIT ? 0 : -EIO;   /* no lane (yet): no frame of tx_raw's (never reached) */
	if (tbk_dead(k))
		return -EIO;
	tbk_reap(k);
	return k->done >= mark;
}

/* ---- receive ----------------------------------------------------------------------- */

/* A damaged frame said: a link's first TBK_BAD_SAID one by one, the others counted (the count at the close). */
static void tbk_bad_say(struct tbk *k, const char *what, uint32_t at, uint32_t word, const char *why)
{
	if (++k->st_bad <= TBK_BAD_SAID)
		fprintf(stderr, "rdmany: tb %s: %s %u reports an error (0x%08x: %s)%s\n", k->l.spec, what, at, word, why,
			k->st_bad == TBK_BAD_SAID ? "; further ones are counted, not said" : "");
}

static void tbk_early_verify(struct tbk *k, uint64_t logged)
{
	for (; k->chk_next < logged && k->chk_next < k->rd; k->chk_next++) {
		uint32_t mine = k->chk[k->chk_next & (RTBM_RX_LOG - 1)], theirs = k->log[k->chk_next & (RTBM_RX_LOG - 1)];
		if (!(mine & (1u << 31)))
			continue;               /* taken from the log */
		k->chk[k->chk_next & (RTBM_RX_LOG - 1)] = 0;
		if ((mine & 0x7FFFFFFFu) != theirs && k->chk_bad++ < 12)
			fprintf(stderr, "rdmany: tb %s: early frame %llu: ring said slot %u len %u eof %u sof %u, the log says slot %u "
				"len %u eof %u sof %u err %u\n", k->l.spec, (unsigned long long)k->chk_next, RTBM_LOG_SLOT(mine),
				RTBM_LOG_LEN(mine), RTBM_LOG_EOF(mine), RTBM_LOG_SOF(mine), RTBM_LOG_SLOT(theirs), RTBM_LOG_LEN(theirs),
				RTBM_LOG_EOF(theirs), RTBM_LOG_SOF(theirs), theirs >> 31);
	}
	if (k->chk_next < k->rd && k->chk_next < logged)
		k->chk_next = logged < k->rd ? logged : k->rd;
}

/* The next frame as the controller or the extension gave it (rx_next's contract); tbk_rx_next below is this, with
 * the suite's faults in a test build. */
static int tbk_rx_take(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct tbk *k = (struct tbk *)l;

	/* RDMANY_TB_QOS: a thread that polls for the first time, and is not one of the engine's (tbq_app) */
	if (__builtin_expect(__atomic_load_n(&tbq_mode, __ATOMIC_RELAXED) != TBQ_OFF, 0) && __builtin_expect(!tbq_seen, 0))
		tbq_app();
	if (__builtin_expect(k->pend4 != TBK_PEND_NONE, 0)) {
		int p = tbk4_pending(k);

		if (p)
			return p > 0 ? 0 : -ENOLINK;    /* nothing can come before the lane is had */
	}
	if (k->via4 == 2)
		return tbk4_rx_quiet(k, data, len);     /* interface 4, ring mode before the unlock */
	if (k->ring_mode) {
		/* Acquire: the frame (in its slot, or in caller memory for a steered descriptor, and the witness there)
		 * is read after the word that says it is done, never before. The controller writes the frame and then
		 * the word; with a plain load arm64 may satisfy the frame's loads (the backend's, after this returns)
		 * before the word's, and hand out the frame that was in the slot one ring earlier. */
		uint32_t w = __atomic_load_n(&k->rxd[k->rx_tail].word, __ATOMIC_ACQUIRE);
		if (!(w & TBK_D_DONE)) {
			/* Nothing. An empty poll is the striped link's most frequent call, once per lane; it reads the
			 * descriptor and nothing else. The link's state (two loads, one in the status page) is looked at
			 * every 16th empty poll, and before any store into the register page (rx_bell looks again):
			 * the descriptor ring stays mapped until the close whatever became of the link (a loss removes
			 * the register pages only: rdmany_tb-macos-abi.h, memory types), so
			 * the load above is safe even on a link that is gone, and a frame is never handed out from one
			 * (the test below). A link gone is said at most 15 empty polls late. */
			if (!(++k->st_rx_empty & 15) && tbk_dead(k))
				return -EIO;
			/* RDMANY_TB_KEEP_WRITE_US, _READ_US: the keeper's tick, which may be the give-back */
			if (__builtin_expect(k->ka_ticks != 0, 0) && tbk_keep_tick(k))
				return 0;
			/* The descriptors posted again since the last write of the index go back, but not at the
			 * first quiet poll after a frame: that is where a thread is about to send its answer, and
			 * its doorbell would wait behind this register store (0.5 to 1 us per small message back to
			 * back, the Linux performance study's finding, as in tb_link_linux.c). They go at the first
			 * quiet poll after this link has sent (RDMANY_TB_RX_AFTER_TX, default on): the thread has
			 * answered and waits, whatever its rate of polls; or after rx_lazy quiet polls, for a link
			 * that only receives. A count of polls alone moves with the rate of polls: under the striped
			 * link this lane is polled more or less often per microsecond, and the give-back could fall
			 * just before the next send, which then waits for it (the register page is mapped uncached,
			 * the device attribute that completes a store at the controller, and the send's store fence
			 * waits for it). At most 15 descriptors are ever held back. */
			if (k->rx_bell != k->rx_head) {
				if (k->rx_sent && k->rx_after_tx) {
					k->st_bell_tx++;
				} else if (++k->rx_idle >= k->rx_lazy) {
					k->st_bell_lazy++;
				} else {
					return 0;
				}
				k->rx_idle = 0;
				k->rx_sent = 0;
				rx_bell(k);
			}
			return 0;
		}
		if (tbk_dead(k))
			return -EIO;
		tbk_rmb();                      /* done seen: the frame's bytes (slot or caller memory, the witness) after it */
		k->rx_idle = 0;
		k->rx_sent = 0;
		if (w & (TBK_D_CRC | TBK_D_POSTED)) {
			/* A frame that came damaged: its place is taken and its descriptor goes back, as for a good one; the
			 * backend decides (stage R2 asks the peer to send again; stage R1 gives the link up). A descriptor
			 * steered into caller memory lets go of its registration as a good one does. */
			tbk_bad_say(k, "receive descriptor", k->rx_tail, w, w & TBK_D_CRC ? "CRC" : "buffer overrun");
			if (k->rx_dva[k->rx_tail]) {
				struct tbk_reg *r = k->rx_dreg[k->rx_tail];
				k->rx_dva[k->rx_tail] = NULL;
				k->rx_guess[k->rx_tail] = 0;
				tbk_reg_unpin(k, r);
			}
			k->rx_count++;
			k->rx_tail = (k->rx_tail + 1) % k->ring;
			if (rx_post(k))
				return -EIO;
			if ((k->rx_head + k->ring - k->rx_bell) % k->ring >= 16) {
				k->st_bell_batch++;
				rx_bell(k);
			}
			return -EBADMSG;
		}
		*data = k->rxb + (size_t)k->rx_tail * RDMANY_LINK_FRAME;
		*len = TBK_D_LEN(w) ? TBK_D_LEN(w) : RDMANY_LINK_FRAME;
		if (k->rx_dva[k->rx_tail]) {
			/* the controller wrote this frame straight into caller memory */
			struct tbk_reg *r = k->rx_dreg[k->rx_tail];
			int given_up = !r->uses, guess = k->rx_guess[k->rx_tail];
			uint8_t *at = k->rx_dva[k->rx_tail];
			k->rx_dva[k->rx_tail] = NULL;
			k->rx_guess[k->rx_tail] = 0;
			tbk_reg_unpin(k, r);
			if (given_up) {
				fprintf(stderr, "rdmany: tb %s: a frame arrived in memory the caller has taken back\n", l->spec);
				return -EIO;
			}
			if (guess) {
				/* steered while with the controller: if the witness is still at its place, the controller
				 * had taken the slot's address already and the frame is in the slot */
				uint64_t w[2];
				tbk_witness(k, k->rx_count, w);
				if (memcmp(at, w, sizeof(w)) == 0)
					k->st_rx_missed++;
				else
					*data = at;
			} else {
				*data = at;
			}
		}
		k->rx_count++;
		k->rx_tail = (k->rx_tail + 1) % k->ring;
		/* the free descriptor goes back to the controller; the frame just handed out
		 * stays untouched until the ring has gone round */
		if (rx_post(k))
			return -EIO;
		if ((k->rx_head + k->ring - k->rx_bell) % k->ring >= 16) {
			k->st_bell_batch++;
			rx_bell(k);
		}
		return 1;
	}
	if (tbk_dead(k))
		return -EIO;
	uint64_t n = __atomic_load_n(&k->st->rx_frames, __ATOMIC_ACQUIRE);
	if (!k->rx_started) {
		k->rx_started = 1;
		if (n - k->rd > k->rx_slots / 2) {
			k->rd = k->chk_next = n;
			return 0;
		}
	}
	if (k->early_check)
		tbk_early_verify(k, n);
	if (n <= k->rd) {
		/* Nothing in the log beyond what was taken: has the controller already
		 * filled the next descriptor? Frame number rd is at descriptor
		 * rd % ring. When the extension handles frame m it posts that frame's
		 * slot again at descriptor (m - 1) % ring, so the descriptor of frame
		 * rd is intact until the extension has logged frame rd + 1. */
		if (!k->erd)
			return 0;
		const volatile struct tbk_desc *d = &k->erd[k->rd % k->ring];
		uint32_t w = __atomic_load_n(&d->word, __ATOMIC_ACQUIRE);    /* as in ring mode: the frame after the word */
		if (!(w & TBK_D_DONE) || (w & (TBK_D_CRC | TBK_D_POSTED)))
			return 0;               /* nothing, or an error: the log will tell */
		tbk_rmb();                      /* done seen: the descriptor's address and the frame's bytes after it */
		uint64_t a = d->addr;
		/* the address before the count that vouches for it: an acquire load keeps later loads after it, not
		 * this earlier one before it, and an address read after the extension has logged frame rd + 1 may
		 * already be the reposted slot's (the extension stores the count before it reposts: rxDone) */
		tbk_rmb();
		n = __atomic_load_n(&k->st->rx_frames, __ATOMIC_ACQUIRE);
		if (n <= k->rd + 1) {
			uint32_t slot = (k->last_slot + 1) % k->rx_slots;      /* the usual order */
			if (k->slot_addr[slot] != a)
				for (slot = 0; slot < k->rx_slots && k->slot_addr[slot] != a; slot++)
					;
			if (slot == k->rx_slots || !a)
				return 0;       /* a slot not learnt yet: this frame comes through the log */
			k->last_slot = slot;
			*data = k->rxb + (size_t)slot * RDMANY_LINK_FRAME;
			*len = TBK_D_LEN(w) ? TBK_D_LEN(w) : RDMANY_LINK_FRAME;
			if (k->early_check)
				k->chk[k->rd & (RTBM_RX_LOG - 1)] = RTBM_LOG_ENTRY(slot, *len, (w >> 12) & 0xF, (w >> 16) & 0xF, 0) | (1u << 31);
			if (k->early_check >= 2) {
				/* debugging: wait for the extension's log of this very frame and compare at once */
				uint32_t head[4];
				memcpy(head, *data, sizeof(head));
				for (unsigned spin = 0; __atomic_load_n(&k->st->rx_frames, __ATOMIC_ACQUIRE) <= k->rd && spin < 200000000u; spin++)
					rdmany_arch_pause();
				uint32_t e = k->log[k->rd & (RTBM_RX_LOG - 1)];
				const uint32_t *lw = (const uint32_t *)(k->rxb + (size_t)RTBM_LOG_SLOT(e) * RDMANY_LINK_FRAME);
				if (RTBM_LOG_SLOT(e) != slot || RTBM_LOG_LEN(e) != *len || memcmp(head, *data, sizeof(head)) || k->chk_bad < 2) {
					if (k->chk_bad++ < 16)
						fprintf(stderr, "rdmany: tb %s: early frame %llu at descriptor %llu: word %08x addr %llx -> slot %u len %u, "
							"head %08x %08x %08x %08x | log: slot %u len %u eof %u err %u, head now %08x %08x; logged %llu at entry\n",
							k->l.spec, (unsigned long long)k->rd, (unsigned long long)(k->rd % k->ring), w, (unsigned long long)a,
							slot, *len, head[0], head[1], head[2], head[3], RTBM_LOG_SLOT(e), RTBM_LOG_LEN(e), RTBM_LOG_EOF(e), e >> 31,
							lw[0], lw[1], (unsigned long long)n);
				}
			}
			k->rd++;
			k->st_early++;
			return 1;
		}
		/* the extension overtook this read: the frame is in its log */
	}
	k->st_logged++;
	if (n - k->rd > k->rx_slots) {
		fprintf(stderr, "rdmany: tb %s: %llu frames arrived unread with %u receive slots: frames overwritten\n", l->spec,
			(unsigned long long)(n - k->rd), k->rx_slots);
		return -EIO;
	}
	uint32_t e = k->log[k->rd & (RTBM_RX_LOG - 1)];
	if (e & RTBM_LOG_ERROR) {
		/* A completion with an error status: the extension has logged it and posted its command again (kmed's
		 * KMED_RXC_BAD), so its place is taken and nothing of it is handed out; the backend decides, as
		 * in ring mode. The status said is the last one the extension saw. */
		tbk_bad_say(k, "receive log entry", (uint32_t)(k->rd & (RTBM_RX_LOG - 1)), k->st->last_rx_status,
			    "the extension's last receive status");
		k->rd++;
		return -EBADMSG;
	}
	*data = k->rxb + (size_t)RTBM_LOG_SLOT(e) * RDMANY_LINK_FRAME;
	*len = RTBM_LOG_LEN(e);
	if (k->erd && RTBM_LOG_SLOT(e) < k->rx_slots) {
		/* learn where this slot is mapped, if the frame's descriptor is still as the controller left it */
		uint64_t a = k->erd[k->rd % k->ring].addr;
		tbk_rmb();                      /* the address before the count that vouches for it, as above */
		if (a && __atomic_load_n(&k->st->rx_frames, __ATOMIC_ACQUIRE) <= k->rd + 1)
			k->slot_addr[RTBM_LOG_SLOT(e)] = a;
		k->last_slot = RTBM_LOG_SLOT(e);
	}
	k->rd++;
	return 1;
}

static int tbk_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
#ifdef RDMANY_TESTING
	/* the suite's faults, on a frame whose place is taken already: dropped (never handed out: "none now", the next
	 * call goes on after it) or damaged (-EBADMSG), as the controller would report it */
	int rc = tbk_rx_take(l, data, len);

	if (rc == 1 && (g_tbk_drop.on || g_tbk_damage.on)) {
		if (tbf_hit(&g_tbk_drop, *data, *len))
			return 0;
		if (tbf_hit(&g_tbk_damage, *data, *len)) {
			tbk_bad_say((struct tbk *)l, "frame (the suite's fault, RDMANY_TB_LINK_DAMAGE)",
				    (uint32_t)__atomic_load_n(&g_tbk_damage.count, __ATOMIC_RELAXED), 0, "damaged on purpose");
			return -EBADMSG;
		}
	}
	return rc;
#else
	return tbk_rx_take(l, data, len);
#endif
}

/* ==== the extension's calls (rdmany_tb-macos-abi.h, interface 4) ======================================= */

/* An answer of interface 4 as the error number its header gives it; 1: a code the header does not give. */
static int tbk4_errno(kern_return_t r)
{
	switch (r) {
	case KERN_SUCCESS:
		return 0;
	case kIOReturnBusy:
		return -EAGAIN;
	case kIOReturnExclusiveAccess:
		return -EBUSY;
	case kIOReturnNotResponding:
		return -ENOTCONN;
	case kIOReturnOffline:
		return -ESHUTDOWN;
	case kIOReturnNotAttached:
		return -ENETDOWN;
	case kIOReturnNotPermitted:
		return -EPERM;
	case kIOReturnNotPrivileged:
		return -EACCES;
	case kIOReturnBadArgument:
		return -EINVAL;
	case kIOReturnNotFound:
		return -ENOENT;
	case kIOReturnNoSpace:
		return -ENOSPC;
	case kIOReturnNoMemory:
		return -ENOMEM;
	case kIOReturnUnsupported:
		return -EOPNOTSUPP;
	default:
		return 1;
	}
}

/* A call of interface 4 that failed, said with its code, and its error number: -EIO for a code the header does not
 * give, and for a success whose answer was too short (r 0). */
static int tbk4_said(const struct tbk *k, const char *what, kern_return_t r)
{
	int e = tbk4_errno(r);

	fprintf(stderr, "rdmany: tb %s: %s: 0x%x (%s)\n", k->l.spec, what, r,
		e == 1 ? "not a code of interface 4" : e ? strerror(-e) : "an answer too short");
	return e == 1 || !e ? -EIO : e;
}

static const char *tbk4_state(uint32_t s)
{
	static const char *const name[] = { "none", "setup", "rings", "quiet", "heard", "parked", "stopped", "destroyed",
					    "lost", "leaked" };

	return s < sizeof(name) / sizeof(name[0]) ? name[s] : "unknown";
}

/* The trust ceiling's line, said only where the ceiling is the cause: ring mode asked of an extension whose ceiling is
 * below 2, as INFO gave it before a claim or as a claim's answer carries it. A claim the extension refused is said by
 * what refused it (tbk4_refused), the ceiling among the causes. */
static void tbk4_ceiling(const struct tbk *k, uint32_t ceiling)
{
	fprintf(stderr, "rdmany: tb %s: ring mode needs the extension's trust ceiling at %u (writable descriptors and register "
		"pages), and this extension's is %u (\"%s\" in its property list): ring mode refused; RDMANY_TB_MODE=kernel "
		"needs no ceiling\n", k->l.spec, RTBM_TRUST_REGS, ceiling, RTBM_PROP_TRUST_MAX);
}

/* A fault of this link: no access to its pages from here on, its calls answer -EIO (tbk_give_up). */
static int tbk4_fail(struct tbk *k)
{
	tbk_give_up(k);
	return -1;
}

/* Only the end of the service is a notice of the link's end: any client may open the service and close it again (INFO; a claim that finds the lane taken, as this process's own second lane does),
 * and that is no loss. At a loss the extension clears link_alive first and removes the register-page maps. */
static void tbk4_interest(void *ctx, io_service_t service, natural_t type, void *arg)
{
	struct tbk *k = ctx;
	(void)service;
	(void)arg;
	if (type == kIOMessageServiceIsTerminated) {
		__atomic_store_n(&k->gone, 1, __ATOMIC_SEQ_CST);
		fprintf(stderr, "rdmany: tb %s: the link's service is gone (message 0x%x): the cable was pulled or the other host "
			"restarted\n", k->l.spec, (unsigned)type);
	}
}

/* MAP: the mapping the extension made in this task for one memory type, and its length. */
static void *tbk4_map(struct tbk *k, uint32_t type, size_t *size)
{
	uint64_t in = type, o[2] = { 0, 0 };
	uint32_t n = 2;
	kern_return_t r = IOConnectCallScalarMethod(k->conn, RTBM_SEL_MAP, &in, 1, o, &n);

	if (r == KERN_SUCCESS)
		k->maps4 |= 1u << type;         /* removed at the close, whatever follows */
	if (r != KERN_SUCCESS || n < 2 || !o[0]) {
		char what[40];
		snprintf(what, sizeof(what), "MAP of memory type %u", type);
		tbk4_said(k, what, r);
		return NULL;
	}
	if (size)
		*size = (size_t)o[1];
	return (void *)(uintptr_t)o[0];
}

static void tbk4_unmap(struct tbk *k, uint32_t type)
{
	uint64_t in = type;
	kern_return_t r;

	if (!(k->maps4 & (1u << type)))
		return;
	k->maps4 &= ~(1u << type);
	r = IOConnectCallScalarMethod(k->conn, RTBM_SEL_UNMAP, &in, 1, NULL, NULL);
	if (r != KERN_SUCCESS && k->verbose)
		fprintf(stderr, "rdmany: tb %s: UNMAP of memory type %u: 0x%x\n", k->l.spec, type, r);
}

/* Open a lane service, ask for the notice of its end, read its INFO (the whole structure). */
static int tbk4_attach(struct tbk *k, io_service_t svc, struct rtbm_info *inf)
{
	size_t sz = sizeof(*inf);
	kern_return_t r;

	__atomic_store_n(&k->gone, 0, __ATOMIC_SEQ_CST);        /* a notice of a service left before this one is not this one's */
	if ((r = IOServiceOpen(svc, mach_task_self(), 0, &k->conn)) != KERN_SUCCESS) {
		k->conn = 0;
		/* Never another process's hold: opening a lane service claims nothing, and any number of clients may be open
		 * at once (rdmany_tb-macos-abi.h, OPENING); a held cable is refused at the claim (tbk4_taken). An open is
		 * refused by the system: a service that ends as its cable goes, a process the system does not let open the
		 * extension's client. Said plainly; the system's code under RDMANY_DEBUG */
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension's service for this cable could not be opened: the cable may "
			"be going away, or this process may not open it (a sandbox)\n", k->name);
		if (k->verbose)
			fprintf(stderr, "rdmany: tb %s: IOServiceOpen: 0x%x\n", k->l.spec, r);
		return -ENODEV;
	}
	k->note_port = IONotificationPortCreate(kIOMainPortDefault);
	if (k->note_port) {
		IONotificationPortSetDispatchQueue(k->note_port, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
		if (IOServiceAddInterestNotification(k->note_port, svc, kIOGeneralInterest, tbk4_interest, k, &k->note) !=
		    KERN_SUCCESS)
			k->note = 0;
	}
	if (!k->note && k->ring_mode) {
		fprintf(stderr, "rdmany: tb %s: no notice of the link's end can be had: ring mode refused\n", k->l.spec);
		return -ENODEV;
	}
	memset(inf, 0, sizeof(*inf));
	r = IOConnectCallStructMethod(k->conn, RTBM_SEL_INFO, NULL, 0, inf, &sz);
	if (r != KERN_SUCCESS || inf->abi != RTBM_ABI || sz < sizeof(*inf)) {
		fprintf(stderr, "rdmany: tb %s: extension interface %u (INFO 0x%x, %zu bytes) on a service of interface 4's class: "
			"this library knows interface 4, with an INFO of %zu bytes\n", k->l.spec, r == KERN_SUCCESS ? inf->abi : 0, r,
			sz, sizeof(*inf));
		return -ENODEV;
	}
	return 0;
}

static void tbk4_detach(struct tbk *k)
{
	if (k->note)
		IOObjectRelease(k->note);
	if (k->note_port)
		IONotificationPortDestroy(k->note_port);
	if (k->conn)
		IOServiceClose(k->conn);
	k->note = 0;
	k->note_port = NULL;
	k->conn = 0;
}

/* CLAIM, one call. "Busy" is never repeated here: the extension answers it for a parked lane of the geometry asked
 * whose previous owner left transmit frames pending (it hands the lane over only once they have left: kmed_claim in
 * kernel-mediated mode, the link core's lcore_claim in ring mode), and while a lane is being torn down. The open then
 * opens the link without its lane (tbk4_defer) and the link's calls make the claim again (tbk4_pending). A success
 * with an answer too short reads as result 0, which the caller refuses. */
static kern_return_t tbk4_claim(struct tbk *k, const struct rtbm_claim *cl, struct rtbm_claim_out *co)
{
	size_t sz = sizeof(*co);
	kern_return_t r;

	memset(co, 0, sizeof(*co));
	r = IOConnectCallStructMethod(k->conn, RTBM_SEL_CLAIM, cl, sizeof(*cl), co, &sz);
	if (r == KERN_SUCCESS && sz < sizeof(*co))
		co->result = 0;
	return r;
}

/* The wire hops a claim asks, for a line: "wire hops 9 out 9 in", or "the first free wire hop from 8". */
static const char *tbk4_hops(const struct rtbm_claim *cl, char *buf, size_t n)
{
	if (cl->hop_out)
		snprintf(buf, n, "wire hops %u out %u in", cl->hop_out, cl->hop_in ? cl->hop_in : cl->hop_out);
	else
		snprintf(buf, n, "the first free wire hop from %u", RTBM_HOP_FIRST);
	return buf;
}

/*
 * A claim refused because the lane is taken (CLAIM answered ExclusiveAccess: EBUSY), said in one plain line by its
 * cause, as INFO tells it right after the refusal. The extension keeps no owner's name (naming the holder is on its list
 * after 0.2), so a holder is not named. The causes:
 *   - another client of the service owns the lane (RTBM_INFO_OWNER_OTHER), and no link of this process holds that ring
 *     pair: another process. This release allows one process per cable at each end; the line is the Linux link's, word
 *     for word;
 *   - a link of this process holds it (one ring pair more than the cable's two asked, or a second device over one
 *     cable): said so;
 *   - nobody owns it and a lane is parked there (RTBM_ST_PARKED), left by an earlier process under another geometry or
 *     mode than this claim's (one of the same would have been adopted, or answered busy and awaited: tbk4_defer). With
 *     transmit frames pending: they leave when the peer's next process opens its end, and the extension tears the lane
 *     down by itself once they have not moved for RTBM_PARK_TEARDOWN_MS. With none and kept (RTBM_CLAIM_KEEP, a policy
 *     only root may ask): it stays until root's TEARDOWN, which the extension's test tool makes (rtbm_tool teardown
 *     <cable> <channel>, <cable> being this link's position, the same number in both). With none and not kept: the
 *     sink of a release's grace (RTBM_RELEASE_GRACE_MS), which the extension tears down by itself;
 *   - none of these (the holder left between the two calls, a teardown under way, INFO not read): both causes, and try
 *     again.
 * The extension's code and what INFO said are said under RDMANY_DEBUG only. `what` names the call for that line.
 */
static void tbk4_taken(struct tbk *k, const char *what, kern_return_t r)
{
	struct rtbm_info inf;
	size_t sz = sizeof(inf);
	kern_return_t ri = kIOReturnUnsupported;
	int look = 1;

#ifdef RDMANY_TESTING
	/* RDMANY_TEST_TB_NO_OWNER_LOOK=1, the suite's build only: the refusal is said without INFO's look, in the one line
	 * that names every cause, as it was before this release's plain lines (test_kext_claim's runs that must fail) */
	look = env_u64("RDMANY_TEST_TB_NO_OWNER_LOOK", 0) != 1;
#endif
	memset(&inf, 0, sizeof(inf));
	if (!look) {
		if (k->verbose)
			fprintf(stderr, "rdmany: tb %s: %s: 0x%x (%s); INFO not read after it (test build)\n", k->l.spec, what, r,
				strerror(EBUSY));
	} else {
		ri = IOConnectCallStructMethod(k->conn, RTBM_SEL_INFO, NULL, 0, &inf, &sz);
		look = ri == KERN_SUCCESS && sz >= sizeof(inf) && inf.abi == RTBM_ABI;
		if (k->verbose)
			fprintf(stderr, "rdmany: tb %s: %s: 0x%x (%s); INFO after it: 0x%x, flags 0x%x, state %s, %u transmit "
				"frames pending, claim flags 0x%x\n", k->l.spec, what, r, strerror(EBUSY), ri, inf.flags,
				tbk4_state(inf.state), inf.tx_pending, inf.claim_flags);
	}
	if (look && (inf.flags & RTBM_INFO_OWNER_OTHER) && tbk_self_holds(k->held_key, k->l.port, k->channel))
		fprintf(stderr, "rdmany: tb %s: this process holds the cable's ring pair on channel %d already, through another of "
			"its links (a cable has two ring pairs)\n", k->l.spec, k->channel);
	else if (look && (inf.flags & RTBM_INFO_OWNER_OTHER))
		fprintf(stderr, "rdmany: %s: the cable is held by another process; this release allows one process per cable: end "
			"that process, or use another cable\n", k->name);
	else if (look && inf.state == RTBM_ST_PARKED && inf.tx_pending)
		fprintf(stderr, "rdmany: %s: a lane left by an earlier process still holds frames for the peer; it is freed when the "
			"peer's next process opens its end of the cable, or by the extension itself once they have not moved for %u s "
			"(docs/troubleshooting.md)\n", k->name, RTBM_PARK_TEARDOWN_MS / 1000u);
	else if (look && inf.state == RTBM_ST_PARKED && (inf.claim_flags & RTBM_CLAIM_KEEP))
		fprintf(stderr, "rdmany: %s: a lane an earlier process kept for the peer (RDMANY_TB_KEEP=1) is parked on this cable "
			"under another geometry or mode; root can tear it down: sudo rtbm_tool teardown %d %d "
			"(docs/troubleshooting.md)\n", k->name, atoi(k->l.spec), k->channel);
	else if (look && inf.state == RTBM_ST_PARKED)
		fprintf(stderr, "rdmany: %s: a lane left by an earlier process is still parked on this cable, with nothing pending; "
			"the extension frees it by itself within a few seconds: try again then (docs/troubleshooting.md)\n", k->name);
	else
		fprintf(stderr, "rdmany: %s: the cable's lane is taken, by another process or by a lane an earlier process left "
			"there; try again in a few seconds (docs/troubleshooting.md)\n", k->name);
}

/*
 * A claim refused as not privileged (CLAIM answered NotPrivileged: EACCES) or not permitted (NotPermitted: EPERM), said
 * in one plain line by what refused it. The extension answers the code alone; its causes are those of its header
 * (rdmany_tb-macos-abi.h, CLAIM), checked in this order, and this link knows enough to tell which one it met: what it
 * asked (cl), the trust ceiling INFO gave at the attach (the personality's, the one the claim is checked against),
 * whether this process is an administrator (root, as the extension's kIOClientPrivilegeAdministrator), and INFO's state.
 * NotPrivileged:
 *   - RTBM_CLAIM_KEEP (RDMANY_TB_KEEP=1) from a process that is not an administrator;
 *   - the trust ceiling: kernel-mediated mode with queue flags other than an ordinary lane's (RDMANY_TB_QFLAGS; this
 *     link never sets the commands' modes) below the ceiling 2; ring mode below 1, or the eager claim below 2 (this
 *     link refuses ring mode below 2 before it claims: tbk4_open);
 *   - the personality's group (RTBM_PROP_GROUP), when this process is neither an administrator nor a member of it;
 *   - none of these (an administrator, the ceiling enough): a reason this link does not know.
 * NotPermitted: a lane left unusable by a teardown that gave up (INFO's state leaked: the service refuses everything
 * until the Mac restarts); otherwise a client that owns a lane already, or a claim from another task than the one that
 * opened the connection while the personality names a group, neither of which this link makes.
 * The ceiling is named only where it is the cause: before this, every NotPrivileged was said as the ceiling INFO gave
 * ("this extension's is 2 ... ring mode refused"), in kernel-mediated mode too. The extension's code is said under
 * RDMANY_DEBUG only. `what` names the call for that line.
 */
static void tbk4_refused(struct tbk *k, const char *what, kern_return_t r, const struct rtbm_info *inf,
			 const struct rtbm_claim *cl)
{
	int e = tbk4_errno(r), admin = geteuid() == 0;
	uint32_t ceiling = inf->trust_ceiling;
	int odd_kmed = cl->mode == RTBM_MODE_KMED && ((cl->tx_qflags != RTBM_UNSET32 && cl->tx_qflags != 4u) ||
						      (cl->rx_qflags != RTBM_UNSET32 && cl->rx_qflags != 0u));

#ifdef RDMANY_TESTING
	const char *v;

	/* the suite's build only. RDMANY_TEST_TB_ADMIN=0 or 1: this process counted as an administrator or not, whoever
	 * runs the test. RDMANY_TEST_TB_REFUSAL_AS_CEILING=1: the refusal said as it was before these lines, its code and
	 * then, for NotPrivileged, the ceiling INFO gave, whatever refused (test_kext_claim's run that must fail) */
	if ((v = getenv("RDMANY_TEST_TB_ADMIN")) && *v)
		admin = atoi(v) != 0;
	if (env_u64("RDMANY_TEST_TB_REFUSAL_AS_CEILING", 0) == 1) {
		if (tbk4_said(k, what, r) == -EACCES)
			tbk4_ceiling(k, ceiling);
		return;
	}
#endif
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: %s: 0x%x (%s); INFO at the attach: trust ceiling %u, state %s; %s mode, claim "
			"flags 0x%x, queue flags 0x%x 0x%x; %san administrator\n", k->l.spec, what, r, strerror(-e), ceiling,
			tbk4_state(inf->state), cl->mode == RTBM_MODE_RING ? "ring" : "kernel", cl->flags, cl->tx_qflags,
			cl->rx_qflags, admin ? "" : "not ");
	if (e == -EACCES && (cl->flags & RTBM_CLAIM_KEEP) && !admin)
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refused this process the cable: a lane kept between "
			"processes (RDMANY_TB_KEEP=1) is an administrator's to ask, and this process is not one: unset "
			"RDMANY_TB_KEEP\n", k->name);
	else if (e == -EACCES && odd_kmed && ceiling < RTBM_TRUST_REGS)
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refused the claim: kernel-mediated mode with queue flags "
			"other than an ordinary lane's (RDMANY_TB_QFLAGS) needs its trust ceiling at %u, and this extension's is "
			"%u (\"%s\" in its property list): unset RDMANY_TB_QFLAGS\n", k->name, RTBM_TRUST_REGS, ceiling,
			RTBM_PROP_TRUST_MAX);
	else if (e == -EACCES && cl->mode == RTBM_MODE_RING && ceiling < RTBM_TRUST_REGS)
		tbk4_ceiling(k, ceiling);
	else if (e == -EACCES && !admin)
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refused this process the cable: only an administrator or a "
			"member of the group its property list names (\"%s\") may claim a lane, and this process is neither\n",
			k->name, RTBM_PROP_GROUP);
	else if (e == -EACCES)
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refused the claim as not privileged, for a reason this "
			"library does not know: this process is an administrator, and the trust ceiling (%u) allows %s mode\n",
			k->name, ceiling, cl->mode == RTBM_MODE_RING ? "ring" : "kernel-mediated");
	else if (inf->state == RTBM_ST_LEAKED)
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refuses every claim on this ring pair until the Mac restarts: "
			"a teardown there gave up waiting (state leaked)\n", k->name);
	else
		fprintf(stderr, "rdmany: %s: the rdmany_tb extension refused the claim as not permitted, which it answers to a "
			"client that owns a lane already, or to a claim from another task than the one that opened its service when "
			"its property list names a group (\"%s\")\n", k->name, RTBM_PROP_GROUP);
}

static uint64_t tbk_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The rings' control words, as the family wrote them when it enabled the rings: bit 31 valid, bit 28 end-to-end flow
 * control, and on the receive ring the transmit ring whose frames carry its credits. Read at a ring-mode open, and only
 * after a look at link_alive. */
static int tbk4_ctl_words(struct tbk *k, const volatile uint8_t *txr, const volatile uint8_t *rxr)
{
	if (tbk_dead(k)) {
		fprintf(stderr, "rdmany: tb %s: the link went before the rings' control words could be read\n", k->l.spec);
		return -EIO;
	}
	uint32_t txc = *(const volatile uint32_t *)(txr + 0x10), rxc = *(const volatile uint32_t *)(rxr + 0x10);
	uint32_t rxm = *(const volatile uint32_t *)(rxr + 0x14);
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: ring control words: transmit 0x%08x, receive 0x%08x (end-to-end flow control %s/%s, "
			"credits on transmit ring %u), receive frame masks 0x%08x\n", k->l.spec, txc, rxc, txc & (1u << 28) ? "on" : "off",
			rxc & (1u << 28) ? "on" : "off", (rxc >> 12) & 0x7F, rxm);
	if (!(txc & (1u << 31)) || !(rxc & (1u << 31))) {
		fprintf(stderr, "rdmany: tb %s: a ring is not enabled (control words 0x%08x, 0x%08x)\n", k->l.spec, txc, rxc);
		return -EIO;
	}
	if (((k->e2e & 1) && !(txc & (1u << 28))) || ((k->e2e & 2) && !(rxc & (1u << 28)))) {
		fprintf(stderr, "rdmany: tb %s: end-to-end flow control was asked for and is not in the rings' control words "
			"(0x%08x, 0x%08x): refusing ring mode\n", k->l.spec, txc, rxc);
		return -EIO;
	}
	return 0;
}

/* UNLOCK with one key. An answer too short holds no level (all zero). */
static kern_return_t tbk4_unlock_key(struct tbk *k, uint64_t key, struct rtbm_unlock_out *u)
{
	size_t sz = sizeof(*u);
	kern_return_t r;

	memset(u, 0, sizeof(*u));
	r = IOConnectCallMethod(k->conn, RTBM_SEL_UNLOCK, &key, 1, NULL, 0, NULL, NULL, u, &sz);
	if (r == KERN_SUCCESS && sz < sizeof(*u))
		memset(u, 0, sizeof(*u));
	return r;
}

/* The device addresses of the two buffers, from the answer to UNLOCK DESC: the ranges every descriptor address is
 * checked against (tbk_in_range). */
static int tbk4_dma(struct tbk *k, const struct rtbm_unlock_out *u)
{
	if (!(u->unlock & RTBM_UNLOCKED_DESC) || !u->tx_dma || !u->rx_dma || u->tx_len < RTBM_TX_BYTES ||
	    u->rx_len < (uint64_t)RTBM_RX_SLOTS * RTBM_FRAME) {
		fprintf(stderr, "rdmany: tb %s: the unlock answered levels 0x%x, transmit buffer at device address 0x%llx length "
			"0x%llx, receive buffer at 0x%llx length 0x%llx: not usable\n", k->l.spec, u->unlock,
			(unsigned long long)u->tx_dma, (unsigned long long)u->tx_len, (unsigned long long)u->rx_dma,
			(unsigned long long)u->rx_len);
		return -1;
	}
	k->tx_iova = u->tx_dma;
	k->tx_iova_end = u->tx_dma + u->tx_len;
	k->rx_iova = u->rx_dma;
	k->rx_iova_end = u->rx_dma + u->rx_len;
	return 0;
}

/* The writable views, once both levels are held: the two descriptor rings and the two register pages (the extension
 * maps the pages uncached). They become the link's rings only when all four are there. */
static int tbk4_map_rw(struct tbk *k)
{
	size_t dsz = (size_t)k->ring * sizeof(struct tbk_desc), a = 0, b = 0, c = 0, d = 0;
	volatile struct tbk_desc *txd = NULL, *rxd = NULL;
	volatile uint8_t *txr = NULL, *rxr = NULL;

	if (!(txd = tbk4_map(k, RTBM_MEM_TX_DESC_RW, &a)) || !(rxd = tbk4_map(k, RTBM_MEM_RX_DESC_RW, &b)) ||
	    !(txr = tbk4_map(k, RTBM_MEM_TX_REGS_RW, &c)) || !(rxr = tbk4_map(k, RTBM_MEM_RX_REGS_RW, &d)))
		return -1;
	if (a < dsz || b < dsz || c < TBK4_REGS_MIN || d < TBK4_REGS_MIN) {
		fprintf(stderr, "rdmany: tb %s: writable maps of %zu and %zu bytes for rings of %zu, register pages of %zu and %zu "
			"bytes: too small\n", k->l.spec, a, b, dsz, c, d);
		return -1;
	}
	k->txd = txd;
	k->rxd = rxd;
	k->txr = txr;
	k->rxr = rxr;
	return 0;
}

/* Ring mode before the unlock: the receive descriptors given back since the last time, [rx_bell, rx_head), go to the
 * extension, which writes them (descriptor i at receive slot i) and the ring's index. 0 (perhaps not all of them, on
 * "busy"), or -1: the link is given up. */
static int tbk4_rx_flush(struct tbk *k)
{
	while (k->rx_bell != k->rx_head) {
		struct rtbm_post p;
		uint64_t state = 0;
		uint32_t pos = k->rx_bell, n = 0, nout = 1;
		kern_return_t r;

		if (tbk_dead(k))
			return -1;
		memset(&p, 0, sizeof(p));
		for (; pos != k->rx_head && n < RTBM_POST_MAX; pos = (pos + 1) % k->ring, n++)
			p.e[n].slot = pos;
		p.ring = RTBM_RING_RX;
		p.count = n;
		r = IOConnectCallMethod(k->conn, RTBM_SEL_POST, NULL, 0, &p, sizeof(p), &state, &nout, NULL, NULL);
		if (r == kIOReturnBusy)
			return 0;
		if (r != KERN_SUCCESS) {
			tbk4_said(k, "POST (receive)", r);
			return tbk4_fail(k);
		}
		k->st_posts4++;
		if (nout && state == RTBM_ST_HEARD)
			k->heard4 = 1;          /* the extension promoted the lane on this call */
		k->rx_bell = pos;
	}
	return 0;
}

/* The sends through the extension (tbk_submit hands them here). Kernel mode: SEND; while nothing was heard the
 * extension answers "busy" to a frame when one is outstanding and "not responding" to a burst of several (R1): both
 * mean "not now", and nothing was sent. Ring mode before the unlock: POST, the extension writing the descriptors at its
 * own index, which this link follows; "busy" while nothing was heard and a frame is outstanding, or the ring full. */
static int tbk4_submit(struct tbk *k, uint32_t slot, uint32_t frames, size_t len)
{
	struct rtbm_post p;
	uint64_t state = 0;
	uint32_t nout = 1;
	kern_return_t r;
	int e;

	if (tbk_dead(k))
		return -EIO;
	if (k->via4 == 1) {
		uint64_t in[2] = { (uint64_t)slot * RDMANY_LINK_FRAME, len };
		r = IOConnectCallScalarMethod(k->conn, RTBM_SEL_SEND, in, 2, NULL, NULL);
		if (r == KERN_SUCCESS) {
			k->sub += frames;
			return 0;
		}
		if (r == kIOReturnNoResources)
			return -EAGAIN;
		e = tbk4_errno(r);
		if (e == -EAGAIN || e == -ENOTCONN)
			return -EAGAIN;
		tbk4_said(k, "SEND", r);
		return tbk_give_up(k);          /* -EIO is "the link is gone": it is, from here on */
	}
	/* POST: the slots of the whole burst were checked by tbk_submit before this call; the extension writes all its
	 * entries or none, and a refusal other than "not now" gives the link up, as at a receive POST (tbk4_rx_flush) */
	if (frames > RTBM_POST_MAX)
		return tbk_give_up(k);
	if (k->sub - k->done + frames > k->ring - 1) {
		tbk_reap(k);
		if (k->sub - k->done + frames > k->ring - 1)
			return -EAGAIN;
	}
	memset(&p, 0, sizeof(p));
	p.ring = RTBM_RING_TX;
	p.count = frames;
	for (uint32_t f = 0; f < frames; f++) {
		size_t flen = f + 1 == frames ? len - (size_t)f * RDMANY_LINK_FRAME : RDMANY_LINK_FRAME;
		p.e[f].slot = slot + f;
		p.e[f].word = (uint32_t)(flen & 0xFFF) | TBK_D_EOF(f + 1 == frames ? 3 : 2) | TBK_D_SOF(1);
	}
	r = IOConnectCallMethod(k->conn, RTBM_SEL_POST, NULL, 0, &p, sizeof(p), &state, &nout, NULL, NULL);
	if (r == KERN_SUCCESS) {
		k->st_posts4++;
		k->tx_head = (k->tx_head + frames) % k->ring;
		k->sub += frames;
		if (nout && state == RTBM_ST_HEARD)
			k->heard4 = 1;
		return 0;
	}
	e = tbk4_errno(r);
	if (e == -EAGAIN || e == -ENOTCONN)
		return -EAGAIN;
	tbk4_said(k, "POST (transmit)", r);
	return tbk_give_up(k);
}

/* Ring mode, the peer heard: UNLOCK with its two keys in order hands the descriptors, then the index registers, to this
 * process, and from here on this file's ring-mode path runs (via4 0). Until now the extension wrote every
 * descriptor: what it holds of the two rings' indexes must be what this link holds (CHECK). 1: done; 0: not yet (not
 * heard, or a give-back still to be written by the extension); -1: the link is given up (the extension no longer
 * writes the descriptors, and this process cannot). */
static int tbk4_unlock(struct tbk *k)
{
	struct rtbm_unlock_out u;
	struct rtbm_check ck;
	size_t csz = sizeof(ck);
	kern_return_t r;

	if (k->via4 != 2)
		return k->via4 ? -1 : 1;
	if (tbk_dead(k) || tbk4_rx_flush(k) < 0)
		return -1;
	if (k->rx_bell != k->rx_head)
		return 0;
	k->st_unlocks4++;
	r = tbk4_unlock_key(k, RTBM_UNLOCK_DESC, &u);
	if (r == kIOReturnNotResponding) {
		k->heard4 = 0;                  /* not heard yet: asked again after the next frame */
		return 0;
	}
	if (r == kIOReturnBusy)
		return 0;
	if (r != KERN_SUCCESS) {
		tbk4_said(k, "UNLOCK (descriptors)", r);
		return tbk4_fail(k);
	}
	if (tbk4_dma(k, &u))
		return tbk4_fail(k);
	memset(&ck, 0, sizeof(ck));
	r = IOConnectCallStructMethod(k->conn, RTBM_SEL_CHECK, NULL, 0, &ck, &csz);
	if (r != KERN_SUCCESS || csz < sizeof(ck)) {
		tbk4_said(k, "CHECK of the rings' indexes", r);
		return tbk4_fail(k);
	}
	if (ck.tx_head != k->tx_head || ck.rx_head != k->rx_head ||
	    ((ck.flags & RTBM_CHECK_WORDS) && ((ck.tx_word >> 16) != k->tx_head || (ck.rx_word & 0xFFFFu) != k->rx_head))) {
		fprintf(stderr, "rdmany: tb %s: the extension's ring indexes (transmit %u, receive %u; index words 0x%08x, 0x%08x%s) "
			"are not this link's (%u, %u)\n", k->l.spec, ck.tx_head, ck.rx_head, ck.tx_word, ck.rx_word,
			ck.flags & RTBM_CHECK_WORDS ? "" : ", not read", k->tx_head, k->rx_head);
		return tbk4_fail(k);
	}
	r = tbk4_unlock_key(k, RTBM_UNLOCK_REGS, &u);
	if (r != KERN_SUCCESS || !(u.unlock & RTBM_UNLOCKED_REGS)) {
		tbk4_said(k, "UNLOCK (register pages)", r);
		return tbk4_fail(k);
	}
	if (tbk4_map_rw(k))
		return tbk4_fail(k);
	tbk4_unmap(k, RTBM_MEM_TX_DESC);        /* the read-only views of the quiet stage */
	tbk4_unmap(k, RTBM_MEM_RX_DESC);
	k->via4 = 0;
	k->heard4 = 0;
	tbk_probe_loads(k);
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: the lane has heard its peer: rings driven from this process from now on (buffers at "
			"device addresses 0x%llx and 0x%llx, indexes %u and %u, after %llu POST calls)\n", k->l.spec,
			(unsigned long long)k->tx_iova, (unsigned long long)k->rx_iova, k->tx_head, k->rx_head,
			(unsigned long long)k->st_posts4);
	return 1;
}

/* Ring mode before the unlock: frames are taken from the receive ring through its read-only view, and the
 * descriptors given back go through the extension (tbk4_rx_flush). A clean frame is the peer heard: at the
 * next call the rings are taken over (tbk4_unlock) and the ring-mode path runs. */
static int tbk4_rx_quiet(struct tbk *k, const uint8_t **data, uint32_t *len)
{
	if (tbk_dead(k))
		return -EIO;
	if (k->heard4) {
		int u = tbk4_unlock(k);
		if (u > 0)
			return tbk_rx_take(&k->l, data, len);
		if (u < 0)
			return -EIO;
	}
	/* Nothing can have arrived in a descriptor the controller was not given, and one that waits to be given back
	 * still shows its previous frame (tb_link_linux.c's rule for the same stage). */
	if (k->rx_tail == k->rx_bell)
		return tbk4_rx_flush(k) < 0 ? -EIO : 0;
	uint32_t w = k->rxd[k->rx_tail].word;
	if (!(w & TBK_D_DONE)) {
		if (k->rx_bell != k->rx_head && ++k->rx_idle >= k->rx_lazy) {
			k->rx_idle = 0;
			if (tbk4_rx_flush(k) < 0)
				return -EIO;
		}
		return 0;
	}
	tbk_rmb();                              /* done seen: the frame's bytes after it */
	k->rx_idle = 0;
	if (w & (TBK_D_CRC | TBK_D_POSTED)) {
		/* damaged: its place is taken and its descriptor goes back, as below for a good one; the peer counts as
		 * heard at a clean frame only (heard4), which its resend is */
		tbk_bad_say(k, "receive descriptor", k->rx_tail, w, w & TBK_D_CRC ? "CRC" : "buffer overrun");
		k->rx_count++;
		k->rx_tail = (k->rx_tail + 1) % k->ring;
		k->rx_head = (k->rx_head + 1) % k->ring;
		k->rx_posted++;
		if ((k->rx_head + k->ring - k->rx_bell) % k->ring >= 16)
			tbk4_rx_flush(k);       /* a failure ends the link at the next call */
		return -EBADMSG;
	}
	*data = k->rxb + (size_t)k->rx_tail * RDMANY_LINK_FRAME;
	*len = TBK_D_LEN(w) ? TBK_D_LEN(w) : RDMANY_LINK_FRAME;
	k->heard4 = 1;
	k->rx_count++;
	k->rx_tail = (k->rx_tail + 1) % k->ring;
	/* the descriptor at rx_head goes back (receive slot rx_head), written by the extension at the next flush; the frame
	 * just handed out stays untouched until the ring has gone round */
	k->rx_head = (k->rx_head + 1) % k->ring;
	k->rx_posted++;
	if ((k->rx_head + k->ring - k->rx_bell) % k->ring >= 16)
		tbk4_rx_flush(k);               /* a failure ends the link at the next call */
	return 1;
}

/* Ring mode at the quiet stage: read-only views of the two rings; the control words through read-only views of the
 * register pages, removed again at once; this link's indexes from the extension's (the claim's answer); on an adopted
 * lane what came in for the previous owner given back unread, as tb_link_linux.c does. */
static int tbk4_quiet_start(struct tbk *k, const struct rtbm_claim_out *co)
{
	size_t dsz = (size_t)k->ring * sizeof(struct tbk_desc), a = 0, b = 0;
	const volatile uint8_t *txr, *rxr = NULL;
	const char *v;
	int rc;

	k->txd = tbk4_map(k, RTBM_MEM_TX_DESC, &a);
	k->rxd = k->txd ? tbk4_map(k, RTBM_MEM_RX_DESC, &b) : NULL;
	if (!k->txd || !k->rxd || a < dsz || b < dsz) {
		if (k->txd && k->rxd)
			fprintf(stderr, "rdmany: tb %s: maps of %zu and %zu bytes for rings of %zu\n", k->l.spec, a, b, dsz);
		return -1;
	}
	txr = tbk4_map(k, RTBM_MEM_TX_REGS, &a);
	if (txr)
		rxr = tbk4_map(k, RTBM_MEM_RX_REGS, &b);
	rc = txr && rxr && a >= TBK4_REGS_MIN && b >= TBK4_REGS_MIN ? tbk4_ctl_words(k, txr, rxr) : -1;
	tbk4_unmap(k, RTBM_MEM_TX_REGS);
	tbk4_unmap(k, RTBM_MEM_RX_REGS);
	if (rc)
		return -1;
	k->tx_head = k->tx_tail = co->tx_head;
	k->rx_tail = co->rx_tail;
	k->rx_head = k->rx_bell = co->rx_head;
	if (k->adopted4) {
		uint32_t bell = k->rx_bell, dropped = 0, posted, topped = 0;
		while (k->rx_tail != bell && (k->rxd[k->rx_tail].word & TBK_D_DONE)) {
			k->rx_tail = (k->rx_tail + 1) % k->ring;
			k->rx_head = (k->rx_head + 1) % k->ring;
			dropped++;
		}
		/* The ring as the previous owner left it may hold fewer than ring - 1 descriptors: an owner that ended with
		 * give-backs not yet written (up to 15: tbk_rx_take) left that many slots unposted, and every later owner
		 * would carry the shortfall, a smaller window (and a link that opened without its lane has said the window
		 * of ring - 1 descriptors already: tbk4_defer). The slots from rx_head up to rx_tail hold frames taken
		 * already: they are posted again, up to ring - 1, as tb_link_linux.c does at an adoption. */
		posted = (k->rx_head + k->ring - k->rx_tail) % k->ring;
		for (; posted + topped < k->ring - 1; topped++)
			k->rx_head = (k->rx_head + 1) % k->ring;
		if (tbk4_rx_flush(k) < 0)
			return -1;
		if (dropped && k->verbose)
			fprintf(stderr, "rdmany: tb %s: %u frames that came in for the previous owner given back unread\n", k->l.spec,
				dropped);
		if (topped && k->verbose)
			fprintf(stderr, "rdmany: tb %s: the adopted lane's receive ring held %u descriptors: %u posted again\n",
				k->l.spec, posted, topped);
	}
	k->rx_count = 0;
	k->rx_posted = (k->rx_head + k->ring - k->rx_tail) % k->ring;
	k->rx_slots = (uint32_t)k->rx_posted;
	k->via4 = 2;
	if ((v = getenv("RDMANY_TB_RX_DEPTH")) && *v && k->verbose)
		fprintf(stderr, "rdmany: tb %s: RDMANY_TB_RX_DEPTH applies only under the eager claim (RDMANY_TB_EAGER_CLAIM=1, "
			"a testing build): the "
			"extension gave the receive ring %u descriptors\n", k->l.spec, k->rx_slots);
	return 0;
}

/* The eager claim in ring mode (RTBM_CLAIM_EAGER, RDMANY_TB_EAGER_CLAIM=1 in a testing build): the rings are this
 * process's from the open. The claim granted both levels at once; the device addresses come from UNLOCK DESC, the
 * writable views from MAP, then the control words, and the receive descriptors: those the extension gave the receive
 * ring at the claim, taken as they are, or else posted here. */
static int tbk4_ring_eager(struct tbk *k, const struct rtbm_claim_out *co)
{
	struct rtbm_unlock_out u;
	kern_return_t r;

	if ((r = tbk4_unlock_key(k, RTBM_UNLOCK_DESC, &u)) != KERN_SUCCESS) {
		tbk4_said(k, "UNLOCK (descriptors), RDMANY_TB_EAGER_CLAIM=1", r);
		return -1;
	}
	if (tbk4_dma(k, &u))
		return -1;
	if ((r = tbk4_unlock_key(k, RTBM_UNLOCK_REGS, &u)) != KERN_SUCCESS || !(u.unlock & RTBM_UNLOCKED_REGS)) {
		tbk4_said(k, "UNLOCK (register pages), RDMANY_TB_EAGER_CLAIM=1", r);
		return -1;
	}
	if (tbk4_map_rw(k) || tbk4_ctl_words(k, k->txr, k->rxr))
		return -1;
	k->tx_head = k->tx_tail = co->tx_head;
	if (co->rx_head != co->rx_tail) {
		/* the extension gave the receive ring its descriptors already (descriptor i at slot i): taken as they are */
		uint32_t given = (co->rx_head + k->ring - co->rx_tail) % k->ring;
		k->rx_tail = co->rx_tail;
		k->rx_head = k->rx_bell = co->rx_head;
		k->rx_slots = given;
		k->rx_posted = given;
		return 0;
	}
	uint64_t depth;
	k->rx_tail = k->rx_head = k->rx_bell = co->rx_head;
	k->rx_slots = k->ring - 1;
	depth = env_u64("RDMANY_TB_RX_DEPTH", k->rx_slots);
	if (depth >= 48 && depth < k->rx_slots)
		k->rx_slots = (uint32_t)depth;
	if (k->rx_slots < 48)
		return -1;                      /* said by the caller */
	for (uint32_t i = 0; i < k->rx_slots; i++)
		if (rx_post(k))
			return -1;              /* said by tbk_in_range; the link is given up */
	rx_bell(k);
	if (tbk_dead(k))
		return -1;
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: rings driven from this process: buffers at device addresses 0x%llx (transmit) and "
			"0x%llx (receive), %u receive descriptors posted\n", k->l.spec, (unsigned long long)k->tx_iova,
			(unsigned long long)k->rx_iova, k->rx_slots);
	return 0;
}

/* Early receive needs to know which receive slot a descriptor points at: the
 * device address of each slot, as the extension's commands mapped it. Nothing
 * gives the order of the ring's descriptors (the extension's completions post
 * slots again while it is still posting the first ones when frames arrive
 * during set-up: seen on the bench), so the addresses are learnt, one frame at
 * a time, from frames taken through the extension's log, which names the
 * slot: the frame's descriptor still holds the address until the extension
 * has handled the next frame. A descriptor whose address is not known yet is
 * left to the log. */
static int tbk4_early_setup(struct tbk *k)
{
	size_t sz = 0;
	const volatile struct tbk_desc *d = tbk4_map(k, RTBM_MEM_RX_DESC, &sz);

	if (!d || sz < (size_t)k->ring * sizeof(*d))
		return -1;
	memset(k->slot_addr, 0, sizeof(k->slot_addr));
	k->erd = d;
	return 0;
}

/* Before tbk_close's own steps: the maps the extension made for this link removed, the register pages
 * first. The close then releases the lane (IOServiceClose): torn down, or parked by the extension's rules. */
static void tbk4_before_close(struct tbk *k)
{
	static const uint32_t order[] = { RTBM_MEM_TX_REGS_RW, RTBM_MEM_RX_REGS_RW, RTBM_MEM_TX_REGS, RTBM_MEM_RX_REGS,
					  RTBM_MEM_TX_DESC_RW, RTBM_MEM_RX_DESC_RW, RTBM_MEM_TX_DESC, RTBM_MEM_RX_DESC,
					  RTBM_MEM_TX, RTBM_MEM_RX, RTBM_MEM_STATUS };

	__atomic_store_n(&k->gone, 1, __ATOMIC_SEQ_CST);
	if (k->verbose && k->st)
		fprintf(stderr, "rdmany: tb %s: at the close: lane %s, heard %u, transmit frames pending %u, adoptions "
			"%u; %llu POST calls, %llu unlock tries%s\n", k->l.spec, tbk4_state(k->st->state), k->st->heard,
			k->st->tx_pending, k->st->adoptions, (unsigned long long)k->st_posts4, (unsigned long long)k->st_unlocks4,
			k->via4 == 2 ? "; the rings were never handed over" : "");
	for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++)
		tbk4_unmap(k, order[i]);
	k->st = NULL;
	k->log = NULL;
	k->erd = NULL;
	k->txd = k->rxd = NULL;
	k->txr = k->rxr = NULL;
	k->txb = k->rxb = NULL;
}

/* What the link says of itself, once its receive descriptors (rx_slots) and its ring's size are known: the receive
 * window, the bursts in flight, its capabilities and the advice to a striped link, the keepers, and the switches of its
 * receive path. Said once: at the open, from the lane (tbk4_lane), or, for a link that opened without its lane, from
 * the claim's geometry (tbk4_defer), which the lane must then match. `key`: the cable's pair of domain UUIDs. */
static void tbk4_says(struct tbk *k, const char *key)
{
	k->rx_lazy = (uint32_t)env_u64("RDMANY_TB_RX_LAZY", 64);    /* 0: at the first quiet poll */
	k->rx_after_tx = env_u64("RDMANY_TB_RX_AFTER_TX", 1) != 0;
	k->stats = env_u64("RDMANY_LANES_STATS", 0) != 0;
	tbk_set_window(k);              /* from the claim's true count of descriptors given, never from the ring's size */
	tbk_fifo_cap(k);
	if (k->ring_mode)
		k->l.caps = RDMANY_LINK_CAP_RAW | RDMANY_LINK_CAP_PLACE | ((k->e2e & 3) == 3 ? RDMANY_LINK_CAP_HWFC : 0);
	/* Keep (RDMANY_TB_KEEP, the claim carried RTBM_CLAIM_KEEP): this link's receive ring outlives the process, and
	 * the backend's hello says so to the peer (TB_F_KEEPS_RX), whose kernel then leaves a kept transmit ring toward
	 * it as it is at its next adoption (the Linux module). */
	if (k->keep4)
		k->l.caps |= RDMANY_LINK_CAP_KEEPS_RX;
	tbk_advise(k);
	tbk_keeper(k, key);
	k->resteer = (int)env_u64("RDMANY_TB_RESTEER", 0);
	arc4random_buf(k->nonce, sizeof(k->nonce));
	k->early_check = (int)env_u64("RDMANY_TB_EARLY_CHECK", 0);
}

/* The lane a claim answered (tbk4_open; tbk4_pending for a link that opened without it): the extension's maps, then
 * kernel mode (SEND, the extension's log, early receive), ring mode at the quiet stage until the peer is heard, or ring
 * mode with the rings this process's from the open (the eager claim). 0, or a negative error number with its line. It
 * never closes the link: the open does on a failure, and tbk4_pending gives the link up; the close then removes the
 * maps and releases the lane. `key`: the cable's pair of domain UUIDs. */
static int tbk4_lane(struct tbk *k, const struct rtbm_claim_out *co, const char *key)
{
	const char *spec = k->l.spec;
	int deferred = k->pend_since != 0;
	uint32_t said_ring = k->ring, said_window = k->l.rx_window;
	size_t sz = 0;
	void *p;
	char how[96];

	if (co->result != RTBM_CLAIM_FRESH && co->result != RTBM_CLAIM_ADOPTED) {
		fprintf(stderr, "rdmany: tb %s: CLAIM answered no lane (result %u)\n", spec, co->result);
		return -ENODEV;
	}
	k->adopted4 = co->result == RTBM_CLAIM_ADOPTED;
	if (k->ring_mode && co->trust_ceiling < RTBM_TRUST_REGS) {
		tbk4_ceiling(k, co->trust_ceiling);
		return -EPERM;
	}
	k->ring = co->ring_size;
	if (k->ring < RTBM_RING_MIN || (k->ring_mode && (k->ring > RTBM_RING_MAX_RING || co->tx_head >= k->ring ||
	    co->tx_tail >= k->ring || co->rx_head >= k->ring || co->rx_tail >= k->ring))) {
		fprintf(stderr, "rdmany: tb %s: CLAIM answered ring %u, indexes %u %u %u %u: not usable\n", spec, co->ring_size,
			co->tx_head, co->tx_tail, co->rx_head, co->rx_tail);
		return -ENODEV;
	}
	/* The extension hands a lane over only once nothing of its previous owner's is pending: kmed_claim in kernel-mediated
	 * mode (tx_out 0, under the gate the completions run under, which count tx_frames_done before they let it run), the
	 * link core's lcore_claim in ring mode (which makes the transmit ring anew at the adoption). An answer that says
	 * otherwise is not interface 4's, and this link's count of transmit slots (from tx_frames_done below, or from the
	 * claim's indexes) would be wrong: refused. */
	int refuse = k->adopted4 && co->tx_pending;
#ifdef RDMANY_TESTING
	/* RDMANY_TEST_TB_ADOPT_PENDING_OK=1, the suite's build only: such a lane is taken all the same, so that the suite
	 * sees what the refusal keeps out (host/macos/tests/kext_run.sh: adopted-pending must fail) */
	if (env_u64("RDMANY_TEST_TB_ADOPT_PENDING_OK", 0) == 1)
		refuse = 0;
#endif
	if (refuse) {
		fprintf(stderr, "rdmany: tb %s: CLAIM answered an adopted lane with %u transmit frames of its previous owner "
			"pending, which interface 4 never does: not used\n", spec, co->tx_pending);
		return -EPROTO;
	}

	/* the extension's maps: the status page first (link_alive), then the two buffers */
	if (!(p = tbk4_map(k, RTBM_MEM_STATUS, &sz)) || sz < RTBM_STATUS_BYTES)
		return -ENODEV;
	k->st = p;
	k->log = (uint32_t *)((uint8_t *)p + RTBM_RX_LOG_OFFSET);
	if (!k->st->link_alive) {
		fprintf(stderr, "rdmany: tb %s: the extension's status page says the link is not up (link_alive 0)\n", spec);
		return -ENODEV;
	}
	if (!(k->txb = tbk4_map(k, RTBM_MEM_TX, &sz)) || sz < RTBM_TX_BYTES ||
	    !(k->rxb = tbk4_map(k, RTBM_MEM_RX, &sz)) || sz < RTBM_RX_BYTES)
		return -ENODEV;
	if (!k->ring_mode) {
		k->rx_slots = co->rx_slots;
		if (k->rx_slots > RTBM_RX_SLOTS) {
			fprintf(stderr, "rdmany: tb %s: %u receive slots, more than the buffer holds\n", spec, k->rx_slots);
			return -ENODEV;
		}
		/* this owner's start in the counters of the status page (a lane before may have left its counts there; on an
		 * adopted lane they hold every frame of its previous owner's, none being pending: above) */
		k->sub = k->done = __atomic_load_n(&k->st->tx_frames_done, __ATOMIC_ACQUIRE);
		k->sub_open = k->sub;
		k->rd = k->chk_next = __atomic_load_n(&k->st->rx_frames, __ATOMIC_ACQUIRE);
		k->rx_started = 0;
		k->via4 = 1;
		/* Reading starts where the log stands at this read, after the claim and the three maps, not at its entry 0: on
		 * a fresh lane the frames the extension logged meanwhile are never handed out nor counted; on an adopted lane
		 * its previous owner's entries, read or not, are skipped by design. Said under RDMANY_DEBUG; where reading
		 * starts is left as it is until after the 0.2 release (starting at 0 waits for a review). */
		if (k->verbose && !k->adopted4)
			fprintf(stderr, "rdmany: tb %s: kernel mode, a fresh lane: its receive log is read from entry %llu; %s%llu "
				"%s logged before it, during the claim, %s skipped (never handed out, never counted)\n", spec,
				(unsigned long long)k->rd, k->rd ? "the " : "", (unsigned long long)k->rd,
				k->rd == 1 ? "frame" : "frames", k->rd == 1 ? "is" : "are");
		else if (k->verbose)
			fprintf(stderr, "rdmany: tb %s: kernel mode, an adopted lane: its receive log is read from entry %llu, where it "
				"stood at the claim; the %llu entries before it are its previous owner's and are skipped (how many of "
				"them it left unread is not known here); %llu frames were given back unread while the lane was parked\n",
				spec, (unsigned long long)k->rd, (unsigned long long)k->rd, (unsigned long long)k->st->sunk);
	} else {
		/* read before the rings are set up, so that the first store of an index word is checked too */
		uint64_t ic = env_u64("RDMANY_TB_IDXCHECK", 0);
		k->idx_mode = k->idx_check = (ic == 1 || ic == 2) ? (int)ic : 0;
		if (k->eager4 ? tbk4_ring_eager(k, co) : tbk4_quiet_start(k, co)) {
			if (k->rx_slots && k->rx_slots < 48)
				fprintf(stderr, "rdmany: tb %s: %u receive slots are too few (RDMANY_TB_RING must be 49 at least in ring "
					"mode)\n", spec, k->rx_slots);
			return -ENODEV;
		}
	}
	if (k->rx_slots < 48) {
		fprintf(stderr, "rdmany: tb %s: %u receive slots are too few (RDMANY_TB_RING must be 49 at least in ring mode)\n",
			spec, k->rx_slots);
		return -ENODEV;
	}
	if (k->ring_mode && !k->via4)
		tbk_probe_loads(k);     /* RDMANY_TB_EAGER_CLAIM=1: the rings are this process's already (otherwise at the unlock) */
	if (!deferred) {
		tbk4_says(k, key);
	} else if (k->ring != said_ring || k->rx_slots < said_window + 8) {
		/* What the link said at its open, from the claim's geometry (tbk4_defer), is what its user (the backend, a
		 * stripe) took. The extension adopts a lane only of the geometry asked for and makes a fresh one of it, and
		 * an adopted ring is topped up (tbk4_quiet_start), so the two agree; a lane that would take less than was said
		 * is refused rather than overrun. */
		fprintf(stderr, "rdmany: tb %s: the lane came with a ring of %u and %u receive descriptors, where the link said a "
			"ring of %u and a receive window of %u frames when it opened without it: not used\n", spec, k->ring,
			k->rx_slots, said_ring, said_window);
		return -EPROTO;
	}
	if (!k->ring_mode && env_u64("RDMANY_TB_EARLY", 1) && k->ring == k->rx_slots + 1) {
		/* Early receive takes frame number rd at descriptor rd % ring: true of a lane whose receive log counts every
		 * receive completion from its ring's first descriptor on, from 0. A fresh lane's status page starts at 0 at
		 * the claim, before its rings start; the extension also logs the frames that come in while the claim posts
		 * the receive commands, so rd, read above, may be above 0 (frames logged during the claim or before this
		 * read, not handed out yet). The extension writes log_from_start at every claim: 1 when its log counts from
		 * the ring's start, 0 when it does not (a receive command the family refused before the paths, a completion
		 * that was not clean). Never on an adopted lane (frames sunk while it was parked moved the ring). */
		if (k->adopted4 || !k->st->log_from_start) {
			if (k->verbose)
				fprintf(stderr, "rdmany: tb %s: no early receive (%s): frames come from the extension's log only\n", spec,
					k->adopted4 ? "an adopted lane" : "the extension says its receive log does not count from the "
					"ring's start");
		} else if (tbk4_early_setup(k) && k->verbose) {
			fprintf(stderr, "rdmany: tb %s: no early receive (the receive ring could not be read): frames come from the "
				"extension's log only\n", spec);
		}
	}
	if (!k->adopted4)
		snprintf(how, sizeof(how), "%s", k->remake4 ? "fresh (RDMANY_TB_REMAKE=1: a drained parked lane is not adopted)" :
			 "fresh");
	else
		snprintf(how, sizeof(how), "adopted");
	/* A lane brought back after a lost link (the design's R5) is not written yet; its place is here. After a loss
	 * (gone, or link_alive cleared) the library may open the new service at the same position only if it names the
	 * same peer: the pair of domain UUIDs read for every cable (the key, tbk_scan). Another peer at that position is
	 * another cable, and no revival. */
	if (k->verbose)
		fprintf(stderr, "rdmany: tb %s: cable %s, this end is port %u; ring %u, %u receive slots, rings %u/%u, "
			"wire hop %u out and %u in, e2e %u, mode %s%s%s; lane %s (state %s), trust ceiling %u%s%s\n", spec, key,
			k->l.port, k->ring, k->rx_slots, co->tx_ring, co->rx_ring, co->hop_out, co->hop_in, k->e2e,
			k->ring_mode ? "ring" : "kernel", k->channel ? ", the cable's second service" : "",
			k->idx_mode == 2 ? ", index check on (RDMANY_TB_IDXCHECK=2: loads stop at the first anomaly)" :
			k->idx_mode ? ", index check on (RDMANY_TB_IDXCHECK=1)" : "", how, tbk4_state(co->state), co->trust_ceiling,
			k->eager4 ? "; the eager claim (RDMANY_TB_EAGER_CLAIM=1): rings driven from this process at once" :
			k->via4 == 2 ? "; the extension writes the descriptors until the peer is heard" : "",
			k->keep4 ? "; the lane is kept at this owner's release, and the hello says so (RDMANY_TB_KEEP=1)" : "");
	return 0;
}

/*
 * The claim answered busy (tbk4_open). The extension hands a parked lane of the geometry asked over only once the
 * transmit frames its previous owner left pending have left (and answers busy while a lane is being torn down). Those
 * frames leave when the peer's next process opens its end of the same wire hops, and that process may wait for this
 * one first: the stock reliable ping-pong's client brings its queue pair up only once the server has brought up its
 * own and answered, and the Darwin seam opens this link at a context's first ready-to-receive. A link that waited
 * inside its open would deadlock with it, each end waiting for the other. So the link opens without its lane: nothing
 * leaves and nothing comes until the claim, made again at the link's calls, is answered with the lane (tbk4_pending).
 *
 * What the link says of itself now is what the lane will be, from the claim's own geometry: the extension adopts a
 * lane only of the geometry asked for, and makes a fresh one of it. Its receive descriptors: in ring mode all of the
 * ring's but one (a fresh lane's, and an adopted one's once topped up: tbk4_quiet_start); in kernel mode the
 * extension's receive commands, one fewer than the ring and RTBM_RX_SLOTS at most. One line says why the link waits.
 * 0, -EBUSY (RDMANY_TB_ADOPT_WAIT_MS=0: no wait), or -ENODEV (a ring too small, said).
 */
static int tbk4_defer(struct tbk *k, const struct rtbm_claim *cl, const char *key)
{
	uint64_t wait_ms = env_u64("RDMANY_TB_ADOPT_WAIT_MS", 5000);
	char hops[64];

	tbk4_hops(cl, hops, sizeof(hops));
	if (!wait_ms) {
		fprintf(stderr, "rdmany: tb %s: the lane on %s is not handed over yet (CLAIM answers busy: frames its previous "
			"owner left pending, which the peer has not taken, or a teardown under way), and RDMANY_TB_ADOPT_WAIT_MS=0 "
			"asks for no wait\n", k->l.spec, hops);
		return -EBUSY;
	}
	k->ring = cl->ring_size ? cl->ring_size : RTBM_RING_DEFAULT;
	if (k->ring_mode)
		k->rx_slots = k->ring - 1;
	else
		k->rx_slots = k->ring - 1 < RTBM_RX_SLOTS ? k->ring - 1 : RTBM_RX_SLOTS;
	if (k->rx_slots < 48) {
		fprintf(stderr, "rdmany: tb %s: %u receive slots are too few (RDMANY_TB_RING must be 49 at least in ring mode)\n",
			k->l.spec, k->rx_slots);
		return -ENODEV;
	}
	k->pend_cl = *cl;
	tbk4_says(k, key);
	k->pend_since = tbk_now_ns();
	k->pend_next = k->pend_since + TBK_PEND_EVERY_NS;
	k->pend_wait = wait_ms > UINT64_MAX / 1000000ull ? UINT64_MAX : wait_ms * 1000000ull;
	k->pend4 = TBK_PEND_WAIT;
	fprintf(stderr, "rdmany: tb %s: the lane on %s is not handed over yet (CLAIM answers busy: frames its previous owner "
		"left pending, which the peer has not taken, or a teardown under way): the link opens without it and sends "
		"nothing until it is had (the peer's next process takes those frames when it opens these hops); the claim is "
		"made again every 2 ms, for up to %llu ms (RDMANY_TB_ADOPT_WAIT_MS)\n", k->l.spec, hops,
		(unsigned long long)wait_ms);
	return 0;
}

/*
 * A link without its lane, at one of its calls (tx_get, tx_ctl, rx_next; one at a time: its user serializes them): the
 * claim made again every 2 ms. 1: still busy (no space, nothing to send or to receive now); 0: the lane is the link's
 * from now on, taken as at any open (tbk4_lane), with one line; -1: the link is given up (TBK_PEND_DEAD, its calls
 * answering -ENOLINK from then on), with its line: busy still
 * past RDMANY_TB_ADOPT_WAIT_MS from the open (nothing has opened the peer's end of these hops, and the extension has
 * not torn the parked lane down), any other answer (the cable gone, the lane taken by another process), a lane that
 * could not be used, or the link's service gone. Cost: between two tries a clock read; a try is one CLAIM call, at most
 * one every 2 ms whoever calls (the application's polls, the helper's passes), so at most 2,500 over the default
 * bound, and none once the lane is had.
 */
static int tbk4_pending(struct tbk *k)
{
	struct rtbm_claim_out co;
	uint64_t now, waited;
	kern_return_t r;
	int rc;

	if (k->pend4 != TBK_PEND_WAIT)
		return k->pend4 == TBK_PEND_NONE ? 0 : -1;
	if (tbk_dead(k)) {
		k->pend4 = TBK_PEND_DEAD;       /* the service went: its notice said so (tbk4_interest) */
		return -1;
	}
	now = tbk_now_ns();
	waited = now - k->pend_since;
	if (now < k->pend_next && waited < k->pend_wait)
		return 1;
	k->pend_next = now + TBK_PEND_EVERY_NS;
	r = tbk4_claim(k, &k->pend_cl, &co);
	if (r == kIOReturnBusy && waited < k->pend_wait)
		return 1;
	k->pend4 = TBK_PEND_DEAD;
	if (r == kIOReturnBusy) {
		char hops[64];

		fprintf(stderr, "rdmany: tb %s: the lane on %s still answers busy after %llu ms: the frames its previous owner left "
			"have not left (nothing has opened the peer's end of these hops) and the extension has not torn it down; the "
			"link is given up (RDMANY_TB_ADOPT_WAIT_MS; an administrator can tear the lane down)\n", k->l.spec,
			tbk4_hops(&k->pend_cl, hops, sizeof(hops)), (unsigned long long)(waited / 1000000ull));
	} else if (r == kIOReturnExclusiveAccess) {
		/* taken meanwhile, by another process as a rule: which, in one line (tbk4_taken) */
		tbk4_taken(k, "CLAIM, made again while the lane was awaited", r);
		fprintf(stderr, "rdmany: tb %s: the link is given up\n", k->l.spec);
	} else if (r != KERN_SUCCESS) {
		tbk4_said(k, "CLAIM, made again while the lane was awaited", r);
		fprintf(stderr, "rdmany: tb %s: the link is given up\n", k->l.spec);
	} else if (!(rc = tbk4_lane(k, &co, k->held_key))) {
		k->pend4 = TBK_PEND_NONE;
		fprintf(stderr, "rdmany: tb %s: the lane was handed over %llu ms after the open: %s\n", k->l.spec,
			(unsigned long long)(waited / 1000000ull), k->adopted4 ? "adopted, its previous owner's frames gone" :
			"a fresh lane");
		return 0;
	} else {
		fprintf(stderr, "rdmany: tb %s: the lane handed over %llu ms after the open could not be used (%s): the link is "
			"given up\n", k->l.spec, (unsigned long long)(waited / 1000000ull), strerror(-rc));
	}
	tbk_give_up(k);
	return -1;
}

/* The open path (tbk_open hands it the cable). CLAIM with the geometry the variables ask, then the lane it answers
 * (tbk4_lane), or, while it answers busy, the link open without its lane (tbk4_defer). On failure the link is closed,
 * which releases the lane. */
static int tbk4_open(struct tbk *k, const char *spec, const struct tbk_cand *cand)
{
	const char *at = strchr(spec, '@');     /* "<cable>@<hop>": one ring pair of the cable, on that wire hop */
	uint64_t lane_hop = at ? strtoull(at + 1, NULL, 0) : 0, ring;
	const char *mode = getenv("RDMANY_TB_MODE"), *v;
	io_service_t svc = cand->service, second = 0;
	struct rtbm_info inf;
	struct rtbm_claim cl;
	struct rtbm_claim_out co;
	kern_return_t r;
	int rc = -ENODEV, e;

	k->l.ops = &rdmany_link_tb_macos;
	snprintf(k->l.spec, sizeof(k->l.spec), "%s", spec);
	tbk_name_of(k, cand, spec);             /* the device a user knows the cable by, for the lines a user reads */
	/* the cable's identity, for the lines of a lane had after the open (tbk4_pending); tbk_hold lists it too */
	snprintf(k->held_key, sizeof(k->held_key), "%s", cand->key);
	k->l.port = cand->port;
	k->l.peer_port = 3 - cand->port;
	k->l.cable_id = cand->cable_id;
	k->l.speed = 4;
	k->verbose = (v = getenv("RDMANY_DEBUG")) && atoi(v);
	k->ring_mode = mode && !strcmp(mode, "ring");
#ifdef RDMANY_TESTING
	k->eager4 = env_u64("RDMANY_TB_EAGER_CLAIM", 0) == 1;  /* the suite's build only (the file's head) */
#endif
	k->keep4 = env_u64("RDMANY_TB_KEEP", 0) == 1;
	k->remake4 = env_u64("RDMANY_TB_REMAKE", 0) == 1;
	if (k->keep4 && k->eager4) {
		fprintf(stderr, "rdmany: tb %s: RDMANY_TB_KEEP=1 with RDMANY_TB_EAGER_CLAIM=1: the eager claim tears the lane "
			"down at the close, and the extension refuses a kept lane under it; set one or the other\n", spec);
		rc = -EINVAL;
		goto fail;
	}

	/* the geometry, from the variables (the head of the file) */
	memset(&cl, 0, sizeof(cl));
	cl.mode = k->ring_mode ? RTBM_MODE_RING : RTBM_MODE_KMED;
	ring = env_u64("RDMANY_TB_RING", 256);
	if (k->ring_mode && (ring < 16 || ring > RTBM_RING_MAX_RING)) {
		fprintf(stderr, "rdmany: tb %s: RDMANY_TB_RING=%llu is outside 16 to %u in ring mode (descriptor i is receive slot "
			"i): ring 256\n", spec, (unsigned long long)ring, RTBM_RING_MAX_RING);
		ring = 256;                     /* descriptor i points at receive slot i */
	}
	cl.ring_size = ring > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ring;
	cl.e2e = (uint32_t)(env_u64("RDMANY_TB_E2E", 3) & 3);
	if (lane_hop) {
		cl.hop_out = cl.hop_in = (uint32_t)lane_hop;    /* that wire hop both ways, whatever the variables say */
	} else {
		cl.hop_out = (uint32_t)env_u64("RDMANY_TB_HOP", 0);            /* 0: the first free from 8 */
		cl.hop_in = (uint32_t)env_u64("RDMANY_TB_PEER_HOP", 0);        /* 0: the transmit hop taken */
	}
	cl.tx_qflags = cl.rx_qflags = k->ring_mode ? 8u : RTBM_UNSET32;
	if ((v = getenv("RDMANY_TB_QFLAGS")) && *v) {
		char *end;
		cl.tx_qflags = (uint32_t)strtoull(v, &end, 0);
		cl.rx_qflags = *end == ',' ? (uint32_t)strtoull(end + 1, NULL, 0) : cl.tx_qflags;
	}
	cl.flags = (k->eager4 ? RTBM_CLAIM_EAGER : 0) | (k->keep4 ? RTBM_CLAIM_KEEP : 0) |
		   (k->remake4 ? RTBM_CLAIM_REMAKE : 0);
	cl.tx_irq_mode = cl.tx_idx_mode = cl.rx_irq_mode = cl.rx_idx_mode = RTBM_UNSET32;
	k->e2e = cl.e2e;

	if ((v = getenv("RDMANY_TB_SERVICE")) && atoi(v) == 2) {
		/* the cable's second service alone, whatever the first is doing: for a first trial of it */
		if (!(second = tbk_sibling(svc, RTBM_CLASS_LANE1))) {
			fprintf(stderr, "rdmany: tb %s: RDMANY_TB_SERVICE=2, and the extension offers no second service on this "
				"cable\n", spec);
			goto fail;
		}
		svc = second;
		k->channel = 1;
	}
	if ((rc = tbk4_attach(k, svc, &inf)))
		goto fail;
	if (k->ring_mode && inf.trust_ceiling < RTBM_TRUST_REGS) {
		tbk4_ceiling(k, inf.trust_ceiling);
		rc = -EPERM;
		goto fail;
	}
	r = tbk4_claim(k, &cl, &co);
	if (r == kIOReturnExclusiveAccess && at && !k->channel) {
		/* a named ring pair, and the cable's first service holds another lane (this process's first lane, as a
		 * rule: link_stripe.c's lane list "-,11"): the cable's second one, channel 1 */
		tbk4_detach(k);
		if (!(second = tbk_sibling(svc, RTBM_CLASS_LANE1))) {
			fprintf(stderr, "rdmany: tb %s: the cable's first ring pair is taken and the extension offers no second one "
				"(no service %s under this cable)\n", spec, RTBM_CLASS_LANE1);
			rc = -EBUSY;
			goto fail;
		}
		svc = second;
		k->channel = 1;
		if ((rc = tbk4_attach(k, svc, &inf)))
			goto fail;
		r = tbk4_claim(k, &cl, &co);
		if (r != KERN_SUCCESS && r != kIOReturnBusy) {
			/* one line: what the stripe then leaves out (and says so) is this ring pair, for this reason */
			e = tbk4_errno(r);
			if (e == -EACCES || e == -EPERM)
				/* not privileged or not permitted: what refused it, in one line (tbk4_refused) */
				tbk4_refused(k, "CLAIM of the cable's second ring pair (channel 1)", r, &inf, &cl);
			else if (e == -EBUSY)
				/* another process holds it, or a lane an earlier one left is parked there: which, in one line */
				tbk4_taken(k, "CLAIM of the cable's second ring pair (channel 1)", r);
			else
				fprintf(stderr, "rdmany: tb %s: the cable's second ring pair (channel 1) could not be claimed (CLAIM 0x%x): %s\n",
					spec, r, e == -EINVAL ? "the extension refused the geometry asked (RDMANY_TB_RING, RDMANY_TB_E2E, "
					"the wire hop of the name, RDMANY_TB_QFLAGS)" : e == 1 ? "not a code of interface 4" : e ?
					strerror(-e) : "an answer too short");
			rc = e == -EBUSY ? -EBUSY : e == -EACCES ? -EPERM : -ENODEV;
			goto fail;
		}
	}
	if (r == kIOReturnBusy) {
		/* a parked lane whose previous owner's frames are pending, or a teardown under way: not waited for here */
		if ((rc = tbk4_defer(k, &cl, cand->key)))
			goto fail;
		goto done;
	}
	if (r != KERN_SUCCESS) {
		if (r == kIOReturnExclusiveAccess) {
			/* another process holds the lane, or a lane an earlier one left is parked there (a remake's refusal, with
			 * RDMANY_TB_REMAKE=1, among them: frames pending): which, in one line */
			e = -EBUSY;
			tbk4_taken(k, "CLAIM", r);
		} else if (r == kIOReturnNotPrivileged || r == kIOReturnNotPermitted) {
			/* not privileged or not permitted: what refused it, in one line (tbk4_refused) */
			e = tbk4_errno(r);
			tbk4_refused(k, "CLAIM", r, &inf, &cl);
		} else if ((e = tbk4_said(k, "CLAIM", r)) == -EINVAL)
			fprintf(stderr, "rdmany: tb %s: the geometry asked: mode %s, ring %u, e2e %u, wire hops %u out and %u in, queue "
				"flags 0x%x 0x%x\n", spec, k->ring_mode ? "ring" : "kernel", cl.ring_size, cl.e2e, cl.hop_out, cl.hop_in,
				cl.tx_qflags, cl.rx_qflags);
		rc = e == -EBUSY ? -EBUSY : e == -EACCES ? -EPERM : -ENODEV;
		goto fail;
	}
	if ((rc = tbk4_lane(k, &co, cand->key)))
		goto fail;
done:
	if (second)
		IOObjectRelease(second);
	return 0;
fail:
	if (second)
		IOObjectRelease(second);
	tbk_close(&k->l);
	return rc;
}

const struct rdmany_link_ops rdmany_link_tb_macos = {
	.name = "kext",
	.enumerate = tbk_enumerate,
	.open = tbk_open,
	.close = tbk_close,
	.tx_get = tbk_tx_get,
	.tx_put = tbk_tx_put,
	.tx_ctl = tbk_tx_ctl,
	.rx_next = tbk_rx_next,
	.tx_want = tbk_tx_want,
	/* .rx_rewind is left empty: what is sent again comes after what is in flight on a plain ring (link.h) */
	.mem_reg = tbk_mem_reg,
	.mem_unreg = tbk_mem_unreg,
	.tx_raw = tbk_tx_raw,
	.tx_done = tbk_tx_done,
	.rx_place = tbk_rx_place,
	/* .peer_keeps_rx is left empty: the extension makes no use of the peer's word on its receive ring yet (the
	 * Linux link hands it to its kernel), so the backend's call is skipped and the peer's TB_F_KEEPS_RX ignored */
};
#endif /* __APPLE__ */
