/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_kmed.c - every rule of kernel-mediated mode (kmed.c), and the
 * interface's shared checks, at user level. The family's commands are played
 * by the test: a "submit" is kmed_tx_submitted(), a completion
 * kmed_tx_done() or kmed_rx_done(), a teardown kmed_teardown_take() and
 * kmed_teardown_done(). The claim's posting of the receive commands (0.4.1;
 * its end and the held commands' return, 0.4.2) runs against a model of the
 * family's receive queue (struct model, below), with the shell's few lines
 * around each kmed call copied as they are.
 */
#include <stdio.h>
#include <string.h>

#include "../../../../phy/thunderbolt/macos/kernel/kmed.h"

static int checks, failures;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct rtbm_claim claim_rq(uint32_t ring, uint32_t hop_out, uint32_t hop_in, uint32_t flags)
{
	struct rtbm_claim rq;

	memset(&rq, 0, sizeof(rq));
	rq.mode = RTBM_MODE_KMED;
	rq.ring_size = ring;
	rq.e2e = 3;
	rq.hop_out = hop_out;
	rq.hop_in = hop_in;
	rq.flags = flags;
	rq.tx_qflags = rq.rx_qflags = RTBM_UNSET32;
	rq.tx_irq_mode = rq.tx_idx_mode = rq.rx_irq_mode = rq.rx_idx_mode = RTBM_UNSET32;
	return rq;
}

/* what the shell does for CLAIM: the claim, the family's hop, the rings, the receive commands */
static enum kmed_res open_kmed(struct kmed_lane *k, uint32_t ring, uint32_t hop_out, uint32_t hop_in, uint32_t flags,
			       enum kmed_claim_kind *kind)
{
	struct rtbm_claim rq = claim_rq(ring, hop_out, hop_in, flags);
	enum kmed_res r = rtbm_claim_check(&rq, RTBM_TRUST_KMED, 15);
	uint32_t n = (ring ? ring : RTBM_RING_DEFAULT) - 1, slot;

	if (r)
		return r;
	r = kmed_claim(k, &rq, kind);
	if (r || *kind != KMED_CLAIM_FRESH)
		return r;
	/* the family gives the first free hop from 8, held at 8 by Apple's own driver: 9 */
	kmed_set_hops(k, hop_out && !(flags & RTBM_CLAIM_FIRST_FREE) ? hop_out : 9,
		      hop_in ? hop_in : (hop_out && !(flags & RTBM_CLAIM_FIRST_FREE) ? hop_out : 9));
	if ((r = kmed_rx_posting(k, n < RTBM_RX_SLOTS ? n : RTBM_RX_SLOTS)))
		return r;
	while (kmed_rx_next(k, &slot))
		kmed_rx_posted(k, 1);	/* the family took it; no frame comes in during this posting */
	return kmed_rings_started(k);
}

/* a send the shell lets through: the frames are submitted */
static enum kmed_res send(struct kmed_lane *k, uint32_t frames)
{
	enum kmed_res r = kmed_send(k, frames);

	if (!r)
		kmed_tx_submitted(k, frames);
	return r;
}

/* the shell's teardown: stop, completions come back aborted, give back */
static void teardown(struct kmed_lane *k)
{
	CHECK(kmed_teardown_take(k), "the teardown could not be taken");
	CHECK(!kmed_teardown_take(k), "a teardown was taken twice");
	while (k->tx_out)
		kmed_tx_done(k);
	while (k->rx_out)
		CHECK(kmed_rx_done(k, KMED_RXC_ABORTED, 0) == KMED_RX_DROP, "an aborted completion was posted again");
	CHECK(kmed_drained(k), "not drained after the aborted completions");
	kmed_teardown_done(k, 1);
}

/* R1: quiet until heard */
static void t_quiet(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(kmed_send(&k, 1) == KMED_PERM, "a send with no owner");
	CHECK(open_kmed(&k, 0, 0, 0, 0, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim");
	CHECK(k.state == RTBM_ST_QUIET && k.geom.ring_size == RTBM_RING_DEFAULT && k.geom.hop_out == 9 && k.geom.hop_in == 9,
	      "state %u ring %u hops %u %u", k.state, k.geom.ring_size, k.geom.hop_out, k.geom.hop_in);
	CHECK(k.geom.tx_qflags == 4 && k.geom.rx_qflags == 0, "default queue flags %u %u", k.geom.tx_qflags, k.geom.rx_qflags);
	CHECK(send(&k, 2) == KMED_NOTCONN, "a send of two frames while quiet");
	CHECK(send(&k, 1) == KMED_OK, "the first frame");
	CHECK(send(&k, 1) == KMED_AGAIN, "a second frame while the first is outstanding");
	/* the Mac's controller lets a frame toward a host with no path leave: it completes, the next may go */
	kmed_tx_done(&k);
	CHECK(send(&k, 1) == KMED_OK, "a probe after the first one completed");
	/* a damaged frame is not "heard" */
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 0) == KMED_RX_LOG, "a damaged frame is not logged for the owner");
	kmed_rx_posted(&k, 1);
	CHECK(k.state == RTBM_ST_QUIET && !k.heard, "heard on a damaged frame");
	CHECK(send(&k, 1) == KMED_AGAIN, "still quiet: one outstanding");
	/* the first clean frame */
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "a clean frame");
	kmed_rx_posted(&k, 1);
	CHECK(k.state == RTBM_ST_HEARD && k.heard, "not heard on a clean frame: state %u", k.state);
	CHECK(send(&k, 1) == KMED_OK && send(&k, 30) == KMED_OK, "a heard lane refused frames");
	/* release with frames pending: parked */
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK && next == RTBM_JANITOR_FAST_MS, "release over pending frames");
	while (k.tx_out)
		kmed_tx_done(&k);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_TEARDOWN, "a drained parked lane was not torn down at the tick");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED && kmed_idle(&k), "state %u after the teardown", k.state);
}

/* R2, R3: release with nothing pending, and with frames pending (parked, the sink, drained, the tick) */
static void t_release(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next, i;
	struct rtbm_status st;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK, "claim");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN && next == 0, "release with nothing pending is not a teardown");
	CHECK(kmed_send(&k, 1) == KMED_PERM, "a send after the release");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_DROP, "a completion during a teardown was posted again");
	k.rx_out++;			/* undo the test's own completion */
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED && k.reason == RTBM_END_RELEASE, "state %u reason %u", k.state, k.reason);

	/* frames pending: parked */
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim again");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "hello");
	kmed_rx_posted(&k, 1);
	CHECK(send(&k, 3) == KMED_OK, "frames");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK && next == 50, "release over 3 pending frames");
	CHECK(k.state == RTBM_ST_PARKED && !k.owned && k.tx_out == 3, "not parked: state %u", k.state);
	kmed_status(&k, &st);
	CHECK(st.state == RTBM_ST_PARKED && st.tx_pending == 3 && st.mode == RTBM_MODE_KMED, "status page");
	/* the sink: what arrives is posted again unlogged */
	for (i = 0; i < 5; i++) {
		CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_SINK, "a frame for a parked lane was not sunk");
		kmed_rx_posted(&k, 1);
	}
	CHECK(k.sunk == 5 && !k.heard, "sunk %llu heard %u", (unsigned long long)k.sunk, k.heard);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_AGAIN && next == 50, "first tick: fast while things move");
	/* nothing moves for a second: the janitor slows down */
	for (i = 0; i < 25; i++)
		kmed_tick(&k, &next);
	CHECK(next == RTBM_JANITOR_SLOW_MS, "the janitor did not slow down after a second of silence: %u", next);
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_AGAIN && next == 50, "a completion did not bring the fast pace back");
	kmed_tx_done(&k);
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_TEARDOWN, "drained: no teardown at the tick");
	CHECK(kmed_claim(&k, &(struct rtbm_claim){ .mode = RTBM_MODE_KMED }, &kind) == KMED_AGAIN,
	      "a claim during a teardown was not told to try again");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED, "state %u", k.state);
	/* a release while the rings are not yet started */
	{
		struct rtbm_claim rq = claim_rq(0, 0, 0, 0);

		CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim");
		CHECK(kmed_send(&k, 1) == KMED_NOTREADY, "a send before the rings started");
		CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "release in SETUP");
		teardown(&k);
		CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK, "claim");
		CHECK(kmed_setup_failed(&k) == KMED_ACT_TEARDOWN && !k.owned, "a failed set-up");
		teardown(&k);
	}
}

