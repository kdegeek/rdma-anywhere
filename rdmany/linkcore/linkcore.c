// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * linkcore.c - rdmany_tb, the link core: lanes, their states and the rules that
 * protect a controller (linkcore.h). No verbs and no Thunderbolt here: the
 * hardware is behind struct lcore_hw_ops, the callers are front ends.
 *
 * Also compiled in user space with a model of a controller: tests/rdmany/linkcore.
 */
#include "linkcore.h"

static void lcore_stop_hw(struct lcore_lane *ln, bool paths);
static void lcore_lane_free(struct lcore_lane *ln);
static void lcore_ctl_suspect(struct lcore_lane *ln, u32 pending, const char *what);
static void lcore_ctl_verdict(struct lcore_pos *pos, unsigned int lane, u32 pending, unsigned int hold);
static void lcore_stall_end(struct lcore_lane *ln, u64 now, u32 pending, const char *why);
static void lcore_reset_ask(struct lcore_pos *pos, u32 kind, const char *why);
static void lcore_reset_look(struct lcore_lane *ln, u64 now);

/*
 * lane->lock held, `pending` what the controller shows now: the transmit descriptors the lane held
 * when it was parked have all left. One line, once. Said by whichever look at the count comes
 * first after they have left: the janitor's at a parked lane (lcore_settle(), lcore_stall_look()), a
 * claim's of its wire hops, its adopter's look, or the end of its rings.
 */
static void lcore_left_say(struct lcore_lane *ln, u32 pending)
{
	if (!ln->left_from || pending)
		return;
	lcore_log(ln->pos,
		"lane %u (wire hops %u out %u in): the %u transmit descriptors pending when it was parked have left",
		ln->id, ln->hop_out, ln->hop_in, ln->left_from);
	ln->left_from = 0;
}

static void lcore_set_state(struct lcore_lane *ln, u32 state)
{
	ln->state = state;
	WRITE_ONCE(ln->status->state, state);
}

static bool lcore_has_hw(const struct lcore_lane *ln)
{
	return ln->state >= RDMANY_TB_ST_SETUP && ln->state <= RDMANY_TB_ST_PARKED;
}

/* ---- whom a lane talks to ----------------------------------------------------------- */

static bool lcore_uuid_zero(const u8 *u)
{
	unsigned int i;

	for (i = 0; i < 16; i++)
		if (u[i])
			return false;
	return true;
}

/* for the log, in the model too: 32 hex digits, or "unknown" */
static const char *lcore_uuid_str(char *buf, const u8 *u)
{
	static const char hex[] = "0123456789abcdef";
	unsigned int i;

	if (lcore_uuid_zero(u))
		return "unknown";
	for (i = 0; i < 16; i++) {
		buf[2 * i] = hex[u[i] >> 4];
		buf[2 * i + 1] = hex[u[i] & 15];
	}
	buf[32] = 0;
	return buf;
}

/* An identity nobody gave proves nothing: it matches no host, not even another unknown one. */
bool lcore_same_peer(const struct lcore_lane *ln)
{
	return !lcore_uuid_zero(ln->peer_uuid) && !memcmp(ln->peer_uuid, ln->pos->remote_uuid, 16);
}

/* A lost lane that may still get its paths back: the position allows it and the lane's own host is
 * cabled there. For it alone the delay of lcore_lost_expire() does not run. */
static bool lcore_lost_hopes(const struct lcore_lane *ln)
{
	return ln->pos->revive && ln->pos->present && lcore_same_peer(ln);
}

/* The controller's view of the two rings, from the index words. */
static u32 lcore_hw_tx_pending(struct lcore_lane *ln, u32 *cons_out)
{
	u32 w = ln->pos->ops->idx_read(ln, true), size = ln->ring_size;
	u32 prod = (w >> 16) % size, cons = (w & 0xFFFF) % size;

	if (cons_out)
		*cons_out = cons;
	return (prod + size - cons) % size;
}

static u32 lcore_hw_rx_pending(struct lcore_lane *ln, u32 *prod_out)
{
	u32 w = ln->pos->ops->idx_read(ln, false), size = ln->ring_size;
	u32 prod = (w >> 16) % size, cons = (w & 0xFFFF) % size;

	if (prod_out)
		*prod_out = prod;
	return (cons + size - prod) % size;
}

u32 lcore_tx_pending(struct lcore_lane *ln)
{
	return ln->rings_on ? lcore_hw_tx_pending(ln, NULL) : 0;
}

bool lcore_lane_running(struct lcore_lane *ln)
{
	return ln->rings_on;
}

/* bell held: descriptors the controller has finished with leave the kernel's
 * count. A receive descriptor that came back done and clean is what "heard"
 * means. */
static void lcore_reap(struct lcore_lane *ln, bool tx)
{
	struct lcore_kring *k = tx ? &ln->ktx : &ln->krx;

	while (k->tail != k->head) {
		u32 w = READ_ONCE(k->d[k->tail].word);

		if (!(w & RDMANY_TB_D_DONE))
			break;
		if (!tx && !(w & (RDMANY_TB_D_CRC | RDMANY_TB_D_POSTED)))
			ln->heard = true;
		k->tail = (k->tail + 1) % ln->ring_size;
	}
}

static void lcore_promote(struct lcore_lane *ln)
{
	if (ln->state == RDMANY_TB_ST_QUIET && ln->heard)
		lcore_set_state(ln, RDMANY_TB_ST_HEARD);
}

/* bell held. All descriptors are written, or none. */
static int lcore_ring_put(struct lcore_lane *ln, bool tx, u32 count, const u64 *addr, const u32 *word)
{
	struct lcore_kring *k = tx ? &ln->ktx : &ln->krx;
	u32 size = ln->ring_size, pending, i;

	if (!ln->rings_on || ln->lost)
		return -ESHUTDOWN;
	if (ln->unlock & RDMANY_TB_UNLOCKED_DESC)
		return -EPERM;		/* the process writes the descriptors: the two ways do not mix */
	lcore_reap(ln, false);
	lcore_promote(ln);
	if (tx) {
		if (ln->state != RDMANY_TB_ST_QUIET && ln->state != RDMANY_TB_ST_HEARD)
			return -ENOTCONN;	/* no path yet: a frame would only sit in the ring */
		lcore_reap(ln, true);
	} else if (ln->state == RDMANY_TB_ST_PARKED) {
		return -ESHUTDOWN;
	}
	pending = (k->head + size - k->tail) % size;
	if (tx && ln->state == RDMANY_TB_ST_QUIET) {
		/* R1: nothing heard yet. One frame at most, and none from an end that may not probe. */
		if (!ln->pos->send_first)
			return -ENOTCONN;
		if (pending + count > 1)
			return -EAGAIN;
	}
	if (pending + count > size - 1)
		return -EAGAIN;		/* one descriptor always stays empty */
	for (i = 0; i < count; i++) {
		struct rdmany_tb_desc *d = &k->d[k->head];

		d->addr = addr[i];
		d->time = 0;
		/* never the interrupt bit: the stock ring code must stay idle on these rings */
		WRITE_ONCE(d->word, (tx ? (word[i] & RDMANY_TB_D_USER_MASK) : 0) | RDMANY_TB_D_POSTED);
		k->head = (k->head + 1) % size;
	}
	wmb();
	ln->pos->ops->idx_write(ln, tx, tx ? k->head << 16 : k->head);
	ln->status->posts++;
	if (tx)
		ln->status->tx_posted += count;
	else
		ln->status->rx_posted += count;
	return 0;
}

int lcore_post_addrs(struct lcore_lane *ln, u32 ring, u32 count, const u64 *addr, const u32 *word)
{
	unsigned long flags;
	int ret;

	if (!count || count > RDMANY_TB_POST_MAX || ring > RDMANY_TB_RING_RX)
		return -EINVAL;
	spin_lock_irqsave(&ln->bell, flags);
	ret = lcore_ring_put(ln, ring == RDMANY_TB_RING_TX, count, addr, word);
	spin_unlock_irqrestore(&ln->bell, flags);
	return ret;
}

/* descriptors into registered memory: from here on a region of this lane's owner may be under a
 * descriptor, and its pages are kept accordingly (orphans) */
int lcore_post_mem(struct lcore_lane *ln, u32 ring, u32 count, const u64 *addr, const u32 *word)
{
	WRITE_ONCE(ln->mem_seen, true);
	return lcore_post_addrs(ln, ring, count, addr, word);
}

int lcore_post(struct lcore_lane *ln, u32 ring, u32 count, const struct rdmany_tb_post_entry *e)
{
	u64 addr[RDMANY_TB_POST_MAX];
	u32 word[RDMANY_TB_POST_MAX];
	bool tx = ring == RDMANY_TB_RING_TX;
	u32 slots = tx ? ln->tx_slots : ln->rx_slots, i;

	if (!count || count > RDMANY_TB_POST_MAX || ring > RDMANY_TB_RING_RX)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		if (e[i].slot >= slots)
			return -EINVAL;
		addr[i] = ln->pos->ops->slot_addr(ln, tx, e[i].slot);
		word[i] = e[i].word;
	}
	return lcore_post_addrs(ln, ring, count, addr, word);
}

int lcore_kick(struct lcore_lane *ln, u32 ring, u32 index)
{
	unsigned long flags;
	int ret = 0;

	if (ring > RDMANY_TB_RING_RX)
		return -EINVAL;
	spin_lock_irqsave(&ln->bell, flags);
	if (!ln->rings_on || ln->lost) {
		ret = -ESHUTDOWN;
	} else if (!(ln->unlock & RDMANY_TB_UNLOCKED_DESC)) {
		ret = -EPERM;
	} else if (index >= ln->ring_size) {
		ret = -EINVAL;
	} else {
		ln->pos->ops->idx_write(ln, ring == RDMANY_TB_RING_TX,
					ring == RDMANY_TB_RING_TX ? index << 16 : index);
		ln->status->kicks++;
	}
	spin_unlock_irqrestore(&ln->bell, flags);
	return ret;
}

/* One register access and nothing else: what keeps a dozing host interface
 * awake, for a process at trust level 0. The write repeats the receive index
 * the kernel last wrote. */
int lcore_touch(struct lcore_lane *ln, u32 what)
{
	unsigned long flags;
	int ret = 0;

	if (what > RDMANY_TB_TOUCH_READ)
		return -EINVAL;
	spin_lock_irqsave(&ln->bell, flags);
	if (!ln->rings_on || ln->lost)
		ret = -ESHUTDOWN;
	else if (what == RDMANY_TB_TOUCH_READ)
		(void)ln->pos->ops->idx_read(ln, false);
	else if (ln->unlock & RDMANY_TB_UNLOCKED_DESC)
		ret = -EPERM;		/* the process owns the index: it has KICK for this */
	else
		ln->pos->ops->idx_write(ln, false, ln->krx.head);
	spin_unlock_irqrestore(&ln->bell, flags);
	return ret;
}

int lcore_heard(struct lcore_lane *ln)
{
	unsigned long flags;

	spin_lock_irqsave(&ln->bell, flags);
	if (ln->rings_on && !(ln->unlock & RDMANY_TB_UNLOCKED_DESC)) {
		lcore_reap(ln, false);
		lcore_promote(ln);
	}
	spin_unlock_irqrestore(&ln->bell, flags);
	return 0;
}

int lcore_heard_peer(struct lcore_lane *ln, const void *cmd, u32 len)
{
	u32 peer = 0;

	if (len >= offsetof(struct rdmany_tb_heard, peer) + sizeof(peer))
		peer = ((const struct rdmany_tb_heard *)cmd)->peer;
	mutex_lock(&ln->lock);
	if (!ln->lost)
		ln->peer_keeps_rx = peer & RDMANY_TB_PEER_KEEPS_RX;
	mutex_unlock(&ln->lock);
	return lcore_heard(ln);
}

/* The process takes the descriptors (then the index registers) over. Only on
 * a lane that has heard its peer: until then the kernel must be the one that
 * counts what is sent (R1). The caller has checked that the process may. */
int lcore_unlock(struct lcore_lane *ln, u32 bit)
{
	unsigned long flags;
	int ret = 0;

	if (bit != RDMANY_TB_UNLOCKED_DESC && bit != RDMANY_TB_UNLOCKED_REGS)
		return -EINVAL;
	mutex_lock(&ln->lock);
	spin_lock_irqsave(&ln->bell, flags);
	if (!ln->rings_on || ln->lost) {
		ret = -ESHUTDOWN;
	} else {
		if (!(ln->unlock & RDMANY_TB_UNLOCKED_DESC)) {
			lcore_reap(ln, false);
			lcore_promote(ln);
		}
		if (ln->state != RDMANY_TB_ST_HEARD) {
			ret = -ENOTCONN;
		} else if (bit == RDMANY_TB_UNLOCKED_REGS && !(ln->unlock & RDMANY_TB_UNLOCKED_DESC)) {
			ret = -EINVAL;
		} else {
			if (bit == RDMANY_TB_UNLOCKED_DESC && !(ln->unlock & bit))
				lcore_reap(ln, true);	/* the indexes the process continues from */
			ln->mem_seen = true;		/* it chooses the addresses from now on */
			ln->tx_uncounted = true;	/* and posts what the kernel cannot count */
			ln->unlock |= bit;
			WRITE_ONCE(ln->status->unlock, ln->unlock);
		}
	}
	spin_unlock_irqrestore(&ln->bell, flags);
	mutex_unlock(&ln->lock);
	return ret;
}

int lcore_unlock_early(struct lcore_lane *ln, u32 bits)
{
	unsigned long flags;
	int ret = 0;

	mutex_lock(&ln->lock);
	if (ln->state != RDMANY_TB_ST_SETUP) {
		ret = -EBUSY;
	} else {
		spin_lock_irqsave(&ln->bell, flags);
		ln->unlock |= bits & (RDMANY_TB_UNLOCKED_DESC | RDMANY_TB_UNLOCKED_REGS);
		ln->mem_seen = true;
		if (ln->unlock & RDMANY_TB_UNLOCKED_DESC)
			ln->tx_uncounted = true;
		WRITE_ONCE(ln->status->unlock, ln->unlock);
		spin_unlock_irqrestore(&ln->bell, flags);
	}
	mutex_unlock(&ln->lock);
	return ret;
}

void lcore_info(struct lcore_lane *ln, struct rdmany_tb_lane_info *i)
{
	unsigned long flags;

	memset(i, 0, sizeof(*i));
	mutex_lock(&ln->lock);
	i->lane = ln->id;
	i->state = ln->state;
	i->ring_size = ln->ring_size;
	i->e2e = ln->e2e;
	i->hop_out = ln->hop_out;
	i->hop_in = ln->hop_in;
	i->tx_ring = ln->tx_ring;
	i->rx_ring = ln->rx_ring;
	i->chunk_bytes = ln->chunk_bytes;
	i->tx_chunks = ln->tx_chunks;
	i->rx_chunks = ln->rx_chunks;
	i->reason = ln->status->reason;
	spin_lock_irqsave(&ln->bell, flags);
	i->unlock = ln->unlock;
	i->tx_head = ln->ktx.head;
	i->tx_tail = ln->ktx.tail;
	i->rx_head = ln->krx.head;
	i->rx_tail = ln->krx.tail;
	if (ln->rings_on)
		i->tx_pending = lcore_hw_tx_pending(ln, NULL);
	spin_unlock_irqrestore(&ln->bell, flags);
	mutex_unlock(&ln->lock);
}

/* ---- orphans ------------------------------------------------------------------------ */

