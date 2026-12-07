/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_kmed.c - every rule of kernel-mediated mode (kmed.c), and the
 * interface's shared checks, at user level. The family's commands are played
 * by the test: a "submit" is kmed_tx_submitted(), a completion
 * kmed_tx_done() or kmed_rx_done(), a teardown kmed_teardown_take() and
 * kmed_teardown_done(). The claim's posting of the receive commands (its order
 * around the paths, its end and the held commands' return) runs against a model of the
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
	enum kmed_res r = rtbm_claim_check(&rq, RTBM_TRUST_KMED, 15, 1);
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
	/* the claim's order: all but the last before the paths, the last after them */
	if ((r = kmed_paths_on(k)))
		return r;
	while (kmed_rx_next(k, &slot))
		kmed_rx_posted(k, 1);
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

/* The owner leaves at `at` on the janitor's clock. At rest (nothing pending, no keep) the lane is parked as a sink
 * for the release's grace, then torn down by the janitor's tick at its end: this answers that tick's act (TEARDOWN).
 * Otherwise kmed_release's own act. */
static enum kmed_act release_grace(struct kmed_lane *k, uint64_t at)
{
	uint32_t next = 0;
	enum kmed_act act = kmed_release(k, at, &next);

	if (act != KMED_ACT_GRACE)
		return act;
#ifndef LANECLEAR_BASE	/* `make laneclear-base`: the claim before the fix has no grace */
	CHECK(next == RTBM_RELEASE_GRACE_MS && k->state == RTBM_ST_PARKED && k->grace && !k->owned && !k->tx_out,
	      "the release's grace: next %u, state %u, grace %u", next, k->state, k->grace);
#endif
	return kmed_tick(k, at + RTBM_RELEASE_GRACE_MS, &next);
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK && next == RTBM_JANITOR_FAST_MS, "release over pending frames");
	while (k.tx_out)
		kmed_tx_done(&k);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_TEARDOWN, "a drained parked lane was not torn down at the tick");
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
	/* at rest: parked for the release's grace, a sink until its end, then torn down */
#ifndef LANECLEAR_BASE	/* `make laneclear-base`: the claim before the fix has no grace */
	CHECK(kmed_release(&k, 5000, &next) == KMED_ACT_GRACE && next == RTBM_RELEASE_GRACE_MS, "release at rest: the grace");
	CHECK(k.state == RTBM_ST_PARKED && !k.owned && !k.stopping && k.grace && k.reason == RTBM_END_RELEASE,
	      "the grace: state %u stopping %u", k.state, k.stopping);
	CHECK(kmed_send(&k, 1) == KMED_PERM, "a send after the release");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_SINK, "a frame in the grace was not sunk");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_tick(&k, 5000 + RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_TEARDOWN, "the grace's end: no teardown");
#else
	CHECK(kmed_release(&k, 5000, &next) == KMED_ACT_TEARDOWN, "release at rest");
#endif
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_DROP, "a completion during a teardown was posted again");
	k.rx_out++;			/* undo the test's own completion */
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED && k.reason == RTBM_END_RELEASE, "state %u reason %u", k.state, k.reason);

	/* frames pending: parked */
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim again");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG, "hello");
	kmed_rx_posted(&k, 1);
	CHECK(send(&k, 3) == KMED_OK, "frames");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK && next == 50, "release over 3 pending frames");
	CHECK(k.state == RTBM_ST_PARKED && !k.owned && k.tx_out == 3, "not parked: state %u", k.state);
	kmed_status(&k, &st);
	CHECK(st.state == RTBM_ST_PARKED && st.tx_pending == 3 && st.mode == RTBM_MODE_KMED, "status page");
	/* the sink: what arrives is posted again unlogged (one was sunk in the grace above) */
	for (i = 0; i < 5; i++) {
		CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_SINK, "a frame for a parked lane was not sunk");
		kmed_rx_posted(&k, 1);
	}
#ifndef LANECLEAR_BASE
	CHECK(k.sunk == 6 && !k.heard, "sunk %llu heard %u", (unsigned long long)k.sunk, k.heard);
#endif
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_AGAIN && next == 50, "first tick: fast while things move");
	/* nothing moves for a second: the janitor slows down */
	for (i = 0; i < 25; i++)
		kmed_tick(&k, 0, &next);
	CHECK(next == RTBM_JANITOR_SLOW_MS, "the janitor did not slow down after a second of silence: %u", next);
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_AGAIN && next == 50, "a completion did not bring the fast pace back");
	kmed_tx_done(&k);
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_TEARDOWN, "drained: no teardown at the tick");
	CHECK(kmed_claim(&k, &(struct rtbm_claim){ .mode = RTBM_MODE_KMED }, &kind) == KMED_AGAIN,
	      "a claim during a teardown was not told to try again");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED, "state %u", k.state);
	/* a release while the rings are not yet started */
	{
		struct rtbm_claim rq = claim_rq(0, 0, 0, 0);

		CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim");
		CHECK(kmed_send(&k, 1) == KMED_NOTREADY, "a send before the rings started");
		CHECK(kmed_release(&k, 0, &next) == KMED_ACT_TEARDOWN, "release in SETUP");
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK, "park");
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
	/* the same geometry, exact hop 9, while the previous owner's two frames are out: "try again" until both have
	 * left (H4: their slots can be neither zeroed under the controller nor handed over) */
	rq = claim_rq(128, 9, 0, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_AGAIN && k.state == RTBM_ST_PARKED && !k.owned && k.adoptions == 0,
	      "adoption over the previous owner's two frames: state %u", k.state);
	kmed_tx_done(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_AGAIN && !k.owned, "adoption over the previous owner's last frame");
	kmed_tx_done(&k);
	/* the same geometry: exact hop 9, or first free from 8 */
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED, "adoption by the exact hop");
	CHECK(k.state == RTBM_ST_QUIET && !k.heard && k.owned && k.adoptions == 1 && k.tx_out == 0,
	      "adopted: state %u heard %u pending %u", k.state, k.heard, k.tx_out);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY, "a second owner");
	CHECK(send(&k, 1) == KMED_OK, "the adopter's probe");
	CHECK(kmed_send(&k, 1) == KMED_AGAIN, "a second frame while quiet");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK, "park again over the probe");
	rq = claim_rq(128, 8, 0, RTBM_CLAIM_FIRST_FREE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_AGAIN, "first free from 8 over the probe");
	kmed_tx_done(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && k.adoptions == 2,
	      "adoption by first free from 8");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG && k.state == RTBM_ST_HEARD, "the adopter heard");
	kmed_rx_posted(&k, 1);
	/* parked, drained before the janitor looked, and a claim of another geometry: the lane goes now */
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, 0, &next) == KMED_ACT_PARK, "park");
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_NONE && !k.owned, "the owner's close after the loss");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_LOST, "a lost link came back at a wake");

	/* parked (nobody owns it), then the link goes */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, 0, &next) == KMED_ACT_PARK, "park");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_TEARDOWN, "a parked lane at a lost link");
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_NONE, "the janitor acted on a lost lane");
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_NONE && kmed_teardown_due(&k), "the release must take the due teardown");
	teardown(&k);
	CHECK(!kmed_teardown_due(&k), "a teardown still due");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && kmed_idle(&k), "not claimable after the wake: %u", k.state);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "a claim after the wake");
	/* a lost link while a release's teardown runs: it ends in LOST */
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "release");
	CHECK(kmed_teardown_take(&k), "take");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_NONE, "a second teardown decided over one running");
	while (k.rx_out)
		kmed_rx_done(&k, KMED_RXC_ABORTED, 0);
	kmed_teardown_done(&k, 1);
	CHECK(k.state == RTBM_ST_LOST, "state %u", k.state);

	/* a teardown that gives up */
	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, 0, &kind) == KMED_OK, "claim");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN && kmed_teardown_take(&k), "release");
	kmed_teardown_done(&k, 0);
	CHECK(k.state == RTBM_ST_LEAKED && kmed_claim(&k, &rq, &kind) == KMED_LEAKED &&
	      kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_NONE && k.state == RTBM_ST_LEAKED, "leaked");
}

/* the eager claim (RTBM_CLAIM_EAGER) on request: teardown at close, sends at once */
static void t_eager(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 0, 0, RTBM_CLAIM_EAGER, &kind) == KMED_OK, "the eager claim");
	CHECK(k.state == RTBM_ST_QUIET, "state %u", k.state);
	CHECK(send(&k, 5) == KMED_OK && send(&k, 1) == KMED_OK, "the eager claim sends at once");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_TEARDOWN, "the eager claim tears down over pending frames");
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
	CHECK(send(&k, 1) == KMED_OK && kmed_release(&k, 0, &next) == KMED_ACT_PARK, "park");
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED && k.tx_out == 0,
	      "a kept lane released with nothing pending: act and state %u", k.state);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_NONE && k.state == RTBM_ST_PARKED && next == 0,
	      "the janitor tore a kept lane down");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_SINK, "a kept lane's receive side is not sunk");
	kmed_rx_posted(&k, 1);
	/* the same geometry adopts it; an adopter without the flag lets it go at its release */
	rq = claim_rq(64, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && !k.keep, "adoption without keep");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "an adopter that did not keep: torn down at release");
	teardown(&k);
	CHECK(k.state == RTBM_ST_STOPPED && !k.keep, "state %u keep %u", k.state, k.keep);

	/* a fresh end by the owner: the policy dropped before the close */
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK, "keeping claim");
	CHECK(kmed_set_keep(&k, 2) == KMED_BAD, "keep 2");
	CHECK(kmed_set_keep(&k, 0) == KMED_OK && !k.keep && !(k.claim_flags & RTBM_CLAIM_KEEP), "keep dropped");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "the owner dropped keep: torn down at release");
	CHECK(kmed_set_keep(&k, 1) == KMED_PERM, "keep by no owner");
	teardown(&k);
	/* and taken by an owner that claimed without the flag */
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kmed_set_keep(&k, 1) == KMED_OK && k.keep,
	      "keep taken after the claim");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED, "kept after a late KEEP");

	/* a fresh end by another process: REMAKE on the drained kept lane, even of the same geometry */
	rq = claim_rq(64, 9, 9, RTBM_CLAIM_REMAKE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST && !k.owned,
	      "remake of a drained kept lane: kind %d", kind);
	teardown(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "the fresh lane after the remake");
	kmed_set_hops(&k, 9, 9);
	kmed_rx_posted(&k, 63);
	CHECK(kmed_rings_started(&k) == KMED_BAD, "the end of SETUP before the paths");
	CHECK(kmed_paths_on(&k) == KMED_OK && kmed_paths_on(&k) == KMED_BAD, "the paths, once");
	CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_QUIET && !k.keep, "fresh end quiet");
	/* REMAKE over pending frames: refused, the lane stays parked; the administrator can take it down */
	CHECK(send(&k, 1) == KMED_OK && kmed_set_keep(&k, 1) == KMED_OK, "a frame, keep");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK, "parked over a pending frame");
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_BUSY && k.state == RTBM_ST_PARKED, "remake over a pending frame");
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_NONE && k.state == RTBM_ST_PARKED, "drained, still kept");
	/* another geometry, drained: torn down first, as for any drained parked lane */
	rq = claim_rq(128, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST, "another geometry on a kept lane");
	teardown(&k);

	/* a kept lane goes at a lost link and by the administrator */
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kmed_release(&k, 0, &next) == KMED_ACT_PARK,
	      "kept again");
	CHECK(kmed_admin_teardown(&k) == KMED_OK && k.reason == RTBM_END_FORCED, "the administrator takes a kept lane down");
	teardown(&k);
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kmed_release(&k, 0, &next) == KMED_ACT_PARK,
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

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK, "claim");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "drained release: teardown");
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

/* ---- the claim's posting of the receive commands, against a model of the family -------------------------- */

