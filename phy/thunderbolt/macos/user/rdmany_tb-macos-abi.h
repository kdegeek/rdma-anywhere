/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rdmany_tb-macos-abi.h - interface 4 between the Mac kernel extension
 * rdmany_tb (bundle rdmany_tb.kext) and the library. Shared by the extension
 * (kernel C and C++) and the library (user C); it needs only <stdint.h>.
 *
 * WORDS. A LANE is one transmit ring and one receive ring of the Mac's
 * Thunderbolt host interface with a wire hop each way. The extension has one
 * service object per cable and channel (class Lane0 for channel 0, Lane1 for
 * channel 1); each service holds at most one lane. KERNEL-MEDIATED mode: the
 * extension submits every frame through the Thunderbolt family's commands.
 * RING mode: the process writes descriptors (and index words) itself, after
 * the kernel has heard the peer.
 *
 * RULES the extension keeps (numbering of the design):
 *   R1  quiet until heard: until one clean frame has come in, at most one
 *       transmit frame is outstanding and only the kernel writes descriptors;
 *   R2  an owner that leaves with frames pending is PARKED: rings and paths
 *       kept, what arrives given back unread (the sink); an owner that
 *       leaves with nothing pending too, for RTBM_RELEASE_GRACE_MS;
 *   R3  nothing is deactivated over pending frames, except at a lost link, a
 *       sleep, or an administrator's TEARDOWN;
 *   R4  a parked lane is adopted by the next CLAIM of the same geometry.
 *
 * OPENING. IOServiceOpen on a service never claims it: any number of clients
 * may be open (INFO for any, TEARDOWN for an administrator). CLAIM makes the
 * caller the lane's OWNER; closing the client, or the process's death,
 * releases it (teardown, or park by R2). One claim per client.
 *
 * NO KERNEL ADDRESS leaves the extension: not in INFO, not in the status
 * page, not in a registry property, not in the log. Lanes are named by small
 * numbers, positions by the family's published port numbers, peers by the
 * family's published domain identifier. DEVICE addresses (the controller's
 * IOMMU addresses) of the lane's own buffers and of registrations go only to
 * an owner that has unlocked writable descriptors (RTBM_UNLOCK_DESC).
 *
 * RETURN CODES. Every call answers an IOReturn (IOKit/IOReturn.h). The
 * meanings follow the Linux link core's error numbers:
 *   kIOReturnSuccess          0
 *   kIOReturnBusy             EAGAIN: try again shortly (R1's one frame, a
 *                             full ring, a teardown under way)
 *   kIOReturnExclusiveAccess  EBUSY: the lane has another owner, or is parked
 *                             with another geometry or in the other mode
 *   kIOReturnNotResponding    ENOTCONN: nothing heard from the peer yet
 *   kIOReturnOffline          ESHUTDOWN: the rings do not run for this owner
 *                             (not started, parked, stopped, after a sleep)
 *   kIOReturnNotAttached      ENETDOWN: the link is gone (state LOST); only
 *                             INFO and close still answer
 *   kIOReturnNotPermitted     EPERM: not the owner, wrong state for this
 *                             call (the process writes the descriptors), or
 *                             a lane left unusable by a teardown that gave up
 *   kIOReturnNotPrivileged    EACCES: above the trust ceiling, not an
 *                             administrator, router access switched off
 *   kIOReturnBadArgument      EINVAL
 *   kIOReturnNotFound         ENOENT: nothing to act on
 *   kIOReturnNoSpace          ENOSPC: registration table or bound full
 *   kIOReturnNoMemory         ENOMEM
 *   kIOReturnUnsupported      EOPNOTSUPP: a call of
 *                             the other mode; also every IOConnectMapMemory64
 *                             (MAP is the only way to map)
 */
#ifndef RDMANY_TB_MACOS_ABI_H
#define RDMANY_TB_MACOS_ABI_H

#include <stdint.h>

#if defined(__cplusplus)
#define RTBM_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define RTBM_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define RTBM_ABI               4u            /* this interface's number, in INFO's `abi` and the status page */
#define RTBM_VERSION           "0.2.0"       /* the release (Info.plist's CFBundleShortVersionString) */
#define RTBM_BUNDLE_ID         "ai.maurienne.rdma-anywhere.tb"
#define RTBM_CLASS_LANE        "ai_maurienne_rdma_anywhere_tb_Lane"     /* base class of the two below */
#define RTBM_CLASS_LANE0       "ai_maurienne_rdma_anywhere_tb_Lane0"    /* channel 0 of a cable */
#define RTBM_CLASS_LANE1       "ai_maurienne_rdma_anywhere_tb_Lane1"    /* channel 1: the cable's second ring pair */
#define RTBM_CLASS_CLIENT      "ai_maurienne_rdma_anywhere_tb_Client"   /* the user client */

/* ---- registry properties of a service (prefix "rdmany_tb ") ---------------------------- */

#define RTBM_PROP_ABI          "rdmany_tb ABI"            /* number, RTBM_ABI */
#define RTBM_PROP_VERSION      "rdmany_tb Version"        /* string, RTBM_VERSION */
#define RTBM_PROP_CHANNEL      "rdmany_tb Channel"        /* number 0 or 1, from the personality */
#define RTBM_PROP_STATE        "rdmany_tb Lane State"     /* number, RTBM_ST_*; published at each change of the
                                                           * lane's state (QUIET to HEARD included) */
