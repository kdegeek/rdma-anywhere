// SPDX-License-Identifier: GPL-2.0-only
/*
 * hw_tb.c - rdmany_tb backend: the rings of a Thunderbolt/USB4 host interface
 * and the paths to the host at the other end of a cable (an XDomain peer),
 * through the stock driver's own exported calls.
 *
 * A position is (host interface, route of the peer). It is created the first
 * time a host is seen there and stays, with its RDMA device, when the cable
 * goes: its port follows the system's view of the cable.
 *
 * What does not change from the module this one replaces:
 *   - loading touches no ring and binds to nothing;
 *   - a lane takes two rings through tb_ring_alloc_*, so that the stock
 *     driver knows them and nobody else gets them, and two wire hop IDs on
 *     the peer's link, exactly the ones asked;
 *   - the stock ring code never works on these rings: no frame is queued
 *     through it, no descriptor carries the interrupt bit;
 *   - the host interface is kept powered while a lane exists.
 *
 * Register layout of a PCI host interface (USB4 specification, chapter 12):
 * 16 bytes per ring, index word at +8 with the transmit producer in bits
 * 31:16 and the receive consumer in bits 15:0; the other half is the
 * controller's and ignores writes.
 *
 * Only symbols exported by thunderbolt.ko and the core kernel are used.
 */
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/suspend.h>
#include <linux/thunderbolt.h>

#include "rdmany_kernel.h"

#define RDMANYK_REG_TX_RING_BASE	0x00000
#define RDMANYK_REG_RX_RING_BASE	0x08000
#define RDMANYK_REG_RING_STRIDE	16
#define RDMANYK_REG_INDEX		8

#define RDMANYK_SOF_MASK		BIT(1)			/* start-of-frame code 1 */
#define RDMANYK_EOF_MASK		(BIT(2) | BIT(3))	/* end-of-frame codes 2 and 3 */

#define RDMANYK_PCI_VENDOR_AMD	0x1022

static int rdmanyk_keep_paths = -1;
module_param_named(keep_paths, rdmanyk_keep_paths, int, 0444);
MODULE_PARM_DESC(keep_paths, "a drained lane outlives its owner: 1 yes, 0 no, -1 by controller (default: yes on AMD)");

static int rdmanyk_send_first = -1;
module_param_named(send_first, rdmanyk_send_first, int, 0444);
MODULE_PARM_DESC(send_first, "this end may send a lane's first frame: 1 yes, 0 no, -1 by controller (default: no on AMD)");

static int rdmanyk_drop_pending = -1;
module_param_named(drop_pending, rdmanyk_drop_pending, int, 0444);
MODULE_PARM_DESC(drop_pending, "the controller may be deactivated over pending frames, so that a lane whose peer did not come back is torn down after lost_teardown_ms: 1 yes, 0 no, -1 by controller (default: no on AMD)");

static int lcore_revive = -1;
module_param_named(revive, lcore_revive, int, 0444);
MODULE_PARM_DESC(revive, "a lane whose peer went with frames pending gets its paths again when that same peer is back (paths enabled over pending transmit descriptors): 1 yes, 0 no, -1 by controller (default: yes everywhere)");

#ifdef RDMANYK_NHI_HAS_PDEV
static inline struct device *rdmanyk_nhi_dev(struct tb_nhi *nhi)
{
	return &nhi->pdev->dev;
}
#else
static inline struct device *rdmanyk_nhi_dev(struct tb_nhi *nhi)
{
	return nhi->dev;
}
#endif

/* A host interface, as the link core's controller: what a transmit side that stops for good belongs
 * to, shared by all the positions behind that PCI function. Kept until the module goes. */
struct tb_ctl {
	struct lcore_ctl ctl;
	struct list_head node;		/* tb_ctls */
	/*
	 * with a reference of its own: one may have no position (made at an unbind, or for a first
	 * position that could not be made), and its address is what it is found by
	 */
	struct pci_dev *pdev;
	/*
	 * its driver is being unbound (from BUS_NOTIFY_UNBIND_DRIVER to BUS_NOTIFY_UNBOUND_DRIVER):
	 * a scan does not look below it; tb_lock
	 */
	bool unbinding;
};

struct tb_pos {
	struct lcore_pos pos;		/* first */
	struct list_head node;		/* tb_positions */
	struct pci_dev *pdev;		/* the host interface, with a reference */
	struct tb_xdomain *xd;		/* the host there now, with a reference; or the last one */
	bool added;			/* its RDMA device exists */
	bool seen;			/* by the scan in progress */
	/* an unbind is ending it (tb_pci_notify()): what walks the positions leaves it alone */
	bool going;
	struct list_head going_node;	/* that unbind's own list, while going */
};

struct tb_buf {
	void *va;
	dma_addr_t dma;
};

struct tb_lane {
	struct tb_pos *tp;
	/* the peer this lane's wire hops and paths are on, with a reference: the one it was made
	 * toward, or the one tb_peer_back() moved it to after that one went */
	struct tb_xdomain *xd;
	struct tb_nhi *nhi;
	struct device *dma_dev;
	struct tb_ring *tx, *rx;
	int hop_out, hop_in;		/* wire hops held on xd, or -1 */
	bool pm_held;
	struct tb_buf txb[RDMANY_TB_MAX_CHUNKS], rxb[RDMANY_TB_MAX_CHUNKS];
};

static DEFINE_MUTEX(tb_lock);		/* the positions and the controllers */
static LIST_HEAD(tb_positions);
static LIST_HEAD(tb_ctls);
static DEFINE_IDA(tb_indexes);
static const struct bus_type *tb_bus;	/* the Thunderbolt bus, once a host interface was seen */
static void tb_rescan_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(tb_rescan, tb_rescan_fn);

/* ---- lanes ---------------------------------------------------------------------------- */

static void __iomem *tb_index_reg(struct tb_lane *tl, bool tx)
{
	return tl->nhi->iobase + (tx ? RDMANYK_REG_TX_RING_BASE : RDMANYK_REG_RX_RING_BASE) +
	       (tx ? tl->tx->hop : tl->rx->hop) * RDMANYK_REG_RING_STRIDE + RDMANYK_REG_INDEX;
}

