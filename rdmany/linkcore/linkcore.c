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
static void lcore_reset_ask(struct lcore_pos *pos, u32 kind, u32 lane, const char *why);
static void lcore_reset_look(struct lcore_lane *ln, u64 now);
static bool lcore_rx_foreign(struct lcore_lane *ln);
static const char *lcore_recipe(const struct lcore_ctl *ctl, char *buf, size_t len);
static void lcore_keep_one_say(struct lcore_lane *ln, u8 kind, u32 low);
static const char *lcore_rx_missing(struct lcore_lane *ln);
static int lcore_paths_locked(struct lcore_lane *ln);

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

/* ---- R1's tie-break --------------------------------------------------------------------- */

/*
 * R1 keeps a position that may not send first (an AMD router's: a frame toward a peer whose
 * receive ring is not up stays queued there and can stall or wedge the transmit side) from
 * sending a lane's first frame: it waits to hear the peer. Two such ends cabled together (two AMD
 * hosts, or an AMD host cabled to itself) would both wait for ever. Where the peer has said that
 * its end may not send first either (the back end's peer_listens: on Thunderbolt a directory the
 * peer's module publishes among its host's XDomain properties, hw_tb.c), the end whose domain
 * UUID is the lower sends, and the other keeps waiting.
 *
 * Both ends compare the same two UUIDs (each end's local one is the other's remote one, as the
 * XDomain discovery exchanged them), so at most one end is ever chosen: the end with the higher
 * UUID never sends first by the tie-break, whatever it knows of its peer. If only one end knows
 * that the other may not send first (a property read late, a peer with the tie-break off), the
 * pair either works (the lower end knows) or waits as before it existed (it does not): never
 * do both send. An identity nobody gave, or two equal ones, chooses nobody.
 *
 * The chosen end does not send at once: its first frame is refused (-EAGAIN, which a caller
 * takes as "not now") until lcore_tiebreak_ms have passed since its lane became QUIET (paths
 * enabled, or adopted). Nothing tells it when the peer's receive ring is up; the wait gives the
 * peer's process the time to make its own lane, as it does once the two processes have
 * exchanged their queue pairs' addresses. If the peer has no receive ring by then, the one frame
 * R1 allows stays queued, as it would from any end that may send first.
 *
 * pos->lock held. The decision is taken for the host cabled now (pos->remote_uuid).
 */
static u32 lcore_tiebreak_of(struct lcore_pos *pos)
{
	if (pos->send_first || !pos->present || !pos->ops->peer_listens || !pos->ops->peer_listens(pos))
		return LCORE_TB_NONE;
	if (!READ_ONCE(lcore_tiebreak))
		return LCORE_TB_OFF;
	if (lcore_uuid_zero(pos->local_uuid) || lcore_uuid_zero(pos->remote_uuid) ||
	    memcmp(pos->local_uuid, pos->remote_uuid, 16) >= 0)
		return LCORE_TB_WAIT;
	return LCORE_TB_FIRST;
}

/* pos->lock held: one line per decision and peer, when a lane is made or adopted under it */
static void lcore_tiebreak_say(struct lcore_pos *pos, u32 tb)
{
	char lo[33], re[33];

	if (tb == LCORE_TB_NONE ||
	    (pos->tiebreak_said == tb && !memcmp(pos->tiebreak_peer, pos->remote_uuid, 16)))
		return;
	pos->tiebreak_said = tb;
	memcpy(pos->tiebreak_peer, pos->remote_uuid, 16);
	lcore_uuid_str(lo, pos->local_uuid);
	lcore_uuid_str(re, pos->remote_uuid);
	if (tb == LCORE_TB_FIRST)
		lcore_log(pos, "this end and its peer may both not send a lane's first frame; this end's domain UUID (%s) is the lower (peer %s): it sends the first frame of its lanes, %u ms after each becomes quiet (R1's tie-break)",
			lo, re, READ_ONCE(lcore_tiebreak_ms));
	else if (tb == LCORE_TB_WAIT)
		lcore_log(pos, "this end and its peer may both not send a lane's first frame; the peer's domain UUID (%s) is the lower (this end %s): this end waits to hear it (R1's tie-break)",
			re, lo);
	else
		lcore_warn(pos, "this end and its peer may both not send a lane's first frame, and the tie-break is off (tiebreak=0): no lane toward this peer can begin unless one of the two hosts loads its module with send_first=1");
}

u32 lcore_pos_tiebreak(struct lcore_pos *pos)
{
	u32 tb;

	mutex_lock(&pos->lock);
	tb = lcore_tiebreak_of(pos);
	mutex_unlock(&pos->lock);
	return tb;
}

bool lcore_pos_send_first(struct lcore_pos *pos)
{
	return pos->send_first || lcore_pos_tiebreak(pos) == LCORE_TB_FIRST;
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
		/*
		 * R1: nothing heard yet. One frame at most, and none from an end that may not probe,
		 * unless R1's tie-break chose it, and then not before its wait has passed.
		 */
		if (!ln->pos->send_first) {
			if (!ln->first_tb)
				return -ENOTCONN;
			if (lcore_env_now_ms() - ln->quiet_at < READ_ONCE(lcore_tiebreak_ms))
				return -EAGAIN;
		}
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
	/*
	 * rx_last_after_paths: before a fresh lane's paths (RINGS), the controller is shown all the
	 * receive descriptors but the last, once there are two at least (R4 keeps one shown before
	 * the paths); lcore_paths() shows the last after paths_on()
	 */
	if (!tx && ln->state == RDMANY_TB_ST_RINGS && READ_ONCE(lcore_rx_last_after_paths) &&
	    (k->head + size - k->tail) % size >= 2)
		ln->rx_held = true;
	if (tx)
		ln->pos->ops->idx_write(ln, true, k->head << 16);
	else
		ln->pos->ops->idx_write(ln, false, ln->rx_held ? (k->head + size - 1) % size : k->head);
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
		ln->pos->ops->idx_write(ln, false, ln->rx_held ? (ln->krx.head + ln->ring_size - 1) % ln->ring_size :
					ln->krx.head);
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

int lcore_heard_peer(struct lcore_lane *ln, u32 peer)
{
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

	if (list_empty(&ln->orphans) && !ln->mem_rx_need && !ln->mem_tx_need)
		return;
	if (!all) {
		lcore_hw_rx_pending(ln, &prod);
		lcore_hw_tx_pending(ln, &cons);
		drx = (prod + size - ln->seen_rx_prod) % size;
		dtx = (cons + size - ln->seen_tx_cons) % size;
		ln->seen_rx_prod = prod;
		ln->seen_tx_cons = cons;
	}
	ln->mem_rx_need = all ? 0 : ln->mem_rx_need - min(ln->mem_rx_need, drx);
	ln->mem_tx_need = all ? 0 : ln->mem_tx_need - min(ln->mem_tx_need, dtx);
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
	if (!ln->owner && list_empty(&ln->orphans) && !ln->mem_rx_need && !ln->mem_tx_need)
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
	/*
	 * mem_seen goes on facts only. The front hands every region of the owner that left to the lane as an
	 * orphan before it releases it (ibdev.c, lcore_hand_regions()), so with no orphan no region of that owner
	 * is under a descriptor; and whatever the owner posted before now, pending still, is counted down
	 * (lcore_orphans_account()) before mem_seen may go, so that a later orphan of the lane is still taken.
	 */
	if (ln->mem_seen && list_empty(&ln->orphans)) {
		if (ln->rings_on) {
			ln->mem_rx_need = lcore_hw_rx_pending(ln, &ln->seen_rx_prod);
			ln->mem_tx_need = lcore_hw_tx_pending(ln, &ln->seen_tx_cons);
		} else {
			ln->mem_rx_need = ln->mem_tx_need = 0;
		}
		if (!ln->mem_rx_need && !ln->mem_tx_need)
			ln->mem_seen = false;
	}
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
	if (ln->lost)
		ln->go_at = 0;		/* its peer went: the lost rules alone from here on */
	/*
	 * keep_one's teardown that waited (lcore_keep_one_wait()): at the first look that finds the time
	 * passed and nothing pending, over no pending descriptor as at the release (R2 holds)
	 */
	if (ln->go_at && ln->state == RDMANY_TB_ST_PARKED && !pending && lcore_env_now_ms() >= ln->go_at) {
		ln->go_at = 0;
		lcore_keep_one_say(ln, ln->go_kind, ln->go_low);
		lcore_stop_hw(ln, true);
		return true;
	}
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
	/*
	 * Drained: torn down where lanes are not kept, and also where they are when its receive ring may
	 * write outside its own buffer (lcore_rx_foreign()): never kept for another owner. Over nothing
	 * pending only (R2); with frames pending it is parked, and this same test tears it down at the
	 * janitor's pass that finds it drained.
	 */
	if (!pending && ((!pos->keep_paths && !ln->go_at) || lcore_rx_foreign(ln))) {
		if (pos->keep_paths && ln->state != RDMANY_TB_ST_PARKED)
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): no owner, nothing pending, and a receive descriptor of its owner's points outside the lane's own buffer: torn down, not kept for another owner",
				ln->id, ln->hop_out, ln->hop_in);
		else if (pos->keep_paths)
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): its frames have left, and a receive descriptor of its previous owner's points outside the lane's own buffer: torn down, not handed to another owner",
				ln->id, ln->hop_out, ln->hop_in);
		lcore_stop_hw(ln, true);
		return true;
	}
	if (ln->state != RDMANY_TB_ST_PARKED) {
		if (pending)
			lcore_log(pos, "lane %u (wire hops %u out %u in): no owner, %u transmit descriptors pending: parked",
				ln->id, ln->hop_out, ln->hop_in, pending);
		else if (!ln->go_at)	/* one that waits for keep_one's teardown says its line then */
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

void lcore_pos_set_lanes_max(struct lcore_pos *pos, u32 n)
{
	WRITE_ONCE(pos->lanes_max, n);
}

u32 lcore_pos_lanes_max(const struct lcore_pos *pos)
{
	int force = READ_ONCE(lcore_lanes_max);

	return force < 0 ? READ_ONCE(pos->lanes_max) : (u32)force;
}

/*
 * Root's designated GID entries, kept on the position (linkcore.h, pos->designated). What it is for (the bench,
 * 2026-12-01): an inference engine finds its device by matching the local address of its TCP connection against
 * the device's GID table, so root designates that address in entry 1; every reset of the host interface, by the
 * recipe or automatic, unregistered the device and the one made at the host's return had the synthetic entry 1
 * again, until root designated it anew. Entry 0 (this host) is never designated. Nothing is cleared at the
 * position's end (lcore_pos_destroy()), which an unbind is: only root's "none" or the position's own freeing.
 */
int lcore_pos_designate(struct lcore_pos *pos, u32 idx, const u8 *raw)
{
	if (idx < 1 || idx >= RDMANY_TB_GID_TBL_LEN)
		return -EINVAL;
	mutex_lock(&pos->lock);
	if (raw) {
		memcpy(pos->designated_gid[idx], raw, sizeof(pos->designated_gid[idx]));
		pos->designated |= 1u << idx;
	} else {
		memset(pos->designated_gid[idx], 0, sizeof(pos->designated_gid[idx]));
		pos->designated &= ~(1u << idx);
	}
	mutex_unlock(&pos->lock);
	return 0;
}

bool lcore_pos_designated(struct lcore_pos *pos, u32 idx, u8 *raw)
{
	bool set;

	if (idx < 1 || idx >= RDMANY_TB_GID_TBL_LEN)
		return false;
	mutex_lock(&pos->lock);
	set = pos->designated & (1u << idx);
	if (set)
		memcpy(raw, pos->designated_gid[idx], sizeof(pos->designated_gid[idx]));
	mutex_unlock(&pos->lock);
	return set;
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

/* the line of keep_one's teardown of a drained lane, by the rule that ends it */
static void lcore_keep_one_say(struct lcore_lane *ln, u8 kind, u32 low)
{
	u64 took;

	if (kind == LCORE_GO_UNKEPT) {
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down %u ms after its owner's release, its receive side a sink meanwhile (this position keeps no lane): %llu frames on it that no owner read were taken by the sink and given back unread",
			ln->id, ln->hop_out, ln->hop_in, ln->go_wait, ln->status->sunk - ln->go_sunk);
		return;
	}
	if (kind == LCORE_GO_UNHEARD && !ln->go_wait) {
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner never heard its peer on it, and a lane whose far end was never heard is not kept",
			ln->id, ln->hop_out, ln->hop_in);
		return;
	}
	if (kind == LCORE_GO_UNHEARD) {
		/*
		 * After the wait (lcore_keep_unheard_drop()). The stock driver knows the peer HOST (its XDomain at this
		 * position), never the peer's lanes: a claim needs the host present, and a host that goes makes the
		 * lane lost, which ends the wait (lcore_settle()), so here the host is still there. What separates a far
		 * end that came late from none on these wire hops is what the sink took during the wait.
		 */
		took = ln->status->sunk - ln->go_sunk;
		if (took)
			lcore_log(ln->pos,
				"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner never heard its peer on it, and a lane whose far end was never heard is not kept. It waited %u ms first with its paths: its sink took %llu frames the peer sent on these wire hops meanwhile (a far end that came after its owner had gone), the peer host being present all along in the stock driver's view",
				ln->id, ln->hop_out, ln->hop_in, ln->go_wait, took);
		else
			lcore_log(ln->pos,
				"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner never heard its peer on it, and a lane whose far end was never heard is not kept. It waited %u ms first with its paths and nothing came: the peer host is present in the stock driver's view, but nothing at its end sent on these wire hops",
				ln->id, ln->hop_out, ln->hop_in, ln->go_wait);
		return;
	}
	if (kind == LCORE_GO_LATE)
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner, which also held a lane on wire hop out %u, never asked its paths; it had them from its release until now, and %llu frames the peer had sent on it were taken",
			ln->id, ln->hop_out, ln->hop_in, low, (unsigned long long)ln->status->sunk);
	else if (kind == LCORE_GO_BESIDE)
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): another owner holds a lane at this position, and toward a peer that has not said it keeps its receive ring across its processes a lane kept after its owner does not stand beside an owned one",
			ln->id, ln->hop_out, ln->hop_in);
	else
		lcore_log(ln->pos,
			"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): its owner also held a lane on wire hop out %u, and toward a peer that has not said it keeps its receive ring across its processes only an owner's lane with the lowest wire hop out is kept",
			ln->id, ln->hop_out, ln->hop_in, low);
}