/* lane->lock held. `all`: the rings are stopping, nothing can reach anything any more. */
static void lcore_orphans_account(struct lcore_lane *ln, bool all)
{
	struct lcore_orphan *o, *tmp;
	u32 size = ln->ring_size, drx = 0, dtx = 0, prod, cons;

	if (list_empty(&ln->orphans))
		return;
	if (!all) {
		lcore_hw_rx_pending(ln, &prod);
		lcore_hw_tx_pending(ln, &cons);
		drx = (prod + size - ln->seen_rx_prod) % size;
		dtx = (cons + size - ln->seen_tx_cons) % size;
		ln->seen_rx_prod = prod;
		ln->seen_tx_cons = cons;
	}
	list_for_each_entry_safe(o, tmp, &ln->orphans, node) {
		o->rx_need -= min(o->rx_need, drx);
		o->tx_need -= min(o->tx_need, dtx);
		if (!all && (o->rx_need || o->tx_need))
			continue;
		list_del(&o->node);
		ln->norphans--;
		o->release(o);
	}
	/* nobody drives the lane and nothing of a previous owner is under a descriptor any more */
	if (!ln->owner && list_empty(&ln->orphans))
		ln->mem_seen = false;
}

bool lcore_orphan_add(struct lcore_lane *ln, struct lcore_orphan *o)
{
	u32 rx, tx;

	mutex_lock(&ln->lock);
	/* nothing to keep if the rings do not run, or if every descriptor of this lane was written by
	 * the kernel from buffer slots: none can point into registered memory */
	if (!ln->rings_on || !ln->mem_seen) {
		mutex_unlock(&ln->lock);
		return false;
	}
	lcore_orphans_account(ln, false);		/* the others' counts are brought to now */
	rx = lcore_hw_rx_pending(ln, &ln->seen_rx_prod);
	tx = lcore_hw_tx_pending(ln, &ln->seen_tx_cons);
	if (!rx && !tx) {
		mutex_unlock(&ln->lock);
		return false;
	}
	o->rx_need = rx;
	o->tx_need = tx;
	list_add_tail(&o->node, &ln->orphans);
	ln->norphans++;
	mutex_unlock(&ln->lock);
	lcore_env_janitor_arm(ln->pos, LCORE_JANITOR_FAST_MS);
	return true;
}

/* ---- the end of a lane -------------------------------------------------------------- */

/* lane->lock held: rings and paths go, the memory goes. */
static void lcore_stop_hw(struct lcore_lane *ln, bool paths)
{
	const struct lcore_hw_ops *ops = ln->pos->ops;
	unsigned long flags;
	bool rings, off;
	u32 pending;

	if (!lcore_has_hw(ln))
		return;
	WRITE_ONCE(ln->status->link_alive, 0);
	spin_lock_irqsave(&ln->bell, flags);
	rings = ln->rings_on;
	ln->rings_on = false;
	spin_unlock_irqrestore(&ln->bell, flags);
	pending = rings ? lcore_hw_tx_pending(ln, NULL) : 0;
	if (ln->stalled)
		lcore_stall_end(ln, lcore_env_now_ms(), pending, pending ? "its rings stop" : NULL);
	ln->stall_waiting = false;
	if (rings)
		lcore_left_say(ln, pending);
	ln->left_from = 0;		/* what is pending goes with the rings; the log says how */
	/*
	 * Paths before rings: this module's own order (the stock network driver stops its rings
	 * before it disables its paths), kept because it is the order the bench has run about 240
	 * drained cycles with on the AMD router.
	 */
	off = ln->paths_on && paths;
	if (off) {
		int ret = ops->paths_off(ln);

		if (ret)
			lcore_warn(ln->pos, "lane %u: disabling the paths: %d", ln->id, ret);
	}
	ln->paths_on = false;
	if (rings)
		ops->rings_stop(ln);
	if (pending)
		lcore_ctl_suspect(ln, pending, off ? "paths disabled and rings stopped" : "rings stopped");
	lcore_orphans_account(ln, true);
	ops->lane_free(ln);
	ln->ktx.d = NULL;
	ln->krx.d = NULL;
	lcore_set_state(ln, RDMANY_TB_ST_STOPPED);
}

/* lane->lock held, nobody owns the lane: the kernel takes the rings back
 * from a process that drove them, and the lane waits. */
static void lcore_park(struct lcore_lane *ln)
{
	const struct lcore_hw_ops *ops = ln->pos->ops;
	unsigned long flags;
	u32 size = ln->ring_size, w;

	if (ln->state == RDMANY_TB_ST_PARKED)
		return;
	spin_lock_irqsave(&ln->bell, flags);
	if (ln->unlock & RDMANY_TB_UNLOCKED_DESC) {
		/* what the process wrote last, and where the controller is */
		w = ops->idx_read(ln, false);
		ln->krx.head = (w & 0xFFFF) % size;
		ln->krx.tail = (w >> 16) % size;
		w = ops->idx_read(ln, true);
		ln->ktx.head = (w >> 16) % size;
		ln->ktx.tail = (w & 0xFFFF) % size;
	}
	ln->unlock = 0;
	WRITE_ONCE(ln->status->unlock, 0);
	spin_unlock_irqrestore(&ln->bell, flags);
	ln->quiet_passes = 0;
	if (list_empty(&ln->orphans))
		ln->mem_seen = false;	/* no region of the owner that left was kept: none was under a descriptor */
	lcore_set_state(ln, RDMANY_TB_ST_PARKED);
}

/* lane->lock held: a lane its peer left with frames pending is parked; what becomes of it, once. */
static void lcore_lost_say(struct lcore_lane *ln, u32 pending)
{
	struct lcore_pos *pos = ln->pos;
	unsigned int delay = READ_ONCE(lcore_lost_teardown_ms);

	if (!pos->revive && delay && pos->drop_pending)
		lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer went with %u transmit descriptors pending: parked as it is. This position does not enable a lost lane's paths again (policy revive): it is torn down, its frames dropped, %u ms after the peer went",
			 ln->id, ln->hop_out, ln->hop_in, pending, delay);
	else if (!pos->revive)
		lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer went with %u transmit descriptors pending: parked as it is. This position does not enable a lost lane's paths again (policy revive), and nothing tears it down here (drop_pending %d, lost_teardown_ms %u): it stays parked until root tears it down",
			 ln->id, ln->hop_out, ln->hop_in, pending, pos->drop_pending, delay);
	else if (delay && pos->drop_pending)
		lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer went with %u transmit descriptors pending: parked as it is; its paths are enabled again when that same peer is back, and it is torn down, its frames dropped, if the peer has not come back within %u ms",
			 ln->id, ln->hop_out, ln->hop_in, pending, delay);
	else if (delay)
		lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer went with %u transmit descriptors pending: parked as it is; its paths are enabled again when that same peer is back. This controller may not be deactivated over pending frames: until then the lane stays parked, whatever the delay, unless root tears it down",
			 ln->id, ln->hop_out, ln->hop_in, pending);
	else
		lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer went with %u transmit descriptors pending: parked as it is; its paths are enabled again when that same peer is back, and until then it stays parked unless root tears it down",
			 ln->id, ln->hop_out, ln->hop_in, pending);
}

/* What becomes of a lost lane that its own peer's return cannot help now, for the log. */
static const char *lcore_lost_fate(const struct lcore_lane *ln, char *buf, size_t len)
{
	unsigned int delay = READ_ONCE(lcore_lost_teardown_ms);

	if (delay && ln->pos->drop_pending)
		snprintf(buf, len, "it is torn down, its frames dropped, %u ms after its own host went%s", delay,
			 ln->pos->revive ? ", unless that host is back by then" : "");
	else if (ln->pos->revive)
		snprintf(buf, len, "it stays parked until its own host is back or root tears it down");
	else
		snprintf(buf, len, "it stays parked until root tears it down");
	return buf;
}

/* lane->lock held, nobody owns the lane. True: nothing of it is left but the
 * structure, which the caller unlinks and frees. */
static bool lcore_settle(struct lcore_lane *ln)
{
	struct lcore_pos *pos = ln->pos;
	u32 pending;

	switch (ln->state) {
	case RDMANY_TB_ST_SETUP:
	case RDMANY_TB_ST_RINGS:
		lcore_stop_hw(ln, false);
		return true;
	case RDMANY_TB_ST_QUIET:
	case RDMANY_TB_ST_HEARD:
	case RDMANY_TB_ST_PARKED:
		break;
	default:
		return true;
	}
	pending = lcore_hw_tx_pending(ln, NULL);
	lcore_left_say(ln, pending);
	if (ln->lost) {
		/* The other host is gone and the connection manager has taken the paths down itself.
		 * With nothing pending the rings can go; with frames pending they stay as they are
		 * (R2) until the peer is back (lcore_revive) or, where the policy allows it, until it
		 * has stayed away too long (lcore_lost_expire). */
		if (!pending) {
			/*
			 * A lane nobody owned (kept drained, or parked with frames that have
			 * left since): said here, where it goes; an owner that leaves a lost
			 * lane was told by its status page.
			 */
			if (ln->state == RDMANY_TB_ST_PARKED)
				lcore_log(pos,
					"lane %u (wire hops %u out %u in): the peer went, nothing pending: torn down",
					ln->id, ln->hop_out, ln->hop_in);
			lcore_stop_hw(ln, false);
			return true;
		}
		if (!ln->lost_said) {
			lcore_lost_say(ln, pending);
			ln->lost_said = true;
		}
		ln->stall_pending = pending;
		if (ln->state != RDMANY_TB_ST_PARKED)
			ln->left_from = pending;
		lcore_park(ln);
		return false;
	}
	if (!pending && !pos->keep_paths) {
		lcore_stop_hw(ln, true);
		return true;
	}
	if (ln->state != RDMANY_TB_ST_PARKED) {
		if (pending)
			lcore_log(pos, "lane %u (wire hops %u out %u in): no owner, %u transmit descriptors pending: parked",
				ln->id, ln->hop_out, ln->hop_in, pending);
		else
			lcore_log(pos, "lane %u (wire hops %u out %u in): no owner, nothing pending: kept with its paths",
				ln->id, ln->hop_out, ln->hop_in);
	}
	/*
	 * what the janitor's look at a parked lane goes by: one parked with frames pending is
	 * looked at until they have left, a drained one is not (lcore_stall_look())
	 */
	ln->stall_pending = pending;
	/* parked now: what it holds, which only falls while nobody owns it (lcore_left_say()) */
	if (ln->state != RDMANY_TB_ST_PARKED)
		ln->left_from = pending;
	lcore_park(ln);
	return false;
}

static void lcore_lane_free(struct lcore_lane *ln)
{
	lcore_env_page_free(ln->status);
	lcore_env_lane_id_put(ln->id);
	kfree(ln);
}

/* ---- keep_one: one lane of an owner's kept toward a peer that makes its lanes anew -------- */

/*
 * What it is for (the bench, an AMD router toward an Intel end whose lanes go with each process):
 * a process used two lanes, wire hops 10 and 11, at both ends. At its end the peer tore both down
 * and this end kept both. The next exchange, on hop 10 alone, was blocked in both directions for
 * minutes, until root tore down this end's drained second lane: everything flowed within 2 s. With
 * that teardown made before the exchange, no block came. Inferred, not seen: the kept second
 * lane's receive ring, with end-to-end flow control, sends its credit grants on a hop where the
 * peer has no path any more, and that blocks the host interface toward that peer, on hop 10 too.
 * The first lane escapes it only because every next process of the peer makes hop 10's path again.
 *
 * So at the positions whose policy says so (pos->keep_one, by controller: the AMD routers), and
 * only where drained lanes are kept at all (keep_paths), only one of the lanes an owner held is
 * kept: the one every next process of the peer makes again, taken to be the lowest wire hop out
 * of that owner's lanes here.
 *   - An engine numbers its lanes up from its first one, on the default hop (10) unless told
 *     otherwise, and a process with fewer lanes uses the first ones: the lowest hop is the one
 *     a next process makes again, whether it uses one lane or several.
 *   - It is a property of the lanes alone (no two lanes of a position share a hop), so the
 *     choice depends neither on the order of the claims nor on the order of the releases.
 *   - An owner that held a single lane keeps it, whatever its hop, as before: that lane is the
 *     one its peer's next process makes again.
 *   - Per owner, not per position: two processes of one lane each, on hops 10 and 11, each keep
 *     their own, since each talks to a peer process that makes its own hop again.
 *
 * Every other lane of that owner, toward a peer that has not said it keeps its receive ring
 * (lane->peer_keeps_rx clear: its paths are taken to go with its process), is torn down at its
 * release when nothing is pending on it, as root's teardown takes a drained lane: paths and rings
 * stop over no pending descriptor (R2 holds), with one line. A lane whose peer said it keeps its
 * ring stays, as before: its peer's path stays. A lane its peer left (lost), and one without its
 * paths, go to lcore_settle() as before: the rules of a lost peer do not change.
 *
 * A lane with transmit descriptors pending is parked as before (R2), with a warning. This is the
 * residual case: toward a peer with no path on its hops its frames never leave, and the host
 * interface may stay blocked toward that peer until the reset recipe, which the design of the
 * automatic reset covers. If its frames do leave later (the peer's next process made its hops
 * again), it stays an ordinary parked lane, which a later process with as many lanes adopts.
 *
 * The order of the releases: an owner's lanes are released one by one (a process's end releases
 * them all, in the front end's order, and a process may release one while it holds another). At
 * each release the owner's set is the lane released, the other lanes it holds (each toward its
 * present peer with its paths up), and the lanes it released while it held this one: those are
 * carried from lane to lane of the owner as their lowest wire hop out (lane->set_low_hop), whatever
 * became of them since (adopted by another owner, torn down by root), since the owner held them.
 * So a lane released while a lower one is held goes at once; the lowest, released while higher
 * ones are held, is kept, and the higher ones go at their own release, in whichever order; and
 * the set ends when the owner releases its last lane. A later process that adopts the kept lane
 * and asks for a second one claims the second fresh: nothing of it is left.
 */

/*
 * keep_one at this position now: none where drained lanes are not kept; else the module
 * parameter where it forces it, or the position's own policy
 */
static bool lcore_keep_one_on(const struct lcore_pos *pos)
{
	int force = READ_ONCE(lcore_keep_one);

	if (!pos->keep_paths)
		return false;
	return force < 0 ? READ_ONCE(pos->keep_one) : force > 0;
}

/*
 * Whether keep_one acts at this position now: told to each new context (RDMANY_TB_FEAT_KEEP_ONE),
 * so that an engine asks for a second ring pair by default only where a kept second lane cannot
 * outlive its peer's path
 */
bool lcore_pos_keep_one(const struct lcore_pos *pos)
{
	return lcore_keep_one_on(pos);
}

/* lane->lock held: a lane keep_one may keep or tear down, toward its present peer with its paths */
static bool lcore_keep_one_may(const struct lcore_lane *ln)
{
	return !ln->lost && ln->rings_on && ln->paths_on &&
	       (ln->state == RDMANY_TB_ST_QUIET || ln->state == RDMANY_TB_ST_HEARD ||
		ln->state == RDMANY_TB_ST_PARKED);
}

/*
 * pos->lock held, `owner` about to release `ln`, which it still owns: the lowest wire hop out of
 * that owner's set, or 0 when no lane of it may be kept. The set: the lanes the owner holds, `ln`
 * among them, each toward its present peer with its paths up, and those it released while it held
 * `ln` (ln->set_low_hop).
 */
static u32 lcore_keep_one_low(struct lcore_lane *ln, void *owner)
{
	struct lcore_lane *m;
	u32 low = ln->set_low_hop;

	list_for_each_entry(m, &ln->pos->lanes, node) {
		if (!owner || m->owner != owner)
			continue;
		mutex_lock(&m->lock);
		if (lcore_keep_one_may(m) && (!low || m->hop_out < low))
			low = m->hop_out;
		mutex_unlock(&m->lock);
	}
	return low;
}

/*
 * pos->lock and lane->lock held, the lane's owner gone, `low` the lowest wire hop out of that
 * owner's set, lower than the lane's own: keep_one tears the lane down, toward a peer that has not
 * said it keeps its receive ring, if nothing is pending on it. True: torn down, the caller unlinks
 * and frees it. *pending: the transmit descriptors pending on a lane it would tear down but must
 * leave (R2), else 0.
 */