static u32 tb_idx_read(struct lcore_lane *ln, bool tx)
{
	return ioread32(tb_index_reg(ln->hw, tx));
}

static void tb_idx_write(struct lcore_lane *ln, bool tx, u32 word)
{
	iowrite32(word, tb_index_reg(ln->hw, tx));
}

static u64 tb_slot_addr(struct lcore_lane *ln, bool tx, u32 slot)
{
	struct tb_lane *tl = ln->hw;
	u32 per = ln->chunk_bytes / RDMANY_TB_FRAME;
	struct tb_buf *b = tx ? tl->txb : tl->rxb;

	return b[slot / per].dma + (dma_addr_t)(slot % per) * RDMANY_TB_FRAME;
}

static u32 tb_iommu(struct lcore_pos *pos)
{
	struct tb_pos *tp = container_of(pos, struct tb_pos, pos);
	struct iommu_domain *d = iommu_get_domain_for_dev(&tp->pdev->dev);

	if (!d)
		return RDMANY_TB_IOMMU_NONE;
	return d->type == IOMMU_DOMAIN_IDENTITY ? RDMANY_TB_IOMMU_IDENTITY : RDMANY_TB_IOMMU_TRANSLATED;
}

/* The receive ring is given a poll callback so that, should its interrupt
 * ever fire, the stock driver masks it and calls this instead of scheduling
 * its own work. Nothing to do: the process polls the descriptors. */
static void tb_start_poll(void *data)
{
}

/* a DMA range that reaches 4 GiB or above */
static bool tb_dma_high(dma_addr_t at, size_t len)
{
	return (u64)at + len - 1 > U32_MAX;
}

static int tb_alloc_hop(struct tb_xdomain *xd, int want, bool out)
{
	int got = out ? tb_xdomain_alloc_out_hopid(xd, want) : tb_xdomain_alloc_in_hopid(xd, want);

	/* the kernel gives the first free hop from `want` up: only `want` itself will do */
	if (got == want)
		return got;
	if (got >= 0) {
		if (out)
			tb_xdomain_release_out_hopid(xd, got);
		else
			tb_xdomain_release_in_hopid(xd, got);
		return -EBUSY;
	}
	return got;
}

/* The lane's wire hops go back to the object they are held on (tl->xd). Assumption on the stock
 * driver: the hop allocators are the object's own (struct tb_xdomain in_hopids and out_hopids, two
 * IDAs), destroyed only when its last reference goes (tb_xdomain_release()), so that this is valid
 * on an object whose host went (removed from the bus, alive through the lane's reference); and
 * releasing an ID there is bookkeeping only, with no access to the hardware. */
static void tb_lane_hops_put(struct tb_lane *tl)
{
	if (tl->hop_in >= 0)
		tb_xdomain_release_in_hopid(tl->xd, tl->hop_in);
	if (tl->hop_out >= 0)
		tb_xdomain_release_out_hopid(tl->xd, tl->hop_out);
	tl->hop_in = -1;
	tl->hop_out = -1;
}

static void tb_lane_free(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;
	unsigned int i;

	if (!tl)
		return;
	if (tl->rx)
		tb_ring_free(tl->rx);
	if (tl->tx)
		tb_ring_free(tl->tx);
	tb_lane_hops_put(tl);
	for (i = 0; i < RDMANY_TB_MAX_CHUNKS; i++) {
		if (tl->txb[i].va)
			dma_free_coherent(tl->dma_dev, ln->chunk_bytes, tl->txb[i].va, tl->txb[i].dma);
		if (tl->rxb[i].va)
			dma_free_coherent(tl->dma_dev, ln->chunk_bytes, tl->rxb[i].va, tl->rxb[i].dma);
	}
	if (tl->pm_held)
		pm_runtime_put(tl->dma_dev);
	tb_xdomain_put(tl->xd);
	kfree(tl);
	ln->hw = NULL;
	ln->dma_high = false;		/* under the position's lock, as the attribute reads it */
}

/* Called by the core with the position's lock held: an unbind of the host
 * interface's driver, which destroys the position under that same lock,
 * either came first (the position is dead and no claim reaches here) or
 * waits until this lane exists and then takes it down. */
static int tb_lane_alloc(struct lcore_lane *ln)
{
	struct tb_pos *tp = container_of(ln->pos, struct tb_pos, pos);
	const struct device_driver *drv = READ_ONCE(tp->pdev->dev.driver);
	unsigned int flags = RING_FLAG_FRAME, i;
	struct tb_lane *tl;
	size_t dsz;
	int ret;

	if (!tp->xd || !drv || strcmp(drv->name, "thunderbolt") || tp->xd->is_unplugged ||
	    !device_is_registered(&tp->xd->dev))
		return -ENODEV;
	tl = kzalloc(sizeof(*tl), GFP_KERNEL);
	if (!tl)
		return -ENOMEM;
	tl->tp = tp;
	tl->xd = tb_xdomain_get(tp->xd);
	tl->nhi = tl->xd->tb->nhi;
	tl->dma_dev = rdmanyk_nhi_dev(tl->nhi);
	tl->hop_out = -1;
	tl->hop_in = -1;
	ln->hw = tl;

	ret = pm_runtime_resume_and_get(tl->dma_dev);
	if (ret < 0)
		goto err;
	tl->pm_held = true;
#ifdef RING_FLAG_NO_INTERRUPT
	flags |= RING_FLAG_NO_INTERRUPT;
#endif
	ret = -ENOSPC;
	tl->tx = tb_ring_alloc_tx(tl->nhi, -1, ln->ring_size, flags | ((ln->e2e & 1) ? RING_FLAG_E2E : 0));
	if (!tl->tx)
		goto err;
	tl->rx = tb_ring_alloc_rx(tl->nhi, -1, ln->ring_size, flags | ((ln->e2e & 2) ? RING_FLAG_E2E : 0),
				  tl->tx->hop, RDMANYK_SOF_MASK, RDMANYK_EOF_MASK, tb_start_poll, tl);
	if (!tl->rx)
		goto err;
	ret = tb_alloc_hop(tl->xd, ln->hop_out, true);
	if (ret < 0)
		goto err;
	tl->hop_out = ret;
	ret = tb_alloc_hop(tl->xd, ln->hop_in, false);
	if (ret < 0)
		goto err;
	tl->hop_in = ret;
	ret = -ENOMEM;
	for (i = 0; i < ln->tx_chunks; i++) {
		tl->txb[i].va = dma_alloc_coherent(tl->dma_dev, ln->chunk_bytes, &tl->txb[i].dma, GFP_KERNEL);
		if (!tl->txb[i].va)
			goto err;
	}
	for (i = 0; i < ln->rx_chunks; i++) {
		tl->rxb[i].va = dma_alloc_coherent(tl->dma_dev, ln->chunk_bytes, &tl->rxb[i].dma, GFP_KERNEL);
		if (!tl->rxb[i].va)
			goto err;
	}
	ln->ktx.d = (struct rdmany_tb_desc *)tl->tx->descriptors;
	ln->krx.d = (struct rdmany_tb_desc *)tl->rx->descriptors;
	ln->tx_ring = tl->tx->hop;
	ln->rx_ring = tl->rx->hop;
	/* what the device's attribute "dma" counts; said once the rings are handed over */
	dsz = (size_t)ln->ring_size * sizeof(struct rdmany_tb_desc);
	ln->dma_high = tb_dma_high(tl->tx->descriptors_dma, dsz) ||
		       tb_dma_high(tl->rx->descriptors_dma, dsz);
	for (i = 0; i < ln->tx_chunks; i++)
		ln->dma_high |= tb_dma_high(tl->txb[i].dma, ln->chunk_bytes);
	for (i = 0; i < ln->rx_chunks; i++)
		ln->dma_high |= tb_dma_high(tl->rxb[i].dma, ln->chunk_bytes);
	return 0;
err:
	tb_lane_free(ln);
	return ret;
}