/* The family's receive queue, as far as the shell can tell: a submit puts a command in the next descriptor
 * (post p at descriptor p % ring); a frame fills the oldest descriptor given and not filled (the default
 * end-to-end flow control holds a frame that finds none until one is posted, and every frame while the lane's
 * paths are not active: no frame lands before them); a filled command's completion runs either inside the
 * submit that let the frame in (on the submitting thread, as measured on the bench) or later, on the work
 * loop, in ring order (queued). m_claim, m_rx_done and m_submit's callers are the shell's postEarlyL, doActivate,
 * startRingsL and rxDone reduced to their kmed calls and submits (the claim's order: the commands but the last before
 * the paths, the last after them; the fallback to the paths-first order when the family refuses a queue's start or a
 * submit before the paths). The probe is mirrored as the shell keeps it: looked at only during the claim's burst. */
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
	/* the shell's probe (rxDone, probeRx, rxSubmitL), as the shell counts: every completion (pr_all); during the
	 * claim's burst only (probe_on), completions inside one of the shell's marked submits (the model's family runs
	 * them on the submitting thread), the deepest nesting of marked submits, completions during the posting */
	uint64_t pr_all, pr_in_submit, pr_posting;
	uint32_t pr_depth_max;
	int probe_on;                           /* fProbeOn: from the early posting to the end of OP_START_RINGS */
	uint32_t mark_depth;                    /* the shell's marked submits in progress (rxSubmitL) */
	uint64_t marks;                         /* marked submits made */
	uint64_t page_stores;                   /* probeToPage: at the claim's fresh page and the burst's end only */
	uint64_t steady_inside;                 /* completions the family ran inside a submit outside a burst (the
						 * probe looks at none of them) */
	struct { uint64_t all, in_submit, posting; uint32_t depth_max; } page;  /* the page's words as last written */
	/* the paths and the claim's order */
	int paths;                              /* the lane's paths are active: frames land only from then on */
	int start_refuses;                      /* the family refuses a queue's start before the paths: the fallback at
						 * the start, the paths-first order and posting */
	int submit_needs_paths;                 /* the family refuses every receive submit before the paths */
	uint32_t win_mode;                      /* frames held at the peer that land when the paths come up: their
						 * completions run on the work loop while the claim is outside the gate
						 * (M_INSIDE: at once, in no submit of ours) or after the claim (M_QUEUED) */
	int refuse_unexpected;                  /* the family's refusals before the paths carry a code that does not say
						 * "not ready": no fallback, the claim fails */
	int paths_fail;                         /* the family refuses the paths' activation (doActivate's OP_ACT_FAIL) */
	uint64_t give_back_at;                  /* inside this submit the family gives back every command it holds, with
						 * no frame (give_back_how) */
	int give_back_paths;                    /* ... and when the paths come up */
	enum kmed_rxc give_back_how;            /* their completion's status (aborted, or a success with no frame) */
	uint64_t gaps;                          /* descriptors given back with no frame: frame f lands at post f + gaps */
	uint64_t held_back;                     /* completions kmed held unlogged (KMED_RX_HOLD) */
	int fallback;                           /* the claim took the fallback (kmed's paths_first) */
	int lfs_cleared;                        /* the fallback came at a refused submit: log_from_start cleared */
	uint64_t paths_at;                      /* submits made when the paths came up */
	uint32_t out_at_paths;                  /* commands with the family when the paths came up */
	uint64_t waiting_at_paths;              /* frames waiting at the peer then (they land at once) */
	uint64_t faults;                        /* a completion of a command not filled, a frame out of ring order */
	uint32_t mode_now;                      /* how the completions run now (after the claim: set by the test) */
};

static void m_fill(struct model *m, uint32_t mode);
static void m_give_back(struct model *m);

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

/* the probe's words written to the status page (probeToPage) */
static void m_page(struct model *m)
{
	m->page.all = m->pr_all;
	m->page.in_submit = m->pr_in_submit;
	m->page.posting = m->pr_posting;
	m->page.depth_max = m->pr_depth_max;
	m->page_stores++;
}

/* probeEnd: the claim's burst is over (OP_START_RINGS returned, or OP_ACT_FAIL) */
static void m_probe_end(struct model *m)
{
	m->probe_on = 0;
	m_page(m);
}

static int m_submit_family(struct model *m, uint32_t slot);

/* the shell's rxSubmitL: marked for the probe only during the claim's burst (fProbeOn read once), then the family's
 * submit */
static int m_submit(struct model *m, uint32_t slot)
{
	int mark = m->probe_on, ret;

	if (mark) {
		m->mark_depth++;
		m->marks++;
	}
	ret = m_submit_family(m, slot);
	if (mark)
		m->mark_depth--;
	return ret;
}

/* the family's submit of a receive command */
static int m_submit_family(struct model *m, uint32_t slot)
{
	uint64_t s = ++m->submits, arrive = 0;
	uint32_t mode = m->mode_now, i;

	if (s == m->fail_at || (m->submit_needs_paths && !m->paths))
		return -1;
	if (m->depth && m->k.posting)
		m->nested_in_posting++;
	if (slot >= m->ncmd || m->where[slot] != M_NEITHER) {
		m->double_post++;
		return -1;
	}
	/* early receive's rule in the library: the descriptor of frame f is written again only once frame f + 1
	 * is in the log (the descriptor of post p held frame p - ring) */
	if (!m->gaps && m->k.state != RTBM_ST_PARKED && m->posts >= m->ring && m->logged < m->posts - m->ring + 2)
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
	if (s == m->give_back_at)
		m_give_back(m);	/* inside this submit, every command the family holds comes back with no frame */
	m->depth--;
	return 0;
}