#define RTBM_PROP_TX_PENDING   "rdmany_tb Transmit Pending" /* number: transmit frames pending AT THE LAST UPDATE,
                                                           * not live: a claim, a release, a change of state, a
                                                           * janitor pass (50 ms to 1 s apart while a lane is
                                                           * parked, so a parked lane's count follows); an owned
                                                           * lane's count changes with every frame and is not
                                                           * published for each. INFO and the status page are
                                                           * live */
/* The position: the family's published numbers that INFO reads (no new source). The controller itself is
 * named by its local node's "Domain UUID" and the peer by the link's "Domain UUID", which the family
 * publishes and the library reads already; the extension does not copy them. */
#define RTBM_PROP_LANE_PORT    "rdmany_tb Lane Port"      /* number: the lane adapter's "Port Number" */
#define RTBM_PROP_NHI_PORT     "rdmany_tb Host Interface Port" /* number: the host interface adapter's "Port Number" */
#define RTBM_PROP_ROUTE        "rdmany_tb Route String"   /* number: the lane adapter's "Route String" */
#define RTBM_PROP_UNTESTED     "rdmany_tb Untested System" /* number: 1 when the running system is not one the
                                                           * extension was tried on (INFO's
                                                           * RTBM_INFO_UNTESTED_SYSTEM), 0 otherwise */
/* In the personality (the property list), read once at start: */
#define RTBM_PROP_TRUST_MAX    "rdmany_tb Trust Ceiling"  /* 0, 1 or 2; missing, unreadable or larger: 0 */
#define RTBM_PROP_ROUTER       "rdmany_tb Router Access"  /* boolean or number; missing: off */
#define RTBM_PROP_REG_LIMIT_MB "rdmany_tb Registration Limit MiB" /* per lane; missing or 0: RTBM_REG_TOTAL_MB */
#define RTBM_PROP_GROUP        "rdmany_tb Group"          /* number: a group id. Present: CLAIM only by an
                                                           * administrator or a member of that group (the caller's
                                                           * credential at the claim; NotPrivileged otherwise), as a
                                                           * device node's group decides on Linux (present but not a
                                                           * number that fits in 32 bits: administrators only); missing:
                                                           * by any
                                                           * process that opened the service. Opening and INFO stay
                                                           * open to all; the trust ceiling still bounds what an
                                                           * owner may unlock */
#define RTBM_PROP_REFUSE_UNTESTED "rdmany_tb Refuse Untested System" /* boolean; missing or false: a lane
                                                                       * service attaches on every system, and
                                                                       * on one the extension was not tried on it
                                                                       * logs a line asking for a report and says
                                                                       * so (RTBM_PROP_UNTESTED, INFO); true: it
                                                                       * does not attach there */

/* trust levels (the ceiling and the unlock levels) */
#define RTBM_TRUST_KMED        0u   /* kernel-mediated only: the process never writes a descriptor */
#define RTBM_TRUST_DESC        1u   /* ring mode: the process writes descriptors; the kernel the index words */
#define RTBM_TRUST_REGS        2u   /* ring mode: the process also stores the index words */

/* ---- sizes ----------------------------------------------------------------------------- */

#define RTBM_FRAME             4096u
#define RTBM_TX_BYTES          (4u << 20)    /* transmit buffer: RTBM_TX_SLOTS slots of one frame */
#define RTBM_RX_BYTES          (2u << 20)    /* receive buffer: RTBM_RX_SLOTS slots */
#define RTBM_TX_SLOTS          1024u
#define RTBM_RX_SLOTS          512u
#define RTBM_CHUNK_BYTES       (1u << 20)    /* ring mode: the buffers' unit in the link core's geometry */
#define RTBM_STATUS_BYTES      16384u
#define RTBM_RX_LOG            2048u         /* entries of the receive log, a power of two */
#define RTBM_RX_LOG_OFFSET     1024u         /* byte offset of the log in the status page */
#define RTBM_REG_PAGE          16384u        /* a ring's register page */
#define RTBM_INDEX_OFFSET      0x08u         /* the ring's index word in its register page */
#define RTBM_POST_MAX          32u
#define RTBM_RING_DEFAULT      256u
#define RTBM_RING_MIN          16u
#define RTBM_RING_MAX_KMED     4095u
#define RTBM_RING_MAX_RING     512u          /* ring mode: descriptor i is receive slot i */
#define RTBM_HOP_FIRST         8u            /* lowest wire hop the family gives a path */
#define RTBM_MAX_REGS          32u           /* registrations per lane */
#define RTBM_REG_MAX_BYTES     (256ull << 20) /* one registration */
#define RTBM_REG_TOTAL_MB      1024u         /* all registrations of a lane, by default */
#define RTBM_MAX_PATHS         8u            /* arbitrary router paths per client */
#define RTBM_JANITOR_FAST_MS   50u
#define RTBM_JANITOR_SLOW_MS   1000u
/* How long a parked lane may hold transmit frames that do not move (from the janitor's first look after the
 * park, or after the last frame that left) before the extension tears it down over them, in both modes: a claim of
 * a parked lane waits for those frames (CLAIM), and a claim made at the park then meets a fresh lane within the
 * library's 5 s repeat of a Busy claim (this, the janitor's slow pace, the teardown) */
#define RTBM_PARK_TEARDOWN_MS  2000u
/* Both modes (ring mode through the link core's keep_one_grace_ms, which the extension sets to this): how long a lane
 * whose owner leaves with nothing pending (and no keep) stays parked as a sink,
 * giving back unread whatever the peer still sends, before the extension tears it down: the peer's frames in flight,
 * and those it sends before it learns of the owner's end, are taken instead of waiting at the peer for a receive
 * command. The same bound as the Linux module's keep_one_grace_ms (1000 by default), so that both ends wait alike.
 * A claim during the grace, of any geometry, is never refused: the lane is torn down first and the claim makes a
 * fresh lane (its receive log, or its ring's indexes, counting from the ring's start, as any fresh lane's) */
#define RTBM_RELEASE_GRACE_MS  1000u
#define RTBM_UNSET32          0xFFFFFFFFu   /* a structure field left at its default */
#define RTBM_UNSET             0xFFFFFFFFull /* a scalar input left at its default (absent reads so too) */

/* One receive log entry per receive completion logged for the owner (kernel-mediated mode), in completion
 * order: entry k is at log[k % RTBM_RX_LOG], written before rx_frames becomes k + 1. */
#define RTBM_LOG_SLOT(e)       ((e) & 0x3FFu)
#define RTBM_LOG_LEN(e)        (((e) >> 10) & 0x1FFFu)
#define RTBM_LOG_EOF(e)        (((e) >> 23) & 0xFu)
#define RTBM_LOG_SOF(e)        (((e) >> 27) & 0xFu)
#define RTBM_LOG_ERROR         (1u << 31)
#define RTBM_LOG_ENTRY(slot, len, eof, sof, err) \
	(((uint32_t)(slot) & 0x3FFu) | (((uint32_t)(len) & 0x1FFFu) << 10) | (((uint32_t)(eof) & 0xFu) << 23) | \
	 (((uint32_t)(sof) & 0xFu) << 27) | ((err) ? RTBM_LOG_ERROR : 0u))

