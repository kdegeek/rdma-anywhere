// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * tb_link_linux.c - Linux frame link (rdmany/link.h) over a Thunderbolt or
 * USB4 cable to another host, through an RDMA device of the rdmany_tb kernel
 * module (rdmany/sys/linux/uapi/rdmany-abi.h): its commands, as the
 * provider's glue for rdma-core passes them (phy/thunderbolt/linux/user/tb_link_linux_dev.h),
 * or an emulation of the module for the tests.
 *
 * The same thing as the ring mode of tb_link_macos.c on macOS: one transmit and
 * one receive ring of the host interface per cable, 16-byte descriptors in the
 * public host-interface layout, one 4 KiB frame per descriptor, the receive
 * ring kept full of descriptors and polled. The descriptor and index handling
 * below is the Mac driver's, which is proven on hardware; what differs is how
 * a descriptor and a doorbell reach the controller.
 *
 * Three ways, RDMANY_TB_DOORBELL (the Linux link's design notes):
 *   post   (default) the descriptors are mapped read-only; the kernel writes
 *          them from buffer slot numbers and writes the ring's index (one
 *          POST call per burst sent, one per 16 receive descriptors given
 *          back). The process cannot make the controller touch memory
 *          outside this link's buffers. Polling costs no call.
 *   ioctl  the process writes the descriptors, the kernel the index (KICK).
 *   map    the process writes both: no call at all, as on the Mac.
 * `ioctl` and `map` let this process choose the addresses the controller
 * reads and writes. On the Linux bench hosts the host interface is in an
 * IOMMU group of type identity today: a wrong address there is silent
 * corruption of the machine's memory, where the Mac refuses the access and
 * panics. Every address is checked against the link's buffers before it is
 * written (the trust boundary, as on the Mac), and these two modes need the
 * trust level the kernel grants the process (the device's trust_max, or
 * CAP_SYS_RAWIO). A lane of the RDMA device starts in `post` and moves to the
 * mode asked for once it has heard its peer (the emulation grants it at once).
 *
 * Pairing with a Mac. tb_link_macos.c orders the cables, numbers the two ends
 * (port 1 and 2) and names the cable from the two domain UUIDs as macOS
 * prints them. This driver builds the same strings from the 16 raw bytes the
 * kernel holds. Whether Linux and macOS show the same bytes in the same order
 * for one UUID is NOT known until a first plug: RDMANY_TB_UUID_ORDER (be:
 * the bytes in order, what Linux prints; le: the first three fields reversed;
 * dw: each 32-bit word reversed) and RDMANY_TB_UUID_CASE (upper, lower)
 * choose the form, and RDMANY_TB_PORT (1 or 2) with RDMANY_TB_CABLE_ID (0 to
 * 255) override the result. RDMANY_DEBUG=1 prints the strings on both
 * systems: compare them.
 *
 * Both ends must use the same wire hop: RDMANY_TB_HOP (default 10 here; set
 * RDMANY_TB_HOP=10 on the Mac, whose default is the first free hop).
 *
 *   RDMANY_TB_RING=N       ring size (default 256; receive window N - 9)
 *   RDMANY_TB_E2E=0..3     the controller's end-to-end flow control: bit 0
 *                           transmit ring, bit 1 receive ring (default 3)
 *   RDMANY_TB_HOP, RDMANY_TB_PEER_HOP   wire hop out, in (default: the same)
 * A link named "<link>@<hop>" uses that wire hop both ways whatever the two
 * variables say: several ring pairs on one cable, one per name, as
 * link_stripe.c opens them (a host router has a ring pair per hop it is
 * given: two for data on the AMD routers seen, more on Intel's).
 *   RDMANY_TB_RX_DEPTH=N   receive descriptors kept with the controller
 *   RDMANY_TB_RX_LAZY=N    quiet polls before free receive descriptors go back,
 *                           so that the give-back does not sit in front of a
 *                           reply's doorbell (default 64; 0: at the first quiet
 *                           poll). With a keeper policy the keeper's tick does it
 *
 * Without hardware: RDMANY_TB_EMU=1 replaces the kernel module and the two
 * controllers by an emulation in shared memory (two processes on one
 * machine, cabled as RDMANY_SIM / RDMANY_SIM_GROUP say, as for
 * link_sim.c): the same descriptors, index words, POST and KICK calls and
 * read-only mappings, with a thread in each process doing the receiving
 * controller's work. It exists to run this file's logic under the library's
 * tests; it says nothing about the controllers. It tells the backend when the
 * process at the other end is gone (peer_gone), which the kernel's lanes
 * cannot: RDMANY_TB_EMU_PEER_GONE=0 makes it as mute as they are, so that a
 * survivor learns of a lost peer only from the keep-alive's silence.
 * RDMANY_TB_EMU_KEEPS_RX=1 makes an emulated end say in its hello that it keeps
 * its receive ring across its processes (TB_F_KEEPS_RX), so that the word's way to
 * the peer's link can be seen there (RDMANY_DEBUG=1); the emulation keeps no ring.
 * RDMANY_TB_EMU_SEND_FIRST=0 makes an emulated end a position that may not send
 * first (an AMD host router's, by the module's default): the link says so to the
 * backend (RDMANY_LINK_CAP_NO_SEND_FIRST), and the emulated module refuses its frames, as
 * the module's rule R1 does, until the link has heard a frame of the peer. The
 * emulation keeps no lane across processes, so such an end opens on a lane that has
 * heard nothing; between two peers of one process its lane stays heard, as a kept
 * lane does on the module.
 * RDMANY_TB_EMU_VENDOR gives an emulated end a host interface's PCI vendor for the
 * lanes' policy alone (the end of tbx_open): 0x1022, an AMD router (its rings add;
 * two ring pairs by default with RDMANY_TB_EMU_KEEP_ONE=1, which stands for the
 * module's RDMANY_TB_FEAT_KEEP_ONE, one without); 0x8086, an Intel one (its rate is
 * the host interface's); 0x106b, a Mac's end as tb_link_macos.c makes it (two ring
 * pairs opened, rings that do not add); unset, an end whose rings add, as the
 * simulated link. "<port>:<vendor>,..." names it by emulated port, so that the two
 * ends of one scenario differ.
 *
 * Zero copy (tx_raw, rx_place) is not implemented here yet.
 *
 * Keeping the path awake (the engine's design notes, section 17). A host
 * interface dozes after a silence of tens of microseconds and the first
 * message then pays 15 to 50 us. What keeps it awake differs by controller,
 * so it is a policy chosen from the host interface's PCI vendor:
 *   RDMANY_TB_KEEPAWAKE=auto   (default) AMD: a register write every 20 us
 *                               and a frame every 400 us; Intel: a register
 *                               read every 5 us on each host interface;
 *                               others: nothing
 *                       0       nothing
 *                       write=N,read=N,frame=N,none   by hand (microseconds)
 *                       warm=M  with any of the above: M megabytes a second
 *                               kept flowing toward the peer while the owner
 *                               polls and its own traffic is less (a path is
 *                               slower when the last seconds carried little:
 *                               about 124 MB/s holds an AMD path warm, 250 to
 *                               550 an Intel one). Never part of `auto`
 * It runs in the receive poll, so only while the owner polls: a poll that
 * finds nothing looks at the tick counter and, when the period has passed,
 * makes the access. An owner that computes between messages gets the same
 * by polling for the last 30 us before it sends (measured on AMD: 3.7 us
 * for a small message after 3 ms of silence, against 13.4 unprepared and
 * 3.5 kept awake throughout). Waking the interface inside the send itself
 * was tried and gains nothing: the thread that makes the first register
 * write after a silence gets to its doorbell 14 us later either way. The write is the receive ring's index, with the new
 * value if descriptors wait to be given back (the tick is then the
 * give-back, which so never lands right before a reply's doorbell) or with
 * its present value. The read is that register. In `map` mode both are the
 * process's own; in `ioctl` mode the write is a KICK; in `post` mode it is
 * the kernel's, by the TOUCH command (if it is refused, the keeper is off and
 * RDMANY_DEBUG says so). Frames are the backend's business: this driver
 * only states the period (struct rdmany_link_end, keep_frame_us).
 */
#ifdef __linux__
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rdmany/link.h"
#include "rdmany-abi.h"
#ifdef RDMANY_TB_RC
/* rings reached through an RDMA device of the kernel module rdmany_tb, by the provider's glue for
 * rdma-core (phy/thunderbolt/linux/user/tb_link_linux_dev.h) */
#include "tb_link_linux_dev.h"
#endif

extern const struct rdmany_link_ops rdmany_link_tb_linux;

_Static_assert(RDMANY_LINK_FRAME == RDMANY_TB_FRAME, "frame size");
_Static_assert(RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME <= RDMANY_TB_POST_MAX, "a burst fits one POST call");
_Static_assert(sizeof(struct rdmany_tb_desc) == 16, "descriptor");

#define TBX_CTL         16u                     /* transmit slots for single frames */
#define TBX_FIFO        256u
#define TBX_BURST       (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME)
#define TBX_RX_BATCH    16u                     /* receive descriptors given back per doorbell */
#define TBX_RX_IDLE     64u                     /* without a keeper policy: polls in a row that find nothing before free
						 * receive descriptors go back (RDMANY_TB_RX_LAZY; 0: at the first one) */

enum { TBX_POST, TBX_KICK, TBX_MAP };

struct tbx;
struct tbe;

/* What the kernel module gives, or its emulation. */
struct tbx_hw {
	/* p's ring, count and entries are filled; its header is the callee's to fill */
	int (*post)(struct tbx *x, struct rdmany_tb_post *p);           /* 0, -EAGAIN, -EIO */
	int (*kick)(struct tbx *x, uint32_t ring, uint32_t index);      /* 0, -EIO */
	int (*touch)(struct tbx *x, int read);                          /* post mode: one register access by the kernel */
	int (*peer_gone)(struct tbx *x);
	void (*poll)(struct tbx *x);    /* emulation only: let the "controller" work now */
	void (*close)(struct tbx *x);
};

struct tbx {
	struct rdmany_link_end l;
	const struct tbx_hw *hw;
	int verbose, mode;
	unsigned e2e;
	uint32_t ring;                                  /* descriptors per ring; one stays empty */
	uint32_t rx_depth;                              /* receive descriptors kept with the controller */
	uint32_t tx_total, rx_total;                    /* 4 KiB slots of the two buffers */
	uint32_t data_slots;                            /* transmit slots of the burst area */
	uint32_t chunk_bytes, tx_chunks, rx_chunks;
	uint64_t tx_dma[RDMANY_TB_MAX_CHUNKS], rx_dma[RDMANY_TB_MAX_CHUNKS];
	uint8_t *txb, *rxb;                             /* the buffers, contiguous for this process */
	const volatile struct rdmany_tb_desc *txd, *rxd;        /* the rings' descriptors, for polling */
	volatile struct rdmany_tb_desc *txd_w, *rxd_w;  /* the same, writable (ioctl and map modes), or NULL */
	volatile uint32_t *tx_idx, *rx_idx;             /* map mode: the rings' index words */
	const volatile struct rdmany_tb_status *st;

	/* transmit slots, as in tb_link_macos.c: the first TBX_CTL carry single frames, the rest is a circular burst area */
	uint64_t sub, done;                             /* frames submitted, frames completed */
	uint64_t ctl_due[TBX_CTL];
	uint64_t head, tail;
	struct { uint64_t end, due; } fifo[TBX_FIFO];
	unsigned fifo_h, fifo_n;
	uint8_t *cur;

	/* rings */
	uint32_t tx_head, tx_tail;
	uint32_t rx_head;                               /* next descriptor to give back */
	uint32_t rx_bell;                               /* descriptors before this one are with the controller */
	uint32_t rx_tail;                               /* next descriptor a frame arrives in */
	uint32_t rx_lazy, rx_idle;                      /* quiet polls to wait before a give-back; quiet polls so far */
	int dead;
	int end_said;                                   /* why the kernel ended the lane was said (tbx_end_say) */
	int emu_r1;                                     /* the emulation's rule R1: nothing sent before a frame is heard
							 * (RDMANY_TB_EMU_SEND_FIRST=0) */

	/* keeping the path awake */
	unsigned vendor;                                /* PCI vendor of the host interface, 0: not known */
	uint32_t nhi_id;                                /* a number for this host interface, never 0 or 1 */
	int ka_write, ka_read;                          /* which access the policy asks for */
	uint64_t ka_ticks;                              /* its period in ticks; 0: no policy, give-backs are not deferred */
	uint64_t tick_last;                             /* tick of this link's last keeper tick in the poll */
	const volatile uint32_t *rx_idx_ro;             /* the receive index register mapped for reading (a module that
							 * allows it without the level 2 key), or NULL */
	uint32_t rx_reg_off;
	uint64_t st_ka_write, st_ka_read, st_ka_giveback;

	/* the kernel module */
	size_t page, desc_bytes;
	void *map_st, *map_txd, *map_rxd, *map_txr, *map_rxr;

	struct tbe *emu;

	/* an RDMA device of rdmany_tb (RDMANY_TB_RC): the lane, and the trust level this link is to reach once
	 * the lane has heard its peer (every lane starts with the kernel writing its descriptors) */
	struct rdmany_link_tb_linux_dev *rc;
	uint32_t lane;
	int want_mode, heard, upgrade_failed, paths_on;
	uint64_t key_txd, key_rxd, key_txr, key_rxr;
	uint32_t tx_reg_off;
	void *map_txd_w, *map_rxd_w, *map_txr_w, *map_rxr_w;
};

static uint64_t env_u64(const char *name, uint64_t dflt)
{
	const char *v = getenv(name);
	return v && *v ? strtoull(v, NULL, 0) : dflt;
}

static inline uint64_t tbx_ticks(void)
{
#if defined(__x86_64__) || defined(__i386__)
	return __builtin_ia32_rdtsc();
#elif defined(__aarch64__)
	uint64_t v;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
	return v;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static inline int tbx_dead(const struct tbx *x)
{
	return __builtin_expect(x->dead, 0) || __builtin_expect(!__atomic_load_n(&x->st->link_alive, __ATOMIC_RELAXED), 0);
}

/* Why the kernel ended the lane, from its status page (rdmany-abi.h, RDMANY_TB_END_*): said once, where the link is
 * first found dead by the kernel's word rather than by this driver (x->dead), so that the backend's line that gives the
 * link up has its cause beside it. The kernel clears link_alive before it writes the reason: one not there yet is
 * waited for, up to about a millisecond. RDMANY_TB_END_RESET comes from a module that resets its host interface itself
 * (its policy auto_reset) and waits for the processes that hold the device to close it; older modules never give it. */
static void tbx_end_say(struct tbx *x)
{
	uint32_t why = 0;
	const char *what;

	if (x->end_said || x->dead || !x->st || __atomic_load_n(&x->st->link_alive, __ATOMIC_RELAXED))
		return;
	x->end_said = 1;
	for (int i = 0; i < 100 && !(why = __atomic_load_n(&x->st->reason, __ATOMIC_RELAXED)); i++) {
		struct timespec nap = { 0, 10000 };

		nanosleep(&nap, NULL);
	}
	switch (why) {
	case RDMANY_TB_END_RELEASE:
		what = "released (asked for, or its owner went)";
		break;
	case RDMANY_TB_END_PEER:
		what = "the other host went away";
		break;
	case RDMANY_TB_END_HOST:
		what = "its host interface is going away, or the system sleeps";
		break;
	case RDMANY_TB_END_FORCED:
		what = "torn down by root over pending frames";
		break;
	case RDMANY_TB_END_RESET:
		what = "its host interface is being reset by the module (auto_reset), which waits for this process to close "
		       "the device";
		break;
	case 0:
		what = "no reason given";
		break;
	default:
		what = "a reason this library does not know";
		break;
	}
	fprintf(stderr, "rdmany: tb %s: the kernel ended the lane (reason %u): %s\n", x->l.spec, why, what);
}

/* The window this end announces: how many frames the peer may have in flight toward it. Without the controller's
 * flow control on both rings it is the only thing that keeps the peer from sending into a receive ring that has no
 * free descriptor, and a frame that finds none is dropped. Two things stand between the descriptors posted and those
 * the controller holds: up to TBX_RX_BATCH - 1 given back but not yet flushed (a frame is acknowledged once it is
 * taken, before its descriptor goes back), and a margin of 8 for the frames that only say this end is here. With the
 * flow control the controller holds the peer back by itself and the window is not consulted: it stays as it was.
 * (The rule was found by the macOS track's work on its own library's window: thanks.) */
static uint32_t tbx_window(const struct tbx *x)
{
	return x->rx_depth - ((x->l.caps & RDMANY_LINK_CAP_HWFC) ? 8 : TBX_RX_BATCH + 8);
}

/* ---- the trust boundary --------------------------------------------------------------- */

/* The device address of a 4 KiB slot of the transmit or the receive buffer; 0: no such slot. */
static inline uint64_t tbx_slot_dma(const struct tbx *x, int rx, uint32_t slot)
{
	uint32_t per = x->chunk_bytes / RDMANY_LINK_FRAME;

	if (slot >= (rx ? x->rx_total : x->tx_total))
		return 0;
	return (rx ? x->rx_dma : x->tx_dma)[slot / per] + (uint64_t)(slot % per) * RDMANY_LINK_FRAME;
}

/* Is the frame at device address a inside this link's transmit (or receive) buffer? Asked again for
 * every address this process writes into a descriptor, whatever computed it. */
static inline int tbx_in_range(const struct tbx *x, int rx, uint64_t a)
{
	const uint64_t *d = rx ? x->rx_dma : x->tx_dma;
	uint32_t n = rx ? x->rx_chunks : x->tx_chunks;

	for (uint32_t c = 0; c < n; c++)
		if (a >= d[c] && a - d[c] <= (uint64_t)x->chunk_bytes - RDMANY_LINK_FRAME)
			return 1;
	return 0;
}

/* ---- transmit ------------------------------------------------------------------------- */

static void tbx_reap(struct tbx *x)
{
	while (x->tx_tail != x->tx_head && (__atomic_load_n(&x->txd[x->tx_tail].word, __ATOMIC_ACQUIRE) & RDMANY_TB_D_DONE)) {
		x->tx_tail = (x->tx_tail + 1) % x->ring;
		x->done++;
	}
	while (x->fifo_n && x->done >= x->fifo[x->fifo_h].due) {
		x->tail = x->fifo[x->fifo_h].end;
		x->fifo_h = (x->fifo_h + 1) % TBX_FIFO;
		x->fifo_n--;
	}
}

/* Hand `frames` frames starting at transmit slot `slot`, `len` bytes in all, to the controller: the last
 * frame carries end-of-frame code 3, the others 2, all start-of-frame code 1 (what the Mac's rings expect). */
static int tbx_submit(struct tbx *x, uint32_t slot, uint32_t frames, size_t len)
{
	if (tbx_dead(x)) {
		tbx_end_say(x);
		return -EIO;
	}
	if (__builtin_expect(x->emu_r1, 0) && !x->heard)
		return -EAGAIN;         /* the emulated module's R1, as rc_post meets the real one: wait to hear */
	if (x->sub - x->done + frames > x->ring - 1) {
		tbx_reap(x);
		if (x->sub - x->done + frames > x->ring - 1)
			return -EAGAIN;
	}
	if (x->mode == TBX_POST) {
		struct rdmany_tb_post p;

		p.ring = RDMANY_TB_RING_TX;
		p.count = frames;
		for (uint32_t f = 0; f < frames; f++) {
			size_t flen = f + 1 == frames ? len - (size_t)f * RDMANY_LINK_FRAME : RDMANY_LINK_FRAME;
			p.e[f].slot = slot + f;
			p.e[f].word = (uint32_t)(flen & RDMANY_TB_D_LEN_MASK) | ((f + 1 == frames ? 3u : 2u) << RDMANY_TB_D_EOF_SHIFT) |
				      (1u << RDMANY_TB_D_SOF_SHIFT);
		}
		int rc = x->hw->post(x, &p);
		if (rc)
			return rc;
		x->tx_head = (x->tx_head + frames) % x->ring;
	} else {
		for (uint32_t f = 0; f < frames; f++) {
			size_t flen = f + 1 == frames ? len - (size_t)f * RDMANY_LINK_FRAME : RDMANY_LINK_FRAME;
			volatile struct rdmany_tb_desc *d = &x->txd_w[x->tx_head];
			uint64_t a = tbx_slot_dma(x, 0, slot + f);

			if (!a || !tbx_in_range(x, 0, a)) {
				x->dead = 1;            /* never let the controller read an address that is not ours */
				return -EIO;
			}
			d->addr = a;
			d->time = 0;
			__atomic_store_n(&d->word, (uint32_t)(flen & RDMANY_TB_D_LEN_MASK) | ((f + 1 == frames ? 3u : 2u) << RDMANY_TB_D_EOF_SHIFT) |
					 (1u << RDMANY_TB_D_SOF_SHIFT) | RDMANY_TB_D_POSTED, __ATOMIC_RELEASE);
			x->tx_head = (x->tx_head + 1) % x->ring;
		}
		rdmany_arch_fence();
		if (tbx_dead(x)) {
			tbx_end_say(x);
			return -EIO;
		}
		if (x->mode == TBX_MAP)
			*x->tx_idx = x->tx_head << 16;          /* one aligned 32-bit store, the producer in the upper half */
		else if (x->hw->kick(x, RDMANY_TB_RING_TX, x->tx_head))
			return -EIO;
	}
	x->sub += frames;
	return 0;
}

static uint8_t *tbx_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct tbx *x = (struct tbx *)l;

	if (x->cur)
		return NULL;
	tbx_reap(x);
	if (x->fifo_n == TBX_FIFO)
		return NULL;
	uint64_t pos = x->head % x->data_slots, run = x->data_slots - pos;
	if (run < RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME) {
		if (x->data_slots - (x->head - x->tail) < run)
			return NULL;
		x->head += run;                 /* the end of the area is skipped; it comes back with the next burst */
		pos = 0;
		run = x->data_slots;
	}
	uint64_t room = x->data_slots - (x->head - x->tail);
	uint64_t n = run < room ? run : room;
	if (n > TBX_BURST)
		n = TBX_BURST;
	if (n < RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME)
		return NULL;
	x->cur = x->txb + (size_t)(TBX_CTL + pos) * RDMANY_LINK_FRAME;
	*cap = (size_t)n * RDMANY_LINK_FRAME;
	return x->cur;
}

static int tbx_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct tbx *x = (struct tbx *)l;

	if (burst != x->cur || !burst)
		return -EIO;
	if (!len) {
		x->cur = NULL;
		return 0;
	}
	uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
	uint32_t slot = (uint32_t)((size_t)(burst - x->txb) / RDMANY_LINK_FRAME);
	int rc = tbx_submit(x, slot, frames, len);
	if (rc)
		return rc;
	x->head += frames;
	unsigned at = (x->fifo_h + x->fifo_n++) % TBX_FIFO;
	x->fifo[at].end = x->head;
	x->fifo[at].due = x->sub;
	x->cur = NULL;
	return 0;
}