/* the shell's rxDone, its kmed call and its submit */
static void m_rx_done(struct model *m, uint32_t slot, uint64_t post, enum kmed_rxc how)
{
	enum kmed_rx act;

	/* rxDone's probe: one count, one branch; probeRx only during the claim's burst */
	m->pr_all++;
	if (m->probe_on) {
		if (m->mark_depth) {
			m->pr_in_submit++;
			if (m->mark_depth > m->pr_depth_max)
				m->pr_depth_max = m->mark_depth;
		}
		if (m->k.state == RTBM_ST_SETUP && m->k.posting)
			m->pr_posting++;
	} else if (m->depth) {
		m->steady_inside++;
	}
	if (slot >= m->ncmd || m->where[slot] != M_DONE)
		m->faults++;
	m->where[slot] = M_NEITHER;
	act = kmed_rx_done(&m->k, how, slot);
	if (act == KMED_RX_DROP) {
		m->drops++;
		return;
	}
	if (act == KMED_RX_HOLD) {
		m->held_back++;	/* no frame: kmed holds it unlogged, the claim posts it again after SETUP */
		return;
	}
	if (act == KMED_RX_LOG || act == KMED_RX_LOG_HOLD) {
		/* frame n at post n + gaps (descriptors given back with no frame moved the family's ring) */
		if (post != m->logged + m->gaps)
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
	/* no frame lands before the paths: the peer's end-to-end flow control holds them */
	while (m->paths && m->filled < m->frames && m->out_n) {
		uint32_t slot = m->out[m->out_h].slot;
		uint64_t post = m->out[m->out_h].post, f = m->filled++;
		enum kmed_rxc how = m->abort_from && f + 1 >= m->abort_from ? KMED_RXC_ABORTED :
				    m_bad(m, f) ? KMED_RXC_BAD : KMED_RXC_CLEAN;

		m->out_h = (m->out_h + 1) % RTBM_RX_SLOTS;
		m->out_n--;
		if (post != f + m->gaps)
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

/* the family gives back every command it holds, oldest first, with no frame (give_back_how: aborted, or a success
 * that wrote nothing); their completions run at once, in ring order (nothing may be queued before them here) */
static void m_give_back(struct model *m)
{
	if (m->q_n)
		m->faults++;
	while (m->out_n) {
		uint32_t slot = m->out[m->out_h].slot;
		uint64_t post = m->out[m->out_h].post;

		m->out_h = (m->out_h + 1) % RTBM_RX_SLOTS;
		m->out_n--;
		m->where[slot] = M_DONE;
		m->gaps++;
		m_rx_done(m, slot, post, m->give_back_how);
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

/* the shell's claim of a fresh lane: claim, hops (setupL, openTxL, openRxL); postEarlyL (the burst begins,
 * the queues start, the commands but the last posted before the paths; the fallback on a refused start or submit
 * whose code says "not ready", or on a command given back before the paths; kmed_paths_on last); doActivate's paths
 * (a refused activation fails the claim; frames held at the peer land now, their completions run on the work loop
 * meanwhile or after the claim: win_mode); startRingsL (the commands left, the end of SETUP, the held commands back,
 * kmed_claim_end); probeEnd on every way out (OP_ACT_FAIL or the end of OP_START_RINGS). KMED_NOSPACE stands for a
 * refused submit or start (the family's code), KMED_GONE for a refused activation, KMED_OFFLINE for the shell's
 * sleep flag */
static enum kmed_res m_claim(struct model *m, uint32_t ring, uint32_t flags)
{
	struct rtbm_claim rq = claim_rq(ring, 9, 9, flags);
	enum kmed_claim_kind kind;
	enum kmed_res r;
	uint32_t slot;

	m->ring = ring;
	m->ncmd = ring - 1 < RTBM_RX_SLOTS ? ring - 1 : RTBM_RX_SLOTS;
	m->paths = 0;
	m->fallback = 0;
	m->lfs_cleared = 0;
	if ((r = kmed_claim(&m->k, &rq, &kind)) != KMED_OK)
		return r;
	if (kind != KMED_CLAIM_FRESH)
		return KMED_BAD;
	kmed_set_hops(&m->k, 9, 9);
	m->logged = 0;		/* setupL's fresh status page */
	m_page(m);		/* statusFresh copies the probe's counts to it */
	/* postEarlyL */
	m->probe_on = 1;
	if (m->start_refuses) {
		if (m->refuse_unexpected) {
			m_probe_end(m);
			return KMED_NOSPACE;	/* a code that does not say "not ready": no fallback */
		}
		if ((r = kmed_paths_first(&m->k)) != KMED_OK) {
			m_probe_end(m);
			return r;
		}
		m->fallback = 1;
	} else {
		if ((r = kmed_rx_posting(&m->k, m->ncmd)) != KMED_OK) {
			m_probe_end(m);
			return r;
		}
		for (;;) {
			if (m->asleep) {
				m_probe_end(m);
				return KMED_OFFLINE;
			}
			if (!kmed_rx_next(&m->k, &slot))
				break;
			kmed_rx_posted(&m->k, 1);
			if (m_submit(m, slot)) {
				kmed_rx_unposted(&m->k);
				if (!m->paths && !m->refuse_unexpected && kmed_rx_refused(&m->k, slot) == KMED_OK) {
					m->fallback = 1;
					m->lfs_cleared = 1;
					break;
				}
				m_probe_end(m);
				return KMED_NOSPACE;
			}
		}
		/* no completion is legitimate before the paths: a command given back meanwhile takes the fallback */
		if (kmed_rx_early_back(&m->k)) {
			if ((r = kmed_paths_first(&m->k)) != KMED_OK) {
				m_probe_end(m);
				return r;
			}
			m->fallback = 1;
		}
	}
	if ((r = kmed_paths_on(&m->k)) != KMED_OK) {
		m_probe_end(m);
		return r;
	}
	/* doActivate, outside the gate: the paths; frames held at the peer land, their completions run as win_mode */
	if (m->paths_fail) {
		m_probe_end(m);		/* OP_ACT_FAIL */
		return KMED_GONE;
	}
	m->paths = 1;
	m->paths_at = m->submits;
	m->out_at_paths = m->out_n;
	m->waiting_at_paths = m->frames - m->filled;
	if (m->give_back_paths)
		m_give_back(m);
	m_fill(m, m->win_mode);
	/* startRingsL */
	if (m->asleep) {
		m_probe_end(m);
		return KMED_OFFLINE;
	}
	if (!m->k.post_paths || (!m->k.posting && (r = kmed_rx_posting(&m->k, m->ncmd)) != KMED_OK)) {
		m_probe_end(m);
		return m->k.post_paths ? r : KMED_NOTREADY;
	}
	for (;;) {
		if (m->asleep) {
			m_probe_end(m);
			return KMED_OFFLINE;
		}
		if (!kmed_rx_next(&m->k, &slot))
			break;
		kmed_rx_posted(&m->k, 1);
		if (m_submit(m, slot)) {
			kmed_rx_unposted(&m->k);
			m_probe_end(m);
			return KMED_NOSPACE;
		}
	}
	if ((r = kmed_rings_started(&m->k)) != KMED_OK) {
		m_probe_end(m);
		return r;
	}
	/* SETUP is over: the held commands go back, oldest first; a refusal leaves that one out, the claim stands */
	while (!m->asleep && kmed_rx_tail(&m->k, &slot)) {
		kmed_rx_posted(&m->k, 1);
		if (m_submit(m, slot)) {
			kmed_rx_unposted(&m->k);
			m->tail_refused++;
		}
	}
	kmed_claim_end(&m->k);
	m_probe_end(m);
	return KMED_OK;
}

/* the shell's teardown: the stopped ring gives every command back aborted, and the waiting completions run */
static void m_teardown(struct model *m)
{
	if (m->k.owned && !m->k.stopping)
		release_grace(&m->k, 0);	/* the owner's close: nothing pending, torn down at the grace's end */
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
	/* the log counts from the ring's start until a completion that is not clean */
	CHECK(st.state == state && st.rx_pending == m->out_n + m->q_n &&
	      st.log_from_start == (m->log_bad || m->lfs_cleared || m->gaps ? 0u : 1u),
	      "%s: status page state %u rx_pending %u log_from_start %u (%llu damaged, refused submit %d)", what, st.state,
	      st.rx_pending, st.log_from_start, (unsigned long long)m->log_bad, m->lfs_cleared);
	/* every command in rotation at the claim's end; no INFO flag that says otherwise */
	CHECK(!m->k.rx_short, "%s: %u commands out of rotation at the claim's end", what, m->k.rx_short);
	/* the probe outside a claim's burst: nothing marked, nothing looked at */
	CHECK(!m->probe_on && !m->mark_depth, "%s: probe on %d, %u marked submits in progress", what, m->probe_on,
	      m->mark_depth);
}

/* nothing comes in during the claim, then a stream */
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
 * between the last new command and the end of SETUP); one or three frames; clean, or the first one damaged.
 * Two orders: the claim's (the frames that come during the posting before the paths wait at the peer and land when
 * the paths come up, their completions on the work loop while the claim is outside the gate; at the last post, the
 * one after the paths, they land inside its submit) and the fallback's (a queue's start refused before the paths:
 * the paths-first order and posting, every frame inside the submit it came in) */
static void t_posting_inside(void)
{
	static struct model m;
	static const uint32_t rings[] = { 256, 16 };
	char what[128];

	for (uint32_t order = 0; order < 2; order++)
	for (uint32_t ri = 0; ri < 2; ri++) {
		uint32_t ncmd = rings[ri] - 1;
		const uint64_t at[] = { 1, 2, ncmd / 2, ncmd };

		for (uint32_t ai = 0; ai < 4; ai++)
			for (uint32_t nf = 1; nf <= 3; nf += 2)
				for (uint32_t bad = 0; bad < 2; bad++) {
					/* the claim's order: in a submit only at the last post (submit ncmd, after the paths) */
					uint32_t inside = order || at[ai] == ncmd ? nf : 0;

					m_init(&m);
					m.start_refuses = order;
					m.at[0] = at[ai];
					m.n[0] = nf;
					m.mode[0] = M_INSIDE;
					m.points = 1;
					if (bad) {
						m.bad[0] = 0;
						m.nbad = 1;
					}
					snprintf(what, sizeof(what), "%s, ring %u, %u frame(s) inside submit %llu%s",
						 order ? "fallback (the paths-first order)" : "the claim's order", rings[ri], nf,
						 (unsigned long long)at[ai], bad ? ", the first damaged" : "");
					CHECK(m_claim(&m, rings[ri], 0) == KMED_OK, "%s: claim", what);
					/* heard unless the only frame was damaged */
					m_verify(&m, what, bad && nf == 1 ? RTBM_ST_QUIET : RTBM_ST_HEARD, nf, nf);
					CHECK(m.log_bad == bad, "%s: %llu damaged entries", what, (unsigned long long)m.log_bad);
					CHECK(m.posts == ncmd + nf, "%s: %llu posts", what, (unsigned long long)m.posts);
					CHECK(order ? m.fallback && m.out_at_paths == 0 && m.k.post_before == 0 :
						      !m.fallback && m.out_at_paths == ncmd - 1 && m.k.post_before == ncmd - 1 &&
						      m.waiting_at_paths == (at[ai] < ncmd ? nf : 0),
					      "%s: fallback %d, %u commands out when the paths came up (%llu frames waiting), %u before them",
					      what, m.fallback, m.out_at_paths, (unsigned long long)m.waiting_at_paths, m.k.post_before);
					/* what the probe reads after such a claim */
					CHECK(m.pr_all == nf && m.pr_in_submit == inside && m.pr_posting == nf &&
					      m.pr_depth_max == (inside ? 1u : 0u),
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
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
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
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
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
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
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
 * every submit, which would keep SETUP going until a bound failed the claim were the held commands handed out
 * first), SETUP ends once the last command never posted is with the family; the commands held meanwhile go back
 * after it, their completions inside those submits are ordinary ones (logged, posted again from the completion), and
 * every frame is logged in descriptor order */
static void t_posting_stream(void)
{
	static struct model m;
	static const uint64_t paces[] = { 2, 1 };
	char what[64];

	for (uint32_t i = 0; i < 2; i++) {
		m_init(&m);
		m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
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
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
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
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
	m.at[0] = 9;
	m.n[0] = 1;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.fail_at = 64;         /* the first submit after the 63 commands never posted */
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.k.state == RTBM_ST_HEARD, "the held command refused after the posting");
	CHECK(m.tail_refused == 1 && m.k.rx_out == m.out_n && m.out_n == 62 && !m.k.held_n && !m.k.posting,
	      "refused %llu, rx_out %u, %u out, %u held", (unsigned long long)m.tail_refused, m.k.rx_out, m.out_n, m.k.held_n);
	{
		struct rtbm_info inf;

		memset(&inf, 0, sizeof(inf));
		kmed_info(&m.k, &inf);
		CHECK(m.k.rx_short == 1 && (inf.flags & RTBM_INFO_RX_SHORT), "the claim's end: %u out of rotation, flags %u",
		      m.k.rx_short, inf.flags);
	}
	m_teardown(&m);

	/* a sleep notice during the posting: from then on completions are aborted (not logged, nor posted: held
	 * unlogged as any command given back during the posting), and the shell's loop stops */
	m_init(&m);
	m.start_refuses = 1;     /* the fallback at the start: the paths-first order and posting */
	m.at[0] = 5;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.abort_from = 2;	/* the second frame's completion runs after the notice */
	CHECK(m_claim(&m, 256, 0) == KMED_OFFLINE, "the posting stops at the sleep flag");
	/* both commands stay held: nothing is submitted after the notice */
	CHECK(m.logged == 1 && !m.drops && m.held_back == 1 && m.k.held_n == 2 && m.k.post_back == 1 &&
	      m.k.rx_out == m.out_n && !m.k.log_from_start,
	      "logged %llu, dropped %llu, held %u (%llu unlogged), rx_out %u out %u, log_from_start %u",
	      (unsigned long long)m.logged, (unsigned long long)m.drops, m.k.held_n, (unsigned long long)m.held_back,
	      m.k.rx_out, m.out_n, m.k.log_from_start);
	kmed_setup_failed(&m.k);
	m_teardown(&m);
}

/* The claim's order: the commands but the last posted before the paths, the last after them. A peer that sends through
 * the whole claim: its frames wait at the peer until the paths come up, then land from descriptor 0 on; their
 * completions run on the work loop while the claim is outside the gate (before the last post), or after the claim;
 * more come inside the last post and the held commands' return (during). Nothing lost, nothing posted twice, no
 * submit inside a submit during the posting, every frame logged at its descriptor (log_from_start kept). */
static void t_order_claim(void)
{
	static struct model m;
	struct rtbm_info inf;
	char what[96];

	m_init(&m);
	CHECK(m_claim(&m, 256, 0) == KMED_OK, "claim");
	m_verify(&m, "the claim's order, nothing comes in", RTBM_ST_QUIET, 0, 0);
	CHECK(!m.fallback && !m.k.paths_first && m.paths_at == 254 && m.out_at_paths == 254 && m.k.post_before == 254 &&
	      m.posts == 255 && m.out_n == 255, "the paths after %llu submits, %u commands out then, %u before, %llu posts",
	      (unsigned long long)m.paths_at, m.out_at_paths, m.k.post_before, (unsigned long long)m.posts);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(!(inf.flags & RTBM_INFO_PATHS_FIRST), "INFO says paths first without a fallback");
	m_teardown(&m);

	for (uint32_t pace = 1; pace <= 2; pace++)
		for (uint32_t wm = M_INSIDE; wm <= M_QUEUED; wm++) {
			uint64_t early = 254 / pace;    /* frames that came during the posting before the paths */

			m_init(&m);
			m.every = pace;
			m.every_to = 300;
			m.every_mode = M_INSIDE;
			m.win_mode = wm;
			snprintf(what, sizeof(what), "the claim's order, a frame every %u submit(s), %s", pace,
				 wm == M_INSIDE ? "completions while the paths come up" : "completions after the claim");
			CHECK(m_claim(&m, 256, 0) == KMED_OK, "%s: claim", what);
			CHECK(!m.fallback && m.out_at_paths == 254 && m.k.post_before == 254 && m.waiting_at_paths == early,
			      "%s: %u commands out at the paths, %u before them, %llu frames waiting then", what, m.out_at_paths,
			      m.k.post_before, (unsigned long long)m.waiting_at_paths);
			if (wm == M_INSIDE) {
				/* every frame that waited is logged during the posting (held), and at pace 1 the last post's own */
				CHECK(m.k.post_frames == early + (pace == 1) && m.pr_posting == m.k.post_frames &&
				      m.pr_in_submit == m.frames - early,
				      "%s: %u frames during the posting, probe %llu during the posting, %llu inside a submit", what,
				      m.k.post_frames, (unsigned long long)m.pr_posting, (unsigned long long)m.pr_in_submit);
				m_verify(&m, what, RTBM_ST_HEARD, m.frames, m.k.post_frames);
			} else {
				/* queued: nothing ran during the claim; quiet, every command in rotation */
				CHECK(m.k.post_frames == 0 && m.pr_posting == 0 && m.pr_in_submit == 0 && m.q_n == early + (pace == 1),
				      "%s: %u frames during the posting, %u completions waiting", what, m.k.post_frames, m.q_n);
				m_verify(&m, what, RTBM_ST_QUIET, 0, 0);
				m_deliver(&m);
				m_verify(&m, what, RTBM_ST_HEARD, m.frames, 0);
			}
			CHECK(m.frames == (wm == M_INSIDE ? 300 / pace : m.frames), "%s: %llu frames", what,
			      (unsigned long long)m.frames);
			m_stream(&m, 600, M_QUEUED);
			m_deliver(&m);
			m_verify(&m, what, RTBM_ST_HEARD, m.frames, m.k.post_frames);
			m_teardown(&m);
		}
}

/* The fallback: the family refuses before the paths. A refused queue start: the paths first, then the whole posting
 * with the paths up (log_from_start kept: nothing was submitted before). A refused submit of command k (once, and
 * every submit before the paths): the paths first, command k handed out again after them, the rest posted with the
 * paths up; log_from_start cleared. A refusal after the paths fails the claim, and so does one after the
 * fallback. A sleep notice while the paths come up fails it too. INFO says paths first; the flag is the lane's (kept
 * by an adoption, gone with the lane). */
static void t_order_fallback(void)
{
	static struct model m;
	struct rtbm_claim rq;
	struct rtbm_info inf;
	enum kmed_claim_kind kind;
	uint32_t next;

	/* a refused start, a peer sending at every other submit */
	m_init(&m);
	m.start_refuses = 1;
	m.every = 2;
	m.every_to = 100;
	m.every_mode = M_INSIDE;
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.fallback && m.k.paths_first && !m.lfs_cleared && m.k.post_before == 0 &&
	      m.out_at_paths == 0, "a refused start: fallback %d, %u before the paths", m.fallback, m.k.post_before);
	m_verify(&m, "a refused start", RTBM_ST_HEARD, m.frames, m.k.post_frames);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK((inf.flags & RTBM_INFO_PATHS_FIRST) && m.k.log_from_start, "INFO's flag %u, log_from_start %u", inf.flags,
	      m.k.log_from_start);
	m_teardown(&m);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(!(inf.flags & RTBM_INFO_PATHS_FIRST) && !m.k.paths_first && !m.k.post_paths, "the flag goes with the lane");

	/* submit 10 (command 9) refused once before the paths; two frames came at submit 3 and wait at the peer */
	m_init(&m);
	m.fail_at = 10;
	m.at[0] = 3;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.fallback && m.lfs_cleared && m.k.paths_first && m.k.post_before == 9 &&
	      m.out_at_paths == 9 && m.waiting_at_paths == 2 && m.paths_at == 10,
	      "a refused submit: fallback %d, %u before the paths, %u out then, %llu waiting, paths after %llu submits",
	      m.fallback, m.k.post_before, m.out_at_paths, (unsigned long long)m.waiting_at_paths,
	      (unsigned long long)m.paths_at);
	m_verify(&m, "a refused submit before the paths", RTBM_ST_HEARD, 2, 2);
	CHECK(m.posts == 63 + 2 && !m.k.log_from_start, "%llu posts, log_from_start %u", (unsigned long long)m.posts,
	      m.k.log_from_start);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(inf.flags & RTBM_INFO_PATHS_FIRST, "INFO's flag after a refused submit");
	m_stream(&m, 200, M_INSIDE);
	m_verify(&m, "a refused submit before the paths, then a stream", RTBM_ST_HEARD, 202, 2);
	m_teardown(&m);

	/* every submit refused before the paths: the fallback at the first command, every command after the paths */
	m_init(&m);
	m.submit_needs_paths = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.fallback && m.k.paths_first && m.k.post_before == 0 && m.out_at_paths == 0,
	      "every submit refused before the paths: %u before them", m.k.post_before);
	m_verify(&m, "every submit refused before the paths", RTBM_ST_QUIET, 0, 0);
	m_teardown(&m);

	/* a refusal after the paths (submit 63: the last command): the claim fails */
	m_init(&m);
	m.fail_at = 63;
	CHECK(m_claim(&m, 64, 0) == KMED_NOSPACE && !m.fallback && m.k.state == RTBM_ST_SETUP && m.k.rx_out == 62 &&
	      m.out_n == 62, "a refusal after the paths: state %u rx_out %u", m.k.state, m.k.rx_out);
	CHECK(!m.probe_on && kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN, "the failed set-up");
	m_teardown(&m);

	/* a refusal after the fallback, with the paths up: the claim fails */
	m_init(&m);
	m.start_refuses = 1;
	m.fail_at = 5;
	CHECK(m_claim(&m, 64, 0) == KMED_NOSPACE && m.fallback && m.k.rx_out == 4, "a refusal after the fallback");
	CHECK(kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN, "the failed set-up");
	m_teardown(&m);

	/* a sleep notice while the paths come up: the second waiting frame's completion runs after it (aborted: held
	 * unlogged, not posted again); the claim fails at the start of OP_START_RINGS */
	m_init(&m);
	m.at[0] = 5;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.abort_from = 2;
	CHECK(m_claim(&m, 64, 0) == KMED_OFFLINE && !m.probe_on, "a sleep while the paths come up");
	CHECK(m.logged == 1 && !m.drops && m.held_back == 1 && m.k.held_n == 2 && m.k.rx_out == m.out_n &&
	      m.out_n == 60 && !m.k.log_from_start, "logged %llu, dropped %llu, held %u, rx_out %u, out %u",
	      (unsigned long long)m.logged, (unsigned long long)m.drops, m.k.held_n, m.k.rx_out, m.out_n);
	kmed_setup_failed(&m.k);
	m_teardown(&m);

	/* the fallback's calls one by one: a refusal handed back only for the command just handed out and only before
	 * the paths; nothing more before the paths once it is decided; the start's fallback only before any path */
	{
		struct kmed_lane k;
		uint32_t s = 99;

		kmed_init(&k);
		rq = claim_rq(16, 9, 9, 0);
		CHECK(kmed_rx_refused(&k, 0) == KMED_BAD && kmed_paths_first(&k) == KMED_BAD && kmed_paths_on(&k) == KMED_BAD,
		      "the fallback's calls with no lane");
		CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "claim");
		CHECK(kmed_rx_refused(&k, 0) == KMED_BAD, "a refusal before the posting");
		CHECK(kmed_rx_posting(&k, 15) == KMED_OK, "posting");
		CHECK(kmed_rx_next(&k, &s) == 1 && s == 0 && kmed_rx_next(&k, &s) == 1 && s == 1, "two handed out");
		kmed_rx_posted(&k, 2);
		CHECK(kmed_rx_next(&k, &s) == 1 && s == 2, "the third handed out");
		kmed_rx_posted(&k, 1);
		kmed_rx_unposted(&k);
		CHECK(kmed_rx_refused(&k, 1) == KMED_BAD && k.log_from_start, "a refusal of a command not the last handed out");
		CHECK(kmed_rx_refused(&k, 2) == KMED_OK && k.paths_first && !k.log_from_start && k.post_before == 2 &&
		      k.post_fresh == 2 && k.rx_out == 2, "the refusal: before %u, fresh %u, rx_out %u", k.post_before, k.post_fresh,
		      k.rx_out);
		CHECK(kmed_rx_next(&k, &s) == 0 && kmed_rx_refused(&k, 1) == KMED_BAD, "nothing more before the paths");
		CHECK(kmed_rings_started(&k) == KMED_BAD, "the end of SETUP before the paths");
		CHECK(kmed_paths_on(&k) == KMED_OK, "the paths");
		for (uint32_t want = 2; want < 15; want++) {
			CHECK(kmed_rx_next(&k, &s) == 1 && s == want, "command %u after the paths: %u", want, s);
			kmed_rx_posted(&k, 1);
		}
		CHECK(kmed_rx_next(&k, &s) == 0 && kmed_rx_refused(&k, 14) == KMED_BAD && kmed_paths_first(&k) == KMED_BAD,
		      "no fallback after the paths");
		CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_QUIET && k.rx_out == 15 && k.post_before == 2,
		      "the end of SETUP: state %u rx_out %u", k.state, k.rx_out);
		memset(&inf, 0, sizeof(inf));
		kmed_info(&k, &inf);
		CHECK(inf.flags & RTBM_INFO_PATHS_FIRST, "INFO's flag");
		CHECK(kmed_paths_first(&k) == KMED_BAD && kmed_paths_on(&k) == KMED_BAD, "the fallback's calls once QUIET");
		CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "released");
		teardown(&k);
	}

	/* the flag is the lane's: kept by an adoption, gone at its teardown; a fresh claim with no fallback has none */
	m_init(&m);
	m.start_refuses = 1;
	CHECK(m_claim(&m, 64, RTBM_CLAIM_KEEP) == KMED_OK && kmed_release(&m.k, 0, &next) == KMED_ACT_PARK, "kept");
	rq = claim_rq(64, 9, 9, 0);
	memset(&inf, 0, sizeof(inf));
	CHECK(kmed_claim(&m.k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED, "adopted");
	kmed_info(&m.k, &inf);
	CHECK(inf.flags & RTBM_INFO_PATHS_FIRST, "an adopted lane's flag");
	CHECK(release_grace(&m.k, 0) == KMED_ACT_TEARDOWN, "released");
	m_teardown(&m);
	m.start_refuses = 0;
	memset(&inf, 0, sizeof(inf));
	CHECK(m_claim(&m, 64, 0) == KMED_OK && !m.fallback, "a fresh claim after it");
	kmed_info(&m.k, &inf);
	CHECK(!(inf.flags & RTBM_INFO_PATHS_FIRST), "a fresh lane's flag");
	m_teardown(&m);
}

