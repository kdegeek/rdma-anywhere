/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kmed.c - the rules of kernel-mediated mode and the interface's shared
 * checks (kmed.h). No system dependency: compiled into the kernel extension
 * and, as it is, into the user-level tests (tests/test_kmed.c).
 */
#include "kmed.h"

/* an ordinary kernel-mediated lane: the queue flags and the transmit command modes when the claim leaves
 * them unset */
#define KMED_TX_QFLAGS          4u
#define KMED_RX_QFLAGS          0u
#define KMED_TX_MODE            2u

static int kmed_has_hw(const struct kmed_lane *k)
{
	return k->state == RTBM_ST_SETUP || k->state == RTBM_ST_QUIET || k->state == RTBM_ST_HEARD ||
	       k->state == RTBM_ST_PARKED;
}

/* every change of state goes through here: `gen` tells the shell to publish */
static void kmed_set_state(struct kmed_lane *k, uint32_t state)
{
	if (k->state != state) {
		k->state = state;
		k->gen++;
	}
}

static enum kmed_act kmed_stop(struct kmed_lane *k)
{
	k->stopping = 1;
	return KMED_ACT_TEARDOWN;
}

/* no claim's posting under way, nothing held (post_paths, paths_first and rx_short are the lane's: set at a fresh
 * claim, kept across kmed_rx_posting(), cleared with the lane) */
static void kmed_posting_clear(struct kmed_lane *k)
{
	k->posting = 0;
	k->post_before = 0;
	k->post_n = 0;
	k->post_fresh = 0;
	k->post_given = 0;
	k->post_frames = 0;
	k->post_back = 0;
	k->post_tail = 0;
	k->held_n = 0;
	k->held_head = 0;
}

void kmed_init(struct kmed_lane *k)
{
	*k = (struct kmed_lane){ .state = RTBM_ST_NONE };
}

/* no slot marked for zeroing at its command's completion */
static void kmed_marks_clear(struct kmed_lane *k)
{
	__builtin_memset(k->tx_clear, 0, sizeof(k->tx_clear));
	__builtin_memset(k->rx_clear, 0, sizeof(k->rx_clear));
	k->clear_n = 0;
}

/* the geometry a claim asks, defaults resolved; the hops as asked */
static void kmed_geom_asked(const struct rtbm_claim *rq, struct kmed_geom *g)
{
	*g = (struct kmed_geom){ 0 };
	g->ring_size = rq->ring_size ? rq->ring_size : RTBM_RING_DEFAULT;
	g->e2e = rq->e2e;
	g->tx_qflags = rq->tx_qflags == RTBM_UNSET32 ? KMED_TX_QFLAGS : rq->tx_qflags;
	g->rx_qflags = rq->rx_qflags == RTBM_UNSET32 ? KMED_RX_QFLAGS : rq->rx_qflags;
	if (!rq->hop_out || (rq->flags & RTBM_CLAIM_FIRST_FREE)) {
		g->hop_start = rq->hop_out ? rq->hop_out : RTBM_HOP_FIRST;
		g->hop_out = 0;
	} else {
		g->hop_out = rq->hop_out;
	}
	g->hop_in_same = !rq->hop_in;
	g->hop_in = rq->hop_in;
}

/* R4: is the parked lane `have` the lane `want` asks for? */
static int kmed_geom_match(const struct kmed_geom *have, const struct kmed_geom *want)
{
	if (have->ring_size != want->ring_size || have->e2e != want->e2e || have->tx_qflags != want->tx_qflags ||
	    have->rx_qflags != want->rx_qflags)
		return 0;
	if (want->hop_start ? have->hop_out < want->hop_start : have->hop_out != want->hop_out)
		return 0;
	if (want->hop_in_same ? have->hop_in != have->hop_out : have->hop_in != want->hop_in)
		return 0;
	return 1;
}

enum kmed_res kmed_claim(struct kmed_lane *k, const struct rtbm_claim *rq, enum kmed_claim_kind *kind)
{
	struct kmed_geom want;