static int tb_rings_start(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;

	if (tl->xd->is_unplugged)
		return -ENODEV;
	/* transmit first, then receive: the order of the stock networking driver */
	tb_ring_start(tl->tx);
	tb_ring_start(tl->rx);
	if (!tl->tx->running || !tl->rx->running) {
		/* the host interface is going away: tb_ring_start did nothing */
		if (tl->rx->running)
			tb_ring_stop(tl->rx);
		if (tl->tx->running)
			tb_ring_stop(tl->tx);
		return -EIO;
	}
	if (ln->dma_high)
		rdmanyk_dma_high_say(ln->pos);
	return 0;
}

static void tb_rings_stop(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;

	tb_ring_stop(tl->rx);
	/* not running only after a restart that could not start it again (tb_tx_restart()) */
	if (tl->tx->running)
		tb_ring_stop(tl->tx);
}

/*
 * The transmit ring stopped and started again over nothing pending (lcore_hw_ops.tx_restart), its
 * paths and its receive ring kept. At the upstream v7.0 tag (nhi.c) tb_ring_stop() masks the
 * ring's interrupt and clears its options word (valid and end-to-end bits), its descriptor base,
 * its index word and its size, and nothing else: no path entry of the router, which is config
 * space, and no other ring. tb_ring_start() writes base, size and options again, the end-to-end
 * bit after the valid bit, and leaves the index word as the stop left it, at 0 (the stock ring
 * code's own head and tail start at 0 then). So the paths can stay up across it. That the
 * controller's end-to-end count for the ring starts again with its valid bit is the controller's
 * matter, not visible in the driver: the bench is to show it on the AMD router.
 */
static int tb_tx_restart(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;

	if (tl->xd->is_unplugged || READ_ONCE(tl->nhi->going_away))
		return -ENODEV;
	tb_ring_stop(tl->tx);
	tb_ring_start(tl->tx);
	return tl->tx->running ? 0 : -EIO;
}

static int tb_paths_on(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;

	return tb_xdomain_enable_paths(tl->xd, tl->hop_out, tl->tx->hop, tl->hop_in, tl->rx->hop);
}

static int tb_paths_off(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;

	return tb_xdomain_disable_paths(tl->xd, tl->hop_out, tl->tx->hop, tl->hop_in, tl->rx->hop);
}

/* The position's peer is back (lcore_hw_ops.peer_back). The lane's paths went with the XDomain object
 * of the host that left: the connection manager tore its DMA tunnels down when it removed it. The
 * lane's wire hops are still held on that object, which the lane keeps alive with its reference;
 * the position holds the object of the host there now. The hops go back to the old object, the lane
 * moves to the new one, takes EXACTLY the same hop numbers on it, and enables its paths over its
 * rings as they are. Nothing of the rings is touched: no stop, no start, no index or descriptor
 * write, so that what is pending leaves once the paths are up.
 *
 * Called by the core with the position's lock held (tb_pos_seen() writes tp->xd under it) and the
 * lane's. A failed call gives back what it took, so that after it the lane holds a reference to one
 * object (tl->xd) and, on that object, exactly the hops tl->hop_out and tl->hop_in name: none once
 * the lane has moved, which is where the next call starts from as from the beginning, and what
 * tb_lane_free() gives back if the lane goes instead.
 *
 * Assumptions on the stock driver, none of them checked on a machine:
 *   A1  when a host goes, the connection manager removes its XDomain object and deactivates its
 *       DMA tunnels itself; it neither stops nor frees rings it did not allocate for itself, and
 *       deactivating a tunnel changes the paths of the host router's adapters, not the host
 *       interface's ring registers, so the rings run on with their indexes and descriptors;
 *   A2  a host that comes back to the same port is a new XDomain object with fresh, empty hop
 *       allocators (tb.c: tb_scan_xdomain() after the old one was removed; icm.c: add_xdomain()),
 *       except when the firmware connection manager reports a host it still knows at the same
 *       route (icm.c: update_xdomain()), where the object, and the lane's hops on it, stay;
 *   A3  tb_xdomain_alloc_out_hopid()/_in_hopid() give the first free ID from the one asked
 *       upward, within the new object's limits, or a negative errno (tb_alloc_hop() keeps only
 *       the exact number);
 *   A4  tb_xdomain_enable_paths() with the same rings and hops builds the tunnels anew for the
 *       new object, and may sleep (it takes the domain's lock, which is never held while this
 *       module takes a position's lock); on the firmware connection manager the same call for an
 *       object it still knows (A2) is an approval sent again, not checked here. */