/* The probe costs nothing in the steady state. After a claim made while the peer sends (completions inside
 * our submits during the burst, nested at the tail), a long stream whose completions also run inside the family's
 * submits leaves every probe word but rx_cb_all where the burst left it: no marked submit, nothing looked at, no store
 * to the page; rx_cb_all counts every completion, in the service object only, and reaches the page at the next
 * claim. */
static void t_probe_quiet(void)
{
	static struct model m;
	uint64_t marks, stores, in_submit, posting, all;
	uint32_t depth_max;
	int same;

	m_init(&m);
	m.every = 1;
	m.every_to = 300;
	m.every_mode = M_INSIDE;
	CHECK(m_claim(&m, 256, 0) == KMED_OK, "claim");
	CHECK(m.pr_in_submit > 0 && m.pr_depth_max > 1 && m.pr_posting == m.k.post_frames && m.page_stores == 2 &&
	      m.page.all == m.pr_all && m.page.in_submit == m.pr_in_submit && m.page.posting == m.pr_posting &&
	      m.page.depth_max == m.pr_depth_max && m.marks > 0,
	      "the burst: %llu inside a submit (deepest %u), %llu during the posting, %llu page stores, %llu marked submits",
	      (unsigned long long)m.pr_in_submit, m.pr_depth_max, (unsigned long long)m.pr_posting,
	      (unsigned long long)m.page_stores, (unsigned long long)m.marks);
	marks = m.marks;
	stores = m.page_stores;
	in_submit = m.pr_in_submit;
	posting = m.pr_posting;
	depth_max = m.pr_depth_max;
	all = m.pr_all;
	/* the steady state: a frame at every other submit, so that half the reposts let one in and its completion runs
	 * inside that submit (completions the probe must not look at outside a burst) */
	m.every = 2;
	m.every_to = m.submits + 20000;
	m_stream(&m, 4000, M_INSIDE);
	same = m.page.all == all && m.page.in_submit == in_submit && m.page.posting == posting &&
	       m.page.depth_max == depth_max;
	CHECK(m.marks == marks && m.page_stores == stores && same && m.pr_in_submit == in_submit &&
	      m.pr_posting == posting && m.pr_depth_max == depth_max && !m.mark_depth,
	      "the steady state: %llu marked submits, %llu page stores, page as the burst left it %d, %llu inside a submit",
	      (unsigned long long)(m.marks - marks), (unsigned long long)(m.page_stores - stores), same,
	      (unsigned long long)m.pr_in_submit);
	CHECK(m.pr_all - all > 4000 && m.pr_all == m.logged && m.steady_inside > 1000,
	      "rx_cb_all: %llu completions since the claim, %llu logged, %llu of them inside a submit",
	      (unsigned long long)(m.pr_all - all), (unsigned long long)m.logged, (unsigned long long)m.steady_inside);
	m_verify(&m, "after the steady state", RTBM_ST_HEARD, m.frames, m.k.post_frames);
	m_teardown(&m);
	/* the next claim's fresh page carries rx_cb_all */
	m.every = 0;
	CHECK(m_claim(&m, 256, 0) == KMED_OK && m.page.all == m.pr_all && m.page.in_submit == in_submit,
	      "the next claim's page: rx_cb_all %llu of %llu", (unsigned long long)m.page.all, (unsigned long long)m.pr_all);
	m_teardown(&m);
}

/* The independent read's finding 1: commands the family gives back during the claim's posting. Before the paths no
 * completion is legitimate (no frame can land): whatever its status, the command is held unlogged, heard nothing,
 * and the claim takes the fallback's flag; aborted ones during the posting from the paths on are held too. Either way
 * they go back after SETUP and the claim ends with every command in rotation (log_from_start cleared). Aborted after
 * SETUP (inside the held commands' return) they are dropped, as at any time after the claim: the claim's end counts
 * them (rx_short, INFO's RTBM_INFO_RX_SHORT). A refused code that does not say "not ready" fails the claim with no
 * fallback; a refused activation after any fallback fails it too, and the teardown drains whatever is out. */