	*kind = 0;
	if (rq->mode != RTBM_MODE_KMED)
		return KMED_BAD;
	if (k->state == RTBM_ST_LEAKED)
		return KMED_LEAKED;
	if (k->state == RTBM_ST_LOST)
		return KMED_GONE;
	if (k->stopping)
		return KMED_AGAIN;
	if (k->owned)
		return KMED_BUSY;
	kmed_geom_asked(rq, &want);
	if (k->state == RTBM_ST_PARKED && k->grace) {
		/* the release's grace: nothing of the previous owner is pending, so the claim is never refused and
		 * never waits. The lane goes first and the claim makes a fresh one, whose receive log counts from
		 * descriptor 0 (the library's early receive), as any fresh lane's: an adoption would lose that for the
		 * new owner's life. What the peer still held for the owner that left lands in the fresh lane, where the
		 * engine's session check drops it as a stray */
		kmed_stop(k);
		*kind = KMED_CLAIM_TEARDOWN_FIRST;
		return KMED_OK;
	}
	if (k->state == RTBM_ST_PARKED) {
		if (!(rq->flags & RTBM_CLAIM_REMAKE) && kmed_geom_match(&k->geom, &want)) {
			/* H4: not while a command of the previous owner is with the family. Its slot holds that
			 * owner's frame, which can neither be zeroed while the controller reads it nor be handed to the
			 * next owner's maps; it is zeroed at the command's completion (kmed_done_clear), and the claim
			 * is answered "try again" until then */
			if (k->tx_out)
				return KMED_AGAIN;
			/* R4: taken over as it is. Only a frame that comes in from now on is heard. The frames sunk
			 * while it was parked moved its receive ring without the log: the log no longer counts from
			 * the ring's start. */
			k->owned = 1;
			k->eager = (rq->flags & RTBM_CLAIM_EAGER) != 0;
			k->keep = (rq->flags & RTBM_CLAIM_KEEP) != 0;
			k->claim_flags = rq->flags;
			k->heard = 0;
			k->reason = 0;
			k->log_from_start = 0;
			k->adoptions++;
			k->adopted = 1;
			k->grace = 0;
			kmed_set_state(k, RTBM_ST_QUIET);
			*kind = KMED_CLAIM_ADOPTED;
			return KMED_OK;
		}
		if (k->tx_out)
			return KMED_BUSY;	/* another geometry, or a remake, over pending frames: the lane stays
						 * parked (an administrator's TEARDOWN can take it down) */
		/* another geometry, or a remake, and nothing is pending any more (a kept lane, or one that
		 * drained before the janitor's next tick): the lane goes first */
		kmed_stop(k);
		*kind = KMED_CLAIM_TEARDOWN_FIRST;
		return KMED_OK;
	}
	if (k->state != RTBM_ST_NONE && k->state != RTBM_ST_STOPPED)
		return KMED_BUSY;
	k->geom = want;
	k->owned = 1;
	k->eager = (rq->flags & RTBM_CLAIM_EAGER) != 0;
	k->keep = (rq->flags & RTBM_CLAIM_KEEP) != 0;
	k->claim_flags = rq->flags;
	k->heard = 0;
	k->lost = 0;
	k->tx_out = 0;
	k->rx_out = 0;
	k->moved = 0;
	k->quiet_ticks = 0;
	k->reason = 0;
	kmed_posting_clear(k);
	k->post_paths = 0;		/* the receive commands but the last go before the paths */
	k->paths_first = 0;
	k->rx_short = 0;
	k->log_from_start = 1;		/* the shell's fresh status page starts the log at 0 before the rings start */
	kmed_marks_clear(k);		/* fresh buffers: nothing of anyone before */
	k->adopted = 0;
	k->grace = 0;
	kmed_set_state(k, RTBM_ST_SETUP);
	*kind = KMED_CLAIM_FRESH;
	return KMED_OK;
}

void kmed_set_hops(struct kmed_lane *k, uint32_t hop_out, uint32_t hop_in)
{
	k->geom.hop_out = hop_out;
	k->geom.hop_in = hop_in;
}

enum kmed_act kmed_setup_failed(struct kmed_lane *k)
{
	k->owned = 0;
	if (k->state != RTBM_ST_SETUP || k->stopping)
		return KMED_ACT_NONE;
	k->reason = RTBM_END_RELEASE;
	return kmed_stop(k);
}

enum kmed_res kmed_rx_posting(struct kmed_lane *k, uint32_t n)
{
	if (k->stopping)
		return KMED_OFFLINE;
	if (!k->owned || k->state != RTBM_ST_SETUP || k->posting || !n || n > RTBM_RX_SLOTS)
		return KMED_BAD;
	kmed_posting_clear(k);
	k->posting = 1;
	k->post_n = n;
	return KMED_OK;
}

int kmed_rx_next(struct kmed_lane *k, uint32_t *slot)
{
	*slot = 0;
	if (!k->posting || k->stopping || k->post_fresh >= k->post_n)
		return 0;
	/* before the paths, all but the last: the last one's post is expected to send the receive ring's credit grant
	 * (end-to-end flow control), which must find the transmit path active; and nothing more once the fallback is
	 * decided (a refused command is not handed out again before the paths) */
	if (!k->post_paths && (k->paths_first || k->post_fresh + 1 >= k->post_n))
		return 0;
	/* only commands never posted: a held one waits for the end of SETUP (kmed_rx_tail), so that a peer filling
	 * a descriptor in every submit cannot keep the claim from ending */
	k->post_given++;
	*slot = k->post_fresh++;
	if (!k->post_paths)
		k->post_before++;
	return 1;
}

enum kmed_res kmed_paths_on(struct kmed_lane *k)
{
	if (k->stopping)
		return KMED_OFFLINE;
	if (!k->owned || k->state != RTBM_ST_SETUP || k->post_paths)
		return KMED_BAD;
	k->post_paths = 1;
	return KMED_OK;
}

