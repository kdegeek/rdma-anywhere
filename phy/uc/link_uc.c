// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * tblink_uc.c - a frame link (rdmany/link.h) over unreliable connected queue pairs of an RDMA device that is not
 * ours (rdmany/ucdev.h): Apple's own RDMA over Thunderbolt 5 on macOS, which needs no kernel extension of ours and
 * runs with System Integrity Protection on; any verbs device with such queue pairs on Linux, as a stand-in; a
 * simulated device in the suites. The engine above it is unchanged, so everything it gives (reliable queue pairs,
 * one-sided operations, shared receive queues, datagrams, the connection manager) exists over a device that itself
 * has none of it. Design and measurements: the engine's design notes, "Apple's RDMA as a link".
 *
 *   rdmany_link_uc_sim   spec "<port>[@<tag>]"                              the simulated device ucsim<port> (ucdev_sim.c;
 *                                                                   RDMANY_SIM, RDMANY_SIM_GROUP)
 *   rdmany_link_uc       spec "<device>:<end>[:<fabric>[:<key>[:<how>]]][@<tag>]"
 *                                                                   a verbs device (ucdev_verbs.c): on macOS Apple's
 *                                                                   rdma_enX. <end> is 1 or 2, which end of the cable
 *                                                                   this host is; <fabric> the cable's name byte;
 *                                                                   <key> names the cable, the same at both ends;
 *                                                                   <how> the meeting's medium when the caller knows
 *                                                                   it: f, files (the far end is this host), or u,
 *                                                                   datagrams on the interface the device is named
 *                                                                   after ("rdma_en2": en2)
 *                RDMANY_UC=<spec>[,<spec>...]                      the cables a process lists (its engine-level
 *                                                                   tools; a provider's seam names them itself)
 *                RDMANY_UC_MEET=<directory>|udp:<interface>        how the two ends of a cable meet (see below)
 *
 * Zero copy, sends only (RDMANY_LINK_CAP_RAW; the back end's RDMANY_LINK_ZC bit 1): a caller's region is registered with the
 * device (at most TBU_REGS of them a link, each within what the device takes as one region and not across a multiple
 * of 4 GiB of addresses; a region that does not fit is refused and its stores are copied as before), and its frames
 * are handed to the device straight from it, TBU_RAW outstanding at most. Receives always land in the link's own
 * slots (no placement: the receives are posted long before a store is announced). Where the device holds a sender
 * back the link says so (RDMANY_LINK_CAP_HWFC); where it does not, raw data goes in pieces (RDMANY_LINK_CAP_RAW_PIECES).
 * NOT ON APPLE'S DEVICE: it maps a region for a queue pair when the queue pair starts, and a send from a region
 * registered later faults in its IOMMU and ends the queue pair (measured, 2026-12-01). Such a device says
 * UCDEV_CAP_REG_FIRST and the link offers no zero copy over it.
 *
 * Frames. One frame of the link is one message of the device, of one frame of the device (UCDEV_FRAME = RDMANY_LINK_FRAME):
 * a burst of n frames is n sends posted back to back, and every receive is posted as one whole frame, so the counts
 * of frames always agree, which Apple's device demands. Sends go from two registered areas of the link's own, burst
 * buffers of RDMANY_LINK_BURST_MAX and slots for the frames sent by copy; receives land in a ring of TBU_RX_SLOTS frames,
 * posted in ring order, so that the k-th message lands in slot k modulo the ring. A slot is posted again only when
 * the frame it held was handed out rx_window frames ago: a frame handed out stays readable for that long (the
 * contract), and between rx_window and TBU_RX_SLOTS - rx_window receives are posted ahead of what was handed out,
 * never fewer than rx_window, the most a peer's back end leaves unacknowledged. So nothing here depends on the device
 * holding a sender back; where it does, a sender that outruns the receiver waits in the device instead of losing a
 * frame. Where the device takes several requests at once, a burst's frames go in one call. Receives are posted
 * again one at a time when a poll finds nothing and this end waits (it sent something of its own since the last
 * frame it took, or TBU_RX_IDLE polls in a row found nothing) or the rest of a burst is on the wire (the last frame
 * taken was a full one): the cost of a post, 0.3 to 0.4 us on Apple's device whether one or sixteen are handed
 * over, then falls in this end's waiting or between two frames, and on no answer's way. TBU_RX_BATCH together in
 * one call when that many are due because no poll found the link empty (a stream).
 *
 * The meeting. A queue pair must be told its peer's number and address before it carries anything, and the device
 * has no queue pair of a number known in advance; numbers are small, regular and the same on every host, so a number
 * says nothing of who holds it. Each end therefore publishes a record: its session (random, per link), the count of
 * the queue pairs it has made for this link (its generation), that queue pair's address, and the session and
 * generation of the peer queue pair its own is connected to. The rules:
 *   - my queue pair is good while it is unconnected, or connected to the peer's current (session, generation);
 *     when it is not, it is destroyed and another made (my generation moves on); a connect that fails is tried
 *     again on the same queue pair after a wait, and only after many failures is the queue pair given up;
 *   - I connect an unconnected queue pair to the peer's current one only when the peer's is good toward me (it is
 *     unconnected, or connected to mine): an end never connects to a queue pair that is about to be replaced, so a
 *     restart of one end costs each end one queue pair and no more;
 *   - the link is armed, and only then carries the back end's frames, when each end's record says it is connected
 *     to the other's current queue pair: no frame is handed to a device toward a queue pair this end has not been
 *     told of by its holder. (Toward one that has just gone it may be: by datagrams with no key an end stays armed
 *     for the pending time (TBU_PEND_MS) after its far end's goodbye, since a datagram alone unarms nothing; the back end's own
 *     goodbye, which travels on the queue pair, is what tells the engine.)
 * Records travel by the meeting's medium (RDMANY_UC_MEET):
 *   <directory>      files in a folder of ONE host that both ends see: the simulation, and a real device's two ends
 *                    on one host (a cable from a host to itself). The default: rdmany-meet-<uid> in the user's own
 *                    temporary folder. The folder must be this user's and writable by nobody else; it is opened once
 *                    and everything in it is reached through that descriptor. A record's writer is known to live
 *                    (its process id, which means nothing on another host: not for a folder several hosts share),
 *                    so a killed peer is known at once.
 *   udp:<interface>  datagrams to a link-local group (ff02::7264:6d61) on that interface, each end listening on a
 *                    port of its own (RDMANY_UC_MEET_PORT, default 47115, plus its end's number and 64 times its
 *                    lane's name hashed into eight): two hosts, over the IP interface the device is tied to (which
 *                    Apple's device needs up and addressed in any case). The socket takes IPv6 only and is bound to
 *                    that interface; a datagram is read only when it came from a link-local address on it that is
 *                    not this end's own. An end sends its record every 20 ms until it is armed, then only in answer
 *                    to its far end's; a closing end says goodbye. A far end that dies without a word is not known
 *                    gone here: the next one that comes is met after the wait below.
 *   udp:=<address>   the same toward one address, and only from it (a far end named by hand; the tests, over the
 *                    loopback address)
 * What a record is believed for, without a key and with one, is above tbu_key_load. In short: no record ends a link;
 * an armed link is not unarmed or re-pointed by a datagram alone when there is no key; with a key a record is signed,
 * counted, and ranked, so that a copy of an earlier one is not taken.
 * Two ends set to different links: an end on this link that reads a record saying "the rings" says once a line that
 * names both choices and stays unarmed (it meets a far end set as it is, if one comes); an end on the rings says so
 * on this meeting and says the same line when it reads this link's record (rdmany_link_uc_other_open, below: a socket or a
 * file, and with rdmany_link_uc_other_watch a thread that looks ten times a second for the cable's life); an end that hears
 * nothing it can read for three seconds says once what that may mean, and the back end's wait for its peer ends the
 * queue pairs as for any absent peer.
 * Nothing of this end's memory is reachable through the device, which only sends into posted receives. Whoever can
 * send into this end's queue pair through the device can end the link (a frame the back end did not send ends it
 * there); on Apple's device that is narrower than every process of both hosts: a frame is delivered to the queue pair
 * that was given its sender's number, and a second queue pair of a port cannot be given a number one holds (uc_probe
 * anysrc2, measured on a Mac cabled to itself). What a local process can do there is take the pointer at a far
 * number before this link does, and so keep the link from connecting: the same class as the lane's lock.
 *
 * One holder per lane of a device (tbu_lane_lock): for a device of the host, one among all its users, by a lock file
 * in /tmp that does not pass to a program the holder starts; for a simulated device, one in its folder. A forked
 * child may not use the link (verbs objects are not a child's): its close frees its copy and touches nothing else.
 *
 * No cause ends a link for good. Frames lost (a request failed in the device, a receive came wrong, a far end's queue
 * pair went with frames on their way in a session that goes on) are told once, by -EIO, and the pair is made anew
 * (tbu_break, tbu_restart).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/icmp6.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/random.h>         /* getentropy */
#endif

#include "rdmany/link.h"
#include "rcm_hmac.h"                   /* HMAC-SHA256, header only: the connection manager's (rdmany/cm, on the include
					 * path of the builds that carry this link); the engine's tests check it against
					 * the published vectors */
#include "rdmany/ucdev.h"
#ifdef __APPLE__
#include <libproc.h>               /* whether a process is exiting (tbu_pid_state) */
#include <sys/proc_info.h>
#endif

#define TBU_RX_SLOTS    512u
#define TBU_WINDOW      (TBU_RX_SLOTS / 2 - 8)
#define TBU_RX_IDLE     8u              /* polls in a row that find nothing before a due receive is posted by an end
					 * that sent nothing meanwhile (tbu_rx_next) */
#define TBU_RX_IDLE_MORE 2u             /* the same after a full frame: the rest of its burst is on the wire */
#define TBU_RX_BATCH    (TBU_RX_SLOTS - 2 * TBU_WINDOW) /* receives posted again together: one notice to the device for
							 * all of them, and still rx_window posted ahead while they wait */
#define TBU_BURST_FRAMES (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME)
#define TBU_BUFS        8u                              /* burst buffers */
#define TBU_CTL         32u                             /* slots of frames sent by copy */
#define TBU_RAW         512u                            /* frames sent straight from caller memory, outstanding at most */
#define TBU_TX_DEPTH    (TBU_BUFS * TBU_BURST_FRAMES + TBU_CTL + TBU_RAW)
#define TBU_REGS        32                              /* caller regions registered with the device as sources */

#define TBU_MAGIC       0x544D4355u     /* "UCMT" */
#define TBU_VERSION     3u              /* 2: the record's count, the session it heard, the key's tag; 3: ranks */
#define TBU_TAG         32u
#define TBU_F_KEYED     1u              /* the record carries a key's tag */
#define TBU_F_NOQP      2u              /* its writer lives and has no queue pair to offer now (none could be had, or
					 * its connect failed too often): nothing to connect to until its next record.
					 * Not a goodbye: the session goes on */
#define TBU_LINK_RINGS  1u              /* the record of an end that runs the cable over its rings (our kernel
					 * extension) and says so here, so that two ends set differently say so */
#define TBU_LINK_UC     2u              /* the record of an end that runs this link */
#define TBU_SILENCE_NS  3000000000ull   /* an end that hears no record for this long says once what that may mean */
#define TBU_PEND_MS     1000ull         /* by datagrams with no key, a record that would unarm or re-point an armed
					 * link is believed only after the pair in use has been silent for the pending
					 * time: the caller's own bound for a silent peer (link.h, peer_silence_ns:
					 * the back end's keep-alive time-out, five seconds under the provider), one
					 * bound for both; this value only where the caller said none (the back end's
					 * own default: five periods of 200 ms). RDMANY_UC_PEND_MS sets another */
#define TBU_PEND_LOOK_NS 5000000ull     /* and the meeting is looked at this often meanwhile */
#define TBU_FAR_MAX     4u              /* addresses of the far host this end sends its records to besides the group */
#define TBU_HAIL_NS     1000000000ull   /* a ping of all nodes on the cable's interface this often while no record came */
#define TBU_ADDR_AUTO   0               /* this end's own address where both ends are on one host, else the peer's */
#define TBU_ADDR_OWN    1               /* RDMANY_UC_PEER_ADDR=own */
#define TBU_ADDR_PEER   2               /* RDMANY_UC_PEER_ADDR=peer */
#define TBU_PEND_GONE   1               /* what such a record asks: the far end said goodbye */
#define TBU_PEND_OTHER  2               /* another session stands at the far end's place */
#define TBU_PEND_GEN    3               /* the session held says something else of the pair: another queue pair, no
					 * queue pair, another link, another connection */

#define TBU_DGRAM_MAGIC 0x444D4355u     /* "UCMD" */
#define TBU_PORT        47115u          /* the datagrams' port, plus the end's number modulo 64 */
#define TBU_GROUP       "ff02::7264:6d61"       /* the link-local group they are sent to on the cable's interface */
#define TBU_BEACON_NS   20000000ull     /* an unarmed end sends its record this often */
#define TBU_ANSWER_NS   5000000ull      /* and an end answers its peer's no more often than this */

#define TBU_CONNECT_TRIES       32u     /* connects a queue pair is tried with before another is made */
#define TBU_CONNECT_WAIT_NS     10000000ull     /* the wait before a connect is tried again: from this ... */
#define TBU_CONNECT_WAIT_MAX_NS 160000000ull    /* ... doubling up to this */

#define TBU_LOOK_UNARMED_NS     200000ull       /* the peer's record is looked at this often until the link is armed */
#define TBU_LOOK_ARMED_NS       100000000ull    /* and this often after, for a peer that came anew */
#define TBU_DRAIN_NS            200000000ull    /* a close waits this long at most for its last sends to leave */

_Static_assert(UCDEV_FRAME == RDMANY_LINK_FRAME, "one frame of the link is one frame of the device");
_Static_assert(TBU_BURST_FRAMES <= UCDEV_BATCH && TBU_RX_BATCH <= UCDEV_BATCH && TBU_RX_BATCH >= 1, "a burst and a batch of receives go in one call");

struct tbu_rec {
	uint32_t magic, version;
	uint32_t link;                  /* TBU_LINK_* */
	uint32_t pid;                   /* of the process that wrote it, for an end on the same host */
	uint64_t session;
	uint32_t gen, flags;            /* TBU_F_* */
	struct ucdev_addr addr;
	uint64_t conn_session;          /* the peer queue pair this end's is connected to; 0: none */
	uint32_t conn_gen;
	uint32_t epoch;                 /* this session's rank among the sessions its far end has held: a far end takes
					 * a session new to it only when it ranks above the one held (tbu_rec_event) */
	uint64_t seq;                   /* counts this session's records: with a key, after one is taken an older one
					 * is not */
	uint64_t heard_session;         /* the far end's session whose record this end last read; 0: none */
	uint64_t held_session;          /* the far end's session this end holds, or held last; 0: none yet */
	uint32_t held_epoch, pad2;      /* and that session's rank */
	uint8_t tag[TBU_TAG];           /* with a key: HMAC-SHA256 of the record's place (tbu_rec_sign) and of everything
					 * before this field; zeros without */
};

/* A record as it travels in a datagram: which cable and lane it is of, which end wrote it, whether that end leaves. */
struct tbu_dgram {
	uint32_t magic, version;
	uint64_t key;                   /* the cable's key, hashed */
	char slot[24];
	uint32_t from_port;
	uint32_t bye;
	struct tbu_rec rec;
};

struct tbu {
	struct rdmany_link_end l;
	const struct ucdev_ops *dev;
	struct ucdev *d;
	struct ucqp *q;
	struct ucdev_info info;
	char devname[UCDEV_NAME_MAX];
	/* the meeting */
	char dir[200];
	char mine_path[320], peer_path[320];
	int lock_fd;
	char lock_name[160];            /* the lane's lock as it was opened: a name in the locks' folder, or a whole path */
	int sock;                       /* -1: the meeting is by files; else by datagrams */
	struct sockaddr_in6 to;
	uint64_t keyhash;
	char slot[24];
	struct tbu_rec peer_rec;        /* the far end's record this end holds: the last one it took */
	int peer_have, heard;
	char *mkey;                     /* the meeting's key (RDMANY_UC_MEET_KEY, else the job's RDMANY_JOB_KEY); NULL: none */
	size_t mkey_len;
	uint64_t seq;                   /* this end's records so far */
	uint64_t read_session;          /* the far end's session whose record this end last read (its heard_session) */
	int republish;                  /* this end's record changed by what it read: to write again */
	int key_said, other_said, ver_said, pend_said, qp_said;
	uint32_t epoch;                 /* this session's rank at the far end (1 at the open; raised when the far end
					 * shows that it holds, or held, another session of that rank or above) */
	uint64_t held_session;          /* the far end's session held, or held last, and its rank: a session new to this
					 * end is taken only above that rank */
	uint32_t held_epoch;
	uint64_t gone_session;          /* a far session that said goodbye: no record of it is taken after */
	/* by datagrams with no key: what a record asks of an armed link, not believed yet (TBU_PEND_*; 0: nothing) */
	int pend;
	struct tbu_rec pend_rec;
	uint64_t pend_since, pend_rx;   /* when it was first asked, and the frames this end had received then */
	uint32_t pend_n;                /* records that asked it */
	int peer_addr;                  /* TBU_ADDR_*: which address the queue pair is given for its peer */
	/* the device's gate (tbu_gate_take): one opener or closer at a time among the host's processes */
	int lkdir;                      /* a simulated device's folder, where its locks are; -1: a device of the host */
	dev_t lk_dev, lock_dev;         /* what two kept descriptors were when this end opened them (tbu_fd_is): the */
	ino_t lk_ino, lock_ino;         /* folder above, and the lane's lock */
	char lkpath[200];               /* that folder's path, to open it again */
	int stopped;                    /* this end stopped using the device (tbu_stop): its calls answer an error */
	int gated;                      /* this end holds the gate now (tbu_gate) */
	int held;                       /* this end counts in this process's holder lock of the device */
	int qp_stale;                   /* the queue pair this end still has is to be replaced, and the device could not
					 * be called yet (the gate): it is used for nothing, the record says "none" */

