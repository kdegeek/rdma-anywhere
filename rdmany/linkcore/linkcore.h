/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * linkcore.h - rdmany_tb, internal: the link core, its hardware backends and its
 * front ends.
 *
 *   linkcore.c     the link core: lanes, their states, the incident rules. It
 *              knows nothing of verbs and nothing of Thunderbolt, and is also
 *              compiled in user space for its tests (tests/rdmany/linkcore).
 *   hw_tb.c    backend: rings and paths of a Thunderbolt/USB4 host interface
 *   hw_soft.c  backend: a software cable (two positions joined in memory)
 *   ibdev.c    front end: the RDMA device
 *
 * Words: a POSITION is one cable position (a host seen on one port of one
 * host interface); a LANE is one transmit and one receive ring of a position
 * with a wire hop each way; a lane has at most one OWNER (a front end's
 * cookie).
 *
 * The rules the core keeps for every caller:
 *   R1  a lane is QUIET until a clean frame came in: the kernel alone writes
 *       descriptors and indexes, at most one transmit descriptor is
 *       outstanding, and none where the position may not send first, except
 *       by R1's tie-break: where the peer has said that its end may not send
 *       first either, the end whose domain UUID is the lower sends, once
 *       lcore_tiebreak_ms have passed since its lane became QUIET, and the
 *       other waits (linkcore.c, "R1's tie-break");
 *   R2  nothing is deactivated over pending transmit descriptors: a lane
 *       whose owner leaves with frames pending is PARKED, rings and paths
 *       kept, and what arrives is given back unread (the sink). A lane whose
 *       PEER left with frames pending (LOST: the connection manager took its
 *       paths) is parked with its rings as they are, and gets its paths
 *       again when that same peer is back (peer_back), where the position's
 *       policy allows it (revive); it is torn down over its pending frames
 *       only once its peer has stayed away (or cannot get it back) for
 *       lcore_lost_teardown_ms, and only where the position's policy says the
 *       controller tolerates it (drop_pending), or by root;
 *   R3  a parked lane is adopted by the next claim of the same geometry; a
 *       lost one once its own peer is back and its paths are enabled again;
 *       one with transmit descriptors pending only once they have left (the
 *       claim is refused with EAGAIN until then). Nothing of a previous owner
 *       goes to the next one: its buffers are cleared and the descriptors the
 *       controller does not hold are written anew before the claim returns
 *       (lcore_adopt_clear()); and nothing of the next owner goes to the
 *       previous one: a lane whose receive ring may write outside its own
 *       buffer (lcore_rx_foreign()) is never kept or adopted, but torn down once
 *       nothing is pending on it, and the claim after it is fresh;
 *   R4  a fresh lane's paths are enabled only once its receive ring has a
 *       descriptor (posted by the kernel at trust level 0, its index moved
 *       by the process at levels 1 and 2): a frame that comes in before
 *       would find none. An adopted lane has its paths.
 * A lane's frames go to the host it was made or adopted for and to no other:
 * a position is a port and a route, and another machine may be cabled there.
 *
 * The incident these rules exist for: on some controllers a deactivation
 * (rings stopped or paths disabled) over pending transmit descriptors can
 * stop the transmit side for good, until the reset recipe. Every such
 * deactivation makes the CONTROLLER (struct lcore_ctl) suspect; while it is,
 * the janitor looks for the signature (a lane whose peer's frames keep
 * arriving, with descriptors posted since and none of them leaving) and
 * gives the verdict: the controller's ports are DOWN, new claims refused,
 * and the log gives the recipe once.
 *
 * A transmit side can also stop with nothing deactivated (seen on an AMD
 * host that kept its lane while the peer made its receive ring anew): the
 * janitor looks at every lane with an owner, or parked with frames pending,
 * and a lane whose consumer stands behind pending descriptors while its
 * peer is heard is reported STALLED (one whose peer is not heard is only
 * shown WAITING), and nothing else: no suspicion, no verdict on the
 * controller, nothing deactivated (lcore_stall_look()).
 *
 * The automatic reset (linkcore.c, "the automatic reset"), off unless a
 * position's policy auto_reset says so (by default on only where the back end
 * says it goes by what the controller carries, and the controller carries
 * host-to-host links only: lcore_ctl_carry()): some readings of the janitor (the
 * stuck verdict, a stall that outlasts two credit syncs, frames that do not
 * leave after a revival or after keep_one, a lost peer that is not found
 * again) ask for the reset of the controller; the environment's reset work,
 * which holds no lock of the core's, decides under the policy, first tears
 * down the drained, silent lanes nobody owns (the cheaper release, which may
 * end the reading), and runs it through the back end's struct lcore_ctl_ops:
 * the stock driver unbound from the
 * function, its reset, the driver bound again. Before it awaits the users of
 * the controller's RDMA devices, the links of its lanes end for their owners
 * (RDMANY_TB_END_RESET), so that the processes stop at once. The positions end
 * at the unbind and come back with the host, as at any unbind and bind.
 *
 * Lock order: pos->lock, then lane->lock, then ctl->lock; lane->bell after
 * lane->lock, never together with ctl->lock. A port event
 * (lcore_env_port_event()) takes the front end's own lock under any of the
 * first three, and nothing is taken under that one. The reset work takes
 * ctl->lock alone, or pos->lock and lane->lock without it, and calls the
 * controller's operations with none of them held.
 *
 * Whose duty a lane's lifetime is: a lane with an owner is freed only by that
 * owner's lcore_release(), and the owner must not call into a lane it is
 * releasing or has released: the front end serialises its calls for a lane
 * with a lock of its own. A lane without an owner is touched only under the
 * position's lock (the janitor, a claim, a teardown, the position's end).
 */
#ifndef LINKCORE_H
#define LINKCORE_H

#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>
struct vm_area_struct;
struct device;
#else
#include "kshim.h"
#endif

#include "rdmany-abi.h"

#define LCORE_JANITOR_FAST_MS	50
#define LCORE_JANITOR_SLOW_MS	1000
#define LCORE_JANITOR_WATCH_MS	250	/* while the controller is suspect */
#define LCORE_STALL_LOOK_MS	500	/* how often a lane's transmit side is looked at */
#define LCORE_STALL_CAND_MS	250	/* ... while it stands behind pending descriptors */