static bool lcore_keep_one_drop(struct lcore_lane *ln, u32 low, u32 *pending)
{
	*pending = 0;
	if (ln->peer_keeps_rx || !lcore_keep_one_may(ln))
		return false;
	*pending = lcore_hw_tx_pending(ln, NULL);
	if (*pending)
		return false;
	lcore_log(ln->pos,
		"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner also held a lane on wire hop out %u, and toward a peer that has not said it keeps its receive ring across its processes only an owner's lane with the lowest wire hop out is kept",
		ln->id, ln->hop_out, ln->hop_in, low);
	lcore_stop_hw(ln, true);
	return true;
}

/* pos->lock held: `owner` released a lane, and its other lanes remember the set's lowest hop */
static void lcore_keep_one_carry(struct lcore_pos *pos, void *owner, u32 low)
{
	struct lcore_lane *m;

	if (!owner || !low)
		return;
	list_for_each_entry(m, &pos->lanes, node)
		if (m->owner == owner && (!m->set_low_hop || low < m->set_low_hop))
			m->set_low_hop = low;
}

void lcore_release(struct lcore_lane *ln)
{
	struct lcore_pos *pos = ln->pos;
	u32 low, carry, pending = 0;
	void *owner;
	bool gone = false;

	mutex_lock(&pos->lock);
	owner = ln->owner;
	low = lcore_keep_one_low(ln, owner);
	mutex_lock(&ln->lock);
	/* for the owner's other lanes: this lane if it could be kept, and what it carried */
	carry = ln->set_low_hop;
	if (lcore_keep_one_may(ln) && (!carry || ln->hop_out < carry))
		carry = ln->hop_out;
	ln->set_low_hop = 0;
	ln->owner = NULL;
	ln->front = NULL;
	WRITE_ONCE(ln->status->link_alive, 0);
	if (!ln->status->reason)
		ln->status->reason = RDMANY_TB_END_RELEASE;
	if (low && low < ln->hop_out && lcore_keep_one_on(pos))
		gone = lcore_keep_one_drop(ln, low, &pending);
	if (!gone)
		gone = lcore_settle(ln);
	/* parked over its pending frames (R2): the residual case (above) */
	if (!gone && pending) {
		lcore_warn(pos,
			 "lane %u (wire hops %u out %u in): parked with %u transmit descriptors pending (keep_one): its owner also held a lane on wire hop out %u, and toward a peer that has not said it keeps its receive ring across its processes only an owner's lane with the lowest wire hop out is kept, but nothing is deactivated over pending frames. Should the peer have no path on these wire hops any more, the host interface may stay blocked toward it until the reset recipe",
			 ln->id, ln->hop_out, ln->hop_in, pending, low);
		/* watched until its frames leave: a reading for the automatic reset */
		ln->rs.kept1 = true;
		ln->rs.kept1_at = lcore_env_now_ms();
	}
	mutex_unlock(&ln->lock);
	if (gone) {
		list_del(&ln->node);
		lcore_lane_free(ln);
	}
	lcore_keep_one_carry(pos, owner, carry);
	mutex_unlock(&pos->lock);
	if (!gone)
		lcore_env_janitor_arm(pos, LCORE_JANITOR_FAST_MS);
}

int lcore_teardown_parked(struct lcore_pos *pos, u32 hop_out, u32 hop_in)
{
	struct lcore_lane *ln, *found = NULL;

	mutex_lock(&pos->lock);
	list_for_each_entry(ln, &pos->lanes, node)
		if (!ln->owner && ln->hop_out == hop_out && ln->hop_in == hop_in)
			found = ln;
	if (found) {
		mutex_lock(&found->lock);
		lcore_warn(pos, "lane %u: torn down by root with %u transmit descriptors pending",
			 found->id, lcore_tx_pending(found));
		found->status->reason = RDMANY_TB_END_FORCED;
		lcore_stop_hw(found, !found->lost);
		mutex_unlock(&found->lock);
		list_del(&found->node);
		lcore_lane_free(found);
	}
	mutex_unlock(&pos->lock);
	return found ? 0 : -ENOENT;
}

/* ---- the sink and the slow work ------------------------------------------------------- */

/* bell held, lane parked: every receive descriptor the controller has filled
 * is given back, aimed at the lane's own receive buffer (descriptor i at slot
 * i), so that the other end's transmit ring empties. Nothing is read.
 *
 * Slot i exists for every descriptor i: lcore_claim_check() refuses a receive
 * buffer smaller than one frame per descriptor (rx_bytes >= ring_size *
 * RDMANY_TB_FRAME), and the geometry of a lane never changes. */
static u32 lcore_sink_pass(struct lcore_lane *ln)
{
	struct lcore_kring *k = &ln->krx;
	u32 size = ln->ring_size, pending, n = 0;

	lcore_reap(ln, false);
	pending = (k->head + size - k->tail) % size;
	while (pending < size - 1) {
		struct rdmany_tb_desc *d = &k->d[k->head];

		d->addr = ln->pos->ops->slot_addr(ln, false, k->head);
		d->time = 0;
		WRITE_ONCE(d->word, RDMANY_TB_D_POSTED);
		k->head = (k->head + 1) % size;
		pending++;
		n++;
	}
	if (n) {
		wmb();
		ln->pos->ops->idx_write(ln, false, k->head);
		ln->status->sunk += n;
	}
	return n;
}

/* pos->lock and lane->lock held. A parked lane nobody owns, whose peer went
 * with frames pending: if the peer is back, the back end ties the lane to it
 * and enables its paths over the rings as they are (descriptors and indexes
 * untouched), so that the frames leave. The lane is then parked like any
 * other: the sink serves it and the next claim of its geometry adopts it, as
 * QUIET as any adopted lane (R1, R3). On failure it stays lost, the log says
 * why (once for each different failure), and the janitor tries again at its
 * slow rate. The one way back for a lost lane: the janitor calls it, and so
 * does a claim, which then need not wait for the janitor's next pass. */
static void lcore_revive(struct lcore_lane *ln)
{
	struct lcore_pos *pos = ln->pos;
	char a[33], b[33], fate[160];
	int ret;

	if (ln->owner || ln->state != RDMANY_TB_ST_PARKED || !ln->lost || !ln->rings_on ||
	    !pos->present || pos->dead || !pos->revive)
		return;
	if (!lcore_same_peer(ln)) {
		/* another machine at this port: the frames are not its to have */
		if (!ln->other_said || memcmp(ln->other_uuid, pos->remote_uuid, 16)) {
			memcpy(ln->other_uuid, pos->remote_uuid, 16);
			ln->other_said = true;
			lcore_warn(pos, "lane %u (wire hops %u out %u in): the host cabled here now (%s) is not known to be the one the lane talks to (%s): its %u pending transmit descriptors are not sent to it, and %s",
				 ln->id, ln->hop_out, ln->hop_in, lcore_uuid_str(a, pos->remote_uuid),
				 lcore_uuid_str(b, ln->peer_uuid), lcore_tx_pending(ln), lcore_lost_fate(ln, fate, sizeof(fate)));
		}
		return;
	}
	ret = pos->ops->peer_back ? pos->ops->peer_back(ln) : -EOPNOTSUPP;
	if (ret) {
		if (ret != ln->back_err)
			lcore_warn(pos, "lane %u (wire hops %u out %u in): the peer is back but the lane could not be tied to it again (%d): it stays parked with %u transmit descriptors pending, and this is tried again every %u ms",
				 ln->id, ln->hop_out, ln->hop_in, ret, lcore_tx_pending(ln), LCORE_JANITOR_SLOW_MS);
		ln->back_err = ret;
		return;
	}
	ln->lost = false;
	ln->paths_on = true;
	ln->back_err = 0;
	ln->quiet_passes = 0;		/* the sink at the fast rate while the frames move again */
	/* watched until they have left: a reading for the automatic reset (lcore_reset_look()) */
	ln->rs.revived = true;
	ln->rs.revived_at = lcore_env_now_ms();
	ln->rs.revived_pending = lcore_tx_pending(ln);
	ln->rs.revived_sunk = ln->status->sunk;
	lcore_log(pos, "lane %u (wire hops %u out %u in): the peer is back: paths enabled again, %u transmit descriptors pending can leave; the lane is parked and can be adopted",
		ln->id, ln->hop_out, ln->hop_in, lcore_tx_pending(ln));
}

/* pos->lock and lane->lock held, a parked lost lane nobody owns. True: its
 * own peer has stayed away for lcore_lost_teardown_ms (another host cabled in its
 * place counts as away), or the position does not revive lanes, and the
 * position's policy lets the controller be deactivated over pending frames:
 * the lane was torn down and its frames dropped; the caller unlinks and frees
 * it. Where the policy forbids it the lane stays: the log said so when it was
 * parked, or when another host came. */
static bool lcore_lost_expire(struct lcore_lane *ln, u64 now)
{
	struct lcore_pos *pos = ln->pos;
	unsigned int delay = READ_ONCE(lcore_lost_teardown_ms);
	u32 pending;

	if (lcore_lost_hopes(ln) || !pos->drop_pending || !delay || now - ln->lost_at < delay)
		return false;
	pending = lcore_tx_pending(ln);
	pos->lost_dropped += pending;
	lcore_warn(pos, "lane %u (wire hops %u out %u in): %s within %u ms: torn down, %u pending transmit descriptors dropped",
		 ln->id, ln->hop_out, ln->hop_in,
		 !pos->revive ? "the peer went, and this position does not enable a lost lane's paths again" :
		 pos->present ? "its own host has not come back (the host cabled here is not known to be it)" :
				"the peer has not come back", delay, pending);
	/* the connection manager took the paths down when the peer went: only the rings stop here */
	lcore_stop_hw(ln, false);
	return true;
}

/* ---- a controller that has stopped sending ---------------------------------------------- */

/* lane->lock held, rings running: what the controller shows of the lane now, the start of what this
 * suspicion will compare against. Reads only: the lane may be driven by its process. */
static void lcore_watch_snap(struct lcore_lane *ln, u32 epoch)
{
	u32 size = ln->ring_size, tw = ln->pos->ops->idx_read(ln, true), rw = ln->pos->ops->idx_read(ln, false);

	ln->watch_epoch = epoch;
	ln->watch_tx_prod = (tw >> 16) % size;
	ln->watch_tx_cons = (tw & 0xFFFF) % size;
	ln->watch_rx_prod = (rw >> 16) % size;
	ln->watch_since = 0;
}

/* lane->lock held: the lane's rings have just started. On a suspect controller its starting indexes
 * are the snapshot (so that its first frames count as posted since the suspicion), and its position's
 * janitor looks at it from now on. */
static void lcore_watch_start(struct lcore_lane *ln)
{
	struct lcore_ctl *ctl = ln->pos->ctl;
	u32 epoch = 0;

	if (!ctl)
		return;
	mutex_lock(&ctl->lock);
	if (ctl->suspect && !ctl->stuck)
		epoch = ctl->epoch;
	mutex_unlock(&ctl->lock);
	if (!epoch)
		return;
	lcore_watch_snap(ln, epoch);
	lcore_env_janitor_arm(ln->pos, LCORE_JANITOR_WATCH_MS);
}

enum { LCORE_WATCH_NOTHING, LCORE_WATCH_SENDS, LCORE_WATCH_STUCK };

/* pos->lock and lane->lock held, the controller suspect (suspicion `epoch`): one look at the lane's
 * index words, reads only.
 *   SENDS  its transmit consumer moved since the snapshot: the controller sends, it is not stuck;
 *   STUCK  the signature held for `hold` ms: the lane's paths are up and its peer is cabled, the
 *          peer's frames kept arriving (the receive producer moved in the first half of the time and
 *          again in the second), descriptors were posted since the suspicion began, transmit
 *          descriptors are pending, and the consumer has not moved.
 * The peer's frames are what tells a stopped transmit side from a peer that is not there or not
 * running; the posts since the suspicion, from a backlog left before it toward a peer that stopped
 * taking frames. A peer that keeps sending while it takes nothing, on a lane whose transmit ring waits
 * for the peer's end-to-end credits, cannot be told from a stopped transmit side by the indexes: the
 * suspicion, which any frame that leaves on the controller clears, is what keeps that case rare. */
static int lcore_watch_lane(struct lcore_lane *ln, u32 epoch, u64 now, unsigned int hold)
{
	u32 size = ln->ring_size, tw, rw, tprod, tcons, rprod;
	bool rx_moved;

	if (!ln->rings_on) {
		ln->watch_since = 0;
		return LCORE_WATCH_NOTHING;
	}
	if (ln->watch_epoch != epoch) {
		lcore_watch_snap(ln, epoch);
		return LCORE_WATCH_NOTHING;
	}
	tw = ln->pos->ops->idx_read(ln, true);
	rw = ln->pos->ops->idx_read(ln, false);
	tprod = (tw >> 16) % size;
	tcons = (tw & 0xFFFF) % size;
	rprod = (rw >> 16) % size;
	if (tcons != ln->watch_tx_cons)
		return LCORE_WATCH_SENDS;
	rx_moved = rprod != ln->watch_rx_prod;
	ln->watch_rx_prod = rprod;
	if (ln->lost || !ln->paths_on || !ln->pos->present || tprod == tcons || tprod == ln->watch_tx_prod ||
	    (ln->state != RDMANY_TB_ST_QUIET && ln->state != RDMANY_TB_ST_HEARD &&
	     ln->state != RDMANY_TB_ST_PARKED)) {
		ln->watch_since = 0;
		return LCORE_WATCH_NOTHING;
	}
	if (!ln->watch_since) {
		ln->watch_since = now;
		ln->watch_rx_early = false;
		ln->watch_rx_late = false;
		return LCORE_WATCH_NOTHING;
	}
	if (rx_moved) {
		if (now - ln->watch_since < hold / 2)
			ln->watch_rx_early = true;
		else
			ln->watch_rx_late = true;
	}
	if (now - ln->watch_since < hold)
		return LCORE_WATCH_NOTHING;
	if (ln->watch_rx_early && ln->watch_rx_late)
		return LCORE_WATCH_STUCK;
	/* the peer's frames did not keep arriving: nothing is proven, look again from now */
	ln->watch_since = now;
	ln->watch_rx_early = false;
	ln->watch_rx_late = false;
	return LCORE_WATCH_NOTHING;
}

/* ---- a transmit side that has stopped moving, with nothing deactivated ---------------------- */

/* What the criterion makes of a lane's transmit side at a look (lcore_stall_judge()). */
enum lcore_stall {
	LCORE_STALL_NONE,		/* moving, nothing pending, or not standing still for long enough */
	LCORE_STALL_WAITING,	/* waiting for a peer with no receiver: the peer was not heard */
	LCORE_STALL_LIVE,		/* transmit stalled toward a live peer */
};

/*
 * The criterion of a stalled transmit side, alone in this function so that it can be replaced
 * (the mechanism is still being studied): one call per look at a lane, the looks LCORE_STALL_LOOK_MS
 * apart, LCORE_STALL_CAND_MS while the lane is a candidate, with what the controller shows:
 *   @c:          the criterion's memory for the lane, cleared when looks (re)begin
 *   @tx_pending: transmit descriptors pending (the transmit producer minus the consumer)
 *   @tx_moved:   the transmit consumer moved since the previous look
 *   @rx_moved:   the peer's frames arrived since the previous look (the controller's receive
 *                producer for the lane moved, or the sink's count rose)
 *   @now:        the look's time, in ms
 *   @hold:       stall_ms, never 0 here
 * A look makes the lane a CANDIDATE when descriptors are pending and the consumer has not moved
 * since the previous look. The candidate period starts at the first such look and ends at any
 * look where the consumer has moved or nothing is pending. Once the period has lasted @hold, the
 * lane is in one of two states:
 *   - transmit stalled toward a live peer (LCORE_STALL_LIVE): the peer's frames arrived in the
 *     period, at any of its looks;
 *   - waiting for a peer with no receiver (LCORE_STALL_WAITING): none arrived. This is the ordinary
 *     lane whose frames wait for a peer that has gone or runs nothing.
 * A waiting lane whose peer is then heard, its consumer still standing, is stalled.
 *
 * Why a ring that stops with a live peer is abnormal here: the engine above never sends beyond
 * the window its peer granted, so the peer's ring always has room for what is pending. A consumer
 * standing behind pending descriptors while the peer's frames keep arriving is then not the link
 * holding frames back for want of room at the other end, but the transmit side not moving.
 */