/* R4: adoption by the same geometry, refusal of another */
static void t_adopt(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;
	struct rtbm_claim rq;

	kmed_init(&k);
	CHECK(open_kmed(&k, 128, 0, 0, 0, &kind) == KMED_OK, "claim, first free hop");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "hello");
	kmed_rx_posted(&k, 1);
	CHECK(send(&k, 2) == KMED_OK, "frames");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK, "park");
	/* another owner, another geometry: busy, the lane stays parked */
	rq = claim_rq(256, 0, 0, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY && k.state == RTBM_ST_PARKED, "another ring size");
	rq = claim_rq(128, 10, 10, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "another wire hop");
	rq = claim_rq(128, 0, 0, 0);
	rq.e2e = 1;
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "other flow-control bits");
	rq = claim_rq(128, 0, 0, 0);
	rq.tx_qflags = 0;
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "other queue flags");
	rq = claim_rq(128, 10, 0, RTBM_CLAIM_FIRST_FREE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "first free from 10 does not match hop 9");
	/* the same geometry: exact hop 9, or first free from 8 */
	rq = claim_rq(128, 9, 0, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED, "adoption by the exact hop");
	CHECK(k.state == RTBM_ST_QUIET && !k.heard && k.owned && k.adoptions == 1 && k.tx_out == 2,
	      "adopted: state %u heard %u pending %u", k.state, k.heard, k.tx_out);
	CHECK(kmed_send(&k, 1) == KMED_AGAIN, "an adopter spoke behind the previous owner's frames while quiet");
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "a second owner");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK, "park again");
	rq = claim_rq(128, 8, 0, RTBM_CLAIM_FIRST_FREE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && k.adoptions == 2,
	      "adoption by first free from 8");
	kmed_tx_done(&k);
	kmed_tx_done(&k);
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG && k.state == RTBM_ST_HEARD, "the adopter heard");
	kmed_rx_posted(&k, 1);
	/* parked, drained before the janitor looked, and a claim of another geometry: the lane goes now */
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, &next) == KMED_ACT_PARK, "park");
	kmed_tx_done(&k);
	rq = claim_rq(64, 0, 0, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST, "drained lane of another geometry");
	teardown(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "a fresh lane after it");
	kmed_setup_failed(&k);
	teardown(&k);
}

/* A lost link and a sleep: always a teardown, whatever is pending; LOST at once */
static void t_lost(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;
	struct rtbm_claim rq = claim_rq(64, 0, 0, 0);

	/* owned, frames pending */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(send(&k, 1) == KMED_OK, "frame");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_TEARDOWN, "a lost link with a frame pending is not a teardown");
	CHECK(k.state == RTBM_ST_LOST && k.reason == RTBM_END_PEER, "state %u reason %u", k.state, k.reason);
	CHECK(kmed_send(&k, 1) == KMED_GONE && kmed_claim(&k, &rq, &kind) == KMED_GONE, "calls after the link went");
	teardown(&k);
	CHECK(k.state == RTBM_ST_LOST, "the teardown did not end in LOST: %u", k.state);
	CHECK(kmed_release(&k, &next) == KMED_ACT_NONE && !k.owned, "the owner's close after the loss");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_LOST, "a lost link came back at a wake");

	/* parked (nobody owns it), then the link goes */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, &next) == KMED_ACT_PARK, "park");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_TEARDOWN, "a parked lane at a lost link");
	CHECK(kmed_tick(&k, &next) == KMED_ACT_NONE, "the janitor acted on a lost lane");
	teardown(&k);
	CHECK(k.state == RTBM_ST_LOST, "state %u", k.state);

	/* the sleep notice: decided, not run there; taken by the owner's release; back at the wake */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(send(&k, 1) == KMED_OK, "frame");
	CHECK(kmed_link_lost(&k, RTBM_END_HOST) == KMED_ACT_TEARDOWN && kmed_teardown_due(&k), "sleep");
	CHECK(k.state == RTBM_ST_LOST && k.reason == RTBM_END_HOST, "state %u", k.state);
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_LOST, "back from LOST before the teardown");
	CHECK(kmed_release(&k, &next) == KMED_ACT_NONE && kmed_teardown_due(&k), "the release must take the due teardown");
	teardown(&k);
	CHECK(!kmed_teardown_due(&k), "a teardown still due");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && kmed_idle(&k), "not claimable after the wake: %u", k.state);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "a claim after the wake");
	/* a lost link while a release's teardown runs: it ends in LOST */
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "release");
	CHECK(kmed_teardown_take(&k), "take");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_NONE, "a second teardown decided over one running");
	while (k.rx_out)
		kmed_rx_done(&k, KMED_RXC_ABORTED, 0);
	kmed_teardown_done(&k, 1);
	CHECK(k.state == RTBM_ST_LOST, "state %u", k.state);

	/* a teardown that gives up */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN && kmed_teardown_take(&k), "release");
	kmed_teardown_done(&k, 0);
	CHECK(k.state == RTBM_ST_LEAKED && kmed_claim(&k, &rq, &kind) == KMED_LEAKED &&
	      kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_NONE && k.state == RTBM_ST_LEAKED, "leaked");
}

/* interface 3's behaviour on request: teardown at close, sends at once */
static void t_old(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, RTBM_CLAIM_OLD, &kind) == KMED_OK, "claim with the old behaviour");
	CHECK(k.state == RTBM_ST_QUIET, "state %u", k.state);
	CHECK(send(&k, 5) == KMED_OK && send(&k, 1) == KMED_OK, "the old behaviour sends at once");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "the old behaviour tears down over pending frames");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED, "state %u", k.state);
}

/* the administrator's teardown */
static void t_admin(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(kmed_admin_teardown(&k) == KMED_NOTFOUND, "no lane");
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(kmed_admin_teardown(&k) == KMED_BUSY, "a lane with an owner");
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, &next) == KMED_ACT_PARK, "park");
	CHECK(kmed_admin_teardown(&k) == KMED_OK && k.reason == RTBM_END_FORCED, "forced");
	CHECK(kmed_admin_teardown(&k) == KMED_AGAIN, "twice");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED, "state %u", k.state);
}

/* a lane kept between processes (RTBM_CLAIM_KEEP), and the two ways to make a fresh end: the owner drops
 * the policy before it closes (kmed_set_keep, the KEEP call), or a claim with RTBM_CLAIM_REMAKE takes a
 * drained kept lane nobody owns down */