/* the automatic reset (linkcore.c): the readings that ask for it */
/*
 * LCORE_RESET_STALL_MS: a live stall that outlasts it. Such a stall has cleared at this end's next credit sync, which
 * the transmitting host interface sends by itself every tE2ESync, 10 to 20 s by the USB4 specification (2.0, section
 * 12.2.2.2 and table 12-38; 12.74 s measured on one AMD router on 2026-11-29). A stall whose first credit sync found
 * no far ring can still end at the second, up to 40 s into it at the specification's 20 s, and the look that sees it
 * end comes at most LCORE_STALL_LOOK_MS later. So 41 s, two periods at 20 s and a second: the reading never asks over a
 * stall that a second credit sync still clears. (It was 26 s: two periods of the 12.74 s measured, 1.3 at 20 s.)
 */
#define LCORE_RESET_STALL_MS	41000
#define LCORE_RESET_REVIVED_MS	30000	/* frames pending at a revival that have not all left */
#define LCORE_RESET_LOST_MS	60000	/* a lost peer, frames pending, not found again */
#define LCORE_RESET_KEEP_ONE_MS	30000	/* frames still pending on a lane keep_one could not end */
/*
 * keep_one's teardown of a drained lane at its owner's release waits this long by default (the module
 * parameter keep_one_grace_ms): the peer's last frames on the lane, sent as its own process ends, are taken
 * by the parked lane's sink meanwhile instead of finding no receiver. Far below the few seconds after which a
 * kept lane whose far end is gone blocks an AMD host interface's other ring pair.
 */
#define LCORE_KEEP_ONE_GRACE_MS	1000
/*
 * The same wait for a lane on which its owner never heard its peer, whichever keep rule ends it (linkcore.c:
 * lcore_keep_grace()), is never longer than this, whatever keep_one_grace_ms says, and there is none at all beside
 * another owner's lane. The far end of such a lane may never have existed, and on an AMD host interface a lane with
 * paths and end-to-end flow control on its receive ring whose far end does not exist holds the other ring pair from
 * its first seconds (the bench, 2026-12-01: at once when its path never had a credit; a kept lane whose far end
 * existed and went, from about 4.3 s after its claim). So: none beside another owner's lane, whose exchange it would
 * hold; elsewhere (the owner's own other lanes are going too, and a claim or adoption that comes within the wait
 * sweeps it at once, lcore_keep_alone_sweep()) a short wait, for a peer's hello that comes late
 */
#define LCORE_UNHEARD_GRACE_MAX_MS 2000
/* ... and what the reset work allows itself */
#define LCORE_RESET_CTL_MS	5000	/* the control ring standing still with frames pending */
#define LCORE_RESET_LIGHT_MS	10000	/* the lighter step's wait, the control ring still */
#define LCORE_RESET_LIGHT_MAX_MS	30000	/* ... once the control ring sends again */
#define LCORE_RESET_USERS_MS	30000	/* the RDMA devices' users awaited before the unbind */
#define LCORE_RESET_BACK_MS	30000	/* the peer awaited after the bind, for the closing line */
#define LCORE_RESET_RATE_MS	600000	/* one reset (or request) per function in this */
#define LCORE_RESET_POLL_MS	500	/* the reset work's pace while it waits */
/*
 * the cheaper release before a reset (linkcore.c: lcore_reset_clear_begin()): a lane nobody owns is torn down only once
 * nothing has arrived on it for this long (the janitor's quiet passes), and the lane the reading named is looked at
 * again this long after the teardowns (two looks of a stalled lane at least, LCORE_STALL_LOOK_MS apart)
 */
#define LCORE_RESET_QUIET_MS	1000
#define LCORE_RESET_CLEAR_MS	1000
#define LCORE_RESET_WHY		192	/* a reading, as the lines say it */
#define LCORE_CTL_SNAP		8	/* the positions of a controller the reset work looks at */

/* what the reset work is doing for a controller (struct lcore_reset.state) */
enum {
	LCORE_RESET_IDLE,			/* nothing asked, or the last request is over */
	LCORE_RESET_ASKED,		/* a reading asked: the reset work decides */
	LCORE_RESET_USERS,		/* the users of the controller's RDMA devices awaited */
	LCORE_RESET_BACK,			/* unbind, reset and bind done: the peer awaited */
	LCORE_RESET_CTLWATCH,		/* a departure: does the control ring stand still? */
	LCORE_RESET_LIGHT,		/* the lighter step: our rings stopped, the host awaited */
	LCORE_RESET_CLEAR,		/* the cheaper release made: the reading's lane looked at again */
};

/* the readings that ask for the reset (struct lcore_reset.kind) */
enum { LCORE_READ_STUCK, LCORE_READ_STALL, LCORE_READ_REVIVED, LCORE_READ_KEEP_ONE, LCORE_READ_DEPARTED };

struct lcore_lane;
struct lcore_pos;
struct lcore_ctl;

/*
 * What the back end does to a controller for the automatic reset (linkcore.c: lcore_ctl_reset_step()).
 * Each is called from the environment's reset work, with no lock of the core's held, and may sleep.
 */
struct lcore_ctl_ops {
	/*
	 * 0: this module may reset the controller now (a PCI function bound to the stock driver,
	 * its driver not being unbound); else a negative errno, and `why` says why
	 */
	int  (*may_reset)(struct lcore_ctl *ctl, char *why, size_t len);
	/*
	 * the transmit index word of the controller's control ring (its producer in bits 31:16, its
	 * consumer in 15:0), read only; false: it cannot be read now (no driver, going, asleep)
	 */
	bool (*ctl_tx_word)(struct lcore_ctl *ctl, u32 *word);
	/* step 1: the stock driver unbound from the function; 0 once it has no driver */
	int  (*unbind)(struct lcore_ctl *ctl);
	/* step 2: the function's reset */
	int  (*reset)(struct lcore_ctl *ctl);
	/* step 3: the stock driver bound again; 0 once it is */
	int  (*bind)(struct lcore_ctl *ctl);
	/*
	 * What the controller carries now, for the default of its positions' policy auto_reset where the back
	 * end set ctl->by_carry (linkcore.c: lcore_ctl_carry()): the device routers (not hosts) behind it, 0 for
	 * host-to-host links only, the first one's name in `first`; a negative errno when it cannot be told now
	 * (not bound). Optional
	 */
	int  (*carries)(struct lcore_ctl *ctl, char *first, size_t len);
};

/*
 * The automatic reset of one controller (linkcore.c): ctl->lock, except where said. run and mark are
 * also read without it (lcore_pos_stuck()).
 */
