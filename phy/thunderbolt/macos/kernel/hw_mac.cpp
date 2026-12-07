// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * hw_mac.cpp - ring mode of rdmany_tb: the link core's hardware functions
 * (struct lcore_hw_ops, linkcore.h) over the Thunderbolt family's queues and paths.
 *
 * One service holds one ring pair; a lane of the link core holds it while it
 * exists (lane_alloc .. lane_free). The queues are allocated with the queue
 * flag "driven from outside" (the family submits nothing on them and takes no
 * interrupt for them), on the service's work loop, as the installed extension
 * allocated them in ring mode. Once the rings are started the kernel maps for
 * itself, from the family's two "copy" calls the installed extension already
 * made for the process, the two descriptor rings and the two register pages:
 * that is the kernel's view through which the link core writes descriptors
 * and index words until the peer is heard, and reads the index words at an
 * owner's end (design 12.3). A refused view fails the claim; there is no
 * fallback.
 *
 * Order of the family's calls. The link core asks: rings started, receive
 * descriptors posted, then paths on (its rule R4: a fresh lane's paths only
 * once its receive ring has a descriptor); and at the end paths off, then
 * rings stopped. This back end starts the queues in rings_start and
 * activates the paths in paths_on, as the core asks: no frame of a peer
 * already sending can land while the claim writes the receive descriptors.
 * With the paths activated in rings_start, before the queues started, frames
 * landed during the claim's posting, the core's posts reaped them, and the
 * lane lived with that many receive descriptors fewer (2 to 32 of 255 on the
 * bench, 2026-11-29). If a queue refuses to start before its paths are
 * active, the paths are activated first for that lane and the start is tried
 * again (the paths-first fallback, logged, and shown in INFO's flags). The
 * end keeps the order measured on the bench: the paths are deactivated in
 * rings_stop, after the queues were stopped and given back (paths_off does
 * nothing). On the Macs that order completes, with the link up and with the
 * link gone.
 *
 * Register accesses. A ring's register page is device memory, mapped
 * uncached. It is touched only by aligned 32-bit loads and stores through a
 * volatile pointer: the index word at +0x08 (load and store), the control
 * words at +0x10 and +0x14 (loads, once). A narrower store into this page
 * takes the Mac down. Every access is made under rtbm_hw.lock after a test of
 * `gone`; `gone` is set under the same lock first of all at a lost link and
 * at the sleep notice, after which there is no register access at all:
 * idx_read answers from memory, idx_write does nothing.
 */
#include "rdmany_tb_priv.h"

static rtbm_lane *svc_of(struct lcore_lane *ln)
{
	return (rtbm_lane *)ln->pos->hw;
}

static struct rtbm_hw *hw_of(struct lcore_lane *ln)
{
	return &svc_of(ln)->fHw;
}

/* ---- the flag and the raw loads ------------------------------------------------------------- */

void rtbm_hw_set_gone(struct rtbm_hw *hw)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	hw->gone = true;
	spin_unlock_irqrestore(&hw->lock, flags);
}

bool rtbm_hw_is_gone(struct rtbm_hw *hw)
{
	unsigned long flags;
	bool gone;

	spin_lock_irqsave(&hw->lock, flags);
	gone = hw->gone;
	spin_unlock_irqrestore(&hw->lock, flags);
	return gone;
}

/* CHECK: the kernel's own loads of both index words, while the link is up. */
bool rtbm_hw_raw_words(struct lcore_lane *ln, uint32_t *tx, uint32_t *rx)
{
	struct rtbm_hw *hw = hw_of(ln);
	unsigned long flags, f2;
	bool ok = false;

	spin_lock_irqsave(&ln->bell, flags);
	spin_lock_irqsave(&hw->lock, f2);
	if (!hw->gone && hw->kview && hw->txRegs && hw->rxRegs) {
		*tx = hw->txRegs[RTBM_INDEX_OFFSET / 4];
		*rx = hw->rxRegs[RTBM_INDEX_OFFSET / 4];
		ok = true;
	}
	spin_unlock_irqrestore(&hw->lock, f2);
	spin_unlock_irqrestore(&ln->bell, flags);
	return ok;
}

/* ---- mapping a buffer for the controller ---------------------------------------------------- */

/* Through a ring's mapper, as the installed extension mapped its buffers and registrations: one range that
 * covers the whole length, or nothing. */
IODMACommand *rtbm_map_for_controller(IOMapper *mapper, IOMemoryDescriptor *md, uint64_t len, uint64_t *dev)
{
	IODMACommand *d;
	UInt64 offset = 0;
	IODMACommand::Segment64 seg[2];
	UInt32 n = 2;

	if (!mapper || !md)
		return nullptr;
	d = IODMACommand::withSpecification(kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 16384, mapper,
					    nullptr);
	if (!d)
		return nullptr;
	if (d->setMemoryDescriptor(md, true) != kIOReturnSuccess) {
		d->release();
		return nullptr;
	}
	bzero(seg, sizeof(seg));
	if (d->gen64IOVMSegments(&offset, seg, &n) != kIOReturnSuccess || n != 1 || seg[0].fLength < len) {
		d->clearMemoryDescriptor(true);
		d->release();
		return nullptr;
	}
	*dev = seg[0].fIOVMAddr;
	return d;
}

