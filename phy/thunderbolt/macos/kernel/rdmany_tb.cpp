// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * rdmany_tb.cpp - the Mac kernel extension rdmany_tb (bundle rdmany_tb.kext),
 * version 0.2.0, interface 4 (rdmany_tb-macos-abi.h): RDMA between two hosts
 * over a direct Thunderbolt cable, through the Mac's Thunderbolt host
 * interface rings.
 *
 * Services. One service per cable and channel: classes ..._Lane0 and
 * ..._Lane1, two empty subclasses of ..._Lane, each matched on the family's
 * object for a link to another host (IOThunderboltXDomainLink) by its own
 * personality and match category, beside the system's own drivers. Each
 * service holds one ring pair at most, its paths, its buffers, a status page,
 * a work loop and a gate of its own, and the link core's position (ring
 * mode). It ends when the link object is terminated; a replug makes new
 * services.
 *
 * Registry walk from the link:
 *   IOThunderboltController -> IOThunderboltPort (host interface adapter)
 *     -> IOThunderboltSwitch (the Mac's own router) -> IOThunderboltPort (lane
 *       adapter) -> IOThunderboltXDomainLink (our provider)
 * The port objects are retained at start and released at free; INFO answers
 * from values kept at start, also after the link went.
 * Paths:
 *   transmit: host interface adapter, hop = our transmit ring -> lane adapter,
 *             hop = our wire hop, in [8, Max Hop ID]
 *   receive:  lane adapter, hop = the peer's transmit wire hop -> host
 *             interface adapter, hop = our receive ring
 * Each host programs only its own router.
 *
 * Two modes. Kernel-mediated: the extension submits every frame through the
 * family's commands (the installed extension's code, every decision taken by
 * kmed.c: quiet until heard, park with frames pending, adoption, loss, sleep
 * and wake). Ring mode: the Linux link core (linkcore.c, compiled in place) over
 * the Mac back end of hw_mac.cpp. The user client is the front end of both.
 * NOTES.md says which calls run in which order under which lock.
 *
 * Contexts (kernel-mediated). Both queues are created on OUR work loop, so the
 * family calls our completions on our work loop's thread with its gate
 * closed: they are serialized with every gated operation. They also run
 * inside a submit we make under the gate, on our own thread (the gate is
 * recursive): measured on the bench (NOTES.md 6), only during a claim's
 * posting burst and one level deep; a claim that ignored them would lose the
 * completions of frames that came while it posted its receive commands. So a
 * command is counted before its submit, and no receive command is submitted
 * from a completion that runs inside the claim's posting (kmed.h, "The
 * claim's posting"). The claim posts the commands but the last before its
 * paths are active, when no frame can land. The family's own calls take the controller's gate
 * inside.
 *
 * Teardown (kernel-mediated). Stopping a queue whose work loop is not the
 * controller's does not complete the outstanding commands in the caller: it
 * schedules their completion, with the aborted status, on the queue's work
 * loop. Every command holds a reference on its queue. So the order is: stop
 * both queues (our gate open), sleep on our gate until every outstanding
 * command has come back, deallocate the queues, deactivate and deallocate the
 * paths, and only then release the commands, the queues and the buffers. If
 * the commands do not come back in time, nothing is freed and the service
 * refuses further use until the next restart. A teardown never runs on our
 * work loop's thread: it waits for completions delivered there.
 *
 * Termination. Once the link's termination has begun the system never calls
 * the user client's close or death entry again: every clean-up of an owner is
 * also reached from the termination path (the client's stop(), and the
 * service's stop() as a last resort). willTerminate, didTerminate and stop
 * run on the system's one termination thread with the provider's work-loop
 * gate held, which may be the gate the family's own calls take. So
 * willTerminate does only what waits for no thread that may be inside a call
 * into the family: the terminating flag, link_alive cleared, the back end's
 * flag, the owner's register-page maps removed (rtbm_hw.lock and fMapLock,
 * never held across such a call). stop() does the rest. What it waits for
 * on a thread that may be inside such a call is bounded, and past the bound
 * left to that thread: a janitor pass inside the link core (then that pass
 * ends the position) and a teardown on another thread, the janitor's
 * included (polled from outside the gate), each at most RTBM_DETACH_WAIT_MS;
 * the first acquisition of the service's gate at most RTBM_TERM_GATE_MS
 * (attemptAction; past it the service keeps itself and gives up what needs
 * the gate). Taking the gate again after a commandSleep inside stop()'s own
 * teardown, and OP_TD_BEGIN's wait for a claimer's fBusy, are not bounded
 * (see stop()). The release on
 * an owner's behalf takes the position's lock: an owned lane is never one
 * the janitor calls the family for. It does not wait for the janitor's
 * timer.
 *
 * No kernel address leaves the extension: INFO, the status page, the registry
 * and the log carry small numbers, port numbers, states, counts and return
 * codes only.
 */
#include "rdmany_tb_priv.h"

/* The systems this extension was tried on, and the start's decision, are plain C in kmed.c (rtbm_tried_on,
 * rtbm_system_check; kmed.h says why a service attaches on every system by default), so that the model
 * tests reach them. */


/* ---- the operations run under the service's command gate (kernel-mediated mode) ------------------------- */

enum {
	OP_K_CLAIM = 1, OP_K_SETUP, OP_K_OPEN_TX, OP_K_OPEN_RX, OP_ACT_BEGIN, OP_ACT_FAIL, OP_START_RINGS,
	OP_SEND, OP_ECHO, OP_K_SETUP_FAILED, OP_K_RELEASE, OP_K_TICK, OP_K_LINK_LOST, OP_K_WAKE, OP_K_ADMIN,
	OP_K_TAKE, OP_K_INFO, OP_K_STATUS, OP_K_STATE, OP_K_DESC_MD, OP_K_BUF_MD,
	OP_TD_BEGIN, OP_TD_WAIT, OP_TD_FREE, OP_TD_LEAK, OP_DETACH, OP_K_TAKE_JAN, OP_K_KEEP, OP_K_TEARING,
	OP_K_POST_EARLY,
};

/* ---- small helpers ------------------------------------------------------------------------------ */

static uint32_t num_prop(IORegistryEntry *e, const char *key, uint32_t dflt)
{
	OSNumber *n = OSDynamicCast(OSNumber, e ? e->getProperty(key) : nullptr);

	return n ? n->unsigned32BitValue() : dflt;
}

/* a boolean, or a number (non-zero is true); anything else, or nothing, is false */
static bool bool_prop(OSObject *o)
{
	OSBoolean *b = OSDynamicCast(OSBoolean, o);
	OSNumber *n = OSDynamicCast(OSNumber, o);

	if (b)
		return b->isTrue();
	return n && n->unsigned64BitValue() != 0;
}