static void t_keep(void)
{
	struct kmed_lane k;
	struct rtbm_claim rq;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && k.keep,
	      "a claim that keeps");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "hello");
	kmed_rx_posted(&k, 1);
	/* released with nothing pending: parked, rings and paths kept, reported PARKED with nothing pending */
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED && k.tx_out == 0,
	      "a kept lane released with nothing pending: act and state %u", k.state);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_NONE && k.state == RTBM_ST_PARKED && next == 0,
	      "the janitor tore a kept lane down");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_SINK, "a kept lane's receive side is not sunk");
	kmed_rx_posted(&k, 1);
	/* the same geometry adopts it; an adopter without the flag lets it go at its release */
	rq = claim_rq(64, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && !k.keep, "adoption without keep");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "an adopter that did not keep: torn down at release");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED && !k.keep, "state %u keep %u", k.state, k.keep);

	/* a fresh end by the owner: the policy dropped before the close */
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK, "keeping claim");
	CHECK(kmed_set_keep(&k, 2) == KMED_BAD, "keep 2");
	CHECK(kmed_set_keep(&k, 0) == KMED_OK && !k.keep && !(k.claim_flags & RTBM_CLAIM_KEEP), "keep dropped");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "the owner dropped keep: torn down at release");
	CHECK(kmed_set_keep(&k, 1) == KMED_PERM, "keep by no owner");
	teardown(&k);
	/* and taken by an owner that claimed without the flag */
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kmed_set_keep(&k, 1) == KMED_OK && k.keep,
	      "keep taken after the claim");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED, "kept after a late KEEP");

	/* a fresh end by another process: REMAKE on the drained kept lane, even of the same geometry */
	rq = claim_rq(64, 9, 9, RTBM_CLAIM_REMAKE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST && !k.owned,
	      "remake of a drained kept lane: kind %d", kind);
	teardown(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "the fresh lane after the remake");
	kmed_set_hops(&k, 9, 9);
	kmed_rx_posted(&k, 63);
	CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_QUIET && !k.keep, "fresh end quiet");
	/* REMAKE over pending frames: refused, the lane stays parked; the administrator can take it down */
	CHECK(send(&k, 1) == KMED_OK && kmed_set_keep(&k, 1) == KMED_OK, "a frame, keep");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK, "parked over a pending frame");
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY && k.state == RTBM_ST_PARKED, "remake over a pending frame");
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_NONE && k.state == RTBM_ST_PARKED, "drained, still kept");
	/* another geometry, drained: torn down first, as for any drained parked lane */
	rq = claim_rq(128, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST, "another geometry on a kept lane");
	teardown(&k);

	/* a kept lane goes at a lost link and by the administrator */
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kmed_release(&k, &next) == KMED_ACT_PARK,
	      "kept again");
	CHECK(kmed_admin_teardown(&k) == KMED_OK && k.reason == RTBM_END_FORCED, "the administrator takes a kept lane down");
	teardown(&k);
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kmed_release(&k, &next) == KMED_ACT_PARK,
	      "kept once more");
	CHECK(kmed_link_lost(&k, RTBM_END_HOST) == KMED_ACT_TEARDOWN && k.state == RTBM_ST_LOST, "a sleep takes it down");
	teardown(&k);
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && !k.keep, "after the wake: state %u", k.state);
}

/* A teardown taken before a sleep and still running across it (threads stop, its deadlines resume after the
 * wake), met by the wake's work in doWake's order: the link lost (HOST), no take (it runs), no wake applied
 * (a teardown is decided). It then ends in LOST, and kmed_wake applied after it (as the shell does when the
 * service is awake: tdFreeL, and the second OP_K_WAKE) gives the service back. A lane lost to the peer is not
 * revived by the same call. */
static void t_frozen_teardown(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK, "claim");
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "drained release: teardown");
	CHECK(kmed_teardown_take(&k), "taken before the sleep");
	/* the wake's work while that teardown still runs */
	kmed_link_lost(&k, RTBM_END_HOST);
	CHECK(k.lost && k.reason == RTBM_END_HOST, "lost (HOST) during the teardown: lost %u reason %u", k.lost, k.reason);
	CHECK(!kmed_teardown_take(&k), "the wake's work took a teardown that runs");
	kmed_wake(&k);
	CHECK(k.stopping && k.tearing, "the wake ended a teardown that runs");
	/* the frozen teardown ends */
	while (k.rx_out)
		CHECK(kmed_rx_done(&k, KMED_RXC_ABORTED, 0) == KMED_RX_DROP, "an aborted completion was posted again");
	CHECK(kmed_drained(&k), "not drained");
	kmed_teardown_done(&k, 1);
	CHECK(k.state == RTBM_ST_LOST && k.reason == RTBM_END_HOST, "after the frozen teardown: state %u reason %u",
	      k.state, k.reason);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_GONE, "a claim on a lane left LOST");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && !k.lost, "the wake applied after the teardown: state %u", k.state);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claimed again after the wake");
	/* the peer's loss is not undone by a wake */
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_TEARDOWN, "lost to the peer");
	teardown(&k);
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_LOST && k.reason == RTBM_END_PEER, "a wake revived a lane lost to the peer");
}

/* ---- the claim's posting of the receive commands (0.4.1), against a model of the family ------------------ */

/* The family's receive queue, as far as the shell can tell: a submit puts a command in the next descriptor
 * (post p at descriptor p % ring); a frame fills the oldest descriptor given and not filled (the default
 * end-to-end flow control holds a frame that finds none until one is posted); a filled command's completion
 * runs either inside the submit that let the frame in (on the submitting thread, as 0.4.0's bench run
 * suggests) or later, on the work loop, in ring order (queued). m_claim, m_rx_done and m_submit's callers are
 * the shell's startRingsL and rxDone reduced to their kmed calls and submits. */
enum { M_NEITHER = 0, M_OUT, M_DONE };   /* a command: with nobody, with the family, filled (completion not run) */
enum { M_INSIDE = 0, M_QUEUED };

struct model {
	struct kmed_lane k;
	uint32_t ring, ncmd;
	uint8_t where[RTBM_RX_SLOTS];
	struct { uint32_t slot; uint64_t post; } out[RTBM_RX_SLOTS];   /* the given descriptors, oldest first */
	uint32_t out_h, out_n;
	struct { uint32_t slot; uint64_t post; } q[RTBM_RX_SLOTS];     /* completions not run yet, in ring order */
	uint32_t q_h, q_n;
	uint64_t posts, filled, frames;         /* descriptors given ever; filled ever; frames that came in ever */
	/* frames that come in inside submit number s (from 1): at[i], n[i] frames, completions run as mode[i];
	 * and one frame every `every` submits from submit 1 to `every_to` */
	uint64_t at[6];
	uint32_t n[6], mode[6], points;
	uint64_t every, every_to;
	uint32_t every_mode;
	uint64_t bad[4];                        /* frames (in the order they came in) completed damaged */
	uint32_t nbad;
	uint64_t abort_from;                    /* frames from this one on complete as aborted (a sleep notice), 0: none */
	int asleep;                             /* the shell's flag: the posting loop stops */
	uint64_t submits, fail_at;
	uint32_t depth;
	/* what the shell logged, and faults seen */
	uint64_t logged, log_bad, log_hold, sunk, drops;
	uint64_t misaligned;                    /* a log entry whose frame is not at descriptor (its number % ring) */
	uint64_t early_overwrite;               /* a descriptor written again before the frame after its own was logged */
	uint64_t nested_in_posting;             /* a submit made inside a submit while the claim posts */
	uint64_t double_post, repost_errors;
	uint64_t tail_refused;                  /* held commands refused by the family after the posting (left out) */
	/* the shell's probe (probeRx), as it would count here: completions inside a submit (the model's family runs
	 * them on the submitting thread), the deepest nesting, completions during the posting */
	uint64_t pr_all, pr_in_submit, pr_posting;
	uint32_t pr_depth_max;
	uint64_t faults;                        /* a completion of a command not filled, a frame out of ring order */
	uint32_t mode_now;                      /* how the completions run now (after the claim: set by the test) */
};

static void m_fill(struct model *m, uint32_t mode);

static void m_init(struct model *m)
{
	memset(m, 0, sizeof(*m));
	kmed_init(&m->k);
}

static int m_bad(const struct model *m, uint64_t f)
{
	for (uint32_t i = 0; i < m->nbad; i++)
		if (m->bad[i] == f)
			return 1;
	return 0;
}

/* the family's submit of a receive command */
static int m_submit(struct model *m, uint32_t slot)
{
	uint64_t s = ++m->submits, arrive = 0;
	uint32_t mode = m->mode_now, i;

	if (s == m->fail_at)
		return -1;
	if (m->depth && m->k.posting)
		m->nested_in_posting++;
	if (slot >= m->ncmd || m->where[slot] != M_NEITHER) {
		m->double_post++;
		return -1;
	}
	/* early receive's rule in the library: the descriptor of frame f is written again only once frame f + 1
	 * is in the log (the descriptor of post p held frame p - ring) */
	if (m->k.state != RTBM_ST_PARKED && m->posts >= m->ring && m->logged < m->posts - m->ring + 2)
		m->early_overwrite++;
	m->where[slot] = M_OUT;
	m->out[(m->out_h + m->out_n) % RTBM_RX_SLOTS].slot = slot;
	m->out[(m->out_h + m->out_n) % RTBM_RX_SLOTS].post = m->posts++;
	m->out_n++;
	for (i = 0; i < m->points; i++)
		if (m->at[i] == s) {
			arrive += m->n[i];
			mode = m->mode[i];
		}
	if (m->every && s <= m->every_to && s % m->every == 0) {
		arrive++;
		mode = m->every_mode;
	}
	m->frames += arrive;
	m->depth++;
	m_fill(m, mode);	/* frames held by flow control, then those just come, into what is given */
	m->depth--;
	return 0;
}