static void t_order_giveback(void)
{
	static struct model m;
	struct rtbm_info inf;
	uint32_t i;

	/* inside submit 100 of the early posting the family gives back the 100 commands it holds, aborted */
	m_init(&m);
	m.give_back_at = 100;
	m.give_back_how = KMED_RXC_ABORTED;
	CHECK(m_claim(&m, 256, 0) == KMED_OK && m.fallback && m.k.paths_first && m.held_back == 100 &&
	      m.k.post_back == 100 && m.k.post_before == 254 && m.out_at_paths == 154 && m.gaps == 100,
	      "aborted before the paths: fallback %d, %llu held unlogged, %u out at the paths", m.fallback,
	      (unsigned long long)m.held_back, m.out_at_paths);
	m_verify(&m, "100 commands given back aborted before the paths", RTBM_ST_QUIET, 0, 0);
	CHECK(m.k.post_tail == 100 && m.posts == 355 && !m.k.log_from_start, "%u held commands back after SETUP, %llu posts",
	      m.k.post_tail, (unsigned long long)m.posts);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK((inf.flags & RTBM_INFO_PATHS_FIRST) && !(inf.flags & RTBM_INFO_RX_SHORT), "INFO's flags %u", inf.flags);
	m_stream(&m, 600, M_INSIDE);
	m_verify(&m, "a stream after it", RTBM_ST_HEARD, 600, 0);
	m_teardown(&m);

	/* a command completed with a success status before the paths (no frame can have landed): not a frame, nothing
	 * heard; two of the peer's frames wait at the peer and land when the paths come up */
	m_init(&m);
	m.give_back_at = 10;
	m.give_back_how = KMED_RXC_CLEAN;
	m.at[0] = 3;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.fallback && m.held_back == 10 && m.k.post_frames == 2,
	      "a success before the paths: fallback %d, %llu held unlogged, %u frames", m.fallback,
	      (unsigned long long)m.held_back, m.k.post_frames);
	m_verify(&m, "10 commands completed with no frame before the paths", RTBM_ST_HEARD, 2, 2);
	m_teardown(&m);
	m_init(&m);
	m.give_back_at = 10;
	m.give_back_how = KMED_RXC_CLEAN;
	CHECK(m_claim(&m, 64, 0) == KMED_OK && m.k.state == RTBM_ST_QUIET && !m.k.heard && !m.logged,
	      "a success before the paths alone: state %u, heard %u, logged %llu", m.k.state, m.k.heard,
	      (unsigned long long)m.logged);
	m_verify(&m, "a success before the paths alone", RTBM_ST_QUIET, 0, 0);
	m_teardown(&m);

	/* when the paths come up the family gives back the 254 commands it holds, aborted; two frames wait at the peer:
	 * they land in the last command (its post is the first after the give-back) and the held ones' return */
	m_init(&m);
	m.give_back_paths = 1;
	m.give_back_how = KMED_RXC_ABORTED;
	m.at[0] = 3;
	m.n[0] = 2;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	CHECK(m_claim(&m, 256, 0) == KMED_OK && !m.fallback && !m.k.paths_first && m.held_back == 254 && m.gaps == 254,
	      "aborted when the paths come up: fallback %d, %llu held unlogged", m.fallback, (unsigned long long)m.held_back);
	m_verify(&m, "254 commands given back aborted when the paths come up", RTBM_ST_HEARD, 2, m.k.post_frames);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(!(inf.flags & (RTBM_INFO_PATHS_FIRST | RTBM_INFO_RX_SHORT)) && !m.k.log_from_start, "INFO's flags %u",
	      inf.flags);
	m_stream(&m, 300, M_QUEUED);
	m_deliver(&m);
	m_verify(&m, "a stream after it", RTBM_ST_HEARD, 302, m.k.post_frames);
	m_teardown(&m);

	/* aborted after SETUP: inside the first held command's return (submit 256) the family gives back the 253 it holds;
	 * they are dropped, the two other held ones go back: the claim ends with 253 out of rotation */
	m_init(&m);
	m.at[0] = 5;
	m.n[0] = 3;
	m.mode[0] = M_INSIDE;
	m.points = 1;
	m.give_back_at = 256;
	m.give_back_how = KMED_RXC_ABORTED;
	CHECK(m_claim(&m, 256, 0) == KMED_OK && m.k.state == RTBM_ST_HEARD && m.drops == 253 && !m.held_back,
	      "aborted after SETUP: state %u, %llu dropped, %llu held", m.k.state, (unsigned long long)m.drops,
	      (unsigned long long)m.held_back);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(m.k.rx_short == 253 && m.k.rx_out == 2 && m.out_n == 2 && !m.k.held_n && (inf.flags & RTBM_INFO_RX_SHORT) &&
	      !(inf.flags & RTBM_INFO_PATHS_FIRST), "the claim's end: %u out of rotation, rx_out %u, flags %u",
	      m.k.rx_short, m.k.rx_out, inf.flags);
	CHECK(release_grace(&m.k, 0) == KMED_ACT_TEARDOWN, "released");
	m_teardown(&m);
	memset(&inf, 0, sizeof(inf));
	kmed_info(&m.k, &inf);
	CHECK(!m.k.rx_short && !(inf.flags & RTBM_INFO_RX_SHORT), "the flag goes with the lane");

	/* refusals whose code does not say "not ready": a queue's start, a submit before the paths; no fallback */
	m_init(&m);
	m.start_refuses = 1;
	m.refuse_unexpected = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_NOSPACE && !m.fallback && !m.k.paths_first && !m.k.rx_out && !m.probe_on,
	      "a start refused with another code");
	CHECK(kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN, "the failed set-up");
	m_teardown(&m);
	m_init(&m);
	m.fail_at = 10;
	m.refuse_unexpected = 1;
	CHECK(m_claim(&m, 64, 0) == KMED_NOSPACE && !m.fallback && !m.k.paths_first && m.k.rx_out == 9 && m.out_n == 9,
	      "a submit refused with another code: rx_out %u", m.k.rx_out);
	CHECK(kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN, "the failed set-up");
	m_teardown(&m);

	/* a refused activation after each fallback, and in the claim's order: the claim fails (OP_ACT_FAIL: the probe
	 * off), the teardown gets back every command out (aborted), drops them, frees the held ones: STOPPED, never
	 * LEAKED */
	for (i = 0; i < 4; i++) {
		static const char *const how[] = { "a refused start", "a refused submit", "commands given back",
						   "the claim's order" };

		m_init(&m);
		m.paths_fail = 1;
		m.start_refuses = i == 0;
		m.fail_at = i == 1 ? 10 : 0;
		if (i == 2) {
			m.give_back_at = 100;
			m.give_back_how = KMED_RXC_ABORTED;
		}
		CHECK(m_claim(&m, 256, 0) == KMED_GONE && !m.probe_on && m.fallback == (i < 3) &&
		      m.k.rx_out == (i == 0 ? 0u : i == 1 ? 9u : i == 2 ? 154u : 254u) && m.k.held_n == (i == 2 ? 100u : 0u),
		      "%s, then a refused activation: fallback %d, rx_out %u, held %u", how[i], m.fallback, m.k.rx_out,
		      m.k.held_n);
		CHECK(kmed_setup_failed(&m.k) == KMED_ACT_TEARDOWN && !m.k.owned, "%s: the failed set-up", how[i]);
		m_teardown(&m);
		CHECK(m.k.state == RTBM_ST_STOPPED && !m.k.paths_first && !m.k.post_paths && !m.k.rx_short,
		      "%s: after the teardown, state %u", how[i], m.k.state);
		/* and the service is claimed again, the family now well behaved */
		m.paths_fail = m.start_refuses = 0;
		m.fail_at = m.give_back_at = 0;
		CHECK(m_claim(&m, 256, 0) == KMED_OK && m.k.state == RTBM_ST_QUIET && !m.fallback, "%s: a claim after it",
		      how[i]);
		CHECK(m.k.rx_out == 255 && !m.k.rx_short, "%s: rx_out %u", how[i], m.k.rx_out);
		m_teardown(&m);
	}
}

/* kmed's rules for a completion during the claim's posting, one by one (finding 1): before the paths any status is
 * held unlogged and heard nothing; from kmed_paths_on an aborted one is held unlogged, a clean one logged and held;
 * after SETUP an aborted one is dropped; a teardown drops everything; kmed_rx_early_back and kmed_claim_end */
static void t_hold_calls(void)
{
	struct kmed_lane k;
	struct rtbm_claim rq = claim_rq(16, 9, 9, 0);
	enum kmed_claim_kind kind;
	uint32_t slot, i;

	kmed_init(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kmed_rx_posting(&k, 15) == KMED_OK, "claim, posting");
	CHECK(!kmed_rx_early_back(&k), "nothing given back before any post");
	for (i = 0; i < 14; i++) {
		CHECK(kmed_rx_next(&k, &slot) == 1 && slot == i, "command %u", i);
		kmed_rx_posted(&k, 1);
	}
	CHECK(kmed_rx_next(&k, &slot) == 0 && !kmed_rx_early_back(&k), "the last waits for the paths; nothing back");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_HOLD && !k.heard && !k.post_frames && k.post_back == 1 &&
	      k.held_n == 1 && !k.log_from_start && k.rx_out == 13 && !k.moved,
	      "a success before the paths: held unlogged, heard %u, log_from_start %u", k.heard, k.log_from_start);
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 1) == KMED_RX_HOLD && kmed_rx_done(&k, KMED_RXC_ABORTED, 2) == KMED_RX_HOLD &&
	      k.post_back == 3 && k.held_n == 3, "an error and an abort before the paths: held");
	CHECK(kmed_rx_early_back(&k), "commands given back before the paths");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 15) == KMED_RX_DROP, "a completion of no command");
	k.rx_out++;
	CHECK(kmed_paths_first(&k) == KMED_OK && kmed_paths_on(&k) == KMED_OK && !kmed_rx_early_back(&k),
	      "the fallback's flag, the paths");
	CHECK(kmed_rx_done(&k, KMED_RXC_ABORTED, 3) == KMED_RX_HOLD && k.post_back == 4,
	      "an abort during the posting from the paths on: held unlogged");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 4) == KMED_RX_LOG_HOLD && k.heard && k.post_frames == 1,
	      "a frame from the paths on: logged and held");
	CHECK(kmed_rx_next(&k, &slot) == 1 && slot == 14, "the last command after the paths");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_HEARD && k.held_n == 5 && k.rx_out == 10,
	      "the end of SETUP: state %u, %u held, rx_out %u", k.state, k.held_n, k.rx_out);
	CHECK(kmed_claim_end(&k) == 0 && !k.rx_short, "held commands count as in rotation");
	for (i = 0; i < 5; i++) {
		CHECK(kmed_rx_tail(&k, &slot) == 1 && slot == i, "held command %u back: %u", i, slot);
		kmed_rx_posted(&k, 1);
	}
	CHECK(kmed_rx_done(&k, KMED_RXC_ABORTED, 7) == KMED_RX_DROP, "an abort after SETUP: dropped");
	CHECK(kmed_claim_end(&k) == 1 && k.rx_short == 1, "the claim's end: %u out of rotation", k.rx_short);
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "released");
	CHECK(kmed_teardown_take(&k), "the teardown taken");
	while (k.rx_out)
		CHECK(kmed_rx_done(&k, KMED_RXC_ABORTED, 0) == KMED_RX_DROP, "the teardown's aborted completions are dropped");
	kmed_teardown_done(&k, 1);
	CHECK(k.state == RTBM_ST_STOPPED && !k.rx_short && !k.post_back && !k.held_n, "after the teardown");
}

/* the posting's calls, one by one: the order of what is handed out, the end of SETUP refused while a command
 * is held, calls out of place, the eager claim, adoption */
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
	/* the paths up from the start of the posting (the fallback's order: the paths-first posting); the claim's order
	 * before the paths is in t_order_fallback's calls and t_hold_calls */
	CHECK(kmed_paths_on(&k) == KMED_OK && kmed_paths_first(&k) == KMED_BAD && kmed_rx_refused(&k, 0) == KMED_BAD,
	      "the paths on: no fallback any more");
	for (i = 0; i < 15; i++) {
		CHECK(kmed_rx_next(&k, &slot) == 1 && slot == i, "new command %u handed out as %u", i, slot);
		kmed_rx_posted(&k, 1);
		if (i == 4) {
			/* command 0's frame: logged, held; the next one handed out is still a new command */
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
	 * inside its submit again: counted before, so rx_out never loses one (counted after, it would be 2 here) */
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

	/* the eager claim: heard during the posting, sends at once anyway */
	m_init(&m);
	m.at[0] = 5;
	m.n[0] = 1;
	m.points = 1;
	CHECK(m_claim(&m, 64, RTBM_CLAIM_EAGER) == KMED_OK, "the eager claim");
	m_verify(&m, "the eager claim, a frame inside the posting", RTBM_ST_HEARD, 1, 1);
	CHECK(kmed_release(&m.k, 0, &next) == KMED_ACT_TEARDOWN, "torn down at release");
	m_teardown(&m);

	/* the log counts from the ring's start on a fresh lane only: not once parked, not when adopted */
	m_init(&m);
	m.at[0] = 2;
	m.n[0] = 1;
	m.points = 1;
	CHECK(m_claim(&m, 64, RTBM_CLAIM_KEEP) == KMED_OK && m.k.log_from_start, "a fresh lane that keeps");
	CHECK(kmed_release(&m.k, 0, &next) == KMED_ACT_PARK && !m.k.log_from_start, "parked");
	m_stream(&m, 70, M_INSIDE);
	CHECK(m.sunk == 70 && m.logged == 1 && m.k.rx_out == 63, "sunk %llu logged %llu rx_out %u", (unsigned long long)m.sunk,
	      (unsigned long long)m.logged, m.k.rx_out);
	rq = claim_rq(64, 9, 9, RTBM_CLAIM_KEEP);
	CHECK(kmed_claim(&m.k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && !m.k.log_from_start, "adopted");
	kmed_status(&m.k, &st);
	CHECK(st.log_from_start == 0, "an adopted lane's status page says log_from_start %u", st.log_from_start);
	CHECK(kmed_set_keep(&m.k, 0) == KMED_OK && release_grace(&m.k, 0) == KMED_ACT_TEARDOWN, "released");
	m_teardown(&m);
}

/* Every change of state moves `gen`, and nothing else does: the shell publishes the registry's state when gen
 * differs from what it published (QUIET to HEARD in a completion included). */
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
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED && k.gen == g + 1, "parked");
	g = k.gen;
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 3) == KMED_RX_SINK && k.gen == g, "a frame sunk");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_AGAIN && k.gen == g, "a tick with frames out");
	rq = claim_rq(16, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_AGAIN && k.gen == g, "a claim over the frames out changes nothing");
	kmed_tx_done(&k);
	kmed_tx_done(&k);
	kmed_tx_done(&k);
	CHECK(kmed_tick(&k, 0, &next) == KMED_ACT_NONE && k.gen == g, "a tick on the drained kept lane");
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && k.gen == g + 1, "adopted: QUIET");
	g = k.gen;
	CHECK(kmed_link_lost(&k, RTBM_END_HOST) == KMED_ACT_TEARDOWN && k.state == RTBM_ST_LOST && k.gen == g + 1, "LOST");
	g = k.gen;
	teardown(&k);
	CHECK(k.state == RTBM_ST_LOST && k.gen == g, "a teardown ending in LOST changes nothing");
	kmed_wake(&k);
	CHECK(k.state == RTBM_ST_STOPPED && k.gen == g + 1, "the wake: STOPPED");

	/* the steady state: a completion that is not clean ends log_from_start, a clean one does not */
	kmed_init(&k);
	CHECK(open_kmed(&k, 16, 9, 9, 0, &kind) == KMED_OK && k.log_from_start, "a fresh lane");
	CHECK(kmed_rx_done(&k, KMED_RXC_CLEAN, 0) == KMED_RX_LOG && k.log_from_start, "a clean frame");
	kmed_rx_posted(&k, 1);
	CHECK(kmed_rx_done(&k, KMED_RXC_BAD, 1) == KMED_RX_LOG && !k.log_from_start, "a damaged frame");
	kmed_rx_posted(&k, 1);
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "released");
	teardown(&k);
}

