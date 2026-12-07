// SPDX-License-Identifier: GPL-2.0-only
/*
 * hw_soft.c - rdmany_tb backend: a software cable. Two positions joined in
 * memory; a pump moves frames from one side's transmit rings to the other
 * side's receive rings with the descriptor layout and the index words of a
 * real host interface. No controller and no Thunderbolt code is touched.
 *
 * Two uses: in the kernel, a pair of RDMA devices on which the device file
 * and the provider can be tried on one machine (module parameter soft=1); in
 * user space, the controller of the link core's tests (tests/rdmany/linkcore), where
 * it can also behave like a router that stops for good when a path is
 * deactivated or a ring stopped over pending frames (in the kernel too, with
 * the parameter soft_hazard). In both, its cable can be pulled and
 * plugged again (soft_cable_set), so that a peer that goes and comes back,
 * with frames pending, can be tried; and each end's controller can be reset
 * by the automatic reset, through a fake of the unbind, the function's reset
 * and the bind (soft_ctl_ops), so that its whole sequence can be tried.
 *
 * A descriptor's address is an offset into the lane's transmit or receive
 * buffer. A ring's index word lives in a page of plain memory: the software
 * half is what was last written there, the controller's half is the pump's.
 */
#include "linkcore.h"
#include "hw_soft.h"

/* soft_lock: the pump's view of the lanes; taken last, under any lock of the core's. soft_cable_lock:
 * one pull or plug at a time; taken first, outside every lock of the core's. */
#ifdef __KERNEL__
#include <linux/mm.h>
#include <linux/vmalloc.h>
static DEFINE_MUTEX(soft_lock);
static DEFINE_MUTEX(soft_cable_lock);
#define soft_alloc(n)	vmalloc_user(n)
#define soft_free(p)	vfree(p)
#else
static struct mutex soft_lock, soft_cable_lock;
#define soft_alloc(n)	calloc(1, n)
#define soft_free(p)	free(p)
#endif

#define SOFT_TX_REG_OFF	0x108		/* index word of the transmit ring in the register page */
#define SOFT_RX_REG_OFF	0x208
/* "device addresses" of the two buffers: never 0, and apart, so that a provider's checks mean something */
#define SOFT_TX_BASE	0x100000000ull
#define SOFT_RX_BASE	0x200000000ull

struct soft_lane {
	struct lcore_lane *ln;
	struct soft_pos *sp;
	void *txd, *rxd;			/* descriptor rings */
	void *txb[RDMANY_TB_MAX_CHUNKS], *rxb[RDMANY_TB_MAX_CHUNKS];
	u8 *regs;				/* one page */
	u32 tx_cons, rx_prod;			/* the controller's halves */
	/*
	 * trials (e2e_model): the transmit ring's count of frames (e2e_synced: taken from the
	 * peer's receive ring at its first frame since it was enabled), the frames the receive ring
	 * took since its rings started
	 */
	u32 e2e_sent, e2e_got;
	bool e2e_synced;
	bool running, paths;
	u32 rx_shown;				/* trials: the receive index last written (grants_sent, grants_lost) */
};

static u32 *soft_word(struct soft_lane *sl, bool tx)
{
	return (u32 *)(sl->regs + (tx ? SOFT_TX_REG_OFF : SOFT_RX_REG_OFF));
}

static u32 soft_idx_read(struct lcore_lane *ln, bool tx)
{
	struct soft_lane *sl = ln->hw;
	u32 w = READ_ONCE(*soft_word(sl, tx));

	/* the software half as stored; the controller's half as the pump holds it */
	return tx ? (w & 0xFFFF0000u) | sl->tx_cons : (w & 0xFFFFu) | (sl->rx_prod << 16);
}

static void soft_idx_write(struct lcore_lane *ln, bool tx, u32 word)
{
	struct soft_lane *sl = ln->hw;

	WRITE_ONCE(*soft_word(sl, tx), word);
	if (!tx && (word & 0xFFFF) != sl->rx_shown) {
		/* more descriptors shown: a grant, which leaves only on an active transmit path */
		sl->rx_shown = word & 0xFFFF;
		if (sl->paths)
			sl->sp->grants_sent++;
		else
			sl->sp->grants_lost++;
	}
	soft_env_kick(sl->sp);
}

