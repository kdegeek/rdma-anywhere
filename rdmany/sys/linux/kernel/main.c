// SPDX-License-Identifier: GPL-2.0-only
/*
 * rdmany_tb - links between hosts over Thunderbolt/USB4 cables as RDMA
 * devices: one device per cable position, registered with the kernel's RDMA
 * core, whose data path lives in the process (the rings of the host
 * interface are mapped into it). Design: linkcore.h; interface:
 * rdmany/sys/linux/uapi/rdmany-abi.h.
 *
 * This file: the module, its parameters, and what the link core asks of its
 * environment (pages, lane numbers, the slow work).
 */
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "rdmany_kernel.h"
#include "hw_soft.h"

unsigned int rdmanyk_reg_max_mb = 1024;
module_param_named(reg_max_mb, rdmanyk_reg_max_mb, uint, 0644);
MODULE_PARM_DESC(reg_max_mb, "largest registration of caller memory, in MiB (default 1024)");

unsigned int rdmanyk_trust_default;
module_param_named(trust_max, rdmanyk_trust_default, uint, 0444);
MODULE_PARM_DESC(trust_max, "trust level a process without CAP_SYS_RAWIO may ask on a new device: 0 (default), 1 or 2");

static unsigned int rdmanyk_soft;
module_param_named(soft, rdmanyk_soft, uint, 0444);
MODULE_PARM_DESC(soft, "N: also register N software cables (each two devices joined in memory, no controller), 4 at most");

static char *rdmanyk_soft_name = "";
module_param_named(soft_name, rdmanyk_soft_name, charp, 0444);
MODULE_PARM_DESC(soft_name, "the software cable's device names, before their number: empty (the default) gives rdmanys when host interfaces are looked at (tb=1), so that a software cable sits beside the routers' rdmany<rank> and rdmany<rank>_<adapter> without taking their names, and rdmany with tb=0, as before; otherwise up to 16 of a-z, 0-9 and _");

/* the format the software cable's devices are registered under (rdmanyk_soft_devname()), set at load */
static char rdmanyk_soft_fmt[24] = "rdmany%d";

const char *rdmanyk_soft_devname(void)
{
	return rdmanyk_soft_fmt;
}

static unsigned int rdmanyk_soft_listen;
module_param_named(soft_listen, rdmanyk_soft_listen, uint, 0444);
MODULE_PARM_DESC(soft_listen, "bit i set: the software cable's position i may not send a lane's first frame (as on an AMD router); where both ends of a cable are so, R1's tie-break (tiebreak) lets the end of the lower domain UUID, position 0 of each cable, send it");

static int rdmanyk_soft_drop_pending = -1;
module_param_named(soft_drop_pending, rdmanyk_soft_drop_pending, int, 0444);
MODULE_PARM_DESC(soft_drop_pending, "bit i set: the software cable's position i may be deactivated over pending frames, so that a lane whose peer did not come back is torn down after lost_teardown_ms (bit clear: as on an AMD router); -1 (default): every position");

static int rdmanyk_soft_revive = -1;
module_param_named(soft_revive, rdmanyk_soft_revive, int, 0444);
MODULE_PARM_DESC(soft_revive, "bit i set: on the software cable's position i a lane whose peer went with frames pending gets its paths again when that peer is back (bit clear: never; it waits for lost_teardown_ms or for root); -1 (default): every position");

static unsigned int rdmanyk_soft_queue;
module_param_named(soft_queue, rdmanyk_soft_queue, uint, 0444);
MODULE_PARM_DESC(soft_queue, "bit i set: on the software cable's position i a frame toward an end with no path stays queued in the transmit ring (as on an AMD router) instead of leaving and being dropped: with it a pulled cable leaves frames pending, for trials of the lost-lane rule");

static unsigned int rdmanyk_soft_hazard;
module_param_named(soft_hazard, rdmanyk_soft_hazard, uint, 0444);
MODULE_PARM_DESC(soft_hazard, "bit i set: the software cable's position i stops sending for good when its rings are stopped or its paths disabled over pending frames (the stated fault of the AMD routers, for trials of its recognition)");

unsigned int lcore_stuck_ms = 2000;
module_param_named(stuck_ms, lcore_stuck_ms, uint, 0644);
MODULE_PARM_DESC(stuck_ms, "after a deactivation over pending frames, a host interface whose transmit descriptors stay put this many milliseconds on a lane where the peer's frames keep arriving is declared stuck: ports DOWN and the reset recipe in the log; 0: never (default 2000)");

unsigned int lcore_stall_ms = 2000;
module_param_named(stall_ms, lcore_stall_ms, uint, 0644);
MODULE_PARM_DESC(stall_ms, "a lane whose transmit consumer stands behind pending descriptors this many milliseconds while the peer's frames arrive is reported stalled toward a live peer (one kernel line, the device's stall attribute); without the peer's frames it is shown waiting in the attribute, with no line; nothing else is done to it; 0: never (default 2000)");

/*
 * restart_tx: -1 (written "auto" or "-1", read "auto") leaves the decision to each position's own
 * policy (its RDMA device's attribute restart_tx: on by controller on AMD's routers); a boolean
 * forces it at every position, and reads "Y" or "N" as the earlier bool parameter did.
 */
int lcore_restart_tx = -1;

/* the tri-state parameters (restart_tx, keep_one): kp->arg is the int */
static int rdmanyk_tristate_set(const char *val, const struct kernel_param *kp)
{
	int *v = kp->arg;
	bool on;

	if (sysfs_streq(val, "auto") || sysfs_streq(val, "-1")) {
		WRITE_ONCE(*v, -1);
		return 0;
	}
	if (kstrtobool(val, &on))
		return -EINVAL;
	WRITE_ONCE(*v, on ? 1 : 0);
	return 0;
}

static int rdmanyk_tristate_get(char *buf, const struct kernel_param *kp)
{
	int v = READ_ONCE(*(int *)kp->arg);

	return sysfs_emit(buf, "%s\n", v < 0 ? "auto" : v ? "Y" : "N");
}

static const struct kernel_param_ops rdmanyk_tristate_ops = {
	.set = rdmanyk_tristate_set,
	.get = rdmanyk_tristate_get,
};

module_param_cb(restart_tx, &rdmanyk_tristate_ops, &lcore_restart_tx, 0644);
MODULE_PARM_DESC(restart_tx, "at the adoption of a kept lane whose transmit ring has end-to-end flow control and nothing pending, enable that ring anew (paths kept) when its count of frames would stall the first exchange toward a peer with a new receive ring, or when a process wrote its descriptors and the count is not known (one kernel line); never toward a peer that said it keeps its receive ring across its processes (the device's attribute peer_keeps_rx): auto (default): at the positions whose policy says so (their RDMA device's attribute restart_tx, by controller: on AMD's routers); 1: at every position; 0: at none");

/*
 * keep_one, as restart_tx: -1 ("auto", the default) leaves it to each position's own policy (its
 * RDMA device's attribute keep_one: on by controller on AMD's routers); a boolean forces it at
 * every position where drained lanes are kept.
 */
int lcore_keep_one = -1;
module_param_cb(keep_one, &rdmanyk_tristate_ops, &lcore_keep_one, 0644);
MODULE_PARM_DESC(keep_one, "at the release of a lane, where drained lanes are kept (keep_paths), toward a peer that has not said it keeps its receive ring across its processes (the device's attribute peer_keeps_rx): of the lanes its owner held keep only the one with the lowest wire hop out, and tear the others down when nothing is pending on them (one kernel line each; one with frames pending is parked, with a warning): auto (default): at the positions whose policy says so (their RDMA device's attribute keep_one, by controller: on AMD's routers); 1: at every position; 0: at none");

/*
 * keep_alone: the part of keep_one that acts across owners (linkcore.c: lcore_keep_alone_sweep(), lcore_release()): 1 (the
 * default) wherever keep_one acts, 0 nowhere (keep_one then acts per owner only, as before). Read at each claim and
 * release.
 */
int lcore_keep_alone = 1;
module_param_named(keep_alone, lcore_keep_alone, int, 0644);
MODULE_PARM_DESC(keep_alone, "where keep_one acts, toward a peer that has not said it keeps its receive ring across its processes: a lane kept after its owner never stands beside an owned lane of its position: when a lane is given an owner (a fresh claim or an adoption) every other kept lane is torn down if nothing is pending on it, a lane released while another owner holds a lane is torn down drained instead of kept, and so is a lane whose owner never heard its peer on it (each after keep_one_grace_ms; a lane on which nothing was heard at most 2000 ms, and at once beside another owner's lane; one kernel line each; one with frames pending stays parked): 1 (default): on; 0: off (keep_one per owner only)");

/*
 * keep_one_grace_ms: a drained lane that keep_one ends at its owner's release (linkcore.c: lcore_release()) is torn down
 * this long after the release, parked with its sink meanwhile, so that the peer's last frames on it are taken (a lane
 * on which its owner never heard its peer waits at most LCORE_UNHEARD_GRACE_MAX_MS, and not beside another owner's
 * lane: linkcore.c, lcore_keep_grace()). 0: at once, as before. Read at each release.
 */
unsigned int lcore_keep_one_grace_ms = LCORE_KEEP_ONE_GRACE_MS;
module_param_named(keep_one_grace_ms, lcore_keep_one_grace_ms, uint, 0644);
MODULE_PARM_DESC(keep_one_grace_ms, "where keep_one tears a drained lane down at its owner's release (a second lane of the owner, a lane released beside another owner's, or a lane whose owner never heard its peer on it): the teardown waits this many ms (a lane on which its owner heard nothing, whichever the rule: at most 2000, and none beside another owner's lane), the lane parked and its sink taking what the peer still sends on it as its own process ends or comes late (default 1000; 0: at once)");

/*
 * lanes_max: -1 (the default) leaves it to each position's own policy (its RDMA device's attribute
 * lanes_max: no cap by controller); 0 no cap at every position; n the cap at every position. Read
 * at each claim.
 */