/* ---- the end of the rings, in the installed extension's order ---------------------------------- */

/* The kernel's views go (and, defensively, any process map of the rings: the shell removes them before). The
 * kernel's maps are released, never unmapped: a view of the descriptor rings may be a reference on a mapping
 * the family itself holds. */
static void hw_kview_drop(rtbm_lane *s, struct rtbm_hw *hw)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	hw->kview = false;
	hw->txRegs = nullptr;
	hw->rxRegs = nullptr;
	hw->txDesc = nullptr;
	hw->rxDesc = nullptr;
	spin_unlock_irqrestore(&hw->lock, flags);
	s->dropRingMaps();
	OSSafeReleaseNULL(hw->txRegsMap);
	OSSafeReleaseNULL(hw->rxRegsMap);
	OSSafeReleaseNULL(hw->txDescMap);
	OSSafeReleaseNULL(hw->rxDescMap);
	OSSafeReleaseNULL(hw->txRegsMd);
	OSSafeReleaseNULL(hw->rxRegsMd);
	OSSafeReleaseNULL(hw->txDescMd);
	OSSafeReleaseNULL(hw->rxDescMd);
}

/* Rings stopped, the queues given back, then the paths deactivated: the installed extension's teardown,
 * without its wait for commands (in ring mode the kernel submits none). Idempotent. With the link gone the
 * same family calls are made (they complete with the link down) and no register access of this back end's
 * own. */
static void hw_stop(rtbm_lane *s, struct rtbm_hw *hw)
{
	bool started = hw->rxStarted || hw->txStarted;

	/* 1. stop the rings, receive first */
	if (hw->rxStarted) {
		tb_ReceiveQueue_stop(hw->rxq);
		hw->rxStarted = false;
	}
	if (hw->txStarted) {
		tb_TransmitQueue_stop(hw->txq);
		hw->txStarted = false;
	}
	/* 2. leave the queues a moment for their own stop work */
	if (started)
		IOSleep(RTBM_TD_SETTLE_MS);
	/* the kernel's views go before the queues are given back: what the family does with the memory behind
	 * them afterwards is not known */
	hw_kview_drop(s, hw);
	/* 3. give the rings back */
	if (hw->txAlloc) {
		tb_TransmitQueue_deallocate(hw->txq);
		hw->txAlloc = false;
	}
	if (hw->rxAlloc) {
		tb_ReceiveQueue_deallocate(hw->rxq);
		hw->rxAlloc = false;
	}
	/* 4. the paths: out of the router, then out of the family's tables (a synchronous deactivation also
	 *    deallocates; the second call then only returns an error) */
	if (hw->rxPath && hw->rxPathAlloc) {
		if (hw->rxActive)
			tb_Path_deactivateSynchronous(hw->rxPath);
		tb_Path_deallocate(hw->rxPath);
		hw->rxActive = false;
		hw->rxPathAlloc = false;
	}
	if (hw->txPath && hw->txPathAlloc) {
		if (hw->txActive)
			tb_Path_deactivateSynchronous(hw->txPath);
		tb_Path_deallocate(hw->txPath);
		hw->txActive = false;
		hw->txPathAlloc = false;
	}
}

/* Everything stopped, given back and deactivated: release. */
static void hw_release(rtbm_lane *s, struct rtbm_hw *hw)
{
	hw_stop(s, hw);
	if (hw->txDma) {
		hw->txDma->clearMemoryDescriptor(true);
		hw->txDma->release();
		hw->txDma = nullptr;
	}
	if (hw->rxDma) {
		hw->rxDma->clearMemoryDescriptor(true);
		hw->rxDma->release();
		hw->rxDma = nullptr;
	}
	OSSafeReleaseNULL(hw->txMapper);
	OSSafeReleaseNULL(hw->rxMapper);
	if (hw->txq) {
		tb_release(hw->txq);
		hw->txq = nullptr;
	}
	if (hw->rxq) {
		tb_release(hw->rxq);
		hw->rxq = nullptr;
	}
	if (hw->txPath) {
		tb_release(hw->txPath);
		hw->txPath = nullptr;
	}
	if (hw->rxPath) {
		tb_release(hw->rxPath);
		hw->rxPath = nullptr;
	}
	OSSafeReleaseNULL(hw->txBuf);
	OSSafeReleaseNULL(hw->rxBuf);
	hw->txDev = hw->rxDev = hw->txLen = hw->rxLen = 0;
	hw->txRing = hw->rxRing = 0;
}

/* ---- the hardware functions ------------------------------------------------------------------ */