static u64 soft_slot_addr(struct lcore_lane *ln, bool tx, u32 slot)
{
	return (tx ? SOFT_TX_BASE : SOFT_RX_BASE) + (u64)slot * RDMANY_TB_FRAME;
}

static u32 soft_iommu(struct lcore_pos *pos)
{
	return RDMANY_TB_IOMMU_SOFT;
}

static void soft_lane_free(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;
	struct soft_pos *sp;
	unsigned int i;

	if (!sl)
		return;
	sp = sl->sp;
	mutex_lock(&soft_lock);
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++)
		if (sp->lanes[i] == sl)
			sp->lanes[i] = NULL;
	mutex_unlock(&soft_lock);
	for (i = 0; i < RDMANY_TB_MAX_CHUNKS; i++) {
		soft_free(sl->txb[i]);
		soft_free(sl->rxb[i]);
	}
	soft_free(sl->txd);
	soft_free(sl->rxd);
	soft_free(sl->regs);
	kfree(sl);
	ln->hw = NULL;
}

static int soft_lane_alloc(struct lcore_lane *ln)
{
	struct soft_pos *sp = ln->pos->hw;
	struct soft_lane *sl = kzalloc(sizeof(*sl), GFP_KERNEL);
	size_t dsz = (size_t)ln->ring_size * sizeof(struct rdmany_tb_desc);
	unsigned int i, slot = RDMANY_TB_MAX_LANES;

	if (!sl)
		return -ENOMEM;
	sl->ln = ln;
	sl->sp = sp;
	ln->hw = sl;
	sl->txd = soft_alloc(dsz);
	sl->rxd = soft_alloc(dsz);
	sl->regs = soft_alloc(4096);
	if (!sl->txd || !sl->rxd || !sl->regs)
		goto nomem;
	for (i = 0; i < ln->tx_chunks; i++)
		if (!(sl->txb[i] = soft_alloc(ln->chunk_bytes)))
			goto nomem;
	for (i = 0; i < ln->rx_chunks; i++)
		if (!(sl->rxb[i] = soft_alloc(ln->chunk_bytes)))
			goto nomem;
	mutex_lock(&soft_lock);
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++)
		if (!sp->lanes[i] && slot == RDMANY_TB_MAX_LANES)
			slot = i;
	if (slot < RDMANY_TB_MAX_LANES)
		sp->lanes[slot] = sl;
	mutex_unlock(&soft_lock);
	if (slot == RDMANY_TB_MAX_LANES) {
		soft_lane_free(ln);
		return -ENOSPC;
	}
	ln->ktx.d = sl->txd;
	ln->krx.d = sl->rxd;
	ln->tx_ring = 1 + slot;
	ln->rx_ring = 1 + slot;
	return 0;
nomem:
	soft_lane_free(ln);
	return -ENOMEM;
}

static int soft_rings_start(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;

	mutex_lock(&soft_lock);
	sl->running = true;
	sl->e2e_sent = 0;
	sl->e2e_got = 0;
	sl->e2e_synced = false;
	mutex_unlock(&soft_lock);
	soft_env_kick(sl->sp);
	return 0;
}

static void soft_rings_stop(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;
	u32 w = READ_ONCE(*soft_word(sl, true));

	mutex_lock(&soft_lock);
	if (((w >> 16) % ln->ring_size) != sl->tx_cons) {
		sl->sp->stops_over_pending++;
		if (sl->sp->hazard)
			sl->sp->stuck = true;	/* the stated fault, by a ring stopped over pending frames */
	}
	sl->running = false;
	mutex_unlock(&soft_lock);
}

/*
 * The transmit ring enabled anew (lcore_hw_ops.tx_restart): its consumer, the software producer and
 * its end-to-end count start again at 0; its paths and its receive ring stay as they are.
 */