/*
 * How long keep_one's teardown of a drained lane waits at its owner's release (lcore_keep_one_wait(),
 * lcore_late_paths(), lcore_keep_unheard_drop()): keep_one_grace_ms, except for a lane on which its owner
 * never heard its peer (`unheard`: lcore_never_heard(), or a later lane that never had its paths), whatever
 * rule ends it: at most LCORE_UNHEARD_GRACE_MAX_MS, and none at all beside another owner's lane
 * (LCORE_GO_BESIDE): the far end of such a lane may never have existed, and on an AMD host interface a lane
 * with paths and end-to-end flow control on its receive ring whose far end does not exist holds the other
 * ring pair from its first seconds (linkcore.h, LCORE_UNHEARD_GRACE_MAX_MS: why the cap, and why none there).
 */
static unsigned int lcore_keep_grace(u8 kind, bool unheard)
{
	unsigned int grace = READ_ONCE(lcore_keep_one_grace_ms);

	if (!unheard)
		return grace;
	if (kind == LCORE_GO_BESIDE)
		return 0;
	return min(grace, (unsigned int)LCORE_UNHEARD_GRACE_MAX_MS);
}

/*
 * lane->lock held, at the owner's release, the lane drained and to be ended by keep_one. The peer's
 * process usually ends in the same instant as this end's, and what it still sends on the lane (the
 * frames of its own close) found no receiver when the lane was torn down at once: they stayed
 * pending at the peer, whose lane was then parked with them for good, and every later pair ran on
 * its first lane alone (the bench, 2026-12-01, toward a Mac and toward an Intel host). So the
 * teardown waits keep_one_grace_ms: the lane is parked as a kept one (lcore_settle()), its sink takes
 * what comes, and the janitor's pass that finds the time passed and the lane drained tears it down
 * with its line. True: it waits. A lane adopted meanwhile is an owned lane again (lcore_claim()).
 */
static bool lcore_keep_one_wait(struct lcore_lane *ln, u8 kind, u32 low, bool unheard)
{
	unsigned int grace = lcore_keep_grace(kind, unheard);

	if (!grace)
		return false;
	ln->go_at = lcore_env_now_ms() + grace;
	ln->go_kind = kind;
	ln->go_low = low;
	return true;
}

/*
 * pos->lock and lane->lock held, the lane's owner gone, `low` the lowest wire hop out of that
 * owner's set, lower than the lane's own: keep_one tears the lane down, toward a peer that has not
 * said it keeps its receive ring, if nothing is pending on it. True: torn down, the caller unlinks
 * and frees it. *pending: the transmit descriptors pending on a lane it would tear down but must
 * leave (R2), else 0.
 */