static uint64_t now_ns(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* "Domain UUID" as the family publishes it (text, 32 hex digits, dashes allowed): 16 bytes, or all zero
 * (unknown) */
static void parse_uuid(const char *s, uint8_t out[16])
{
	uint8_t u[16];
	unsigned int n = 0;

	bzero(out, 16);
	for (; s && *s && n < 32; s++) {
		int d;

		if (*s == '-')
			continue;
		if ((d = hex_digit(*s)) < 0)
			return;
		if (n & 1)
			u[n / 2] = (uint8_t)(u[n / 2] | d);
		else
			u[n / 2] = (uint8_t)(d << 4);
		n++;
	}
	if (n == 32 && (!s || !*s))
		memcpy(out, u, 16);
}

IOReturn rtbm_errno_ret(int err)
{
	switch (err < 0 ? -err : err) {
	case 0:          return kIOReturnSuccess;
	case EAGAIN:     return kIOReturnBusy;
	case EBUSY:      return kIOReturnExclusiveAccess;
	case ENOTCONN:   return kIOReturnNotResponding;
	case ESHUTDOWN:  return kIOReturnOffline;
	case ENETDOWN:   return kIOReturnNotAttached;
	case EPERM:      return kIOReturnNotPermitted;
	case EACCES:     return kIOReturnNotPrivileged;
	case EINVAL:     return kIOReturnBadArgument;
	case ENOENT:     return kIOReturnNotFound;
	case ENOSPC:     return kIOReturnNoSpace;
	case ENOMEM:     return kIOReturnNoMemory;
	case EOPNOTSUPP: return kIOReturnUnsupported;
	case ENODEV:     return kIOReturnNoDevice;
	case EIO:        return kIOReturnIOError;
	default:         return kIOReturnError;
	}
}

IOReturn rtbm_kmed_ret(enum kmed_res r)
{
	switch (r) {
	case KMED_OK:          return kIOReturnSuccess;
	case KMED_AGAIN:       return kIOReturnBusy;
	case KMED_BUSY:        return kIOReturnExclusiveAccess;
	case KMED_NOTCONN:     return kIOReturnNotResponding;
	case KMED_OFFLINE:     return kIOReturnOffline;
	case KMED_NOTREADY:    return kIOReturnNotReady;
	case KMED_GONE:        return kIOReturnNotAttached;
	case KMED_LEAKED:      return kIOReturnNotPermitted;
	case KMED_PERM:        return kIOReturnNotPermitted;
	case KMED_PRIV:        return kIOReturnNotPrivileged;
	case KMED_BAD:         return kIOReturnBadArgument;
	case KMED_NOTFOUND:    return kIOReturnNotFound;
	case KMED_NOSPACE:     return kIOReturnNoSpace;
	case KMED_UNSUPPORTED: return kIOReturnUnsupported;
	}
	return kIOReturnError;
}

RTBM_ASSERT(RTBM_UNLOCKED_DESC == RDMANY_TB_UNLOCKED_DESC && RTBM_UNLOCKED_REGS == RDMANY_TB_UNLOCKED_REGS,
	    "unlock levels: the interface's are the link core's");

/* ---- the module: start and stop, controllers, lane numbers -------------------------------------- */

static IOLock *rtbm_ctl_lock;
static struct rtbm_ctl_slot {
	bool used;
	uint64_t id;                    /* the controller's registry entry ID */
	struct lcore_ctl ctl;
} rtbm_ctls[RTBM_MAX_CTLS];
static volatile SInt32 rtbm_lane_ids;

/* the controller's structure, made at its first service and kept until the module stops; named by a small
 * number, never an address */
static struct lcore_ctl *rtbm_ctl_for(uint64_t id)
{
	struct lcore_ctl *c = nullptr;
	unsigned int i;

	if (!rtbm_ctl_lock)
		return nullptr;
	IOLockLock(rtbm_ctl_lock);
	for (i = 0; i < RTBM_MAX_CTLS && !c; i++)
		if (rtbm_ctls[i].used && rtbm_ctls[i].id == id)
			c = &rtbm_ctls[i].ctl;
	for (i = 0; i < RTBM_MAX_CTLS && !c; i++)
		if (!rtbm_ctls[i].used) {
			char name[32];

			snprintf(name, sizeof(name), "controller %u", i);
			lcore_ctl_init(&rtbm_ctls[i].ctl, name, false);
			rtbm_ctls[i].id = id;
			rtbm_ctls[i].used = true;
			c = &rtbm_ctls[i].ctl;
		}
	IOLockUnlock(rtbm_ctl_lock);
	return c;
}

/* the module's start and stop routines (kmod_info.c): before any service starts, after the last stopped */
extern "C" kern_return_t rdmany_tb_module_start(kmod_info_t *ki, void *data)
{
	if (rtbm_kshim_init())
		return KERN_FAILURE;
	rtbm_ctl_lock = IOLockAlloc();
	if (!rtbm_ctl_lock) {
		rtbm_kshim_fini();
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
}

extern "C" kern_return_t rdmany_tb_module_stop(kmod_info_t *ki, void *data)
{
	if (rtbm_ctl_lock) {
		IOLockFree(rtbm_ctl_lock);
		rtbm_ctl_lock = nullptr;
	}
	rtbm_kshim_fini();
	return KERN_SUCCESS;
}

/* ---- the link core's environment (linkcore.h; NOTES.md 4) ----------------------------------------------- */

extern "C" {
/* a lost lane reports nothing pending and goes at once; no verdict on a Mac controller in this version */
unsigned int lcore_lost_teardown_ms = 0;
unsigned int lcore_stuck_ms = 0;
/* no stall verdict either (the link core's lcore_stall_look(), from Linux's AMD routers): the janitor then makes
 * no load of an owned lane's index words; a lane parked with frames pending is still looked at, as before */
unsigned int lcore_stall_ms = 0;
/* restart_tx (a kept transmit ring enabled anew at its adoption, for AMD's routers): never here; the back end
 * has no tx_restart, without which the core never restarts a ring whatever this says */
int lcore_restart_tx = 0;
/* keep_one (the link core: of one owner's lanes only the lowest kept toward a peer that
 * makes its lanes anew, for AMD's routers): 0, off at every position, as restart_tx above; a kept lane is still only
 * what a claim with RTBM_CLAIM_KEEP asked for */
int lcore_keep_one = 0;
/* the automatic reset of a host interface's function (the link core: a controller judged
 * stuck is unbound, reset and bound again, for AMD's routers on Linux): 0, off. No Mac back end gives the core a reset
 * operation (struct lcore_ctl_ops), and a Mac's Thunderbolt controller belongs to the system's own driver */
int lcore_auto_reset = 0;
/* rx_last_after_paths (the link core's): 0, off, and it must stay 0 here. The core,
 * when on, shows the controller a fresh lane's receive descriptors but the last until its paths, then the last one from
 * lcore_paths. This shell does the same itself, in both claim forms (ringClaimL: the kernel's posts of slots 0 .. ring-3,
 * the paths, then the post of slot ring-2; with RTBM_CLAIM_EAGER the fill and its kick, the paths, the last fill and its
 * kick), and the eager form is out of the core's reach (the process owns the index). With both on, the core would hold
 * back slot ring-3 of the shell's first posts and show it at the paths, and the shell's own last post would show slot
 * ring-2 after it: two receive index writes after the paths instead of one, and the core's line would call the first
 * "the last". NOTES.md section 4; test_mac_ring's t_rx_last_once */
int lcore_rx_last_after_paths = 0;
/* lanes_max (the link core's): 0, no cap at every position, whatever pos->lanes_max
 * says (never set here: zeroed position). A service holds one ring pair (the back end's lane_alloc answers -EBUSY for
 * a second lane), so a cap of 1 would change nothing but the answer: a claim beside a parked lane of other wire hops
 * would get the cap's -ENOSPC (with a line about AMD's routers) before the back end's -EBUSY, so that the REMAKE claim,
 * which tears that parked lane down on -EBUSY (remakeParked), and the first-free walk, which goes on to the next wire
 * hop on -EBUSY (ringClaimTry), would both stop there. test_mac_ring's t_lanes_max */
int lcore_lanes_max = 0;
/* keep_alone (keep_one across owners): the Linux default, 1; inert here, where keep_one acts nowhere (lcore_keep_one 0,
 * and no position keeps lanes but by RTBM_CLAIM_KEEP) */
int lcore_keep_alone = 1;
/* keep_one_grace_ms: how long a drained lane released by its owner stays a sink at a position that keeps no lane
 * (the core's LCORE_GO_UNKEPT: a Mac position, keep_paths false, unless the claim asked RTBM_CLAIM_KEEP), so that what
 * the peer still sends is taken instead of waiting at the peer for a receive descriptor; a claim during it gets a
 * fresh lane. The Linux default, and the same bound as kernel-mediated mode's grace (RTBM_RELEASE_GRACE_MS, kmed.c),
 * so that both modes of the extension, and both ends of a cable, wait alike (NOTES.md section 7) */
unsigned int lcore_keep_one_grace_ms = RTBM_RELEASE_GRACE_MS;
static_assert(RTBM_RELEASE_GRACE_MS == LCORE_KEEP_ONE_GRACE_MS, "ring mode's grace and kernel-mediated mode's differ");
/* R1's tie-break (two ends that may both not send a lane's first frame): the Linux defaults. Inert on a Mac: a Mac
 * may send first, and its back end gives the core no peer_listens */
unsigned int lcore_tiebreak = 1;
unsigned int lcore_tiebreak_ms = LCORE_TIEBREAK_MS;

/* the core's own status page of a lane: kernel only, never mapped to a process */
void *lcore_env_page_alloc(void)
{
	return IOMallocZero(4096);
}

void lcore_env_page_free(void *page)
{
	if (page)
		IOFree(page, 4096);
}

void lcore_env_janitor_arm(struct lcore_pos *pos, unsigned int ms)
{
	((rtbm_lane *)pos->hw)->janitorArm(ms);
}

void lcore_env_lane_zap(struct lcore_lane *ln, bool all)
{
	((rtbm_lane *)ln->pos->hw)->zapOwner(ln, all);
}

void lcore_env_port_event(struct lcore_pos *pos, bool up)
{
	(void)pos;
	(void)up;
}

unsigned int lcore_env_lane_id_get(void)
{
	UInt32 id;

	do {
		id = (UInt32)OSIncrementAtomic(&rtbm_lane_ids) + 1;
	} while (!id);
	return id;
}

void lcore_env_lane_id_put(unsigned int id)
{
	(void)id;       /* lane numbers appear in the log only */
}

u64 lcore_env_now_ms(void)
{
	return now_ns() / 1000000ull;
}

/* The reset's environment (lcore_auto_reset is 0 here, so the core never arms a reset step nor asks for one): kept as
 * the core declares it, and inert */
void lcore_env_reset_arm(struct lcore_ctl *ctl, unsigned int ms)
{
	(void)ctl;
	(void)ms;
}

unsigned int lcore_env_users(struct lcore_pos *pos)
{
	(void)pos;
	return 0;       /* read only by the reset's policy, which is off on a Mac */
}

bool lcore_env_reset_uevent(struct lcore_pos *pos, const char *function, const char *reading, char *dev, size_t len)
{
	(void)pos;
	(void)function;
	(void)reading;
	if (dev && len)
		dev[0] = 0;
	return false;   /* nothing to send a reset request on */
}
}

/* ---- classes ------------------------------------------------------------------------------------------ */

OSDefineMetaClassAndStructors(ai_maurienne_rdma_anywhere_tb_Lane, IOService)
OSDefineMetaClassAndStructors(ai_maurienne_rdma_anywhere_tb_Lane0, ai_maurienne_rdma_anywhere_tb_Lane)
OSDefineMetaClassAndStructors(ai_maurienne_rdma_anywhere_tb_Lane1, ai_maurienne_rdma_anywhere_tb_Lane)
OSDefineMetaClassAndStructors(ai_maurienne_rdma_anywhere_tb_Client, IOUserClient)

/* ---- start --------------------------------------------------------------------------------------------- */

/* The start's check (kmed.h): attach on every system by default; on one not in rtbm_tried_on, one line asking for a
 * report (once per load of the module: every service of every cable starts here; each one's "attached" line says
 * it too), and fUntested (INFO's RTBM_INFO_UNTESTED_SYSTEM, the registry's RTBM_PROP_UNTESTED); the personality's
 * RTBM_PROP_REFUSE_UNTESTED refuses there. */
static volatile UInt32 rtbm_untested_said;

bool rtbm_lane::systemCheck()
{
	bool refuse = bool_prop(getProperty(RTBM_PROP_REFUSE_UNTESTED));
	uint32_t maj = (uint32_t)version_major, mnr = (uint32_t)version_minor, rev = (uint32_t)version_revision;
	uint32_t v = rtbm_system_check(maj, mnr, rev, refuse), mmaj = 0, mmin = 0;
	const struct rtbm_tried *t = &rtbm_tried_on[rtbm_tried_n - 1];     /* the table's latest system */
	char sys[24];

	if (rtbm_macos_of(maj, mnr, &mmaj, &mmin))
		snprintf(sys, sizeof(sys), "macOS %u.%u", mmaj, mmin);
	else
		snprintf(sys, sizeof(sys), "macOS (not named)");
	fUntested = (v & RTBM_SYS_UNTESTED) != 0;
	if (fUntested && !(v & RTBM_SYS_ATTACH))
		RTBM_LOG("untested %s (Darwin %u.%u.%u): not attaching, as \"" RTBM_PROP_REFUSE_UNTESTED "\" asks; tried on %u systems, the latest %s %s (Darwin %u.%u.%u) on a %s",
			 sys, maj, mnr, rev, rtbm_tried_n, t->system, t->build, t->major, t->minor, t->revision, t->machine);
	else if (fUntested && OSCompareAndSwap(0, 1, &rtbm_untested_said))
		RTBM_LOG("untested %s (Darwin %u.%u.%u; the macOS version is named from it): please report the result (the Mac's model, the macOS version and build, this extension's version " RTBM_VERSION ", what ran); tried on %u systems, the latest %s %s (Darwin %u.%u.%u) on a %s; attaching",
			 sys, maj, mnr, rev, rtbm_tried_n, t->system, t->build, t->major, t->minor, t->revision, t->machine);
	return (v & RTBM_SYS_ATTACH) != 0;
}

bool rtbm_lane::findTopology()
{
	fLanePort = fLink->getProvider();
	fSwitch = fLanePort ? fLanePort->getProvider() : nullptr;
	fNHIPort = fSwitch ? fSwitch->getProvider() : nullptr;
	fController = fNHIPort ? fNHIPort->getProvider() : nullptr;
	if (!fLanePort || !fLanePort->metaCast("IOThunderboltPort") ||
	    !fSwitch || !fSwitch->metaCast("IOThunderboltSwitch") ||
	    !fNHIPort || !fNHIPort->metaCast("IOThunderboltPort") ||
	    !fController || !fController->metaCast("IOThunderboltController")) {
		RTBM_LOG("unexpected registry shape above the link, not attaching");
		return false;
	}
	if (num_prop(fNHIPort, "Adapter Type", 0) != RTBM_ADAPTER_HOST_IF) {
		RTBM_LOG("host interface port adapter type %u, expected %u", num_prop(fNHIPort, "Adapter Type", 0),
			 RTBM_ADAPTER_HOST_IF);
		return false;
	}
	return true;
}

/* The three properties of interface 4, read once: missing or unreadable means 0, off, and the default bound. */
void rtbm_lane::readPersonality()
{
	OSNumber *t = OSDynamicCast(OSNumber, getProperty(RTBM_PROP_TRUST_MAX));
	OSNumber *l = OSDynamicCast(OSNumber, getProperty(RTBM_PROP_REG_LIMIT_MB));

	fChannel = num_prop(this, RTBM_PROP_CHANNEL, 0);
	fTrustCeiling = rtbm_trust_ceiling(t != nullptr, t ? t->unsigned64BitValue() : 0);
	fRouterSwitch = bool_prop(getProperty(RTBM_PROP_ROUTER)) ? 1 : 0;
	fRegLimitMB = l ? l->unsigned32BitValue() : 0;
	/* the administrator's group of claimers: a 32-bit number, or nothing. Present but anything else (a string,
	 * a name, a number above 32 bits) closes the claim to administrators rather than opening it to all (the start
	 * line says so) */
	{
		OSObject *go = getProperty(RTBM_PROP_GROUP);
		OSNumber *g = OSDynamicCast(OSNumber, go);
		int r = rtbm_group_read(go != nullptr, g != nullptr, g ? g->unsigned64BitValue() : 0, &fGroup);

		fGroupSet = r != 0;
		fGroupOk = r > 0;
	}
}

void rtbm_lane::cacheTopology()
{
	OSNumber *rs = OSDynamicCast(OSNumber, fLanePort->getProperty("Route String"));
	OSString *u = OSDynamicCast(OSString, fLink->getProperty("Domain UUID"));

	fRouteString = rs ? rs->unsigned64BitValue() : 0;
	fLanePortNo = num_prop(fLanePort, "Port Number", 0);
	fNHIPortNo = num_prop(fNHIPort, "Port Number", 0);
	fNHIMaxCredits = num_prop(fNHIPort, "Max Credits", 0);
	fLinkSpeed = num_prop(fLanePort, "Current Link Speed", 0);
	fLinkWidth = num_prop(fLanePort, "Current Link Width", 0);
	fMaxHop = num_prop(fLink, "Max Hop ID", 15);
	fRouterVersion = num_prop(fSwitch, "Thunderbolt Version", 0);
	parse_uuid(u ? u->getCStringNoCopy() : nullptr, fRemoteUUID);
}

bool rtbm_lane::start(IOService *provider)
{
	struct lcore_ctl *ctl;

	if (!systemCheck())
		return false;
	if (!IOService::start(provider))
		return false;
	fLink = provider;
	if (!findTopology())
		return false;
	fLink->retain();
	fLanePort->retain();
	fSwitch->retain();
	fNHIPort->retain();
	fController->retain();
	fRetained = true;
	readPersonality();
	cacheTopology();
	/* For the reading of termination's locks only (nothing below depends on it): the link object's work loop
	 * against each provider's, "same", "other" or "none". */
	{
		IOWorkLoop *lw = fLink->getWorkLoop();
		const char *w[4];
		IOService *pv[4] = { fLanePort, fSwitch, fNHIPort, fController };

		for (int i = 0; i < 4; i++) {
			IOWorkLoop *pw = pv[i]->getWorkLoop();

			w[i] = !pw ? "none" : pw == lw ? "same" : "other";
		}
		RTBM_LOG("channel %u: the link's work loop (%s) against the lane port's: %s, the switch's: %s, the "
			 "host interface port's: %s, the controller's: %s", fChannel, lw ? "present" : "none", w[0], w[1],
			 w[2], w[3]);
	}

	fWorkLoop = IOWorkLoop::workLoop();
	fGate = fWorkLoop ? IOCommandGate::commandGate(this) : nullptr;
	if (!fGate || fWorkLoop->addEventSource(fGate) != kIOReturnSuccess)
		return false;
	fJanitorLoop = IOWorkLoop::workLoop();
	fJanitor = fJanitorLoop ? IOTimerEventSource::timerEventSource(this, &rtbm_lane::janitorFire) : nullptr;
	if (!fJanitor || fJanitorLoop->addEventSource(fJanitor) != kIOReturnSuccess)
		return false;
	fJanitorAdded = true;
	fMapLock = IOLockAlloc();
	fJanLock = IOLockAlloc();
	fClaimLock = IOLockAlloc();
	fPubLock = IOLockAlloc();
	if (!fMapLock || !fJanLock || !fClaimLock || !fPubLock)
		return false;
	fStatusBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, RTBM_STATUS_BYTES,
							   16384);
	if (!fStatusBuf)
		return false;
	fStatus = (struct rtbm_status *)fStatusBuf->getBytesNoCopy();
	bzero(fStatus, RTBM_STATUS_BYTES);
	fStatus->status_abi = RTBM_ABI;
	fStatus->link_alive = 1;
	fRxLog = (uint32_t *)((uint8_t *)fStatus + RTBM_RX_LOG_OFFSET);
	kmed_init(&fK);

	/* ring mode: the link core's position (NOTES.md 4) */
	spin_lock_init(&fHw.lock);
	lcore_pos_init(&fPos, &rtbm_mac_ops, this);
	fPos.present = true;
	fPos.send_first = true;         /* a Mac may send a lane's first frame */
	fPos.keep_paths = false;        /* a drained lane does not outlive its owner */
	fPos.revive = false;            /* the service ends with its link: a lost lane never comes back */
	fPos.drop_pending = false;
	fPos.max_hop_out = fPos.max_hop_in = fMaxHop;
	memcpy(fPos.remote_uuid, fRemoteUUID, 16);
	/* local_uuid stays unknown (zero): the core does not use it, and reading it means a walk of the
	 * controller's children, which nothing else here needs */
	fPos.route = fRouteString;
	fPos.link_speed = fLinkSpeed;
	fPos.link_width = fLinkWidth;
	snprintf(fPos.where, sizeof(fPos.where), "lane port %u channel %u", fLanePortNo, fChannel);
	fPosReady = true;
	ctl = rtbm_ctl_for(fController->getRegistryEntryID());
	if (ctl)
		lcore_pos_attach(&fPos, ctl);

	/* the sleep notice: a priority client of the root domain; without it ring mode is not offered */
	fSleepNote = registerPrioritySleepWakeInterest(&rtbm_lane::powerNote, this, nullptr);
	if (!fSleepNote) {
		RTBM_LOG("channel %u: no sleep notice could be registered: ring mode is not offered (trust ceiling 0)",
			 fChannel);
		fTrustCeiling = RTBM_TRUST_KMED;
	}

	setProperty("IOUserClientClass", RTBM_CLASS_CLIENT);
	setProperty(RTBM_PROP_ABI, (unsigned long long)RTBM_ABI, 32);
	setProperty(RTBM_PROP_VERSION, RTBM_VERSION);
	setProperty(RTBM_PROP_LANE_PORT, (unsigned long long)fLanePortNo, 32);
	setProperty(RTBM_PROP_NHI_PORT, (unsigned long long)fNHIPortNo, 32);
	setProperty(RTBM_PROP_ROUTE, (unsigned long long)fRouteString, 64);
	setProperty(RTBM_PROP_UNTESTED, (unsigned long long)(fUntested ? 1 : 0), 32);
	publish();
	/* "rdmany_tb Channel" and the three interface 4 properties come with the personality and stay as they are */
	{
		char who[48];

		if (fGroupSet && fGroupOk)
			snprintf(who, sizeof(who), "administrators and group %u", fGroup);
		else if (fGroupSet)
			snprintf(who, sizeof(who), "administrators only (bad group)");
		else
			snprintf(who, sizeof(who), "any user");
		RTBM_LOG("attached (" RTBM_VERSION ", channel %u): lane port %u, host interface port %u, link speed %u, max hop id %u, host interface max credits %u, trust ceiling %u, router access %u, claims by %s%s",
			 fChannel, fLanePortNo, fNHIPortNo, fLinkSpeed, fMaxHop, fNHIMaxCredits, fTrustCeiling, fRouterSwitch,
			 who, fUntested ? ", on an untested system (please report the result)" : "");
	}
	registerService();
	return true;
}

/* ---- the end of a link, sleep, the end of the service ----------------------------------------------------- */

/* The link went (reason PEER: willTerminate) or the Mac is going to sleep (reason HOST: the sleep notice). The
 * controller's register block may lose power at any moment now. In this order: link_alive cleared, the back
 * end's own register accesses stopped, the owner's register-page maps removed. No call into the family, no
 * gate, no lock of the link core: only rtbm_hw.lock and fMapLock, which no thread holds across a call into
 * the family. Idempotent. The lanes are told later, by linkLostBook (at stop(), or at the wake). */
void rtbm_lane::linkGone(uint32_t reason)
{
	/* first of all: a process that reads this word before every register store stops storing */
	if (fStatus)
		fStatus->link_alive = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	/* then no register access of the kernel's own (the flag is set under the lock those accesses take) */
	rtbm_hw_set_gone(&fHw);
	/* then the owner's register-page maps go; no ring memory is mapped from now on */
	if (fMapLock) {
		IOLockLock(fMapLock);
		if (reason == RTBM_END_PEER)
			fLinkGone = true;
		if (fOwner)
			dropMapsL(fOwner, true, fOwner->fDead != 0);
		IOLockUnlock(fMapLock);
	}
	if (fPairMode == RTBM_PAIR_RING) {
		fRingReason = reason;
		fRegsGone = true;
	}
	if (fStatus && fPairMode != RTBM_PAIR_FREE) {
		fStatus->state = RTBM_ST_LOST;
		fStatus->reason = reason;
		if (fPairMode == RTBM_PAIR_RING)
			fStatus->regs_revoked = 1;
	}
}

/* The lanes told that the link went: kernel-mediated, kmed's "link lost" (the lane LOST, a teardown decided
 * over whatever is pending, run by whoever takes it); ring mode, the core's peer gone (lanes lost; with the
 * back end's flag set they report nothing pending). Takes the service's gate and the link core's locks:
 * never from willTerminate or the sleep notice. */
void rtbm_lane::linkLostBook(uint32_t reason)
{
	if (fGate)
		runOp(OP_K_LINK_LOST, (void *)(uintptr_t)reason);
	if (fPosReady)
		lcore_pos_peer(&fPos, false);
}

void rtbm_lane::removeSleepNote()
{
	IONotifier *n = fSleepNote;

	if (n) {
		fSleepNote = nullptr;
		n->remove();    /* synchronous with the handler, which takes no gate and no core lock */
	}
}

/* The link's service is being torn down (the cable was pulled, or the other host restarted): the
 * controller's register block may lose power at any moment now. This runs before stop(), on the system's
 * termination thread. Only the protective steps (linkGone): nothing here waits for a thread that may be
 * inside a call into the family. Fails safe if called more than once. */
bool rtbm_lane::willTerminate(IOService *provider, IOOptionBits options)
{
	if (OSCompareAndSwap(0, 1, &fTerminating))
		linkGone(RTBM_END_PEER);
	return IOService::willTerminate(provider, options);
}

/* Our provider is going away. The lanes are told, everything is undone, then every operation is refused.
 * The gate stays on the work loop until free(): a user client may still call in. The user client's stop()
 * has run before this one (it waits for the client's calls in flight), and it released the owner's lane:
 * between willTerminate and here that release met no register (the back end's flag) and, in kernel-mediated
 * mode, either tore the lane down or parked it; a parked lane is torn down below.
 * What this thread waits for on another thread that may be inside a call into the family is bounded, and
 * past each bound the work is left to that thread instead of waited for (the bounds keep N-1 closed: the
 * termination thread always goes on; the waits keep T-1 closed: unless a thread is stuck, the family calls
 * for a parked lane end inside stop(), the shape measured on the bench):
 * - a janitor pass inside the link core's slow work (which may stop a parked lane's rings and deactivate
 *   its paths, under the position's lock): polled up to RTBM_DETACH_WAIT_MS, then the position's end is
 *   left to that pass, which does it when the core returns;
 * - the first acquisition of our gate (runOp once terminating): up to RTBM_TERM_GATE_MS, then the service
 *   keeps itself and gives up what needs the gate. Not bounded: taking the gate again after a commandSleep
 *   inside stop()'s own teardown (OP_TD_BEGIN, OP_TD_WAIT: the shape measured on the bench; no other thread runs a
 *   teardown then), and OP_TD_BEGIN's wait for fBusy (set only by a claim in flight, which the lane's
 *   stop() never meets);
 * - a kernel-mediated teardown on another thread, the janitor's included: polled from outside the gate (a
 *   gated read through the bounded try, 1 ms apart) up to RTBM_DETACH_WAIT_MS; this thread never sleeps
 *   on our gate for it.
 * The release on an owner's behalf takes the position's lock without a bound: an owned lane is never one
 * the janitor calls the family for. */
void rtbm_lane::stop(IOService *provider)
{
	rtbm_client *c = nullptr;
	bool coreToPass = false;

	if (OSCompareAndSwap(0, 1, &fTerminating))
		linkGone(RTBM_END_PEER);
	RTBM_LOG("channel %u, lane port %u: the link went: link_alive cleared, register maps removed; the lanes end",
		 fChannel, fLanePortNo);
	/* fTerminating is set: a pass that has not entered the core will not enter it now. One inside it is
	 * waited for, as if stop() did this work itself, but at most RTBM_DETACH_WAIT_MS: it may be
	 * inside a call into the family that waits for the gate this thread holds. Only past the bound is the
	 * position's end handed to it (it runs that when the core returns). */
	if (fJanLock) {
		uint64_t iv, end;

		nanoseconds_to_absolutetime((uint64_t)RTBM_DETACH_WAIT_MS * 1000000ull, &iv);
		end = mach_absolute_time() + iv;
		IOLockLock(fJanLock);
		while (fInCore && mach_absolute_time() < end) {
			IOLockUnlock(fJanLock);
			IOSleep(1);
			IOLockLock(fJanLock);
		}
		if (fInCore) {
			fCoreToPass = true;
			coreToPass = true;
		}
		IOLockUnlock(fJanLock);
		if (coreToPass)
			RTBM_LOG("channel %u: a janitor pass is still inside the link core after %u ms: it ends the position",
				 fChannel, RTBM_DETACH_WAIT_MS);
	}
	/* the lanes told, before the decided teardown below (moved here from willTerminate: it takes our gate
	 * and the link core's locks) */
	if (fGate)
		runOp(OP_K_LINK_LOST, (void *)(uintptr_t)RTBM_END_PEER);
	if (fPosReady && !coreToPass)
		lcore_pos_peer(&fPos, false);
	removeSleepNote();
	/* no suspicion of the controller arms this position any more */
	if (fPosReady)
		lcore_pos_detach(&fPos);
	/* the janitor: nothing armed any more, no new pass. A pass already running holds a retain of the service;
	 * it starts no teardown and does not enter the core now that termination has begun; one it took before
	 * is waited for below (from outside the gate), and one inside the core was waited for above (each with
	 * its bound) */
	janitorStop();
	/* kernel-mediated: a teardown decided at the loss runs here, as the installed extension's stop() ran
	 * its teardown */
	if (fGate && runOp(OP_K_TAKE) == kIOReturnSuccess)
		kmedTeardown();
	/* ring mode: nothing of a lane may outlive this (rings stopped over whatever is pending: the link went),
	 * here or, if a pass is inside the core, by that pass */
	if (fPosReady && !coreToPass)
		lcore_pos_destroy(&fPos);
	/* an owner not released yet: released on its behalf (its client's stop() should have done it); the
	 * client is retained under the lock, before it is called */
	if (fMapLock) {
		IOLockLock(fMapLock);
		c = fOwner;
		if (c)
			c->retain();
		IOLockUnlock(fMapLock);
	}
	if (c) {
		RTBM_LOG("channel %u: an owner had not been released at stop: released now", fChannel);
		c->releaseAll();
		c->release();
	}
	/* A kernel-mediated teardown on another thread, the janitor's included, finishes first, as if this stop()
	 * ran it, but the wait is made from outside our gate: a gated read of its state, each one through the
	 * bounded try (runOp once terminating), with 1 ms between reads, for at most RTBM_DETACH_WAIT_MS. This
	 * thread never sleeps on our gate here, so it never has to take it back from a thread (the janitor's
	 * tdFreeL releases family objects under it) that may wait for the gate this thread holds. Past the
	 * bound the teardown is left to finish later; the service stays alive while it runs (the janitor's
	 * pass holds a retain, a client holds one). Then no operation from now on. */
	if (fGate) {
		uint64_t iv, end;
		bool tearing = false, jan = false;
		IOReturn r;

		nanoseconds_to_absolutetime((uint64_t)RTBM_DETACH_WAIT_MS * 1000000ull, &iv);
		end = mach_absolute_time() + iv;
		for (;;) {
			r = runOp(OP_K_TEARING, &tearing, &jan);
			if (r != kIOReturnSuccess || !tearing || mach_absolute_time() >= end)
				break;
			IOSleep(1);
		}
		if (r == kIOReturnSuccess && tearing)
			RTBM_LOG("channel %u: a teardown on %s still runs after %u ms: not waited for any longer",
				 fChannel, jan ? "the janitor's thread" : "another thread", RTBM_DETACH_WAIT_MS);
		if (runOp(OP_DETACH) != kIOReturnSuccess)
			fDetached = true;
	}
	IOService::stop(provider);
}

void rtbm_lane::free()
{
	bool inPass = fPassThread && fPassThread == current_thread();

	removeSleepNote();
	if (fJanitor) {
		fJanitor->cancelTimeout();
		fJanitor->disable();
	}
	if (inPass) {
		/* The last reference was the janitor's own pass's: this runs inside the timer's action, with the
		 * janitor loop's gate held. The timer and its loop are left as they are (disabled) rather than
		 * removed and released from inside their own action. */
		RTBM_LOG("channel %u: freed from the janitor's pass: its timer and work loop are left disabled", fChannel);
		fJanitor = nullptr;
		fJanitorLoop = nullptr;
		fJanitorAdded = false;
	} else {
		if (fJanitor && fJanitorLoop && fJanitorAdded)
			fJanitorLoop->removeEventSource(fJanitor);
		fJanitorAdded = false;
		OSSafeReleaseNULL(fJanitor);
		OSSafeReleaseNULL(fJanitorLoop);
	}
	if (fGate && fWorkLoop)
		fWorkLoop->removeEventSource(fGate);
	OSSafeReleaseNULL(fGate);
	OSSafeReleaseNULL(fWorkLoop);
	if (!fLeaked)
		OSSafeReleaseNULL(fStatusBuf);
	if (fRetained) {
		fController->release();
		fNHIPort->release();
		fSwitch->release();
		fLanePort->release();
		fLink->release();
		fRetained = false;
	}
	if (fMapLock) {
		IOLockFree(fMapLock);
		fMapLock = nullptr;
	}
	if (fJanLock) {
		IOLockFree(fJanLock);
		fJanLock = nullptr;
	}
	if (fClaimLock) {
		IOLockFree(fClaimLock);
		fClaimLock = nullptr;
	}
	if (fPubLock) {
		IOLockFree(fPubLock);
		fPubLock = nullptr;
	}
	IOService::free();
}

/* ---- paths (both modes) ------------------------------------------------------------------------------- */

/* Credits of a host-to-host path: more at link speed code 2, never more than the host interface allows. */
uint32_t rtbm_lane::credits()
{
	uint32_t maxc = num_prop(fNHIPort, "Max Credits", RTBM_CREDITS_SLOW);
	uint32_t c = num_prop(fLanePort, "Current Link Speed", 0) == 2 ? RTBM_CREDITS_FAST : RTBM_CREDITS_SLOW;

	return c < maxc ? c : maxc;
}

/* The parameters of a host-to-host path: priority 4 and weight 1 on a USB4-class router, else 2 and 2;
 * counters on; no packet dropped; flow control at both ends (egress 3 on the receive path); no shared
 * buffering; the host-interface end's credits 2 below the path's. */
void rtbm_lane::configurePath(IOThunderboltPath *p, bool transmit)
{
	uint32_t c = credits();
	bool usb4 = num_prop(fSwitch, "Thunderbolt Version", 0) >= RTBM_USB4_VERSION_MIN;

	tb_AbstractPath_setInitialCredits(p, c);
	if (transmit)
		tb_AbstractPath_setSourceInitialCredits(p, c - RTBM_CREDITS_END_LESS);
	else
		tb_AbstractPath_setDestinationInitialCredits(p, c - RTBM_CREDITS_END_LESS);
	tb_AbstractPath_setPriority(p, usb4 ? 4 : 2);
	tb_AbstractPath_setWeight(p, usb4 ? 1 : 2);
	tb_AbstractPath_setCounterEnable(p, 7);
	tb_AbstractPath_setDropPacketEnable(p, 0);
	tb_AbstractPath_setIngressFlowControlEnable(p, 7);
	tb_AbstractPath_setEgressFlowControlEnable(p, transmit ? 7 : 3);
	tb_AbstractPath_setIngressSharedBufferingEnable(p, 0);
	tb_AbstractPath_setEgressSharedBufferingEnable(p, 0);
	tb_AbstractPath_setNonFlowControlledCredits(p, 0);
	tb_AbstractPath_setFlags(p, 0);
	tb_Path_setRoutingOptions(p, RTBM_PATH_ROUTING);
}

/* ---- gated operations ------------------------------------------------------------------------------------ */

/* Once termination has begun, every gated operation is asked for with a bound: the gate may be held by our
 * work loop's thread inside a call into the family (a completion's resubmission that began before the link
 * went), and the termination thread may hold a gate that call waits for. Whichever gate that is, the
 * termination thread then waits at most RTBM_TERM_GATE_MS for ours. */
IOReturn rtbm_lane::runOp(uint32_t op, void *a, void *b, void *c)
{
	if (fTerminating)
		return runOpBounded(op, a, b, c);
	return fGate->runAction(gatedOp, (void *)(uintptr_t)op, a, b, c);
}

struct rtbm_gate_box {
	uint32_t op;
	void *a, *b, *c;
	IOReturn r;
};

IOReturn rtbm_lane::gatedOpBox(OSObject *o, void *box, void *, void *, void *)
{
	struct rtbm_gate_box *g = (struct rtbm_gate_box *)box;

	g->r = gatedOp(o, (void *)(uintptr_t)g->op, g->a, g->b, g->c);
	return kIOReturnSuccess;
}

IOReturn rtbm_lane::runOpBounded(uint32_t op, void *a, void *b, void *c)
{
	struct rtbm_gate_box g = { op, a, b, c, kIOReturnError };
	uint64_t now, end, iv;
	IOReturn t;

	if (fGateLost)
		return kIOReturnTimeout;
	nanoseconds_to_absolutetime((uint64_t)RTBM_TERM_GATE_MS * 1000000ull, &iv);
	end = mach_absolute_time() + iv;
	for (;;) {
		t = fGate->attemptAction(gatedOpBox, &g);
		if (t != kIOReturnCannotLock)
			return t == kIOReturnSuccess ? g.r : t;
		now = mach_absolute_time();
		if (now >= end)
			break;
		IOSleep(1);
	}
	fGateLost = true;
	leakHold("the service's gate could not be had in time at the link's end");
	return kIOReturnTimeout;
}

/* The family may still hold commands whose completion's target is this service, or the teardown that would
 * give them back could not run: the service must never be freed. One retain, never released; logged once. */
void rtbm_lane::leakHold(const char *why)
{
	if (OSCompareAndSwap(0, 1, &fLeakHeldWord)) {
		retain();
		RTBM_LOG("channel %u: %s: the service keeps itself until the next restart", fChannel, why);
	}
}

IOReturn rtbm_lane::gatedOp(OSObject *o, void *op, void *a, void *b, void *c)
{
	rtbm_lane *s = (rtbm_lane *)o;
	uintptr_t code = (uintptr_t)op;
	enum kmed_act act;

	/* whatever the state: the teardown's steps, the release, the janitor, the loss, the readings */
	switch (code) {
	case OP_TD_BEGIN:
		/* a path activation running outside the gate finishes first */
		while (s->fBusy)
			s->fGate->commandSleep(&s->fBusy, THREAD_UNINT);
		s->fStatus->stopping = 1;
		return kIOReturnSuccess;
	case OP_TD_WAIT:
		return s->tdWaitL();
	case OP_TD_FREE:
		s->tdFreeL();
		return kIOReturnSuccess;
	case OP_TD_LEAK:
		/* the family still holds commands whose completion's target is this service: never freed */
		s->fLeaked = true;
		s->fJanTear = false;
		s->leakHold("a teardown gave up waiting for the family's commands");
		kmed_teardown_done(&s->fK, 0);
		s->kmedStatusL();
		s->fGate->commandWakeup(&s->fTearWake);
		return kIOReturnSuccess;
	case OP_DETACH:
		/* no operation from now on (stop() waited for a teardown on another thread before, from outside) */
		s->fDetached = true;
		return kIOReturnSuccess;
	case OP_K_TEARING:
		/* stop()'s look, from outside the gate, at a teardown another thread runs */
		*(bool *)a = s->fK.tearing != 0;
		*(bool *)b = s->fJanTear;
		return kIOReturnSuccess;
	case OP_ACT_FAIL:
		/* the claim's posting burst ends here when it fails before OP_START_RINGS */
		s->probeEnd();
		s->fBusy = false;
		s->fGate->commandWakeup(&s->fBusy);
		return kIOReturnSuccess;
	/* A decided teardown is taken here only while the Mac is awake (between a sleep notice and its wake it
	 * stays decided and the wake's work takes it: no call into the family from us then) and, for the janitor,
	 * only before termination began (stop() takes it then). */
	case OP_K_SETUP_FAILED:
		/* the claimer does not own the lane; what was made is torn down by the taker */
		act = kmed_setup_failed(&s->fK);
		*(bool *)a = (act == KMED_ACT_TEARDOWN || kmed_teardown_due(&s->fK)) && !s->asleep() &&
			     kmed_teardown_take(&s->fK);
		s->kmedStatusL();
		return kIOReturnSuccess;
	case OP_K_RELEASE: {
		struct kmed_bufs kb;

		act = kmed_release(&s->fK, now_ns() / 1000000ull, (uint32_t *)a);
		/* H4: parked (over frames pending, kept, or for the release's grace), the lane changes hands later with
		 * its buffers: what the owner that left sent and received goes now, the slots its commands still hold
		 * at their completions (kmed.h) */
		if ((act == KMED_ACT_PARK || act == KMED_ACT_GRACE) && s->kmedBufs(&kb))
			kmed_park_clear(&s->fK, &kb);
		if (act == KMED_ACT_PARK || act == KMED_ACT_GRACE)
			s->fAdoptWaitSaid = false;
		*(bool *)b = (act == KMED_ACT_TEARDOWN || (act == KMED_ACT_NONE && kmed_teardown_due(&s->fK))) &&
			     !s->asleep() && kmed_teardown_take(&s->fK);
		*(uint32_t *)c = (uint32_t)act;
		s->fEcho = false;
		s->kmedStatusL();
		return kIOReturnSuccess;
	}
	case OP_K_TICK: {
		uint32_t expired = s->fK.expired, out = s->fK.tx_out;
		bool grace = s->fK.grace && !s->fK.stopping;

		act = kmed_tick(&s->fK, now_ns() / 1000000ull, (uint32_t *)a);
		if (s->fK.expired != expired)
			RTBM_LOG("channel %u: the parked lane's %u transmit frames have not moved for %u ms: torn down over them, the next claim makes a fresh lane",
				 s->fChannel, out, RTBM_PARK_TEARDOWN_MS);
		else if (grace && act == KMED_ACT_TEARDOWN)
			RTBM_LOG("channel %u: the released lane's grace (%u ms as a sink) has passed: torn down; %llu frames given back unread while parked since the service started",
				 s->fChannel, RTBM_RELEASE_GRACE_MS, (unsigned long long)s->fK.sunk);
		*(bool *)b = (act == KMED_ACT_TEARDOWN || (act == KMED_ACT_NONE && kmed_teardown_due(&s->fK))) &&
			     !s->asleep() && !s->fTerminating && kmed_teardown_take(&s->fK);
		if (*(bool *)b)
			s->fJanTear = true;
		s->kmedStatusL();
		return kIOReturnSuccess;
	}
	case OP_K_TAKE_JAN:
		/* the wake's work, on the janitor's thread; once termination began stop() takes it instead */
		if (s->fTerminating || !kmed_teardown_due(&s->fK) || !kmed_teardown_take(&s->fK))
			return kIOReturnNotFound;
		s->fJanTear = true;
		return kIOReturnSuccess;
	case OP_K_KEEP: {
		enum kmed_res res = kmed_set_keep(&s->fK, (uint32_t)(uintptr_t)a);

		s->kmedStatusL();
		return rtbm_kmed_ret(res);
	}
	case OP_K_LINK_LOST:
		kmed_link_lost(&s->fK, (uint32_t)(uintptr_t)a);
		s->kmedStatusL();
		return kIOReturnSuccess;
	case OP_K_WAKE:
		kmed_wake(&s->fK);
		s->kmedStatusL();
		return kIOReturnSuccess;
	case OP_K_TAKE:
		return kmed_teardown_due(&s->fK) && kmed_teardown_take(&s->fK) ? kIOReturnSuccess : kIOReturnNotFound;
	case OP_K_INFO:
		s->kmedInfoL((struct rtbm_info *)a);
		return kIOReturnSuccess;
	case OP_K_STATUS:
		s->kmedStatusL();
		return kIOReturnSuccess;
	case OP_K_STATE:
		*(uint32_t *)a = s->fK.state;
		return kIOReturnSuccess;
	}
	if (s->fDetached)
		return kIOReturnNotAttached;
	if (s->fLeaked)
		return kIOReturnNotPermitted;
	switch (code) {
	case OP_K_CLAIM:
		return s->kmedClaimL((const struct rtbm_claim *)a, (uint32_t *)b);
	case OP_K_SETUP:
		return s->setupL((const struct rtbm_claim *)a);
	case OP_K_OPEN_TX:
		return s->openTxL();
	case OP_K_OPEN_RX:
		return s->openRxL();
	case OP_ACT_BEGIN:
		if (s->fTerminating)
			return kIOReturnNotAttached;
		if (s->fK.stopping || s->fK.state != RTBM_ST_SETUP || s->asleep())
			return kIOReturnOffline;
		if (!s->fSetupOK || !s->fTxPath || !s->fRxPath || !s->fOpenTx || !s->fOpenRx)
			return kIOReturnNotReady;
		if (s->fBusy || s->fRingsStarted)
			return kIOReturnBusy;
		s->fBusy = true;
		return kIOReturnSuccess;
	case OP_K_POST_EARLY:
		return s->postEarlyL();
	case OP_START_RINGS: {
		IOReturn r = s->startRingsL();

		/* the claim's posting burst is over, whatever its result */
		s->probeEnd();
		s->fBusy = false;
		s->fGate->commandWakeup(&s->fBusy);
		return r;
	}
	case OP_SEND:
		return s->sendL((const uint64_t *)a);
	case OP_ECHO:
		return s->echoL((const uint64_t *)a);
	case OP_K_ADMIN: {
		enum kmed_res res;

		if (s->asleep())
			return kIOReturnOffline;        /* no teardown from us between a sleep notice and its wake */
		res = kmed_admin_teardown(&s->fK);

		if (res == KMED_OK) {
			*(uint32_t *)a = s->fK.tx_out;
			kmed_teardown_take(&s->fK);
		}
		s->kmedStatusL();
		return rtbm_kmed_ret(res);
	}
	case OP_K_DESC_MD: {
		/* the kernel-mediated rings' descriptor memory (returned retained by the family's copy calls; it
		 * exists once the rings are started) */
		uint32_t type = *(const uint32_t *)a;
		IOMemoryDescriptor **md = (IOMemoryDescriptor **)b;

		*md = nullptr;
		if (!s->fRingsStarted || s->fK.stopping || s->asleep() || s->fTerminating)
			return kIOReturnOffline;
		/* H4 (the independent read): not on a lane that changed hands (kmed_desc_map_check) */
		if (kmed_desc_map_check(&s->fK) != KMED_OK)
			return rtbm_kmed_ret(kmed_desc_map_check(&s->fK));
		if (type == RTBM_MEM_TX_DESC)
			*md = tb_TransmitQueue_copyDescriptorMemory(s->fTxQ);
		else if (type == RTBM_MEM_RX_DESC)
			*md = tb_ReceiveQueue_copyDescriptorMemory(s->fRxQ);
		return *md ? kIOReturnSuccess : kIOReturnOffline;
	}
	case OP_K_BUF_MD: {
		uint32_t type = *(const uint32_t *)a;
		IOMemoryDescriptor **md = (IOMemoryDescriptor **)b;

		*md = nullptr;
		if (!s->fSetupOK || s->fK.stopping)
			return kIOReturnOffline;
		*md = type == RTBM_MEM_TX ? s->fTxBuf : type == RTBM_MEM_RX ? s->fRxBuf : nullptr;
		if (*md)
			(*md)->retain();
		return *md ? kIOReturnSuccess : kIOReturnOffline;
	}
	}
	return kIOReturnBadArgument;
}

/* ---- kernel-mediated mode: the claim ---------------------------------------------------------------- */

/* Gated. kmed decides; the shell makes what it says. */
IOReturn rtbm_lane::kmedClaimL(const struct rtbm_claim *rq, uint32_t *kind_out)
{
	enum kmed_claim_kind kind;
	enum kmed_res res;

	if (fTerminating)
		return kIOReturnNotAttached;
	if (asleep())
		return kIOReturnOffline;
	if (fPairMode == RTBM_PAIR_RING)
		return kIOReturnExclusiveAccess;        /* ring mode holds the ring pair */
	res = kmed_claim(&fK, rq, &kind);
	if (res == KMED_AGAIN && fK.state == RTBM_ST_PARKED && fK.tx_out && !fAdoptWaitSaid) {
		/* H4: the lane is the claim's once the previous owner's frames have left (the library repeats a
		 * Busy claim every 2 ms for 5 s: said once per park) */
		fAdoptWaitSaid = true;
		RTBM_LOG("channel %u: a claim of the parked lane waits for the previous owner's %u transmit frames to leave: answered Busy until then",
			 fChannel, fK.tx_out);
	}
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	switch (kind) {
	case KMED_CLAIM_FRESH:
		if (!OSCompareAndSwap(RTBM_PAIR_FREE, RTBM_PAIR_KMED, &fPairMode)) {
			/* ring mode took the pair meanwhile: nothing was made, the decision is undone at once */
			kmed_setup_failed(&fK);
			if (kmed_teardown_take(&fK))
				kmed_teardown_done(&fK, 1);
			kmedStatusL();
			return kIOReturnExclusiveAccess;
		}
		break;
	case KMED_CLAIM_ADOPTED: {
		struct kmed_bufs kb;

		/* H4: nothing of the previous owner is outstanding (kmed_claim waited for it): its transmit
		 * buffer and its frames' words in the page go, before the new owner can map either */
		if (kmedBufs(&kb))
			kmed_adopt_clear(&fK, &kb);
		fAdoptWaitSaid = false;
		/* the new owner's page: an adopted lane keeps its counters and its receive log's position (the
		 * library starts from them) */
		statusFresh(RTBM_MODE_KMED, rq->flags, false);
		fRxFramesInMsg = 0;
		fEcho = false;
		fEchoFrames = 1;
		break;
	}
	case KMED_CLAIM_TEARDOWN_FIRST:
		kmed_teardown_take(&fK);
		break;
	}
	*kind_out = (uint32_t)kind;
	kmedStatusL();
	return kIOReturnSuccess;
}

/* Gated. Buffers, rings, commands (the installed extension's SETUP). The geometry is the claim's, resolved
 * by kmed; the command modes are the claim's (unset: 2 and 2 for transmit, the family's defaults for
 * receive). */
static IOSubMemoryDescriptor *sub_range(IOMemoryDescriptor *of, uint64_t offset)
{
	IOSubMemoryDescriptor *d = IOSubMemoryDescriptor::withSubRange(of, (IOByteCount)offset, RTBM_FRAME, kIODirectionInOut);

	if (d && d->prepare() != kIOReturnSuccess) {
		d->release();
		d = nullptr;
	}
	return d;
}

IOReturn rtbm_lane::setupL(const struct rtbm_claim *rq)
{
	const struct kmed_geom *g = &fK.geom;
	IOThunderboltController *ctl = (IOThunderboltController *)fController;
	uint32_t txIntr, txIdx, rxIntr, rxIdx, txFlags, rxFlags;
	bool txE2E, rxE2E;
	IOReturn r;

	if (fTerminating)
		return kIOReturnNotAttached;    /* no call into the family on a link that is going */
	if (fK.stopping || !fK.owned || fK.state != RTBM_ST_SETUP || asleep())
		return kIOReturnOffline;
	if (fSetupOK || fTxQ || fRxQ)
		return kIOReturnBusy;
	fRingSize = g->ring_size;
	txE2E = (g->e2e & 1) != 0;
	rxE2E = (g->e2e & 2) != 0;
	fE2E = txE2E || rxE2E;
	txIntr = rq->tx_irq_mode == RTBM_UNSET32 ? RTBM_CMD_MODE_DEFAULT : rq->tx_irq_mode;
	txIdx = rq->tx_idx_mode == RTBM_UNSET32 ? RTBM_CMD_MODE_DEFAULT : rq->tx_idx_mode;
	rxIntr = rq->rx_irq_mode;
	rxIdx = rq->rx_idx_mode;
	txFlags = g->tx_qflags;
	rxFlags = g->rx_qflags;

	fTxBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, RTBM_TX_BYTES, 16384);
	fRxBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, RTBM_RX_BYTES, 16384);
	if (!fTxBuf || !fRxBuf || !fTxBuf->getBytesNoCopy() || !fRxBuf->getBytesNoCopy()) {
		OSSafeReleaseNULL(fTxBuf);
		OSSafeReleaseNULL(fRxBuf);
		return kIOReturnNoMemory;
	}
	/* zeroed here, whatever the allocator gives: the owner maps them, and whether this allocation always
	 * comes zero-filled is not something these sources establish */
	bzero(fTxBuf->getBytesNoCopy(), RTBM_TX_BYTES);
	bzero(fRxBuf->getBytesNoCopy(), RTBM_RX_BYTES);
	statusFresh(RTBM_MODE_KMED, rq->flags, true);       /* a fresh lane's counters start at 0 */

	/* transmit ring: raw mode off, the claim's flags, frame-ring type, 4 KiB frames */
	fTxQ = tb_TransmitQueue_withControllerAndWorkLoop(ctl, fWorkLoop);
	if (!fTxQ)
		return kIOReturnNoResources;
	tb_TransmitQueue_enableRawMode(fTxQ, false);
	tb_TransmitQueue_setFlags(fTxQ, txFlags);
	tb_TransmitQueue_setQueueType(fTxQ, RTBM_QUEUE_TYPE);
	tb_TransmitQueue_setRingSize(fTxQ, fRingSize);
	tb_TransmitQueue_setMaxFrameSize(fTxQ, RTBM_FRAME);
	tb_TransmitQueue_enableE2EFlowControl(fTxQ, txE2E);
	if ((r = tb_TransmitQueue_allocate(fTxQ)) != kIOReturnSuccess) {
		RTBM_LOG("channel %u: transmit ring allocate 0x%x", fChannel, r);
		return r;
	}
	if ((r = tb_TransmitQueue_getHopID(fTxQ, &fTxRingHop)) != kIOReturnSuccess)
		return r;

	/* receive ring: frames open with start-of-frame code 1 and close with code 2 or 3 */
	fRxQ = tb_ReceiveQueue_withControllerAndWorkLoop(ctl, fWorkLoop);
	if (!fRxQ)
		return kIOReturnNoResources;
	tb_ReceiveQueue_enableRawMode(fRxQ, false);
	tb_ReceiveQueue_setFlags(fRxQ, rxFlags);
	tb_ReceiveQueue_setSOFPDFBitmask(fRxQ, RTBM_RX_SOF_MASK);
	tb_ReceiveQueue_setEOFPDFBitmask(fRxQ, RTBM_RX_EOF_MASK);
	tb_ReceiveQueue_setQueueType(fRxQ, RTBM_QUEUE_TYPE);
	tb_ReceiveQueue_setRingSize(fRxQ, fRingSize);
	tb_ReceiveQueue_setMaxFrameSize(fRxQ, RTBM_FRAME);
	if (rxE2E)
		tb_ReceiveQueue_setTxE2EHopID(fRxQ, fTxRingHop);
	tb_ReceiveQueue_enableE2EFlowControl(fRxQ, rxE2E);
	if ((r = tb_ReceiveQueue_allocate(fRxQ)) != kIOReturnSuccess) {
		RTBM_LOG("channel %u: receive ring allocate 0x%x", fChannel, r);
		return r;
	}
	if ((r = tb_ReceiveQueue_getHopID(fRxQ, &fRxRingHop)) != kIOReturnSuccess)
		return r;

	/* commands (the queues are allocated: a command asks its queue for the ring's mapper). Every slot has
	 * its own command, bound for good to a 4 KiB sub-range of the buffer; a frame is one command. The
	 * completion's parameter is the slot. */
	for (uint32_t i = 0; i < RTBM_TX_SLOTS; i++) {
		fTxSub[i] = sub_range(fTxBuf, (uint64_t)i * RTBM_FRAME);
		fTxCmd[i] = fTxSub[i] ? tb_TransmitCommand_withControllerAndQueue(ctl, fTxQ) : nullptr;
		if (!fTxCmd[i])
			return kIOReturnNoMemory;
		if ((r = tb_TransmitCommand_setMemoryDescriptor(fTxCmd[i], fTxSub[i])) != kIOReturnSuccess ||
		    (r = tb_TransmitCommand_setCompletion(fTxCmd[i], tb_make_completion(this, (void *)&rtbm_lane::txDone,
											 (void *)(uintptr_t)i))) != kIOReturnSuccess) {
			RTBM_LOG("channel %u: transmit command %u: 0x%x", fChannel, i, r);
			return r;
		}
		tb_TransmitCommand_setInterruptMode(fTxCmd[i], txIntr);
		tb_TransmitCommand_setProducerIndexUpdateMode(fTxCmd[i], txIdx);
	}
	fRxCmdN = fRingSize - 1 < RTBM_RX_SLOTS ? fRingSize - 1 : RTBM_RX_SLOTS;
	for (uint32_t i = 0; i < fRxCmdN; i++) {
		fRxSub[i] = sub_range(fRxBuf, (uint64_t)i * RTBM_FRAME);
		fRxCmd[i] = fRxSub[i] ? tb_ReceiveCommand_withControllerAndQueue(ctl, fRxQ) : nullptr;
		fEchoCmd[i] = fRxCmd[i] ? tb_TransmitCommand_withControllerAndQueue(ctl, fTxQ) : nullptr;
		if (!fEchoCmd[i])
			return kIOReturnNoMemory;
		if ((r = tb_ReceiveCommand_setMemoryDescriptor(fRxCmd[i], fRxSub[i])) != kIOReturnSuccess ||
		    (r = tb_ReceiveCommand_setLength(fRxCmd[i], RTBM_FRAME)) != kIOReturnSuccess ||
		    (r = tb_ReceiveCommand_setCompletion(fRxCmd[i], tb_make_completion(this, (void *)&rtbm_lane::rxDone,
											(void *)(uintptr_t)i))) != kIOReturnSuccess ||
		    (r = tb_TransmitCommand_setMemoryDescriptor(fEchoCmd[i], fRxSub[i])) != kIOReturnSuccess ||
		    (r = tb_TransmitCommand_setCompletion(fEchoCmd[i], tb_make_completion(this, (void *)&rtbm_lane::echoDone,
											 (void *)(uintptr_t)i))) != kIOReturnSuccess) {
			RTBM_LOG("channel %u: receive command %u: 0x%x", fChannel, i, r);
			return r;
		}
		if (rxIntr != RTBM_UNSET32)
			tb_ReceiveCommand_setInterruptMode(fRxCmd[i], rxIntr);
		if (rxIdx != RTBM_UNSET32)
			tb_ReceiveCommand_setConsumerIndexUpdateMode(fRxCmd[i], rxIdx);
		tb_TransmitCommand_setInterruptMode(fEchoCmd[i], txIntr);
		tb_TransmitCommand_setProducerIndexUpdateMode(fEchoCmd[i], txIdx);
	}
	fSetupOK = true;
	RTBM_LOG("channel %u: setup: ring size %u, e2e tx %d rx %d, flags tx 0x%x rx 0x%x, tx ring hop %u, rx ring hop %u, %u rx commands, modes tx %u/%u rx %d/%d",
		 fChannel, fRingSize, txE2E, rxE2E, txFlags, rxFlags, fTxRingHop, fRxRingHop, fRxCmdN, txIntr, txIdx,
		 rxIntr == RTBM_UNSET32 ? -1 : (int)rxIntr, rxIdx == RTBM_UNSET32 ? -1 : (int)rxIdx);
	return kIOReturnSuccess;
}