enum kmed_res kmed_paths_first(struct kmed_lane *k)
{
	if (k->stopping)
		return KMED_OFFLINE;
	if (!k->owned || k->state != RTBM_ST_SETUP || k->post_paths)
		return KMED_BAD;
	k->paths_first = 1;
	return KMED_OK;
}

enum kmed_res kmed_rx_refused(struct kmed_lane *k, uint32_t slot)
{
	if (k->stopping)
		return KMED_OFFLINE;
	/* once: the command kmed_rx_next() handed out last, and only before the fallback is decided (it hands out
	 * nothing more then, so the one before was submitted) */
	if (!k->owned || k->state != RTBM_ST_SETUP || !k->posting || k->post_paths || k->paths_first || !k->post_fresh ||
	    slot != k->post_fresh - 1)
		return KMED_BAD;
	/* handed out again after the paths, as a command never posted */
	k->post_fresh--;
	k->post_given--;
	k->post_before--;
	k->paths_first = 1;
	/* the family's ring after a refused submit is not known: "frame n at descriptor n" is no longer vouched for */
	k->log_from_start = 0;
	return KMED_OK;
}

int kmed_rx_early_back(const struct kmed_lane *k)
{
	return k->posting && !k->post_paths && (k->post_back || k->rx_out != k->post_before);
}

enum kmed_res kmed_rings_started(struct kmed_lane *k)
{
	if (k->stopping)
		return KMED_OFFLINE;
	if (!k->owned || k->state != RTBM_ST_SETUP || !k->post_paths)
		return KMED_BAD;
	if (k->posting && k->post_fresh < k->post_n)
		return KMED_BAD;	/* a receive command never posted: it would be out of rotation for good */
	k->posting = 0;
	/* R1 ends at the first clean frame, also one that came in while the claim posted (heard was cleared by
	 * the claim; only a completion of this lane's posting can have set it since) */
	kmed_set_state(k, k->heard ? RTBM_ST_HEARD : RTBM_ST_QUIET);
	return KMED_OK;
}

uint32_t kmed_claim_end(struct kmed_lane *k)
{
	uint32_t in = k->rx_out + k->held_n;

	k->rx_short = k->post_n > in ? k->post_n - in : 0;
	return k->rx_short;
}

int kmed_rx_tail(struct kmed_lane *k, uint32_t *slot)
{
	*slot = 0;
	if (!k->held_n || k->posting || k->stopping || !k->owned ||
	    (k->state != RTBM_ST_QUIET && k->state != RTBM_ST_HEARD))
		return 0;
	k->post_given++;
	k->post_tail++;
	*slot = k->held[k->held_head];
	k->held_head = (k->held_head + 1) % RTBM_RX_SLOTS;
	k->held_n--;
	return 1;
}

void kmed_rx_posted(struct kmed_lane *k, uint32_t n)
{
	k->rx_out += n;
}

void kmed_rx_unposted(struct kmed_lane *k)
{
	if (k->rx_out)
		k->rx_out--;
}

enum kmed_res kmed_set_keep(struct kmed_lane *k, uint32_t keep)
{
	if (keep > 1)
		return KMED_BAD;
	if (!k->owned)
		return KMED_PERM;
	if (k->state != RTBM_ST_SETUP && k->state != RTBM_ST_QUIET && k->state != RTBM_ST_HEARD)
		return KMED_OFFLINE;
	if (keep && k->eager)
		return KMED_PERM;	/* the eager claim tears down at close: nothing to keep */
	k->keep = keep;
	k->claim_flags = keep ? (k->claim_flags | RTBM_CLAIM_KEEP) : (k->claim_flags & ~RTBM_CLAIM_KEEP);
	return KMED_OK;
}

enum kmed_res kmed_send(const struct kmed_lane *k, uint32_t frames)
{
	if (k->state == RTBM_ST_LEAKED)
		return KMED_LEAKED;
	if (k->state == RTBM_ST_LOST)
		return KMED_GONE;
	if (!k->owned)
		return KMED_PERM;
	if (k->stopping)
		return KMED_OFFLINE;
	if (k->state == RTBM_ST_SETUP)
		return KMED_NOTREADY;
	if (k->state != RTBM_ST_QUIET && k->state != RTBM_ST_HEARD)
		return KMED_OFFLINE;
	if (!frames)
		return KMED_BAD;
	if (k->eager || k->state == RTBM_ST_HEARD)
		return KMED_OK;
	/* R1: nothing heard yet. One frame, and only while none is outstanding: "outstanding", not "sent"
	 * (a controller that lets a frame toward a host with no path leave completes it, and the next
	 * probe may follow). */
	if (frames > 1)
		return KMED_NOTCONN;
	if (k->tx_out)
		return KMED_AGAIN;
	return KMED_OK;
}

void kmed_tx_submitted(struct kmed_lane *k, uint32_t n)
{
	k->tx_out += n;
}

void kmed_tx_done(struct kmed_lane *k)
{
	if (k->tx_out)
		k->tx_out--;
	k->moved++;
	k->tx_moved++;
}