static bool lcore_keep_one_drop(struct lcore_lane *ln, u32 low, bool unheard, u32 *pending)
{
	*pending = 0;
	if (ln->peer_keeps_rx || !lcore_keep_one_may(ln))
		return false;
	*pending = lcore_hw_tx_pending(ln, NULL);
	if (*pending)
		return false;
	if (lcore_keep_one_wait(ln, LCORE_GO_OWNER, low, unheard))
		return false;
	lcore_keep_one_say(ln, LCORE_GO_OWNER, low);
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

/* ---- keep_one across owners: a kept lane never stands beside an owned one ------------------ */

/*
 * What it is for (the bench, 2026-11-30 and 2026-12-01, an AMD router toward an Intel end whose
 * lanes go with each process). keep_one above is per owner. It left this: a lane kept after its
 * owner on one wire hop, its far end torn down by the peer, and a later owner's lane on another
 * hop (the other ring pair of the host interface). Every such run with the kept lane more than
 * some seconds old failed on the other lane, whichever ring pair it held: with end-to-end flow
 * control the new lane received nothing (the peer's frames waiting for credits); without it its
 * transmit never left. Runs with the kept lane 3 to 4 s old passed (20 of 21).
 *
 * Read on the wire (the peer's count of packets dropped for a hop with no path): the kept lane's
 * receive ring sends an end-to-end credit grant about every 200 ms; they arrive at the peer for the
 * first seconds after its teardown and no longer after: the kept transmit path gets no path credit
 * from a far end that has no path, so it runs dry, and the grants then wait in the host
 * interface. Inferred, not seen: the host interface serves its end-to-end packets and its transmit
 * rings behind that one.
 *
 * So, where keep_one acts (lcore_keep_one_on()) and toward a peer that has not said it keeps its
 * receive ring (lane->peer_keeps_rx clear), a lane kept after its owner never stands beside an
 * owned lane of the position:
 *   - when a lane is given an owner (a fresh claim, or the adoption of a kept lane), every OTHER
 *     lane kept after its owner at the position is torn down first, if nothing is pending on it,
 *     as root's teardown takes a drained lane (paths then rings, over no pending descriptor: R2
 *     holds), with one line. So a kept lane serves the next claim of its own wire hops only;
 *   - when an owner releases a lane while another owner holds a lane at the position, the lane
 *     released is not kept: torn down drained, with one line.
 *   - a lane whose owner never heard its peer on it is not kept at its release (lcore_never_heard()).
 * One with transmit descriptors pending stays parked as before (R2), with a warning, said once:
 * the residual case of keep_one, which the automatic reset's readings cover.
 *
 * The module parameter keep_alone (default 1) switches this part alone: 0 leaves keep_one as it
 * was, per owner.
 */
static bool lcore_keep_alone_on(const struct lcore_pos *pos)
{
	return READ_ONCE(lcore_keep_alone) && lcore_keep_one_on(pos);
}

/* lane->lock held: a lane kept after its owner that this rule may tear down */
static bool lcore_keep_alone_may(const struct lcore_lane *ln)
{
	return !ln->owner && ln->state == RDMANY_TB_ST_PARKED && !ln->peer_keeps_rx &&
	       lcore_keep_one_may(ln);
}

/*
 * pos->lock held, no lane's lock held: the lane `but` has just been given an owner (an adoption),
 * or a lane is about to be made on wire hops hop_out and hop_in (`but` NULL). Every other lane
 * kept after its owner goes, if drained. Returns how many went.
 */
static unsigned int lcore_keep_alone_sweep(struct lcore_pos *pos, const struct lcore_lane *but, u32 hop_out,
					 u32 hop_in)
{
	struct lcore_lane *m, *tmp;
	unsigned int went = 0;

	if (!lcore_keep_alone_on(pos))
		return 0;
	list_for_each_entry_safe(m, tmp, &pos->lanes, node) {
		bool go = false;
		u32 pending;

		if (m == but)
			continue;
		mutex_lock(&m->lock);
		if (lcore_keep_alone_may(m)) {
			pending = lcore_hw_tx_pending(m, NULL);
			if (!pending) {
				lcore_log(pos,
					"lane %u (wire hops %u out %u in): no owner, nothing pending: torn down (keep_one): a lane on wire hops %u out %u in is given an owner, and toward a peer that has not said it keeps its receive ring across its processes a lane kept after its owner does not stand beside an owned one",
					m->id, m->hop_out, m->hop_in, hop_out, hop_in);
				lcore_stop_hw(m, true);
				go = true;
			} else if (!m->alone_said) {
				m->alone_said = true;
				lcore_warn(pos,
					 "lane %u (wire hops %u out %u in): parked with %u transmit descriptors pending while a lane on wire hops %u out %u in is given an owner (keep_one): toward a peer that has not said it keeps its receive ring across its processes a lane kept after its owner does not stand beside an owned one, but nothing is deactivated over pending frames. Should the peer have no path on its wire hops any more, the host interface may block the other lane until the reset recipe",
					 m->id, m->hop_out, m->hop_in, pending, hop_out, hop_in);
			}
		}
		mutex_unlock(&m->lock);
		if (go) {
			list_del(&m->node);
			lcore_lane_free(m);
			went++;
		}
	}
	return went;
}

/* pos->lock held: another owner than `owner` holds a lane of the position beside `ln` */
static bool lcore_keep_alone_beside(struct lcore_pos *pos, const struct lcore_lane *ln, const void *owner)
{
	struct lcore_lane *m;

	list_for_each_entry(m, &pos->lanes, node)
		if (m != ln && m->owner && m->owner != owner)
			return true;
	return false;
}

/*
 * pos->lock and lane->lock held, the lane's owner gone while another owner holds a lane of the
 * position: the lane is not kept beside it. True: torn down (drained), the caller unlinks and
 * frees it. *pending: what it holds when it must be left parked (R2), else 0.
 */
static bool lcore_keep_alone_drop(struct lcore_lane *ln, bool unheard, u32 *pending)
{
	*pending = 0;
	if (ln->peer_keeps_rx || !lcore_keep_one_may(ln))
		return false;
	*pending = lcore_hw_tx_pending(ln, NULL);
	if (*pending)
		return false;
	if (lcore_keep_one_wait(ln, LCORE_GO_BESIDE, 0, unheard))
		return false;
	lcore_keep_one_say(ln, LCORE_GO_BESIDE, 0);
	lcore_stop_hw(ln, true);
	return true;
}

/*
 * A lane whose owner never heard its peer on it is not kept either (the bench, 2026-11-30: a tool
 * that lists devices made a datagram queue pair on every one, each claimed a lane, and each lane
 * was kept at the tool's end toward a host that had no lane at all). Nothing says the far end ever
 * existed, so the lane kept would stand as the peerless lane above from its first second, and what
 * a kept lane is for (the peer's next process makes the same hops again) does not apply to it.
 *
 * lane->lock held, at the owner's release, before the lane settles: true when nothing clean was
 * received on it since it became this owner's (QUIET since its paths came up or since its
 * adoption, after a last look at the receive ring). A process that writes its descriptors itself
 * took them over on a lane that had heard (lcore_unlock()) or from the start (lcore_unlock_early()),
 * where the kernel cannot tell: such a lane is kept as before.
 */
static bool lcore_never_heard(struct lcore_lane *ln)
{
	unsigned long flags;
	bool unheard;

	if (ln->state != RDMANY_TB_ST_QUIET)
		return false;
	spin_lock_irqsave(&ln->bell, flags);
	if (ln->rings_on && !(ln->unlock & RDMANY_TB_UNLOCKED_DESC)) {
		lcore_reap(ln, false);
		lcore_promote(ln);
	}
	unheard = ln->state == RDMANY_TB_ST_QUIET && !(ln->unlock & RDMANY_TB_UNLOCKED_DESC);
	spin_unlock_irqrestore(&ln->bell, flags);
	return unheard;
}

/*
 * pos->lock and lane->lock held, the lane's owner gone without having heard its peer on it: not
 * kept. True: torn down (drained), the caller unlinks and frees it; with transmit descriptors
 * pending it is left to lcore_settle(), parked as any lane (R2).
 *
 * Not at once where keep_one_grace_ms is not 0: it waits as keep_one's other teardowns do
 * (lcore_keep_one_wait()), parked with its paths, its sink taking what comes, and the janitor's first pass
 * after the time tears it down drained (lcore_settle()) with the line below and what the wait saw. What it is
 * for (the bench, 2026-12-01, toward a Mac): this end's process died before it had heard the peer, whose
 * process had claimed its lane a moment later and sent its hello on it; torn down at once, this end's lane
 * left the hello with no taker, and the peer's lane stayed parked with it (8 of 8 such kills). The wait is
 * capped at LCORE_UNHEARD_GRACE_MAX_MS (lcore_keep_grace(); linkcore.h: why) and ends in a teardown whatever came
 * meanwhile: a lane whose owner heard nothing is not kept, as before. A lane adopted meanwhile is an owned
 * lane again (lcore_claim()). (Beside another owner's lane keep_one's own rule ends it first, at once.)
 */
static bool lcore_keep_unheard_drop(struct lcore_lane *ln)
{
	unsigned int grace = lcore_keep_grace(LCORE_GO_UNHEARD, true);

	if (ln->peer_keeps_rx || !lcore_keep_one_may(ln) || lcore_hw_tx_pending(ln, NULL))
		return false;
	/* a lane never kept for another reason goes by that rule, with its own line (lcore_settle()) */
	if (lcore_rx_foreign(ln))
		return false;
	if (grace) {
		ln->go_at = lcore_env_now_ms() + grace;
		ln->go_kind = LCORE_GO_UNHEARD;
		ln->go_low = 0;
		ln->go_wait = grace;
		ln->go_sunk = ln->status->sunk;
		return false;
	}
	ln->go_wait = 0;		/* at once: the line says nothing of a wait */
	lcore_keep_one_say(ln, LCORE_GO_UNHEARD, 0);
	lcore_stop_hw(ln, true);
	return true;
}

/*
 * pos->lock held: `owner`, about to release `ln`, heard its peer on another lane it still holds.
 * (A lane whose descriptors its process writes itself counts: the kernel cannot tell.)
 */
static bool lcore_set_heard(struct lcore_pos *pos, struct lcore_lane *ln, void *owner)
{
	struct lcore_lane *m;
	bool heard = false;

	list_for_each_entry(m, &pos->lanes, node) {
		if (!owner || m == ln || m->owner != owner)
			continue;
		mutex_lock(&m->lock);
		if (!m->lost && m->paths_on &&
		    (m->state == RDMANY_TB_ST_HEARD || (m->unlock & RDMANY_TB_UNLOCKED_DESC)))
			heard = true;
		mutex_unlock(&m->lock);
	}
	return heard;
}

/* pos->lock held: the owner's other lanes carry that it heard its peer on a lane it has released */
static void lcore_heard_carry(struct lcore_pos *pos, void *owner)
{
	struct lcore_lane *m;

	if (!owner)
		return;
	list_for_each_entry(m, &pos->lanes, node)
		if (m->owner == owner)
			m->set_heard = true;
}

/*
 * What it is for (the bench, 2026-12-01, an AMD router toward a Mac): a process pair on two lanes
 * whose exchange ended, or whose process at this end died, before this end had sent anything on
 * its later lane. This end asks a lane's paths at its first transmit on it, and sends on a later
 * lane only once the peer's word says the peer holds it; the peer, told by this end's word that
 * the lane is held here, had already sent its hello copies on it. They waited at the peer for a
 * path that never came, the lane was torn down here at its owner's release, and the peer's lane
 * stayed parked with them: every later pair ran on its first lane alone, for good toward a peer
 * that keeps a lane with frames (seen at the first two-lane pair after one-lane pairs, twice).
 *
 * lane->lock held, at the release of an owner's later lane (`low`, the lowest wire hop out of its
 * set, is lower than its own) whose paths were never asked, the owner having heard its peer on
 * another lane of its set: the lane is given its paths now and waits keep_one_grace_ms as a lane
 * keep_one tears down (lcore_keep_one_wait()): parked, its sink takes what the peer had sent, and the
 * janitor's pass after the time tears it down, drained, with its line. One second of a lane with
 * paths, far below the seconds after which a lane with no far end blocks the other ring pair.
 * Not where the wait is 0, nor on a lane whose receive ring could not be handed to the sink.
 * True: it waits.
 */
static bool lcore_late_paths(struct lcore_lane *ln, u32 low)
{
	/* nothing was ever heard on it (it never had its paths): as a lane whose owner never heard its peer */
	unsigned int grace = lcore_keep_grace(LCORE_GO_LATE, true);
	const char *missing;
	unsigned long flags;

	if (!grace || ln->state != RDMANY_TB_ST_RINGS || ln->lost || !ln->rings_on || ln->paths_on ||
	    ln->peer_keeps_rx || !ln->pos->present || (ln->unlock & RDMANY_TB_UNLOCKED_DESC) ||
	    lcore_rx_foreign(ln))
		return false;
	spin_lock_irqsave(&ln->bell, flags);
	missing = lcore_rx_missing(ln);
	spin_unlock_irqrestore(&ln->bell, flags);
	if (missing || lcore_paths_locked(ln))
		return false;
	ln->go_at = lcore_env_now_ms() + grace;
	ln->go_kind = LCORE_GO_LATE;
	ln->go_low = low;
	return true;
}

/*
 * A position that keeps no lane (keep_paths 0: a Mac's, an Intel host interface's on Linux) tore a drained lane down
 * at its owner's release, at once (lcore_settle()). What it is for (2026-12-01, a Mac's process killed toward an AMD
 * host, and its mirror): a frame the peer sent before it learned of this end's death then found no receive
 * descriptor; it waited in the peer's transmit ring, and the peer's next process deadlocked against it (the next
 * stock pair failed 3 of 3 until a sink was set by hand). So the lane is first, for keep_one_grace_ms, what a parked
 * lane is: its receive side a sink (lcore_sink_pass(): what arrives is given back unread, no owner reads it), and the
 * janitor's first pass after the time tears it down drained, with one line that counts the frames taken
 * (lcore_settle()). A claim of its wire hops within the grace does not adopt it: the sink ends there, the lane is
 * torn down drained and the claim makes a fresh one (lcore_claim()), so that the next owner pays nothing of an
 * adoption; a stale frame of the previous session that lands in the fresh lane is the engine's to drop.
 *
 * lane->lock held, at the owner's release, nobody owning the lane now. Not for a lane whose peer went (the lost
 * rules), whose rings or paths are not up, with a transmit descriptor pending (parked as before, R2), with a
 * process's pinned pages under it (orphans), or whose receive ring may write outside its own buffer
 * (lcore_rx_foreign(): never kept, torn down at once as before). A lane on which nothing was heard waits at most
 * LCORE_UNHEARD_GRACE_MAX_MS (lcore_keep_grace()). keep_one_grace_ms 0: at once, as before.
 */
static void lcore_unkept_wait(struct lcore_lane *ln, bool never)
{
	unsigned int grace;

	if (ln->lost || !ln->rings_on || !ln->paths_on || ln->norphans || !list_empty(&ln->orphans) ||
	    (ln->state != RDMANY_TB_ST_QUIET && ln->state != RDMANY_TB_ST_HEARD) ||
	    lcore_hw_tx_pending(ln, NULL) || lcore_rx_foreign(ln))
		return;
	grace = lcore_keep_grace(LCORE_GO_UNKEPT, never);
	if (!grace)
		return;
	ln->go_at = lcore_env_now_ms() + grace;
	ln->go_kind = LCORE_GO_UNKEPT;
	ln->go_low = 0;
	ln->go_wait = grace;
	ln->go_sunk = ln->status->sunk;
}

/*
 * pos->lock held, no lane's lock held: a lane is about to be made on wire hops hop_out and hop_in and the position
 * has no room left (RDMANY_TB_MAX_LANES, or its lanes_max): every lane held as a sink after its owner
 * (lcore_unkept_wait()) ends there, torn down drained, one line each, so that the claim is not refused for it. A sink
 * that gives way may leave a late frame of the peer's without a taker, which is what it was for; a claim that needs
 * the room is the next owner, and goes first. Returns how many went.
 */
static unsigned int lcore_unkept_sweep(struct lcore_pos *pos, u32 hop_out, u32 hop_in)
{
	struct lcore_lane *m, *tmp;
	unsigned int went = 0;

	list_for_each_entry_safe(m, tmp, &pos->lanes, node) {
		bool go;

		mutex_lock(&m->lock);
		go = !m->owner && m->state == RDMANY_TB_ST_PARKED && m->go_at && m->go_kind == LCORE_GO_UNKEPT &&
		     !lcore_hw_tx_pending(m, NULL);
		if (go) {
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): its sink after its owner ends early (this position keeps no lane): a claim of wire hops %u out %u in needs its room; torn down drained, %llu frames that no owner read taken until now",
				m->id, m->hop_out, m->hop_in, hop_out, hop_in,
				(unsigned long long)(m->status->sunk - m->go_sunk));
			lcore_stop_hw(m, !m->lost);	/* its peer gone since: its paths went with it */
		}
		mutex_unlock(&m->lock);
		if (go) {
			list_del(&m->node);
			lcore_lane_free(m);
			went++;
		}
	}
	return went;
}

void lcore_release(struct lcore_lane *ln)
{
	struct lcore_pos *pos = ln->pos;
	u32 low, carry, pending = 0, beside_pending = 0;
	void *owner;
	bool gone = false, beside, unheard, never, set_heard, heard_here;

	mutex_lock(&pos->lock);
	owner = ln->owner;
	low = lcore_keep_one_low(ln, owner);
	beside = lcore_keep_alone_on(pos) && lcore_keep_alone_beside(pos, ln, owner);
	/* its owner heard its peer on another lane of its set, held or released before this one */
	set_heard = ln->set_heard || lcore_set_heard(pos, ln, owner);
	ln->set_heard = false;
	mutex_lock(&ln->lock);
	/*
	 * before the lane's state changes: what its owner heard on it, where keep_one acts (its rules alone read
	 * it). Nothing: whichever keep rule ends the lane, its wait is capped (lcore_keep_grace()); and where
	 * keep_one acts across owners, the lane is not kept either (lcore_keep_unheard_drop())
	 */
	never = (lcore_keep_one_on(pos) || !pos->keep_paths) && lcore_never_heard(ln);
	unheard = lcore_keep_alone_on(pos) && never;
	heard_here = !ln->lost && ln->paths_on &&
		     (ln->state == RDMANY_TB_ST_HEARD || (ln->unlock & RDMANY_TB_UNLOCKED_DESC));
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
	if (low && low < ln->hop_out && lcore_keep_one_on(pos)) {
		/* a later lane that never had its paths, its owner having heard the peer: lcore_late_paths() */
		if (!(set_heard && lcore_late_paths(ln, low)))
			gone = lcore_keep_one_drop(ln, low, never, &pending);
	} else if (beside) {
		gone = lcore_keep_alone_drop(ln, never, &beside_pending);
	}
	/*
	 * Not a lane that waits for keep_one's teardown: it waits with its paths whether its owner
	 * heard the peer on it or not, and its sink takes what the peer had sent (lcore_late_paths()).
	 */
	if (!gone && unheard && !ln->go_at)
		gone = lcore_keep_unheard_drop(ln);
	/* a position that keeps no lane: the drained lane a sink for the grace first (lcore_unkept_wait()) */
	if (!gone && !pos->keep_paths && !ln->go_at)
		lcore_unkept_wait(ln, never);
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
	/* parked over its pending frames beside another owner's lane: the same residual case */
	if (!gone && beside_pending) {
		ln->alone_said = true;
		lcore_warn(pos,
			 "lane %u (wire hops %u out %u in): parked with %u transmit descriptors pending while another owner holds a lane at this position (keep_one): toward a peer that has not said it keeps its receive ring across its processes a lane kept after its owner does not stand beside an owned one, but nothing is deactivated over pending frames. Should the peer have no path on its wire hops any more, the host interface may block the other lane until the reset recipe",
			 ln->id, ln->hop_out, ln->hop_in, beside_pending);
		ln->rs.kept1 = true;
		ln->rs.kept1_at = lcore_env_now_ms();
	}
	mutex_unlock(&ln->lock);
	if (gone) {
		list_del(&ln->node);
		lcore_lane_free(ln);
	}
	lcore_keep_one_carry(pos, owner, carry);
	if (heard_here || set_heard)
		lcore_heard_carry(pos, owner);
	mutex_unlock(&pos->lock);
	if (!gone)
		lcore_env_janitor_arm(pos, LCORE_JANITOR_FAST_MS);
}