struct lcore_reset {
	u32 state;			/* LCORE_RESET_* */
	u32 kind;			/* the reading that asked: LCORE_READ_* */
	u32 level;			/* the policy the request runs under: 1 or 2 */
	/*
	 * the position whose reading asked: its lines carry its name, and its host is the one
	 * awaited. A position attached to a controller stays in memory as long as the controller
	 * (the back ends free both together, after the reset work was cancelled)
	 */
	struct lcore_pos *pos;
	char why[LCORE_RESET_WHY];	/* that reading */
	/* the lane the reading is about, at pos: its id, 0 for none (lcore_reset_ask()) */
	u32 lane;
	/*
	 * the cheaper release (lcore_reset_clear_begin()) was made for this request: what (2) of the rule needs
	 * before any request or attempt (lcore_reset_act()). Cleared by each new reading. The reset work's own:
	 * the lanes it tore down, and the reading's lane as it was just before them (found, its transmit
	 * consumer, its pending descriptors), for the look after LCORE_RESET_CLEAR_MS
	 */
	bool cleared;
	unsigned int clear_lanes;
	bool clear_found;
	u32 clear_cons, clear_pending;
	u64 since;			/* when the present state began */
	u64 start;			/* when the attempt began */
	u64 last;			/* when the last reset of the function began (its unbind) */
	bool reset_ever;		/* `last` holds one */
	u64 asked;			/* when the last request (policy 1) went out */
	bool asked_ever;		/* `asked` holds one */
	bool run;			/* an attempt runs: ports DOWN, new lanes refused */
	/*
	 * an attempt failed or gave up, or a reading came within the rate limit: the controller
	 * stays stopped (ports DOWN, new lanes refused), and no attempt is made, until root clears
	 * it or the module is reloaded
	 */
	bool mark;
	bool mark_said;			/* a refusal for the mark was said since it was set */
	/*
	 * the readings may ask again (lcore_reset_look()): raised when root clears the mark, and once
	 * the rate limit of a request refused for it has passed (rearm_at, 0: none). A stall that
	 * has asked asks again when it differs from what it saw then (lane->rs.stall_gen)
	 */
	u32 gen;
	u64 rearm_at;
	/* the reset work's own, no lock: */
	bool users_said;		/* the wait for the users was said */
	unsigned int users_seen;	/* the most users seen in that wait */
	/* the control ring's transmit side seen standing with frames pending: consumer, since */
	bool cr_on;
	u32 cr_cons;
	u64 cr_since;
	unsigned int light_lanes;	/* lanes the lighter step stopped */
};

/* One controller as the back end sees it (a host interface): what a transmit side that stops for good
 * belongs to. The back end owns the structure, which outlives the positions it attaches to it. */
struct lcore_ctl {
	struct mutex lock;		/* what follows; taken after any position's and lane's lock */
	struct list_head positions;	/* those attached: lcore_pos.ctl_node */
	char name[32];			/* for the log and the recipe */
	bool pci;			/* name is a PCI function's address: the recipe applies as written */
	bool watch_from_start;		/* set by the back end where the fault is known to exist: the host
					 * interface is suspect from the moment it appears (what happened to
					 * it before this module was loaded is not known), until a frame is
					 * seen to leave. Off elsewhere: a suspicion with nothing behind it
					 * can be met by a peer that sends and takes nothing */
	bool suspect;			/* deactivated over pending frames, not seen sending since */
	bool stuck;			/* the verdict: its transmit side has stopped */
	u32 epoch;			/* the present suspicion (the lanes' snapshots belong to one) */
	/* set by the back end after lcore_ctl_init(): how it is reset; NULL: never automatically */
	const struct lcore_ctl_ops *ops;
	struct lcore_reset reset;
	/*
	 * Set by the back end: the default of its positions' policy auto_reset goes by what the controller
	 * carries (lcore_ctl_carry(): 2 where it carries host-to-host links only, 0 once it carries a device
	 * router, whose reset would be that device's too). Off: the module parameter's default (0) stays.
	 * carry: the last count of device routers told (-1: none told yet), carry_first the first one's
	 * name; under the lock
	 */
	bool by_carry;
	int carry;
	char carry_first[48];
#ifdef __KERNEL__
	struct delayed_work reset_work;	/* the environment's (main.c: lcore_kctl_init()) */
#endif
};