	uint64_t pend_ns;               /* RDMANY_UC_PEND_MS, if set: how long the pair in use must be silent before it
					 * is believed (else the caller's bound: tbu_pend_ns) */
	int pair_gone;                  /* the caller knows by the frames themselves that the far end of the pair in use
					 * is gone (peer_departed): records are believed at once, until the pair is heard
					 * again (a frame arrives on it: the far end was only silent) or this end is given
					 * a peer anew, whichever comes first (tbu_gone) */
	uint64_t gone_rx;               /* the frames this end had received when that word was given */
	/* the meeting by datagrams, counted for the line said after a silence */
	uint32_t st_sent, st_send_fail, st_read, st_not_far, st_not_mine;
	int st_send_errno;
	uint32_t st_uni, st_uni_fail;   /* records sent to the far host's own address, and those that could not be */
	/* The far host's own addresses (tbu_far_add): where this end sends its records besides `to`. far[0], when
	 * far_heard, is where the last record this end believed came from; the others answered this end's ping of all
	 * nodes. Never a source of belief: only destinations of this end's own records. */
	struct in6_addr far[TBU_FAR_MAX];
	uint32_t nfar;
	int far_heard;
	uint16_t far_port;              /* the far end's port, in network order (what `to` holds at the open) */
	int icmp;                       /* the ping's socket, or -1 */
	uint64_t hail_at;
	uint16_t hail_seq;
	uint32_t breaks;                /* times this link lost frames and said so (tbu_break) */
	int dirfd;                      /* the meeting's folder, opened and checked once (by files; -1 otherwise) */
	char mine_name[80], peer_name[80];      /* this end's record and the far end's, by name in that folder */
	unsigned ifindex;               /* udp:<interface>: its index; 0 with udp:=<address> */
	struct in6_addr self_addr;      /* this end's own link-local address on that interface (a record from it is this
					 * host's own word, sent back by the group) */
	int self_have;
	pid_t owner;                    /* the process that opened this end: only it withdraws the record at a close */
	uint64_t sent_at;
	uint64_t session;
	uint32_t gen;
	struct ucdev_addr addr;
	uint64_t conn_session;
	uint32_t conn_gen, conn_pid;
	int armed, broken, said;
	int rings;                      /* not a link: an end that runs the cable's rings and only says so (rdmany_link_uc_other) */
	int silence_said;
	uint64_t silent_since, silence_ns;
	uint32_t conn_fail;             /* connects that failed since the last that succeeded */
	uint64_t look_at, retry_at, backoff_ns;
	uint64_t touch_at, touch_ns;    /* when this end next renews its lock files' times, and how often */
	int lane_lost;                  /* its lane's lock was removed under it and could not be taken again: said */
	uint32_t calls;
	/* receive */
	uint8_t *rx;
	void *rxmr;
	uint32_t rxkey;
	uint32_t rx_len[TBU_RX_SLOTS];
	uint64_t rx_posted, rx_done, rx_rd;     /* receives posted, frames arrived, frames handed out */
	uint32_t rx_idle;                       /* polls in a row that found nothing, since the last frame handed out */
	int tx_since;                           /* this end gave the device a frame since the last frame handed out */
	int rx_more;                            /* the last frame handed out was of a burst of several frames */
	int rx_full;                            /* it was a full frame */
	/* transmit */
	uint8_t *tx;
	void *txmr;
	uint32_t txkey;
	uint64_t tx_posted, tx_done;            /* frames */
	uint64_t buf_end[TBU_BUFS];             /* tx_posted after the buffer's last frame: free once tx_done reached it */
	uint32_t buf_head;
	int staged;
	uint64_t ctl_end[TBU_CTL];
	uint32_t ctl_head;
	/* zero copy, sends only: caller memory registered with the device (mem_reg), frames sent straight from it */
	struct {
		uint8_t *va;
		size_t len;
		uint32_t key, uses;
		void *mr;
		uint64_t last;                  /* tx_posted after the last frame sent from it */
	} reg[TBU_REGS];
};

static uint64_t tbu_now(void)
{
	struct timespec ts;

#ifdef __APPLE__
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);         /* macOS's CLOCK_MONOTONIC steps by a microsecond */
#endif
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t tbu_fnv(const char *s)
{
	uint64_t h = 0xcbf29ce484222325ull;

	for (; *s; s++)
		h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
	return h;
}

static uint64_t tbu_random(void)
{
	uint64_t v = 0;

	if (getentropy(&v, sizeof(v)) || !v)
		v = tbu_now() ^ ((uint64_t)getpid() << 32) ^ (uintptr_t)&v;
	return v ? v : 1;
}

static int tbu_pid_alive(uint32_t pid)
{
	char path[64], state = 0;
	FILE *f;

	if (!pid)
		return 0;
	if (kill((pid_t)pid, 0) && errno != EPERM)
		return 0;
	/* a process that exited and was not reaped yet is gone too (Linux; elsewhere the signal test is all) */
	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1)
			state = 0;
		fclose(f);
	}
	return state != 'Z' && state != 'X';
}

/* The folder of the records (and of a simulated device's lane locks) is this user's own and nobody else may write
 * in it: under a shared temporary directory another user could otherwise have made it first, and put links or records
 * there. It is opened once and checked on the descriptor; every file in it is then reached through that descriptor
 * (openat, renameat, unlinkat), so that nothing done to the path afterwards moves this process's files elsewhere.
 * The descriptor, or a negative errno, said. */
static int tbu_dir_open(const char *spec, const char *dir)
{
	struct stat st;
	int fd;

	mkdir(dir, 0700);
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022)) {
		fprintf(stderr, "rdmany: link %s: %s, where the two ends of a cable meet, is not a folder of this user's that no one "
			"else may write in: refused (RDMANY_UC_MEET names another)\n", spec, dir);
		if (fd >= 0)
			close(fd);
		return -EACCES;
	}
	return fd;
}

/* The default folder of the meeting by files: per user, and not taken from a variable a caller may have changed where
 * the system has a per-user temporary folder of its own (macOS); on Linux the user's runtime folder where there is
 * one (nobody else can have made a folder there first), else the temporary directory. */
static void tbu_dir_default(char *out, size_t n)
{
	const char *base = NULL;
#ifdef __APPLE__
	char own[160];

	if (confstr(_CS_DARWIN_USER_TEMP_DIR, own, sizeof(own)) > 0 && own[0])
		base = own;
#else
	base = getenv("XDG_RUNTIME_DIR");
#endif
	if (!base || !*base)
		base = getenv("TMPDIR");
	if (!base || !*base)
		base = "/tmp";
	snprintf(out, n, "%s%srdmany-meet-%u", base, base[strlen(base) - 1] == '/' ? "" : "/", (unsigned)getuid());
}

/* ---- the meeting: by files, or by datagrams ---- */

/*
 * What a record is believed for (the reader's findings of 2026-12-01 are answered here: H1, H2, M1).
 *
 * Who can be heard. By files: whoever may write in the meeting's folder, which must be this user's own. By
 * datagrams: only what arrives on the cable's own interface, from a link-local address that is not this end's own
 * (tbu_peer): the socket is IPv6 only and bound to that interface, and every datagram's sender is looked at. So on
 * two hosts the senders are the processes of the far host, of any user; on one host cabled to itself, its own.
 *
 * Without a key (the default) any of them can write a record. Therefore:
 *   - no record ends a link: a far end that says another link, or another version, is said once and waited for;
 *   - records carry a count, which is not believed without a key (whoever forged one could pin the meeting);
 *   - AN ARMED LINK IS NOT UNARMED, RE-POINTED OR REPLACED BY A DATAGRAM ALONE. A record that asks it (the far
 *     end's goodbye; another session at its place; the session held saying anything else of the pair than it said:
 *     another queue pair, none, another link, another connection) is kept pending while this end answers with its
 *     own record, which a far end that lives answers in turn (two armed ends thus trade a record about every 100 ms:
 *     that traffic is the meeting's sign of life). The change is believed only when the pair in use has shown no
 *     sign of life for the pending time (TBU_PEND_MS, seconds): no frame received on the queue pair, no record of
 *     the session held that says what it said. A frame or such a record drops it. A far end that is stopped, paged
 *     out or busy for less than that is simply waited for: nothing is taken for lost because it is late. So with
 *     no key and by datagrams a far end that really left or was replaced is followed that many seconds after its
 *     word. By files the kernel says whether the record's writer lives, and the folder is the user's own: no wait.
 *   What remains with no key: a sender on the cable's interface (on two hosts: any process of the far host) can keep
 *   two ends that are NOT armed from arming, and a far end that is silent for longer than the pending time can be
 *   spoken for. The key is the remedy for both.
 *
 * With a key, the same at both ends (RDMANY_UC_MEET_KEY, or else RDMANY_JOB_KEY: the key of a job, which whoever
 * starts the job's processes on both hosts gives them; nothing in this tree sets it), a record carries a tag:
 * HMAC-SHA256 under the key of the record's place (the cable, the lane, the end that wrote it, whether it is a
 * goodbye) and of its content. An end with a key ignores a record with no valid tag; an end without one ignores a
 * record that carries one; each says so once: two ends meet only with the same key, or with none at both. A record
 * with a valid tag is believed at once, armed or not, because it is also fresh:
 *   - within a session the count only grows: an older record of the session held is not taken, nor an old goodbye;
 *   - a session that said goodbye is not taken again (with or without a key);
 *   - a session new to this end must name this end's session as the one it read (nothing recorded before this
 *     end's open can do that) and must rank above the session this end holds or held last. A session's rank is
 *     given by its own end: 1 at its open, and one above the rank its far end shows for the session that far end
 *     holds, whenever that is not itself. A far end that restarts thus outranks its former sessions as soon as it
 *     has read this end's record, and a record of a former session, kept and sent again, never ranks high enough.
 * The key costs nothing per frame: a tag is computed when a record is written or read.
 *
 * What neither closes: the device itself. Apple's device is open to every process of both hosts, and whoever can
 * send into this end's queue pair can end the link through it (the engine's design notes, 31.4).
 */
static void tbu_key_load(struct tbu *u)
{
	const char *v = getenv("RDMANY_UC_MEET_KEY");

	if (!v || !*v)
		v = getenv("RDMANY_JOB_KEY");
	if (v && *v && (u->mkey = strdup(v)))
		u->mkey_len = strlen(v);
}

/* The tag of record r written by the end `from_port` (`bye`: as a goodbye), under this end's key. */
static void tbu_rec_sign(const struct tbu *u, const struct tbu_rec *r, uint32_t from_port, uint32_t bye, uint8_t tag[TBU_TAG])
{
	struct {
		char what[16];
		uint64_t key;
		char slot[24];
		uint32_t from_port, bye;
	} place;
	const void *part[2] = { &place, r };
	size_t len[2] = { sizeof(place), offsetof(struct tbu_rec, tag) };

	memset(&place, 0, sizeof(place));
	memcpy(place.what, "rdmany-meet-3", 13);
	place.key = u->keyhash;
	memcpy(place.slot, u->slot, sizeof(place.slot));
	place.from_port = from_port;
	place.bye = bye;
	rcm_hmac_sha256(u->mkey, u->mkey_len, part, len, 2, tag);
}

static void tbu_rec_fill(struct tbu *u, struct tbu_rec *r, uint32_t bye)
{
	memset(r, 0, sizeof(*r));
	r->magic = TBU_MAGIC;
	r->version = TBU_VERSION;
	r->link = u->rings ? TBU_LINK_RINGS : TBU_LINK_UC;
	r->pid = (uint32_t)getpid();
	r->session = u->session;
	r->gen = u->gen;
	r->addr = u->addr;
	r->conn_session = u->conn_session;
	r->conn_gen = u->conn_gen;
	r->epoch = u->epoch;
	r->seq = ++u->seq;
	r->heard_session = u->read_session;
	r->held_session = u->held_session;
	r->held_epoch = u->held_epoch;
	if ((!u->q || u->qp_stale) && !u->rings)
		r->flags |= TBU_F_NOQP;
	if (u->mkey) {
		r->flags |= TBU_F_KEYED;
		tbu_rec_sign(u, r, u->l.port, bye, r->tag);
	}
}

/* Is r, read at the far end's place (as a goodbye or not), a record this end may believe? 1; or 0: ignored. */
static int tbu_rec_ok(struct tbu *u, const struct tbu_rec *r, uint32_t bye)
{
	uint8_t tag[TBU_TAG];
	const char *why = NULL;

	if (r->magic != TBU_MAGIC || r->version != TBU_VERSION || !r->session || r->addr.ngid > UCDEV_GIDS)
		return 0;
	if (u->mkey && !(r->flags & TBU_F_KEYED))
		why = "carries no key's tag, and this end has a key";
	else if (!u->mkey && (r->flags & TBU_F_KEYED))
		why = "carries a key's tag, and this end has no key";
	else if (u->mkey) {
		tbu_rec_sign(u, r, u->l.peer_port, bye, tag);
		if (!rcm_equal(tag, r->tag, TBU_TAG))
			why = "is not signed with this end's key";
	}
	if (!why)
		return 1;
	if (!u->key_said) {
		u->key_said = 1;
		fprintf(stderr, "rdmany: link %s: a record at the far end's place %s: it is ignored. The two ends of a cable meet "
			"only with the same key (RDMANY_UC_MEET_KEY, or the job's RDMANY_JOB_KEY), or with none at both\n",
			u->l.spec, why);
	}
	return 0;
}

/* A record of another version of the meeting at the far end's place: said once (never acted on: its fields are not
 * these). */
static void tbu_version_say(struct tbu *u, uint32_t version)
{
	if (u->ver_said)
		return;
	u->ver_said = 1;
	fprintf(stderr, "rdmany: link %s: the far end's meeting record is of version %u, this end's of %u: the two ends run "
		"different releases of this link and do not meet\n", u->l.spec, version, TBU_VERSION);
}

/* The far end's record is taken: it is the one this end holds. */
static void tbu_rec_hold(struct tbu *u, const struct tbu_rec *r)
{
	u->peer_rec = *r;
	u->peer_have = 1;
	if (u->held_session != r->session || u->held_epoch != r->epoch) {
		u->held_session = r->session;
		u->held_epoch = r->epoch;
		u->republish = 1;       /* this end's record says whom it holds, and at what rank */
	}
	u->pend = 0;
}

/* The far end is gone by its own word: its session is not taken again. */
static void tbu_rec_gone(struct tbu *u, uint64_t session)
{
	u->peer_have = 0;
	u->gone_session = session;
	u->pend = 0;
	u->far_heard = 0;       /* the far host's address is kept; while no record is held all nodes are pinged again
				 * (tbu_hail), should the cable now lead elsewhere */
}

/* A record asks an armed link, by a medium that proves nothing, to let go of its present pair: kept, not believed
 * (tbu_pending decides). */
static void tbu_pend(struct tbu *u, int what, const struct tbu_rec *r)
{
	if (!u->pend) {
		/* the first thing asked since the pair last showed life: its silence is counted from here, whatever
		 * is asked after (a goodbye, then another session a second later, wait together for the one time) */
		u->pend_since = tbu_now();
		u->pend_rx = u->rx_done;
	}
	if (u->pend != what || u->pend_rec.session != r->session || u->pend_rec.gen != r->gen)
		u->pend_n = 0;
	u->pend = what;
	u->pend_rec = *r;
	u->pend_n++;
}

/*
 * One record this end may believe (tbu_rec_ok), read at the far end's place: what it means (the rules above).
 * `sure`: the medium itself vouches for the record (a file in the user's own folder, whose writer the kernel says
 * lives), or its tag does; otherwise an armed link only keeps what it asks as pending.
 */
static void tbu_rec_event(struct tbu *u, const struct tbu_rec *r, int bye, int sure)
{
	int keyed = u->mkey != NULL, held = u->peer_have && u->peer_rec.session == r->session;

	/* a session that left, or (with a key) one that does not outrank the session held: nothing of it is used, not
	 * even for what this end says it read */
	if (r->session == u->gone_session)
		return;
	if (keyed && !held && r->epoch <= u->held_epoch)
		return;
	/* this session's rank: above whatever other session the far end holds or held */
	if (keyed && r->held_session != u->session && r->held_epoch >= u->epoch) {
		u->epoch = r->held_epoch + 1;
		u->republish = 1;
	}
	/* this end's record names the session it read: a far end with a key waits for that */
	if (u->read_session != r->session) {
		u->read_session = r->session;
		u->republish = 1;
	}
	if (held) {
		const struct tbu_rec *h = &u->peer_rec;

		if (keyed && r->seq < h->seq)
			return;
		if (bye) {
			if (u->armed && !sure)
				tbu_pend(u, TBU_PEND_GONE, r);
			else
				tbu_rec_gone(u, r->session);
			return;
		}
		/* Without a key, the word of the session held is believed at once only where it says of the pair what
		 * the record held says: its queue pair, its link, whether it has a queue pair, what it is connected
		 * to. Anything else would unarm or re-point this end: pending, like another session's word. */
		if (u->armed && !sure && (r->gen != h->gen || r->link != h->link || ((r->flags ^ h->flags) & TBU_F_NOQP) ||
					  r->conn_session != h->conn_session || r->conn_gen != h->conn_gen ||
					  memcmp(&r->addr, &h->addr, sizeof(r->addr)))) {
			tbu_pend(u, TBU_PEND_GEN, r);
			return;
		}
		/* the session held speaks, and says what it said: it lives, and whatever was asked against it falls */
		tbu_rec_hold(u, r);
		return;
	}
	if (bye)
		return;         /* the goodbye of a session this end does not hold */
	if (keyed && r->heard_session != u->session)
		return;
	if (u->armed && !sure) {
		tbu_pend(u, TBU_PEND_OTHER, r);
		return;
	}
	tbu_rec_hold(u, r);
}

/* The pending time: what was set by hand; else the caller's own bound for a silent peer; else the default. */
static uint64_t tbu_pend_ns(const struct tbu *u)
{
	return u->pend_ns ? u->pend_ns : u->l.peer_silence_ns ? u->l.peer_silence_ns : TBU_PEND_MS * 1000000ull;
}

/* The caller knows by the frames themselves that its peer is gone: the peer's goodbye came on this link, or it was
 * silent beyond the caller's bound (link.h, peer_departed; the cable back end tells every departure). That is the
 * pair's own evidence, which no sender of datagrams can make: what a record asked of this pair is believed now, and
 * what one asks next too, until the pair is heard again or this end is given a peer anew (tbu_gone). So with no key a
 * far end that left in order is followed at once, and one that died is followed when the caller's keep-alive says so. */
static int tbu_poll(struct tbu *u);

static void tbu_peer_departed(struct rdmany_link_end *l)
{
	struct tbu *u = (struct tbu *)l;

	if (!u->broken)
		tbu_poll(u);    /* what had arrived before the word is not a sign of life after it */
	u->pair_gone = 1;
	u->gone_rx = u->rx_done;
	u->look_at = 0;         /* the meeting looks at its next call */
}

/* Does the caller's word that its peer departed still hold? Not once a frame arrived on the pair after it: a caller
 * says the word also of a peer that was only silent for its time (the back end's keep-alive), and such a peer goes on
 * over the same pair with no new connect; from its first frame the pair is its own evidence again, and a record
 * against it is pending like any. */
static int tbu_gone(struct tbu *u)
{
	if (u->pair_gone) {
		if (!u->broken)
			tbu_poll(u);
		if (u->rx_done != u->gone_rx)
			u->pair_gone = 0;
	}
	return u->pair_gone;
}

/* What a record asked of an armed link (tbu_pend): dropped as soon as the pair in use shows life (a frame received
 * on the queue pair; a record of the session held that says what it said: tbu_rec_hold), believed once it has shown
 * none for pend_ns. That time is no measure of lateness: a far end that is stopped, paged out or busy for less is
 * simply waited for, and what was asked costs nothing but this end's answers. 1 while it is pending. */
static int tbu_pending(struct tbu *u, uint64_t now)
{
	static const char *const what[] = { "", "left", "is another process now (another session)",
					    "has another queue pair, or none, or is not connected to this end" };

	if (!u->pend)
		return 0;
	if (!u->armed || u->rx_done != u->pend_rx) {
		/* frames arrive on the pair the record would have this end leave: it lives (or the link is no longer
		 * armed and the record's sender is heard again as any) */
		if (u->armed && !u->pend_said) {
			u->pend_said = 1;
			fprintf(stderr, "rdmany: link %s over %s: a record at the far end's place said that the far end %s, while frames "
				"arrive from it on the queue pair in use: not believed (a meeting with no key believes any sender on the "
				"cable's interface; RDMANY_UC_MEET_KEY signs the records)\n", u->l.spec, u->devname, what[u->pend]);
		}
		u->pend = 0;
		return 0;
	}
	/* (the time of this look was read before the record that asked: not yet, then) */
	if (!tbu_gone(u) &&
	    (now < u->pend_since || now - u->pend_since < tbu_pend_ns(u) || (u->pend != TBU_PEND_GONE && u->pend_n < 2)))
		return 1;
	/* silent for the whole time, on the queue pair and on the meeting: the change is real as far as anything here
	 * can tell */
	if (u->pend == TBU_PEND_GONE)
		tbu_rec_gone(u, u->pend_rec.session);
	else
		tbu_rec_hold(u, &u->pend_rec);
	return 0;
}

