/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kmed.h - the rules of kernel-mediated mode, and the interface's checks that
 * both modes share, as pure C: fixed-width integers only, no allocation, no
 * lock, no system call. The extension's C++ shell holds its command gate
 * around every kmed_* call and does what the answer says; it takes no
 * decision of its own about R1 to R4.
 *
 * In kernel-mediated mode the extension submits every frame through the
 * Thunderbolt family's commands. The rules in its terms:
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
 *   R4  a claim of the same geometry adopts a parked lane (QUIET again),
 *       once no transmit command of the previous owner is outstanding ("try
 *       again" until then, and the lane's buffers are cleared of that
 *       owner's data: below, "a previous owner's data"); another geometry
 *       answers "busy" and leaves it parked.
 * The claim flag RTBM_CLAIM_EAGER gives the eager claim: teardown at close
 * whatever is outstanding, sends at once. RTBM_CLAIM_KEEP parks the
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
 * The claim's posting. A
 * fresh lane's rings start, then its receive commands but the last are posted
 * before its paths are active (no frame can land yet: no command filled while
 * the posting runs, none of the peer's frames before descriptor 0), then the
 * paths (kmed_paths_on just before the shell activates them), then the last
 * command, whose post is expected to send the receive ring's credit grant
 * (end-to-end flow control) on an active transmit path (not observed: the
 * bench measures a fresh claim's first exchange), then kmed_rings_started()
 * ends SETUP. If the family refuses a queue start or a receive submit before
 * the paths are active with a code the paths may cure (the shell decides:
 * rtbm_submit_curable), the paths are
 * activated first (kmed_paths_first, kmed_rx_refused: INFO's
 * RTBM_INFO_PATHS_FIRST) and the rest of the posting runs with the paths
 * up. No completion is legitimate before the paths (no frame can
 * land): a command the family gives back then, whatever its status, is not a
 * frame; nor is one it gives back aborted during the posting. kmed holds such
 * a command unlogged (KMED_RX_HOLD), posts it again after SETUP with the
 * others held, and says so (post_back; before the paths the shell takes the
 * fallback's flag). At the claim's end kmed_claim_end() counts the commands
 * out of rotation (rx_short, INFO's RTBM_INFO_RX_SHORT). From the paths
 * on, a peer that is already sending fills the first commands while the
 * later ones are still being posted, and their completions may run inside
 * that posting (from the family's submit, on the claiming thread, under our
 * recursive gate), on the work loop while the claim activates the paths
 * outside the gate, or after it. Either way each one is logged for the owner and
 * its command posted again: inside the posting kmed answers LOG_HOLD and keeps
 * the command, so that no submit is ever made from inside the family's submit
 * while the lane is SETUP; after the posting the usual LOG answers. The
 * posting loop (kmed_rx_next) hands out every command never posted, in slot
 * order, and nothing else: SETUP ends once the last of them is with the family
 * (were the held ones handed out first, a peer that filled a descriptor in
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
	KMED_ACT_GRACE,         /* the owner left with nothing pending: the lane is parked as a sink for the grace
				 * (RTBM_RELEASE_GRACE_MS), then torn down by the janitor's tick; for the shell as
				 * KMED_ACT_PARK (the mappings, kmed_park_clear, the janitor at *next_ms) */
};

enum kmed_claim_kind {
	KMED_CLAIM_FRESH = 1,           /* make the lane (queues, paths allocated, buffers, commands), then
					 * kmed_set_hops() and, rings started, the receive commands but the last
					 * posted (kmed_rx_posting, kmed_rx_next), the paths activated
					 * (kmed_paths_on), the last one posted, kmed_rings_started() */
	KMED_CLAIM_ADOPTED,             /* the parked lane is the caller's, as it is: nothing to make */
	KMED_CLAIM_TEARDOWN_FIRST,      /* a parked lane of another geometry has drained, or a lane is in its
					 * release's grace: tear it down, kmed_teardown_done(), then claim again */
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
				 * and it goes back after SETUP (kmed_rx_tail) */
	KMED_RX_HOLD,           /* the claim posts the receive commands and this completion is no frame (before the
				 * paths, or aborted): not logged, not posted from the completion; kmed holds the
				 * command and it goes back after SETUP (kmed_rx_tail) */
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
	uint32_t eager;                 /* the owner asked for the eager claim (RTBM_CLAIM_EAGER) */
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
	uint32_t post_paths;            /* the fresh lane's paths are active (kmed_paths_on): the posting may hand
					 * out its last command. Set from the claim to kmed_paths_on(); not cleared by
					 * kmed_rx_posting() (the fallback may begin the posting with the paths up) */
	uint32_t paths_first;           /* the family refused a queue start or a receive submit before the paths:
					 * they were activated first (INFO's RTBM_INFO_PATHS_FIRST; kept by an adoption) */
	uint32_t post_before;           /* commands handed out before the paths (n - 1, or fewer after the fallback) */
	uint32_t post_n;                /* the lane's receive commands: slots 0 .. post_n - 1 */
	uint32_t post_fresh;            /* how many of them were handed out for a first post */
	uint32_t post_given;            /* commands handed out by kmed_rx_next() and kmed_rx_tail() for this claim */
	uint32_t post_frames;           /* completions logged during the posting (LOG_HOLD) */
	uint32_t post_back;             /* commands given back during the posting that held no frame (HOLD): before the
					 * paths whatever their status, or aborted */
	uint32_t rx_short;              /* the lane's receive commands out of rotation at its claim's end (kmed_claim_end;
					 * INFO's RTBM_INFO_RX_SHORT; kept by an adoption) */
	uint32_t post_tail;             /* held commands handed out again after the posting (kmed_rx_tail) */
	uint32_t held_n, held_head;     /* commands whose completion came during the posting, to post again, oldest first */
	uint16_t held[RTBM_RX_SLOTS];
	uint32_t log_from_start;        /* the receive log holds every receive completion since the lane's ring started
					 * (a fresh lane; 0 once adopted, or once a completion was not logged) */
	/* A previous owner's data (H4): a slot whose command was still with the family when the lane was
	 * parked keeps that owner's frame until the command completes, and is zeroed then (kmed_done_clear) */
	uint32_t clear_n;               /* slots marked below */
	uint8_t tx_clear[RTBM_TX_SLOTS];        /* a send's command held this transmit slot at the park */
	uint8_t rx_clear[RTBM_RX_SLOTS];        /* an echo's command read this receive slot at the park */
	/* the bound on a park whose frames do not leave (kmed_tick) */
	uint32_t park_clock;            /* park_since holds the start of the present wait */
	uint64_t park_since;            /* the tick that started it, in the caller's milliseconds */
	uint32_t tx_moved;              /* transmit completions since the last tick */
	uint32_t expired;               /* parked lanes torn down at the bound (RTBM_PARK_TEARDOWN_MS), since kmed_init */
	/* the release's grace (KMED_ACT_GRACE): parked as a sink with nothing pending until grace_until */
	uint32_t grace;                 /* the lane is parked for the grace, not for frames of its own or a keep */
	uint64_t grace_until;           /* when the janitor tears it down, in the caller's milliseconds */
	uint32_t adopted;               /* the lane has changed hands since it was set up: the family's descriptor rings
					 * hold earlier owners' descriptors (lengths, frame codes, times) */
};

void kmed_init(struct kmed_lane *k);

/* CLAIM in kernel-mediated mode (rq checked by rtbm_claim_check() first). The caller owns nothing. */
enum kmed_res kmed_claim(struct kmed_lane *k, const struct rtbm_claim *rq, enum kmed_claim_kind *kind);
/* the wire hops the family gave the fresh lane's paths */
void kmed_set_hops(struct kmed_lane *k, uint32_t hop_out, uint32_t hop_in);
/* making the fresh lane failed: the caller does not own it; tear down what was made (TEARDOWN) */
enum kmed_act kmed_setup_failed(struct kmed_lane *k);
/* Queues started (before the paths): the claim posts the lane's `n` receive commands. The shell loops:
 *   while (kmed_rx_next(k, &slot)) { kmed_rx_posted(k, 1); submit slot; on failure kmed_rx_unposted(k), then
 *                                    before the paths kmed_rx_refused(k, slot) (the fallback), otherwise fail }
 * kmed_rx_next() hands out the commands never posted, in slot order: before the paths all but the last (it answers
 * 0 then with one left, and at once after the fallback was decided), after kmed_paths_on() the rest (a completion
 * that runs meanwhile is logged and its command held). A command is counted before the family's submit, which may
 * run completions inside it. */
enum kmed_res kmed_rx_posting(struct kmed_lane *k, uint32_t n);
int kmed_rx_next(struct kmed_lane *k, uint32_t *slot);
/* The fresh lane's paths are about to be activated: the shell calls it under the gate just before it leaves the gate
 * to activate them, so that from then on a completion may be a frame of the peer, and kmed_rx_next() hands out the
 * commands left. Once per fresh lane, in SETUP, after kmed_rx_posting() (normally) or before it (when the fallback
 * came at the queues' start). */
enum kmed_res kmed_paths_on(struct kmed_lane *k);
/* The fallback: the family refused to start a queue before the fresh lane's paths were active; the shell
 * activates them first, then starts the queues and posts (the paths-first order). Sets paths_first */
enum kmed_res kmed_paths_first(struct kmed_lane *k);
/* The fallback after a refused submit, before the paths (the shell has called kmed_rx_unposted()): the command just
 * handed out, `slot`, is handed out again once the paths are active; paths_first set; log_from_start cleared (what
 * a refused submit leaves in the family's ring is not known, so "frame n at descriptor n" is no longer vouched
 * for). BAD (the claim fails as before) when the paths are active already, the fallback is decided already, or
 * `slot` was not the last handed out */
enum kmed_res kmed_rx_refused(struct kmed_lane *k, uint32_t slot);
/* The posting before the paths is over (the shell, at the end of its early posting): 1 when the family gave a
 * command back meanwhile (rx_out short of the commands posted before the paths, or one held: no completion is
 * legitimate before the paths), then the shell takes the fallback's flag (kmed_paths_first) and those commands go
 * back after SETUP; 0 otherwise */
int kmed_rx_early_back(const struct kmed_lane *k);
/* then SETUP ends: QUIET, or HEARD when a clean frame was logged during the posting. BAD while a command never
 * posted is left, or before kmed_paths_on() (commands held may be left: kmed_rx_tail) */
enum kmed_res kmed_rings_started(struct kmed_lane *k);
/* The claim's end, after the held commands went back: the lane's receive commands neither with the family nor held
 * (given back aborted after SETUP, or refused at their repost), recorded as rx_short (INFO's RTBM_INFO_RX_SHORT)
 * and answered; 0 when every command is in rotation. A command the family lost (never completed) is not seen
 * here: it counts as with the family until a teardown waits for it and gives up (LEAKED) */
uint32_t kmed_claim_end(struct kmed_lane *k);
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

/* the owner closed or died, at `now_ms` on the janitor's clock (kmed_tick's). SETUP, or the eager claim: TEARDOWN.
 * Frames of its own pending, or a keep: PARK (R2). Nothing pending, no keep: GRACE, the lane parked as a sink until
 * now_ms + RTBM_RELEASE_GRACE_MS, so that what the peer still sends is taken (given back unread, its slot zeroed)
 * instead of waiting at the peer for a receive command that never comes; *next_ms is the grace. A claim during it
 * tears it down first (TEARDOWN_FIRST), whatever its geometry, and makes a fresh lane: early receive for the new owner */
enum kmed_act kmed_release(struct kmed_lane *k, uint64_t now_ms, uint32_t *next_ms);
/* the janitor's tick (armed by PARK and AGAIN), at `now_ms` on a clock that never goes back (only differences
 * mean something). TEARDOWN once nothing is pending (a lane not kept; a lane in its release's grace once the grace
 * has passed, AGAIN at its end before that), or once the frames pending have not moved for RTBM_PARK_TEARDOWN_MS
 * (`expired` counts those) */
enum kmed_act kmed_tick(struct kmed_lane *k, uint64_t now_ms, uint32_t *next_ms);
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

/* ---- a previous owner's data (H4) ---------------------------------------------------------------------------
 *
 * A parked lane changes hands with its buffers and its status page: the next owner maps them. What the owner that
 * left sent and received must not be there by then, and a frame still under one of its commands must not be
 * touched while the controller reads it. So:
 *   - kmed_claim adopts only once nothing of the previous owner is with the family (tx_out 0: its sends and its
 *     echoes have completed); until then it answers "try again" (the library repeats a Busy claim for 5 s);
 *   - at the park (KMED_ACT_PARK) kmed_park_clear zeroes every transmit slot no send holds and every receive slot
 *     no echo reads, and marks the others; each is zeroed when its command completes (kmed_done_clear);
 *   - while the lane is parked every receive completion's slot is zeroed before its command goes back
 *     (kmed_sink_clear): the slot is with nobody then, so nothing races the zeroing;
 *   - at the adoption kmed_adopt_clear zeroes the transmit buffer whole (nothing is outstanding), any receive slot
 *     still marked, and the status page's receive log and the last frame's slot, length and time. The counters
 *     and the log's position stay: the library starts from them (it reads the log from rx_frames on).
 * The receive slots are with the family the whole time (every command is posted), so the zeroing at the park can
 * meet a frame landing: such a frame belongs to nobody, its completion comes in PARKED and the sink zeroes it
 * again. Left: a frame that lands during the park's zeroing and whose completion runs only after an adoption is
 * logged for the new owner with part of its payload zeroed (the window is one slot's zeroing, a few hundred
 * nanoseconds, and the peer's next process sends it). The shell calls these under its gate. */
struct kmed_bufs {
	uint8_t *tx;                    /* the transmit buffer: RTBM_TX_SLOTS slots of RTBM_FRAME bytes */
	uint8_t *rx;                    /* the receive buffer: RTBM_RX_SLOTS slots */
	const uint8_t *tx_busy;         /* per transmit slot: its send's command is with the family */
	const uint8_t *echo_busy;       /* per receive slot: an echo's command, which reads that slot, is with the family */
	struct rtbm_status *page;       /* the status page; the receive log at RTBM_RX_LOG_OFFSET in it */
};
/* the lane was parked (kmed_release answered KMED_ACT_PARK) */
void kmed_park_clear(struct kmed_lane *k, const struct kmed_bufs *b);
/* a command of the lane completed: a send's (tx 1) on transmit slot `slot`, or an echo's (tx 0) from receive slot
 * `slot`; a slot marked at the park is zeroed now */
void kmed_done_clear(struct kmed_lane *k, const struct kmed_bufs *b, int tx, uint32_t slot);
/* a receive completion answered KMED_RX_SINK: its slot zeroed before its command goes back */
void kmed_sink_clear(const struct kmed_bufs *b, uint32_t slot);
/* kmed_claim answered KMED_CLAIM_ADOPTED */
void kmed_adopt_clear(struct kmed_lane *k, const struct kmed_bufs *b);
/* MAP of a descriptor ring (RTBM_MEM_TX_DESC, RTBM_MEM_RX_DESC) in kernel-mediated mode: the family's rings, which
 * the extension cannot clear, hold the descriptors of the frames the lane carried for earlier owners; refused
 * (KMED_PERM) once the lane has changed hands. The library maps them only for its early receive, which it never
 * runs on an adopted lane */
enum kmed_res kmed_desc_map_check(const struct kmed_lane *k);

/* ---- checks of the interface, for both modes ---------------------------------------------- */

/* the personality's RTBM_PROP_TRUST_MAX: present (1) and its value; anything but 0, 1, 2 is 0 */
uint32_t rtbm_trust_ceiling(int present, uint64_t value);
/* a CLAIM's structure: arguments, and the trust ceiling for ring mode. max_hop: the link's "Max Hop ID". admin: the
 * client is an administrator; RTBM_CLAIM_KEEP needs one (L15: a kept lane outlives its owner for whoever
 * claims next, a policy that is root's on Linux) */
enum kmed_res rtbm_claim_check(const struct rtbm_claim *rq, uint32_t ceiling, uint32_t max_hop, int admin);
/* KEEP's argument: 0 for any owner, 1 for an administrator (L15), anything else bad */
enum kmed_res rtbm_keep_check(uint64_t keep, int admin);
/* CLAIM's caller against the personality's group (RTBM_PROP_GROUP): group_set, the property is present; admin,
 * the client is an administrator; member, the caller's credential is a member of that group at the claim. KMED_PRIV
 * when the group is set and the caller is neither; KMED_OK otherwise (no group: whoever opened the service) */
enum kmed_res rtbm_group_check(int group_set, int admin, int member);
/* The personality's RTBM_PROP_GROUP as read at start: present, whether it is a number, its value. 0: missing (no group,
 * anyone may claim); 1: a 32-bit group id in *gid; -1: present but not a number that fits in 32 bits, which closes the
 * claim to administrators rather than opening it (a property the administrator meant to set never fails open) */
int rtbm_group_read(int present, int is_number, uint64_t value, uint32_t *gid);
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

/* ---- the systems this extension was tried on, and the start's check ------------------------ */

/* The family's interface is private to the system and unversioned: a function that kept its name and changed its
 * meaning would be a panic. The extension is an experimental product that contributors try at their own risk on
 * many machines and system versions, so a service attaches on every system by default; on a system not in this
 * table it says so (a log line asking for a report, INFO's RTBM_INFO_UNTESTED_SYSTEM, the registry's
 * RTBM_PROP_UNTESTED). The personality's RTBM_PROP_REFUSE_UNTESTED asks for the strict behaviour (no attach on an
 * untried system). "Tried" means the ladder passed on that machine and system version (README, Scope). */
struct rtbm_tried {
	uint32_t major, minor, revision;        /* the Darwin kernel release (libkern/version.h) */
	const char *system;                     /* "macOS 26.3" */
	const char *build;                      /* the system's build, "25D125" */
	const char *machine;                    /* the Mac it ran on */
	const char *what;                       /* what passed, and when */
};
extern const struct rtbm_tried rtbm_tried_on[];
extern const uint32_t rtbm_tried_n;     /* entries of rtbm_tried_on, the latest last */

#define RTBM_SYS_ATTACH         1u      /* the service attaches */
#define RTBM_SYS_UNTESTED       2u      /* the running system is not in rtbm_tried_on */
/* The start's check: the running system's Darwin release, and the personality's property (refuse:
 * RTBM_PROP_REFUSE_UNTESTED is true). Attach on a tried system whatever the property; on an untested one unless
 * refuse. */
uint32_t rtbm_system_check(uint32_t darwin_major, uint32_t darwin_minor, uint32_t darwin_revision, int refuse);
/* The macOS version a Darwin release is, for the log: from Darwin 25 (macOS 26, the extension's minimum) the major
 * is Darwin's plus one and the minor Darwin's (25.4 is 26.4). 0 for an earlier Darwin (not named) */
int rtbm_macos_of(uint32_t darwin_major, uint32_t darwin_minor, uint32_t *macos_major, uint32_t *macos_minor);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_TB_KMED_H */