static int tb_peer_back(struct lcore_lane *ln)
{
	struct tb_lane *tl = ln->hw;
	struct tb_pos *tp = tl->tp;
	struct tb_xdomain *xd = tp->xd;
	const struct device_driver *drv = READ_ONCE(tp->pdev->dev.driver);
	bool took_out = false, took_in = false;
	int ret;

	/* what a new lane asks of the peer (tb_lane_alloc()) */
	if (!xd || !drv || strcmp(drv->name, "thunderbolt") || xd->is_unplugged ||
	    !device_is_registered(&xd->dev))
		return -ENODEV;
	/* The rings belong to one host interface. A position is one host interface and one route, so
	 * the new object is behind the same one; were it not, nothing could be done with these rings. */
	if (xd->tb->nhi != tl->nhi)
		return -EXDEV;
	if (xd != tl->xd) {
		/* the old object is dead for good: what the lane held there goes, and cannot come back */
		tb_lane_hops_put(tl);
		tb_xdomain_put(tl->xd);
		tl->xd = tb_xdomain_get(xd);
	}
	if (tl->hop_out < 0) {
		ret = tb_alloc_hop(tl->xd, ln->hop_out, true);
		if (ret < 0)
			goto undo;
		tl->hop_out = ret;
		took_out = true;
	}
	if (tl->hop_in < 0) {
		ret = tb_alloc_hop(tl->xd, ln->hop_in, false);
		if (ret < 0)
			goto undo;
		tl->hop_in = ret;
		took_in = true;
	}
	ret = tb_xdomain_enable_paths(tl->xd, tl->hop_out, tl->tx->hop, tl->hop_in, tl->rx->hop);
	if (!ret)
		return 0;
undo:
	/* only what this call took: hops held from before it (A2, the same object) stay held */
	if (took_in) {
		tb_xdomain_release_in_hopid(tl->xd, tl->hop_in);
		tl->hop_in = -1;
	}
	if (took_out) {
		tb_xdomain_release_out_hopid(tl->xd, tl->hop_out);
		tl->hop_out = -1;
	}
	return ret;
}

static int tb_mmap(struct lcore_lane *ln, u32 what, u32 chunk, struct vm_area_struct *vma)
{
	struct tb_lane *tl = ln->hw;
	size_t dsz = (size_t)ln->ring_size * sizeof(struct rdmany_tb_desc);
	struct tb_buf *b;

	vma->vm_pgoff = 0;	/* dma_mmap_coherent takes it as an offset into the buffer; the caller restores it */
	switch (what) {
	case LCORE_MAP_TX_DESC:
		return dma_mmap_coherent(tl->dma_dev, vma, tl->tx->descriptors, tl->tx->descriptors_dma, dsz);
	case LCORE_MAP_RX_DESC:
		return dma_mmap_coherent(tl->dma_dev, vma, tl->rx->descriptors, tl->rx->descriptors_dma, dsz);
	case LCORE_MAP_TX_BUF:
	case LCORE_MAP_RX_BUF:
		b = what == LCORE_MAP_TX_BUF ? tl->txb : tl->rxb;
		if (chunk >= (what == LCORE_MAP_TX_BUF ? ln->tx_chunks : ln->rx_chunks))
			return -EINVAL;
		return dma_mmap_coherent(tl->dma_dev, vma, b[chunk].va, b[chunk].dma, ln->chunk_bytes);
	}
	return -EINVAL;
}

static int tb_regs_pfn(struct lcore_lane *ln, bool tx, unsigned long *pfn, bool *io)
{
	struct tb_lane *tl = ln->hw;
	phys_addr_t at = pci_resource_start(tl->tp->pdev, 0) + (tx ? RDMANYK_REG_TX_RING_BASE : RDMANYK_REG_RX_RING_BASE) +
			 (((tx ? tl->tx->hop : tl->rx->hop) * RDMANYK_REG_RING_STRIDE) & PAGE_MASK);

	*pfn = at >> PAGE_SHIFT;
	*io = true;
	return 0;
}

static struct device *tb_dma_dev(struct lcore_pos *pos)
{
	return &container_of(pos, struct tb_pos, pos)->pdev->dev;
}

static const struct lcore_hw_ops tb_hw_ops = {
	.name = "tb",
	.lane_alloc = tb_lane_alloc,
	.lane_free = tb_lane_free,
	.rings_start = tb_rings_start,
	.rings_stop = tb_rings_stop,
	.tx_restart = tb_tx_restart,
	.paths_on = tb_paths_on,
	.paths_off = tb_paths_off,
	.peer_back = tb_peer_back,
	.idx_read = tb_idx_read,
	.idx_write = tb_idx_write,
	.slot_addr = tb_slot_addr,
	.iommu = tb_iommu,
	.mmap = tb_mmap,
	.regs_pfn = tb_regs_pfn,
	.dma_dev = tb_dma_dev,
};

/* ---- positions ------------------------------------------------------------------------ */

/* tb_lock held. What the stock driver knows of the host at the other end. */
static void tb_pos_fill(struct tb_pos *tp, struct tb_xdomain *xd)
{
	struct lcore_pos *pos = &tp->pos;
	u8 remote[16] = { };

	pos->peer_vendor = xd->vendor;
	pos->peer_device = xd->device;
	pos->max_hop_in = xd->local_max_hopid;
	pos->max_hop_out = xd->remote_max_hopid;
	pos->ring_count = xd->tb->nhi->hop_count;
	mutex_lock(&xd->lock);
	pos->link_speed = xd->link_speed;
	pos->link_width = xd->link_width;
	if (xd->local_uuid)
		memcpy(pos->local_uuid, xd->local_uuid, sizeof(pos->local_uuid));
	if (xd->remote_uuid)
		memcpy(remote, xd->remote_uuid, sizeof(remote));
	mutex_unlock(&xd->lock);
	/* Who the host there is decides where a lost lane's frames may go (lcore_same_peer): a host that
	 * gave no identity is unknown (all zero), never the previous host's identity left in place.
	 * The core reads it under the position's lock, which is never taken under the XDomain's. */
	mutex_lock(&pos->lock);
	memcpy(pos->remote_uuid, remote, sizeof(pos->remote_uuid));
	mutex_unlock(&pos->lock);
}

/* ---- the automatic reset of a host interface (struct lcore_ctl_ops) --------------------------- */