/* Gated. Transmit path: host interface (ring hop) -> lane adapter (wire hop): the exact hop asked, or the
 * first free one from the hop asked up to the link's maximum. */
IOReturn rtbm_lane::openTxL()
{
	const struct kmed_geom *g = &fK.geom;
	uint16_t maxHop = (uint16_t)fMaxHop, lo, hi;
	IOReturn r;

	if (fTerminating)
		return kIOReturnNotAttached;
	if (fK.stopping || fK.state != RTBM_ST_SETUP || asleep())
		return kIOReturnOffline;
	if (!fSetupOK || fTxPath)
		return kIOReturnNotReady;
	if (g->hop_start) {
		lo = (uint16_t)g->hop_start;
		hi = maxHop;
	} else {
		lo = hi = (uint16_t)g->hop_out;
	}
	if (lo < RTBM_HOP_FIRST || lo > maxHop || hi < lo)
		return kIOReturnBadArgument;
	fTxPath = tb_Path_withController((IOThunderboltController *)fController);
	if (!fTxPath)
		return kIOReturnNoResources;
	configurePath(fTxPath, true);
	tb_Path_setSourceHopIDRange(fTxPath, tb_hop_range(fTxRingHop, fTxRingHop));
	tb_Path_setDestinationHopIDRange(fTxPath, tb_hop_range(lo, hi));
	tb_Path_setSourcePort(fTxPath, (IOThunderboltPort *)fNHIPort);
	tb_Path_setDestinationPort(fTxPath, (IOThunderboltPort *)fLanePort);
	r = tb_Path_allocate(fTxPath);
	if (r != kIOReturnSuccess) {
		RTBM_LOG("channel %u: tx path allocate 0x%x (wire hops %u..%u)", fChannel, r, lo, hi);
		return r;
	}
	fTxWireHop = tb_Path_getAllocatedDestinationHopID(fTxPath);
	fOpenTx = true;
	RTBM_LOG("channel %u: tx path: host interface hop %u -> lane port hop %u", fChannel, fTxRingHop, fTxWireHop);
	return kIOReturnSuccess;
}

/* Gated. Receive path: lane adapter (the peer's wire hop: as asked, or this end's own) -> host interface
 * (ring hop). */
IOReturn rtbm_lane::openRxL()
{
	const struct kmed_geom *g = &fK.geom;
	IOReturn r;

	if (fTerminating)
		return kIOReturnNotAttached;
	if (fK.stopping || fK.state != RTBM_ST_SETUP || asleep())
		return kIOReturnOffline;
	if (!fSetupOK || !fOpenTx || fRxPath)
		return kIOReturnNotReady;
	fPeerWireHop = g->hop_in_same ? fTxWireHop : (uint16_t)g->hop_in;
	if (fPeerWireHop < RTBM_HOP_FIRST || fPeerWireHop > fMaxHop)
		return kIOReturnBadArgument;
	fRxPath = tb_Path_withController((IOThunderboltController *)fController);
	if (!fRxPath)
		return kIOReturnNoResources;
	configurePath(fRxPath, false);
	tb_Path_setSourceHopIDRange(fRxPath, tb_hop_range(fPeerWireHop, fPeerWireHop));
	tb_Path_setDestinationHopIDRange(fRxPath, tb_hop_range(fRxRingHop, fRxRingHop));
	tb_Path_setSourcePort(fRxPath, (IOThunderboltPort *)fLanePort);
	tb_Path_setDestinationPort(fRxPath, (IOThunderboltPort *)fNHIPort);
	r = tb_Path_allocate(fRxPath);
	if (r != kIOReturnSuccess) {
		RTBM_LOG("channel %u: rx path allocate 0x%x", fChannel, r);
		return r;
	}
	fOpenRx = true;
	kmed_set_hops(&fK, fTxWireHop, fPeerWireHop);
	RTBM_LOG("channel %u: rx path: lane port hop %u -> host interface hop %u", fChannel, fPeerWireHop, fRxRingHop);
	return kIOReturnSuccess;
}

/* The claim's order (as ring mode's): under the gate the rings started and every receive command
 * but the last posted (OP_K_POST_EARLY); outside it the router programmed (synchronous: the family's synchronous calls
 * sleep until the configuration is written; receive path, then transmit path); under the gate again the last command
 * posted, SETUP ended, the commands held meanwhile posted again (OP_START_RINGS). No frame can land before the paths,
 * so none is filled while the bulk of the commands is posted. The last command goes after the paths because its post
 * is expected to make the controller send the receive ring's credit grant (end-to-end flow control) on this end's
 * transmit path, now active: the USB4 host interface grants credits as descriptors are added, but whether the
 * family's submit adds the descriptor at once (rather than later, or in batches) is not observed. What the bench must
 * measure: the time from a fresh kernel-mediated claim (e2e 3, the peer up and sending first) to its first exchange,
 * against the paths-first order's; a wait near a credit-resend period (milliseconds to a second) would say the grant was lost. The
 * fallback: a queue's start refused before the paths (any code), a receive submit refused then (any code but no
 * memory, no resources or a bad argument), or a command given
 * back before them: the paths first, then the rest (postEarlyL). fBusy keeps a teardown from freeing the
 * queues, commands and paths meanwhile; completions of frames that land once the paths are up run on the work loop
 * while this thread is outside the gate, and are held by kmed (the lane is still SETUP and posting). Every way out
 * that is not a success goes through OP_ACT_FAIL, which clears fBusy and the probe whatever OP_START_RINGS could do
 * (it is not reached once the service is detached or leaked: the independent read's finding 5). */