static int tbx_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct tbx *x = (struct tbx *)l;

	if (!len || len > RDMANY_LINK_FRAME)
		return -EIO;
	tbx_reap(x);
	for (uint32_t i = 0; i < TBX_CTL; i++) {
		if (x->done < x->ctl_due[i])
			continue;
		memcpy(x->txb + (size_t)i * RDMANY_LINK_FRAME, data, len);
		int rc = tbx_submit(x, i, 1, len);
		if (rc == 0)
			x->ctl_due[i] = x->sub;
		return rc;
	}
	return -EAGAIN;
}

/* ---- receive -------------------------------------------------------------------------- */

/* Give the descriptor at rx_head back: it points at receive slot rx_head. In post mode nothing is
 * written here: the kernel writes it when the batch is flushed. */
static int rx_post(struct tbx *x)
{
	uint32_t pos = x->rx_head;

	if (x->mode != TBX_POST) {
		uint64_t a = tbx_slot_dma(x, 1, pos);

		if (!a || !tbx_in_range(x, 1, a)) {
			x->dead = 1;                    /* never let the controller write to an address that is not ours */
			return -EIO;
		}
		x->rxd_w[pos].addr = a;
		x->rxd_w[pos].time = 0;
		__atomic_store_n(&x->rxd_w[pos].word, RDMANY_TB_D_POSTED, __ATOMIC_RELEASE);
	}
	x->rx_head = (pos + 1) % x->ring;
	return 0;
}