static enum lcore_stall lcore_stall_judge(struct lcore_stall_crit *c, u32 tx_pending, bool tx_moved,
				      bool rx_moved, u64 now, unsigned int hold)
{
	if (!tx_pending || tx_moved) {
		c->cand = false;
		return LCORE_STALL_NONE;
	}
	if (!c->cand) {
		c->cand = true;
		c->heard = false;
		c->since = now;
	}
	if (rx_moved)
		c->heard = true;
	if (now - c->since < hold)
		return LCORE_STALL_NONE;
	return c->heard ? LCORE_STALL_LIVE : LCORE_STALL_WAITING;
}

/*
 * lane->lock held, the lane stalled: the stall ends. `why` NULL: its transmit consumer was seen
 * moving again (or nothing is pending any more); else why it is no longer judged.
 */
static void lcore_stall_end(struct lcore_lane *ln, u64 now, u32 pending, const char *why)
{
	u64 lasted = now - ln->stall_from;

	ln->stalled = false;
	ln->stall_last_ms = lasted;
	ln->rs.stall_asked = false;	/* the next stall may ask for the automatic reset again */
	if (!why)
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): its transmit side moves again: the stall lasted %llu ms, %u transmit descriptors pending now",
			ln->id, ln->hop_out, ln->hop_in, lasted, pending);
	else
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): %s: its transmit side's stall, %llu ms so far with %u descriptors pending, is no longer judged",
			ln->id, ln->hop_out, ln->hop_in, why, lasted, pending);
}

/*
 * pos->lock and lane->lock held: the janitor's pass over a lane, for a transmit side that has
 * stopped moving. Returns the delay to the next look in ms, or 0 when the lane is not looked at.
 *
 * Looked at: a lane whose rings run and whose paths are up, toward its own peer (not lost), that
 * has an owner (and `hold` is not 0), or that is parked with transmit descriptors pending at the
 * last look (or when it was parked); and a stalled one until its stall ends. A kept lane parked
 * and drained costs no look: without an owner nothing can become pending. The kernel cannot count
 * the posts itself at every trust level (at the higher ones the process writes the ring), so the
 * look is periodic and reads the controller's index words, as the stuck-controller watch does:
 * every LCORE_STALL_LOOK_MS, and every LCORE_STALL_CAND_MS while the lane is a candidate, waiting or
 * stalled. Reads only.
 *
 * What a verdict does: one warning line, and the lane's stall record (the RDMA device's "stall"
 * attribute); a waiting lane is shown there and nothing is written. Nothing else: the controller
 * is not made suspect or stuck, nothing is deactivated, parked or torn down. On a controller
 * already judged stuck no new verdict is given (that verdict, with the ports DOWN, has been said).
 */
static unsigned int lcore_stall_look(struct lcore_lane *ln, u64 now, unsigned int hold)
{
	u32 size = ln->ring_size, tw, rw, cons, rprod, pending;
	unsigned int period;
	bool watched, tx_moved, rx_moved;
	enum lcore_stall st;
	u64 sunk;

	watched = ln->rings_on && ln->paths_on && !ln->lost &&
		  (ln->state == RDMANY_TB_ST_QUIET || ln->state == RDMANY_TB_ST_HEARD ||
		   ln->state == RDMANY_TB_ST_PARKED) &&
		  (ln->stalled || (ln->owner ? hold : ln->stall_pending));
	if (!watched) {
		if (ln->stalled)
			lcore_stall_end(ln, now, ln->stall_pending,
				      ln->lost ? "the peer went" : "no longer looked at");
		ln->stall_waiting = false;
		ln->stall_based = false;
		return 0;
	}
	period = ln->stall_based && ln->stall_crit.cand ? LCORE_STALL_CAND_MS : LCORE_STALL_LOOK_MS;
	if (ln->stall_based && now - ln->stall_look_at < period)
		return period;
	tw = ln->pos->ops->idx_read(ln, true);
	rw = ln->pos->ops->idx_read(ln, false);
	sunk = READ_ONCE(ln->status->sunk);
	cons = (tw & 0xFFFF) % size;
	pending = ((tw >> 16) % size + size - cons) % size;
	rprod = (rw >> 16) % size;
	tx_moved = cons != ln->stall_tx_cons;
	rx_moved = rprod != ln->stall_rx_prod || sunk != ln->stall_sunk;
	ln->stall_tx_cons = cons;
	ln->stall_rx_prod = rprod;
	ln->stall_sunk = sunk;
	ln->stall_pending = pending;
	ln->stall_look_at = now;
	lcore_left_say(ln, pending);
	if (!ln->stall_based) {
		/* the first look since looks (re)began: what the next one compares with */
		ln->stall_based = true;
		memset(&ln->stall_crit, 0, sizeof(ln->stall_crit));
		return LCORE_STALL_LOOK_MS;
	}
	if (hold) {
		st = lcore_stall_judge(&ln->stall_crit, pending, tx_moved, rx_moved, now, hold);
	} else {
		st = LCORE_STALL_NONE;
		ln->stall_crit.cand = false;
	}
	if (st == LCORE_STALL_LIVE && !ln->stalled) {
		if (lcore_pos_stuck(ln->pos)) {
			/* no new verdict on a stuck controller: the lane stays as it was shown */
			st = ln->stall_waiting ? LCORE_STALL_WAITING : LCORE_STALL_NONE;
		} else {
			/*
			 * Report only. Arming the controller's suspicion here (lcore_ctl_suspect())
			 * would let the stuck watch read a stall that clears by itself as a stuck
			 * controller and report its ports DOWN: not done in this build.
			 */
			ln->stalled = true;
			ln->stall_from = ln->stall_crit.since;
			ln->stalls++;
			lcore_warn(ln->pos,
				 "lane %u (wire hops %u out %u in): transmit stalled toward a live peer: %u transmit descriptors pending, the transmit consumer has not moved for %llu ms, and the peer is heard (its frames keep arriving). Seen when the peer made its receive ring anew while this end kept its transmit ring with end-to-end flow control; it has cleared at this end's next credit sync, within about 13 s; the lane is left as it is",
				 ln->id, ln->hop_out, ln->hop_in, pending, now - ln->stall_from);
		}
	} else if (st != LCORE_STALL_LIVE && ln->stalled) {
		lcore_stall_end(ln, now, pending, hold ? NULL : "stall_ms is 0");
	}
	if (st == LCORE_STALL_WAITING && !ln->stall_waiting)
		ln->stall_from = ln->stall_crit.since;
	ln->stall_waiting = st == LCORE_STALL_WAITING;
	return ln->stall_crit.cand ? LCORE_STALL_CAND_MS : LCORE_STALL_LOOK_MS;
}

unsigned int lcore_pos_janitor(struct lcore_pos *pos)
{
	struct lcore_ctl *ctl = pos->ctl;
	struct lcore_lane *ln, *tmp;
	unsigned int next = 0, hold = READ_ONCE(lcore_stuck_ms), v_lane = 0;
	unsigned int stall = READ_ONCE(lcore_stall_ms);
	u64 now = lcore_env_now_ms();
	bool watch = false, sends = false, verdict = false, cleared = false, judged = false;
	u32 epoch = 0, v_pending = 0;

	mutex_lock(&pos->lock);
	if (ctl && hold) {
		mutex_lock(&ctl->lock);
		watch = ctl->suspect && !ctl->stuck;
		epoch = ctl->epoch;
		mutex_unlock(&ctl->lock);
	}
	list_for_each_entry_safe(ln, tmp, &pos->lanes, node) {
		unsigned int want = 0, look;
		unsigned long flags;
		bool gone = false;
		u32 n = 0;

		mutex_lock(&ln->lock);
		if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED) {
			lcore_revive(ln);
			if (!ln->lost) {
				spin_lock_irqsave(&ln->bell, flags);
				n = lcore_sink_pass(ln);
				spin_unlock_irqrestore(&ln->bell, flags);
			}
			gone = lcore_settle(ln);
			if (!gone && ln->lost)
				gone = lcore_lost_expire(ln, now);
		}
		if (!gone && lcore_has_hw(ln)) {
			if (ln->rings_on)
				lcore_orphans_account(ln, false);
			if (!list_empty(&ln->orphans)) {
				want = LCORE_JANITOR_FAST_MS;
			} else if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED && ln->lost) {
				/* For as long as the lane exists: whether its peer is back, and how long
				 * it has been away, are looked at here and nowhere else. */
				want = LCORE_JANITOR_SLOW_MS;
			} else if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED) {
				/* Fast while something moves, slow after a second of silence, and never
				 * none: the sink has no interrupt (no descriptor carries the bit), so
				 * this work alone gives receive descriptors back. Were it to stop, a
				 * peer that still sends would fill this ring and its own transmit ring
				 * would stop behind it. */
				ln->quiet_passes = (n || lcore_hw_tx_pending(ln, NULL)) ? 0 : ln->quiet_passes + 1;
				want = ln->quiet_passes * LCORE_JANITOR_FAST_MS < 1000 ? LCORE_JANITOR_FAST_MS
										     : LCORE_JANITOR_SLOW_MS;
			}
			/* A suspect controller: every lane is looked at, owned or not, whatever else arms
			 * this work; a lost one at its own slow rate (it cannot show the signature, only a
			 * consumer that moves). */
			if (watch) {
				int seen = lcore_watch_lane(ln, epoch, now, hold);

				if (seen == LCORE_WATCH_SENDS) {
					sends = true;
				} else if (seen == LCORE_WATCH_STUCK && !verdict) {
					verdict = true;
					v_lane = ln->id;
					v_pending = lcore_tx_pending(ln);
				}
				if (!ln->lost && (!want || want > LCORE_JANITOR_WATCH_MS))
					want = LCORE_JANITOR_WATCH_MS;
				else if (!want)
					want = LCORE_JANITOR_SLOW_MS;
			}
			look = lcore_stall_look(ln, now, stall);
			if (look && (!want || look < want))
				want = look;
			lcore_reset_look(ln, now);
		}
		mutex_unlock(&ln->lock);
		if (gone) {
			list_del(&ln->node);
			lcore_lane_free(ln);
		}
		if (want && (!next || want < next))
			next = want;
	}
	if (sends || verdict) {
		mutex_lock(&ctl->lock);
		if (ctl->suspect && ctl->epoch == epoch) {
			/* a frame that left anywhere on the controller outweighs a signature here */
			ctl->suspect = false;
			if (sends) {
				cleared = true;
			} else {
				ctl->stuck = true;
				judged = true;
			}
		}
		mutex_unlock(&ctl->lock);
	}
	mutex_unlock(&pos->lock);
	if (cleared)
		lcore_log(pos, "host interface %s was seen sending: it is no longer watched", ctl->name);
	if (judged)
		lcore_ctl_verdict(pos, v_lane, v_pending, hold);
	return next;
}

/* ---- positions ---------------------------------------------------------------------- */

void lcore_pos_init(struct lcore_pos *pos, const struct lcore_hw_ops *ops, void *hw)
{
	pos->ops = ops;
	pos->hw = hw;
	mutex_init(&pos->lock);
	INIT_LIST_HEAD(&pos->lanes);
	INIT_LIST_HEAD(&pos->node);
	INIT_LIST_HEAD(&pos->ctl_node);
}

/* ---- controllers -------------------------------------------------------------------- */

void lcore_ctl_init(struct lcore_ctl *ctl, const char *name, bool pci)
{
	mutex_init(&ctl->lock);
	INIT_LIST_HEAD(&ctl->positions);
	snprintf(ctl->name, sizeof(ctl->name), "%s", name);
	ctl->pci = pci;
	ctl->suspect = false;
	ctl->stuck = false;
	ctl->epoch = 0;
	ctl->ops = NULL;
	memset(&ctl->reset, 0, sizeof(ctl->reset));
}

void lcore_pos_attach(struct lcore_pos *pos, struct lcore_ctl *ctl)
{
	mutex_lock(&ctl->lock);
	if (!pos->ctl_attached) {
		/* the first position of a controller that had none: the host interface came (back),
		 * through a reset if the recipe was followed, and the verdict on it is history */
		if (list_empty(&ctl->positions)) {
			ctl->stuck = false;
			/* What happened to this host interface before now is not known here (another
			 * module, an unload over pending frames, a recipe followed in part): where the
			 * back end asks, it is watched from its first lane on, until a frame is seen
			 * to leave. */
			if (ctl->watch_from_start) {
				ctl->suspect = true;
				ctl->epoch++;
			}
		}
		list_add_tail(&pos->ctl_node, &ctl->positions);
		pos->ctl_attached = true;
	}
	pos->ctl = ctl;
	mutex_unlock(&ctl->lock);
}

void lcore_pos_detach(struct lcore_pos *pos)
{
	struct lcore_ctl *ctl = pos->ctl;

	if (!ctl)
		return;
	mutex_lock(&ctl->lock);
	if (pos->ctl_attached) {
		list_del(&pos->ctl_node);
		INIT_LIST_HEAD(&pos->ctl_node);
		pos->ctl_attached = false;
	}
	mutex_unlock(&ctl->lock);
}

bool lcore_pos_stuck(struct lcore_pos *pos)
{
	struct lcore_ctl *ctl = pos->ctl;

	return ctl && (READ_ONCE(ctl->stuck) || READ_ONCE(ctl->reset.run) ||
		       READ_ONCE(ctl->reset.mark));
}

/*
 * Under the position's lock, where every lane is made (lcore_claim()) and settled (lcore_settle()):
 * with no lane there, no lane can have been parked, kept or torn down under the previous value.
 * Readers without that lock (the RDMA device's attributes, a context's flags) see one value or
 * the other. A context's flags are a snapshot taken when the context is made and not updated
 * (ibdev.c: lcore_alloc_ucontext()): a change made since is not in them.
 */
int lcore_pos_set_keep_paths(struct lcore_pos *pos, bool keep)
{
	int ret = 0;

	mutex_lock(&pos->lock);
	if (!list_empty(&pos->lanes))
		ret = -EBUSY;
	else
		WRITE_ONCE(pos->keep_paths, keep);
	mutex_unlock(&pos->lock);
	return ret;
}

/*
 * Unlike keep_paths, nothing depends on the value between two adoptions: a change applies from the
 * next one, whatever lanes the position holds. Readers without the lock (the RDMA device's
 * attribute) see one value or the other.
 */
void lcore_pos_set_restart_tx(struct lcore_pos *pos, bool on)
{
	mutex_lock(&pos->lock);
	WRITE_ONCE(pos->restart_tx, on);
	mutex_unlock(&pos->lock);
}

/*
 * As restart_tx: a change applies from the next release, whatever lanes the position holds. What
 * an owner's lanes carry for it (lane->set_low_hop) is kept whatever the value, so that a change
 * between two releases of one owner finds that owner's whole set.
 */
void lcore_pos_set_keep_one(struct lcore_pos *pos, bool on)
{
	mutex_lock(&pos->lock);
	WRITE_ONCE(pos->keep_one, on);
	mutex_unlock(&pos->lock);
}

/* Lane->lock held (and pos->lock): rings were stopped, or paths disabled, over `pending` transmit
 * descriptors. On some controllers that can stop the transmit side for good: the controller is suspect
 * until one of its lanes is seen sending, and the janitors of all its positions look meanwhile. */
static void lcore_ctl_suspect(struct lcore_lane *ln, u32 pending, const char *what)
{
	struct lcore_ctl *ctl = ln->pos->ctl;
	struct lcore_pos *p;
	bool start = false;

	if (!ctl)
		return;
	mutex_lock(&ctl->lock);
	if (!ctl->suspect && !ctl->stuck) {
		ctl->suspect = true;
		if (!++ctl->epoch)
			ctl->epoch = 1;		/* 0 is no suspicion's: a lane's snapshot never belongs to it */
		start = true;
		list_for_each_entry(p, &ctl->positions, ctl_node)
			lcore_env_janitor_arm(p, LCORE_JANITOR_WATCH_MS);
	}
	mutex_unlock(&ctl->lock);
	if (start)
		lcore_log(ln->pos, "lane %u: %s over %u pending transmit descriptors: host interface %s is watched until it is seen sending",
			ln->id, what, pending, ctl->name);
}