IOReturn rtbm_lane::doActivate()
{
	IOReturn r = runOp(OP_ACT_BEGIN);

	if (r != kIOReturnSuccess)
		return r;
	if ((r = runOp(OP_K_POST_EARLY)) != kIOReturnSuccess) {
		runOp(OP_ACT_FAIL);
		return r;
	}
	if (!fRxActive) {
		if ((r = tb_Path_activateSynchronous(fRxPath)) != kIOReturnSuccess) {
			RTBM_LOG("channel %u: rx path activate 0x%x", fChannel, r);
			runOp(OP_ACT_FAIL);
			return r;
		}
		fRxActive = true;
	}
	if (!fTxActive) {
		if ((r = tb_Path_activateSynchronous(fTxPath)) != kIOReturnSuccess) {
			RTBM_LOG("channel %u: tx path activate 0x%x", fChannel, r);
			runOp(OP_ACT_FAIL);
			return r;
		}
		fTxActive = true;
	}
	if ((r = runOp(OP_START_RINGS)) != kIOReturnSuccess)
		runOp(OP_ACT_FAIL);     /* idempotent: OP_START_RINGS cleared both when it ran */
	return r;
}

/* Before the lane's paths are active: a refused queue start takes the fallback (the paths first, then the start:
 * the paths-first order, which re-submits nothing) whatever its code. A refused receive submit takes it unless its code says
 * the command itself or the system is at fault, which activating the paths cannot cure: no memory, no resources, a
 * bad argument (the claim then fails, the log naming the code). Any other code, the family's generic error and a code
 * not known included, takes the fallback and the command is handed out again after the paths (NOTES.md 6). */
static bool rtbm_submit_curable(IOReturn r)
{
	/* compared as 32-bit words (the codes' type and sign are the SDK's; no switch over them) */
	static const uint32_t never[] = {
		(uint32_t)kIOReturnNoMemory, (uint32_t)kIOReturnNoResources, (uint32_t)kIOReturnBadArgument,
	};

	for (uint32_t i = 0; i < sizeof(never) / sizeof(never[0]); i++)
		if ((uint32_t)r == never[i])
			return false;
	return true;
}

/* Gated, under fBusy. The queues not started yet, receive first. The family's answer of the first that refuses;
 * `what` names it for the log. */
IOReturn rtbm_lane::queuesStartL(const char **what)
{
	IOReturn r;

	if (!fRxStarted) {
		if ((r = tb_ReceiveQueue_start(fRxQ)) != kIOReturnSuccess) {
			*what = "receive queue's start";
			return r;
		}
		fRxStarted = true;
	}
	if (!fTxStarted) {
		if ((r = tb_TransmitQueue_start(fTxQ)) != kIOReturnSuccess) {
			*what = "transmit queue's start";
			return r;
		}
		fTxStarted = true;
	}
	fRingsStarted = true;
	return kIOReturnSuccess;
}

/* Gated, under fBusy: before the paths, the queues started and every receive command but the last posted.
 * No frame can land yet, so no command is filled meanwhile and no completion is legitimate. The probe is on from
 * here to the end of OP_START_RINGS (the claim's posting burst). The fallback, said once in the log with the family's
 * code and in INFO's RTBM_INFO_PATHS_FIRST (kmed's paths_first): the paths are activated first (doActivate goes on as
 * usual) and OP_START_RINGS starts what is not started and posts the commands left with the paths up, a posting
 * whose held commands keep every frame that lands meanwhile. Taken when the family refuses a queue's start
 * while no path is active whatever its code, or a receive submit while no path is active unless its code says no
 * memory, no resources or a bad argument (rtbm_submit_curable; those fail the claim), and when it gave a command
 * back before the paths (kmed_rx_early_back: such commands are held by kmed and go back after SETUP). A refused command is handed out again after the paths: an IOKit submit that answers an error has
 * not taken the command, and the declarations header (AppleTBFamily.h) says only that the family calls a command's
 * completion once per submitted command and, at a queue's stop, with an aborted status; the extension relies on that
 * reading wherever a submit is refused (the count taken back, the command left out or handed out again).
 * Last, kmed_paths_on: from here a completion may be a frame of the peer. */
IOReturn rtbm_lane::postEarlyL()
{
	const char *what = "a";
	enum kmed_res res;
	uint32_t slot = 0;
	IOReturn r;

	if (fTerminating)
		return kIOReturnNotAttached;
	if (fK.stopping || fK.state != RTBM_ST_SETUP || asleep())
		return kIOReturnOffline;
	if (fRingsStarted || fK.posting || fK.post_paths)
		return kIOReturnBusy;
	fProbeOn = true;
	if ((r = queuesStartL(&what)) != kIOReturnSuccess) {
		if (fRxActive || fTxActive || kmed_paths_first(&fK) != KMED_OK) {
			RTBM_LOG("channel %u: kernel-mediated claim: the family refused the %s before the lane's paths were active (0x%x): the claim fails",
				 fChannel, what, r);
			return r;
		}
		RTBM_LOG("channel %u: kernel-mediated claim: the family refused the %s before the lane's paths were active (0x%x): the paths are activated first for this lane, then the queues started and every receive command posted with them up, the paths-first order (INFO's paths-first flag; frames of a peer already sending are logged and their commands posted again)",
			 fChannel, what, r);
		return rtbm_kmed_ret(kmed_paths_on(&fK));
	}
	if ((res = kmed_rx_posting(&fK, fRxCmdN)) != KMED_OK)
		return rtbm_kmed_ret(res);
	for (;;) {
		if (fTerminating || asleep()) {
			fStatus->rx_outstanding = fK.rx_out;
			return fTerminating ? kIOReturnNotAttached : kIOReturnOffline;
		}
		if (!kmed_rx_next(&fK, &slot))
			break;
		kmed_rx_posted(&fK, 1);
		if ((r = rxSubmitL(slot)) != kIOReturnSuccess) {
			kmed_rx_unposted(&fK);
			if (!fRxActive && !fTxActive && rtbm_submit_curable(r) && kmed_rx_refused(&fK, slot) == KMED_OK) {
				RTBM_LOG("channel %u: kernel-mediated claim: the family refused receive command %u before the lane's paths were active (0x%x): the paths are activated first for this lane, then the %u commands left posted with them up, the paths-first order (INFO's paths-first flag; the receive log is no longer vouched to count from descriptor 0)",
					 fChannel, slot, r, fRxCmdN - slot);
				break;
			}
			RTBM_LOG("channel %u: kernel-mediated claim: the family refused receive command %u (0x%x%s): the claim fails",
				 fChannel, slot, r, fRxActive || fTxActive || rtbm_submit_curable(r) ? "" :
				 ", before the paths, no memory, no resources or a bad argument: no fallback");
			fStatus->rx_outstanding = fK.rx_out;
			return r;
		}
	}
	fStatus->rx_outstanding = fK.rx_out;
	/* No completion is legitimate before the paths: a command given back meanwhile (whatever its status) is held by
	 * kmed and goes back after SETUP; the claim takes the fallback's flag. A path active already here (never, in
	 * doActivate's order) would leave nothing to fall back to: the claim fails. */
	if (kmed_rx_early_back(&fK)) {
		if (fRxActive || fTxActive || kmed_paths_first(&fK) != KMED_OK) {
			RTBM_LOG("channel %u: kernel-mediated claim: the family gave back receive commands posted before the paths (%u of %u still with it, %u held): the claim fails",
				 fChannel, fK.rx_out, fK.post_before, fK.post_back);
			return kIOReturnIOError;
		}
		RTBM_LOG("channel %u: kernel-mediated claim: the family gave back %u of the %u receive commands posted before the lane's paths were active, %u held to be posted again after them (no frame can land before the paths): the paths are activated first for this lane, the posting goes on with them up (INFO's paths-first flag; the receive log is no longer vouched to count from descriptor 0)",
			 fChannel, fK.post_before - fK.rx_out, fK.post_before, fK.post_back);
	}
	return rtbm_kmed_ret(kmed_paths_on(&fK));
}

/* Gated, under fBusy, the paths active (doActivate). The commands left posted (the last one; after the fallback
 * every command not yet with the family, the queues started first if they were not), then kmed's QUIET (or HEARD),
 * then the commands held meanwhile posted again. From the paths on a peer already sending fills the first
 * commands; their completions run on the work loop while doActivate was outside the gate, or inside the family's
 * submit, on this thread under our recursive gate, or after this operation; none is dropped. kmed decides what is
 * posted: rxDone logs a completion during the posting and leaves its command held
 * (LOG_HOLD); this loop posts every command never posted (kmed_rx_next), SETUP ends (kmed_rings_started), then the
 * held ones go back (kmed_rx_tail), each counted before its submit. A completion inside one of those last submits is
 * an ordinary one, as in the steady state, so the claim always ends (posting the held ones first, a claim could be
 * kept in SETUP by a peer that filled a descriptor in every submit). Between a sleep notice and its wake, and once
 * the link's end began, nothing more is submitted: during the posting the claim then fails and its lane is torn
 * down by the usual rules; after it (SETUP over, the lane the claimer's) the claim stands with the held commands left
 * out, and the lane ends at the wake or at the service's stop as any lane present then. */
IOReturn rtbm_lane::startRingsL()
{
	const char *what = "a";
	enum kmed_res res;
	uint32_t slot = 0;
	IOReturn r;

	if (fTerminating)
		return kIOReturnNotAttached;
	if (fK.stopping || fK.state != RTBM_ST_SETUP || asleep())
		return kIOReturnOffline;
	/* kmed_paths_on was called at the end of the early posting, before the paths were activated */
	if (!fK.post_paths)
		return kIOReturnNotReady;
	/* the fallback after a refused start: the queues start now, with their paths */
	if (!fRingsStarted && (r = queuesStartL(&what)) != kIOReturnSuccess) {
		RTBM_LOG("channel %u: %s with the lane's paths active: 0x%x", fChannel, what, r);
		return r;
	}
	if (!fK.posting && (res = kmed_rx_posting(&fK, fRxCmdN)) != KMED_OK)
		return rtbm_kmed_ret(res);
	for (;;) {
		if (fTerminating || asleep()) {
			fStatus->rx_outstanding = fK.rx_out;
			return fTerminating ? kIOReturnNotAttached : kIOReturnOffline;
		}
		if (!kmed_rx_next(&fK, &slot))
			break;
		kmed_rx_posted(&fK, 1);
		if ((r = rxSubmitL(slot)) != kIOReturnSuccess) {
			kmed_rx_unposted(&fK);
			RTBM_LOG("channel %u: rx submit %u: 0x%x", fChannel, slot, r);
			fStatus->rx_outstanding = fK.rx_out;
			return r;
		}
	}
	fStatus->rx_outstanding = fK.rx_out;
	res = kmed_rings_started(&fK);
	if (res != KMED_OK) {
		RTBM_LOG("channel %u: the end of the claim's posting refused (%d)", fChannel, (int)res);
		return rtbm_kmed_ret(res);
	}
	/* SETUP is over: the commands held during the posting go back, oldest first */
	while (!fTerminating && !asleep() && kmed_rx_tail(&fK, &slot)) {
		kmed_rx_posted(&fK, 1);
		if ((r = rxSubmitL(slot)) != kIOReturnSuccess) {
			kmed_rx_unposted(&fK);
			fStatus->rx_repost_errors++;
			fStatus->last_repost_status = (uint32_t)r;
			RTBM_LOG("channel %u: rx submit %u after the claim's posting: 0x%x: that command is left out of rotation",
				 fChannel, slot, r);
		}
	}
	fStatus->rx_outstanding = fK.rx_out;
	/* every command in rotation? (the independent read's finding 1) Those with the family and those still held (a sleep
	 * notice or the link's end stopped the return) against the lane's; the rest were given back aborted after SETUP
	 * or refused at their repost. Said once, with INFO's RTBM_INFO_RX_SHORT (kmed's rx_short) */
	if (kmed_claim_end(&fK))
		RTBM_LOG("channel %u: kernel-mediated claim: %u of its %u receive commands are out of rotation at its end (%llu reposts refused, the rest given back aborted after the posting): the lane runs with fewer (INFO's rx-short flag)",
			 fChannel, fK.rx_short, fRxCmdN, (unsigned long long)fStatus->rx_repost_errors);
	kmedStatusL();
	RTBM_LOG("channel %u: active: rings started, %u receive commands posted, %u of them before the paths%s, %u given back by the family with no frame and posted again, %u frames came in during the posting (%s), %u commands posted again after it, %u left held",
		 fChannel, fRxCmdN, fK.post_before, fK.paths_first ? " (paths first)" : "", fK.post_back, fK.post_frames,
		 fK.state == RTBM_ST_HEARD ? "heard" : "quiet", fK.post_tail, fK.held_n);
	return kIOReturnSuccess;
}

/* Ungated: the claim of kernel-mediated mode (NOTES.md 3, CLAIM). */
IOReturn rtbm_lane::kmedClaim(rtbm_client *c, const struct rtbm_claim *rq, struct rtbm_claim_out *out)
{
	struct rtbm_info i;
	uint32_t kind = 0;
	bool take = false;
	IOReturn r;
	int tries;

	for (tries = 0; tries < 2; tries++) {
		r = runOp(OP_K_CLAIM, (void *)rq, &kind);
		if (r != kIOReturnSuccess)
			return r;
		if (kind != KMED_CLAIM_TEARDOWN_FIRST)
			break;
		/* a parked lane of another geometry has drained, or a lane is in its release's grace: it goes first,
		 * then the claim again (a fresh lane) */
		kmedTeardown();
	}
	if (kind == KMED_CLAIM_TEARDOWN_FIRST)
		return kIOReturnBusy;
	IOLockLock(fMapLock);
	fOwner = c;
	IOLockUnlock(fMapLock);
	c->fOwns = true;
	c->fMode = RTBM_MODE_KMED;
	c->fClaimFlags = rq->flags;
	if (kind == KMED_CLAIM_FRESH) {
		r = runOp(OP_K_SETUP, (void *)rq);
		if (r == kIOReturnSuccess)
			r = runOp(OP_K_OPEN_TX);
		if (r == kIOReturnSuccess)
			r = runOp(OP_K_OPEN_RX);
		if (r == kIOReturnSuccess)
			r = doActivate();
		if (r != kIOReturnSuccess) {
			runOp(OP_K_SETUP_FAILED, &take);
			if (take)
				kmedTeardown();
			IOLockLock(fMapLock);
			dropMapsL(c, false, c->fDead != 0);
			if (fOwner == c)
				fOwner = nullptr;
			IOLockUnlock(fMapLock);
			c->fOwns = false;
			c->fMode = 0;
			c->fClaimFlags = 0;
			publish();
			return r;
		}
	}
	fLastMode = RTBM_MODE_KMED;
	bzero(&i, sizeof(i));
	runOp(OP_K_INFO, &i);
	out->result = kind == KMED_CLAIM_ADOPTED ? RTBM_CLAIM_ADOPTED : RTBM_CLAIM_FRESH;
	out->state = (rq->flags & RTBM_CLAIM_EAGER) && i.state == RTBM_ST_QUIET ? RTBM_ST_HEARD : i.state;
	out->hop_out = i.tx_wire_hop;
	out->hop_in = i.peer_wire_hop;
	out->tx_ring = i.tx_ring_hop;
	out->rx_ring = i.rx_ring_hop;
	out->ring_size = i.ring_size;
	out->tx_pending = i.tx_pending;
	out->trust_ceiling = fTrustCeiling;
	out->rx_slots = i.rx_slots;
	out->tx_slots = RTBM_TX_SLOTS;
	RTBM_LOG("channel %u: kernel-mediated claim: %s, wire hops %u out %u in, %u frames pending", fChannel,
		 kind == KMED_CLAIM_ADOPTED ? "adopted" : "fresh", out->hop_out, out->hop_in, out->tx_pending);
	publish();
	return kIOReturnSuccess;
}

/* ---- kernel-mediated mode: sends and completions -------------------------------------------------- */

/* Gated. SEND: one frame per transmit slot from the slot of `offset` on, the last one shorter. kmed says
 * whether that many frames may go now (one at a time until the peer is heard); a slot whose earlier frame has
 * not completed is busy: nothing is sent then. */
IOReturn rtbm_lane::sendL(const uint64_t *in)
{
	uint64_t off = in[0], len = in[1];
	uint32_t frames = rtbm_send_frames(off, len), first;
	enum kmed_res res;

	if (!frames)
		return kIOReturnBadArgument;
	if (asleep())
		return kIOReturnOffline;        /* no submit between a sleep notice and its wake */
	if (fTerminating)
		return kIOReturnNotAttached;    /* nor on a link that is going */
	res = kmed_send(&fK, frames);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	first = (uint32_t)(off / RTBM_FRAME);
	for (uint32_t f = 0; f < frames; f++)
		if (fTxBusy[first + f])
			return kIOReturnBusy;
	for (uint32_t f = 0; f < frames; f++) {
		uint32_t i = first + f;
		uint64_t flen = len - (uint64_t)f * RTBM_FRAME;
		IOReturn r;

		if (flen > RTBM_FRAME)
			flen = RTBM_FRAME;
		if ((r = tb_TransmitCommand_setLength(fTxCmd[i], flen)) != kIOReturnSuccess ||
		    (r = tb_TransmitCommand_setSOF(fTxCmd[i], RTBM_SOF_CODE)) != kIOReturnSuccess ||
		    (r = tb_TransmitCommand_setEOF(fTxCmd[i], f + 1 == frames ? RTBM_EOF_LAST : RTBM_EOF_MORE)) != kIOReturnSuccess ||
		    (r = tb_TransmitQueue_submit(fTxQ, fTxCmd[i])) != kIOReturnSuccess) {
			fStatus->tx_errors++;
			fStatus->last_tx_status = (uint32_t)r;
			fStatus->tx_outstanding = fStatus->tx_pending = fK.tx_out;
			return r;
		}
		fTxBusy[i] = 1;
		kmed_tx_submitted(&fK, 1);
	}
	fStatus->tx_outstanding = fStatus->tx_pending = fK.tx_out;
	return kIOReturnSuccess;
}

IOReturn rtbm_lane::echoL(const uint64_t *in)
{
	fEcho = in[0] != 0;
	fEchoFrames = in[1] && in[1] != RTBM_UNSET ? (uint32_t)in[1] : 1;
	fRxFramesInMsg = 0;
	return kIOReturnSuccess;
}

/* Completions: on our work loop's thread, gate closed. The family calls action(target, parameter, status,
 * command): four arguments; the parameter is the command's index in our tables. */
void rtbm_lane::wakeIfDrained()
{
	if (fWaiting && kmed_drained(&fK))
		fGate->commandWakeup(&fWaiting);
}

void rtbm_lane::txDone(void *target, void *param, int status, IOThunderboltTransmitCommand *cmd)
{
	rtbm_lane *s = (rtbm_lane *)target;
	uint32_t i = (uint32_t)(uintptr_t)param;
	struct rtbm_status *st = s->fStatus;

	if (i < RTBM_TX_SLOTS && s->fTxCmd[i] == cmd) {
		s->fTxBusy[i] = 0;
		/* H4: a frame of an owner that left, which the park could not zero under its command */
		if (s->fK.clear_n) {
			struct kmed_bufs kb;

			if (s->kmedBufs(&kb))
				kmed_done_clear(&s->fK, &kb, 1, i);
		}
	}
	kmed_tx_done(&s->fK);
	st->tx_outstanding = st->tx_pending = s->fK.tx_out;
	if (status) {
		st->tx_errors++;
		st->last_tx_status = (uint32_t)status;
	}
	__c11_atomic_thread_fence(__ATOMIC_RELEASE);
	st->tx_frames_done++;
	s->wakeIfDrained();
}

void rtbm_lane::echoDone(void *target, void *param, int status, IOThunderboltTransmitCommand *cmd)
{
	rtbm_lane *s = (rtbm_lane *)target;
	uint32_t i = (uint32_t)(uintptr_t)param;
	struct rtbm_status *st = s->fStatus;

	if (i < RTBM_RX_SLOTS && s->fEchoCmd[i] == cmd) {
		s->fEchoBusy[i] = 0;
		/* H4: the receive slot this echo read, at a park: zeroed now (kmed.h says what may race it) */
		if (s->fK.clear_n) {
			struct kmed_bufs kb;

			if (s->kmedBufs(&kb))
				kmed_done_clear(&s->fK, &kb, 0, i);
		}
	}
	kmed_tx_done(&s->fK);
	st->tx_outstanding = st->tx_pending = s->fK.tx_out;
	if (status) {
		st->tx_errors++;
		st->last_tx_status = (uint32_t)status;
	}
	__c11_atomic_thread_fence(__ATOMIC_RELEASE);
	st->tx_frames_done++;
	s->wakeIfDrained();
}

/* Gated. One of our receive submits. During a claim's posting burst (fProbeOn) it is marked for the probe: a
 * completion that runs inside it, on this thread, is counted (rx_cb_in_submit) with the nesting depth. Outside
 * one, nothing but the submit (the steady state pays one branch on a local here). fProbeOn is read once:
 * the claim sets and clears it under the gate on its own thread, never while one of its submits is in progress,
 * so a marked submit is always unmarked. */
IOReturn rtbm_lane::rxSubmitL(uint32_t slot)
{
	thread_t prev = nullptr;
	bool mark = fProbeOn;
	IOReturn r;

	if (mark) {
		prev = fRxSubThread;
		fRxSubThread = current_thread();
		fRxSubDepth++;
	}
	r = tb_ReceiveQueue_submit(fRxQ, fRxCmd[slot]);
	if (mark) {
		fRxSubDepth--;
		fRxSubThread = fRxSubDepth ? prev : nullptr;
	}
	return r;
}

/* The probe of the question answered on the bench (NOTES.md 6): where a receive completion runs.
 * Called from rxDone only during a kernel-mediated claim's posting burst (fProbeOn: from the early posting
 * to the return of the commands held meanwhile; the measured completions inside our submit all came then), before
 * kmed is told (the posting's state is read as the completion found it). No store to the status page here: the
 * counts reach it once, at the end of the burst (probeEnd), and at each claim (statusFresh). */
void rtbm_lane::probeRx()
{
	if (fRxSubDepth && fRxSubThread == current_thread()) {
		fProbeInSubmit++;
		if (fRxSubDepth > fProbeDepthMax)
			fProbeDepthMax = fRxSubDepth;
	}
	if (fK.state == RTBM_ST_SETUP && fK.posting)
		fProbePosting++;
	if (fWorkLoop && !fWorkLoop->inGate())
		fProbeUngated++;
	if (fWorkLoop && !fWorkLoop->onThread())
		fProbeOffLoop++;
}

/* Gated: the claim's posting burst is over (OP_START_RINGS returned, or the claim failed before it: OP_ACT_FAIL).
 * The probe goes quiet and its counts reach the page, once. */
void rtbm_lane::probeEnd()
{
	fProbeOn = false;
	probeToPage();
}

void rtbm_lane::probeToPage()
{
	if (!fStatus)
		return;
	fStatus->rx_cb_all = fProbeAll;
	fStatus->rx_cb_in_submit = fProbeInSubmit;
	fStatus->rx_cb_depth_max = fProbeDepthMax;
	fStatus->rx_cb_posting = fProbePosting;
	fStatus->rx_cb_ungated = fProbeUngated;
	fStatus->rx_cb_off_loop = fProbeOffLoop;
	fStatus->probe = RTBM_PROBE_CLAIMS;
}