/* Tell the controller about the descriptors given back since the last time. */
static void rx_flush(struct tbx *x)
{
	if (tbx_dead(x) || x->rx_bell == x->rx_head)
		return;
	if (x->mode == TBX_POST) {
		while (x->rx_bell != x->rx_head) {
			struct rdmany_tb_post p;
			uint32_t pos = x->rx_bell, n = 0;

			for (; pos != x->rx_head && n < RDMANY_TB_POST_MAX; pos = (pos + 1) % x->ring, n++) {
				p.e[n].slot = pos;
				p.e[n].word = 0;
			}
			p.ring = RDMANY_TB_RING_RX;
			p.count = n;
			int rc = x->hw->post(x, &p);
			if (rc == -EAGAIN)
				return;
			if (rc) {
				x->dead = 1;
				return;
			}
			x->rx_bell = pos;
		}
		return;
	}
	rdmany_arch_fence();
	if (x->mode == TBX_MAP) {
		*x->rx_idx = x->rx_head;                        /* the consumer in the lower half, one 32-bit store */
	} else if (x->hw->kick(x, RDMANY_TB_RING_RX, x->rx_head)) {
		x->dead = 1;
		return;
	}
	x->rx_bell = x->rx_head;
}

/* One access of the policy's kind, which is all it takes to keep the host interface awake or to wake it. The
 * write is the receive index with its present value. 0, or -1: this link cannot make it (trust level 0 on a
 * module without the touch call). */
static int tbx_access(struct tbx *x)
{
	if (x->ka_write) {
		if (x->mode == TBX_MAP)
			*x->rx_idx = x->rx_bell;
		else if (x->mode == TBX_KICK ? x->hw->kick(x, RDMANY_TB_RING_RX, x->rx_bell) : x->hw->touch(x, 0))
			return -1;
		x->st_ka_write++;
	}
	if (x->ka_read) {
		if (x->mode == TBX_MAP)
			(void)*x->rx_idx;
		else if (x->rx_idx_ro)
			(void)*x->rx_idx_ro;
		else if (x->hw->touch(x, 1))
			return -1;
		x->st_ka_read++;
	}
	return 0;
}

/* A poll found nothing. Without a keeper policy: give back what waits, at once. With one: nothing until the
 * period has passed since the last tick; then the give-back if one waits, and the access that keeps the host
 * interface awake if this link is the keeper. */
static void tbx_idle(struct tbx *x)
{
	if (!x->ka_ticks) {
		/* not at the first quiet poll: that is where a thread is about to send its answer, and a doorbell
		 * behind another register write waits for it (0.4 us on an AMD interface; a call in post mode).
		 * After rx_lazy quiet polls the thread is waiting, not answering. (The performance study's
		 * change, branch tb-linux-perf 602fc97. At most TBX_RX_BATCH - 1 descriptors are ever held.) */
		if (x->rx_bell != x->rx_head && ++x->rx_idle >= x->rx_lazy) {
			x->rx_idle = 0;
			rx_flush(x);
		}
		return;
	}
	uint64_t now = tbx_ticks();
	if (now - x->tick_last < x->ka_ticks)
		return;
	x->tick_last = now;
	int wrote = 0;
	if (x->rx_bell != x->rx_head) {
		rx_flush(x);
		wrote = 1;
		x->st_ka_giveback++;
	}
	if (!x->l.keeper || tbx_dead(x))
		return;
	if (wrote && x->ka_write && !x->ka_read)
		return;                                 /* the give-back was the write */
	if (tbx_access(x))
		x->l.keeper = 0;
}

#ifdef RDMANY_TB_RC
static void tbx_rc_upgrade(struct tbx *x);
#endif

static int tbx_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct tbx *x = (struct tbx *)l;

	if (tbx_dead(x)) {
		tbx_end_say(x);
		return -EIO;
	}
	if (x->hw->poll)
		x->hw->poll(x);
#ifdef RDMANY_TB_RC
	if (__builtin_expect(x->heard && x->mode != x->want_mode && !x->upgrade_failed, 0))
		tbx_rc_upgrade(x);
#endif
	/* Nothing can have arrived in a descriptor the controller was not told about; and such a
	 * descriptor may still show the result of its previous use. */
	if (x->rx_tail == x->rx_bell) {
		rx_flush(x);
		return 0;
	}
	uint32_t w = __atomic_load_n(&x->rxd[x->rx_tail].word, __ATOMIC_ACQUIRE);
	if (!(w & RDMANY_TB_D_DONE)) {
		tbx_idle(x);
		return 0;
	}
	if (w & (RDMANY_TB_D_CRC | RDMANY_TB_D_POSTED)) {
		fprintf(stderr, "rdmany: tb %s: receive descriptor %u reports an error (0x%08x: %s)\n", l->spec, x->rx_tail, w,
			w & RDMANY_TB_D_CRC ? "CRC" : "buffer overrun");
		return -EIO;
	}
	x->rx_idle = 0;
	x->heard = 1;
	*data = x->rxb + (size_t)x->rx_tail * RDMANY_LINK_FRAME;
	*len = (w & RDMANY_TB_D_LEN_MASK) ? (w & RDMANY_TB_D_LEN_MASK) : RDMANY_LINK_FRAME;
	x->rx_tail = (x->rx_tail + 1) % x->ring;
	/* the free descriptor goes back; the frame just handed out stays untouched until the ring has gone round */
	if (rx_post(x))
		return -EIO;
	if ((x->rx_head + x->ring - x->rx_bell) % x->ring >= TBX_RX_BATCH)
		rx_flush(x);
	return 1;
}

static int tbx_peer_gone(struct rdmany_link_end *l)
{
	struct tbx *x = (struct tbx *)l;
	return x->hw->peer_gone ? x->hw->peer_gone(x) : 0;
}

/* The frames the controller has sent so far and those it still holds: completed transmit descriptors, read where
 * the process sees them (mapped, read-only at trust level 0). No call to the kernel. */
static int tbx_tx_state(struct rdmany_link_end *l, uint64_t *left, uint32_t *pending)
{
	struct tbx *x = (struct tbx *)l;

	if (tbx_dead(x)) {
		tbx_end_say(x);
		return -1;
	}
	tbx_reap(x);
	*left = x->done;
	*pending = (uint32_t)(x->sub - x->done);
	return 0;
}

/* The rings are started: give the receive ring its descriptors (before the paths are enabled). */
static int tbx_prime(struct tbx *x)
{
	uint64_t depth = env_u64("RDMANY_TB_RX_DEPTH", x->ring - 1);

	x->rx_depth = depth >= 48 && depth < x->ring - 1 ? (uint32_t)depth : x->ring - 1;
	if (x->rx_depth < 48 || x->rx_total < x->ring || x->tx_total < TBX_CTL + 2 * TBX_BURST) {
		fprintf(stderr, "rdmany: tb %s: ring %u, %u receive and %u transmit slots: too small\n", x->l.spec, x->ring,
			x->rx_total, x->tx_total);
		return -EINVAL;
	}
	x->data_slots = x->tx_total - TBX_CTL;
	for (uint32_t i = 0; i < x->rx_depth; i++)
		if (rx_post(x))
			return -EIO;
	rx_flush(x);
	if (x->rx_bell != x->rx_head) {
		fprintf(stderr, "rdmany: tb %s: the receive descriptors could not be given to the controller\n", x->l.spec);
		return -EIO;
	}
	x->rx_lazy = (uint32_t)env_u64("RDMANY_TB_RX_LAZY", TBX_RX_IDLE);
	/* with the controller's flow control on both rings the link holds a sender back by itself */
	x->l.caps = (x->e2e & 3) == 3 ? RDMANY_LINK_CAP_HWFC : 0;
	x->l.rx_window = tbx_window(x);
	x->l.speed = 4;
	return 0;
}

static int tbx_mode_env(void)
{
	const char *v = getenv("RDMANY_TB_DOORBELL");

	if (!v || !*v || !strcmp(v, "post"))
		return TBX_POST;
	if (!strcmp(v, "ioctl"))
		return TBX_KICK;
	if (!strcmp(v, "map"))
		return TBX_MAP;
	fprintf(stderr, "rdmany: RDMANY_TB_DOORBELL=%s is not post, ioctl or map: post\n", v);
	return TBX_POST;
}

static const char *const tbx_mode_name[] = { "post", "ioctl", "map" };

/* A UUID as macOS prints its "Domain UUID" property is assumed to be the usual text form in upper case. Which
 * of the 16 bytes come first is the open point (header comment): three orders, one environment variable.
 * (Unused in a build without the RDMA device's path.) */
