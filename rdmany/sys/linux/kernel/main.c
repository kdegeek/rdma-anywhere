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
#include <linux/dmi.h>
#include <linux/idr.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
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
MODULE_PARM_DESC(soft_name, "the software cable's device names, before their number: empty (the default) gives rdmanys when host interfaces are looked at (tb=1), so that a software cable sits beside the routers' rdmany0, rdmany1 without taking their names, and rdmany with tb=0, as before; otherwise up to 16 of a-z, 0-9 and _");

/* the format the software cable's devices are registered under (rdmanyk_soft_devname()), set at load */
static char rdmanyk_soft_fmt[24] = "rdmany%d";

const char *rdmanyk_soft_devname(void)
{
	return rdmanyk_soft_fmt;
}

static unsigned int rdmanyk_soft_listen;
module_param_named(soft_listen, rdmanyk_soft_listen, uint, 0444);
MODULE_PARM_DESC(soft_listen, "bit i set: the software cable's position i may not send a lane's first frame (as on an AMD router)");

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

unsigned int lcore_auto_reset;
module_param_named(auto_reset, lcore_auto_reset, uint, 0444);
MODULE_PARM_DESC(auto_reset, "the automatic reset of a host interface that this module's own readings find stuck (the stuck verdict, a stall beyond two credit syncs, frames that do not leave after a revival or after keep_one, a peer gone with frames pending and not found again while the control ring stands): the policy of each position when it is made, changed by root through its RDMA device's attribute auto_reset; the lowest of a host interface's positions applies. 0 (default): off; 1: asked for only (one kernel line and a uevent RDMANY_RESET_REQUEST=<PCI function> on the RDMA device); 2: run by the module (the stock driver unbound from the PCI function, the function's reset, the driver bound again), never while a process's pinned pages are under a descriptor, at most once per function per 10 minutes, and no attempt after a failed one until root clears the mark or the module is reloaded");

unsigned int lcore_lost_teardown_ms = 30000;
module_param_named(lost_teardown_ms, lcore_lost_teardown_ms, uint, 0644);
MODULE_PARM_DESC(lost_teardown_ms, "a lane whose peer went with frames pending is torn down if the peer has not come back after this many milliseconds, where the controller may be deactivated over pending frames (see drop_pending); 0: never (default 30000)");

static unsigned int rdmanyk_tb = 1;
module_param_named(tb, rdmanyk_tb, uint, 0444);
MODULE_PARM_DESC(tb, "0: do not look at the Thunderbolt/USB4 host interfaces (default 1)");

static DEFINE_IDA(rdmanyk_lane_ids);

/* 64 bits that stand for this HOST on every one of its devices (GID 0, the system image GUID): a hash
 * of the machine's own identifier where the firmware gives one. A Thunderbolt domain's identifier
 * would not do: a host with two host interfaces has two. */
static u64 rdmanyk_host;

u64 rdmanyk_hash(const void *data, size_t len)
{
	const u8 *p = data;
	u64 h = 0xcbf29ce484222325ull;	/* FNV-1a */

	while (len--)
		h = (h ^ *p++) * 0x100000001b3ull;
	return h ? h : 1;
}

u64 rdmanyk_host_id(const u8 *fallback_uuid)
{
	return rdmanyk_host ? rdmanyk_host : rdmanyk_hash(fallback_uuid, 16);
}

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

void rdmanyk_kpos_stop(struct lcore_pos *pos)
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
	rdmanyk_kpos_stop(&sp->pos);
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

	/* no reset step runs on a software cable from here on (the arming was closed before) */
	for (i = 0; i < 2 * RDMANYK_SOFT_MAX; i++)
		if (rdmanyk_soft_pos[i])
			rdmanyk_kctl_cancel(&rdmanyk_soft_pos[i]->ctl);
	rdmanyk_kctl_flush();
	for (i = 0; i < 2 * RDMANYK_SOFT_MAX; i++) {
		if (!rdmanyk_soft_pos[i])
			continue;
		rdmanyk_ibdev_del(&rdmanyk_soft_pos[i]->pos);
		rdmanyk_kpos_stop(&rdmanyk_soft_pos[i]->pos);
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
		rdmanyk_soft_pos[i]->pos.auto_reset = lcore_auto_reset;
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
	return ret;
}

static int __init rdmanyk_init(void)
{
	int ret = 0;

	const char *id = dmi_get_system_info(DMI_PRODUCT_UUID);

	if (rdmanyk_trust_default > 2 || rdmanyk_soft > RDMANYK_SOFT_MAX || lcore_auto_reset > 2)
		return -EINVAL;
	if (id && strlen(id) >= 8)
		rdmanyk_host = rdmanyk_hash(id, strlen(id));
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
		ret = rdmanyk_tb_init();
		if (ret && rdmanyk_soft)
			rdmanyk_soft_exit();
	}
	if (ret) {
		rdmanyk_reset_close_all();
		destroy_workqueue(rdmanyk_reset_wq);
		return ret;
	}
	pr_info("rdmany_tb %s loaded%s%s\n", RDMANY_TB_VERSION, rdmanyk_soft ? ", software cable" : "",
		rdmanyk_tb ? "" : ", host interfaces not looked at");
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