void rtbm_lane::rxDone(void *target, void *param, int status, IOThunderboltReceiveCommand *cmd)
{
	rtbm_lane *s = (rtbm_lane *)target;
	uint32_t slot = (uint32_t)(uintptr_t)param, was = s->fK.state, gen = s->fK.gen;
	struct rtbm_status *st = s->fStatus;
	enum kmed_rxc how;
	enum kmed_rx act;

	/* the probe: in the steady state one increment of a word of this object (beside fK, which kmed_rx_done writes
	 * anyway: no page store, no barrier, no call) and one branch; the rest only during a claim's posting burst */
	s->fProbeAll++;
	if (s->fProbeOn)
		s->probeRx();
	if (slot >= RTBM_RX_SLOTS || s->fRxCmd[slot] != cmd) {     /* not one of ours: count it, touch nothing */
		kmed_rx_done(&s->fK, KMED_RXC_ABORTED, RTBM_RX_SLOTS);      /* no slot: never held (kmed holds slots < post_n) */
		st->rx_errors++;
		st->rx_outstanding = st->rx_pending = s->fK.rx_out;
		st->log_from_start = s->fK.log_from_start;
		s->wakeIfDrained();
		return;
	}
	/* clean: a success status (whether the family reports a damaged frame otherwise is not known: NOTES.md 6).
	 * Between a sleep notice and its wake, and once the link's end began, a completion is taken as aborted:
	 * nothing is posted again (no call into the family from our work loop then); the lane is torn down at
	 * the wake, or at stop(). */
	how = status == (int)kIOReturnAborted || s->asleep() || s->fTerminating ? KMED_RXC_ABORTED :
	      status == 0 ? KMED_RXC_CLEAN : KMED_RXC_BAD;
	act = kmed_rx_done(&s->fK, how, slot);
	if (act == KMED_RX_DROP) {      /* the ring was stopped, or a teardown runs: not posted again */
		if (how == KMED_RXC_ABORTED)
			st->rx_aborted++;
		st->rx_outstanding = st->rx_pending = s->fK.rx_out;
		if (s->fK.state != was)
			s->kmedStatusL();
		/* a DROP clears log_from_start (kmed) without a change of state: the page follows (finding 5) */
		st->log_from_start = s->fK.log_from_start;
		s->wakeIfDrained();
		return;
	}
	if (act == KMED_RX_HOLD) {
		/* the claim's posting: a command given back with no frame (before the paths, or aborted). kmed holds it
		 * and the claim posts it again after SETUP; nothing logged, no submit from here */
		if (how == KMED_RXC_ABORTED)
			st->rx_aborted++;
		else if (status)
			st->rx_errors++;
		st->rx_outstanding = st->rx_pending = s->fK.rx_out;
		st->log_from_start = s->fK.log_from_start;
		return;
	}
	if (act == KMED_RX_LOG || act == KMED_RX_LOG_HOLD) {
		/* a full frame's received length reads 0 */
		uint64_t len = status == 0 ? tb_ReceiveCommand_getReceivedLength(cmd) : 0;
		uint32_t eof, sof;
		uint64_t n = st->rx_frames;
		bool msgDone;

		if (status == 0 && (len == 0 || len > RTBM_FRAME))
			len = RTBM_FRAME;
		eof = status == 0 ? tb_ReceiveCommand_getEOF(cmd) : 0;
		sof = status == 0 ? tb_ReceiveCommand_getSOF(cmd) : 0;
		s->fRxLog[n & (RTBM_RX_LOG - 1)] = RTBM_LOG_ENTRY(slot, len, eof, sof, status != 0);
		st->last_rx_status = (uint32_t)status;
		st->last_rx_slot = slot;
		st->last_rx_len = (uint32_t)len;
		st->rx_last_ns = now_ns();
		if (status)
			st->rx_errors++;
		st->rx_bytes += len;
		s->fRxFramesInMsg++;
		msgDone = s->fRxFramesInMsg >= s->fEchoFrames;
		/* echo: the frame is sent back from the receive slot itself (no copy), under SEND's rules (none during
		 * the claim's posting: sends wait for its end) */
		if (s->fEcho && status == 0 && act == KMED_RX_LOG) {
			if (kmed_send(&s->fK, 1) == KMED_OK && !s->fEchoBusy[slot] &&
			    tb_TransmitCommand_setLength(s->fEchoCmd[slot], len) == kIOReturnSuccess &&
			    tb_TransmitCommand_setSOF(s->fEchoCmd[slot], RTBM_SOF_CODE) == kIOReturnSuccess &&
			    tb_TransmitCommand_setEOF(s->fEchoCmd[slot], msgDone ? RTBM_EOF_LAST : RTBM_EOF_MORE) == kIOReturnSuccess &&
			    tb_TransmitQueue_submit(s->fTxQ, s->fEchoCmd[slot]) == kIOReturnSuccess) {
				s->fEchoBusy[slot] = 1;
				kmed_tx_submitted(&s->fK, 1);
				st->echo_sent++;
			} else {
				st->tx_errors++;
			}
		}
		if (msgDone) {
			s->fRxFramesInMsg = 0;
			st->rx_messages++;
		}
		__c11_atomic_thread_fence(__ATOMIC_RELEASE);
		st->rx_frames = n + 1;
		/* and the count before any store the repost below makes (the family writes this slot's descriptor again
		 * in its submit): the library's early receive trusts a descriptor's address only while the count says
		 * the frame after it has not been logged (tbk_rx_next: its load of the address, a read barrier, then
		 * its load of rx_frames). A full barrier: on arm64 a release fence orders the stores before it, not this
		 * store before the ones after it */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
	}
	st->log_from_start = s->fK.log_from_start;     /* a completion that was not clean clears it (kmed) */
	if (act == KMED_RX_LOG_HOLD) {
		/* inside the claim's posting: kmed holds the command, the posting loop posts it again (no submit from
		 * here, which may be inside the family's own submit) */
		st->rx_outstanding = st->rx_pending = s->fK.rx_out;
		return;
	}
	/* LOG and SINK: the receive command is posted again from its own completion, with no setter in between
	 * (while the lane is parked this is the sink: what arrives is given back unread). Counted before the submit,
	 * which may run completions inside it. H4: the sink zeroes the slot first, while no command holds it,
	 * so that a frame that came for nobody is not left for the lane's next owner */
	if (act == KMED_RX_SINK) {
		struct kmed_bufs kb;

		if (s->kmedBufs(&kb))
			kmed_sink_clear(&kb, slot);
	}
	kmed_rx_posted(&s->fK, 1);
	IOReturn r = s->rxSubmitL(slot);
	if (r != kIOReturnSuccess) {
		kmed_rx_unposted(&s->fK);
		st->rx_repost_errors++;
		st->last_repost_status = (uint32_t)r;
	}
	st->rx_outstanding = st->rx_pending = s->fK.rx_out;
	st->tx_outstanding = st->tx_pending = s->fK.tx_out;
	if (act == KMED_RX_SINK)
		st->sunk = s->fK.sunk;
	if (s->fK.state != was)
		s->kmedStatusL();
	/* a change of state (QUIET to HEARD): the registry follows from a janitor pass, outside this gate (publish) */
	if (s->fK.gen != gen)
		s->janitorArm(1);
}

/* ---- kernel-mediated mode: release, teardown, status ------------------------------------------------ */

/* Gated. Sleeps (the gate opens meanwhile) until the stopped queues have handed every outstanding command
 * back to our completions, then leaves the work loop a moment to finish the queues' own stop work. */
IOReturn rtbm_lane::tdWaitL()
{
	AbsoluteTime deadline;
	bool settle = true;

	clock_interval_to_deadline(RTBM_TD_WAIT_MS, kMillisecondScale, &deadline);
	while (!kmed_drained(&fK)) {
		fWaiting = true;
		if (fGate->commandSleep(&fWaiting, deadline, THREAD_UNINT) != kIOReturnSuccess)
			break;
	}
	fWaiting = false;
	if (!kmed_drained(&fK)) {
		RTBM_LOG("channel %u: teardown: %u receive and %u transmit commands did not come back", fChannel, fK.rx_out,
			 fK.tx_out);
		fStatus->teardown_result = (uint32_t)kIOReturnTimeout;
		return kIOReturnTimeout;
	}
	clock_interval_to_deadline(RTBM_TD_SETTLE_MS, kMillisecondScale, &deadline);
	fGate->commandSleep(&settle, deadline, THREAD_UNINT);
	fStatus->teardown_result = 0;
	return kIOReturnSuccess;
}

/* Gated. Everything is stopped, deallocated and deactivated: release. */
void rtbm_lane::tdFreeL()
{
	for (uint32_t i = 0; i < RTBM_TX_SLOTS; i++) {
		if (fTxCmd[i]) {
			tb_release(fTxCmd[i]);
			fTxCmd[i] = nullptr;
		}
		if (fTxSub[i]) {
			fTxSub[i]->complete();
			fTxSub[i]->release();
			fTxSub[i] = nullptr;
		}
		fTxBusy[i] = 0;
	}
	for (uint32_t i = 0; i < RTBM_RX_SLOTS; i++) {
		if (fRxCmd[i]) {
			tb_release(fRxCmd[i]);
			fRxCmd[i] = nullptr;
		}
		if (fEchoCmd[i]) {
			tb_release(fEchoCmd[i]);
			fEchoCmd[i] = nullptr;
		}
		if (fRxSub[i]) {
			fRxSub[i]->complete();
			fRxSub[i]->release();
			fRxSub[i] = nullptr;
		}
		fEchoBusy[i] = 0;
	}
	fRxCmdN = 0;
	fSetupOK = false;
	if (fTxQ) {
		tb_release(fTxQ);
		fTxQ = nullptr;
	}
	if (fRxQ) {
		tb_release(fRxQ);
		fRxQ = nullptr;
	}
	if (fTxPath) {
		tb_release(fTxPath);
		fTxPath = nullptr;
	}
	if (fRxPath) {
		tb_release(fRxPath);
		fRxPath = nullptr;
	}
	OSSafeReleaseNULL(fTxBuf);
	OSSafeReleaseNULL(fRxBuf);
	fEcho = false;
	fRingsStarted = fRxStarted = fTxStarted = false;
	fTxActive = fRxActive = false;
	fOpenTx = fOpenRx = false;
	fTxRingHop = fRxRingHop = fTxWireHop = fPeerWireHop = 0;
	fRingSize = 0;
	kmed_teardown_done(&fK, 1);
	fJanTear = false;
	/* a teardown that ran across a sleep and ended after the wake's work: the wake applies now */
	if (!asleep() && !fTerminating)
		kmed_wake(&fK);
	OSCompareAndSwap(RTBM_PAIR_KMED, RTBM_PAIR_FREE, &fPairMode);
	fStatus->stopping = 0;
	kmedStatusL();
	fGate->commandWakeup(&fTearWake);
}

/* Not gated, and never on our work loop's thread: by whoever took the decided teardown (kmed_teardown_take):
 * the claimer, the owner's release, the janitor, an administrator, stop(). */
void rtbm_lane::kmedTeardown()
{
	/* past the termination's bound on our gate nothing more is done: the service keeps itself (leakHold) */
	if (runOp(OP_TD_BEGIN) == kIOReturnTimeout)
		return;
	/* 1. stop the rings. The outstanding commands come back later, on our work loop, with the aborted
	 *    status. */
	if (fRxStarted)
		tb_ReceiveQueue_stop(fRxQ);
	if (fTxStarted)
		tb_TransmitQueue_stop(fTxQ);
	/* 2. wait for them */
	if (runOp(OP_TD_WAIT) != kIOReturnSuccess) {
		RTBM_LOG("channel %u: teardown: giving up, nothing is freed; this service is unusable until the next restart",
			 fChannel);
		runOp(OP_TD_LEAK);
		return;
	}
	/* the owner's read-only maps of the rings' descriptor memory (made from the family's copy calls) go
	 * before the rings are given back, whoever runs this teardown and whether or not the owner is alive */
	dropRingMaps();
	/* 3. give the rings back (we keep our references on the queues) */
	if (fTxQ)
		tb_TransmitQueue_deallocate(fTxQ);
	if (fRxQ)
		tb_ReceiveQueue_deallocate(fRxQ);
	/* 4. the paths: out of the router, then out of the family's tables (a synchronous deactivation also
	 *    deallocates; the second call then only returns an error) */
	if (fRxPath) {
		if (fRxActive)
			tb_Path_deactivateSynchronous(fRxPath);
		tb_Path_deallocate(fRxPath);
	}
	if (fTxPath) {
		if (fTxActive)
			tb_Path_deactivateSynchronous(fTxPath);
		tb_Path_deallocate(fTxPath);
	}
	/* 5. release the commands, the queues, the paths, the buffers */
	runOp(OP_TD_FREE);
	RTBM_LOG("channel %u: teardown done; receive completions since the service started: %u; of those during the claims' posting bursts (the only ones looked at): %u inside our own submit (deepest %u), %u while a claim posted, %u without our gate, %u off our work loop",
		 fChannel, fProbeAll, fProbeInSubmit, fProbeDepthMax, fProbePosting, fProbeUngated, fProbeOffLoop);
}

/* Gated. The interface 4 words of the status page, while kernel-mediated mode holds the page. */
void rtbm_lane::kmedStatusL()
{
	if (!fStatus || fPairMode == RTBM_PAIR_RING)
		return;
	kmed_status(&fK, fStatus);
	fStatus->rx_outstanding = fK.rx_out;
	fStatus->tx_outstanding = fK.tx_out;
	/* the page says LOST from the loss or the sleep notice on, before kmed is told (stop(), the wake); the
	 * words above are written before the flags are looked at (the notice sets its flag before it writes) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if ((fTerminating || asleep()) && fK.state >= RTBM_ST_SETUP && fK.state <= RTBM_ST_PARKED) {
		fStatus->state = RTBM_ST_LOST;
		fStatus->reason = fTerminating ? RTBM_END_PEER : RTBM_END_HOST;
	}
}

/* Gated. The lane's buffers and the page as kmed's clearing of a previous owner's data sees them (kmed.h); false
 * while the lane has no buffers (nothing to clear: a fresh set-up zeroes its own). */
bool rtbm_lane::kmedBufs(struct kmed_bufs *b)
{
	if (!fTxBuf || !fRxBuf || !fStatus)
		return false;
	b->tx = (uint8_t *)fTxBuf->getBytesNoCopy();
	b->rx = (uint8_t *)fRxBuf->getBytesNoCopy();
	b->tx_busy = fTxBusy;
	b->echo_busy = fEchoBusy;
	b->page = fStatus;
	return b->tx && b->rx && fTxBuf->getLength() >= RTBM_TX_BYTES && fRxBuf->getLength() >= RTBM_RX_BYTES;
}

void rtbm_lane::kmedInfoL(struct rtbm_info *i)
{
	kmed_info(&fK, i);
	i->rx_slots = fRxCmdN;
	i->tx_ring_hop = fTxRingHop;
	i->rx_ring_hop = fRxRingHop;
}

/* The owner of a kernel-mediated lane leaves (close, death, or the termination path). Its maps go first; kmed
 * decides: teardown (run now), park (the janitor looks), or nothing. */
void rtbm_lane::kmedRelease(rtbm_client *c)
{
	uint32_t next = 0, act = KMED_ACT_NONE;
	bool take = false;

	if (fStatus)
		fStatus->link_alive = 0;
	IOLockLock(fMapLock);
	dropMapsL(c, true, c->fDead != 0);
	dropMapsL(c, false, c->fDead != 0);
	if (fOwner == c)
		fOwner = nullptr;
	IOLockUnlock(fMapLock);
	runOp(OP_K_RELEASE, &next, &take, &act);
	if (take)
		kmedTeardown();
	else if (act == KMED_ACT_PARK || act == KMED_ACT_GRACE)
		janitorArm(next);
	c->fOwns = false;
	c->fMode = 0;
	c->fClaimFlags = 0;
	RTBM_LOG("channel %u: kernel-mediated owner released: %s", fChannel,
		 take ? "torn down" : act == KMED_ACT_PARK ? "parked (frames pending, or kept)" :
		 act == KMED_ACT_GRACE ? "parked as a sink for the release's grace (nothing pending), then torn down" :
		 "nothing to do");
	publish();
}

/* ---- the router (behind UNLOCK ROUTER): on the caller's thread, outside our gate ---------------------- */

/* The local host router is route 0. These run through the family's synchronous config commands and path
 * calls, which take the controller's gate and sleep until the router answers. The installed extension ran
 * them under its own gate; here they run outside it, as the path activation of a claim does, so that our gate
 * is never held across them (our work loop delivers the kernel-mediated completions, and stop() waits for
 * our gate on the termination thread). The paths belong to the client that opened them; its calls are
 * serialized by its own lock. */
IOReturn rtbm_lane::routerCheck()
{
	if (fDetached || fTerminating)
		return kIOReturnNotAttached;
	if (fLeaked)
		return kIOReturnNotPermitted;
	if (asleep())
		return kIOReturnOffline;        /* no call into the family between a sleep notice and its wake */
	return kIOReturnSuccess;
}

IOReturn rtbm_lane::cfgCall(const uint64_t *in, uint64_t *out, bool write)
{
	IOThunderboltController *ctl = (IOThunderboltController *)fController;
	uint32_t port = (uint32_t)in[0], space = (uint32_t)in[1], off = (uint32_t)in[2], v = 0;
	IOReturn r;

	if (space > 3)
		return kIOReturnBadArgument;
	if (write)
		return tb_Controller_configWriteDWord(ctl, 0, port, space, off, (uint32_t)in[3]);
	r = tb_Controller_configReadDWord(ctl, 0, port, space, off, &v);
	out[0] = v;
	return r;
}

IOReturn rtbm_lane::portsCall(struct rtbm_port *out, uint32_t *count)
{
	uint32_t maxp = tb_Switch_getMaxPortNumber((IOThunderboltSwitch *)fSwitch), n = 0;

	for (uint32_t i = 0; i <= maxp && n < *count; i++) {
		IOThunderboltPort *p = tb_Switch_portAtIndex((IOThunderboltSwitch *)fSwitch, (int)i, false);

		if (!p)
			continue;
		out[n].number = tb_Port_getPortNumber(p);
		out[n].adapter_type = tb_Port_getAdapterType(p);
		out[n].state = tb_Port_getPortState(p);
		out[n].max_in_hop = tb_Port_getMaxInHopID(p);
		out[n].max_out_hop = tb_Port_getMaxOutHopID(p);
		n++;
	}
	*count = n;
	return kIOReturnSuccess;
}

/* A path between two adapters of the local router with caller-chosen hop IDs. in[0] source adapter, in[1]
 * source hop, in[2] destination adapter, in[3] destination hop, in[4] initial credits (0: the link's), in[5]
 * flags. Priority 3, weight 1, flow control on at both ends unless asked off. */
IOReturn rtbm_lane::pathOpenCall(struct rtbm_free_path *paths, const uint64_t *in, uint64_t *out)
{
	uint32_t slot = 0;

	while (slot < RTBM_MAX_PATHS && paths[slot].path)
		slot++;
	if (slot == RTBM_MAX_PATHS)
		return kIOReturnNoSpace;
	IOThunderboltPort *src = tb_Switch_portAtIndex((IOThunderboltSwitch *)fSwitch, (int)in[0], false);
	IOThunderboltPort *dst = tb_Switch_portAtIndex((IOThunderboltSwitch *)fSwitch, (int)in[2], false);
	if (!src || !dst)
		return kIOReturnBadArgument;
	IOThunderboltPath *p = tb_Path_withController((IOThunderboltController *)fController);
	if (!p)
		return kIOReturnNoResources;
	uint32_t c = in[4] && in[4] != RTBM_UNSET ? (uint32_t)in[4] : credits();
	bool fc = !(in[5] & RTBM_PATH_NO_FLOWCTL);
	tb_AbstractPath_setInitialCredits(p, c);
	tb_AbstractPath_setSourceInitialCredits(p, c > 2 ? c - 2 : c);
	tb_AbstractPath_setDestinationInitialCredits(p, c > 2 ? c - 2 : c);
	tb_AbstractPath_setPriority(p, 3);
	tb_AbstractPath_setWeight(p, 1);
	tb_AbstractPath_setCounterEnable(p, 7);
	tb_AbstractPath_setDropPacketEnable(p, 0);
	tb_AbstractPath_setIngressFlowControlEnable(p, fc ? 7 : 0);
	tb_AbstractPath_setEgressFlowControlEnable(p, fc ? 7 : 0);
	tb_AbstractPath_setIngressSharedBufferingEnable(p, 0);
	tb_AbstractPath_setEgressSharedBufferingEnable(p, 0);
	tb_AbstractPath_setNonFlowControlledCredits(p, 0);
	tb_AbstractPath_setFlags(p, 0);
	tb_Path_setRoutingOptions(p, RTBM_PATH_ROUTING);
	tb_Path_setSourceHopIDRange(p, tb_hop_range((uint16_t)in[1], (uint16_t)in[1]));
	tb_Path_setDestinationHopIDRange(p, tb_hop_range((uint16_t)in[3], (uint16_t)in[3]));
	tb_Path_setSourcePort(p, src);
	tb_Path_setDestinationPort(p, dst);
	IOReturn r = tb_Path_allocate(p);
	if (r != kIOReturnSuccess) {
		tb_release(p);
		RTBM_LOG("path %u(h%u)->%u(h%u) allocate 0x%x", (uint32_t)in[0], (uint16_t)in[1], (uint32_t)in[2],
			 (uint16_t)in[3], r);
		return r;
	}
	bool active = false;
	if (in[5] & RTBM_PATH_ACTIVATE) {
		r = tb_Path_activateSynchronous(p);
		if (r != kIOReturnSuccess) {
			tb_Path_deallocate(p);
			tb_release(p);
			RTBM_LOG("path activate 0x%x", r);
			return r;
		}
		active = true;
	}
	paths[slot].path = p;
	paths[slot].active = active;
	out[0] = slot;
	RTBM_LOG("path slot %u: adapter %u hop %u -> adapter %u hop %u, credits %u, flow control %d, %s", slot,
		 (uint32_t)in[0], (uint16_t)in[1], (uint32_t)in[2], (uint16_t)in[3], c, fc, active ? "active" : "allocated");
	return kIOReturnSuccess;
}

IOReturn rtbm_lane::pathCloseCall(struct rtbm_free_path *paths, uint64_t slot)
{
	if (slot >= RTBM_MAX_PATHS || !paths[slot].path)
		return kIOReturnBadArgument;
	if (paths[slot].active)
		tb_Path_deactivateSynchronous(paths[slot].path);
	tb_Path_deallocate(paths[slot].path);
	tb_release(paths[slot].path);
	paths[slot].path = nullptr;
	paths[slot].active = false;
	return kIOReturnSuccess;
}

/* every path of a client, at its release: also after the link went (the paths are the local router's) */
void rtbm_lane::closeFreePaths(struct rtbm_free_path *paths)
{
	for (uint64_t i = 0; i < RTBM_MAX_PATHS; i++)
		if (paths[i].path)
			pathCloseCall(paths, i);
}

/* ---- ring mode: the claim and the release (NOTES.md 3) ------------------------------------------------ */

/* receive slots first .. first + count - 1 posted by the kernel through the core, RDMANY_TB_POST_MAX a call */
int rtbm_lane::postRx(struct lcore_lane *ln, uint32_t first, uint32_t count)
{
	struct rdmany_tb_post_entry e[RDMANY_TB_POST_MAX];
	uint32_t slot = first, end = first + count, n, i;
	int ret = 0;

	while (!ret && slot < end) {
		n = min(end - slot, RDMANY_TB_POST_MAX);
		for (i = 0; i < n; i++) {
			e[i].slot = slot + i;
			e[i].word = 0;
		}
		ret = lcore_post(ln, RDMANY_TB_RING_RX, n, e);
		slot += n;
	}
	return ret;
}

/* The lane of this position (the owner's, or the parked one), read under the position's lock: no lane is
 * freed meanwhile.
 * live: the core's lcore_info, whose pending count is a load of the transmit ring's index word: only for the
 *   lane's owner, in a call where the design allows such a load (CHECK).
 * Otherwise (INFO, the status page, MAP, POST's answer, the claim's answer): the same fields, read as
 *   lcore_info reads them, with no register access. While the kernel writes the descriptors the pending count
 *   is counted in descriptor memory (from the kernel's oldest descriptor not seen done to its next one: the
 *   descriptors the controller has not marked done); once the process writes them, it is what the back end
 *   saw at its last load or store of the index word. */
bool rtbm_lane::ringSnap(struct lcore_lane *mine, struct rdmany_tb_lane_info *li, bool *lost, uint64_t core[4], bool live)
{
	struct lcore_lane *ln;
	bool have = false;

	mutex_lock(&fPos.lock);
	ln = mine;
	if (!ln && !list_empty(&fPos.lanes))
		ln = list_entry(fPos.lanes.next, struct lcore_lane, node);
	if (ln && live) {
		lcore_info(ln, li);
	} else if (ln) {
		unsigned long flags;
		uint32_t size, c, pending = 0;

		memset(li, 0, sizeof(*li));
		mutex_lock(&ln->lock);
		li->lane = ln->id;
		li->state = ln->state;
		li->ring_size = ln->ring_size;
		li->e2e = ln->e2e;
		li->hop_out = ln->hop_out;
		li->hop_in = ln->hop_in;
		li->tx_ring = ln->tx_ring;
		li->rx_ring = ln->rx_ring;
		li->chunk_bytes = ln->chunk_bytes;
		li->tx_chunks = ln->tx_chunks;
		li->rx_chunks = ln->rx_chunks;
		li->reason = ln->status->reason;
		spin_lock_irqsave(&ln->bell, flags);
		li->unlock = ln->unlock;
		li->tx_head = ln->ktx.head;
		li->tx_tail = ln->ktx.tail;
		li->rx_head = ln->krx.head;
		li->rx_tail = ln->krx.tail;
		size = ln->ring_size ? ln->ring_size : 1;
		if (ln->rings_on && ln->ktx.d && !rtbm_hw_is_gone(&fHw)) {
			if (ln->unlock & RDMANY_TB_UNLOCKED_DESC) {
				pending = rtbm_hw_seen_tx_pending(ln);
			} else {
				/* the lane's lock is held: its rings cannot be stopped, nor its views of them
				 * removed, meanwhile */
				for (c = ln->ktx.tail; c != ln->ktx.head; c = (c + 1) % size)
					if (!(READ_ONCE(ln->ktx.d[c].word) & RDMANY_TB_D_DONE))
						break;
				pending = (ln->ktx.head + size - c) % size;
			}
		}
		li->tx_pending = pending;
		spin_unlock_irqrestore(&ln->bell, flags);
		mutex_unlock(&ln->lock);
	}
	if (ln) {
		*lost = READ_ONCE(ln->lost);
		core[0] = ln->status->sunk;
		core[1] = ln->status->posts;
		core[2] = ln->status->tx_posted;
		core[3] = ln->status->rx_posted;
		have = true;
	}
	mutex_unlock(&fPos.lock);
	return have;
}

/* One claim through the core, exact wire hops or "first free from N". noadopt: the core's own "never adopt"
 * (a drained lane nobody owns on the wire hops asked is taken down first, one with frames pending refuses the
 * claim). */
int rtbm_lane::ringClaimTry(rtbm_client *c, const struct rtbm_claim *rq, bool noadopt, struct lcore_lane **ln,
			    bool *adopted)
{
	struct rdmany_tb_claim crq;
	int ret;

	bzero(&crq, sizeof(crq));
	crq.ring_size = rq->ring_size ? rq->ring_size : RTBM_RING_DEFAULT;
	crq.e2e = rq->e2e;
	crq.tx_bytes = RTBM_TX_BYTES;
	crq.rx_bytes = RTBM_RX_BYTES;
	crq.chunk_bytes = RTBM_CHUNK_BYTES;
	if (!rq->hop_out || (rq->flags & RTBM_CLAIM_FIRST_FREE)) {
		/* "first free from N" over a core that takes exact hops: the next hop while the claim answers busy
		 * (a parked lane of the same geometry on a later hop is adopted on the way) */
		uint32_t h = rq->hop_out ? rq->hop_out : RTBM_HOP_FIRST;

		for (ret = -EBUSY; h <= fMaxHop && ret == -EBUSY; h++) {
			crq.hop_out = h;
			crq.hop_in = rq->hop_in ? rq->hop_in : h;
			ret = lcore_claim(&fPos, &crq, c, noadopt, ln, adopted);
		}
	} else {
		crq.hop_out = rq->hop_out;
		crq.hop_in = rq->hop_in ? rq->hop_in : rq->hop_out;     /* never 0: the core reads 0 as hop 10 */
		ret = lcore_claim(&fPos, &crq, c, noadopt, ln, adopted);
	}
	return ret;
}

/* RTBM_CLAIM_REMAKE when the parked lane is on other wire hops than those asked (the core's "never adopt"
 * only meets a lane on the wire hops asked), and (`grace`) any claim refused for room at a position that keeps no
 * lane, whose parked lane is then the sink of the release's grace (the core's LCORE_GO_UNKEPT): a parked lane nobody
 * owns that has drained is taken down here, then the claim is made again, so that no claim waits for the grace's
 * end, whatever wire hops it asks. Its pending count is read with no register access (a parked lane's descriptors
 * are the kernel's: the done marks); it cannot grow while nobody owns the lane. */
bool rtbm_lane::remakeParked(bool grace)
{
	struct lcore_lane *ln;
	struct rdmany_tb_lane_info li;
	uint64_t core[4];
	uint32_t ho = 0, hi = 0;
	bool found = false, lost = false;
	int ret;

	mutex_lock(&fPos.lock);
	list_for_each_entry(ln, &fPos.lanes, node)
		if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED) {
			found = true;
			ho = ln->hop_out;
			hi = ln->hop_in;
		}
	mutex_unlock(&fPos.lock);
	if (!found)
		return false;
	bzero(&li, sizeof(li));
	if (!ringSnap(nullptr, &li, &lost, core, false) || li.hop_out != ho || li.hop_in != hi || li.tx_pending)
		return false;
	/* -ENOENT: the janitor or an administrator removed it meanwhile; the pair is free all the same. In the grace,
	 * lcore_end_sink: only a drained sink of the release's grace, refusing any other lane (-EBUSY: a kept one), torn
	 * down as the grace's end does, with the core's own line and the release's reason */
	ret = grace ? lcore_end_sink(&fPos, ho, hi) : lcore_teardown_parked(&fPos, ho, hi);
	if (!ret && !grace)
		RTBM_LOG("channel %u: a remake: the drained parked lane on wire hops %u out %u in was taken down first",
			 fChannel, ho, hi);
	return ret == 0 || ret == -ENOENT;
}