__attribute__((unused)) static void tbx_uuid_str(const uint8_t b[16], char *out, size_t n)
{
	const char *order = getenv("RDMANY_TB_UUID_ORDER"), *cs = getenv("RDMANY_TB_UUID_CASE");
	uint8_t u[16];

	memcpy(u, b, 16);
	if (order && !strcmp(order, "le")) {
		u[0] = b[3]; u[1] = b[2]; u[2] = b[1]; u[3] = b[0];
		u[4] = b[5]; u[5] = b[4];
		u[6] = b[7]; u[7] = b[6];
	} else if (order && !strcmp(order, "dw")) {
		for (int i = 0; i < 16; i++)
			u[i] = b[(i & ~3) + 3 - (i & 3)];
	}
	snprintf(out, n, cs && !strcmp(cs, "lower") ?
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x" :
		 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

#ifdef RDMANY_TB_RC
/* ======================================================================================= */
/* An RDMA device of rdmany_tb: commands and mapping keys on the device's descriptor       */
/* ======================================================================================= */

static int rc_post(struct tbx *x, struct rdmany_tb_post *p)
{
	int rc;

	if (p->ring == RDMANY_TB_RING_TX && !x->paths_on) {
		/* Nothing leaves, and no path is asked of the router, before the context has made a queue
		 * pair: until then the application has only made objects that speak to nobody. */
		struct rdmany_tb_lane_cmd lc = { .hdr = { RDMANY_TB_CMD_PATHS, x->lane } };

		if (!atomic_load_explicit(&x->rc->armed, memory_order_acquire))
			return -EAGAIN;
		if ((rc = x->rc->cmd(x->rc->ctx, &lc, sizeof(lc), NULL, 0))) {
			fprintf(stderr, "rdmany: tb %s: enabling the paths: %s\n", x->l.spec, strerror(-rc));
			return -EIO;
		}
		x->paths_on = 1;
	}
	p->hdr.cmd = RDMANY_TB_CMD_POST;
	p->hdr.lane = x->lane;
	rc = x->rc->cmd(x->rc->ctx, p, offsetof(struct rdmany_tb_post, e) + p->count * sizeof(p->e[0]), NULL, 0);
	/* "not connected": the lane has heard nothing and this end may not send first. Not now: wait to hear. */
	return !rc ? 0 : rc == -EAGAIN || rc == -ENOTCONN ? -EAGAIN : -EIO;
}

static int rc_kick(struct tbx *x, uint32_t ring, uint32_t index)
{
	struct rdmany_tb_kick k = { .hdr = { RDMANY_TB_CMD_KICK, x->lane }, .ring = ring, .index = index };

	return x->rc->cmd(x->rc->ctx, &k, sizeof(k), NULL, 0) ? -EIO : 0;
}

static int rc_touch(struct tbx *x, int read)
{
	struct rdmany_tb_touch t = { .hdr = { RDMANY_TB_CMD_TOUCH, x->lane },
				     .what = read ? RDMANY_TB_TOUCH_READ : RDMANY_TB_TOUCH_WRITE };

	return x->rc->cmd(x->rc->ctx, &t, sizeof(t), NULL, 0) ? -EIO : 0;
}

static void rc_unmap(void **p, size_t len)
{
	if (*p)
		munmap(*p, len);
	*p = NULL;
}

/* A mapping holds the device's descriptor open: everything is unmapped here, then the lane is released
 * (the kernel then tears it down, keeps it or parks it: its rules, not this driver's). */
static void rc_close(struct tbx *x)
{
	struct rdmany_tb_lane_cmd c = { .hdr = { RDMANY_TB_CMD_RELEASE, x->lane } };

	rc_unmap(&x->map_txr, x->page);
	rc_unmap(&x->map_rxr, x->page);
	rc_unmap(&x->map_txr_w, x->page);
	rc_unmap(&x->map_rxr_w, x->page);
	rc_unmap(&x->map_txd, x->desc_bytes);
	rc_unmap(&x->map_rxd, x->desc_bytes);
	rc_unmap(&x->map_txd_w, x->desc_bytes);
	rc_unmap(&x->map_rxd_w, x->desc_bytes);
	if (x->txb)
		munmap(x->txb, (size_t)x->tx_chunks * x->chunk_bytes);
	if (x->rxb)
		munmap(x->rxb, (size_t)x->rx_chunks * x->chunk_bytes);
	rc_unmap(&x->map_st, x->page);
	if (x->lane)
		x->rc->cmd(x->rc->ctx, &c, sizeof(c), NULL, 0);
}

static const struct tbx_hw tbx_rc = { .post = rc_post, .kick = rc_kick, .touch = rc_touch, .close = rc_close };

static uint8_t *rc_map_buf(struct tbx *x, const uint64_t *keys, uint32_t chunks)
{
	size_t total = (size_t)chunks * x->chunk_bytes;
	uint8_t *va = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

	if (va == MAP_FAILED)
		return NULL;
	for (uint32_t c = 0; c < chunks; c++) {
		void *at = mmap(va + (size_t)c * x->chunk_bytes, x->chunk_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
				x->rc->fd, (off_t)keys[c]);
		if (at == MAP_FAILED) {
			munmap(va, total);
			return NULL;
		}
	}
	return va;
}

/* The lane has heard its peer: the kernel now lets this process write the descriptors (and then the index
 * registers) itself, if the link was asked to. Until here the kernel wrote every descriptor; what it holds
 * of the rings' indexes is what this driver holds. On any refusal the link stays as it is. */
static void tbx_rc_upgrade(struct tbx *x)
{
	struct rdmany_tb_unlock u = { .hdr = { RDMANY_TB_CMD_UNLOCK, x->lane }, .key = RDMANY_TB_UNLOCK_DESC };
	struct rdmany_tb_lane_info *info;
	int rc;

	rx_flush(x);
	if (x->rx_bell != x->rx_head || tbx_dead(x))
		return;                         /* a give-back is still to be written by the kernel: next time */
	info = calloc(1, sizeof(*info));
	if (!info)
		return;
	rc = x->rc->cmd(x->rc->ctx, &u, sizeof(u), info, sizeof(*info));
	if (rc) {
		fprintf(stderr, "rdmany: tb %s: the kernel did not hand the descriptors over (%s): the link stays at trust "
			"level 0\n", x->l.spec, strerror(-rc));
		x->upgrade_failed = 1;
		goto out;
	}
	if (info->tx_head != x->tx_head || info->rx_head != x->rx_head) {
		fprintf(stderr, "rdmany: tb %s: the kernel's ring indexes (%u, %u) are not this driver's (%u, %u)\n", x->l.spec,
			info->tx_head, info->rx_head, x->tx_head, x->rx_head);
		x->dead = 1;
		goto out;
	}
	memcpy(x->tx_dma, info->tx_dma, sizeof(x->tx_dma));
	memcpy(x->rx_dma, info->rx_dma, sizeof(x->rx_dma));
	x->map_txd_w = mmap(NULL, x->desc_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, x->rc->fd, (off_t)x->key_txd);
	x->map_rxd_w = mmap(NULL, x->desc_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, x->rc->fd, (off_t)x->key_rxd);
	if (x->map_txd_w == MAP_FAILED || x->map_rxd_w == MAP_FAILED) {
		fprintf(stderr, "rdmany: tb %s: mapping the descriptors writable: %s\n", x->l.spec, strerror(errno));
		x->map_txd_w = x->map_txd_w == MAP_FAILED ? NULL : x->map_txd_w;
		x->map_rxd_w = x->map_rxd_w == MAP_FAILED ? NULL : x->map_rxd_w;
		x->dead = 1;                    /* the kernel no longer writes them and this process cannot */
		goto out;
	}
	x->txd_w = x->map_txd_w;
	x->rxd_w = x->map_rxd_w;
	x->mode = TBX_KICK;
	if (x->want_mode == TBX_MAP) {
		u.key = RDMANY_TB_UNLOCK_REGS;
		rc = x->rc->cmd(x->rc->ctx, &u, sizeof(u), info, sizeof(*info));
		if (!rc) {
			x->map_txr_w = mmap(NULL, x->page, PROT_READ | PROT_WRITE, MAP_SHARED, x->rc->fd, (off_t)x->key_txr);
			x->map_rxr_w = mmap(NULL, x->page, PROT_READ | PROT_WRITE, MAP_SHARED, x->rc->fd, (off_t)x->key_rxr);
			if (x->map_txr_w == MAP_FAILED || x->map_rxr_w == MAP_FAILED) {
				x->map_txr_w = x->map_txr_w == MAP_FAILED ? NULL : x->map_txr_w;
				x->map_rxr_w = x->map_rxr_w == MAP_FAILED ? NULL : x->map_rxr_w;
				rc = -errno;
			}
		}
		if (rc) {
			fprintf(stderr, "rdmany: tb %s: the index registers were not handed over (%s): the link stays at "
				"trust level 1\n", x->l.spec, strerror(-rc));
			x->upgrade_failed = 1;
			goto out;
		}
		/* only the index word of our own ring is ever written: the same page holds every other ring's */
		x->tx_idx = (volatile uint32_t *)((uint8_t *)x->map_txr_w + x->tx_reg_off + 8);
		x->rx_idx = (volatile uint32_t *)((uint8_t *)x->map_rxr_w + x->rx_reg_off + 8);
		x->mode = TBX_MAP;
	}
	if (x->verbose)
		fprintf(stderr, "rdmany: tb %s: the lane has heard its peer: doorbell %s from now on\n", x->l.spec,
			tbx_mode_name[x->mode]);
out:
	free(info);
}

/* tb_link_linux_dev.h. This end's port and the cable's name, as the two ends of any driver compute them: the two
 * domain UUIDs as text (tbx_uuid_str), the lower first, make the key "<lower>|<higher>" (the order of the Mac
 * link's cables, tb_link_macos.c tbk_scan); its FNV-1a hash folded to a byte is the cable's name (RDMANY_TB_CABLE_ID
 * overrides it), and the end whose UUID is the lower is port 1 (RDMANY_TB_PORT overrides it). */
void rdmany_link_linux_rc_name(const struct rdmany_link_tb_linux_dev *rc, char *key, size_t n, uint32_t *port, uint32_t *cable_id)
{
	char local[40], remote[40], full[84];
	uint32_t h = 2166136261u;
	int low;

	tbx_uuid_str(rc->local_uuid, local, sizeof(local));
	tbx_uuid_str(rc->remote_uuid, remote, sizeof(remote));
	low = strcmp(local, remote) < 0;
	snprintf(full, sizeof(full), "%s|%s", low ? local : remote, low ? remote : local);
	for (const char *q = full; *q; q++)
		h = (h ^ (uint8_t)*q) * 16777619u;
	if (key && n)
		snprintf(key, n, "%s", full);
	*port = (uint32_t)env_u64("RDMANY_TB_PORT", low ? 1 : 2);
	if (*port != 1 && *port != 2)
		*port = low ? 1 : 2;
	*cable_id = (uint32_t)env_u64("RDMANY_TB_CABLE_ID", (h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFF) & 0xFF;
}

static int tbx_rc_open(struct tbx *x, const char *spec)
{
	struct rdmany_tb_claim cl = { .hdr = { RDMANY_TB_CMD_CLAIM, 0 } };
	struct rdmany_tb_lane_cmd lc;
	struct rdmany_tb_lane_info *info;
	char key[84];
	const char *tag;
	int rc;

	x->hw = &tbx_rc;
	x->page = (size_t)sysconf(_SC_PAGESIZE);
	x->rc = (struct rdmany_link_tb_linux_dev *)(uintptr_t)strtoull(spec + 3, NULL, 16);
	if (!x->rc || !x->rc->cmd)
		return -EINVAL;
	{
		uint32_t n = 2166136261u;

		rdmany_link_linux_rc_name(x->rc, key, sizeof(key), &x->l.port, &x->l.cable_id);
		x->l.peer_port = 3 - x->l.port;
		for (int i = 0; i < 16; i++)
			n = (n ^ x->rc->local_uuid[i]) * 16777619u;
		x->nhi_id = n | 0x100u;         /* one Thunderbolt domain per host interface */
	}
	x->vendor = x->rc->ctrl_vendor;
	/* every lane starts with the kernel writing its descriptors; the mode asked for comes once it has heard */
	x->want_mode = x->mode;
	x->mode = TBX_POST;
	if (x->want_mode != TBX_POST && x->rc->trust_max < (x->want_mode == TBX_MAP ? 2u : 1u)) {
		fprintf(stderr, "rdmany: tb %s: the %s mode needs trust level %d and the kernel grants this process %u on %s "
			"(its trust_max attribute, or CAP_SYS_RAWIO): use RDMANY_TB_DOORBELL=post\n", spec,
			tbx_mode_name[x->want_mode], x->want_mode == TBX_MAP ? 2 : 1, x->rc->trust_max, x->rc->name);
		return -EPERM;
	}
	cl.ring_size = (uint32_t)env_u64("RDMANY_TB_RING", RDMANY_TB_DEFAULT_RING);
	cl.e2e = (uint32_t)env_u64("RDMANY_TB_E2E", 3) & 3;
	cl.hop_out = (uint32_t)env_u64("RDMANY_TB_HOP", RDMANY_TB_DEFAULT_HOP);
	cl.hop_in = (uint32_t)env_u64("RDMANY_TB_PEER_HOP", cl.hop_out);
	tag = strchr(spec, '@');                /* "<link>@<hop>": this ring pair of the cable, both ways */
	if (tag && tag[1])
		cl.hop_out = cl.hop_in = (uint32_t)strtoul(tag + 1, NULL, 0);
	info = calloc(1, sizeof(*info));
	if (!info)
		return -ENOMEM;
	rc = x->rc->cmd(x->rc->ctx, &cl, sizeof(cl), info, sizeof(*info));
	if (rc) {
		fprintf(stderr, "rdmany: tb %s: claim of a lane on %s, wire hops %u out %u in: %s\n", spec, x->rc->name,
			cl.hop_out, cl.hop_in, strerror(-rc));
		free(info);
		return rc == -EBUSY ? -EBUSY : -ENODEV;
	}
	x->lane = info->lane;
	rc = -ENODEV;
	if (info->page_size != x->page)
		goto out;
	x->ring = info->ring_size;
	x->e2e = info->e2e;
	x->chunk_bytes = info->chunk_bytes;
	x->tx_chunks = info->tx_chunks;
	x->rx_chunks = info->rx_chunks;
	x->tx_total = x->tx_chunks * (x->chunk_bytes / RDMANY_LINK_FRAME);
	x->rx_total = x->rx_chunks * (x->chunk_bytes / RDMANY_LINK_FRAME);
	x->desc_bytes = ((size_t)x->ring * sizeof(struct rdmany_tb_desc) + x->page - 1) & ~(x->page - 1);
	x->key_txd = info->keys.tx_desc;
	x->key_rxd = info->keys.rx_desc;
	x->key_txr = info->keys.tx_regs;
	x->key_rxr = info->keys.rx_regs;
	x->tx_reg_off = info->tx_reg_off;
	x->rx_reg_off = info->rx_reg_off;

	rc = -EIO;
	x->map_st = mmap(NULL, x->page, PROT_READ, MAP_SHARED, x->rc->fd, (off_t)info->keys.status);
	x->map_txd = mmap(NULL, x->desc_bytes, PROT_READ, MAP_SHARED, x->rc->fd, (off_t)x->key_txd);
	x->map_rxd = mmap(NULL, x->desc_bytes, PROT_READ, MAP_SHARED, x->rc->fd, (off_t)x->key_rxd);
	x->map_rxr = mmap(NULL, x->page, PROT_READ, MAP_SHARED, x->rc->fd, (off_t)x->key_rxr);
	if (x->map_st == MAP_FAILED || x->map_txd == MAP_FAILED || x->map_rxd == MAP_FAILED || x->map_rxr == MAP_FAILED) {
		fprintf(stderr, "rdmany: tb %s: mapping the status page, the rings and the register page: %s\n", spec,
			strerror(errno));
		x->map_st = x->map_st == MAP_FAILED ? NULL : x->map_st;
		x->map_txd = x->map_txd == MAP_FAILED ? NULL : x->map_txd;
		x->map_rxd = x->map_rxd == MAP_FAILED ? NULL : x->map_rxd;
		x->map_rxr = x->map_rxr == MAP_FAILED ? NULL : x->map_rxr;
		goto out;
	}
	x->st = x->map_st;
	x->txd = x->map_txd;
	x->rxd = x->map_rxd;
	/* a read of the register page keeps an Intel host interface awake and costs no call */
	x->rx_idx_ro = (const volatile uint32_t *)((uint8_t *)x->map_rxr + x->rx_reg_off + 8);
	x->txb = rc_map_buf(x, (const uint64_t *)info->keys.tx_buf, x->tx_chunks);
	x->rxb = rc_map_buf(x, (const uint64_t *)info->keys.rx_buf, x->rx_chunks);
	if (!x->txb || !x->rxb) {
		fprintf(stderr, "rdmany: tb %s: mapping the buffers: %s\n", spec, strerror(errno));
		goto out;
	}
	lc.hdr.cmd = RDMANY_TB_CMD_START;
	lc.hdr.lane = x->lane;
	if ((rc = x->rc->cmd(x->rc->ctx, &lc, sizeof(lc), NULL, 0))) {
		fprintf(stderr, "rdmany: tb %s: starting the rings: %s\n", spec, strerror(-rc));
		rc = -EIO;
		goto out;
	}
	if (!info->adopted) {
		rc = tbx_prime(x);
		if (rc)
			goto out;
	} else {
		/* A lane a previous owner left, rings and paths as they were: every receive descriptor is with the
		 * controller (descriptor i at slot i, by the previous owner or by the kernel's sink). What arrived
		 * for the previous owner and was not yet given back is given back unread. */
		if (info->tx_pending) {
			/* The previous owner's last frames are still with the controller: typically its goodbye
			 * to a peer that had already left (a server whose client closes first). They leave when
			 * the peer's next process opens its end, and a peer that is connecting to this process
			 * does so now: wait for that, for a bounded time (RDMANY_TB_ADOPT_WAIT_MS, 5 s), rather
			 * than give the link up at once. Nothing is deactivated meanwhile: the rings run as the
			 * previous owner left them. */
			uint64_t wait_ms = env_u64("RDMANY_TB_ADOPT_WAIT_MS", 5000), waited = 0;
			uint32_t first = info->tx_pending;
			struct timespec nap = { 0, 2000000 };

			while (info->tx_pending && waited < wait_ms) {
				nanosleep(&nap, NULL);
				waited += 2;
				lc.hdr.cmd = RDMANY_TB_CMD_INFO;
				lc.hdr.lane = x->lane;
				if (x->rc->cmd(x->rc->ctx, &lc, sizeof(lc), info, sizeof(*info)))
					break;
			}
			if (info->tx_pending) {
				fprintf(stderr, "rdmany: tb %s: the lane was left with %u frames that the peer has not "
					"taken, and %u are still there after %llu ms: it cannot be used until they leave "
					"(root can tear it down)\n", spec, first, info->tx_pending,
					(unsigned long long)waited);
				rc = -EBUSY;
				goto out;
			}
		}
		x->tx_head = x->tx_tail = info->tx_head;
		x->rx_head = x->rx_bell = info->rx_head;
		x->rx_tail = info->rx_tail;
		x->rx_depth = x->ring - 1;
		x->data_slots = x->tx_total - TBX_CTL;
		x->rx_lazy = (uint32_t)env_u64("RDMANY_TB_RX_LAZY", TBX_RX_IDLE);
		x->l.caps = (x->e2e & 3) == 3 ? RDMANY_LINK_CAP_HWFC : 0;
		x->l.rx_window = tbx_window(x);
		x->l.speed = 4;
		for (uint32_t n = 0; n < x->ring && x->rx_tail != x->rx_head &&
		     (__atomic_load_n(&x->rxd[x->rx_tail].word, __ATOMIC_ACQUIRE) & RDMANY_TB_D_DONE); n++) {
			x->rx_tail = (x->rx_tail + 1) % x->ring;
			rx_post(x);
		}
		/* The ring as the previous owner left it may hold fewer descriptors than rx_depth says: an owner
		 * that ended with give-backs not yet flushed (an older library, a process killed) left that many
		 * slots unposted, and every later owner would carry the shortfall. The slots from rx_head up to
		 * rx_tail hold frames already taken: post them again, up to ring - 1, as tbx_prime does. */
		uint32_t posted = (x->rx_head + x->ring - x->rx_tail) % x->ring, topped = 0;

		while (posted + topped < x->rx_depth && !rx_post(x))
			topped++;
		if (topped && x->verbose)
			fprintf(stderr, "rdmany: tb %s: the adopted lane's receive ring held %u descriptors: %u posted again\n",
				spec, posted, topped);
		rx_flush(x);
	}
	/* a position that keeps its lanes keeps this one's receive ring for the next process: the hello says so */
	if (x->rc->keep_paths)
		x->l.caps |= RDMANY_LINK_CAP_KEEPS_RX;
	/* a position that may not send first (RDMANY_TB_POS_SEND_FIRST clear, as the glue read it when its context was
	 * made): the backend waits to hear the peer between two of its processes too (link.h) */
	if (!x->rc->send_first)
		x->l.caps |= RDMANY_LINK_CAP_NO_SEND_FIRST;
	/* the paths are not enabled here: at the first frame, once the context has a queue pair (rc_post) */
	if (x->verbose)
		fprintf(stderr, "rdmany: tb %s: %s, lane %u%s: cable %s, this end is port %u, cable name %u; controller vendor "
			"%04x, IOMMU kind %u; ring %u, rings %u/%u, wire hop %u out and %u in, e2e %u; doorbell post, then %s "
			"once the lane has heard its peer; this end %s\n", spec, x->rc->name, x->lane,
			info->adopted ? " (adopted)" : "", key, x->l.port, x->l.cable_id, x->vendor, x->rc->iommu, x->ring,
			info->tx_ring, info->rx_ring, info->hop_out, info->hop_in, x->e2e, tbx_mode_name[x->want_mode],
			x->rc->send_first ? "may send first" : "may not send first (it waits to hear the peer)");
	rc = 0;
out:
	free(info);
	return rc;
}
#endif /* RDMANY_TB_RC */

/* What the peer's hello said of its receive ring (link.h). On an RDMA device whose module takes it
 * (RDMANY_TB_FEAT_HEARD_PEER), HEARD with the word: the module keeps it with the lane and goes by it at
 * the lane's next adoption (rdmany-abi.h). Elsewhere (an older module, the emulation) only said. */
static void tbx_peer_keeps_rx(struct rdmany_link_end *l, int keeps)
{
	struct tbx *x = (struct tbx *)l;
	const char *told = "";

#ifdef RDMANY_TB_RC
	if (x->rc && x->lane && !tbx_dead(x)) {
		struct rdmany_tb_heard h = { .hdr = { RDMANY_TB_CMD_HEARD, x->lane },
					     .peer = keeps ? RDMANY_TB_PEER_KEEPS_RX : 0 };
		struct rdmany_tb_lane_info *info;
		int rc;

		told = ", the module does not take it";
		if (x->rc->features & RDMANY_TB_FEAT_HEARD_PEER) {
			/* the response is the lane's information: without room for it the command fails */
			info = calloc(1, sizeof(*info));
			rc = info ? x->rc->cmd(x->rc->ctx, &h, sizeof(h), info, sizeof(*info)) : -ENOMEM;
			free(info);
			if (rc)
				fprintf(stderr, "rdmany: tb %s: telling the kernel what the peer said of its receive ring: "
					"%s\n", l->spec, strerror(-rc));
			told = rc ? "" : ", told to the kernel";
		}
	}
#endif
	if (x->verbose)
		fprintf(stderr, "rdmany: tb %s: the peer %s%s\n", l->spec,
			keeps ? "keeps its receive ring across its processes" : "makes its receive ring anew for each process",
			told);
}

/* ======================================================================================= */
/* The emulation: the module and two controllers in shared memory (tests only)             */
/* ======================================================================================= */

#define TBE_MAGIC       0x58454254u             /* "TBEX" */
#define TBE_RING        256u
#define TBE_CHUNK       (1u << 20)
#define TBE_TX_CHUNKS   4u
#define TBE_RX_CHUNKS   1u
#define TBE_PAGE        4096u
#define TBE_HOP         2u                      /* the ring number the emulated host interface gives */
#define TBE_REG_OFF     (TBE_HOP * 16u)
/* device addresses that are nothing in this process, with a gap between chunks */
#define TBE_TX_DMA(c)   (0x7A00000000ull + (uint64_t)(c) * 0x40000000ull)
#define TBE_RX_DMA(c)   (0x7B00000000ull + (uint64_t)(c) * 0x40000000ull)

/* One end's file: header page, status page, transmit register page, receive register page, the two
 * descriptor rings (one page each), the transmit buffer, the receive buffer. */
struct tbe_hdr {
	uint32_t magic;
	uint32_t owner_pid;
	uint32_t e2e;
	uint32_t active;                /* the owner's paths are "enabled" */
	uint32_t tx_cons;               /* the controller's index: transmit descriptors taken */
	uint32_t rx_prod;               /* the controller's index: receive descriptors filled */
	uint32_t ktx_head, ktx_tail, krx_head, krx_tail;        /* what the module keeps for POST */
	uint32_t unlock_desc;
	uint32_t pad;
	uint64_t bad_addr;              /* frames whose descriptor address was outside the buffers */
	uint64_t dropped;               /* frames that found no receive descriptor (no flow control) */
};

#define TBE_OFF_ST      (1u * TBE_PAGE)
#define TBE_OFF_TXR     (2u * TBE_PAGE)
#define TBE_OFF_RXR     (3u * TBE_PAGE)
#define TBE_OFF_TXD     (4u * TBE_PAGE)
#define TBE_OFF_RXD     (5u * TBE_PAGE)
#define TBE_OFF_TXB     (6u * TBE_PAGE)
#define TBE_OFF_RXB     (TBE_OFF_TXB + TBE_TX_CHUNKS * TBE_CHUNK)
#define TBE_BYTES       ((size_t)TBE_OFF_RXB + TBE_RX_CHUNKS * TBE_CHUNK)

struct tbe {
	uint8_t *mine, *peer;           /* whole files, writable: the module's and the controllers' view */
	int fd_mine;
	pthread_t wire;
	int wire_on;
	int stop;
	int pumping;                    /* one mover at a time: the controller thread, or a caller of rx_next */
	int mute;                       /* RDMANY_TB_EMU_PEER_GONE=0: no word of the peer's process, as on the kernel's lanes */
};

static inline struct tbe_hdr *tbe_hdr(uint8_t *f) { return (struct tbe_hdr *)f; }
static inline struct rdmany_tb_status *tbe_st(uint8_t *f) { return (struct rdmany_tb_status *)(f + TBE_OFF_ST); }
static inline uint32_t *tbe_txw(uint8_t *f) { return (uint32_t *)(f + TBE_OFF_TXR + TBE_REG_OFF + 8); }
static inline uint32_t *tbe_rxw(uint8_t *f) { return (uint32_t *)(f + TBE_OFF_RXR + TBE_REG_OFF + 8); }
static inline struct rdmany_tb_desc *tbe_txd(uint8_t *f) { return (struct rdmany_tb_desc *)(f + TBE_OFF_TXD); }
static inline struct rdmany_tb_desc *tbe_rxd(uint8_t *f) { return (struct rdmany_tb_desc *)(f + TBE_OFF_RXD); }

/* A device address to the place in a file's buffer, or NULL: what an IOMMU would refuse. */
static uint8_t *tbe_xlate(uint8_t *f, int rx, uint64_t a)
{
	uint32_t n = rx ? TBE_RX_CHUNKS : TBE_TX_CHUNKS;

	for (uint32_t c = 0; c < n; c++) {
		uint64_t base = rx ? TBE_RX_DMA(c) : TBE_TX_DMA(c);
		if (a >= base && a - base <= TBE_CHUNK - RDMANY_LINK_FRAME)
			return f + (rx ? TBE_OFF_RXB : TBE_OFF_TXB) + (size_t)c * TBE_CHUNK + (size_t)(a - base);
	}
	return NULL;
}

/* The receiving controller's work: frames of the peer's transmit ring go to this end's receive ring.
 * Done by this end's controller thread and, so that a frame is there as soon as the receiver looks (as on
 * the simulated link of link_sim.c, whose timing some scenarios count on), by rx_next itself. */
static unsigned tbe_pump(struct tbe *e)
{
	struct tbe_hdr *me = tbe_hdr(e->mine), *pe = tbe_hdr(e->peer);
	unsigned moved = 0;

	if (__atomic_exchange_n(&e->pumping, 1, __ATOMIC_ACQUIRE))
		return 0;
	for (;;) {
		uint32_t prod = (__atomic_load_n(tbe_txw(e->peer), __ATOMIC_ACQUIRE) >> 16) % TBE_RING;
		uint32_t cons = __atomic_load_n(&pe->tx_cons, __ATOMIC_RELAXED) % TBE_RING;
		if (cons == prod)
			break;
		struct rdmany_tb_desc *td = &tbe_txd(e->peer)[cons];
		uint32_t tw = __atomic_load_n(&td->word, __ATOMIC_ACQUIRE);
		uint32_t len = (tw & RDMANY_TB_D_LEN_MASK) ? (tw & RDMANY_TB_D_LEN_MASK) : RDMANY_LINK_FRAME;
		int deliver = __atomic_load_n(&me->active, __ATOMIC_RELAXED) && __atomic_load_n(&pe->active, __ATOMIC_RELAXED);

		if (deliver) {
			uint32_t rprod = __atomic_load_n(&me->rx_prod, __ATOMIC_RELAXED) % TBE_RING;
			uint32_t rcons = (__atomic_load_n(tbe_rxw(e->mine), __ATOMIC_ACQUIRE) & 0xFFFF) % TBE_RING;

			if (rprod == rcons) {
				/* no receive descriptor: held back by end-to-end flow control, or lost */
				if ((__atomic_load_n(&pe->e2e, __ATOMIC_RELAXED) & 1) && (__atomic_load_n(&me->e2e, __ATOMIC_RELAXED) & 2))
					break;
				__atomic_fetch_add(&me->dropped, 1, __ATOMIC_RELAXED);
			} else {
				struct rdmany_tb_desc *rd = &tbe_rxd(e->mine)[rprod];
				uint8_t *src = tbe_xlate(e->peer, 0, td->addr), *dst = tbe_xlate(e->mine, 1, rd->addr);

				if (!src || !dst) {
					/* an IOMMU would refuse this; here the link dies loudly so that a test fails */
					__atomic_fetch_add(src ? &me->bad_addr : &pe->bad_addr, 1, __ATOMIC_RELAXED);
					__atomic_store_n(&tbe_st(src ? e->mine : e->peer)->link_alive, 0, __ATOMIC_RELEASE);
				} else {
					memcpy(dst, src, len);
					__atomic_store_n(&rd->word, (len & RDMANY_TB_D_LEN_MASK) | (tw & 0x000FF000u) | RDMANY_TB_D_DONE, __ATOMIC_RELEASE);
					__atomic_store_n(&me->rx_prod, (rprod + 1) % TBE_RING, __ATOMIC_RELEASE);
				}
			}
		}
		/* taken, delivered or not: frames sent before the other end listens are lost, as on the cable */
		__atomic_store_n(&td->word, tw | RDMANY_TB_D_DONE, __ATOMIC_RELEASE);
		__atomic_store_n(&pe->tx_cons, (cons + 1) % TBE_RING, __ATOMIC_RELEASE);
		moved++;
	}
	__atomic_store_n(&e->pumping, 0, __ATOMIC_RELEASE);
	return moved;
}

static void *tbe_wire(void *arg)
{
	struct tbe *e = arg;
	struct tbe_hdr *pe = tbe_hdr(e->peer);
	unsigned idle = 0;

	prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);      /* naps of the length asked for */
	while (!__atomic_load_n(&e->stop, __ATOMIC_RELAXED)) {
		/* Idle: spin for a moment, then give the processor away at each turn; nap only while no
		 * process holds the other end. A real controller never sleeps. */
		if (tbe_pump(e)) {
			idle = 0;
		} else if (++idle < 20000) {
			rdmany_arch_pause();
		} else if ((idle & 0xFFFF) == 0 && !__atomic_load_n(&pe->owner_pid, __ATOMIC_RELAXED)) {
			usleep(200);
		} else {
			sched_yield();
		}
	}
	return NULL;
}

/* The kernel's POST, with its checks. */
static int emu_post(struct tbx *x, struct rdmany_tb_post *p)
{
	struct tbe_hdr *h = tbe_hdr(x->emu->mine);
	int tx = p->ring == RDMANY_TB_RING_TX;
	struct rdmany_tb_desc *d = tx ? tbe_txd(x->emu->mine) : tbe_rxd(x->emu->mine);
	uint32_t *head = tx ? &h->ktx_head : &h->krx_head, *tail = tx ? &h->ktx_tail : &h->krx_tail;
	uint32_t slots = tx ? x->tx_total : x->rx_total;

	if (h->unlock_desc || !p->count || p->count > RDMANY_TB_POST_MAX)
		return -EIO;
	for (uint32_t i = 0; i < p->count; i++)
		if (p->e[i].slot >= slots)
			return -EIO;
	while (*tail != *head && (__atomic_load_n(&d[*tail].word, __ATOMIC_ACQUIRE) & RDMANY_TB_D_DONE))
		*tail = (*tail + 1) % TBE_RING;
	if ((*head + TBE_RING - *tail) % TBE_RING + p->count > TBE_RING - 1)
		return -EAGAIN;
	for (uint32_t i = 0; i < p->count; i++) {
		uint32_t per = TBE_CHUNK / RDMANY_LINK_FRAME, s = p->e[i].slot;
		d[*head].addr = (tx ? TBE_TX_DMA(s / per) : TBE_RX_DMA(s / per)) + (uint64_t)(s % per) * RDMANY_LINK_FRAME;
		d[*head].time = 0;
		__atomic_store_n(&d[*head].word, (tx ? (p->e[i].word & RDMANY_TB_D_USER_MASK) : 0) | RDMANY_TB_D_POSTED, __ATOMIC_RELEASE);
		*head = (*head + 1) % TBE_RING;
	}
	__atomic_store_n(tx ? tbe_txw(x->emu->mine) : tbe_rxw(x->emu->mine), tx ? *head << 16 : *head, __ATOMIC_RELEASE);
	return 0;
}

static int emu_kick(struct tbx *x, uint32_t ring, uint32_t index)
{
	struct tbe_hdr *h = tbe_hdr(x->emu->mine);

	if (!h->unlock_desc || index >= TBE_RING)
		return -EIO;
	__atomic_store_n(ring == RDMANY_TB_RING_TX ? tbe_txw(x->emu->mine) : tbe_rxw(x->emu->mine),
			 ring == RDMANY_TB_RING_TX ? index << 16 : index, __ATOMIC_RELEASE);
	return 0;
}

/* The emulated controller does not doze: an access is counted and nothing else. */
static int emu_touch(struct tbx *x, int read)
{
	(void)x;
	(void)read;
	return 0;
}

static int emu_pid_gone(uint32_t pid)
{
	char path[64], state = 0;

	if (!pid)
		return 0;                       /* never opened, or closed in order */
	if (kill((pid_t)pid, 0) && errno != EPERM)
		return 1;
	/* a process that exited and was not reaped yet is gone too */
	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	FILE *f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1)
			state = 0;
		fclose(f);
	}
	return state == 'Z' || state == 'X';
}