/*
 * A back end's word: the lane on wire hops hop_out and hop_in held as a sink after its owner (lcore_unkept_wait()) ends
 * now, because a new claim needs what it holds (a back end whose host interface has one ring pair per peer service
 * cannot make the next lane while the sink holds it; lcore_claim() itself ends sinks only when the position's own
 * count of lanes is full, lcore_unkept_sweep()). Only such a lane: no owner, parked, waiting its grace as a sink
 * (LCORE_GO_UNKEPT), nothing pending; it is torn down as the grace's end tears it down (paths, then rings, over nothing
 * pending; rings only where its peer went since, the connection manager having taken its paths), with one line, its
 * status page's reason left as its release set it. -ENOENT: no lane nobody owns on those hops; -EBUSY: one that is
 * not such a sink (a kept lane, one with frames pending), left as it is. The caller holds no lock of the core's.
 */
int lcore_end_sink(struct lcore_pos *pos, u32 hop_out, u32 hop_in)
{
	struct lcore_lane *ln, *found = NULL;
	bool sink = false;

	mutex_lock(&pos->lock);
	list_for_each_entry(ln, &pos->lanes, node)
		if (!ln->owner && ln->hop_out == hop_out && ln->hop_in == hop_in)
			found = ln;
	if (found) {
		mutex_lock(&found->lock);
		sink = found->state == RDMANY_TB_ST_PARKED && found->go_at && found->go_kind == LCORE_GO_UNKEPT &&
		       !lcore_hw_tx_pending(found, NULL);
		if (sink) {
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): the release's sink ended at a new claim during the grace (this position keeps no lane): torn down drained, %llu frames that no owner read taken until now",
				found->id, found->hop_out, found->hop_in,
				(unsigned long long)(found->status->sunk - found->go_sunk));
			/* a sink whose peer went since (lost, its go_at not yet cleared by the janitor): the
			 * connection manager took its paths; as every lost teardown, rings only */
			lcore_stop_hw(found, !found->lost);
		}
		mutex_unlock(&found->lock);
		if (sink) {
			list_del(&found->node);
			lcore_lane_free(found);
		}
	}
	mutex_unlock(&pos->lock);
	return !found ? -ENOENT : sink ? 0 : -EBUSY;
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

/* bell held, lane parked: every receive descriptor the kernel has seen done
 * is given back, aimed at the lane's own receive buffer (descriptor i at slot
 * i), so that the other end's transmit ring empties. Nothing is read.
 *
 * Slot i exists for every descriptor i: lcore_claim_check() refuses a receive
 * buffer smaller than one frame per descriptor (rx_bytes >= ring_size *
 * RDMANY_TB_FRAME), and the geometry of a lane never changes. */