enum kmed_rx kmed_rx_done(struct kmed_lane *k, enum kmed_rxc how, uint32_t slot)
{
	if (k->rx_out)
		k->rx_out--;
	/* "frame n at descriptor n % ring" is vouched for only while every completion was clean: a completion with an
	 * error status may come from a command whose descriptor the controller never wrote (not known) */
	if (how != KMED_RXC_CLEAN)
		k->log_from_start = 0;
	if (k->stopping) {
		k->log_from_start = 0;
		return KMED_RX_DROP;
	}
	if (k->state == RTBM_ST_SETUP && k->posting && slot < k->post_n && k->held_n < k->post_n &&
	    (how == KMED_RXC_ABORTED || !k->post_paths)) {
		/* during the claim's posting, a command given back with no frame: before the paths whatever its status
		 * (no frame can land then), or aborted. Not a frame of the peer (not logged, nothing heard); held, and
		 * posted again after SETUP with the others held, so that the claim does not end with it out of rotation.
		 * The log no longer counts from descriptor 0: the family's ring moved, or may have, without a frame */
		k->held[(k->held_head + k->held_n) % RTBM_RX_SLOTS] = (uint16_t)slot;
		k->held_n++;
		k->post_back++;
		k->log_from_start = 0;
		return KMED_RX_HOLD;
	}
	if (how == KMED_RXC_ABORTED) {
		k->log_from_start = 0;
		return KMED_RX_DROP;
	}
	if (k->state == RTBM_ST_PARKED) {
		k->moved++;
		k->sunk++;
		return KMED_RX_SINK;
	}
	if (k->state == RTBM_ST_SETUP && k->posting) {
		/* inside the claim's posting, from the paths on (the family's submit may run completions on the claiming
		 * thread): logged as any frame, the command held and posted again after SETUP. A slot of no command, or
		 * more commands held than the lane has, cannot come from the family: not logged, not posted. */
		if (slot >= k->post_n || k->held_n >= k->post_n) {
			k->log_from_start = 0;
			return KMED_RX_DROP;
		}
		k->held[(k->held_head + k->held_n) % RTBM_RX_SLOTS] = (uint16_t)slot;
		k->held_n++;
		k->post_frames++;
		k->moved++;
		if (how == KMED_RXC_CLEAN)
			k->heard = 1;	/* the state follows at kmed_rings_started() */
		return KMED_RX_LOG_HOLD;
	}
	if (k->state != RTBM_ST_QUIET && k->state != RTBM_ST_HEARD) {
		k->log_from_start = 0;
		return KMED_RX_DROP;
	}
	k->moved++;
	if (how == KMED_RXC_CLEAN) {
		k->heard = 1;
		if (k->state == RTBM_ST_QUIET)
			kmed_set_state(k, RTBM_ST_HEARD);
	}
	return KMED_RX_LOG;
}

enum kmed_act kmed_release(struct kmed_lane *k, uint64_t now_ms, uint32_t *next_ms)
{
	int grace;

	*next_ms = 0;
	if (!k->owned)
		return KMED_ACT_NONE;
	k->owned = 0;
	if (k->stopping || !kmed_has_hw(k) || k->state == RTBM_ST_PARKED)
		return KMED_ACT_NONE;
	k->reason = RTBM_END_RELEASE;
	if (k->state == RTBM_ST_SETUP || k->eager)
		return kmed_stop(k);
	/* R2: frames pending, or the owner asked to keep the lane. Rings and paths stay; the receive side is
	 * sunk; the janitor looks. With nothing pending and no keep, the same park for the release's grace: the
	 * peer's frames in flight, and those it sends before it learns that this owner is gone, are taken by the
	 * sink rather than left waiting at the peer for a receive command, which a stopped lane never posts (seen on
	 * the bench, 2026-12-01: an AMD host left with a frame pending on each of two lanes). The same bound as the
	 * Linux module's keep_one_grace_ms, so that both ends wait alike. */
	grace = !k->tx_out && !k->keep;
	kmed_set_state(k, RTBM_ST_PARKED);
	k->heard = 0;		/* heard for the owner that left; frames sunk now never count */
	k->log_from_start = 0;	/* nor are they logged */
	k->moved = 0;
	k->quiet_ticks = 0;
	k->park_clock = 0;	/* the bound's wait starts at the first tick (kmed_tick) */
	k->tx_moved = 0;
	k->grace = (uint32_t)grace;
	if (grace) {
		k->grace_until = now_ms + RTBM_RELEASE_GRACE_MS;
		*next_ms = RTBM_RELEASE_GRACE_MS;
		return KMED_ACT_GRACE;
	}
	*next_ms = RTBM_JANITOR_FAST_MS;
	return KMED_ACT_PARK;
}