/* ---- lane states: the Linux interface's numbers where the state exists there ------------- */

#define RTBM_ST_NONE           0u   /* no lane */
#define RTBM_ST_SETUP          1u   /* claimed: rings, paths, buffers being made */
#define RTBM_ST_RINGS          2u   /* ring mode: rings started, receive descriptors being posted */
#define RTBM_ST_QUIET          3u   /* rings and paths on, nothing heard */
#define RTBM_ST_HEARD          4u   /* a clean frame came in */
#define RTBM_ST_PARKED         5u   /* no owner; rings and paths kept; the kernel sinks (frames pending at the
				     * owner's release, or a lane kept by RTBM_CLAIM_KEEP: then pending 0; or
				     * RTBM_RELEASE_GRACE_MS after a release with nothing pending: pending 0,
				     * then STOPPED) */
#define RTBM_ST_STOPPED        6u   /* torn down; a new CLAIM makes a fresh lane */
#define RTBM_ST_DESTROYED      7u   /* (Linux: the host interface went away; not used by the Mac extension) */
#define RTBM_ST_LOST           8u   /* the link went (reason PEER), or the Mac went to sleep (reason HOST):
				     * link_alive was cleared, the owner's register-page maps were removed, and
				     * the kernel makes no register access to the lane. After a link loss the
				     * service is ending: everything is released at its stop. After a sleep, a
				     * kernel-mediated lane is torn down at the wake; a ring-mode lane keeps its
				     * rings started, its paths active and its buffers mapped for the controller
				     * until its owner releases it (a parked one goes at the first janitor pass
				     * after the wake); the service may be claimed again once the lane is gone */
#define RTBM_ST_LEAKED         9u   /* a teardown gave up waiting for the family: nothing was freed, the
				     * service refuses everything until the next restart */

/* why the last lane ended (status page `reason`): the Linux interface's numbers */
#define RTBM_END_RELEASE       1u   /* the owner closed or died */
#define RTBM_END_PEER          2u   /* the link went (cable pulled, the other host restarted) */
#define RTBM_END_HOST          3u   /* the Mac is going to sleep */
#define RTBM_END_FORCED        4u   /* an administrator's TEARDOWN over pending frames */

/* modes */
#define RTBM_MODE_KMED         1u
#define RTBM_MODE_RING         2u

/* ---- unlock: statements by the caller, as keys -------------------------------------------- */

/* DESC: "I write descriptor addresses myself and check each one against the device addresses this
 *        extension gave me." Ring mode, trust ceiling 1 or more, only once HEARD.
 * REGS: "I store into a ring's register page only as aligned 32-bit stores to the index word
 *        (RTBM_INDEX_OFFSET) of my own ring, through an uncached mapping." Ring mode, ceiling 2, after DESC.
 * ROUTER: "I use the local router's configuration spaces and arbitrary paths." Only for an administrator,
 *        and only when the personality's RTBM_PROP_ROUTER is on; any mode, no claim needed. */
#define RTBM_UNLOCK_DESC       0x5254424D44455343ull   /* "RTBMDESC" */
#define RTBM_UNLOCK_REGS       0x5254424D52454753ull   /* "RTBMREGS" */
#define RTBM_UNLOCK_ROUTER     0x5254424D524F5554ull   /* "RTBMROUT" */
#define RTBM_UNLOCKED_DESC     1u
#define RTBM_UNLOCKED_REGS     2u
#define RTBM_UNLOCKED_ROUTER   4u

/* ---- memory types (MAP) ------------------------------------------------------------------- */
/* One mapping per type per owner; the extension makes it in the
 * owner's task (a unique mapping, the cache mode asked explicitly: register pages uncached, the rest
 * default), keeps it, and removes it: UNMAP; at a lost link, at the sleep notice and at REVOKE_REGS the
 * register-page maps (link_alive cleared first); at the close of a living owner the register-page maps
 * first, then every other map; at an owner's death they are released. A removed mapping leaves a hole in
 * the process: an access there is a bad-address fault of the process. Nothing is ever swapped under a
 * mapping. IOConnectMapMemory64 answers kIOReturnUnsupported for every type. */
enum {
	RTBM_MEM_TX = 0,          /* transmit buffer, writable. After CLAIM */
	RTBM_MEM_RX = 1,          /* receive buffer, writable. After CLAIM */
	RTBM_MEM_STATUS = 2,      /* struct rtbm_status, then the receive log; read-only */
	RTBM_MEM_TX_DESC = 3,     /* transmit descriptor ring, read-only. Rings running */
	RTBM_MEM_TX_REGS = 4,     /* transmit ring's register page, read-only. Ring mode, rings running */
	RTBM_MEM_RX_DESC = 5,
	RTBM_MEM_RX_REGS = 6,
	RTBM_MEM_TX_DESC_RW = 7,  /* writable descriptors: after UNLOCK DESC */
	RTBM_MEM_TX_REGS_RW = 8,  /* writable register page: after UNLOCK REGS */
	RTBM_MEM_RX_DESC_RW = 9,
	RTBM_MEM_RX_REGS_RW = 10,
	RTBM_MEM_TYPES
};

/* ---- selectors ---------------------------------------------------------------------------- */
/* The numbers 1 to 4 and 7 to 10 are not used: like any number not listed here, they answer
 * kIOReturnBadArgument. A lane is made by CLAIM, released by the owner's close (an administrator has
 * RTBM_SEL_TEARDOWN); the buffers' device addresses are in UNLOCK DESC's answer; BELL is the Linux core's
 * KICK. */