struct lcore_hw_ops {
	const char *name;
	/* rings (not started), wire hops, buffers: sets lane->ktx.d and lane->krx.d */
	int  (*lane_alloc)(struct lcore_lane *ln);
	void (*lane_free)(struct lcore_lane *ln);
	int  (*rings_start)(struct lcore_lane *ln);
	/* when it returns, the controller touches no buffer of the lane any more, neither descriptor
	 * memory nor a frame's: the core releases the lane's orphans right after it */
	void (*rings_stop)(struct lcore_lane *ln);
	int  (*paths_on)(struct lcore_lane *ln);
	int  (*paths_off)(struct lcore_lane *ln);
	/* The position's peer is back: tie the lane to it and enable its paths; the rings stay as they
	 * are, descriptors and indexes untouched, so that what is pending leaves. Called for a parked
	 * lane nobody owns whose peer had gone (lane->lost), only when the host cabled now is that same
	 * peer by identity (lcore_same_peer) and the position's policy allows it (pos->revive), with the
	 * position's and the lane's locks held. On failure the lane stays lost and the core calls again
	 * later: whatever a failed call took must be given back or be taken again harmlessly by the
	 * next one. Optional: without it a lost lane never gets its paths back. */
	int  (*peer_back)(struct lcore_lane *ln);
	/* a ring's index word. Transmit: software producer in bits 31:16, the
	 * controller's consumer in 15:0. Receive: software consumer in bits
	 * 15:0, the controller's producer in 31:16. */
	u32  (*idx_read)(struct lcore_lane *ln, bool tx);
	void (*idx_write)(struct lcore_lane *ln, bool tx, u32 word);
	u64  (*slot_addr)(struct lcore_lane *ln, bool tx, u32 slot);
	u32  (*iommu)(struct lcore_pos *pos);
#ifdef __KERNEL__
	/* map one piece of a lane: what = LCORE_MAP_* */
	int  (*mmap)(struct lcore_lane *ln, u32 what, u32 chunk, struct vm_area_struct *vma);
	/* the page that holds a ring's index word, and whether it is device memory */
	int  (*regs_pfn)(struct lcore_lane *ln, bool tx, unsigned long *pfn, bool *io);
	struct device *(*dma_dev)(struct lcore_pos *pos);
#endif
	/*
	 * The transmit ring stopped and started again, with its flags, its descriptor memory, its
	 * paths and its receive ring as they are: the controller's consumer and the software
	 * producer start again at 0, and so does whatever the controller counts for the ring's
	 * end-to-end flow control. Called only with nothing pending on that ring, with the
	 * position's and the lane's locks held, nobody owning the lane (lcore_tx_renew()); may
	 * sleep. On failure the transmit ring may be left stopped: the core then tears the lane
	 * down. Optional: without it the core never restarts a ring.
	 */
	int  (*tx_restart)(struct lcore_lane *ln);
	/*
	 * Zero what the lane's own transmit (tx) or receive buffer holds at the device addresses addr
	 * to addr + len - 1, as slot_addr() gives them; whatever part of the range lies outside the
	 * buffer is left alone (a descriptor's address may name a registered region); len 0: the whole
	 * buffer. What an adoption asks (lcore_adopt_clear()), so that nothing a previous owner sent or
	 * received is in a buffer when the new owner can map it. Called with the position's and the
	 * lane's locks held, never under the bell, nobody owning the lane; may sleep. The controller
	 * may write a receive slot meanwhile: the core deals with what lands. Optional: a back end
	 * without it never has a lane adopted (every claim is then fresh, lcore_claim()).
	 */
	void (*buf_clear)(struct lcore_lane *ln, bool tx, u64 addr, u32 len);
	/*
	 * R1's tie-break (linkcore.c): the host cabled at the position now has said that its end of
	 * this cable may not send a lane's first frame either. False when it said nothing (a Mac,
	 * an Intel host, an older module, a module with the tie-break off) or said it may. Called
	 * with the position's lock held, the position present; may sleep, and may take a lock of
	 * the back end's own or of the system's that is never held while a lock of the core's is
	 * taken. Optional: without it no peer is ever known to be one, and the tie-break never
	 * applies.
	 */
	bool (*peer_listens)(struct lcore_pos *pos);
};

enum { LCORE_MAP_STATUS, LCORE_MAP_TX_DESC, LCORE_MAP_RX_DESC, LCORE_MAP_TX_REGS, LCORE_MAP_RX_REGS,
       LCORE_MAP_TX_BUF, LCORE_MAP_RX_BUF, LCORE_MAP_KINDS };

struct lcore_kring {
	struct rdmany_tb_desc *d;	/* the ring's descriptor memory */
	u32 head;			/* next descriptor to write */
	u32 tail;			/* oldest descriptor not seen done */
};

/* Something that must outlive its owner until the controller can no longer
 * reach it: registered memory that descriptors of a running lane may point
 * into. Released once the receive ring has taken rx_need more frames and the
 * transmit ring has sent tx_need more, or when the lane's rings stop.
 *
 * release() is called with the lane's lock held, and also with the
 * position's lock held when it comes from the janitor or from the end of a
 * lane: it must take neither, and must not call back into the core for that
 * lane. Dropping a reference and freeing memory is what it is for. */
struct lcore_orphan {
	struct list_head node;
	void (*release)(struct lcore_orphan *o);	/* set by the caller, which owns the structure */
	u32 rx_need, tx_need;
};

/*
 * The memory of the stall criterion for one lane (linkcore.c: lcore_stall_judge()); the look reads
 * `cand` (its pace) and `since` (for how long, in the log and the attribute).
 */
struct lcore_stall_crit {
	bool cand;			/* a candidate period runs */
	bool heard;			/* the peer's frames arrived in it */
	u32 via;			/* not on this lane, but on another lane of its owner: that lane's id + 1; 0: none */
	u64 since;			/* when it began */
};

/*
 * What a lane's readings for the automatic reset remember (linkcore.c: lcore_reset_look()), each asked
 * once per episode; under the lane's lock
 */
struct lcore_lane_reset {
	bool stall_asked;		/* this stall has asked (cleared when it ends) */
	u32 stall_gen;			/* the controller's reset.gen when it asked */
	bool lost_asked;		/* this absence of its peer has asked */
	/* its peer came back over pending frames: watched until they leave */
	bool revived;
	u64 revived_at;
	u32 revived_pending;		/* pending then */
	u64 revived_sunk;		/* the sink's count then: the peer heard since if it rose */
	/* keep_one parked it with frames pending: watched until they leave */
	bool kept1;
	u64 kept1_at;
};

struct lcore_lane {
	struct list_head node;		/* pos->lanes */
	struct lcore_pos *pos;
	struct mutex lock;		/* state changes */
	spinlock_t bell;		/* rings_on, unlock, the index registers, posts */
	unsigned int id;		/* never 0 */
	void *owner;			/* a front end's cookie; NULL: nobody (parked) */
	void *front;			/* the owning front end's per-lane data */
	/* the owning front end takes its process's mappings of the lane back: the register pages, or all */
	void (*zap)(struct lcore_lane *ln, bool all);
	void *hw;			/* the backend's */

	u32 state;
	bool rings_on, paths_on;
	bool heard;			/* a clean receive descriptor was reaped since QUIET began */
	u32 rx_sw_start;		/* R4: the receive ring's software index at the start */
	bool unposted_said;		/* the log said why its paths were refused (R4) */
	/*
	 * rx_last_after_paths: the receive index shown to the controller stops one descriptor short
	 * of what the kernel posted (krx.head - 1) until the paths are up; lcore_paths() then shows the
	 * last one, so that the grant its post sends under end-to-end flow control leaves on an
	 * active transmit path. Under the bell
	 */
	bool rx_held;
	bool lost;			/* the other host went away under it, and the paths with it */
	bool lost_said;			/* the log said, since the peer went last, what becomes of the lane */
	int back_err;			/* the last failure of peer_back that the log told, or 0 */
	u64 lost_at;			/* when its own peer went last (lcore_env_now_ms) */
	u8 peer_uuid[16];		/* the host the lane talks to: the position's peer when it was made or
					 * adopted; all zero: unknown, which is the same as no other */
	u8 other_uuid[16];		/* the last other host the log said the lane would not be tied to */
	bool other_said;		/* other_uuid holds one */
	/* looking for a stuck controller: the index words at the last look in suspicion watch_epoch (0: a
	 * snapshot at the next look, set at a re-enable, whose ring counts from 0 again); an adoption keeps
	 * the snapshot and ends the window (watch_since 0) */
	u32 watch_epoch, watch_tx_cons, watch_tx_prod, watch_rx_prod;
	u64 watch_since;		/* the signature holds since then (0: it does not) */
	bool watch_rx_early, watch_rx_late;	/* the peer's frames came in the first, the second half */
	bool mem_seen;			/* a descriptor may point into registered memory: one was posted so,
					 * or the process writes descriptors itself */
	u32 mem_rx_need, mem_tx_need;	/* parked with mem_seen and no orphan: the receive and transmit
					 * descriptors posted before the park, still to turn before mem_seen
					 * may go (lcore_park(), lcore_orphans_account()) */
	u32 ring_size, e2e, unlock, hop_out, hop_in, tx_ring, rx_ring;
	u32 chunk_bytes, tx_chunks, rx_chunks, tx_slots, rx_slots;
	struct lcore_kring ktx, krx;
	struct rdmany_tb_status *status;	/* one page */