/* The start's check (the user's decision): attach on every system by default and say when it is untested; the
 * refuse property refuses there; a tried system attaches whatever the property and is never flagged. */
static void t_system(void)
{
	static const uint32_t untried[][3] = { { 25, 5, 0 }, { 25, 3, 1 }, { 26, 0, 0 }, { 24, 6, 0 }, { 25, 2, 0 } };
	const struct rtbm_tried *t;
	uint32_t i, refuse, v, a, b;

	CHECK(rtbm_tried_n == 2, "%u systems in the table", rtbm_tried_n);
	t = &rtbm_tried_on[rtbm_tried_n - 1];
	CHECK(t->major == 25 && t->minor == 4 && t->revision == 0 && !strcmp(t->system, "macOS 26.4") &&
	      !strcmp(t->build, "25E246") && t->machine && t->what, "the table's latest: Darwin %u.%u.%u, %s %s", t->major,
	      t->minor, t->revision, t->system, t->build);
	CHECK(rtbm_tried_on[0].major == 25 && rtbm_tried_on[0].minor == 3 && !strcmp(rtbm_tried_on[0].build, "25D125"),
	      "the table's first: macOS 26.3 (25D125)");
	for (i = 1; i < rtbm_tried_n; i++)
		CHECK(rtbm_tried_on[i - 1].major < rtbm_tried_on[i].major ||
		      (rtbm_tried_on[i - 1].major == rtbm_tried_on[i].major && rtbm_tried_on[i - 1].minor < rtbm_tried_on[i].minor),
		      "the table is in release order, the latest last (entry %u)", i);
	/* a tried system: attach, no flag, whatever the property */
	for (i = 0; i < rtbm_tried_n; i++)
		for (refuse = 0; refuse < 2; refuse++) {
			v = rtbm_system_check(rtbm_tried_on[i].major, rtbm_tried_on[i].minor, rtbm_tried_on[i].revision,
					      (int)refuse);
			CHECK(v == RTBM_SYS_ATTACH, "%s, refuse %u: 0x%x", rtbm_tried_on[i].system, refuse, v);
		}
	/* an untested system: attach and flag by default; refuse: no attach */
	for (i = 0; i < sizeof(untried) / sizeof(untried[0]); i++) {
		const uint32_t *d = untried[i];

		CHECK(rtbm_system_check(d[0], d[1], d[2], 0) == (RTBM_SYS_ATTACH | RTBM_SYS_UNTESTED),
		      "Darwin %u.%u.%u by default", d[0], d[1], d[2]);
		CHECK(rtbm_system_check(d[0], d[1], d[2], 1) == RTBM_SYS_UNTESTED,
		      "Darwin %u.%u.%u with the refuse property", d[0], d[1], d[2]);
	}
	/* the macOS version named in the log */
	CHECK(rtbm_macos_of(25, 4, &a, &b) == 1 && a == 26 && b == 4, "Darwin 25.4: macOS %u.%u", a, b);
	CHECK(rtbm_macos_of(26, 1, &a, &b) == 1 && a == 27 && b == 1, "Darwin 26.1: macOS %u.%u", a, b);
	CHECK(rtbm_macos_of(24, 6, &a, &b) == 0 && !a && !b, "Darwin 24.6: not named");
	/* the INFO flag: its own bit, after the others */
	a = RTBM_INFO_KVIEW | RTBM_INFO_LINK_ALIVE | RTBM_INFO_OWNER_SELF | RTBM_INFO_OWNER_OTHER | RTBM_INFO_STOPPING |
	    RTBM_INFO_REGS_REVOKED | RTBM_INFO_PATHS_FIRST | RTBM_INFO_RX_SHORT;
	CHECK(RTBM_INFO_UNTESTED_SYSTEM == 256u && !(RTBM_INFO_UNTESTED_SYSTEM & a), "RTBM_INFO_UNTESTED_SYSTEM %u",
	      RTBM_INFO_UNTESTED_SYSTEM);
	CHECK(strcmp(RTBM_PROP_REFUSE_UNTESTED, RTBM_PROP_UNTESTED), "two property names");
}

/* the interface's checks */
static void t_checks(void)
{
	struct rtbm_claim rq = claim_rq(0, 0, 0, 0);
	uint32_t bit, ro, unc;

	CHECK(rtbm_trust_ceiling(0, 2) == 0 && rtbm_trust_ceiling(1, 2) == 2 && rtbm_trust_ceiling(1, 3) == 0 &&
	      rtbm_trust_ceiling(1, 1) == 1, "trust ceiling");
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_OK, "kernel-mediated at ceiling 0");
	rq.ring_size = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_BAD, "ring of 8");
	rq.ring_size = 4095;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_OK, "ring of 4095");
	rq.hop_out = 16;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_BAD, "hop above the maximum");
	rq.hop_out = 0;
	rq.reserved[2] = 1;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_BAD, "reserved");
	rq.reserved[2] = 0;
	rq.flags = 16;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_BAD, "unknown flag");
	rq.flags = RTBM_CLAIM_KEEP | RTBM_CLAIM_REMAKE;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_OK, "keep and remake together");
	rq.flags = RTBM_CLAIM_KEEP | RTBM_CLAIM_EAGER;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_BAD, "keep with the eager claim");
	rq.flags = 0;
	rq = claim_rq(0, 9, 9, 0);
	rq.mode = RTBM_MODE_RING;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_PRIV, "ring mode at ceiling 0");
	CHECK(rtbm_claim_check(&rq, 1, 15, 1) == KMED_OK, "ring mode at ceiling 1");
	rq.ring_size = 1024;
	CHECK(rtbm_claim_check(&rq, 2, 15, 1) == KMED_BAD, "ring mode above 512");
	rq.ring_size = 0;
	rq.flags = RTBM_CLAIM_EAGER;
	CHECK(rtbm_claim_check(&rq, 1, 15, 1) == KMED_PRIV && rtbm_claim_check(&rq, 2, 15, 1) == KMED_OK,
	      "ring mode, the eager claim, needs ceiling 2");
	rq.flags = 0;
	rq.tx_qflags = 4;
	CHECK(rtbm_claim_check(&rq, 2, 15, 1) == KMED_BAD, "ring mode with another queue flag");
	rq.tx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 2, 15, 1) == KMED_OK, "ring mode with queue flag 8");
	rq.rx_irq_mode = 2;
	CHECK(rtbm_claim_check(&rq, 2, 15, 1) == KMED_BAD, "ring mode with a command mode");
	rq.mode = 3;
	CHECK(rtbm_claim_check(&rq, 2, 15, 1) == KMED_BAD, "unknown mode");
	/* kernel-mediated: settings other than an ordinary lane's need the ceiling 2 */
	rq = claim_rq(0, 0, 0, 0);
	rq.tx_qflags = 4;
	rq.rx_qflags = 0;
	rq.tx_irq_mode = rq.tx_idx_mode = 2;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_OK, "kernel-mediated, the ordinary settings written out, ceiling 0");
	rq.tx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_PRIV && rtbm_claim_check(&rq, 1, 15, 1) == KMED_PRIV &&
	      rtbm_claim_check(&rq, 2, 15, 1) == KMED_OK, "kernel-mediated with queue flag 8 needs ceiling 2");
	rq.tx_qflags = RTBM_UNSET32;
	rq.rx_qflags = 8;
	CHECK(rtbm_claim_check(&rq, 1, 15, 1) == KMED_PRIV, "kernel-mediated, receive queue flag 8, ceiling 1");
	rq.rx_qflags = RTBM_UNSET32;
	rq.tx_irq_mode = 4;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_PRIV && rtbm_claim_check(&rq, 2, 15, 1) == KMED_OK,
	      "kernel-mediated, another transmit interrupt mode needs ceiling 2");
	rq.tx_irq_mode = RTBM_UNSET32;
	rq.rx_idx_mode = 8;
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_PRIV, "kernel-mediated, a receive mode set, ceiling 0");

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
	      "a key of another layout (\"RING\" and a number) is no key of interface 4");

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

/* ---- a previous owner's data (H4) and who may keep a lane (L15) -----------------------------------------------
 *
 * The shell's buffers, its busy marks and its status page, and its few lines around each kmed call, copied as
 * rdmany_tb.cpp makes them (OP_K_RELEASE, txDone, echoDone, rxDone's sink, kmedClaimL's adoption); the family's
 * commands are played by the test: a frame the controller writes into a receive slot, a send's or an echo's
 * completion. After an adoption the scan reads every byte the new owner may map in this mode (MAP: TX, RX, STATUS
 * with its receive log; kernel-mediated mode maps no descriptor ring the shell writes) and looks for the previous
 * owner's bytes. The scenarios are written so that they build against the sources before the fix too
 * (tests/base/kmed_base_laneclear.h, `make laneclear-base`), where they fail. */
static uint8_t lc_tx[RTBM_TX_BYTES], lc_rx[RTBM_RX_BYTES], lc_tx_busy[RTBM_TX_SLOTS], lc_echo_busy[RTBM_RX_SLOTS];
static uint64_t lc_page_words[RTBM_STATUS_BYTES / 8];
#define LC_PAGE ((struct rtbm_status *)lc_page_words)
#define LC_LOG ((uint32_t *)((uint8_t *)lc_page_words + RTBM_RX_LOG_OFFSET))

static struct kmed_bufs lc_bufs(void)
{
	struct kmed_bufs b;

	memset(&b, 0, sizeof(b));
	b.tx = lc_tx;
	b.rx = lc_rx;
	b.tx_busy = lc_tx_busy;
	b.echo_busy = lc_echo_busy;
	b.page = LC_PAGE;
	return b;
}