enum {
	/* 0 INFO. Any open client, any state (also after the link went).
	 *   out: structure struct rtbm_info; the caller gives at least RTBM_INFO_MIN_BYTES, the extension
	 *        writes min(given, sizeof(struct rtbm_info)) and says how much.
	 *   BadArgument: output too small. */
	RTBM_SEL_INFO = 0,
	/* 5 SEND. Kernel-mediated mode, the owner.
	 *   in:  offset (a multiple of RTBM_FRAME), length: one frame per transmit slot from that slot on, the
	 *        last one shorter; end-of-frame code 3 on the last frame, 2 on the others.
	 *   Busy: QUIET and a frame is outstanding (R1), or a slot's earlier frame has not completed: try again.
	 *   NotResponding: QUIET and more than one frame asked (R1): wait to hear the peer.
	 *   Offline: rings not running for this owner. NotAttached: link gone. NotPermitted: not the owner.
	 *   Unsupported: ring mode. BadArgument. */
	RTBM_SEL_SEND = 5,
	/* 6 ECHO (test). Kernel-mediated mode, the owner. in: enable, frames_per_message. Every frame logged
	 * for the owner is sent back from its receive slot, under SEND's rules. */
	RTBM_SEL_ECHO = 6,
	/* 11 MEM_REG. Ring mode, the owner, after UNLOCK DESC.
	 *   in:  address, length (1 .. RTBM_REG_MAX_BYTES), ring (0 transmit, 1 receive: whose mapper).
	 *   out: id, the device address of `address` itself (its offset in the page included), length. The
	 *   memory must come out as one range.
	 *   NoSpace: RTBM_MAX_REGS reached, or the lane's total bound (RTBM_PROP_REG_LIMIT_MB) would be passed.
	 *   NotPermitted: not the owner, or DESC not unlocked. BadArgument. */
	RTBM_SEL_MEM_REG = 11,
	/* 12 MEM_UNREG. The owner. in: id. Memory a running ring may still reach is kept pinned by the
	 * extension until the rings have turned past it (the caller's id is free at once). NotFound. */
	RTBM_SEL_MEM_UNREG = 12,
	/* 13..17: the local router (route 0); every one needs UNLOCK ROUTER.
	 *   13 CFG_READ  in: adapter, space (0 hops, 1 adapter, 2 router, 3 counters), dword offset; out: value
	 *   14 CFG_WRITE in: adapter, space, dword offset, value
	 *   15 PORTS     out: count; structure output: an array of struct rtbm_port
	 *   16 PATH_OPEN in: source adapter, source hop, destination adapter, destination hop, credits (0: the
	 *                link's), flags (RTBM_PATH_*); out: path slot (RTBM_MAX_PATHS per client)
	 *   17 PATH_CLOSE in: path slot (closed too at the client's close)
	 *   NotPrivileged: ROUTER not unlocked. */
	RTBM_SEL_CFG_READ = 13,
	RTBM_SEL_CFG_WRITE = 14,
	RTBM_SEL_PORTS = 15,
	RTBM_SEL_PATH_OPEN = 16,
	RTBM_SEL_PATH_CLOSE = 17,
	/* 18 CLAIM. Any open client that owns nothing.
	 *   in:  structure struct rtbm_claim; out: structure struct rtbm_claim_out.
	 *   A parked lane of the same geometry is adopted (answer RTBM_CLAIM_ADOPTED, state QUIET, the pending
	 *   count the previous owner left); otherwise a fresh lane (RTBM_CLAIM_FRESH): kernel-mediated mode
	 *   ends QUIET (paths active, rings started, receive commands posted: all but the last before the paths
	 *   were enabled, the last after them), or HEARD when a clean frame of the peer came in while the claim
	 *   posted them (such frames are in the receive log, which counts from 0 at a fresh lane); ring mode ends
	 *   QUIET with the receive descriptors posted by the kernel before the paths were enabled (the answer's
	 *   rx_tail .. rx_head is then the whole ring less one; with RTBM_CLAIM_EAGER the kernel writes them as the
	 *   process would and the answer gives the same indexes), or HEARD when a clean frame of the peer came in
	 *   between the paths and the last descriptor's post (the link core heard it in that post; the frame is
	 *   the owner's, from rx_tail: the same rule as kernel-mediated mode's). A fresh ring-mode claim without
	 *   RTBM_CLAIM_EAGER answers rx_tail at the ring's first descriptor whatever came in, so that frames that
	 *   landed during its posting after a paths-first fallback (RTBM_INFO_PATHS_FIRST) are the owner's too.
	 *   The call never waits. A parked lane is adopted only once no transmit frame of its previous
	 *   owner is pending (Busy until then; the library repeats a Busy claim every 2 ms for 5 s), and the adopter
	 *   finds nothing of that owner in what it may map: both buffers zeroed (kernel-mediated: the transmit
	 *   buffer, and each receive slot at the park or as its frame is given back unread; ring mode: by the link
	 *   core at the adoption, with every transmit descriptor and the receive ring's free descriptors aimed again
	 *   at the lane's own slots), and in the status page the counters and the receive log's position kept but
	 *   the log's entries and the last frame's slot, length and time cleared. A frame of the peer that lands
	 *   after the adoption is the new owner's, as on a fresh lane. A parked lane whose pending frames have not
	 *   moved for RTBM_PARK_TEARDOWN_MS (2 s) is torn down over them by the extension, so that the next claim
	 *   makes a fresh lane.
	 *   ExclusiveAccess: another owner, or a parked lane of another geometry or mode.
	 *   Busy: a teardown is under way, or the parked lane's previous owner has transmit frames pending: try
	 *   again (the posting of the receive commands always ends, even under the peer's frames: the commands
	 *   never posted go first, those the peer's frames filled meanwhile after it).
	 *   NotPrivileged: the personality sets RTBM_PROP_GROUP and the caller is neither an administrator
	 *   nor a member of that group (a property that is not a 32-bit number: administrators only); NotPermitted
	 *   then also for a claim made from another task than the one that opened the connection; ring mode above
	 *   the trust ceiling; or, in
	 *   kernel-mediated mode below the ceiling 2, queue flags or command modes other than an ordinary lane's
	 *   (transmit flags 4, receive flags 0, transmit modes 2 and 2, receive modes unset); or
	 *   RTBM_CLAIM_KEEP from a client that is not an administrator.
	 *   NotAttached: link gone. NotPermitted: this client owns a lane already, or LEAKED.
	 *   BadArgument. NoMemory, or the family's code, when making the lane fails. IOError (ring mode,
	 *   not to be repeated): a fresh lane could not be made in the link core's order (its paths refused for want
	 *   of a receive descriptor), or its receive ring did not start at index 0 (the log names the index the
	 *   family left and the one the kernel's posting begins at); the lane is let go. */
	RTBM_SEL_CLAIM = 18,
	/* 19 MAP. The owner. in: type (RTBM_MEM_*); out: address in the caller's task, length.
	 *   NotPermitted: not the owner, or the type's unlock is missing, or a kernel-mediated descriptor ring
	 *   of a lane that changed hands (it holds earlier owners' descriptors). Offline: rings not running.
	 *   ExclusiveAccess: this type is mapped already (UNMAP first). Unsupported: the type does not exist in
	 *   this mode. BadArgument. */
	RTBM_SEL_MAP = 19,
	/* 20 UNMAP. The owner. in: type. NotFound: not mapped. */
	RTBM_SEL_UNMAP = 20,
	/* 21 POST. Ring mode, the owner, before UNLOCK DESC: the kernel writes descriptors for the owner.
	 *   in:  structure struct rtbm_post; out (optional scalar): the lane's state after the post.
	 *   All entries are written, or none. Receive entries may be posted from RINGS on; transmit entries
	 *   only from QUIET on, one outstanding at most until HEARD (R1).
	 *   Busy: R1's one frame, or the ring is full. NotResponding: transmit before the paths are on.
	 *   Offline: rings not running, parked, lost. NotPermitted: DESC unlocked (the process writes the
	 *   descriptors), or not the owner. Unsupported: kernel-mediated mode. BadArgument: count, ring, slot. */
	RTBM_SEL_POST = 21,
	/* 22 UNLOCK. in: one key (RTBM_UNLOCK_*); out: structure struct rtbm_unlock_out.
	 *   DESC and REGS: the owner, ring mode, HEARD; the answer to DESC carries the buffers' device addresses.
	 *   NotResponding: nothing heard yet (the call itself looks at the receive ring: calling it again is
	 *   how a ring-mode owner learns it was heard). NotPrivileged: above the trust ceiling; or ROUTER switched
	 *   off, or asked by a caller that is not an administrator. BadArgument: unknown key, or REGS before DESC. Offline: rings not running. Repeating a level held
	 *   answers Success. */
	RTBM_SEL_UNLOCK = 22,
	/* 23 BELL. Ring mode, the owner, DESC unlocked and REGS not: the kernel stores the index the process
	 * gives into its ring's index word. in: ring (0 transmit, 1 receive), index (< ring size).
	 *   NotPermitted: DESC not unlocked, or REGS unlocked (the process stores the index words itself).
	 *   Offline. BadArgument. */
	RTBM_SEL_BELL = 23,
	/* 24 TEARDOWN. An administrator (root), on a lane nobody owns: rings stopped and paths deactivated
	 * even over pending frames (reason FORCED). out: the transmit frames pending when it was done.
	 *   NotPrivileged: not root. ExclusiveAccess: the lane has an owner. NotFound: no lane. Busy: a
	 *   teardown is under way. */
	RTBM_SEL_TEARDOWN = 24,
	/* 25 REVOKE_REGS. Ring mode, the owner, after UNLOCK DESC: the extension removes
	 * the owner's own register-page mappings now, as a lost link would (link_alive is cleared first, then
	 * each register-page map is removed). From then on link_alive reads 0 for this owner's lane, POST,
	 * BELL and UNLOCK answer Offline, and the owner must stop storing: a store into a removed register page
	 * is a bad-address fault of the process (the process ends, the Mac does not). The lane itself is
	 * untouched; it ends at the owner's close by the usual rules. No input, no output.
	 *   NotPermitted: not the owner, or DESC not unlocked. Unsupported: kernel-mediated mode.
	 *   Repeating it answers Success. */
	RTBM_SEL_REVOKE_REGS = 25,
	/* 26 CHECK. The owner. out: structure struct rtbm_check: the kernel's own 32-bit
	 * loads of both index words (ring mode), its counts, the state (promoted to HEARD if a clean frame is in).
	 *   NotPermitted: not the owner. Offline: no running lane. */
	RTBM_SEL_CHECK = 26,
	/* 27 KEEP. The owner. in: 1 to keep the lane at its release (as RTBM_CLAIM_KEEP), 0 to drop that policy:
	 * the lane is then torn down at the release when nothing is pending, as without the flag (after
	 * RTBM_RELEASE_GRACE_MS as a sink). This is how an
	 * owner that claimed with RTBM_CLAIM_KEEP lets its lane go for a fresh end: the close carries no
	 * argument, and a process that dies says nothing, so the policy is changed before the close.
	 *   NotPermitted: not the owner, or the lane was claimed with RTBM_CLAIM_EAGER (keep asked).
	 *   NotPrivileged: 1 from a client that is not an administrator (0 is any owner's).
	 *   BadArgument: anything but 0 or 1. Offline: the link going, or between a sleep notice and its wake;
	 *   kernel-mediated, also no lane set up or running. In ring mode a lane already lost at a wake answers
	 *   Success (the policy is never used for a lost lane). */
	RTBM_SEL_KEEP = 27,
	RTBM_SEL_COUNT
};