/* Position's lock held; may sleep. The service's ring pair, its two paths with exact wire hops, its buffers
 * mapped for the controller. A refusal of an exact wire hop is -EBUSY (the shell's search for a free hop goes
 * on); so is a ring pair held already. Whatever was made is undone on failure. */
static int be_lane_alloc(struct lcore_lane *ln)
{
	rtbm_lane *s = svc_of(ln);
	struct rtbm_hw *hw = &s->fHw;
	IOThunderboltController *ctl = (IOThunderboltController *)s->fController;
	unsigned long flags;
	IOReturn r = kIOReturnSuccess;
	int ret;

	if (s->fTerminating || s->asleep())
		return -ENETDOWN;
	if (!OSCompareAndSwap(RTBM_PAIR_FREE, RTBM_PAIR_RING, &s->fPairMode))
		return -EBUSY;          /* the service's ring pair is held (a parked lane, or kernel-mediated mode) */
	/* A new lane on a link that is up: the flag is cleared under its lock, and only if neither the link's end
	 * nor a sleep has begun (both set their word before they set the flag, under this lock). */
	spin_lock_irqsave(&hw->lock, flags);
	if (s->fTerminating || s->asleep()) {
		spin_unlock_irqrestore(&hw->lock, flags);
		OSCompareAndSwap(RTBM_PAIR_RING, RTBM_PAIR_FREE, &s->fPairMode);
		return -ENETDOWN;
	}
	hw->gone = false;
	hw->kview = false;
	hw->pathsFirst = false;
	hw->size = ln->ring_size;
	hw->txSeen = hw->rxSeen = hw->txSw = 0;
	spin_unlock_irqrestore(&hw->lock, flags);

	/* transmit ring: driven from outside, frames of 4 KiB */
	ret = -ENOMEM;
	hw->txq = tb_TransmitQueue_withControllerAndWorkLoop(ctl, s->fWorkLoop);
	if (!hw->txq)
		goto fail;
	tb_TransmitQueue_enableRawMode(hw->txq, false);
	tb_TransmitQueue_setFlags(hw->txq, RTBM_QFLAG_OUTSIDE);
	tb_TransmitQueue_setQueueType(hw->txq, RTBM_QUEUE_TYPE);
	tb_TransmitQueue_setRingSize(hw->txq, ln->ring_size);
	tb_TransmitQueue_setMaxFrameSize(hw->txq, RTBM_FRAME);
	tb_TransmitQueue_enableE2EFlowControl(hw->txq, (ln->e2e & 1) != 0);
	ret = -EIO;
	if ((r = tb_TransmitQueue_allocate(hw->txq)) != kIOReturnSuccess) {
		RTBM_LOG("lane %u: transmit ring allocate 0x%x", ln->id, r);
		goto fail;
	}
	hw->txAlloc = true;
	if ((r = tb_TransmitQueue_getHopID(hw->txq, &hw->txRing)) != kIOReturnSuccess)
		goto fail;

	/* receive ring: frames open with start-of-frame code 1 and close with code 2 or 3; its end-to-end flow
	 * control takes its credits from our transmit ring */
	ret = -ENOMEM;
	hw->rxq = tb_ReceiveQueue_withControllerAndWorkLoop(ctl, s->fWorkLoop);
	if (!hw->rxq)
		goto fail;
	tb_ReceiveQueue_enableRawMode(hw->rxq, false);
	tb_ReceiveQueue_setFlags(hw->rxq, RTBM_QFLAG_OUTSIDE);
	tb_ReceiveQueue_setSOFPDFBitmask(hw->rxq, RTBM_RX_SOF_MASK);
	tb_ReceiveQueue_setEOFPDFBitmask(hw->rxq, RTBM_RX_EOF_MASK);
	tb_ReceiveQueue_setQueueType(hw->rxq, RTBM_QUEUE_TYPE);
	tb_ReceiveQueue_setRingSize(hw->rxq, ln->ring_size);
	tb_ReceiveQueue_setMaxFrameSize(hw->rxq, RTBM_FRAME);
	if (ln->e2e & 2)
		tb_ReceiveQueue_setTxE2EHopID(hw->rxq, hw->txRing);
	tb_ReceiveQueue_enableE2EFlowControl(hw->rxq, (ln->e2e & 2) != 0);
	ret = -EIO;
	if ((r = tb_ReceiveQueue_allocate(hw->rxq)) != kIOReturnSuccess) {
		RTBM_LOG("lane %u: receive ring allocate 0x%x", ln->id, r);
		goto fail;
	}
	hw->rxAlloc = true;
	if ((r = tb_ReceiveQueue_getHopID(hw->rxq, &hw->rxRing)) != kIOReturnSuccess)
		goto fail;

	/* The rings' mappers (only after allocate), kept for the buffers and for MEM_REG. Departure from the
	 * installed extension: it asked for a mapper at each DMA_MAP and MEM_REG call; here each is asked once,
	 * after the queues' allocation and before the paths', so that no family call is made at MEM_REG time.
	 * No command is made in ring mode (the installed extension made them and never submitted them). */
	hw->txMapper = tb_TransmitQueue_copyMapper(hw->txq);
	hw->rxMapper = tb_ReceiveQueue_copyMapper(hw->rxq);
	ret = -ENODEV;
	if (!hw->txMapper || !hw->rxMapper)
		goto fail;

	/* transmit path: host interface at our transmit ring's hop -> lane adapter at the exact wire hop */
	ret = -ENOMEM;
	hw->txPath = tb_Path_withController(ctl);
	if (!hw->txPath)
		goto fail;
	s->configurePath(hw->txPath, true);
	tb_Path_setSourceHopIDRange(hw->txPath, tb_hop_range(hw->txRing, hw->txRing));
	tb_Path_setDestinationHopIDRange(hw->txPath, tb_hop_range((uint16_t)ln->hop_out, (uint16_t)ln->hop_out));
	tb_Path_setSourcePort(hw->txPath, (IOThunderboltPort *)s->fNHIPort);
	tb_Path_setDestinationPort(hw->txPath, (IOThunderboltPort *)s->fLanePort);
	if ((r = tb_Path_allocate(hw->txPath)) != kIOReturnSuccess) {
		tb_release(hw->txPath);
		hw->txPath = nullptr;
		ret = -EBUSY;
		goto fail;
	}
	hw->txPathAlloc = true;
	if (tb_Path_getAllocatedDestinationHopID(hw->txPath) != ln->hop_out) {
		RTBM_LOG("lane %u: the transmit path got another wire hop than %u", ln->id, ln->hop_out);
		ret = -EIO;
		goto fail;
	}

	/* receive path: lane adapter at the peer's wire hop -> host interface at our receive ring's hop */
	ret = -ENOMEM;
	hw->rxPath = tb_Path_withController(ctl);
	if (!hw->rxPath)
		goto fail;
	s->configurePath(hw->rxPath, false);
	tb_Path_setSourceHopIDRange(hw->rxPath, tb_hop_range((uint16_t)ln->hop_in, (uint16_t)ln->hop_in));
	tb_Path_setDestinationHopIDRange(hw->rxPath, tb_hop_range(hw->rxRing, hw->rxRing));
	tb_Path_setSourcePort(hw->rxPath, (IOThunderboltPort *)s->fLanePort);
	tb_Path_setDestinationPort(hw->rxPath, (IOThunderboltPort *)s->fNHIPort);
	if ((r = tb_Path_allocate(hw->rxPath)) != kIOReturnSuccess) {
		tb_release(hw->rxPath);
		hw->rxPath = nullptr;
		ret = -EBUSY;
		goto fail;
	}
	hw->rxPathAlloc = true;

	/* The buffers, shared with the process, mapped for the controller as one range each. Made after the paths
	 * (the installed extension made them first): not a call into the family, and a refused wire hop, which the
	 * search for a free one meets on every claim, then costs no buffer. */
	ret = -ENOMEM;
	hw->txLen = (uint64_t)ln->tx_chunks * ln->chunk_bytes;
	hw->rxLen = (uint64_t)ln->rx_chunks * ln->chunk_bytes;
	hw->txBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, hw->txLen, 16384);
	hw->rxBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, hw->rxLen, 16384);
	if (!hw->txBuf || !hw->rxBuf || !hw->txBuf->getBytesNoCopy() || !hw->rxBuf->getBytesNoCopy())
		goto fail;
	/* zeroed here, whatever the allocator gives: the owner maps them, and whether this allocation always
	 * comes zero-filled is not something these sources establish */
	bzero(hw->txBuf->getBytesNoCopy(), (size_t)hw->txLen);
	bzero(hw->rxBuf->getBytesNoCopy(), (size_t)hw->rxLen);
	hw->txDma = rtbm_map_for_controller(hw->txMapper, hw->txBuf, hw->txLen, &hw->txDev);
	hw->rxDma = rtbm_map_for_controller(hw->rxMapper, hw->rxBuf, hw->rxLen, &hw->rxDev);
	if (!hw->txDma || !hw->rxDma) {
		RTBM_LOG("lane %u: a buffer did not map for the controller as one range", ln->id);
		goto fail;
	}

	ln->tx_ring = hw->txRing;
	ln->rx_ring = hw->rxRing;
	ln->hw = hw;
	/* ln->ktx.d and ln->krx.d are set by rings_start: the descriptor memory exists once the rings started */
	RTBM_LOG("lane %u: rings %u and %u, wire hops %u out %u in, ring size %u", ln->id, hw->txRing, hw->rxRing,
		 ln->hop_out, ln->hop_in, ln->ring_size);
	return 0;