/* The verdict on a controller, once: its ports go DOWN and the log gives the cure. ctl->stuck is set. */
static void lcore_ctl_verdict(struct lcore_pos *pos, unsigned int lane, u32 pending, unsigned int hold)
{
	struct lcore_ctl *ctl = pos->ctl;
	char why[LCORE_RESET_WHY];
	struct lcore_pos *p;

	if (ctl->pci)
		lcore_warn(pos, "host interface %s has stopped sending: on lane %u, %u transmit descriptors have not moved for %u ms while the peer's frames kept arriving, after a deactivation over pending frames. Its ports are reported DOWN and new lanes are refused; lanes in place are left as they are. The cure, as root, once no process uses its devices: (1) rmmod rdmany_tb; (2) echo %s > /sys/bus/pci/drivers/thunderbolt/unbind; (3) echo 1 > /sys/bus/pci/devices/%s/reset; (4) echo %s > /sys/bus/pci/drivers/thunderbolt/bind; (5) load rdmany_tb again",
			 ctl->name, lane, pending, hold, ctl->name, ctl->name, ctl->name);
	else
		lcore_warn(pos, "%s has stopped sending: on lane %u, %u transmit descriptors have not moved for %u ms while the peer's frames kept arriving, after a deactivation over pending frames. Its ports are reported DOWN and new lanes are refused; lanes in place are left as they are. The cure, as root, once no process uses its devices: (1) rmmod rdmany_tb; (2) load rdmany_tb again (a software cable: there is no function to reset)",
			 ctl->name, lane, pending, hold);
	/* the port events only queue work, under a lock of the front end's that takes no other */
	mutex_lock(&ctl->lock);
	list_for_each_entry(p, &ctl->positions, ctl_node)
		lcore_env_port_event(p, false);
	mutex_unlock(&ctl->lock);
	/* a reading for the automatic reset, where the position's policy asks for it */
	snprintf(why, sizeof(why),
		 "its transmit side was judged stuck (lane %u: %u transmit descriptors had not moved for %u ms while the peer's frames kept arriving, after a deactivation over pending frames)",
		 lane, pending, hold);
	lcore_reset_ask(pos, LCORE_READ_STUCK, why);
}

void lcore_pos_peer(struct lcore_pos *pos, bool present)
{
	struct lcore_lane *ln;

	mutex_lock(&pos->lock);
	if (pos->present == present || pos->dead) {
		mutex_unlock(&pos->lock);
		return;
	}
	pos->present = present;
	if (!present) {
		u64 now = lcore_env_now_ms();

		list_for_each_entry(ln, &pos->lanes, node) {
			bool was;

			mutex_lock(&ln->lock);
			was = ln->lost;
			/*
			 * what the host that goes said of its receive ring is forgotten: a host's
			 * first lane after it comes (back) is new
			 */
			ln->peer_keeps_rx = false;
			if (lcore_has_hw(ln) && !ln->lost) {
				u32 pending = lcore_tx_pending(ln);

				ln->lost = true;
				/* first of all: a process that checks this word stops ringing the bell */
				WRITE_ONCE(ln->status->link_alive, 0);
				ln->status->reason = RDMANY_TB_END_PEER;
				if (ln->owner)
					lcore_env_lane_zap(ln, false);
				/* the connection manager disables the paths of a host that goes, frames
				 * pending or not: the same deactivation as ours, by the stock driver */
				if (pending)
					lcore_ctl_suspect(ln, pending, "the peer went and its paths with it");
			}
			/* The absence that the delay measures starts now, also for a lane that a previous
			 * return of its peer could not tie to it again; not when the host that goes is
			 * another one, which had come in its peer's place: its own peer was away all along. */
			if (ln->lost && (!was || lcore_same_peer(ln))) {
				ln->lost_at = now;
				ln->lost_said = false;
				ln->back_err = 0;
				/* a new absence: it may ask for the automatic reset again */
				ln->rs.lost_asked = false;
			}
			/* what a revival or keep_one left to watch is the lost rules' now */
			ln->rs.revived = false;
			ln->rs.kept1 = false;
			mutex_unlock(&ln->lock);
		}
	}
	mutex_unlock(&pos->lock);
	/* a host that comes to a stuck controller finds its port DOWN all the same */
	lcore_env_port_event(pos, present && !lcore_pos_stuck(pos));
	lcore_env_janitor_arm(pos, LCORE_JANITOR_FAST_MS);
}

void lcore_pos_destroy(struct lcore_pos *pos)
{
	struct lcore_lane *ln, *tmp;
	bool was;

	/* first: a suspicion raised below, or by another position of the controller, must not arm
	 * this position's slow work any more (the kernel cancelled it before this call) */
	lcore_pos_detach(pos);
	mutex_lock(&pos->lock);
	was = pos->present;
	pos->dead = true;
	pos->present = false;
	list_for_each_entry_safe(ln, tmp, &pos->lanes, node) {
		mutex_lock(&ln->lock);
		if (lcore_has_hw(ln)) {
			u32 pending = lcore_tx_pending(ln);

			WRITE_ONCE(ln->status->link_alive, 0);
			ln->status->reason = RDMANY_TB_END_HOST;
			if (ln->owner)
				lcore_env_lane_zap(ln, true);
			if (pending && !ln->lost)
				lcore_warn(pos, "lane %u: torn down over %u pending transmit descriptors: if this controller then stops sending, it needs the reset recipe",
					 ln->id, pending);
			lcore_stop_hw(ln, !ln->lost);
		}
		lcore_set_state(ln, RDMANY_TB_ST_DESTROYED);
		mutex_unlock(&ln->lock);
		if (!ln->owner) {
			list_del(&ln->node);
			lcore_lane_free(ln);
		}
	}
	mutex_unlock(&pos->lock);
	if (was)
		lcore_env_port_event(pos, false);
}

/* ---- claims ------------------------------------------------------------------------- */

static int lcore_claim_check(struct rdmany_tb_claim *rq)
{
	if (!rq->ring_size)
		rq->ring_size = RDMANY_TB_DEFAULT_RING;
	if (!rq->hop_out)
		rq->hop_out = RDMANY_TB_DEFAULT_HOP;
	if (!rq->hop_in)
		rq->hop_in = RDMANY_TB_DEFAULT_HOP;
	if (!rq->chunk_bytes)
		rq->chunk_bytes = RDMANY_TB_DEFAULT_CHUNK;
	if (!rq->tx_bytes)
		rq->tx_bytes = RDMANY_TB_DEFAULT_TX;
	if (!rq->rx_bytes)
		rq->rx_bytes = ((rq->ring_size * RDMANY_TB_FRAME + rq->chunk_bytes - 1) / rq->chunk_bytes) *
			       rq->chunk_bytes;
	if (rq->flags || rq->ring_size < 16 || rq->ring_size > 4096 || (rq->e2e & ~3u) ||
	    (rq->chunk_bytes & (rq->chunk_bytes - 1)) || rq->chunk_bytes < (64u << 10) ||
	    rq->chunk_bytes > (4u << 20) || rq->tx_bytes % rq->chunk_bytes || rq->rx_bytes % rq->chunk_bytes ||
	    rq->tx_bytes / rq->chunk_bytes > RDMANY_TB_MAX_CHUNKS ||
	    rq->rx_bytes / rq->chunk_bytes > RDMANY_TB_MAX_CHUNKS ||
	    rq->rx_bytes < rq->ring_size * RDMANY_TB_FRAME || rq->tx_bytes < 16 * RDMANY_TB_FRAME)
		return -EINVAL;
	return 0;
}

/* the span of a controller's end-to-end credit counts (13 bits) */
#define LCORE_E2E_SPAN	8192u

/* restart_tx at this position now: the module parameter where it forces it, else the position's */
static bool lcore_restart_on(const struct lcore_pos *pos)
{
	int force = READ_ONCE(lcore_restart_tx);

	return force < 0 ? READ_ONCE(pos->restart_tx) : force > 0;
}

/*
 * restart_tx, at the adoption of a kept lane: pos->lock and lane->lock held, the lane parked with
 * its paths toward its own peer and nobody owning it (no process can post on it or holds a mapping
 * of it). Returns 0, the transmit ring restarted or left as it was, or the back end's error (the
 * caller then tears the lane down).
 *
 * What it is for (the bench, on an AMD router): a transmit ring with end-to-end flow control that
 * outlives an exchange goes on counting the frames it has consumed, N, while a peer that made its
 * receive ring anew grants an absolute count that starts again from what it posts, G. The ring
 * sends only while (G - N) mod 8192 is below 4096: at 4096 or more the next exchange stalls at its
 * first frame, until this end's next credit sync. A ring enabled anew counts from 0, which is on
 * the sending side of a first grant.
 *
 * Applied only where every term is known:
 *   - the transmit ring has end-to-end flow control (e2e bit 0) and the back end can restart it;
 *   - nothing is pending on it (R2: no ring is stopped over pending descriptors);
 *   - every frame it consumed since its last enable was posted by the kernel (no process wrote
 *     its descriptors: tx_uncounted clear), so that N = tx_posted - tx_base - pending is exact;
 *   - G is the depth a new receive ring posts before its first grant: one descriptor less than
 *     its size (lcore_ring_put() keeps one empty), the peer's ring taken to be of this lane's size,
 *     as the two ends of a lane claim the same geometry;
 *   - (G - N) mod 8192 >= 4096.
 * Where a process wrote the transmit descriptors since the last enable (trust levels 1 and 2:
 * tx_uncounted), N is not known: the kernel's count misses that process's frames, and at level 2
 * it does not even see its doorbells. Such a ring is enabled anew whatever N was, on the other
 * conditions: a ring that counts from 0 is on the sending side of a new ring's first grant whatever
 * it counted before, so the restart can only remove a stall, and the operation itself does not
 * depend on the count (a drained ring stopped and started with its paths up, as at a known count).
 * Its count is then the kernel's again (tx_uncounted cleared) until a process takes the
 * descriptors over.
 * Whether the peer's receive ring is new is not known for sure here: it is taken from what the
 * peer said (below). Toward a peer that kept its own receive ring this G is not the peer's: the
 * decision may restart a ring that would not have stalled, or leave one that will. A restarted
 * ring is then like a new one, and on the bench a new transmit ring toward a kept receive ring was
 * never held.
 *
 * Where it applies: at the positions whose policy says so (pos->restart_tx, by controller: the
 * AMD routers), unless the module parameter restart_tx forces it on or off everywhere.
 *
 * What the peer said: the adoption comes when the new owner's queue pair is given its peer, before
 * that owner can hear the peer's hello, so the word used is the one a previous owner's provider
 * passed with HEARD (ln->peer_keeps_rx). A peer that said it keeps its receive ring across its
 * processes is met by its kept ring, whose count went on beside this one's: no restart, and one
 * line where the count is on the bad side. Nothing said since the peer's host came (cleared when
 * it goes) is taken as a new ring, which is right for a host's first lane after a link-up. A peer
 * that keeps its ring and does not say so (an older library) is met as above.
 */
static int lcore_tx_renew(struct lcore_lane *ln)
{
	const struct lcore_hw_ops *ops = ln->pos->ops;
	u32 pending, n, grant = 0, gap = 0;
	unsigned long flags;
	bool uncounted;
	int ret;

	if (!lcore_restart_on(ln->pos) || !ops->tx_restart || !(ln->e2e & 1) || !ln->rings_on ||
	    !ln->paths_on || ln->lost)
		return 0;
	pending = lcore_hw_tx_pending(ln, NULL);
	if (pending)
		return 0;
	spin_lock_irqsave(&ln->bell, flags);
	uncounted = ln->tx_uncounted;
	n = (u32)(ln->status->tx_posted - ln->tx_base) - pending;
	spin_unlock_irqrestore(&ln->bell, flags);
	if (!uncounted) {
		grant = ln->ring_size - 1;
		gap = (grant - n) % LCORE_E2E_SPAN;
		if (gap < LCORE_E2E_SPAN / 2)
			return 0;
	}
	if (ln->peer_keeps_rx && uncounted) {
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): adopted with its transmit ring as it is (restart_tx): a process wrote its transmit descriptors since its last enable, so its count of frames is not known, but the peer said it keeps its receive ring across its processes",
			ln->id, ln->hop_out, ln->hop_in);
		return 0;
	}
	if (ln->peer_keeps_rx) {
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): adopted with its transmit ring as it is (restart_tx): it had consumed %u frames since its last enable, and (%u - %u) mod 8192 = %u, 4096 or more, would stall the first exchange toward a peer with a new receive ring, but the peer said it keeps its receive ring across its processes",
			ln->id, ln->hop_out, ln->hop_in, n, grant, n % LCORE_E2E_SPAN, gap);
		return 0;
	}
	/* the orphans are accounted to now, the consumer where it stands, before it restarts */
	lcore_orphans_account(ln, false);
	ret = ops->tx_restart(ln);
	if (ret)
		return ret;
	spin_lock_irqsave(&ln->bell, flags);
	ln->ktx.head = 0;
	ln->ktx.tail = 0;
	ln->tx_base = ln->status->tx_posted;
	ln->tx_uncounted = false;	/* the kernel counts until a process takes over */
	spin_unlock_irqrestore(&ln->bell, flags);
	/*
	 * what compares with the consumer starts from the restarted ring: the orphans' accounting,
	 * the next stall look, and a stuck-controller watch's next snapshot (no suspicion's epoch
	 * is 0)
	 */
	ln->seen_tx_cons = 0;
	ln->stall_based = false;
	ln->watch_epoch = 0;
	if (uncounted)
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): adopted with its transmit ring enabled anew, paths kept (restart_tx): a process wrote its transmit descriptors since its last enable, so its count of frames is not known and the first exchange toward a peer with a new receive ring may stall; it counts from 0 again",
			ln->id, ln->hop_out, ln->hop_in);
	else
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): adopted with its transmit ring enabled anew, paths kept (restart_tx): it had consumed %u frames since its last enable, and (%u - %u) mod 8192 = %u, 4096 or more: the first exchange toward a peer with a new receive ring would stall; it counts from 0 again",
			ln->id, ln->hop_out, ln->hop_in, n, grant, n % LCORE_E2E_SPAN, gap);
	return 0;
}

int lcore_claim(struct lcore_pos *pos, const struct rdmany_tb_claim *rq_in, void *owner, bool fresh,
	      struct lcore_lane **out, bool *adopted)
{
	struct rdmany_tb_claim rq = *rq_in;
	struct lcore_lane *ln, *old = NULL;
	unsigned int count = 0, matches = 0;
	int ret;