#define RTBM_PATH_NO_FLOWCTL   1u   /* PATH_OPEN: flow control off (default on) */
#define RTBM_PATH_ACTIVATE     2u   /* PATH_OPEN: activate after allocation */

/* ---- structures --------------------------------------------------------------------------- */

#define RTBM_INFO_MIN_BYTES    72u  /* the least INFO writes: the prefix that holds `abi`, at the same place in
				     * every interface, so that any client learns the interface it talks to */

#define RTBM_INFO_KVIEW        1u   /* ring mode: the kernel holds its own view of the rings */
#define RTBM_INFO_LINK_ALIVE   2u   /* the link is up (the status page's link_alive, for a client with none) */
#define RTBM_INFO_OWNER_SELF   4u   /* the caller owns the lane */
#define RTBM_INFO_OWNER_OTHER  8u   /* another client owns it */
#define RTBM_INFO_STOPPING     16u  /* a teardown is decided or under way */
#define RTBM_INFO_REGS_REVOKED 32u  /* the owner's register-page maps were removed (lost link, sleep, REVOKE_REGS) */
#define RTBM_INFO_PATHS_FIRST  64u  /* the claim's fallback to the paths-first order: the lane's paths were activated
				     * before its receive ring had its descriptors. Ring mode: a queue
				     * refused to start before its paths, or started with control words that did not
				     * say valid or lacked the flow control asked (the words are then read again with
				     * the paths up). Kernel-mediated mode: the family refused a queue's
				     * start, or a receive command's submit, before the paths with a "not ready" code,
				     * or gave a receive command back before them (no completion is legitimate then:
				     * the command is posted again after them). The window it reopens:
				     * from the paths until the receive ring has its descriptors, a frame of a peer
				     * already sending that finds none waits at the peer under end-to-end flow
				     * control (this end's receive ring and the peer's transmit ring: e2e 3 at both
				     * ends, the library's default) and is dropped without it;
				     * frames that land meanwhile are kept: kernel-mediated, logged and their commands
				     * posted again (after a refused submit the log no longer says log_from_start);
				     * ring mode, the owner's from the claim's rx_tail. Never seen on the bench
				     * (2026-11-29 to 2026-11-30) */
#define RTBM_INFO_RX_SHORT     128u /* kernel-mediated: when its claim ended, fewer receive commands were in
				     * rotation than the lane has (commands the family gave back aborted after the
				     * claim's posting, or refused to take again); the lane runs with fewer, the
				     * status page's rx_repost_errors and rx_aborted say why */
#define RTBM_INFO_UNTESTED_SYSTEM 256u /* both modes, any state: the running system is not one the
				     * extension was tried on (it attached all the same: the default; the registry's
				     * RTBM_PROP_UNTESTED says the same) */

struct rtbm_info {
	/* the prefix (RTBM_INFO_MIN_BYTES) */
	uint64_t route_string;      /* the lane adapter's "Route String" */
	uint32_t lane_port_number;  /* the lane adapter's "Port Number" */
	uint32_t nhi_port_number;   /* the host interface adapter's "Port Number" */
	uint32_t nhi_max_credits;
	uint32_t lane_link_speed;
	uint32_t lane_link_width;
	uint32_t max_hop_id;        /* the link's "Max Hop ID" */
	uint32_t router_tb_version;
	uint32_t state;             /* RTBM_ST_* */
	uint32_t abi;               /* RTBM_ABI */
	uint32_t rx_slots;          /* receive slots in use: kernel-mediated, the commands in rotation */
	uint32_t tx_cmds;           /* transmit slots (RTBM_TX_SLOTS) */
	uint32_t ring_size;
	uint32_t tx_ring_hop;       /* the rings' numbers at the host interface */
	uint32_t rx_ring_hop;
	uint32_t tx_wire_hop;       /* the lane's wire hops */
	uint32_t peer_wire_hop;
	/* the lane */
	uint32_t mode;              /* RTBM_MODE_*, 0 with no lane */
	uint32_t channel;           /* 0 or 1 */
	uint32_t flags;             /* RTBM_INFO_* */
	uint32_t trust_ceiling;     /* from the personality */
	uint32_t router_access;     /* 1: the personality allows UNLOCK ROUTER */
	uint32_t unlock;            /* RTBM_UNLOCKED_*: the caller's, when it is the owner */
	uint32_t heard;
	uint32_t tx_pending;        /* transmit frames the controller (or the family) still holds. Approximate
				     * for a ring-mode owner holding RTBM_UNLOCKED_DESC: what the kernel saw
				     * at its last load or store of the index word (with BELL it rises at each
				     * store and falls only at a load: CHECK, orphan accounting, the release),
				     * so it may stay above the true count; for an owner holding
				     * RTBM_UNLOCKED_REGS (the process stores the index words) it may also read
				     * below it, down to 0 with frames pending. CHECK's count is live */
	uint32_t rx_pending;        /* receive descriptors or commands posted, not filled */
	uint32_t reason;            /* RTBM_END_* of the last lane */
	uint32_t adoptions;         /* adoptions since the service started */
	uint32_t claim_flags;       /* RTBM_CLAIM_* of the lane's claim */
	uint32_t e2e;
	uint32_t tx_qflags;
	uint32_t rx_qflags;
	uint32_t tx_ctrl;           /* ring mode: the rings' control words (+0x10) as the kernel read them */
	uint32_t rx_ctrl;           /*   once the rings were started (bit 31 valid, bit 28 flow control) */
	uint32_t rx_masks;          /*   and the receive ring's frame masks (+0x14) */
	uint32_t reg_bytes_mb;      /* registrations held, MiB rounded up */
	uint32_t reg_limit_mb;      /* their bound */
	uint32_t reserved[2];
};
RTBM_ASSERT(sizeof(struct rtbm_info) == 160, "rtbm_info size");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_info, abi) == 40, "rtbm_info: abi at offset 40");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_info, mode) == RTBM_INFO_MIN_BYTES, "rtbm_info: the prefix");