/*
 * The far host's own address.
 *
 * By the group alone, two ends meet only if each may send to the group and hear it. A system may refuse that to a
 * program and still let it be spoken to: macOS (15 and later) gives a program access to the local network by itself
 * only if it is a daemon, runs as root, or is a command-line tool run from Terminal or over SSH (or a child of one);
 * any other must be granted it, and until then cannot send a datagram first nor hear a group ("No route to host" at
 * each send). What such a program still may, as Apple's note on local network privacy says and as measured on a Mac
 * (2026-12-01): receive a datagram sent to its own address, and answer its sender.
 *
 * So each end also sends its record to the far host's own address, on the far end's port, when it knows one:
 *   - the address a record it believed came from (far[0]): an end that cannot speak first answers there;
 *   - an address that answered this end's ping of all nodes on the cable's interface (an ICMPv6 echo: the far
 *     host's system answers it, whatever its programs may do): an end that has access finds a far end that has
 *     none, and speaks to it first.
 * Nothing here is a source of belief. Every datagram still comes through the one socket, bound to the cable's
 * interface, its sender looked at (tbu_from_far), its record checked (tbu_rec_ok: version, the key's tag) and then
 * weighed as any (tbu_rec_event); an address is learnt from a record once it is checked: one that is then weighed
 * out came from the same far host's address all the same. An answer to the ping only names where this
 * end's own records, which are no secret, are also sent: a link-local address on the cable's interface that is
 * not this end's own. With the far address given (udp:=<address>) none of this is used.
 */
/* `heard`: a record this end believed came from it: first of the list, the others kept behind it. Else an answer to
 * the ping: behind those known, while there is room. */
static void tbu_far_add(struct tbu *u, const struct in6_addr *a, int heard)
{
	uint32_t at = u->nfar;

	for (uint32_t i = 0; i < u->nfar; i++)
		if (!memcmp(&u->far[i], a, sizeof(*a)))
			at = i;
	if (!heard) {
		if (at < u->nfar)
			return;
		if (u->nfar < TBU_FAR_MAX)
			u->far[u->nfar++] = *a;
		else
			u->far[TBU_FAR_MAX - 1] = *a;   /* no room: the last one, the least heard of, goes */
		return;
	}
	if (at == u->nfar && u->nfar < TBU_FAR_MAX)
		u->nfar++;
	if (at >= TBU_FAR_MAX)
		at = TBU_FAR_MAX - 1;   /* no room: the last one goes */
	memmove(&u->far[1], &u->far[0], at * sizeof(u->far[0]));
	u->far[0] = *a;
	u->far_heard = 1;
}

/* An answer to this end's ping? Taken only if it is an echo reply from a link-local address on the cable's
 * interface that is not this end's own. 1: taken. */
static int tbu_hail_take(struct tbu *u, const uint8_t *msg, ssize_t n, const struct sockaddr_in6 *from, socklen_t flen)
{
	if (n < (ssize_t)sizeof(struct icmp6_hdr) || msg[0] != ICMP6_ECHO_REPLY || !u->ifindex)
		return 0;
	if (flen < sizeof(*from) || from->sin6_family != AF_INET6 || !IN6_IS_ADDR_LINKLOCAL(&from->sin6_addr) ||
	    from->sin6_scope_id != u->ifindex)
		return 0;
	if (u->self_have && !memcmp(&from->sin6_addr, &u->self_addr, sizeof(from->sin6_addr)))
		return 0;
	tbu_far_add(u, &from->sin6_addr, 0);
	return 1;
}

/* While no record came: the answers to the last ping are read, and once a second all nodes on the cable's interface
 * are pinged again. Where the system gives an ordinary program no socket for that, nothing is done. */
static void tbu_hail(struct tbu *u, uint64_t now)
{
	struct sockaddr_in6 all, from;
	struct icmp6_hdr req;
	uint8_t msg[64];

	if (u->icmp < 0 || !u->ifindex)
		return;
	for (int i = 0; i < 8; i++) {
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(u->icmp, msg, sizeof(msg), 0, (struct sockaddr *)&from, &flen);

		if (n < 0)
			break;
		tbu_hail_take(u, msg, n, &from, flen);
	}
	if (u->far_heard || now < u->hail_at)
		return;
	u->hail_at = now + TBU_HAIL_NS;
	memset(&req, 0, sizeof(req));
	req.icmp6_type = ICMP6_ECHO_REQUEST;
	req.icmp6_seq = htons(++u->hail_seq);
	memset(&all, 0, sizeof(all));
	all.sin6_family = AF_INET6;
	inet_pton(AF_INET6, "ff02::1", &all.sin6_addr);
	all.sin6_scope_id = u->ifindex;
	(void)sendto(u->icmp, &req, sizeof(req), 0, (struct sockaddr *)&all, sizeof(all));
}

static void tbu_dgram_send(struct tbu *u, int bye)
{
	struct tbu_dgram d;

	memset(&d, 0, sizeof(d));
	d.magic = TBU_DGRAM_MAGIC;
	d.version = TBU_VERSION;
	d.key = u->keyhash;
	memcpy(d.slot, u->slot, sizeof(d.slot));
	d.from_port = u->l.port;
	d.bye = (uint32_t)bye;
	tbu_rec_fill(u, &d.rec, (uint32_t)bye);
	/* a datagram that cannot leave now is the next one's business; counted, for the line said after a silence */
	if (sendto(u->sock, &d, sizeof(d), 0, (struct sockaddr *)&u->to, sizeof(u->to)) == (ssize_t)sizeof(d)) {
		u->st_sent++;
	} else {
		u->st_send_fail++;
		u->st_send_errno = errno;
	}
	u->sent_at = tbu_now();
	/* and to the far host's own address, where one is known (tbu_far_add) */
	tbu_hail(u, u->sent_at);
	for (uint32_t i = 0; i < u->nfar; i++) {
		struct sockaddr_in6 far;

		memset(&far, 0, sizeof(far));
		far.sin6_family = AF_INET6;
		far.sin6_port = u->far_port;
		far.sin6_addr = u->far[i];
		far.sin6_scope_id = u->ifindex;
		if (sendto(u->sock, &d, sizeof(d), 0, (struct sockaddr *)&far, sizeof(far)) == (ssize_t)sizeof(d))
			u->st_uni++;
		else
			u->st_uni_fail++;
	}
}

static void tbu_publish(struct tbu *u)
{
	struct tbu_rec r;
	char tmp[120];
	int fd;

	u->republish = 0;
	if (u->sock >= 0) {
		tbu_dgram_send(u, 0);
		return;
	}
	tbu_rec_fill(u, &r, 0);
	snprintf(tmp, sizeof(tmp), "%s.%u.tmp", u->mine_name, (unsigned)getpid());
	fd = openat(u->dirfd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd >= 0 && write(fd, &r, sizeof(r)) == (ssize_t)sizeof(r) && !close(fd) && !renameat(u->dirfd, tmp, u->dirfd, u->mine_name))
		return;
	/* not written (no room, no descriptor): tried again at the meeting's next turn, so that the two ends' records
	 * do not stay apart */
	if (fd >= 0)
		close(fd);
	unlinkat(u->dirfd, tmp, 0);
	u->republish = 1;
}

/* This end has no queue pair to offer now, or leaves: its peer is to forget its record. Only the process that
 * opened the end says so: a forked child that closes its copy leaves the record where it is. */
static void tbu_withdraw(struct tbu *u)
{
	if (u->owner != getpid())
		return;
	if (u->sock >= 0) {
		for (int i = 0; i < 3; i++)
			tbu_dgram_send(u, 1);
		return;
	}
	if (u->dirfd >= 0 && u->mine_name[0])
		unlinkat(u->dirfd, u->mine_name, 0);
}

/* Is this datagram's sender the far end of the cable? By the group: a link-local address on the cable's own
 * interface that is not this end's own (a record this host sent comes back from the group to every socket joined
 * to it). With udp:=<address>: that address. */
static int tbu_from_far(const struct tbu *u, const struct sockaddr_in6 *from, socklen_t len)
{
	if (len < sizeof(*from) || from->sin6_family != AF_INET6)
		return 0;
	if (!u->ifindex)
		return !memcmp(&from->sin6_addr, &u->to.sin6_addr, sizeof(from->sin6_addr));
	if (!IN6_IS_ADDR_LINKLOCAL(&from->sin6_addr) || from->sin6_scope_id != u->ifindex)
		return 0;
	return !u->self_have || memcmp(&from->sin6_addr, &u->self_addr, sizeof(from->sin6_addr));
}

/* The far end's record now. 1: *r holds it; 0: none. Every record at the far end's place that this end may believe
 * goes through tbu_rec_event; one it may not believe, or does not take, changes nothing. */
static int tbu_peer(struct tbu *u, struct tbu_rec *r, int *dead)
{
	ssize_t n;
	int fd;

	*dead = 0;
	if (u->sock >= 0) {
		struct tbu_dgram d;

		for (int i = 0; i < 64; i++) {
			struct sockaddr_in6 from;
			socklen_t flen = sizeof(from);

			n = recvfrom(u->sock, &d, sizeof(d), 0, (struct sockaddr *)&from, &flen);
			if (n < 0)
				break;
			u->st_read++;
			if (n < (ssize_t)offsetof(struct tbu_dgram, rec) || !tbu_from_far(u, &from, flen)) {
				u->st_not_far++;
				continue;       /* not from the far end's address on this cable's interface */
			}
			if (d.magic != TBU_DGRAM_MAGIC || d.key != u->keyhash || d.from_port != u->l.peer_port ||
			    memcmp(d.slot, u->slot, sizeof(d.slot))) {
				u->st_not_mine++;
				continue;       /* another cable's, another lane's, this end's own number, or noise */
			}
			if (d.version != TBU_VERSION) {
				tbu_version_say(u, d.version);
				continue;
			}
			if (n != (ssize_t)sizeof(d) || d.bye > 1 || !tbu_rec_ok(u, &d.rec, d.bye))
				continue;
			/* where it came from is where this end's records go too, unless they go there already (the far
			 * address given: udp:=<address>): an end that may not speak first answers its sender */
			if (memcmp(&from.sin6_addr, &u->to.sin6_addr, sizeof(from.sin6_addr)) || u->to.sin6_port != u->far_port)
				tbu_far_add(u, &from.sin6_addr, 1);
			u->heard = 1;           /* answered with this end's record: it names the session just read, and a far
						 * end that lives answers it in turn */
			tbu_rec_event(u, &d.rec, (int)d.bye, u->mkey != NULL || tbu_gone(u));
		}
		if (u->peer_have)
			*r = u->peer_rec;
		return u->peer_have;
	}
	fd = openat(u->dirfd, u->peer_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		/* withdrawn, or not come yet: by files that is the far end's own act (the folder is the user's) */
		if (u->peer_have)
			tbu_rec_gone(u, u->peer_rec.session);
		return 0;
	}
	n = read(fd, r, sizeof(*r));
	close(fd);
	if (n >= (ssize_t)offsetof(struct tbu_rec, link) && r->magic == TBU_MAGIC && r->version != TBU_VERSION)
		tbu_version_say(u, r->version);
	else if (n == (ssize_t)sizeof(*r) && tbu_rec_ok(u, r, 0)) {
		if (!tbu_pid_alive(r->pid)) {
			*dead = 1;
			u->peer_have = 0;
			return 0;
		}
		tbu_rec_event(u, r, 0, 1);
	}
	/* the record held stands while its writer lives */
	if (u->peer_have && tbu_pid_alive(u->peer_rec.pid)) {
		*r = u->peer_rec;
		return 1;
	}
	u->peer_have = 0;
	return 0;
}

/* This end's own link-local address on the interface, for telling its own records from the far end's. */
static void tbu_self_addr(struct tbu *u, const char *ifname)
{
	struct ifaddrs *all, *a;

	if (getifaddrs(&all))
		return;
	for (a = all; a; a = a->ifa_next) {
		const struct sockaddr_in6 *sa = (const struct sockaddr_in6 *)a->ifa_addr;

		if (!sa || sa->sin6_family != AF_INET6 || strcmp(a->ifa_name, ifname) || !IN6_IS_ADDR_LINKLOCAL(&sa->sin6_addr))
			continue;
		u->self_addr = sa->sin6_addr;
#ifdef __APPLE__
		/* the BSD stacks keep the scope in the address's second word inside the kernel's lists */
		u->self_addr.s6_addr[2] = u->self_addr.s6_addr[3] = 0;
#endif
		u->self_have = 1;
		break;
	}
	freeifaddrs(all);
}

/* The meeting by datagrams: `how` is "<interface>" (a link-local group on it) or "=<address>". The socket takes
 * IPv6 only; by the group it is bound to the cable's interface, so that nothing arriving elsewhere reaches it, and
 * tbu_peer looks at every sender besides. 0, or a negative errno, said. */
/* What the datagram set-up says when it cannot be had. An end that only tells which link it runs (the rings' end,
 * rdmany_link_uc_other_open) says nothing: where it cannot speak on the cable's interface (no address there, as on a port
 * that is a member of the Thunderbolt Bridge, macOS's default), nothing is said on the cable and nothing is lost,
 * and a line at every open of a device would tell a user of a fault there is none of. */
#define TBU_UDP_SAY(u, ...) do { if (!(u)->rings) fprintf(stderr, __VA_ARGS__); } while (0)

static int tbu_udp_open(struct tbu *u, const char *how)
{
	const char *v = getenv("RDMANY_UC_MEET_PORT");
	unsigned base = v && *v ? (unsigned)strtoul(v, NULL, 0) : TBU_PORT;
	/* a port per end and per lane (the lane's name, hashed into eight): the lanes of a cable do not share one */
	unsigned lane = (unsigned)(tbu_fnv(u->slot) % 8u) * 64u;
	struct sockaddr_in6 me;
	int one = 1, hops = 1, fl;

	memset(&u->to, 0, sizeof(u->to));
	u->to.sin6_family = AF_INET6;
	u->to.sin6_port = htons((uint16_t)(base + lane + u->l.peer_port % 64));
	u->far_port = u->to.sin6_port;
	u->sock = socket(AF_INET6, SOCK_DGRAM, 0);
	if (u->sock < 0)
		return -errno;
	fcntl(u->sock, F_SETFD, FD_CLOEXEC);
	if (setsockopt(u->sock, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one))) {
		int err = errno;

		TBU_UDP_SAY(u, "rdmany: link %s: the meeting's socket cannot be kept to IPv6: %s\n", u->l.spec, strerror(err));
		return -err;
	}
	if (*how == '=') {
		if (inet_pton(AF_INET6, how + 1, &u->to.sin6_addr) != 1) {
			TBU_UDP_SAY(u, "rdmany: link %s: RDMANY_UC_MEET: '%s' is not an IPv6 address\n", u->l.spec, how + 1);
			return -EINVAL;
		}
	} else {
		unsigned idx = if_nametoindex(how);
		struct ipv6_mreq mreq;

		if (!idx) {
			TBU_UDP_SAY(u, "rdmany: link %s: RDMANY_UC_MEET: no interface named '%s'\n", u->l.spec, how);
			return -ENODEV;
		}
		u->ifindex = idx;
		tbu_self_addr(u, how);
		/* several cables' ends share a port number (it names an end and a lane, not a cable): each socket is
		 * joined to the group on its own interface and bound to that interface */
		setsockopt(u->sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
		setsockopt(u->sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
#if defined(IPV6_BOUND_IF)
		if (setsockopt(u->sock, IPPROTO_IPV6, IPV6_BOUND_IF, &idx, sizeof(idx))) {
			int err = errno;

			TBU_UDP_SAY(u, "rdmany: link %s: the meeting's socket cannot be bound to %s: %s\n", u->l.spec, how, strerror(err));
			return -err;
		}
#elif defined(SO_BINDTODEVICE)
		/* where the system lets an ordinary user do it; the look at every sender (tbu_from_far) holds without */
		(void)setsockopt(u->sock, SOL_SOCKET, SO_BINDTODEVICE, how, (socklen_t)strlen(how) + 1);
#endif
		inet_pton(AF_INET6, TBU_GROUP, &u->to.sin6_addr);
		u->to.sin6_scope_id = idx;
		memset(&mreq, 0, sizeof(mreq));
		mreq.ipv6mr_multiaddr = u->to.sin6_addr;
		mreq.ipv6mr_interface = idx;
		/* the socket joins the group on its interface: macOS hands a group's datagrams only to sockets that did */
		if (setsockopt(u->sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, &idx, sizeof(idx)) ||
		    setsockopt(u->sock, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops)) ||
		    setsockopt(u->sock, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq))) {
			int err = errno;

			TBU_UDP_SAY(u, "rdmany: link %s: the meeting's group cannot be joined on %s: %s (has the interface an IPv6 link-local "
				"address?)\n", u->l.spec, how, strerror(err));
			return -err;
		}
		/* the ping of all nodes (tbu_hail): a datagram socket for ICMPv6, where an ordinary program may have
		 * one; bound to the cable's interface like the meeting's own. RDMANY_UC_HAIL=0: none */
		if (!((v = getenv("RDMANY_UC_HAIL")) && *v && !atoi(v)))
			u->icmp = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6);
		if (u->icmp >= 0) {
			fcntl(u->icmp, F_SETFD, FD_CLOEXEC);
			fl = fcntl(u->icmp, F_GETFL);
			if (fl >= 0)
				fcntl(u->icmp, F_SETFL, fl | O_NONBLOCK);
#if defined(IPV6_BOUND_IF)
			(void)setsockopt(u->icmp, IPPROTO_IPV6, IPV6_BOUND_IF, &idx, sizeof(idx));
#endif
			(void)setsockopt(u->icmp, IPPROTO_IPV6, IPV6_MULTICAST_IF, &idx, sizeof(idx));
			(void)setsockopt(u->icmp, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
		}
	}
	memset(&me, 0, sizeof(me));
	me.sin6_family = AF_INET6;
	me.sin6_port = htons((uint16_t)(base + lane + u->l.port % 64));
	if (bind(u->sock, (struct sockaddr *)&me, sizeof(me))) {
		int err = errno;

		TBU_UDP_SAY(u, "rdmany: link %s: the meeting's port %u cannot be had: %s\n", u->l.spec, base + lane + u->l.port % 64,
			strerror(err));
		return -err;
	}
	fl = fcntl(u->sock, F_GETFL);
	if (fl < 0 || fcntl(u->sock, F_SETFL, fl | O_NONBLOCK))
		return -errno;
	return 0;
}

/* ---- the queue pair ---- */

/* Frames of this link are lost (a request failed in the device, a receive came wrong, the far end's queue pair went
 * with frames on their way), or the device refused this end. The caller is told once, by -EIO from its next call
 * (link.h: "the link is gone or frames were lost"); until then nothing is taken from it or handed to it. Then the
 * pair is made anew (tbu_restart) and the two ends meet again: no cause ends a link for good. What a caller makes of
 * the -EIO is its own: the cable back end gives the link up there (its ordinary loss of a link: the provider's
 * policy stops the process, or fails its queue pairs); one that goes on calling finds the link armed again. */
static int tbu_break(struct tbu *u, const char *what, int rc)
{
	if (!u->broken) {
		u->breaks++;
		/* said each time while such losses are few, then at each doubling: a line cannot be had at a stranger's will */
		if (u->breaks <= 4 || !(u->breaks & (u->breaks - 1)))
			fprintf(stderr, "rdmany: link %s over %s: %s%s%s: frames of this link are lost; the two ends will meet again "
				"(loss %u of this link)\n", u->l.spec, u->devname, what, rc ? ": " : "", rc ? strerror(rc < 0 ? -rc : rc) : "",
				u->breaks);
	}
	u->broken = 1;
	u->armed = 0;
	return -EIO;
}

static int tbu_qp_new(struct tbu *u);
static void tbu_qp_wait(struct tbu *u, int rc);

/* After a loss was told (tbu_break): everything this end still held of the old pair is dropped (frames received and
 * not handed out, sends not completed, a burst under construction, what was asked of the old pair), and a new queue
 * pair is made, or waited for. The far end, which reads this end's new queue pair in its record, follows. */
static void tbu_restart(struct tbu *u)
{
	int rc;

	u->broken = 0;
	u->pend = 0;
	/* (a burst the caller is still building stays its own: its buffer is the link's and goes with no queue pair;
	 * its tx_put is answered like any on a link that is not armed, not with a second -EIO) */
	u->rx_rd = u->rx_done;
	u->rx_idle = 0;
	u->rx_more = u->rx_full = 0;
	u->tx_since = 0;
	u->said = 0;
	u->conn_fail = 0;
	u->backoff_ns = 0;
	u->retry_at = 0;
	if ((rc = tbu_qp_new(u)) && !u->broken)
		tbu_qp_wait(u, rc);
	u->look_at = 0;
}