/* The janitor's pass, inside the core's window (fInCore), ring mode: the bound on a park whose frames do not
 * leave, as kmed_tick keeps it in the other mode (RTBM_PARK_TEARDOWN_MS, kmed.h). The link core refuses a
 * claim of a parked lane while transmit descriptors of its previous owner are pending (-EAGAIN, Busy: H4), and only
 * the peer takes them: toward a peer that never does (no receive ring on that wire hop, its credits withheld) the lane
 * would stay parked and every claim refused for good. The core's own janitor keeps no such bound (on Linux a teardown
 * over pending descriptors can stop an AMD router's transmit side for good); a Mac tolerates one, as an administrator's
 * TEARDOWN shows. So: the pending count of the parked lane nobody owns, its peer not gone, read with no register access
 * (a parked lane's descriptors are the kernel's: their done marks); its clock starts at the first pass that sees it
 * and starts again whenever the count falls (it cannot grow while nobody owns the lane), so a slow drain is not cut;
 * past the bound, lcore_teardown_parked() (the core's TEARDOWN, which logs it as root's), under fClaimLock so that no
 * claim adopts the lane in between. Returns the delay to the pass that must look again, or 0. */
unsigned int rtbm_lane::ringParkBound()
{
	struct lcore_lane *ln;
	uint64_t now = now_ns() / 1000000ull;
	uint32_t id = 0, ho = 0, hi = 0, pending = 0;
	bool found = false;
	int ret;

	IOLockLock(fClaimLock);
	mutex_lock(&fPos.lock);
	list_for_each_entry(ln, &fPos.lanes, node)
		if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED && !READ_ONCE(ln->lost)) {
			found = true;
			id = ln->id;
			ho = ln->hop_out;
			hi = ln->hop_in;
			/* the count the claim's refusal goes by (the core's lcore_tx_pending: the index word, as the core's
			 * janitor loads it for a parked lane), so that the bound and the wait it bounds never disagree */
			mutex_lock(&ln->lock);
			pending = lcore_tx_pending(ln);
			mutex_unlock(&ln->lock);
		}
	mutex_unlock(&fPos.lock);
	if (!found || !pending) {
		fParkLane = 0;
		IOLockUnlock(fClaimLock);
		return 0;
	}
	if (fParkLane != id || pending < fParkPending) {
		fParkLane = id;
		fParkPending = pending;
		fParkSince = now;
		IOLockUnlock(fClaimLock);
		return RTBM_PARK_TEARDOWN_MS;
	}
	if (now - fParkSince < RTBM_PARK_TEARDOWN_MS) {
		IOLockUnlock(fClaimLock);
		return (unsigned int)(RTBM_PARK_TEARDOWN_MS - (now - fParkSince));
	}
	RTBM_LOG("channel %u: the parked lane %u's %u transmit frames have not moved for %u ms: torn down over them, the next claim makes a fresh lane",
		 fChannel, id, pending, RTBM_PARK_TEARDOWN_MS);
	ret = lcore_teardown_parked(&fPos, ho, hi);
	fParkLane = 0;
	fParkExpired++;
	IOLockUnlock(fClaimLock);
	if (ret && ret != -ENOENT)
		RTBM_LOG("channel %u: the parked lane's teardown at the bound answered %d", fChannel, ret);
	return 0;
}

IOReturn rtbm_lane::ringClaim(rtbm_client *c, const struct rtbm_claim *rq, struct rtbm_claim_out *out)
{
	bool fresh = (rq->flags & RTBM_CLAIM_EAGER) != 0;
	bool noadopt = fresh || (rq->flags & RTBM_CLAIM_REMAKE);
	IOReturn r;

	if (!fPosReady)
		return kIOReturnNotReady;
	if (fPairMode == RTBM_PAIR_KMED)
		return kIOReturnExclusiveAccess;        /* kernel-mediated mode holds the ring pair */
	/* one ring-mode claim at a time: between a remake's look at a parked lane and its teardown no other
	 * claim can adopt that lane (and give it frames) */
	IOLockLock(fClaimLock);
	r = ringClaimL(c, rq, out, fresh, noadopt);
	IOLockUnlock(fClaimLock);
	return r;
}

IOReturn rtbm_lane::ringClaimL(rtbm_client *c, const struct rtbm_claim *rq, struct rtbm_claim_out *out, bool fresh,
			       bool noadopt)
{
	struct rdmany_tb_lane_info li;
	struct lcore_lane *ln = nullptr;
	bool adopted = false, lost = false;
	uint32_t eagerFrom = 0, eagerTo = 0, size, rxTail = 0, rxHead0 = 0, reaped = 0;
	unsigned long flags;
	uint64_t core[4];
	int ret;

	ret = ringClaimTry(c, rq, noadopt, &ln, &adopted);
	/* a claim refused for room: a remake's, or any at a position that keeps no lane (keep_paths is the previous
	 * claim's RTBM_CLAIM_KEEP: false, its drained parked lane is the release's grace sink), takes that lane down */
	if (ret == -EBUSY && ((rq->flags & RTBM_CLAIM_REMAKE) || !fPos.keep_paths) &&
	    remakeParked(!(rq->flags & RTBM_CLAIM_REMAKE)))
		ret = ringClaimTry(c, rq, noadopt, &ln, &adopted);
	if (ret)
		return rtbm_errno_ret(ret);
	ln->front = c;
	if (!adopted) {
		/* the eager claim (RTBM_CLAIM_EAGER): the process writes descriptors and index words from the start
		 * (the ceiling is 2: rtbm_claim_check) */
		if (fresh && !(ret = lcore_unlock_early(ln, RDMANY_TB_UNLOCKED_DESC | RDMANY_TB_UNLOCKED_REGS)))
			c->fUnlock |= RTBM_UNLOCKED_DESC | RTBM_UNLOCKED_REGS;
		if (!ret)
			ret = lcore_start(ln);
		size = ln->ring_size;
		/* The kernel's posting writes the receive ring from the core's index (krx.head, 0 for a fresh lane): a
		 * ring whose software index the family left elsewhere at its start would get descriptors the controller
		 * does not look at. Refused, said once per claim; never seen. -EIO: the claim answers IOError below,
		 * which the library does not repeat (it repeats Busy only, tbk4_claim). */
		if (!ret && !fresh) {
			spin_lock_irqsave(&ln->bell, flags);
			rxHead0 = ln->krx.head;
			spin_unlock_irqrestore(&ln->bell, flags);
			if (ln->rx_sw_start != rxHead0) {
				RTBM_LOG("channel %u: lane %u: the receive ring's software index is %u after its start, the kernel's posting begins at %u: refused (a fresh ring is taken to start at its index 0); the claim answers IOError, not to be repeated",
					 fChannel, ln->id, ln->rx_sw_start, rxHead0);
				ret = -EIO;
			}
		}
		/* The receive descriptors before the paths (the core's R4; the back end's rings_start activates no
		 * path), all but the last: by the kernel through the core; with the eager claim,
		 * whose process holds the descriptors from the start and could post none before this call returns,
		 * written here as that process would write them, descriptor d at slot d from the index the rings
		 * started at, and the index stored through the core (BELL's call). Then the paths. Then the last
		 * descriptor: with end-to-end flow control the receive ring's credit grant goes out on this end's
		 * transmit path, so a grant sent before the paths may be lost, and the peer, whose sends wait for
		 * credits, would wait for the next one (every tE2ERate, up to 1 s, if this controller sends them); the
		 * last post makes one on an active path. This order is the shell's alone: the link core's form of it
		 * (rx_last_after_paths) stays off (its definition above says why), so that the controller is
		 * shown a receive descriptor after the paths exactly once. The answer gives the indexes the owner
		 * starts from: the eager claim's, which the library takes as they are (tbk4_ring_old); the kernel's,
		 * with the tail at the ring's first descriptor, where the kernel's posting began (not the kernel's tail
		 * before the last post, which is the same index unless the paths-first fallback ran), so that every
		 * frame that came in since the paths, which the claim's own posts reap and move the kernel's tail past,
		 * is the owner's to read: those between the paths and the last post (then the core may promote the lane
		 * to HEARD in that post: a clean frame came in, the claim answers HEARD, as kernel-mediated mode does),
		 * and, after the fallback, those that landed during the posting itself (left behind the answer, they
		 * would leave the ring short by as many for the lane's life; they do not make the lane HEARD:
		 * lcore_paths clears `heard`, the next frame does). */
		if (!ret && !fresh)
			ret = postRx(ln, 0, size - 2);
		if (!ret && fresh) {
			eagerFrom = ln->rx_sw_start;
			eagerTo = (eagerFrom + size - 1) % size;
			ret = rtbm_hw_rx_fill(ln, eagerFrom, size - 2) ?
				lcore_kick(ln, RDMANY_TB_RING_RX, (eagerFrom + size - 2) % size) : -ENETDOWN;
		}
		if (!ret)
			ret = lcore_paths(ln);
		if (!ret && !fresh) {
			/* frames the claim's own posts reaped before the paths were its (the fallback only): for the log */
			spin_lock_irqsave(&ln->bell, flags);
			rxTail = ln->krx.tail;
			spin_unlock_irqrestore(&ln->bell, flags);
			reaped = (rxTail + size - rxHead0) % size;
			ret = postRx(ln, size - 2, 1);
		}
		if (!ret && fresh)
			ret = rtbm_hw_rx_fill(ln, (eagerFrom + size - 2) % size, 1) ? lcore_kick(ln, RDMANY_TB_RING_RX, eagerTo) :
										     -ENETDOWN;
		if (ret) {
			RTBM_LOG("channel %u: ring-mode claim failed after the lane was made (%d): released", fChannel, ret);
			/* not kept: a parked lane's policy before it must not keep this one */
			mutex_lock(&fPos.lock);
			fPos.keep_paths = false;
			mutex_unlock(&fPos.lock);
			lcore_release(ln);
			c->fUnlock &= ~(RTBM_UNLOCKED_DESC | RTBM_UNLOCKED_REGS);
			statusRefresh(nullptr);
			publish();
			/* EAGAIN here (R4 refused the paths for want of a receive descriptor, or a full ring at a fresh
			 * posting) is no "try again": the library repeats a Busy claim every 2 ms for 5 s, making and
			 * freeing a lane each time. An I/O error, which it does not repeat */
			return ret == -EAGAIN ? kIOReturnIOError : rtbm_errno_ret(ret);
		}
	}
	c->fLane = ln;
	/* the bound's watch starts again at the lane's next park (ringParkBound): what it counted belonged to the
	 * owner before this claim (fClaimLock is held) */
	fParkLane = 0;
	c->fOwns = true;
	c->fMode = RTBM_MODE_RING;
	c->fClaimFlags = rq->flags;
	c->fRevoked = false;
	if (adopted)
		fAdoptions++;
	fLastMode = RTBM_MODE_RING;
	fRingReason = 0;
	fRegsGone = false;
	/* the position's keep policy (one lane per position): the core parks this lane with its paths at its
	 * owner's release even when nothing is pending */
	mutex_lock(&fPos.lock);
	fPos.keep_paths = (rq->flags & RTBM_CLAIM_KEEP) != 0;
	mutex_unlock(&fPos.lock);
	IOLockLock(fMapLock);
	fOwner = c;
	IOLockUnlock(fMapLock);
	statusFresh(RTBM_MODE_RING, rq->flags, !adopted);
	/* a loss or a sleep notice that came during this claim may have written its words before the fresh page
	 * above, and reset flags this claim cleared */
	ringLostAgain();
	bzero(&li, sizeof(li));
	ringSnap(ln, &li, &lost, core, false);
	c->fHopOut = li.hop_out;
	c->fHopIn = li.hop_in;
	out->result = adopted ? RTBM_CLAIM_ADOPTED : RTBM_CLAIM_FRESH;
	out->state = fresh && li.state == RTBM_ST_QUIET ? RTBM_ST_HEARD : li.state;
	out->hop_out = li.hop_out;
	out->hop_in = li.hop_in;
	out->tx_ring = li.tx_ring;
	out->rx_ring = li.rx_ring;
	out->ring_size = li.ring_size;
	out->tx_pending = li.tx_pending;
	out->trust_ceiling = fTrustCeiling;
	out->rx_slots = li.rx_chunks * li.chunk_bytes / RTBM_FRAME;
	out->tx_slots = li.tx_chunks * li.chunk_bytes / RTBM_FRAME;
	out->tx_head = li.tx_head;
	out->tx_tail = li.tx_tail;
	out->rx_head = li.rx_head;
	out->rx_tail = li.rx_tail;
	if (fresh && !adopted) {
		/* the eager claim: the descriptors the shell wrote for the process (the core keeps no count of a ring
		 * the process drives) */
		out->rx_tail = eagerFrom;
		out->rx_head = eagerTo;
	} else if (!adopted) {
		/* the ring's first descriptor, where the kernel's posting began (above): every frame reaped since is the
		 * owner's */
		out->rx_tail = rxHead0;
	}
	RTBM_LOG("channel %u: ring-mode claim: lane %u %s, %s, wire hops %u out %u in, %u frames pending, receive ring tail %u head %u%s",
		 fChannel, li.lane, adopted ? "adopted" : "fresh", out->state == RTBM_ST_HEARD ? "heard" : "quiet", li.hop_out,
		 li.hop_in, li.tx_pending, out->rx_tail, out->rx_head,
		 fHw.pathsFirst ? "; paths activated before the receive descriptors (the paths-first fallback)" : "");
	if (fHw.pathsFirst && !adopted && !fresh && reaped)
		RTBM_LOG("channel %u: lane %u: %u frames landed during the claim's posting (paths first): handed to the owner from the receive ring's first descriptor",
			 fChannel, li.lane, reaped);
	statusRefresh(c);
	publish();
	return kIOReturnSuccess;
}

static void rtbm_reg_orphan_release(struct lcore_orphan *o)
{
	rtbm_reg_free(container_of(o, struct rtbm_reg, orphan));
}

/* The owner of a ring-mode lane leaves (close, death, or the termination path): link_alive cleared, the
 * register-page maps removed, then every other map (at a death released), its registrations held by the
 * lane until no descriptor can reach them, then the core's release (which takes no mapping back: the shell
 * did). */
void rtbm_lane::ringRelease(rtbm_client *c)
{
	struct lcore_lane *ln = c->fLane;
	struct rtbm_reg *later = nullptr, *r;
	uint32_t hop_out = c->fHopOut, hop_in = c->fHopIn, i;
	bool eager = (c->fClaimFlags & RTBM_CLAIM_EAGER) != 0;

	if (fStatus)
		fStatus->link_alive = 0;
	__c11_atomic_thread_fence(__ATOMIC_SEQ_CST);
	IOLockLock(fMapLock);
	dropMapsL(c, true, c->fDead != 0);
	dropMapsL(c, false, c->fDead != 0);
	if (fOwner == c)
		fOwner = nullptr;
	IOLockUnlock(fMapLock);
	if (ln) {
		/* A registration the lane does not hold is released only once the core has decided the lane's
		 * fate below: the lane is then either stopped, or holds nothing that could reach it. */
		for (i = 0; i < RTBM_MAX_REGS; i++) {
			r = c->fRegs[i];
			if (!r)
				continue;
			c->fRegs[i] = nullptr;
			r->orphan.release = rtbm_reg_orphan_release;
			if (!lcore_orphan_add(ln, &r->orphan)) {
				r->next = later;
				later = r;
			}
		}
		lcore_release(ln);        /* the caller's pointer is dead afterwards */
		c->fLane = nullptr;
		if (eager) {
			/* the eager claim (RTBM_CLAIM_EAGER): a lane left parked is torn down at close */
			if (!lcore_teardown_parked(&fPos, hop_out, hop_in))
				RTBM_LOG("channel %u: eager claim: the lane left parked was torn down at close", fChannel);
		}
	}
	while ((r = later)) {
		later = r->next;
		rtbm_reg_free(r);
	}
	while ((r = c->fRetired)) {
		c->fRetired = r->next;
		rtbm_reg_free(r);
	}
	c->fRegCount = 0;
	c->fRegBytes = 0;
	c->fOwns = false;
	c->fMode = 0;
	c->fClaimFlags = 0;
	if (!fTerminating && !asleep() && fRingReason != RTBM_END_PEER && fRingReason != RTBM_END_HOST)
		fRingReason = RTBM_END_RELEASE;
	RTBM_LOG("channel %u: ring-mode owner released", fChannel);
	statusRefresh(nullptr);
	publish();
}

void rtbm_reg_free(struct rtbm_reg *r)
{
	if (r->dma) {
		r->dma->clearMemoryDescriptor(true);
		r->dma->release();
	}
	if (r->md) {
		r->md->complete();
		r->md->release();
	}
	IOFree(r, sizeof(*r));
}

/* ---- both modes: INFO, the status page, the registry, the maps --------------------------------------------- */