#define RTBM_CLAIM_FIRST_FREE  1u   /* hop_out is where a search for a free wire hop starts, not a hop to take */
#define RTBM_CLAIM_EAGER       2u   /* the eager claim: teardown at close whatever is pending (no park), and
				     * grants at once (no R1: sends, and in ring mode the writable maps, as soon
				     * as the rings run; ring mode needs the ceiling at 2). For the B side of an
				     * A/B run against the quiet stage: the library asks it only in a testing
				     * build (RDMANY_TB_EAGER_CLAIM=1), rtbm_tool with --eager */
#define RTBM_CLAIM_KEEP        4u   /* keep the lane between processes: at this owner's release the lane and
				     * its paths are kept (PARKED, the kernel sinks what arrives) even when
				     * nothing is pending, and the next claim of the same geometry adopts it.
				     * Off by default; refused with RTBM_CLAIM_EAGER; an administrator's
				     * (NotPrivileged otherwise, as on Linux, where the policy is root's). The
				     * owner may drop or take
				     * the policy later (RTBM_SEL_KEEP). A kept lane still goes at a lost link,
				     * at a sleep (after the wake), by an administrator's TEARDOWN, and, once
				     * it has drained, by a claim with RTBM_CLAIM_REMAKE (in kernel-mediated
				     * mode also a claim of another geometry; in ring mode also a claim with
				     * RTBM_CLAIM_EAGER on its wire hops, which never adopts). Another geometry
				     * in ring mode answers ExclusiveAccess and leaves the kept lane as it is */
#define RTBM_CLAIM_REMAKE      8u   /* do not adopt: a parked lane nobody owns that has drained (a kept one,
				     * typically) is taken down and a fresh lane made: a "fresh end" toward the
				     * peer. Any process that could claim may ask it. Refused (ExclusiveAccess)
				     * while the parked lane has transmit frames pending: then only an
				     * administrator's TEARDOWN takes it down. Kernel-mediated mode: the
				     * service's one lane, whatever the wire hops asked. Ring mode: the parked
				     * lane on the wire hops asked is taken down by the link core; a parked lane
				     * on other wire hops is taken down by the extension first. The fresh lane
				     * is made from nothing as at any fresh claim (QUIET, counters at 0) */