static int emu_peer_gone(struct tbx *x)
{
	if (x->emu->mute)
		return 0;                       /* the kernel's lanes cannot tell (tbx_rc has no peer_gone) */
	return emu_pid_gone(__atomic_load_n(&tbe_hdr(x->emu->peer)->owner_pid, __ATOMIC_RELAXED));
}

static void emu_close(struct tbx *x)
{
	struct tbe *e = x->emu;

	if (!e)
		return;
	if (e->wire_on) {
		__atomic_store_n(&e->stop, 1, __ATOMIC_RELAXED);
		pthread_join(e->wire, NULL);
	}
	if (e->mine) {
		__atomic_store_n(&tbe_st(e->mine)->link_alive, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&tbe_hdr(e->mine)->active, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&tbe_hdr(e->mine)->owner_pid, 0, __ATOMIC_RELEASE);
	}
	if (x->map_st)
		munmap(x->map_st, TBE_PAGE);
	if (x->map_txd)
		munmap(x->map_txd, TBE_PAGE);
	if (x->map_rxd)
		munmap(x->map_rxd, TBE_PAGE);
	if (x->map_txr)
		munmap(x->map_txr, TBE_PAGE);
	if (x->map_rxr)
		munmap(x->map_rxr, TBE_PAGE);
	if (x->txb)
		munmap(x->txb, (size_t)TBE_TX_CHUNKS * TBE_CHUNK);
	if (x->rxb)
		munmap(x->rxb, (size_t)TBE_RX_CHUNKS * TBE_CHUNK);
	if (e->mine)
		munmap(e->mine, TBE_BYTES);
	if (e->peer)
		munmap(e->peer, TBE_BYTES);
	if (e->fd_mine >= 0)
		close(e->fd_mine);
	free(e);
	x->emu = NULL;
}