fail:
	hw_release(s, hw);
	OSCompareAndSwap(RTBM_PAIR_RING, RTBM_PAIR_FREE, &s->fPairMode);
	return ret;
}

static void be_lane_free(struct lcore_lane *ln)
{
	rtbm_lane *s = svc_of(ln);

	hw_release(s, &s->fHw);
	ln->hw = nullptr;
	OSCompareAndSwap(RTBM_PAIR_RING, RTBM_PAIR_FREE, &s->fPairMode);
}

/* Lane's lock held; may sleep. Program the router for the lane's two paths, receive first, those not active
 * yet (synchronous: the family sleeps until the configuration is written). 0 or -EIO; what was activated stays
 * so, and rings_stop deactivates it. */
static int hw_paths_activate(struct lcore_lane *ln, struct rtbm_hw *hw)
{
	IOReturn r;

	if (!hw->rxActive) {
		if ((r = tb_Path_activateSynchronous(hw->rxPath)) != kIOReturnSuccess) {
			RTBM_LOG("lane %u: receive path activate 0x%x", ln->id, r);
			return -EIO;
		}
		hw->rxActive = true;
	}
	if (!hw->txActive) {
		if ((r = tb_Path_activateSynchronous(hw->txPath)) != kIOReturnSuccess) {
			RTBM_LOG("lane %u: transmit path activate 0x%x", ln->id, r);
			return -EIO;
		}
		hw->txActive = true;
	}
	return 0;
}