/* the shell's rxDone, its kmed call and its submit */
static void m_rx_done(struct model *m, uint32_t slot, uint64_t post, enum kmed_rxc how)
{
	enum kmed_rx act;

	m->pr_all++;
	if (m->depth) {
		m->pr_in_submit++;
		if (m->depth > m->pr_depth_max)
			m->pr_depth_max = m->depth;
	}
	if (m->k.state == RTBM_ST_SETUP && m->k.posting)
		m->pr_posting++;
	if (slot >= m->ncmd || m->where[slot] != M_DONE)
		m->faults++;
	m->where[slot] = M_NEITHER;
	act = kmed_rx_done(&m->k, how, slot);
	if (act == KMED_RX_DROP) {
		m->drops++;
		return;
	}
	if (act == KMED_RX_LOG || act == KMED_RX_LOG_HOLD) {
		if (post != m->logged)
			m->misaligned++;
		m->logged++;
		if (how == KMED_RXC_BAD)
			m->log_bad++;
		if (act == KMED_RX_LOG_HOLD) {
			m->log_hold++;
			return;		/* kmed holds it: the posting loop posts it again */
		}
	} else {
		m->sunk++;
	}
	kmed_rx_posted(&m->k, 1);
	if (m_submit(m, slot)) {
		kmed_rx_unposted(&m->k);
		m->repost_errors++;
	}
}

/* frames that came in take the given descriptors in order; their completions run now or wait (always wait
 * behind one that waits: the family runs them in ring order) */
static void m_fill(struct model *m, uint32_t mode)
{
	while (m->filled < m->frames && m->out_n) {
		uint32_t slot = m->out[m->out_h].slot;
		uint64_t post = m->out[m->out_h].post, f = m->filled++;
		enum kmed_rxc how = m->abort_from && f + 1 >= m->abort_from ? KMED_RXC_ABORTED :
				    m_bad(m, f) ? KMED_RXC_BAD : KMED_RXC_CLEAN;

		m->out_h = (m->out_h + 1) % RTBM_RX_SLOTS;
		m->out_n--;
		if (post != f)
			m->faults++;
		m->where[slot] = M_DONE;
		if (how == KMED_RXC_ABORTED)
			m->asleep = 1;	/* the shell takes a completion as aborted from the sleep notice on */
		if (mode == M_QUEUED || m->q_n) {
			m->q[(m->q_h + m->q_n) % RTBM_RX_SLOTS].slot = slot;
			m->q[(m->q_h + m->q_n) % RTBM_RX_SLOTS].post = post;
			m->q_n++;
		} else {
			m_rx_done(m, slot, post, how);
		}
	}
}

/* the work loop runs the waiting completions, oldest first */
static void m_deliver(struct model *m)
{
	while (m->q_n) {
		uint32_t slot = m->q[m->q_h].slot;
		uint64_t post = m->q[m->q_h].post;
		enum kmed_rxc how = m->abort_from && post + 1 >= m->abort_from ? KMED_RXC_ABORTED :
				    m_bad(m, post) ? KMED_RXC_BAD : KMED_RXC_CLEAN;

		m->q_h = (m->q_h + 1) % RTBM_RX_SLOTS;
		m->q_n--;
		m_rx_done(m, slot, post, how);
	}
}

/* frames from the peer once the claim is over: `n` of them, their completions run as `mode` */
static void m_stream(struct model *m, uint64_t n, uint32_t mode)
{
	m->mode_now = mode;
	for (uint64_t i = 0; i < n; i++) {
		m->frames++;
		m_fill(m, mode);
		if (mode == M_INSIDE)
			m_deliver(m);
	}
}

/* the shell's claim of a fresh lane: claim, hops, rings started, the posting loop (startRingsL), the end of
 * SETUP. KMED_NOSPACE stands for a refused submit, KMED_AGAIN for the posting's bound (kIOReturnBusy),
 * KMED_OFFLINE for the shell's sleep flag */
static enum kmed_res m_claim(struct model *m, uint32_t ring, uint32_t flags)
{
	struct rtbm_claim rq = claim_rq(ring, 9, 9, flags);
	enum kmed_claim_kind kind;
	enum kmed_res r;
	uint32_t slot;
	int next = 0;

	m->ring = ring;
	m->ncmd = ring - 1 < RTBM_RX_SLOTS ? ring - 1 : RTBM_RX_SLOTS;
	if ((r = kmed_claim(&m->k, &rq, &kind)) != KMED_OK)
		return r;
	if (kind != KMED_CLAIM_FRESH)
		return KMED_BAD;
	kmed_set_hops(&m->k, 9, 9);
	m->logged = 0;		/* setupL's fresh status page */
	if ((r = kmed_rx_posting(&m->k, m->ncmd)) != KMED_OK)
		return r;
	for (;;) {
		if (m->asleep)
			return KMED_OFFLINE;
		if (!(next = kmed_rx_next(&m->k, &slot)))
			break;
		kmed_rx_posted(&m->k, 1);
		if (m_submit(m, slot)) {
			kmed_rx_unposted(&m->k);
			return KMED_NOSPACE;
		}
	}
	if ((r = kmed_rings_started(&m->k)) != KMED_OK)
		return r;
	/* SETUP is over: the held commands go back, oldest first; a refusal leaves that one out, the claim stands */
	while (!m->asleep && kmed_rx_tail(&m->k, &slot)) {
		kmed_rx_posted(&m->k, 1);
		if (m_submit(m, slot)) {
			kmed_rx_unposted(&m->k);
			m->tail_refused++;
		}
	}
	return KMED_OK;
}

/* the shell's teardown: the stopped ring gives every command back aborted, and the waiting completions run */
static void m_teardown(struct model *m)
{
	uint32_t next;

	if (m->k.owned && !m->k.stopping)
		kmed_release(&m->k, &next);	/* the owner's close: nothing pending, torn down */
	CHECK(kmed_teardown_take(&m->k), "the teardown could not be taken");
	while (m->out_n) {
		uint32_t slot = m->out[m->out_h].slot;

		m->out_h = (m->out_h + 1) % RTBM_RX_SLOTS;
		m->out_n--;
		m->where[slot] = M_DONE;
		m_rx_done(m, slot, 0, KMED_RXC_ABORTED);
	}
	m_deliver(m);
	CHECK(kmed_drained(&m->k), "not drained: %u receive commands counted out", m->k.rx_out);
	kmed_teardown_done(&m->k, 1);
	CHECK(m->k.state == RTBM_ST_STOPPED && !m->k.posting && !m->k.held_n && !m->k.log_from_start,
	      "after the teardown: state %u posting %u held %u log_from_start %u", m->k.state, m->k.posting, m->k.held_n,
	      m->k.log_from_start);
}

static uint32_t m_count(const struct model *m, uint8_t w)
{
	uint32_t c = 0;

	for (uint32_t i = 0; i < m->ncmd; i++)
		c += m->where[i] == w;
	return c;
}