static void emu_poll(struct tbx *x)
{
	if (x->emu->wire_on)
		tbe_pump(x->emu);
}

static const struct tbx_hw tbx_emu = {
	.post = emu_post, .kick = emu_kick, .touch = emu_touch, .peer_gone = emu_peer_gone, .poll = emu_poll, .close = emu_close,
};

/* RDMANY_SIM=<directory>:<port>[,<port>...] and RDMANY_SIM_GROUP=a,b[,c,d...], as link_sim.c reads them. */
static const char *sim_env(char *dir, size_t dirlen)
{
	const char *v = getenv("RDMANY_SIM");
	if (!v || !*v)
		return NULL;
	const char *colon = strrchr(v, ':');
	size_t n = colon ? (size_t)(colon - v) : strlen(v);
	if (n >= dirlen)
		n = dirlen - 1;
	memcpy(dir, v, n);
	dir[n] = 0;
	return colon ? colon + 1 : "";
}

static int cable_of(uint32_t port, uint32_t *peer, uint32_t *cable)
{
	const char *g = getenv("RDMANY_SIM_GROUP");
	long v[16];
	int n = 0;
	if (!g || !*g)
		g = "1,2";
	while (*g && n < 16) {
		char *end;
		v[n] = strtol(g, &end, 0);
		if (end == g)
			break;
		n++;
		g = *end == ',' ? end + 1 : end;
	}
	for (int i = 0; i < n; i++) {
		if ((uint32_t)v[i] != port)
			continue;
		int j = i ^ 1;
		if (j >= n)
			return -1;
		*peer = (uint32_t)v[j];
		*cable = (uint32_t)(i / 2);
		return 0;
	}
	return -1;
}