static bool tb_going;			/* the module is going: a scan does nothing; tb_lock */

/*
 * The recipe's three steps on the one PCI function, through calls the kernel exports to modules
 * (read at the upstream v7.0 tag):
 *   - device_release_driver() takes the function's device lock (not its parent's), and the driver
 *     core sends BUS_NOTIFY_UNBIND_DRIVER under it before the driver's remove: tb_pci_notify() then
 *     ends this module's positions on it (their RDMA devices first, which waits for their users),
 *     as at an unbind by root through sysfs (which takes the same lock, through
 *     device_driver_detach());
 *   - pci_reset_function() takes the device lock and the config-access lock of the upstream bridge,
 *     then of the function, saves its config space, clears its command register, runs the reset
 *     methods in their order (reset_method), restores the config space; the function's sysfs
 *     attribute reset calls it the same way, between a runtime resume and put, as here;
 *   - device_attach() takes the function's device lock and probes the drivers of the PCI bus that
 *     match it, synchronously; the stock driver's probe makes its domain anew, and
 *     BUS_NOTIFY_BOUND_DRIVER queues this module's rescan, which brings the positions back with
 *     their hosts.
 * None is called with a lock of this module's held: the reset work holds none, and the notifier
 * takes tb_lock itself.
 */

/*
 * tb_lock held: the function is bound to the stock driver, its probe over, its unbind not begun.
 * The probe is over once the stock driver has set its driver data (struct tb *, the last thing its
 * probe does); device_is_bound() would say the same but is not exported to modules before 7.0, and
 * this module builds on 6.18 too.
 */
static bool tb_ctl_bound(struct tb_ctl *c)
{
	const struct device_driver *drv = READ_ONCE(c->pdev->dev.driver);

	return !tb_going && drv && !strcmp(drv->name, "thunderbolt") && !c->unbinding &&
	       pci_get_drvdata(c->pdev);
}

static int tb_ctl_may_reset(struct lcore_ctl *ctl, char *why, size_t len)
{
	struct tb_ctl *c = container_of(ctl, struct tb_ctl, ctl);
	const struct device_driver *drv;
	int ret = 0;

	mutex_lock(&tb_lock);
	drv = READ_ONCE(c->pdev->dev.driver);
	if (tb_going) {
		snprintf(why, len, "the module is going");
		ret = -ESHUTDOWN;
	} else if (!drv || strcmp(drv->name, "thunderbolt")) {
		snprintf(why, len, "its driver is %s, not thunderbolt", drv ? drv->name : "none");
		ret = -ENODEV;
	} else if (!tb_ctl_bound(c)) {
		snprintf(why, len, "its driver is being bound or unbound");
		ret = -EBUSY;
	}
	mutex_unlock(&tb_lock);
	return ret;
}

/*
 * The transmit index word of the host interface's ring 0, the stock driver's control channel: a
 * read of one register, as for this module's own rings, made only while the function is bound to
 * the stock driver (its registers mapped: tb_lock keeps its unbind from beginning, tb_pci_notify()
 * taking it first) and awake (not woken for this).
 */
static bool tb_ctl_tx_word(struct lcore_ctl *ctl, u32 *word)
{
	struct tb_ctl *c = container_of(ctl, struct tb_ctl, ctl);
	struct device *dev = &c->pdev->dev;
	bool ok = false;
	struct tb *tb;

	mutex_lock(&tb_lock);
	tb = tb_ctl_bound(c) ? pci_get_drvdata(c->pdev) : NULL;
	if (tb && tb->nhi && pm_runtime_get_if_active(dev) > 0) {
		*word = ioread32(tb->nhi->iobase + RDMANYK_REG_TX_RING_BASE + RDMANYK_REG_INDEX);
		pm_runtime_put(dev);
		ok = true;
	}
	mutex_unlock(&tb_lock);
	return ok;
}

static int tb_ctl_unbind(struct lcore_ctl *ctl)
{
	struct tb_ctl *c = container_of(ctl, struct tb_ctl, ctl);

	device_release_driver(&c->pdev->dev);
	return READ_ONCE(c->pdev->dev.driver) ? -EBUSY : 0;
}

static int tb_ctl_reset(struct lcore_ctl *ctl)
{
	struct tb_ctl *c = container_of(ctl, struct tb_ctl, ctl);
	struct device *dev = &c->pdev->dev;
	int ret;

	pm_runtime_get_sync(dev);
	ret = pci_reset_function(c->pdev);
	pm_runtime_put(dev);
	return ret;
}

static int tb_ctl_bind(struct lcore_ctl *ctl)
{
	struct tb_ctl *c = container_of(ctl, struct tb_ctl, ctl);
	const struct device_driver *drv;
	int ret = device_attach(&c->pdev->dev);

	if (ret < 0)
		return ret;
	drv = READ_ONCE(c->pdev->dev.driver);
	if (!ret || !drv)
		return -ENODEV;
	return strcmp(drv->name, "thunderbolt") ? -EXDEV : 0;
}

static const struct lcore_ctl_ops tb_ctl_ops = {
	.may_reset = tb_ctl_may_reset,
	.ctl_tx_word = tb_ctl_tx_word,
	.unbind = tb_ctl_unbind,
	.reset = tb_ctl_reset,
	.bind = tb_ctl_bind,
};

/* tb_lock held: the controller of a host interface, if it was made. */
static struct tb_ctl *tb_ctl_find(struct pci_dev *pdev)
{
	struct tb_ctl *c;

	list_for_each_entry(c, &tb_ctls, node)
		if (c->pdev == pdev)
			return c;
	return NULL;
}

/* tb_lock held: a host interface's controller, made with its first position or at an unbind */
static struct tb_ctl *tb_ctl_get(struct pci_dev *pdev)
{
	struct tb_ctl *c = tb_ctl_find(pdev);

	if (c)
		return c;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	/* the name is the PCI function's address: the reset recipe is written with it */
	lcore_ctl_init(&c->ctl, pci_name(pdev), true);
	c->ctl.ops = &tb_ctl_ops;
	lcore_kctl_init(&c->ctl);
	c->pdev = pci_dev_get(pdev);
	list_add_tail(&c->node, &tb_ctls);
	return c;
}