/* after a claim, or after the completions it left have run: every count the shell and the library rely on */
static void m_verify(struct model *m, const char *what, uint32_t state, uint64_t logged, uint64_t held_logged)
{
	struct rtbm_status st;

	CHECK(m->k.state == state, "%s: state %u, not %u", what, m->k.state, state);
	CHECK(m->k.heard == (state == RTBM_ST_HEARD), "%s: heard %u in state %u", what, m->k.heard, m->k.state);
	CHECK(m->logged == logged && m->log_hold == held_logged, "%s: %llu frames logged (%llu during the posting), not %llu (%llu)",
	      what, (unsigned long long)m->logged, (unsigned long long)m->log_hold, (unsigned long long)logged,
	      (unsigned long long)held_logged);
	CHECK(m->k.post_frames == held_logged, "%s: kmed counted %u frames during the posting", what, m->k.post_frames);
	/* every command in rotation: with the family, or filled with its completion still to run */
	CHECK(m_count(m, M_OUT) == m->out_n && m_count(m, M_DONE) == m->q_n && m->out_n + m->q_n == m->ncmd,
	      "%s: %u commands with the family, %u filled waiting, of %u", what, m->out_n, m->q_n, m->ncmd);
	/* a command is out for kmed until its completion has run */
	CHECK(m->k.rx_out == m->out_n + m->q_n, "%s: rx_out %u, %u commands with the family, %u filled waiting", what,
	      m->k.rx_out, m->out_n, m->q_n);
	CHECK(!m->k.posting && !m->k.held_n, "%s: posting %u, %u held", what, m->k.posting, m->k.held_n);
	CHECK(m->k.tx_out == 0, "%s: tx_out %u", what, m->k.tx_out);
	CHECK(m->k.moved == m->logged, "%s: moved %u, %llu logged", what, m->k.moved, (unsigned long long)m->logged);
	CHECK(!m->misaligned && !m->early_overwrite, "%s: %llu log entries off their descriptor, %llu descriptors written early",
	      what, (unsigned long long)m->misaligned, (unsigned long long)m->early_overwrite);
	CHECK(!m->nested_in_posting && !m->double_post && !m->repost_errors && !m->drops && !m->faults,
	      "%s: %llu submits inside a submit during the posting, %llu double posts, %llu repost errors, %llu drops, "
	      "%llu model faults", what, (unsigned long long)m->nested_in_posting, (unsigned long long)m->double_post,
	      (unsigned long long)m->repost_errors, (unsigned long long)m->drops, (unsigned long long)m->faults);
	kmed_status(&m->k, &st);
	/* the log counts from the ring's start until a completion that is not clean (0.4.2) */
	CHECK(st.state == state && st.rx_pending == m->out_n + m->q_n && st.log_from_start == (m->log_bad ? 0u : 1u),
	      "%s: status page state %u rx_pending %u log_from_start %u (%llu damaged)", what, st.state, st.rx_pending,
	      st.log_from_start, (unsigned long long)m->log_bad);
}

/* nothing comes in during the claim: as before 0.4.1, then a stream */
static void t_posting_clean(void)
{
	static struct model m;

	m_init(&m);
	CHECK(m_claim(&m, 256, 0) == KMED_OK, "claim");
	m_verify(&m, "clean claim", RTBM_ST_QUIET, 0, 0);
	CHECK(m.out_n == 255 && m.posts == 255, "%u commands out after %llu posts", m.out_n, (unsigned long long)m.posts);
	CHECK(kmed_send(&m.k, 2) == KMED_NOTCONN && kmed_send(&m.k, 1) == KMED_OK, "R1 after a clean claim");
	m_stream(&m, 3 * 256 + 7, M_INSIDE);
	m_verify(&m, "a stream after a clean claim", RTBM_ST_HEARD, 3 * 256 + 7, 0);
	m_teardown(&m);
}

/* frames that come in while the claim posts, their completions run inside the family's submit: at the first
 * post (frame 0 in command 0's own submit), at the second, in the middle, at the last post (completions
 * between the last new command and the end of SETUP); one or three frames; clean, or the first one damaged */
static void t_posting_inside(void)
{
	static struct model m;
	static const uint32_t rings[] = { 256, 16 };
	char what[96];

	for (uint32_t ri = 0; ri < 2; ri++) {
		uint32_t ncmd = rings[ri] - 1;
		const uint64_t at[] = { 1, 2, ncmd / 2, ncmd };

		for (uint32_t ai = 0; ai < 4; ai++)
			for (uint32_t nf = 1; nf <= 3; nf += 2)
				for (uint32_t bad = 0; bad < 2; bad++) {
					m_init(&m);
					m.at[0] = at[ai];
					m.n[0] = nf;
					m.mode[0] = M_INSIDE;
					m.points = 1;
					if (bad) {
						m.bad[0] = 0;
						m.nbad = 1;
					}
					snprintf(what, sizeof(what), "ring %u, %u frame(s) inside submit %llu%s", rings[ri], nf,
						 (unsigned long long)at[ai], bad ? ", the first damaged" : "");
					CHECK(m_claim(&m, rings[ri], 0) == KMED_OK, "%s: claim", what);
					/* heard unless the only frame was damaged */
					m_verify(&m, what, bad && nf == 1 ? RTBM_ST_QUIET : RTBM_ST_HEARD, nf, nf);
					CHECK(m.log_bad == bad, "%s: %llu damaged entries", what, (unsigned long long)m.log_bad);
					CHECK(m.posts == ncmd + nf, "%s: %llu posts", what, (unsigned long long)m.posts);
					/* what the probe reads after such a claim */
					CHECK(m.pr_all == nf && m.pr_in_submit == nf && m.pr_posting == nf && m.pr_depth_max == 1,
					      "%s: probe %llu completions, %llu inside a submit (deepest %u), %llu during the posting",
					      what, (unsigned long long)m.pr_all, (unsigned long long)m.pr_in_submit, m.pr_depth_max,
					      (unsigned long long)m.pr_posting);
					/* sends: one at a time while quiet, any number once heard */
					CHECK(kmed_send(&m.k, 4) == (m.k.state == RTBM_ST_HEARD ? KMED_OK : KMED_NOTCONN),
					      "%s: a burst after the claim", what);
					/* and the lane goes on */
					m_stream(&m, 2 * rings[ri] + 1, M_INSIDE);
					m_verify(&m, what, RTBM_ST_HEARD, nf + 2 * rings[ri] + 1, nf);
					m_teardown(&m);
				}
	}
}

/* frames that come in while the claim posts, their completions run after it (queued on the work loop); and
 * both: completions run inside the posting, then later ones queued */
static void t_posting_queued(void)
{
	static struct model m;

	m_init(&m);
	m.at[0] = 1;
	m.n[0] = 3;
	m.mode[0] = M_QUEUED;
	m.at[1] = 128;
	m.n[1] = 2;
	m.mode[1] = M_QUEUED;
	m.points = 2;
	m.bad[0] = 3;
	m.nbad = 1;
	CHECK(m_claim(&m, 256, 0) == KMED_OK, "claim");
	/* the five commands are filled, their completions not run: in rotation all the same */
	m_verify(&m, "completions queued, not run", RTBM_ST_QUIET, 0, 0);
	CHECK(m.q_n == 5 && m.out_n == 250, "%u waiting, %u out", m.q_n, m.out_n);
	m_deliver(&m);
	/* what the probe reads when the family queues every completion: none inside a submit, none in the posting */
	CHECK(m.pr_all == 5 && !m.pr_in_submit && !m.pr_posting, "probe: %llu, %llu inside, %llu in the posting",
	      (unsigned long long)m.pr_all, (unsigned long long)m.pr_in_submit, (unsigned long long)m.pr_posting);
	m_verify(&m, "the queued completions run after the claim", RTBM_ST_HEARD, 5, 0);
	CHECK(m.log_bad == 1, "%llu damaged entries", (unsigned long long)m.log_bad);
	m_stream(&m, 600, M_QUEUED);
	m_deliver(&m);
	m_verify(&m, "a queued stream", RTBM_ST_HEARD, 605, 0);
	m_teardown(&m);

	/* both: two frames whose completions run inside submit 3 (the first damaged), then three queued at 100 */
	m_init(&m);
	m.at[0] = 3;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.at[1] = 100;
	m.n[1] = 3;
	m.mode[1] = M_QUEUED;
	m.points = 2;
	m.bad[0] = 0;
	m.nbad = 1;
	CHECK(m_claim(&m, 256, 0) == KMED_OK, "claim");
	m_verify(&m, "two completions inside, three queued", RTBM_ST_HEARD, 2, 2);
	CHECK(m.q_n == 3, "%u waiting", m.q_n);
	m_deliver(&m);
	m_verify(&m, "and the queued ones run", RTBM_ST_HEARD, 5, 2);

	/* a damaged frame alone inside the posting, a clean one queued: quiet at the claim, heard after */
	m_init(&m);
	m.at[0] = 10;
	m.n[0] = 1;
	m.mode[0] = M_INSIDE;
	m.at[1] = 20;
	m.n[1] = 1;
	m.mode[1] = M_QUEUED;
	m.points = 2;
	m.bad[0] = 0;
	m.nbad = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_OK, "claim");
	m_verify(&m, "a damaged frame inside, a clean one queued", RTBM_ST_QUIET, 1, 1);
	m_deliver(&m);
	m_verify(&m, "the clean one runs", RTBM_ST_HEARD, 2, 1);
	m_teardown(&m);
}