static int soft_tx_restart(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;
	struct soft_pos *sp = sl->sp;
	u32 w = READ_ONCE(*soft_word(sl, true));
	int ret = 0;

	mutex_lock(&soft_lock);
	if (sp->tx_restart_fail) {
		sp->tx_restart_fail--;
		ret = -EIO;		/* a trial's failure, as asked */
	} else {
		if (((w >> 16) % ln->ring_size) != sl->tx_cons) {
			sp->stops_over_pending++;
			if (sp->hazard)
				sp->stuck = true;
		}
		WRITE_ONCE(*soft_word(sl, true), 0);
		sl->tx_cons = 0;
		sl->e2e_sent = 0;
		sl->e2e_synced = false;
		sp->tx_restarts++;
	}
	mutex_unlock(&soft_lock);
	return ret;
}

static int soft_paths_on(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;

	mutex_lock(&soft_lock);
	sl->paths = true;
	mutex_unlock(&soft_lock);
	soft_env_kick(sl->sp);
	return 0;
}

static int soft_paths_off(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;
	struct soft_pos *sp = sl->sp;
	u32 w = READ_ONCE(*soft_word(sl, true));
	int ret = 0;

	mutex_lock(&soft_lock);
	sp->paths_offs++;
	if (((w >> 16) % ln->ring_size) != sl->tx_cons) {
		sp->paths_off_over_pending++;
		if (sp->hazard) {
			/* the stated fault: the router's transmit side stops for good */
			sp->stuck = true;
			ret = -ETIMEDOUT;
		}
	}
	sl->paths = false;
	mutex_unlock(&soft_lock);
	return ret;
}

/* The other end is joined again: the lane's paths come back, its rings are left as they are, and
 * what was pending leaves with the pump's next pass. */
static int soft_peer_back(struct lcore_lane *ln)
{
	struct soft_lane *sl = ln->hw;
	struct soft_pos *sp = sl->sp;
	int ret = 0;

	mutex_lock(&soft_lock);
	if (!sp->cabled) {
		ret = -ENOTCONN;	/* told that the host is back, but the two ends are not joined */
	} else if (sp->peer_back_fail) {
		sp->peer_back_fail--;
		ret = -EIO;		/* a trial's failure, as asked */
	} else {
		sl->paths = true;
		sp->peer_backs++;
	}
	mutex_unlock(&soft_lock);
	if (!ret)
		soft_env_kick(sp);
	return ret;
}

/* Pull or plug a software cable, for trials. Pulling does to both ends what a host that goes does:
 * every lane's paths go (as the connection manager takes them down, which is not counted as a path
 * deactivated by the link core) and each end is told that its peer went; nothing moves any more and
 * transmit descriptors stay pending. Plugging tells each end that its peer is back and gives no path
 * back by itself: each lane gets its paths again through the core (peer_back). */
void soft_cable_set(struct soft_pos *sp, bool plugged)
{
	struct soft_pos *end[2] = { sp, sp->peer };
	unsigned int e, i;

	mutex_lock(&soft_cable_lock);
	/* Pulling: the ends are told first, so that no claim can make a lane with paths on a pulled
	 * cable; plugging: they are told last, once the cable carries again. The core takes its own
	 * locks: never under soft_lock. */
	for (e = 0; e < 2 && !plugged; e++)
		if (end[e])
			lcore_pos_peer(&end[e]->pos, false);
	mutex_lock(&soft_lock);
	for (e = 0; e < 2; e++) {
		if (!end[e])
			continue;
		end[e]->cabled = plugged;
		for (i = 0; !plugged && i < RDMANY_TB_MAX_LANES; i++)
			if (end[e]->lanes[i])
				end[e]->lanes[i]->paths = false;
	}
	mutex_unlock(&soft_lock);
	for (e = 0; e < 2 && plugged; e++)
		if (end[e])
			lcore_pos_peer(&end[e]->pos, true);
	mutex_unlock(&soft_cable_lock);
	soft_env_kick(sp);
}

bool soft_cable_plugged(struct soft_pos *sp)
{
	bool plugged;

	mutex_lock(&soft_lock);
	plugged = sp->cabled;
	mutex_unlock(&soft_lock);
	return plugged;
}

static void *soft_buf(struct soft_lane *sl, bool tx, u64 addr, u32 len)
{
	struct lcore_lane *ln = sl->ln;
	u64 bytes = (u64)(tx ? ln->tx_chunks : ln->rx_chunks) * ln->chunk_bytes;
	u64 base = tx ? SOFT_TX_BASE : SOFT_RX_BASE;
	void **b = tx ? sl->txb : sl->rxb;

	if (addr < base)
		return NULL;
	addr -= base;
	if (addr >= bytes || addr % ln->chunk_bytes + len > ln->chunk_bytes)
		return NULL;
	return (u8 *)b[addr / ln->chunk_bytes] + addr % ln->chunk_bytes;
}