IOReturn rtbm_lane::info(rtbm_client *c, struct rtbm_info *i)
{
	struct rdmany_tb_lane_info li;
	uint64_t core[4];
	bool lost = false, ring = false;

	bzero(i, sizeof(*i));
	/* the prefix (RTBM_INFO_MIN_BYTES), from values kept at start */
	i->route_string = fRouteString;
	i->lane_port_number = fLanePortNo;
	i->nhi_port_number = fNHIPortNo;
	i->nhi_max_credits = fNHIMaxCredits;
	i->lane_link_speed = fLinkSpeed;
	i->lane_link_width = fLinkWidth;
	i->max_hop_id = fMaxHop;
	i->router_tb_version = fRouterVersion;
	i->abi = RTBM_ABI;
	i->tx_cmds = RTBM_TX_SLOTS;
	/* interface 4 */
	i->channel = fChannel;
	i->trust_ceiling = fTrustCeiling;
	i->router_access = fRouterSwitch ? 1 : 0;
	i->reg_limit_mb = fRegLimitMB ? fRegLimitMB : RTBM_REG_TOTAL_MB;
	bzero(&li, sizeof(li));
	if (fPosReady)
		ring = ringSnap(c->fOwns && c->fMode == RTBM_MODE_RING ? c->fLane : nullptr, &li, &lost, core, false);
	if (ring) {
		i->mode = RTBM_MODE_RING;
		i->state = lost ? RTBM_ST_LOST : li.state;
		i->reason = lost ? fRingReason : li.reason;
		i->ring_size = li.ring_size;
		i->e2e = li.e2e;
		i->tx_wire_hop = li.hop_out;
		i->peer_wire_hop = li.hop_in;
		i->tx_ring_hop = li.tx_ring;
		i->rx_ring_hop = li.rx_ring;
		i->tx_pending = li.tx_pending;
		i->rx_pending = li.ring_size ? (li.rx_head + li.ring_size - li.rx_tail) % li.ring_size : 0;
		i->heard = li.state == RTBM_ST_HEARD;
		i->unlock = li.unlock;
		i->rx_slots = li.rx_chunks * li.chunk_bytes / RTBM_FRAME;
		i->tx_qflags = i->rx_qflags = RTBM_QFLAG_OUTSIDE;
		i->claim_flags = c->fOwns ? c->fClaimFlags : 0;
		if (li.state == RTBM_ST_PARKED && fPos.keep_paths)
			i->claim_flags |= RTBM_CLAIM_KEEP;      /* a lane kept between processes */
		i->tx_ctrl = fHw.txCtrl;
		i->rx_ctrl = fHw.rxCtrl;
		i->rx_masks = fHw.rxMasks;
		if (fHw.kview)
			i->flags |= RTBM_INFO_KVIEW;
		if (fHw.pathsFirst)
			i->flags |= RTBM_INFO_PATHS_FIRST;
	} else {
		runOp(OP_K_INFO, i);
		if (fLastMode == RTBM_MODE_RING && (i->state == RTBM_ST_NONE || i->state == RTBM_ST_STOPPED)) {
			/* the last lane was ring mode and is gone */
			i->state = fTerminating || asleep() ? RTBM_ST_LOST : RTBM_ST_STOPPED;
			i->reason = fRingReason;
		}
	}
	/* a lane present when the link went or the Mac began to sleep is LOST from that moment, before the
	 * lanes are told (at stop(), or at the wake) */
	if ((fTerminating || asleep()) && i->state >= RTBM_ST_SETUP && i->state <= RTBM_ST_PARKED) {
		i->state = RTBM_ST_LOST;
		i->reason = fTerminating ? RTBM_END_PEER : RTBM_END_HOST;
	}
	i->adoptions += fAdoptions;
	if (fStatus && fStatus->link_alive)
		i->flags |= RTBM_INFO_LINK_ALIVE;
	if (fUntested)
		i->flags |= RTBM_INFO_UNTESTED_SYSTEM;
	if (c->fOwns) {
		i->flags |= RTBM_INFO_OWNER_SELF;
		i->unlock = c->fUnlock;
		i->reg_bytes_mb = (uint32_t)((c->fRegBytes + (1ull << 20) - 1) >> 20);
		if (c->fRevoked || (c->fMode == RTBM_MODE_RING && fRegsGone))
			i->flags |= RTBM_INFO_REGS_REVOKED;
	} else if (fOwner) {
		i->flags |= RTBM_INFO_OWNER_OTHER;
		i->unlock = 0;
	}
	return kIOReturnSuccess;
}

/* A new owner's page. A fresh lane's counters and receive log start again at 0; an adopted lane keeps them. */
void rtbm_lane::statusFresh(uint32_t mode, uint32_t flags, bool fresh)
{
	if (!fStatus)
		return;
	if (fresh)
		bzero(fStatus, RTBM_STATUS_BYTES);
	probeToPage();          /* the probe counts since the service started, not since the claim */
	fStatus->status_abi = RTBM_ABI;
	fStatus->mode = mode;
	fStatus->claim_flags = flags;
	fStatus->unlock = 0;
	fStatus->regs_revoked = 0;
	fStatus->stopping = 0;
	/* link_alive written 1, then the two flags looked at again: a loss or a sleep notice sets its flag
	 * before it clears the word, so whichever order the two threads run in, the word ends 0 once either
	 * flag is set (both sides are separated by full barriers) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	fStatus->link_alive = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (fTerminating || asleep())
		fStatus->link_alive = 0;
}

/* Ring mode: the interface 4 words of the page from the core (after each call and each janitor pass).
 * Nothing is copied after the loss or the sleep notice: the page then says LOST and why. */
void rtbm_lane::statusRefresh(rtbm_client *c)
{
	struct rdmany_tb_lane_info li;
	uint64_t core[4];
	bool lost = false;

	if (!fStatus || !fPosReady || fTerminating || asleep())
		return;
	bzero(&li, sizeof(li));
	if (!ringSnap(nullptr, &li, &lost, core, false)) {
		if (fLastMode == RTBM_MODE_RING && fPairMode != RTBM_PAIR_KMED) {
			fStatus->state = RTBM_ST_STOPPED;
			fStatus->reason = fRingReason;
			fStatus->mode = 0;
			fStatus->heard = 0;
			fStatus->unlock = 0;
			fStatus->tx_pending = 0;
			fStatus->rx_pending = 0;
		}
		return;
	}
	fStatus->state = lost ? RTBM_ST_LOST : li.state;
	fStatus->heard = li.state == RTBM_ST_HEARD;
	fStatus->unlock = li.unlock;
	fStatus->mode = RTBM_MODE_RING;
	fStatus->tx_pending = li.tx_pending;
	fStatus->rx_pending = li.ring_size ? (li.rx_head + li.ring_size - li.rx_tail) % li.ring_size : 0;
	fStatus->adoptions = fAdoptions;
	fStatus->reason = lost ? fRingReason : li.reason;
	fStatus->sunk = core[0];
	fStatus->posts = core[1];
	fStatus->tx_posted = core[2];
	fStatus->rx_posted = core[3];
	fStatus->regs_revoked = fRegsGone || (c && c->fRevoked) ? 1 : 0;
	ringLostAgain();
}

/* Ring mode, after the shell wrote the page's words or cleared fRegsGone: a loss or a sleep notice that came
 * meanwhile wrote its own words first, which are written again here. Each side sets its flag before it
 * writes (the notice: a compare-and-swap, then linkGone), and this side writes before it looks (the fence):
 * one of the two always sees the other. */
void rtbm_lane::ringLostAgain()
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!fStatus || !(fTerminating || asleep()))
		return;
	fRegsGone = true;
	fRingReason = fTerminating ? RTBM_END_PEER : RTBM_END_HOST;
	fStatus->state = RTBM_ST_LOST;
	fStatus->reason = fRingReason;
	fStatus->regs_revoked = 1;
}

/* The registry properties, outside the gate and every lock of the core (fPubLock is a leaf): the state, at every
 * change of it (the page's state, or kmed's count of changes: a QUIET to HEARD in a completion reaches here through
 * a janitor pass the completion arms), and the frames pending as the page says at that moment. stateOnly: only a
 * change of state publishes (the calls after each POST or UNLOCK: no setProperty per frame); otherwise a changed
 * pending count publishes too (claims, releases, teardowns, janitor passes). */
void rtbm_lane::publish(bool stateOnly)
{
	uint32_t st, pend, gen;

	if (!fStatus || fTerminating || !fPubLock)
		return;
	IOLockLock(fPubLock);
	st = fStatus->state;
	pend = fStatus->tx_pending;
	gen = fK.gen;   /* written under the gate; a stale read only publishes at the next call */
	if (!fPubDone || st != fPubState || gen != fPubGen || (!stateOnly && pend != fPubPending)) {
		fPubDone = true;
		fPubState = st;
		fPubPending = pend;
		fPubGen = gen;
		setProperty(RTBM_PROP_STATE, (unsigned long long)st, 32);
		setProperty(RTBM_PROP_TX_PENDING, (unsigned long long)pend, 32);
	}
	IOLockUnlock(fPubLock);
}

static bool rtbm_is_regs(uint32_t t)
{
	return t == RTBM_MEM_TX_REGS || t == RTBM_MEM_RX_REGS || t == RTBM_MEM_TX_REGS_RW || t == RTBM_MEM_RX_REGS_RW;
}

/* fMapLock held. The owner's maps: the register pages, or every map. Removal is unmap(); a dead owner's maps
 * are released (freeing a map unmaps it from its task), not otherwise touched. Never redirected. May block
 * (the system's memory and VM locks): never in interrupt context (nothing here runs there). */
void rtbm_lane::dropMapsL(rtbm_client *c, bool regsOnly, bool dead)
{
	for (uint32_t t = 0; t < RTBM_MEM_TYPES; t++) {
		IOMemoryMap *m = c->fMaps[t];

		if (!m || (regsOnly && !rtbm_is_regs(t)))
			continue;
		c->fMaps[t] = nullptr;
		if (!dead)
			m->unmap();
		m->release();
	}
}

/* From the core (lcore_env_lane_zap), with the position's and the lane's locks held: link_alive cleared, then
 * the owner's register-page maps removed, or every map. */
void rtbm_lane::zapOwner(struct lcore_lane *ln, bool all)
{
	rtbm_client *c = (rtbm_client *)ln->owner;

	if (fStatus)
		fStatus->link_alive = 0;
	__c11_atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!fMapLock)
		return;
	IOLockLock(fMapLock);
	if (c && c == fOwner) {
		dropMapsL(c, true, c->fDead != 0);
		if (all)
			dropMapsL(c, false, c->fDead != 0);
	}
	IOLockUnlock(fMapLock);
}

/* From the back end, before the rings are given back: no process map of the rings' memory may outlive them
 * (the shell removes them before; this is the last line). */
void rtbm_lane::dropRingMaps()
{
	if (!fMapLock)
		return;
	IOLockLock(fMapLock);
	if (fOwner) {
		for (uint32_t t = RTBM_MEM_TX_DESC; t < RTBM_MEM_TYPES; t++) {
			IOMemoryMap *m = fOwner->fMaps[t];

			if (!m)
				continue;
			fOwner->fMaps[t] = nullptr;
			if (!fOwner->fDead)
				m->unmap();
			m->release();
		}
	}
	IOLockUnlock(fMapLock);
}

/* ---- the janitor, sleep and wake ------------------------------------------------------------------------- */

/* Make sure a pass runs within `ms` (the core asks for tens of milliseconds at the least). It may be called
 * with a controller's lock of the core held: it takes only fJanLock, and asks the timer outside it. Each
 * arming holds one retain of the service until its pass has run (or stop() has cancelled it), so that the
 * service is never freed under a pass. Ignored once the link's end began; deferred between a sleep notice and
 * its wake (the wake runs a full pass). */
void rtbm_lane::janitorArm(unsigned int ms, bool force)
{
	uint64_t iv, dl;
	bool set = false;

	if (!fJanitor || !fJanLock || fTerminating)
		return;
	if (ms < 1)
		ms = 1;
	nanoseconds_to_absolutetime((uint64_t)ms * 1000000ull, &iv);
	dl = mach_absolute_time() + iv;
	IOLockLock(fJanLock);
	if (fJanStopped || fTerminating || (asleep() && !force)) {
		IOLockUnlock(fJanLock);
		return;
	}
	if (!fJanArmed) {
		retain();               /* the pass this arms holds it */
		fJanArmed = true;
		fJanDeadline = dl;
		set = true;
	} else if (dl < fJanDeadline) {
		fJanDeadline = dl;
		set = true;
	}
	IOLockUnlock(fJanLock);
	if (set)
		fJanitor->setTimeoutMS(ms);
}

/* stop(): nothing armed any more and no pass started from now on. A pass already running is not waited for
 * here (it holds its own retain, and starts no teardown once termination has begun); stop() waits, with a
 * bound, for its work inside the core before calling this, and for its teardown after. */
void rtbm_lane::janitorStop()
{
	bool had;

	if (!fJanitor || !fJanLock)
		return;
	IOLockLock(fJanLock);
	had = fJanArmed;
	fJanArmed = false;
	fJanStopped = true;
	IOLockUnlock(fJanLock);
	/* the timer's action is not called again once these return */
	fJanitor->cancelTimeout();
	fJanitor->disable();
	if (had)
		release();              /* the retain of the pass that will not run */
}

/* The timer's action: on a thread of the system, with the janitor loop's gate held (no other code takes that
 * gate). It runs a pass only if it finds the arming's retain still there; it gives that retain back at the
 * end, and touches nothing of the service after that. */
void rtbm_lane::janitorFire(OSObject *owner, IOTimerEventSource *sender)
{
	rtbm_lane *s = (rtbm_lane *)owner;
	bool mine;

	IOLockLock(s->fJanLock);
	mine = s->fJanArmed;
	s->fJanArmed = false;
	IOLockUnlock(s->fJanLock);
	if (!mine)
		return;                 /* stop() gave this arming's retain back, or an earlier pass covered it */
	s->fPassThread = nullptr;
	s->janitorPass();
	/* if this is the last reference, free() runs here, inside the timer's action, and knows it */
	s->fPassThread = current_thread();
	s->release();
}

void rtbm_lane::janitorPass()
{
	uint32_t next = 0;
	unsigned int n;
	bool take = false;

	if (fTerminating)
		return;         /* the termination path does the rest; no teardown from here */
	if (OSCompareAndSwap(1, 0, &fWakePending))
		doWake(fWakeSeen);
	if (asleep())
		return;
	/* kernel-mediated: the parked lane's tick, or a decided teardown nobody took (not taken once
	 * termination began; a teardown taken is always run) */
	runOp(OP_K_TICK, &next, &take);
	if (take)
		kmedTeardown();
	if (next)
		janitorArm(next);
	/* ring mode: the core's slow work, which may tear a parked lane down: not once termination began. While
	 * it runs, stop() does not take the position's lock: it leaves the position's end to this pass. */
	if (fPosReady) {
		bool enter, toPass;

		IOLockLock(fJanLock);
		enter = !fTerminating;
		fInCore = enter;
		IOLockUnlock(fJanLock);
		if (enter) {
			unsigned int b;

			n = lcore_pos_janitor(&fPos);
			/* inside the window stop() waits for (fInCore): the bound may tear the parked lane down */
			b = ringParkBound();
			if (b && (!n || b < n))
				n = b;
			IOLockLock(fJanLock);
			fInCore = false;
			toPass = fCoreToPass;
			fCoreToPass = false;
			IOLockUnlock(fJanLock);
			if (toPass) {
				/* stop() ran meanwhile: the position's end, as stop() would have done it */
				lcore_pos_peer(&fPos, false);
				lcore_pos_destroy(&fPos);
				RTBM_LOG("channel %u: the position ended by the janitor's pass, after stop()", fChannel);
				return;
			}
			if (n)
				janitorArm(n);
		}
	}
	statusRefresh(nullptr);
	publish();
}

/* On the janitor's loop, after the wake notice that found the sleep word `seen`. Nothing is done if a newer
 * sleep was noticed since (its own wake will do this), and the service is awake again only if none was
 * noticed while this ran.
 * What a lane lost at a sleep keeps until then: kernel-mediated, its queues, paths, commands and buffers, its
 * receive commands no longer posted again; it is torn down here. Ring mode: its rings stay started, its paths
 * active and its buffers mapped for the controller; the kernel makes no register access to it and its owner's
 * register-page maps are gone. Told here that its peer went, it is lost: a parked one goes at the janitor's
 * next pass, an owned one at its owner's release (or at the service's stop). */
void rtbm_lane::doWake(UInt32 seen)
{
	if (fSleepWord != seen || fTerminating)
		return;
	/* the lanes told what the sleep notice did not tell them (it takes no gate and no core lock) */
	linkLostBook(RTBM_END_HOST);
	/* kernel-mediated: the decided teardown runs now, on the janitor's thread (not once termination began:
	 * stop() takes it then; one already running, stop() waits for with a bound); then the service may be
	 * claimed again */
	if (runOp(OP_K_TAKE_JAN) == kIOReturnSuccess)
		kmedTeardown();
	runOp(OP_K_WAKE);
	/* ring mode: the link object still exists (or the termination would have begun): the position is present
	 * again */
	if (fPosReady && !fTerminating)
		lcore_pos_peer(&fPos, true);
	if (!OSCompareAndSwap(seen, seen & ~1u, &fSleepWord)) {
		/* a newer sleep was noticed while this ran: still asleep, the position absent again */
		if (fPosReady)
			lcore_pos_peer(&fPos, false);
		RTBM_LOG("channel %u: a sleep was noticed during the wake's work: still asleep", fChannel);
		return;
	}
	/* kernel-mediated: a teardown that was running across the sleep and ended between the first OP_K_WAKE and
	 * the clear above found the service still asleep (tdFreeL applies the wake only when awake): applied now */
	runOp(OP_K_WAKE);
	RTBM_LOG("channel %u: wake", fChannel);
}

/* The root domain's notices to a priority client. The handler touches no register, calls nothing of the
 * family, and takes no gate and no lock of the link core (only rtbm_hw.lock and fMapLock). Returning success
 * with the notice's answer left as it is acknowledges at once. */
IOReturn rtbm_lane::powerNote(void *target, void *ref, UInt32 msg, IOService *provider, void *arg, vm_size_t size)
{
	rtbm_lane *s = (rtbm_lane *)target;

	switch (msg) {
	case kIOMessageSystemWillSleep:
		s->sleepNotice();
		break;
	case kIOMessageSystemHasPoweredOn:
		s->wakeNotice();
		break;
	default:
		break;
	}
	return kIOReturnSuccess;
}

/* Always acted on, even while the previous wake's work is still to come: asleep, a new generation, then the
 * protective steps (idempotent). */
void rtbm_lane::sleepNotice()
{
	UInt32 w;

	if (fTerminating)
		return;
	do {
		w = fSleepWord;
	} while (!OSCompareAndSwap(w, (w | 1u) + 2u, &fSleepWord));
	linkGone(RTBM_END_HOST);
	RTBM_LOG("channel %u: sleep: link_alive cleared, register maps removed, lanes lost", fChannel);
}

void rtbm_lane::wakeNotice()
{
	UInt32 w = fSleepWord;

	if (fTerminating || !(w & 1u))
		return;
	fWakeSeen = w;
	OSCompareAndSwap(0, 1, &fWakePending);
	janitorArm(1, true);
}

/* ======================================================================================================== */
/* ---- the user client ---------------------------------------------------------------------------------- */

bool rtbm_client::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
		return false;
	fTask = owningTask;
	fAdmin = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	fLock = IOLockAlloc();
	return fLock != nullptr;
}

/* Opening claims nothing: any number of clients may be open (INFO for any, TEARDOWN for an administrator). */
bool rtbm_client::start(IOService *provider)
{
	rtbm_lane *s = OSDynamicCast(ai_maurienne_rdma_anywhere_tb_Lane, provider);

	if (!s || !IOUserClient::start(provider))
		return false;
	s->retain();
	fSvc = s;
	return true;
}

/* The termination path: close and death are never called once the provider's termination began, so every
 * clean-up of an owner is reached from here too. Runs after the client's calls in flight have returned. */
void rtbm_client::stop(IOService *provider)
{
	releaseAll();
	IOUserClient::stop(provider);
}

void rtbm_client::free()
{
	if (fSvc) {
		if (fSvc->fMapLock) {
			IOLockLock(fSvc->fMapLock);
			if (fSvc->fOwner == this)
				fSvc->fOwner = nullptr;
			fSvc->dropMapsL(this, false, true);
			IOLockUnlock(fSvc->fMapLock);
		}
		fSvc->release();
		fSvc = nullptr;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOUserClient::free();
}

/* Idempotent: close, death (through the base class's death entry, which closes once) and stop all end here. */
IOReturn rtbm_client::clientClose()
{
	releaseAll();
	terminate();
	return kIOReturnSuccess;
}

/* The owning process died: its maps are released rather than unmapped. The base class calls clientClose()
 * once, guarded against a close the process made before. */
IOReturn rtbm_client::clientDied()
{
	OSCompareAndSwap(0, 1, &fDead);
	return IOUserClient::clientDied();
}

void rtbm_client::releaseAll()
{
	if (!fSvc || !fLock)
		return;
	IOLockLock(fLock);
	if (!fReleased) {
		fReleased = true;
		if (fOwns) {
			if (fMode == RTBM_MODE_RING)
				fSvc->ringRelease(this);
			else
				fSvc->kmedRelease(this);
		}
		/* Keys forgotten, router paths closed. Departure from the installed extension: its arbitrary paths
		 * belonged to the service and were closed at the owner's release and in the teardown, after the
		 * lane's own paths; here they belong to the client that opened them (no claim is needed for them)
		 * and are closed when that client goes, after its lane's release, whatever the service's state,
		 * outside the service's gate. */
		fSvc->closeFreePaths(fPaths);
		fUnlock = 0;
		fRevoked = false;
	}
	IOLockUnlock(fLock);
}

/* The system's own mapping path is not offered: MAP is the only way to map. */
IOReturn rtbm_client::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	return kIOReturnUnsupported;
}

IOReturn rtbm_client::doClaim(IOExternalMethodArguments *a)
{
	struct rtbm_claim rq;
	struct rtbm_claim_out o;
	enum kmed_res res;
	IOReturn r;

	if (!a->structureInput || a->structureInputSize < sizeof(rq) || !a->structureOutput ||
	    a->structureOutputSize < sizeof(o))
		return kIOReturnBadArgument;
	if (fOwns || fSvc->fLeaked)
		return kIOReturnNotPermitted;
	memcpy(&rq, a->structureInput, sizeof(rq));
	bzero(&o, sizeof(o));
	/* L15: RTBM_CLAIM_KEEP is an administrator's (NotPrivileged otherwise) */
	res = rtbm_claim_check(&rq, fSvc->fTrustCeiling, fSvc->fMaxHop, fAdmin);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	/* the personality's group, when set, says who may claim, as a device node's group says who may open the
	 * device on Linux: an administrator, or a member of that group on the caller's credential now (this call runs
	 * on the caller's thread). A failed lookup is not membership. Every call that needs a lane follows from it */
	if (fSvc->fGroupSet) {
		int member = 0;

		/* the credential checked is the one that will use the lane: the claim comes from the task that opened
		 * the connection, which every later call must be too (MAP, POST, SEND check it) */
		if (current_task() != fTask)
			return kIOReturnNotPermitted;
		if (!fAdmin && fSvc->fGroupOk &&
		    kauth_cred_ismember_gid(kauth_cred_get(), (gid_t)fSvc->fGroup, &member) != 0)
			member = 0;
		res = rtbm_group_check(1, fAdmin, member);
		if (res != KMED_OK)
			return rtbm_kmed_ret(res);
	}
	if (fSvc->fTerminating || fSvc->fDetached)
		return kIOReturnNotAttached;
	if (fSvc->asleep())
		return kIOReturnOffline;
	r = rq.mode == RTBM_MODE_KMED ? fSvc->kmedClaim(this, &rq, &o) : fSvc->ringClaim(this, &rq, &o);
	if (r == kIOReturnSuccess) {
		memcpy(a->structureOutput, &o, sizeof(o));
		a->structureOutputSize = sizeof(o);
	}
	return r;
}

/* MAP: in the caller's task (the owner's), a unique mapping, the cache mode asked explicitly, read-only or
 * not by type and by the unlock; kept in the owner's table, one per type. */
IOReturn rtbm_client::doMap(uint32_t type, uint64_t *addr, uint64_t *len)
{
	struct rdmany_tb_lane_info li;
	struct rtbm_hw *hw = &fSvc->fHw;
	IOMemoryDescriptor *md = nullptr;
	IOMemoryMap *map;
	uint64_t core[4];
	uint32_t state = 0, ro = 1, unc = 0;
	enum kmed_res res;
	bool lost = false, ringMem = type >= RTBM_MEM_TX_DESC;
	IOOptionBits opt;
	IOReturn r;

	if (type >= RTBM_MEM_TYPES)
		return kIOReturnBadArgument;
	if (!fOwns || current_task() != fTask)
		return kIOReturnNotPermitted;
	if (fMode == RTBM_MODE_RING) {
		bzero(&li, sizeof(li));
		if (!fSvc->ringSnap(fLane, &li, &lost, core, false))
			return kIOReturnOffline;
		state = lost ? RTBM_ST_LOST : li.state;
	} else {
		fSvc->runOp(OP_K_STATE, &state);
	}
	res = rtbm_map_check(type, fMode, state, fUnlock, &ro, &unc);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	if (rtbm_is_regs(type) && fRevoked)
		return kIOReturnOffline;
	switch (type) {
	case RTBM_MEM_STATUS:
		md = fSvc->fStatusBuf;
		if (md)
			md->retain();
		break;
	case RTBM_MEM_TX:
	case RTBM_MEM_RX:
		if (fMode == RTBM_MODE_RING) {
			md = type == RTBM_MEM_TX ? hw->txBuf : hw->rxBuf;
			if (md)
				md->retain();
		} else {
			fSvc->runOp(OP_K_BUF_MD, &type, &md);
		}
		break;
	default:
		if (fMode == RTBM_MODE_RING) {
			switch (type) {
			case RTBM_MEM_TX_DESC: case RTBM_MEM_TX_DESC_RW: md = hw->txDescMd; break;
			case RTBM_MEM_RX_DESC: case RTBM_MEM_RX_DESC_RW: md = hw->rxDescMd; break;
			case RTBM_MEM_TX_REGS: case RTBM_MEM_TX_REGS_RW: md = hw->txRegsMd; break;
			case RTBM_MEM_RX_REGS: case RTBM_MEM_RX_REGS_RW: md = hw->rxRegsMd; break;
			}
			if (md)
				md->retain();
		} else {
			r = fSvc->runOp(OP_K_DESC_MD, &type, &md);
			/* NotPermitted on a lane that changed hands (kmed_desc_map_check), not a dead link */
			if (!md && r != kIOReturnSuccess)
				return r;
		}
		break;
	}
	if (!md)
		return kIOReturnOffline;
	opt = kIOMapAnywhere | kIOMapUnique | (unc ? kIOMapInhibitCache : kIOMapDefaultCache) | (ro ? kIOMapReadOnly : 0);
	IOLockLock(fSvc->fMapLock);
	if (ringMem && (fSvc->fLinkGone || fSvc->asleep() || (fMode == RTBM_MODE_RING && rtbm_hw_is_gone(hw)))) {
		r = kIOReturnNotAttached;       /* no ring memory is mapped once the link went or the Mac slept */
	} else if (fMaps[type]) {
		r = kIOReturnExclusiveAccess;
	} else if (fSvc->fOwner != this) {
		r = kIOReturnNotPermitted;
	} else {
		map = md->createMappingInTask(fTask, 0, opt);
		if (!map) {
			r = kIOReturnNoMemory;
		} else {
			fMaps[type] = map;
			*addr = map->getAddress();
			*len = map->getLength();
			r = kIOReturnSuccess;
		}
	}
	IOLockUnlock(fSvc->fMapLock);
	md->release();
	return r;
}