struct rtbm_claim {
	uint32_t mode;              /* RTBM_MODE_KMED or RTBM_MODE_RING */
	uint32_t ring_size;         /* 0: RTBM_RING_DEFAULT. 16 .. RTBM_RING_MAX_KMED, ring mode .. RTBM_RING_MAX_RING */
	uint32_t e2e;               /* end-to-end flow control: bit 0 transmit ring, bit 1 receive ring */
	uint32_t hop_out;           /* transmit wire hop: exact; 0: the first free from RTBM_HOP_FIRST */
	uint32_t hop_in;            /* the peer's transmit wire hop; 0: the same as this end's */
	uint32_t tx_qflags;         /* the family's queue flags; RTBM_UNSET32: 4 (kernel-mediated), 8 (ring) */
	uint32_t rx_qflags;         /*   RTBM_UNSET32: 0 (kernel-mediated), 8 (ring) */
	uint32_t flags;             /* RTBM_CLAIM_* */
	uint32_t tx_irq_mode;       /* kernel-mediated: the commands' interrupt and index modes, bit masks (1 when
				     * the ring fills, 2 at the last descriptor of a command, 4 at every
				     * descriptor, 8 every N); */
	uint32_t tx_idx_mode;       /*   RTBM_UNSET32: 2, 2, and the family's defaults for receive */
	uint32_t rx_irq_mode;
	uint32_t rx_idx_mode;
	uint32_t reserved[4];       /* 0 */
};
RTBM_ASSERT(sizeof(struct rtbm_claim) == 64, "rtbm_claim size");
/* The GEOMETRY an adoption must match: mode, ring size, e2e, both queue flags, both wire hops (a hop asked
 * as "first free from N" matches a parked hop of N or above; hop_in 0 matches a parked lane whose two hops
 * are equal). The commands' modes and the flags are not part of it. */

#define RTBM_CLAIM_FRESH       1u
#define RTBM_CLAIM_ADOPTED     2u

struct rtbm_claim_out {
	uint32_t result;            /* RTBM_CLAIM_FRESH or RTBM_CLAIM_ADOPTED */
	uint32_t state;             /* RTBM_ST_QUIET, or HEARD under RTBM_CLAIM_EAGER, or HEARD (fresh, either mode)
				     * when a clean frame came in during the claim */
	uint32_t hop_out;           /* the wire hops taken */
	uint32_t hop_in;
	uint32_t tx_ring;           /* ring numbers at the host interface */
	uint32_t rx_ring;
	uint32_t ring_size;
	uint32_t tx_pending;        /* adopted: transmit frames the previous owner left with the controller */
	uint32_t trust_ceiling;
	uint32_t rx_slots;
	uint32_t tx_slots;
	uint32_t tx_head;           /* ring mode: the kernel's indexes, where an owner that unlocks continues */
	uint32_t tx_tail;
	uint32_t rx_head;
	uint32_t rx_tail;
	uint32_t reserved;
};
RTBM_ASSERT(sizeof(struct rtbm_claim_out) == 64, "rtbm_claim_out size");

#define RTBM_RING_TX           0u
#define RTBM_RING_RX           1u

struct rtbm_post_entry {
	uint32_t slot;              /* frame slot of the transmit or the receive buffer */
	uint32_t word;              /* transmit: length (12 bits, 0 = 4096), end-of-frame code << 12,
				     * start-of-frame code << 16; receive: 0 */
};
struct rtbm_post {
	uint32_t ring;              /* RTBM_RING_TX or RTBM_RING_RX */
	uint32_t count;             /* 1 .. RTBM_POST_MAX */
	struct rtbm_post_entry e[RTBM_POST_MAX];
};
RTBM_ASSERT(sizeof(struct rtbm_post) == 8 + 8 * RTBM_POST_MAX, "rtbm_post size");

struct rtbm_unlock_out {
	uint32_t unlock;            /* RTBM_UNLOCKED_* now held */
	uint32_t reserved;
	uint64_t tx_dma;            /* DESC and above: device address and length of the transmit buffer */
	uint64_t tx_len;
	uint64_t rx_dma;            /*   and of the receive buffer; 0 otherwise */
	uint64_t rx_len;
};
RTBM_ASSERT(sizeof(struct rtbm_unlock_out) == 40, "rtbm_unlock_out size");

#define RTBM_CHECK_WORDS       1u   /* tx_word and rx_word were loaded from the register pages just now */

struct rtbm_check {
	uint32_t state;
	uint32_t heard;
	uint32_t unlock;
	uint32_t mode;
	uint32_t tx_word;           /* the kernel's 32-bit load at RTBM_INDEX_OFFSET: transmit producer in 31:16,
				     * the controller's consumer in 15:0 */
	uint32_t rx_word;           /* receive: the controller's producer in 31:16, consumer in 15:0 */
	uint32_t tx_pending;
	uint32_t rx_pending;
	uint32_t tx_head;           /* the kernel's own indexes (meaningful while it writes the descriptors) */
	uint32_t tx_tail;
	uint32_t rx_head;
	uint32_t rx_tail;
	uint32_t flags;             /* RTBM_CHECK_* */
	uint32_t reserved[3];
};
RTBM_ASSERT(sizeof(struct rtbm_check) == 64, "rtbm_check size");