int lcore_lanes_max = -1;
module_param_named(lanes_max, lcore_lanes_max, int, 0644);
MODULE_PARM_DESC(lanes_max, "the most lanes (ring pairs toward the peer) a position holds at once, owned or parked: a claim that would make one more is refused with a kernel line: -1 (default): each position's own policy (its RDMA device's attribute lanes_max; no cap by controller); 0: no cap at any position; n: n at every position");

/*
 * rx_last_after_paths: 0 (the default) as before; 1: a fresh lane's last receive descriptor is shown to the controller
 * only after its paths are up (linkcore.c: lcore_ring_put(), lcore_paths()), so that the credit grant its post sends under
 * end-to-end flow control leaves on an active transmit path, as the Mac extension 0.4.3 orders it. Read at each post
 * and each enable of a lane's paths. Where the kernel posts the receive descriptors (trust level 0) only.
 */
int lcore_rx_last_after_paths;
module_param_named(rx_last_after_paths, lcore_rx_last_after_paths, int, 0644);
MODULE_PARM_DESC(rx_last_after_paths, "0 (default): a fresh lane's receive descriptors are all shown to the controller as they are posted, before its paths; 1: all but the last, which is shown right after its paths are up, so that its credit grant under end-to-end flow control leaves on an active transmit path (trust level 0, where the kernel posts them)");

/*
 * auto_reset: 0 (the default), 1 or 2 set every position's policy when it is made; "auto" (or -1) leaves each
 * position's policy to the rule by what its host interface carries where the back end says so (2 on an AMD router
 * that carries host-to-host links only, 0 once it carries a device router; linkcore.c: lcore_ctl_carry()), 0 elsewhere.
 * Root changes a position's at any time (its RDMA device's attribute auto_reset; "auto" there applies the rule).
 * The default is 0: a reset of a router while a peer's frame is pending there is suspected of leaving the peer's
 * port in a state only a replug clears (not shown; to be tested on purpose). Read at load (0444).
 */
int lcore_auto_reset;
static bool rdmanyk_auto_reset_given;	/* the parameter was given at load (the line at load says so) */

static int rdmanyk_auto_reset_set(const char *val, const struct kernel_param *kp)
{
	int v;

	if (sysfs_streq(val, "auto")) {
		lcore_auto_reset = -1;
		rdmanyk_auto_reset_given = true;
		return 0;
	}
	if (kstrtoint(val, 0, &v) || v < -1 || v > 2)
		return -EINVAL;
	lcore_auto_reset = v;
	rdmanyk_auto_reset_given = true;
	return 0;
}

static int rdmanyk_auto_reset_get(char *buf, const struct kernel_param *kp)
{
	return lcore_auto_reset < 0 ? sysfs_emit(buf, "auto\n") : sysfs_emit(buf, "%d\n", lcore_auto_reset);
}

static const struct kernel_param_ops rdmanyk_auto_reset_ops = {
	.set = rdmanyk_auto_reset_set,
	.get = rdmanyk_auto_reset_get,
};

module_param_cb(auto_reset, &rdmanyk_auto_reset_ops, NULL, 0444);
MODULE_PARM_DESC(auto_reset, "the automatic reset of a host interface that this module's own readings find stuck (the stuck verdict, a stall beyond two credit syncs, frames that do not leave after a revival or after keep_one, a peer gone with frames pending and not found again while the control ring stands), at every position when it is made: 0 (default): off; 1: asked for only (one kernel line and a uevent RDMANY_RESET_REQUEST=<PCI function> on the RDMA device); 2: run by the module (the stock driver unbound from the PCI function, the function's reset, the driver bound again); auto: by what each host interface carries: 2 on an AMD router while its domain carries host-to-host links only, 0 once it carries a device router (a dock, an enclosure: its reset would reset that device too; one kernel line at each change), 0 elsewhere. Root changes a position's at any time through its RDMA device's attribute auto_reset (\"auto\" there applies the rule); the lowest of a host interface's positions applies. At every policy, 0 included, a reading first makes the module tear down the drained, quiet lanes nobody owns on that host interface (this resets nothing), and nothing more is done if that releases what the reading saw; a reset never runs while a process's pinned pages are under a descriptor, at most once per function per 10 minutes, and no attempt follows a failed one until root clears the mark or the module is reloaded. The default is 0 because a reset of a router while a peer's frame is pending there is suspected of leaving the peer's port in a state only a replug clears");

unsigned int lcore_tiebreak = 1;
module_param_named(tiebreak, lcore_tiebreak, uint, 0444);
MODULE_PARM_DESC(tiebreak, "R1's tie-break, for two ends of a cable that may both not send a lane's first frame (two AMD routers): the end whose domain UUID is the lower sends it, after tiebreak_ms, and the other waits; each host interface whose positions may not send first is announced to the other hosts among this host's XDomain properties (directory \"rdmany\"), which is how the peer knows. 1 (default): on; 0: off, nothing announced, and two such ends both wait, as before the tie-break existed (the way out is then send_first=1 on one of the two hosts)");

unsigned int lcore_tiebreak_ms = LCORE_TIEBREAK_MS;
module_param_named(tiebreak_ms, lcore_tiebreak_ms, uint, 0644);
MODULE_PARM_DESC(tiebreak_ms, "how long the end R1's tie-break chose holds a lane's first frame back after the lane became quiet (its paths enabled, or its adoption), so that the peer's process has made its own lane and receive ring before the frame leaves; read at each post (default 1000). A guess, not a readiness signal: nothing tells this end that the peer's ring is up, and a peer lane that comes later leaves the one frame waiting in this end's ring");

unsigned int lcore_lost_teardown_ms = 30000;
module_param_named(lost_teardown_ms, lcore_lost_teardown_ms, uint, 0644);
MODULE_PARM_DESC(lost_teardown_ms, "a lane whose peer went with frames pending is torn down if the peer has not come back after this many milliseconds, where the controller may be deactivated over pending frames (see drop_pending); 0: never (default 30000)");

static unsigned int rdmanyk_tb = 1;
module_param_named(tb, rdmanyk_tb, uint, 0444);
MODULE_PARM_DESC(tb, "0: do not look at the Thunderbolt/USB4 host interfaces (default 1)");

static DEFINE_IDA(rdmanyk_lane_ids);

void *lcore_env_page_alloc(void)
{
	return (void *)get_zeroed_page(GFP_KERNEL);
}

void lcore_env_page_free(void *page)
{
	free_page((unsigned long)page);
}

unsigned int lcore_env_lane_id_get(void)
{
	int id = ida_alloc_range(&rdmanyk_lane_ids, 1, 0xFFF, GFP_KERNEL);

	return id < 0 ? 0 : id;
}

void lcore_env_lane_id_put(unsigned int id)
{
	ida_free(&rdmanyk_lane_ids, id);
}

/* jiffies on 64 bits never wrap; a delay of seconds needs nothing finer */
u64 lcore_env_now_ms(void)
{
	return jiffies64_to_msecs(get_jiffies_64());
}

/* the owner's front end knows how its process mapped the lane */
void lcore_env_lane_zap(struct lcore_lane *ln, bool all)
{
	if (ln->zap)
		ln->zap(ln, all);
}

static void rdmanyk_janitor_fn(struct work_struct *work)
{
	struct lcore_pos *pos = container_of(to_delayed_work(work), struct lcore_pos, janitor);
	unsigned int next = lcore_pos_janitor(pos);

	if (next)
		schedule_delayed_work(&pos->janitor, msecs_to_jiffies(next));
}

void lcore_env_janitor_arm(struct lcore_pos *pos, unsigned int ms)
{
	mod_delayed_work(system_wq, &pos->janitor, msecs_to_jiffies(ms));
}

void rdmanyk_kpos_init(struct lcore_pos *pos)
{
	INIT_DELAYED_WORK(&pos->janitor, rdmanyk_janitor_fn);
}

void rdmanyk_dma_high_say(struct lcore_pos *pos)
{
	if (!test_and_set_bit(0, &pos->dma_said))
		lcore_log(pos, "DMA addresses above 4 GiB are now in use at this position");
}

void lcore_kpos_stop(struct lcore_pos *pos)
{
	/* first, so that a suspicion raised on another position of the controller cannot arm this
	 * work again once it is cancelled */
	lcore_pos_detach(pos);
	cancel_delayed_work_sync(&pos->janitor);
}

/* ---- the automatic reset's work ------------------------------------------------------- */

/*
 * The module's own work item per controller (linkcore.c: lcore_ctl_reset_step()), on a workqueue of its
 * own: ordered, so that two controllers are never reset at once, and apart from the system's
 * queues, since a step may wait seconds inside the driver core (the unbind waits for the RDMA
 * devices' users). It runs with no lock of the module's held; the janitor only wakes it. Closed
 * at the module's exit before the back ends cancel their controllers' works (rdmanyk_kctl_cancel())
 * and wait for a running one (rdmanyk_kctl_flush()): no work can be armed again once it is closed.
 */
static struct workqueue_struct *rdmanyk_reset_wq;
static DEFINE_SPINLOCK(rdmanyk_reset_lock);	/* rdmanyk_reset_closed, and the arming it guards */
static bool rdmanyk_reset_closed;

static void rdmanyk_reset_fn(struct work_struct *work)
{
	struct lcore_ctl *ctl = container_of(to_delayed_work(work), struct lcore_ctl, reset_work);
	unsigned int next = lcore_ctl_reset_step(ctl);

	if (next)
		lcore_env_reset_arm(ctl, next);
}

void lcore_env_reset_arm(struct lcore_ctl *ctl, unsigned int ms)
{
	spin_lock(&rdmanyk_reset_lock);
	if (!rdmanyk_reset_closed && rdmanyk_reset_wq)
		mod_delayed_work(rdmanyk_reset_wq, &ctl->reset_work, msecs_to_jiffies(ms));
	spin_unlock(&rdmanyk_reset_lock);
}