static struct lcore_ctl *tb_ctl_of(struct pci_dev *pdev)
{
	struct tb_ctl *c = tb_ctl_get(pdev);

	return c ? &c->ctl : NULL;
}

/* tb_lock held: a host is there. */
static void tb_pos_seen(struct pci_dev *pdev, struct tb_xdomain *xd)
{
	struct tb_pos *tp, *found = NULL;
	bool amd = pdev->vendor == RDMANYK_PCI_VENDOR_AMD;
	struct lcore_ctl *ctl = tb_ctl_of(pdev);
	bool replaced;
	int idx;

	if (!ctl)
		return;
	/* the routers on which the fault was met: a transmit side stopped before this module was loaded is
	 * then recognised at the first lane (set before the first position is attached) */
	if (amd)
		ctl->watch_from_start = true;
	list_for_each_entry(tp, &tb_positions, node)
		if (tp->pdev == pdev && tp->pos.route == xd->route)
			found = tp;
	/* an unbind is ending it, without tb_lock while its RDMA device waits for its users */
	if (found && found->going)
		return;
	if (!found) {
		tp = kzalloc(sizeof(*tp), GFP_KERNEL);
		idx = tp ? ida_alloc(&tb_indexes, GFP_KERNEL) : -ENOMEM;
		if (idx < 0) {
			kfree(tp);
			return;
		}
		lcore_pos_init(&tp->pos, &tb_hw_ops, tp);
		rdmanyk_kpos_init(&tp->pos);
		INIT_LIST_HEAD(&tp->going_node);
		tp->pdev = pci_dev_get(pdev);
		tp->pos.index = idx;
		tp->pos.route = xd->route;
		tp->pos.ctrl_vendor = pdev->vendor;
		tp->pos.ctrl_device = pdev->device;
		/* Policy by controller: on the AMD routers a path deactivated over pending frames can
		 * stop the transmit side for good, and frames toward a host with no path stay queued;
		 * for the same reason a lane whose peer did not come back is not torn down over its
		 * pending frames there. */
		tp->pos.keep_paths = rdmanyk_keep_paths < 0 ? amd : rdmanyk_keep_paths;
		tp->pos.send_first = rdmanyk_send_first < 0 ? !amd : rdmanyk_send_first;
		tp->pos.drop_pending = rdmanyk_drop_pending < 0 ? !amd : rdmanyk_drop_pending;
		/* Enabling paths over a transmit ring with descriptors pending was never tried on any
		 * controller: by controller it is allowed everywhere for now, the parameter says no. */
		tp->pos.revive = lcore_revive < 0 ? true : lcore_revive;
		/*
		 * On the AMD routers a transmit ring with end-to-end flow control that a kept
		 * lane takes from one owner to the next stalls the first exchange toward a peer
		 * that made its receive ring anew, and enabling it anew at the adoption was shown
		 * to remove that (linkcore.c: lcore_tx_renew()). Not met elsewhere: off there. The
		 * module parameter restart_tx may force it either way, and the RDMA device's
		 * attribute changes it.
		 */
		tp->pos.restart_tx = amd;
		/*
		 * On the AMD routers a kept second lane that the peer's next process did not
		 * make again (the peer tears its lanes down with each process) was seen to
		 * block the host interface toward that peer in both directions, until it was
		 * torn down: of one owner's lanes only the lowest wire hop is kept toward a
		 * peer that has not said it keeps its receive ring (linkcore.c: lcore_release()).
		 * Not met elsewhere: off there. The module parameter keep_one may force it
		 * either way, and the RDMA device's attribute changes it.
		 */
		tp->pos.keep_one = amd;
		/* off unless the module parameter says otherwise; root changes it (attribute) */
		tp->pos.auto_reset = lcore_auto_reset;
		snprintf(tp->pos.where, sizeof(tp->pos.where), "%s/%llx", pci_name(pdev), xd->route);
		list_add_tail(&tp->node, &tb_positions);
		found = tp;
	}
	tp = found;
	tp->seen = true;
	/* Another object at this route while the host was thought present: the host went and came
	 * back between two looks, and the lanes' paths went with the old object (A2 at
	 * tb_peer_back()). The connection manager makes a new object only once the old one is
	 * removed, so this is a departure the scan did not see; it is told before the new object
	 * can be seen by a claim. */
	mutex_lock(&tp->pos.lock);
	replaced = tp->added && tp->pos.present && tp->xd && tp->xd != xd;
	mutex_unlock(&tp->pos.lock);
	if (replaced) {
		lcore_log(&tp->pos, "the host at this position went and came back since the last look: its lanes lost their paths with it");
		lcore_pos_peer(&tp->pos, false);
	}
	mutex_lock(&tp->pos.lock);	/* a claim and peer_back read tp->xd under it */
	if (tp->xd != xd) {
		if (tp->xd)
			tb_xdomain_put(tp->xd);
		tp->xd = tb_xdomain_get(xd);
	}
	/* a host interface whose driver was unbound and bound again: its lanes all went at the unbind */
	tp->pos.dead = false;
	mutex_unlock(&tp->pos.lock);
	/* (again) one of the positions that report for its host interface: the first one back after
	 * all went (the recipe's unbind and bind) clears a verdict */
	lcore_pos_attach(&tp->pos, ctl);
	tb_pos_fill(tp, xd);
	if (!tp->added) {
		/* identity first (the device's GUID and GIDs come from it), then the device */
		tp->pos.present = true;
		if (rdmanyk_ibdev_add(&tp->pos))
			tp->pos.present = false;
		else
			tp->added = true;
	} else {
		lcore_pos_peer(&tp->pos, true);
	}
}

struct tb_scan {
	struct pci_dev *pdev;
};

/* The devices of the Thunderbolt bus hang below the host interface's PCI
 * function: domain, host router, then the routers and the other hosts
 * (XDomains) attached to it. */
static int tb_scan_dev(struct device *dev, void *data)
{
	struct tb_scan *s = data;
	struct tb_xdomain *xd = tb_to_xdomain(dev);

	if (!tb_bus && dev->bus)
		tb_bus = dev->bus;
	if (!xd)
		return device_for_each_child(dev, data, tb_scan_dev);
	if (!xd->is_unplugged && device_is_registered(dev))
		tb_pos_seen(s->pdev, xd);
	return 0;
}