IOReturn rtbm_client::doUnmap(uint32_t type)
{
	IOReturn r = kIOReturnNotFound;

	if (type >= RTBM_MEM_TYPES)
		return kIOReturnBadArgument;
	if (!fOwns)
		return kIOReturnNotPermitted;
	IOLockLock(fSvc->fMapLock);
	if (fMaps[type]) {
		IOMemoryMap *m = fMaps[type];

		fMaps[type] = nullptr;
		if (!fDead)
			m->unmap();
		m->release();
		r = kIOReturnSuccess;
	}
	IOLockUnlock(fSvc->fMapLock);
	return r;
}

IOReturn rtbm_client::doPost(IOExternalMethodArguments *a)
{
	struct rtbm_post p;
	struct rdmany_tb_lane_info li;
	uint64_t core[4];
	bool lost = false;
	int ret;

	if (!a->structureInput || a->structureInputSize < 8)
		return kIOReturnBadArgument;
	bzero(&p, sizeof(p));
	memcpy(&p, a->structureInput, a->structureInputSize < sizeof(p) ? a->structureInputSize : sizeof(p));
	if (!p.count || p.count > RTBM_POST_MAX || a->structureInputSize < 8 + 8 * (uint64_t)p.count)
		return kIOReturnBadArgument;
	if (!fOwns)
		return kIOReturnNotPermitted;
	if (fMode != RTBM_MODE_RING)
		return kIOReturnUnsupported;
	if (fRevoked || fSvc->asleep())
		return kIOReturnOffline;
	if (fSvc->fTerminating)
		return kIOReturnNotAttached;
	ret = lcore_post(fLane, p.ring, p.count, (const struct rdmany_tb_post_entry *)p.e);
	if (a->scalarOutputCount >= 1) {
		bzero(&li, sizeof(li));
		fSvc->ringSnap(fLane, &li, &lost, core, false);
		a->scalarOutput[0] = lost ? RTBM_ST_LOST : li.state;
	}
	fSvc->statusRefresh(this);
	fSvc->publish(true);    /* a POST may promote the lane to HEARD */
	return rtbm_errno_ret(ret);
}

IOReturn rtbm_client::doUnlock(uint64_t key, IOExternalMethodArguments *a)
{
	struct rtbm_unlock_out o;
	uint32_t bit = 0;
	enum kmed_res res;
	int ret;

	/* ROUTER: the personality's switch and an administrator (configuration writes on the local router and
	 * arbitrary paths reach every ring of the host interface) */
	if (key == RTBM_UNLOCK_ROUTER && !fAdmin)
		return kIOReturnNotPrivileged;
	res = rtbm_unlock_check(key, fOwns ? fMode : 0, fSvc->fTrustCeiling, fSvc->fRouterSwitch, fUnlock, &bit);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	if (bit == RTBM_UNLOCKED_ROUTER) {
		fUnlock |= bit;
	} else {
		if (!fOwns || fMode != RTBM_MODE_RING)
			return kIOReturnNotPermitted;
		if (fRevoked || fSvc->asleep())
			return kIOReturnOffline;
		if (fSvc->fTerminating)
			return kIOReturnNotAttached;
		/* a level held is answered Success without asking again (the eager claim holds both from the start) */
		if (!(fUnlock & bit)) {
			ret = lcore_unlock(fLane, bit);
			if (ret)
				return rtbm_errno_ret(ret);
			fUnlock |= bit;
		}
	}
	if (fOwns && fSvc->fStatus)
		fSvc->fStatus->unlock = fUnlock;
	if (a->structureOutput && a->structureOutputSize >= sizeof(o)) {
		bzero(&o, sizeof(o));
		o.unlock = fUnlock;
		/* device addresses of the lane's own buffers: only to an owner that writes descriptors */
		if (fOwns && fMode == RTBM_MODE_RING && (fUnlock & RTBM_UNLOCKED_DESC)) {
			o.tx_dma = fSvc->fHw.txDev;
			o.tx_len = fSvc->fHw.txLen;
			o.rx_dma = fSvc->fHw.rxDev;
			o.rx_len = fSvc->fHw.rxLen;
		}
		memcpy(a->structureOutput, &o, sizeof(o));
		a->structureOutputSize = sizeof(o);
	}
	if (fMode == RTBM_MODE_RING) {
		fSvc->statusRefresh(this);
		fSvc->publish(true);    /* UNLOCK looks at the receive ring and may promote the lane to HEARD */
	}
	return kIOReturnSuccess;
}

/* MEM_REG: the caller's memory wired and mapped for the controller through the mapper of the transmit (ring
 * 0) or the receive ring, as one range, for descriptors that point straight at it. */
IOReturn rtbm_client::doMemReg(const uint64_t *in, uint64_t *out)
{
	struct rtbm_hw *hw = &fSvc->fHw;
	uint64_t va = in[0], len = in[1], dev = 0;
	bool rx = in[2] != 0 && in[2] != RTBM_UNSET;
	IOMemoryDescriptor *md;
	IODMACommand *d;
	struct rtbm_reg *reg;
	enum kmed_res res;
	uint32_t id = 0;
	IOReturn r;

	if (!fOwns)
		return kIOReturnNotPermitted;
	if (fMode != RTBM_MODE_RING)
		return kIOReturnUnsupported;
	if (!(fUnlock & RTBM_UNLOCKED_DESC) || current_task() != fTask)
		return kIOReturnNotPermitted;
	if (fSvc->asleep())
		return kIOReturnOffline;
	if (fSvc->fTerminating)
		return kIOReturnNotAttached;
	if (!va || va + len < va)
		return kIOReturnBadArgument;
	res = rtbm_reg_check(fRegCount, fRegBytes, len, fSvc->fRegLimitMB);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	while (id < RTBM_MAX_REGS && fRegs[id])
		id++;
	if (id == RTBM_MAX_REGS)
		return kIOReturnNoSpace;
	md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)va, (mach_vm_size_t)len, kIODirectionInOut, fTask);
	if (!md)
		return kIOReturnNoMemory;
	r = md->prepare();
	if (r != kIOReturnSuccess) {
		md->release();
		return r;
	}
	d = rtbm_map_for_controller(rx ? hw->rxMapper : hw->txMapper, md, len, &dev);
	if (!d) {
		md->complete();
		md->release();
		RTBM_LOG("channel %u: mem reg of %llu bytes: not one range for the controller", fSvc->fChannel,
			 (unsigned long long)len);
		return kIOReturnNoSpace;
	}
	reg = (struct rtbm_reg *)IOMallocZero(sizeof(*reg));
	if (!reg) {
		d->clearMemoryDescriptor(true);
		d->release();
		md->complete();
		md->release();
		return kIOReturnNoMemory;
	}
	reg->md = md;
	reg->dma = d;
	reg->len = len;
	fRegs[id] = reg;
	fRegCount++;
	fRegBytes += len;
	out[0] = id;
	out[1] = dev;
	out[2] = len;
	return kIOReturnSuccess;
}

/* MEM_UNREG: the id is free at once; the memory stays pinned while a running ring may still reach it. */
IOReturn rtbm_client::doMemUnreg(uint64_t id)
{
	struct rtbm_reg *r;

	if (!fOwns)
		return kIOReturnNotPermitted;
	if (fMode != RTBM_MODE_RING)
		return kIOReturnUnsupported;
	if (id >= RTBM_MAX_REGS || !fRegs[id])
		return kIOReturnNotFound;
	r = fRegs[id];
	fRegs[id] = nullptr;
	fRegCount--;
	fRegBytes -= r->len;
	r->orphan.release = rtbm_reg_orphan_release;
	if (lcore_orphan_add(fLane, &r->orphan))
		return kIOReturnSuccess;        /* the lane holds it until the rings have turned past it */
	if (rtbm_hw_is_gone(&fSvc->fHw)) {
		/* the core's count was made without register access: it is released once the lane stopped */
		r->next = fRetired;
		fRetired = r;
		return kIOReturnSuccess;
	}
	rtbm_reg_free(r);
	return kIOReturnSuccess;
}

/* TEARDOWN: an administrator, on a lane nobody owns, over pending frames (reason FORCED). */
IOReturn rtbm_client::doTeardown(uint64_t *pending)
{
	struct lcore_lane *ln, *found = nullptr;
	struct rdmany_tb_lane_info li;
	uint64_t core[4];
	uint32_t tx = 0, hop_out = 0, hop_in = 0;
	bool owned = false, lost = false;
	IOReturn r;
	int ret;

	if (!fAdmin)
		return kIOReturnNotPrivileged;
	if (fSvc->asleep())
		return kIOReturnOffline;        /* no teardown from us between a sleep notice and its wake */
	/* kernel-mediated */
	r = fSvc->runOp(OP_K_ADMIN, &tx);
	if (r == kIOReturnSuccess) {
		fSvc->kmedTeardown();
		*pending = tx;
		fSvc->publish();
		RTBM_LOG("channel %u: kernel-mediated lane torn down by an administrator over %u pending frames",
			 fSvc->fChannel, tx);
		return kIOReturnSuccess;
	}
	if (r != kIOReturnNotFound)
		return r;
	/* ring mode */
	if (!fSvc->fPosReady)
		return kIOReturnNotFound;
	mutex_lock(&fSvc->fPos.lock);
	list_for_each_entry(ln, &fSvc->fPos.lanes, node) {
		if (ln->owner) {
			owned = true;
			continue;
		}
		found = ln;
		hop_out = ln->hop_out;
		hop_in = ln->hop_in;
	}
	mutex_unlock(&fSvc->fPos.lock);
	if (!found)
		return owned ? kIOReturnExclusiveAccess : kIOReturnNotFound;
	/* the count answered: what the back end saw last, with no register access of the shell's own (the core
	 * reads the index word itself when it tears the lane down) */
	bzero(&li, sizeof(li));
	if (fSvc->ringSnap(nullptr, &li, &lost, core, false) && li.hop_out == hop_out && li.hop_in == hop_in)
		tx = li.tx_pending;
	ret = lcore_teardown_parked(&fSvc->fPos, hop_out, hop_in);
	if (ret)
		return rtbm_errno_ret(ret);
	fSvc->fRingReason = RTBM_END_FORCED;
	*pending = tx;
	fSvc->statusRefresh(nullptr);
	fSvc->publish();
	return kIOReturnSuccess;
}

/* REVOKE_REGS (rung 3): what a lost link does to the owner's own register-page maps. */
IOReturn rtbm_client::doRevoke()
{
	if (!fOwns)
		return kIOReturnNotPermitted;
	if (fMode != RTBM_MODE_RING)
		return kIOReturnUnsupported;
	if (!(fUnlock & RTBM_UNLOCKED_DESC))
		return kIOReturnNotPermitted;
	if (fRevoked)
		return kIOReturnSuccess;
	fRevoked = true;
	if (fSvc->fStatus) {
		fSvc->fStatus->link_alive = 0;
		fSvc->fStatus->regs_revoked = 1;
	}
	__c11_atomic_thread_fence(__ATOMIC_SEQ_CST);
	IOLockLock(fSvc->fMapLock);
	fSvc->dropMapsL(this, true, fDead != 0);
	IOLockUnlock(fSvc->fMapLock);
	RTBM_LOG("channel %u: the owner's register-page maps were removed at its request", fSvc->fChannel);
	return kIOReturnSuccess;
}

/* KEEP: the owner keeps its lane at its release (1), or drops that policy (0): how an owner that claimed with
 * RTBM_CLAIM_KEEP lets the lane go, for a fresh end, before it closes (the close itself carries nothing). L15:
 * keeping is an administrator's, as the claim's flag is: a kept lane outlives its owner for whoever claims
 * next, a position-wide policy that is root's on Linux; dropping it is any owner's. */
IOReturn rtbm_client::doKeep(uint64_t keep)
{
	enum kmed_res res;
	IOReturn r;

	if (!fOwns)
		return kIOReturnNotPermitted;
	res = rtbm_keep_check(keep, fAdmin);
	if (res != KMED_OK)
		return rtbm_kmed_ret(res);
	if (fSvc->fTerminating || fSvc->asleep())
		return kIOReturnOffline;        /* the lane is lost: it goes whatever the policy */
	if (fMode == RTBM_MODE_KMED) {
		r = fSvc->runOp(OP_K_KEEP, (void *)(uintptr_t)keep);
	} else {
		if (!fLane)
			return kIOReturnOffline;
		if (keep && (fClaimFlags & RTBM_CLAIM_EAGER))
			return kIOReturnNotPermitted;
		mutex_lock(&fSvc->fPos.lock);
		fSvc->fPos.keep_paths = keep != 0;
		mutex_unlock(&fSvc->fPos.lock);
		r = kIOReturnSuccess;
	}
	if (r == kIOReturnSuccess) {
		fClaimFlags = keep ? (fClaimFlags | RTBM_CLAIM_KEEP) : (fClaimFlags & ~RTBM_CLAIM_KEEP);
		if (fMode == RTBM_MODE_RING && fSvc->fStatus)
			fSvc->fStatus->claim_flags = fClaimFlags;
	}
	return r;
}

/* CHECK (rung 4): the kernel's readings against the library's. */
IOReturn rtbm_client::doCheck(IOExternalMethodArguments *a)
{
	struct rtbm_check k;
	struct rdmany_tb_lane_info li;
	struct rtbm_info i;
	uint64_t core[4];
	uint32_t tw = 0, rw = 0;
	bool lost = false;

	if (!a->structureOutput || a->structureOutputSize < sizeof(k))
		return kIOReturnBadArgument;
	if (!fOwns)
		return kIOReturnNotPermitted;
	/* as INFO: a lane present when the link went or a sleep began is LOST from that moment, and CHECK answers
	 * Offline for a lost lane; nothing is read (no register load between a sleep notice and its wake) */
	if (fSvc->fTerminating || fSvc->asleep())
		return kIOReturnOffline;
	bzero(&k, sizeof(k));
	if (fMode == RTBM_MODE_RING) {
		lcore_heard(fLane);
		bzero(&li, sizeof(li));
		fSvc->ringSnap(fLane, &li, &lost, core, true);   /* the owner's CHECK: a load is allowed here */
		k.state = lost ? RTBM_ST_LOST : li.state;
		k.heard = li.state == RTBM_ST_HEARD;
		k.unlock = li.unlock;
		k.mode = RTBM_MODE_RING;
		k.tx_pending = li.tx_pending;
		k.rx_pending = li.ring_size ? (li.rx_head + li.ring_size - li.rx_tail) % li.ring_size : 0;
		k.tx_head = li.tx_head;
		k.tx_tail = li.tx_tail;
		k.rx_head = li.rx_head;
		k.rx_tail = li.rx_tail;
		if (!lost && rtbm_hw_raw_words(fLane, &tw, &rw)) {
			k.tx_word = tw;
			k.rx_word = rw;
			k.flags |= RTBM_CHECK_WORDS;
		}
	} else {
		bzero(&i, sizeof(i));
		fSvc->runOp(OP_K_INFO, &i);
		k.state = i.state;
		k.heard = i.heard;
		k.unlock = fUnlock;
		k.mode = RTBM_MODE_KMED;
		k.tx_pending = i.tx_pending;
		k.rx_pending = i.rx_pending;
	}
	if (k.state != RTBM_ST_RINGS && k.state != RTBM_ST_QUIET && k.state != RTBM_ST_HEARD && k.state != RTBM_ST_PARKED)
		return kIOReturnOffline;
	memcpy(a->structureOutput, &k, sizeof(k));
	a->structureOutputSize = sizeof(k);
	if (fMode == RTBM_MODE_RING) {
		fSvc->statusRefresh(this);
		fSvc->publish();
	}
	return kIOReturnSuccess;
}

IOReturn rtbm_client::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
				     OSObject *, void *)
{
	uint64_t in[8], out[4] = { 0, 0, 0, 0 };
	IOReturn r;

	if (!fSvc || !fLock)
		return kIOReturnNotAttached;
	/* optional scalar inputs read as RTBM_UNSET when absent */
	for (uint32_t i = 0; i < 8; i++)
		in[i] = i < a->scalarInputCount ? a->scalarInput[i] : RTBM_UNSET;
	IOLockLock(fLock);
	if (fReleased) {
		IOLockUnlock(fLock);
		return kIOReturnNotAttached;
	}
	switch (selector) {
	case RTBM_SEL_INFO:
		if (!a->structureOutput || a->structureOutputSize < RTBM_INFO_MIN_BYTES) {
			r = kIOReturnBadArgument;
		} else {
			struct rtbm_info inf;
			uint32_t n = a->structureOutputSize < sizeof(inf) ? a->structureOutputSize : (uint32_t)sizeof(inf);

			r = fSvc->info(this, &inf);
			memcpy(a->structureOutput, &inf, n);
			a->structureOutputSize = n;
		}
		break;
	case RTBM_SEL_SEND:
	case RTBM_SEL_ECHO:
		if (a->scalarInputCount < 2)
			r = kIOReturnBadArgument;
		else if (!fOwns)
			r = kIOReturnNotPermitted;
		else if (fMode != RTBM_MODE_KMED)
			r = kIOReturnUnsupported;
		else
			r = fSvc->runOp(selector == RTBM_SEL_SEND ? OP_SEND : OP_ECHO, in);
		break;
	case RTBM_SEL_MEM_REG:
		if (a->scalarInputCount < 2 || a->scalarOutputCount < 3) {
			r = kIOReturnBadArgument;
			break;
		}
		r = doMemReg(in, out);
		a->scalarOutput[0] = out[0];
		a->scalarOutput[1] = out[1];
		a->scalarOutput[2] = out[2];
		break;
	case RTBM_SEL_MEM_UNREG:
		r = a->scalarInputCount < 1 ? kIOReturnBadArgument : doMemUnreg(in[0]);
		break;
	case RTBM_SEL_CFG_READ:
		if (a->scalarInputCount < 3 || a->scalarOutputCount < 1)
			r = kIOReturnBadArgument;
		else if (!(fUnlock & RTBM_UNLOCKED_ROUTER))
			r = kIOReturnNotPrivileged;
		else if ((r = fSvc->routerCheck()) == kIOReturnSuccess)
			r = fSvc->cfgCall(in, out, false);
		if (a->scalarOutputCount >= 1)
			a->scalarOutput[0] = out[0];
		break;
	case RTBM_SEL_CFG_WRITE:
		if (a->scalarInputCount < 4)
			r = kIOReturnBadArgument;
		else if (!(fUnlock & RTBM_UNLOCKED_ROUTER))
			r = kIOReturnNotPrivileged;
		else if ((r = fSvc->routerCheck()) == kIOReturnSuccess)
			r = fSvc->cfgCall(in, nullptr, true);
		break;
	case RTBM_SEL_PORTS:
		if (!a->structureOutput) {
			r = kIOReturnBadArgument;
		} else if (!(fUnlock & RTBM_UNLOCKED_ROUTER)) {
			r = kIOReturnNotPrivileged;
		} else if ((r = fSvc->routerCheck()) == kIOReturnSuccess) {
			uint32_t cap = (uint32_t)(a->structureOutputSize / sizeof(struct rtbm_port));

			r = fSvc->portsCall((struct rtbm_port *)a->structureOutput, &cap);
			a->structureOutputSize = cap * (uint32_t)sizeof(struct rtbm_port);
			if (a->scalarOutputCount >= 1)
				a->scalarOutput[0] = cap;
		}
		break;
	case RTBM_SEL_PATH_OPEN:
		if (a->scalarInputCount < 6 || a->scalarOutputCount < 1)
			r = kIOReturnBadArgument;
		else if (!(fUnlock & RTBM_UNLOCKED_ROUTER))
			r = kIOReturnNotPrivileged;
		else if ((r = fSvc->routerCheck()) == kIOReturnSuccess)
			r = fSvc->pathOpenCall(fPaths, in, out);
		if (a->scalarOutputCount >= 1)
			a->scalarOutput[0] = out[0];
		break;
	case RTBM_SEL_PATH_CLOSE:
		if (a->scalarInputCount < 1)
			r = kIOReturnBadArgument;
		else if (!(fUnlock & RTBM_UNLOCKED_ROUTER))
			r = kIOReturnNotPrivileged;
		else if ((r = fSvc->routerCheck()) == kIOReturnSuccess)
			r = fSvc->pathCloseCall(fPaths, in[0]);
		break;
	case RTBM_SEL_CLAIM:
		r = doClaim(a);
		break;
	case RTBM_SEL_MAP: {
		uint64_t addr = 0, len = 0;

		if (a->scalarInputCount < 1 || a->scalarOutputCount < 2) {
			r = kIOReturnBadArgument;
			break;
		}
		r = doMap((uint32_t)in[0], &addr, &len);
		a->scalarOutput[0] = addr;
		a->scalarOutput[1] = len;
		break;
	}
	case RTBM_SEL_UNMAP:
		r = a->scalarInputCount < 1 ? kIOReturnBadArgument : doUnmap((uint32_t)in[0]);
		break;
	case RTBM_SEL_POST:
		r = doPost(a);
		break;
	case RTBM_SEL_UNLOCK:
		r = a->scalarInputCount < 1 ? kIOReturnBadArgument : doUnlock(in[0], a);
		break;
	case RTBM_SEL_BELL:
		if (a->scalarInputCount < 2)
			r = kIOReturnBadArgument;
		else if (!fOwns)
			r = kIOReturnNotPermitted;
		else if (fMode != RTBM_MODE_RING)
			r = kIOReturnUnsupported;
		else if (fUnlock & RTBM_UNLOCKED_REGS)
			r = kIOReturnNotPermitted;      /* the process stores the index words itself */
		else if (fRevoked || fSvc->asleep())
			r = kIOReturnOffline;
		else if (fSvc->fTerminating)
			r = kIOReturnNotAttached;
		else
			r = rtbm_errno_ret(lcore_kick(fLane, (uint32_t)in[0], (uint32_t)in[1]));
		break;
	case RTBM_SEL_TEARDOWN: {
		uint64_t pending = 0;

		r = doTeardown(&pending);
		if (a->scalarOutputCount >= 1)
			a->scalarOutput[0] = pending;
		break;
	}
	case RTBM_SEL_REVOKE_REGS:
		r = doRevoke();
		break;
	case RTBM_SEL_CHECK:
		r = doCheck(a);
		break;
	case RTBM_SEL_KEEP:
		r = a->scalarInputCount < 1 ? kIOReturnBadArgument : doKeep(in[0]);
		break;
	default:
		r = kIOReturnBadArgument;
		break;
	}
	IOLockUnlock(fLock);
	return r;
}