void lcore_kctl_init(struct lcore_ctl *ctl)
{
	INIT_DELAYED_WORK(&ctl->reset_work, rdmanyk_reset_fn);
}

/* never sleeps: a running step is waited for by rdmanyk_kctl_flush() */
void rdmanyk_kctl_cancel(struct lcore_ctl *ctl)
{
	cancel_delayed_work(&ctl->reset_work);
}

void rdmanyk_kctl_flush(void)
{
	if (rdmanyk_reset_wq)
		flush_workqueue(rdmanyk_reset_wq);
}

static void rdmanyk_reset_close_all(void)
{
	spin_lock(&rdmanyk_reset_lock);
	rdmanyk_reset_closed = true;
	spin_unlock(&rdmanyk_reset_lock);
}

/* ---- the software cable ------------------------------------------------------------- */

#define RDMANYK_SOFT_MAX	4		/* software cables: two positions each */
static struct soft_pos *rdmanyk_soft_pos[2 * RDMANYK_SOFT_MAX];
static void rdmanyk_soft_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(rdmanyk_soft_work, rdmanyk_soft_fn);

#ifdef RDMANY_TESTING
/*
 * soft_hold, testing builds only (make TESTING=1): bit i set, the software cable's position i sends nothing while
 * frames from the other end still arrive: a transmit side that stops moving with nothing deactivated, toward a live
 * peer, the stall the automatic reset's readings watch for (linkcore.c). Written at any time; a bit cleared lets the
 * held frames leave at once. Never in the plain build: it weakens the software cable on purpose, for one gate.
 * rdmanyk_soft_hold_lock: the positions it reaches exist (rdmanyk_soft_live) from the end of their set-up to the start of
 * their teardown.
 */
static unsigned int rdmanyk_soft_hold;
static DEFINE_MUTEX(rdmanyk_soft_hold_lock);
static bool rdmanyk_soft_live;

static void rdmanyk_soft_hold_apply(void)
{
	unsigned int i;

	for (i = 0; i < 2 * rdmanyk_soft; i++)
		if (rdmanyk_soft_pos[i])
			soft_set_hold(rdmanyk_soft_pos[i], (READ_ONCE(rdmanyk_soft_hold) >> i) & 1);
}

static int rdmanyk_soft_hold_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;

	if (kstrtouint(val, 0, &v))
		return -EINVAL;
	mutex_lock(&rdmanyk_soft_hold_lock);
	WRITE_ONCE(rdmanyk_soft_hold, v);
	if (rdmanyk_soft_live)
		rdmanyk_soft_hold_apply();
	mutex_unlock(&rdmanyk_soft_hold_lock);
	return 0;
}

static const struct kernel_param_ops rdmanyk_soft_hold_ops = {
	.set = rdmanyk_soft_hold_set,
	.get = param_get_uint,
};

module_param_cb(soft_hold, &rdmanyk_soft_hold_ops, &rdmanyk_soft_hold, 0644);
MODULE_PARM_DESC(soft_hold, "testing builds only: bit i set: the software cable's position i sends nothing while frames from the other end still arrive (a transmit side stopped toward a live peer, for the trial of the automatic reset's readings); a bit cleared lets its frames leave");
MODULE_INFO(testing, "RDMANY_TESTING: test-only switches (soft_hold, devname_by_order, devname_test); not for a host that serves users");

static void rdmanyk_soft_hold_live(bool live)
{
	mutex_lock(&rdmanyk_soft_hold_lock);
	rdmanyk_soft_live = live;
	if (live)
		rdmanyk_soft_hold_apply();
	mutex_unlock(&rdmanyk_soft_hold_lock);
}
#else
static void rdmanyk_soft_hold_live(bool live)
{
}
#endif

static void rdmanyk_soft_fn(struct work_struct *work)
{
	bool busy = false;
	unsigned int i;

	for (i = 0; i < 2 * rdmanyk_soft; i += 2) {
		soft_pump(rdmanyk_soft_pos[i]);
		busy |= soft_busy(rdmanyk_soft_pos[i]);
	}
	/* a process that drives its rings itself rings no bell here: look again soon while a ring runs */
	if (busy)
		schedule_delayed_work(&rdmanyk_soft_work, 1);
}

void soft_env_kick(struct soft_pos *sp)
{
	mod_delayed_work(system_wq, &rdmanyk_soft_work, 0);
}

/* the fake controller's unbind (hw_soft.c): the position ends as at hw_tb.c's unbind */
void soft_env_unbind(struct soft_pos *sp)
{
	rdmanyk_ibdev_del(&sp->pos);
	lcore_kpos_stop(&sp->pos);
	lcore_pos_destroy(&sp->pos);
}

/* the fake controller's bind: the position comes back as hw_tb.c's rescan brings one back */
int soft_env_bind(struct soft_pos *sp)
{
	mutex_lock(&sp->pos.lock);
	sp->pos.dead = false;
	mutex_unlock(&sp->pos.lock);
	lcore_pos_attach(&sp->pos, &sp->ctl);
	return rdmanyk_ibdev_add(&sp->pos);
}

static void rdmanyk_soft_exit(void)
{
	unsigned int i;

	rdmanyk_soft_hold_live(false);	/* (testing builds) soft_hold reaches no position from here on */
	/* no reset step runs on a software cable from here on (the arming was closed before) */
	for (i = 0; i < 2 * RDMANYK_SOFT_MAX; i++)
		if (rdmanyk_soft_pos[i])
			rdmanyk_kctl_cancel(&rdmanyk_soft_pos[i]->ctl);
	rdmanyk_kctl_flush();
	for (i = 0; i < 2 * RDMANYK_SOFT_MAX; i++) {
		if (!rdmanyk_soft_pos[i])
			continue;
		rdmanyk_ibdev_del(&rdmanyk_soft_pos[i]->pos);
		lcore_kpos_stop(&rdmanyk_soft_pos[i]->pos);
		lcore_pos_destroy(&rdmanyk_soft_pos[i]->pos);
	}
	cancel_delayed_work_sync(&rdmanyk_soft_work);
	for (i = 0; i < 2 * RDMANYK_SOFT_MAX; i++) {
		kfree(rdmanyk_soft_pos[i]);
		rdmanyk_soft_pos[i] = NULL;
	}
}

static int rdmanyk_soft_init(void)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < 2 * rdmanyk_soft; i++) {
		rdmanyk_soft_pos[i] = kzalloc(sizeof(*rdmanyk_soft_pos[i]), GFP_KERNEL);
		if (!rdmanyk_soft_pos[i]) {
			while (i--) {
				kfree(rdmanyk_soft_pos[i]);
				rdmanyk_soft_pos[i] = NULL;
			}
			return -ENOMEM;
		}
	}
	for (i = 0; i < 2 * rdmanyk_soft; i++) {
		soft_pos_setup(rdmanyk_soft_pos[i], rdmanyk_soft_pos[i ^ 1], 1000 + i);
		rdmanyk_kpos_init(&rdmanyk_soft_pos[i]->pos);
		lcore_kctl_init(&rdmanyk_soft_pos[i]->ctl);
		/* set by the parameter when given; else 0 by default (a software cable carries nothing) */
		rdmanyk_soft_pos[i]->pos.auto_reset = lcore_auto_reset < 0 ? 0 : lcore_auto_reset;
		rdmanyk_soft_pos[i]->pos.auto_reset_set = lcore_auto_reset >= 0;
		rdmanyk_soft_pos[i]->pos.present = true;
		/* a drained lane is kept, so that parking, the sink and adoption can be tried here */
		rdmanyk_soft_pos[i]->pos.keep_paths = true;
		/* an end that may not send first: it listens until the other end's frame has come */
		if (rdmanyk_soft_listen & (1u << i))
			rdmanyk_soft_pos[i]->pos.send_first = false;
		/* an end that may not be deactivated over pending frames: a lane its peer left waits */
		rdmanyk_soft_pos[i]->pos.drop_pending = ((unsigned int)rdmanyk_soft_drop_pending >> i) & 1;
		/* an end that never enables a lost lane's paths again */
		rdmanyk_soft_pos[i]->pos.revive = ((unsigned int)rdmanyk_soft_revive >> i) & 1;
		/* an end that behaves like a router with the stated fault */
		rdmanyk_soft_pos[i]->hazard = (rdmanyk_soft_hazard >> i) & 1;
		rdmanyk_soft_pos[i]->drop_no_path = !((rdmanyk_soft_queue >> i) & 1);
	}
	for (i = 0; i < 2 * rdmanyk_soft && !ret; i++)
		ret = rdmanyk_ibdev_add(&rdmanyk_soft_pos[i]->pos);
	if (ret)
		rdmanyk_soft_exit();
	else
		rdmanyk_soft_hold_live(true);	/* (testing builds) soft_hold as given at load, and its writes */
	return ret;
}