enum kmed_act kmed_tick(struct kmed_lane *k, uint64_t now_ms, uint32_t *next_ms)
{
	*next_ms = 0;
	if (k->state != RTBM_ST_PARKED || k->owned || k->stopping)
		return KMED_ACT_NONE;
	if (!k->tx_out) {
		if (k->keep)
			return KMED_ACT_NONE;		/* a kept lane stays parked */
		if (k->grace && now_ms < k->grace_until) {
			/* the release's grace: the sink takes what comes until its end */
			uint64_t left = k->grace_until - now_ms;

			*next_ms = left < RTBM_RELEASE_GRACE_MS ? (uint32_t)left : RTBM_RELEASE_GRACE_MS;
			return KMED_ACT_AGAIN;
		}
		return kmed_stop(k);			/* R3 holds: nothing pending any more */
	}
	/* The bound on a park whose frames do not leave. A claim of the lane waits for them (kmed_claim), so a
	 * peer that never takes them (no receive ring on that hop, its credits withheld) would otherwise keep the lane
	 * parked and every claim refused for good. Measured from the first tick after the park (50 ms after it), and
	 * again from each tick that finds a transmit completion since the one before, so a slow drain is not cut.
	 * Past it the lane is torn down over its frames, as an administrator's TEARDOWN does (a Mac tolerates it: a
	 * teardown at every close whatever was outstanding ran on the bench), and the next claim makes a fresh lane. */
	if (!k->park_clock || k->tx_moved) {
		k->park_clock = 1;
		k->park_since = now_ms;
	}
	k->tx_moved = 0;
	if (now_ms - k->park_since >= RTBM_PARK_TEARDOWN_MS) {
		k->expired++;
		return kmed_stop(k);
	}
	/* fast while something completes, slow after a second with nothing */
	k->quiet_ticks = k->moved ? 0 : k->quiet_ticks + 1;
	k->moved = 0;
	*next_ms = k->quiet_ticks * RTBM_JANITOR_FAST_MS < 1000u ? RTBM_JANITOR_FAST_MS : RTBM_JANITOR_SLOW_MS;
	return KMED_ACT_AGAIN;
}

enum kmed_act kmed_link_lost(struct kmed_lane *k, uint32_t reason)
{
	int hw = kmed_has_hw(k);

	if (k->state == RTBM_ST_LEAKED)
		return KMED_ACT_NONE;
	k->reason = reason;
	k->lost = 1;
	kmed_set_state(k, RTBM_ST_LOST);
	if (k->stopping)
		return KMED_ACT_NONE;	/* a teardown is decided already; it ends in LOST */
	if (hw)
		return kmed_stop(k);	/* the service ends, or the register block loses power: R3 gives way */
	return KMED_ACT_NONE;
}

void kmed_wake(struct kmed_lane *k)
{
	if (k->state == RTBM_ST_LOST && k->reason == RTBM_END_HOST && !k->stopping) {
		k->lost = 0;
		kmed_set_state(k, RTBM_ST_STOPPED);
	}
}

int kmed_teardown_take(struct kmed_lane *k)
{
	if (!k->stopping || k->tearing)
		return 0;
	k->tearing = 1;
	return 1;
}

int kmed_teardown_due(const struct kmed_lane *k)
{
	return k->stopping && !k->tearing;
}

enum kmed_res kmed_admin_teardown(struct kmed_lane *k)
{
	if (k->state == RTBM_ST_LEAKED)
		return KMED_LEAKED;
	if (k->stopping)
		return KMED_AGAIN;
	if (k->owned)
		return KMED_BUSY;
	if (k->state != RTBM_ST_PARKED)
		return KMED_NOTFOUND;
	k->reason = RTBM_END_FORCED;
	kmed_stop(k);
	return KMED_OK;
}

int kmed_drained(const struct kmed_lane *k)
{
	return !k->tx_out && !k->rx_out;
}

void kmed_teardown_done(struct kmed_lane *k, int ok)
{
	k->stopping = 0;
	k->tearing = 0;
	k->heard = 0;
	k->eager = 0;
	k->log_from_start = 0;
	kmed_posting_clear(k);
	k->post_paths = 0;
	k->paths_first = 0;
	k->rx_short = 0;
	if (!ok) {
		kmed_set_state(k, RTBM_ST_LEAKED);	/* the commands are still out: nothing was freed */
		return;
	}
	kmed_set_state(k, k->lost ? RTBM_ST_LOST : RTBM_ST_STOPPED);
	k->tx_out = 0;
	k->rx_out = 0;
	k->moved = 0;
	k->quiet_ticks = 0;
	k->claim_flags = 0;
	k->keep = 0;
	k->geom = (struct kmed_geom){ 0 };
	kmed_marks_clear(k);		/* the buffers went with the lane */
	k->adopted = 0;
	k->grace = 0;
}

int kmed_idle(const struct kmed_lane *k)
{
	return !k->owned && !k->stopping && (k->state == RTBM_ST_NONE || k->state == RTBM_ST_STOPPED);
}

void kmed_status(const struct kmed_lane *k, struct rtbm_status *st)
{
	st->state = k->state;
	st->heard = k->heard;
	st->mode = kmed_has_hw(k) ? RTBM_MODE_KMED : 0;
	st->tx_pending = k->tx_out;
	st->rx_pending = k->rx_out;
	st->adoptions = k->adoptions;
	st->reason = k->reason;
	st->sunk = k->sunk;
	st->stopping = k->stopping;
	st->claim_flags = k->claim_flags;
	st->log_from_start = k->log_from_start;
}