static int tb_bus_notify(struct notifier_block *nb, unsigned long action, void *data);
static struct notifier_block tb_bus_nb = { .notifier_call = tb_bus_notify };
static bool tb_bus_nb_on;		/* tb_bus_nb is registered; tb_lock */

static void tb_scan_all(void)
{
	struct pci_dev *pdev = NULL;
	struct tb_pos *tp;
	struct tb_scan s;

	mutex_lock(&tb_lock);
	if (tb_going) {
		mutex_unlock(&tb_lock);
		return;
	}
	list_for_each_entry(tp, &tb_positions, node)
		tp->seen = false;
	while ((pdev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, pdev))) {
		const struct device_driver *drv = READ_ONCE(pdev->dev.driver);
		struct tb_ctl *c;

		if (!drv || strcmp(drv->name, "thunderbolt"))
			continue;
		/* still bound, but going: nothing may be made or revived on it (tb_pci_notify()) */
		c = tb_ctl_find(pdev);
		if (c && c->unbinding)
			continue;
		s.pdev = pdev;
		device_for_each_child(&pdev->dev, &s, tb_scan_dev);
	}
	if (tb_bus && !tb_bus_nb_on && !bus_register_notifier(tb_bus, &tb_bus_nb))
		tb_bus_nb_on = true;
	list_for_each_entry(tp, &tb_positions, node)
		if (!tp->seen && !tp->pos.dead && !tp->going)
			lcore_pos_peer(&tp->pos, false);
	mutex_unlock(&tb_lock);
}

static void tb_rescan_fn(struct work_struct *work)
{
	tb_scan_all();
}

/* A device of the Thunderbolt bus comes or goes. Called by the connection
 * manager with its domain lock held: only defer. (A host interface stays
 * powered while a lane exists, so a doorbell that a process rings in the
 * meantime does no harm.) */
static int tb_bus_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct device *dev = data;

	if ((action != BUS_NOTIFY_DEL_DEVICE && action != BUS_NOTIFY_ADD_DEVICE) || !tb_is_xdomain(dev))
		return NOTIFY_DONE;
	/* a host that arrives is given the time to be registered and named */
	mod_delayed_work(system_wq, &tb_rescan, action == BUS_NOTIFY_ADD_DEVICE ? msecs_to_jiffies(500) : 0);
	return NOTIFY_OK;
}

/*
 * The driver of a PCI function is about to be unbound: if it is a host interface, its positions
 * end here, before the driver's remove, and nothing is made or revived on it until its driver is
 * gone. One that is bound: look for hosts again.
 *
 * Between this call and the end of the driver's remove the function still shows the driver as
 * bound, and its hosts may still be registered: a rescan (queued by a host that goes, or by
 * anything else) would find them, revive a position this call has ended and register a new RDMA
 * device on a host interface that is going away. Its controller is marked unbinding here, in the
 * same hold of tb_lock as its positions are marked going, and a scan does not look below it while
 * the mark is set. The mark is cleared at BUS_NOTIFY_UNBOUND_DRIVER, which the driver core sends
 * once the remove has run and the function no longer has a driver, which a scan checks first: the
 * mark then covers exactly the time the function shows a driver it is losing. Not at the next
 * BUS_NOTIFY_BOUND_DRIVER: a function removed after its unbind (unplugged, or removed by root)
 * is never bound again, and its controller would keep a mark about a binding that is over. If the
 * controller cannot be made (no memory), the unbind goes on unmarked, as it did before the mark.
 */
static int tb_pci_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct device *dev = data;
	const struct device_driver *drv;
	struct tb_pos *tp, *tmp;
	struct tb_ctl *c;
	LIST_HEAD(ending);

	if (action == BUS_NOTIFY_BOUND_DRIVER) {
		mod_delayed_work(system_wq, &tb_rescan, msecs_to_jiffies(2000));
		return NOTIFY_OK;
	}
	if (action == BUS_NOTIFY_UNBOUND_DRIVER) {
		mutex_lock(&tb_lock);
		c = tb_ctl_find(to_pci_dev(dev));
		if (c)
			c->unbinding = false;
		mutex_unlock(&tb_lock);
		return NOTIFY_OK;
	}
	if (action != BUS_NOTIFY_UNBIND_DRIVER)
		return NOTIFY_DONE;
	/*
	 * Each position of the host interface ends in the order of the module's exit
	 * (rdmanyk_tb_exit()): its RDMA device, then its slow work, then its lanes. It stays in the
	 * list, dead, with no lane and no device (`added` clear), so that a later bind of the
	 * driver makes its RDMA device anew at the next scan (tb_pos_seen()).
	 *
	 * Unregistering the RDMA device sleeps until every process that has it open has closed it
	 * (the device does not disassociate its contexts; unlike at the module's exit, nothing
	 * keeps users away from it here). That wait is made without tb_lock: what takes tb_lock
	 * (the rescan, the system's sleep check, whatever else walks the positions) must not wait
	 * on a process that may itself be waiting on it. So, in three steps:
	 *   1. under tb_lock, the host interface's controller is marked unbinding (above), and each
	 *      of its positions is marked going and put on this call's list: from then on a scan
	 *      neither revives it nor tells it its peer went, and no other walk of the positions
	 *      hands it out;
	 *   2. without tb_lock, the RDMA devices are unregistered: this waits for their users. The
	 *      positions' slow work goes on meanwhile (the lanes the users release follow the link
	 *      core's rules as at any release, R2: parked with frames pending), and port events
	 *      reach a device being unregistered no more (rdmanyk_ibdev_del());
	 *   3. under tb_lock again, each position's slow work is stopped and its lanes are taken
	 *      down (lcore_pos_destroy()), and it is no longer going.
	 * Meanwhile this path holds the PCI function's device lock (the driver core takes it
	 * around an unbind) and the PCI bus's notifier chain for reading; neither is taken on a
	 * process's way out of the device (its lanes are released under the position's and the
	 * lanes' locks, and given back to the stock driver), so the wait ends with the last user.
	 * `added` is read without tb_lock in step 2: only tb_pos_seen(), which leaves a going
	 * position alone, and the module's exit, which cannot run before this call has returned
	 * (rdmanyk_tb_exit()), write it.
	 */
	mutex_lock(&tb_lock);
	drv = READ_ONCE(dev->driver);
	if (drv && !strcmp(drv->name, "thunderbolt")) {
		c = tb_ctl_get(to_pci_dev(dev));
		if (c)
			c->unbinding = true;
	}
	list_for_each_entry(tp, &tb_positions, node) {
		if (&tp->pdev->dev != dev || tp->pos.dead || tp->going)
			continue;
		tp->going = true;
		list_add_tail(&tp->going_node, &ending);
	}
	mutex_unlock(&tb_lock);
	list_for_each_entry(tp, &ending, going_node)
		if (tp->added)
			rdmanyk_ibdev_del(&tp->pos);
	mutex_lock(&tb_lock);
	list_for_each_entry_safe(tp, tmp, &ending, going_node) {
		tp->added = false;
		rdmanyk_kpos_stop(&tp->pos);
		lcore_pos_destroy(&tp->pos);
		tp->going = false;
		list_del_init(&tp->going_node);
	}
	mutex_unlock(&tb_lock);
	return NOTIFY_OK;
}