/* a fresh lane as the shell sets it up: zeroed buffers (setupL), a fresh page (statusFresh) */
static void lc_fresh(struct kmed_lane *k, uint32_t flags)
{
	enum kmed_claim_kind kind;

	memset(lc_tx, 0, sizeof(lc_tx));
	memset(lc_rx, 0, sizeof(lc_rx));
	memset(lc_tx_busy, 0, sizeof(lc_tx_busy));
	memset(lc_echo_busy, 0, sizeof(lc_echo_busy));
	memset(lc_page_words, 0, sizeof(lc_page_words));
	kmed_init(k);
	CHECK(open_kmed(k, 0, 9, 9, flags, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "a fresh lane");
}

/* SEND of one frame from transmit slot `slot`, its bytes `pat` (the owner writes them through its map) */
static enum kmed_res lc_send(struct kmed_lane *k, uint32_t slot, uint8_t pat)
{
	enum kmed_res r;

	memset(lc_tx + (uint64_t)slot * RTBM_FRAME, pat, RTBM_FRAME);
	r = kmed_send(k, 1);
	if (r == KMED_OK && lc_tx_busy[slot])
		r = KMED_AGAIN;
	if (r == KMED_OK) {
		lc_tx_busy[slot] = 1;
		kmed_tx_submitted(k, 1);
	}
	return r;
}

/* txDone */
static void lc_tx_done(struct kmed_lane *k, uint32_t slot)
{
	struct kmed_bufs b = lc_bufs();

	lc_tx_busy[slot] = 0;
	kmed_done_clear(k, &b, 1, slot);        /* the shell looks at clear_n first: a fast path only */
	kmed_tx_done(k);
}

/* an echo sent from receive slot `slot` (rxDone, echo on), and its completion (echoDone) */
static void lc_echo(struct kmed_lane *k, uint32_t slot)
{
	lc_echo_busy[slot] = 1;
	kmed_tx_submitted(k, 1);
}

static void lc_echo_done(struct kmed_lane *k, uint32_t slot)
{
	struct kmed_bufs b = lc_bufs();

	lc_echo_busy[slot] = 0;
	kmed_done_clear(k, &b, 0, slot);
	kmed_tx_done(k);
}

/* a frame of the peer, `len` bytes of `pat`, lands in receive slot `slot` and completes (rxDone) */
static enum kmed_rx lc_rx_frame(struct kmed_lane *k, uint32_t slot, uint8_t pat, uint32_t len)
{
	struct kmed_bufs b = lc_bufs();
	enum kmed_rx act;

	memset(lc_rx + (uint64_t)slot * RTBM_FRAME, pat, len);
	act = kmed_rx_done(k, KMED_RXC_CLEAN, slot);
	if (act == KMED_RX_LOG) {
		uint64_t n = LC_PAGE->rx_frames;

		LC_LOG[n & (RTBM_RX_LOG - 1)] = RTBM_LOG_ENTRY(slot, len, 3, 1, 0);
		LC_PAGE->last_rx_slot = slot;
		LC_PAGE->last_rx_len = len;
		LC_PAGE->rx_last_ns = 1234567;
		LC_PAGE->rx_bytes += len;
		LC_PAGE->rx_frames = n + 1;
	}
	if (act == KMED_RX_SINK)
		kmed_sink_clear(&b, slot);
	if (act == KMED_RX_LOG || act == KMED_RX_SINK)
		kmed_rx_posted(k, 1);
	return act;
}

/* close: the maps go, then OP_K_RELEASE */
static enum kmed_act lc_release(struct kmed_lane *k)
{
	struct kmed_bufs b = lc_bufs();
	uint32_t next;
	enum kmed_act act = kmed_release(k, 0, &next);

	if (act == KMED_ACT_PARK || act == KMED_ACT_GRACE)
		kmed_park_clear(k, &b);
	return act;
}

/* CLAIM of the same geometry by another process: kmedClaimL */
static enum kmed_res lc_claim(struct kmed_lane *k, enum kmed_claim_kind *kind)
{
	struct rtbm_claim rq = claim_rq(0, 9, 9, 0);
	struct kmed_bufs b = lc_bufs();
	enum kmed_res r = kmed_claim(k, &rq, kind);

	if (r == KMED_OK && *kind == KMED_CLAIM_ADOPTED)
		kmed_adopt_clear(k, &b);
	return r;
}

/* the new owner's scan: the bytes of the buffers it may map that equal one of the previous owner's patterns */
static uint64_t lc_scan(const uint8_t *buf, uint64_t len, const uint8_t *pats, unsigned int npat)
{
	uint64_t i, n = 0;
	unsigned int p;

	for (i = 0; i < len; i++)
		for (p = 0; p < npat; p++)
			n += buf[i] == pats[p];
	return n;
}

static uint32_t lc_log_entries(void)
{
	uint32_t i, n = 0;

	for (i = 0; i < RTBM_RX_LOG; i++)
		n += LC_LOG[i] != 0;
	return n;
}

/* The must-fail scenarios: the owner A sends and receives a pattern and leaves; B adopts and scans every map */
static void t_laneclear(void)
{
	static const uint8_t pats[] = { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5 };
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint64_t frames;
	uint32_t s, next;

	/* 1. A kept lane, drained: A sent 40 frames (0xA1) and received 30 (0xA2), all done; its release parks */
	lc_fresh(&k, RTBM_CLAIM_KEEP);
	CHECK(lc_rx_frame(&k, 0, 0xA2, 64) == KMED_RX_LOG && k.state == RTBM_ST_HEARD, "A heard");
	for (s = 1; s < 30; s++)
		lc_rx_frame(&k, s, 0xA2, s == 7 ? 100 : RTBM_FRAME);
	for (s = 0; s < 40; s++) {
		CHECK(lc_send(&k, s, 0xA1) == KMED_OK, "A's send %u", s);
		lc_tx_done(&k, s);
	}
	frames = LC_PAGE->rx_frames;
	CHECK(lc_release(&k) == KMED_ACT_PARK && k.state == RTBM_ST_PARKED, "A's kept lane parked");
	CHECK(lc_claim(&k, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED, "B adopts A's kept lane");
	CHECK(lc_scan(lc_tx, sizeof(lc_tx), pats, 2) == 0, "B's transmit map holds A's bytes: %llu",
	      (unsigned long long)lc_scan(lc_tx, sizeof(lc_tx), pats, 2));
	CHECK(lc_scan(lc_rx, sizeof(lc_rx), pats, 2) == 0, "B's receive map holds A's bytes: %llu",
	      (unsigned long long)lc_scan(lc_rx, sizeof(lc_rx), pats, 2));
	CHECK(lc_log_entries() == 0, "B's status page shows %u of A's receive log entries", lc_log_entries());
	CHECK(!LC_PAGE->last_rx_slot && !LC_PAGE->last_rx_len && !LC_PAGE->rx_last_ns,
	      "B's status page shows A's last frame: slot %u len %u time %llu", LC_PAGE->last_rx_slot,
	      LC_PAGE->last_rx_len, (unsigned long long)LC_PAGE->rx_last_ns);
	/* what an adopter keeps: the counters and the log's position (the library starts from them) */
	CHECK(LC_PAGE->rx_frames == frames && LC_PAGE->rx_bytes, "the adopter's counters: frames %llu of %llu",
	      (unsigned long long)LC_PAGE->rx_frames, (unsigned long long)frames);
	/* B's own traffic is untouched from here on: a frame after the adoption is B's to read */
	CHECK(lc_rx_frame(&k, 5, 0xB2, 200) == KMED_RX_LOG && LC_PAGE->rx_frames == frames + 1 &&
	      lc_rx[5 * RTBM_FRAME] == 0xB2 && lc_rx[5 * RTBM_FRAME + 200] == 0, "B's first frame, its tail zero");
	CHECK(lc_release(&k) == KMED_ACT_GRACE && kmed_tick(&k, RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_TEARDOWN,
	      "B did not keep: the release's grace, then torn down");
	teardown(&k);

	/* 2. A leaves with frames out (the default policy parks it): two sends (0xA3) and an echo of a received
	 * frame (0xA4) still with the family. B's claim must wait; their slots are zeroed as they complete */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 3, 0xA4, RTBM_FRAME) == KMED_RX_LOG, "A heard");
	lc_echo(&k, 3);
	CHECK(lc_send(&k, 10, 0xA3) == KMED_OK && lc_send(&k, 11, 0xA3) == KMED_OK, "A's two sends");
	CHECK(lc_release(&k) == KMED_ACT_PARK && k.tx_out == 3, "A left over three frames: parked");
	CHECK(lc_claim(&k, &kind) == KMED_AGAIN && k.state == RTBM_ST_PARKED && !k.owned,
	      "B adopted the lane while A's frames were with the family");
	/* the frames under a command were not touched (the controller reads them), the rest was zeroed */
	CHECK(lc_tx[10 * RTBM_FRAME] == 0xA3 && lc_tx[11 * RTBM_FRAME + 4095] == 0xA3 && lc_rx[3 * RTBM_FRAME] == 0xA4,
	      "a frame still under a command was zeroed at the park");
	/* while parked, the peer's frames are sunk, and their slots zeroed before their commands go back */
	CHECK(lc_rx_frame(&k, 20, 0xA5, RTBM_FRAME) == KMED_RX_SINK && lc_rx[20 * RTBM_FRAME] == 0,
	      "a sunk frame's bytes were left in its slot");
	lc_tx_done(&k, 10);
	lc_echo_done(&k, 3);
	CHECK(lc_claim(&k, &kind) == KMED_AGAIN, "B adopted over A's last frame");
	lc_tx_done(&k, 11);
	CHECK(lc_claim(&k, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED && k.adoptions == 1,
	      "B adopts once A's frames have left");
	CHECK(lc_scan(lc_tx, sizeof(lc_tx), pats, 5) == 0 && lc_scan(lc_rx, sizeof(lc_rx), pats, 5) == 0,
	      "B's maps hold A's bytes, or bytes that came for nobody: transmit %llu, receive %llu",
	      (unsigned long long)lc_scan(lc_tx, sizeof(lc_tx), pats, 5),
	      (unsigned long long)lc_scan(lc_rx, sizeof(lc_rx), pats, 5));
	CHECK(lc_log_entries() == 0, "B's page shows %u of A's log entries", lc_log_entries());
	CHECK(lc_release(&k) == KMED_ACT_GRACE && kmed_tick(&k, RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_TEARDOWN,
	      "released: the grace, then torn down");
	teardown(&k);
}

#ifndef LANECLEAR_BASE	/* `make laneclear-base`: the claim before the fix has no grace */
/* The release's grace (RTBM_RELEASE_GRACE_MS): an owner that leaves with nothing pending and no keep leaves its lane
 * parked as a sink until the grace's end, so that what the peer still sends is taken (given back unread, its slot
 * zeroed first) instead of waiting at the peer for a receive command; then the janitor tears it down. A claim during
 * the grace is never refused and is never handed a frame that came before it. The other releases keep their rules:
 * in SETUP and under the eager claim torn down at once, with a frame of the owner's pending or with keep parked as
 * R2 says. The release happens at T on the janitor's clock. */
#define LC_T 100000ull
static enum kmed_act lc_release_at(struct kmed_lane *k, uint64_t at, uint32_t *next)
{
	struct kmed_bufs b = lc_bufs();
	enum kmed_act act = kmed_release(k, at, next);

	if (act == KMED_ACT_PARK || act == KMED_ACT_GRACE)
		kmed_park_clear(k, &b);
	return act;
}

static void t_release_grace(void)
{
	static const uint8_t pats[] = { 0xC1, 0xC2, 0xC3 };
	struct rtbm_claim rq;
	struct rtbm_status st;
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next, g;
	uint64_t sunk;

	/* 1. the owner dies in SETUP: torn down at once */
	kmed_init(&k);
	rq = claim_rq(0, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && k.state == RTBM_ST_SETUP, "a claim");
	CHECK(kmed_release(&k, LC_T, &next) == KMED_ACT_TEARDOWN && !k.grace && next == 0, "death in SETUP: at once");
	teardown(&k);

	/* 2. at rest: parked for the grace; the status says PARKED, nothing pending; a frame just before the bound is
	 * taken and its slot zeroed; at the bound torn down; a frame after it is taken by nobody */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 0, 0xC1, 64) == KMED_RX_LOG && k.state == RTBM_ST_HEARD, "heard");
	g = k.gen;
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_GRACE && next == RTBM_RELEASE_GRACE_MS, "death at rest: the grace");
	CHECK(k.state == RTBM_ST_PARKED && k.grace && !k.owned && !k.stopping && k.gen == g + 1 &&
	      k.reason == RTBM_END_RELEASE, "the grace: state %u grace %u stopping %u", k.state, k.grace, k.stopping);
	kmed_status(&k, &st);
	CHECK(st.state == RTBM_ST_PARKED && st.tx_pending == 0 && st.mode == RTBM_MODE_KMED && !st.heard &&
	      !st.log_from_start, "the status in the grace: state %u pending %u", st.state, st.tx_pending);
	CHECK(lc_scan(lc_rx, sizeof(lc_rx), pats, 1) == 0, "the owner's frame left in its slot at the park");
	/* a janitor's pass before the end (another lane's, or ring mode's): not the end */
	CHECK(kmed_tick(&k, LC_T + 10, &next) == KMED_ACT_AGAIN && next == RTBM_RELEASE_GRACE_MS - 10 && !k.stopping,
	      "a tick 10 ms into the grace: next %u", next);
	sunk = k.sunk;
	CHECK(kmed_tick(&k, LC_T + RTBM_RELEASE_GRACE_MS - 1, &next) == KMED_ACT_AGAIN && next == 1,
	      "a tick 1 ms before the end: next %u", next);
	CHECK(lc_rx_frame(&k, 5, 0xC2, RTBM_FRAME) == KMED_RX_SINK && k.sunk == sunk + 1 && k.rx_out &&
	      lc_scan(lc_rx, sizeof(lc_rx), pats, 3) == 0 && LC_PAGE->rx_frames == 1,
	      "a frame just before the end: taken, given back, its slot zeroed, not logged");
	kmed_status(&k, &st);
	CHECK(st.sunk == sunk + 1 && st.state == RTBM_ST_PARKED && st.tx_pending == 0, "the status counts the sunk frame");
	CHECK(kmed_tick(&k, LC_T + RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_TEARDOWN && k.stopping && next == 0,
	      "the janitor at the end of the grace: torn down");
	CHECK(lc_rx_frame(&k, 6, 0xC3, RTBM_FRAME) == KMED_RX_DROP && k.sunk == sunk + 1, "a frame after the end was taken");
	k.rx_out++;			/* the test's completion stands for a command that was out */
	teardown(&k);
	kmed_status(&k, &st);
	CHECK(k.state == RTBM_ST_STOPPED && st.state == RTBM_ST_STOPPED && !k.grace, "after the grace: state %u", k.state);

	/* 3. a frame of the owner's own pending: parked as R2 says (its 2 s bound), no grace */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 0, 0xC1, 64) == KMED_RX_LOG && lc_send(&k, 1, 0xC1) == KMED_OK, "heard, one frame out");
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_PARK && next == RTBM_JANITOR_FAST_MS && !k.grace && k.tx_out == 1,
	      "death with a frame pending: parked, not the grace");
	CHECK(kmed_tick(&k, LC_T + 50, &next) == KMED_ACT_AGAIN, "the park's first tick");
	CHECK(kmed_tick(&k, LC_T + 50 + RTBM_PARK_TEARDOWN_MS, &next) == KMED_ACT_TEARDOWN, "the park's bound");
	lc_tx_done(&k, 1);
	teardown(&k);

	/* 4. keep (an administrator's): parked as R2 says, and stays */
	lc_fresh(&k, RTBM_CLAIM_KEEP);
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_PARK && !k.grace, "death with keep: parked, not the grace");
	CHECK(kmed_tick(&k, LC_T + 10 * RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_NONE && k.state == RTBM_ST_PARKED,
	      "a kept lane went at the grace's bound");
	CHECK(kmed_admin_teardown(&k) == KMED_OK, "the administrator's teardown");
	teardown(&k);

	/* 5. the eager claim: torn down at once */
	lc_fresh(&k, RTBM_CLAIM_EAGER);
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_TEARDOWN && !k.grace, "the eager claim: at once");
	teardown(&k);

	/* 6. a claim of the same geometry during the grace: never refused, never adopted: the lane goes first and the
	 * claim makes a fresh lane (the shell's kmedClaimL: OP_K_CLAIM, the teardown, OP_K_CLAIM again), whose
	 * receive log counts from descriptor 0, so the new owner has early receive. The frame that came for the owner
	 * that left was sunk; it is in nothing the new owner may map, nor in its log */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 0, 0xC1, 64) == KMED_RX_LOG, "heard");
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_GRACE, "the grace");
	CHECK(lc_rx_frame(&k, 9, 0xC2, 300) == KMED_RX_SINK, "the peer's frame in flight: sunk");
	CHECK(lc_scan(lc_rx, sizeof(lc_rx), pats, 3) == 0, "the sunk frame left bytes in the receive buffer");
	rq = claim_rq(0, 9, 9, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST && k.stopping && !k.owned,
	      "a claim during the grace: kind %u (not a teardown first)", kind);
	CHECK(kmed_tick(&k, LC_T + RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_NONE, "the grace's tick over the teardown");
	CHECK(lc_rx_frame(&k, 10, 0xC3, RTBM_FRAME) == KMED_RX_DROP, "a frame during the teardown was taken");
	k.rx_out++;			/* the test's completion stands for a command that was out */
	teardown(&k);
	CHECK(!k.grace && k.state == RTBM_ST_STOPPED, "after the teardown: state %u grace %u", k.state, k.grace);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && k.owned && !k.adopted &&
	      k.log_from_start && k.state == RTBM_ST_SETUP, "the claim again: kind %u, log_from_start %u", kind,
	      k.log_from_start);
	CHECK(kmed_desc_map_check(&k) == KMED_OK, "the fresh owner may not map its descriptor ring (early receive)");
	CHECK(kmed_rx_posting(&k, 64) == KMED_OK, "the fresh lane's posting");
	while (kmed_rx_next(&k, &g))
		kmed_rx_posted(&k, 1);
	CHECK(kmed_paths_on(&k) == KMED_OK, "the paths");
	while (kmed_rx_next(&k, &g))
		kmed_rx_posted(&k, 1);
	CHECK(kmed_rings_started(&k) == KMED_OK && k.state == RTBM_ST_QUIET && k.log_from_start, "the fresh lane runs");
	kmed_status(&k, &st);
	CHECK(st.state == RTBM_ST_QUIET && st.log_from_start && st.tx_pending == 0 && !k.grace, "the fresh owner's status");
	CHECK(lc_rx_frame(&k, 0, 0xB1, 100) == KMED_RX_LOG && k.state == RTBM_ST_HEARD && k.log_from_start,
	      "the fresh owner's first frame");
	/* its release in turn: the grace again */
	CHECK(lc_release_at(&k, LC_T + 5000, &next) == KMED_ACT_GRACE && k.grace, "the next release: the grace");
	CHECK(kmed_tick(&k, LC_T + 5000 + RTBM_RELEASE_GRACE_MS, &next) == KMED_ACT_TEARDOWN, "its end");
	teardown(&k);

	/* 7. a claim of another geometry, or a remake, during the grace: the same */
	lc_fresh(&k, 0);
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_GRACE, "the grace");
	rq = claim_rq(64, 10, 10, 0);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST && k.stopping,
	      "another geometry during the grace");
	teardown(&k);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && !k.grace, "then a fresh lane");
	kmed_setup_failed(&k);
	teardown(&k);
	lc_fresh(&k, 0);
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_GRACE, "the grace");
	rq = claim_rq(0, 9, 9, RTBM_CLAIM_REMAKE);
	CHECK(kmed_claim(&k, &rq, &kind) == KMED_OK && kind == KMED_CLAIM_TEARDOWN_FIRST, "a remake during the grace");
	teardown(&k);

	/* 8. the link goes during the grace: LOST, torn down */
	lc_fresh(&k, 0);
	CHECK(lc_release_at(&k, LC_T, &next) == KMED_ACT_GRACE, "the grace");
	CHECK(kmed_link_lost(&k, RTBM_END_PEER) == KMED_ACT_TEARDOWN && k.state == RTBM_ST_LOST, "the link went");
	teardown(&k);
	CHECK(k.state == RTBM_ST_LOST && !k.grace, "lost after the grace's teardown: state %u", k.state);
}
#endif