	/* accounting for the orphans: the controller's indexes at the last look */
	struct list_head orphans;
	u32 norphans;
	u32 seen_rx_prod, seen_tx_cons;
	u32 quiet_passes;		/* janitor passes with nothing arriving */

	/*
	 * A transmit side that has stopped moving (lcore_stall_look()): what the controller showed at
	 * the last look, the criterion's memory, the state, its history.
	 */
	bool stall_based;		/* a look was made: the next one compares */
	u64 stall_look_at;		/* that look */
	u32 stall_tx_cons, stall_rx_prod;
	u64 stall_sunk;			/* the sink's count at it */
	u32 stall_pending;		/* descriptors pending at it, or when the lane was parked; 0 from an
					 * adoption until the next look */
	u64 heard_ms;			/* the last look since the lane was made or last adopted that saw the
					 * peer's frames arrive on it (its sink's too, parked); 0: none */
	struct lcore_stall_crit stall_crit;
	bool stalled;			/* transmit stalled toward a live peer (the verdict) */
	u32 stall_via;			/* the verdict's peer heard only on that lane of the owner (its id + 1); 0: on this one */
	bool stall_waiting;		/* waiting for a peer with no receiver (no verdict) */
	u64 stall_from;			/* when the candidate period of either state began */
	u32 stalls;			/* verdicts since the lane was made */
	u64 stall_last_ms;		/* how long the last one that ended lasted */
	/* transmit descriptors pending when the lane was parked, until they have left; 0: none */
	u32 left_from;
	/*
	 * the frames the transmit ring has consumed since it was last enabled are tx_posted minus
	 * tx_base minus what is pending (lcore_tx_renew()); tx_base is the status page's tx_posted
	 * when it was (0 at the rings' start). tx_uncounted: a process has written transmit
	 * descriptors itself since then, and the kernel's count says nothing
	 * (cleared when the ring is enabled anew: lcore_tx_renew() restarts such a ring
	 * whatever it counted, where restart_tx applies)
	 */
	u64 tx_base;
	bool tx_uncounted;
	/* set by the back end: a ring or buffer of the lane has a DMA address at or above 4 GiB */
	bool dma_high;
	/*
	 * the peer's last word on its receive ring, as an owner's provider passed it with HEARD
	 * (lcore_heard_peer()): it keeps that ring across its processes. Kept across the lane's
	 * adoption (it is about the peer, not the owner), cleared when the peer's host goes
	 * (lcore_pos_peer()): false is "it makes it anew", or nothing said since the host came
	 */
	bool peer_keeps_rx;
	/*
	 * keep_one (lcore_release()), while the lane is owned: the lowest wire hop out of the
	 * lanes its owner released while it held this one, each then toward its present peer
	 * with its paths up, carried from lane to lane of that owner; 0: none. Cleared at the
	 * lane's release. Under the position's lock
	 */
	u32 set_low_hop;
	/*
	 * keep_one (lcore_release()), while the lane is owned: its owner heard its peer on a lane of the set
	 * that it released while it held this one. Carried from lane to lane of that owner; cleared at the
	 * lane's release. Under the position's lock
	 */
	bool set_heard;
	/*
	 * keep_one across owners (lcore_keep_alone_sweep(), lcore_release()): the log said, once, that the
	 * lane stays parked with frames pending beside an owned lane. Cleared at its adoption
	 */
	bool alone_said;
	/*
	 * keep_one's teardown, waiting (lcore_release() set it, lcore_settle() acts on it at the janitor's pass):
	 * the time from which the lane, parked and drained, is torn down; 0: none. go_kind says by which rule
	 * (LCORE_GO_*), go_low the owner's lowest wire hop out for the line. Cleared at the lane's adoption and when
	 * its peer goes. Under the lane's lock
	 */
	u64 go_at;
	u8 go_kind;
	u32 go_low;
	/* LCORE_GO_UNHEARD, LCORE_GO_UNKEPT: how long it waits (ms), and the sink's count when the wait began (the frames taken,
	 * for the line) */
	u32 go_wait;
	u64 go_sunk;
	struct lcore_lane_reset rs;	/* the readings for the automatic reset */
	/*
	 * a claim of the lane was refused because transmit descriptors of its previous owner were
	 * pending (lcore_claim()): said once, until the lane is adopted
	 */
	bool adopt_said;
	/*
	 * R1's tie-break chose this end, at the claim that made or adopted the lane, to send its
	 * first frame (lcore_tiebreak_of(): LCORE_TB_FIRST), from quiet_at + lcore_tiebreak_ms on;
	 * quiet_at is when the lane last became QUIET (its paths enabled, or its adoption),
	 * written under the bell
	 */
	bool first_tb;
	u64 quiet_at;
};