/* a peer that sends through the whole posting. At half the posting's pace, and at its full pace (a frame in
 * every submit, the case 0.4.1 cut off with a bound and a failed claim), SETUP ends once the last command never
 * posted is with the family; the commands held meanwhile go back after it, their completions inside those
 * submits are ordinary ones (logged, posted again from the completion), and every frame is logged in descriptor
 * order */
static void t_posting_stream(void)
{
	static struct model m;
	static const uint64_t paces[] = { 2, 1 };
	char what[64];

	for (uint32_t i = 0; i < 2; i++) {
		m_init(&m);
		m.every = paces[i];
		m.every_to = 300;       /* the stream stops at submit 300: completions inside the held commands' submits
					 * nest as deep as the frames that come in them */
		m.every_mode = M_INSIDE;
		snprintf(what, sizeof(what), "a frame every %llu submit(s) through the posting", (unsigned long long)paces[i]);
		CHECK(m_claim(&m, 256, 0) == KMED_OK, "%s: claim", what);
		CHECK(m.k.post_frames == (paces[i] == 1 ? 255u : 127u) && m.k.post_tail == m.k.post_frames,
		      "%s: %u frames during the posting, %u held commands posted after it", what, m.k.post_frames,
		      m.k.post_tail);
		m_verify(&m, what, RTBM_ST_HEARD, m.frames, m.k.post_frames);
		CHECK(m.frames == m.every_to / paces[i] && !m.tail_refused, "%s: %llu frames, %llu refused", what,
		      (unsigned long long)m.frames, (unsigned long long)m.tail_refused);
		/* the probe: every completion inside a submit; at the full pace those after the posting nest inside the
		 * reposts their completions make */
		CHECK(m.pr_in_submit == m.frames && m.pr_posting == m.k.post_frames &&
		      (paces[i] == 1 ? m.pr_depth_max > 1 : m.pr_depth_max == 1),
		      "%s: probe %llu inside, %llu in the posting, deepest %u", what, (unsigned long long)m.pr_in_submit,
		      (unsigned long long)m.pr_posting, m.pr_depth_max);
		m_stream(&m, 600, M_QUEUED);
		m_deliver(&m);
		m_verify(&m, what, RTBM_ST_HEARD, m.frames, m.k.post_frames);
		m_teardown(&m);
	}
}

/* failures inside the posting: a refused submit (also of a held command), a sleep notice */
static void t_posting_fail(void)
{
	static struct model m;

	/* a refused submit of a new command after a held one went back */
	m_init(&m);
	m.at[0] = 3;
	m.n[0] = 1;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.fail_at = 10;
	CHECK(m_claim(&m, 256, 0) == KMED_NOSPACE, "a refused submit");
	CHECK(m.k.state == RTBM_ST_SETUP && m.k.rx_out == m.out_n && m.out_n == 8 && m.logged == 1,
	      "after it: state %u rx_out %u out %u logged %llu", m.k.state, m.k.rx_out, m.out_n, (unsigned long long)m.logged);
	CHECK(kmed_send(&m.k, 1) == KMED_NOTREADY && kmed_rings_started(&m.k) == KMED_BAD,
	      "a send, or the end of SETUP, with commands still to post");
	CHECK(kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN && !m.k.owned, "the failed set-up");
	m_teardown(&m);
	CHECK(m_claim(&m, 256, 0) == KMED_OK && m.k.state == RTBM_ST_QUIET, "a fresh claim after it");

	/* the refused submit is a held command's, after the posting: that command stays out of rotation (as a refused
	 * repost in a completion), the claim stands */
	m_init(&m);
	m.at[0] = 9;
	m.n[0] = 1;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.fail_at = 64;         /* the first submit after the 63 commands never posted */
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.k.state == RTBM_ST_HEARD, "the held command refused after the posting");
	CHECK(m.tail_refused == 1 && m.k.rx_out == m.out_n && m.out_n == 62 && !m.k.held_n && !m.k.posting,
	      "refused %llu, rx_out %u, %u out, %u held", (unsigned long long)m.tail_refused, m.k.rx_out, m.out_n, m.k.held_n);
	m_teardown(&m);

	/* a sleep notice during the posting: from then on completions are aborted (not logged, not held, not posted),
	 * and the shell's loop stops */
	m_init(&m);
	m.at[0] = 5;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.abort_from = 2;	/* the second frame's completion runs after the notice */
	CHECK(m_claim(&m, 256, 0) == KMED_OFFLINE, "the posting stops at the sleep flag");
	/* the first frame's command stays held: nothing is submitted after the notice */
	CHECK(m.logged == 1 && m.drops == 1 && m.k.held_n == 1 && m.k.rx_out == m.out_n && !m.k.log_from_start,
	      "logged %llu, dropped %llu, held %u, rx_out %u out %u, log_from_start %u", (unsigned long long)m.logged,
	      (unsigned long long)m.drops, m.k.held_n, m.k.rx_out, m.out_n, m.k.log_from_start);
	kmed_setup_failed(&m.k);
	m_teardown(&m);
}

/* the posting's calls, one by one: the order of what is handed out, the end of SETUP refused while a command
 * is held, calls out of place, the old behaviour, adoption */