/* ==== RDMA device names (BEGIN rdmanyk_devname) ========================================================================
 *
 * Plain C, no kernel call: tests/rdmany/linkcore compiles the lines from this mark to the END mark in user space as they stand
 * (test_devname.c; its Makefile cuts them out of this file), so that the rule and its self-test run with no module
 * loaded.
 *
 * A Thunderbolt/USB4 position's RDMA device is named by where its cable sits, never by the order in which the peers
 * appeared since the load (which is what "rdmany%d", the RDMA core's lowest free number, gave before: on 2026-12-01 a
 * router whose peer was the only one at load became rdmany0, the other router's name):
 *   - the rank of its host interface: the index of its PCI function, in PCI order (domain, bus, slot, function), among
 *     the functions the driver "thunderbolt" matches by its table of PCI IDs when this module is loaded, bound to it
 *     or not (a function whose probe failed, or that root unbound, keeps its rank, and so do the ones after it); fixed
 *     until the module goes; the first RDMANYK_HI_MAX in PCI order are ranked. Without that table (the driver not found),
 *     the functions bound to the driver then (rdmanyk_hi_ranks());
 *   - its adapter: the first hop of its route (route & 0xff); a host cabled directly has a route of one hop;
 *   - rdmany<rank> for the host interface's lowest-numbered USB4 port (the devices usb4_port<adapter> the stock driver
 *     makes under its host router, read when a position of it is registered: rdmanyk_tb_devname_place()),
 *     rdmany<rank>_<adapter> for any other adapter, whichever is cabled, in whatever order. A host interface that shows
 *     no USB4 port then (a Thunderbolt 3 controller, say) has every position in the second form, so that none of its
 *     names can depend on order;
 *   - otherwise, rdmany<n> from RDMANYK_NAME_FALLBACK_FROM up, the first one free, with one kernel line naming the host
 *     interface, the route and why: for a host interface not ranked at load, or when the name is taken already (root
 *     renamed another device to it, say; or two hosts behind one device router's port, whose routes share their first
 *     hop: the second one seen falls back).
 * Ranks stop below RDMANYK_NAME_FALLBACK_FROM, so a fallback name is never a name by rank. The software cable keeps its
 * own names (soft_name: rdmanys<n> by default).
 */
#define RDMANYK_HI_MAX		16	/* host interfaces ranked at load: rdmany0 to rdmany15 */
#define RDMANYK_NAME_FALLBACK_FROM	16	/* the fallback names: rdmany16 and up */
#define RDMANYK_NAME_FALLBACK_TRIES	256

/* a host interface ranked at the module's load */
struct rdmanyk_hi {
	u32 domain;
	u16 bdf;			/* bus << 8 | slot << 3 | function */
	bool bound;			/* bound to the driver thunderbolt then (for the line at load only) */
};

enum { RDMANYK_NAME_PLAIN, RDMANYK_NAME_ADAPTER, RDMANYK_NAME_FALLBACK, RDMANYK_NAME_ORDER };

#ifdef RDMANY_TESTING
/*
 * devname_by_order, testing builds only: the names by order of before ("rdmany%d", the RDMA core's lowest free
 * number), for the self-test's run that must fail ("both-orders"). Never in the plain build.
 */
static bool rdmanyk_devname_by_order;
#endif

/*
 * Whether a PCI function is ranked: one the driver thunderbolt's table matches, bound or not, when the table could be
 * had (have_table); otherwise one bound to the driver.
 */
static bool rdmanyk_hi_ranks(bool have_table, bool matched, bool bound)
{
	return have_table ? matched : bound;
}

static int rdmanyk_hi_cmp(const struct rdmanyk_hi *a, const struct rdmanyk_hi *b)
{
	if (a->domain != b->domain)
		return a->domain < b->domain ? -1 : 1;
	return a->bdf == b->bdf ? 0 : a->bdf < b->bdf ? -1 : 1;
}

/*
 * hi joins list (*n entries in PCI order, max at most) at its place in PCI order. A full list drops its last entry in
 * PCI order (hi itself, if it comes last), so that it holds the lowest max ones whatever the order of probing.
 */
static void rdmanyk_hi_insert(struct rdmanyk_hi *list, unsigned int *n, unsigned int max, const struct rdmanyk_hi *hi)
{
	unsigned int i, j;

	for (i = 0; i < *n && rdmanyk_hi_cmp(&list[i], hi) < 0; i++)
		;
	if (i == max || (i < *n && !rdmanyk_hi_cmp(&list[i], hi)))
		return;			/* the last of a full list, or there already */
	j = *n < max ? (*n)++ : max - 1;
	for (; j > i; j--)
		list[j] = list[j - 1];
	list[i] = *hi;
}

/* ports: bit a set for each usb4_port<a> a host interface shows; the lowest such adapter, or -1: none */
static int rdmanyk_ports_low(u64 ports)
{
	int a;

	for (a = 0; a < 64; a++)
		if ((ports >> a) & 1)
			return a;
	return -1;
}

/* a host interface's PCI address, as pci_name() writes it */
static void rdmanyk_hi_name(char *buf, size_t len, u32 domain, u16 bdf)
{
	snprintf(buf, len, "%04x:%02x:%02x.%u", domain, (unsigned int)(bdf >> 8), (unsigned int)((bdf >> 3) & 0x1f),
		 (unsigned int)(bdf & 7));
}

/*
 * The name of the position at host interface (domain, bdf) toward the peer at route, by the rule above. list: the
 * host interfaces ranked at load, n of them, in PCI order; ports: the USB4 ports the host interface shows now (bit a:
 * usb4_port<a>). RDMANYK_NAME_PLAIN and RDMANYK_NAME_ADAPTER: the name, in name; RDMANYK_NAME_ORDER (testing builds,
 * devname_by_order): the RDMA core's format, in name; RDMANYK_NAME_FALLBACK: why there is no name by rank and adapter, in
 * why.
 */
static int rdmanyk_devname(const struct rdmanyk_hi *list, unsigned int n, u32 domain, u16 bdf, u64 ports, u64 route,
		       char *name, size_t len, char *why, size_t wlen)
{
	unsigned int rank, adapter = route & 0xff;
	int low;

#ifdef RDMANY_TESTING
	if (READ_ONCE(rdmanyk_devname_by_order)) {
		snprintf(name, len, "rdmany%%d");
		return RDMANYK_NAME_ORDER;
	}
#endif
	for (rank = 0; rank < n && (list[rank].domain != domain || list[rank].bdf != bdf); rank++)
		;
	if (rank == n) {
		snprintf(why, wlen,
			 "no name by rank and adapter: its host interface was not among the %u ranked at the module's load (the PCI functions the driver thunderbolt matched then, the first %u in PCI order)",
			 n, RDMANYK_HI_MAX);
		return RDMANYK_NAME_FALLBACK;
	}
	if (!adapter || adapter > 63) {
		snprintf(why, wlen, "no name by rank and adapter: its route's first hop, %u, is no adapter", adapter);
		return RDMANYK_NAME_FALLBACK;
	}
	low = rdmanyk_ports_low(ports);
	if (low == (int)adapter) {
		snprintf(name, len, "rdmany%u", rank);
		return RDMANYK_NAME_PLAIN;
	}
	snprintf(name, len, "rdmany%u_%u", rank, adapter);
	return RDMANYK_NAME_ADAPTER;
}

/*
 * Registers the position at host interface (domain, bdf), named hi_name, showing the USB4 ports ports, toward the
 * peer at route under its name. reg(ctx, name) registers the device under name and returns 0, -ENFILE when the name is taken (as the RDMA core's
 * assign_name() answers, before any other step of the registration, so that another name may be tried on the same
 * device), or another error, returned as it is. With no name by rank and adapter, or that name taken: rdmany<k> from
 * RDMANYK_NAME_FALLBACK_FROM up, the first one free, and line says so (the host interface, the route, why, the name) for
 * the caller to print; otherwise line is left empty.
 */
static int rdmanyk_devname_place(const struct rdmanyk_hi *list, unsigned int n, u32 domain, u16 bdf, u64 ports,
			     const char *hi_name, u64 route, int (*reg)(void *ctx, const char *name), void *ctx,
			     char *line, size_t llen)
{
	char name[32], why[224];
	unsigned int k;
	int kind, ret;

	line[0] = '\0';
	kind = rdmanyk_devname(list, n, domain, bdf, ports, route, name, sizeof(name), why, sizeof(why));
	if (kind != RDMANYK_NAME_FALLBACK) {
		ret = reg(ctx, name);
		if (ret != -ENFILE || kind == RDMANYK_NAME_ORDER)
			return ret;
		snprintf(why, sizeof(why), "its name by rank and adapter, %s, is taken", name);
	}
	ret = -ENFILE;
	for (k = RDMANYK_NAME_FALLBACK_FROM; k < RDMANYK_NAME_FALLBACK_FROM + RDMANYK_NAME_FALLBACK_TRIES && ret == -ENFILE; k++) {
		snprintf(name, sizeof(name), "rdmany%u", k);
		ret = reg(ctx, name);
	}
	if (ret)
		snprintf(line, llen, "%s, route %llx: %s; no fallback name could be registered either (%d at %s)",
			 hi_name, route, why, ret, name);
	else
		snprintf(line, llen, "%s, route %llx: %s; registered as %s, a fallback name", hi_name, route, why, name);
	return ret;
}

#ifdef RDMANY_TESTING
/*
 * ---- the names' self-test: fake host interfaces and cables, nothing registered ----
 * Run by the parameter devname_test of a testing build, and by tests/rdmany/linkcore/test_devname in user space.
 */
#define RDMANYK_DT_NAMES		24
#define RDMANYK_BDF(bus, slot, fn)	((u16)((bus) << 8 | (slot) << 3 | (fn)))

/* the RDMA core as the self-test sees it: the names taken, and its format's lowest free number */
struct rdmanyk_dt_core {
	char taken[RDMANYK_DT_NAMES][16];
	unsigned int n;
	char last[16];			/* the name the last registration got */
};

/* one run: its output, its core, the last fallback line (one run at a time: the kernel holds the parameters' lock) */
struct rdmanyk_dt {
	char *out;
	size_t len, at;
	struct rdmanyk_dt_core core;
	char line[384];
};
static struct rdmanyk_dt rdmanyk_dt_state;

#define RDMANYK_DT_SAY(st, ...) do {								\
	size_t r_ = (st)->len - (st)->at;							\
	int w_ = snprintf((st)->out + (st)->at, r_, __VA_ARGS__);				\
	(st)->at += w_ < 0 ? 0 : (size_t)w_ < r_ ? (size_t)w_ : r_ - 1;			\
} while (0)

static bool rdmanyk_dt_taken(const struct rdmanyk_dt_core *c, const char *name)
{
	unsigned int i;

	for (i = 0; i < c->n; i++)
		if (!strcmp(c->taken[i], name))
			return true;
	return false;
}