	*out = NULL;
	*adopted = false;
	ret = lcore_claim_check(&rq);
	if (ret)
		return ret;
	mutex_lock(&pos->lock);
	ret = -ENETDOWN;
	if (!pos->present || pos->dead)
		goto out;
	/* a controller whose transmit side has stopped: nothing new on it until the recipe (its port is
	 * DOWN and the log said why, once) */
	if (lcore_pos_stuck(pos))
		goto out;
	ret = -EOPNOTSUPP;
	if (pos->max_hop_in < rq.hop_in || pos->max_hop_out < rq.hop_out)
		goto out;
	/* The invariant kept here: no two lanes of a position share an outgoing or an incoming hop. A
	 * claim that shares a hop with an existing lane never makes a new lane: it adopts that lane or
	 * is refused, and it is refused at once when it touches two lanes (one hop of each), where a
	 * fresh claim's teardown of one of them would otherwise leave the new lane beside the other.
	 * So a lane that matches both hops exactly is the only lane this test can match. */
	list_for_each_entry(ln, &pos->lanes, node) {
		count++;
		if (ln->hop_out == rq.hop_out || ln->hop_in == rq.hop_in) {
			old = ln;
			matches++;
		}
	}
	ret = -EBUSY;
	if (matches > 1)
		goto out;
	if (old) {
		/* a lane its peer left gets its paths here if the peer is back, so that a claim that
		 * comes right after the return finds it as any parked lane */
		mutex_lock(&old->lock);
		lcore_revive(old);
		lcore_left_say(old, lcore_tx_pending(old));
		mutex_unlock(&old->lock);
	}
	if (old && fresh && !old->owner && old->state == RDMANY_TB_ST_PARKED) {
		/* a fresh claim: no adoption. A drained lane goes (nothing pending: R2 holds) and a new one
		 * is made; one with frames pending stays, and the claim is refused. */
		u32 pending;

		mutex_lock(&old->lock);
		pending = lcore_tx_pending(old);
		if (!pending)
			lcore_stop_hw(old, !old->lost);
		mutex_unlock(&old->lock);
		if (pending) {
			lcore_warn(pos, "lane %u is parked with %u transmit descriptors pending: a claim of its wire hops is refused",
				 old->id, pending);
			ret = -EBUSY;
			goto out;
		}
		list_del(&old->node);
		lcore_lane_free(old);
		old = NULL;
		count--;
	}
	if (old) {
		/* R3: a lane left by a previous owner is taken over as it is, if it is the same lane */
		ret = -EBUSY;
		mutex_lock(&old->lock);
		if (!old->owner && old->state == RDMANY_TB_ST_PARKED && !old->lost &&
		    old->hop_out == rq.hop_out && old->hop_in == rq.hop_in && old->ring_size == rq.ring_size &&
		    old->e2e == rq.e2e && old->chunk_bytes == rq.chunk_bytes &&
		    old->tx_chunks == rq.tx_bytes / rq.chunk_bytes &&
		    old->rx_chunks == rq.rx_bytes / rq.chunk_bytes) {
			unsigned long flags;

			/* before the new owner can post: its indexes start from the ring now */
			ret = lcore_tx_renew(old);
			if (ret) {
				lcore_warn(pos,
					 "lane %u (wire hops %u out %u in): its transmit ring could not be enabled anew at its adoption (restart_tx): %d; nothing was pending: torn down, and the claim is refused",
					 old->id, old->hop_out, old->hop_in, ret);
				lcore_stop_hw(old, true);
				mutex_unlock(&old->lock);
				list_del(&old->node);
				lcore_lane_free(old);
				goto out;
			}
			/* What came in while nobody owned the lane says nothing about now (the other end
			 * may have gone since): it is given back like everything the sink saw, and only
			 * a frame that arrives from here on lets this end speak. */
			spin_lock_irqsave(&old->bell, flags);
			if (old->rings_on)
				lcore_sink_pass(old);
			old->heard = false;
			spin_unlock_irqrestore(&old->bell, flags);
			old->owner = owner;
			old->status->reason = 0;
			/* an owner's lane: its stall is watched from here on (lcore_stall_look()) */
			old->rs.revived = false;
			old->rs.kept1 = false;
			/* a lane that is not lost talks to the host cabled now (a revived one was tied
			 * only to its own): the new owner's peer from here on */
			memcpy(old->peer_uuid, pos->remote_uuid, 16);
			old->other_said = false;
			lcore_set_state(old, RDMANY_TB_ST_QUIET);
			WRITE_ONCE(old->status->link_alive, 1);
			*out = old;
			*adopted = true;
			ret = 0;
		} else if (!old->owner && old->state == RDMANY_TB_ST_PARKED && old->lost) {
			/* a lane that cannot be adopted because its peer went: say why */
			char next[160];
			const char *why;

			if (!pos->revive) {
				why = "this position does not enable a lost lane's paths again (policy revive)";
				lcore_lost_fate(old, next, sizeof(next));
			} else if (!lcore_same_peer(old)) {
				why = "the host cabled here now is not the one it talks to";
				lcore_lost_fate(old, next, sizeof(next));
			} else {
				why = "its paths could not be enabled again";
				snprintf(next, sizeof(next), "this is tried again every %u ms (last failure %d)",
					 LCORE_JANITOR_SLOW_MS, old->back_err);
			}
			lcore_warn(pos, "lane %u (wire hops %u out %u in), parked since its peer went with %u transmit descriptors pending, cannot be adopted: %s, and %s. A claim of its wire hops is refused",
				 old->id, old->hop_out, old->hop_in, lcore_tx_pending(old), why, next);
		}
		mutex_unlock(&old->lock);
		goto out;
	}
	ret = -ENOSPC;
	if (count >= RDMANY_TB_MAX_LANES)
		goto out;
	ret = -ENOMEM;
	ln = kzalloc(sizeof(*ln), GFP_KERNEL);
	if (!ln)
		goto out;
	ln->status = lcore_env_page_alloc();
	if (!ln->status) {
		kfree(ln);
		goto out;
	}
	mutex_init(&ln->lock);
	spin_lock_init(&ln->bell);
	INIT_LIST_HEAD(&ln->orphans);
	ln->pos = pos;
	ln->id = lcore_env_lane_id_get();
	ln->owner = owner;
	ln->ring_size = rq.ring_size;
	ln->e2e = rq.e2e;
	ln->hop_out = rq.hop_out;
	ln->hop_in = rq.hop_in;
	ln->chunk_bytes = rq.chunk_bytes;
	ln->tx_chunks = rq.tx_bytes / rq.chunk_bytes;
	ln->rx_chunks = rq.rx_bytes / rq.chunk_bytes;
	ln->tx_slots = rq.tx_bytes / RDMANY_TB_FRAME;
	ln->rx_slots = rq.rx_bytes / RDMANY_TB_FRAME;
	ln->status->abi = RDMANY_TB_UVERBS_ABI_VERSION;
	memcpy(ln->peer_uuid, pos->remote_uuid, 16);	/* the host its frames are for */
	ret = ln->id ? pos->ops->lane_alloc(ln) : -ENOSPC;
	if (ret) {
		if (ln->id)
			lcore_env_lane_id_put(ln->id);
		lcore_env_page_free(ln->status);
		kfree(ln);
		goto out;
	}
	lcore_set_state(ln, RDMANY_TB_ST_SETUP);
	list_add_tail(&ln->node, &pos->lanes);
	*out = ln;
	ret = 0;
out:
	mutex_unlock(&pos->lock);
	return ret;
}

int lcore_start(struct lcore_lane *ln)
{
	unsigned long flags;
	int ret = 0;
	u32 w;

	mutex_lock(&ln->lock);
	/*
	 * nor on a lane the automatic reset has ended for its owner (lcore_reset_tell()): its
	 * link_alive must stay cleared until the unbind ends it
	 */
	if (ln->lost || !lcore_has_hw(ln) || ln->status->reason == RDMANY_TB_END_RESET) {
		ret = -ENETDOWN;
	} else if (ln->state == RDMANY_TB_ST_SETUP) {
		ret = ln->pos->ops->rings_start(ln);
		if (!ret) {
			spin_lock_irqsave(&ln->bell, flags);
			/* where a process that writes the descriptors starts (R4) */
			w = ln->pos->ops->idx_read(ln, false);
			ln->rx_sw_start = (w & 0xFFFF) % ln->ring_size;
			ln->rings_on = true;
			spin_unlock_irqrestore(&ln->bell, flags);
			lcore_set_state(ln, RDMANY_TB_ST_RINGS);
			WRITE_ONCE(ln->status->link_alive, 1);
			lcore_watch_start(ln);
		}
	}				/* an adopted lane runs already */
	mutex_unlock(&ln->lock);
	return ret;
}

/*
 * bell held, a fresh lane whose rings run (RINGS): what it lacks before its paths may be enabled
 * (R4), or NULL. A frame that comes in while the receive ring has no descriptor has nowhere to
 * land: it is dropped, unless end-to-end flow control holds it at the peer. So a fresh lane's
 * receive descriptors come before its paths, whoever writes them, whatever order the back end or
 * the caller would keep otherwise: every caller goes through here.
 *
 * At trust level 0 the kernel posts them and counts them (rx_posted; nothing is posted before the
 * rings run). At levels 1 and 2 the process writes them and moves the ring's software index, bits
 * 15:0 of the receive index word, which only software writes (lcore_ring_put(), lcore_kick(), a
 * mapped doorbell): it must differ from its value when the rings started.
 */
static const char *lcore_rx_missing(struct lcore_lane *ln)
{
	u32 w;

	if (!(ln->unlock & RDMANY_TB_UNLOCKED_DESC))
		return ln->status->rx_posted ? NULL : "no receive descriptor has been posted";
	w = ln->pos->ops->idx_read(ln, false);
	if ((w & 0xFFFF) % ln->ring_size == ln->rx_sw_start)
		return "the receive ring's index, which the process writes, has not moved";
	return NULL;
}

int lcore_paths(struct lcore_lane *ln)
{
	const char *missing;
	unsigned long flags;
	int ret = 0;

	mutex_lock(&ln->lock);
	if (ln->lost || !lcore_has_hw(ln)) {
		ret = -ENETDOWN;
	} else if (ln->state == RDMANY_TB_ST_SETUP) {
		ret = -EINVAL;
	} else if (ln->state == RDMANY_TB_ST_RINGS) {
		/*
		 * Nothing heard: QUIET begins here, before the enable, under the bell that
		 * lcore_reap() sets `heard` under. A frame can land as soon as the paths are up, and
		 * a post or HEARD on another CPU may reap it before paths_on() returns: it counts
		 * (the lane is promoted at its next promotion point). Nothing can have come in
		 * before, with no path, so a refusal or a failed enable leaves the lane as it was.
		 */
		spin_lock_irqsave(&ln->bell, flags);
		missing = lcore_rx_missing(ln);
		ln->heard = false;
		spin_unlock_irqrestore(&ln->bell, flags);
		/*
		 * Not now (R4): the same call succeeds once the receive ring has a descriptor. Said
		 * once per lane: a caller that only asks again is not told again.
		 */
		if (missing && !ln->unposted_said) {
			ln->unposted_said = true;
			lcore_warn(ln->pos,
				 "lane %u (wire hops %u out %u in): its paths are refused: %s since its rings started; the receive descriptors must be posted before the paths",
				 ln->id, ln->hop_out, ln->hop_in, missing);
		}
		/* last, so that the receive ring has its descriptors before a frame can arrive */
		ret = missing ? -EAGAIN : ln->pos->ops->paths_on(ln);
		if (!ret) {
			ln->paths_on = true;
			lcore_set_state(ln, RDMANY_TB_ST_QUIET);
			/*
			 * its transmit side is looked at from now on (lcore_stall_look()); an adopted
			 * lane was parked, and the janitor never stops while a lane is parked
			 */
			if (READ_ONCE(lcore_stall_ms))
				lcore_env_janitor_arm(ln->pos, LCORE_JANITOR_FAST_MS);
		}
	}				/* an adopted lane has its paths */
	mutex_unlock(&ln->lock);
	return ret;
}

/* ---- the automatic reset ------------------------------------------------------------------ */

/*
 * What it is for (the bench, on an AMD router): after a teardown over pending transmit
 * descriptors, this module's or the stock connection manager's at a peer's departure, the
 * router's transmit side stays stuck or its control path wedged until the reset recipe: the stock
 * driver unbound from the PCI function, the function's reset, the driver bound again. The user
 * approved that the module runs it itself when its own readings say the router is stuck, under a
 * policy, off by default (pos->auto_reset: 0 off, 1 asked for, 2 run).
 *
 * The readings that ask, each once per episode, where the position's policy is 1 or 2
 * (lcore_reset_look(), lcore_ctl_verdict(); lcore_reset_ask() keeps the first one, wakes the reset work
 * and says nothing):
 *   STUCK     the stuck verdict;
 *   STALL     a live stall verdict that has lasted LCORE_RESET_STALL_MS, two of this end's credit
 *             syncs, which clear the ordinary stall;
 *   REVIVED   a lane its peer left with frames pending, revived for that same peer, whose frames
 *             have not all left LCORE_RESET_REVIVED_MS after the revival, the peer's frames having
 *             arrived since (the bench's pull 2: frames in bursts, one stuck);
 *   KEEP_ONE  a lane keep_one would have torn down, parked with frames pending, still holding
 *             some LCORE_RESET_KEEP_ONE_MS later (keep_one's residual case);
 *   DEPARTED  a parked lane whose peer went with frames pending, its host not found again within
 *             LCORE_RESET_LOST_MS (the bench's pull 3: the router did not see the host return until
 *             this module's lane let go). Whether the cable's adapter is up is known to the stock
 *             driver alone; the reset work reads instead whether the host interface's control
 *             ring stands still with frames pending (a router that no longer answers its
 *             connection manager), and does nothing for a host that is merely away.
 * A lane waiting for a peer that is not heard is never a reading: it is the ordinary case.
 *
 * The reset work (lcore_ctl_reset_step(), the environment's own work item; no lock of the core's is
 * held while it calls the back end):
 *   1. it decides. Refused, with one line: no position of this module attached to the
 *      controller; the lowest policy among its positions 0; the back end may not reset it (not a
 *      PCI function bound to the stock driver); its mark set (once per mark); a process's pinned
 *      pages under a descriptor of any of its lanes (orphans); within LCORE_RESET_RATE_MS of its
 *      last reset (and then it is stopped: the mark) or of its last request;
 *   2. a departure: the control ring is watched for LCORE_RESET_CTL_MS, and nothing is done unless
 *      its transmit side stands still with frames pending;
 *   3. policy 1: the request goes out (a uevent on the RDMA device) with one line, nothing more;
 *   4. policy 2: the attempt begins, and the controller is stopped while it runs (ports DOWN, new
 *      lanes refused, and new contexts while its devices are emptied);
 *   5. a departure, the lighter first step: the lanes of the controller whose peer went with
 *      frames pending have their rings stopped (an exception to R2, here only, with no pinned
 *      page under them), and the host is awaited. Found again: the attempt ends there. Not found
 *      within LCORE_RESET_LIGHT_MS while the control ring still stands: on to 6. The control ring
 *      sending again: the host is awaited up to LCORE_RESET_LIGHT_MAX_MS, and the attempt ends
 *      without a reset;
 *   6. every lane of its positions whose link had not ended ends for its owner (lcore_reset_tell():
 *      link_alive cleared, reason RDMANY_TB_END_RESET), so that the processes that poll their
 *      status page stop at once; then the users of the controller's RDMA devices are awaited
 *      LCORE_RESET_USERS_MS (they stop at the port's DOWN under the default lost-link policy), since
 *      the unbind waits for each; some still there, or pinned pages under a descriptor then, and it
 *      gives up;
 *   7. unbind, reset, bind, each said; a failed reset is followed by the bind all the same, so
 *      that the function keeps its driver;
 *   8. the peer is awaited LCORE_RESET_BACK_MS for the closing line.
 * One attempt: a failure, or a give-up once the attempt began, leaves the controller stopped (the
 * mark) until root clears it (lcore_pos_reset_clear()) or the module is reloaded. A success leaves
 * no mark, but no reset runs again within LCORE_RESET_RATE_MS of its start.
 */

static const char *const lcore_read_tag[] = { "stuck", "stall", "revived", "keep_one", "departure" };
static const char *const lcore_reset_state_name[] = {
	"idle", "asked", "users", "back", "control_watch", "light"
};

/* how the lines name a controller: a PCI function's address is a host interface's */
static const char *lcore_ctl_pre(const struct lcore_ctl *ctl)
{
	return ctl->pci ? "host interface " : "";
}

/* the manual recipe, as the stuck verdict gives it */
static const char *lcore_recipe(const struct lcore_ctl *ctl, char *buf, size_t len)
{
	if (ctl->pci)
		snprintf(buf, len,
			 "The manual recipe, as root, once no process uses its devices: (1) rmmod rdmany_tb; (2) echo %s > /sys/bus/pci/drivers/thunderbolt/unbind; (3) echo 1 > /sys/bus/pci/devices/%s/reset; (4) echo %s > /sys/bus/pci/drivers/thunderbolt/bind; (5) load rdmany_tb again",
			 ctl->name, ctl->name, ctl->name);
	else
		snprintf(buf, len,
			 "The manual recipe, as root, once no process uses its devices: (1) rmmod rdmany_tb; (2) load rdmany_tb again (a software cable: there is no function to reset)");
	return buf;
}