/*
 * lcore_hw_ops.buf_clear: the buffer's bytes at addresses addr to addr + len - 1 (a descriptor's
 * address: an offset from the buffer's base, soft_slot_addr()), or all of them for len 0; outside
 * the buffer, nothing. Under the pump's lock, so that no frame is copied into a slot while it is
 * being zeroed: what lands comes before or after, whole.
 */
static void soft_buf_clear(struct lcore_lane *ln, bool tx, u64 addr, u32 len)
{
	struct soft_lane *sl = ln->hw;
	u64 base = tx ? SOFT_TX_BASE : SOFT_RX_BASE;
	u64 bytes = (u64)(tx ? ln->tx_chunks : ln->rx_chunks) * ln->chunk_bytes;
	void **b = tx ? sl->txb : sl->rxb;
	u64 from = 0, to = bytes;

	if (len) {
		if (addr >= base + bytes)
			return;
		if (addr < base) {
			if (base - addr >= len)
				return;
			to = len - (base - addr);
		} else {
			from = addr - base;
			to = from + len;
		}
		if (to > bytes)
			to = bytes;
	}
	mutex_lock(&soft_lock);
	while (from < to) {
		u64 in = from % ln->chunk_bytes, n = ln->chunk_bytes - in;

		if (n > to - from)
			n = to - from;
		memset((u8 *)b[from / ln->chunk_bytes] + in, 0, n);
		from += n;
	}
	mutex_unlock(&soft_lock);
}

#ifndef __KERNEL__
/* trials: the bytes of one 4 KiB slot of a lane's transmit or receive buffer, as a process maps them */
u8 *soft_lane_slot(struct lcore_lane *ln, bool tx, u32 slot)
{
	struct soft_lane *sl = ln->hw;
	u32 per = ln->chunk_bytes / RDMANY_TB_FRAME;

	return (u8 *)(tx ? sl->txb : sl->rxb)[slot / per] + (size_t)(slot % per) * RDMANY_TB_FRAME;
}
#endif

/*
 * soft_lock held, trials (e2e_model): the end-to-end flow control between a transmit ring and the
 * peer's receive ring, where both have it. The receive ring grants an absolute count: the frames
 * it took since its rings started plus the descriptors it has posted and not filled. The transmit
 * ring counts the frames it sends, from the count the peer's ring had taken when its own first
 * frame since it was enabled went (so a new or restarted ring is never behind), and sends only
 * while the grant is ahead of its count by less than half the counts' span (13 bits). A ring kept
 * from an earlier exchange, toward a receive ring made anew since, can thus be behind for good:
 * what the bench saw on an AMD router, where it cleared at the next credit sync, which is not
 * modelled. (On the bench a new transmit ring toward a kept receive ring was never held.)
 */
static bool soft_e2e_holds(struct soft_lane *sl, struct soft_lane *pl, u32 rcons)
{
	u32 size = pl->ln->ring_size;
	u32 grant = pl->e2e_got + (rcons + size - pl->rx_prod) % size;

	if (!sl->e2e_synced) {
		sl->e2e_sent = pl->e2e_got;
		sl->e2e_synced = true;
	}
	return ((grant - sl->e2e_sent) & 8191) >= 4096;
}

/* trials: the ring pair of sp's lane sl is wedged (struct soft_pos wedge_hop) */
static bool soft_wedged(const struct soft_pos *sp, const struct soft_lane *sl)
{
	return sp->wedge_hop && sl->ln->hop_out == sp->wedge_hop;
}

/*
 * soft_lock held, trials (hold_model): the lane of sp that holds sp's other lanes, or NULL: its paths and rings up,
 * end-to-end flow control on its receive ring, and no running lane with paths at the other end on its wire hop
 */
static struct soft_lane *soft_holder(struct soft_pos *sp)
{
	struct soft_pos *peer = sp->peer;
	unsigned int i, j;