static int rdmanyk_dt_reg(void *ctx, const char *name)
{
	struct rdmanyk_dt_core *c = ctx;
	char buf[16];
	unsigned int k = 0;

	if (c->n == RDMANYK_DT_NAMES)
		return -ENOMEM;
	if (!strcmp(name, "rdmany%d")) {
		/* the format: the lowest number free, as the core's alloc_name() gives it */
		do
			snprintf(buf, sizeof(buf), "rdmany%u", k++);
		while (rdmanyk_dt_taken(c, buf));
		name = buf;
	} else if (rdmanyk_dt_taken(c, name)) {
		return -ENFILE;
	}
	snprintf(c->taken[c->n++], sizeof(c->taken[0]), "%s", name);
	snprintf(c->last, sizeof(c->last), "%s", name);
	return 0;
}

/* the USB4 ports of the test's host interfaces, as they show when a position is registered */
#define RDMANYK_P2		(1ull << 2)			/* one, at adapter 2 (each router of a host with two) */
#define RDMANYK_P13		(1ull << 1 | 1ull << 3)		/* two, at adapters 1 and 3 (an Intel Thunderbolt 4 host router) */

/*
 * a position to register: where, the USB4 ports its host interface shows then, the name it must get, and a text its
 * fallback line must hold (NULL: no line)
 */
struct rdmanyk_dt_pos {
	u32 domain;
	u16 bdf;
	u64 ports;
	u64 route;
	const char *want;
	const char *line;
};

/* p registered on the core as it stands; its name is in st->core.last. False with a FAIL line. */
static bool rdmanyk_dt_place(struct rdmanyk_dt *st, const char *cs, const struct rdmanyk_hi *list, unsigned int n,
			 const struct rdmanyk_dt_pos *p)
{
	char hn[20];
	int ret;

	rdmanyk_hi_name(hn, sizeof(hn), p->domain, p->bdf);
	ret = rdmanyk_devname_place(list, n, p->domain, p->bdf, p->ports, hn, p->route, rdmanyk_dt_reg, &st->core, st->line,
				sizeof(st->line));
	if (ret) {
		RDMANYK_DT_SAY(st, "FAIL %s: %s route %llx: not registered (%d)\n", cs, hn, p->route, ret);
		return false;
	}
	if (!p->line && st->line[0]) {
		RDMANYK_DT_SAY(st, "FAIL %s: %s route %llx is %s with a fallback line: %s\n", cs, hn, p->route,
			   st->core.last, st->line);
		return false;
	}
	if (p->line && !strstr(st->line, p->line)) {
		RDMANYK_DT_SAY(st, "FAIL %s: %s route %llx is %s; its fallback line does not say \"%s\": \"%s\"\n", cs, hn,
			   p->route, st->core.last, p->line, st->line);
		return false;
	}
	if (strcmp(st->core.last, p->want)) {
		RDMANYK_DT_SAY(st, "FAIL %s: %s route %llx is %s, not %s\n", cs, hn, p->route, st->core.last, p->want);
		return false;
	}
	return true;
}

/* p registered on a fresh core */
static bool rdmanyk_dt_alone(struct rdmanyk_dt *st, const char *cs, const struct rdmanyk_hi *list, unsigned int n,
			 const struct rdmanyk_dt_pos *p)
{
	memset(&st->core, 0, sizeof(st->core));
	return rdmanyk_dt_place(st, cs, list, n, p);
}

/*
 * p[0] and p[1] seen in both orders, each order on a fresh core: each must get the same name both times (else "the
 * names follow the order of cabling", the reason of the run that must fail), and that name must be its want.
 */
static bool rdmanyk_dt_orders(struct rdmanyk_dt *st, const char *cs, const struct rdmanyk_hi *list, unsigned int n,
			  const struct rdmanyk_dt_pos *p)
{
	char got[2][2][16], hn[20];
	unsigned int o, k, i;
	int ret;

	for (o = 0; o < 2; o++) {
		memset(&st->core, 0, sizeof(st->core));
		for (k = 0; k < 2; k++) {
			i = o ? 1 - k : k;
			rdmanyk_hi_name(hn, sizeof(hn), p[i].domain, p[i].bdf);
			ret = rdmanyk_devname_place(list, n, p[i].domain, p[i].bdf, p[i].ports, hn, p[i].route, rdmanyk_dt_reg,
						&st->core, st->line, sizeof(st->line));
			if (ret || st->line[0]) {
				RDMANYK_DT_SAY(st, "FAIL %s: %s route %llx: %d, %s\n", cs, hn, p[i].route, ret,
					   st->line[0] ? st->line : "not registered");
				return false;
			}
			snprintf(got[o][i], sizeof(got[o][i]), "%s", st->core.last);
		}
	}
	/* order 0 sees p[0] first, order 1 sees p[1] first */
	for (i = 0; i < 2; i++) {
		rdmanyk_hi_name(hn, sizeof(hn), p[i].domain, p[i].bdf);
		if (strcmp(got[0][i], got[1][i])) {
			RDMANYK_DT_SAY(st,
				   "FAIL %s: %s adapter %u is %s with its peer seen first and %s with its peer seen second: the names follow the order of cabling\n",
				   cs, hn, (unsigned int)(p[i].route & 0xff), got[i][i], got[1 - i][i]);
			return false;
		}
		if (strcmp(got[0][i], p[i].want)) {
			RDMANYK_DT_SAY(st, "FAIL %s: %s adapter %u is %s in both orders, not %s\n", cs, hn,
				   (unsigned int)(p[i].route & 0xff), got[0][i], p[i].want);
			return false;
		}
	}
	return true;
}

/* a host with two host interfaces, c7:00.5 and c7:00.6, ranked at load */
static const struct rdmanyk_hi rdmanyk_dt_two_routers[] = {
	{ 0, RDMANYK_BDF(0xc7, 0, 5), true },
	{ 0, RDMANYK_BDF(0xc7, 0, 6), true },
};

/* one host interface, c7:00.5 */
static const struct rdmanyk_hi rdmanyk_dt_one_hi[] = {
	{ 0, RDMANYK_BDF(0xc7, 0, 5), true },
};

/* two adapters of one host interface, cabled in both orders: the same two names */
static bool rdmanyk_dt_both_orders(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos p[] = {
		{ 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P13, 0x1, "rdmany0", NULL },
		{ 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P13, 0x3, "rdmany0_3", NULL },
	};

	if (!rdmanyk_dt_orders(st, "both-orders", rdmanyk_dt_one_hi, 1, p))
		return false;
	RDMANYK_DT_SAY(st, "ok   both-orders: 0000:c7:00.5 adapter 1 is rdmany0 and adapter 3 rdmany0_3, in both orders\n");
	return true;
}