static u32 lcore_sink_fill(struct lcore_lane *ln)
{
	struct lcore_kring *k = &ln->krx;
	u32 size = ln->ring_size, pending, n = 0;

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

/* bell held, lane parked: what the controller has filled is given back (the janitor's pass) */
static u32 lcore_sink_pass(struct lcore_lane *ln)
{
	lcore_reap(ln, false);
	return lcore_sink_fill(ln);
}

/* rounds of the receive ring's reap at an adoption (lcore_adopt_clear()) */
#define LCORE_ADOPT_ROUNDS	4

/*
 * pos->lock and lane->lock held, at the adoption of a parked lane nobody owns, with no transmit
 * descriptor pending (lcore_claim() refuses the claim until then): nothing a previous owner sent or
 * received, and nothing that arrived while nobody owned the lane, is left where the new owner can
 * read it. Before the claim returns, so before the front end hands out a single mmap key: the
 * previous owner's mappings went before its release (the front end takes them back first), and
 * nobody can post on the lane (no owner) or touch its rings (the janitor takes pos->lock).
 *
 * Transmit: the controller reads no slot (nothing pending) and nobody posts, so the whole buffer
 * is zeroed with nothing racing, and every descriptor, none of which the controller holds, is
 * written anew: an address in the lane's own buffer, no time, DONE (so that the kernel's count
 * sees nothing pending: tail = head).
 *
 * Receive: the controller writes into the slots of posted descriptors whenever a frame comes, so
 *   1. the whole buffer is zeroed: every byte that was there when the claim began is 0;
 *   2. what came in meanwhile, or since the janitor's last pass, is reaped (taken by the kernel,
 *      never delivered) and the slot each such frame landed in is zeroed after it landed: the
 *      descriptor is done and not posted, so the controller writes there no more. Repeated while
 *      a round reaps something, up to LCORE_ADOPT_ROUNDS;
 *   3. the descriptors reaped are given back by the sink, without a reap of its own: every one
 *      the kernel took at this adoption has had its slot zeroed. The last one reaped stays the
 *      ring's one empty descriptor; it and every one given back are written anew (descriptor i
 *      at slot i, no time, its word 0 or POSTED).
 * A frame that completes after the last reap is the new owner's first (delivered, as at any
 * adoption: the engine gives back unread what it finds done when it starts); it landed in a slot
 * zeroed before, so what it shows is that frame or zeros, never an older byte.
 *
 * What is not rewritten: a receive descriptor still posted keeps its address until a frame fills
 * it and the ring turns. That address is a slot of the lane's own receive buffer: a lane with a
 * posted receive descriptor aimed anywhere else (a region its owner registered, or an address a
 * process wrote at levels 1 and 2) is never adopted (lcore_rx_foreign(), lcore_claim()).
 */
static void lcore_adopt_clear(struct lcore_lane *ln)
{
	const struct lcore_hw_ops *ops = ln->pos->ops;
	struct lcore_kring *k = &ln->krx;
	u32 size = ln->ring_size, from, to, i, round;
	unsigned long flags;

	ops->buf_clear(ln, true, 0, 0);
	spin_lock_irqsave(&ln->bell, flags);
	for (i = 0; i < size; i++) {
		struct rdmany_tb_desc *d = &ln->ktx.d[i];

		d->addr = ops->slot_addr(ln, true, i % ln->tx_slots);
		d->time = 0;
		WRITE_ONCE(d->word, RDMANY_TB_D_DONE);
	}
	ln->ktx.tail = ln->ktx.head;
	spin_unlock_irqrestore(&ln->bell, flags);

	ops->buf_clear(ln, false, 0, 0);
	for (round = 0; round < LCORE_ADOPT_ROUNDS && ln->rings_on; round++) {
		spin_lock_irqsave(&ln->bell, flags);
		from = k->tail;
		lcore_reap(ln, false);
		to = k->tail;
		spin_unlock_irqrestore(&ln->bell, flags);
		if (from == to)
			break;
		/* in either buffer: at levels 1 and 2 a descriptor may have been aimed anywhere */
		for (i = from; i != to; i = (i + 1) % size) {
			u64 at = READ_ONCE(k->d[i].addr);

			ops->buf_clear(ln, false, at, RDMANY_TB_FRAME);
			ops->buf_clear(ln, true, at, RDMANY_TB_FRAME);
		}
	}
	spin_lock_irqsave(&ln->bell, flags);
	if (ln->rings_on) {
		struct rdmany_tb_desc *d;

		lcore_sink_fill(ln);
		d = &k->d[k->head];
		d->addr = ops->slot_addr(ln, false, k->head);
		d->time = 0;
		WRITE_ONCE(d->word, 0);
	}
	/* What came in while nobody owned the lane says nothing about now (the other end may have gone
	 * since): only a frame that arrives from here on lets this end speak. */
	ln->heard = false;
	spin_unlock_irqrestore(&ln->bell, flags);
}

/*
 * lane->lock held: whether a receive descriptor the controller holds may write outside the lane's own
 * receive buffer, that is an address that is no slot of it: a region its owner registered
 * (RDMANY_TB_CMD_POST_MEM), or any address a process wrote at trust levels 1 and 2. Such a lane is
 * never kept for, nor handed to, another owner: that owner's first frames, up to a ring's worth, would
 * land where its predecessor reads them, and the adoption cannot take a descriptor back from the
 * controller. It is torn down instead, once nothing is pending on its transmit side (R2): at its
 * release, or by the janitor's settle when its frames have left (lcore_settle()); a claim meanwhile is
 * refused (EAGAIN) and the claim after the teardown is fresh (lcore_claim()).
 *
 * Read from the descriptors themselves, not from mem_seen: the kernel's sink and posts, and the
 * library at every trust level, aim at the lane's own slots, so its lanes stay adoptable. The posted
 * range is [tail, head): the kernel's own while it writes the descriptors (level 0; a descriptor done
 * but not yet reaped is skipped: the controller writes there no more), and the controller's, read
 * here, while a process does (levels 1 and 2, before lcore_park() has read them back: at the release
 * itself); a parked lane had both read back when it was parked.
 */
static bool lcore_rx_foreign(struct lcore_lane *ln)
{
	const struct lcore_hw_ops *ops = ln->pos->ops;
	struct lcore_kring *k = &ln->krx;
	u32 size = ln->ring_size, per = ln->chunk_bytes / RDMANY_TB_FRAME, i, c, head, tail;
	unsigned long flags;
	bool foreign = false;

	if (!ln->rings_on || !k->d)
		return false;
	spin_lock_irqsave(&ln->bell, flags);
	head = k->head;
	tail = k->tail;
	if (ln->unlock & RDMANY_TB_UNLOCKED_DESC) {
		u32 w = ops->idx_read(ln, false);

		head = (w & 0xFFFF) % size;
		tail = (w >> 16) % size;
	}
	for (i = tail; i != head && !foreign; i = (i + 1) % size) {
		u64 at = READ_ONCE(k->d[i].addr);

		if (READ_ONCE(k->d[i].word) & RDMANY_TB_D_DONE)
			continue;
		foreign = true;
		for (c = 0; c < ln->rx_chunks && foreign; c++) {
			u64 base = ops->slot_addr(ln, false, c * per);

			if (at >= base && at - base < ln->chunk_bytes && !((at - base) % RDMANY_TB_FRAME))
				foreign = false;
		}
	}
	spin_unlock_irqrestore(&ln->bell, flags);
	return foreign;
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
 *   @via:        none arrived on the lane, but some did on another lane of the same owner at or
 *                after the period's start (lcore_owner_heard()): that lane's id + 1; else 0
 *   @now:        the look's time, in ms
 *   @hold:       stall_ms, never 0 here
 * A look makes the lane a CANDIDATE when descriptors are pending and the consumer has not moved
 * since the previous look. The candidate period starts at the first such look and ends at any
 * look where the consumer has moved or nothing is pending. Once the period has lasted @hold, the
 * lane is in one of two states:
 *   - transmit stalled toward a live peer (LCORE_STALL_LIVE): the peer's frames arrived in the
 *     period, at any of its looks, on the lane or on another lane of its owner (@via);
 *   - waiting for a peer with no receiver (LCORE_STALL_WAITING): none arrived. This is the ordinary
 *     lane whose frames wait for a peer that has gone or runs nothing.
 * A waiting lane whose peer is then heard, its consumer still standing, is stalled.
 *
 * Why a ring that stops with a live peer is abnormal here: the engine above never sends beyond
 * the window its peer granted, so the peer's ring always has room for what is pending. A consumer
 * standing behind pending descriptors while the peer's frames keep arriving is then not the link
 * holding frames back for want of room at the other end, but the transmit side not moving.
 *
 * Heard on another lane of the owner (@via): the lanes of one owner are one process's, a stripe's
 * ring pairs toward the same host, and the peer's process polls every lane of its own stripe. Its
 * frames arriving on one of them while this lane receives nothing and its transmit side stands say
 * that this lane's ring pair has stopped, not the peer's process: a ring that neither receives nor
 * sends (an AMD router's wedged ring, 2026-11-30) is heard on no lane of its own, and was only ever
 * WAITING before. Lanes of other owners say nothing of this lane's peer (another process there may
 * be stopped), so they are not counted.
 */
static enum lcore_stall lcore_stall_judge(struct lcore_stall_crit *c, u32 tx_pending, bool tx_moved,
				      bool rx_moved, u32 via, u64 now, unsigned int hold)
{
	if (!tx_pending || tx_moved) {
		c->cand = false;
		return LCORE_STALL_NONE;
	}
	if (!c->cand) {
		c->cand = true;
		c->heard = false;
		c->via = 0;
		c->since = now;
	}
	if (rx_moved)
		c->heard = true;
	else if (via && !c->via)
		c->via = via;
	if (now - c->since < hold)
		return LCORE_STALL_NONE;
	return c->heard || c->via ? LCORE_STALL_LIVE : LCORE_STALL_WAITING;
}

/*
 * pos->lock held (the janitor's pass): another lane of `ln`'s owner at its position on which the
 * peer's frames were seen arriving at or after `since` (its heard_ms, written by its own looks):
 * that lane's id + 1, or 0. None for a lane nobody owns (parked).
 */
static u32 lcore_owner_heard(struct lcore_lane *ln, u64 since)
{
	struct lcore_lane *o;
	u64 at;

	if (!ln->owner)
		return 0;
	list_for_each_entry(o, &ln->pos->lanes, node) {
		if (o == ln || READ_ONCE(o->owner) != ln->owner)
			continue;
		at = READ_ONCE(o->heard_ms);
		if (at && at >= since)
			return o->id + 1;
	}
	return 0;
}

/*
 * pos->lock held (the janitor's pass), `ln` just judged stalled toward a live peer. Where keep_one
 * acts, another owned lane at the position that has its paths, end-to-end flow control on its
 * receive ring and has heard nothing is the known cause (the bench, 2026-12-01: its credit grants
 * cannot leave toward a far end that does not exist, and the host interface then serves nothing on
 * its other ring pair; it went on again 20 and 48 ms after that lane's end). keep_one's rules end
 * such a lane once it has no owner; one that a live process holds is that process's. Said with the
 * stall, once per stall: a diagnostic, nothing is touched.
 */
static void lcore_stall_beside_say(struct lcore_lane *ln)
{
	struct lcore_lane *o;

	if (!lcore_keep_one_on(ln->pos))
		return;
	list_for_each_entry(o, &ln->pos->lanes, node) {
		if (o == ln || !READ_ONCE(o->owner) || !READ_ONCE(o->paths_on) || READ_ONCE(o->lost) ||
		    READ_ONCE(o->state) != RDMANY_TB_ST_QUIET || READ_ONCE(o->heard_ms) || !(o->e2e & 2))
			continue;
		lcore_warn(ln->pos,
			 "lane %u (wire hops %u out %u in) is stalled beside lane %u (wire hops %u out %u in), which %s holds with its paths and on which nothing was ever heard: on this controller a lane with paths and end-to-end flow control whose far end does not exist stops the host interface's other ring pair within seconds, and that pair goes on again within milliseconds of the lane's end. Start that lane's peer or end its process (the device's attribute lanes names it); a lane left by a process that has ended is not kept",
			 ln->id, ln->hop_out, ln->hop_in, o->id, o->hop_out, o->hop_in,
			 READ_ONCE(o->owner) == ln->owner ? "the same owner" : "another owner");
		return;
	}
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
 * lane->lock held, at the adoption of a parked lane by a new owner (lcore_claim()), its transmit ring
 * enabled anew or not, nothing pending (the claim is refused, EAGAIN, until the previous owner's
 * frames have left): the stall look starts afresh, as when the ring is enabled anew (lcore_tx_renew()).
 * Its base, its candidate and "waiting" were about the previous owner's frames. Kept, the next look
 * compared the consumer with its value at the last look before the adoption, and a candidate period
 * that had begun then went on: a consumer moved by a multiple of the ring's size since (the look
 * reads it modulo that size) read as standing, and the verdict came at that one look, with the
 * previous owner's time (the bench, 2026-12-02: a lane parked with 1 frame of a killed owner, a
 * waiting candidate for 7 s, adopted with its ring as it was; 15 ms after the adoption "transmit
 * stalled toward a live peer ... has not moved for 7195 ms" over a pair that ran normally, and "the
 * stall lasted 7454 ms" at the first look after the pair). The next look is a base: no candidate
 * period of the new owner's begins before its adoption.
 *
 * A stall already shown (a verdict on the previous owner's frames, kept while the lane was parked)
 * ends here, with the line of a look that finds the consumer moved, since it has: nothing is
 * pending. Its length runs to the adoption, which a stalled lane's looks (every LCORE_STALL_CAND_MS)
 * leave within about a period of the move: the bound a look gives too. Carried, the next look would
 * have ended it with the new owner's time in its length, or, over the new owner's frames that stand,
 * given them no verdict of their own (the lane already shown stalled) and the automatic reset's
 * reading a stall counted from before the adoption. The lane's record (stalls, the last one's
 * length) stays.
 *
 * heard_ms goes too. Written by the looks of the previous owner, or of the lane parked (its sink
 * takes the peer's frames), it is what another lane of the new owner reads as its peer heard here
 * (lcore_owner_heard()): kept, a lane of the new owner whose candidate period began before this
 * adoption took a hearing from before it for its own peer's, and went from waiting to "stalled while
 * its peer is heard on lane ... a wedged ring", then to the automatic reset's reading at
 * LCORE_RESET_STALL_MS. Frames that came to another owner say nothing of this owner's peer, as on a
 * lane another owner holds (lcore_stall_judge()). And lcore_stall_beside_say() would pass over this lane,
 * quiet under its new owner, for a hearing of an earlier one. Both readers hold pos->lock, as the
 * claim does.
 */
static void lcore_stall_afresh(struct lcore_lane *ln, u64 now)
{
	if (ln->stalled)
		lcore_stall_end(ln, now, 0, NULL);
	ln->stall_waiting = false;
	ln->stall_based = false;
	memset(&ln->stall_crit, 0, sizeof(ln->stall_crit));
	ln->stall_pending = 0;		/* what the attribute "stall" shows until that look */
	WRITE_ONCE(ln->heard_ms, 0);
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
	if (rx_moved && ln->stall_based)
		WRITE_ONCE(ln->heard_ms, now);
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
		u32 via = rx_moved ? 0 : lcore_owner_heard(ln, ln->stall_crit.cand ? ln->stall_crit.since : now);

		st = lcore_stall_judge(&ln->stall_crit, pending, tx_moved, rx_moved, via, now, hold);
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
			ln->stall_via = ln->stall_crit.heard ? 0 : ln->stall_crit.via;
			ln->stalls++;
			if (!ln->stall_via) {
				lcore_warn(ln->pos,
					 "lane %u (wire hops %u out %u in): transmit stalled toward a live peer: %u transmit descriptors pending, the transmit consumer has not moved for %llu ms, and the peer is heard (its frames keep arriving). Seen when the peer made its receive ring anew while this end kept its transmit ring with end-to-end flow control; it has cleared at this end's next credit sync, within 20 s (the USB4 specification's longest credit-sync period; about 13 s on the router measured); the lane is left as it is",
					 ln->id, ln->hop_out, ln->hop_in, pending, now - ln->stall_from);
			} else {
				char recipe[400];

				lcore_warn(ln->pos,
					 "lane %u (wire hops %u out %u in, rings %u/%u): transmit stalled while its peer is heard on lane %u of the same owner and on none of this lane's own: %u transmit descriptors pending, the transmit consumer has not moved for %llu ms, and nothing has arrived on this lane. Its ring pair takes nothing: on an AMD host router a wedged ring, which does not clear by itself. With auto_reset the automatic reset is asked once the stall has lasted %u ms; otherwise: %s",
					 ln->id, ln->hop_out, ln->hop_in, ln->tx_ring, ln->rx_ring, ln->stall_via - 1,
					 pending, now - ln->stall_from, LCORE_RESET_STALL_MS,
					 ln->pos->ctl ? lcore_recipe(ln->pos->ctl, recipe, sizeof(recipe)) :
					 "no host interface is known for this position");
			}
			lcore_stall_beside_say(ln);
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
				if (ln->go_at)	/* keep_one's teardown waits on this lane: not a second late */
					want = LCORE_JANITOR_FAST_MS;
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
	ctl->by_carry = false;
	ctl->carry = -1;
	ctl->carry_first[0] = 0;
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
	lcore_reset_ask(pos, LCORE_READ_STUCK, lane, why);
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
 * it goes) is taken as a new ring, which is right for a host's first lane after a link-up.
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
	u32 tb;
	int ret;

	*out = NULL;
	*adopted = false;
	ret = lcore_claim_check(&rq);
	if (ret)
		return ret;
	/* a back end that cannot clear a lane's buffers never hands a kept lane to a new owner */
	if (!pos->ops->buf_clear)
		fresh = true;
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
	/* R1's tie-break toward the host cabled now: for the lane this claim makes or adopts */
	tb = lcore_tiebreak_of(pos);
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
	if (old && !fresh && !old->owner && old->state == RDMANY_TB_ST_PARKED && !old->lost) {
		/*
		 * A lane whose receive ring may write outside its own buffer is never adopted
		 * (lcore_rx_foreign()): drained, it goes here as at a fresh claim, before the janitor's
		 * next pass would take it; with frames pending the adoption below refuses the claim
		 * (EAGAIN) until they have left.
		 */
		bool foreign;

		mutex_lock(&old->lock);
		foreign = !lcore_tx_pending(old) && lcore_rx_foreign(old);
		mutex_unlock(&old->lock);
		if (foreign) {
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): a receive descriptor of its previous owner's points outside the lane's own buffer: not adopted; torn down (nothing pending), and the claim makes a fresh lane",
				old->id, old->hop_out, old->hop_in);
			fresh = true;
		}
	}
	if (old && !fresh && !old->owner && old->state == RDMANY_TB_ST_PARKED) {
		/*
		 * A lane a position that keeps no lane holds as a sink after its owner (lcore_unkept_wait()) is not
		 * adopted: its sink ends here, it is torn down drained below, and the claim makes a fresh lane, so
		 * that the next owner pays nothing of an adoption
		 */
		bool sink;

		mutex_lock(&old->lock);
		sink = old->go_at && old->go_kind == LCORE_GO_UNKEPT;
		mutex_unlock(&old->lock);
		if (sink) {
			lcore_log(pos,
				"lane %u (wire hops %u out %u in): a claim of its wire hops comes while it is a sink after its owner (this position keeps no lane): the sink ends, it is torn down drained, and the claim makes a fresh lane",
				old->id, old->hop_out, old->hop_in);
			fresh = true;
		}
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
			u32 pending = lcore_tx_pending(old);

			/*
			 * Not while frames of the previous owner are pending: their slots can be neither
			 * cleared (the controller reads them, and they would leave as zeros) nor handed
			 * over (the new owner would read them). They leave as they were sent, into the
			 * peer's next lane or into its sink: an unowned parked lane at the other end
			 * gives back what it takes (lcore_pos_janitor()), so this is transient while the
			 * peer host has a lane on these hops or makes one. The caller tries again (the
			 * library does, for its adoption wait); said once until the lane is adopted.
			 */
			if (pending) {
				if (!old->adopt_said) {
					old->adopt_said = true;
					lcore_log(pos,
						"lane %u (wire hops %u out %u in): %u transmit descriptors of its previous owner are pending: it is adopted once they have left, and a claim of its wire hops is refused until then (EAGAIN)",
						old->id, old->hop_out, old->hop_in, pending);
				}
				mutex_unlock(&old->lock);
				ret = -EAGAIN;
				goto out;
			}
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
			/*
			 * nothing of the previous owner's frames in the stall look, re-enabled or not, nor in
			 * a suspect controller's watch: its window ends (the halves start again when the next
			 * one opens, lcore_watch_lane()). Kept, a window begun before the adoption, the peer
			 * heard in its first half, could close at the first look after it over the new owner's
			 * frames, the consumer read modulo the ring's size where the snapshot has it: a stuck
			 * verdict on a controller that sends, its ports DOWN. The snapshot stays: with no
			 * restart it still describes this ring (a restart, lcore_tx_renew(), counts from 0 and
			 * drops it). So the previous owner's frames that left since it are seen at the next
			 * look, which ends the suspicion (the controller sent), and the new owner's posts
			 * count from it, as a fresh lane's from its start (lcore_watch_start()).
			 */
			lcore_stall_afresh(old, lcore_env_now_ms());
			old->watch_since = 0;
			/* nothing of the previous owner's, before the front end hands out a key */
			lcore_adopt_clear(old);
			/*
			 * The status page goes to the new owner. Its counts of commands (posts, kicks)
			 * were the previous owner's: from 0. Its counts of descriptors and frames
			 * (tx_posted, rx_posted, sunk) are the lane's, kept across its owners: the
			 * kernel's own count of what the transmit ring consumed goes by them
			 * (lcore_tx_renew()), and the device's attributes "stall" and "lanes" show them
			 * to every local user anyway. unlock and reason are 0 already (lcore_park(), the
			 * release), the state is set below. peer_keeps_rx stays: it is what the
			 * peer's library said of its own receive ring, a fact about the peer host, not
			 * about the previous owner (also shown by the attribute peer_keeps_rx).
			 */
			spin_lock_irqsave(&old->bell, flags);
			old->status->posts = 0;
			old->status->kicks = 0;
			/* QUIET from here (R1), its tie-break taken for the host cabled now */
			old->first_tb = tb == LCORE_TB_FIRST;
			old->quiet_at = lcore_env_now_ms();
			spin_unlock_irqrestore(&old->bell, flags);
			lcore_tiebreak_say(pos, tb);
			old->adopt_said = false;
			old->alone_said = false;
			old->go_at = 0;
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
	/* a lane is about to be made: no lane kept after its owner stays beside it (keep_one) */
	count -= lcore_keep_alone_sweep(pos, NULL, rq.hop_out, rq.hop_in);
	/* a lane held as a sink after its owner (lcore_unkept_wait()) gives way to a claim that needs its room */
	if (count >= RDMANY_TB_MAX_LANES || (lcore_pos_lanes_max(pos) && count >= lcore_pos_lanes_max(pos)))
		count -= lcore_unkept_sweep(pos, rq.hop_out, rq.hop_in);
	ret = -ENOSPC;
	if (count >= RDMANY_TB_MAX_LANES)
		goto out;
	{
		u32 max = lcore_pos_lanes_max(pos);

		if (max && count >= max) {
			lcore_warn(pos,
				 "a claim of wire hops %u out %u in is refused: it would make one more lane beside the %u this position holds (owned or parked), and its lanes_max is %u (the RDMA device's attribute lanes_max, or the module parameter lanes_max)",
				 rq.hop_out, rq.hop_in, count, max);
			goto out;
		}
	}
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
	ln->first_tb = tb == LCORE_TB_FIRST;		/* R1, once its paths are enabled */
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
	lcore_tiebreak_say(pos, tb);
	*out = ln;
	ret = 0;
out:
	/* a kept lane was given its next owner: no other lane kept after its owner stays beside it */
	if (!ret && *adopted)
		lcore_keep_alone_sweep(pos, *out, rq.hop_out, rq.hop_in);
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

/* lane->lock held: lcore_paths(), and a later lane's paths at its owner's release (lcore_late_paths()) */
static int lcore_paths_locked(struct lcore_lane *ln)
{
	const char *missing;
	unsigned long flags;
	int ret = 0;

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
			bool shown = false;

			/* R1's tie-break counts its wait from here: frames can flow from now on */
			spin_lock_irqsave(&ln->bell, flags);
			ln->quiet_at = lcore_env_now_ms();
			spin_unlock_irqrestore(&ln->bell, flags);
			ln->paths_on = true;
			/* QUIET first: a post from here on shows every descriptor it writes (lcore_ring_put()) */
			lcore_set_state(ln, RDMANY_TB_ST_QUIET);
			/*
			 * rx_last_after_paths: the receive descriptor held back is shown now, on an active
			 * transmit path: under end-to-end flow control the grant that showing it sends
			 * reaches the peer (the Mac extension 0.4.3's order). Before the paths, the first
			 * grant of a fresh lane went out with no transmit path and was lost; a ring then
			 * waits for the next credit sync, and AMD's second ring was seen to wait for ever
			 * (2026-11-30). Only where the kernel posts the receive descriptors (trust level 0)
			 */
			spin_lock_irqsave(&ln->bell, flags);
			if (ln->rx_held) {
				ln->rx_held = false;
				wmb();
				ln->pos->ops->idx_write(ln, false, ln->krx.head);
				shown = true;
			}
			spin_unlock_irqrestore(&ln->bell, flags);
			if (shown)
				lcore_log(ln->pos,
					"lane %u (wire hops %u out %u in): its last receive descriptor was shown to the controller after its paths came up (rx_last_after_paths)",
					ln->id, ln->hop_out, ln->hop_in);
			/*
			 * its transmit side is looked at from now on (lcore_stall_look()); an adopted
			 * lane was parked, and the janitor never stops while a lane is parked
			 */
			if (READ_ONCE(lcore_stall_ms))
				lcore_env_janitor_arm(ln->pos, LCORE_JANITOR_FAST_MS);
		}
	}				/* an adopted lane has its paths */
	return ret;
}