/* Post the receives that may be posted: up to TBU_RX_SLOTS - rx_window ahead of what was handed out. With `all`
 * every one of them now, one by one (a new queue pair, before its connect); else, where the device takes several at
 * once, only when TBU_RX_BATCH of them wait, in one call. */
static int tbu_repost(struct tbu *u, int all)
{
	uint64_t goal = u->rx_rd + (TBU_RX_SLOTS - TBU_WINDOW);

	/* a queue pair not yet given its peer takes its receives one by one (`all`): several in one call before the
	 * connect came back out of order on Apple's device (2026-12-01), after it they come back as posted */
	while (!all && u->dev->post_recvv && u->rx_posted < goal && goal - u->rx_posted >= TBU_RX_BATCH) {
		void *va[UCDEV_BATCH];
		uint32_t n = goal - u->rx_posted > TBU_RX_BATCH ? TBU_RX_BATCH : (uint32_t)(goal - u->rx_posted);
		int rc;

		for (uint32_t i = 0; i < n; i++)
			va[i] = u->rx + (size_t)((u->rx_posted + i) % TBU_RX_SLOTS) * RDMANY_LINK_FRAME;
		rc = u->dev->post_recvv(u->q, u->rx_posted, va, n, u->rxkey);
		if (rc == -EAGAIN)
			return 0;
		if (rc)
			return tbu_break(u, "receives could not be posted", rc);
		u->rx_posted += n;
	}
	if (!all && u->dev->post_recvv)
		return 0;
	while (u->rx_posted < goal) {
		int rc = u->dev->post_recv(u->q, u->rx_posted, u->rx + (size_t)(u->rx_posted % TBU_RX_SLOTS) * RDMANY_LINK_FRAME, RDMANY_LINK_FRAME, u->rxkey);

		if (rc == -EAGAIN)
			return 0;
		if (rc)
			/* on a new queue pair (`all`) nothing is lost by it: no queue pair for now (tbu_qp_new) */
			return all ? -EIO : tbu_break(u, "a receive could not be posted", rc);
		u->rx_posted++;
	}
	return 0;
}

static int tbu_gate(struct tbu *u, int wait, int closing);
static void tbu_gate_end(struct tbu *u);
static void tbu_hold_put(int lkdir, const char *devname);
static void tbu_touch(struct tbu *u, uint64_t now);

/* A new queue pair for this link, unconnected, with its receives posted; the one before, if any, is destroyed with
 * whatever it still held (sends that had not left, receives that had not been filled). */
static int tbu_qp_new_do(struct tbu *u)
{
	int rc;

	if (u->q) {
		u->dev->qp_destroy(u->q);
		u->q = NULL;
	}
	u->qp_stale = 0;
	u->armed = 0;
	u->conn_session = 0;
	u->conn_gen = 0;
	u->conn_pid = 0;
	u->tx_done = u->tx_posted;              /* what was posted and had not left never will */
	u->rx_posted = u->rx_done;              /* the receives not filled went with the queue pair */
	u->gen++;
	if ((rc = u->dev->qp_create(u->d, TBU_TX_DEPTH, TBU_RX_SLOTS, &u->q, &u->addr))) {
		u->q = NULL;
		return rc;
	}
	if (tbu_repost(u, 1)) {
		/* the device took no receive for a new queue pair: no pair, nothing lost; tried again like a queue pair
		 * that cannot be had */
		u->broken = 0;
		u->dev->qp_destroy(u->q);
		u->q = NULL;
		return -EIO;
	}
	tbu_publish(u);
	return 0;
}

/* The same during a link's life, with the device's gate (tbu_gate): had in one try or not at all, since this runs
 * inside the caller's calls. Not had (-EAGAIN): the device is not called; the queue pair this end still has is
 * kept, used for nothing (qp_stale), and its record says it has none; tried again after a wait (tbu_qp_wait). */
static int tbu_qp_new(struct tbu *u)
{
	int rc;

	if (u->gated)
		return tbu_qp_new_do(u);        /* inside the open, which holds the gate */
	if ((rc = tbu_gate(u, 0, 0))) {
		u->armed = 0;
		u->qp_stale = u->q != NULL;
		return rc;
	}
	rc = tbu_qp_new_do(u);
	tbu_gate_end(u);
	return rc;
}

static int tbu_poll(struct tbu *u)
{
	struct ucdev_wc wc[16];
	int n;

	if (!u->q || u->qp_stale)
		return 0;
	do {
		n = u->dev->poll(u->q, wc, 16);
		if (n < 0)
			return tbu_break(u, "the device's completions cannot be read", n);
		for (int i = 0; i < n; i++) {
			if (wc[i].status)
				return tbu_break(u, wc[i].recv ? "a receive failed (a frame lost or damaged on the way, or a message "
								  "that did not fit its frame)" : "a request failed in the device", 0);
			if (wc[i].recv) {
				if (wc[i].id != u->rx_done || !wc[i].len || wc[i].len > RDMANY_LINK_FRAME)
					return tbu_break(u, "a receive completed out of its order or with no length", 0);
				u->rx_len[u->rx_done % TBU_RX_SLOTS] = wc[i].len;
				u->rx_done++;
			} else {
				u->tx_done++;
			}
		}
	} while (n == 16);
	return 0;
}

/* No queue pair can be had from the device now (all of the device's are held, by this or other processes): this
 * end has none to offer, says so in its record, and tries again after a wait. The link is not ended for
 * it: the device's queue pairs are few and shared, and whoever holds the others may let go. */
static void tbu_qp_wait(struct tbu *u, int rc)
{
	if (u->broken)
		return;
	if (!u->qp_said && rc != -EAGAIN && rc != -EBUSY) {
		u->qp_said = 1;
		fprintf(stderr, "rdmany: link %s over %s: no queue pair can be had from the device now (%s): tried again; the device's "
			"queue pairs are few and shared by every process of the host\n", u->l.spec, u->devname, strerror(-rc));
	}
	if (!u->qp_stale)
		u->q = NULL;
	tbu_publish(u);         /* this end's record now says that it has none (TBU_F_NOQP): not a goodbye */
	u->backoff_ns = u->backoff_ns ? (u->backoff_ns < TBU_CONNECT_WAIT_MAX_NS ? u->backoff_ns * 2 : u->backoff_ns) : TBU_CONNECT_WAIT_NS;
	u->retry_at = tbu_now() + u->backoff_ns;
}

/* One look at the far end's record, and what follows from it (the rules at the head of this file and above
 * tbu_key_load). */
static void tbu_meet(struct tbu *u, uint64_t now)
{
	struct tbu_rec r;
	int dead, have, pending, mine_changed = 0, rc;

	(void)tbu_peer(u, &r, &dead);
	pending = tbu_pending(u, now);
	have = u->peer_have;
	if (have)
		r = u->peer_rec;
	/* the next look: soon, unless this turn ends with the link armed and nothing pending (its last lines). The
	 * period of an armed link must not be kept by a turn that unarms it: the far end's next word, which arms it
	 * again, would wait a tenth of a second, and a far end that then leaves at once is never seen armed (met on
	 * Apple's device, 2026-12-01) */
	u->look_at = now + (pending ? TBU_PEND_LOOK_NS : TBU_LOOK_UNARMED_NS);
	if (u->sock >= 0) {
		/* by datagrams a record must be sent again: every TBU_BEACON_NS until the link is armed, and in answer
		 * to the far end's or when this end's own changed by what it read (an armed end is otherwise silent),
		 * no more often than TBU_ANSWER_NS */
		int say = (u->heard || u->republish) && now - u->sent_at >= TBU_ANSWER_NS;

		if (say || (!u->armed && now - u->sent_at >= TBU_BEACON_NS)) {
			u->heard = 0;
			tbu_publish(u);
		}
	} else if (u->republish) {
		/* by files: this end's record names the session it read and the one it holds, for a far end that
		 * waits for that; or it could not be written before */
		tbu_publish(u);
	}
	if (!have) {
		/* no far end, or one that left: nothing is sent toward a queue pair that may not be there */
		u->armed = 0;
		if (!u->silent_since)
			u->silent_since = now;
		/* An end that speaks no meeting this end can read cannot be told from one that has not come yet: said
		 * once, with every reading; the back end's own wait for its peer ends the queue pairs as for any absent
		 * peer. */
		if (!u->silence_said && now - u->silent_since >= u->silence_ns) {
			u->silence_said = 1;
			fprintf(stderr, "rdmany: link %s over %s: nothing heard from the far end of this cable for %.1f s. Either no "
				"program holds it yet; or the far end runs the cable over another link while this end runs it over "
				"the device's own RDMA: a Mac where our kernel extension is loaded runs its cables over the "
				"extension's rings unless told otherwise, and says nothing here (set RDMANY_MAC_LINK=apple on that "
				"Mac, or RDMANY_MAC_LINK=kext on both where both have the extension); or the two ends' meetings are "
				"set differently (files at one and datagrams at the other, another port, a key at one only, another "
				"release)\n", u->l.spec, u->devname, (double)u->silence_ns / 1e9);
			if (u->sock >= 0) {
				int shut = u->st_send_fail && !u->st_sent && u->st_send_errno == EHOSTUNREACH;

				fprintf(stderr, "rdmany: link %s: its meeting by datagrams so far: %u records sent, %u could not be sent%s%s; "
					"%u sent to the far host's own address (%u known), %u could not be; %u datagrams read, of which %u not "
					"from the far end's address on this interface and %u not of this cable and lane\n", u->l.spec,
					u->st_sent, u->st_send_fail, u->st_send_fail ? ": " : "",
					u->st_send_fail ? strerror(u->st_send_errno) : "", u->st_uni, u->nfar, u->st_uni_fail, u->st_read,
					u->st_not_far, u->st_not_mine);
				if (shut)
					/* what to do, in the words of Apple's note on local network privacy for who has the access */
					fprintf(stderr, "rdmany: link %s: nothing leaves this program: it has no access to the local network. "
						"macOS (15 and later) gives that access by itself to a daemon started by launchd, to a program "
						"running as root, and to a command-line tool run from Terminal or over SSH, with the processes it "
						"starts; any other program (one started by a launch agent or an application, or left running "
						"after its ssh session closed) is blocked until it is granted in System Settings > Privacy & "
						"Security > Local Network. Without it this end cannot speak first, but it can be spoken to and "
						"then answers: it meets a far end whose program has the access (start the far end's program from a "
						"terminal). Or start this program from a terminal or an ssh session that stays open. The frames "
						"themselves need no such access\n", u->l.spec);
			}
		}
		return;
	}
	u->silent_since = 0;
	u->silence_said = 0;
	if (r.link != TBU_LINK_UC) {
		/* The far end says it runs the cable over another link. Said once, with both choices; this end does not
		 * end for it (no record ends a link: whoever wrote this one may be wrong, or not the far end at all): it
		 * stays unarmed and waits for a far end set as it is. */
		if (!u->other_said) {
			u->other_said = 1;
			fprintf(stderr, "rdmany: link %s over %s: this end runs the cable over the device's own RDMA (unreliable connected "
				"queue pairs), the far end says it runs it over %s: the two ends must be set alike (on macOS: "
				"RDMANY_MAC_LINK), or they never meet\n", u->l.spec, u->devname,
				r.link == TBU_LINK_RINGS ? "the cable's rings (our kernel extension)" : "another link");
			/* this end's word once more, so that the far end hears which link this end runs (by datagrams the
			 * one sent at the open may have left before the far end listened) */
			if (u->sock >= 0)
				tbu_dgram_send(u, 0);
		}
		u->armed = 0;
		return;
	}
	if (r.flags & TBU_F_NOQP) {
		/* the far end lives and has no queue pair to offer now: nothing to connect to; its next record that has
		 * one is another generation, and this end's queue pair follows it then */
		u->armed = 0;
		return;
	}
	if (u->conn_session && (u->conn_session != r.session || u->conn_gen != r.gen)) {
		/* The far end has another queue pair than the one mine is connected to. Where its session goes on (the
		 * same back end is at the other end) and frames of this link were on their way, they are lost with the
		 * queue pair: the link says so and ends, as its contract asks, instead of handing out what follows a gap.
		 * Where the session changed, the far process is another: what was on its way to the old one is nobody's. */
		if (u->conn_session == r.session && !tbu_poll(u) && u->tx_done != u->tx_posted) {
			/* (only what this end's device has not completed is seen here: on a device whose completion means
			 * "taken by the device", frames on the wire are not counted) */
			tbu_break(u, "the far end replaced its queue pair while frames of this link were on their way to it, and its "
				  "session goes on", 0);
			return;
		}
		if (u->broken)
			return;
		if ((rc = tbu_qp_new(u))) {
			tbu_qp_wait(u, rc);
			return;
		}
	}
	if (!u->q || u->qp_stale) {
		/* after a connect that failed, or with no queue pair to be had: another, once the wait is over */
		if (now < u->retry_at)
			return;
		if ((rc = tbu_qp_new(u))) {
			tbu_qp_wait(u, rc);
			return;
		}
		u->qp_said = 0;
	}
	if (!u->conn_session && now >= u->retry_at && (!r.conn_session || (r.conn_session == u->session && r.conn_gen == u->gen))) {
		struct ucdev_addr to = r.addr;

		/* Which address the queue pair is given for its peer (RDMANY_UC_PEER_ADDR). On Apple's device the address
		 * is a formality on a cable with two ends: it must resolve, and a frame then goes to the queue pair that was
		 * given its sender's number (uc_probe owngid, anysrc2: measured on a Mac cabled to itself). This end's own
		 * address resolves by itself: no neighbour to find, nothing to send first, no leave to use the local
		 * network. So where both ends are on one host (the meeting by files) the queue pair is given the peer's
		 * number with this end's own addresses. Between two hosts the peer's own address is kept: nothing was
		 * measured there. */
		if ((u->peer_addr == TBU_ADDR_OWN || (u->peer_addr == TBU_ADDR_AUTO && u->sock < 0)) && u->addr.ngid) {
			to.ngid = u->addr.ngid;
			memcpy(to.gid, u->addr.gid, sizeof(to.gid));
		}
		rc = u->dev->qp_connect(u->q, &to);
		if (rc) {
			if (u->said != rc)
				fprintf(stderr, "rdmany: link %s over %s: its queue pair could not be given its peer (0x%x at LID %u): %s%s; "
					"trying again\n", u->l.spec, u->devname, r.addr.qpn, r.addr.lid, strerror(-rc),
					rc == -ETIMEDOUT ? " (the device did not resolve the peer's address: is the IP interface it is tied to "
							   "up at both ends, with an address?)" :
					rc == -EINVAL ? " (the device wants an address to route to and the two ends offered none in common)" : "");
			u->said = rc;
			/* The same queue pair is tried again after a wait that grows from 10 to 160 ms: its record stands,
			 * so the peer need not replace its own. On Apple's device a connect toward a queue pair made just
			 * after another was destroyed fails for a second or more ("Bad address"; measured on a Mac cabled to
			 * itself), and each queue pair an end replaces is one more its peer must replace, which starts that
			 * time anew. After TBU_CONNECT_TRIES failures (about five seconds) the queue pair is given up:
			 * until the next one this end has none, and its record says so (TBU_F_NOQP), so that the peer
			 * connects to nothing. */
			u->backoff_ns = u->backoff_ns ? (u->backoff_ns < TBU_CONNECT_WAIT_MAX_NS ? u->backoff_ns * 2 : u->backoff_ns) : TBU_CONNECT_WAIT_NS;
			u->retry_at = tbu_now() + u->backoff_ns;
			if (++u->conn_fail % TBU_CONNECT_TRIES)
				return;
			/* given up: it is destroyed with the next one's making, under the device's gate (tbu_qp_new);
			 * until then it is used for nothing */
			u->qp_stale = 1;
			tbu_publish(u);
			return;
		}
		u->said = 0;
		u->backoff_ns = 0;
		u->conn_fail = 0;
		u->pair_gone = 0;       /* a pair of its own evidence again */
		u->conn_session = r.session;
		u->conn_gen = r.gen;
		u->conn_pid = u->sock >= 0 ? 0 : r.pid; /* a process id means something on this host only */
		mine_changed = 1;
	}
	if (mine_changed)
		tbu_publish(u);
	u->armed = u->conn_session == r.session && u->conn_gen == r.gen && r.conn_session == u->session && r.conn_gen == u->gen;
	if (u->armed && !pending)
		u->look_at = tbu_now() + TBU_LOOK_ARMED_NS;
}

/* Is this descriptor still the file it was when this code opened it? A program may close descriptors it did not
 * open (every one above 2 before it goes on as a daemon, a careless close), and the number may be another file's
 * by then. A record lock goes with such a close, and a lock of the open file with its last descriptor, while the
 * device, which is no descriptor, stays open: the process then holds a device with none of its locks (R12-1). */
static int tbu_fd_is(int fd, dev_t dev, ino_t ino)
{
	struct stat st;

	return fd >= 0 && !fstat(fd, &st) && st.st_dev == dev && st.st_ino == ino;
}

/* A kept descriptor is closed only while it is still this code's: a number the program closed and got again for a
 * file of its own is the program's. */
static void tbu_close_own(int fd, dev_t dev, ino_t ino)
{
	if (tbu_fd_is(fd, dev, ino))
		close(fd);
}

/* This end stops using the device: for a lock it must hold and cannot have again. Every call that carries frames
 * answers an error from here to the close, with no restart (the cable back end gives the link up at the first: its
 * ordinary loss of a link), and nothing is made or unmade in Apple's device before the close. Not yet every call
 * stays away from the device (the reviewer's round 13, low, for after 0.2): tbu_tx_state and tbu_peer_departed
 * still poll it for completions, and on a device that takes regions on the way tbu_mem_reg and tbu_mem_unreg still
 * register and deregister (Apple's takes none there). */
static void tbu_stop(struct tbu *u, const char *why)
{
	if (!u->stopped)
		fprintf(stderr, "rdmany: link %s over %s: %s: this link stops using the device, and its calls answer an error from "
			"now on\n", u->l.spec, u->devname, why);
	u->stopped = 1;
	u->armed = 0;
}

/* The meeting's turn, when its time has come. Unarmed, the clock is read at every call; armed, at one call in 16. */
static void tbu_tick(struct tbu *u)
{
	uint64_t now;

	if (u->broken || u->stopped)
		return;
	if (u->armed && (++u->calls & 15))
		return;
	now = tbu_now();
	if (now >= u->touch_at)
		tbu_touch(u, now);
	if (now >= u->look_at)
		tbu_meet(u, now);
}

/* ---- the link ---- */

static void tbu_close(struct rdmany_link_end *l)
{
	struct tbu *u = (struct tbu *)l;

	if (!u)
		return;
	if (u->owner != getpid()) {
		/* a forked child's copy: the device's objects, the record and the lane are the parent's (verbs objects
		 * are not a child's to use or to destroy); only this copy's descriptors and memory go */
		if (u->sock >= 0)
			close(u->sock);
		if (u->icmp >= 0)
			close(u->icmp);
		tbu_close_own(u->lock_fd, u->lock_dev, u->lock_ino);
		tbu_close_own(u->lkdir, u->lk_dev, u->lk_ino);
		if (u->dirfd >= 0)
			close(u->dirfd);
		free(u->mkey);
		free(u);
		return;
	}
	if (u->q && u->armed && !u->broken) {
		/* what was handed to the device leaves before the queue pair goes (the back end's goodbye among it) */
		uint64_t until = tbu_now() + TBU_DRAIN_NS;

		while (u->tx_done < u->tx_posted && !u->broken && tbu_now() < until)
			tbu_poll(u);
	}
	if (u->session)
		tbu_withdraw(u);
	if (u->sock >= 0)
		close(u->sock);
	if (u->icmp >= 0)
		close(u->icmp);
	/* What this end holds in the device is unmade under the device's gate (held already when an open failed half
	 * way). Where the gate is not had in its time, the device is not called: its driver may be stuck, and what
	 * this end holds there is left to the system, which takes it back when the process ends. */
	if (u->d && !u->gated && tbu_gate(u, 1, 1)) {
		/* (said by the gate: closed without a call to the device; never kept waiting beyond the gate's time) */
	} else {
		if (u->q)
			u->dev->qp_destroy(u->q);
		for (int i = 0; i < TBU_REGS; i++)
			if (u->reg[i].mr && u->d)
				u->dev->dereg(u->d, u->reg[i].mr);
		if (u->rxmr)
			u->dev->dereg(u->d, u->rxmr);
		if (u->txmr)
			u->dev->dereg(u->d, u->txmr);
		if (u->d)
			u->dev->close(u->d);
		/* closed in order: this process's holder lock goes (with the last of its links on the device) */
		if (u->held)
			tbu_hold_put(u->lkdir, u->devname);
	}
	tbu_gate_end(u);
	tbu_close_own(u->lkdir, u->lk_dev, u->lk_ino);
	tbu_close_own(u->lock_fd, u->lock_dev, u->lock_ino);
	if (u->dirfd >= 0)
		close(u->dirfd);
	free(u->mkey);
	free(u->rx);
	free(u->tx);
	free(u);
}