struct lcore_pos {
	struct list_head node;		/* lcore_positions */
	const struct lcore_hw_ops *ops;
	void *hw;
	void *front;			/* the front end's (ibdev.c: its device, its lock) */
	struct mutex lock;		/* the lanes, presence */
	struct list_head lanes;
	unsigned int index;
	bool present;			/* a host is cabled here */
	bool dead;			/* the host interface went away */
	bool keep_paths;		/* policy: a drained lane outlives its owner */
	bool send_first;		/* policy: this end may send a lane's first frame (where it may not,
					 * R1's tie-break may still let it, toward a peer that may not
					 * either: lcore_pos_tiebreak()) */
	bool drop_pending;		/* policy: this controller may be deactivated over pending transmit
					 * descriptors (a lane whose peer did not come back is torn down) */
	bool revive;			/* policy: a lane its peer left with frames pending gets its paths
					 * again when the peer is back (paths enabled over a ring with
					 * descriptors pending, which may send before anything is heard) */
	/*
	 * policy: a kept lane's transmit ring may be enabled anew at its adoption (lcore_tx_renew()),
	 * unless the module parameter restart_tx forces it on or off at every position. By
	 * controller when the position is made: on where transmit rings with end-to-end flow
	 * control outlive their owners and the stall was met (AMD's routers); root may change it
	 * at any time (the RDMA device's attribute restart_tx), and it is read at each adoption
	 */
	bool restart_tx;
	/*
	 * policy: of the lanes one owner held, only the one with the lowest wire hop out is kept
	 * at their release; the others, toward a peer that has not said it keeps its receive
	 * ring (lane->peer_keeps_rx), are torn down when nothing is pending on them
	 * (lcore_release()). Only where drained lanes are kept (keep_paths), unless the module
	 * parameter keep_one forces it on or off at every position. By controller when the
	 * position is made: on where a kept lane that the peer's next process does not make
	 * again was seen to block the host interface toward that peer (AMD's routers); root may
	 * change it at any time (the RDMA device's attribute keep_one), and it is read at each
	 * release
	 */
	bool keep_one;
	/*
	 * policy: the most lanes (ring pairs) the position holds at once, owned or parked; 0: no cap
	 * beyond RDMANY_TB_MAX_LANES. A claim that would make one more is refused, with a line
	 * (lcore_claim()). No cap by controller; root may change it at any time (the RDMA device's
	 * attribute lanes_max), the module parameter
	 * lanes_max decides at every position when it is not -1
	 */
	u32 lanes_max;
	/*
	 * policy: the automatic reset of the position's controller (linkcore.c), 0 off, 1 asked for
	 * (a line and a uevent), 2 run. Several positions of one controller: the lowest. Set
	 * (auto_reset_set) by the module parameter auto_reset given as 0, 1 or 2 when the position is
	 * made, or by root (the RDMA device's attribute auto_reset); else ("auto"): 0, or by what its
	 * controller carries where the back end says so (lcore_ctl_carry()), which never changes a set
	 * level. carry_said: the default level the log last gave for it, plus one (0: none yet). Under
	 * pos->lock, read without it
	 */
	u32 auto_reset;
	bool auto_reset_set;
	u8 carry_said;
	bool soft;
	/*
	 * Root's designated GID entries (1 to RDMANY_TB_GID_TBL_LEN - 1, the front end's attribute designated), kept on
	 * the position because it outlives its RDMA device: an unbind of the host interface's driver (a reset, by the
	 * recipe or automatic) ends the device, and the one made at the host's return starts from the synthetic entries.
	 * Bit i of designated: entry i was designated, its 16 bytes in designated_gid[i]. Under pos->lock
	 * (lcore_pos_designate(), lcore_pos_designated()); nothing else of the core reads them.
	 */
	u32 designated;
	u8 designated_gid[RDMANY_TB_GID_TBL_LEN][16];
	/* R1's tie-break: what the log last said of it (LCORE_TB_*, 0: nothing), and for which peer */
	u32 tiebreak_said;
	u8 tiebreak_peer[16];
	u64 lost_dropped;		/* transmit descriptors dropped with lanes whose peer did not come back */
	struct lcore_ctl *ctl;		/* its controller, given by the back end (lcore_pos_attach), or NULL */
	struct list_head ctl_node;	/* ctl->positions, while attached */
	bool ctl_attached;
	u8 local_uuid[16], remote_uuid[16];
	u32 ctrl_vendor, ctrl_device, peer_vendor, peer_device;
	u32 link_speed, link_width, max_hop_out, max_hop_in, ring_count;
	u64 route;
	char where[32];			/* for the log: host interface and route */
#ifdef __KERNEL__
	struct delayed_work janitor;
	unsigned long dma_said;		/* bit 0: the line on DMA above 4 GiB was written */
	atomic_t dma_high_mrs;		/* regions mapped at or above 4 GiB (ibdev.c) */
#endif
};

/* ---- linkcore.c ------------------------------------------------------------------------- */

void lcore_ctl_init(struct lcore_ctl *ctl, const char *name, bool pci);
void lcore_pos_init(struct lcore_pos *pos, const struct lcore_hw_ops *ops, void *hw);
/* The position belongs to that controller, and is (again) one of those that report for it. The first
 * position attached to a controller that has none clears the verdict: the host interface came back. */
void lcore_pos_attach(struct lcore_pos *pos, struct lcore_ctl *ctl);
/* the position no longer reports for its controller and is no longer armed by it (kernel: before its
 * slow work is cancelled; lcore_pos_destroy() does it too) */
void lcore_pos_detach(struct lcore_pos *pos);
/*
 * the position's controller is stopped: the verdict (its transmit side has stopped), or an
 * automatic reset of it runs or has left it stopped (its mark): its ports are DOWN and new lanes
 * are refused
 */
bool lcore_pos_stuck(struct lcore_pos *pos);
/*
 * The position's policy keep_paths, changed while nothing depends on it: -EBUSY while the
 * position holds any lane, owned or not (a lane's fate at its release follows the policy of that
 * moment). A context made before the change keeps the old value in its flags
 * (RDMANY_TB_POS_KEEP_PATHS is a snapshot taken when the context is made).
 */
int  lcore_pos_set_keep_paths(struct lcore_pos *pos, bool keep);
/*
 * The position's policy restart_tx, changed at any time: it is read at each adoption, under the
 * position's lock, which this takes too
 */
void lcore_pos_set_restart_tx(struct lcore_pos *pos, bool on);
/*
 * The position's policy keep_one, changed at any time: it is read at each release, under the
 * position's lock, which this takes too
 */
void lcore_pos_set_keep_one(struct lcore_pos *pos, bool on);
bool lcore_pos_keep_one(const struct lcore_pos *pos);
/* The position's policy lanes_max (0: no cap), changed at any time: read at each claim; and the cap in force there
 * now (the module parameter lanes_max when it is not -1) */