void kmed_info(const struct kmed_lane *k, struct rtbm_info *i)
{
	i->state = k->state;
	i->mode = kmed_has_hw(k) ? RTBM_MODE_KMED : 0;
	i->heard = k->heard;
	i->tx_pending = k->tx_out;
	i->rx_pending = k->rx_out;
	i->reason = k->reason;
	i->adoptions = k->adoptions;
	i->claim_flags = k->claim_flags;
	i->ring_size = k->geom.ring_size;
	i->e2e = k->geom.e2e;
	i->tx_qflags = k->geom.tx_qflags;
	i->rx_qflags = k->geom.rx_qflags;
	i->tx_wire_hop = k->geom.hop_out;
	i->peer_wire_hop = k->geom.hop_in;
	if (k->stopping)
		i->flags |= RTBM_INFO_STOPPING;
	if (k->paths_first)
		i->flags |= RTBM_INFO_PATHS_FIRST;
	if (k->rx_short)
		i->flags |= RTBM_INFO_RX_SHORT;
}

/* ---- a previous owner's data (H4; kmed.h) --------------------------------------------------------------- */

static void kmed_slot_zero(uint8_t *buf, uint32_t slot)
{
	__builtin_memset(buf + (uint64_t)slot * RTBM_FRAME, 0, RTBM_FRAME);
}

void kmed_park_clear(struct kmed_lane *k, const struct kmed_bufs *b)
{
	uint32_t i;

	kmed_marks_clear(k);
	for (i = 0; i < RTBM_TX_SLOTS; i++) {
		if (b->tx_busy[i]) {
			/* the controller may still read this frame: zeroed at its completion */
			k->tx_clear[i] = 1;
			k->clear_n++;
		} else {
			kmed_slot_zero(b->tx, i);
		}
	}
	for (i = 0; i < RTBM_RX_SLOTS; i++) {
		if (b->echo_busy[i]) {
			/* an echo sends this frame from its receive slot: the same */
			k->rx_clear[i] = 1;
			k->clear_n++;
		} else {
			/* the slot's receive command is with the family: a frame landing now is the sink's, which
			 * zeroes its slot again at its completion */
			kmed_slot_zero(b->rx, i);
		}
	}
}

void kmed_done_clear(struct kmed_lane *k, const struct kmed_bufs *b, int tx, uint32_t slot)
{
	uint8_t *mark;

	if (tx ? slot >= RTBM_TX_SLOTS : slot >= RTBM_RX_SLOTS)
		return;
	mark = tx ? &k->tx_clear[slot] : &k->rx_clear[slot];
	if (!*mark)
		return;
	*mark = 0;
	if (k->clear_n)
		k->clear_n--;
	kmed_slot_zero(tx ? b->tx : b->rx, slot);
}

enum kmed_res kmed_desc_map_check(const struct kmed_lane *k)
{
	return k->adopted ? KMED_PERM : KMED_OK;
}

void kmed_sink_clear(const struct kmed_bufs *b, uint32_t slot)
{
	/* an echo sent before the park may still read the slot: the park marked it, and its completion zeroes it */
	if (slot < RTBM_RX_SLOTS && !b->echo_busy[slot])
		kmed_slot_zero(b->rx, slot);
}

void kmed_adopt_clear(struct kmed_lane *k, const struct kmed_bufs *b)
{
	uint32_t i;

	/* kmed_claim adopts only with nothing outstanding: no command reads the transmit buffer */
	__builtin_memset(b->tx, 0, (uint64_t)RTBM_TX_SLOTS * RTBM_FRAME);
	/* a receive slot still marked had its echo complete without the shell telling kmed: zeroed now (its receive
	 * command is with the family, as at the park) */
	for (i = 0; i < RTBM_RX_SLOTS; i++)
		if (k->rx_clear[i])
			kmed_slot_zero(b->rx, i);
	kmed_marks_clear(k);
	/* the page: the previous owner's frames as the log and the last frame's words describe them. The counters and
	 * the log's position (rx_frames) stay: the library reads the log from rx_frames on, which it reads at its
	 * claim */
	__builtin_memset((uint8_t *)b->page + RTBM_RX_LOG_OFFSET, 0, RTBM_RX_LOG * sizeof(uint32_t));
	b->page->last_rx_slot = 0;
	b->page->last_rx_len = 0;
	b->page->rx_last_ns = 0;
}

/* ---- checks of the interface ---------------------------------------------------------------- */

uint32_t rtbm_trust_ceiling(int present, uint64_t value)
{
	return present && value <= RTBM_TRUST_REGS ? (uint32_t)value : RTBM_TRUST_KMED;
}

static int rtbm_hop_ok(uint32_t hop, uint32_t max_hop)
{
	return !hop || (hop >= RTBM_HOP_FIRST && hop <= max_hop);
}