static void t_posting_calls(void)
{
	struct kmed_lane k;
	struct rtbm_claim rq = claim_rq(16, 9, 9, 0);
	enum kmed_claim_kind kind;
	struct rtbm_status st;
	uint32_t slot, i, next;
	static struct model m;

	kmed_init(&k);
	CHECK(kmed_rx_posting(&k, 15) == KMED_BAD, "a posting with no lane");
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && k.log_from_start, "claim");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_DROP && !k.log_from_start,
	      "a completion before the posting: no command of ours is out");
	kmed_init(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK, "claim");
	CHECK(kmed_rx_posting(&k, 0) == KMED_BAD && kmed_rx_posting(&k, RTBM_RX_SLOTS + 1) == KMED_BAD, "no commands, too many");
	CHECK(kmed_rx_posting(&k, 15) == KMED_OK && kmed_rx_posting(&k, 15) == KMED_BAD, "a second posting");
	for (i = 0; i < 15; i++) {
		CHECK(kmed_rx_next(&k, &slot) == 1 && slot == i, "new command %u handed out as %u", i, slot);
		kmed_rx_posted(&k, 1);
		if (i == 4) {
			/* command 0's frame: logged, held; the next one handed out is still a new command (0.4.2) */
			CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG_HOLD && k.heard && k.state == RTBM_ST_SETUP,
			      "a clean frame during the posting");
			CHECK(kmed_send(&k, 1) == KMED_NOTREADY, "a send during the posting");
			CHECK(kmed_rx_tail(&k, &slot) == 0, "a held command handed out during the posting");
			CHECK(k.log_from_start == 1, "a clean frame cleared log_from_start");
		}
	}
	/* the last new command is out; command 1's frame comes before the end of SETUP */
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 1) == KMED_RX_LOG_HOLD && !k.log_from_start,
	      "a damaged frame after the last post: held, and log_from_start cleared");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 15) == KMED_RX_DROP, "a completion of no command");
	k.rx_out++;		/* undo the test's own completion of no command */
	CHECK(kmed_rx_next(&k, &slot) == 0, "nothing more never posted");
	CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_HEARD && k.rx_out == 13 && k.post_frames == 2 &&
	      k.held_n == 2 && k.moved == 2, "the end of SETUP with two commands held: state %u rx_out %u frames %u held %u "
	      "moved %u", k.state, k.rx_out, k.post_frames, k.held_n, k.moved);
	CHECK(kmed_rx_next(&k, &slot) == 0, "a new command after the posting");
	CHECK(kmed_rx_tail(&k, &slot) == 1 && slot == 0, "the first held command back: %u", slot);
	kmed_rx_posted(&k, 1);
	/* a completion inside that submit is an ordinary one now */
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "a completion inside the tail's submit: %u", k.state);
	kmed_rx_posted(&k, 1);
	CHECK(kmed_rx_tail(&k, &slot) == 1 && slot == 1 && kmed_rx_tail(&k, &slot) == 0 && k.post_tail == 2,
	      "the second held command, then none");
	kmed_rx_posted(&k, 1);
	CHECK(k.rx_out == 15 && !k.held_n, "every command in rotation: rx_out %u", k.rx_out);
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 3) == KMED_RX_LOG, "after the claim: LOG");
	kmed_rx_posted(&k, 1);
	kmed_status(&k, &st);
	CHECK(st.log_from_start == 0 && st.state == RTBM_ST_HEARD && st.heard == 1, "status page");

	/* the shell's order around a submit in the steady state, when the family runs the command's own completion
	 * inside its submit again: counted before, so rx_out never loses one (0.4.0 counted after: 2 here) */
	kmed_init(&k);
	CHECK(open_kmed(&k, 16, 9, 9, 0, &kind) == KMED_OK, "claim");
	for (i = 0; i < 14; i++)
		kmed_rx_done(&k, KMED_RXC_ABORTED, 0);	/* 14 commands set aside by the test: one is out */
	k.log_from_start = 1;
	CHECK(k.rx_out == 1, "rx_out %u", k.rx_out);
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 2) == KMED_RX_LOG, "the last command's frame");
	kmed_rx_posted(&k, 1);			/* before the submit */
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 2) == KMED_RX_LOG, "its completion again, inside the submit");
	kmed_rx_posted(&k, 1);			/* the inner repost, before its submit */
	/* both submits return */
	CHECK(k.rx_out == 1, "rx_out %u after a completion inside its own repost", k.rx_out);
	kmed_rx_posted(&k, 1);
	kmed_rx_unposted(&k);			/* a refused submit */
	CHECK(k.rx_out == 1, "rx_out %u after a refused submit", k.rx_out);

	/* the old behaviour: heard during the posting, sends at once anyway */
	m_init(&m);
	m.at[0] = 5;
	m.n[0] = 1;
	m.points = 1;
	CHECK(m_claim(&m, 64, RTBM_CLAIM_OLD) == KMED_OK, "claim, old behaviour");
	m_verify(&m, "old behaviour, a frame inside the posting", RTBM_ST_HEARD, 1, 1);
	CHECK(kmed_release(&m.k, &next) == KMED_ACT_TEARDOWN, "torn down at release");
	m_teardown(&m);

	/* the log counts from the ring's start on a fresh lane only: not once parked, not when adopted */
	m_init(&m);
	m.at[0] = 2;
	m.n[0] = 1;
	m.points = 1;
	CHECK(m_claim(&m, 64, RTBM_CLAIM_KEEP) == KMED_OK && m.k.log_from_start, "a fresh lane that keeps");
	CHECK(kmed_release(&m.k, &next) == KMED_ACT_PARK && !m.k.log_from_start, "parked");
	m_stream(&m, 70, M_INSIDE);
	CHECK(m.sunk == 70 && m.logged == 1 && m.k.rx_out == 63, "sunk %llu logged %llu rx_out %u", (unsigned long long)m.sunk,
	      (unsigned long long)m.logged, m.k.rx_out);
	rq = claim_rq(64, 9, 9, RTBM_CLAIM_KEEP);
	CHECK(kmed_claim(&m.k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && !m.k.log_from_start, "adopted");
	kmed_status(&m.k, &st);
	CHECK(st.log_from_start == 0, "an adopted lane's status page says log_from_start %u", st.log_from_start);
	CHECK(kmed_set_keep(&m.k, 0) == KMED_OK && kmed_release(&m.k, &next) == KMED_ACT_TEARDOWN, "released");
	m_teardown(&m);
}

/* Every change of state moves `gen`, and nothing else does: the shell publishes the registry's state when gen
 * differs from what it published (0.4.2: QUIET to HEARD in a completion was missed before). */
static void t_gen(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	struct rtbm_claim rq;
	uint32_t g, next;

	kmed_init(&k);
	g = k.gen;
	CHECK(open_kmed(&k, 16, 9, 9, 0, &kind) == KMED_OK && k.state == RTBM_ST_QUIET && k.gen == g + 2,
	      "claim: SETUP then QUIET, gen moved %u", k.gen - g);
	g = k.gen;
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 0) == KMED_RX_LOG && k.gen == g && k.state == RTBM_ST_QUIET,
	      "a damaged frame changes no state");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 1) == KMED_RX_LOG && k.state == RTBM_ST_HEARD && k.gen == g + 1,
	      "QUIET to HEARD in a completion");
	kmed_rx_posted(&k, 1);
	g = k.gen;
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 2) == KMED_RX_LOG && k.gen == g, "a frame on a heard lane");
	kmed_rx_posted(&k, 1);
	CHECK(send(&k, 3) == KMED_OK && k.gen == g, "a send");
	CHECK(kmed_set_keep(&k, 1) == KMED_OK && k.gen == g, "KEEP");
	CHECK(kmed_release(&k, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED && k.gen == g + 1, "parked");
	g = k.gen;
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 3) == KMED_RX_SINK && k.gen == g, "a frame sunk");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_tick(&k, &next) == KMED_ACT_AGAIN && k.gen == g, "a tick with frames out");
	rq = claim_rq(16, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && k.gen == g + 1, "adopted: QUIET");
	g = k.gen;
	CHECK(kmed_link_lost(&k, RTBM_END_HOST) == KMED_ACT_TEARDOWN && k.state == RTBM_ST_LOST && k.gen == g + 1, "LOST");
	g = k.gen;
	teardown(&k);
	CHECK(k.state == RTBM_ST_LOST && k.gen == g, "a teardown ending in LOST changes nothing");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && k.gen == g + 1, "the wake: STOPPED");

	/* the steady state: a completion that is not clean ends log_from_start (0.4.2), a clean one does not */
	kmed_init(&k);
	CHECK(open_kmed(&k, 16, 9, 9, 0, &kind) == KMED_OK && k.log_from_start, "a fresh lane");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG && k.log_from_start, "a clean frame");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 1) == KMED_RX_LOG && !k.log_from_start, "a damaged frame");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_release(&k, &next) == KMED_ACT_TEARDOWN, "released");
	teardown(&k);
}