/* Whole pages for an area the device will be given, zeroed. Never across a multiple of 4 GiB of addresses: Apple's
 * device names a region's memory by the region's key and the low 32 bits of an address (a window of 4 GiB a key),
 * so an area that crossed such a line would have its far part named wrongly. One in a thousand areas of this size
 * would; the one that does is kept until another is had, and freed. */
static void *tbu_pages(size_t len)
{
	void *p = NULL, *again = NULL;
	size_t whole = (len + RDMANY_LINK_PAGE - 1) & ~(size_t)(RDMANY_LINK_PAGE - 1);

	if (posix_memalign(&p, RDMANY_LINK_PAGE, whole))
		return NULL;
	if (((uintptr_t)p >> 32) != (((uintptr_t)p + whole - 1) >> 32)) {
		if (posix_memalign(&again, RDMANY_LINK_PAGE, whole))
			again = NULL;
		free(p);
		p = again;
		if (!p || ((uintptr_t)p >> 32) != (((uintptr_t)p + whole - 1) >> 32)) {
			free(p);
			return NULL;
		}
	}
	memset(p, 0, len);
	return p;
}

/*
 * The device's gate: one opener or closer at a time, and none beside a holder that is dying.
 *
 * Met on Apple's device (a Mac cabled to itself, 2026-12-01; its own log): a process that held a queue pair was
 * ended by a signal, and 7 ms later another process opened the same device, allocated a protection domain and
 * freed it. The dead process's queue pair was being torn down in the kernel at that moment (on its own exiting
 * thread: "deactivating TX path", a step that takes about 22 ms; a whole orderly close 47 to 51 ms); neither that
 * step nor the other process's call ever returned. Every later call to allocate a protection domain on that device
 * blocked for good, in processes that could not be killed; a close on the Mac's other port hung four minutes later;
 * the Mac crashed when the cable was then pulled. The same two steps had run at that distance three times before
 * with no harm, and a device opened a second after a holder was killed, or after the killed process had been waited
 * for, about seventy-five times.
 *
 * So this link keeps its own processes from that sequence, as far as a library can:
 *   - the lane's lock is taken before the first call to the device: a second opener of a held lane never touches
 *     the device;
 *   - every sequence of calls that makes or unmakes something in the device (the open with its regions and first
 *     queue pair; a queue pair replaced during a link's life; the close; a listing of the devices) runs with the
 *     host's gate held: a lock file, one holder at a time among all the host's processes (and, inside a process,
 *     among its threads);
 *   - each process keeps a holder lock of its own for as long as it has a device open, on a file that names it.
 *     Before it calls the device, an opener looks at the holders of that device: one that is on its way out is
 *     waited for until it is gone; one that is gone without having removed its file died with the device open, and
 *     after it a wait is kept (TBU_SETTLE_NS, five times an orderly close as measured), once for each such file;
 *   - when the gate, or a holder on its way out, is not had within the gate's time (RDMANY_UC_GATE_MS, ten
 *     seconds), the device is NOT called. The line says what was seen: which file, held by which process of which
 *     user, for how long. It advises a restart only where a process is seen on its way out and does not finish:
 *     that is what a stuck driver looks like, and a stuck driver is made worse by every further call, by every
 *     process ended, and by its cable pulled. Where the gate is merely held by a process that runs, the line says
 *     to look at that process. An open then returns an error; a close returns after leaving what it holds in the
 *     device to the system: it is never kept waiting beyond the gate's time.
 *
 * The locks are record locks of the process (fcntl): they are not inherited by a child it forks, and they go when
 * the process ends. (A lock of the open file would be kept by a forked child, under the name of a process that is
 * gone.) Who holds one is asked of the system, not read from the file.
 *
 * What rests on an inference: that a holder which is on its way out has its device's teardown still ahead or under
 * way, and one that is gone has it behind. Read on macOS from one log (the teardown ran on the exiting thread, and
 * that process's lane lock was still held meanwhile); neither system promises it. What does not rest on it: the gate
 * itself (processes that are alive never overlap), and the wait kept after a holder's death.
 *
 * What this cannot cover: another program on the host that uses the device's RDMA without this library (the
 * vendor's own tools among them); a holder killed during the milliseconds of another process's open; and, in a
 * folder everyone may write in, another user who holds the gate's file or makes it unwritable: every open, close
 * and listing of this library on the host then waits the gate's time and is refused (the lane lock's class: no
 * kernel piece arbitrates; RDMANY_UC_LOCK_DIR puts the locks where only the devices' users may write). Not shown on
 * Apple's device: the sequence is not to be made on purpose.
 *
 * The files are beside the lanes' locks (a simulated device: its folder; a device of the host: /tmp, or the folder
 * of RDMANY_UC_LOCK_DIR), opened like them: no link followed, no wait, nothing but a plain file taken.
 */
#define TBU_GATE_NAME   "rdmany-ucdev.gate"
#define TBU_HOLD_PRE    "rdmany-hold-"
#define TBU_GATE_LOOK_US 1000u          /* a waiter looks again this often: the last of N openers that start at once
					 * waits about N open times plus N of these */
#define TBU_GATE_SAY_NS 3000000000ull   /* a wait this long is said */
#define TBU_GATE_MAX_MS 10000ull        /* and after this long the device is not called (RDMANY_UC_GATE_MS) */
#define TBU_SETTLE_NS   250000000ull    /* kept after a holder that died with its device open */
#define TBU_PID_GONE    0
#define TBU_PID_ALIVE   1
#define TBU_PID_EXITING 2

static int (*tbu_pid_state_hook)(long pid);     /* tests: what tbu_pid_state answers; -1: ask the system */
static uint64_t tbu_g_settle_until;             /* this process calls no device before */
static pthread_mutex_t tbu_g_gate_mu = PTHREAD_MUTEX_INITIALIZER;       /* the gate among this process's threads */
static int tbu_g_gate_fd = -1;                  /* the gate's file while this process holds its lock */
/* dead holders' files already waited after: a file is known by its number and the time it was made (a number is
 * given again to a later file) */
static struct { dev_t dev; ino_t ino; long long made; } tbu_g_stale[32];
static unsigned tbu_g_nstale;

/* Linux: a line of /proc/<pid>/stat: its process's state for the gate. The flag "exiting" (the kernel's PF_EXITING,
 * 4, in the ninth field) is set from the start of a process's exit, while what it held is being taken back. Once it
 * is a zombie (state Z, or X) everything it held has been taken back, the devices it had open included: it only
 * waits to be collected by its parent, which may never come, and is no holder of anything: gone. */
__attribute__((unused)) static int tbu_stat_state(const char *line)
{
	const char *c = strrchr(line, ')');
	unsigned long flags = 0;
	char state = 0;

	if (!c || sscanf(c + 1, " %c %*d %*d %*d %*d %*d %lu", &state, &flags) < 1)
		return TBU_PID_ALIVE;
	if (state == 'Z' || state == 'X' || state == 'x')
		return TBU_PID_GONE;
	return (flags & 4ul) ? TBU_PID_EXITING : TBU_PID_ALIVE;
}

/* A process: gone, alive, or on its way out (signalled or exiting, not yet done: what it held in a device may be
 * under teardown). A process that has exited and only waits to be collected (a zombie) is gone: the system has
 * taken back all it held. Its user where known. A process that cannot be looked at is taken for alive.
 * macOS (measured, 26.4): the short form of proc_pidinfo answers for a process of any user; it answers "no such
 * process" for one that has exited and is not yet collected, as for one that never was. */
static int tbu_pid_state(long pid, long *uid)
{
	int rc = tbu_pid_state_hook ? tbu_pid_state_hook(pid) : -1;

	if (uid)
		*uid = -1;
	if (rc >= 0)
		return rc;
	if (pid <= 0)
		return TBU_PID_GONE;
#ifdef __APPLE__
	{
		struct proc_bsdshortinfo si;

		errno = 0;
		if (proc_pidinfo((int)pid, PROC_PIDT_SHORTBSDINFO, 0, &si, (int)sizeof(si)) != (int)sizeof(si))
			return errno == ESRCH ? TBU_PID_GONE : TBU_PID_ALIVE;
		if (uid)
			*uid = (long)si.pbsi_uid;
		if (si.pbsi_status == 5 /* a zombie */)
			return TBU_PID_GONE;
		return (si.pbsi_flags & PROC_FLAG_INEXIT) ? TBU_PID_EXITING : TBU_PID_ALIVE;
	}
#else
	{
		char path[64], line[512];
		struct stat st;
		FILE *f;

		snprintf(path, sizeof(path), "/proc/%ld", pid);
		if (!stat(path, &st) && uid)
			*uid = (long)st.st_uid;
		snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
		if (!(f = fopen(path, "re")))
			return errno == ENOENT || (kill((pid_t)pid, 0) && errno == ESRCH) ? TBU_PID_GONE : TBU_PID_ALIVE;
		rc = fgets(line, sizeof(line), f) ? tbu_stat_state(line) : TBU_PID_ALIVE;
		fclose(f);
		return rc;
	}
#endif
}

static long tbu_st_mtime_ns(const struct stat *st)
{
#ifdef __APPLE__
	return st->st_mtimespec.tv_nsec;
#else
	return st->st_mtim.tv_nsec;
#endif
}

static uint64_t tbu_gate_max_ns(void)
{
	const char *v = getenv("RDMANY_UC_GATE_MS");

	return (v && *v ? strtoull(v, NULL, 0) : TBU_GATE_MAX_MS) * 1000000ull;
}

/* The folder of the locks, opened anew: a simulated device's (`lkdir`), or the host's. Or a negative errno. */
/* The folder of the locks of this host's devices: /tmp, or the folder RDMANY_UC_LOCK_DIR names (which must exist
 * and be a folder, not a link to one). It is opened once in a process, at the first need of it, and kept by its
 * descriptor: every later lock file of the process is reached through that descriptor. So the setting changed
 * inside the process after that changes nothing (the look at a holder's files would otherwise ask in the other
 * folder, take what it does not find there for removed, and move this process's locks there: R11-1), and the
 * folder's name is never resolved a second time. `named`: whether the setting named it. A descriptor of the
 * caller's own, to close; or a negative errno (nothing is kept then: the next need tries again). */
#define TBU_LK_HOST_KEPT 2      /* (for the test, which is also built against a link that keeps none, or keeps a number) */
static struct tbu_lkhost {
	int fd, named;
	dev_t dev;
	ino_t ino;
	char path[];            /* the folder as it was named at the first need: where it is opened again */
} *tbu_g_lkhost;                /* published once; replaced, never freed, when its descriptor is found not to be the folder */

static int tbu_lk_host(int *named)
{
	struct tbu_lkhost *h = __atomic_load_n(&tbu_g_lkhost, __ATOMIC_ACQUIRE), *fresh, *seen = h;
	struct stat st;
	int fd, lost;

	/* The kept descriptor is looked at before each use (R12-1): a program may close what it did not open, and the
	 * number may be another folder's by then, in which the gate would be taken unknown to every other process.
	 * One that is not the folder it was is left alone (it is the program's now) and the folder is opened anew. */
	lost = h && !tbu_fd_is(h->fd, h->dev, h->ino);
	if (!h || lost) {
		/* (opened again: by the name it had at the first need, whatever the setting says now) */
		const char *env = lost ? NULL : getenv("RDMANY_UC_LOCK_DIR"), *where = lost ? h->path : env && *env ? env : "/tmp";
		int n = lost ? h->named : env && *env;

		fd = open(where, O_RDONLY | O_DIRECTORY | O_CLOEXEC | (n ? O_NOFOLLOW : 0));
		if (fd < 0)
			return -errno;
		if (fstat(fd, &st) || !(fresh = malloc(sizeof(*fresh) + strlen(where) + 1))) {
			close(fd);
			return -ENOMEM;
		}
		fresh->fd = fd;
		fresh->named = n;
		fresh->dev = st.st_dev;
		fresh->ino = st.st_ino;
		strcpy(fresh->path, where);
		if (__atomic_compare_exchange_n(&tbu_g_lkhost, &seen, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			if (lost)
				fprintf(stderr, "rdmany: the descriptor of the folder of this host's locks, which this process keeps, was "
					"closed by the program (a program must not close descriptors it did not open): the folder is opened "
					"again by its name%s\n", st.st_dev == h->dev && st.st_ino == h->ino ? "" : ", and is ANOTHER folder than "
					"before (the folder was replaced): this process's locks made so far are in the old one");
			h = fresh;      /* (the record before it is not freed: another thread may be reading it) */
		} else {
			close(fd);      /* another thread of this process was first: its folder is the process's */
			free(fresh);
			h = seen;
		}
	}
	if (named)
		*named = h->named;
	fd = fcntl(h->fd, F_DUPFD_CLOEXEC, 0);
	return fd < 0 ? -errno : fd;
}

static int tbu_lk_dirfd(int lkdir)
{
	int fd;

	if (lkdir < 0)
		return tbu_lk_host(NULL);
	fd = fcntl(lkdir, F_DUPFD_CLOEXEC, 0);
	return fd < 0 ? -errno : fd;
}

/* Tests: what the system answers to one openat of a lock file; NULL: the system is asked. */
static int (*tbu_openat_hook)(int dirfd, const char *name, int flags, mode_t mode);

static int tbu_openat(int dirfd, const char *name, int flags, mode_t mode)
{
	return tbu_openat_hook ? tbu_openat_hook(dirfd, name, flags, mode) : openat(dirfd, name, flags, mode);
}

/* A file that several processes may make at the same instant in a folder they hold by its descriptor (the gate, a
 * lane's lock), opened to be locked: the file that is there, or a new one. Never by one openat with O_CREAT alone.
 * On macOS such a call, when another process makes the same name at the same instant, answers "no such file" for
 * the file the other has just made: measured on 26.4 in 19,521 of 40,000 opens (two processes, 20,000 times), and
 * met on 26.3; never by a path (open), never with O_EXCL, and one more asking always passed. Linux orders the two.
 * So: what is there is opened; where nothing is, the file is made with O_EXCL; where another made it in between, or
 * the system says "no such file" once more, the look starts over. Bounded: in a folder that was removed every
 * asking says "no such file", and the caller refuses with that. The descriptor, or -1 with errno. */
#define TBU_MAKE_TRIES  64

static int tbu_openat_make(int dirfd, const char *name, mode_t mode)
{
	int fd = -1;

	for (int i = 0; i < TBU_MAKE_TRIES; i++) {
		fd = tbu_openat(dirfd, name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd >= 0 || errno != ENOENT)
			break;
		fd = tbu_openat(dirfd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, mode);
		if (fd >= 0 || (errno != EEXIST && errno != ENOENT))
			break;
	}
	return fd;
}

/* A lock file in that folder: no link followed, no wait, a plain file or nothing. `write`: to be locked by this
 * process (opened to write, made if it is not there, and writable by every user where it is shared: `mode`); else
 * only looked at. The descriptor, or a negative errno. */
static int tbu_lk_open(int dirfd, const char *name, int write, mode_t mode, struct stat *st)
{
	int fd = write ? tbu_openat_make(dirfd, name, mode) : openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (fstat(fd, st) || !S_ISREG(st->st_mode)) {
		close(fd);
		return -EACCES;
	}
	if (write && st->st_uid == geteuid() && st->st_nlink == 1)
		(void)fchmod(fd, mode);         /* whatever the umask */
	return fd;
}

/* Who holds a lock on this file, as the system says: its process, or 0 when nobody does. */
static long tbu_lk_holder(int fd)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };

	return fcntl(fd, F_GETLK, &fl) || fl.l_type == F_UNLCK ? 0 : (long)fl.l_pid;
}

static int tbu_lk_take(int fd)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };

	return fcntl(fd, F_SETLK, &fl) ? -1 : 0;
}

/* The line of a device that is not called. `state`: of the process named. A restart is advised only where a process
 * is seen on its way out and does not finish. */
static void tbu_gate_say(const char *who, const char *file, const char *role, long pid, long uid, int state, double s, int closing)
{
	char whom[96] = "a process that could not be named";

	if (pid > 0 && uid >= 0)
		snprintf(whom, sizeof(whom), "process %ld of user %ld", pid, uid);
	else if (pid > 0)
		snprintf(whom, sizeof(whom), "process %ld", pid);
	fprintf(stderr, "rdmany: link %s: %s (%s): %s, %s for %.1f s. This program does not call the device: %s. ", who, role, file,
		whom, state == TBU_PID_EXITING ? "which is on its way out and has not finished" : "which is running, has held it", s,
		closing ? "it closes without it, and what it holds there is left to the system" : "it is not opened");
	if (state == TBU_PID_EXITING)
		fprintf(stderr, "A process that does not finish leaving a device is what a stuck driver looks like. If programs that use "
			"this host's RDMA devices also hang at their start and cannot be ended, it is stuck: then start none, end none, "
			"do not unplug the cable (a Mac in that state crashed when its cable was pulled), save your work and restart the "
			"host\n");
	else
		fprintf(stderr, "One program at a time opens or closes a device, for milliseconds: a process that holds this for "
			"seconds is stopped, or waits in the device. Look at it%s; let it go on, or end it, and try again\n",
			pid > 0 ? " (ps -p with its number)" : "");
}

static void tbu_gate_drop(void)
{
	if (tbu_g_gate_fd >= 0)
		close(tbu_g_gate_fd);   /* the lock goes with the descriptor */
	tbu_g_gate_fd = -1;
	pthread_mutex_unlock(&tbu_g_gate_mu);
}

/* Take the gate. `wait`: wait for it, up to the gate's time; else one try. 0: this thread holds it (tbu_gate_drop);
 * -EAGAIN (one try, held by another); -EBUSY (not had in time: said, the device is not to be called); another
 * negative errno, said. */