static uint8_t *tbe_file(const char *dir, uint32_t from, uint32_t to, const char *tag, int *fdp)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/tbx-%u-%u%s%s", dir, from, to, tag ? "." : "", tag ? tag : "");
	mkdir(dir, 0700);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0)
		return NULL;
	flock(fd, LOCK_EX);
	if (ftruncate(fd, (off_t)TBE_BYTES)) {
		close(fd);
		return NULL;
	}
	uint8_t *f = mmap(NULL, TBE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	flock(fd, LOCK_UN);
	if (fdp && f != MAP_FAILED)
		*fdp = fd;
	else
		close(fd);
	return f == MAP_FAILED ? NULL : f;
}

static int tbx_emu_open(struct tbx *x, const char *spec)
{
	char dir[200];
	uint32_t port = (uint32_t)strtoul(spec, NULL, 0), peer = 0, cable = 0;
	struct tbe *e = calloc(1, sizeof(*e));

	x->hw = &tbx_emu;
	if (!e)
		return -ENOMEM;
	e->fd_mine = -1;
	e->mute = env_u64("RDMANY_TB_EMU_PEER_GONE", 1) == 0;
	x->emu = e;
	if (!sim_env(dir, sizeof(dir)) || cable_of(port, &peer, &cable)) {
		fprintf(stderr, "rdmany: emulated link: port %u has no cable in RDMANY_SIM_GROUP\n", port);
		return -ENODEV;
	}
	const char *tag = strchr(spec, '@');            /* "<port>@<tag>": one more emulated ring pair on the cable */
	tag = tag && tag[1] ? tag + 1 : NULL;
	e->mine = tbe_file(dir, port, peer, tag, &e->fd_mine);
	e->peer = tbe_file(dir, peer, port, tag, NULL);
	if (!e->mine || !e->peer)
		return -EIO;
	x->l.port = port;
	x->l.peer_port = peer;
	x->l.cable_id = cable;
	x->nhi_id = 0x100u + port;
	x->page = TBE_PAGE;

	/* SETUP. The receive ring is this end's alone (its controller thread is not running yet): it starts
	 * empty. The transmit ring is read by the peer's controller thread, which may be running: its indexes
	 * are never moved back. What a previous process of this end left there is waited out (the peer takes
	 * it without delivering while this end is not active), then the ring goes on from where it is. */
	struct tbe_hdr *h = tbe_hdr(e->mine), *ph = tbe_hdr(e->peer);
	__atomic_store_n(&h->active, 0, __ATOMIC_RELEASE);
	for (unsigned spin = 0; spin < 200000; spin++) {
		uint32_t ppid = __atomic_load_n(&ph->owner_pid, __ATOMIC_RELAXED);
		if (!ppid || ((spin & 0xFF) == 0 && emu_pid_gone(ppid)) ||
		    __atomic_load_n(&h->tx_cons, __ATOMIC_ACQUIRE) % TBE_RING == (__atomic_load_n(tbe_txw(e->mine), __ATOMIC_ACQUIRE) >> 16) % TBE_RING)
			break;
		usleep(10);
	}
	memset(e->mine + TBE_OFF_ST, 0, TBE_PAGE);
	memset(e->mine + TBE_OFF_RXR, 0, TBE_PAGE);
	memset(e->mine + TBE_OFF_RXD, 0, TBE_PAGE);
	h->magic = TBE_MAGIC;
	h->rx_prod = h->krx_head = h->krx_tail = 0;
	x->tx_head = x->tx_tail = h->ktx_head = h->ktx_tail = (__atomic_load_n(tbe_txw(e->mine), __ATOMIC_ACQUIRE) >> 16) % TBE_RING;
	h->unlock_desc = x->mode != TBX_POST;
	h->e2e = (uint32_t)env_u64("RDMANY_TB_E2E", 3) & 3;
	__atomic_store_n(&h->owner_pid, (uint32_t)getpid(), __ATOMIC_RELEASE);
	tbe_st(e->mine)->abi = RDMANY_TB_UVERBS_ABI_VERSION;
	x->ring = TBE_RING;
	x->e2e = h->e2e;
	x->chunk_bytes = TBE_CHUNK;
	x->tx_chunks = TBE_TX_CHUNKS;
	x->rx_chunks = TBE_RX_CHUNKS;
	x->tx_total = TBE_TX_CHUNKS * (TBE_CHUNK / RDMANY_LINK_FRAME);
	x->rx_total = TBE_RX_CHUNKS * (TBE_CHUNK / RDMANY_LINK_FRAME);
	for (uint32_t c = 0; c < TBE_TX_CHUNKS; c++)
		x->tx_dma[c] = TBE_TX_DMA(c);
	for (uint32_t c = 0; c < TBE_RX_CHUNKS; c++)
		x->rx_dma[c] = TBE_RX_DMA(c);

	/* this process's mappings, with the module's protections: descriptors read-only in post mode, register
	 * pages only in map mode */
	int dprot = x->mode == TBX_POST ? PROT_READ : PROT_READ | PROT_WRITE;
	x->desc_bytes = TBE_PAGE;
	x->map_st = mmap(NULL, TBE_PAGE, PROT_READ, MAP_SHARED, e->fd_mine, TBE_OFF_ST);
	x->map_txd = mmap(NULL, TBE_PAGE, dprot, MAP_SHARED, e->fd_mine, TBE_OFF_TXD);
	x->map_rxd = mmap(NULL, TBE_PAGE, dprot, MAP_SHARED, e->fd_mine, TBE_OFF_RXD);
	x->txb = mmap(NULL, (size_t)TBE_TX_CHUNKS * TBE_CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd_mine, TBE_OFF_TXB);
	x->rxb = mmap(NULL, (size_t)TBE_RX_CHUNKS * TBE_CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd_mine, TBE_OFF_RXB);
	if (x->map_st == MAP_FAILED || x->map_txd == MAP_FAILED || x->map_rxd == MAP_FAILED || x->txb == MAP_FAILED ||
	    x->rxb == MAP_FAILED) {
		x->map_st = x->map_st == MAP_FAILED ? NULL : x->map_st;
		x->map_txd = x->map_txd == MAP_FAILED ? NULL : x->map_txd;
		x->map_rxd = x->map_rxd == MAP_FAILED ? NULL : x->map_rxd;
		x->txb = x->txb == MAP_FAILED ? NULL : x->txb;
		x->rxb = x->rxb == MAP_FAILED ? NULL : x->rxb;
		return -EIO;
	}
	x->st = x->map_st;
	x->txd = x->map_txd;
	x->rxd = x->map_rxd;
	if (x->mode != TBX_POST) {
		x->txd_w = x->map_txd;
		x->rxd_w = x->map_rxd;
	}
	if (x->mode == TBX_MAP) {
		x->map_txr = mmap(NULL, TBE_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd_mine, TBE_OFF_TXR);
		x->map_rxr = mmap(NULL, TBE_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd_mine, TBE_OFF_RXR);
		if (x->map_txr == MAP_FAILED || x->map_rxr == MAP_FAILED) {
			x->map_txr = x->map_txr == MAP_FAILED ? NULL : x->map_txr;
			x->map_rxr = x->map_rxr == MAP_FAILED ? NULL : x->map_rxr;
			return -EIO;
		}
		x->tx_idx = (volatile uint32_t *)((uint8_t *)x->map_txr + TBE_REG_OFF + 8);
		x->rx_idx = (volatile uint32_t *)((uint8_t *)x->map_rxr + TBE_REG_OFF + 8);
	}
	/* ACTIVATE, rings */
	__atomic_store_n(&tbe_st(e->mine)->link_alive, 1, __ATOMIC_RELEASE);
	int rc = tbx_prime(x);
	if (rc)
		return rc;
	/* tests: the hello says this end keeps its receive ring (the emulation itself keeps nothing) */
	if (env_u64("RDMANY_TB_EMU_KEEPS_RX", 0))
		x->l.caps |= RDMANY_LINK_CAP_KEEPS_RX;
	/* tests: a position that may not send first, and the module's R1 for it */
	if (env_u64("RDMANY_TB_EMU_SEND_FIRST", 1) == 0) {
		x->l.caps |= RDMANY_LINK_CAP_NO_SEND_FIRST;
		x->emu_r1 = 1;
	}
	/* ACTIVATE, paths: what the peer sent before now is lost (its transmit ring is drained by the
	 * controller thread, which delivers nothing until both ends are active) */
	if (pthread_create(&e->wire, NULL, tbe_wire, e))
		return -EIO;
	e->wire_on = 1;
	struct tbe_hdr *pe = tbe_hdr(e->peer);
	for (unsigned spin = 0; spin < 200000; spin++) {
		uint32_t prod = (__atomic_load_n(tbe_txw(e->peer), __ATOMIC_ACQUIRE) >> 16) % TBE_RING;
		if (__atomic_load_n(&pe->tx_cons, __ATOMIC_ACQUIRE) % TBE_RING == prod)
			break;
		usleep(10);
	}
	__atomic_store_n(&h->active, 1, __ATOMIC_RELEASE);
	if (x->verbose)
		fprintf(stderr, "rdmany: tb %s: emulated link, port %u to %u, cable %u, doorbell %s, e2e %u%s\n", spec, port, peer,
			cable, tbx_mode_name[x->mode], x->e2e, x->emu_r1 ? ", a position that may not send first" : "");
	return 0;
}

/* ======================================================================================= */