	if (!sp->hold_model)
		return NULL;
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++) {
		struct soft_lane *sl = sp->lanes[i];
		bool far = false;

		if (!sl || !sl->running || !sl->paths || !(sl->ln->e2e & 2))
			continue;
		for (j = 0; peer && sp->cabled && j < RDMANY_TB_MAX_LANES; j++)
			if (peer->lanes[j] && peer->lanes[j]->running && peer->lanes[j]->paths &&
			    peer->lanes[j]->ln->hop_in == sl->ln->hop_out)
				far = true;
		if (!far)
			return sl;
	}
	return NULL;
}

/* soft_lock held: everything that can move from sp's transmit rings moves. */
static unsigned int soft_pump_one(struct soft_pos *sp)
{
	struct soft_pos *peer = sp->peer;
	struct soft_lane *holder = soft_holder(sp);
	unsigned int i, j, moved = 0;

	for (i = 0; i < RDMANY_TB_MAX_LANES; i++) {
		struct soft_lane *sl = sp->lanes[i], *pl = NULL;
		struct rdmany_tb_desc *td, *rd;
		u32 size, prod;

		if (!sl || !sl->running || !sl->paths || sp->stuck || sp->tx_hold || soft_wedged(sp, sl))
			continue;
		if (holder && sl != holder)
			continue;		/* held behind a lane whose far end is gone (hold_model) */
		for (j = 0; peer && j < RDMANY_TB_MAX_LANES; j++)
			if (peer->lanes[j] && peer->lanes[j]->running && peer->lanes[j]->paths &&
			    peer->lanes[j]->ln->hop_in == sl->ln->hop_out)
				pl = peer->lanes[j];
		if (pl && soft_wedged(peer, pl))
			continue;		/* the receiving ring pair takes nothing: the frames stay queued */
		size = sl->ln->ring_size;
		for (;;) {
			u32 w, len, rcons;
			void *src, *dst;

			prod = (READ_ONCE(*soft_word(sl, true)) >> 16) % size;
			if (sl->tx_cons == prod)
				break;
			td = (struct rdmany_tb_desc *)sl->txd + sl->tx_cons;
			w = READ_ONCE(td->word);
			if (!pl || !sp->cabled) {
				/* the other end holds no path. A router of the first kind lets the
				 * frame leave and drops it; one of the second kind keeps it queued. */
				if (!sp->drop_no_path)
					break;
				WRITE_ONCE(td->word, w | RDMANY_TB_D_DONE);
				sl->tx_cons = (sl->tx_cons + 1) % size;
				sl->e2e_sent++;
				sp->dropped++;
				moved++;
				continue;
			}
			rcons = (READ_ONCE(*soft_word(pl, false)) & 0xFFFF) % pl->ln->ring_size;
			if (pl->rx_prod == rcons)
				break;			/* no receive descriptor: the flow control holds the frame */
			if (sp->e2e_model && (sl->ln->e2e & 1) && (pl->ln->e2e & 2) &&
			    soft_e2e_holds(sl, pl, rcons))
				break;
			rd = (struct rdmany_tb_desc *)pl->rxd + pl->rx_prod;
			len = w & RDMANY_TB_D_LEN_MASK;
			if (!len)
				len = RDMANY_TB_FRAME;
			src = soft_buf(sl, true, td->addr, len);
			dst = soft_buf(pl, false, rd->addr, RDMANY_TB_FRAME);
			if (src && dst) {
				memcpy(dst, src, len);
				WRITE_ONCE(rd->word, (w & (RDMANY_TB_D_USER_MASK)) | RDMANY_TB_D_DONE);
			} else {
				/* an address outside the lane's buffers: delivered as a damaged frame */
				WRITE_ONCE(rd->word, RDMANY_TB_D_CRC | RDMANY_TB_D_DONE);
			}
			pl->rx_prod = (pl->rx_prod + 1) % pl->ln->ring_size;
			pl->e2e_got++;
			WRITE_ONCE(td->word, w | RDMANY_TB_D_DONE);
			sl->tx_cons = (sl->tx_cons + 1) % size;
			sl->e2e_sent++;
			sp->delivered++;
			moved++;
		}
	}
	return moved;
}