/* the interface's checks */
static void t_checks(void)
{
	struct rtbm_claim rq = claim_rq(0, 0, 0, 0);
	uint32_t bit, ro, unc;

	CHECK(rtbm_trust_ceiling(0, 2) == 0 && rtbm_trust_ceiling(1, 2) == 2 && rtbm_trust_ceiling(1, 3) == 0 &&
	      rtbm_trust_ceiling(1, 1) == 1, "trust ceiling");
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_OK, "kernel-mediated at ceiling 0");
	rq.ring_size = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_BAD, "ring of 8");
	rq.ring_size = 4095;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_OK, "ring of 4095");
	rq.hop_out = 16;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_BAD, "hop above the maximum");
	rq.hop_out = 0;
	rq.reserved[2] = 1;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_BAD, "reserved");
	rq.reserved[2] = 0;
	rq.flags = 16;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_BAD, "unknown flag");
	rq.flags = RTBM_CLAIM_KEEP | RTBM_CLAIM_REMAKE;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_OK, "keep and remake together");
	rq.flags = RTBM_CLAIM_KEEP | RTBM_CLAIM_OLD;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_BAD, "keep with the old behaviour");
	rq.flags = 0;
	rq = claim_rq(0, 9, 9, 0);
	rq.mode = RTBM_MODE_RING;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_PRIV, "ring mode at ceiling 0");
	CHECK(rtbm_claim_check(&rq, 1, 15) == KMED_OK, "ring mode at ceiling 1");
	rq.ring_size = 1024;
	CHECK(rtbm_claim_check(&rq, 2, 15) == KMED_BAD, "ring mode above 512");
	rq.ring_size = 0;
	rq.flags = RTBM_CLAIM_OLD;
	CHECK(rtbm_claim_check(&rq, 1, 15) == KMED_PRIV && rtbm_claim_check(&rq, 2, 15) == KMED_OK,
	      "ring mode, old behaviour, needs ceiling 2");
	rq.flags = 0;
	rq.tx_qflags = 4;
	CHECK(rtbm_claim_check(&rq, 2, 15) == KMED_BAD, "ring mode with another queue flag");
	rq.tx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 2, 15) == KMED_OK, "ring mode with queue flag 8");
	rq.rx_irq_mode = 2;
	CHECK(rtbm_claim_check(&rq, 2, 15) == KMED_BAD, "ring mode with a command mode");
	rq.mode = 3;
	CHECK(rtbm_claim_check(&rq, 2, 15) == KMED_BAD, "unknown mode");
	/* kernel-mediated: settings other than an ordinary lane's need the ceiling 2 */
	rq = claim_rq(0, 0, 0, 0);
	rq.tx_qflags = 4;
	rq.rx_qflags = 0;
	rq.tx_irq_mode = rq.tx_idx_mode = 2;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_OK, "kernel-mediated, the ordinary settings written out, ceiling 0");
	rq.tx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_PRIV && rtbm_claim_check(&rq, 1, 15) == KMED_PRIV &&
	      rtbm_claim_check(&rq, 2, 15) == KMED_OK, "kernel-mediated with queue flag 8 needs ceiling 2");
	rq.tx_qflags = RTBM_UNSET32;
	rq.rx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 1, 15) == KMED_PRIV, "kernel-mediated, receive queue flag 8, ceiling 1");
	rq.rx_qflags = RTBM_UNSET32;
	rq.tx_irq_mode = 4;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_PRIV && rtbm_claim_check(&rq, 2, 15) == KMED_OK,
	      "kernel-mediated, another transmit interrupt mode needs ceiling 2");
	rq.tx_irq_mode = RTBM_UNSET32;
	rq.rx_idx_mode = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15) == KMED_PRIV, "kernel-mediated, a receive mode set, ceiling 0");

	CHECK(rtbm_unlock_check(RTBM_UNLOCK_DESC, RTBM_MODE_KMED, 2, 0, 0, &bit) == KMED_UNSUPPORTED, "DESC, kernel-mediated");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_DESC, RTBM_MODE_RING, 0, 0, 0, &bit) == KMED_PRIV, "DESC at ceiling 0");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_DESC, RTBM_MODE_RING, 1, 0, 0, &bit) == KMED_OK && bit == RTBM_UNLOCKED_DESC, "DESC");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_REGS, RTBM_MODE_RING, 1, 0, RTBM_UNLOCKED_DESC, &bit) == KMED_PRIV, "REGS at 1");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_REGS, RTBM_MODE_RING, 2, 0, 0, &bit) == KMED_BAD, "REGS before DESC");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_REGS, RTBM_MODE_RING, 2, 0, RTBM_UNLOCKED_DESC, &bit) == KMED_OK &&
	      bit == RTBM_UNLOCKED_REGS, "REGS");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_ROUTER, RTBM_MODE_KMED, 0, 0, 0, &bit) == KMED_PRIV, "ROUTER switched off");
	CHECK(rtbm_unlock_check(RTBM_UNLOCK_ROUTER, 0, 0, 1, 0, &bit) == KMED_OK && bit == RTBM_UNLOCKED_ROUTER, "ROUTER");
	CHECK(rtbm_unlock_check(0x52494E4700000020ull, RTBM_MODE_RING, 2, 1, 0, &bit) == KMED_BAD,
	      "interface 3's key is no key of interface 4");

	CHECK(rtbm_map_check(RTBM_MEM_STATUS, 0, RTBM_ST_NONE, 0, &ro, &unc) == KMED_OK && ro, "status page, read-only");
	CHECK(rtbm_map_check(RTBM_MEM_TX, RTBM_MODE_KMED, RTBM_ST_QUIET, 0, &ro, &unc) == KMED_OK && !ro, "buffer");
	CHECK(rtbm_map_check(RTBM_MEM_TX, 0, RTBM_ST_PARKED, 0, &ro, &unc) == KMED_OFFLINE, "buffer of a parked lane");
	CHECK(rtbm_map_check(RTBM_MEM_RX_DESC, RTBM_MODE_KMED, RTBM_ST_QUIET, 0, &ro, &unc) == KMED_OK && ro,
	      "receive descriptors, read-only, kernel-mediated (early receive)");
	CHECK(rtbm_map_check(RTBM_MEM_TX_REGS, RTBM_MODE_KMED, RTBM_ST_QUIET, 0, &ro, &unc) == KMED_UNSUPPORTED,
	      "register page in kernel-mediated mode");
	CHECK(rtbm_map_check(RTBM_MEM_TX_REGS, RTBM_MODE_RING, RTBM_ST_QUIET, 0, &ro, &unc) == KMED_OK && ro && unc,
	      "register page read-only, uncached");
	CHECK(rtbm_map_check(RTBM_MEM_TX_DESC_RW, RTBM_MODE_RING, RTBM_ST_HEARD, 0, &ro, &unc) == KMED_PERM,
	      "writable descriptors before DESC");
	CHECK(rtbm_map_check(RTBM_MEM_TX_DESC_RW, RTBM_MODE_RING, RTBM_ST_HEARD, RTBM_UNLOCKED_DESC, &ro, &unc) == KMED_OK && !ro,
	      "writable descriptors");
	CHECK(rtbm_map_check(RTBM_MEM_RX_REGS_RW, RTBM_MODE_RING, RTBM_ST_HEARD, RTBM_UNLOCKED_DESC, &ro, &unc) == KMED_PERM,
	      "writable register page before REGS");
	CHECK(rtbm_map_check(RTBM_MEM_RX_REGS_RW, RTBM_MODE_RING, RTBM_ST_HEARD, RTBM_UNLOCKED_DESC | RTBM_UNLOCKED_REGS,
			     &ro, &unc) == KMED_OK && !ro && unc, "writable register page, uncached");
	CHECK(rtbm_map_check(RTBM_MEM_TYPES, RTBM_MODE_RING, RTBM_ST_HEARD, 3, &ro, &unc) == KMED_BAD, "unknown type");

	CHECK(rtbm_reg_check(0, 0, 0, 0) == KMED_BAD && rtbm_reg_check(0, 0, RTBM_REG_MAX_BYTES + 1, 0) == KMED_BAD,
	      "registration size");
	CHECK(rtbm_reg_check(3, 768ull << 20, 256ull << 20, 0) == KMED_OK, "up to the default bound");
	CHECK(rtbm_reg_check(4, 1024ull << 20, 4096, 0) == KMED_NOSPACE, "beyond the default bound of 1024 MiB");
	CHECK(rtbm_reg_check(0, 0, 64ull << 20, 32) == KMED_NOSPACE, "beyond a bound of 32 MiB");
	CHECK(rtbm_reg_check(RTBM_MAX_REGS, 0, 4096, 0) == KMED_NOSPACE, "too many registrations");

	CHECK(rtbm_send_frames(0, 1) == 1 && rtbm_send_frames(4096, 8193) == 3 && rtbm_send_frames(100, 10) == 0 &&
	      rtbm_send_frames(0, 0) == 0 && rtbm_send_frames(RTBM_TX_BYTES - 4096, 4097) == 0 &&
	      rtbm_send_frames(RTBM_TX_BYTES, 1) == 0, "SEND's arguments");
}

int main(void)
{
	t_quiet();
	t_release();
	t_adopt();
	t_lost();
	t_old();
	t_admin();
	t_keep();
	t_frozen_teardown();
	t_posting_clean();
	t_posting_inside();
	t_posting_queued();
	t_posting_stream();
	t_posting_fail();
	t_posting_calls();
	t_gen();
	t_checks();
	printf("kernel-mediated rules: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