/* Whether the module says keep_one acts at this link's position (RDMANY_TB_FEAT_KEEP_ONE, told at the
 * context's creation); the emulation says so with RDMANY_TB_EMU_KEEP_ONE=1. */
static int tbx_keep_one(const struct tbx *x)
{
#ifdef RDMANY_TB_RC
	if (x->rc)
		return (x->rc->features & RDMANY_TB_FEAT_KEEP_ONE) != 0;
#endif
	if (x->emu)
		return env_u64("RDMANY_TB_EMU_KEEP_ONE", 0) != 0;
	return 0;
}

/* The host interface's PCI vendor an emulated end stands for (tests), RDMANY_TB_EMU_VENDOR: "<vendor>" for every
 * end, or "<port>:<vendor>[,<port>:<vendor>...]" by emulated port, so that the two ends of one scenario differ;
 * 0 for an end not named. */
static unsigned tbx_emu_vendor(const struct tbx *x)
{
	const char *v = getenv("RDMANY_TB_EMU_VENDOR");

	if (!v || !*v)
		return 0;
	if (!strchr(v, ':'))
		return (unsigned)strtoul(v, NULL, 0);
	while (*v) {
		char *end;
		unsigned long port = strtoul(v, &end, 0), vendor;

		if (*end == ':') {
			vendor = strtoul(end + 1, &end, 0);
			if (port == x->l.port)
				return (unsigned)vendor;
		}
		v = end + strcspn(end, ",");
		if (*v == ',')
			v++;
	}
	return 0;
}

/* The keeper policy for a host interface of PCI vendor `vendor` (0: not known): RDMANY_TB_KEEPAWAKE. */
static void tbx_keeper(struct tbx *x, unsigned vendor)
{
	const char *v = getenv("RDMANY_TB_KEEPAWAKE");
	unsigned long wr = 0, rd = 0, fr = 0, warm = 0;

	if (v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "none")))
		return;
	if (!v || !*v || !strcmp(v, "auto") || !strcmp(v, "1")) {
		if (vendor == 0x1022) {
			wr = 20;                /* the internal bus sleeps after 25 us without an access */
			fr = 400;               /* and something else after about 500 us without a frame */
		} else if (vendor == 0x8086) {
			rd = 5;                 /* only reads keep it awake, on each host interface; no setting does */
		}
		/* others: not measured (the M1's own penalty is small: nothing) */
	} else {
		for (const char *p = v; *p; ) {
			if (!strncmp(p, "write=", 6))
				wr = strtoul(p + 6, NULL, 0);
			else if (!strncmp(p, "read=", 5))
				rd = strtoul(p + 5, NULL, 0);
			else if (!strncmp(p, "frame=", 6))
				fr = strtoul(p + 6, NULL, 0);
			else if (!strncmp(p, "warm=", 5))
				warm = strtoul(p + 5, NULL, 0);         /* megabytes a second kept flowing toward the peer */
			p += strcspn(p, ",");
			if (*p == ',')
				p++;
		}
	}
	unsigned long period = wr && rd ? (wr < rd ? wr : rd) : wr ? wr : rd;
	if (period) {
		/* ticks per microsecond, measured once over two milliseconds */
		struct timespec a, b, nap = { 0, 2000000 };
		clock_gettime(CLOCK_MONOTONIC, &a);
		uint64_t t0 = tbx_ticks();
		nanosleep(&nap, NULL);
		uint64_t t1 = tbx_ticks();
		clock_gettime(CLOCK_MONOTONIC, &b);
		double us = (double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_nsec - a.tv_nsec) / 1e3;
		x->ka_ticks = us > 0 ? (uint64_t)((double)(t1 - t0) / us * (double)period) : 0;
		if (x->ka_ticks) {
			x->ka_write = wr != 0;
			x->ka_read = rd != 0;
			/* what one keeper keeps awake: with writes, every host interface of the machine (AMD: one
			 * sleeper behind both); with reads, its own host interface (Intel: each needs its own) */
			x->l.keeper = rd ? x->nhi_id : 1;
		}
	}
	x->l.keep_frame_us = (uint32_t)fr;
	x->l.keep_warm_mbps = (uint32_t)warm;
	if (x->verbose)
		fprintf(stderr, "rdmany: tb %s: keeping the path awake (host interface vendor %04x): register %s every %lu us, a frame "
			"every %lu us (0: none), %lu MB/s kept flowing (0: none)\n", x->l.spec, vendor,
			wr && rd ? "write and read" : wr ? "write" : rd ? "read" : "access: none", period, fr, warm);
}

static int tbx_emulated(void)
{
	return env_u64("RDMANY_TB_EMU", 0) != 0;
}

#ifdef RDMANY_TB_RC
/* The cables of this process's node, for the routing driver above: the glue names them (it has its own
 * device list), in the order that numbers them. */
static char g_rc_cables[4][RDMANY_SPEC_MAX];
static int g_rc_ncables;

void rdmany_link_tb_linux_dev_cables(const char *const *specs, int n)
{
	g_rc_ncables = 0;
	for (int i = 0; i < n && i < 4; i++)
		snprintf(g_rc_cables[g_rc_ncables++], RDMANY_SPEC_MAX, "%s", specs[i]);
}
#endif

static int tbx_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	int n = 0;

#ifdef RDMANY_TB_RC
	if (g_rc_ncables) {
		for (; n < g_rc_ncables && n < max; n++)
			memcpy(specs[n], g_rc_cables[n], RDMANY_SPEC_MAX);
		return n;
	}
#endif

	if (tbx_emulated()) {
		char dir[200];
		const char *ports = sim_env(dir, sizeof(dir));
		while (ports && *ports && n < max) {
			char *end;
			long p = strtol(ports, &end, 0);
			if (end == ports)
				break;
			snprintf(specs[n++], RDMANY_SPEC_MAX, "%ld", p);
			ports = *end == ',' ? end + 1 : end;
		}
		return n;
	}
	return 0;
}

static void tbx_close(struct rdmany_link_end *l)
{
	struct tbx *x = (struct tbx *)l;

	/* What was handed to the controller should leave before the rings stop (the backend's last frame
	 * says that this end closes): wait for the transmit ring to empty, for a bounded time. */
	for (unsigned i = 0; x->st && x->txd && i < 2000 && !tbx_dead(x) && x->sub != x->done; i++) {
		tbx_reap(x);
		if (x->sub != x->done)
			usleep(50);
	}
	/* the receive descriptors given back and not yet told to the controller go back now: a kept lane's next
	 * owner finds its ring full (it also tops it up, for a lane an older library left short) */
	if (x->st && x->rxd && !tbx_dead(x))
		rx_flush(x);
	/* frames still with the controller now are what the lane is released with: toward a peer that takes none, the
	 * kernel parks it with them, and on an AMD router its next adoption cannot restart the transmit ring over them */
	if (x->verbose && x->st && x->txd && !tbx_dead(x)) {
		tbx_reap(x);
		if (x->sub != x->done)
			fprintf(stderr, "rdmany: tb %s: released with %llu frames of this end still with the controller\n",
				x->l.spec, (unsigned long long)(x->sub - x->done));
	}
	x->dead = 1;
	if (x->verbose && x->ka_ticks)
		fprintf(stderr, "rdmany: tb %s: keeper: %llu register writes, %llu reads, %llu give-backs at a tick%s\n", x->l.spec,
			(unsigned long long)x->st_ka_write, (unsigned long long)x->st_ka_read, (unsigned long long)x->st_ka_giveback,
			x->l.keeper ? "" : " (not the keeper, or the access was refused)");
	if (x->hw)
		x->hw->close(x);
	free(x);
}

static int tbx_open(const char *spec, struct rdmany_link_end **out)
{
	struct tbx *x = calloc(1, sizeof(*x));
	const char *v;
	int rc;

	if (!x)
		return -ENOMEM;
	x->l.ops = &rdmany_link_tb_linux;
	snprintf(x->l.spec, sizeof(x->l.spec), "%s", spec);
	x->verbose = (v = getenv("RDMANY_DEBUG")) && atoi(v);
	x->mode = tbx_mode_env();
	x->want_mode = x->mode;
	rc = -ENODEV;
#ifdef RDMANY_TB_RC
	if (!strncmp(spec, "rc:", 3))
		rc = tbx_rc_open(x, spec);
	else
#endif
	if (tbx_emulated())
		rc = tbx_emu_open(x, spec);
	else
		fprintf(stderr, "rdmany: tb %s: no such link: this driver reaches a cable through an RDMA device of rdmany_tb, "
			"named by the provider's glue, or through its emulation (RDMANY_TB_EMU=1)\n", spec);
	if (rc) {
		tbx_close(&x->l);
		return rc;
	}
	tbx_keeper(x, x->vendor);
	/* What the lanes of a striped link (link_stripe.c) should be on this host interface, when not told.
	 * AMD: a ring pair's sending rate is its own (1.45 GB/s) and two add up (1 MiB sent at 2.39 GB/s on two
	 * against 1.15 on one): its rings add (RDMANY_LINK_CAP_RINGS_ADD), so the stripe sends on both and a peer whose
	 * rings do not add holds a second lane toward it. Two are the default only where the module says it has
	 * keep_one (RDMANY_TB_FEAT_KEEP_ONE): a second lane kept after its owner toward a peer that tore its own
	 * down blocked the host interface toward that peer, on the first lane too, until a router reset, and
	 * keep_one tears such a lane down at its owner's release (20 two-lane cycles ran clean with it).
	 * Without the module's word, one.
	 * Intel: a second ring pair adds nothing to what this end sends (the router is the limit): this end's
	 * data stays on one lane, and it holds a second only toward a peer whose rings add.
	 * Any other host interface: not measured, taken as one whose rings do not add.
	 * RDMANY_TB_EMU_VENDOR and RDMANY_TB_EMU_KEEP_ONE give the emulation a host interface's vendor
	 * and the module's word, for this choice only (tests); tbx_emu_vendor. */
	unsigned lvendor = x->vendor;

	if (x->emu)
		lvendor = tbx_emu_vendor(x);
	if (x->emu && !lvendor) {
		/* the emulation with no vendor named: an end whose rings add, as the simulated link's, so that the
		 * suites run the two-lane path */
		x->l.caps |= RDMANY_LINK_CAP_RINGS_ADD;
	} else if (lvendor == 0x1022) {
		static int said;
		int k1 = tbx_keep_one(x);

		x->l.caps |= RDMANY_LINK_CAP_RINGS_ADD;
		x->l.lanes_dflt = k1 ? 2 : 1;
		if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
			fprintf(stderr, k1 ? "rdmany: tb %s: AMD host interface: two ring pairs per cable by default (its "
				"module tears a second lane down at its owner's release toward a peer that keeps nothing: "
				"keep_one)\n" : "rdmany: tb %s: AMD host interface: one ring pair per cable by default: its "
				"module does not say it has keep_one (an older module, or keep_one off), and a second lane "
				"kept toward a peer that keeps nothing can block the first\n", spec);
	} else if (lvendor == 0x8086) {
		x->l.caps |= RDMANY_LINK_CAP_RATE_SHARED;
	}
	/* 0x106b (Apple: in the emulation, a Mac's end, as tb_link_macos.c is) and every other vendor: neither */
	*out = &x->l;
	return 0;
}

const struct rdmany_link_ops rdmany_link_tb_linux = {
	.name = "linux",
	.enumerate = tbx_enumerate,
	.open = tbx_open,
	.close = tbx_close,
	.tx_get = tbx_tx_get,
	.tx_put = tbx_tx_put,
	.tx_ctl = tbx_tx_ctl,
	.rx_next = tbx_rx_next,
	.peer_gone = tbx_peer_gone,
	.tx_state = tbx_tx_state,
	.peer_keeps_rx = tbx_peer_keeps_rx,
};
#endif /* __linux__ */
