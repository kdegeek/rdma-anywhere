/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kmed.h - the rules of kernel-mediated mode, and the interface's checks that
 * both modes share, as pure C: fixed-width integers only, no allocation, no
 * lock, no system call. The extension's C++ shell holds its command gate
 * around every kmed_* call and does what the answer says; it takes no
 * decision of its own about R1 to R4.
 *
 * In kernel-mediated mode the extension submits every frame through the
 * Thunderbolt family's commands, as interface 3 did. The rules in its terms:
 *   R1  after the rings start the lane is QUIET; the first receive completion
 *       with a success status and no damage mark makes it HEARD. While QUIET
 *       a send of more than one frame is refused, and a send while one is
 *       outstanding answers "try again". A clean frame that came in while the
 *       claim posted the receive commands counts: the claim then ends HEARD.
 *   R2  at close or death with transmit commands outstanding the lane is
 *       PARKED: no owner, rings and paths running; every receive completion
 *       is posted again without being logged (the sink); a janitor (50 ms,
 *       then 1 s after a second with no completion) tears the lane down once
 *       nothing is outstanding.
 *   R3  nothing is stopped while a transmit command is outstanding, except at
 *       a lost link, a sleep, or an administrator's teardown.
 *   R4  a claim of the same geometry adopts a parked lane (QUIET again);
 *       another geometry answers "busy" and leaves it parked.
 * The claim flag RTBM_CLAIM_OLD gives interface 3's behaviour: teardown at
 * close whatever is outstanding, sends at once. RTBM_CLAIM_KEEP parks the
 * lane at the owner's release even with nothing outstanding (the janitor
 * then leaves it parked; the next claim of the same geometry adopts it).
 * RTBM_CLAIM_REMAKE never adopts: a parked lane that has drained is torn down
 * first (TEARDOWN_FIRST), one with commands outstanding answers "busy".
 *
 * A TEARDOWN answer means: the decision is taken and recorded (the lane is
 * "stopping": sends refused, completions dropped, claims told to try again).
 * The teardown itself (rings stopped, completions awaited, the family's
 * queues given back, paths deactivated, memory released: the installed
 * extension's order) runs outside the gate and not on the work loop, in a
 * context that may call the family. Whoever runs it first calls
 * kmed_teardown_take() under the gate (true once per decision), runs it, and
 * calls kmed_teardown_done(). The sleep notice decides a teardown but must not
 * run it (no family call there): it is taken at the lane's stop(), at the
 * owner's release, or at the wake notice, whichever comes first.
 *
 * A lost link or a sleep makes the lane LOST at once (the shell has cleared
 * link_alive and removed the owner's register-page maps first). The service
 * then refuses everything but INFO and close. After a sleep, once the lane is
 * torn down, kmed_wake() brings it back to STOPPED so that it can be claimed
 * again if the family kept the link.
 *
 * The claim's posting (0.4.1, its end changed in 0.4.2). A fresh lane's rings
 * start, then its receive commands are posted, then kmed_rings_started() ends
 * SETUP. A peer that is already sending fills the first commands while the
 * later ones are still being posted, and their completions may run inside
 * that posting (from the family's submit, on the claiming thread, under our
 * recursive gate) or after it. Either way each one is logged for the owner and
 * its command posted again: inside the posting kmed answers LOG_HOLD and keeps
 * the command, so that no submit is ever made from inside the family's submit
 * while the lane is SETUP; after the posting the usual LOG answers. The
 * posting loop (kmed_rx_next) hands out every command never posted, in slot
 * order, and nothing else: SETUP ends once the last of them is with the family
 * (0.4.1 handed the held ones out first, so a peer that filled a descriptor in
 * every submit could keep SETUP going until a bound failed the claim). The
 * commands held meanwhile go back right after, from the claim's thread
 * (kmed_rx_tail), as a completion's repost would: from then on a completion
 * that runs inside such a submit is an ordinary LOG and posts its own command
 * again, as in the steady state; their number is bounded by the lane's
 * commands, so the claim always ends. The lane stays SETUP through the posting
 * (sends refused, a failed submit is an ordinary failed set-up), and the
 * receive log counts every completion from the ring's first descriptor on
 * (log_from_start: entry n is the frame at descriptor n % ring size), until a
 * completion that is not clean: whether a frame the family completes with an
 * error used a descriptor is not known, so log_from_start is cleared then.
 *
 * `gen` counts the lane's state changes: the shell publishes the registry's
 * state when it differs from the one it published last (QUIET to HEARD in a
 * completion included).
 */
#ifndef RDMANY_TB_KMED_H
#define RDMANY_TB_KMED_H

#include <stdint.h>
#include "rdmany_tb-macos-abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Answers. Each maps to one IOReturn, given here; the interface header gives their meanings. */
enum kmed_res {
	KMED_OK = 0,            /* kIOReturnSuccess */
	KMED_AGAIN,             /* kIOReturnBusy: try again shortly */
	KMED_BUSY,              /* kIOReturnExclusiveAccess: another owner, another geometry or mode */
	KMED_NOTCONN,           /* kIOReturnNotResponding: nothing heard yet */
	KMED_OFFLINE,           /* kIOReturnOffline: the rings do not run for this owner */
	KMED_NOTREADY,          /* kIOReturnNotReady: the lane is being made */
	KMED_GONE,              /* kIOReturnNotAttached: the link went */
	KMED_LEAKED,            /* kIOReturnNotPermitted: a teardown gave up, nothing may be used */
	KMED_PERM,              /* kIOReturnNotPermitted */
	KMED_PRIV,              /* kIOReturnNotPrivileged */
	KMED_BAD,               /* kIOReturnBadArgument */
	KMED_NOTFOUND,          /* kIOReturnNotFound */
	KMED_NOSPACE,           /* kIOReturnNoSpace */
	KMED_UNSUPPORTED,       /* kIOReturnUnsupported */
};

/* What the shell must do. */
enum kmed_act {
	KMED_ACT_NONE = 0,      /* nothing */
	KMED_ACT_TEARDOWN,      /* run the teardown now, then kmed_teardown_done() */
	KMED_ACT_PARK,          /* the lane is parked: take every mapping of the owner back, forget its keys,
				 * leave rings and paths running; arm the janitor at *next_ms */
	KMED_ACT_AGAIN,         /* arm the janitor at *next_ms */
};

enum kmed_claim_kind {
	KMED_CLAIM_FRESH = 1,           /* make the lane (queues, paths, buffers, commands), then
					 * kmed_set_hops() and, rings started, the receive commands posted
					 * (kmed_rx_posting, kmed_rx_next), kmed_rings_started() */
	KMED_CLAIM_ADOPTED,             /* the parked lane is the caller's, as it is: nothing to make */
	KMED_CLAIM_TEARDOWN_FIRST,      /* a parked lane of another geometry has drained: tear it down,
					 * kmed_teardown_done(), then claim again */
};

/* a receive completion, as the shell reads it */
enum kmed_rxc {
	KMED_RXC_CLEAN = 0,     /* success status and no damage mark */
	KMED_RXC_BAD,           /* an error status, or a damage mark (CRC, overrun) */
	KMED_RXC_ABORTED,       /* the aborted status: the ring was stopped */
};

/* what to do with a receive completion */
enum kmed_rx {
	KMED_RX_LOG = 0,        /* log it for the owner (status page, receive log), echo if asked, post it again */
	KMED_RX_SINK,           /* post it again without logging it */
	KMED_RX_DROP,           /* do not post it again (aborted, or a teardown runs) */
	KMED_RX_LOG_HOLD,       /* the claim posts the receive commands: log it for the owner (no echo: sends wait
				 * for the claim's end), do not post it from the completion; kmed holds the command
				 * and the posting loop posts it again (kmed_rx_next) */
};

struct kmed_geom {
	uint32_t ring_size;
	uint32_t e2e;
	uint32_t tx_qflags, rx_qflags;
	uint32_t hop_out, hop_in;       /* resolved: the wire hops the lane holds */
	uint32_t hop_start;             /* as asked: the first hop of the search, 0 for an exact hop */
	uint32_t hop_in_same;           /* as asked: hop_in is "the same as hop_out" */
};

struct kmed_lane {
	uint32_t state;                 /* RTBM_ST_* */
	uint32_t gen;                   /* state changes since kmed_init (wraps) */
	uint32_t owned;                 /* an owner holds the lane */
	uint32_t old;                   /* the owner asked for interface 3's behaviour */
	uint32_t heard;
	uint32_t stopping;              /* a teardown is decided and not yet done */
	uint32_t tearing;               /* someone took it (kmed_teardown_take) and runs it */
	uint32_t lost;                  /* the link went or the Mac sleeps: the lane is LOST */
	uint32_t tx_out;                /* transmit commands submitted, not completed (sends and echoes) */
	uint32_t rx_out;                /* receive commands posted, not completed */
	uint32_t moved;                 /* completions since the janitor's last tick */
	uint32_t quiet_ticks;           /* janitor ticks with no completion */
	uint32_t adoptions;
	uint32_t reason;                /* RTBM_END_* of the last lane */
	uint32_t claim_flags;
	uint32_t keep;                  /* the owner asked to keep the lane at its release (RTBM_CLAIM_KEEP) */
	uint64_t sunk;                  /* receive completions posted again unlogged while parked */
	struct kmed_geom geom;
	/* the claim's posting of the receive commands (SETUP, rings started; kmed_rx_posting) */
	uint32_t posting;               /* 1 from kmed_rx_posting() to kmed_rings_started() */
	uint32_t post_n;                /* the lane's receive commands: slots 0 .. post_n - 1 */
	uint32_t post_fresh;            /* how many of them were handed out for a first post */
	uint32_t post_given;            /* commands handed out by kmed_rx_next() and kmed_rx_tail() for this claim */
	uint32_t post_frames;           /* completions logged during the posting (LOG_HOLD) */
	uint32_t post_tail;             /* held commands handed out again after the posting (kmed_rx_tail) */
	uint32_t held_n, held_head;     /* commands whose completion came during the posting, to post again, oldest first */
	uint16_t held[RTBM_RX_SLOTS];
	uint32_t log_from_start;        /* the receive log holds every receive completion since the lane's ring started
					 * (a fresh lane; 0 once adopted, or once a completion was not logged) */
};

void kmed_init(struct kmed_lane *k);

/* CLAIM in kernel-mediated mode (rq checked by rtbm_claim_check() first). The caller owns nothing. */
enum kmed_res kmed_claim(struct kmed_lane *k, const struct rtbm_claim *rq, enum kmed_claim_kind *kind);
/* the wire hops the family gave the fresh lane's paths */
void kmed_set_hops(struct kmed_lane *k, uint32_t hop_out, uint32_t hop_in);
/* making the fresh lane failed: the caller does not own it; tear down what was made (TEARDOWN) */
enum kmed_act kmed_setup_failed(struct kmed_lane *k);
/* Paths active, queues started: the claim posts the lane's `n` receive commands. The shell then loops:
 *   while (kmed_rx_next(k, &slot)) { kmed_rx_posted(k, 1); submit slot; on failure kmed_rx_unposted(k), fail }
 * kmed_rx_next() hands out the commands never posted, in slot order, and answers 0 once each was handed out (a
 * completion that runs meanwhile is logged and its command held). A command is counted before the family's
 * submit, which may run completions inside it. */
enum kmed_res kmed_rx_posting(struct kmed_lane *k, uint32_t n);
int kmed_rx_next(struct kmed_lane *k, uint32_t *slot);
/* then SETUP ends: QUIET, or HEARD when a clean frame was logged during the posting. BAD while a command never
 * posted is left (commands held may be left: kmed_rx_tail) */
enum kmed_res kmed_rings_started(struct kmed_lane *k);
/* SETUP over, the claim's thread posts the held commands again, oldest first:
 *   while (kmed_rx_tail(k, &slot)) { kmed_rx_posted(k, 1); submit slot; on failure kmed_rx_unposted(k), counted }
 * 1 with a slot while one is held and the lane runs for its owner (QUIET or HEARD, no teardown decided); 0 then.
 * A completion inside such a submit is an ordinary one (LOG): it posts its own command again. A refused submit
 * leaves that command out of rotation, as a refused repost in a completion does; the claim stands. */
int kmed_rx_tail(struct kmed_lane *k, uint32_t *slot);
/* receive commands given to the family (counted before the submit), and one the family refused */
void kmed_rx_posted(struct kmed_lane *k, uint32_t n);
void kmed_rx_unposted(struct kmed_lane *k);

/* KEEP by the owner: keep the lane at its release (1), or drop that policy (0) */
enum kmed_res kmed_set_keep(struct kmed_lane *k, uint32_t keep);
/* SEND (and an echo, as a send of one frame) by the owner: may `frames` frames be submitted now? */
enum kmed_res kmed_send(const struct kmed_lane *k, uint32_t frames);
void kmed_tx_submitted(struct kmed_lane *k, uint32_t n);
void kmed_tx_done(struct kmed_lane *k);
/* a receive completion of the command of `slot` (0 .. the lane's commands - 1; kept by LOG_HOLD) */
enum kmed_rx kmed_rx_done(struct kmed_lane *k, enum kmed_rxc how, uint32_t slot);

/* the owner closed or died */
enum kmed_act kmed_release(struct kmed_lane *k, uint32_t *next_ms);
/* the janitor's tick (armed by PARK and AGAIN) */
enum kmed_act kmed_tick(struct kmed_lane *k, uint32_t *next_ms);
/* the link went (RTBM_END_PEER), or the Mac is going to sleep (RTBM_END_HOST): the lane is LOST at
 * once, and a teardown is decided whatever is pending (TEARDOWN) when it holds anything */
enum kmed_act kmed_link_lost(struct kmed_lane *k, uint32_t reason);
/* the Mac woke: after a sleep's teardown the service may be claimed again (STOPPED) */
void kmed_wake(struct kmed_lane *k);
/* an administrator's TEARDOWN of a lane nobody owns; KMED_OK means: run the teardown */
enum kmed_res kmed_admin_teardown(struct kmed_lane *k);
/* true once per decided teardown: the caller runs it now (it may call the family) */
int kmed_teardown_take(struct kmed_lane *k);
/* a decided teardown nobody has taken yet (the service's stop() takes it) */
int kmed_teardown_due(const struct kmed_lane *k);
/* the teardown waits until this is true (or gives up: ok = 0) */
int kmed_drained(const struct kmed_lane *k);
void kmed_teardown_done(struct kmed_lane *k, int ok);

/* no lane, no owner, no teardown: the other mode may claim the service */
int kmed_idle(const struct kmed_lane *k);
/* the interface 4 words of the status page (not unlock and regs_revoked: the shell's), log_from_start included */
void kmed_status(const struct kmed_lane *k, struct rtbm_status *st);
/* the lane's part of INFO */
void kmed_info(const struct kmed_lane *k, struct rtbm_info *i);

/* ---- checks of the interface, for both modes ---------------------------------------------- */

/* the personality's RTBM_PROP_TRUST_MAX: present (1) and its value; anything but 0, 1, 2 is 0 */
uint32_t rtbm_trust_ceiling(int present, uint64_t value);
/* a CLAIM's structure: arguments, and the trust ceiling for ring mode. max_hop: the link's "Max Hop ID" */
enum kmed_res rtbm_claim_check(const struct rtbm_claim *rq, uint32_t ceiling, uint32_t max_hop);
/* UNLOCK's key against the mode, the ceiling, the router switch and the levels held. KMED_OK: *bit is
 * the level to grant; for DESC and REGS the link core then asks for HEARD (lcore_unlock) */
enum kmed_res rtbm_unlock_check(uint64_t key, uint32_t mode, uint32_t ceiling, uint32_t router_switch,
				uint32_t have, uint32_t *bit);
/* MAP of a type by the owner: may it be mapped now, read-only or not, uncached or not */
enum kmed_res rtbm_map_check(uint32_t type, uint32_t mode, uint32_t state, uint32_t unlock,
			     uint32_t *readonly, uint32_t *uncached);
/* MEM_REG: `count` registrations of `total` bytes held; may `len` more be registered under `limit_mb`
 * (0: RTBM_REG_TOTAL_MB)? */
enum kmed_res rtbm_reg_check(uint32_t count, uint64_t total, uint64_t len, uint32_t limit_mb);
/* SEND's arguments: the frames they make, or 0 (bad) */
uint32_t rtbm_send_frames(uint64_t offset, uint64_t len);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_TB_KMED_H */