unsigned int soft_pump(struct soft_pos *sp)
{
	unsigned int moved;

	mutex_lock(&soft_lock);
	moved = soft_pump_one(sp);
	if (sp->peer)
		moved += soft_pump_one(sp->peer);
	mutex_unlock(&soft_lock);
	return moved;
}

#ifdef RDMANY_TESTING
void soft_set_hold(struct soft_pos *sp, bool hold)
{
	mutex_lock(&soft_lock);
	sp->tx_hold = hold;
	mutex_unlock(&soft_lock);
	soft_env_kick(sp);
}
#endif

bool soft_busy(struct soft_pos *sp)
{
	unsigned int i;
	bool busy = false;

	mutex_lock(&soft_lock);
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++)
		if ((sp->lanes[i] && sp->lanes[i]->running) ||
		    (sp->peer && sp->peer->lanes[i] && sp->peer->lanes[i]->running))
			busy = true;
	mutex_unlock(&soft_lock);
	return busy;
}

#ifdef __KERNEL__
static int soft_mmap(struct lcore_lane *ln, u32 what, u32 chunk, struct vm_area_struct *vma)
{
	struct soft_lane *sl = ln->hw;
	void *p = NULL;

	switch (what) {
	case LCORE_MAP_TX_DESC:
		p = sl->txd;
		break;
	case LCORE_MAP_RX_DESC:
		p = sl->rxd;
		break;
	case LCORE_MAP_TX_BUF:
		p = chunk < ln->tx_chunks ? sl->txb[chunk] : NULL;
		break;
	case LCORE_MAP_RX_BUF:
		p = chunk < ln->rx_chunks ? sl->rxb[chunk] : NULL;
		break;
	}
	if (!p)
		return -EINVAL;
	return remap_vmalloc_range(vma, p, 0);
}

static int soft_regs_pfn(struct lcore_lane *ln, bool tx, unsigned long *pfn, bool *io)
{
	struct soft_lane *sl = ln->hw;

	*pfn = vmalloc_to_pfn(sl->regs);
	*io = false;
	return 0;
}

static struct device *soft_dma_dev(struct lcore_pos *pos)
{
	return NULL;
}
#endif

/* ---- the automatic reset's fake controller (struct lcore_ctl_ops) ----------------------------- */

static int soft_ctl_may_reset(struct lcore_ctl *ctl, char *why, size_t len)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);

	if (!sp->reset_refuse)
		return 0;
	snprintf(why, len, "%s", sp->reset_refuse);
	return -EPERM;
}

/* the control ring: one frame that does not leave while ctl_wedge is set, nothing pending else */
static bool soft_ctl_tx_word(struct lcore_ctl *ctl, u32 *word)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);

	mutex_lock(&soft_lock);
	*word = sp->ctl_wedge ? (2u << 16) | 1u : (1u << 16) | 1u;
	mutex_unlock(&soft_lock);
	return true;
}

/* the other end sees this host go; this end's position ends */
static int soft_ctl_unbind(struct lcore_ctl *ctl)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);

	if (sp->unbind_fail) {
		sp->unbind_fail--;
		return -EBUSY;		/* a trial's failure, as asked */
	}
	sp->was_cabled = soft_cable_plugged(sp);
	soft_cable_set(sp, false);
	soft_env_unbind(sp);
	sp->unbinds++;
	return 0;
}

static int soft_ctl_reset(struct lcore_ctl *ctl)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);

	if (sp->reset_fail) {
		sp->reset_fail--;
		return -EIO;		/* a trial's failure, as asked */
	}
	mutex_lock(&soft_lock);
	sp->stuck = false;
	sp->tx_hold = false;
	sp->wedge_hop = 0;
	sp->ctl_wedge = false;
	mutex_unlock(&soft_lock);
	sp->resets++;
	return 0;
}

/* this end's position comes back; the other end sees this host again if the cable was in */
static int soft_ctl_bind(struct lcore_ctl *ctl)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);
	int ret;

	if (sp->bind_fail) {
		sp->bind_fail--;
		return -ENODEV;		/* a trial's failure, as asked */
	}
	ret = soft_env_bind(sp);
	if (ret)
		return ret;
	sp->binds++;
	if (sp->was_cabled)
		soft_cable_set(sp, true);
	return 0;
}