/*
 * Any lock of the core's may be held (ctl->lock is taken here): a reading asks for the reset of
 * the position's controller. Where the position's policy asks for it and nothing else is asked or
 * running for that controller, the reading is kept and the reset work woken; else nothing, and no
 * line.
 */
static void lcore_reset_ask(struct lcore_pos *pos, u32 kind, const char *why)
{
	struct lcore_ctl *ctl = pos->ctl;
	bool arm = false;

	if (!ctl || !ctl->ops || !READ_ONCE(pos->auto_reset))
		return;
	mutex_lock(&ctl->lock);
	if (ctl->reset.state == LCORE_RESET_IDLE) {
		WRITE_ONCE(ctl->reset.state, LCORE_RESET_ASKED);
		ctl->reset.kind = kind;
		ctl->reset.pos = pos;
		ctl->reset.since = lcore_env_now_ms();
		snprintf(ctl->reset.why, sizeof(ctl->reset.why), "%s", why);
		arm = true;
	}
	mutex_unlock(&ctl->lock);
	if (arm)
		lcore_env_reset_arm(ctl, 0);
}

/* pos->lock and lane->lock held, from the janitor: the lane's readings for the automatic reset */
static void lcore_reset_look(struct lcore_lane *ln, u64 now)
{
	struct lcore_pos *pos = ln->pos;
	char why[LCORE_RESET_WHY];
	u32 pending;

	if (!READ_ONCE(pos->auto_reset) || !pos->ctl || !pos->ctl->ops || !ln->rings_on)
		return;
	pending = lcore_hw_tx_pending(ln, NULL);
	if (ln->stalled && !ln->rs.stall_asked && now - ln->stall_from >= LCORE_RESET_STALL_MS) {
		ln->rs.stall_asked = true;
		snprintf(why, sizeof(why),
			 "lane %u's transmit side has stood stalled toward a live peer for %llu ms, beyond two credit-sync periods (%u ms)",
			 ln->id, now - ln->stall_from, LCORE_RESET_STALL_MS);
		lcore_reset_ask(pos, LCORE_READ_STALL, why);
	}
	/* watched while it is parked toward its own peer with frames pending, until they leave */
	if (ln->rs.revived && (ln->owner || ln->lost || !pending))
		ln->rs.revived = false;
	if (ln->rs.revived && now - ln->rs.revived_at >= LCORE_RESET_REVIVED_MS &&
	    ln->status->sunk != ln->rs.revived_sunk) {
		ln->rs.revived = false;
		snprintf(why, sizeof(why),
			 "lane %u's %u transmit descriptors pending when its peer came back have not all left within %u ms (%u still pending), the peer's frames having arrived since",
			 ln->id, ln->rs.revived_pending, LCORE_RESET_REVIVED_MS, pending);
		lcore_reset_ask(pos, LCORE_READ_REVIVED, why);
	}
	if (ln->rs.kept1 && (ln->owner || ln->lost || !pending))
		ln->rs.kept1 = false;
	if (ln->rs.kept1 && now - ln->rs.kept1_at >= LCORE_RESET_KEEP_ONE_MS) {
		ln->rs.kept1 = false;
		snprintf(why, sizeof(why),
			 "lane %u, parked by keep_one with transmit descriptors pending toward a peer that has not said it keeps its receive ring, still holds %u of them %llu ms later",
			 ln->id, pending, now - ln->rs.kept1_at);
		lcore_reset_ask(pos, LCORE_READ_KEEP_ONE, why);
	}
	if (ln->lost && !ln->owner && ln->state == RDMANY_TB_ST_PARKED && pending &&
	    !ln->rs.lost_asked && !(pos->present && lcore_same_peer(ln)) &&
	    now - ln->lost_at >= LCORE_RESET_LOST_MS) {
		ln->rs.lost_asked = true;
		snprintf(why, sizeof(why),
			 "lane %u's peer went %llu ms ago with %u transmit descriptors pending and has not been found again",
			 ln->id, now - ln->lost_at, pending);
		lcore_reset_ask(pos, LCORE_READ_DEPARTED, why);
	}
}

/*
 * The positions attached to the controller now, at most LCORE_CTL_SNAP of them (LCORE_CTL_SNAP + 1:
 * more). A position stays in memory as long as its controller does (struct lcore_reset.pos), so the
 * pointers can be followed once ctl->lock is let go, the position's own lock taken: one detached
 * since then is dead and holds no lane.
 */
static unsigned int lcore_ctl_snap(struct lcore_ctl *ctl, struct lcore_pos **snap)
{
	struct lcore_pos *p;
	unsigned int n = 0;

	mutex_lock(&ctl->lock);
	list_for_each_entry(p, &ctl->positions, ctl_node) {
		if (n == LCORE_CTL_SNAP) {
			n++;
			break;
		}
		snap[n++] = p;
	}
	mutex_unlock(&ctl->lock);
	return n;
}

/* what the reset work weighs, over the controller's positions (no lock held) */
struct lcore_census {
	unsigned int npos;		/* positions attached (LCORE_CTL_SNAP + 1: more) */
	u32 level;			/* the lowest policy among them */
	struct lcore_pos *low;		/* one with it */
	unsigned int users;		/* processes that hold their front ends open */
	unsigned int orphans;		/* pinned regions kept under their lanes' descriptors */
	unsigned int orphan_lane;	/* the first lane that keeps some */
	struct lcore_pos *orphan_pos;	/* and its position */
};

static void lcore_census(struct lcore_ctl *ctl, struct lcore_census *c, struct lcore_pos **snap)
{
	unsigned int i;

	memset(c, 0, sizeof(*c));
	c->npos = lcore_ctl_snap(ctl, snap);
	for (i = 0; i < c->npos && i < LCORE_CTL_SNAP; i++) {
		struct lcore_pos *p = snap[i];
		u32 level = READ_ONCE(p->auto_reset);
		struct lcore_lane *ln;

		if (!c->low || level < c->level) {
			c->level = level;
			c->low = p;
		}
		mutex_lock(&p->lock);
		list_for_each_entry(ln, &p->lanes, node) {
			mutex_lock(&ln->lock);
			if (ln->norphans && !c->orphans) {
				c->orphan_lane = ln->id;
				c->orphan_pos = p;
			}
			c->orphans += ln->norphans;
			mutex_unlock(&ln->lock);
		}
		mutex_unlock(&p->lock);
		c->users += lcore_env_users(p);
	}
}

/* ctl->lock held: every position of the controller is told its port's state now */
static void lcore_ctl_ports(struct lcore_ctl *ctl)
{
	struct lcore_pos *p;

	list_for_each_entry(p, &ctl->positions, ctl_node)
		lcore_env_port_event(p, READ_ONCE(p->present) && !lcore_pos_stuck(p));
}

static void lcore_reset_state(struct lcore_ctl *ctl, u32 state, u64 now)
{
	mutex_lock(&ctl->lock);
	WRITE_ONCE(ctl->reset.state, state);
	ctl->reset.since = now;
	mutex_unlock(&ctl->lock);
}

/*
 * The attempt ends. `failed`: the controller stays stopped (the mark) until root clears it or the
 * module is reloaded; else its ports follow its hosts again.
 */
static void lcore_reset_close(struct lcore_ctl *ctl, bool failed)
{
	mutex_lock(&ctl->lock);
	WRITE_ONCE(ctl->reset.run, false);
	if (failed) {
		WRITE_ONCE(ctl->reset.mark, true);
		ctl->reset.mark_said = false;
	} else {
		lcore_ctl_ports(ctl);
	}
	WRITE_ONCE(ctl->reset.state, LCORE_RESET_IDLE);
	ctl->reset.since = lcore_env_now_ms();
	mutex_unlock(&ctl->lock);
}

/* the host the attempt is for (that of the position whose reading asked) is there */
static bool lcore_reset_host_back(struct lcore_pos *p)
{
	bool back;

	mutex_lock(&p->lock);
	back = p->present && !p->dead;
	mutex_unlock(&p->lock);
	return back;
}

/*
 * One look at the control ring's transmit side: 1, it has stood still with frames pending for
 * LCORE_RESET_CTL_MS; 0, it stands, not yet for so long; -1, it holds nothing, has just moved, or
 * cannot be read.
 */
static int lcore_reset_ctl_look(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_reset *r = &ctl->reset;
	u32 w, cons;

	if (!ctl->ops->ctl_tx_word || !ctl->ops->ctl_tx_word(ctl, &w) ||
	    (w >> 16) == (w & 0xFFFF)) {
		r->cr_on = false;
		return -1;
	}
	cons = w & 0xFFFF;
	if (r->cr_on && cons == r->cr_cons)
		return now - r->cr_since >= LCORE_RESET_CTL_MS ? 1 : 0;
	if (r->cr_on) {
		/* its consumer moved: it sends; a new watch begins from here */
		r->cr_cons = cons;
		r->cr_since = now;
		return -1;
	}
	r->cr_on = true;
	r->cr_cons = cons;
	r->cr_since = now;
	return 0;
}

/*
 * The lighter first step, at one of the controller's positions: its lanes whose peer went with
 * frames pending have their rings stopped over them (an exception to R2, allowed here only), and
 * those nobody owns go. The connection manager took their paths when the peer went. Returns the
 * lanes stopped.
 */
static unsigned int lcore_reset_light_stop(struct lcore_pos *p, u64 now)
{
	struct lcore_lane *ln, *tmp;
	unsigned int n = 0;

	mutex_lock(&p->lock);
	list_for_each_entry_safe(ln, tmp, &p->lanes, node) {
		bool gone = false;
		u32 pending;

		mutex_lock(&ln->lock);
		pending = lcore_tx_pending(ln);
		if (ln->lost && lcore_has_hw(ln) && pending && ln->norphans) {
			lcore_warn(p,
				 "lane %u (wire hops %u out %u in): left as it is by the automatic reset's lighter first step: %u regions of a process's pinned pages are under its descriptors",
				 ln->id, ln->hop_out, ln->hop_in, ln->norphans);
		} else if (ln->lost && lcore_has_hw(ln) && pending) {
			p->lost_dropped += pending;
			lcore_warn(p,
				 "lane %u (wire hops %u out %u in): its rings stop over %u pending transmit descriptors, dropped, by the automatic reset's lighter first step: its peer went %llu ms ago and has not been found again",
				 ln->id, ln->hop_out, ln->hop_in, pending, now - ln->lost_at);
			if (ln->owner)
				lcore_env_lane_zap(ln, true);
			lcore_stop_hw(ln, false);
			gone = !ln->owner;
			n++;
		}
		mutex_unlock(&ln->lock);
		if (gone) {
			list_del(&ln->node);
			lcore_lane_free(ln);
		}
	}
	mutex_unlock(&p->lock);
	return n;
}

/*
 * Policy 2, an attempt that goes on to the users' wait (lcore_reset_act(), lcore_reset_light()), the
 * controller stopped already (reset.run: no claim, no adoption): every lane of its positions whose
 * link had not ended ends for its owner, as at its peer's departure, with a reason of its own:
 * link_alive cleared first, then RDMANY_TB_END_RESET. A process that polls its status page (the
 * engine reads link_alive before every doorbell and at every poll) gives the link up at once and
 * closes the device, which is what the users' wait awaits: on the bench they left only by their
 * own peer wait. Nothing else of a lane changes: rings, paths and pending frames stay as they are
 * until the unbind ends the positions (R2 holds until then), and a lane whose link had ended
 * already (released, its peer gone, torn down by root) keeps its first reason. A claim that took
 * the position's lock before this did is in the list and is told; one after is refused (reset.run
 * is set before). Nothing of the core's held, as for the rest of the reset work: ctl->lock alone
 * for the snapshot, then pos->lock and lane->lock.
 */
static void lcore_reset_tell(struct lcore_ctl *ctl)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP];
	unsigned int n = lcore_ctl_snap(ctl, snap), i, told = 0;

	for (i = 0; i < n && i < LCORE_CTL_SNAP; i++) {
		struct lcore_pos *p = snap[i];
		struct lcore_lane *ln;

		mutex_lock(&p->lock);
		list_for_each_entry(ln, &p->lanes, node) {
			mutex_lock(&ln->lock);
			WRITE_ONCE(ln->status->link_alive, 0);
			if (!ln->status->reason) {
				ln->status->reason = RDMANY_TB_END_RESET;
				told++;
			}
			mutex_unlock(&ln->lock);
		}
		mutex_unlock(&p->lock);
	}
	lcore_log(ctl->reset.pos,
		"auto reset of %s%s: the links of %u lanes of its positions end for their owners (link_alive 0, reason RDMANY_TB_END_RESET), so that the processes that drive them stop before the unbind; rings and paths stay as they are until then",
		lcore_ctl_pre(ctl), ctl->name, told);
}

static unsigned int lcore_reset_users(struct lcore_ctl *ctl, u64 now);

static void lcore_reset_begin(struct lcore_ctl *ctl, u64 now)
{
	mutex_lock(&ctl->lock);
	WRITE_ONCE(ctl->reset.run, true);
	ctl->reset.start = now;
	ctl->reset.users_said = false;
	ctl->reset.users_seen = 0;
	ctl->reset.light_lanes = 0;
	lcore_ctl_ports(ctl);
	mutex_unlock(&ctl->lock);
	lcore_warn(ctl->reset.pos,
		 "auto reset of %s%s begins (auto_reset=2) because %s: its ports are reported DOWN and new lanes are refused until it ends",
		 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why);
}

/* policy 2, a departure: the lighter first step */
static unsigned int lcore_reset_light_begin(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP];
	unsigned int n = lcore_ctl_snap(ctl, snap), i, stopped = 0;

	for (i = 0; i < n && i < LCORE_CTL_SNAP; i++)
		stopped += lcore_reset_light_stop(snap[i], now);
	ctl->reset.light_lanes = stopped;
	ctl->reset.cr_on = false;
	lcore_log(ctl->reset.pos,
		"auto reset of %s%s, its lighter first step: the rings of %u lanes whose peer went with frames pending are stopped; the host is awaited up to %u ms before the function is reset, as long as its control ring still stands with frames pending",
		lcore_ctl_pre(ctl), ctl->name, stopped, LCORE_RESET_LIGHT_MS);
	lcore_reset_state(ctl, LCORE_RESET_LIGHT, now);
	return LCORE_RESET_POLL_MS;
}

/* the decision taken: policy 1 asks, policy 2 begins */
static unsigned int lcore_reset_act(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *rp = ctl->reset.pos;
	char dev[32];
	bool sent;

	if (ctl->reset.level == 1) {
		sent = lcore_env_reset_uevent(rp, ctl->name, lcore_read_tag[ctl->reset.kind], dev,
					    sizeof(dev));
		mutex_lock(&ctl->lock);
		ctl->reset.asked = now;
		ctl->reset.asked_ever = true;
		mutex_unlock(&ctl->lock);
		if (sent)
			lcore_warn(rp,
				 "auto reset of %s%s asked for (auto_reset=1) because %s: the uevent RDMANY_RESET_REQUEST=%s RDMANY_RESET_READING=%s went out on %s; this module does nothing more about it",
				 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, ctl->name,
				 lcore_read_tag[ctl->reset.kind], dev);
		else
			lcore_warn(rp,
				 "auto reset of %s%s asked for (auto_reset=1) because %s, but the position has no RDMA device to send the uevent on; this module does nothing more about it",
				 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why);
		lcore_reset_state(ctl, LCORE_RESET_IDLE, now);
		return 0;
	}
	lcore_reset_begin(ctl, now);
	if (ctl->reset.kind == LCORE_READ_DEPARTED)
		return lcore_reset_light_begin(ctl, now);
	lcore_reset_tell(ctl);
	lcore_reset_state(ctl, LCORE_RESET_USERS, now);
	return lcore_reset_users(ctl, now);
}