enum kmed_res rtbm_keep_check(uint64_t keep, int admin)
{
	if (keep > 1)
		return KMED_BAD;
	/* dropping the policy is any owner's (its lane then goes at its release); keeping is an administrator's */
	return keep && !admin ? KMED_PRIV : KMED_OK;
}

enum kmed_res rtbm_group_check(int group_set, int admin, int member)
{
	return group_set && !admin && !member ? KMED_PRIV : KMED_OK;
}

int rtbm_group_read(int present, int is_number, uint64_t value, uint32_t *gid)
{
	*gid = 0;
	if (!present)
		return 0;
	if (!is_number || value > 0xFFFFFFFFull)
		return -1;
	*gid = (uint32_t)value;
	return 1;
}

enum kmed_res rtbm_claim_check(const struct rtbm_claim *rq, uint32_t ceiling, uint32_t max_hop, int admin)
{
	uint32_t i;

	for (i = 0; i < 4; i++)
		if (rq->reserved[i])
			return KMED_BAD;
	if (rq->flags & ~(RTBM_CLAIM_FIRST_FREE | RTBM_CLAIM_EAGER | RTBM_CLAIM_KEEP | RTBM_CLAIM_REMAKE))
		return KMED_BAD;
	if ((rq->flags & RTBM_CLAIM_EAGER) && (rq->flags & RTBM_CLAIM_KEEP))
		return KMED_BAD;	/* the eager claim tears down at close: nothing to keep */
	if (rq->e2e & ~3u)
		return KMED_BAD;
	if (!rtbm_hop_ok(rq->hop_out, max_hop) || !rtbm_hop_ok(rq->hop_in, max_hop))
		return KMED_BAD;
	if (rq->ring_size && rq->ring_size < RTBM_RING_MIN)
		return KMED_BAD;
	/* a well-formed claim that keeps: an administrator's (both modes) */
	if (rtbm_keep_check((rq->flags & RTBM_CLAIM_KEEP) != 0, admin) != KMED_OK)
		return KMED_PRIV;
	switch (rq->mode) {
	case RTBM_MODE_KMED:
		if (rq->ring_size > RTBM_RING_MAX_KMED)
			return KMED_BAD;
		/* Queue flags and command modes other than those of an ordinary kernel-mediated lane (transmit
		 * flags 4, receive flags 0, transmit modes 2 and 2, the family's receive modes) are settings for
		 * trials. Some make commands that may never complete (the flag "driven from outside" takes no
		 * interrupt), and a teardown that waits for them gives up: they need the trust ceiling 2. */
		if (ceiling < RTBM_TRUST_REGS &&
		    ((rq->tx_qflags != RTBM_UNSET32 && rq->tx_qflags != KMED_TX_QFLAGS) ||
		     (rq->rx_qflags != RTBM_UNSET32 && rq->rx_qflags != KMED_RX_QFLAGS) ||
		     (rq->tx_irq_mode != RTBM_UNSET32 && rq->tx_irq_mode != KMED_TX_MODE) ||
		     (rq->tx_idx_mode != RTBM_UNSET32 && rq->tx_idx_mode != KMED_TX_MODE) ||
		     rq->rx_irq_mode != RTBM_UNSET32 || rq->rx_idx_mode != RTBM_UNSET32))
			return KMED_PRIV;
		return KMED_OK;
	case RTBM_MODE_RING:
		if (rq->ring_size > RTBM_RING_MAX_RING)
			return KMED_BAD;
		/* the family's "driven from outside" on both rings, and no command: the rest is not asked */
		if ((rq->tx_qflags != RTBM_UNSET32 && rq->tx_qflags != 8u) ||
		    (rq->rx_qflags != RTBM_UNSET32 && rq->rx_qflags != 8u) || rq->tx_irq_mode != RTBM_UNSET32 ||
		    rq->tx_idx_mode != RTBM_UNSET32 || rq->rx_irq_mode != RTBM_UNSET32 ||
		    rq->rx_idx_mode != RTBM_UNSET32)
			return KMED_BAD;
		/* an owner that could never write a descriptor has nothing to do in ring mode; the eager
		 * claim grants the register pages at once */
		if (ceiling < RTBM_TRUST_DESC || ((rq->flags & RTBM_CLAIM_EAGER) && ceiling < RTBM_TRUST_REGS))
			return KMED_PRIV;
		return KMED_OK;
	default:
		return KMED_BAD;
	}
}

enum kmed_res rtbm_unlock_check(uint64_t key, uint32_t mode, uint32_t ceiling, uint32_t router_switch,
				uint32_t have, uint32_t *bit)
{
	*bit = 0;
	if (key == RTBM_UNLOCK_ROUTER) {
		if (!router_switch)
			return KMED_PRIV;
		*bit = RTBM_UNLOCKED_ROUTER;
		return KMED_OK;
	}
	if (key != RTBM_UNLOCK_DESC && key != RTBM_UNLOCK_REGS)
		return KMED_BAD;
	if (mode != RTBM_MODE_RING)
		return KMED_UNSUPPORTED;
	if (key == RTBM_UNLOCK_DESC) {
		if (ceiling < RTBM_TRUST_DESC)
			return KMED_PRIV;
		*bit = RTBM_UNLOCKED_DESC;
		return KMED_OK;
	}
	if (ceiling < RTBM_TRUST_REGS)
		return KMED_PRIV;
	if (!(have & RTBM_UNLOCKED_DESC))
		return KMED_BAD;	/* the register pages after the descriptors, as on Linux */
	*bit = RTBM_UNLOCKED_REGS;
	return KMED_OK;
}