static int tbu_gate_take(const char *who, int lkdir, int wait, int closing)
{
	uint64_t t0 = tbu_now(), max = tbu_gate_max_ns(), now;
	struct stat st;
	int dirfd, fd = -1, said = 0, mine = 0;

	for (;;) {
		long pid = 0, uid = -1;
		int state = TBU_PID_ALIVE;

		now = tbu_now();
		if (now < tbu_g_settle_until) {
			if (!wait)
				return -EAGAIN;
			usleep(TBU_GATE_LOOK_US);
			t0 = tbu_now();         /* the settling time is not a wait for someone */
			continue;
		}
		/* among this process's threads, then among the host's processes */
		if (!mine && !pthread_mutex_trylock(&tbu_g_gate_mu))
			mine = 1;
		if (mine && fd < 0) {
			if ((dirfd = tbu_lk_dirfd(lkdir)) < 0) {
				fprintf(stderr, "rdmany: link %s: the folder of the device's locks cannot be opened: %s\n", who, strerror(-dirfd));
				pthread_mutex_unlock(&tbu_g_gate_mu);
				return dirfd;
			}
			/* shared by the host's users where the folder is: every one of them must be able to lock it */
			fd = tbu_lk_open(dirfd, TBU_GATE_NAME, 1, lkdir >= 0 ? 0600 : 0666, &st);
			close(dirfd);
			if (fd < 0) {
				fprintf(stderr, "rdmany: link %s: the gate of this host's devices (%s, beside the lanes' locks) cannot be opened "
					"to be locked: %s. %s: refused, and no device is called\n", who, TBU_GATE_NAME, strerror(-fd),
					fd == -ENOENT || fd == -EEXIST ? "Either the folder of the locks was removed since this link opened it, or "
					"the file is being made and removed by another process as fast as it is looked at" :
					"Where it is another user's file that this user may not write, that user must remove it or make it "
					"writable");
				pthread_mutex_unlock(&tbu_g_gate_mu);
				return fd;
			}
		}
		if (mine && !tbu_lk_take(fd)) {
			tbu_g_gate_fd = fd;
			return 0;
		}
		if (!wait) {
			if (fd >= 0)
				close(fd);
			if (mine)
				pthread_mutex_unlock(&tbu_g_gate_mu);
			return -EAGAIN;
		}
		if (now - t0 >= max || (!said && now - t0 >= TBU_GATE_SAY_NS)) {
			if (mine)
				state = tbu_pid_state(pid = tbu_lk_holder(fd), &uid);
			else
				pid = (long)getpid();   /* another thread of this process */
			if (now - t0 >= max) {
				tbu_gate_say(who, TBU_GATE_NAME, "the gate that orders the opens and closes of this host's RDMA devices is held", pid,
					     mine ? uid : (long)geteuid(), pid ? state : TBU_PID_ALIVE, (double)(now - t0) / 1e9, closing);
				if (fd >= 0)
					close(fd);
				if (mine)
					pthread_mutex_unlock(&tbu_g_gate_mu);
				return -EBUSY;
			}
			said = 1;
			fprintf(stderr, "rdmany: link %s: waiting for process %ld, which opens or closes a device of this host (one at a "
				"time)\n", who, pid);
		}
		usleep(TBU_GATE_LOOK_US);
	}
}

/* The holders of a device (`devname`; NULL: of any), looked at with the gate held. A file whose lock is held by a
 * process that runs is a holder at work: no business of this opener's. One whose locker, or whose named process
 * while it still exists, is on its way out is waited for (`wait`) until that process is gone. A file with no lock
 * and no such process is a holder that died with its device open (it would have removed its file): after it a wait
 * is kept before any device is called, once for each such file, whoever owns it and whether or not it can be
 * removed. 0; -EAGAIN (no wait asked, and one is leaving or the wait after a death runs); -EBUSY (a holder on its
 * way out not gone in the gate's time: said). */
static int tbu_holders_settle(const char *who, int lkdir, const char *devname, int wait, int closing)
{
	uint64_t max = tbu_gate_max_ns();
	char pre[96];
	struct dirent *e;
	int dirfd = tbu_lk_dirfd(lkdir), rc = 0, died = 0;
	DIR *d;

	if (dirfd < 0)
		return dirfd;
	snprintf(pre, sizeof(pre), "%s%s%s", TBU_HOLD_PRE, devname ? devname : "", devname ? "-" : "");
	if (!(d = fdopendir(dirfd))) {
		rc = -errno;
		close(dirfd);
		return rc;
	}
	rewinddir(d);           /* a simulated device's folder is a copy of one descriptor: its place is shared */
	while (!rc && (e = readdir(d))) {
		const char *tail = strrchr(e->d_name, '-');
		struct stat st;
		long named, pid, uid = -1;
		uint64_t t0;
		int fd, state, seen = 0;

		if (strncmp(e->d_name, pre, strlen(pre)) || !tail || (named = atol(tail + 1)) <= 0 || named == (long)getpid())
			continue;
		if ((fd = tbu_lk_open(dirfd, e->d_name, 0, 0, &st)) < 0)
			continue;
		for (t0 = tbu_now();; usleep(TBU_GATE_LOOK_US)) {
			/* whoever holds its lock, as the system says; with no lock, the process the file names */
			pid = tbu_lk_holder(fd);
			state = tbu_pid_state(pid ? pid : named, &uid);
			if (state != TBU_PID_EXITING)
				break;
			if (!wait) {
				rc = -EAGAIN;
				break;
			}
			if (tbu_now() - t0 >= max) {
				tbu_gate_say(who, e->d_name, "a holder of a device of this host has not finished leaving it", pid ? pid : named, uid,
					     TBU_PID_EXITING, (double)(tbu_now() - t0) / 1e9, closing);
				rc = -EBUSY;
				break;
			}
		}
		if (!rc && !pid) {
			/* no lock on it, and its process gone, or alive without it: that holder died with its device open */
			long long made = (long long)st.st_mtime * 1000000000ll + tbu_st_mtime_ns(&st);

			for (unsigned i = 0; i < sizeof(tbu_g_stale) / sizeof(tbu_g_stale[0]); i++)
				seen |= tbu_g_stale[i].ino == st.st_ino && tbu_g_stale[i].dev == st.st_dev && tbu_g_stale[i].made == made &&
					st.st_ino;
			if (!seen) {
				unsigned at = tbu_g_nstale++ % (sizeof(tbu_g_stale) / sizeof(tbu_g_stale[0]));

				tbu_g_stale[at].dev = st.st_dev;
				tbu_g_stale[at].ino = st.st_ino;
				tbu_g_stale[at].made = made;
				died = 1;
			}
			(void)unlinkat(dirfd, e->d_name, 0);    /* where this user may */
		}
		close(fd);
	}
	closedir(d);            /* closes dirfd */
	if (!rc && died)
		tbu_g_settle_until = tbu_now() + TBU_SETTLE_NS;
	if (!rc && tbu_now() < tbu_g_settle_until) {
		if (!wait)
			return -EAGAIN;
		while (tbu_now() < tbu_g_settle_until)
			usleep(TBU_GATE_LOOK_US);
	}
	return rc;
}

/* This process's holder lock of a device, kept for as long as one of its links has the device open: a record lock
 * on a file of its own that names it. */
static struct tbu_hold {
	char dev[UCDEV_NAME_MAX], name[160];
	int lkdir, fd, refs;
	dev_t fdev;             /* what the descriptor was when it was opened (tbu_fd_is) */
	ino_t fino;
	int lost_said;          /* its file was removed and could not be made again: said */
	pid_t pid;
} tbu_g_hold[8];
static pthread_mutex_t tbu_g_hold_mu = PTHREAD_MUTEX_INITIALIZER;

/* A child made by fork has none of its parent's locks (record locks are not inherited): its copies of the
 * descriptors go, and the two mutexes, which another thread of the parent may have held at that moment, are made
 * anew. */
static void tbu_atfork_child(void)
{
	static const pthread_mutex_t fresh = PTHREAD_MUTEX_INITIALIZER;

	if (tbu_g_gate_fd >= 0)
		close(tbu_g_gate_fd);
	tbu_g_gate_fd = -1;
	memcpy(&tbu_g_gate_mu, &fresh, sizeof(fresh));
	for (unsigned i = 0; i < sizeof(tbu_g_hold) / sizeof(tbu_g_hold[0]); i++) {
		if (tbu_g_hold[i].refs)
			tbu_close_own(tbu_g_hold[i].fd, tbu_g_hold[i].fdev, tbu_g_hold[i].fino);
		tbu_g_hold[i].refs = 0;
	}
	memcpy(&tbu_g_hold_mu, &fresh, sizeof(fresh));
}

static void tbu_atfork_once(void)
{
	pthread_atfork(NULL, NULL, tbu_atfork_child);
}

/* A new holder file of this process for a device, made in the locks' folder and locked: its descriptor, its name
 * in `x`; or -1. A file of this process's own, and of this copy of the library's own: two copies in one process (a
 * verbs library and a libfabric provider that each carry this code) must not share one, since a record lock goes
 * when the process closes any descriptor of its file. Hence a name that ends in a number drawn here; where a name
 * is taken by a file this process may not have, the next draw. */
static int tbu_hold_make(struct tbu_hold *x, int dirfd, int lkdir, const char *devname)
{
	struct stat st;
	int fd = -1;

	for (int k = 0; k < 4 && fd < 0; k++) {
		snprintf(x->name, sizeof(x->name), "%s%s-%ld.%04x", TBU_HOLD_PRE, devname, (long)getpid(), (unsigned)(tbu_random() & 0xffff));
		fd = openat(dirfd, x->name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, lkdir >= 0 ? 0600 : 0644);
		if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode) || tbu_lk_take(fd))) {
			close(fd);
			fd = -1;
		}
		if (fd >= 0 && lkdir < 0)
			(void)fchmod(fd, 0644);         /* whatever the umask: others look at it */
	}
	if (fd >= 0) {
		x->fdev = st.st_dev;
		x->fino = st.st_ino;
	}
	return fd;
}

static int tbu_hold_get(const char *who, int lkdir, const char *devname)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	struct tbu_hold *h = NULL, *spare = NULL;
	int dirfd, fd = -1, rc = 0;

	pthread_once(&once, tbu_atfork_once);
	pthread_mutex_lock(&tbu_g_hold_mu);
	for (unsigned i = 0; i < sizeof(tbu_g_hold) / sizeof(tbu_g_hold[0]); i++) {
		struct tbu_hold *x = &tbu_g_hold[i];

		if (x->refs && !strcmp(x->dev, devname) && (x->lkdir >= 0) == (lkdir >= 0))
			h = x;
		else if (!x->refs && !spare)
			spare = x;
	}
	if (h) {
		h->refs++;
	} else if (!spare) {
		rc = -ENFILE;
	} else if ((dirfd = tbu_lk_dirfd(lkdir)) < 0) {
		rc = dirfd;
	} else {
		fd = tbu_hold_make(spare, dirfd, lkdir, devname);
		close(dirfd);
		if (fd < 0) {
			rc = -EBUSY;
			fprintf(stderr, "rdmany: link %s: this process's holder file of %s (%s%s-%ld, beside the lanes' locks) cannot be "
				"made and locked: refused\n", who, devname, TBU_HOLD_PRE, devname, (long)getpid());
		} else {
			snprintf(spare->dev, sizeof(spare->dev), "%s", devname);
			spare->lkdir = lkdir;
			spare->fd = fd;
			spare->pid = getpid();
			spare->refs = 1;
			spare->lost_said = 0;
		}
	}
	pthread_mutex_unlock(&tbu_g_hold_mu);
	return rc;
}

static void tbu_hold_put(int lkdir, const char *devname)
{
	pthread_mutex_lock(&tbu_g_hold_mu);
	for (unsigned i = 0; i < sizeof(tbu_g_hold) / sizeof(tbu_g_hold[0]); i++) {
		struct tbu_hold *x = &tbu_g_hold[i];
		int dirfd;

		if (!x->refs || strcmp(x->dev, devname) || (x->lkdir >= 0) != (lkdir >= 0) || --x->refs)
			continue;
		/* closed in order: the file goes, so that nobody takes this process for one that died */
		if ((dirfd = tbu_lk_dirfd(lkdir)) >= 0) {
			unlinkat(dirfd, x->name, 0);
			close(dirfd);
		}
		tbu_close_own(x->fd, x->fdev, x->fino);
	}
	pthread_mutex_unlock(&tbu_g_hold_mu);
}

/* The gate and the look at the holders, for one end. `wait` as tbu_gate_take. */
static int tbu_gate(struct tbu *u, int wait, int closing)
{
	int rc = tbu_gate_take(u->l.spec, u->lkdir, wait, closing);

	if (!rc && (rc = tbu_holders_settle(u->l.spec, u->lkdir, u->devname, wait, closing)))
		tbu_gate_drop();
	if (!rc)
		u->gated = 1;
	return rc;
}

static void tbu_gate_end(struct tbu *u)
{
	if (u->gated)
		tbu_gate_drop();
	u->gated = 0;
}

/* One holder per lane of a device. A simulated device's lanes are its folder's (`lockdir`: that folder's
 * descriptor). A device of the host has one holder among all the host's users, whatever their temporary folders: a
 * file in /tmp that anyone may open and lock (and whose times its holder renews, tbu_touch), never followed through
 * a link, and written (the holder's process id, for the line a refused process gets) only when it is this user's
 * own file with no other name. The
 * descriptor is closed on exec, so a program the holder starts does not keep the lane. 0, or a negative errno, said. */
static int tbu_lane_lock(struct tbu *u, int lockdir, const char *slot)
{
	char name[160], who[24] = "";
	struct stat st;
	int fd, rc, dir = -1, named = 0;

	if (lockdir >= 0) {
		snprintf(name, sizeof(name), "uclock-%s-%s", u->devname, slot);
		fd = tbu_openat_make(lockdir, name, 0600);
	} else if ((dir = tbu_lk_host(&named)) < 0) {
		const char *where = getenv("RDMANY_UC_LOCK_DIR");

		rc = dir;
		fprintf(stderr, "rdmany: link %s: %s%s is not a folder that can be opened (%s): refused\n", u->l.spec,
			where && *where ? "RDMANY_UC_LOCK_DIR=" : "", where && *where ? where : "/tmp", strerror(-rc));
		return rc;
	} else if (named) {
		/* RDMANY_UC_LOCK_DIR: the locks of a host's devices in a folder of an administrator's choosing instead
		 * of /tmp (one that only the users who may hold a lane can write in: nobody else can then hold or block
		 * one). It must exist and be a folder, not a link to one; the same for every user of the host. The
		 * folder is the one this process opened at its first need (tbu_lk_host), whatever the setting says now. */
		snprintf(name, sizeof(name), "rdmany-lane-%s-%s.lock", u->devname, slot);
		fd = tbu_openat_make(dir, name, 0664);
		if (fd < 0 && errno == EACCES)
			fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		rc = errno;
		close(dir);
		errno = rc;
	} else {
		close(dir);
		/* a name in a folder everyone may write in: whatever is there is opened without following a link and
		 * without waiting (a FIFO's open would wait for its other end), and anything that is not a plain file is
		 * refused below */
		snprintf(name, sizeof(name), "/tmp/rdmany-lane-%s-%s.lock", u->devname, slot);
		/* (by its path: the form that two processes at the same instant are not refused in, on either system) */
		fd = open(name, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0666);
		if (fd < 0 && errno == EACCES)
			/* another user's plain file that this one may not write (made by an older build, or its mode
			 * changed): it is locked through a descriptor that cannot write it, and nothing of its content is
			 * used but digits for a line */
			fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	}
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		rc = fd < 0 ? -errno : -EACCES;
		fprintf(stderr, "rdmany: link %s: the lock of this lane of %s, %s%s, %s: refused%s\n", u->l.spec, u->devname,
			lockdir >= 0 ? "in the device's folder: " : "", name,
			fd < 0 && rc == -ELOOP ? "is a symbolic link" : fd < 0 ? strerror(-rc) :
			"is not a plain file (a FIFO, a folder, a device)",
			lockdir >= 0 ? "" : " (it is in a folder everyone may write in: whoever made it must remove it)");
		if (fd >= 0)
			close(fd);
		return rc;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		/* the holder wrote its process id into the lock when it took it: said, so that the user finds it */
		ssize_t n = pread(fd, who, sizeof(who) - 1, 0);

		if (n > 0) {
			who[n] = 0;
			who[strcspn(who, "\n")] = 0;
			for (char *c = who; *c; c++)
				if (*c < '0' || *c > '9')
					*c = '?';
		}
		if (n > 0 && atol(who) == (long)getpid())
			fprintf(stderr, "rdmany: link %s: this process holds this lane of %s already (%s)\n", u->l.spec, u->devname, name);
		else
			fprintf(stderr, "rdmany: link %s: another process holds this lane of %s%s%s (%s): a lane has one holder\n",
				u->l.spec, u->devname, n > 0 ? ": process " : "", n > 0 ? who : "", name);
		close(fd);
		return -EBUSY;
	}
	if (st.st_uid == geteuid() && st.st_nlink == 1) {
		char me[24];
		int n = snprintf(me, sizeof(me), "%ld\n", (long)getpid());

		if (lockdir < 0)
			/* whatever the umask: another user (of the group, in a folder of the administrator's) must be able
			 * to open it to lock it, and, holding the lane, to set its times (tbu_touch): for that it must be
			 * writable by that user, as the gate's file is. Any local user can hold a lane already (a stated
			 * limit), so this lets nobody do what they could not; what a holder writes here is read as digits
			 * for a line and nothing else. */
			(void)fchmod(fd, named ? 0664 : 0666);
		if (ftruncate(fd, 0) || pwrite(fd, me, (size_t)n, 0) != n) {
			/* the lock holds all the same: only the line of a refused process loses the number */
		}
	}
	u->lock_fd = fd;
	u->lock_dev = st.st_dev;
	u->lock_ino = st.st_ino;
	snprintf(u->lock_name, sizeof(u->lock_name), "%s", name);
	return 0;
}

/* The lock files of a holder that lives for days. The systems' cleaners of temporary folders delete what nothing
 * touched for days, open and locked or not: macOS's tmp_cleaner in /tmp after three days by a file's three times;
 * systemd-tmpfiles after ten (/tmp), skipping only a file under a lock of the open file, which a record lock is not.
 * A holder's file is made at the open and then neither read nor written, so it would go under a holder that still
 * has the device: the next opener would see no holder, wait for none that is dying and keep no wait after a death,
 * which is the one sequence the gate exists to prevent. So each end, at a long interval (an hour; RDMANY_UC_TOUCH_MS
 * for tests), from the look it makes anyway:
 *  - sets the times of its lane's lock and of this process's holder file of the device to now;
 *  - looks whether each is still at its name (tbu_still_named). A holder file whose name is gone, whatever removed
 *    it (a cleaner while this process was stopped, a user's rm), is said and made again. A lane's lock that is
 *    gone is taken again by its name; where another process holds that name by now, it is said once and this
 *    link goes on: two programs then hold one lane.
 *  - before either, looks whether each descriptor it keeps for a lock is still the file it was (tbu_fd_is): one
 *    that the program closed took its lock with it, while the device stays open. It is said, the file opened
 *    again and its lock taken again; where that cannot be done, this end stops using the device (tbu_stop).
 * What it leaves: a process that does not come here for longer than the cleaner's age (stopped, or never calling
 * into the link) can still lose its files; and between a removal, or a close by the program, and the next look, up
 * to the interval, the gate does not see this holder and its lane can be taken. */
#define TBU_TOUCH_NS    3600000000000ull

static uint64_t tbu_touch_ns(void)
{
	const char *e = getenv("RDMANY_UC_TOUCH_MS");
	long ms = e && *e ? atol(e) : 0;

	return ms > 0 ? (uint64_t)ms * 1000000ull : TBU_TOUCH_NS;
}

/* Is the file behind this descriptor still the one at its name (in the locks' folder; a whole path is taken as it
 * is)? Asked of the name, not of the file's link count: a count stays above 0 when the file has another name, and
 * another user can give it one (a hard link: on Linux to a file that user may read and write, which a lane's lock
 * and the gate's file are; on macOS to any). 1: it is, or nothing can be known (then nothing is done); 0: the name
 * is gone, or is another file's by now. */