static unsigned int lcore_reset_decide(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP], *rp = ctl->reset.pos;
	const char *pre = lcore_ctl_pre(ctl);
	bool mark, said, stop = false, asked_ever;
	char why[96], recipe[400];
	u64 since_reset = 0, since_asked;
	struct lcore_census c;
	int ret;

	lcore_census(ctl, &c, snap);
	if (!c.npos) {
		lcore_log(rp,
			"auto reset of %s%s not run (%s): no position of this module is attached to it any more",
			pre, ctl->name, ctl->reset.why);
		goto idle;
	}
	if (c.npos > LCORE_CTL_SNAP) {
		lcore_warn(rp,
			 "auto reset of %s%s refused (%s): it has more than %u positions of this module",
			 pre, ctl->name, ctl->reset.why, LCORE_CTL_SNAP);
		goto idle;
	}
	if (!c.level) {
		lcore_log(rp, "auto reset of %s%s not run (%s): its position %s has auto_reset 0",
			pre, ctl->name, ctl->reset.why, c.low->where);
		goto idle;
	}
	ret = ctl->ops->may_reset(ctl, why, sizeof(why));
	if (ret) {
		lcore_warn(rp, "auto reset of %s%s refused (%s): %s (%d)",
			 pre, ctl->name, ctl->reset.why, why, ret);
		goto idle;
	}
	mutex_lock(&ctl->lock);
	mark = ctl->reset.mark;
	said = ctl->reset.mark_said;
	if (mark)
		ctl->reset.mark_said = true;
	if (ctl->reset.reset_ever)
		since_reset = now - ctl->reset.last;
	/* a second reading too soon after a reset: the controller is stopped, as after a failure */
	if (!mark && !c.orphans && c.level == 2 && ctl->reset.reset_ever &&
	    since_reset < LCORE_RESET_RATE_MS) {
		WRITE_ONCE(ctl->reset.mark, true);
		ctl->reset.mark_said = true;
		lcore_ctl_ports(ctl);
		stop = true;
	}
	asked_ever = ctl->reset.asked_ever;
	since_asked = now - ctl->reset.asked;
	ctl->reset.level = c.level;
	mutex_unlock(&ctl->lock);
	if (mark) {
		if (!said)
			lcore_warn(rp,
				 "auto reset of %s%s refused (%s): an earlier automatic reset of it failed, gave up or came too soon, and it stays stopped (ports DOWN, new lanes refused) until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. %s",
				 pre, ctl->name, ctl->reset.why,
				 lcore_recipe(ctl, recipe, sizeof(recipe)));
		goto idle;
	}
	if (c.orphans) {
		lcore_warn(rp,
			 "auto reset of %s%s refused (%s): %u regions of a process's pinned pages are still under descriptors of its lanes (lane %u of %s first; orphans in the devices' lanes attribute), and a reset under a process's own pages is not one this module runs. %s",
			 pre, ctl->name, ctl->reset.why, c.orphans, c.orphan_lane,
			 c.orphan_pos->where, lcore_recipe(ctl, recipe, sizeof(recipe)));
		goto idle;
	}
	if (stop) {
		lcore_warn(rp,
			 "auto reset of %s%s refused (%s): its last reset began %llu ms ago, and at most one runs per function per %u ms. Its ports are reported DOWN and new lanes are refused until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. %s",
			 pre, ctl->name, ctl->reset.why, since_reset, LCORE_RESET_RATE_MS,
			 lcore_recipe(ctl, recipe, sizeof(recipe)));
		goto idle;
	}
	if (c.level == 1 && asked_ever && since_asked < LCORE_RESET_RATE_MS) {
		lcore_log(rp,
			"auto reset of %s%s not asked for again (%s): a request went out %llu ms ago, and at most one goes out per function per %u ms",
			pre, ctl->name, ctl->reset.why, since_asked, LCORE_RESET_RATE_MS);
		goto idle;
	}
	if (ctl->reset.kind == LCORE_READ_DEPARTED) {
		ctl->reset.cr_on = false;
		lcore_reset_state(ctl, LCORE_RESET_CTLWATCH, now);
		return LCORE_RESET_POLL_MS;
	}
	return lcore_reset_act(ctl, now);
idle:
	lcore_reset_state(ctl, LCORE_RESET_IDLE, now);
	return 0;
}

/* a departure: does the control ring's transmit side stand still with frames pending? */
static unsigned int lcore_reset_ctlwatch(struct lcore_ctl *ctl, u64 now)
{
	int seen = lcore_reset_ctl_look(ctl, now);

	if (!seen)
		return LCORE_RESET_POLL_MS;
	if (seen < 0) {
		lcore_log(ctl->reset.pos,
			"auto reset of %s%s not run (%s): its control ring does not stand still with frames pending (it sends, holds nothing, or cannot be read now), so the host is taken to be away, not the router stuck; nothing is done",
			lcore_ctl_pre(ctl), ctl->name, ctl->reset.why);
		lcore_reset_state(ctl, LCORE_RESET_IDLE, now);
		return 0;
	}
	return lcore_reset_act(ctl, now);
}

/* the lighter first step ran: is the host back, and does the router answer? */
static unsigned int lcore_reset_light(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *rp = ctl->reset.pos;
	u64 waited = now - ctl->reset.since;
	int seen;

	if (lcore_reset_host_back(rp)) {
		lcore_warn(rp,
			 "%s%s was helped by this module (auto_reset=2) because %s: its lighter first step stopped the rings of %u lanes whose peer went with frames pending, and the host was found again %llu ms later; no reset was needed",
			 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, ctl->reset.light_lanes,
			 waited);
		lcore_reset_close(ctl, false);
		return 0;
	}
	seen = lcore_reset_ctl_look(ctl, now);
	if (seen > 0 && waited >= LCORE_RESET_LIGHT_MS) {
		lcore_log(rp,
			"auto reset of %s%s: the host has not been found again %llu ms after its lighter first step, and its control ring still stands with frames pending: unbind, function reset, bind",
			lcore_ctl_pre(ctl), ctl->name, waited);
		lcore_reset_tell(ctl);
		lcore_reset_state(ctl, LCORE_RESET_USERS, now);
		return lcore_reset_users(ctl, now);
	}
	if (waited >= LCORE_RESET_LIGHT_MAX_MS) {
		lcore_warn(rp,
			 "the automatic reset of %s%s (auto_reset=2, because %s) ends without a reset: its lighter first step stopped the rings of %u lanes, and its control ring no longer stands with frames pending, but the host has not been found again within %u ms: it is taken to be away",
			 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, ctl->reset.light_lanes,
			 LCORE_RESET_LIGHT_MAX_MS);
		lcore_reset_close(ctl, false);
		return 0;
	}
	return LCORE_RESET_POLL_MS;
}

/* unbind, reset, bind: the controller's users have left */
static unsigned int lcore_reset_steps(struct lcore_ctl *ctl, u64 now)
{
	const struct lcore_ctl_ops *ops = ctl->ops;
	struct lcore_pos *rp = ctl->reset.pos;
	const char *pre = lcore_ctl_pre(ctl);
	unsigned int step;
	char recipe[400];
	int ret, ret2;
	u64 t0 = now, t;

	mutex_lock(&ctl->lock);
	ctl->reset.last = now;
	ctl->reset.reset_ever = true;
	mutex_unlock(&ctl->lock);
	ret = ops->unbind(ctl);
	t = lcore_env_now_ms();
	if (ret) {
		lcore_warn(rp,
			 "auto reset of %s%s, step 1: the stock driver's unbind failed (%d) after %llu ms: the function still has a driver",
			 pre, ctl->name, ret, t - t0);
		step = 1;
		goto failed;
	}
	lcore_log(rp,
		"auto reset of %s%s, step 1: the stock driver unbound in %llu ms (this module's positions on it ended with the unbind)",
		pre, ctl->name, t - t0);
	t0 = t;
	ret = ops->reset(ctl);
	t = lcore_env_now_ms();
	if (ret)
		lcore_warn(rp,
			 "auto reset of %s%s, step 2: the function's reset failed (%d) after %llu ms; the stock driver is bound again all the same, so that the function keeps its driver",
			 pre, ctl->name, ret, t - t0);
	else
		lcore_log(rp, "auto reset of %s%s, step 2: the function reset in %llu ms",
			pre, ctl->name, t - t0);
	t0 = t;
	ret2 = ops->bind(ctl);
	t = lcore_env_now_ms();
	if (ret2)
		lcore_warn(rp,
			 "auto reset of %s%s, step 3: the stock driver could not be bound again (%d) after %llu ms: %s",
			 pre, ctl->name, ret2, t - t0,
			 ret2 == -EXDEV ? "another driver took the function" :
					  "the function has no driver");
	else
		lcore_log(rp, "auto reset of %s%s, step 3: the stock driver bound again in %llu ms",
			pre, ctl->name, t - t0);
	if (!ret && !ret2) {
		lcore_reset_state(ctl, LCORE_RESET_BACK, t);
		return LCORE_RESET_POLL_MS;
	}
	step = ret ? 2 : 3;
failed:
	lcore_warn(rp,
		 "the automatic reset of %s%s (auto_reset=2, because %s) failed at step %u (%s): it stays stopped (ports DOWN, new lanes refused) until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. %s",
		 pre, ctl->name, ctl->reset.why, step,
		 step == 1 ? "the unbind" : step == 2 ? "the function's reset" : "the bind",
		 lcore_recipe(ctl, recipe, sizeof(recipe)));
	lcore_reset_close(ctl, true);
	return 0;
}

/* the controller's RDMA devices are emptied: the unbind waits for each of their users */
static unsigned int lcore_reset_users(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP], *rp = ctl->reset.pos;
	const char *pre = lcore_ctl_pre(ctl);
	char why[96], recipe[400];
	struct lcore_census c;

	lcore_census(ctl, &c, snap);
	if (c.users) {
		if (c.users > ctl->reset.users_seen)
			ctl->reset.users_seen = c.users;
		if (!ctl->reset.users_said) {
			ctl->reset.users_said = true;
			lcore_log(rp,
				"auto reset of %s%s: %u processes have its RDMA devices open; they are awaited up to %u ms before the unbind, which waits for each (under the default lost-link policy they stop at the port's DOWN)",
				pre, ctl->name, c.users, LCORE_RESET_USERS_MS);
		}
		if (now - ctl->reset.since < LCORE_RESET_USERS_MS)
			return LCORE_RESET_POLL_MS;
		lcore_warn(rp,
			 "the automatic reset of %s%s (auto_reset=2, because %s) gave up: %u processes still have its RDMA devices open after %u ms, and nothing was unbound or reset. It stays stopped (ports DOWN, new lanes refused) until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. %s",
			 pre, ctl->name, ctl->reset.why, c.users, LCORE_RESET_USERS_MS,
			 lcore_recipe(ctl, recipe, sizeof(recipe)));
		lcore_reset_close(ctl, true);
		return 0;
	}
	if (c.orphans) {
		lcore_warn(rp,
			 "the automatic reset of %s%s (auto_reset=2, because %s) gave up before the unbind: %u regions of a process's pinned pages are under descriptors of its lanes (lane %u of %s first), and a reset under a process's own pages is not one this module runs. It stays stopped (ports DOWN, new lanes refused) until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. %s",
			 pre, ctl->name, ctl->reset.why, c.orphans, c.orphan_lane,
			 c.orphan_pos->where, lcore_recipe(ctl, recipe, sizeof(recipe)));
		lcore_reset_close(ctl, true);
		return 0;
	}
	if (ctl->ops->may_reset(ctl, why, sizeof(why))) {
		lcore_warn(rp,
			 "the automatic reset of %s%s (auto_reset=2, because %s) ends before the unbind: %s; nothing was unbound or reset",
			 pre, ctl->name, ctl->reset.why, why);
		lcore_reset_close(ctl, false);
		return 0;
	}
	return lcore_reset_steps(ctl, now);
}

/* unbind, reset and bind done: the peer is awaited for the closing line */
static unsigned int lcore_reset_back(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *rp = ctl->reset.pos;
	u64 took = now - ctl->reset.start;
	bool back = lcore_reset_host_back(rp);
	char users[96];

	if (!back && now - ctl->reset.since < LCORE_RESET_BACK_MS)
		return LCORE_RESET_POLL_MS;
	if (ctl->reset.users_seen)
		snprintf(users, sizeof(users),
			 "the processes that used it (%u at most) had left at the lost link before the unbind",
			 ctl->reset.users_seen);
	else
		snprintf(users, sizeof(users), "no process used it");
	if (back)
		lcore_warn(rp,
			 "%s%s was reset by this module (auto_reset=2) because %s: unbind, function reset, bind, done in %llu.%llu s; its peer is back; %s",
			 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, took / 1000,
			 took % 1000 / 100, users);
	else
		lcore_warn(rp,
			 "%s%s was reset by this module (auto_reset=2) because %s: unbind, function reset, bind, done in %llu.%llu s; its peer is not back %u ms after the bind; %s",
			 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, took / 1000,
			 took % 1000 / 100, LCORE_RESET_BACK_MS, users);
	lcore_reset_close(ctl, false);
	return 0;
}

unsigned int lcore_ctl_reset_step(struct lcore_ctl *ctl)
{
	u64 now = lcore_env_now_ms();
	u32 state;

	mutex_lock(&ctl->lock);
	state = ctl->reset.state;
	mutex_unlock(&ctl->lock);
	if (!ctl->ops)
		return 0;
	switch (state) {
	case LCORE_RESET_ASKED:
		return lcore_reset_decide(ctl, now);
	case LCORE_RESET_CTLWATCH:
		return lcore_reset_ctlwatch(ctl, now);
	case LCORE_RESET_LIGHT:
		return lcore_reset_light(ctl, now);
	case LCORE_RESET_USERS:
		return lcore_reset_users(ctl, now);
	case LCORE_RESET_BACK:
		return lcore_reset_back(ctl, now);
	}
	return 0;
}

int lcore_pos_set_auto_reset(struct lcore_pos *pos, u32 level)
{
	if (level > 2)
		return -EINVAL;
	mutex_lock(&pos->lock);
	WRITE_ONCE(pos->auto_reset, level);
	mutex_unlock(&pos->lock);
	return 0;
}

int lcore_pos_reset_clear(struct lcore_pos *pos)
{
	struct lcore_ctl *ctl = pos->ctl;
	bool was = false;
	int ret = 0;

	if (!ctl)
		return -ENODEV;
	mutex_lock(&ctl->lock);
	if (ctl->reset.state != LCORE_RESET_IDLE) {
		ret = -EBUSY;
	} else if (ctl->reset.mark) {
		was = true;
		WRITE_ONCE(ctl->reset.mark, false);
		ctl->reset.mark_said = false;
		lcore_ctl_ports(ctl);
	}
	mutex_unlock(&ctl->lock);
	if (was)
		lcore_log(pos,
			"%s%s: root cleared the automatic reset's mark: its ports follow its hosts again, and its readings may ask for a reset again (at most one runs per function per %u ms)",
			lcore_ctl_pre(ctl), ctl->name, LCORE_RESET_RATE_MS);
	return ret;
}

bool lcore_pos_reset_closing(struct lcore_pos *pos)
{
	return pos->ctl && READ_ONCE(pos->ctl->reset.state) == LCORE_RESET_USERS;
}

void lcore_pos_reset_info(struct lcore_pos *pos, struct lcore_reset_info *i)
{
	struct lcore_ctl *ctl = pos->ctl;

	memset(i, 0, sizeof(*i));
	i->level = READ_ONCE(pos->auto_reset);
	i->state = "none";
	if (!ctl)
		return;
	mutex_lock(&ctl->lock);
	i->state = lcore_reset_state_name[ctl->reset.state];
	i->mark = ctl->reset.mark;
	i->reset_ever = ctl->reset.reset_ever;
	i->since_reset_ms = lcore_env_now_ms() - ctl->reset.last;
	mutex_unlock(&ctl->lock);
}