/* Lane's lock held; may sleep. The queues not started yet, receive first. The family's answer of the first that
 * refuses, kIOReturnSuccess when both run; `what` names it for the log. */
static IOReturn hw_queues_start(struct rtbm_hw *hw, const char **what)
{
	IOReturn r;

	if (!hw->rxStarted) {
		if ((r = tb_ReceiveQueue_start(hw->rxq)) != kIOReturnSuccess) {
			*what = "receive";
			return r;
		}
		hw->rxStarted = true;
	}
	if (!hw->txStarted) {
		if ((r = tb_TransmitQueue_start(hw->txq)) != kIOReturnSuccess) {
			*what = "transmit";
			return r;
		}
		hw->txStarted = true;
	}
	return kIOReturnSuccess;
}

/* A ring that is not valid, or that lacks the end-to-end flow control asked, is not used. */
static bool hw_ctrl_ok(const struct lcore_lane *ln, uint32_t txc, uint32_t rxc)
{
	return (txc & RTBM_CTRL_VALID) && (rxc & RTBM_CTRL_VALID) && (!(ln->e2e & 1) || (txc & RTBM_CTRL_E2E)) &&
	       (!(ln->e2e & 2) || (rxc & RTBM_CTRL_E2E));
}

/* Lane's lock held; may sleep. The queues started (receive, then transmit), the paths left for paths_on (the
 * core's order, R4); then the kernel's view. A queue that refuses to start while the paths are not active yet
 * gets them first, and is started again (the paths-first fallback: logged, INFO's RTBM_INFO_PATHS_FIRST). On failure
 * everything is undone. */