static int tbu_still_named(int dirfd, const char *name, int fd)
{
	struct stat a, b;

	if (dirfd < 0 || fstat(fd, &a))
		return 1;
	if (fstatat(dirfd, name, &b, AT_SYMLINK_NOFOLLOW))
		return errno != ENOENT;
	return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* 0, or -EBADF: the process's holder file of this device went with a descriptor the program closed, and could be
 * neither opened and locked again nor made anew (the caller stops using the device). */
static int tbu_hold_touch(const char *who, int lkdir, const char *devname)
{
	int dirfd = tbu_lk_dirfd(lkdir), rc = 0;

	pthread_mutex_lock(&tbu_g_hold_mu);
	for (unsigned i = 0; i < sizeof(tbu_g_hold) / sizeof(tbu_g_hold[0]); i++) {
		struct tbu_hold *x = &tbu_g_hold[i], fresh;
		int fd, closed;

		if (!x->refs || strcmp(x->dev, devname) || (x->lkdir >= 0) != (lkdir >= 0))
			continue;
		closed = !tbu_fd_is(x->fd, x->fdev, x->fino);
		if (closed) {
			/* the program closed the descriptor: the record lock went with it. The file may still be at its
			 * name: opened and locked again */
			fd = dirfd < 0 ? -1 : openat(dirfd, x->name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
			if (fd >= 0 && tbu_fd_is(fd, x->fdev, x->fino) && !tbu_lk_take(fd)) {
				fprintf(stderr, "rdmany: link %s: the descriptor of this process's holder file of %s (%s) was closed by the "
					"program (a program must not close descriptors it did not open): its lock was dropped since; "
					"opened and locked again\n", who, devname, x->name);
				x->fd = fd;     /* (the old number is the program's now: not closed) */
				continue;
			}
			if (fd >= 0)
				close(fd);
		} else {
			(void)futimens(x->fd, NULL);
			/* a record lock also goes when the process closes any other descriptor of the file: taken again,
			 * which changes nothing where it is held */
			(void)tbu_lk_take(x->fd);
			if (tbu_still_named(dirfd, x->name, x->fd))
				continue;
		}
		fresh = *x;
		fd = dirfd < 0 ? -1 : tbu_hold_make(&fresh, dirfd, lkdir, devname);
		if (fd < 0) {
			if (!x->lost_said)
				fprintf(stderr, "rdmany: link %s: this process's holder file of %s (%s, beside the lanes' locks) %s while it "
					"holds the device, and cannot be made again: until it can, a program that opens %s in the instant "
					"this process dies is not made to wait\n", who, devname, x->name, closed ? "lost its descriptor to "
					"a close by the program" : "was removed", devname);
			x->lost_said = 1;
			if (closed)
				rc = -EBADF;
			continue;
		}
		fprintf(stderr, "rdmany: link %s: this process's holder file of %s (%s, beside the lanes' locks) %s while it holds the "
			"device: made again as %s\n", who, devname, x->name, closed ? "lost its descriptor to a close by the program, and "
			"is not at its name any more," : "was removed (a cleaner of temporary files, or by hand)", fresh.name);
		if (!closed)
			close(x->fd);   /* (the lock on the file that lost its name goes with it: nobody could see it) */
		fresh.fd = fd;
		fresh.lost_said = 0;
		*x = fresh;
	}
	pthread_mutex_unlock(&tbu_g_hold_mu);
	if (dirfd >= 0)
		close(dirfd);
	return rc;
}

static void tbu_touch(struct tbu *u, uint64_t now)
{
	u->touch_at = now + (u->touch_ns ? u->touch_ns : TBU_TOUCH_NS);
	/* The descriptors this end keeps for its locks are first looked at: each must still be the file it was
	 * (tbu_fd_is). One that the program closed took its lock with it: it is said, opened again and its lock taken
	 * again; where that cannot be done, this end holds a device without the lock that says so, and stops. The
	 * simulated device's folder first, since the others are found again through it. */
	if (u->lkdir >= 0 && !tbu_fd_is(u->lkdir, u->lk_dev, u->lk_ino)) {
		int fd = open(u->lkpath, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

		if (!tbu_fd_is(fd, u->lk_dev, u->lk_ino)) {
			if (fd >= 0)
				close(fd);
			u->lkdir = -1;
			tbu_stop(u, "the descriptor of the folder of its locks was closed by the program, and that folder cannot be "
				 "opened again");
			return;
		}
		fprintf(stderr, "rdmany: link %s: the descriptor of the folder of this link's locks was closed by the program (a "
			"program must not close descriptors it did not open): opened again\n", u->l.spec);
		u->lkdir = fd;          /* (the old number is the program's now: not closed) */
	}
	if (u->lock_fd >= 0 && !u->lane_lost && !tbu_fd_is(u->lock_fd, u->lock_dev, u->lock_ino)) {
		fprintf(stderr, "rdmany: link %s: the descriptor of the lock of this lane of %s was closed by the program (a program "
			"must not close descriptors it did not open): the lane was not locked since; taken again by its name\n",
			u->l.spec, u->devname);
		u->lock_fd = -1;        /* (the old number is the program's now: not closed) */
		if (tbu_lane_lock(u, u->lkdir, u->slot)) {
			tbu_stop(u, "its lane's lock went with a descriptor the program closed, and cannot be taken again (another "
				 "program may hold the lane by now)");
			return;
		}
	} else if (u->lock_fd >= 0 && !u->lane_lost) {
		int dirfd = tbu_lk_dirfd(u->lkdir), named;

		(void)futimens(u->lock_fd, NULL);       /* (a file of another user's that this one may not write: left as it is) */
		named = tbu_still_named(dirfd, u->lock_name, u->lock_fd);
		if (dirfd >= 0)
			close(dirfd);
		if (!named) {
			int old = u->lock_fd;
			dev_t odev = u->lock_dev;
			ino_t oino = u->lock_ino;

			fprintf(stderr, "rdmany: link %s: the lock file of this lane of %s was removed while this link holds the lane (a "
				"cleaner of temporary files, or by hand): taken again by its name\n", u->l.spec, u->devname);
			u->lock_fd = -1;
			if (tbu_lane_lock(u, u->lkdir, u->slot)) {
				u->lock_fd = old;
				u->lane_lost = 1;
				fprintf(stderr, "rdmany: link %s: this lane of %s could not be locked again by its name: another program may "
					"hold it beside this link, which goes on\n", u->l.spec, u->devname);
			} else {
				tbu_close_own(old, odev, oino);
			}
		}
	}
	if (u->held && tbu_hold_touch(u->l.spec, u->lkdir, u->devname))
		tbu_stop(u, "this process's holder file went with a descriptor the program closed, and cannot be had again");
}

/* Where this end's record and the far end's are, by files: names in the meeting's folder (and the same as paths,
 * for whoever looks at them from outside the link). */
static void tbu_rec_names(struct tbu *u, const char *slot)
{
	snprintf(u->mine_name, sizeof(u->mine_name), "ucmeet-%016llx-%s-%u", (unsigned long long)u->keyhash, slot, u->l.port);
	snprintf(u->peer_name, sizeof(u->peer_name), "ucmeet-%016llx-%s-%u", (unsigned long long)u->keyhash, slot, u->l.peer_port);
	snprintf(u->mine_path, sizeof(u->mine_path), "%s/%s", u->dir, u->mine_name);
	snprintf(u->peer_path, sizeof(u->peer_path), "%s/%s", u->dir, u->peer_name);
}

/* The link of one end of a cable, over device `devname` of `dev`: `key` names the cable (the same text at both
 * ends), `tag` the lane (NULL: the cable's first), `dir` where the two ends meet (a folder, or "udp:..."), `simdir`
 * the folder of a simulated device (its lanes' locks are there; NULL: a device of the host). */
static int tbu_open_on(const struct rdmany_link_ops *ops, const struct ucdev_ops *dev, const char *devname, const char *spec, uint32_t port,
		       uint32_t peer_port, uint32_t cable_id, const char *key, const char *tag, const char *dir, const char *simdir,
		       struct rdmany_link_end **out)
{
	struct tbu *u = calloc(1, sizeof(*u));
	char slot[24];
	const char *v;
	size_t txlen = (size_t)TBU_BUFS * RDMANY_LINK_BURST_MAX + (size_t)TBU_CTL * RDMANY_LINK_FRAME;
	int rc, lockdir = -1;

	if (!u)
		return -ENOMEM;
	u->lock_fd = -1;
	u->sock = -1;
	u->icmp = -1;
	u->dirfd = -1;
	u->lkdir = -1;
	u->owner = getpid();
	u->epoch = 1;
	u->dev = dev;
	u->l.ops = ops;
	snprintf(u->l.spec, sizeof(u->l.spec), "%s", spec);
	snprintf(u->devname, sizeof(u->devname), "%s", devname);
	u->l.port = port;
	u->l.peer_port = peer_port;
	u->l.cable_id = cable_id;
	u->l.rx_window = TBU_WINDOW;
	u->l.speed = 4;
	u->l.caps = RDMANY_LINK_CAP_R2;         /* a frame that fails ends the link there, and what is sent again arrives as sent */
	u->l.lanes_dflt = 1;
	/* the tag, as a name of files: letters and digits only */
	snprintf(slot, sizeof(slot), "%s", tag && *tag ? tag : "0");
	for (char *c = slot; *c; c++)
		if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z')))
			*c = '_';
	memset(u->slot, 0, sizeof(u->slot));
	snprintf(u->slot, sizeof(u->slot), "%s", slot);
	u->keyhash = tbu_fnv(key);
	/* the folder of the records, when the meeting is by files */
	if (strncmp(dir, "udp:", 4)) {
		snprintf(u->dir, sizeof(u->dir), "%s", dir);
		if ((u->dirfd = tbu_dir_open(spec, u->dir)) < 0) {
			rc = u->dirfd;
			u->dirfd = -1;
			goto fail;
		}
	}

	/* one holder per lane, before the device is touched at all: a second opener of a held lane never calls it */
	if (simdir && (lockdir = !strcmp(simdir, u->dir) && u->dirfd >= 0 ? u->dirfd : tbu_dir_open(spec, simdir)) < 0) {
		rc = lockdir;
		lockdir = -1;
		goto fail;
	}
	rc = tbu_lane_lock(u, simdir ? lockdir : -1, slot);
	if (!rc && lockdir >= 0 && (u->lkdir = fcntl(lockdir, F_DUPFD_CLOEXEC, 0)) < 0)
		rc = -errno;
	if (!rc && u->lkdir >= 0) {
		struct stat st;

		/* what this descriptor is, and where its folder is found again (tbu_touch) */
		if (!fstat(u->lkdir, &st)) {
			u->lk_dev = st.st_dev;
			u->lk_ino = st.st_ino;
		}
		snprintf(u->lkpath, sizeof(u->lkpath), "%s", simdir);
	}
	if (lockdir >= 0 && lockdir != u->dirfd)
		close(lockdir);
	if (rc)
		goto fail;
	/* the device's gate, for everything from here to the first queue pair; and this process among its holders */
	if ((rc = tbu_gate(u, 1, 0)))
		goto fail;
	if ((rc = tbu_hold_get(spec, u->lkdir, devname)))
		goto fail;
	u->held = 1;
	u->touch_ns = tbu_touch_ns();
	u->touch_at = tbu_now() + u->touch_ns;
	if ((rc = dev->open(devname, &u->d))) {
		u->d = NULL;
		goto fail;
	}
	if ((rc = dev->info(u->d, &u->info)))
		goto fail;
	/* Frames straight from caller memory, where the device lets a queue pair use a region registered after it was
	 * connected (Apple's does not: the link then offers none, and every store is copied into its own areas, which
	 * were registered before); and whether the device holds a sender back, which the back end counts on for a raw
	 * store larger than this end's window, or else sends such a store in pieces. */
	if (!(u->info.caps & UCDEV_CAP_REG_FIRST))
		u->l.caps |= RDMANY_LINK_CAP_RAW | (u->info.caps & UCDEV_CAP_HWFC ? RDMANY_LINK_CAP_HWFC : RDMANY_LINK_CAP_RAW_PIECES);
	if (!u->info.active) {
		fprintf(stderr, "rdmany: link %s: the port of %s is down: no host that speaks this device's RDMA is at the other end of "
			"its cable\n", spec, devname);
		rc = -ENOLINK;
		goto fail;
	}
	if ((u->info.caps & UCDEV_CAP_GRH) && !u->info.addrs) {
		fprintf(stderr, "rdmany: link %s: %s has no address for a peer to route to: the IP interface it is tied to is down or "
			"has no address, and this device connects a queue pair only by resolving its peer's address through that "
			"interface (on macOS: give the Thunderbolt port a network service of its own, outside any bridge)\n", spec,
			devname);
		rc = -ENETDOWN;
		goto fail;
	}
	if (u->info.max_rx_frames && u->info.max_rx_frames < TBU_RX_SLOTS - TBU_WINDOW) {
		fprintf(stderr, "rdmany: link %s: %s holds %u receive frames, the link posts %u\n", spec, devname, u->info.max_rx_frames,
			TBU_RX_SLOTS - TBU_WINDOW);
		rc = -ENOBUFS;
		goto fail;
	}
	u->rx = tbu_pages((size_t)TBU_RX_SLOTS * RDMANY_LINK_FRAME);
	u->tx = tbu_pages(txlen);
	if (!u->rx || !u->tx) {
		rc = -ENOMEM;
		goto fail;
	}
	if ((rc = dev->reg(u->d, u->rx, (size_t)TBU_RX_SLOTS * RDMANY_LINK_FRAME, &u->rxkey, &u->rxmr))) {
		u->rxmr = NULL;
		goto fail;
	}
	if ((rc = dev->reg(u->d, u->tx, txlen, &u->txkey, &u->txmr))) {
		u->txmr = NULL;
		goto fail;
	}
	if (!strncmp(dir, "udp:", 4)) {
		if ((rc = tbu_udp_open(u, dir + 4)))
			goto fail;
	} else {
		tbu_rec_names(u, slot);
	}
	u->session = tbu_random();
	tbu_key_load(u);
	u->silence_ns = (v = getenv("RDMANY_UC_SILENCE_MS")) && *v ? strtoull(v, NULL, 0) * 1000000ull : TBU_SILENCE_NS;
	u->pend_ns = (v = getenv("RDMANY_UC_PEND_MS")) && *v ? strtoull(v, NULL, 0) * 1000000ull : 0;
	u->peer_addr = (v = getenv("RDMANY_UC_PEER_ADDR")) && !strcmp(v, "own") ? TBU_ADDR_OWN : v && !strcmp(v, "peer") ? TBU_ADDR_PEER
											       : TBU_ADDR_AUTO;
	if ((rc = tbu_qp_new(u))) {
		u->session = 0;
		goto fail;
	}
	tbu_gate_end(u);
	*out = &u->l;
	return 0;
fail:
	u->session = 0;         /* nothing was published: nothing to withdraw */
	tbu_close(&u->l);
	return rc;
}

static uint8_t *tbu_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct tbu *u = (struct tbu *)l;
	uint32_t b = u->buf_head % TBU_BUFS;

	if (u->staged || u->broken || u->stopped)
		return NULL;
	if (!u->armed) {
		tbu_tick(u);
		if (!u->armed)
			return NULL;
	}
	if (u->tx_done < u->buf_end[b]) {
		tbu_poll(u);
		if (u->broken || u->tx_done < u->buf_end[b])
			return NULL;
	}
	u->staged = 1;
	*cap = RDMANY_LINK_BURST_MAX;
	return u->tx + (size_t)b * RDMANY_LINK_BURST_MAX;
}

/* One frame handed to the device. 0, -EAGAIN (the device's queue is full: only met when its own count disagrees
 * with this link's), -EIO. */
static int tbu_send(struct tbu *u, const uint8_t *va, uint32_t len)
{
	int rc = u->dev->post_send(u->q, u->tx_posted, va, len, u->txkey);

	if (rc == -EAGAIN)
		return rc;
	if (rc)
		return tbu_break(u, "a send was refused by the device", rc);
	u->tx_posted++;
	u->tx_since = 1;
	return 0;
}

static int tbu_tx_put_do(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	uint32_t b = u->buf_head % TBU_BUFS;

	if (burst != u->tx + (size_t)b * RDMANY_LINK_BURST_MAX || !u->staged || len > RDMANY_LINK_BURST_MAX)
		return -EIO;
	if (u->broken)
		return -EIO;
	if (!len) {
		u->staged = 0;
		return 0;
	}
	if (!u->armed)
		return -EAGAIN;                 /* the peer's queue pair changed under the burst: the space stays valid */
	if (u->dev->post_sendv) {
		/* the burst's frames in one call: all of them or none */
		uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
		int rc;

		while ((rc = u->dev->post_sendv(u->q, u->tx_posted, burst, frames, (uint32_t)(len - (size_t)(frames - 1) * RDMANY_LINK_FRAME), u->txkey)) == -EAGAIN) {
			/* the device's queue has room for every buffer and slot of this link: a completion not yet polled */
			if (tbu_poll(u))
				return -EIO;
		}
		if (rc)
			return tbu_break(u, "a burst was refused by the device", rc);
		u->tx_posted += frames;
		u->tx_since = 1;
		len = 0;
	}
	for (size_t off = 0; off < len; off += RDMANY_LINK_FRAME) {
		uint32_t n = len - off > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : (uint32_t)(len - off);
		int rc;

		while ((rc = tbu_send(u, burst + off, n)) == -EAGAIN) {
			/* part of a burst cannot be given back: wait for the device's queue (it has room for every
			 * buffer and slot of this link, so this is a completion not yet polled) */
			if (tbu_poll(u))
				return -EIO;
		}
		if (rc)
			return rc;
	}
	u->buf_end[b] = u->tx_posted;
	u->buf_head++;
	u->staged = 0;
	return 0;
}

static int tbu_tx_ctl_do(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	uint32_t c = u->ctl_head % TBU_CTL;
	uint8_t *slot = u->tx + (size_t)TBU_BUFS * RDMANY_LINK_BURST_MAX + (size_t)c * RDMANY_LINK_FRAME;
	int rc;

	if (!len || len > RDMANY_LINK_FRAME)
		return -EIO;
	if (u->broken)
		return -EIO;
	if (!u->armed) {
		tbu_tick(u);
		if (u->broken)
			return -EIO;
		if (!u->armed)
			return -EAGAIN;
	}
	if (u->tx_done < u->ctl_end[c]) {
		if (tbu_poll(u))
			return -EIO;
		if (u->tx_done < u->ctl_end[c])
			return -EAGAIN;
	}
	memcpy(slot, data, len);
	if ((rc = tbu_send(u, slot, (uint32_t)len)))
		return rc;
	u->ctl_end[c] = u->tx_posted;
	u->ctl_head++;
	return 0;
}

static int tbu_rx_next_do(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct tbu *u = (struct tbu *)l;
	uint32_t slot;

	if (u->broken)
		return -EIO;
	tbu_tick(u);
	if (u->rx_rd == u->rx_done) {
		if (tbu_poll(u))
			return -EIO;
		if (u->rx_rd == u->rx_done) {
			/* Nothing came: the time to post one of the receives that are due (a post costs 0.3 to 0.4 us
			 * on Apple's device, one by one or several at once), when it is on no answer's way:
			 *  - this end sent something of its own since the last frame it took: it waits (the answer
			 *    of a ping-pong is gone: nothing can come back sooner than a post lasts);
			 *  - the last frame taken was a full one, so more of its burst are on the wire, and this is
			 *    the second poll in a row to find nothing: a post between two frames of a message costs
			 *    the wire nothing. Left for the end, the posts of a 64 KiB message go together right
			 *    before it completes (measured on Apple's device: 3.8 us more one way);
			 *  - TBU_RX_IDLE polls in a row found nothing.
			 * Never at the first poll that finds nothing after a short frame: the caller drains the link
			 * there, before it answers (measured: the median of a ping-pong at 8 B 0.3 us longer). */
			u->rx_idle++;
			if (!u->broken && u->q && !u->qp_stale && u->rx_posted < u->rx_rd + (TBU_RX_SLOTS - TBU_WINDOW) &&
			    (u->tx_since || u->rx_idle >= (u->rx_more ? TBU_RX_IDLE_MORE : TBU_RX_IDLE))) {
				int rc = u->dev->post_recv(u->q, u->rx_posted, u->rx + (size_t)(u->rx_posted % TBU_RX_SLOTS) * RDMANY_LINK_FRAME, RDMANY_LINK_FRAME,
							   u->rxkey);

				if (!rc)
					u->rx_posted++;
				else if (rc != -EAGAIN)
					return tbu_break(u, "a receive could not be posted", rc);
			}
			return u->broken ? -EIO : 0;
		}
	}
	slot = (uint32_t)(u->rx_rd % TBU_RX_SLOTS);
	*data = u->rx + (size_t)slot * RDMANY_LINK_FRAME;
	*len = u->rx_len[slot];
	u->rx_rd++;
	u->rx_idle = 0;
	u->tx_since = 0;
	u->rx_more = *len == RDMANY_LINK_FRAME || u->rx_full;   /* a full frame, or the short one that ends its burst */
	u->rx_full = *len == RDMANY_LINK_FRAME;
	if (u->q && !u->qp_stale && tbu_repost(u, 0))
		return -EIO;
	return 1;
}

static int tbu_peer_gone(struct rdmany_link_end *l)
{
	struct tbu *u = (struct tbu *)l;

	/* an end on this host whose process is gone; of an end elsewhere nothing is known here */
	return u->conn_pid && !tbu_pid_alive(u->conn_pid);
}

static int tbu_tx_state(struct rdmany_link_end *l, uint64_t *left, uint32_t *pending)
{
	struct tbu *u = (struct tbu *)l;

	if (u->broken)
		return -1;
	tbu_poll(u);
	*left = u->tx_done;
	*pending = (uint32_t)(u->tx_posted - u->tx_done);
	return 0;
}

/* ---- zero copy: sends from caller memory ---- */

static int tbu_reg_find(struct tbu *u, const uint8_t *va, size_t len)
{
	for (int i = 0; i < TBU_REGS; i++)
		if (u->reg[i].uses && va >= u->reg[i].va && len <= u->reg[i].len && (size_t)(va - u->reg[i].va) <= u->reg[i].len - len)
			return i;
	return -1;
}

static int tbu_mem_reg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	int i, rc;

	if (rx || !(u->l.caps & RDMANY_LINK_CAP_RAW))
		return -ENOTSUP;        /* receives land in the link's own slots; a device that takes no region on the way */
	if (((uintptr_t)va | len) & (RDMANY_LINK_PAGE - 1) || !len)
		return -EINVAL;
	if ((i = tbu_reg_find(u, va, len)) >= 0) {
		u->reg[i].uses++;
		return 0;
	}
	/* what the device takes as one region; and never across a multiple of 4 GiB of addresses (tbu_pages) */
	if ((u->info.max_mr_size && len > u->info.max_mr_size) || ((uintptr_t)va >> 32) != (((uintptr_t)va + len - 1) >> 32))
		return -E2BIG;
	for (i = 0; i < TBU_REGS && (u->reg[i].uses || u->reg[i].mr); i++)
		;
	if (i == TBU_REGS)
		return -ENOSPC;
	if ((rc = u->dev->reg(u->d, va, len, &u->reg[i].key, &u->reg[i].mr))) {
		u->reg[i].mr = NULL;
		return rc;
	}
	u->reg[i].va = va;
	u->reg[i].len = len;
	u->reg[i].uses = 1;
	u->reg[i].last = 0;
	return 0;
}

/* Registrations whose last use was dropped and whose frames have all left: given back to the device. */
static void tbu_reg_sweep(struct tbu *u)
{
	for (int i = 0; i < TBU_REGS; i++)
		if (!u->reg[i].uses && u->reg[i].mr && u->tx_done >= u->reg[i].last) {
			u->dev->dereg(u->d, u->reg[i].mr);
			u->reg[i].mr = NULL;
		}
}

static int tbu_mem_unreg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	int i = rx ? -1 : tbu_reg_find(u, va, len);

	if (i < 0)
		return -ENOENT;
	if (--u->reg[i].uses)
		return 0;
	tbu_poll(u);
	if (u->tx_done < u->reg[i].last)
		return -EBUSY;          /* frames still point into it: kept until they left, or the link closes */
	tbu_reg_sweep(u);
	return 0;
}