static struct notifier_block tb_pci_nb = { .notifier_call = tb_pci_notify };

/* The controller's ring registers do not survive a sleep and nothing here
 * restores them: the system does not sleep while a lane exists. */
static int tb_pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct tb_pos *tp;
	bool busy = false;

	if (action != PM_SUSPEND_PREPARE && action != PM_HIBERNATION_PREPARE)
		return NOTIFY_DONE;
	mutex_lock(&tb_lock);
	list_for_each_entry(tp, &tb_positions, node) {
		mutex_lock(&tp->pos.lock);
		if (!list_empty(&tp->pos.lanes))
			busy = true;
		mutex_unlock(&tp->pos.lock);
	}
	mutex_unlock(&tb_lock);
	if (busy)
		pr_warn("rdmany_tb: a lane exists: the system may not sleep\n");
	return busy ? NOTIFY_BAD : NOTIFY_OK;
}

static struct notifier_block tb_pm_nb = { .notifier_call = tb_pm_notify };

int rdmanyk_tb_init(void)
{
	int ret;

	ret = bus_register_notifier(&pci_bus_type, &tb_pci_nb);
	if (ret)
		return ret;
	ret = register_pm_notifier(&tb_pm_nb);
	if (ret) {
		bus_unregister_notifier(&pci_bus_type, &tb_pci_nb);
		return ret;
	}
	tb_scan_all();
	return 0;
}

/*
 * Both notifiers queue the rescan (tb_pci_notify() at a bind, tb_bus_notify() when a host comes
 * or goes), and the rescan registers the Thunderbolt bus's notifier (tb_scan_all(), under
 * tb_lock, the first time it sees that bus). Nothing else does either. The order below leaves,
 * once the positions' turn comes, no notifier of ours registered, no rescan queued or running,
 * and nothing that can queue one:
 *   1. The PM notifier goes (it queues nothing), then the PCI bus's: bus_unregister_notifier()
 *      returns once no call of it is running, so no bind or unbind can queue a rescan or end a
 *      position any more, and an unbind that was ending positions (tb_pci_notify(), which
 *      leaves tb_lock while it unregisters their RDMA devices) has ended them: no position is
 *      going.
 *   2. Under tb_lock, tb_going is set, and whether the Thunderbolt bus's notifier is registered
 *      is read (and cleared). A rescan holds tb_lock for its whole scan, and only there is that
 *      notifier registered: a rescan that ran before has registered it or not, and the value
 *      read says which; one that runs after finds tb_going set and returns at once, registering
 *      nothing.
 *   3. The Thunderbolt bus's notifier goes if it was registered; when that returns, no call of
 *      it is running or will be, so it cannot queue a rescan any more.
 *   4. The rescan is cancelled and waited for: one queued before 1 or 3 is dropped, or runs and
 *      returns at once (2); one running is waited for. After 1 and 3 nothing is left to queue
 *      another.
 * Then each position ends in the order of an unbind, its RDMA device first, here under tb_lock
 * throughout. Unregistering it does not wait here: a process that has the device open holds a
 * reference to this module through the RDMA core (the device does not disassociate its
 * contexts), so the module is not being unloaded while one does.
 */
void rdmanyk_tb_exit(void)
{
	const struct bus_type *bus;
	struct tb_pos *tp, *tmp;
	struct tb_ctl *c, *ctmp;
	bool nb_on;

	/*
	 * 0. No reset work runs any more (main.c closed their arming before this call): a pending
	 *    one is dropped under tb_lock, which a running one does not hold, and a running one,
	 *    which may be inside an unbind that needs tb_pci_notify() and tb_lock, is waited for
	 *    without tb_lock.
	 */
	mutex_lock(&tb_lock);
	list_for_each_entry(c, &tb_ctls, node)
		rdmanyk_kctl_cancel(&c->ctl);
	mutex_unlock(&tb_lock);
	rdmanyk_kctl_flush();
	unregister_pm_notifier(&tb_pm_nb);
	bus_unregister_notifier(&pci_bus_type, &tb_pci_nb);
	mutex_lock(&tb_lock);
	tb_going = true;
	nb_on = tb_bus_nb_on;
	tb_bus_nb_on = false;
	bus = tb_bus;
	mutex_unlock(&tb_lock);
	if (nb_on)
		bus_unregister_notifier(bus, &tb_bus_nb);
	cancel_delayed_work_sync(&tb_rescan);
	mutex_lock(&tb_lock);
	list_for_each_entry_safe(tp, tmp, &tb_positions, node) {
		if (tp->added)
			rdmanyk_ibdev_del(&tp->pos);
		rdmanyk_kpos_stop(&tp->pos);
		lcore_pos_destroy(&tp->pos);
		if (tp->xd)
			tb_xdomain_put(tp->xd);
		pci_dev_put(tp->pdev);
		ida_free(&tb_indexes, tp->pos.index);
		list_del(&tp->node);
		kfree(tp);
	}
	/* no position is attached to any of them any more */
	list_for_each_entry_safe(c, ctmp, &tb_ctls, node) {
		list_del(&c->node);
		pci_dev_put(c->pdev);
		kfree(c);
	}
	mutex_unlock(&tb_lock);
	ida_destroy(&tb_indexes);
}