void lcore_pos_set_lanes_max(struct lcore_pos *pos, u32 n);
u32 lcore_pos_lanes_max(const struct lcore_pos *pos);
/*
 * Root's designation of GID entry idx (1 to RDMANY_TB_GID_TBL_LEN - 1), its 16 bytes in raw, or NULL for none: kept on
 * the position until changed, across the ends of its RDMA device (-EINVAL: no such entry). And what is kept for idx:
 * true with its bytes in raw, false when it was not designated. Each takes pos->lock alone.
 */
int  lcore_pos_designate(struct lcore_pos *pos, u32 idx, const u8 *raw);
bool lcore_pos_designated(struct lcore_pos *pos, u32 idx, u8 *raw);
/* the lane's own peer, by identity, is the one the position knows now (presence aside) */
bool lcore_same_peer(const struct lcore_lane *ln);
/*
 * R1's tie-break at a position, toward the host cabled there now (linkcore.c):
 *   LCORE_TB_NONE   it does not apply: this position may send first, or its peer has not said
 *                 that it may not (or nobody is cabled): R1 as without it
 *   LCORE_TB_FIRST  both ends may not send first and this end's domain UUID is the lower: it
 *                 sends a lane's first frame, lcore_tiebreak_ms after the lane became QUIET
 *   LCORE_TB_WAIT   both may not, and the peer's UUID is the lower (or a UUID is unknown, or
 *                 they are equal): this end waits to hear the peer, as without the tie-break
 *   LCORE_TB_OFF    both may not, and the tie-break is off (module parameter tiebreak=0):
 *                 neither end will send a lane's first frame
 */
enum { LCORE_TB_NONE, LCORE_TB_FIRST, LCORE_TB_WAIT, LCORE_TB_OFF };
/* takes the position's lock */
u32  lcore_pos_tiebreak(struct lcore_pos *pos);
/*
 * this end may send a lane's first frame toward the host cabled now: its own policy
 * (pos->send_first), or R1's tie-break chose it (the flag RDMANY_TB_POS_SEND_FIRST of a context
 * made now); takes the position's lock
 */
bool lcore_pos_send_first(struct lcore_pos *pos);
/* the other host came or went (never called with pos->lock held) */
void lcore_pos_peer(struct lcore_pos *pos, bool present);
/* the host interface is going away, or the module is: nothing of any lane may outlive this call */
void lcore_pos_destroy(struct lcore_pos *pos);
/* one pass of the slow work: the sink of parked lanes, the orphans, lanes that can go, lost lanes whose
 * peer is back or has stayed away too long. Returns the delay to the next pass in milliseconds, or 0
 * for none. */
unsigned int lcore_pos_janitor(struct lcore_pos *pos);

/* fresh: never adopt; a lane nobody owns on these wire hops is torn down first if it has drained (for
 * a caller whose clients know nothing of adoption), and the claim is refused if not */
int  lcore_claim(struct lcore_pos *pos, const struct rdmany_tb_claim *rq, void *owner, bool fresh,
	       struct lcore_lane **out, bool *adopted);
/* For a caller whose process writes the descriptors from the start (a privileged client of an older
 * interface): who writes them is settled before the rings start. R1 is then not kept for that lane:
 * the kernel cannot count its frames. */
int  lcore_unlock_early(struct lcore_lane *ln, u32 bits);
int  lcore_start(struct lcore_lane *ln);
/*
 * a fresh lane's paths, once its receive ring has a descriptor (R4): -EAGAIN until then, the lane
 * left as it is; an adopted lane has its paths already
 */
int  lcore_paths(struct lcore_lane *ln);
int  lcore_heard(struct lcore_lane *ln);
/*
 * HEARD: lcore_heard(), and the peer's word on its receive ring (struct rdmany_tb_heard's `peer`,
 * RDMANY_TB_PEER_*). Not kept on a lane whose peer went (it is about a host that is gone).
 */
int  lcore_heard_peer(struct lcore_lane *ln, u32 peer);
int  lcore_unlock(struct lcore_lane *ln, u32 bit);
int  lcore_post(struct lcore_lane *ln, u32 ring, u32 count, const struct rdmany_tb_post_entry *e);
/* descriptors with addresses the caller has checked: into registered memory */
int  lcore_post_mem(struct lcore_lane *ln, u32 ring, u32 count, const u64 *addr, const u32 *word);
int  lcore_post_addrs(struct lcore_lane *ln, u32 ring, u32 count, const u64 *addr, const u32 *word);
int  lcore_kick(struct lcore_lane *ln, u32 ring, u32 index);
int  lcore_touch(struct lcore_lane *ln, u32 what);
void lcore_info(struct lcore_lane *ln, struct rdmany_tb_lane_info *i);
u32  lcore_tx_pending(struct lcore_lane *ln);
/* the owner leaves: the lane is torn down, kept or parked. The caller's pointer is dead afterwards. */
void lcore_release(struct lcore_lane *ln);
/* root's word: tear a parked lane down, pending frames or not, lost or not */
int  lcore_teardown_parked(struct lcore_pos *pos, u32 hop_out, u32 hop_in);
/*
 * a back end's word: the lane on those hops held as a sink after its owner on a position that keeps no lane
 * (LCORE_GO_UNKEPT) ends now, drained, for a new claim (0); -ENOENT none nobody owns there, -EBUSY not such a sink.
 * Called with no lock of the core's held; takes the position's lock, then the lane's
 */
int  lcore_end_sink(struct lcore_pos *pos, u32 hop_out, u32 hop_in);
/* hold `o` until the controller can no longer reach what it stands for through this lane, then
 * call o->release(o). False: not needed (the rings do not run or hold nothing), nothing was kept. */
bool lcore_orphan_add(struct lcore_lane *ln, struct lcore_orphan *o);
bool lcore_lane_running(struct lcore_lane *ln);

/*
 * The automatic reset: one step of the controller's reset work, called by the environment with no
 * lock held (kernel: its own work item, never the janitor). Returns the delay to the next step in
 * milliseconds, or 0 when there is nothing more to do until a reading asks again.
 */
unsigned int lcore_ctl_reset_step(struct lcore_ctl *ctl);
/* the position's policy auto_reset (0, 1 or 2), at any time: read when a reading asks, and later. Root's: set */
int  lcore_pos_set_auto_reset(struct lcore_pos *pos, u32 level);
/* root's "auto": the position's policy follows the rule by what its controller carries (lcore_ctl_carry()), 0 where none */
void lcore_pos_auto_reset_default(struct lcore_pos *pos);
/*
 * What the controller carries (the back end's count of device routers behind it, -1: cannot tell, and the first
 * one's name): where ctl->by_carry, the default of each position attached to it is 2 for none and 0 for any, with
 * one line where it changes; a set level stays (one line when a device router comes under a set level above 0).
 * Takes ctl->lock, then each position's lock, one at a time; never called with a lock of the core's held
 */