enum kmed_res rtbm_map_check(uint32_t type, uint32_t mode, uint32_t state, uint32_t unlock,
			     uint32_t *readonly, uint32_t *uncached)
{
	int running = state == RTBM_ST_RINGS || state == RTBM_ST_QUIET || state == RTBM_ST_HEARD;
	int lane = running || state == RTBM_ST_SETUP;

	*readonly = 1;
	*uncached = 0;
	switch (type) {
	case RTBM_MEM_STATUS:
		return KMED_OK;
	case RTBM_MEM_TX:
	case RTBM_MEM_RX:
		*readonly = 0;
		return lane ? KMED_OK : KMED_OFFLINE;
	case RTBM_MEM_TX_DESC:
	case RTBM_MEM_RX_DESC:
		return running ? KMED_OK : KMED_OFFLINE;
	case RTBM_MEM_TX_REGS:
	case RTBM_MEM_RX_REGS:
		if (mode != RTBM_MODE_RING)
			return KMED_UNSUPPORTED;	/* kernel-mediated: nothing to read there, and no risk taken */
		*uncached = 1;
		return running ? KMED_OK : KMED_OFFLINE;
	case RTBM_MEM_TX_DESC_RW:
	case RTBM_MEM_RX_DESC_RW:
		if (mode != RTBM_MODE_RING)
			return KMED_UNSUPPORTED;
		if (!(unlock & RTBM_UNLOCKED_DESC))
			return KMED_PERM;
		*readonly = 0;
		return running ? KMED_OK : KMED_OFFLINE;
	case RTBM_MEM_TX_REGS_RW:
	case RTBM_MEM_RX_REGS_RW:
		if (mode != RTBM_MODE_RING)
			return KMED_UNSUPPORTED;
		if (!(unlock & RTBM_UNLOCKED_REGS))
			return KMED_PERM;
		*readonly = 0;
		*uncached = 1;
		return running ? KMED_OK : KMED_OFFLINE;
	default:
		return KMED_BAD;
	}
}

enum kmed_res rtbm_reg_check(uint32_t count, uint64_t total, uint64_t len, uint32_t limit_mb)
{
	uint64_t limit = (uint64_t)(limit_mb ? limit_mb : RTBM_REG_TOTAL_MB) << 20;

	if (!len || len > RTBM_REG_MAX_BYTES)
		return KMED_BAD;
	if (count >= RTBM_MAX_REGS || total > limit || len > limit - total)
		return KMED_NOSPACE;
	return KMED_OK;
}

uint32_t rtbm_send_frames(uint64_t offset, uint64_t len)
{
	if (!len || (offset & (RTBM_FRAME - 1)) || offset >= RTBM_TX_BYTES || len > RTBM_TX_BYTES - offset)
		return 0;
	return (uint32_t)((len + RTBM_FRAME - 1) / RTBM_FRAME);
}

/* ---- the systems this extension was tried on, and the start's check (kmed.h) ------------------------- */

const struct rtbm_tried rtbm_tried_on[] = {
	{ 25, 3, 0, "macOS 26.3", "25D125", "Mac mini (M1)", "the ladder (2026-11-29)" },
	{ 25, 4, 0, "macOS 26.4", "25E246", "MacBook Pro (M5 Max)", "the short ladder 1a, 1b, 1c, 3, 4, 5, 6 (2026-11-29)" },
};
const uint32_t rtbm_tried_n = sizeof(rtbm_tried_on) / sizeof(rtbm_tried_on[0]);

uint32_t rtbm_system_check(uint32_t darwin_major, uint32_t darwin_minor, uint32_t darwin_revision, int refuse)
{
	uint32_t v = 0, i;
	int tried = 0;

	for (i = 0; i < rtbm_tried_n; i++)
		if (darwin_major == rtbm_tried_on[i].major && darwin_minor == rtbm_tried_on[i].minor &&
		    darwin_revision == rtbm_tried_on[i].revision)
			tried = 1;
	if (!tried)
		v |= RTBM_SYS_UNTESTED;
	if (tried || !refuse)
		v |= RTBM_SYS_ATTACH;
	return v;
}

int rtbm_macos_of(uint32_t darwin_major, uint32_t darwin_minor, uint32_t *macos_major, uint32_t *macos_minor)
{
	*macos_major = 0;
	*macos_minor = 0;
	if (darwin_major < 25)
		return 0;
	*macos_major = darwin_major + 1;
	*macos_minor = darwin_minor;
	return 1;
}