/* The bound on a park whose frames never leave: the next claim meets a fresh lane within it */
static void t_park_bound(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;
	uint64_t now = 100000;

	/* a peer that never takes the frame: torn down at the bound, then a fresh lane */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 0, 0xA2, 64) == KMED_RX_LOG, "heard");
	CHECK(lc_send(&k, 4, 0xA1) == KMED_OK && lc_release(&k) == KMED_ACT_PARK, "parked over a frame");
	now += RTBM_JANITOR_FAST_MS;
	CHECK(kmed_tick(&k, now, &next) == KMED_ACT_AGAIN, "the first tick");
	while (next && now < 100000 + 4 * RTBM_PARK_TEARDOWN_MS) {
		now += next;
		if (kmed_tick(&k, now, &next) != KMED_ACT_AGAIN)
			break;
		CHECK(lc_claim(&k, &kind) == KMED_AGAIN, "a claim before the bound");
	}
	CHECK(k.stopping && now - 100000 - RTBM_JANITOR_FAST_MS >= RTBM_PARK_TEARDOWN_MS &&
	      now - 100000 - RTBM_JANITOR_FAST_MS < RTBM_PARK_TEARDOWN_MS + RTBM_JANITOR_SLOW_MS,
	      "the park whose frame never left was not torn down at the bound: stopping %u after %llu ms", k.stopping,
	      (unsigned long long)(now - 100000));
	CHECK(lc_claim(&k, &kind) == KMED_AGAIN, "a claim during the teardown");
	teardown(&k);
	CHECK(lc_claim(&k, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH, "the next claim after the bound: kind %d", kind);
	kmed_setup_failed(&k);
	teardown(&k);

	/* a slow drain is not cut: a completion within the bound starts the wait again */
	lc_fresh(&k, 0);
	CHECK(lc_rx_frame(&k, 0, 0xA2, 64) == KMED_RX_LOG, "heard");
	CHECK(lc_send(&k, 1, 0xA1) == KMED_OK && lc_send(&k, 2, 0xA1) == KMED_OK && lc_release(&k) == KMED_ACT_PARK,
	      "parked over two frames");
	now += RTBM_JANITOR_FAST_MS;
	CHECK(kmed_tick(&k, now, &next) == KMED_ACT_AGAIN, "the first tick");
	now += RTBM_PARK_TEARDOWN_MS - 100;
	lc_tx_done(&k, 1);
	CHECK(kmed_tick(&k, now, &next) == KMED_ACT_AGAIN && !k.stopping, "a frame left: no teardown");
	now += RTBM_PARK_TEARDOWN_MS - 100;
	CHECK(kmed_tick(&k, now, &next) == KMED_ACT_AGAIN && !k.stopping, "torn down before the bound after the frame left");
	now += 200;
	CHECK(kmed_tick(&k, now, &next) == KMED_ACT_TEARDOWN && k.stopping, "not torn down at the bound after it");
	teardown(&k);
}

/* L15: keeping a lane is an administrator's, both at the claim and by KEEP; dropping it is any owner's */
static void t_keep_admin(void)
{
	struct rtbm_claim rq = claim_rq(0, 9, 9, RTBM_CLAIM_KEEP);

	CHECK(rtbm_claim_check(&rq, 0, 15, 0) == KMED_PRIV, "a claim that keeps, by a client not an administrator");
	CHECK(rtbm_claim_check(&rq, 0, 15, 1) == KMED_OK, "a claim that keeps, by an administrator");
	rq.flags = RTBM_CLAIM_KEEP | RTBM_CLAIM_EAGER;
	CHECK(rtbm_claim_check(&rq, 0, 15, 0) == KMED_BAD, "a malformed claim answers BadArgument first");
	rq = claim_rq(0, 9, 9, 0);
	CHECK(rtbm_claim_check(&rq, 0, 15, 0) == KMED_OK, "a claim that does not keep, by anyone");
	rq.mode = RTBM_MODE_RING;
	rq.flags = RTBM_CLAIM_KEEP;
	CHECK(rtbm_claim_check(&rq, 2, 15, 0) == KMED_PRIV && rtbm_claim_check(&rq, 2, 15, 1) == KMED_OK,
	      "ring mode: keep is an administrator's too");
	CHECK(rtbm_keep_check(1, 0) == KMED_PRIV, "KEEP 1 by a client not an administrator");
	CHECK(rtbm_keep_check(1, 1) == KMED_OK && rtbm_keep_check(0, 0) == KMED_OK && rtbm_keep_check(0, 1) == KMED_OK,
	      "KEEP 1 by an administrator, KEEP 0 by anyone");
	CHECK(rtbm_keep_check(2, 1) == KMED_BAD, "KEEP 2");
}

/* The administrator's group of claimers (RTBM_PROP_GROUP): set and member, set and not member, unset */
static void t_group(void)
{
	CHECK(rtbm_group_check(1, 0, 1) == KMED_OK, "a member of the group may claim");
	CHECK(rtbm_group_check(1, 0, 0) == KMED_PRIV, "a user outside the group claimed");
	CHECK(rtbm_group_check(1, 1, 0) == KMED_OK, "an administrator outside the group may claim");
	CHECK(rtbm_group_check(0, 0, 0) == KMED_OK && rtbm_group_check(0, 0, 1) == KMED_OK,
	      "no group set: anyone who opened the service may claim");
	/* the property as read at start (the second independent read's finding 1): missing, a number, a bad value */
	{
		uint32_t gid = 7;
		int r;

		CHECK(rtbm_group_read(0, 0, 0, &gid) == 0 && gid == 0, "missing: no group");
		CHECK(rtbm_group_read(1, 1, 20, &gid) == 1 && gid == 20, "a number: that group");
		CHECK(rtbm_group_read(1, 1, 0, &gid) == 1 && gid == 0, "group 0 (wheel) is a group");
		r = rtbm_group_read(1, 0, 0, &gid);
		CHECK(r == -1 && rtbm_group_check(r != 0, 0, 0) == KMED_PRIV && rtbm_group_check(r != 0, 1, 0) == KMED_OK,
		      "a property that is not a number opened the claim to all: %d", r);
		r = rtbm_group_read(1, 1, 0x100000014ull, &gid);
		CHECK(r == -1 && rtbm_group_check(r != 0, 0, 0) == KMED_PRIV,
		      "a number above 32 bits was cut to another group: %d, gid %u", r, gid);
	}
}

/* The independent read's finding 1: the family's descriptor rings of a kernel-mediated lane that changed hands hold
 * earlier owners' descriptors, which the extension cannot clear: their MAP is refused once the lane was adopted */
static void t_desc_adopted(void)
{
	struct kmed_lane k;
	enum kmed_claim_kind kind;
	uint32_t next;

	kmed_init(&k);
	CHECK(open_kmed(&k, 64, 9, 9, RTBM_CLAIM_KEEP, &kind) == KMED_OK && kmed_desc_map_check(&k) == KMED_OK,
	      "a fresh lane's descriptor rings");
	CHECK(kmed_release(&k, 0, &next) == KMED_ACT_PARK, "kept");
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kind == KMED_CLAIM_ADOPTED, "adopted");
	CHECK(kmed_desc_map_check(&k) == KMED_PERM, "an adopter may map the previous owner's descriptor rings");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "released");
	teardown(&k);
	CHECK(open_kmed(&k, 64, 9, 9, 0, &kind) == KMED_OK && kind == KMED_CLAIM_FRESH && kmed_desc_map_check(&k) == KMED_OK,
	      "a fresh lane after the teardown");
	CHECK(release_grace(&k, 0) == KMED_ACT_TEARDOWN, "released");
	teardown(&k);
}

int main(void)
{
	t_quiet();
	t_release();
	t_adopt();
	t_lost();
	t_eager();
	t_admin();
	t_keep();
	t_frozen_teardown();
	t_posting_clean();
	t_posting_inside();
	t_posting_queued();
	t_posting_stream();
	t_posting_fail();
	t_order_claim();
	t_order_fallback();
	t_probe_quiet();
	t_order_giveback();
	t_hold_calls();
	t_posting_calls();
	t_gen();
	t_system();
	t_checks();
	t_laneclear();
#ifndef LANECLEAR_BASE
	t_release_grace();
#endif
	t_park_bound();
	t_keep_admin();
	t_group();
	t_desc_adopted();
	printf("kernel-mediated rules: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