/* a host's two routers, their peers seen in both orders: router 0 rdmany0, router 1 rdmany1 */
static bool rdmanyk_dt_both_hosts_orders(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos p[] = {
		{ 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P2, 0x2, "rdmany0", NULL },
		{ 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany1", NULL },
	};

	if (!rdmanyk_dt_orders(st, "both-hosts-orders", rdmanyk_dt_two_routers, 2, p))
		return false;
	RDMANYK_DT_SAY(st, "ok   both-hosts-orders: 0000:c7:00.5 is rdmany0 and 0000:c7:00.6 rdmany1, in both orders\n");
	return true;
}

/* one adapter cabled alone: its name is the one it has beside the others, never the plain one taken by order */
static bool rdmanyk_dt_one_adapter(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos p3 = { 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P13, 0x3, "rdmany0_3", NULL };
	static const struct rdmanyk_dt_pos p1 = { 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P13, 0x1, "rdmany0", NULL };
	/* 2026-12-01 19:30 UTC: router 1's peer alone at load became rdmany0 */
	static const struct rdmanyk_dt_pos r1 = { 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany1", NULL };

	if (!rdmanyk_dt_alone(st, "one-adapter", rdmanyk_dt_one_hi, 1, &p3) ||
	    !rdmanyk_dt_alone(st, "one-adapter", rdmanyk_dt_one_hi, 1, &p1) ||
	    !rdmanyk_dt_alone(st, "one-adapter", rdmanyk_dt_two_routers, 2, &r1))
		return false;
	RDMANYK_DT_SAY(st, "ok   one-adapter: adapter 3 alone is rdmany0_3, adapter 1 alone rdmany0; 0000:c7:00.6 alone rdmany1\n");
	return true;
}

/* a host interface that shows no USB4 port: every position rdmany<rank>_<adapter>, whatever the order */
static bool rdmanyk_dt_no_ports(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos p[] = {
		{ 0, RDMANYK_BDF(0xc7, 0, 5), 0, 0x1, "rdmany0_1", NULL },
		{ 0, RDMANYK_BDF(0xc7, 0, 5), 0, 0x3, "rdmany0_3", NULL },
	};

	if (!rdmanyk_dt_orders(st, "no-usb4-ports", rdmanyk_dt_one_hi, 1, p) ||
	    !rdmanyk_dt_alone(st, "no-usb4-ports", rdmanyk_dt_one_hi, 1, &p[0]))
		return false;
	RDMANYK_DT_SAY(st, "ok   no-usb4-ports: adapter 1 is rdmany0_1 and adapter 3 rdmany0_3, in both orders and alone\n");
	return true;
}

/*
 * The ranks are known at load, the USB4 ports only when a position is registered: a host's router 1, whose
 * usb4_port2 a reading at load could miss, is rdmany1 at its first position, the ports read then; read as none, it
 * would be rdmany1_2.
 */
static bool rdmanyk_dt_ports_at_first(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos first = { 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany1", NULL };
	static const struct rdmanyk_dt_pos none = { 0, RDMANYK_BDF(0xc7, 0, 6), 0, 0x2, "rdmany1_2", NULL };

	if (!rdmanyk_dt_alone(st, "ports-at-first-position", rdmanyk_dt_two_routers, 2, &first) ||
	    !rdmanyk_dt_alone(st, "ports-at-first-position", rdmanyk_dt_two_routers, 2, &none))
		return false;
	RDMANYK_DT_SAY(st, "ok   ports-at-first-position: ranks from the load with no ports; 0000:c7:00.6 showing usb4_port2 at its first position is rdmany1 (rdmany1_2 if it showed none)\n");
	return true;
}

/* a PCI function as the load finds it: whether the driver thunderbolt's table matches it, and is bound to it */
struct rdmanyk_dt_fn {
	u32 domain;
	u16 bdf;
	bool matched, bound;
};

/*
 * A matched function not bound at load keeps its rank, and the next one keeps its own: a host's router 0 unbound at
 * load (a failed probe, or root's unbind), router 1 still rdmany1, router 0 rdmany0 once bound and cabled. Without the
 * driver's table (the rule of the bound functions), router 1 is rdmany0 and router 0 falls back.
 */
static bool rdmanyk_dt_unbound_at_load(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_fn fns[] = {
		{ 0, RDMANYK_BDF(0xc7, 0, 6), true, true },
		{ 0, RDMANYK_BDF(0x00, 0x14, 0), false, false },	/* a USB host the table does not match: never ranked */
		{ 0, RDMANYK_BDF(0xc7, 0, 5), true, false },
	};
	static const struct rdmanyk_dt_pos r1 = { 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany1", NULL };
	static const struct rdmanyk_dt_pos r0 = { 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P2, 0x2, "rdmany0", NULL };
	/* without the table */
	static const struct rdmanyk_dt_pos r1_nt = { 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany0", NULL };
	static const struct rdmanyk_dt_pos r0_nt = { 0, RDMANYK_BDF(0xc7, 0, 5), RDMANYK_P2, 0x2, "rdmany16",
		"0000:c7:00.5, route 2: no name by rank and adapter: its host interface was not among the 1 ranked" };
	struct rdmanyk_hi list[RDMANYK_HI_MAX], hi;
	unsigned int n, i, t;

	for (t = 0; t < 2; t++) {
		n = 0;
		for (i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
			if (!rdmanyk_hi_ranks(t == 0, fns[i].matched, fns[i].bound))
				continue;
			hi.domain = fns[i].domain;
			hi.bdf = fns[i].bdf;
			hi.bound = fns[i].bound;
			rdmanyk_hi_insert(list, &n, RDMANYK_HI_MAX, &hi);
		}
		memset(&st->core, 0, sizeof(st->core));
		if (t == 0) {
			if (!rdmanyk_dt_place(st, "unbound-at-load", list, n, &r1) ||
			    !rdmanyk_dt_place(st, "unbound-at-load", list, n, &r0))
				return false;
		} else if (!rdmanyk_dt_place(st, "unbound-at-load (no table)", list, n, &r1_nt) ||
			   !rdmanyk_dt_place(st, "unbound-at-load (no table)", list, n, &r0_nt)) {
			return false;
		}
	}
	RDMANYK_DT_SAY(st, "ok   unbound-at-load: 0000:c7:00.5 matched and unbound at load keeps rank 0, 0000:c7:00.6 is rdmany1, 0000:c7:00.5 rdmany0 once cabled; without the driver's table: 0000:c7:00.6 rdmany0, 0000:c7:00.5 rdmany16 with its line\n");
	return true;
}

/* a host interface not ranked at load, and a name taken: the fallback from rdmany16, with its line */
static bool rdmanyk_dt_not_in_list(struct rdmanyk_dt *st)
{
	static const struct rdmanyk_dt_pos u1 = { 0, RDMANYK_BDF(0xc7, 0, 7), RDMANYK_P2, 0x2, "rdmany16",
		"0000:c7:00.7, route 2: no name by rank and adapter: its host interface was not among the 2 ranked" };
	static const struct rdmanyk_dt_pos u2 = { 0, RDMANYK_BDF(0xc8, 0, 5), RDMANYK_P2, 0x2, "rdmany17",
		"0000:c8:00.5, route 2: no name by rank and adapter" };
	static const struct rdmanyk_dt_pos taken = { 0, RDMANYK_BDF(0xc7, 0, 6), RDMANYK_P2, 0x2, "rdmany16",
		"0000:c7:00.6, route 2: its name by rank and adapter, rdmany1, is taken; registered as rdmany16" };

	/* the second unranked host interface after the first, on one core */
	if (!rdmanyk_dt_alone(st, "not-in-list", rdmanyk_dt_two_routers, 2, &u1) ||
	    !rdmanyk_dt_place(st, "not-in-list", rdmanyk_dt_two_routers, 2, &u2))
		return false;
	/* root renamed another device rdmany1 before router 1's peer came */
	memset(&st->core, 0, sizeof(st->core));
	rdmanyk_dt_reg(&st->core, "rdmany1");
	if (!rdmanyk_dt_place(st, "not-in-list", rdmanyk_dt_two_routers, 2, &taken))
		return false;
	RDMANYK_DT_SAY(st, "ok   not-in-list: 0000:c7:00.7 rdmany16 then 0000:c8:00.5 rdmany17, each with its line; rdmany1 taken: 0000:c7:00.6 rdmany16, with its line\n");
	return true;
}

/* ranks in PCI order whatever the order of probing, and the first RDMANYK_HI_MAX only */
static bool rdmanyk_dt_pci_order(struct rdmanyk_dt *st)
{
	/* as probed; their ranks in PCI order: 0000:00:0d.3 0, 0000:c7:00.5 1, 0000:c7:00.6 2, 0001:00:0d.2 3 */
	static const struct rdmanyk_hi his[4] = {
		{ 1, RDMANYK_BDF(0x00, 0x0d, 2), true },
		{ 0, RDMANYK_BDF(0xc7, 0, 6), true },
		{ 0, RDMANYK_BDF(0x00, 0x0d, 3), true },
		{ 0, RDMANYK_BDF(0xc7, 0, 5), true },
	};
	static const char *const want[4] = { "rdmany3", "rdmany2", "rdmany0", "rdmany1" };
	struct rdmanyk_hi list[RDMANYK_HI_MAX], hi;
	struct rdmanyk_dt_pos p = { 0, 0, RDMANYK_P2, 0x2, NULL, NULL };
	unsigned int perm, n, i, j, q, left[4], nleft;
	char w[16];

	for (perm = 0; perm < 24; perm++) {
		for (i = 0; i < 4; i++)
			left[i] = i;
		nleft = 4;
		n = 0;
		for (q = perm, i = 0; i < 4; i++) {
			j = q % nleft;
			q /= nleft;
			rdmanyk_hi_insert(list, &n, RDMANYK_HI_MAX, &his[left[j]]);
			left[j] = left[--nleft];
		}
		for (i = 0; i < 4; i++) {
			p.domain = his[i].domain;
			p.bdf = his[i].bdf;
			p.want = want[i];
			if (!rdmanyk_dt_alone(st, "pci-order", list, n, &p)) {
				RDMANYK_DT_SAY(st, "     (probing order %u of 24)\n", perm);
				return false;
			}
		}
	}
	/* 18 host interfaces, 0000:01:00.0 to 0000:12:00.0, probed from the last: buses 1 to 16 ranked 0 to 15 */
	n = 0;
	for (i = 18; i > 0; i--) {
		hi.domain = 0;
		hi.bdf = RDMANYK_BDF(i, 0, 0);
		hi.bound = true;
		rdmanyk_hi_insert(list, &n, RDMANYK_HI_MAX, &hi);
	}
	memset(&st->core, 0, sizeof(st->core));
	for (i = 1; i <= 18; i++) {
		snprintf(w, sizeof(w), "rdmany%u", i <= RDMANYK_HI_MAX ? i - 1 : RDMANYK_NAME_FALLBACK_FROM + i - 1 - RDMANYK_HI_MAX);
		p.domain = 0;
		p.bdf = RDMANYK_BDF(i, 0, 0);
		p.want = w;
		p.line = i <= RDMANYK_HI_MAX ? NULL : "no name by rank and adapter: its host interface was not among the 16 ranked";
		if (!rdmanyk_dt_place(st, "pci-order", list, n, &p))
			return false;
	}
	RDMANYK_DT_SAY(st, "ok   pci-order: 4 host interfaces in all 24 probing orders ranked in PCI order; of 18, the first 16 ranked and the 17th and 18th rdmany16 and rdmany17 with their lines\n");
	return true;
}

static const struct {
	const char *name;
	bool (*run)(struct rdmanyk_dt *st);
} rdmanyk_dt_cases[] = {
	{ "both-orders", rdmanyk_dt_both_orders },
	{ "both-hosts-orders", rdmanyk_dt_both_hosts_orders },
	{ "one-adapter", rdmanyk_dt_one_adapter },
	{ "no-usb4-ports", rdmanyk_dt_no_ports },
	{ "ports-at-first-position", rdmanyk_dt_ports_at_first },
	{ "unbound-at-load", rdmanyk_dt_unbound_at_load },
	{ "not-in-list", rdmanyk_dt_not_in_list },
	{ "pci-order", rdmanyk_dt_pci_order },
};

/* runs the case named only ("all": every one), one line each into out (len > 0); returns how many failed */
static unsigned int rdmanyk_devname_selftest(const char *only, char *out, size_t len)
{
	struct rdmanyk_dt *st = &rdmanyk_dt_state;
	unsigned int i, ran = 0, failed = 0;

	st->out = out;
	st->len = len;
	st->at = 0;
	out[0] = '\0';
	for (i = 0; i < sizeof(rdmanyk_dt_cases) / sizeof(rdmanyk_dt_cases[0]); i++) {
		if (strcmp(only, "all") && strcmp(only, rdmanyk_dt_cases[i].name))
			continue;
		ran++;
		if (!rdmanyk_dt_cases[i].run(st))
			failed++;
	}
	if (!ran) {
		RDMANYK_DT_SAY(st, "FAIL no case named %s\n", only);
		return 1;
	}
	RDMANYK_DT_SAY(st, "devname: %u of %u cases passed%s\n", ran - failed, ran,
		   READ_ONCE(rdmanyk_devname_by_order) ? " (devname_by_order: names by order, as before)" : "");
	return failed;
}
#endif /* RDMANY_TESTING */
/* ==== END rdmanyk_devname ============================================================================================ */

/* ==== identifiers (BEGIN rdmanyk_ids) ==================================================================================
 *
 * Plain C, no kernel call but get_random_bytes(): tests/rdmany/linkcore compiles the lines from this mark to the END mark in
 * user space as they stand (test_ids.c; its Makefile cuts them out of this file, after rdmanyk_devname's), with its own
 * get_random_bytes().
 *
 * Nothing of a cable's key in any identifier. The host value is 64 random bits drawn once at the module's load, never
 * 0 (rdmanyk_ids_load()): no machine identifier, no domain UUID. Each device's identifiers come from it:
 *   - GID 0, fe80::<the host value>, and the system image GUID are the host value itself: the same on every device of
 *     the host for the load, the software cable's included (the provider's glue takes entry 0 for the host; NCCL and
 *     RCCL take one system image GUID for one NIC);
 *   - GID 1, a synthetic IPv4-mapped address, ::ffff:169.254.x.y, until root designates one: the host value mixed
 *     with the position's index;
 *   - the node GUID: the host value with its low 16 bits set to the device's code (rdmanyk_ids_node_guid()), from its
 *     registered name (rdmany<rank> and rdmany<rank>_<adapter>: its host interface's rank and its adapter; rdmany<k>,
 *     the fallback from RDMANYK_NAME_FALLBACK_FROM up: k) or, on the software cable, from its position. The same for a
 *     name throughout a load, different for any two devices, never 0.
 * Before, the host value was FNV-1a of the DMI product UUID, a stable machine fingerprint, or, without one, of the
 * position's local domain UUID, half the cable's key, which the libfabric plug-in's set-up messages carry in clear;
 * the node GUID was FNV-1a of the local domain UUID.
 */
#define RDMANYK_IDS_CODE_RANK	0x8000	/* | rank << 6 | adapter (0 for rdmany<rank>, one per rank) */
#define RDMANYK_IDS_CODE_FALLBACK	0x4000	/* | k, for rdmany<k> */
#define RDMANYK_IDS_CODE_SOFT	0x2000	/* | the software position's index (1000 + i) & 0x1fff */
#define RDMANYK_IDS_CODE_INDEX	0x1000	/* | the position's index & 0xfff: a name of no form above (devname_by_order) */

#ifdef RDMANY_TESTING
/*
 * ids_by_uuid, testing builds only: a position's GIDs and node GUID from FNV-1a of its local domain UUID again, as
 * before; for the model's run that must fail (test_ids --by-uuid uuid), which sets it: the module has no parameter for
 * it. Never in the plain build.
 */
static bool rdmanyk_ids_by_uuid;
#endif

/* the host value of this load (rdmanyk_ids_load()) */
static u64 rdmanyk_host;

/* 64 random bits, never 0, and never putting the engine's synthetic GID markers in bytes 9..10 */
static u64 rdmanyk_ids_draw(void)
{
	u64 v = 0;
	u8 b[8];

	for (;;) {
		get_random_bytes(&v, sizeof(v));
		if (!v)
			continue;
		memcpy(b, &v, sizeof(b));
		if ((b[1] == 0x50 && b[2] == 0x58) || (b[1] == 0x52 && b[2] == 0x44))
			continue;
		return v;
	}
}

/* the module's load: the host value drawn */
static void rdmanyk_ids_load(void)
{
	rdmanyk_host = rdmanyk_ids_draw();
}

/* this host, the same on all its devices for the load: GID 0's interface identifier, the system image GUID */
u64 rdmanyk_host_id(void)
{
	return rdmanyk_host;
}

/* the host value a position's identifiers start from: the load's (testing builds, ids_by_uuid: FNV-1a of its local
 * domain UUID, which nothing else reads) */
static u64 rdmanyk_ids_base(const u8 *local_uuid)
{
#ifdef RDMANY_TESTING
	if (READ_ONCE(rdmanyk_ids_by_uuid)) {
		const u8 *p = local_uuid;
		u64 h = 0xcbf29ce484222325ull;	/* FNV-1a, as before */
		size_t len = 16;

		while (len--)
			h = (h ^ *p++) * 0x100000001b3ull;
		return h ? h : 1;
	}
#endif
	(void)local_uuid;
	return rdmanyk_host;
}

/* GID 0 and GID 1 (synthetic) of the position of index index, in the bytes of union ib_gid */
static void rdmanyk_ids_gids(unsigned int index, const u8 *local_uuid, u8 gid0[16], u8 gid1[16])
{
	u64 host = rdmanyk_ids_base(local_uuid);

	memset(gid0, 0, 16);
	memset(gid1, 0, 16);
	/* index 0: this host, the same on every device of the host */
	gid0[0] = 0xfe;
	gid0[1] = 0x80;
	memcpy(gid0 + 8, &host, 8);	/* as the interface identifier was stored: the value's own bytes */
	/* index 1: an IPv4-mapped address: synthetic until root designates one */
	gid1[10] = 0xff;
	gid1[11] = 0xff;
	host ^= (u64)(index + 1) * 0x9e3779b97f4a7c15ull;	/* per cable position */
	gid1[12] = 169;
	gid1[13] = 254;
	gid1[14] = host >> 8;
	gid1[15] = (host & 0xfe) | 1;
}

/* a Thunderbolt position's registered name's code (rdmanyk_devname()'s forms); 0: a name of no such form */
static unsigned int rdmanyk_ids_name_code(const char *name)
{
	unsigned int n = 0, a = 0, digits = 0;
	const char *p;

	if (strncmp(name, "rdmany", 6))
		return 0;
	for (p = name + 6; *p >= '0' && *p <= '9' && digits < 4; p++, digits++)
		n = n * 10 + (unsigned int)(*p - '0');
	if (!digits || (digits > 1 && name[6] == '0'))
		return 0;
	if (*p == '_') {
		for (p++, digits = 0; *p >= '0' && *p <= '9' && digits < 3; p++, digits++)
			a = a * 10 + (unsigned int)(*p - '0');
		if (!digits || *p || !a || a > 63 || n >= RDMANYK_HI_MAX)
			return 0;
		return RDMANYK_IDS_CODE_RANK | n << 6 | a;
	}
	if (*p)
		return 0;
	if (n < RDMANYK_HI_MAX)
		return RDMANYK_IDS_CODE_RANK | n << 6;
	if (n >= RDMANYK_NAME_FALLBACK_FROM && n < RDMANYK_NAME_FALLBACK_FROM + RDMANYK_NAME_FALLBACK_TRIES)
		return RDMANYK_IDS_CODE_FALLBACK | n;
	return 0;
}

/* The node GUID of a device: name, the Thunderbolt name it is registered under, or NULL for the software cable's
 * position; index, its position's. Unique per device, the same for a name throughout a load, never 0. */
static u64 rdmanyk_ids_node_guid(const char *name, unsigned int index, const u8 *local_uuid)
{
	unsigned int code = name ? rdmanyk_ids_name_code(name) : RDMANYK_IDS_CODE_SOFT | (index & 0x1fff);

#ifdef RDMANY_TESTING
	if (READ_ONCE(rdmanyk_ids_by_uuid))
		return rdmanyk_ids_base(local_uuid) ^ ((u64)(index + 1) << 56);	/* as before */
#endif
	if (!code)
		code = RDMANYK_IDS_CODE_INDEX | (index & 0xfff);
	return (rdmanyk_host & ~0xffffull) | code;
}
/* ==== END rdmanyk_ids ================================================================================================ */

/* a position's GID 0 and GID 1 (ibdev.c, rdmanyk_gids_init()) */
void rdmanyk_pos_gids(const struct lcore_pos *pos, u8 gid0[16], u8 gid1[16])
{
	rdmanyk_ids_gids(pos->index, pos->local_uuid, gid0, gid1);
}

/* a device's node GUID (ibdev.c, at its registration): name, its Thunderbolt name, or NULL on the software cable */
u64 rdmanyk_pos_node_guid(const struct lcore_pos *pos, const char *name)
{
	return rdmanyk_ids_node_guid(name, pos->index, pos->local_uuid);
}

/* the host interfaces ranked at load, in PCI order (rdmanyk_devname()): written by rdmanyk_init() before rdmanyk_tb_init() */
static struct rdmanyk_hi rdmanyk_his[RDMANYK_HI_MAX];
static unsigned int rdmanyk_nhis;

/*
 * The USB4 ports of a host interface, as the stock driver shows them below its PCI function: domain<D>, its host
 * router <D>-0 below it, and one device usb4_port<adapter> per USB4 port below that (for example:
 * 0000:c7:00.5/domain0/0-0/usb4_port2), into a u64 (bit a: usb4_port<a>). Driver-core calls and device names only,
 * nothing of the stock driver's own structures.
 */
static int rdmanyk_hi_port_fn(struct device *dev, void *data)
{
	u64 *ports = data;
	const char *s = dev_name(dev);
	unsigned int a;
	int end = 0;

	if (sscanf(s, "usb4_port%u%n", &a, &end) == 1 && end && !s[end] && a < 64)
		*ports |= 1ull << a;
	return 0;
}

struct rdmanyk_hi_walk {
	u64 *ports;
	unsigned int d;			/* the domain's number */
};

static int rdmanyk_hi_root_fn(struct device *dev, void *data)
{
	struct rdmanyk_hi_walk *w = data;
	char root[16];

	snprintf(root, sizeof(root), "%u-0", w->d);
	if (!strcmp(dev_name(dev), root))
		device_for_each_child(dev, w->ports, rdmanyk_hi_port_fn);
	return 0;
}

static int rdmanyk_hi_domain_fn(struct device *dev, void *data)
{
	struct rdmanyk_hi_walk w = { .ports = data };
	const char *s = dev_name(dev);
	int end = 0;

	if (sscanf(s, "domain%u%n", &w.d, &end) == 1 && end && !s[end])
		device_for_each_child(dev, &w, rdmanyk_hi_root_fn);
	return 0;
}

/*
 * At load: the host interfaces' ranks, one line each (their USB4 ports are read when a position is registered). The
 * driver thunderbolt's own table of PCI IDs says which functions are host interfaces, bound or not; the driver stays
 * registered while this module is loaded, which needs its symbols. IDs root adds through new_id are not in that table.
 */
static void rdmanyk_his_load(void)
{
	struct device_driver *drv = driver_find("thunderbolt", &pci_bus_type);
	const struct pci_device_id *ids = drv ? to_pci_driver(drv)->id_table : NULL;
	struct pci_dev *pdev = NULL;
	unsigned int seen = 0, i;
	char hn[20];

	if (!ids)
		pr_warn("rdmany_tb: the driver thunderbolt's table of PCI IDs cannot be had: host interfaces are ranked among the PCI functions bound to it now, and one not bound now moves the ranks after it\n");
	while ((pdev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, pdev))) {
		const struct device_driver *bd = READ_ONCE(pdev->dev.driver);
		struct rdmanyk_hi hi = {
			.domain = pci_domain_nr(pdev->bus),
			.bdf = PCI_DEVID(pdev->bus->number, pdev->devfn),
			.bound = drv ? (bd == drv) : (bd && !strcmp(bd->name, "thunderbolt")),
		};

		if (!rdmanyk_hi_ranks(ids != NULL, ids && pci_match_id(ids, pdev), hi.bound))
			continue;
		rdmanyk_hi_insert(rdmanyk_his, &rdmanyk_nhis, RDMANYK_HI_MAX, &hi);
		seen++;
	}
	for (i = 0; i < rdmanyk_nhis; i++) {
		rdmanyk_hi_name(hn, sizeof(hn), rdmanyk_his[i].domain, rdmanyk_his[i].bdf);
		pr_info("rdmany_tb: host interface %u is %s%s: its RDMA devices are rdmany%u at its lowest-numbered USB4 port and rdmany%u_<adapter> at the others\n",
			i, hn, rdmanyk_his[i].bound ? "" : " (not bound to the driver thunderbolt now; its rank is kept)", i, i);
	}
	if (seen > rdmanyk_nhis)
		pr_warn("rdmany_tb: %u host interfaces; the first %u in PCI order are ranked, and the others' positions take fallback names (rdmany%u and up)\n",
			seen, rdmanyk_nhis, RDMANYK_NAME_FALLBACK_FROM);
}

/* ibdev.c: a Thunderbolt position's RDMA device registered under its name (rdmanyk_devname_place()); a fallback, one line */
int rdmanyk_tb_devname_place(struct device *hi, u64 route, int (*reg)(void *ctx, const char *name), void *ctx)
{
	struct pci_dev *pdev = dev_is_pci(hi) ? to_pci_dev(hi) : NULL;
	char line[384];
	u64 ports = 0;
	int ret;

	/*
	 * Its host router's USB4 ports, read now. A position exists once a peer was seen there, and the stock driver adds
	 * all of the host router's port devices before it looks for peers (tb_start(): tb_switch_add() of the root, whose
	 * usb4_switch_add_ports() adds them in one loop, before tb_scan_switch()) and removes them all if one fails.
	 */
	device_for_each_child(hi, &ports, rdmanyk_hi_domain_fn);
	ret = rdmanyk_devname_place(rdmanyk_his, pdev ? rdmanyk_nhis : 0, pdev ? pci_domain_nr(pdev->bus) : 0,
				pdev ? PCI_DEVID(pdev->bus->number, pdev->devfn) : 0, ports, dev_name(hi), route, reg,
				ctx, line, sizeof(line));
	if (line[0])
		pr_warn("rdmany_tb: %s\n", line);
	return ret;
}

#ifdef RDMANY_TESTING
module_param_named(devname_by_order, rdmanyk_devname_by_order, bool, 0644);
MODULE_PARM_DESC(devname_by_order, "testing builds only: Y: Thunderbolt positions' RDMA devices are registered as rdmany%d again, the RDMA core's lowest free number, so by the order in which their peers appeared, as before the names by rank and adapter; devname_test's both-orders case then fails (its run that must fail)");

static char rdmanyk_devname_sel[32] = "all";

static int rdmanyk_devname_test_set(const char *val, const struct kernel_param *kp)
{
	size_t l = strcspn(val, "\n");

	if (!l || l >= sizeof(rdmanyk_devname_sel))
		return -EINVAL;
	memcpy(rdmanyk_devname_sel, val, l);
	rdmanyk_devname_sel[l] = '\0';
	return 0;
}

static int rdmanyk_devname_test_get(char *buf, const struct kernel_param *kp)
{
	rdmanyk_devname_selftest(rdmanyk_devname_sel, buf, PAGE_SIZE);
	return strlen(buf);
}

static const struct kernel_param_ops rdmanyk_devname_test_ops = {
	.set = rdmanyk_devname_test_set,
	.get = rdmanyk_devname_test_get,
};

module_param_cb(devname_test, &rdmanyk_devname_test_ops, NULL, 0644);
MODULE_PARM_DESC(devname_test, "testing builds only: read: the self-test of the RDMA device names on fake host interfaces and cables (nothing is registered), one line per case, ok or FAIL, and a count; write: the case a read runs (all, the default, or one case's name)");
#endif

static int __init rdmanyk_init(void)
{
	int ret = 0;

	if (rdmanyk_trust_default > 2 || rdmanyk_soft > RDMANYK_SOFT_MAX || lcore_auto_reset < -1 || lcore_auto_reset > 2 ||
	    lcore_tiebreak > 1)
		return -EINVAL;
	/* the host value, before any position is made (rdmanyk_ids) */
	rdmanyk_ids_load();
	rdmanyk_reset_wq = alloc_ordered_workqueue("rdmany_tb_reset", 0);
	if (!rdmanyk_reset_wq)
		return -ENOMEM;
	if (rdmanyk_soft) {
		const char *n = rdmanyk_soft_name && *rdmanyk_soft_name ? rdmanyk_soft_name : rdmanyk_tb ? "rdmanys" : "rdmany";
		size_t i, l = strlen(n);

		for (i = 0; i < l && ((n[i] >= 'a' && n[i] <= 'z') || (n[i] >= '0' && n[i] <= '9') || n[i] == '_'); i++)
			;
		if (!l || l > 16 || i != l) {
			pr_err("rdmany_tb: soft_name \"%s\": up to 16 of a-z, 0-9 and _\n", n);
			ret = -EINVAL;
		} else {
			snprintf(rdmanyk_soft_fmt, sizeof(rdmanyk_soft_fmt), "%s%%d", n);
			ret = rdmanyk_soft_init();
		}
	}
	if (!ret && rdmanyk_tb) {
		/* the ranks the RDMA devices' names go by, before the first position is made */
		rdmanyk_his_load();
		ret = rdmanyk_tb_init();
		if (ret && rdmanyk_soft)
			rdmanyk_soft_exit();
	}
	if (ret) {
		rdmanyk_reset_close_all();
		destroy_workqueue(rdmanyk_reset_wq);
		return ret;
	}
#ifdef RDMANY_TESTING
	pr_warn("rdmany_tb: the TESTING build (RDMANY_TESTING): test-only switches (soft_hold, devname_by_order, devname_test) are present; not for a host that serves users\n");
#endif
	pr_info("rdmany_tb %s loaded%s%s\n", RDMANY_TB_VERSION, rdmanyk_soft ? ", software cable" : "",
		rdmanyk_tb ? "" : ", host interfaces not looked at");
	/* one line naming the setting; the cheaper release acts at every level (linkcore.c, "the automatic reset", 1a) */
	if (lcore_auto_reset < 0)
		pr_info("rdmany_tb: auto_reset=auto: each position's automatic reset by what its router carries (2 on an AMD router with host-to-host links only, 0 with a device router, 0 elsewhere); before any reset, and at 0 too, a reading tears down the drained, quiet lanes nobody owns on that host interface\n");
	else if (!lcore_auto_reset)
		pr_info("rdmany_tb: auto_reset %s (no automatic reset); auto_reset=auto applies the rule by what the router carries, as does auto on an RDMA device's attribute auto_reset; at 0 a reading still tears down the drained, quiet lanes nobody owns on that host interface (this resets nothing)\n",
			rdmanyk_auto_reset_given ? "=0 at every position" : "0 by default");
	else
		pr_info("rdmany_tb: auto_reset=%d at every position; before any reset a reading tears down the drained, quiet lanes nobody owns on that host interface\n",
			lcore_auto_reset);
	return 0;
}

static void __exit rdmanyk_exit(void)
{
	/* first: no reset work is armed again; each back end then cancels and waits for its own */
	rdmanyk_reset_close_all();
	if (rdmanyk_tb)
		rdmanyk_tb_exit();
	if (rdmanyk_soft)
		rdmanyk_soft_exit();
	destroy_workqueue(rdmanyk_reset_wq);
	ida_destroy(&rdmanyk_lane_ids);
	pr_info("rdmany_tb unloaded\n");
}

module_init(rdmanyk_init);
module_exit(rdmanyk_exit);

MODULE_DESCRIPTION("rdma-anywhere: Thunderbolt/USB4 host-to-host links as RDMA devices");
MODULE_VERSION(RDMANY_TB_VERSION);
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: thunderbolt");
MODULE_IMPORT_NS("DMA_BUF");