/* what the fake controller carries, as a trial says (devices, device_name) */
static int soft_ctl_carries(struct lcore_ctl *ctl, char *first, size_t len)
{
	struct soft_pos *sp = container_of(ctl, struct soft_pos, ctl);

	snprintf(first, len, "%s", sp->devices > 0 && sp->device_name ? sp->device_name : "");
	return sp->devices;
}

static const struct lcore_ctl_ops soft_ctl_ops = {
	.may_reset = soft_ctl_may_reset,
	.ctl_tx_word = soft_ctl_tx_word,
	.unbind = soft_ctl_unbind,
	.reset = soft_ctl_reset,
	.bind = soft_ctl_bind,
	.carries = soft_ctl_carries,
};

/*
 * R1's tie-break (lcore_hw_ops.peer_listens): the other end says whether it may send first, as the
 * module's XDomain directory says it of a host interface (hw_tb.c), unless it is set to say
 * nothing (publish clear: a Mac, an older module). Both ends' policies are fixed once they are
 * set up; under this end's position lock, no lock of the other's is needed.
 */
static bool soft_peer_listens(struct lcore_pos *pos)
{
	struct soft_pos *sp = pos->hw, *peer = sp->peer;

	return peer && peer->publish && !peer->pos.send_first;
}

u32 soft_reg_off(bool tx)
{
	return (tx ? SOFT_TX_REG_OFF : SOFT_RX_REG_OFF) - 8;
}

const struct lcore_hw_ops soft_hw_ops = {
	.name = "soft",
	.lane_alloc = soft_lane_alloc,
	.lane_free = soft_lane_free,
	.rings_start = soft_rings_start,
	.rings_stop = soft_rings_stop,
	.tx_restart = soft_tx_restart,
	.paths_on = soft_paths_on,
	.paths_off = soft_paths_off,
	.peer_back = soft_peer_back,
	.idx_read = soft_idx_read,
	.idx_write = soft_idx_write,
	.slot_addr = soft_slot_addr,
	.iommu = soft_iommu,
	.buf_clear = soft_buf_clear,
	.peer_listens = soft_peer_listens,
#ifdef __KERNEL__
	.mmap = soft_mmap,
	.regs_pfn = soft_regs_pfn,
	.dma_dev = soft_dma_dev,
#endif
};

void soft_pos_setup(struct soft_pos *sp, struct soft_pos *peer, unsigned int index)
{
	static bool once;

	if (!once) {
#ifndef __KERNEL__
		mutex_init(&soft_lock);
		mutex_init(&soft_cable_lock);
#endif
		once = true;
	}
	lcore_pos_init(&sp->pos, &soft_hw_ops, sp);
	sp->peer = peer;
	sp->cabled = true;
	sp->publish = true;
	sp->drop_no_path = true;
	sp->pos.index = index;
	sp->pos.soft = true;
	sp->pos.send_first = true;
	sp->pos.drop_pending = true;	/* no controller, no fault: as on a controller without it */
	sp->pos.revive = true;
	sp->pos.restart_tx = false;	/* no end-to-end count here: on where a test asks */
	sp->pos.keep_one = false;	/* nothing blocks here: on where a test asks */
	sp->pos.max_hop_in = 15;
	sp->pos.max_hop_out = 15;
	sp->pos.ring_count = 1 + RDMANY_TB_MAX_LANES;
	sp->pos.link_speed = 20;
	sp->pos.link_width = 2;
	sp->pos.route = 1 + index;
	/*
	 * identities: never all zero (0x50 + the index, as a byte), and each end's peer is the other.
	 * They order the two ends for R1's tie-break: of the module's cables (index 1000 + i), the
	 * even position's is the lower.
	 */
	memset(sp->pos.local_uuid, 0x50 + index, sizeof(sp->pos.local_uuid));
	memset(sp->pos.remote_uuid, 0x50 + (index ^ 1), sizeof(sp->pos.remote_uuid));
	snprintf(sp->pos.where, sizeof(sp->pos.where), "soft%u", index);
	lcore_ctl_init(&sp->ctl, sp->pos.where, false);
	sp->ctl.ops = &soft_ctl_ops;
	lcore_pos_attach(&sp->pos, &sp->ctl);
}