static ssize_t tbu_tx_raw_do(struct rdmany_link_end *l, const uint8_t *src, size_t len, uint64_t *mark)
{
	struct tbu *u = (struct tbu *)l;
	int i = tbu_reg_find(u, src, len);
	size_t taken = 0;

	if (u->broken)
		return -EIO;
	if (i < 0)
		return -ENOENT;
	if (!u->armed)
		return 0;
	tbu_reg_sweep(u);
	while (taken < len) {
		uint32_t out = (uint32_t)(u->tx_posted - u->tx_done), frames, room;
		size_t left = len - taken, bytes;
		int rc;

		if (out >= TBU_RAW) {
			if (tbu_poll(u))
				return -EIO;
			if ((out = (uint32_t)(u->tx_posted - u->tx_done)) >= TBU_RAW)
				break;
		}
		room = TBU_RAW - out;
		frames = (uint32_t)((left + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
		if (frames > room)
			frames = room;
		if (frames > UCDEV_BATCH)
			frames = UCDEV_BATCH;
		bytes = (size_t)frames * RDMANY_LINK_FRAME < left ? (size_t)frames * RDMANY_LINK_FRAME : left;
		if (u->dev->post_sendv) {
			rc = u->dev->post_sendv(u->q, u->tx_posted, src + taken, frames, (uint32_t)(bytes - (size_t)(frames - 1) * RDMANY_LINK_FRAME), u->reg[i].key);
			if (rc == -EAGAIN)
				break;
			if (rc)
				return tbu_break(u, "frames from caller memory were refused by the device", rc);
			u->tx_posted += frames;
			u->tx_since = 1;
		} else {
			uint32_t f;

			for (f = 0; f < frames; f++) {
				uint32_t n = f + 1 == frames ? (uint32_t)(bytes - (size_t)f * RDMANY_LINK_FRAME) : RDMANY_LINK_FRAME;

				rc = u->dev->post_send(u->q, u->tx_posted, src + taken + (size_t)f * RDMANY_LINK_FRAME, n, u->reg[i].key);
				if (rc == -EAGAIN)
					break;
				if (rc)
					return tbu_break(u, "a frame from caller memory was refused by the device", rc);
				u->tx_posted++;
				u->tx_since = 1;
			}
			if (f < frames) {
				/* whole frames only: what was taken ends on a frame */
				bytes = (size_t)f * RDMANY_LINK_FRAME;
				taken += bytes;
				break;
			}
		}
		taken += bytes;
	}
	if (taken) {
		u->reg[i].last = u->tx_posted;
		*mark = u->tx_posted;
	}
	return (ssize_t)taken;
}

static int tbu_tx_done(struct rdmany_link_end *l, uint64_t mark)
{
	struct tbu *u = (struct tbu *)l;

	if (u->stopped)
		return -EIO;
	if (!u->broken && u->tx_done < mark)
		tbu_poll(u);
	if (u->broken) {
		/* a loss is told once, here like in the other calls (the wrappers below), and the pair is made anew:
		 * the next answer for this mark is 1, since nothing of the old pair is held any more */
		tbu_restart(u);
		return -EIO;
	}
	return u->tx_done >= mark;
}

/* ---- an end that runs the cable over another link, and says so ---- */

/*
 * A cable's two ends must run the same link, and neither can see the other's choice. An end that runs the cable over
 * its rings (our kernel extension) therefore speaks on this link's meeting too: it publishes a record that says
 * "the rings", and looks for the far end's. A far end on this link reads that record and ends with a line naming
 * both choices (tbu_meet); this end, when it reads a record of this link, says the same line. No device is opened,
 * no queue pair made: a file, or a datagram socket on the cable's interface.
 *   key, port, peer_port   the cable and its ends, as the link over the device's RDMA would be given them
 *   how                    the meeting's medium, as RDMANY_UC_MEET (NULL: that variable, else the default folder)
 *   tag                    the lane (NULL: the cable's first)
 *   name                   the cable's name for the line
 * rdmany_link_uc_other_poll is called now and then (every 100 ms is enough): 1 once the far end said it runs the link over
 * the device's RDMA (the line is said once), 0 otherwise.
 */
struct tbu_other {
	struct tbu u;
	int heard_uc;
	pthread_t thread;       /* rdmany_link_uc_other_watch: it polls by itself */
	int watching;
	atomic_int stop;
};

static void *tbu_other_thread(void *arg)
{
	struct tbu_other *o = arg;

	while (!atomic_load(&o->stop)) {
		rdmany_link_uc_other_poll(o);
		usleep(100000);
	}
	return NULL;
}

/* From now on the end polls by itself, ten times a second, until it is closed: for a caller with nothing that runs
 * regularly. 0, or a negative errno (no thread). After it rdmany_link_uc_other_poll is the thread's alone. */
int rdmany_link_uc_other_watch(struct tbu_other *o)
{
	int rc = pthread_create(&o->thread, NULL, tbu_other_thread, o);

	if (rc)
		return -rc;
	o->watching = 1;
	return 0;
}

void rdmany_link_uc_other_close(struct tbu_other *o)
{
	if (!o)
		return;
	if (o->watching) {
		atomic_store(&o->stop, 1);
		/* the thread is the opening process's: a forked child has none to wait for */
		if (o->u.owner == getpid())
			pthread_join(o->thread, NULL);
	}
	if (o->u.session)
		tbu_withdraw(&o->u);
	if (o->u.sock >= 0)
		close(o->u.sock);
	if (o->u.icmp >= 0)
		close(o->u.icmp);
	if (o->u.dirfd >= 0)
		close(o->u.dirfd);
	free(o->u.mkey);
	free(o);
}

int rdmany_link_uc_other_open(const char *key, uint32_t port, uint32_t peer_port, const char *how, const char *tag, const char *name,
		      struct tbu_other **out)
{
	const char *v = getenv("RDMANY_UC_MEET");
	struct tbu_other *o = calloc(1, sizeof(*o));
	struct tbu *u;
	char slot[24];
	int rc = 0;

	if (!o)
		return -ENOMEM;
	u = &o->u;
	u->sock = -1;
	u->icmp = -1;
	u->lock_fd = -1;
	u->lkdir = -1;
	u->dirfd = -1;
	u->owner = getpid();
	u->epoch = 1;
	u->rings = 1;
	u->l.port = port;
	u->l.peer_port = peer_port;
	snprintf(u->l.spec, sizeof(u->l.spec), "%s", name ? name : "?");
	snprintf(slot, sizeof(slot), "%s", tag && *tag ? tag : "0");
	for (char *c = slot; *c; c++)
		if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z')))
			*c = '_';
	memset(u->slot, 0, sizeof(u->slot));
	snprintf(u->slot, sizeof(u->slot), "%s", slot);
	u->keyhash = tbu_fnv(key);
	if (!how)
		how = v && *v ? v : NULL;
	if (how && !strncmp(how, "udp:", 4)) {
		rc = tbu_udp_open(u, how + 4);
		/* this end only says which link it runs; it takes no far end's record and looks for no far host */
		if (u->icmp >= 0)
			close(u->icmp);
		u->icmp = -1;
	} else {
		if (how)
			snprintf(u->dir, sizeof(u->dir), "%s", how);
		else
			tbu_dir_default(u->dir, sizeof(u->dir));
		if ((u->dirfd = tbu_dir_open(u->l.spec, u->dir)) < 0) {
			rc = u->dirfd;
			u->dirfd = -1;
		}
		tbu_rec_names(u, slot);
	}
	if (rc) {
		rdmany_link_uc_other_close(o);
		return rc;
	}
	u->session = tbu_random();
	tbu_key_load(u);
	u->gen = 1;
	tbu_publish(u);
	*out = o;
	return 0;
}

int rdmany_link_uc_other_poll(struct tbu_other *o)
{
	struct tbu *u = &o->u;
	struct tbu_rec r;
	uint64_t now = tbu_now();
	int dead, have = tbu_peer(u, &r, &dead);

	/* by datagrams the record is said again: in answer to the far end's, and every 20 ms while it is silent (it may
	 * come later) */
	if (u->sock >= 0 && ((u->heard && now - u->sent_at >= TBU_ANSWER_NS) || now - u->sent_at >= TBU_BEACON_NS)) {
		u->heard = 0;
		tbu_dgram_send(u, 0);
	} else if (u->sock < 0 && u->republish) {
		tbu_publish(u);
	}
	if (have && r.version == TBU_VERSION && r.link == TBU_LINK_UC && !o->heard_uc) {
		o->heard_uc = 1;
		fprintf(stderr, "rdmany: cable %s: this end runs the cable over its rings (our kernel extension), the far end says it runs "
			"it over the device's own RDMA (Apple's): the two ends must be set alike (on macOS: RDMANY_MAC_LINK), or they "
			"never meet\n", u->l.spec);
	}
	return o->heard_uc;
}

/* ---- a loss is told once ---- */

/* The calls that answer -EIO (these four and tbu_tx_done): a loss (tbu_break) is told once, by whichever of them is
 * called first, in the call where it happened or after it, and the pair is then made anew (tbu_restart): the call
 * after that is a call on a link that is meeting its far end again. One loss, one -EIO. */
static int tbu_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	int rc = u->stopped ? -EIO : tbu_tx_put_do(l, burst, len);

	if (rc == -EIO && u->broken && !u->stopped)
		tbu_restart(u);
	return rc;
}

static int tbu_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct tbu *u = (struct tbu *)l;
	int rc = u->stopped ? -EIO : tbu_tx_ctl_do(l, data, len);

	if (rc == -EIO && u->broken && !u->stopped)
		tbu_restart(u);
	return rc;
}

static int tbu_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct tbu *u = (struct tbu *)l;
	int rc = u->stopped ? -EIO : tbu_rx_next_do(l, data, len);

	if (rc == -EIO && u->broken && !u->stopped)
		tbu_restart(u);
	return rc;
}

static ssize_t tbu_tx_raw(struct rdmany_link_end *l, const uint8_t *src, size_t len, uint64_t *mark)
{
	struct tbu *u = (struct tbu *)l;
	ssize_t rc = u->stopped ? -EIO : tbu_tx_raw_do(l, src, len, mark);

	if (rc == -EIO && u->broken && !u->stopped)
		tbu_restart(u);
	return rc;
}

/* ---- the simulated device ---- */

static int tbu_sim_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	uint32_t ports[32];
	int n = ucdev_sim_ports(ports, max < 32 ? max : 32);

	for (int i = 0; i < n; i++)
		snprintf(specs[i], RDMANY_SPEC_MAX, "%u", ports[i]);
	return n;
}

static int tbu_sim_open(const char *spec, struct rdmany_link_end **out)
{
	uint32_t port = (uint32_t)strtoul(spec, NULL, 0), peer = 0, cable = 0;
	const char *tag = strchr(spec, '@'), *v;
	const struct ucdev_ops *sim;
	char dir[200], dev[UCDEV_NAME_MAX], key[64], name[RDMANY_SPEC_MAX];

	if (ucdev_sim_cable(port, &peer, &cable, dir, sizeof(dir))) {
		fprintf(stderr, "rdmany: link over the simulated device: port %u has no cable in RDMANY_SIM_GROUP\n", port);
		return -ENODEV;
	}
	tag = tag && tag[1] ? tag + 1 : NULL;
	snprintf(dev, sizeof(dev), "ucsim%u", port);
	snprintf(key, sizeof(key), "sim:%010u|%010u", port < peer ? port : peer, port < peer ? peer : port);
	snprintf(name, sizeof(name), "%u%s%s", port, tag ? "@" : "", tag ? tag : "");
	sim = (v = getenv("RDMANY_UCSIM_BATCH")) && *v && !atoi(v) ? &ucdev_sim_single : &ucdev_sim;
	/* the records in the simulation's directory, unless the tests ask for the meeting by datagrams */
	if ((v = getenv("RDMANY_UC_MEET")) && !strncmp(v, "udp:", 4))
		return tbu_open_on(&rdmany_link_uc_sim, sim, dev, name, port, peer, cable, key, tag, v, dir, out);
	return tbu_open_on(&rdmany_link_uc_sim, sim, dev, name, port, peer, cable, key, tag, dir, dir, out);
}

const struct rdmany_link_ops rdmany_link_uc_sim = {
	.name = "ucsim",
	.enumerate = tbu_sim_enumerate,
	.open = tbu_sim_open,
	.close = tbu_close,
	.tx_get = tbu_tx_get,
	.tx_put = tbu_tx_put,
	.tx_ctl = tbu_tx_ctl,
	.rx_next = tbu_rx_next,
	.peer_gone = tbu_peer_gone,
	.peer_departed = tbu_peer_departed,
	.tx_state = tbu_tx_state,
	.mem_reg = tbu_mem_reg,
	.mem_unreg = tbu_mem_unreg,
	.tx_raw = tbu_tx_raw,
	.tx_done = tbu_tx_done,
};

/* ---- a verbs device ---- */

static int tbu_verbs_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	const char *v = getenv("RDMANY_UC");
	int n = 0;

	while (v && *v && n < max) {
		size_t k = strcspn(v, ",");

		if (k && k < RDMANY_SPEC_MAX) {
			memcpy(specs[n], v, k);
			specs[n][k] = 0;
			n++;
		}
		v += k;
		if (*v == ',')
			v++;
	}
	return n;
}

static int tbu_verbs_open(const char *spec, struct rdmany_link_end **out)
{
	char copy[RDMANY_SPEC_MAX], dir[200], key[64];
	const char *v = getenv("RDMANY_UC_MEET");
	char *tag, *f[5] = { NULL, NULL, NULL, NULL, NULL }, *save = NULL;
	unsigned end, cable_id;
	int n = 0;

	snprintf(copy, sizeof(copy), "%s", spec);
	tag = strchr(copy, '@');
	if (tag)
		*tag++ = 0;
	for (char *t = strtok_r(copy, ":", &save); t && n < 5; t = strtok_r(NULL, ":", &save))
		f[n++] = t;
	end = n >= 2 ? (unsigned)strtoul(f[1], NULL, 0) : 0;
	if (n < 2 || (end != 1 && end != 2)) {
		fprintf(stderr, "rdmany: link over a verbs device: '%s' is not <device>:<end 1|2>[:<fabric>[:<key>[:<how>]]][@<tag>]\n", spec);
		return -EINVAL;
	}
	cable_id = n >= 3 ? (unsigned)strtoul(f[2], NULL, 0) & 0xFF : 0;
	snprintf(key, sizeof(key), "%s", n >= 4 ? f[3] : n >= 3 ? f[2] : "0");
	if (v && *v)
		snprintf(dir, sizeof(dir), "%s", v);            /* the process's word goes before the name's */
	else if (n >= 5 && f[4][0] == 'u' && !strncmp(f[0], "rdma_", 5))
		snprintf(dir, sizeof(dir), "udp:%s", f[0] + 5);
	else
		tbu_dir_default(dir, sizeof(dir));
	return tbu_open_on(&rdmany_link_uc, &ucdev_verbs, f[0], spec, end, 3 - end, cable_id, key, tag, dir, NULL, out);
}

/* The host's verbs devices, for whoever lists them before any link is opened (a provider's scan): the listing opens
 * and closes each device, so it runs under the same gate as a link's open, after the same look at the holders. The
 * count, or 0 with the gate's line when the devices are not to be called now. */
int rdmany_link_uc_dev_list(struct ucdev_info *out, int max)
{
	int n = 0;

	if (tbu_gate_take("(listing the host's devices)", -1, 1, 0))
		return 0;
	if (!tbu_holders_settle("(listing the host's devices)", -1, NULL, 1, 0))
		n = ucdev_verbs.list(out, max);
	tbu_gate_drop();
	return n;
}

const struct rdmany_link_ops rdmany_link_uc = {
	.name = "uc",
	.enumerate = tbu_verbs_enumerate,
	.open = tbu_verbs_open,
	.close = tbu_close,
	.tx_get = tbu_tx_get,
	.tx_put = tbu_tx_put,
	.tx_ctl = tbu_tx_ctl,
	.rx_next = tbu_rx_next,
	.peer_gone = tbu_peer_gone,
	.peer_departed = tbu_peer_departed,
	.tx_state = tbu_tx_state,
	.mem_reg = tbu_mem_reg,
	.mem_unreg = tbu_mem_unreg,
	.tx_raw = tbu_tx_raw,
	.tx_done = tbu_tx_done,
};