void lcore_ctl_carry(struct lcore_ctl *ctl, int devices, const char *first);
/* root's word: the mark of the position's controller is cleared; -EBUSY while a request runs */
int  lcore_pos_reset_clear(struct lcore_pos *pos);
/* the controller's RDMA devices are being emptied before its unbind: no new context is made */
bool lcore_pos_reset_closing(struct lcore_pos *pos);
/* what the position's attribute auto_reset shows */
struct lcore_reset_info {
	u32 level;			/* the position's policy */
	bool set;			/* root's or the parameter's (else by default) */
	int carry;			/* where its default goes by what the controller carries: device routers; else -1 */
	/* the controller's: idle, asked, users, back, control_watch, light */
	const char *state;
	bool mark;
	bool reset_ever;
	u64 since_reset_ms;		/* since the last reset of the function began */
};

void lcore_pos_reset_info(struct lcore_pos *pos, struct lcore_reset_info *i);

/* ---- the environment (kernel: main.c and ibdev.c; tests: the model) ------------------- */

void *lcore_env_page_alloc(void);
void lcore_env_page_free(void *page);
/* make sure lcore_pos_janitor(pos) runs within `ms` */
void lcore_env_janitor_arm(struct lcore_pos *pos, unsigned int ms);
/* take the owner's mappings of a lane back: the register pages only, or everything */
void lcore_env_lane_zap(struct lcore_lane *ln, bool all);
/* the position's port went up or down; does not sleep, and may be called under the core's locks */
void lcore_env_port_event(struct lcore_pos *pos, bool up);
unsigned int lcore_env_lane_id_get(void);
void lcore_env_lane_id_put(unsigned int id);
/* milliseconds on a clock that never goes back; only differences mean something */
u64 lcore_env_now_ms(void);
/* make sure lcore_ctl_reset_step(ctl) runs within `ms`, where no lock of the core's is held */
void lcore_env_reset_arm(struct lcore_ctl *ctl, unsigned int ms);
/* the processes that hold the position's front end open (kernel: its RDMA device's contexts) */
unsigned int lcore_env_users(struct lcore_pos *pos);
/*
 * policy 1: the request for a reset of `function` goes out on the position's front end (kernel:
 * a uevent on its RDMA device), `reading` naming why; its device's name in `dev`. False: nothing
 * to send it on. Called with no lock held
 */
bool lcore_env_reset_uevent(struct lcore_pos *pos, const char *function, const char *reading, char *dev,
			  size_t len);
/*
 * the policy auto_reset of a new position: 0 (off, the default), 1 (ask) or 2 (run) set at every position; -1 ("auto")
 * by what its controller carries where the back end says so (lcore_ctl_carry()), 0 elsewhere
 */
extern int lcore_auto_reset;
/* how long a lane whose peer went with frames pending waits for the peer's return before it is torn
 * down, where the position's policy allows that (drop_pending); 0: for ever */
extern unsigned int lcore_lost_teardown_ms;
/* how long the signature of a stuck controller must hold before the verdict; 0: never judged */
extern unsigned int lcore_stuck_ms;
/*
 * how long a lane's transmit consumer must stand behind pending descriptors, with its peer heard,
 * before the lane is reported stalled; 0: never judged
 */
extern unsigned int lcore_stall_ms;
/*
 * at the adoption of a kept lane whose transmit ring has end-to-end flow control, enable that ring
 * anew (paths kept) when the next exchange toward a peer with a new receive ring would stall
 * (lcore_tx_renew()): -1 at the positions whose own policy says so (pos->restart_tx: the
 * default), 0 at none, 1 at every position
 */
extern int lcore_restart_tx;
/*
 * at the release of a lane, where drained lanes are kept, keep only the lowest of its owner's lanes
 * and tear the others down when drained, toward a peer that has not said it keeps its receive ring
 * (lcore_release()): -1 at the positions whose own policy says so (pos->keep_one: the default), 0 at
 * none, 1 at every position
 */
extern int lcore_keep_one;
/* 1: a fresh lane's last receive descriptor is shown to the controller only after its paths are up (lcore_paths()) */
extern int lcore_rx_last_after_paths;
/* lanes_max at every position: -1 (the default) each position's own policy (pos->lanes_max), 0 no cap, n the cap */
extern int lcore_lanes_max;
/* keep_one across owners (linkcore.c: lcore_keep_alone_sweep()): 1 (the default) wherever keep_one acts, 0 nowhere */
extern int lcore_keep_alone;
/* how long keep_one's teardown of a drained lane waits after its owner's release (0: none, as before) */
extern unsigned int lcore_keep_one_grace_ms;
#define LCORE_GO_OWNER	1	/* its owner also held a lane on a lower wire hop (keep_one) */
#define LCORE_GO_BESIDE	2	/* another owner holds a lane at the position (keep_one across owners) */
#define LCORE_GO_LATE	3	/* an owner's later lane that never had its paths: given them at its release */
#define LCORE_GO_UNHEARD	4	/* its owner never heard its peer on it (keep_one across owners) */
#define LCORE_GO_UNKEPT	5	/* a position that keeps no lane: its receive side a sink for the grace (lcore_unkept_wait()) */
/*
 * R1's tie-break (linkcore.c): 1 (the default) on, 0 off (two ends that may both not send first then
 * both wait, as before it existed); read at each claim, and by the back ends where they publish
 * what their positions are (hw_tb.c)
 */
extern unsigned int lcore_tiebreak;
/*
 * how long the end R1's tie-break chose waits, from the moment its lane became QUIET, before its
 * first frame: the time for the peer's process to make its own lane and its receive ring
 */
#define LCORE_TIEBREAK_MS		1000
extern unsigned int lcore_tiebreak_ms;

#define lcore_log(pos, fmt, ...) pr_info("rdmany_tb: %s: " fmt "\n", (pos)->where, ##__VA_ARGS__)
#define lcore_warn(pos, fmt, ...) pr_warn("rdmany_tb: %s: " fmt "\n", (pos)->where, ##__VA_ARGS__)

#endif /* LINKCORE_H */