struct rtbm_port {                  /* PORTS: one adapter of the local router */
	uint32_t number;
	uint32_t adapter_type;
	uint32_t state;
	uint32_t max_in_hop;
	uint32_t max_out_hop;
};
RTBM_ASSERT(sizeof(struct rtbm_port) == 20, "rtbm_port size");

/* The status page (RTBM_MEM_STATUS, RTBM_STATUS_BYTES, read-only): the counters and link_alive, then the
 * lane's words, then the receive log at RTBM_RX_LOG_OFFSET.
 * link_alive is cleared first of all, before the owner's register-page maps are removed, at a lost link,
 * at the sleep notice, at REVOKE_REGS and at the owner's close: read it before every store into a
 * register page. In ring mode the counters of the first block stay 0 (the kernel sees no frame). A fresh
 * lane's page starts again at 0 at its claim (kernel-mediated: before its rings start, so frames that come
 * in during the claim are counted from 0); an adopted lane's page keeps its counts and its log's position. */
struct rtbm_status {
	volatile uint64_t rx_frames;       /* receive completions logged */
	volatile uint64_t rx_bytes;
	volatile uint64_t rx_messages;
	volatile uint64_t tx_frames_done;  /* transmit completions, SEND and echo together */
	volatile uint64_t tx_messages_done;
	volatile uint64_t rx_errors;
	volatile uint64_t tx_errors;
	volatile uint32_t last_rx_status;
	volatile uint32_t last_tx_status;
	volatile uint32_t last_rx_slot;
	volatile uint32_t last_rx_len;
	volatile uint64_t echo_sent;
	volatile uint64_t rx_last_ns;      /* kernel time of the last receive completion */
	volatile uint64_t rx_repost_errors;
	volatile uint64_t rx_aborted;
	volatile uint32_t rx_outstanding;
	volatile uint32_t tx_outstanding;
	volatile uint32_t last_repost_status;
	volatile uint32_t teardown_result;
	volatile uint32_t link_alive;      /* 1 while the rings' register pages may be touched */
	volatile uint32_t status_abi;      /* RTBM_ABI */
	/* the lane */
	volatile uint32_t state;           /* RTBM_ST_* */
	volatile uint32_t heard;
	volatile uint32_t unlock;          /* RTBM_UNLOCKED_* of the owner */
	volatile uint32_t mode;
	volatile uint32_t tx_pending;      /* as INFO's: approximate for an owner holding RTBM_UNLOCKED_DESC (above
					    * the true count) or RTBM_UNLOCKED_REGS (above or below, down to 0) */
	volatile uint32_t rx_pending;
	volatile uint32_t adoptions;
	volatile uint32_t reason;          /* RTBM_END_* */
	volatile uint64_t sunk;            /* frames given back unread while parked */
	volatile uint64_t posts;           /* ring mode: POSTs by the kernel and descriptors they wrote */
	volatile uint64_t tx_posted;
	volatile uint64_t rx_posted;
	volatile uint32_t regs_revoked;    /* 1: the owner's register-page maps were removed */
	volatile uint32_t stopping;        /* 1 while a teardown is decided or runs */
	volatile uint32_t claim_flags;
	volatile uint32_t log_from_start;  /* written at every claim: 1 while the receive log holds every receive
					    * completion of this lane since its receive ring started, counted from 0:
					    * log entry n is then the frame the controller wrote at receive descriptor
					    * n % ring_size (kernel-mediated, a fresh lane). 0: not known so (an adopted
					    * lane: frames sunk while it was parked moved the ring; ring mode; no lane;
					    * after a receive completion that was not clean; a fresh claim whose family
					    * refused a receive submit before the paths (RTBM_INFO_PATHS_FIRST), or gave
					    * a command back with no frame during the claim's posting, possibly with
					    * nothing logged yet) */
	/* A probe of where the Thunderbolt family runs the extension's kernel-mediated receive completions, counted
	 * since the service started (not reset at a claim): only the completions during a kernel-mediated claim's
	 * posting burst are looked at (from its first receive submit to the return of the commands held meanwhile),
	 * and the words are written once at the end of each such burst and at each claim, never per completion: not
	 * live */
	volatile uint32_t probe;           /* RTBM_PROBE_CLAIMS */
	volatile uint32_t rx_cb_all;       /* receive completions (RTBM_PROBE_CLAIMS: every one, up to the last write) */
	volatile uint32_t rx_cb_in_submit; /* ... that ran inside one of the extension's own receive submits, on the
					    * submitting thread (the open question: 0 says never) */
	volatile uint32_t rx_cb_depth_max; /* the deepest nesting of such submits seen around one */
	volatile uint32_t rx_cb_posting;   /* ... that ran during a claim's posting of the receive commands */
	volatile uint32_t rx_cb_ungated;   /* ... that ran on a thread not holding the service's work-loop gate */
	volatile uint32_t rx_cb_off_loop;  /* ... that ran on a thread other than the service's work loop's (a claim's
					    * thread, inside its submit, counts here) */
	volatile uint32_t probe_reserved;  /* 0 */
	volatile uint64_t reserved[2];
};
#define RTBM_PROBE_CLAIMS      2u   /* the words below rx_cb_all count only the completions during the
				     * kernel-mediated claims' posting bursts, written at each burst's end and claim */
RTBM_ASSERT(sizeof(struct rtbm_status) == 256, "rtbm_status size");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_status, probe) == 208, "rtbm_status: probe at 208");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_status, link_alive) == 120, "rtbm_status: link_alive at 120");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_status, status_abi) == 124, "rtbm_status: status_abi at 124");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_status, state) == 128, "rtbm_status: the lane's words from 128");
RTBM_ASSERT(__builtin_offsetof(struct rtbm_status, log_from_start) == 204, "rtbm_status: log_from_start at 204");
RTBM_ASSERT(sizeof(struct rtbm_status) <= RTBM_RX_LOG_OFFSET, "rtbm_status: before the receive log");

#endif /* RDMANY_TB_MACOS_ABI_H */