static int be_rings_start(struct lcore_lane *ln)
{
	rtbm_lane *s = svc_of(ln);
	struct rtbm_hw *hw = &s->fHw;
	unsigned long flags;
	const char *what = "a";
	IOReturn r;
	int ret = -EIO;
	uint32_t txc = 0, rxc = 0, rxm = 0;
	bool gone = false;

	if (rtbm_hw_is_gone(hw))
		return -ENETDOWN;
	r = hw_queues_start(hw, &what);
	if (r != kIOReturnSuccess && !hw->rxActive && !hw->txActive) {
		RTBM_LOG("lane %u: the %s ring would not start before the lane's paths are active (0x%x): the paths are activated first for this lane, the paths-first order (frames of a peer already sending may then land while the receive descriptors are posted)",
			 ln->id, what, r);
		hw->pathsFirst = true;
		if (hw_paths_activate(ln, hw))
			goto fail;
		r = hw_queues_start(hw, &what);
	}
	if (r != kIOReturnSuccess) {
		RTBM_LOG("lane %u: %s ring start 0x%x", ln->id, what, r);
		goto fail;
	}

	/* The kernel's own view of both rings, from the two copy calls (they exist once the rings started).
	 * Departure from the installed extension: it made the copy calls at each map request of the process; here
	 * they are made once, now, and the objects kept until the rings stop: MAP then makes its unique mappings
	 * from them with no family call, and nothing of the family is called under the map table's lock. */
	hw->txDescMd = tb_TransmitQueue_copyDescriptorMemory(hw->txq);
	hw->rxDescMd = tb_ReceiveQueue_copyDescriptorMemory(hw->rxq);
	hw->txRegsMd = tb_TransmitQueue_copyDeviceMemory(hw->txq);
	hw->rxRegsMd = tb_ReceiveQueue_copyDeviceMemory(hw->rxq);
	if (!hw->txDescMd || !hw->rxDescMd || !hw->txRegsMd || !hw->rxRegsMd) {
		RTBM_LOG("lane %u: the family gave no descriptor or register memory for a ring: the claim fails", ln->id);
		goto fail;
	}
	/* Descriptor rings: plain memory, in the default cache mode, the mode a process's mapping of them gets.
	 * Register pages: device memory, uncached (Device-nGnRnE), each a private mapping of its own so that
	 * the mode asked is the mode given. */
	hw->txDescMap = hw->txDescMd->map(kIOMapDefaultCache);
	hw->rxDescMap = hw->rxDescMd->map(kIOMapDefaultCache);
	hw->txRegsMap = hw->txRegsMd->map(kIOMapInhibitCache | kIOMapUnique);
	hw->rxRegsMap = hw->rxRegsMd->map(kIOMapInhibitCache | kIOMapUnique);
	if (!hw->txDescMap || !hw->rxDescMap || !hw->txRegsMap || !hw->rxRegsMap) {
		RTBM_LOG("lane %u: the kernel's view of the rings was refused (descriptors tx %d rx %d, registers tx %d rx %d): the claim fails, there is no fallback",
			 ln->id, hw->txDescMap != nullptr, hw->rxDescMap != nullptr, hw->txRegsMap != nullptr,
			 hw->rxRegsMap != nullptr);
		goto fail;
	}
	if (hw->txDescMap->getLength() < (IOByteCount)ln->ring_size * sizeof(struct rdmany_tb_desc) ||
	    hw->rxDescMap->getLength() < (IOByteCount)ln->ring_size * sizeof(struct rdmany_tb_desc) ||
	    hw->txRegsMap->getLength() < RTBM_REG_MIN || hw->rxRegsMap->getLength() < RTBM_REG_MIN) {
		RTBM_LOG("lane %u: a kernel view of the rings is shorter than the ring: the claim fails", ln->id);
		goto fail;
	}

	spin_lock_irqsave(&hw->lock, flags);
	if (hw->gone) {
		gone = true;
	} else {
		hw->txDesc = (struct rdmany_tb_desc *)hw->txDescMap->getVirtualAddress();
		hw->rxDesc = (struct rdmany_tb_desc *)hw->rxDescMap->getVirtualAddress();
		hw->txRegs = (volatile uint32_t *)hw->txRegsMap->getVirtualAddress();
		hw->rxRegs = (volatile uint32_t *)hw->rxRegsMap->getVirtualAddress();
		/* aligned 32-bit loads of the control words, as the library makes them */
		txc = hw->txRegs[RTBM_REG_CTRL / 4];
		rxc = hw->rxRegs[RTBM_REG_CTRL / 4];
		rxm = hw->rxRegs[RTBM_REG_MASKS / 4];
		hw->txCtrl = txc;
		hw->rxCtrl = rxc;
		hw->rxMasks = rxm;
		hw->txSeen = hw->rxSeen = hw->txSw = 0;
		hw->kview = true;
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	if (gone) {
		ret = -ENETDOWN;
		goto fail;
	}
	RTBM_LOG("lane %u: rings started; kernel view mapped; control words 0x%08x and 0x%08x (end-to-end flow control %s, %s), receive frame masks 0x%08x",
		 ln->id, txc, rxc, txc & RTBM_CTRL_E2E ? "on" : "off", rxc & RTBM_CTRL_E2E ? "on" : "off", rxm);
	/* Queues started before their paths whose control words do not say valid, or lack the flow control
	 * asked: taken as a refused start, as above. The paths are activated first (the paths-first order, the flag) and the
	 * words read again; nothing is stored into a ring's register page before its words say it is valid (a store
	 * into a ring the controller does not run is not known to be harmless on these Macs). Still not valid: the
	 * claim fails (a restart of the queues with the paths up is not tried). */
	if (!hw_ctrl_ok(ln, txc, rxc) && !hw->rxActive && !hw->txActive) {
		RTBM_LOG("lane %u: a ring started before the lane's paths does not say valid or lacks the flow control asked: the paths are activated first for this lane, the paths-first order, and its control words read again",
			 ln->id);
		hw->pathsFirst = true;
		if (hw_paths_activate(ln, hw))
			goto fail;
		spin_lock_irqsave(&hw->lock, flags);
		if (hw->gone) {
			gone = true;
		} else {
			txc = hw->txRegs[RTBM_REG_CTRL / 4];
			rxc = hw->rxRegs[RTBM_REG_CTRL / 4];
			rxm = hw->rxRegs[RTBM_REG_MASKS / 4];
			hw->txCtrl = txc;
			hw->rxCtrl = rxc;
			hw->rxMasks = rxm;
		}
		spin_unlock_irqrestore(&hw->lock, flags);
		if (gone) {
			ret = -ENETDOWN;
			goto fail;
		}
		RTBM_LOG("lane %u: with its paths: control words 0x%08x and 0x%08x, receive frame masks 0x%08x", ln->id, txc,
			 rxc, rxm);
	}
	if (!hw_ctrl_ok(ln, txc, rxc)) {
		RTBM_LOG("lane %u: a ring is not enabled, or lacks the end-to-end flow control asked: the claim fails", ln->id);
		goto fail;
	}
	ln->ktx.d = hw->txDesc;
	ln->krx.d = hw->rxDesc;
	return 0;
fail:
	ln->ktx.d = nullptr;
	ln->krx.d = nullptr;
	hw_stop(s, hw);
	return ret;
}

/* Lane's lock held (and maybe the position's). When it returns the rings are stopped and given back and the
 * paths deactivated: whether a queue's stop guarantees that the controller touches no buffer of the lane
 * any more is question C (the core releases the lane's orphans right after). */
static void be_rings_stop(struct lcore_lane *ln)
{
	rtbm_lane *s = svc_of(ln);

	hw_stop(s, &s->fHw);
}

/* Lane's lock held; may sleep. The core calls it once the receive ring has its descriptors (R4): the paths,
 * receive first, then transmit (none left to do when rings_start had to activate them first). On failure the
 * lane stays as it is (rings started); what was activated is deactivated by rings_stop at the lane's end. */
static int be_paths_on(struct lcore_lane *ln)
{
	struct rtbm_hw *hw = hw_of(ln);

	if (rtbm_hw_is_gone(hw))
		return -ENETDOWN;
	return hw_paths_activate(ln, hw);
}

/* The paths are deactivated in rings_stop, after the queues were stopped and given back (the head of this file). */
static int be_paths_off(struct lcore_lane *ln)
{
	return 0;
}

/* RTBM_CLAIM_EAGER (the eager claim: the process holds the descriptors from the start): the claim's receive
 * descriptors written before the paths, as the process would write them (the library's rx_post): descriptor d at
 * receive slot d, d = from .. from + n - 1 modulo the ring, address and zero word before the word, the posted bit
 * only; then a store barrier. The caller stores the index (lcore_kick). Under the lane's bell and rtbm_hw.lock, on a
 * lane nobody else can reach yet (the claimer's). False with no write: the kernel's view is gone, or n is not
 * below the ring's size. */
bool rtbm_hw_rx_fill(struct lcore_lane *ln, uint32_t from, uint32_t n)
{
	struct rtbm_hw *hw = hw_of(ln);
	u32 size = ln->ring_size, i, d;
	unsigned long flags, f2;
	bool ok = false;

	spin_lock_irqsave(&ln->bell, flags);
	spin_lock_irqsave(&hw->lock, f2);
	if (!hw->gone && hw->kview && hw->rxDesc && size && n < size && from < size &&
	    (uint64_t)size * RTBM_FRAME <= hw->rxLen) {
		for (i = 0; i < n; i++) {
			d = (from + i) % size;
			hw->rxDesc[d].addr = hw->rxDev + (u64)d * RTBM_FRAME;
			hw->rxDesc[d].time = 0;
			WRITE_ONCE(hw->rxDesc[d].word, RDMANY_TB_D_POSTED);
		}
		wmb();          /* the descriptors reach memory before the index store reaches the device */
		ok = true;
	}
	spin_unlock_irqrestore(&hw->lock, f2);
	spin_unlock_irqrestore(&ln->bell, flags);
	return ok;
}

/* The earliest position the controller may still hold: the index, or the first descriptor in a short window
 * just behind it that the software posted and the controller has not marked done. The index may lead the
 * done marks by one or two positions for an instant, and lag them by more: reporting the first unmarked
 * descriptor means "nothing pending" is never said while a descriptor the controller holds lacks its mark,
 * and a lag only makes the count high for an instant. The window never reaches the positions the software
 * owns beyond its published index (where a writer may have written descriptors it has not published yet),
 * and does not depend on when the kernel last looked. */
static u32 hw_held_from(const struct rdmany_tb_desc *d, u32 sw, u32 hw, u32 size)
{
	u32 behind = (hw + size - sw) % size;   /* positions behind the index on the software's side */
	u32 cap = behind ? behind - 1 : size - 1;
	u32 k = cap < RTBM_IDX_WINDOW ? cap : RTBM_IDX_WINDOW;
	u32 c = (hw + size - k) % size;

	for (; c != hw; c = (c + 1) % size) {
		u32 w = READ_ONCE(d[c].word);

		if ((w & RDMANY_TB_D_POSTED) && !(w & RDMANY_TB_D_DONE))
			return c;
	}
	return hw;
}

/* Under the lane's bell, or its lock alone (lcore_tx_pending). Short: one load, a walk of at most
 * RTBM_IDX_WINDOW descriptors, under rtbm_hw.lock; it waits for nothing else. */
static u32 be_idx_read(struct lcore_lane *ln, bool tx)
{
	struct rtbm_hw *hw = hw_of(ln);
	u32 size = ln->ring_size ? ln->ring_size : 1, w, sw, c, ret;
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	if (hw->gone || !hw->kview) {
		/* No register access. Both halves equal to the controller's half reported last: nothing pending
		 * (the frames die with the link, and the core lets the lane go at once) and no progress (no
		 * orphan is released on the strength of this answer: they go when the rings stop). */
		c = tx ? hw->txSeen : hw->rxSeen;
		spin_unlock_irqrestore(&hw->lock, flags);
		return (c << 16) | c;
	}
	if (tx) {
		w = hw->txRegs[RTBM_INDEX_OFFSET / 4];          /* one aligned 32-bit load */
		sw = (w >> 16) % size;                          /* software producer */
		c = hw_held_from(hw->txDesc, sw, (w & 0xFFFF) % size, size);
		hw->txSeen = c;
		hw->txSw = sw;
		ret = (sw << 16) | c;
	} else {
		w = hw->rxRegs[RTBM_INDEX_OFFSET / 4];
		sw = (w & 0xFFFF) % size;                       /* software consumer: posted up to here */
		c = hw_held_from(hw->rxDesc, sw, (w >> 16) % size, size);
		hw->rxSeen = c;
		ret = sw | (c << 16);
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	return ret;
}

/* Under the lane's bell: one aligned 32-bit store of the whole word, or nothing once the link is gone. */
static void be_idx_write(struct lcore_lane *ln, bool tx, u32 word)
{
	struct rtbm_hw *hw = hw_of(ln);
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	if (!hw->gone && hw->kview) {
		if (tx) {
			hw->txRegs[RTBM_INDEX_OFFSET / 4] = word;
			hw->txSw = (word >> 16) % (ln->ring_size ? ln->ring_size : 1);
		} else {
			hw->rxRegs[RTBM_INDEX_OFFSET / 4] = word;
		}
	}
	spin_unlock_irqrestore(&hw->lock, flags);
}

/* INFO and the status page: the transmit frames pending as the back end saw them last (its last load or
 * store of the index word), with no register access. Once the link is gone: none (the frames die with it). */
uint32_t rtbm_hw_seen_tx_pending(struct lcore_lane *ln)
{
	struct rtbm_hw *hw = hw_of(ln);
	u32 size = ln->ring_size ? ln->ring_size : 1, n = 0;
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	if (!hw->gone && hw->kview)
		n = (hw->txSw + size - hw->txSeen) % size;
	spin_unlock_irqrestore(&hw->lock, flags);
	return n;
}

static u64 be_slot_addr(struct lcore_lane *ln, bool tx, u32 slot)
{
	struct rtbm_hw *hw = hw_of(ln);

	return (tx ? hw->txDev : hw->rxDev) + (u64)slot * RTBM_FRAME;
}

/* H4: the link core's clear of a lane's own buffer at an adoption, before the new owner can map it (the core
 * says when and in which order: linkcore.h, buf_clear). Each buffer is one range of device addresses, txDev or rxDev on,
 * txLen or rxLen long (be_lane_alloc maps it so), and one range of kernel addresses, its getBytesNoCopy(): the bytes
 * of [addr, addr + len) that fall in it are zeroed through the latter; len 0 is the whole buffer. Plain memory, no
 * register access, so the link's state does not matter; it does not sleep. The controller's DMA into this memory is
 * coherent with the CPU on Apple silicon, as the core's own descriptor writes through the kernel's view assume. */
static void be_buf_clear(struct lcore_lane *ln, bool tx, u64 addr, u32 len)
{
	struct rtbm_hw *hw = hw_of(ln);
	IOBufferMemoryDescriptor *buf = tx ? hw->txBuf : hw->rxBuf;
	u64 dev = tx ? hw->txDev : hw->rxDev, blen = tx ? hw->txLen : hw->rxLen, from, to;
	uint8_t *va = buf ? (uint8_t *)buf->getBytesNoCopy() : nullptr;

	if (!va || !blen)
		return;
	if (!len) {
		bzero(va, (size_t)blen);
		return;
	}
	from = addr > dev ? addr : dev;
	to = addr + len < dev + blen ? addr + len : dev + blen;
	if (addr + len < addr || from >= to)
		return;                 /* outside the buffer (a registration a process aimed a descriptor at): not ours */
	bzero(va + (from - dev), (size_t)(to - from));
}

static u32 be_iommu(struct lcore_pos *pos)
{
	return RDMANY_TB_IOMMU_TRANSLATED;      /* the port's IOMMU: a wrong descriptor address is a kernel panic */
}

/* in the order of struct lcore_hw_ops (linkcore.h, without __KERNEL__) */
const struct lcore_hw_ops rtbm_mac_ops = {
	"mac",                  /* name */
	be_lane_alloc,
	be_lane_free,
	be_rings_start,
	be_rings_stop,
	be_paths_on,
	be_paths_off,
	nullptr,                /* peer_back: a Mac service ends with its link; a lost lane never comes back */
	be_idx_read,
	be_idx_write,
	be_slot_addr,
	be_iommu,
	nullptr,                /* tx_restart: Linux's AMD policy (restart_tx); without it the core restarts no ring */
	be_buf_clear,           /* buf_clear (H4): without it the core would adopt no lane */
	nullptr,                /* peer_listens: R1's tie-break never applies; a Mac may send a lane's first frame */
};