int lcore_paths(struct lcore_lane *ln)
{
	int ret;

	mutex_lock(&ln->lock);
	ret = lcore_paths_locked(ln);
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
 * policy (pos->auto_reset: 0 off, 1 asked for, 2 run). The module parameter sets it at every
 * position, 0 by default. Its value "auto" (the parameter's, or root's on a position) applies the
 * rule by what the controller carries, where the back end says it goes by that (ctl->by_carry, the
 * AMD routers): 2 while it carries host-to-host links only, 0 once it carries a device router,
 * which its reset would reset too (lcore_ctl_carry()); 0 elsewhere. Root's 0, 1 or 2 always wins.
 * The default is 0 because a reset of a router while a peer's frame is pending there is suspected
 * of leaving the peer's port in a state only a replug clears (not shown; to be tested on purpose).
 *
 * The readings that ask, each once per episode, at every policy (at 0 for the cheaper release alone)
 * (lcore_reset_look(), lcore_ctl_verdict(); lcore_reset_ask() keeps the first one, wakes the reset work
 * and says nothing):
 *   STUCK     the stuck verdict;
 *   STALL     a live stall verdict that has lasted LCORE_RESET_STALL_MS, two of this end's credit
 *             syncs at the USB4 specification's longest period (linkcore.h), which clear the ordinary
 *             stall;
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
 *   1. it decides. What the controller carries is asked of the back end again first (a device
 *      router that came since the last count turns a default 2 into 0 here). Refused, with one
 *      line: no position of this module attached to the controller; the back end may not reset it
 *      (not a PCI function bound to the stock driver);
 *   1a. the cheaper release, once per reading and at every policy, 0 included (the readings ask at
 *      every level for it; it resets nothing), before anything below (lcore_reset_clear_begin()):
 *      every lane of the controller's positions that nobody owns, parked, with nothing pending, no
 *      pinned page under it and nothing received for LCORE_RESET_QUIET_MS is torn down (a kept lane
 *      whose far end is gone holds an AMD host interface's other ring pair, and its teardown has
 *      released such a hold within milliseconds where the reset came 26 s into it). If any went,
 *      the lane the reading named is looked at again LCORE_RESET_CLEAR_MS later: moving, drained or
 *      gone, the reading no longer holds and nothing more is done; else the decision is taken
 *      again from 1. So no request and no attempt is made, for any reading, before this release
 *      was tried (a guard in lcore_reset_act() keeps it so): a live peer may hold frames for this
 *      end, and a reset loses them. Not run then, with one line, where the lowest policy among its
 *      positions is 0. Refused, with one line: its mark set (once per mark); a
 *      process's pinned pages under a descriptor of any of its lanes (orphans); within
 *      LCORE_RESET_RATE_MS of its last reset (and then it is stopped: the mark) or of its last
 *      request;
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
	"idle", "asked", "users", "back", "control_watch", "light", "clear"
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
 * the position's controller, about the lane `lane` of that position. Where the position's policy
 * asks for it and nothing else is asked or running for that controller, the reading is kept, the
 * cheaper release is still to be made for it (reset.cleared), and the reset work woken; else
 * nothing, and no line.
 */
static void lcore_reset_ask(struct lcore_pos *pos, u32 kind, u32 lane, const char *why)
{
	struct lcore_ctl *ctl = pos->ctl;
	bool arm = false;

	/*
	 * At every level, 0 included: the reset work makes the cheaper release whatever the policy (step 1a). At 0
	 * only where drained lanes are kept (keep_paths: the AMD routers): elsewhere a lane nobody owns is torn down
	 * at its release, or is held as a sink after its owner (lcore_unkept_wait()) that ends by itself after
	 * keep_one_grace_ms (1000 ms by default; root may set it longer for a lane that heard its peer), so the
	 * release would find at most such a sink, and a reading at 0 would mostly wake the reset work to say that
	 * nothing is run. (lcore_reset_look() still reads the lanes there; the ask declines. A level that rises
	 * re-arms the stall's reading only: lcore_pos_level_rose().)
	 */
	if (!ctl || !ctl->ops || (!READ_ONCE(pos->auto_reset) && !pos->keep_paths))
		return;
	mutex_lock(&ctl->lock);
	if (ctl->reset.state == LCORE_RESET_IDLE) {
		WRITE_ONCE(ctl->reset.state, LCORE_RESET_ASKED);
		ctl->reset.kind = kind;
		ctl->reset.pos = pos;
		ctl->reset.lane = lane;
		ctl->reset.cleared = false;
		ctl->reset.clear_lanes = 0;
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

	/* at every level, 0 included: a reading at level 0 asks for the cheaper release alone (lcore_reset_ask(): where
	 * drained lanes are kept; lcore_reset_decide()) */
	if (!pos->ctl || !pos->ctl->ops || !ln->rings_on)
		return;
	pending = lcore_hw_tx_pending(ln, NULL);
	/*
	 * The readings are asked once per episode, and a request the reset work refused (the rate
	 * limit; the mark) was the episode's one. So the controller's generation: raised when root
	 * clears the mark (lcore_pos_reset_clear()) and once the rate limit of a request refused for it
	 * has passed (here). A stall that goes on past it asks again at once.
	 */
	if (READ_ONCE(pos->ctl->reset.rearm_at)) {
		mutex_lock(&pos->ctl->lock);
		if (pos->ctl->reset.rearm_at && now >= pos->ctl->reset.rearm_at) {
			pos->ctl->reset.rearm_at = 0;
			WRITE_ONCE(pos->ctl->reset.gen, pos->ctl->reset.gen + 1);
		}
		mutex_unlock(&pos->ctl->lock);
	}
	if (ln->stalled && (!ln->rs.stall_asked || ln->rs.stall_gen != READ_ONCE(pos->ctl->reset.gen)) &&
	    now - ln->stall_from >= LCORE_RESET_STALL_MS) {
		ln->rs.stall_asked = true;
		ln->rs.stall_gen = READ_ONCE(pos->ctl->reset.gen);
		if (ln->stall_via)
			snprintf(why, sizeof(why),
				 "lane %u's transmit side has stood stalled for %llu ms, beyond two credit syncs at 20 s and a look (%u ms), its peer heard only on lane %u of its owner",
				 ln->id, now - ln->stall_from, LCORE_RESET_STALL_MS, ln->stall_via - 1);
		else
			snprintf(why, sizeof(why),
				 "lane %u's transmit side has stood stalled toward a live peer for %llu ms, beyond two credit syncs at 20 s and a look (%u ms)",
				 ln->id, now - ln->stall_from, LCORE_RESET_STALL_MS);
		lcore_reset_ask(pos, LCORE_READ_STALL, ln->id, why);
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
		lcore_reset_ask(pos, LCORE_READ_REVIVED, ln->id, why);
	}
	if (ln->rs.kept1 && (ln->owner || ln->lost || !pending))
		ln->rs.kept1 = false;
	if (ln->rs.kept1 && now - ln->rs.kept1_at >= LCORE_RESET_KEEP_ONE_MS) {
		ln->rs.kept1 = false;
		snprintf(why, sizeof(why),
			 "lane %u, parked by keep_one with transmit descriptors pending toward a peer that has not said it keeps its receive ring, still holds %u of them %llu ms later",
			 ln->id, pending, now - ln->rs.kept1_at);
		lcore_reset_ask(pos, LCORE_READ_KEEP_ONE, ln->id, why);
	}
	if (ln->lost && !ln->owner && ln->state == RDMANY_TB_ST_PARKED && pending &&
	    !ln->rs.lost_asked && !(pos->present && lcore_same_peer(ln)) &&
	    now - ln->lost_at >= LCORE_RESET_LOST_MS) {
		ln->rs.lost_asked = true;
		snprintf(why, sizeof(why),
			 "lane %u's peer went %llu ms ago with %u transmit descriptors pending and has not been found again",
			 ln->id, now - ln->lost_at, pending);
		lcore_reset_ask(pos, LCORE_READ_DEPARTED, ln->id, why);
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
		"auto reset of %s%s: the links of %u lanes of its positions end for their owners (link_alive 0, reason host-interface reset), so that the processes that drive them stop before the unbind; rings and paths stay as they are until then",
		lcore_ctl_pre(ctl), ctl->name, told);
}

/* ---- the cheaper release before a reset (step 1a) ---- */

/*
 * The reading's lane (reset.lane at reset.pos), its transmit side now: true with its consumer and its pending
 * descriptors where it is there with its rings; false where it is not, or the reading named none (lane 0). Lane ids
 * are reused once a lane is freed: a lane made with the same id at that position since is read as the reading's,
 * and its other indexes then read as "moved" or "drained", as the reading's own would after its end. No lock held:
 * takes the position's lock, then the lane's.
 */
static bool lcore_reset_lane_tx(struct lcore_ctl *ctl, u32 *cons, u32 *pending)
{
	struct lcore_pos *p = ctl->reset.pos;
	struct lcore_lane *ln;
	bool found = false;

	if (!ctl->reset.lane || !p)
		return false;
	mutex_lock(&p->lock);
	list_for_each_entry(ln, &p->lanes, node) {
		if (ln->id != ctl->reset.lane)
			continue;
		mutex_lock(&ln->lock);
		if (lcore_has_hw(ln) && ln->rings_on) {
			*pending = lcore_hw_tx_pending(ln, cons);
			found = true;
		}
		mutex_unlock(&ln->lock);
		break;
	}
	mutex_unlock(&p->lock);
	return found;
}

/*
 * The cheaper release at one of the controller's positions: every lane that nobody owns, parked, its peer not gone,
 * its rings running, with no transmit descriptor pending, no orphan (no process's pinned page under a descriptor)
 * and nothing received for LCORE_RESET_QUIET_MS (the janitor's quiet passes, LCORE_JANITOR_FAST_MS apart at least) is
 * torn down as root's teardown takes a drained lane: paths, then rings, over nothing pending (R2 holds), one line
 * each; the last test is made again here, the receive ring reaped now. Why these and no others: an owned lane is a
 * process's; one with frames pending may not be deactivated (R2); one with an orphan holds a process's pages; one on
 * which the peer's frames still arrive is in use by the peer, which may hold frames for it; one whose peer said it
 * keeps its receive ring across its processes has a far end that the peer keeps (its paths and its receive ring with
 * end-to-end flow control), so it holds nothing here, and its teardown would leave the PEER's kept lane without a far
 * end (on an AMD peer, the hold there): keep_one's rules never take it either; a lost one is the lost rules' and the
 * lighter step's. What is left is a lane kept
 * after its owner whose far end has gone quiet: on an AMD host interface, the kind whose receive ring's end-to-end
 * credit grants cannot leave once its far end is gone, which holds the host interface's other ring pair (the bench,
 * 2026-12-01: such a hold was released within 54 ms of that lane's teardown, where the automatic reset had come 26 s
 * into it). Returns the lanes torn down. No lock held: takes the position's lock, then each lane's.
 */
static unsigned int lcore_reset_clear_pos(struct lcore_pos *p, struct lcore_ctl *ctl)
{
	struct lcore_lane *ln, *tmp;
	unsigned long flags;
	unsigned int n = 0;

	mutex_lock(&p->lock);
	list_for_each_entry_safe(ln, tmp, &p->lanes, node) {
		bool go;

		mutex_lock(&ln->lock);
		go = !ln->owner && ln->state == RDMANY_TB_ST_PARKED && !ln->lost && !ln->peer_keeps_rx &&
		     lcore_has_hw(ln) && ln->rings_on && !lcore_hw_tx_pending(ln, NULL) && !ln->norphans &&
		     list_empty(&ln->orphans) && ln->quiet_passes >= LCORE_RESET_QUIET_MS / LCORE_JANITOR_FAST_MS;
		if (go) {
			/*
			 * The janitor's count of quiet passes is as old as its last pass (up to LCORE_JANITOR_SLOW_MS
			 * at a quiet lane's slow rate): what came since is read now, by a pass of the sink of its
			 * own, and a lane that took anything is left (the peer's next process may have just sent
			 * its hello on it: torn down now, that hello would face nothing)
			 */
			spin_lock_irqsave(&ln->bell, flags);
			if (lcore_sink_pass(ln)) {
				ln->quiet_passes = 0;
				go = false;
			}
			spin_unlock_irqrestore(&ln->bell, flags);
		}
		if (go) {
			lcore_log(p,
				"lane %u (wire hops %u out %u in): no owner, nothing pending, nothing received for a second or more: torn down before an automatic reset of %s%s is considered (%s): a lane kept after its owner whose far end is gone can hold the host interface's other ring pair, and its teardown is the cheaper release",
				ln->id, ln->hop_out, ln->hop_in, lcore_ctl_pre(ctl), ctl->name, ctl->reset.why);
			lcore_stop_hw(ln, true);
		}
		mutex_unlock(&ln->lock);
		if (go) {
			list_del(&ln->node);
			lcore_lane_free(ln);
			n++;
		}
	}
	mutex_unlock(&p->lock);
	return n;
}

/*
 * Step 1a, once per reading (reset.cleared, which lcore_reset_ask() clears): the reading's lane is noted, then the
 * cheaper release is made at every position of the controller. Returns the delay to the look that follows (state
 * CLEAR, lcore_reset_clear_look()), or 0 when nothing was torn down: the decision then goes on at once, with no line
 * (nothing was done, and there is nothing to wait for).
 *
 * The wait is the reset work's own next run, LCORE_RESET_CLEAR_MS later (its delayed work item, the environment's
 * lcore_env_reset_arm()): the reset work runs in process context with no lock of the core's held between its steps,
 * may sleep inside a step (a teardown disables paths through the stock driver), and nothing waits on it under a lock.
 * The janitor of each position still attached is armed at once, under the controller's lock (a position that a
 * back end is ending is detached first, under that lock, and its slow work cancelled after: lcore_kpos_stop()), so
 * that its stall look sees the lane's transmit side within that time.
 */
static unsigned int lcore_reset_clear_begin(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP], *p;
	struct lcore_reset *r = &ctl->reset;
	unsigned int n, i, went = 0;

	r->cleared = true;
	r->clear_cons = 0;
	r->clear_pending = 0;
	r->clear_found = lcore_reset_lane_tx(ctl, &r->clear_cons, &r->clear_pending);
	n = lcore_ctl_snap(ctl, snap);
	for (i = 0; i < n && i < LCORE_CTL_SNAP; i++)
		went += lcore_reset_clear_pos(snap[i], ctl);
	r->clear_lanes = went;
	if (!went)
		return 0;
	mutex_lock(&ctl->lock);
	list_for_each_entry(p, &ctl->positions, ctl_node)
		lcore_env_janitor_arm(p, 0);
	mutex_unlock(&ctl->lock);
	lcore_log(r->pos,
		"auto reset of %s%s (%s): first the cheaper release: %u lanes without an owner, drained and quiet, torn down at its positions; lane %u is looked at again in %u ms",
		lcore_ctl_pre(ctl), ctl->name, r->why, went, r->lane, LCORE_RESET_CLEAR_MS);
	lcore_reset_state(ctl, LCORE_RESET_CLEAR, now);
	return LCORE_RESET_CLEAR_MS;
}

static unsigned int lcore_reset_decide(struct lcore_ctl *ctl, u64 now);

/*
 * The reading's lane moved after the cheaper release but still holds frames: a reading of frames that do not leave
 * (after keep_one, after a revival) is watched again from now, so that it asks again should they stand once more
 * (a stall asks again by itself: its lane's stall ends at the janitor's next look, lcore_stall_end()). Takes the
 * position's lock, then the lane's.
 */
static void lcore_reset_rearm(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_pos *p = ctl->reset.pos;
	struct lcore_lane *ln;

	mutex_lock(&p->lock);
	list_for_each_entry(ln, &p->lanes, node) {
		if (ln->id != ctl->reset.lane)
			continue;
		mutex_lock(&ln->lock);
		if (!ln->owner && !ln->lost && lcore_has_hw(ln) && ln->rings_on) {
			if (ctl->reset.kind == LCORE_READ_KEEP_ONE) {
				ln->rs.kept1 = true;
				ln->rs.kept1_at = now;
			} else if (ctl->reset.kind == LCORE_READ_REVIVED) {
				ln->rs.revived = true;
				ln->rs.revived_at = now;
				ln->rs.revived_pending = lcore_hw_tx_pending(ln, NULL);
				ln->rs.revived_sunk = ln->status->sunk;
			}
		}
		mutex_unlock(&ln->lock);
		break;
	}
	mutex_unlock(&p->lock);
}

/*
 * State CLEAR, LCORE_RESET_CLEAR_MS after the cheaper release: the reading's lane looked at again, where the reading
 * is about that lane's transmit side not moving (a stall, frames that do not leave after a revival or after
 * keep_one) and the lane was there at the release. Gone, drained, or its transmit consumer moved since: the reading
 * no longer holds, one line, nothing more (a stall that comes back asks again: its lane's stall ends at the
 * janitor's next look, lcore_stall_end()). Otherwise, and for a stuck verdict (which has stopped the controller, and
 * which only a reset or root lifts) or a departure (whose control watch and lighter step follow), the decision is
 * taken again from its start, the release made.
 */
static unsigned int lcore_reset_clear_look(struct lcore_ctl *ctl, u64 now)
{
	struct lcore_reset *r = &ctl->reset;
	const char *pre = lcore_ctl_pre(ctl), *ended = NULL;
	u32 cons = 0, pending = 0;

	if (now - r->since < LCORE_RESET_CLEAR_MS)
		return LCORE_RESET_CLEAR_MS - (unsigned int)(now - r->since);
	if (r->clear_found &&
	    (r->kind == LCORE_READ_STALL || r->kind == LCORE_READ_REVIVED || r->kind == LCORE_READ_KEEP_ONE)) {
		if (!lcore_reset_lane_tx(ctl, &cons, &pending))
			ended = "is gone (released, or its rings stopped)";
		else if (!pending)
			ended = "has nothing pending any more";
		else if (cons != r->clear_cons)
			ended = "sends again (its transmit consumer moved)";
		if (ended) {
			lcore_log(r->pos,
				"auto reset of %s%s not run (%s): after the cheaper release (%u lanes without an owner torn down), lane %u %s: the reading no longer holds",
				pre, ctl->name, r->why, r->clear_lanes, r->lane, ended);
			lcore_reset_state(ctl, LCORE_RESET_IDLE, now);
			if (pending && r->kind != LCORE_READ_STALL)
				lcore_reset_rearm(ctl, now);
			return 0;
		}
		lcore_log(r->pos,
			"auto reset of %s%s (%s): lane %u still stands %llu ms after the cheaper release (%u lanes without an owner torn down; %u transmit descriptors pending, its consumer where it was): the decision goes on",
			pre, ctl->name, r->why, r->lane, now - r->since, r->clear_lanes, pending);
	} else {
		lcore_log(r->pos,
			"auto reset of %s%s (%s): the cheaper release made (%u lanes without an owner torn down); a %s reading's lane is not looked at again: the decision goes on",
			pre, ctl->name, r->why, r->clear_lanes, lcore_read_tag[r->kind]);
	}
	lcore_reset_state(ctl, LCORE_RESET_ASKED, now);
	return lcore_reset_decide(ctl, now);
}

/*
 * Step 1's first look: what the controller carries now, asked of the back end, where its positions' default goes
 * by it (a device router that came since the last count makes a default 2 a 0 before the census reads it).
 */
static void lcore_ctl_carry_look(struct lcore_ctl *ctl)
{
	char first[sizeof(ctl->carry_first)] = "";
	int n;

	if (!READ_ONCE(ctl->by_carry) || !ctl->ops->carries)
		return;
	n = ctl->ops->carries(ctl, first, sizeof(first));
	lcore_ctl_carry(ctl, n, first);
}

/*
 * Policy 2's attempt, before each of its later steps (the lighter step's end, the users' wait, the unbind): what the
 * controller carries is counted again and the census taken (into *c, snap), and where the lowest level of its
 * positions is no longer 2 (a device router came since the decision, or root lowered it), the attempt ends there
 * with one line, cleanly (no mark: nothing failed) and nothing unbound. True: it ended. A controller with no position
 * attached any more goes on as before (the unbind then ends nothing of this module's).
 */
static bool lcore_reset_level_falls(struct lcore_ctl *ctl, struct lcore_census *c, struct lcore_pos **snap)
{
	lcore_ctl_carry_look(ctl);
	lcore_census(ctl, c, snap);
	if (!c->low || c->level >= 2)
		return false;
	lcore_warn(ctl->reset.pos,
		 "the automatic reset of %s%s (auto_reset=2, because %s) ends before the unbind: its position %s has auto_reset %u now%s; nothing was unbound or reset",
		 lcore_ctl_pre(ctl), ctl->name, ctl->reset.why, c->low->where, c->level,
		 READ_ONCE(ctl->carry) > 0 ? " (the host interface carries a device router since the decision)" : "");
	lcore_reset_close(ctl, false);
	return true;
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

	/*
	 * (2) of the rule, kept here where every path to a request or an attempt meets: none before the cheaper
	 * release was tried for this reading. The decision makes it first (step 1a); a path that came here
	 * without it is sent back to the decision, which makes it.
	 */
	if (!ctl->reset.cleared) {
		lcore_reset_state(ctl, LCORE_RESET_ASKED, now);
		return lcore_reset_decide(ctl, now);
	}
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

	lcore_ctl_carry_look(ctl);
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
	ret = ctl->ops->may_reset(ctl, why, sizeof(why));
	if (ret && !c.level) {
		lcore_log(rp, "auto reset of %s%s not run (%s): its position %s has auto_reset 0",
			pre, ctl->name, ctl->reset.why, c.low->where);
		goto idle;
	}
	if (ret) {
		lcore_warn(rp, "auto reset of %s%s refused (%s): %s (%d)",
			 pre, ctl->name, ctl->reset.why, why, ret);
		goto idle;
	}
	/*
	 * step 1a: the cheaper release, once per reading and at every level, 0 included (it resets nothing); if it
	 * tore anything down, its look comes first
	 */
	if (!ctl->reset.cleared) {
		unsigned int wait = lcore_reset_clear_begin(ctl, now);

		if (wait)
			return wait;
	}
	if (!c.level) {
		lcore_log(rp, "auto reset of %s%s not run (%s): its position %s has auto_reset 0",
			pre, ctl->name, ctl->reset.why, c.low->where);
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
	/* a request refused for the rate limit of policy 1: the readings may ask again once it has passed */
	if (!mark && !stop && !c.orphans && c.level == 1 && asked_ever && since_asked < LCORE_RESET_RATE_MS)
		ctl->reset.rearm_at = ctl->reset.asked + LCORE_RESET_RATE_MS;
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
		struct lcore_pos *snap[LCORE_CTL_SNAP];
		struct lcore_census c;

		/* up to LCORE_RESET_LIGHT_MS since the decision: counted again before the lanes are told */
		if (lcore_reset_level_falls(ctl, &c, snap))
			return 0;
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

	/*
	 * What the controller carries, counted again at each step of the wait (seconds may pass between the
	 * decision and the unbind): a device router that came meanwhile makes a default 2 a 0, which ends the
	 * attempt here, first, whether users are still there or not
	 */
	if (lcore_reset_level_falls(ctl, &c, snap))
		return 0;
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
	case LCORE_RESET_CLEAR:
		return lcore_reset_clear_look(ctl, now);
	}
	return 0;
}

/*
 * pos->lock held (ctl->lock is taken here, after it): the position's level rose. A stall's reading is asked once per
 * episode, and one spent at a lower level (at 0 it asked for the cheaper release alone) would not ask again for the
 * rest of the stall: the controller's generation is raised, so that a stall still standing asks again at its next
 * look (lcore_reset_look()), as after root's clear of the mark.
 */
static void lcore_pos_level_rose(struct lcore_pos *pos, u32 was, u32 now_level)
{
	struct lcore_ctl *ctl = pos->ctl;

	if (!ctl || now_level <= was)
		return;
	mutex_lock(&ctl->lock);
	WRITE_ONCE(ctl->reset.gen, ctl->reset.gen + 1);
	mutex_unlock(&ctl->lock);
}

int lcore_pos_set_auto_reset(struct lcore_pos *pos, u32 level)
{
	u32 was;

	if (level > 2)
		return -EINVAL;
	mutex_lock(&pos->lock);
	was = pos->auto_reset;
	WRITE_ONCE(pos->auto_reset, level);
	pos->auto_reset_set = true;	/* root's: what the controller carries no longer changes it */
	lcore_pos_level_rose(pos, was, level);
	mutex_unlock(&pos->lock);
	return 0;
}

/* ---- the default of the policy auto_reset by what the controller carries ---------------------------- */

/*
 * What it is for: the automatic reset resets the whole host interface (one PCI function), and with it every device
 * its domain carries (a dock, an enclosure, a display adapter: whatever tunnels PCIe, USB3 or DisplayPort through a
 * device router behind it), not only the host-to-host links this module drives. So where the back end says the
 * default goes by what the controller carries (ctl->by_carry: the AMD routers, where the automatic reset is wanted),
 * a position whose level was not set gets 2 while the controller carries host-to-host links only, and 0 once it
 * carries a device router; elsewhere its default stays 0. A level root set (the RDMA device's attribute auto_reset),
 * or that the module parameter set at every position, always wins; root's "auto" gives the position back to its
 * default. With several positions on one controller the lowest level applies (lcore_reset_decide()), as before.
 *
 * pos->lock held: the position's default under the controller's count; one line where it changes (and the first
 * time); a set level stays, with one line when device routers come under a level above 0. `came`: the controller
 * carries device routers where its last count had none (or there was none yet).
 */
static void lcore_pos_carry_locked(struct lcore_pos *p, struct lcore_ctl *ctl, int devices, const char *first, bool came)
{
	u32 want = devices ? 0 : 2, was = p->auto_reset;

	if (p->auto_reset_set) {
		if (came && READ_ONCE(p->auto_reset))
			lcore_warn(p,
				 "auto_reset %u, set by root or by the module parameter, stays: %s%s now carries %d device routers (%s first), which its automatic reset would reset too",
				 READ_ONCE(p->auto_reset), lcore_ctl_pre(ctl), ctl->name, devices, first);
		return;
	}
	WRITE_ONCE(p->auto_reset, want);
	lcore_pos_level_rose(p, was, want);
	if (p->carry_said == want + 1)
		return;
	p->carry_said = want + 1;
	if (want)
		lcore_log(p,
			"auto_reset 2 (auto, by what its router carries): %s%s carries host-to-host links only (no device router), so its automatic reset would reset no device; root may set it otherwise (the RDMA device's attribute auto_reset)",
			lcore_ctl_pre(ctl), ctl->name);
	else
		lcore_log(p,
			"auto_reset 0 (auto, by what its router carries): %s%s carries %d device routers (%s first) beside its hosts, and its automatic reset would reset them too; root may still set it (the RDMA device's attribute auto_reset)",
			lcore_ctl_pre(ctl), ctl->name, devices, first);
}

void lcore_ctl_carry(struct lcore_ctl *ctl, int devices, const char *first)
{
	struct lcore_pos *snap[LCORE_CTL_SNAP];
	char name[sizeof(ctl->carry_first)];
	unsigned int n, i;
	bool came;

	if (!READ_ONCE(ctl->by_carry) || devices < 0)
		return;
	snprintf(name, sizeof(name), "%s", devices && first && *first ? first : devices ? "unnamed" : "");
	mutex_lock(&ctl->lock);
	came = devices && ctl->carry <= 0;
	ctl->carry = devices;
	snprintf(ctl->carry_first, sizeof(ctl->carry_first), "%s", name);
	mutex_unlock(&ctl->lock);
	/* the positions attached now (a position whose back end is ending it is detached first: not touched) */
	n = lcore_ctl_snap(ctl, snap);
	for (i = 0; i < n && i < LCORE_CTL_SNAP; i++) {
		mutex_lock(&snap[i]->lock);
		if (!snap[i]->dead)
			lcore_pos_carry_locked(snap[i], ctl, devices, name, came);
		mutex_unlock(&snap[i]->lock);
	}
}

void lcore_pos_auto_reset_default(struct lcore_pos *pos)
{
	struct lcore_ctl *ctl = pos->ctl;
	char first[sizeof(ctl->carry_first)] = "";
	int carry = -1;

	if (ctl) {
		mutex_lock(&ctl->lock);
		if (ctl->by_carry)
			carry = ctl->carry;
		snprintf(first, sizeof(first), "%s", ctl->carry_first);
		mutex_unlock(&ctl->lock);
	}
	mutex_lock(&pos->lock);
	pos->auto_reset_set = false;
	pos->carry_said = 0;
	if (carry >= 0) {
		lcore_pos_carry_locked(pos, ctl, carry, first, false);
	} else {
		/* not by what it carries, or nothing told yet (then the next count sets it) */
		WRITE_ONCE(pos->auto_reset, 0);
		lcore_log(pos, "auto_reset 0 (auto)%s",
			ctl && ctl->by_carry ? ": until what its host interface carries is counted" :
					       ": this host interface's policy does not go by what it carries");
	}
	mutex_unlock(&pos->lock);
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
		/* a reading that asked and was refused for the mark, a stall still standing, asks again */
		WRITE_ONCE(ctl->reset.gen, ctl->reset.gen + 1);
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
	i->set = READ_ONCE(pos->auto_reset_set);
	i->carry = -1;
	i->state = "none";
	if (!ctl)
		return;
	mutex_lock(&ctl->lock);
	if (ctl->by_carry)
		i->carry = ctl->carry;
	i->state = lcore_reset_state_name[ctl->reset.state];
	i->mark = ctl->reset.mark;
	i->reset_ever = ctl->reset.reset_ever;
	i->since_reset_ms = lcore_env_now_ms() - ctl->reset.last;
	mutex_unlock(&ctl->lock);
}
